#pragma once

#include "GlyphTabArt.h"
#include "GlyphTabPainter.h"
#include "MyTerminal.h"
#include "TabMRU.h"
#include "TabStatusIcon.h"
#include "TabSwitcherDlg.h"
#include "app_persistence.h"
#include "layout_persistence.h"
#include "shell_locator.h"
#include "terminal_event.h"
#include "terminal_logger.h"
#include "terminal_view.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include <wx/app.h>
#include <wx/aui/auibook.h>
#include <wx/bitmap.h>
#include <wx/clipbrd.h>
#include <wx/cmdline.h>
#include <wx/display.h>
#include <wx/fdrepdlg.h>
#include <wx/filefn.h>
#include <wx/filename.h>
#include <wx/fontdlg.h>
#include <wx/frame.h>
#include <wx/icon.h>
#include <wx/iconbndl.h>
#include <wx/menu.h>
#include <wx/stdpaths.h>
#include <wx/string.h>
#include <wx/textdlg.h>
#include <wx/tokenzr.h>
#include <wx/toplevel.h>

#ifndef WXTERMINAL_SVG_SOURCE_PATH
#define WXTERMINAL_SVG_SOURCE_PATH ""
#endif

static wxString GetAppIconPath() {
  wxString sourcePath = wxString::FromUTF8(WXTERMINAL_SVG_SOURCE_PATH);
  if (!sourcePath.empty() && wxFileExists(sourcePath)) {
    return sourcePath;
  }

  wxFileName iconPath(wxStandardPaths::Get().GetExecutablePath());
#if defined(__WXMAC__)
  wxFileName bundleIconPath = iconPath;
  bundleIconPath.RemoveLastDir();
  bundleIconPath.AppendDir("Resources");
  bundleIconPath.SetFullName("glypht.svg");
  if (wxFileExists(bundleIconPath.GetFullPath())) {
    return bundleIconPath.GetFullPath();
  }
#endif
  iconPath.SetFullName("glypht.svg");
  return iconPath.GetFullPath();
}

static wxIconBundle LoadAppIcons() {
  const wxBitmapBundle svgBundle =
      wxBitmapBundle::FromSVGFile(GetAppIconPath(), wxSize(256, 256));
  wxIconBundle icons;

  if (!svgBundle.IsOk()) {
    return icons;
  }

  for (int size : {16, 32, 48, 64, 128, 256}) {
    wxIcon icon;
    icon.CopyFromBitmap(svgBundle.GetBitmap(wxSize(size, size)));
    if (icon.IsOk()) {
      icons.AddIcon(icon);
    }
  }

  return icons;
}

// A tab of the notebook: a panel with a vertical sizer that holds the terminal.
// The sizer lets the terminal put its progress bar above itself (the notebook
// is a wxBookCtrlBase, so the terminal cannot use it as the parent for that).
class TerminalPanel : public wxPanel {
public:
  TerminalPanel(TabBook *notebook, const wxString &shellCommand,
                const std::optional<EnvironmentList> &environment,
                std::optional<wxString> workingDirectory)
      : wxPanel(notebook) {
    m_terminal = new MyTerminal(this, notebook, shellCommand, environment,
                                workingDirectory);
    auto *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(m_terminal, wxSizerFlags(1).Expand());
    SetSizer(sizer);
    // After SetSizer(): the progress bar is added to the sizer of the parent.
    m_terminal->ShowProgressBar(true);
  }

  MyTerminal *GetTerminal() const { return m_terminal; }

  // The terminal takes the focus of the tab.
  void SetFocus() override { m_terminal->SetFocus(); }

  // Own colours for the tab of this page, or std::nullopt for the normal ones
  // (see GlyphTabArt::SetColourProvider()).
  const std::optional<GlyphColourPair> &GetTabColours() const {
    return m_tabColours;
  }
  void SetTabColours(const std::optional<GlyphColourPair> &colours) {
    m_tabColours = colours;
  }

private:
  MyTerminal *m_terminal{nullptr};
  std::optional<GlyphColourPair> m_tabColours;
};

class MyFrame : public wxFrame, public wxEventFilter {
public:
  enum {
    ID_CenterLine = wxID_HIGHEST + 1,
    ID_SetSelection,
    ID_PrintLine,
    ID_SendInput,
    ID_NewTerminal,
    ID_FindText,
    ID_TabSwitcherNext,
    ID_TabSwitcherPrev,
    ID_CopyAll,
    ID_Exit
  };

  struct TerminalPageConfig {
    wxString shellCommand;
    std::optional<EnvironmentList> environment;
    std::optional<wxString> workingDirectory;
  };

  MyFrame(const wxCmdLineParser &parser,
          const std::optional<EnvironmentList> &environment,
          std::optional<wxString> workingDirectory = std::nullopt);
  ~MyFrame() override;

  // Show the context menu of a tab. @p tabIdx is the tab that was clicked.
  // @p pos is in the coordinates of the book; by default the menu is at the
  // mouse.
  void ShowTabMenu(int tabIdx = wxNOT_FOUND,
                   const wxPoint &pos = wxDefaultPosition);
  // Show the context menu of the bar of the tabs, where there is no tab: the
  // items of AppendTabBarItems() only.
  void ShowTabBarMenu();
  // The items for the whole bar: "Tab Position" and "Tab Size".
  void AppendTabBarItems(wxMenu &menu);
  // wxEventFilter: a right click on the bar where there is no tab. The
  // notebook sends no event for it (only for a tab).
  int FilterEvent(wxEvent &event) override;
  // Ask for a text and show it as the header (or the footer) strip of a tab,
  // with random colours. An empty text keeps the current strip.
  void SetTabStrip(size_t tabIdx, bool footer);
  static std::optional<EnvironmentList> ParseEnvironmentList(const wxString &s);
  void BuildMenuBar();
  void OnNextTabUI(wxUpdateUIEvent &event);
  void OnPreviousTabUI(wxUpdateUIEvent &event);
  void OnNextTab(wxCommandEvent &event);
  void OnPreviousTab(wxCommandEvent &event);
  void OnCloseTab(wxCommandEvent &event);
  // Close the window when its last tab was closed, like other tabbed apps.
  void CloseIfNoTabs();
  // Hide the bar of the tabs when there is only one tab.
  void HideOrShowTabBarIfNeeded();
  // With the bar hidden, the window title is the text of the only tab.
  // A title given with --title is kept.
  void UpdateWindowTitle();
  // Show the modeless tab list in most-recently-used order (Ctrl-Tab).
  // Returns false if there is nothing to switch to (fewer than 2 tabs).
  bool ShowTabSwitcher(bool backwards);
  void ApplySettings();
  // Give the notebook the style of the settings: the tab position and the
  // close buttons.
  void ApplyNotebookStyle();
  wxTerminalViewCtrl *GetActiveTerminalView() const;
  // The terminal of a notebook page (a TerminalPanel), or nullptr.
  static MyTerminal *TerminalOf(wxWindow *page);
  MyTerminal *CreateTerminalPage(const TerminalPageConfig &config,
                                 bool selectIt);
  void ApplyThemeToTab(wxTerminalViewCtrl *view);
  // Give the notebook the tab art of the theme (see GlyphTabArt). The bar of
  // the tabs is the button face, so call it again when the system colours
  // change.
  void ApplyTabArt(const wxTerminalTheme &theme, const wxString &outlineColour);
  // Set the theme of every terminal tab, and of the tabs themselves with the
  // tab outline colour @p outlineColour (a key of AppConfig).
  void ApplyThemeToAllTabs(const wxTerminalTheme &theme,
                           const wxString &outlineColour);
  void OnNewTerminal(wxCommandEvent &event);
  // Ask which shell to start for a new tab (Windows only; elsewhere the default
  // shell is used). Returns nullopt if the user cancelled.
  std::optional<wxString> PromptForShell();
  void OnExit(wxCommandEvent &event);
  void OnCenterLine(wxCommandEvent &event);
  void OnSetSelection(wxCommandEvent &event);
  void OnPrintLine(wxCommandEvent &event);
  void OnSendInput(wxCommandEvent &event);
  void OnSettings(wxCommandEvent &event);
  void OnCopyAll(wxCommandEvent &event);
  void OnFindText(wxCommandEvent &event);
  void OnFindNext(wxFindDialogEvent &event);
  void OnTerminated(wxTerminalEvent &event);
  void OnTerminalLink(wxTerminalEvent &event);
  void OnBell(wxTerminalEvent &event);
  void OnCwdChanged(wxTerminalEvent &event);
  // Show the directory of the active terminal in the status bar.
  void UpdateDirectoryStatus();
  // Show the last progress or program status event of the active terminal.
  void UpdateProgressStatus();
  void OnAppSelectionChanged(wxTerminalEvent &event);
  // A program asked for a desktop notification (OSC 777).
  void OnNotification(wxTerminalEvent &event);
  // Show the text the program in the active terminal copied with OSC 52.
  void UpdateAppSelectionStatus();
  void OnTimer(wxTimerEvent &event);
  void Terminate();
  void PersistSettings();
  // The shell for new tabs: --shell if given, else the shell of the settings,
  // else empty (the default shell of the platform).
  wxString ResolveDefaultShell() const;
  void ApplyNativeAppTheme();

  // Serialize the open tabs and how they are arranged (split, docked) to disk.
  // Called on exit.
  void SaveLayout();
  // Recreate the tabs saved by SaveLayout(). Returns true if a layout was
  // restored (at least one tab created).
  bool RestoreLayout();
  void OnClose(wxCloseEvent &event);

private:
  TabBook *m_notebook{nullptr};
  // The window title when there are several tabs.
  wxString m_appTitle;
  bool m_hasCliTitle{false};
  wxTerminalTheme m_tabTheme;
  wxString m_tabOutlineColour;
  // The tabs in most-recently-used order.
  TabMRU m_tabMru;
  TabSwitcherDlg *m_tabSwitcher{nullptr};
  // The shells found on this computer. Filled on first use.
  std::optional<std::vector<ShellOption>> m_shellOptions;
  // The shell from --shell. It wins over the shell of the settings.
  wxString m_cliShellCommand;
  // --appearance=light|dark: true for dark. Empty for auto, then the app
  // follows the background of the terminal theme.
  std::optional<bool> m_cliForceDark;
  wxString m_defaultShellCommand;
  std::optional<EnvironmentList> m_defaultEnvironment;
  std::optional<wxString> m_defaultWorkingDirectory;
  AppConfig m_config;
  wxString m_currentSearchText;
  bool m_bellCallbackInstalled{false};
  wxTimer m_timer;
  // queue of commands to run in the timer handler. If a callback returns false
  // it is executed and then re-installed in the queue, else it is discarded
  // (after being executed).
  std::deque<std::function<bool()>> m_timerCallbacks;
  wxFindReplaceDialog *m_findDialog{nullptr};
  wxFindReplaceData m_findReplaceData;
};
