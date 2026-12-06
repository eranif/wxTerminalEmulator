#include "pty_backend.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <wx/app.h>
#include <wx/init.h>

using namespace std::chrono_literals;

int main() {
  wxAppConsole::SetInstance(new wxAppConsole);
  wxInitializer app;
  if (!app.IsOk())
    return 1;

  wxEvtHandler handler;
  std::mutex mutex;
  std::condition_variable ready;
  std::string output;
  auto backend = terminal::PtyBackend::Create(&handler);
  const char *command =
      R"(/bin/sh -c 'trap "" HUP; printf "%s\n" "$$"; exec /bin/sleep 8')";
  if (!backend->Start(command, std::nullopt, std::nullopt,
                      [&](const std::string &chunk) {
                        {
                          std::lock_guard lock(mutex);
                          output += chunk;
                        }
                        ready.notify_one();
                      })) {
    std::cerr << "Could not start PTY child\n";
    return 1;
  }

  pid_t pid;
  {
    std::unique_lock lock(mutex);
    if (!ready.wait_for(
            lock, 2s, [&] { return output.find('\n') != std::string::npos; })) {
      std::cerr << "PTY child did not report its PID\n";
      return 1;
    }
    pid = static_cast<pid_t>(std::strtol(output.c_str(), nullptr, 10));
  }
  if (pid <= 0) {
    std::cerr << "Invalid PTY child PID\n";
    return 1;
  }

  backend.reset();
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  // A zombie still answers kill(pid, 0). Leave waitpid to the reaper.
  while (std::chrono::steady_clock::now() < deadline) {
    if (kill(pid, 0) == -1 && errno == ESRCH)
      return 0;
    std::this_thread::sleep_for(20ms);
  }
  // Check the child's state without taking over reaping from the worker.
  siginfo_t status{};
  if (waitid(P_PID, static_cast<id_t>(pid), &status,
             WEXITED | WNOHANG | WNOWAIT) == 0) {
    std::cerr << (status.si_pid == 0 ? "PTY child is still running\n"
                                     : "PTY child exited but was not reaped\n");
  } else if (errno == ECHILD) {
    return 0;
  } else {
    std::cerr << "Could not check PTY child state\n";
  }
  return 1;
}
