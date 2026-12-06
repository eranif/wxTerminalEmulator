#include "terminal_view.h"

#include "keyboard_layout.h"

#include "libtsm.h"
#include "terminal_colour_glyph.h"
#include "terminal_event.h"
#include "terminal_logger.h"
#include <algorithm>
#if USE_TIMER_REFRESH
#include <chrono>
#endif
#include <cmath>
#include <cstdio>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <wx/app.h>
#include <wx/sysopt.h>
#include <wx/bookctrl.h>
#include <wx/clipbrd.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/font.h>
#include <wx/frame.h>
#include <wx/gdicmn.h>
#include <wx/graphics.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/region.h>
#include <wx/settings.h>
#include <wx/window.h>
#include <wx/xrc/xmlres.h>

#if USE_OPENGL
#include <wx/glcanvas.h>
constexpr bool kOpenGLEnabled{true};
#else
constexpr bool kOpenGLEnabled{false};
#endif

using terminal::ColourSpec;

#ifndef __WXMSW__
extern char **environ;
#endif

namespace {
int GraphicsLayer(int z) {
  return z >= 0 ? 1 : (z < std::numeric_limits<int32_t>::min() / 2 ? -1 : 0);
}

using EnvMap = std::unordered_map<wxString, wxString>;

constexpr int kFeedTimerIntervalMs = 10;
// The shell is started once the view has its size (see StartWhenSized()):
// it is checked every kStartRetryMs, and after kMaxStartRetries checks the
// shell starts anyway. A view that still has no size then (it is hidden)
// starts with kDefaultCols x kDefaultRows, the usual size of a terminal.
constexpr int kStartRetryMs = 100;
constexpr int kMaxStartRetries = 10;
constexpr std::size_t kDefaultCols = 80;
constexpr std::size_t kDefaultRows = 24;
// ProcessFeedBuffer() parses chunks of this size until the buffer is empty or
// the time budget is used, then returns so the view can paint and handle
// input (about 60 frames a second while output floods in).
constexpr std::size_t kFeedChunkBytes = 64 * 1024;
constexpr std::chrono::milliseconds kFeedTimeBudget{8};
// When the feed buffer holds this much, the PTY reader waits for the GUI to
// catch up. The full pipe then makes the program wait, so after Ctrl+C there
// is little old output left to show. It is more than one time budget of
// work, so the GUI never runs out of data.
constexpr std::size_t kMaxFeedBufferBytes = 1024 * 1024;

/**
 * @brief Builds a map of the current process environment variables.
 *
 * Scans the platform-provided environment block and copies each "name=value"
 * pair into a new EnvMap. On Unix-like systems, keys and values are converted
 * from UTF-8 into wxString before insertion; on Windows, wide-character strings
 * are used directly.
 *
 * @return EnvMap A map containing the environment variables available to the
 *         current process. If the environment cannot be accessed, an empty map
 *         is returned.
 */
EnvMap BuildEnvMap() {
  EnvMap env_map;

#ifdef _WIN32
  // Windows implementation
  LPWCH env_strings = GetEnvironmentStrings();
  if (env_strings != nullptr) {
    LPWCH current = env_strings;
    while (*current != '\0') {
      std::wstring env_entry(current);
      size_t eq_pos = env_entry.find('=');
      if (eq_pos != std::wstring::npos && eq_pos > 0) {
        std::wstring key = env_entry.substr(0, eq_pos);
        std::wstring value = env_entry.substr(eq_pos + 1);
        env_map[key] = value;
      }
      current += env_entry.size() + 1;
    }
    FreeEnvironmentStrings(env_strings);
  }
#else
  // Unix-like systems
  if (environ != nullptr) {
    for (char **env = environ; *env != nullptr; ++env) {
      std::string env_entry(*env);
      size_t eq_pos = env_entry.find('=');
      if (eq_pos != std::string::npos) {
        std::string key = env_entry.substr(0, eq_pos);
        std::string value = env_entry.substr(eq_pos + 1);
        env_map[wxString::FromUTF8(key)] = wxString::FromUTF8(value);
      }
    }
  }
#endif

  return env_map;
}

/**
 * bash code that wraps ssh so remote bash shells report their directory
 * (OSC 7) without any setup on the remote host. It is evaluated once by the
 * local bash, from the GLYPHT_SHELL_INTEGRATION variable.
 *
 * For an interactive login (no remote command) it runs
 *   ssh -t <args> 'exec env PROMPT_COMMAND=<hook> $SHELL -l'
 * Nothing is written on the remote host. Remote shells other than bash ignore
 * PROMPT_COMMAND and keep working as before. Every other kind of call
 * (remote command, -N, -W, -T, -O, no terminal, ...) goes to the real ssh
 * unchanged.
 *
 * Every call also gets `-o ServerAliveInterval=10`, so an idle connection is
 * not dropped. It comes before the caller's arguments, and ssh keeps the first
 * value it sees for an option, so it also wins over a value given by the
 * caller or in ~/.ssh/config.
 *
 * An `ssh` alias (for example `alias ssh='ssh -o ...'`) would be expanded in
 * `ssh() {` and make it a syntax error, so it is removed first. eval runs the
 * commands one at a time, so the alias is gone before the function is read.
 */
constexpr const char *kSshWrapperScript = R"SH(
unalias ssh >/dev/null 2>&1
ssh() {
  local arg c i val skip= dest= plain=
  if [ ! -t 0 ] || [ ! -t 1 ]; then command ssh -o ServerAliveInterval=10 "$@"; return; fi
  for arg in "$@"; do
    if [ -n "$skip" ]; then
      if [ "$skip" = o ]; then
        case "$arg" in [Rr]emote[Cc]ommand*|[Rr]equest[Tt][Tt][Yy]*) plain=1;; esac
      fi
      skip=; continue
    fi
    if [ -n "$dest" ]; then plain=1; break; fi
    case "$arg" in
      --) ;;
      -?*)
        i=1
        while [ "$i" -lt "${#arg}" ]; do
          c=${arg:$i:1}
          case "$c" in [NTfGVnsQOW]) plain=1;; esac
          case "$c" in
            [BbcDEeFIiJLlmOopQRSWw])
              val=${arg:$((i+1))}
              if [ -z "$val" ]; then
                skip=$c
              elif [ "$c" = o ]; then
                case "$val" in [Rr]emote[Cc]ommand*|[Rr]equest[Tt][Tt][Yy]*) plain=1;; esac
              fi
              break;;
          esac
          i=$((i+1))
        done;;
      *) dest=$arg;;
    esac
  done
  if [ -n "$plain" ] || [ -z "$dest" ]; then command ssh -o ServerAliveInterval=10 "$@"; return; fi
  local hook="printf '\\e]7;file://%s%s\\a' \"\$HOSTNAME\" \"\$PWD\""
  command ssh -o ServerAliveInterval=10 -t "$@" "exec env PROMPT_COMMAND=$(printf '%q' "$hook") \$SHELL -l"
}
)SH";

/// Turns "NAME=VALUE" entries into a map. Entries without '=' are dropped. For
/// a repeated name the first entry wins, like getenv() does.
EnvMap EnvMapFromList(const terminal::PtyBackend::EnvironmentList &list) {
  EnvMap env_map;
  for (const auto &entry : list) {
    const size_t eq_pos = entry.find('=');
    if (eq_pos == std::string::npos || eq_pos == 0) {
      continue;
    }
    env_map.emplace(wxString::FromUTF8(entry.substr(0, eq_pos)),
                    wxString::FromUTF8(entry.substr(eq_pos + 1)));
  }
  return env_map;
}

/// Returns the value of `name`, creating it if needed. On Windows names are
/// case insensitive, so "Prompt" is found when looking for "PROMPT".
wxString &EnvVar(EnvMap &env_map, const wxString &name) {
#ifdef _WIN32
  for (auto &[key, value] : env_map) {
    if (key.IsSameAs(name, false)) {
      return value;
    }
  }
#endif
  return env_map[name];
}

/**
 * Adds the shell hooks to `env_map`: bash reports its directory at every
 * prompt, and on Windows WSL and cmd.exe do the same.
 */
void ApplyShellIntegration(EnvMap &env_map) {
  // Make bash report its directory at every prompt, and wrap ssh so remote
  // bash shells report theirs (OSC 7). The wrapper code is passed in
  // GLYPHT_SHELL_INTEGRATION and evaluated at the first prompt. An existing
  // PROMPT_COMMAND is kept and ours runs after it. Other shells ignore it.
  EnvVar(env_map, wxS("GLYPHT_SHELL_INTEGRATION")) =
      wxString(kSshWrapperScript);
  // MSYS bash has cygpath and reports a Windows path (OSC 9;9). Other bash
  // shells (WSL, Linux, macOS) report the POSIX path (OSC 7).
  const wxString promptHook =
      "[ -n \"$__glypht_init\" ] || { __glypht_init=1; "
      "eval \"$GLYPHT_SHELL_INTEGRATION\"; }; "
      "if command -v cygpath >/dev/null; then "
      "printf '\\e]9;9;%s\\a' \"$(cygpath -w \"$PWD\")\"; "
      "else "
      "printf '\\e]7;file://%s%s\\a' \"$HOSTNAME\" \"$PWD\"; "
      "fi";
  wxString &promptCommand = EnvVar(env_map, wxS("PROMPT_COMMAND"));
  promptCommand =
      promptCommand.empty() ? promptHook : promptCommand + "; " + promptHook;

#ifdef _WIN32
  // Pass both variables on to WSL. "/u" shares them only when WSL is started
  // from Windows.
  wxString &wslEnv = EnvVar(env_map, wxS("WSLENV"));
  for (const wxString name : {"PROMPT_COMMAND", "GLYPHT_SHELL_INTEGRATION"}) {
    if (!wslEnv.Contains(name)) {
      wslEnv +=
          (wslEnv.empty() || wslEnv.EndsWith(":") ? "" : ":") + name + "/u";
    }
  }

  // Same for cmd.exe: put OSC 9;9 with the current directory in front of its
  // prompt. "$P$G" is the cmd default prompt.
  const wxString cmdHook = "$E]9;9;$P$E\\";
  wxString &cmdPrompt = EnvVar(env_map, wxS("PROMPT"));
  if (cmdPrompt.empty()) {
    cmdPrompt = cmdHook + "$P$G";
  } else if (!cmdPrompt.Contains("$E]9;9;")) {
    cmdPrompt = cmdHook + cmdPrompt;
  }
#endif
}

} // namespace

// Map of character key codes to their shifted values
static const std::unordered_map<int, int> shiftMap = {
    // Numbers
    {'0', ')'},
    {'1', '!'},
    {'2', '@'},
    {'3', '#'},
    {'4', '$'},
    {'5', '%'},
    {'6', '^'},
    {'7', '&'},
    {'8', '*'},
    {'9', '('},
    // Special characters
    {'\'', '"'},
    {'/', '?'},
    {';', ':'},
    {'[', '{'},
    {']', '}'},
    {'\\', '|'},
    {',', '<'},
    {'.', '>'},
    {'-', '_'},
    {'=', '+'},
    {'`', '~'}};

#if USE_OPENGL
auto kOpenGLAttributesFn = []() -> wxGLAttributes {
#if defined(__WXGTK__)
  // wxGTK picks EGL by default on X11, but EGL fails on some setups (WSLg has
  // no DRI3) while GLX works. This must run before the first GL attribute use.
  // The user can still choose with the environment variable wx_opengl_egl.
  if (!wxSystemOptions::HasOption("opengl.egl")) {
    wxSystemOptions::SetOption("opengl.egl", 0);
  }
#endif
  wxGLAttributes attr;
  attr.PlatformDefaults().RGBA().DoubleBuffer().EndList();
  return attr;
};
#endif

wxTerminalViewCtrl::wxTerminalViewCtrl(
    wxWindow *parent, const wxString &shellCommand,
    const std::optional<EnvironmentList> &environment,
    std::optional<wxString> workingDirectory, bool showScrollBar,
    bool shellIntegration)
#if USE_OPENGL
    : wxGLCanvas(parent, kOpenGLAttributesFn(), wxID_ANY, wxDefaultPosition,
                 wxDefaultSize,
                 wxTAB_TRAVERSAL | (showScrollBar ? wxVSCROLL : 0)),
      m_showScrollBar{showScrollBar}
#else
    : m_showScrollBar{showScrollBar}
#endif
{
  long style = wxTAB_TRAVERSAL;
  if (m_showScrollBar) {
    style |= wxVSCROLL;
  }
#if USE_OPENGL
  // Request a 3.2 core profile context (the highest core profile macOS
  // exposes; equivalent to "modern core" with GLSL 150).
  wxGLContextAttrs ctxAttrs;
  ctxAttrs.PlatformDefaults().CoreProfile().OGLVersion(3, 2).EndList();
  m_glContext = std::make_unique<wxGLContext>(this, nullptr, &ctxAttrs);
  if (!m_glContext->IsOK()) {
    TLOG_ERROR() << "GL context creation failed" << std::endl;
  }
  // The GL canvas does its own buffer swap; no wxBG_STYLE_PAINT needed.
#else
  wxPanel::Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, style);
  SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
  UpdateFontCache();
  SetSelectionDelimChars(" \t<>{}[]()$,;*!@^\"'");

#if USE_TIMER_REFRESH
  // Use thread to trigger paint events (if needed).
  // This is more accurate then using wxTimer.
  m_drawingTimerThread = std::make_unique<std::thread>([this]() {
    while (!m_shutdownFlag.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{17}); // ~60fps
      if (m_needsRepaint.load()) {
        m_needsRepaint.store(false);
        CallAfter(&wxTerminalViewCtrl::Refresh, true, nullptr);
      }
    }
  });
#endif

  // Bind events using modern API
  Bind(wxEVT_PAINT, &wxTerminalViewCtrl::OnPaint, this);
  Bind(wxEVT_SIZE, &wxTerminalViewCtrl::OnSize, this);
  Bind(wxEVT_CHAR_HOOK, &wxTerminalViewCtrl::OnCharHook, this);
  Bind(wxEVT_KEY_DOWN, &wxTerminalViewCtrl::OnKeyDown, this);
  Bind(wxEVT_CHAR, &wxTerminalViewCtrl::OnChar, this);
  Bind(wxEVT_LEFT_DOWN, &wxTerminalViewCtrl::OnMouseLeftDown, this);
  Bind(wxEVT_RIGHT_DOWN, &wxTerminalViewCtrl::OnMouseRightDown, this);
  Bind(wxEVT_LEFT_DCLICK, &wxTerminalViewCtrl::OnMouseLeftDoubleClick, this);
  Bind(wxEVT_MIDDLE_DOWN, &wxTerminalViewCtrl::OnMiddleClickPaste, this);
  Bind(wxEVT_MIDDLE_DCLICK, &wxTerminalViewCtrl::OnMouse, this);
  Bind(wxEVT_RIGHT_DCLICK, &wxTerminalViewCtrl::OnMouse, this);
  Bind(wxEVT_MIDDLE_UP, &wxTerminalViewCtrl::OnMouse, this);
  Bind(wxEVT_RIGHT_UP, &wxTerminalViewCtrl::OnMouse, this);
  Bind(wxEVT_LEFT_UP, &wxTerminalViewCtrl::OnMouseUp, this);
  Bind(wxEVT_MOTION, &wxTerminalViewCtrl::OnMouseMove, this);
  Bind(wxEVT_MOUSE_CAPTURE_LOST, &wxTerminalViewCtrl::OnMouseCaptureLost, this);
  Bind(wxEVT_CONTEXT_MENU, &wxTerminalViewCtrl::OnContextMenu, this);
  Bind(wxEVT_MOUSEWHEEL, &wxTerminalViewCtrl::OnMouseWheel, this);
  Bind(wxEVT_SET_FOCUS, &wxTerminalViewCtrl::OnFocus, this);
  Bind(wxEVT_KILL_FOCUS, &wxTerminalViewCtrl::OnLostFocus, this);
  // Bound before the application can bind: a program that has ended is neither
  // working nor blocked. "done" and "error" would stay (OSC 7501 rev 0.4), but
  // only the root record is kept and the view has no record table to age.
  Bind(wxEVT_TERMINAL_TERMINATED, [this](wxTerminalEvent &event) {
    event.Skip();
    if (m_programStatus.state == wxTerminalProgramState::Working ||
        m_programStatus.state == wxTerminalProgramState::Blocked) {
      m_programStatus = wxTerminalProgramStatus{};
      OnProgressChanged();
    }
  });
  Bind(wxEVT_SCROLLWIN_TOP, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_BOTTOM, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_LINEUP, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_LINEDOWN, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_PAGEUP, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_PAGEDOWN, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_THUMBTRACK, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_SCROLLWIN_THUMBRELEASE, &wxTerminalViewCtrl::OnScroll, this);
  Bind(wxEVT_LEAVE_WINDOW, &wxTerminalViewCtrl::OnLeaveWindow, this);
  Bind(wxEVT_ERASE_BACKGROUND, &wxTerminalViewCtrl::OnEraseBg, this);
  m_resizeEndTimer.SetOwner(this);
  Bind(wxEVT_TIMER, &wxTerminalViewCtrl::OnResizeEndTimer, this,
       m_resizeEndTimer.GetId());

  m_feedTimer.SetOwner(this);
  Bind(wxEVT_TIMER, &wxTerminalViewCtrl::OnFeedTimer, this,
       m_feedTimer.GetId());
  m_startTimer.SetOwner(this);
  Bind(wxEVT_TIMER, &wxTerminalViewCtrl::OnStartTimer, this,
       m_startTimer.GetId());
  Bind(wxEVT_IDLE, &wxTerminalViewCtrl::OnFeedIdle, this);

  Bind(wxEVT_SHOW, &wxTerminalViewCtrl::OnShow, this);
  m_progressTimer.SetOwner(this);
  Bind(wxEVT_TIMER, &wxTerminalViewCtrl::OnProgressTimer, this,
       m_progressTimer.GetId());
#if USE_OPENGL
  m_glAtlasRetryTimer.SetOwner(this);
  Bind(wxEVT_TIMER, &wxTerminalViewCtrl::OnGLAtlasRetryTimer, this,
       m_glAtlasRetryTimer.GetId());
#endif

  m_shell_command = shellCommand;
  m_environment = std::move(environment);
  if (workingDirectory) {
    m_workingDirectory = workingDirectory->ToStdString(wxConvUTF8);
  }

  // Build the environment from the process environment if none was provided.
  // Add the shell hooks to it, or to the provided one. A provided environment
  // that needs no hooks is used as is.
  if (!m_environment.has_value() || shellIntegration) {
    TLOG_DEBUG() << (m_environment.has_value()
                         ? "Env provided. Adding hooks."
                         : "No env provided. Building one.")
                 << std::endl;
    EnvironmentList env_list;
    auto env_map = m_environment.has_value() ? EnvMapFromList(*m_environment)
                                             : BuildEnvMap();
    if (shellIntegration) {
      ApplyShellIntegration(env_map);
      // MSYS2 login shells (bash --login) go to $HOME at start, unless
      // CHERE_INVOKING is set. Set it when a directory was given, so the shell
      // stays there. A value set by the caller is kept.
      if (m_workingDirectory.has_value()) {
        wxString &chere = EnvVar(env_map, wxS("CHERE_INVOKING"));
        if (chere.empty()) {
          chere = "1";
        }
      }
    }
    for (const auto &[n, v] : env_map) {
      wxString entry;
      entry << n << "=" << v;
      TLOG_DEBUG() << "    " << entry << std::endl;
      env_list.push_back(entry.ToStdString(wxConvUTF8));
    }
    m_environment = env_list;
  }

  // Set up callback for terminal responses (e.g., cursor position reports)
  m_core.SetResponseCallback(
      [this](const std::string &response) { SendInput(response); });
  m_core.SetTitleCallback([this](const std::string &title) {
    wxTerminalEvent event{wxEVT_TERMINAL_TITLE_CHANGED};
    event.SetTitle(wxString::FromUTF8(title));
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetCwdCallback([this](const std::string &path) {
    m_currentDirectory = wxString::FromUTF8(path);
    wxTerminalEvent event{wxEVT_TERMINAL_CWD_CHANGED};
    event.SetString(m_currentDirectory);
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetProgressCallback([this](wxTerminalProgressState state, int value) {
    m_progressState = state;
    m_progressValue = value;
    OnProgressChanged();
    wxTerminalEvent event{wxEVT_TERMINAL_PROGRESS};
    event.SetProgressState(state);
    event.SetProgressValue(value);
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetProgramStatusCallback(
      [this](const wxTerminalProgramStatus &status) {
        // Only the root record is kept; the application gets every report.
        if (status.id.empty()) {
          m_programStatus = status;
          OnProgressChanged();
        }
        wxTerminalEvent event{wxEVT_TERMINAL_PROGRAM_STATUS};
        event.SetProgramStatus(status);
        event.SetEventObject(this);
        GetEventHandler()->AddPendingEvent(event);
      });
  m_core.SetClipboardCallback([this](const std::string &text) {
    // FromUTF8 gives an empty string for invalid UTF-8 (for example text cut
    // by the OSC length limit). Keep the old value then.
    wxString decoded = wxString::FromUTF8(text);
    if (decoded.empty()) {
      return;
    }
    m_appSelection = std::move(decoded);
    wxTerminalEvent event{wxEVT_TERMINAL_APP_SELECTION_CHANGED};
    event.SetString(*m_appSelection);
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetNotificationCallback(
      [this](const std::string &title, const std::string &body) {
        // FromUTF8 gives an empty string for invalid UTF-8 (for example text
        // cut by the OSC length limit).
        wxTerminalEvent event{wxEVT_TERMINAL_NOTIFICATION};
        event.SetTitle(wxString::FromUTF8(title));
        event.SetString(wxString::FromUTF8(body));
        event.SetEventObject(this);
        GetEventHandler()->AddPendingEvent(event);
      });
  m_core.SetBellCallback([this]() {
    wxTerminalEvent event{wxEVT_TERMINAL_BELL};
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetMouseTrackingCallback([this](bool tracking) {
    // Show an arrow while the program handles the mouse, the I-beam otherwise.
    // An unfocused view keeps the arrow of OnLostFocus(); OnFocus() sets the
    // cursor for the current state.
    if (HasFocus()) {
      UpdateCursor();
    }
    if (!tracking) {
      // The program that copied the text is gone, or no longer handles the
      // mouse.
      ClearAppSelection();
    }
    wxTerminalEvent event{tracking ? wxEVT_TERMINAL_APP_OWNS_MOUSE
                                   : wxEVT_TERMINAL_APP_RELEASE_MOUSE};
    event.SetEventObject(this);
    GetEventHandler()->AddPendingEvent(event);
  });
  m_core.SetAltScreenCallback([this](bool entered) {
    PostSizeEvent();
    if (entered && m_backend && m_core.Cols() > 0 && m_core.Rows() > 0) {
      ResizePty();
    }
  });
  CallAfter(&wxTerminalViewCtrl::SetFocus);
}

wxTerminalViewCtrl::~wxTerminalViewCtrl() {
  {
    // Under the lock, so a PTY reader that is about to wait sees the flag.
    std::unique_lock lk{m_feedMutex};
    m_feedShuttingDown.store(true);
  }
  // Wake a PTY reader that waits for room in the feed buffer: Stop() below
  // joins it.
  m_feedSpace.notify_all();

  // Un-Bind events using modern API
  Unbind(wxEVT_PAINT, &wxTerminalViewCtrl::OnPaint, this);
  Unbind(wxEVT_SIZE, &wxTerminalViewCtrl::OnSize, this);
  Unbind(wxEVT_CHAR_HOOK, &wxTerminalViewCtrl::OnCharHook, this);
  Unbind(wxEVT_KEY_DOWN, &wxTerminalViewCtrl::OnKeyDown, this);
  Unbind(wxEVT_CHAR, &wxTerminalViewCtrl::OnChar, this);
  Unbind(wxEVT_LEFT_DOWN, &wxTerminalViewCtrl::OnMouseLeftDown, this);
  Unbind(wxEVT_RIGHT_DOWN, &wxTerminalViewCtrl::OnMouseRightDown, this);
  Unbind(wxEVT_LEFT_DCLICK, &wxTerminalViewCtrl::OnMouseLeftDoubleClick, this);
  Unbind(wxEVT_MIDDLE_DOWN, &wxTerminalViewCtrl::OnMiddleClickPaste, this);
  Unbind(wxEVT_MIDDLE_DCLICK, &wxTerminalViewCtrl::OnMouse, this);
  Unbind(wxEVT_RIGHT_DCLICK, &wxTerminalViewCtrl::OnMouse, this);
  Unbind(wxEVT_MIDDLE_UP, &wxTerminalViewCtrl::OnMouse, this);
  Unbind(wxEVT_RIGHT_UP, &wxTerminalViewCtrl::OnMouse, this);
  Unbind(wxEVT_LEFT_UP, &wxTerminalViewCtrl::OnMouseUp, this);
  Unbind(wxEVT_MOTION, &wxTerminalViewCtrl::OnMouseMove, this);
  Unbind(wxEVT_MOUSE_CAPTURE_LOST, &wxTerminalViewCtrl::OnMouseCaptureLost,
         this);
  Unbind(wxEVT_CONTEXT_MENU, &wxTerminalViewCtrl::OnContextMenu, this);
  Unbind(wxEVT_MOUSEWHEEL, &wxTerminalViewCtrl::OnMouseWheel, this);
  Unbind(wxEVT_SET_FOCUS, &wxTerminalViewCtrl::OnFocus, this);
  Unbind(wxEVT_KILL_FOCUS, &wxTerminalViewCtrl::OnLostFocus, this);
  Unbind(wxEVT_SCROLLWIN_TOP, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_BOTTOM, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_LINEUP, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_LINEDOWN, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_PAGEUP, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_PAGEDOWN, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_THUMBTRACK, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_SCROLLWIN_THUMBRELEASE, &wxTerminalViewCtrl::OnScroll, this);
  Unbind(wxEVT_LEAVE_WINDOW, &wxTerminalViewCtrl::OnLeaveWindow, this);
  Unbind(wxEVT_ERASE_BACKGROUND, &wxTerminalViewCtrl::OnEraseBg, this);
  if (m_feedTimer.IsRunning()) {
    m_feedTimer.Stop();
  }
  Unbind(wxEVT_TIMER, &wxTerminalViewCtrl::OnFeedTimer, this,
         m_feedTimer.GetId());
  Unbind(wxEVT_IDLE, &wxTerminalViewCtrl::OnFeedIdle, this);
  DestroyProgressBar();
  Unbind(wxEVT_SHOW, &wxTerminalViewCtrl::OnShow, this);
  Unbind(wxEVT_TIMER, &wxTerminalViewCtrl::OnProgressTimer, this,
         m_progressTimer.GetId());
#if USE_OPENGL
  m_glAtlasRetryTimer.Stop();
  Unbind(wxEVT_TIMER, &wxTerminalViewCtrl::OnGLAtlasRetryTimer, this,
         m_glAtlasRetryTimer.GetId());
#endif
  {
    std::unique_lock lk{m_feedMutex};
    m_feedBuffer.clear();
    m_feedReadPos = 0;
  }

#if USE_TIMER_REFRESH
  m_shutdownFlag.store(true);
  if (m_drawingTimerThread && m_drawingTimerThread->joinable()) {
    m_drawingTimerThread->join();
  }
  m_shutdownFlag.store(false);
#endif
  if (m_backend) {
    m_backend->Stop();
    m_backendReady = false;
  }

#if USE_OPENGL
  // Release GL resources while the context is current. SetCurrent() fails when
  // the canvas is hidden (for example, the parent called Hide() before
  // Destroy()). Then another control's context is still current, and the GL
  // names (they are small numbers, the same in every context) would delete
  // the objects of that control. Skip it: the driver frees our objects with
  // the context.
  if (m_glContext && m_glInitialized) {
    if (m_glContext->SetCurrent(*this)) {
      m_glRenderer.Destroy();
      TerminalGLRenderer::ReleaseContext();
    } else {
      TLOG_DEBUG() << "The canvas is hidden, the GL context cannot be made "
                      "current: skip releasing the GL resources (the driver "
                      "frees them with the context)"
                   << std::endl;
    }
  }
#endif
}

bool wxTerminalViewCtrl::IsOpenGLEnabled() { return kOpenGLEnabled; }

wxRect wxTerminalViewCtrl::GetTerminalRect() const {
  static int kScrollbarWidth{wxNOT_FOUND};
  if (kScrollbarWidth == wxNOT_FOUND) {
    kScrollbarWidth = wxSystemSettings::GetMetric(wxSYS_VSCROLL_X) + 3;
  }

  wxRect r{GetSize()}; // this size is fixed - without or with the scrollbars.
  // The right and bottom focus lines get room of their own, so they do not
  // cover the last column or the footer (see SetFocusedEffect()).
  r.SetWidth(r.GetWidth() - kScrollbarWidth - FocusLineRoom(kRightLine));
  // The terminal grid is between the header and the footer strips.
  const int header = HeaderHeight();
  r.SetY(header);
  r.SetHeight(std::max(0, r.GetHeight() - header - FooterHeight() -
                              FocusLineRoom(kBottomLine)));
  return r;
}

wxSize wxTerminalViewCtrl::GetTerminalSize() const {
  return GetTerminalRect().GetSize();
}

int wxTerminalViewCtrl::StripTextHeight(const Strip &strip) const {
  return strip.font.IsOk() ? strip.fontHeight : m_charH;
}

int wxTerminalViewCtrl::StripHeight(const Strip &strip) const {
  const int text = StripTextHeight(strip);
  if (!strip.present || text <= 0) {
    return 0;
  }
  // One text row, plus a one pixel separator line.
  return text + 1;
}

void wxTerminalViewCtrl::SetStrip(Strip &strip, const wxString &text,
                                  const wxColour &fg, const wxColour &bg,
                                  const wxFont &font) {
  strip.text = text;
  strip.fg = fg;
  strip.bg = bg;
  strip.font = font;
  strip.fontHeight = 0;
  if (strip.font.IsOk()) {
    wxClientDC dc(this);
    dc.SetFont(strip.font);
    strip.fontHeight = dc.GetTextExtent("Xg").GetHeight();
  }
  strip.present = true;
  OnStripChanged();
}

void wxTerminalViewCtrl::ClearStrip(Strip &strip) {
  if (!strip.present) {
    return;
  }
  strip.present = false;
  strip.text.clear();
  strip.font = wxNullFont;
  OnStripChanged();
}

void wxTerminalViewCtrl::OnStripChanged() {
  m_header.layoutValid = false;
  m_footer.layoutValid = false;
  // The number of terminal rows depends on the height of the strips.
  SetTerminalSizeFromClient();
  InvalidateRenderCache();
  RefreshView(true);
}

void wxTerminalViewCtrl::AddHeader(const wxString &text, const wxColour &fg,
                                   const wxColour &bg, const wxFont &font) {
  SetStrip(m_header, text, fg, bg, font);
}

void wxTerminalViewCtrl::RemoveHeader() { ClearStrip(m_header); }

void wxTerminalViewCtrl::AddFooter(const wxString &text, const wxColour &fg,
                                   const wxColour &bg, const wxFont &font) {
  SetStrip(m_footer, text, fg, bg, font);
}

void wxTerminalViewCtrl::RemoveFooter() { ClearStrip(m_footer); }

// How often an indeterminate gauge is pulsed. The OpenGL gauge moves by the
// time that passed, so it can be redrawn often: 120 Hz. The native wxGauge
// does not need it. wxTimer has the resolution of the system timer, so on
// Windows (about 15 ms) the real rate can be lower.
static constexpr int kProgressPulseMs = USE_OPENGL ? 8 : 60;

void wxTerminalViewCtrl::ShowProgressBar(bool show) {
  if (show == m_showProgressBar) {
    return;
  }

  if (show && !m_progress) {
    // The bar is a native gauge above the view, in the sizer of the parent. A
    // book control (wxNotebook, wxAuiNotebook...) is left alone: it lays out
    // its pages itself, and all of them share the parent.
    wxWindow *parent = GetParent();
    wxSizer *sizer = parent ? parent->GetSizer() : nullptr;
    if (!sizer || dynamic_cast<wxBookCtrlBase *>(parent)) {
      return;
    }
    m_progress = new Gauge(parent, wxID_ANY, 100, wxDefaultPosition,
                           wxDefaultSize, wxGA_HORIZONTAL | wxGA_SMOOTH);
    ApplyProgressBarColours();
    // A thin bar, hidden until there is progress to show.
    m_progress->SetMinSize(wxSize(-1, FromDIP(4)));
    m_progress->SetMaxSize(wxSize(-1, FromDIP(4)));
    m_progress->Hide();
    // At the start of the sizer: above the view.
    sizer->Insert(0, m_progress, wxSizerFlags(0).Expand());
    sizer->Layout();
  }

  // The gauge is created once. After that it is only shown or hidden.
  m_showProgressBar = show;
  if (!show && m_progressTimer.IsRunning()) {
    m_progressTimer.Stop();
  }
  UpdateProgressBarVisibility(IsShown());
  OnProgressChanged();
}

void wxTerminalViewCtrl::ApplyProgressBarColours() {
#if USE_OPENGL
  if (!m_progress) {
    return;
  }
  m_progress->SetBackgroundColour(GetProgressBackgroundColour());
  m_progress->SetTrackColour(GetProgressColour());
  m_progress->SetEdgeColour(GetProgressEdgeColour());
#endif
}

void wxTerminalViewCtrl::SetProgressColour(const wxColour &colour) {
  m_progressColour = colour;
  ApplyProgressBarColours();
}

wxColour wxTerminalViewCtrl::GetProgressColour() const {
  return m_progressColour.IsOk() ? m_progressColour : m_core.GetTheme().green;
}

void wxTerminalViewCtrl::SetProgressEdgeColour(const wxColour &colour) {
  m_progressEdgeColour = colour;
  ApplyProgressBarColours();
}

wxColour wxTerminalViewCtrl::GetProgressEdgeColour() const {
  return m_progressEdgeColour.IsOk() ? m_progressEdgeColour
                                     : m_core.GetTheme().yellow;
}

void wxTerminalViewCtrl::SetProgressBackgroundColour(const wxColour &colour) {
  m_progressBgColour = colour;
  ApplyProgressBarColours();
}

wxColour wxTerminalViewCtrl::GetProgressBackgroundColour() const {
  // The background of the theme, so the gauge fits a light and a dark theme.
  return m_progressBgColour.IsOk() ? m_progressBgColour : m_core.GetTheme().bg;
}

void wxTerminalViewCtrl::UpdateProgressBarVisibility(bool viewShown) {
  // A hidden gauge takes no room in the sizer, so the terminal gets the space
  // back when there is no progress.
  wxTerminalProgressState state;
  int value;
  GetEffectiveProgress(state, value);
  const bool visible = m_showProgressBar && viewShown &&
                       state != wxTerminalProgressState::Hidden;
  if (!m_progress || m_progress->IsShown() == visible) {
    return;
  }
  m_progress->Show(visible);
  GetParent()->SendSizeEvent();
  if (visible) {
    // Paint it now, with its new size. A gauge that was hidden has not been
    // painted yet, and nothing else asks for it.
    m_progress->Refresh(false);
    m_progress->Update();
  }
}

void wxTerminalViewCtrl::OnShow(wxShowEvent &event) {
  event.Skip();
  UpdateProgressBarVisibility(event.IsShown());
}

void wxTerminalViewCtrl::DestroyProgressBar() {
  if (m_progressTimer.IsRunning()) {
    m_progressTimer.Stop();
  }
  if (!m_progress) {
    return;
  }
  // The gauge belongs to the parent, which may outlive this view.
  wxWindow *parent = m_progress->GetParent();
  if (wxSizer *sizer = m_progress->GetContainingSizer()) {
    sizer->Detach(m_progress);
  }
  m_progress->Destroy();
  m_progress = nullptr;
  if (parent && !parent->IsBeingDeleted()) {
    parent->Layout();
  }
}

void wxTerminalViewCtrl::GetEffectiveProgress(wxTerminalProgressState &state,
                                              int &value) const {
  state = m_progressState;
  value = m_progressValue;
  if (state != wxTerminalProgressState::Hidden) {
    return; // OSC 9;4
  }
  // OSC 7501: a working program without a percent is indeterminate. A blocked
  // program shows its percent, or an empty bar.
  const auto &status = m_programStatus;
  if (status.state == wxTerminalProgramState::Working) {
    state = status.progress < 0 ? wxTerminalProgressState::Indeterminate
                                : wxTerminalProgressState::Normal;
    value = std::max(status.progress, 0);
  } else if (status.state == wxTerminalProgramState::Blocked) {
    state = wxTerminalProgressState::Warning;
    value = std::max(status.progress, 0);
  }
}

void wxTerminalViewCtrl::OnProgressChanged() {
  if (!m_progress || !m_showProgressBar) {
    return;
  }
  wxTerminalProgressState state;
  int value;
  GetEffectiveProgress(state, value);
  // Show the gauge while there is progress, hide it when there is none.
  UpdateProgressBarVisibility(IsShown());
  if (state == wxTerminalProgressState::Indeterminate) {
    // Some ports move the gauge one step for each call.
    m_progress->Pulse();
    if (!m_progressTimer.IsRunning()) {
      m_progressTimer.Start(kProgressPulseMs);
    }
    return;
  }
  if (m_progressTimer.IsRunning()) {
    m_progressTimer.Stop();
  }
  m_progress->SetValue(
      state == wxTerminalProgressState::Hidden ? 0 : std::clamp(value, 0, 100));
}

void wxTerminalViewCtrl::OnProgressTimer(wxTimerEvent &) {
  if (m_progress) {
    m_progress->Pulse();
  }
}

const std::vector<wxTerminalViewCtrl::StripGlyph> &
wxTerminalViewCtrl::LayoutStrip(const Strip &strip) const {
  const int width = GetTerminalRect().GetWidth();
  if (strip.layoutValid && strip.layoutWidth == width &&
      strip.layoutCharW == m_charW) {
    return strip.layout;
  }
  strip.layout.clear();
  strip.layoutValid = true;
  strip.layoutWidth = width;
  strip.layoutCharW = m_charW;
  if (!strip.present || m_charW <= 0) {
    return strip.layout;
  }

  // With the terminal font the text sits on the cell grid, one cell from the
  // left edge. With another font the characters keep their own width.
  const bool customFont = strip.font.IsOk();
  wxClientDC dc(const_cast<wxTerminalViewCtrl *>(this));
  if (customFont) {
    dc.SetFont(strip.font);
  }
  int x = m_charW;
  for (size_t i = 0; i < strip.text.length(); ++i) {
    char32_t ch = static_cast<char32_t>(strip.text[i].GetValue());
    // Where wxString is UTF-16 (Windows) a character above U+FFFF is a
    // surrogate pair: join it into one code point.
    if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < strip.text.length()) {
      const char32_t low = static_cast<char32_t>(strip.text[i + 1].GetValue());
      if (low >= 0xDC00 && low <= 0xDFFF) {
        ch = 0x10000 + ((ch - 0xD800) << 10) + (low - 0xDC00);
        ++i;
      }
    }
    // Keep it on one line: control characters are shown as a space.
    const char32_t shown = ch < 0x20 || ch == 0x7f ? U' ' : ch;
    int cols = static_cast<int>(tsm_ucs4_get_width(shown));
    if (cols <= 0) {
      continue; // combining or zero-width: no cell of its own
    }
    // The emoji selector VS16 makes a symbol an emoji, which is two columns
    // wide (the terminal does the same).
    if (cols == 1 && i + 1 < strip.text.length() &&
        strip.text[i + 1].GetValue() == 0xFE0F &&
        terminal::IsEmojiGlyph(shown)) {
      cols = 2;
    }
    int w = cols * m_charW;
    if (customFont) {
      w = dc.GetTextExtent(wxString(wxUniChar(shown))).GetWidth();
    }
    if (x + w > width) {
      break;
    }
    strip.layout.push_back({shown, x, w, cols > 1});
    x += w;
  }
  return strip.layout;
}

void wxTerminalViewCtrl::GetStripColours(const Strip &strip, wxColour &bg,
                                         wxColour &fg,
                                         wxColour &separator) const {
  const auto &theme = m_core.GetTheme();
  auto blend = [](const wxColour &a, const wxColour &b, int percent) {
    auto mix = [percent](int x, int y) { return x + (y - x) * percent / 100; };
    return wxColour(mix(a.Red(), b.Red()), mix(a.Green(), b.Green()),
                    mix(a.Blue(), b.Blue()));
  };
  fg = strip.fg.IsOk() ? strip.fg : theme.fg;
  bg = strip.bg.IsOk() ? strip.bg : blend(theme.bg, theme.fg, 12);
  separator = blend(bg, fg, 35);
}

wxTerminalViewCtrl::StripRects
wxTerminalViewCtrl::GetStripRects(const Strip &strip, bool footer) const {
  const int height = StripHeight(strip);
  const int textH = StripTextHeight(strip);
  const int width = GetClientSize().GetWidth();
  // The separator is on the side of the terminal grid: below the header, above
  // the footer.
  // The footer is above the room of the bottom focus line.
  const int top =
      footer ? GetClientSize().GetHeight() - height - FocusLineRoom(kBottomLine)
             : 0;
  StripRects r;
  r.text = wxRect(0, footer ? top + (height - textH) : top, width, textH);
  r.separator = wxRect(0, footer ? top : top + textH, width, height - textH);
  return r;
}

void wxTerminalViewCtrl::DrawStrip(wxDC &dc, const Strip &strip, bool footer) {
  if (StripHeight(strip) == 0) {
    return;
  }
  wxColour bg, fg, separator;
  GetStripColours(strip, bg, fg, separator);
  const StripRects rects = GetStripRects(strip, footer);

  dc.SetPen(*wxTRANSPARENT_PEN);
  dc.SetBrush(wxBrush(bg));
  dc.DrawRectangle(rects.text);
  dc.SetBrush(wxBrush(separator));
  dc.DrawRectangle(rects.separator);

  dc.SetFont(strip.font.IsOk() ? strip.font : m_defaultFont);
  dc.SetTextForeground(fg);
  dc.SetBackgroundMode(wxBRUSHSTYLE_TRANSPARENT);
  for (const auto &glyph : LayoutStrip(strip)) {
    if (glyph.ch == U' ') {
      continue;
    }
    // Centre the glyph in the box it covers, like the cells of a row.
    const wxString text(wxUniChar(glyph.ch));
    const wxRect box{glyph.x, rects.text.y, glyph.w, rects.text.height};
#ifdef __WXMSW__
    // A wide emoji is drawn in colour with Direct2D, as in the terminal rows.
    if (glyph.wide && terminal::IsEmojiGlyph(glyph.ch) &&
        m_fallbackFont.IsOk()) {
      if (auto *memDc = dynamic_cast<wxMemoryDC *>(&dc)) {
        if (terminal::DrawColourGlyphD2D(*memDc, text, m_fallbackFont, fg,
                                         box)) {
          continue;
        }
      }
    }
#endif
    wxRect textRect{wxPoint{0, 0}, dc.GetTextExtent(text)};
    textRect = textRect.CentreIn(box);
    dc.DrawText(text, textRect.GetLeft(), textRect.GetTop());
  }
}

std::optional<wxString> wxTerminalViewCtrl::MouseSelectionToString() const {
  if (!m_mouseSelection.HasSelection()) {
    return std::nullopt;
  }

  // Get the selected text using absolute buffer coordinates
  wxString selection;
  wxPoint s, e;
  m_mouseSelection.GetAbsNormalized(s, e);
  int totalLines = static_cast<int>(m_core.TotalLines());
  int cols = static_cast<int>(m_core.Cols());
  for (int absY = s.y; absY <= e.y && absY < totalLines; ++absY) {
    const auto row = m_core.GetBufferRowCopy(absY);
    int rowSize = static_cast<int>(row.size());
    if (rowSize == 0) {
      if (absY != e.y) {
        selection += "\n";
      }
      continue;
    }
    int startCol = std::clamp((absY == s.y) ? s.x : 0, 0, rowSize - 1);
    int endCol = std::clamp((absY == e.y) ? e.x : cols - 1, 0, rowSize - 1);
    wxString line;
    for (int x = startCol; x <= endCol; ++x) {
      if (row[x].width == 0) {
        continue;
      }
      line += wxUniChar(row[x].ch);
    }
    // A line whose last cell (at terminal width) is non-space was likely
    // soft-wrapped rather than ended by a hard newline.
    bool softWrapped = (endCol == cols - 1 && row[cols - 1].ch != U' ');
    line.Trim();
    selection += line;
    if (absY != e.y && !softWrapped) {
      selection += "\n";
    }
  }
  return selection;
}

void wxTerminalViewCtrl::Feed(const std::string &data) {
  if (m_outputCallback) {
    m_outputCallback(data);
  }
  // PutData keeps the viewport pinned: it follows the bottom when the user
  // is there, and keeps scrolled-back content in place otherwise.
  m_core.PutData(data);
  RefreshView();
}

wxSize wxTerminalViewCtrl::GridSizeFromClient() const {
  if (m_charH == 0 || m_charW == 0) {
    return {};
  }
  const wxSize sz = GetTerminalSize();
  return {std::max(1, sz.GetWidth() / m_charW),
          std::max(1, sz.GetHeight() / m_charH)};
}

void wxTerminalViewCtrl::SetTerminalSizeFromClient() {
  if (m_charW > 0 && m_charH > 0)
    m_core.SetCellSize(m_charW, m_charH);
  // While the user drags the border of the window, keep the size: every step
  // would resize the PTY, and the program gets a resize signal for each one.
  // Some clients do not survive a burst of them: the ssh of Windows quits
  // with "poll: No error". The view shows the new size meanwhile (see
  // PaintResizeOverlay()), and OnResizeEndTimer() resizes once at the end.
  if (m_liveResize) {
    return;
  }
  // A view that is not laid out (it is hidden) has no size to give: the
  // program keeps the size it has, and gets the real one when the view is
  // shown. A resize to one column would make the shell redraw its prompt in
  // that column.
  if (!HasLayoutSize()) {
    return;
  }
  const wxSize grid = GridSizeFromClient();
  const std::size_t cols = static_cast<std::size_t>(grid.GetWidth());
  const std::size_t rows = static_cast<std::size_t>(grid.GetHeight());

  if (cols == m_core.Cols() && rows == m_core.Rows())
    return;

  TLOG_IF_DEBUG {
    TLOG_DEBUG() << "Resize: " << cols << "x" << rows << " (charW=" << m_charW
                 << " charH=" << m_charH << ")" << std::endl;
  }
  m_core.SetViewportSize(rows, cols);
  ResizePty();
}

void wxTerminalViewCtrl::ResizePty() {
  if (!m_backend)
    return;
  const int cols = static_cast<int>(m_core.Cols());
  const int rows = static_cast<int>(m_core.Rows());
  m_backend->Resize(cols, rows, cols * m_charW, rows * m_charH);
}

void wxTerminalViewCtrl::StartProcess(
    const wxString &command,
    const std::optional<EnvironmentList> &environment) {
  if (m_backend)
    return;
  m_backend = terminal::PtyBackend::Create(this);
  m_shell_command = command;
  m_environment = environment;

  TLOG_DEBUG() << "Starting shell with command: " << command << std::endl;
  bool ok =
      m_backend &&
      m_backend->Start(m_shell_command.ToStdString(wxConvUTF8), m_environment,
                       m_workingDirectory, [this](const std::string &out) {
                         bool wasEmpty = false;
                         {
                           std::unique_lock lk{m_feedMutex};
                           // Back-pressure: wait while the GUI is behind.
                           m_feedSpace.wait(lk, [this]() {
                             return m_feedBuffer.size() - m_feedReadPos <
                                        kMaxFeedBufferBytes ||
                                    m_feedShuttingDown.load();
                           });
                           if (m_feedShuttingDown.load()) {
                             return;
                           }
                           wasEmpty = m_feedBuffer.size() == m_feedReadPos;
                           m_feedBuffer.append(out);
                         }
                         // The callback runs on the PTY I/O thread; wxTimer
                         // must only be touched from the GUI thread, so hop
                         // over via CallAfter. Only an empty buffer needs a
                         // wake: otherwise the timer runs, or the tick that
                         // emptied it is still to return and the wake that
                         // follows sees the timer stopped.
                         if (wasEmpty) {
                           CallAfter(&wxTerminalViewCtrl::WakeFeedTimer);
                         }
                       });

  if (ok && m_core.Cols() > 0 && m_core.Rows() > 0) {
    ResizePty();
  }
  m_backendReady = true;

  // The feed timer is started on demand by WakeFeedTimer when the PTY callback
  // delivers data, and stops itself once m_feedBuffer drains, so an idle shell
  // produces no timer wakeups.

  // Process queue
  CallAfter([this]() {
    for (const wxString &command : m_pendingCommands) {
      SendCommand(command);
    }
    m_pendingCommands.clear();
  });
}

void wxTerminalViewCtrl::SendInput(const std::string &text) {
  if (m_backend) {
    m_backend->Write(text);
  }
}

// Helper methods for sending special characters
void wxTerminalViewCtrl::SendCtrlC() {
#if defined(__WXGTK__) || defined(__WXMSW__)
  if (HasActiveSelection()) {
    Copy();
    return;
  }
#endif
  if (m_backend) {
    m_backend->SendBreak();
  }
}

void wxTerminalViewCtrl::SendEnter() { SendInput("\r"); }

void wxTerminalViewCtrl::SendTab() { SendInput("\t"); }

void wxTerminalViewCtrl::SendEscape() { SendInput("\x1b"); }

void wxTerminalViewCtrl::SendBackspace() { SendInput("\x7f"); }

// Cursor, Home and End keys have two encodings: the normal CSI form
// (ESC [ A) and the SS3 "application" form (ESC O A). Full-screen
// applications that enable DECCKM (ESC[?1h) -- vi, less, emacs -- bind the
// SS3 form, so sending CSI leaves their arrow keys dead. Pick the encoding
// the application asked for.
//
// A modified key (Shift/Alt/Ctrl) uses the xterm form ESC [ 1 ; <mod> <final>,
// with <mod> = 1 + Shift(1) + Alt(2) + Ctrl(4). This form is the same whether
// or not DECCKM is set. Applications such as Claude Code rely on it to tell
// Shift+Up from Up.
void wxTerminalViewCtrl::SendCursorKey(char final, int mod) {
  if (mod > 1) {
    SendInput("\x1b[1;" + std::to_string(mod) + std::string(1, final));
    return;
  }
  char seq[4] = {'\x1b', m_core.IsCursorKeyMode() ? 'O' : '[', final, '\0'};
  SendInput(seq);
}

// Keys of the form ESC [ <code> ~ take the modifier as ESC [ <code> ; <mod> ~.
void wxTerminalViewCtrl::SendTildeKey(int code, int mod) {
  std::string seq = "\x1b[" + std::to_string(code);
  if (mod > 1) {
    seq += ";" + std::to_string(mod);
  }
  seq += "~";
  SendInput(seq);
}

void wxTerminalViewCtrl::SendArrowUp(int mod) { SendCursorKey('A', mod); }

void wxTerminalViewCtrl::SendArrowDown(int mod) { SendCursorKey('B', mod); }

void wxTerminalViewCtrl::SendArrowRight(int mod) { SendCursorKey('C', mod); }

void wxTerminalViewCtrl::SendArrowLeft(int mod) { SendCursorKey('D', mod); }

void wxTerminalViewCtrl::SendHome(int mod) { SendCursorKey('H', mod); }

void wxTerminalViewCtrl::SendEnd(int mod) { SendCursorKey('F', mod); }

void wxTerminalViewCtrl::SendDelete(int mod) { SendTildeKey(3, mod); }

void wxTerminalViewCtrl::SendInsert(int mod) { SendTildeKey(2, mod); }

void wxTerminalViewCtrl::SendPageUp(int mod) { SendTildeKey(5, mod); }

void wxTerminalViewCtrl::SendPageDown(int mod) { SendTildeKey(6, mod); }

void wxTerminalViewCtrl::SendCtrlR() {
  if (IsCmdShell()) {
    // send F8
    SendInput("\x1B[19~");
    return;
  }

  // PowerShell & UNIX like terminals
  SendInput("\x12");
}

void wxTerminalViewCtrl::SendCtrlU() {

  if (!IsUnixKeyboardMode()) {
    // Windows style "Ctrl-U" for CMD / PS
    SendEscape();
    return;
  }
  SendInput("\x15");
}

void wxTerminalViewCtrl::SendCtrlL() {
  m_mouseSelection.Clear();
  m_userSelection.Clear();
  if (!IsUnixKeyboardMode()) {
    // Windows style "Ctrl-L" for CMD / PS
    TLOG_DEBUG() << "Sending Windows 'cls' command" << std::endl;
    SendCtrlC();
    if (IsCmdShell()) {
      // Fix the terminal state from any unwanted state by sending a dummy
      // command.
      SendCommand("whoami");
    }
    SendCommand("cls");
    return;
  }
  SendInput("\x0c");
}

void wxTerminalViewCtrl::SendCtrlD() {
  if (!IsUnixKeyboardMode()) {
    TLOG_DEBUG() << "Logout using 'exit'" << std::endl;
    SendCtrlC();
    SendCommand("exit");
    return;
  }
  SendInput("\x04");
}

void wxTerminalViewCtrl::SendCtrlW() {
  if (!IsUnixKeyboardMode()) {
    SendInput("\x08"); // Ctrl-BACKSPACE
    return;
  }
  SendInput("\x17");
}

void wxTerminalViewCtrl::SendCtrlZ() { SendInput("\x1a"); }

void wxTerminalViewCtrl::SendCtrlK() {
  if (!IsUnixKeyboardMode()) {
    // Windows shells typically use a command-line kill behavior via Escape.
    SendEscape();
    return;
  }
  SendInput("\x0b");
}

void wxTerminalViewCtrl::SendCtrlA() {
  if (!IsUnixKeyboardMode()) {
    // Windows shells often interpret Ctrl-A as Select All rather than
    // beginning-of-line editing.
    SendHome();
    return;
  }
  SendInput("\x01");
}

void wxTerminalViewCtrl::SendCtrlE() {
  if (!IsUnixKeyboardMode()) {
    // No special Windows equivalent; fall back to the raw control code.
    SendEnd();
    return;
  }
  SendInput("\x05");
}

void wxTerminalViewCtrl::SendAltB() {
  if (!IsUnixKeyboardMode()) {
    // Use a common readline-style escape sequence only when supported.
    SendInput("\x1b"
              "b");
    return;
  }
  SendInput("\x1b"
            "b");
}

void wxTerminalViewCtrl::SendAltF() {
  if (!IsUnixKeyboardMode()) {
    // Use a common readline-style escape sequence only when supported.
    SendInput("\x1b"
              "f");
    return;
  }
  SendInput("\x1b"
            "f");
}

wxString wxTerminalViewCtrl::GetText(std::size_t from,
                                     std::size_t count) const {
  return m_core.Flatten(from, count);
}

std::size_t wxTerminalViewCtrl::GetFirstVisibleLine() const {
  return m_core.ViewStart();
}

std::size_t wxTerminalViewCtrl::GetLinesOnScreen() const {
  return m_core.Rows();
}

std::size_t wxTerminalViewCtrl::GetLastLine() const {
  const std::size_t total = m_core.TotalLines();
  return total > 0 ? total - 1 : 0;
}

void wxTerminalViewCtrl::SetTheme(const wxTerminalTheme &theme) {
  m_core.SetTheme(theme);
  std::erase_if(m_imageBitmaps, [](const auto &entry) {
    const auto image = entry.second.image.lock();
    return !image || image->format <= 16;
  });
#if USE_OPENGL
  m_glRenderer.InvalidateIndexedImages();
#endif
  InvalidateRenderCache();
  ApplyProgressBarColours();
  UpdateFontCache();
  m_charH = m_charW = 0; // This needs to be recalculated based on the new font.
  RefreshView();
  PostSizeEvent();
}

const wxTerminalTheme &wxTerminalViewCtrl::GetTheme() const {
  return m_core.GetTheme();
}

void wxTerminalViewCtrl::ScrollToLastLine() {
  if (m_core.ViewStart() == m_core.ShellStart()) {
    return;
  }
  m_core.SetViewStart(m_core.ShellStart());
  RefreshView();
}

std::size_t wxTerminalViewCtrl::GetLineCount() const {
  return m_core.TotalLines();
}

void wxTerminalViewCtrl::SetBufferSize(std::size_t maxLines) {
  m_core.SetMaxLines(maxLines);
}

std::size_t wxTerminalViewCtrl::GetBufferSize() const {
  return m_core.MaxLines();
}

void wxTerminalViewCtrl::CenterLine(std::size_t line) {
  std::size_t half = m_core.Rows() / 2;
  std::size_t vs = (line > half) ? line - half : 0;
  m_core.SetViewStart(vs);
  RefreshView();
}

wxString wxTerminalViewCtrl::GetViewLine(std::size_t line) const {
  auto abs_line = m_core.ViewStart() + line;
  return GetLine(abs_line);
}

wxString wxTerminalViewCtrl::GetLine(std::size_t line) const {
  wxString row = m_core.GetBufferRowCopyString(line);
  row.Trim();
  return row;
}

void wxTerminalViewCtrl::SetUserSelection(std::size_t row, std::size_t col,
                                          std::size_t count) {
  if (row >= m_core.TotalLines() || col >= m_core.Cols() || count == 0) {
    ClearUserSelection();
    return;
  }
  std::size_t endCol = std::min(col + count, m_core.Cols());
  m_userSelection = {
      .row = row,
      .col = col,
      .endCol = endCol,
      .active = true,
  };
  RefreshView();
}

void wxTerminalViewCtrl::ClearUserSelection() {
  m_userSelection.Clear();
  RefreshView();
  TLOG_IF_DEBUG { TLOG_DEBUG() << "User selection is cleared" << std::endl; }
}

void wxTerminalViewCtrl::ClearMouseSelection() {
  m_mouseSelection.Clear();
  m_isDragging = false;
  RefreshView();
}

bool wxTerminalViewCtrl::HasActiveSelection() const {
  return m_mouseSelection.HasSelection();
}

std::optional<wxPoint>
wxTerminalViewCtrl::PointToCell(const wxPoint &pt) const {
  // The grid starts below the header: a point over the header (or over the
  // footer) is not a cell.
  const int y = pt.y - HeaderHeight();
  if (m_charW <= 0 || m_charH <= 0 || pt.x < 0 || y < 0 ||
      pt.y >= GetClientSize().GetHeight() - FooterHeight()) {
    return std::nullopt;
  }
  return wxPoint{pt.x / m_charW, y / m_charH};
}

void wxTerminalViewCtrl::UpdateFontCache() {
  m_defaultFont = m_core.GetTheme().font;
  m_defaultFontBold = m_defaultFont;
  m_defaultFontBold.MakeBold();

  m_defaultFontUnderlined = m_defaultFont;
  m_defaultFontUnderlined.MakeUnderlined();

  m_defaultFontBoldUnderlined = m_defaultFont;
  m_defaultFontBoldUnderlined.MakeBold();
  m_defaultFontBoldUnderlined.MakeUnderlined();

#ifdef __WXMSW__
  m_fallbackFont =
      wxFont(m_defaultFont.GetPointSize(), wxFONTFAMILY_DEFAULT,
             wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL, false, "Segoe UI Emoji");
#elif defined(__WXGTK__)
  m_fallbackFont = wxFont(m_defaultFont.GetPointSize(), wxFONTFAMILY_DEFAULT,
                          wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL, false,
                          "Noto Color Emoji");
#else
  m_fallbackFont = m_defaultFont;
#endif

  // Fonts changed: every row must be repainted.
  InvalidateRenderCache();
#if USE_OPENGL
  // Force the glyph atlas to be flushed and re-rasterized with the new fonts
  // on the next GL paint, even if the cell size happens to be unchanged.
  m_glAtlasCharW = m_glAtlasCharH = -1;
#endif
}

void wxTerminalViewCtrl::DebugDumpViewArea(TerminalLogLevel log_level,
                                           int viewLine) {
  TLOG_IF(log_level) {
    auto viewArea = m_core.GetViewArea();
    size_t row_num{0};
    for (const auto &row : viewArea) {
      if (viewLine != -1 && viewLine != static_cast<int>(row_num)) {
        row_num++;
        continue;
      }
      std::string line;
      line.reserve(row->size());
      for (const auto &cell : *row) {
        if (cell.IsEmpty()) {
          line.append(1, '_');
        } else {
          line += wxString(wxUniChar(cell.ch)).ToUTF8();
        }
      }
      wxString line_utf8 = wxString::FromUTF8(line);
      TLOG(log_level) << wxString::Format("%03d", row_num) << line_utf8
                      << std::endl;
      row_num++;
    }
  }
}

wxColour
wxTerminalViewCtrl::GetColourFromTheme(std::optional<terminal::ColourSpec> spec,
                                       bool foreground) const {
  const auto &theme = m_core.GetTheme();
  if (!spec.has_value() || spec->kind == ColourSpec::Kind::Default)
    return foreground ? theme.fg : theme.bg;
  switch (spec->kind) {
  case ColourSpec::Kind::Ansi:
    return terminal::ToColour(
        theme.GetAnsiColor(spec->ansi.index, spec->ansi.bright));
  case ColourSpec::Kind::Palette256:
    return terminal::ToColour(theme.Get256Color(spec->paletteIndex));
  case ColourSpec::Kind::TrueColor:
    return terminal::ToColour(spec->rgb);
  case ColourSpec::Kind::Default:
    return foreground ? theme.fg : theme.bg;
  }
  return foreground ? theme.fg : theme.bg;
}

wxTerminalViewCtrl::PrepareRowForDrawingResult
wxTerminalViewCtrl::PrepareRowForDrawing(const std::vector<terminal::Cell> &row,
                                         int rowIdx) {
  const auto &theme = m_core.GetTheme();
  // Build a list of cells with their attributes, skipping truly empty ones
  wxTerminalViewCtrl::PrepareRowForDrawingResult result;
  std::vector<CellInfo> &cells = result.cells;
  cells.reserve(row.size());

  // Collect drawable cells
  for (int colIdx = 0; colIdx < static_cast<int>(row.size()); ++colIdx) {
    const auto &cell = row[colIdx];

    if (result.is_ascii_safe) {
      result.is_ascii_safe = IsUnicodeSingleCellSafe(cell.ch);
    }

    // A wide character (or its filler) only draws correctly on the cell grid:
    // its glyph spans more than one column while its text is one character.
    if (cell.width != 1) {
      result.row_has_wide = true;
    }

    // Check if cell is selected
    bool isApiSelected = false;
    if (m_userSelection.active) {
      std::size_t absRow = m_core.ViewStart() + rowIdx;
      isApiSelected =
          (absRow == m_userSelection.row &&
           static_cast<std::size_t>(colIdx) >= m_userSelection.col &&
           static_cast<std::size_t>(colIdx) < m_userSelection.endCol);
    }

    bool isMouseSelected = m_mouseSelection.Contains(colIdx, rowIdx);

    if (!result.row_has_selection) {
      result.row_has_selection = isMouseSelected || isApiSelected;
    }

    // Skip empty cells unless they are selected
    if (cell.IsEmpty() && !isApiSelected && !isMouseSelected) {
      continue;
    }

    // Determine colors
    wxColour bgColor = GetColourFromTheme(
        cell.colours ? cell.colours->bg : std::nullopt, false);
    wxColour fgColor = GetColourFromTheme(
        cell.colours ? cell.colours->fg : std::nullopt, true);

    if (cell.IsReverse()) {
      std::swap(bgColor, fgColor);
    }

    // Faint text (SGR 2): blend the foreground toward the background.
    if (cell.IsDim()) {
      constexpr int kFgPercent = 60;
      auto mix = [](unsigned char f, unsigned char b) {
        return static_cast<unsigned char>(
            (f * kFgPercent + b * (100 - kFgPercent)) / 100);
      };
      fgColor = wxColour(mix(fgColor.Red(), bgColor.Red()),
                         mix(fgColor.Green(), bgColor.Green()),
                         mix(fgColor.Blue(), bgColor.Blue()));
    }

    CellInfo info;
    info.colIdx = colIdx;
    info.ch = cell.ch;
    info.cellWidth = cell.width;
    if (isMouseSelected) {
      info.attrs.bgColor = theme.selectionBg;
      info.attrs.fgColor = theme.selectionFg;
    } else if (isApiSelected) {
      info.attrs.bgColor = theme.highlightBg;
      info.attrs.fgColor = theme.highlightFg;
    } else {
      info.attrs.bgColor = bgColor;
      info.attrs.fgColor = fgColor;
    }
    info.attrs.bold = cell.IsBold();
    info.attrs.underline = cell.IsUnderlined();
    info.attrs.isClicked = cell.IsClicked();
    info.attrs.isMouseSelected = isMouseSelected;
    info.attrs.isApiSelected = isApiSelected;
    info.attrs.defaultBackground =
        !isMouseSelected && !isApiSelected &&
        (cell.IsReverse() ? bgColor == theme.bg
                          : !cell.colours || !cell.colours->bg.has_value());
    cells.emplace_back(std::move(info));
  }
  return result;
}

bool wxTerminalViewCtrl::IsUnicodeSingleCellSafe(char32_t ch) const {
  if (ch >= 0x20 && ch <= 0x7e) {
    return true;
  }

  if (ch < 0x80) {
    return false;
  }

  // Reject control characters and combining marks.
  if ((ch >= 0x00 && ch < 0x20) || ch == 0x7f) {
    return false;
  }

  // Reject common zero-width / combining / joiner code points.
  switch (ch) {
  case 0x0300: // Combining Grave Accent
  case 0x0301:
  case 0x0302:
  case 0x0303:
  case 0x0304:
  case 0x0308:
  case 0x030A:
  case 0x0327:
  case 0x200C: // ZWNJ
  case 0x200D: // ZWJ
  case 0xFE0E: // Variation Selector-15
  case 0xFE0F: // Variation Selector-16
    return false;
  default:
    break;
  }

  // Reject common wide/full-width blocks that usually span more than one cell.
  if ((ch >= 0x1100 && ch <= 0x115F) || (ch >= 0x2329 && ch <= 0x232A) ||
      (ch >= 0x2E80 && ch <= 0xA4CF) || (ch >= 0xAC00 && ch <= 0xD7A3) ||
      (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0xFE10 && ch <= 0xFE19) ||
      (ch >= 0xFE30 && ch <= 0xFE6F) || (ch >= 0xFF00 && ch <= 0xFF60) ||
      (ch >= 0xFFE0 && ch <= 0xFFE6)) {
    return false;
  }

  // A conservative whitelist of single-cell Unicode blocks that are typically
  // safe to render as one terminal cell.
  if ((ch >= 0x00A0 && ch <= 0x024F) || // Latin-1 supplement + extended Latin
      (ch >= 0x0370 && ch <= 0x052F) || // Greek, Cyrillic, Armenian
      (ch >= 0x2000 && ch <= 0x206F) || // General punctuation
      (ch >= 0x2100 && ch <= 0x214F) || // Letterlike symbols
      (ch >= 0x2150 && ch <= 0x218F) || // Number forms
      (ch >= 0x2200 && ch <= 0x22FF) || // Mathematical operators
      (ch >= 0x2300 && ch <= 0x231F) || // Misc technical
      (ch >= 0x25A0 && ch <= 0x25FF) || // Geometric shapes
      (ch >= 0x2600 && ch <= 0x26FF) || // Misc symbols
      (ch >= 0x2700 && ch <= 0x27BF) || // Dingbats
      (ch >= 0x2B00 && ch <= 0x2BFF) || // Arrows and symbols
      (ch >= 0x3000 && ch <= 0x303F) || // CJK symbols/punctuation
      (ch >= 0x3040 && ch <= 0x30FF) || // Hiragana/Katakana
      (ch >= 0x31F0 && ch <= 0x31FF) || // Katakana phonetic extensions
      (ch >= 0x3400 && ch <= 0x4DBF) || // CJK extension A`
      (ch >= 0x4E00 && ch <= 0x9FFF) || // CJK unified ideographs
      (ch >= 0xA960 && ch <= 0xA97F) || // Hangul Jamo extended-A
      (ch >= 0xAC00 && ch <= 0xD7AF) || // Hangul syllables
      (ch >= 0xF000 && ch <= 0xF8FF)) { // Private use area
    return true;
  }

  return false;
}

void wxTerminalViewCtrl::PrepareDcForTextDrawing(
    wxDC &dc, const wxTerminalViewCtrl::CellInfo &cell) {
  if (cell.IsOk()) {
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(cell.attrs.bgColor));
    dc.SetFont(GetCachedFont(cell.attrs.bold,
                             cell.attrs.underline || cell.attrs.isClicked));
    dc.SetTextForeground(cell.attrs.fgColor);
  } else {
    // Use theme colours
    const auto &theme = m_core.GetTheme();
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(theme.bg);
    dc.SetFont(m_defaultFont);
    dc.SetTextForeground(theme.fg);
  }
}

void wxTerminalViewCtrl::RenderMonotonicRow(
    wxDC &dc, int y, int rowIdx,
    const std::vector<wxTerminalViewCtrl::CellInfo> &cells,
    PaintCounters &counters) {
  if (cells.empty()) {
    return;
  }
  wxString text;
  int expected_length = cells.back().colIdx - cells.front().colIdx + 1;
  text.reserve(expected_length);

  // Build text, filling gaps with spaces
  int current_col = cells[0].colIdx;
  for (const auto &cell : cells) {
    // Fill any gaps before this cell with spaces
    while (current_col < cell.colIdx) {
      text.Append(' ');
      current_col++;
    }
    // Add the actual cell character
    text.Append(wxUniChar(cell.ch));
    current_col++;
  }

  // Calculate bounding rectangle for entire row of cells
  int x_start = cells.front().colIdx * m_charW;
  int x_end = (cells.back().colIdx + 1) * m_charW;
  int width = x_end - x_start;

  // Set DC state once for entire row
  PrepareDcForTextDrawing(dc, cells[0]);
  dc.DrawRectangle(x_start, y, width, m_charH);
  counters.draw_rectangle_++;

  dc.DrawText(text, x_start, y);
  counters.draw_text_++;
  counters.grouped_rows_++;
  counters.full_row_draws_++;
}

void wxTerminalViewCtrl::RenderRowWithGrouping(
    wxDC &dc, int y, int rowIdx, const std::vector<terminal::Cell> &row,
    PaintCounters &counters) {

  auto result = PrepareRowForDrawing(row, rowIdx);
  auto &cells = result.cells;
  if (cells.empty()) {
    return;
  }

  bool isCursorLine = m_core.Cursor().y == rowIdx;
  if (isCursorLine // Never group the cursor line
                   //      || !result.is_ascii_safe    // Found at least 1 cell
                   //      with non safe ascii
      || result.row_has_selection // Found at least 1 cell which is "selected"
      || result.row_has_wide      // Wide chars must stay on the cell grid
  ) {
    return RenderRowNoGrouping(dc, y, rowIdx, row, counters);
  }

  // Fast path: Check if all cells have identical attributes
  // This is common for blank lines, homogeneous backgrounds, etc.
  if (cells.size() > 1) {
    bool all_same_attrs = true;
    const CellAttributes &first_attrs = cells[0].attrs;

    for (size_t i = 1; i < cells.size(); ++i) {
      if (!cells[i].HasSameAttributes(cells[0])) {
        all_same_attrs = false;
        break;
      }
    }

    if (all_same_attrs) {
      // Fast path
      RenderMonotonicRow(dc, y, rowIdx, cells, counters);
      return;
    }
  }

  // Standard path: Group cells with same attributes
  counters.grouped_rows_++;
  std::vector<CellInfo> complete_list;
  complete_list.reserve(cells.back().colIdx + 1);
  complete_list.resize(cells.back().colIdx + 1);

  for (const auto &c : cells) {
    complete_list[c.colIdx] = c;
  }

  auto DrawChunk = [this](wxDC &dc, int y, const wxString &text,
                          const CellInfo &cell, int xx,
                          PaintCounters &counters) -> int {
    // Draw the content.
    PrepareDcForTextDrawing(dc, cell);
    int width = dc.GetTextExtent(text).GetWidth();
    dc.DrawRectangle(xx, y, width, m_charH);
    counters.draw_rectangle_++;

    dc.DrawText(text, xx, y);
    counters.draw_text_++;
    return width;
  };

  int xx = 0;
  wxString text;
  text.reserve(cells.size()); // Max size
  const CellInfo *chunk_first_cell{nullptr};
  for (const auto &c : complete_list) {
    if (chunk_first_cell == nullptr || chunk_first_cell->HasSameAttributes(c)) {
      // Either drawing the first cell or the prev cell and the current one
      // are matching - keep collecting.
      text.Append(wxUniChar(c.ch));
      if (chunk_first_cell == nullptr) {
        chunk_first_cell = &c;
      }
      continue;
    }

    // Draw the content.
    xx += DrawChunk(dc, y, text, *chunk_first_cell, xx, counters);
    chunk_first_cell = &c;

    // Keep batching new group
    text.Clear();
    text.Append(wxUniChar(c.ch));
  }

  if (!text.empty() && chunk_first_cell) {
    xx += DrawChunk(dc, y, text, *chunk_first_cell, xx, counters);
    text.Clear();
  }
}

void wxTerminalViewCtrl::RenderRowNoGrouping(
    wxDC &dc, int y, int rowIdx, const std::vector<terminal::Cell> &row,
    PaintCounters &counters, bool drawBackgrounds) {
  // Build a list of cells with their attributes, skipping truly empty ones
  auto result = PrepareRowForDrawing(row, rowIdx);
  auto &cells = result.cells;

  if (cells.empty()) {
    return;
  }

  // Pass 1: the background of every cell, in cell order. The glyphs are drawn
  // in a second pass so that the filler cell of a wide character (its second
  // half) can never paint over the glyph that spans it.
  std::optional<CellAttributes> prev_cell{std::nullopt};
  if (drawBackgrounds) {
    for (const auto &cell : cells) {
      if (!prev_cell.has_value() || prev_cell.value() != cell.attrs) {
        PrepareDcForTextDrawing(dc, cell);
        prev_cell = cell.attrs;
      }

      wxRect cell_rect{cell.colIdx * m_charW, y, m_charW, m_charH};
      dc.DrawRectangle(cell_rect);
      counters.draw_rectangle_++;
    }
  }

  // Pass 2: one glyph per cell, centred inside the columns the cell spans.
  prev_cell.reset();
  for (const auto &cell : cells) {
    // Filler cells for wide chars have no glyph to draw: the wide cell before
    // them already covers that space.
    if (cell.cellWidth == 0) {
      continue;
    }

    const int x = cell.colIdx * m_charW;
    if (!prev_cell.has_value() || prev_cell.value() != cell.attrs) {
      PrepareDcForTextDrawing(dc, cell);
      prev_cell = cell.attrs;
    }

    wxString cell_content(wxUniChar(cell.ch));
#ifdef __WXMSW__
    // GDI draws an emoji in one colour: draw it with Direct2D, which draws the
    // colour glyph, scaled to fit its columns. Only a wide cell is an emoji
    // (libtsm makes a symbol wide when it is followed by the emoji selector
    // VS16): a symbol in one cell is text, drawn in the colour of the cell.
    if (cell.cellWidth > 1 && terminal::IsEmojiGlyph(cell.ch)) {
      if (auto *memDc = dynamic_cast<wxMemoryDC *>(&dc)) {
        const wxFont &emojiFont =
            m_fallbackFont.IsOk()
                ? m_fallbackFont
                : GetCachedFont(cell.attrs.bold, cell.attrs.underline);
        const wxRect box{x, y, static_cast<int>(cell.cellWidth) * m_charW,
                         m_charH};
        if (terminal::DrawColourGlyphD2D(*memDc, cell_content, emojiFont,
                                         cell.attrs.fgColor, box)) {
          counters.draw_text_++;
          continue;
        }
      }
    }
#endif
    const bool useFallback = UseFallbackFont(cell.ch);
    if (useFallback) {
      dc.SetFont(m_fallbackFont);
      // The font changed, so the next cell must set it again.
      prev_cell.reset();
    }
    const int w = static_cast<int>(cell.cellWidth) * m_charW;
    wxRect glyph_rect{x, y, w, m_charH};
    wxRect text_rect{wxPoint{x, y}, dc.GetTextExtent(cell_content)};
    text_rect = text_rect.CentreIn(glyph_rect, wxHORIZONTAL);
    dc.DrawText(cell_content, text_rect.GetTopLeft());
    counters.draw_text_++;
  }
}

void wxTerminalViewCtrl::RenderRow(wxDC &dc, int y, int rowIdx,
                                   const std::vector<terminal::Cell> &row,
                                   PaintCounters &counters) {
  if (IsSafeDrawing()) {
    // When enabled, we draw cell by cell, it is slower
    // but it can handle unicode and other non aligned grids with
    // accuracy and avoid drawing glitches.
    RenderRowNoGrouping(dc, y, rowIdx, row, counters);
    return;
  }
  RenderRowWithGrouping(dc, y, rowIdx, row, counters);
}

bool wxTerminalViewCtrl::InitialiseAndStart(wxDC *pdc) {
  if (m_charH != 0 || m_charW != 0 || m_backend != nullptr) {
    return false;
  }

  wxDC *dc{pdc};
  wxClientDC client_dc(this);
  if (dc == nullptr) {
    dc = &client_dc;
  }

  dc->SetFont(m_defaultFontBold);

  // first time — measure font, set size, then start the shell
  int i_width = dc->GetTextExtent("i").GetWidth();
  m_charW = dc->GetTextExtent("W").GetWidth();

  int i_height = dc->GetTextExtent("i").GetHeight();
  m_charH = dc->GetTextExtent("W").GetHeight();

  if (i_width != m_charW || i_height != m_charH) {
    m_charW = 0;
    // Mark the font has "non-monospaced" font.
    m_core.GetTheme().isMonospaced = false;
    // Find the widest letter from the A-Z
    for (auto c = 'A'; c <= 'Z'; c++) {
      wxString t(c, 1);
      int tmp_width = dc->GetTextExtent(t).GetWidth();
      m_charW = std::max(tmp_width, m_charW);
    }
  } else {
    // Monospaced font.
    static const wxString kTextSample = "codelite/.build-release";
    // Sometimes drawing block of text shows a different char width overall.
    // So use an avg.
    int char_width = m_charW;
    m_charW = std::ceil(
        static_cast<float>(dc->GetTextExtent(kTextSample).GetWidth()) /
        static_cast<float>(kTextSample.length()));

    TLOG_IF_DEBUG {
      TLOG_DEBUG() << "m_charW=" << m_charW << ", m_charH=" << m_charH
                   << ". Single char width is=" << char_width << std::endl;
    }
  }

  SetTerminalSizeFromClient();
  if (m_backend == nullptr) {
    StartWhenSized();
  }
  // Now that the char width is known, do another paint.
  CallAfter(&wxTerminalViewCtrl::RefreshView, false);
  return true;
}

bool wxTerminalViewCtrl::HasLayoutSize() const {
  // A view that was not laid out yet gives a grid of one cell (see
  // GridSizeFromClient()).
  const wxSize grid = GridSizeFromClient();
  return grid.GetWidth() > 1 && grid.GetHeight() > 1;
}

void wxTerminalViewCtrl::StartWhenSized() {
  if (m_backend != nullptr) {
    return;
  }
  if (!HasLayoutSize() && m_startRetries < kMaxStartRetries) {
    ++m_startRetries;
    m_startTimer.StartOnce(kStartRetryMs);
    return;
  }
  if (HasLayoutSize()) {
    // The size of the view now: it may have changed since the first try.
    SetTerminalSizeFromClient();
  } else {
    // Hidden (a pane that is not shown): not one column. The view gets its
    // real size when it is shown (OnSize()).
    m_core.SetViewportSize(kDefaultRows, kDefaultCols);
  }
  CallAfter(&wxTerminalViewCtrl::StartProcess, m_shell_command, m_environment);
}

void wxTerminalViewCtrl::OnStartTimer(wxTimerEvent &) { StartWhenSized(); }

void wxTerminalViewCtrl::OnPaint(wxPaintEvent &) {
#if USE_OPENGL
  if (m_resizeEndTimer.IsRunning()) {
    PaintResizeOverlayGL();
    return;
  }
  OnPaintGL();
#else
  if (m_resizeEndTimer.IsRunning()) {
    wxAutoBufferedPaintDC dc{this};
    PaintResizeOverlay(dc);
    return;
  }
  OnPaintDC();
#endif
}

bool wxTerminalViewCtrl::PaintedImage::Matches(
    const terminal::KittyDraw &draw) const {
  return image.lock() == draw.image && z == draw.z &&
         destination.GetPosition() == draw.destination.GetPosition() &&
         destination.HaveEqualSize(draw.destination) &&
         source.GetPosition() == draw.source.GetPosition() &&
         source.HaveEqualSize(draw.source);
}

void wxTerminalViewCtrl::OnPaintDC() {
  // For logging purposes
  LogFunction function_logger{"TerminalView::OnPaint",
                              TerminalLogLevel::kTrace};
  PaintCounters paint_counters{
      function_logger.AddCounter("DrawText calls"),
      function_logger.AddCounter("DrawRectangle calls"),
      function_logger.AddCounter("GroupedRows calls"),
      function_logger.AddCounter("FullRow Grouped"),
  };
  // Incremental-rendering stats: how many visible rows were actually
  // re-rendered vs. left untouched in the backing store this paint.
  size_t &rows_redrawn = function_logger.AddCounter("Rows redrawn");
  size_t &rows_skipped = function_logger.AddCounter("Rows skipped");

  // Keep a persistent off-screen buffer the same size as the client area.
  // Retaining it between paints is what allows us to redraw only the rows
  // that changed instead of the whole screen on every keystroke.
  //
  // On HiDPI/Retina displays the bitmap must be allocated in *physical*
  // pixels (logical size * scale factor) and tagged via SetScaleFactor(),
  // otherwise wxWidgets upscales a low-resolution buffer and the text looks
  // blurry.
  const wxSize clientSize = GetClientSize();
  const double scale = GetDPIScaleFactor();
  bool sizeChanged = false;
  if (clientSize.x > 0 && clientSize.y > 0) {
    const int physW = static_cast<int>(std::ceil(clientSize.x * scale));
    const int physH = static_cast<int>(std::ceil(clientSize.y * scale));
    if (!m_backingStore.IsOk() || m_backingStore.GetWidth() != physW ||
        m_backingStore.GetHeight() != physH ||
        m_backingStore.GetScaleFactor() != scale) {
      m_backingStore = wxBitmap(physW, physH);
      m_backingStore.SetScaleFactor(scale);
      sizeChanged = true;
    }
  }

  wxPaintDC paintDc{this};
  wxMemoryDC dc{m_backingStore};

  const auto &theme = m_core.GetTheme();
  dc.SetFont(m_defaultFont);

  // On the first paint, after a resize, or after an explicit invalidation we
  // start from a clean background. Otherwise the buffer already holds the
  // previous frame and we leave its pixels untouched.
  bool cleared = false;
  if (sizeChanged || !m_renderCacheValid) {
    dc.SetBackground(wxBrush(theme.bg));
    dc.Clear();
    cleared = true;
  }

  if (InitialiseAndStart(&paintDc)) {
    return;
  }

  SetCellSize(dc.GetTextExtent("X").GetWidth(),
              dc.GetTextExtent("X").GetHeight());

  // Invalidate selection if the view has scrolled since it was created
  if (m_mouseSelection.HasSelection() &&
      m_mouseSelection.viewStart != m_core.ViewStart()) {
    m_mouseSelection.Clear();
  }

  auto viewArea = m_core.GetViewArea();
  const int rowCount = static_cast<int>(viewArea.size());
  const auto graphics = m_core.GetVisibleGraphics();
  const bool graphicsChanged = !std::equal(
      m_lastGraphics.begin(), m_lastGraphics.end(), graphics.begin(),
      graphics.end(), [](const PaintedImage &old, const auto &draw) {
        return old.Matches(draw);
      });
  std::erase_if(m_imageBitmaps, [](const auto &entry) {
    return entry.second.image.expired();
  });

  // Compute the cursor's screen row up front: both the current and previous
  // cursor rows are always re-rendered so the block caret is correctly erased
  // and redrawn as it moves, even when the row's text is otherwise unchanged.
  auto cursor = m_core.Cursor();
  std::size_t viewStart = m_core.ViewStart();
  std::size_t shellStart = m_core.ShellStart();
  // No caret when the program hid the cursor (DECTCEM): TUI programs draw
  // their own. The row of the last caret is still redrawn, which erases it.
  int cursorScreenRow = -1;
  if (m_core.IsCursorVisible() && viewStart <= shellStart &&
      shellStart + cursor.y < viewStart + m_core.Rows()) {
    cursorScreenRow = static_cast<int>(shellStart - viewStart + cursor.y);
  }

  // A full redraw is required when the cache is stale or its shape no longer
  // matches the view (e.g. the number of visible rows changed).
  const bool fullRedraw = sizeChanged || !m_renderCacheValid || graphicsChanged ||
                          static_cast<int>(m_rowCache.size()) != rowCount;
  if (fullRedraw) {
    if (!cleared) {
      dc.SetBackground(wxBrush(theme.bg));
      dc.Clear();
    }
    m_rowCache.assign(rowCount, {});
  }

  TLOG_IF_DEBUG {
    TLOG_DEBUG() << "Drawing " << rowCount << " lines" << std::endl;
  }

  // The header and footer strips are not part of the grid: draw them, then
  // start the rows below the header.
  DrawStrip(dc, m_header, false);
  DrawStrip(dc, m_footer, true);

  const wxBrush bgBrush(theme.bg);
  const int gridTop = HeaderHeight();
  wxRegion dirtyRegion;
  std::vector<int> dirtyRows;
  for (int rowIdx = 0; rowIdx < rowCount; ++rowIdx) {
    const auto &row = *viewArea[rowIdx];
    auto result = PrepareRowForDrawing(row, rowIdx);

    // Force the cursor's current and previous rows to redraw so the caret
    // block is repainted/erased correctly.
    const bool forced =
        (rowIdx == cursorScreenRow) || (rowIdx == m_lastCursorScreenRow);
    const bool dirty =
        fullRedraw || forced || m_rowCache[rowIdx] != result.cells;

    if (dirty) {
      const int y = gridTop + rowIdx * m_charH;
      if (!fullRedraw) {
        // Erase just this row strip before re-rendering it. (On a full redraw
        // the whole buffer was already cleared above.)
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(bgBrush);
        dc.DrawRectangle(0, y, clientSize.x, m_charH);
      }
      if (graphics.empty()) {
        RenderRow(dc, y, rowIdx, row, paint_counters);
      } else {
        dirtyRows.push_back(rowIdx);
        dirtyRegion.Union(0, y, clientSize.x, m_charH);
      }
      m_rowCache[rowIdx] = std::move(result.cells);
      ++rows_redrawn;
    } else {
      ++rows_skipped;
    }
  }

  if (!dirtyRows.empty()) {
    // Rebuild the image layers only where row backgrounds were erased.
    DrawGraphicsDC(dc, graphics, -1, dirtyRegion);
    dc.SetPen(*wxTRANSPARENT_PEN);
    for (int row : dirtyRows) {
      const int y = gridTop + row * m_charH;
      for (const auto &cell : m_rowCache[row]) {
        if (!cell.attrs.defaultBackground || cell.attrs.bgColor != theme.bg) {
          dc.SetBrush(wxBrush(cell.attrs.bgColor));
          dc.DrawRectangle(cell.colIdx * m_charW, y, m_charW, m_charH);
        }
      }
    }
    DrawGraphicsDC(dc, graphics, 0, dirtyRegion);
    for (int row : dirtyRows)
      RenderRowNoGrouping(dc, gridTop + row * m_charH, row, *viewArea[row],
                          paint_counters, false);
    DrawGraphicsDC(dc, graphics, 1, dirtyRegion);
  }

  TLOG_IF_DEBUG {
    TLOG_DEBUG() << "OnPaint: redrew " << rows_redrawn << " row(s), skipped "
                 << rows_skipped << " of " << rowCount
                 << (fullRedraw ? " (full redraw)" : " (incremental)")
                 << std::endl;
  }

  m_lastCursorScreenRow = cursorScreenRow;

  // Draw cursor (block caret) — only if shell
  // viewport is visible
  if (cursorScreenRow >= 0) {
    int screenRow = cursorScreenRow;
    int cy = HeaderHeight() + screenRow * m_charH;

    CursorCellInfo cursorInfo;
    cursorInfo.col = cursor.x;
    if (screenRow >= 0 && screenRow < static_cast<int>(viewArea.size())) {
      cursorInfo = CursorCellAt(*viewArea[screenRow], cursor.x);
    }
    const terminal::Cell *cursorCell = cursorInfo.cell;
    // A wide character occupies several columns, so the caret spans them too.
    const int cursorCols = cursorInfo.cols;
    int cx = cursorInfo.col * m_charW;

    // Draw cursor block. A view without focus gets a hollow block, so the
    // glyph below it stays readable.
    const bool hollowCursor = !m_hasFocus && m_core.GetTheme().isBlockCursor;
    int cursorWidth =
        m_core.GetTheme().isBlockCursor ? cursorCols * m_charW : 2;
    if (hollowCursor) {
      dc.SetPen(wxPen(theme.cursorColour, 1));
      dc.SetBrush(*wxTRANSPARENT_BRUSH);
      dc.DrawRectangle(cx, cy, cursorWidth, m_charH);
    } else {
      dc.SetPen(*wxTRANSPARENT_PEN);
      dc.SetBrush(wxBrush(theme.cursorColour));
      dc.DrawRectangle(cx, cy, cursorWidth, m_charH);
    }

    // Draw the character at cursor position with inverted color
    // (typically black on white cursor)
    if (!hollowCursor && m_core.GetTheme().isBlockCursor && cursorCell &&
        cursorCell->ch != U' ') {
      dc.SetTextForeground(theme.bg); // Use background color (typically black)
      // Use the same font as the row does, so the glyph does not change when
      // the cursor lands on it.
      dc.SetFont(UseFallbackFont(cursorCell->ch)
                     ? m_fallbackFont
                     : GetCachedFont(cursorCell->IsBold(),
                                     cursorCell->IsUnderlined()));
      wxString content(wxUniChar(cursorCell->ch));
      // Centre the glyph inside the columns it spans, like the cells of a
      // regular row.
      wxRect glyph_rect{cx, cy, cursorCols * m_charW, m_charH};
      wxRect text_rect{wxPoint{cx, cy}, dc.GetTextExtent(content)};
      text_rect = text_rect.CentreIn(glyph_rect, wxHORIZONTAL);
      dc.DrawText(content, text_rect.GetTopLeft());
      dc.SetFont(m_defaultFont);
    }
  }

  DrawFocusLines(dc);

  // The buffer now holds the current frame; subsequent paints can reuse it.
  m_renderCacheValid = true;
  if (graphicsChanged) {
    m_lastGraphics.clear();
    for (const auto &draw : graphics)
      m_lastGraphics.push_back(
          {draw.image, draw.destination, draw.source, draw.z});
  }
  dc.SelectObject(wxNullBitmap);
  paintDc.DrawBitmap(m_backingStore, 0, 0);
}

void wxTerminalViewCtrl::DrawGraphicsDC(
    wxMemoryDC &dc, const std::vector<terminal::KittyDraw> &images, int layer,
    const wxRegion &dirtyRegion) {
  if (std::none_of(images.begin(), images.end(),
                   [=](const auto &draw) { return GraphicsLayer(draw.z) == layer; }))
    return;
  std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(dc)};
  if (!gc)
    return;
  gc->Clip(dirtyRegion);
  const auto bounds = dirtyRegion.GetBox();
  for (const auto &draw : images) {
    if (GraphicsLayer(draw.z) != layer)
      continue;
    const auto &image = *draw.image;
    const auto &dst = draw.destination;
    const double y = dst.m_y + HeaderHeight();
    if (y >= bounds.y + bounds.height || y + dst.m_height <= bounds.y)
      continue;
    auto &cached = m_imageBitmaps[&image];
    if (cached.bitmap.IsNull()) {
      const auto rgba = image.Rgba(m_core.GetTheme());
      wxImage pixels(image.width, image.height, false);
      if (!pixels.IsOk())
        continue;
      pixels.InitAlpha();
      auto *rgb = pixels.GetData();
      auto *alpha = pixels.GetAlpha();
      for (std::size_t i = 0; i < rgba.size() / 4; ++i) {
        std::copy_n(rgba.data() + i * 4, 3, rgb + i * 3);
        alpha[i] = rgba[i * 4 + 3];
      }
      cached = {draw.image, gc->CreateBitmapFromImage(pixels)};
    }
    if (cached.bitmap.IsNull())
      continue;
    const auto &src = draw.source;
    const double sx = dst.m_width / src.m_width;
    const double sy = dst.m_height / src.m_height;
    gc->PushState();
    gc->Clip(dst.m_x, y, dst.m_width, dst.m_height);
    gc->DrawBitmap(cached.bitmap, dst.m_x - src.m_x * sx, y - src.m_y * sy,
                   image.width * sx, image.height * sy);
    gc->PopState();
  }
  gc->Flush();
}

#if USE_OPENGL
void wxTerminalViewCtrl::RenderRowGL(int y, int rowIdx,
                                     const std::vector<terminal::Cell> &row,
                                     const wxColour &clearBg,
                                     bool hasUnderlay) {
  auto result = PrepareRowForDrawing(row, rowIdx);

  // Neighbouring cells with the same background are drawn as one rectangle
  // (a status bar or a selection is then one quad, not one per cell). A run
  // ends at a new colour, at the clear colour, or at a skipped cell, which
  // has the clear colour too.
  int runStart = -1; // first column of the current run, -1 when none
  int runEnd = 0;    // one past its last column
  wxColour runBg;
  auto flushRun = [&]() {
    if (runStart >= 0) {
      m_glRenderer.AddSolidRect(runStart * m_charW, y,
                                (runEnd - runStart) * m_charW, m_charH, runBg,
                                1.0f);
      runStart = -1;
    }
  };

  for (const auto &cell : result.cells) {
    const int x = cell.colIdx * m_charW;
    if (cell.attrs.bgColor == clearBg &&
        (!hasUnderlay || cell.attrs.defaultBackground)) {
      flushRun();
    } else if (runStart >= 0 && cell.colIdx == runEnd &&
               cell.attrs.bgColor == runBg) {
      runEnd = cell.colIdx + 1;
    } else {
      flushRun();
      runStart = cell.colIdx;
      runEnd = cell.colIdx + 1;
      runBg = cell.attrs.bgColor;
    }
    // Filler cells (width==0) for the trailing half of a wide char have no
    // glyph — the preceding wide cell's glyph already covers this space.
    if (cell.cellWidth == 0) {
      continue;
    }
    // Wide chars get a glyph spanning multiple columns.
    const int glyphW = static_cast<int>(cell.cellWidth) * m_charW;
    m_glRenderer.AddGlyph(static_cast<char32_t>(cell.ch), cell.attrs.bold,
                          cell.attrs.underline || cell.attrs.isClicked, x, y,
                          glyphW, m_charH, cell.attrs.fgColor);
  }
  flushRun();
}

void wxTerminalViewCtrl::OnPaintGL() {
  LogFunction function_logger{"TerminalView::OnPaintGL",
                              TerminalLogLevel::kTrace};

  // A GL canvas must consume the paint event with a wxPaintDC even though we
  // render with OpenGL.
  wxPaintDC paintDc{this};

  if (!m_glContext || !IsShownOnScreen()) {
    return;
  }
  // Without our context current, the GL calls below would go to whatever
  // context is current (another control's), and leak or corrupt its objects.
  if (!m_glContext->IsOK() || !m_glContext->SetCurrent(*this)) {
    return;
  }

  // Lazily initialize the renderer once a context is current.
  if (!m_glInitialized) {
    m_glInitialized = m_glRenderer.Init();
    if (!m_glInitialized) {
      return;
    }
    m_glRenderer.SetFonts(m_defaultFont, m_defaultFontBold,
                          m_defaultFontUnderlined, m_defaultFontBoldUnderlined);
  }

  // Measure the font on first paint and start the shell, matching the DC path.
  // InitialiseAndStart uses m_defaultFontBold internally for its own measure.
  paintDc.SetFont(m_defaultFontBold);
  if (InitialiseAndStart(&paintDc)) {
    return;
  }

  // Re-measure with the regular font — the DC path (line ~1138) also uses
  // m_defaultFont for the ongoing charW/charH that drives grid layout.
  paintDc.SetFont(m_defaultFont);
  SetCellSize(paintDc.GetTextExtent("X").GetWidth(),
              paintDc.GetTextExtent("X").GetHeight());

  // The first real paint may arrive after the window has been laid out at its
  // final size but before OnSize fired (or OnSize fired when charW was still 0
  // and bailed out). Re-sync the PTY size now that we have valid metrics.
  const wxSize clientSize = GetClientSize();
  if (clientSize != m_glLastClientSize) {
    m_glLastClientSize = clientSize;
    SetTerminalSizeFromClient();
  }

  // If the cell size changed (theme/font/DPI), flush the atlas so glyphs are
  // re-rasterized at the new size.
  if (m_charW != m_glAtlasCharW || m_charH != m_glAtlasCharH) {
    m_glRenderer.SetFonts(m_defaultFont, m_defaultFontBold,
                          m_defaultFontUnderlined, m_defaultFontBoldUnderlined);
    m_glRenderer.ClearGlyphCache();
    m_glAtlasCharW = m_charW;
    m_glAtlasCharH = m_charH;
  }

  // Invalidate selection if the view scrolled since it was created.
  if (m_mouseSelection.HasSelection() &&
      m_mouseSelection.viewStart != m_core.ViewStart()) {
    m_mouseSelection.Clear();
  }

  const double scale = GetDPIScaleFactor();

  const auto &theme = m_core.GetTheme();
#ifdef __WXMSW__
  m_glRenderer.BeginFrame(clientSize.x, clientSize.y, 1, theme.bg);
#else
  m_glRenderer.BeginFrame(clientSize.x, clientSize.y, scale, theme.bg);
#endif

  auto viewArea = m_core.GetViewArea();
  const int rowCount = static_cast<int>(viewArea.size());
  const auto graphics = m_core.GetVisibleGraphics();
  auto drawImages = [&](int layer) {
    for (const auto &draw : graphics) {
      if (GraphicsLayer(draw.z) == layer)
        m_glRenderer.DrawImage(draw, HeaderHeight(), theme);
    }
  };

  // Cursor screen row (same computation as the DC path).
  auto cursor = m_core.Cursor();
  std::size_t viewStart = m_core.ViewStart();
  std::size_t shellStart = m_core.ShellStart();
  // No caret when the program hid the cursor (DECTCEM): TUI programs draw
  // their own. The row of the last caret is still redrawn, which erases it.
  int cursorScreenRow = -1;
  if (m_core.IsCursorVisible() && viewStart <= shellStart &&
      shellStart + cursor.y < viewStart + m_core.Rows()) {
    cursorScreenRow = static_cast<int>(shellStart - viewStart + cursor.y);
  }

  // GL renders the whole visible grid each frame (no incremental backing
  // store); the batched two-pass draw makes this cheap.
  DrawStripGL(m_header, false);
  DrawStripGL(m_footer, true);
  drawImages(-1);
  const bool hasUnderlay = !graphics.empty() && GraphicsLayer(graphics.front().z) == -1;
  int y = HeaderHeight();
  for (int rowIdx = 0; rowIdx < rowCount; ++rowIdx) {
    RenderRowGL(y, rowIdx, *viewArea[rowIdx], theme.bg, hasUnderlay);
    y += m_charH;
  }
  if (!graphics.empty()) {
    m_glRenderer.DrawBackgrounds();
    drawImages(0);
    m_glRenderer.DrawGlyphs();
    drawImages(1);
  }

  // Cursor (block caret), drawn after cells so it sits on top.
  if (cursorScreenRow >= 0) {
    const int cy = HeaderHeight() + cursorScreenRow * m_charH;

    CursorCellInfo cursorInfo;
    cursorInfo.col = cursor.x;
    if (cursorScreenRow < rowCount) {
      cursorInfo = CursorCellAt(*viewArea[cursorScreenRow], cursor.x);
    }
    const terminal::Cell *cursorCell = cursorInfo.cell;
    // A wide character occupies several columns, so the caret spans them too.
    const int cursorCols = cursorInfo.cols;
    const int cx = cursorInfo.col * m_charW;
    const int cursorWidth = theme.isBlockCursor ? cursorCols * m_charW : 2;
    // A view without focus gets a hollow block, so the glyph below it stays
    // readable.
    const bool hollowCursor = !m_hasFocus && theme.isBlockCursor;
    if (hollowCursor) {
      m_glRenderer.AddSolidRect(cx, cy, cursorWidth, 1, theme.cursorColour);
      m_glRenderer.AddSolidRect(cx, cy + m_charH - 1, cursorWidth, 1,
                                theme.cursorColour);
      m_glRenderer.AddSolidRect(cx, cy, 1, m_charH, theme.cursorColour);
      m_glRenderer.AddSolidRect(cx + cursorWidth - 1, cy, 1, m_charH,
                                theme.cursorColour);
    } else {
      m_glRenderer.AddSolidRect(cx, cy, cursorWidth, m_charH,
                                theme.cursorColour);
    }

    if (!hollowCursor && theme.isBlockCursor && cursorCell &&
        cursorCell->ch != U' ' && cursorCell->ch != 0) {
      // Draw the glyph in the background colour so it reads as inverted
      // against the cursor block.
      m_glRenderer.AddGlyph(cursorCell->ch, cursorCell->IsBold(),
                            cursorCell->IsUnderlined(), cx, cy,
                            cursorCols * m_charW, m_charH, theme.bg);
    }
  }

  AddFocusLinesGL();

  m_glRenderer.EndFrame();
  SwapBuffers();
  m_lastCursorScreenRow = cursorScreenRow;
  RecoverGLAtlas();
}

void wxTerminalViewCtrl::RecoverGLAtlas() {
  if (m_glRenderer.RecoverFullAtlas()) {
    // Some glyphs did not fit in the atlas; paint them now that it has room.
    CallAfter(&wxTerminalViewCtrl::Refresh, true, nullptr);
    return;
  }
  // The clear was held back: paint once more when it is allowed, or the
  // missing glyphs stay blank on a still screen. A running timer is not
  // started again.
  const auto delay = m_glRenderer.AtlasRetryDelay();
  if (delay.count() > 0 && !m_glAtlasRetryTimer.IsRunning()) {
    m_glAtlasRetryTimer.StartOnce(static_cast<int>(delay.count()));
  }
}

void wxTerminalViewCtrl::OnGLAtlasRetryTimer(wxTimerEvent &) { Refresh(); }

void wxTerminalViewCtrl::DrawStripGL(const Strip &strip, bool footer) {
  if (StripHeight(strip) == 0) {
    return;
  }
  wxColour bg, fg, separator;
  GetStripColours(strip, bg, fg, separator);
  const StripRects rects = GetStripRects(strip, footer);
  const wxFont *font = strip.font.IsOk() ? &strip.font : nullptr;

  m_glRenderer.AddSolidRect(rects.text.x, rects.text.y, rects.text.width,
                            rects.text.height, bg);
  m_glRenderer.AddSolidRect(rects.separator.x, rects.separator.y,
                            rects.separator.width, rects.separator.height,
                            separator);
  for (const auto &glyph : LayoutStrip(strip)) {
    if (glyph.ch == U' ') {
      continue;
    }
    m_glRenderer.AddGlyph(glyph.ch, false, false, glyph.x, rects.text.y,
                          glyph.w, rects.text.height, fg, font);
  }
}

void wxTerminalViewCtrl::PaintResizeOverlayGL() {
  wxPaintDC paintDc{this};
  if (!m_glContext || !IsShownOnScreen())
    return;
  if (!m_glContext->IsOK() || !m_glContext->SetCurrent(*this))
    return;
  if (!m_glInitialized || m_charW == 0 || m_charH == 0)
    return;

  const auto &theme = m_core.GetTheme();
  wxSize clientSize = GetClientSize();

#ifdef __WXMSW__
  m_glRenderer.BeginFrame(clientSize.x, clientSize.y, 1, theme.bg);
#else
  double scale = GetDPIScaleFactor();
  m_glRenderer.BeginFrame(clientSize.x, clientSize.y, scale, theme.bg);
#endif

  // The size the grid gets when the drag ends (see SetTerminalSizeFromClient).
  const wxSize grid = GridSizeFromClient();
  wxString sizeText =
      wxString::Format("%dx%d", grid.GetWidth(), grid.GetHeight());
  int textW = static_cast<int>(sizeText.length()) * m_charW;
  int x = (clientSize.x - textW) / 2;
  int y = (clientSize.y - m_charH) / 2;
  for (size_t i = 0; i < sizeText.length(); ++i) {
    int cx = x + static_cast<int>(i) * m_charW;
    m_glRenderer.AddSolidRect(cx, y, m_charW, m_charH, theme.bg);
    m_glRenderer.AddGlyph(static_cast<char32_t>(sizeText[i].GetValue()), false,
                          false, cx, y, m_charW, m_charH, theme.fg);
  }
  AddFocusLinesGL();
  m_glRenderer.EndFrame();
  SwapBuffers();
  RecoverGLAtlas();
}

#endif // USE_OPENGL

// True when the top-level window has another size than the last time any view
// in it asked. Clicking a tab label also sizes a view while the mouse button is
// down, but it does not change the size of the top-level window, so it is not a
// resize by the user. The size is remembered per top-level window and shared by
// all its views, so a view that was hidden during a resize does not report it
// again when it is shown.
void wxTerminalViewCtrl::SetCellSize(int width, int height) {
  if (width == m_charW && height == m_charH) {
    return;
  }
  m_charW = width;
  m_charH = height;
  InvalidateRenderCache();
  // SetTheme() resets the cell size to 0 for a new font, so the size event it
  // posts finds no cell size and changes nothing: resize the grid (and the
  // PTY) here, with the size the rows are drawn with. Nothing happens when the
  // number of rows and columns is the same.
#ifndef __WXMSW__
  const auto oldGrid = std::pair(m_core.Cols(), m_core.Rows());
#endif
  SetTerminalSizeFromClient();
#ifndef __WXMSW__
  if (!m_liveResize && oldGrid == std::pair(m_core.Cols(), m_core.Rows()))
    ResizePty();
#endif
}

bool wxTerminalViewCtrl::TopLevelWindowResized() const {
  static std::unordered_map<const wxWindow *, wxSize> lastSizes;
  const wxWindow *top =
      wxGetTopLevelParent(const_cast<wxTerminalViewCtrl *>(this));
  if (top == nullptr) {
    return true;
  }
  const wxSize size = top->GetSize();
  auto [it, inserted] = lastSizes.try_emplace(top, size);
  if (inserted || it->second == size) {
    return false;
  }
  it->second = size;
  return true;
}

void wxTerminalViewCtrl::OnSize(wxSizeEvent &evt) {
  // First: a drag of the border of the window resizes once, at its end.
  if (::wxGetMouseState().LeftIsDown() && TopLevelWindowResized()) {
    m_liveResize = true;
    m_lastLiveResize = std::chrono::steady_clock::now();
    if (m_resizeEndTimer.IsRunning())
      m_resizeEndTimer.Stop();
    m_resizeEndTimer.StartOnce(150);
    RefreshView();
  }
  SetTerminalSizeFromClient();
  UpdateScrollbar();

  evt.Skip();
}

void wxTerminalViewCtrl::OnResizeEndTimer(wxTimerEvent &) {
  // Wait while the button is down, but not long after the last size event:
  // some window managers (WSLg) keep the release of the drag, and the button
  // looks down until the next click in the window. A user who only pauses in
  // the middle of a drag gets one resize, and the next move starts again.
  constexpr auto kMaxQuiet = std::chrono::milliseconds{250};
  if (::wxGetMouseState().LeftIsDown() &&
      std::chrono::steady_clock::now() - m_lastLiveResize < kMaxQuiet) {
    TLOG_DEBUG() << "Live resize: the button is down, wait" << std::endl;
    m_resizeEndTimer.StartOnce(50);
    return;
  }
  TLOG_DEBUG() << "Live resize: done" << std::endl;
  // The drag is over: resize the grid and the PTY to the final size.
  m_liveResize = false;
  SetTerminalSizeFromClient();
  UpdateScrollbar();
  InvalidateRenderCache();
  RefreshView();
}

void wxTerminalViewCtrl::PaintResizeOverlay(wxDC &dc) {
  const auto &theme = m_core.GetTheme();
  dc.SetBackground(wxBrush(theme.bg));
  dc.Clear();

  // The size the grid gets when the drag ends (see SetTerminalSizeFromClient).
  const wxSize grid = GridSizeFromClient();
  wxString sizeText =
      wxString::Format("%dx%d", grid.GetWidth(), grid.GetHeight());
  dc.SetFont(m_defaultFont);
  dc.SetTextForeground(theme.fg);
  wxSize textSize = dc.GetTextExtent(sizeText);
  wxSize clientSize = GetClientSize();
  int x = (clientSize.x - textSize.x) / 2;
  int y = (clientSize.y - textSize.y) / 2;
  dc.DrawText(sizeText, x, y);
  DrawFocusLines(dc);
}

bool wxTerminalViewCtrl::AppOwnsMouse(const wxMouseEvent &evt) const {
  return m_core.IsMouseTracking() && !evt.ShiftDown();
}

wxPoint wxTerminalViewCtrl::ClampToGrid(const wxPoint &pos) const {
  const int cols = std::max(static_cast<int>(m_core.Cols()), 1);
  const int rows = std::max(static_cast<int>(m_core.Rows()), 1);
  // The result is relative to the top of the grid, not of the window.
  return {
      std::clamp(pos.x, 0, std::max(cols * m_charW - 1, 0)),
      std::clamp(pos.y - HeaderHeight(), 0, std::max(rows * m_charH - 1, 0))};
}

namespace {
// The bit of a wxMOUSE_BTN_ value in m_appOwnedButtons, or 0 for a button that
// is not tracked.
unsigned AppOwnedBit(int button) {
  switch (button) {
  case wxMOUSE_BTN_LEFT:
    return 1;
  case wxMOUSE_BTN_MIDDLE:
    return 2;
  case wxMOUSE_BTN_RIGHT:
    return 4;
  default:
    return 0;
  }
}

// A Ctrl+click opens a link. Shift is ignored here: with Shift the application
// does not own the mouse, so Shift+Ctrl+click opens a link even while a program
// (tmux, vim) tracks the mouse and gets the plain Ctrl+click.
bool IsLinkClick(const wxMouseEvent &evt) {
  return (evt.GetModifiers() & ~wxMOD_SHIFT) == wxMOD_CONTROL;
}

unsigned TsmButton(int button) {
  switch (button) {
  case wxMOUSE_BTN_MIDDLE:
    return TSM_MOUSE_BUTTON_MIDDLE;
  case wxMOUSE_BTN_RIGHT:
    return TSM_MOUSE_BUTTON_RIGHT;
  default:
    return TSM_MOUSE_BUTTON_LEFT;
  }
}

// The button a drag belongs to: the first held button the application owns, or
// else the first held button (left, middle, right). wxMOUSE_BTN_NONE if no
// button is held.
int DragButton(const wxMouseEvent &evt, unsigned ownedButtons) {
  const int held[] = {evt.LeftIsDown() ? wxMOUSE_BTN_LEFT : wxMOUSE_BTN_NONE,
                      evt.MiddleIsDown() ? wxMOUSE_BTN_MIDDLE
                                         : wxMOUSE_BTN_NONE,
                      evt.RightIsDown() ? wxMOUSE_BTN_RIGHT : wxMOUSE_BTN_NONE};
  int first = wxMOUSE_BTN_NONE;
  for (const int button : held) {
    if (button == wxMOUSE_BTN_NONE) {
      continue;
    }
    if (ownedButtons & AppOwnedBit(button)) {
      return button;
    }
    if (first == wxMOUSE_BTN_NONE) {
      first = button;
    }
  }
  return first;
}
} // namespace

void wxTerminalViewCtrl::ReleaseCaptureIfIdle() {
  if (HasCapture() && m_appOwnedButtons == 0 && !m_isDragging) {
    ReleaseMouse();
  }
}

void wxTerminalViewCtrl::SendMouseToApp(const wxMouseEvent &evt,
                                        unsigned button, unsigned type) {
  if (m_charW <= 0 || m_charH <= 0) {
    return;
  }
  // The mouse is captured while a button is held, so a drag or the release can
  // happen outside the window: clamp to the grid instead of dropping the
  // event, otherwise the application never sees the release.
  const wxPoint pixel = ClampToGrid(evt.GetPosition());
  const wxPoint cell{pixel.x / m_charW, pixel.y / m_charH};

  unsigned char modifiers = 0;
  if (evt.ShiftDown()) {
    modifiers |= TSM_MOUSE_MODIFIER_SHIFT;
  }
  if (evt.AltDown()) {
    modifiers |= TSM_MOUSE_MODIFIER_META;
  }
  if (evt.RawControlDown()) {
    modifiers |= TSM_MOUSE_MODIFIER_CTRL;
  }
  m_lastMouseCell = cell;
  m_lastMousePixel = pixel;
  m_lastMouseModifiers = modifiers;
  m_core.HandleMouseEvent(cell.x, cell.y, button, type, modifiers, pixel.x,
                          pixel.y);
}

bool wxTerminalViewCtrl::ReportMouse(const wxMouseEvent &evt) {
  // A gesture belongs to whoever got the press, so the application always sees
  // the drag and the release that match its press, even if Shift changes
  // meanwhile.
  bool owned;
  // Over the header or the footer strip the application owns nothing: it does
  // not see the strips. (While a button is captured the mouse may leave the
  // grid: that is clamped, not ignored.)
  const bool inStrip =
      !HasCapture() &&
      (evt.GetY() < HeaderHeight() ||
       evt.GetY() >= GetClientSize().GetHeight() - FooterHeight());
  unsigned button = TsmButton(evt.GetButton());
  unsigned type = TSM_MOUSE_EVENT_PRESSED;
  if (evt.ButtonDown() || evt.ButtonDClick()) {
    owned = !inStrip && AppOwnsMouse(evt);
    if (const unsigned bit = AppOwnedBit(evt.GetButton())) {
      m_appOwnedButtons =
          owned ? (m_appOwnedButtons | bit) : (m_appOwnedButtons & ~bit);
    }
    if (evt.GetButton() == wxMOUSE_BTN_RIGHT) {
      m_rightPressAppOwned = owned;
    }
  } else if (evt.ButtonUp()) {
    type = TSM_MOUSE_EVENT_RELEASED;
    const unsigned bit = AppOwnedBit(evt.GetButton());
    owned = bit ? (m_appOwnedButtons & bit) != 0 : AppOwnsMouse(evt);
    m_appOwnedButtons &= ~bit;
  } else {
    type = TSM_MOUSE_EVENT_MOVED;
    if (const int held = DragButton(evt, m_appOwnedButtons);
        held != wxMOUSE_BTN_NONE) {
      // A drag is reported as 32 + the button.
      owned = (m_appOwnedButtons & AppOwnedBit(held)) != 0;
      button = 32 + TsmButton(held);
    } else {
      // A plain hover is reported as 3.
      owned = !inStrip && AppOwnsMouse(evt);
      button = 3;
    }
  }

  // Capture the mouse while the application owns a pressed button, so its
  // release arrives even outside the window.
  if (owned && (evt.ButtonDown() || evt.ButtonDClick()) && !HasCapture()) {
    CaptureMouse();
  } else if (evt.ButtonUp()) {
    ReleaseCaptureIfIdle();
  }
  if (owned) {
    SendMouseToApp(evt, button, type);
  }
  return owned;
}

void wxTerminalViewCtrl::OnMouseRightDown(wxMouseEvent &evt) {
  // Always report: this records who owns the press (see OnContextMenu). Skip
  // only when the application did not take it.
  if (!ReportMouse(evt)) {
    evt.Skip();
  }
}

void wxTerminalViewCtrl::OnMouse(wxMouseEvent &evt) {
  ReportMouse(evt);
  evt.Skip();
}

void wxTerminalViewCtrl::BeginAppOwnedPress() {
  m_isDragging = false;
  ClearMouseSelection();
}

void wxTerminalViewCtrl::OnMouseCaptureLost(wxMouseCaptureLostEvent &evt) {
  // Do not Skip(): wx asserts if the window that held the capture does not
  // process this event.
  wxUnusedVar(evt);
  m_isDragging = false;
  // The application saw the presses but will not see the releases: send them
  // now.
  static const struct {
    unsigned bit;
    unsigned button;
  } kButtons[] = {{1, TSM_MOUSE_BUTTON_LEFT},
                  {2, TSM_MOUSE_BUTTON_MIDDLE},
                  {4, TSM_MOUSE_BUTTON_RIGHT}};
  for (const auto &[bit, button] : kButtons) {
    if (m_appOwnedButtons & bit) {
      m_core.HandleMouseEvent(m_lastMouseCell.x, m_lastMouseCell.y, button,
                              TSM_MOUSE_EVENT_RELEASED, m_lastMouseModifiers,
                              m_lastMousePixel.x, m_lastMousePixel.y);
    }
  }
  // The real release of the left button may still come, inside the window. It
  // belongs to the application press, so OnMouseUp must ignore it. If it comes
  // outside the window nothing arrives and the flag stays set until the next
  // left press or double click clears it.
  if (m_appOwnedButtons & 1) {
    m_ignoreNextLeftUp = true;
  }
  m_appOwnedButtons = 0;
}

void wxTerminalViewCtrl::OnMouseLeftDown(wxMouseEvent &evt) {
  // Any new press ends the wait for a release that was lost with the capture.
  m_ignoreNextLeftUp = false;
  evt.Skip();

  // A new press starts a new selection, so the text the program copied before
  // is no longer current. If the program copies again, it sends a new OSC 52.
  ClearAppSelection();

  // Let the owner take a link click before the application sees it.
  if (m_textClickedFilter && IsLinkClick(evt)) {
    auto clicked_text = GetTextFromMousePoint(evt.GetPosition());
    if (clicked_text.has_value() &&
        m_textClickedFilter(clicked_text->ToStdString(wxConvUTF8))) {
      m_isDragging = false;
      DoClickable(evt, false);
      RefreshView(true);
      return;
    }
  }

  const bool appOwned = ReportMouse(evt);
  if (appOwned) {
    BeginAppOwnedPress();
    return;
  }

  // Check if Control/CMD is down (we use CMD on macOS, since Ctrl+CLICK will
  // show the context menu)
  if (IsLinkClick(evt)) {
    m_isDragging = false;
    DoClickable(evt, false);
    RefreshView(true);
    return;
  }

  ClearUserSelection();
  if (m_charW == 0 || m_charH == 0) {
    ClearMouseSelection();
    return;
  }

  m_mouseSelection.Clear();

  // Convert pixel position to cell coordinates for the anchor
  auto anchorCell = PointToCell(wxPoint{evt.GetX(), evt.GetY()});
  if (!anchorCell.has_value()) {
    return;
  }

  m_mouseSelection.anchor = anchorCell.value();
  m_mouseSelection.current = anchorCell.value();
  m_mouseSelection.viewStart = m_core.ViewStart();
  m_mouseSelection.active =
      false; // becomes active only when mouse moves to a different cell
  m_isDragging = true;
  RefreshView(true);
  if (!HasCapture()) {
    CaptureMouse();
  }
}

void wxTerminalViewCtrl::OnMouseMove(wxMouseEvent &evt) {
  evt.Skip();

  if (!::wxGetKeyState(WXK_RAW_CONTROL)) {
    // Clear any clicked range
    if (m_core.ClearClickedRange()) {
      // We cleared a previously clicked range, refresh is needed.
      RefreshView();
      // Restore the cursor
      UpdateCursor();
    }
  }

  ReportMouse(evt);

  if (!m_isDragging) {
    return;
  }

  if (m_charH <= 0 || m_charW <= 0) {
    return;
  }

  // Relative to the top of the grid (below the header).
  int mouseY = evt.GetY() - HeaderHeight();
  int rows = static_cast<int>(m_core.Rows());
  int clientH = rows * m_charH;

  // Auto-scroll when dragging above or below the viewport
  if (mouseY < 0) {
    ScrollViewportForSelection(-1);
  } else if (mouseY >= clientH) {
    ScrollViewportForSelection(1);
  }

  // Clamp the cell position to valid viewport range
  int clampedY = std::clamp(mouseY, 0, clientH - 1);
  int clampedX = std::max(evt.GetX(), 0);
  auto cell = PointToCell(wxPoint{clampedX, clampedY + HeaderHeight()});
  if (cell.has_value()) {
    if (!m_mouseSelection.active && cell.value() != m_mouseSelection.anchor) {
      m_mouseSelection.active = true;
    }
    m_mouseSelection.current = cell.value();
    m_mouseSelection.viewStart = m_core.ViewStart();
  }
  RefreshView();
}

void wxTerminalViewCtrl::OnMouseUp(wxMouseEvent &evt) {
  const bool appOwned = ReportMouse(evt) || m_ignoreNextLeftUp;
  m_ignoreNextLeftUp = false;
  evt.Skip();
  CallAfter(&wxTerminalViewCtrl::SetFocus);

  m_isDragging = false;
  // Release the mouse, unless the application still owns another button.
  ReleaseCaptureIfIdle();

  // The application got the press and the release: no link click and no
  // selection.
  if (appOwned) {
    return;
  }

  // Check if Control/CMD is down (we use CMD on macOS, since Ctrl+CLICK will
  // show the context menu)
  if (IsLinkClick(evt)) {
    // Control down
    DoClickable(evt, true);
    m_core.ClearClickedRange();
    RefreshView(true);
    return;
  }

  if (!m_mouseSelection.HasSelection()) {
    m_mouseSelection.Clear();
    return;
  }

  RefreshView(true);
}

void wxTerminalViewCtrl::OnMouseWheel(wxMouseEvent &evt) {
  m_wheelAccum += evt.GetWheelRotation();
  int delta = evt.GetWheelDelta();
  int lines = m_wheelAccum / delta;
  m_wheelAccum %= delta;

  if (lines == 0)
    return;

  if (!AppOwnsMouse(evt)) {
    // The application does not track the mouse, or Shift is held: scroll the
    // viewport. There is nothing to scroll on the alternate screen.
    if (m_core.IsAlternateScreen()) {
      return;
    }
    std::size_t maxPos = m_core.ShellStart();
    std::size_t vs = m_core.ViewStart();
    if (lines > 0 && vs >= static_cast<std::size_t>(lines))
      m_core.SetViewStart(vs - lines);
    else if (lines > 0)
      m_core.SetViewStart(0);
    else {
      std::size_t newPos = vs + static_cast<std::size_t>(-lines);
      m_core.SetViewStart(std::min(newPos, maxPos));
    }
    m_mouseSelection.Clear();
    RefreshView();
  } else {
    // Mouse tracking enabled: send wheel events to the application
    SendMouseToApp(evt,
                   lines > 0 ? TSM_MOUSE_BUTTON_WHEEL_UP
                             : TSM_MOUSE_BUTTON_WHEEL_DOWN,
                   TSM_MOUSE_EVENT_PRESSED);
  }
}

void wxTerminalViewCtrl::OnContextMenu(wxContextMenuEvent &evt) {
  // No menu when the right click that opened it went to the application. The
  // menu arrives after the release, so use the decision made at the press. A
  // menu opened with the keyboard has no mouse position and is always shown.
  if (evt.GetPosition() != wxDefaultPosition && m_rightPressAppOwned) {
    return;
  }
  wxMenu menu;

  if (m_mouseSelection.HasSelection()) {
    menu.Append(XRCID("wxterminal-copy"), _("Copy"));
  }
  menu.Append(XRCID("wxterminal-paste"), _("Paste"));
  menu.AppendSeparator();
  menu.Append(XRCID("wxterminal-clear-buffer"), _("Clear buffer"));

  menu.Bind(wxEVT_MENU, &wxTerminalViewCtrl::OnCopy, this,
            XRCID("wxterminal-copy"));
  menu.Bind(wxEVT_MENU, &wxTerminalViewCtrl::OnPaste, this,
            XRCID("wxterminal-paste"));
  menu.Bind(wxEVT_MENU, &wxTerminalViewCtrl::OnClearBuffer, this,
            XRCID("wxterminal-clear-buffer"));

  m_contextMenuShowing = true;
  PopupMenu(&menu);
  m_contextMenuShowing = false;
  evt.Skip();
}

void wxTerminalViewCtrl::OnCopy(wxCommandEvent &evt) {
  wxUnusedVar(evt);
  Copy();
}

void wxTerminalViewCtrl::OnMiddleClickPaste(wxMouseEvent &evt) {
  const bool appOwned = ReportMouse(evt);
  evt.Skip();
  if (appOwned) {
    return;
  }
  PasteFromPrimarySelection();
}

void wxTerminalViewCtrl::OnClearBuffer(wxCommandEvent &evt) {
  wxUnusedVar(evt);
  ClearAll();
}

void wxTerminalViewCtrl::OnPaste(wxCommandEvent &evt) {
  wxUnusedVar(evt);
  Paste();
}

void wxTerminalViewCtrl::OnFocus(wxFocusEvent &evt) {
  // Ensure we can receive keyboard events
  evt.Skip();
  m_hasFocus = true;
  InvalidateRenderCache();
  UpdateCursor();
  RefreshView();
  if (m_focusedEffect & kFireEvent) {
    wxTerminalEvent event{wxEVT_TERMINAL_FOCUSED};
    event.SetEventObject(this);
    GetEventHandler()->ProcessEvent(event);
  }
}

void wxTerminalViewCtrl::SetFocusedEffect(size_t effects) {
  m_focusedEffect = effects;
  // The room of the right and bottom lines changes the size of the grid, as a
  // strip does.
  OnStripChanged();
}

int wxTerminalViewCtrl::FocusLineWidth() const {
  return std::max(2, FromDIP(2));
}

int wxTerminalViewCtrl::FocusLineRoom(size_t side) const {
  return (m_focusedEffect & side) ? FocusLineWidth() : 0;
}

void wxTerminalViewCtrl::SetFocusLineColour(const wxColour &colour) {
  m_focusLineColour = colour;
  InvalidateRenderCache();
  RefreshView();
}

wxColour wxTerminalViewCtrl::FocusLineColour() const {
  return m_focusLineColour.IsOk() ? m_focusLineColour : m_core.GetTheme().blue;
}

void wxTerminalViewCtrl::DrawFocusLines(wxDC &dc) const {
  const std::vector<wxRect> lines = FocusLineRects();
  if (lines.empty()) {
    return;
  }
  dc.SetPen(*wxTRANSPARENT_PEN);
  dc.SetBrush(wxBrush(FocusLineColour()));
  for (const wxRect &line : lines) {
    dc.DrawRectangle(line);
  }
}

#if USE_OPENGL
void wxTerminalViewCtrl::AddFocusLinesGL() {
  const wxColour colour = FocusLineColour();
  for (const wxRect &line : FocusLineRects()) {
    m_glRenderer.AddSolidRect(line.x, line.y, line.width, line.height, colour);
  }
}
#endif

std::vector<wxRect> wxTerminalViewCtrl::FocusLineRects() const {
  std::vector<wxRect> lines;
  if (!m_hasFocus) {
    return lines;
  }
  // They are drawn along the sides of the view, after everything else. The
  // right and bottom ones are in a room of their own (see FocusLineRoom()); the
  // left and top ones are drawn over the grid and the header.
  const wxSize size = GetClientSize();
  const int width = FocusLineWidth();
  if (m_focusedEffect & kLeftLine) {
    lines.emplace_back(0, 0, width, size.y);
  }
  if (m_focusedEffect & kRightLine) {
    lines.emplace_back(size.x - width, 0, width, size.y);
  }
  if (m_focusedEffect & kTopLine) {
    lines.emplace_back(0, 0, size.x, width);
  }
  if (m_focusedEffect & kBottomLine) {
    lines.emplace_back(0, size.y - width, size.x, width);
  }
  return lines;
}

void wxTerminalViewCtrl::OnLostFocus(wxFocusEvent &evt) {
  evt.Skip();
  m_hasFocus = false;
  InvalidateRenderCache();
  SetCursor(wxCursor(wxCURSOR_ARROW));
  ClearMouseSelection();
  RefreshView();
}

namespace {
// True for a key press that produces plain text: a printable key with no
// modifier other than Shift. Modifier keys pressed on their own are not
// "special" either, there is nothing for an owner to act on.
bool IsPureCharacterOrModifierKey(const wxKeyEvent &evt) {
  const int key = evt.GetKeyCode();
  if (key == WXK_SHIFT || key == WXK_CONTROL || key == WXK_RAW_CONTROL ||
      key == WXK_ALT || key == WXK_CAPITAL || key == WXK_WINDOWS_LEFT ||
      key == WXK_WINDOWS_RIGHT) {
    return true;
  }
  if (evt.ControlDown() || evt.RawControlDown() || evt.AltDown() ||
      evt.MetaDown()) {
    return false;
  }
  if ((key >= WXK_SPACE && key < WXK_DELETE) ||
      (key >= WXK_NUMPAD0 && key <= WXK_NUMPAD9) ||
      key == WXK_NUMPAD_MULTIPLY || key == WXK_NUMPAD_ADD ||
      key == WXK_NUMPAD_SUBTRACT || key == WXK_NUMPAD_DECIMAL ||
      key == WXK_NUMPAD_DIVIDE) {
    return true;
  }
  // Non-ASCII characters: the layout may report them with a key code above
  // ASCII that is not a WXK_ special key.
  return key > WXK_DELETE && key < WXK_START;
}
} // namespace

void wxTerminalViewCtrl::OnCharHook(wxKeyEvent &evt) {
  if (!HasFocus()) {
    evt.Skip();
    return;
  }

  // Give the owner a chance to handle shortcuts before we do. wxEVT_CHAR_HOOK
  // is the first key event, so doing it here covers every key exactly once.
  if (m_keyEventFilter && !IsPureCharacterOrModifierKey(evt) &&
      m_keyEventFilter(evt)) {
    return;
  }

  auto scroller = std::make_unique<EndLineScroller>(this);

  // This event is sent before the key is processed
  // by the default handlers We intercept
  // navigation keys (Enter, Tab, Escape) here
  int key = evt.GetKeyCode();

  if (key == WXK_RETURN || key == WXK_NUMPAD_ENTER) {
    if (evt.ShiftDown()) {
#ifdef __WXMSW__
      if (m_useWindowsShiftEnter && evt.GetModifiers() == wxMOD_SHIFT &&
          m_core.IsWin32InputMode()) {
        // The high word of the native key flags holds the scan code and the
        // extended-key bit, which distinguishes the keypad Enter key.
        const unsigned int keyFlags = evt.GetRawKeyFlags() >> 16;
        const unsigned int scanCode = keyFlags & 0xff;
        const unsigned int modifiers =
            SHIFT_PRESSED | ((keyFlags & 0x100) ? ENHANCED_KEY : 0);
        // ConPTY expects CSI Vk;Sc;Uc;Kd;Cs;Rc_. Send a press and release.
        const std::string prefix = "\x1b[" + std::to_string(VK_RETURN) + ";" +
                                   std::to_string(scanCode) + ";13;";
        const std::string suffix = ";" + std::to_string(modifiers) + ";1_";
        SendInput(prefix + "1" + suffix + prefix + "0" + suffix);
        return;
      }
#endif
      SendInput("\n");
    } else {
      SendEnter();
    }
    return;
  } else if (key == WXK_TAB) {
    if (evt.ShiftDown()) {
      // Back-tab (CBT), used by shells, vim, fzf and TUI forms.
      SendInput("\x1b[Z");
    } else {
      SendTab();
    }
    return;
  } else if (key == WXK_ESCAPE) {
    if (m_mouseSelection.HasSelection()) {
      ClearMouseSelection();
      return;
    }
    SendEscape();
    return;
  }

#ifdef __WXMSW__
  // Special keys should be handled here on
  // Windows.
  if (HandleSpecialKeys(evt)) {
    return;
  }
#endif

#if defined(__WXMAC__) || defined(__WXMSW__)
  // wxKeyEvent::GetKeyCode()/GetUnicodeKey() (used by OnKeyDown()) report a
  // layout-independent key identity: on macOS they're always translated
  // through an ASCII-capable layout, and on Windows they're essentially the
  // US-layout character at that key's position. Either way, with a
  // non-Latin layout (Hebrew, Russian, ...) they hold the Latin letter
  // printed on the physical key, not the character the user typed, and they
  // can't represent umlauts or AltGr/Option symbols either. So we ask the OS
  // to translate the key through the layout that's actually active.
  bool isModifierKey = key == WXK_SHIFT || key == WXK_CONTROL ||
                       key == WXK_RAW_CONTROL || key == WXK_ALT ||
                       key == WXK_CAPITAL;
#ifdef __WXMAC__
  // WXK_NONE is a modifier change with no real key. On macOS wxWidgets sends
  // it as a key down for a flags-changed event that it cannot map, for example
  // when the app becomes active again after Option+Tab. Its raw key code is
  // often 0, which is the 'A' key, so translating it would type a stray "a".
  isModifierKey = isModifierKey || key == WXK_NONE;
#endif

#ifdef __WXMAC__
  // On macOS, Option is used as the Meta key (ESC-prefix) for shell
  // shortcuts, matching Terminal.app convention, so any Ctrl/Option combo is
  // left for OnKeyDown() to handle instead of being translated to text.
  //
  // Also, handling the key here (without calling evt.Skip()) keeps it away
  // from the macOS text input system, which rings the bell for a key
  // combination it cannot turn into text, e.g. Shift + a letter key in the
  // Hebrew layout.
  const bool skipModifierCombo =
      evt.ControlDown() || evt.RawControlDown() || evt.AltDown();
  const unsigned int nativeModifiers = evt.GetRawKeyFlags();
#else // __WXMSW__
  // Ctrl+<key> and Alt+<key> alone are terminal shortcuts / Meta-escape
  // sequences handled by OnKeyDown(); we don't translate those. Ctrl+Alt
  // together is AltGr on Windows and must still be translated (it's how
  // umlauts/AltGr symbols such as '@' or '{' are typed on many European
  // layouts).
  const bool skipModifierCombo = (evt.ControlDown() && !evt.AltDown()) ||
                                 (evt.AltDown() && !evt.ControlDown());
  const unsigned int nativeModifiers = evt.GetModifiers();
#endif

  if (key != WXK_BACK && !isModifierKey && !skipModifierCombo) {
    std::string typed;
    switch (terminal::TranslateKeyWithActiveLayout(evt.GetRawKeyCode(),
                                                   nativeModifiers, &typed)) {
    case terminal::KeyTranslation::kText: {
      // Guard against control characters slipping through as "text" (e.g.
      // Windows maps VK_BACK to BS, 0x08; excluding WXK_BACK above already
      // avoids that specific case, this is a general safety net). Let
      // OnKeyDown() handle those as usual: it sends DEL, 0x7F, for
      // Backspace to match what cmd.exe expects.
      const bool isControlChar =
          typed.size() == 1 && (static_cast<unsigned char>(typed[0]) < 0x20 ||
                                static_cast<unsigned char>(typed[0]) == 0x7f);
      if (!isControlChar) {
        if (m_mouseSelection.HasSelection()) {
          ClearMouseSelection();
        }
        SendInput(typed);
        return;
      }
      break;
    }
    case terminal::KeyTranslation::kNoOutput:
      // The layout maps this key to nothing, or it is the first key of a
      // dead-key sequence. Send nothing and swallow the event.
      scroller->Cancel();
      return;
    case terminal::KeyTranslation::kUnavailable:
      break;
    }
  }
#endif // __WXMAC__ || __WXMSW__

  // Let OnKeyDown process this as well.
  // Key not handled here; cancel the scroller so OnKeyDown can manage its
  // own.
  scroller->Cancel();
  evt.Skip();
}

void wxTerminalViewCtrl::OnChar(wxKeyEvent &evt) {
  if (!HasFocus()) {
    evt.Skip();
    return;
  }

  // wxEVT_KEY_DOWN reports a layout-independent key code. This handler exists
  // because the keyboard-layout-translated character is only available in
  // wxEVT_CHAR.
  const wxUniChar uc = evt.GetUnicodeKey();
  if (uc == WXK_NONE) {
    evt.Skip();
    return;
  }

#ifdef __WXGTK__
  // On GTK, wxEVT_CHAR is already translated through the active XKB layout
  // (AltGr, dead keys via the input method, non-Latin scripts, ...), unlike
  // wxEVT_KEY_DOWN's layout-independent key code. So the full printable
  // range is handled here, not just non-Latin (>=128) as on macOS/Windows,
  // where OnCharHook() instead asks the OS to translate the key directly.
  if (uc < 0x20 || uc == 0x7f) {
    // Non-printable control characters (Enter, Tab, Escape, Backspace, ...)
    // are handled in OnCharHook()/OnKeyDown().
    evt.Skip();
    return;
  }
  const bool ctrlDown = evt.ControlDown() || evt.RawControlDown();
  if ((ctrlDown && !evt.AltDown()) || (evt.AltDown() && !ctrlDown)) {
    // Pure Ctrl+<key> and pure Alt+<key> combinations (shortcuts,
    // Meta-escape) are handled by OnKeyDown(); don't send them a second
    // time here. Ctrl+Alt together (AltGr) is real text input and falls
    // through.
    evt.Skip();
    return;
  }
#else
  // On macOS/Windows, ASCII is already handled directly in OnCharHook() via
  // the OS's own layout translation; only non-Latin (>=128) characters need
  // to be forwarded here.
  if (uc < 128) {
    evt.Skip();
    return;
  }
#endif

  auto scroller = std::make_unique<EndLineScroller>(this);
  if (m_mouseSelection.HasSelection()) {
    ClearMouseSelection();
  }
  SendInput(wxString(uc).ToStdString(wxConvUTF8));
}

void wxTerminalViewCtrl::OnKeyDown(wxKeyEvent &evt) {
  if (!HasFocus()) {
    evt.Skip();
    return;
  }
  auto scroller = std::make_unique<EndLineScroller>(this);

  const int key = evt.GetKeyCode();

  // Clear keyboard selection on any non-shift, non-modified keypress
  if (!evt.ShiftDown() && !evt.ControlDown() && !evt.RawControlDown() &&
      !evt.AltDown() && m_mouseSelection.HasSelection() && key != WXK_SHIFT &&
      key != WXK_RAW_CONTROL && key != WXK_ALT && key != WXK_CONTROL) {
    ClearMouseSelection();
  }

  // Handle Ctrl combinations
  const bool ctrl = evt.RawControlDown();

#ifdef __WXMAC__
  // On macOS, Cmd+C/V for copy/paste
  // (ControlDown() = Cmd key)
  if (evt.GetModifiers() == wxMOD_CONTROL) {
    if (m_mouseSelection.HasSelection() && (key == 'C' || key == 'c')) {
      // Copying must not move the viewport: cancel the auto-scroll-to-bottom.
      scroller->Cancel();
      wxCommandEvent copyEvt(wxEVT_MENU, wxID_COPY);
      OnCopy(copyEvt);
      return;
    }
    if (key == 'V' || key == 'v') {
      wxCommandEvent pasteEvt(wxEVT_MENU, wxID_PASTE);
      OnPaste(pasteEvt);
      return;
    }
  }
#endif

  if (evt.GetModifiers() == wxMOD_RAW_CONTROL) {
    // Handle Ctrl+C - Copy if text is selected,
    // otherwise send SIGINT
    if (key == 'C' || key == 'c') {
      TLOG_DEBUG() << "Sending Ctrl-C" << std::endl;
#if defined(__WXGTK__) || defined(__WXMSW__)
      if (HasActiveSelection()) {
        // Doing copy, dont scroll to bottom.
        scroller->Cancel();
      }
#endif
      SendCtrlC();
      return;
    }

#ifndef __WXMAC__
    // Handle Ctrl+V - Paste clipboard content and scroll to bottom
    if (key == 'V' || key == 'v') {
      TLOG_DEBUG() << "Ctrl+V: pasting clipboard content" << std::endl;
      wxCommandEvent pasteEvt(wxEVT_MENU, wxID_PASTE);
      OnPaste(pasteEvt);
      return;
    }
#endif

    // Handle common Ctrl+<CHAR> combinations
    if (key == 'U' || key == 'u') {
      SendCtrlU();
      return;
    }

    if (key == 'L' || key == 'l') {
      SendCtrlL();
      return;
    }

    if (key == 'D' || key == 'd') {
      SendCtrlD();
      return;
    }

    if (key == 'E' || key == 'e') {
      SendCtrlE();
      return;
    }

    if (key == 'A' || key == 'a') {
      SendCtrlA();
      return;
    }

    if (key == 'W' || key == 'w') {
      SendCtrlW();
      return;
    }

    if (key == 'R' || key == 'r') {
      SendCtrlR();
      return;
    }

    if (key >= 'A' && key <= 'Z') {
      // Ctrl+A through Ctrl+Z
      char ch = key - 'A' + 1;
      SendInput(std::string(1, ch));
      return;
    } else if (key >= 'a' && key <= 'z') {
      // Ctrl+a through Ctrl+z
      char ch = key - 'a' + 1;
      SendInput(std::string(1, ch));
      return;
    }
  }

  // Handle Alt combinations (send ESC prefix)
  if (evt.AltDown() && !ctrl && key >= 32 && key < 127) {
    SendEscape();
    SendInput(std::string(1, static_cast<char>(key)));
    return;
  }

  // Handle special keys
  // Note: ENTER, TAB, and ESCAPE are handled in
  // OnCharHook
  if (key == WXK_BACK) {
    SendBackspace();
    return;
  }

#ifndef __WXMSW__
  if (HandleSpecialKeys(evt)) {
    // Special keys (arrows, etc.) sent input; scroll to bottom.
    return;
  }
#endif

#ifdef __WXGTK__
  // Printable text (letters, digits, symbols, non-Latin scripts, AltGr
  // combinations, ...) is handled uniformly in OnChar(), where wxEVT_CHAR
  // provides the keyboard-layout-translated Unicode character (GTK
  // translates it through the active XKB layout, including dead keys via
  // the input method). wxEVT_KEY_DOWN only exposes the untranslated key
  // code (essentially a US-layout key identity).
  //
  // wxWidgets only generates wxEVT_CHAR for a key when its wxEVT_KEY_DOWN
  // event was skipped, so this Skip() is what lets OnChar() run at all.
  scroller->Cancel();
  evt.Skip();
#else
  // Handle regular printable characters.
  // Note: GetUnicodeKey() doesn't work properly in KEY_DOWN on Windows/macOS,
  // so this is a US-layout guess, used only as a last-resort fallback for
  // when OnCharHook()'s OS-level layout translation is unavailable.
  if (key >= 'A' && key <= 'Z') {
    char ch = key;
    if (!evt.ShiftDown()) {
      ch = ch - 'A' + 'a';
    }
    SendInput(std::string(1, ch));
    return;
  }

  auto it = shiftMap.find(key);
  if (it != shiftMap.end()) {
    char ch = evt.ShiftDown() ? static_cast<char>(it->second)
                              : static_cast<char>(key);
    SendInput(std::string(1, ch));
    return;
  }

  if (key >= 32 && key < 127) {
    SendInput(std::string(1, static_cast<char>(key)));
    return;
  }
  // Key did not send input; cancel the scroller.
  scroller->Cancel();
#endif
}

bool wxTerminalViewCtrl::ScrollViewportForSelection(int delta) {
  if (m_core.IsAlternateScreen()) {
    return false; // the view does not scroll (see TerminalCore::SetViewStart)
  }
  std::size_t vs = m_core.ViewStart();
  std::size_t maxVs =
      m_core.ShellStart(); // Don't scroll beyond the prompt line
  if (delta < 0 && vs > 0) {
    m_core.SetViewStart(vs - 1);
    m_mouseSelection.AdjustForScroll(-1);
    return true;
  }
  if (delta > 0) {
    if (vs < maxVs) {
      m_core.SetViewStart(vs + 1);
      m_mouseSelection.AdjustForScroll(1);
      return true;
    }
  }
  return false;
}

bool wxTerminalViewCtrl::HandleSpecialKeys(wxKeyEvent &key_event) {
  auto key = key_event.GetKeyCode();
  bool shift = key_event.ShiftDown();
  const int mod = 1 + (shift ? 1 : 0) + (key_event.AltDown() ? 2 : 0) +
                  (key_event.RawControlDown() ? 4 : 0);

  // Shift+navigation: keyboard selection. A full-screen application (alternate
  // screen) or one that tracks the mouse owns the keyboard, so it gets the
  // modified key instead -- e.g. Claude Code binds Shift+Up/Down.
  if (shift && !m_core.IsAlternateScreen() && !m_core.IsMouseTracking()) {
    bool isNav = (key == WXK_UP || key == WXK_DOWN || key == WXK_LEFT ||
                  key == WXK_RIGHT || key == WXK_HOME || key == WXK_END ||
                  key == WXK_PAGEUP || key == WXK_PAGEDOWN);
    if (isNav) {
      // Initialize selection at cursor if not active
      if (!m_mouseSelection.active) {
        auto cursor = m_core.Cursor();
        std::size_t vs = m_core.ViewStart();
        auto offset = terminal::CheckedSub(m_core.ShellStart(), vs);
        if (!offset.has_value()) {
          return true; // shell is above viewport
        }
        int screenRow = static_cast<int>(offset.value()) + cursor.y;
        int rows = static_cast<int>(m_core.Rows());
        if (screenRow < 0 || screenRow >= rows) {
          return true;
        }
        m_mouseSelection.anchor = {cursor.x, screenRow};
        m_mouseSelection.current = m_mouseSelection.anchor;
        m_mouseSelection.viewStart = vs;
        m_mouseSelection.active = true;
      }

      int col = m_mouseSelection.current.x;
      int row = m_mouseSelection.current.y;
      int cols = static_cast<int>(m_core.Cols());
      int rows = static_cast<int>(m_core.Rows());

      switch (key) {
      case WXK_LEFT:
        col -= 1;
        break;
      case WXK_RIGHT:
        col += 1;
        break;
      case WXK_UP:
        row -= 1;
        break;
      case WXK_DOWN:
        row += 1;
        break;
      case WXK_HOME:
        col = 0;
        break;
      case WXK_END:
        col = cols - 1;
        break;
      case WXK_PAGEUP:
        row -= rows;
        break;
      case WXK_PAGEDOWN:
        row += rows;
        break;
      }

      // Clamp column
      col = std::clamp(col, 0, cols - 1);

      // Auto-scroll at viewport edges
      while (row < 0) {
        if (!ScrollViewportForSelection(-1))
          break;
        row++;
      }
      while (row >= rows) {
        if (!ScrollViewportForSelection(1))
          break;
        row--;
      }
      row = std::clamp(row, 0, rows - 1);

      m_mouseSelection.current = {col, row};
      m_mouseSelection.viewStart = m_core.ViewStart();
      RefreshView();
      return true;
    }
  }

  if (key == WXK_UP || key == WXK_DOWN) {
    key == WXK_UP ? SendArrowUp(mod) : SendArrowDown(mod);
    return true;
  } else if (key == WXK_RIGHT) {
    SendArrowRight(mod);
    return true;
  } else if (key == WXK_LEFT) {
    SendArrowLeft(mod);
    return true;
  } else if (key == WXK_HOME) {
    SendHome(mod);
    return true;
  } else if (key == WXK_END) {
    SendEnd(mod);
    return true;
  } else if (key == WXK_DELETE) {
    SendDelete(mod);
    return true;
  } else if (key == WXK_INSERT) {
    SendInsert(mod);
    return true;
  } else if (key == WXK_PAGEUP) {
    SendPageUp(mod);
    return true;
  } else if (key == WXK_PAGEDOWN) {
    SendPageDown(mod);
    return true;
  } else if (key >= WXK_F1 && key <= WXK_F12) {
    // Function keys F1-F12
    char buf[16];
    int fkey = key - WXK_F1 + 1;
    if (fkey <= 4) {
      snprintf(buf, sizeof(buf), "\x1bO%c", 'P' + fkey - 1);
    } else {
      snprintf(buf, sizeof(buf), "\x1b[%d~", fkey + 10);
    }
    SendInput(buf);
    return true;
  }
  return false;
}

const wxFont &wxTerminalViewCtrl::GetCachedFont(bool bold,
                                                bool underlined) const {
  if (bold && underlined) [[unlikely]] {
    return m_defaultFontBoldUnderlined;
  } else if (bold) [[unlikely]] {
    return m_defaultFontBold;
  } else if (underlined) [[unlikely]] {
    return m_defaultFontUnderlined;
  } else [[likely]] {
    return m_defaultFont;
  }
}

void wxTerminalViewCtrl::FindText(const wxString &text, size_t flags) {
  if (text.IsEmpty()) {
    return;
  }

  // On the alternate screen the view cannot scroll into the scrollback (see
  // TerminalCore::SetViewStart()), so a match there could not be shown: search
  // only the rows of the screen.
  const std::size_t firstRow =
      m_core.IsAlternateScreen() ? m_core.ShellStart() : 0;
  std::size_t startRow = firstRow;
  std::size_t startCol = 0;
  const std::size_t totalLines = m_core.TotalLines();

  if (m_userSelection.active) {
    startRow = m_userSelection.row;
    startCol = m_userSelection.endCol;
  }

  bool forward = (flags & SearchFlags::kForward);
  bool caseInSensitive = (flags & SearchFlags::kCaseInSensitive);

  if (!forward) {
    startCol = m_userSelection.col;
  }

  // A match found before the program entered the alternate screen: search the
  // whole screen, from its top (forward) or from the end of its last row
  // (backward). totalLines > firstRow: the screen has at least one row.
  if (startRow < firstRow) {
    if (forward) {
      startRow = firstRow;
      startCol = 0;
    } else {
      startRow = totalLines - 1;
      startCol = std::numeric_limits<std::size_t>::max(); // the whole row
    }
  }

  wxString searchText = caseInSensitive ? text.Lower() : text;
  if (forward) {
    for (std::size_t row = startRow; row < totalLines; ++row) {
      wxString line = m_core.GetBufferRowCopyString(row);
      if (caseInSensitive) {
        line.MakeLower();
      }
      std::size_t pos = 0;
      if (row == startRow) {
        pos = line.find(searchText, startCol);
      } else {
        pos = line.find(searchText);
      }

      if (pos != wxNOT_FOUND) {
        SetUserSelection(row, pos, text.length());
        CenterLine(row);
        return;
      }
    }
    // Wrap around to start
    for (std::size_t row = firstRow; row <= startRow && row < totalLines;
         ++row) {
      wxString line = m_core.GetBufferRowCopyString(row);
      if (caseInSensitive) {
        line.MakeLower();
      }
      std::size_t pos =
          (row == startRow) ? line.find(searchText, 0) : line.find(searchText);
      if (pos != wxNOT_FOUND) {
        SetUserSelection(row, pos, text.length());
        CenterLine(row);
        return;
      }
    }
  } else {
    // Backward search
    for (int row = static_cast<int>(startRow);
         row >= static_cast<int>(firstRow); --row) {
      wxString line = m_core.GetBufferRowCopyString(row);
      if (caseInSensitive) {
        line.MakeLower();
      }
      std::size_t limit =
          (row == static_cast<int>(startRow)) ? startCol : line.length();
      std::size_t lastBefore = wxNOT_FOUND;
      std::size_t currentPos = 0;
      while ((currentPos = line.find(searchText, currentPos)) != wxNOT_FOUND &&
             currentPos < limit) {
        lastBefore = currentPos;
        currentPos += 1;
      }
      if (lastBefore != wxNOT_FOUND) {
        SetUserSelection(row, lastBefore, text.length());
        CenterLine(row);
        return;
      }
    }

    // Wrap around to end: search from the bottom of the buffer back to the
    // original starting row, excluding the current match position.
    for (int row = static_cast<int>(totalLines) - 1;
         row >= static_cast<int>(startRow); --row) {
      wxString line = m_core.GetBufferRowCopyString(row);
      if (caseInSensitive) {
        line.MakeLower();
      }

      std::size_t limit =
          (row == static_cast<int>(startRow)) ? startCol : line.length();
      std::size_t lastBefore = wxNOT_FOUND;
      std::size_t currentPos = 0;
      while ((currentPos = line.find(searchText, currentPos)) != wxNOT_FOUND &&
             currentPos < limit) {
        lastBefore = currentPos;
        currentPos += 1;
      }

      if (lastBefore != wxNOT_FOUND) {
        SetUserSelection(row, lastBefore, text.length());
        CenterLine(row);
        return;
      }
    }
  }
}

bool wxTerminalViewCtrl::HasActiveSearch() const {
  return m_userSelection.active;
}

void wxTerminalViewCtrl::Copy() {
  auto selection = MouseSelectionToString();
  if (!selection.has_value()) {
    TLOG_DEBUG() << "No selection is active - will "
                    "do nothing"
                 << std::endl;
    return;
  }
  TLOG_DEBUG() << "Copying:" << selection->size() << " chars. Content:\n"
               << *selection << std::endl;
  // Copy to clipboard
  if (wxTheClipboard->Open()) {
    wxTheClipboard->SetData(new wxTextDataObject(*selection));
    wxTheClipboard->Flush();
    wxTheClipboard->Close();
  }
  ClearMouseSelection();
  RefreshView();
}

void wxTerminalViewCtrl::Paste() {
  TLOG_DEBUG() << "Paste is called!" << std::endl;
  if (!wxTheClipboard->Open())
    return;

  if (wxTheClipboard->IsSupported(wxDF_UNICODETEXT) ||
      wxTheClipboard->IsSupported(wxDF_TEXT)) {
    wxTextDataObject data;
    wxTheClipboard->GetData(data);
    std::string text = data.GetText().ToStdString(wxConvUTF8);
    SendInput(text);
    // Clamp view to bottom after paste
    ScrollToLastLine();
  }

  wxTheClipboard->Close();
}

void wxTerminalViewCtrl::PasteFromPrimarySelection() {
  TLOG_DEBUG() << "PasteFromPrimarySelection is called!" << std::endl;
  if (HasActiveSelection()) {
    wxString selected;
    wxPoint s, e;
    m_mouseSelection.GetAbsNormalized(s, e);
    for (std::size_t row = static_cast<std::size_t>(s.y);
         row <= static_cast<std::size_t>(e.y) && row < m_core.TotalLines();
         ++row) {
      std::size_t startCol = (row == static_cast<std::size_t>(s.y))
                                 ? static_cast<std::size_t>(s.x)
                                 : 0;
      std::size_t endCol = (row == static_cast<std::size_t>(e.y))
                               ? static_cast<std::size_t>(e.x)
                               : (m_core.Cols() > 0 ? m_core.Cols() - 1 : 0);
      selected += GetRange(row, startCol, endCol - startCol + 1);
      if (row != static_cast<std::size_t>(e.y))
        selected += "\n";
    }
    if (!selected.empty()) {
      SendInput(selected.ToStdString(wxConvUTF8));
      ScrollToLastLine();
      return;
    }
  }

  if (!wxTheClipboard->Open())
    return;

  wxTextDataObject data;
  if (wxTheClipboard->IsSupported(wxDF_UNICODETEXT) ||
      wxTheClipboard->IsSupported(wxDF_TEXT)) {
    if (wxTheClipboard->GetData(data)) {
      std::string text = data.GetText().ToStdString(wxConvUTF8);
      SendInput(text);
      ScrollToLastLine();
    }
  }

  wxTheClipboard->Close();
}

void wxTerminalViewCtrl::ClearAll() {
  Feed("\033[2J\033[3J");
  m_userSelection.Clear();
  m_mouseSelection.Clear();
  ClearAppSelection();
  RefreshView();
}

static bool IsCommonShell(const wxString &name) {
  static std::vector<wxString> common_shells{
      "wsl.exe", "ssh.exe", "git-bash.exe",   "bash.exe",
      "zsh.exe", "cmd.exe", "powershell.exe",
  }; // we include ssh here
  for (const auto &shell : common_shells) {
    if (name.Contains(shell)) {
      return true;
    }
  }
  return false;
}

bool wxTerminalViewCtrl::IsShell(const wxString &shell_name,
                                 const wxArrayString &children) const {
  if (children.empty()) {
    return false;
  }
  for (const auto &image_name : children) {
    // Check the first process that is a know shell
    if (!IsCommonShell(image_name)) {
      continue;
    }
    return image_name.Contains(shell_name);
  }
  return false;
}

bool wxTerminalViewCtrl::IsCmdShell() const {
#ifndef __WXMSW__
  return false;
#else
  if (!m_backend) {
    return false;
  }
  bool is_cmd = IsShell("cmd.exe", m_backend->GetChildren());
  if (is_cmd) {
    TLOG_DEBUG() << "Current shell is CMD. Checked the list: "
                 << m_backend->GetChildren() << std::endl;
  }
  return is_cmd;
#endif
}

bool wxTerminalViewCtrl::IsPowerShell() const {
#ifndef __WXMSW__
  return false;
#else
  if (!m_backend) {
    return false;
  }
  bool is_ps = IsShell("powershell.exe", m_backend->GetChildren());
  if (is_ps) {
    TLOG_DEBUG() << "Current shell is PowerShell. Checked the list: "
                 << m_backend->GetChildren() << std::endl;
  }
  return is_ps;
#endif
}

bool wxTerminalViewCtrl::IsUnixKeyboardMode() const {
#ifndef __WXMSW__
  return true;
#else
  if (!m_backend) {
    return false;
  }
  wxArrayString children = m_backend->GetChildren();
  static std::vector<wxString> unix_like_shells{
      "wsl.exe", "ssh.exe", "git-bash.exe", "bash.exe", "zsh.exe",
  };
  for (const auto &unix_shell : unix_like_shells) {
    if (IsShell(unix_shell, children)) {
      return true;
    }
  }
  return false;
#endif
}

void wxTerminalViewCtrl::SetSelectionDelimChars(const wxString &delims) {
  m_selectionDelimChars.clear();
  for (const auto &delim : delims) {
    m_selectionDelimChars.insert(delim);
  }
}

std::optional<wxRect> wxTerminalViewCtrl::SelectionRectFromMousePoint(
    const wxPoint &pt,
    std::function<bool(const wxUniChar &)> is_valid_char) const {
  auto res = PointToCell(pt);
  if (!res.has_value()) {
    return std::nullopt;
  }
  auto cell = std::move(res.value());
  auto row = m_core.ViewBufferRow(cell.y);
  // sanity
  if (row.empty() || cell.x >= static_cast<int>(row.size()) || cell.x < 0) {
    return std::nullopt;
  }

  // Select as much we can
  int selection_start{cell.x};
  int selection_end{cell.x};

  // Go left
  for (int x = cell.x; x >= 0; x--) {
    if (x >= static_cast<int>(row.size())) {
      break;
    }
    wxUniChar ch{row[x].ch};
    if (!is_valid_char(ch)) {
      break;
    }
    selection_start = x;
  }

  // Go right
  for (int x = cell.x + 1; x < static_cast<int>(row.size()); x++) {
    wxUniChar ch{row[x].ch};
    if (!is_valid_char(ch)) {
      break;
    }
    selection_end = x;
  }

  if (selection_end - selection_start < 0) {
    return std::nullopt;
  }
  return wxRect{
      selection_start,
      cell.y,
      selection_end - selection_start + 1,
      1,
  };
}

void wxTerminalViewCtrl::OnMouseLeftDoubleClick(wxMouseEvent &evt) {
  m_ignoreNextLeftUp = false;
  ClearAppSelection();
  // The second click of a double click arrives as a DCLICK instead of a DOWN
  // event (wxMSW, wxGTK and wxOSX all drop the DOWN), so report it as a press.
  if (ReportMouse(evt)) {
    BeginAppOwnedPress();
    return;
  }
  ClearMouseSelection();

  auto is_valid_char = [this](const wxUniChar &ch) -> bool {
    return !m_selectionDelimChars.contains(ch);
  };
  auto res =
      SelectionRectFromMousePoint(evt.GetPosition(), std::move(is_valid_char));
  if (!res.has_value()) {
    return;
  }

  // SelectionRectFromMousePoint returns a wxRect in view cell coords:
  // x=startCol, y=row, width=count, height=1
  wxRect r = res.value();
  int startCol = r.GetLeft();
  int startRow = r.GetTop();
  int endCol = r.GetRight();
  int endRow = r.GetBottom();

  int cols = static_cast<int>(m_core.Cols());
  int totalViewRows =
      static_cast<int>(m_core.TotalLines() - m_core.ViewStart());

  // Expand right across soft-wrapped lines.
  while (endCol >= cols - 1 && endRow + 1 < totalViewRows) {
    auto curRow = m_core.ViewBufferRow(endRow);
    if (curRow.empty() || curRow[cols - 1].ch == U' ') {
      break;
    }
    auto nextRow = m_core.ViewBufferRow(endRow + 1);
    if (nextRow.empty()) {
      break;
    }
    endRow++;
    bool advanced = false;
    for (int x = 0; x < static_cast<int>(nextRow.size()); x++) {
      wxUniChar ch{nextRow[x].ch};
      if (m_selectionDelimChars.contains(ch)) {
        break;
      }
      endCol = x;
      advanced = true;
    }
    if (!advanced || endCol < cols - 1) {
      break;
    }
  }

  // Expand left across soft-wrapped lines.
  while (startCol == 0 && startRow > 0) {
    auto prevRow = m_core.ViewBufferRow(startRow - 1);
    if (prevRow.empty() || static_cast<int>(prevRow.size()) < cols ||
        prevRow[cols - 1].ch == U' ') {
      break;
    }
    startRow--;
    bool advanced = false;
    for (int x = static_cast<int>(prevRow.size()) - 1; x >= 0; x--) {
      wxUniChar ch{prevRow[x].ch};
      if (m_selectionDelimChars.contains(ch)) {
        break;
      }
      startCol = x;
      advanced = true;
    }
    if (!advanced || startCol > 0) {
      break;
    }
  }

  m_mouseSelection.anchor = {startCol, startRow};
  m_mouseSelection.current = {endCol, endRow};
  m_mouseSelection.viewStart = m_core.ViewStart();
  m_mouseSelection.active = true;
  RefreshView();
}

void wxTerminalViewCtrl::UpdateCursor() {
  SetCursor(m_core.IsMouseTracking() ? wxCursor(wxCURSOR_ARROW)
                                     : wxCursor(wxCURSOR_IBEAM));
}

std::optional<wxRect>
wxTerminalViewCtrl::WordRectFromMousePoint(const wxPoint &pt) const {
  auto is_valid_char = [this](const wxUniChar &ch) -> bool {
    return !m_selectionDelimChars.contains(ch);
  };

  auto res = SelectionRectFromMousePoint(pt, std::move(is_valid_char));
  if (!res.has_value()) {
    return std::nullopt;
  }

  // The rect is in view cells, convert the row to a buffer row.
  wxRect rect = res.value();
  rect.y = m_core.ViewStart() + rect.y;
  return rect;
}

bool wxTerminalViewCtrl::UseFallbackFont(char32_t ch) const {
  return (ch >= 0x10000 || (ch >= 0x2600 && ch <= 0x27BF)) &&
         m_fallbackFont.IsOk();
}

wxTerminalViewCtrl::CursorCellInfo
wxTerminalViewCtrl::CursorCellAt(const std::vector<terminal::Cell> &row,
                                 int x) {
  CursorCellInfo info;
  info.col = x;
  if (x < 0 || x >= static_cast<int>(row.size())) {
    return info;
  }
  // A filler cell (width 0) belongs to the wide cell before it.
  while (info.col > 0 && row[info.col].width == 0) {
    --info.col;
  }
  info.cell = &row[info.col];
  info.cols = info.cell->width > 1 ? static_cast<int>(info.cell->width) : 1;
  return info;
}

std::optional<wxString>
wxTerminalViewCtrl::GetTextFromMousePoint(const wxPoint &pt) const {
  auto rect = WordRectFromMousePoint(pt);
  if (!rect.has_value()) {
    return std::nullopt;
  }

  wxString text = m_core.GetTextRange(rect->y, rect->x, rect->width);
  text.Trim().Trim(false);
  if (text.empty()) {
    return std::nullopt;
  }
  return text;
}

void wxTerminalViewCtrl::DoClickable(wxMouseEvent &event, bool fire_event) {
  ClearMouseSelection();
  m_core.ClearClickedRange();

  auto res = WordRectFromMousePoint(event.GetPosition());
  if (!res.has_value()) {
    return;
  }

  // Remember the selected rect and fire an event.
  m_core.SetClickedRange(res.value());
  wxString clicked_text = m_core.GetClickedText();
  clicked_text.Trim().Trim(false);

  if (clicked_text.empty()) {
    m_core.ClearClickedRange();
    return;
  }

  SetCursor(wxCURSOR_HAND);
  if (fire_event) {
    wxTerminalEvent click_event{wxEVT_TERMINAL_TEXT_LINK};
    click_event.SetClickedText(clicked_text);
    click_event.SetEventObject(this);
    GetEventHandler()->ProcessEvent(click_event);
    // Restore the cursor
    UpdateCursor();
  }
}

wxString wxTerminalViewCtrl::GetRange(std::size_t row, std::size_t col,
                                      std::size_t count) {
  return m_core.GetTextRange(row, col, count);
}

void wxTerminalViewCtrl::RefreshView(bool now) {
  UpdateScrollbar();
#if USE_TIMER_REFRESH
  if (now) {
    m_needsRepaint = false;
    Refresh();
    return;
  }
  m_needsRepaint = true;
#else
  wxUnusedVar(now);
  m_refreshRequested++;
  if (!m_refreshPending) {
    m_refreshPending = true;
    CallAfter([this]() {
      m_refreshExecuted++;
      m_refreshPending = false;
      TLOG_IF_DEBUG {
        TLOG_DEBUG() << "RefreshView: " << m_refreshRequested << " calls, "
                     << m_refreshExecuted << " refreshes, "
                     << (m_refreshRequested - m_refreshExecuted) << " skipped"
                     << std::endl;
      }
      Refresh();
    });
  }
#endif
}

void wxTerminalViewCtrl::UpdateScrollbar() {
  if (m_showScrollBar && m_core.IsAlternateScreen()) {
    // The scrollback is not the history of the program on the alternate
    // screen (tmux keeps its own): hide the scroll bar. The grid does not
    // change, GetTerminalRect() always leaves room for the bar.
    SetScrollbar(wxVERTICAL, 0, 0, 0);
  } else if (m_showScrollBar) {
    // Don't allow scrolling beyond the shell start (prompt line)
    int total = static_cast<int>(m_core.ShellStart() + m_core.Rows());
    int thumb = static_cast<int>(m_core.Rows());
    int pos = static_cast<int>(m_core.ViewStart());
    SetScrollbar(wxVERTICAL, pos, thumb, total);
  }
}

void wxTerminalViewCtrl::OnScroll(wxScrollWinEvent &evt) {
  // Maximum view start is shell start - we should never scroll beyond the
  // prompt line
  int maxPos = static_cast<int>(m_core.ShellStart());
  auto type = evt.GetEventType();
  int pos = static_cast<int>(m_core.ViewStart());
  int rows = static_cast<int>(m_core.Rows());

  if (type == wxEVT_SCROLLWIN_TOP)
    pos = 0;
  else if (type == wxEVT_SCROLLWIN_BOTTOM)
    pos = maxPos;
  else if (type == wxEVT_SCROLLWIN_LINEUP)
    pos = std::max(0, pos - 1);
  else if (type == wxEVT_SCROLLWIN_LINEDOWN)
    pos += 1;
  else if (type == wxEVT_SCROLLWIN_PAGEUP)
    pos = std::max(0, pos - rows);
  else if (type == wxEVT_SCROLLWIN_PAGEDOWN)
    pos += rows;
  else if (type == wxEVT_SCROLLWIN_THUMBTRACK ||
           type == wxEVT_SCROLLWIN_THUMBRELEASE)
    pos = evt.GetPosition();

  // Clamp position to valid range [0, maxPos]
  pos = std::max(0, std::min(pos, maxPos));

  m_core.SetViewStart(static_cast<std::size_t>(pos));
  m_mouseSelection.Clear();
  RefreshView();
}

bool wxTerminalViewCtrl::ProcessFeedBuffer() {
  // Work for at most kFeedTimeBudget so a flood of output (e.g. `yes` or
  // `cat bigfile`) can't monopolize the GUI thread. The remainder stays in
  // m_feedBuffer and is drained on the next idle event or timer tick.
  const auto deadline = std::chrono::steady_clock::now() + kFeedTimeBudget;
  std::string chunk;
  bool hasMore = false;
  do {
    {
      std::unique_lock lk{m_feedMutex};
      const std::size_t pending = m_feedBuffer.size() - m_feedReadPos;
      if (pending == 0) {
        return false;
      }
      if (m_feedReadPos == 0 && pending <= kFeedChunkBytes) {
        // Everything fits in one chunk: take it without a copy.
        chunk.clear();
        chunk.swap(m_feedBuffer);
      } else {
        // Copy one chunk and move the read position past it. Erasing the
        // chunk would move the rest of the buffer (up to about 1 MB) for every
        // chunk, while the PTY reader waits for this lock. Compact only when
        // the buffer is empty or the read position passes half of it, so the
        // moves stay small.
        const std::size_t n = std::min(pending, kFeedChunkBytes);
        chunk.assign(m_feedBuffer, m_feedReadPos, n);
        m_feedReadPos += n;
        if (m_feedReadPos == m_feedBuffer.size()) {
          m_feedBuffer.clear();
          m_feedReadPos = 0;
        } else if (m_feedReadPos >= m_feedBuffer.size() / 2) {
          m_feedBuffer.erase(0, m_feedReadPos);
          m_feedReadPos = 0;
        }
      }
      hasMore = m_feedBuffer.size() > m_feedReadPos;
    }
    // There is room now: wake the PTY reader if it waits.
    m_feedSpace.notify_one();

    Feed(chunk);
  } while (hasMore && std::chrono::steady_clock::now() < deadline);
  return hasMore;
}

void wxTerminalViewCtrl::OnFeedIdle(wxIdleEvent &event) {
  event.Skip();
  if (m_feedShuttingDown.load()) {
    return;
  }
  // Drain the buffer as soon as the GUI is idle, not only on the timer: a
  // timer tick waits at least 10 ms (more on Windows), and during a flood that
  // wait came on top of the work. Idle events come only when no paint or
  // input is waiting, so the view still paints and reacts. While data remains,
  // ask for another idle event.
  if (ProcessFeedBuffer()) {
    event.RequestMore();
    // Push the timer out, so it fires only when no idle event comes within
    // the interval (e.g. a modal resize loop on MSW). Otherwise a tick
    // between two idle events adds a second time budget before the paint.
    // Do not stop it: when idle events stop, nothing else would drain the
    // buffer, because the PTY reader wakes the timer only on an empty one.
    m_feedTimer.StartOnce(kFeedTimerIntervalMs);
  }
}

void wxTerminalViewCtrl::WakeFeedTimer() {
  if (m_feedShuttingDown.load()) {
    return;
  }
  if (!m_feedTimer.IsRunning()) {
    m_feedTimer.StartOnce(kFeedTimerIntervalMs);
  }
}

void wxTerminalViewCtrl::OnFeedTimer(wxTimerEvent &event) {
  wxUnusedVar(event);
  if (m_feedShuttingDown.load()) {
    return;
  }
  // Re-arm only while data remains; when the buffer drains the timer stops,
  // and the PTY callback restarts it via WakeFeedTimer on the next burst.
  if (ProcessFeedBuffer()) {
    m_feedTimer.StartOnce(kFeedTimerIntervalMs);
  }
}

std::optional<wxString> wxTerminalViewCtrl::GetMouseSelection() const {
  return MouseSelectionToString();
}

std::optional<wxString> wxTerminalViewCtrl::GetAppSelection() const {
  return m_appSelection;
}

void wxTerminalViewCtrl::ClearAppSelection() {
  if (!m_appSelection.has_value()) {
    return;
  }
  m_appSelection.reset();
  wxTerminalEvent event{wxEVT_TERMINAL_APP_SELECTION_CHANGED};
  event.SetEventObject(this);
  GetEventHandler()->AddPendingEvent(event);
}
