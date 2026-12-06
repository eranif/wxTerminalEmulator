#include "pty_backend_posix.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "terminal_event.h"
#include "terminal_logger.h"
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>
#elif defined(__FreeBSD__)
#include <libutil.h>
#include <termios.h>
#else
#include <pty.h>
#endif

#if defined(__FreeBSD__)
extern char **environ;
#endif

namespace terminal {

// Keep ownership of stopped PTY children until they are reaped. Poll each
// specific PID so other children and other process owners are unaffected.
class PtyChildReaper {
public:
  PtyChildReaper() : m_worker([this] { Run(); }) {}

  ~PtyChildReaper() {
    {
      std::lock_guard lock(m_mutex);
      m_shutdownDeadline = Clock::now() + std::chrono::seconds(1);
    }
    m_wakeup.notify_one();
    m_worker.join();
  }

  void Enqueue(pid_t pid) {
    {
      std::lock_guard lock(m_mutex);
      m_children.push_back(Child{pid});
    }
    m_wakeup.notify_one();
  }

private:
  using Clock = std::chrono::steady_clock;
  enum class Phase { Pending, HangupSent, KillSent };
  struct Child {
    pid_t pid;
    Phase phase = Phase::Pending;
    Clock::time_point deadline{};
  };

  bool TryReapChild(Child &child, Clock::time_point now) {
    pid_t result;
    do {
      result = waitpid(child.pid, nullptr, WNOHANG);
    } while (result == -1 && errno == EINTR);
    if (result == child.pid || (result == -1 && errno == ECHILD)) {
      return true;
    }
    if (result == 0 && child.phase == Phase::Pending) {
      kill(child.pid, SIGHUP);
      child.phase = Phase::HangupSent;
      child.deadline = now + std::chrono::milliseconds(250);
    } else if (result == 0 && child.phase == Phase::HangupSent &&
               now >= child.deadline) {
      kill(child.pid, SIGKILL);
      child.phase = Phase::KillSent;
    }
    return false;
  }

  void Run() {
    std::unique_lock lock(m_mutex);
    while (true) {
      m_wakeup.wait(lock, [this] {
        return m_shutdownDeadline.has_value() || !m_children.empty();
      });
      const auto now = Clock::now();
      if (m_children.empty() ||
          (m_shutdownDeadline && now >= *m_shutdownDeadline)) {
        return;
      }
      for (auto child = m_children.begin(); child != m_children.end();) {
        if (TryReapChild(*child, now)) {
          child = m_children.erase(child);
        } else {
          ++child;
        }
      }
      if (!m_children.empty()) {
        auto nextPoll = Clock::now() + std::chrono::milliseconds(20);
        if (m_shutdownDeadline) {
          nextPoll = std::min(nextPoll, *m_shutdownDeadline);
        }
        m_wakeup.wait_until(lock, nextPoll);
      }
    }
  }

  std::mutex m_mutex;
  std::condition_variable m_wakeup;
  std::vector<Child> m_children;
  std::optional<Clock::time_point> m_shutdownDeadline;
  std::thread m_worker;
};

static std::shared_ptr<PtyChildReaper> GetPtyChildReaper() {
  static const auto reaper = std::make_shared<PtyChildReaper>();
  return reaper;
}

// Split a command string into argv tokens. Tokens are separated by whitespace.
// Text in single or double quotes stays in one token (the quotes are removed),
// so a program path with spaces can be written as "/path/with spaces/shell".
static std::vector<std::string> TokenizeCommand(const std::string &cmd) {
  std::vector<std::string> tokens;
  std::string token;
  bool inToken = false;
  char quote = '\0';
  for (const char c : cmd) {
    if (quote != '\0') {
      if (c == quote)
        quote = '\0';
      else
        token += c;
    } else if (c == '"' || c == '\'') {
      quote = c;
      inToken = true;
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      if (inToken) {
        tokens.push_back(std::move(token));
        token.clear();
        inToken = false;
      }
    } else {
      token += c;
      inToken = true;
    }
  }
  if (inToken)
    tokens.push_back(std::move(token));
  return tokens;
}
std::unique_ptr<PtyBackend> PtyBackend::Create(wxEvtHandler *handler) {
  return std::make_unique<PosixPtyBackend>(handler);
}

PosixPtyBackend::PosixPtyBackend(wxEvtHandler *handler) : PtyBackend(handler) {}
PosixPtyBackend::~PosixPtyBackend() { Stop(); }

bool PosixPtyBackend::Start(const std::string &command,
                            const std::optional<EnvironmentList> &environment,
                            const std::optional<std::string> &workingDirectory,
                            OutputCallback on_output) {
  Stop();
  m_onOutput = std::move(on_output);

  // Resolve shell, build argv and envp BEFORE fork so the child
  // only calls async-signal-safe functions (exec, setenv, _exit).
  std::string shellStr = command;
  if (shellStr.empty()) {
    const char *envShell = getenv("SHELL");
    shellStr = envShell ? envShell : "/bin/sh";
  }

  std::vector<std::string> args = TokenizeCommand(shellStr);
  if (args.empty())
    args.push_back("/bin/sh");

  std::vector<char *> shell_argv;
  for (auto &a : args)
    shell_argv.push_back(a.data());
  shell_argv.push_back(nullptr);

  std::vector<char *> envp;
  bool hasEnv = environment.has_value();
  if (hasEnv) {
    TLOG_INFO() << "Starting with env: " << *environment << std::endl;
    envp.reserve(environment->size() + 5);
    bool hasLang = false;
    bool hasLcCtype = false;
    for (const auto &entry : *environment) {
      if (entry.starts_with("TERM=") || entry.starts_with("ConEmuANSI="))
        continue;
      if (entry.starts_with("LANG="))
        hasLang = true;
      if (entry.starts_with("LC_CTYPE="))
        hasLcCtype = true;
      envp.push_back(const_cast<char *>(entry.c_str()));
    }
    static constexpr char kTermEnv[] = "TERM=xterm-256color";
    static constexpr char kLangEnv[] = "LANG=en_US.UTF-8";
    // Tells programs (for example Claude Code) that OSC 9;4 progress bars are
    // supported.
    static constexpr char kConEmuEnv[] = "ConEmuANSI=ON";
    envp.push_back(const_cast<char *>(kTermEnv));
    envp.push_back(const_cast<char *>(kConEmuEnv));
    if (!hasLang && !hasLcCtype)
      envp.push_back(const_cast<char *>(kLangEnv));
    envp.push_back(nullptr);
  }

  struct winsize ws{};
  ws.ws_col = 120;
  ws.ws_row = 30;

  m_childReaper = GetPtyChildReaper();
  pid_t pid = forkpty(&m_masterFd, nullptr, nullptr, &ws);
  if (pid < 0) {
    if (m_onOutput)
      m_onOutput("[forkpty failed: " + std::string(strerror(errno)) + "]\r\n");
    return false;
  }

  if (pid == 0) {
    // Child process — async-signal-safe calls only.
    if (workingDirectory) {
      // Set working directory before launching the process.
      if (::chdir(workingDirectory->c_str()) != 0) {
        _exit(127);
      }
    }

    if (!getenv("LANG") && !getenv("LC_CTYPE")) {
      setenv("LANG", "en_US.UTF-8", 0);
    }

    if (hasEnv) {
#if defined(__APPLE__)
      execve(shell_argv[0], shell_argv.data(), envp.data());
#elif defined(__FreeBSD__)
      // Not every FreeBSD release has execvpe(): execvp() searches PATH with
      // the environment in environ.
      environ = envp.data();
      execvp(shell_argv[0], shell_argv.data());
#else
      execvpe(shell_argv[0], shell_argv.data(), envp.data());
#endif
    } else {
      setenv("TERM", "xterm-256color", 1);
      setenv("ConEmuANSI", "ON", 1);
      execvp(shell_argv[0], shell_argv.data());
    }
    _exit(127);
  }

  // Parent
  m_childPid = pid;

  // Set primary fd to non-blocking
  int flags = fcntl(m_masterFd, F_GETFL);
  if (flags != -1)
    fcntl(m_masterFd, F_SETFL, flags | O_NONBLOCK);

  m_running = true;
  m_readerThread = std::thread([this] { ReaderThread(); });
  m_writerThread = std::thread([this] { WriterThread(); });
  return true;
}

void PosixPtyBackend::Write(const std::string &data) {
  TLOG_IF_TRACE { TLOG_TRACE() << "Sending: " << data << std::endl; }
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_writeBuffer.insert(m_writeBuffer.end(), data.begin(), data.end());
  }
  m_cv.notify_one();
  TLOG_IF_TRACE { TLOG_TRACE() << "NotifyOne is called" << data << std::endl; }
}

void PosixPtyBackend::Resize(int cols, int rows) {
  Resize(cols, rows, 0, 0);
}

void PosixPtyBackend::Resize(int cols, int rows, int pixelWidth,
                             int pixelHeight) {
  if (m_masterFd < 0)
    return;
  struct winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  constexpr int maxPixels = std::numeric_limits<unsigned short>::max();
  ws.ws_xpixel = static_cast<unsigned short>(std::clamp(pixelWidth, 0, maxPixels));
  ws.ws_ypixel = static_cast<unsigned short>(std::clamp(pixelHeight, 0, maxPixels));
  ioctl(m_masterFd, TIOCSWINSZ, &ws);
}

void PosixPtyBackend::SendBreak() {
  // On POSIX systems, sending '\x03' (Ctrl-C) works correctly
  // because the PTY layer translates it to SIGINT for the child process
  Write("\x03");
}

void PosixPtyBackend::Stop() {
  {
    std::lock_guard lock(m_mutex);
    m_running = false;
  }
  m_cv.notify_all();

  if (m_readerThread.joinable())
    m_readerThread.join();
  if (m_writerThread.joinable())
    m_writerThread.join();

  if (m_masterFd >= 0) {
    close(m_masterFd);
    m_masterFd = -1;
  }

  if (m_childPid > 0) {
    m_childReaper->Enqueue(m_childPid);
    m_childPid = -1;
  }
}

void PosixPtyBackend::ReaderThread() {
  char buf[4096];

  while (m_running) {
    if (m_masterFd < 0)
      break;

    struct pollfd pfd{};
    pfd.fd = m_masterFd;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, 50);
    if (ret > 0 && (pfd.revents & POLLIN)) {
      std::string accumulated;
      for (int i = 0; i < 5; ++i) {
        ssize_t n = read(m_masterFd, buf, sizeof(buf));
        if (n > 0) {
          accumulated.append(buf, static_cast<size_t>(n));
        } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
          break;
        } else {
          // EOF or error — child exited
          wxTerminalEvent terminate_event{wxEVT_TERMINAL_TERMINATED};
          terminate_event.SetEventObject(m_eventHandler);
          m_eventHandler->AddPendingEvent(terminate_event);
          m_running = false;
          break;
        }
      }
      if (!accumulated.empty() && m_onOutput) {
        TLOG_IF_TRACE {
          TLOG_TRACE() << "Terminal output read: " << accumulated << std::endl;
        }
        m_onOutput(accumulated);
      }
      if (!m_running)
        break;
    } else if (ret < 0 && errno != EINTR) {
      m_running = false;
      break;
    } else if (ret > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
      wxTerminalEvent terminate_event{wxEVT_TERMINAL_TERMINATED};
      terminate_event.SetEventObject(m_eventHandler);
      m_eventHandler->AddPendingEvent(terminate_event);
      m_running = false;
      break;
    }
  }
  TLOG_DEBUG() << "Going down" << std::endl;
}

void PosixPtyBackend::WriterThread() {
  while (m_running) {
    std::vector<char> pending;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_cv.wait(lock, [this] { return !m_running || !m_writeBuffer.empty(); });
      if (!m_running && m_writeBuffer.empty())
        break;
      pending.swap(m_writeBuffer);
    }

    if (!pending.empty() && m_masterFd >= 0) {
      const char *p = pending.data();
      size_t remaining = pending.size();
      TLOG_IF_TRACE {
        TLOG_TRACE() << "Writing data to child process: " << remaining
                     << " bytes" << std::endl;
      }
      while (remaining > 0 && m_running) {
        ssize_t n = write(m_masterFd, p, remaining);
        if (n > 0) {
          p += n;
          remaining -= static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          pollfd writable{m_masterFd, POLLOUT, 0};
          const int ready = poll(&writable, 1, 50);
          if ((ready < 0 && errno != EINTR) ||
              (writable.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            break;
          }
        } else if (n == 0 || errno != EINTR) {
          break;
        }
      }
    }
  }
}
wxArrayString PosixPtyBackend::GetChildren() const { return {}; }
} // namespace terminal
