// A window to try the tab groups of GlyphBook by hand: it has a book with many
// tabs, some of them in groups, menus to change the groups, the position and
// the style of the tabs, and a log of the events of the book.
//
// Build it with -DBUILD_DEMOS=ON (target glyphbook_demo).

#include "GlyphBook.h"
#include "terminal_theme.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>
#include <wx/app.h>
#include <wx/colordlg.h>
#include <wx/frame.h>
#include <wx/log.h>
#include <wx/menu.h>
#include <wx/sizer.h>
#include <wx/textctrl.h>
#include <wx/textdlg.h>

namespace {

enum {
  ID_ADD_TAB = wxID_HIGHEST + 1,
  ID_ADD_MANY,
  ID_CLOSE_TAB,
  ID_RESET,
  ID_NEW_GROUP,
  ID_NEW_GROUP_NO_NAME,
  ID_JOIN_PREVIOUS,
  ID_REMOVE_FROM_GROUP,
  ID_COLLAPSE_ALL,
  ID_EXPAND_ALL,
  ID_POS_TOP,
  ID_POS_BOTTOM,
  ID_POS_LEFT,
  ID_POS_RIGHT,
  ID_STYLE_PILLS,
  ID_STYLE_BROWSER,
  ID_THEME_DARK,
  ID_THEME_LIGHT,
  ID_SHOW_GROUPS,
};

// The captions are of different lengths, like the tabs of a real application.
const char *const kCaptions[] = {"build",     "server",  "logs",    "vim",
                                 "notes",     "ssh prod", "tests",   "docs",
                                 "benchmark", "git",     "htop",    "scratch"};
constexpr size_t kCaptionCount = sizeof(kCaptions) / sizeof(kCaptions[0]);

// Make the application dark or light (wxWidgets 3.3 and later; before it the
// controls keep the system look).
void SetAppAppearance(bool dark) {
#if wxCHECK_VERSION(3, 3, 0)
  wxTheApp->SetAppearance(dark ? wxApp::Appearance::Dark
                               : wxApp::Appearance::Light);
#else
  wxUnusedVar(dark);
#endif
}

class DemoFrame : public wxFrame {
public:
  DemoFrame()
      : wxFrame(nullptr, wxID_ANY, "GlyphBook groups demo", wxDefaultPosition,
                wxSize(1000, 650)) {
    BuildMenus();

    // The tabs start on the left (the default style says top: take it out).
    m_book = new GlyphBook(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                           (wxAUI_NB_DEFAULT_STYLE & ~wxAUI_NB_TOP) |
                               wxAUI_NB_LEFT | wxAUI_NB_CLOSE_ON_ALL_TABS |
                               wxAUI_NB_TAB_FIXED_WIDTH);
    m_log = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition,
                           wxSize(-1, FromDIP(110)),
                           wxTE_MULTILINE | wxTE_READONLY);
    auto *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(m_book, 1, wxEXPAND);
    sizer->Add(m_log, 0, wxEXPAND);
    SetSizer(sizer);

    // The messages of wxLogMessage() go to the log below the book.
    delete wxLog::SetActiveTarget(new wxLogTextCtrl(m_log));

    ApplyTheme();
    ResetDemo();
    BindEvents();
    CreateStatusBar();
    SetStatusText("Hover a tab of an open group and click its minus button to "
                  "collapse the group; click the chip of a collapsed group to "
                  "open it.");
  }

  ~DemoFrame() override { delete wxLog::SetActiveTarget(nullptr); }

private:
  void BuildMenus() {
    auto *tabs = new wxMenu;
    tabs->Append(ID_ADD_TAB, "&Add Tab\tCtrl+N");
    tabs->Append(ID_ADD_MANY, "Add &10 Tabs");
    tabs->Append(ID_CLOSE_TAB, "&Close Tab\tCtrl+W");
    tabs->AppendSeparator();
    tabs->Append(ID_RESET, "&Reset the Demo");
    tabs->AppendSeparator();
    tabs->Append(wxID_EXIT);

    auto *groups = new wxMenu;
    groups->Append(ID_NEW_GROUP, "&New Group From the Tab...");
    groups->Append(ID_NEW_GROUP_NO_NAME, "New Group Without a &Name");
    groups->Append(ID_JOIN_PREVIOUS, "&Join the Group of the Previous Tab");
    groups->Append(ID_REMOVE_FROM_GROUP, "&Remove the Tab From Its Group");
    groups->AppendSeparator();
    groups->Append(ID_COLLAPSE_ALL, "&Collapse All Groups");
    groups->Append(ID_EXPAND_ALL, "&Expand All Groups");
    groups->AppendSeparator();
    groups->AppendCheckItem(ID_SHOW_GROUPS, "&Show Groups")->Check(true);

    auto *view = new wxMenu;
    view->AppendRadioItem(ID_POS_TOP, "Tabs at the &Top");
    view->AppendRadioItem(ID_POS_BOTTOM, "Tabs at the &Bottom");
    view->AppendRadioItem(ID_POS_LEFT, "Tabs on the &Left");
    view->AppendRadioItem(ID_POS_RIGHT, "Tabs on the &Right");
    view->AppendSeparator();
    view->AppendRadioItem(ID_STYLE_PILLS, "&Pills");
    view->AppendRadioItem(ID_STYLE_BROWSER, "B&rowser");
    view->AppendSeparator();
    view->AppendRadioItem(ID_THEME_DARK, "&Dark Theme");
    view->AppendRadioItem(ID_THEME_LIGHT, "L&ight Theme");
    // What the demo starts with: tabs on the left, Browser style.
    view->Check(ID_POS_LEFT, true);
    view->Check(ID_STYLE_BROWSER, true);

    // The outline of the current tab: by default it is the colour of the tab
    // itself, so no outline is seen.
    auto *outline = new wxMenu;
    const auto addOutline = [this, outline](const wxString &label,
                                            const wxColour &colour,
                                            bool checked) {
      wxMenuItem *item = outline->AppendRadioItem(wxID_ANY, label);
      item->Check(checked);
      m_outlineItems.push_back({item->GetId(), label, colour});
      Bind(
          wxEVT_MENU,
          [this, colour](wxCommandEvent &) {
            m_outline = colour;
            ApplyTheme();
          },
          item->GetId());
    };
    addOutline("Same as the Tab (Default)", wxNullColour, true);
    for (const auto &entry : GlyphBook::GetGroupColours()) {
      addOutline(entry.name, entry.colour, false);
    }
    outline->AppendSeparator();
    wxMenuItem *other = outline->Append(wxID_ANY, "Other...");
    m_outlineOtherId = other->GetId();
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &) {
          wxColourData data;
          data.SetColour(m_outline.IsOk() ? m_outline : *wxBLACK);
          wxColourDialog dialog(this, &data);
          if (dialog.ShowModal() == wxID_OK) {
            m_outline = dialog.GetColourData().GetColour();
            ApplyTheme();
          }
        },
        other->GetId());
    view->AppendSeparator();
    view->AppendSubMenu(outline, "&Outline Colour");

    auto *bar = new wxMenuBar;
    bar->Append(tabs, "&Tabs");
    bar->Append(groups, "&Groups");
    bar->Append(view, "&View");
    SetMenuBar(bar);
  }

  void BindEvents() {
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { AddTab(true); }, ID_ADD_TAB);
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &) {
          for (int i = 0; i < 10; ++i) {
            AddTab(i == 9);
          }
        },
        ID_ADD_MANY);
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &) {
          if (m_book->GetSelection() != wxNOT_FOUND) {
            m_book->DeletePage(static_cast<size_t>(m_book->GetSelection()));
          }
        },
        ID_CLOSE_TAB);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { ResetDemo(); }, ID_RESET);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { Close(); }, wxID_EXIT);

    Bind(wxEVT_MENU, [this](wxCommandEvent &) { NewGroup(Selected(), true); },
         ID_NEW_GROUP);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { NewGroup(Selected(), false); },
         ID_NEW_GROUP_NO_NAME);
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &) {
          const int tab = Selected();
          if (tab > 0) {
            const int group = m_book->GetPageGroup(static_cast<size_t>(tab - 1));
            if (group != GlyphBook::kNoGroup) {
              m_book->AddPageToGroup(static_cast<size_t>(tab), group);
            }
          }
        },
        ID_JOIN_PREVIOUS);
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &) {
          if (const int tab = Selected(); tab != wxNOT_FOUND) {
            m_book->RemovePageFromGroup(static_cast<size_t>(tab));
          }
        },
        ID_REMOVE_FROM_GROUP);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { CollapseAll(true); },
         ID_COLLAPSE_ALL);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { CollapseAll(false); },
         ID_EXPAND_ALL);
    Bind(
        wxEVT_MENU,
        [this](wxCommandEvent &event) {
          m_book->SetGroupsShown(event.IsChecked());
        },
        ID_SHOW_GROUPS);

    for (const auto &[id, side, label] : kPositions) {
      Bind(
          wxEVT_MENU,
          [this, side = side](wxCommandEvent &) {
            m_book->SetTabPosition(side);
            UpdateMenuChecks();
          },
          id);
    }
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { SetStyle(false); },
         ID_STYLE_PILLS);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { SetStyle(true); },
         ID_STYLE_BROWSER);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { SetDark(true); },
         ID_THEME_DARK);
    Bind(wxEVT_MENU, [this](wxCommandEvent &) { SetDark(false); },
         ID_THEME_LIGHT);

    m_book->Bind(wxEVT_GLYPHBOOK_TAB_CONTEXT_MENU,
                 &DemoFrame::OnTabContextMenu, this);
    m_book->Bind(wxEVT_GLYPHBOOK_GROUP_CONTEXT_MENU,
                 &DemoFrame::OnGroupContextMenu, this);
    m_book->Bind(wxEVT_GLYPHBOOK_GROUP_MIDDLE_UP, [](GlyphBookEvent &event) {
      wxLogMessage("middle click on group %d", event.GetGroup());
    });
    m_book->Bind(wxEVT_GLYPHBOOK_GROUP_CHANGED, [this](GlyphBookEvent &event) {
      const int group = event.GetGroup();
      const std::vector<int> groups = m_book->GetGroups();
      if (std::find(groups.begin(), groups.end(), group) != groups.end()) {
        wxLogMessage("group changed: '%s' (%s)", m_book->GetGroupName(group),
                     m_book->IsGroupCollapsed(group) ? "collapsed" : "open");
      } else {
        wxLogMessage("group changed: group %d", group);
      }
    });
    m_book->Bind(wxEVT_GLYPHBOOK_BAR_CONTEXT_MENU, [](GlyphBookEvent &) {
      wxLogMessage("context menu on the bar");
    });
    m_book->Bind(wxEVT_BOOKCTRL_PAGE_CHANGED, [](wxBookCtrlEvent &event) {
      wxLogMessage("selected tab %d", event.GetSelection());
      event.Skip();
    });
  }

  int Selected() const {
    const int tab = m_book->GetSelection();
    return tab < 0 ? wxNOT_FOUND : tab;
  }

  void AddTab(bool select) {
    const size_t n = m_tabCount++;
    auto *page = new wxTextCtrl(
        m_book->GetPagesParent(), wxID_ANY,
        wxString::Format("The page of tab %zu.", n), wxDefaultPosition,
        wxDefaultSize, wxTE_MULTILINE);
    m_book->AddPage(page,
                    wxString::Format("%s %zu", kCaptions[n % kCaptionCount], n),
                    select);
  }

  // 12 tabs; three groups and four tabs that are in no group. The selected tab
  // is one of those four, so every group can be collapsed with a click.
  void ResetDemo() {
    m_book->DeleteAllPages();
    m_tabCount = 0;
    for (int i = 0; i < 12; ++i) {
      AddTab(false);
    }
    const auto &colours = GlyphBook::GetGroupColours();
    const auto makeGroup = [&](const wxString &name, size_t colour, size_t first,
                               size_t last) {
      const int group =
          m_book->AddPageToNewGroup(first, name, colours[colour].colour);
      for (size_t i = first + 1; i <= last; ++i) {
        m_book->AddPageToGroup(i, group);
      }
    };
    makeGroup("Build", 2, 0, 2);
    makeGroup("Logs", 1, 4, 5);
    makeGroup("Docs", 4, 7, 9);
    m_book->SetSelection(3);
  }

  void NewGroup(int tab, bool ask) {
    if (tab == wxNOT_FOUND) {
      return;
    }
    wxString name;
    if (ask) {
      name = wxGetTextFromUser("The name of the group:", "New group",
                               wxString::Format("Group %zu", m_groupCount + 1),
                               this);
      if (name.empty()) {
        return;
      }
    }
    const auto &colours = GlyphBook::GetGroupColours();
    const wxColour colour = colours[m_groupCount++ % colours.size()].colour;
    m_book->AddPageToNewGroup(static_cast<size_t>(tab), name, colour);
  }

  // The tab that gets the selection when @p group, which has the selected tab,
  // is collapsed: the nearest one after the group, or before it, that is shown
  // (in no group, or in a group that is open). None when there is no such tab.
  std::optional<size_t> TabOutside(int group) const {
    const std::vector<size_t> pages = m_book->GetGroupPages(group);
    if (pages.empty()) {
      return std::nullopt;
    }
    const auto shown = [this](size_t page) {
      const int other = m_book->GetPageGroup(page);
      return other == GlyphBook::kNoGroup || !m_book->IsGroupCollapsed(other);
    };
    for (size_t page = pages.back() + 1; page < m_book->GetPageCount();
         ++page) {
      if (shown(page)) {
        return page;
      }
    }
    for (size_t page = pages.front(); page-- > 0;) {
      if (shown(page)) {
        return page;
      }
    }
    return std::nullopt;
  }

  // A group with the selected tab cannot be collapsed (the book refuses), so it
  // is possible when the group has not got the selected tab, or when the
  // selection can go to another tab.
  bool CanCollapse(int group) const {
    return group != GlyphBook::kNoGroup && !m_book->IsGroupCollapsed(group) &&
           (!m_book->IsSelectedInGroup(group) || TabOutside(group));
  }

  // Collapse the group; the selection goes to another tab first when the group
  // has it.
  void Collapse(int group) {
    if (!CanCollapse(group)) {
      return;
    }
    if (m_book->IsSelectedInGroup(group)) {
      m_book->SetSelection(*TabOutside(group));
    }
    m_book->SetGroupCollapsed(group, true);
  }

  void CollapseAll(bool collapse) {
    for (const int group : m_book->GetGroups()) {
      m_book->SetGroupCollapsed(group, collapse);
    }
  }

  void ApplyTheme() {
    m_book->SetTheme(m_dark ? wxTerminalTheme::MakeDarkTheme()
                            : wxTerminalTheme::MakeLightTheme(),
                     m_outline,
                     m_browser ? GlyphTabPainter::Style::Browser
                               : GlyphTabPainter::Style::Pills);
    UpdateMenuChecks();
  }

  static bool SameColour(const wxColour &a, const wxColour &b) {
    return a.IsOk() == b.IsOk() && (!a.IsOk() || a.GetRGBA() == b.GetRGBA());
  }

  // A change from the context menu of a tab: the radio items of the menu bar
  // show it too. A colour from "Other..." has no item: the old one stays.
  void UpdateMenuChecks() {
    wxMenuBar *bar = GetMenuBar();
    if (!bar) {
      return;
    }
    for (const auto &[id, side, label] : kPositions) {
      if (side == m_book->GetTabPosition()) {
        bar->Check(id, true);
      }
    }
    bar->Check(m_browser ? ID_STYLE_BROWSER : ID_STYLE_PILLS, true);
    for (const OutlineItem &item : m_outlineItems) {
      if (SameColour(item.colour, m_outline)) {
        bar->Check(item.id, true);
      }
    }
  }

  // The position, the style and the outline colour of the tabs, as submenus
  // of @p menu, to try them fast. They use the IDs of the menu bar, so the
  // handlers of the frame run.
  void AppendViewMenus(wxMenu &menu) {
    auto *position = new wxMenu;
    for (const auto &[id, side, label] : kPositions) {
      position->AppendRadioItem(id, label)
          ->Check(side == m_book->GetTabPosition());
    }
    menu.AppendSubMenu(position, "Tab Position");

    auto *style = new wxMenu;
    style->AppendRadioItem(ID_STYLE_PILLS, "Pills")->Check(!m_browser);
    style->AppendRadioItem(ID_STYLE_BROWSER, "Browser")->Check(m_browser);
    menu.AppendSubMenu(style, "Tab Style");

    auto *outline = new wxMenu;
    for (const OutlineItem &item : m_outlineItems) {
      outline->AppendRadioItem(item.id, item.label)
          ->Check(SameColour(item.colour, m_outline));
    }
    outline->AppendSeparator();
    outline->Append(m_outlineOtherId, "Other...");
    menu.AppendSubMenu(outline, "Outline Colour");
  }
  void SetStyle(bool browser) {
    m_browser = browser;
    ApplyTheme();
  }
  void SetDark(bool dark) {
    m_dark = dark;
    // The whole application, not only the tabs: the frame, the menus and the
    // pages. The tabs take their colours from the theme below.
    SetAppAppearance(dark);
    ApplyTheme();
    Refresh();
  }

  void OnTabContextMenu(GlyphBookEvent &event) {
    const int tab = event.GetSelection();
    if (tab == wxNOT_FOUND) {
      return;
    }
    const size_t page = static_cast<size_t>(tab);
    const int current = m_book->GetPageGroup(page);

    wxMenu menu;
    wxMenuItem *newGroup = menu.Append(wxID_ANY, "New Group...");
    menu.Bind(
        wxEVT_MENU, [this, tab](wxCommandEvent &) { NewGroup(tab, true); },
        newGroup->GetId());

    auto *join = new wxMenu;
    for (const int group : m_book->GetGroups()) {
      if (group == current) {
        continue;
      }
      wxMenuItem *item = join->Append(wxID_ANY, m_book->GetGroupName(group));
      menu.Bind(
          wxEVT_MENU,
          [this, page, group](wxCommandEvent &) {
            m_book->AddPageToGroup(page, group);
          },
          item->GetId());
    }
    menu.AppendSubMenu(join, "Add to Group")
        ->Enable(join->GetMenuItemCount() > 0);

    wxMenuItem *remove = menu.Append(wxID_ANY, "Remove From Group");
    remove->Enable(current != GlyphBook::kNoGroup);
    menu.Bind(
        wxEVT_MENU,
        [this, page](wxCommandEvent &) { m_book->RemovePageFromGroup(page); },
        remove->GetId());
    wxMenuItem *collapse = menu.Append(wxID_ANY, "Collapse Group");
    collapse->Enable(CanCollapse(current));
    menu.Bind(
        wxEVT_MENU, [this, current](wxCommandEvent &) { Collapse(current); },
        collapse->GetId());
    menu.AppendSeparator();
    wxMenuItem *close = menu.Append(wxID_ANY, "Close Tab");
    menu.Bind(
        wxEVT_MENU, [this, page](wxCommandEvent &) { m_book->DeletePage(page); },
        close->GetId());
    menu.AppendSeparator();
    AppendViewMenus(menu);
    PopupMenu(&menu);
  }

  // Right click on a header, or on the line of an open group.
  void OnGroupContextMenu(GlyphBookEvent &event) {
    const int group = event.GetGroup();
    wxMenu menu;

    wxMenuItem *rename = menu.Append(wxID_ANY, "Rename...");
    menu.Bind(
        wxEVT_MENU,
        [this, group](wxCommandEvent &) {
          const wxString name = wxGetTextFromUser(
              "The name of the group:", "Rename group",
              m_book->GetGroupName(group), this);
          if (!name.empty()) {
            m_book->SetGroupName(group, name);
          }
        },
        rename->GetId());

    auto *colours = new wxMenu;
    for (const auto &entry : GlyphBook::GetGroupColours()) {
      wxMenuItem *item = colours->Append(wxID_ANY, entry.name);
      const wxColour colour = entry.colour;
      menu.Bind(
          wxEVT_MENU,
          [this, group, colour](wxCommandEvent &) {
            m_book->SetGroupColour(group, colour);
          },
          item->GetId());
    }
    wxMenuItem *none = colours->Append(wxID_ANY, "Follow the bar");
    menu.Bind(
        wxEVT_MENU,
        [this, group](wxCommandEvent &) {
          m_book->SetGroupColour(group, wxNullColour);
        },
        none->GetId());
    menu.AppendSubMenu(colours, "Colour");

    const bool collapsed = m_book->IsGroupCollapsed(group);
    wxMenuItem *toggle =
        menu.Append(wxID_ANY, collapsed ? "Expand" : "Collapse");
    toggle->Enable(collapsed || CanCollapse(group));
    menu.Bind(
        wxEVT_MENU,
        [this, group, collapsed](wxCommandEvent &) {
          if (collapsed) {
            m_book->SetGroupCollapsed(group, false);
          } else {
            Collapse(group);
          }
        },
        toggle->GetId());

    menu.AppendSeparator();
    wxMenuItem *ungroup = menu.Append(wxID_ANY, "Ungroup");
    menu.Bind(
        wxEVT_MENU, [this, group](wxCommandEvent &) { m_book->Ungroup(group); },
        ungroup->GetId());
    PopupMenu(&menu);
  }

  GlyphBook *m_book{nullptr};
  wxTextCtrl *m_log{nullptr};
  size_t m_tabCount{0};
  size_t m_groupCount{0};
  bool m_dark{true};
  bool m_browser{true};
  // The outline of the current tab; not valid: the colour of the tab itself.
  wxColour m_outline;
  // The outline colours of the menu bar, for the context menu of a tab.
  struct OutlineItem {
    int id;
    wxString label;
    wxColour colour;
  };
  std::vector<OutlineItem> m_outlineItems;
  int m_outlineOtherId{wxID_NONE};

  struct PositionItem {
    int id;
    wxDirection side;
    const char *label;
  };
  static constexpr PositionItem kPositions[] = {
      {ID_POS_TOP, wxTOP, "Top"},
      {ID_POS_BOTTOM, wxBOTTOM, "Bottom"},
      {ID_POS_LEFT, wxLEFT, "Left"},
      {ID_POS_RIGHT, wxRIGHT, "Right"}};
};

class DemoApp : public wxApp {
public:
  bool OnInit() override {
    // The demo starts with the dark theme: set it before the windows are made.
    SetAppAppearance(true);
    auto *frame = new DemoFrame;
    frame->Show();
    return true;
  }
};

} // namespace

wxIMPLEMENT_APP(DemoApp);
