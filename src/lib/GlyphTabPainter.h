#pragma once

#include "terminal_theme.h"
#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include <vector>
#include <wx/bmpbndl.h>
#include <wx/colour.h>
#include <wx/dc.h>
#include <wx/dcclient.h>
#include <wx/font.h>
#include <wx/gdicmn.h>
#include <wx/window.h>

/**
 * @brief A button at the end of a tab (see GlyphTabInfo).
 */
struct GlyphTabButton {
  // The state bits.
  enum { kHover = 1, kPressed = 2 };

  // True for the close button, which the painter draws itself. Another button
  // is drawn with @p bitmap.
  bool close{false};
  // True for the button that collapses the group of the tab, which the painter
  // draws itself too (a minus). It is drawn only while the mouse is on the tab,
  // and it takes no room: it is drawn over the end of the label.
  bool collapse{false};
  // A mask of kHover and kPressed. A pressed button is also hovered.
  int state{0};
  wxBitmapBundle bitmap;
  // Where the button was drawn; empty if it is not shown.
  wxRect rect;
};

/**
 * @brief Own colours for one tab: the background and the text.
 */
struct GlyphColourPair {
  wxColour bg;
  wxColour fg;
};

/**
 * @brief Asks for the own colours of the tab of a page.
 *
 * It gets the window of the page. It returns std::nullopt for a tab with the
 * normal colours. It is called each time a tab is drawn, so it must be fast.
 * After the answer changes, repaint the tabs.
 */
using GlyphTabColourProvider =
    std::function<std::optional<GlyphColourPair>(wxWindow *)>;

/**
 * @brief What GlyphTabPainter needs to draw and measure one tab.
 *
 * It is a plain struct. The painter gives back the rectangles after it draws
 * the tab.
 */
struct GlyphTabInfo {
  wxString caption;
  wxString tooltip;
  wxBitmapBundle bitmap;
  bool active{false};
  // The tab is under the mouse.
  bool hover{false};
  // Own colours for this tab, for example to mark a tab that needs attention.
  // The tab is then drawn also when it is not current and not under the mouse,
  // with this background and text colour. The colour of the tab under the mouse
  // is a little lighter or darker. std::nullopt (the default) uses the colours
  // of the painter.
  std::optional<GlyphColourPair> colours;
  // The colour of the group of the tab (see GlyphTabPainter::GetGroupColour()),
  // not valid for a tab that is in no group. The current tab of a group has it
  // as its outline.
  wxColour groupColour;
  // The buttons at the end of the tab, usually the close button.
  std::vector<GlyphTabButton> buttons;
  // Where the tab was drawn.
  wxRect rect;
};

/**
 * @brief What GlyphTabPainter needs to draw and measure the header of a group
 *        of tabs.
 *
 * The header has the colour of the group (see
 * GlyphTabPainter::DrawGroupHeader()): a full row in a vertical bar, a small
 * tab in a horizontal one. A vertical bar shows it for every group. A
 * horizontal bar shows it only for a collapsed group: a group that is open has
 * no header there, only the line of its colour under its tabs (see
 * GlyphTabPainter::DrawGroupLine()).
 */
struct GlyphGroupInfo {
  wxString name;
  // An invalid colour follows the bar: see GlyphTabPainter::GetGroupColour().
  wxColour colour;
  // An icon before the name; it is not drawn if it is not valid.
  wxBitmapBundle bitmap;
  bool collapsed{false};
  // The group cannot be collapsed (it has the current tab): the plus is dimmed
  // and the header does not react to the mouse.
  bool locked{false};
  // The header is under the mouse.
  bool hover{false};
  // The row of the header, and the part of it that was drawn. Only that part
  // reacts to the mouse (see GlyphTabBar::GroupAt()).
  wxRect rect;
  wxRect chip;
};

/**
 * @brief Draws tabs with the colours of the terminal theme.
 *
 * The tabs look like the tabs of a browser. The current tab has the terminal
 * background, rounded corners and an outline on the outer sides, so it looks
 * like a part of the terminal next to it and still stands out from the bar.
 * The other tabs have no background and dimmed text, a tab under the mouse is
 * highlighted, and the close button is shown on the current tab and on the tab
 * under the mouse. The header of a group has the colour of the group: a full
 * row in a vertical bar, a small tab of the same shape in a horizontal one.
 *
 * The painter draws the tabs of a GlyphTabBar. With wxWidgets 3.3 and later,
 * GlyphTabArt uses it to draw the tabs of a wxAuiNotebook. The shapes are
 * anti-aliased when a wxGraphicsContext is available.
 *
 * The painter does not follow the system colours. To change the colours, for
 * example after a theme change, make a new painter.
 */
class GlyphTabPainter {
public:
  explicit GlyphTabPainter(const wxTerminalTheme &theme);
  ~GlyphTabPainter() = default;
  GlyphTabPainter(const GlyphTabPainter &other) = default;
  GlyphTabPainter &operator=(const GlyphTabPainter &other) = default;

  /// @p dips in pixels of @p wnd, like wxWindow::FromDIP(), and also scaled
  /// with the fonts. On GTK FromDIP() does not scale (the toolkit does), but a
  /// desktop can make only the fonts bigger (Xft.dpi, the text scaling of
  /// GNOME or KDE, WSLg): the sizes around the text then grow with it. All
  /// the sizes of the tabs and of the bar use it.
  static int GlyphFromDIP(const wxWindow *wnd, int dips);

  // The font of the labels.
  void SetFont(const wxFont &font) { m_font = font; }
  const wxFont &GetFont() const { return m_font; }

  // The colours come from the theme: these only change the text colours.
  void SetNormalColour(const wxColour &colour);
  void SetActiveColour(const wxColour &colour);
  const wxColour &GetActiveColour() const { return m_fgActive; }
  const wxColour &GetDimmedColour() const { return m_fgDimmed; }
  // The outline of the current tab, on its outer sides. The default (an
  // invalid colour) is the colour of the tab itself: no outline is seen.
  void SetOutlineColour(const wxColour &colour) { m_outline = colour; }
  // The colour behind the tabs. The hover colour is derived from it; the
  // current tab stays the terminal background.
  void SetBarColour(const wxColour &colour);
  // A transparent bar: DrawBarBackground() does not fill the bar (it draws the
  // line along the pages only), so what is behind the bar shows between the
  // tabs. The tabs are drawn as before. A GlyphBook made with a transparent
  // tab bar (see its constructor) sets it on its painter.
  void SetTransparentBar(bool transparent) { m_transparentBar = transparent; }
  bool IsTransparentBar() const { return m_transparentBar; }

  // Keep the height of an icon of @p size DIPs in every tab, also in tabs
  // without one, so a tab does not get higher when an icon is added (for
  // example a status icon). 0 (the default) reserves nothing.
  void SetReservedIconSize(int size) { m_reservedIconSize = size; }
  int GetReservedIconSize() const { return m_reservedIconSize; }

  // The space above and below the label of a tab, in DIPs. It sets the height
  // of the tabs and of the group headers. std::nullopt (the default) uses the
  // value of the platform.
  void SetPaddingY(std::optional<int> dip) { m_paddingY = dip; }
  std::optional<int> GetPaddingY() const { return m_paddingY; }

  // The grey of the palette of GlyphBook.
  static wxColour DefaultGroupColour() { return wxColour(0x5f, 0x63, 0x68); }
  // The colour a group with @p colour is drawn with. An invalid colour gives
  // the colour of the bar, lighter on a dark bar and darker on a light one, so
  // it follows the theme.
  wxColour GetGroupColour(const wxColour &colour) const;

  /**
   * Draw a tab in @p rect. @p inner is the side of the tab next to the
   * terminal: wxBOTTOM for tabs above the terminal, wxTOP for tabs below it,
   * wxRIGHT for a bar on the left, wxLEFT for a bar on the right. Sets
   * tab.rect and the rectangles of the buttons of @p tab (an empty rectangle
   * for a button that is not shown).
   */
  void DrawTab(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab, const wxRect &rect,
               wxDirection inner);
  // The background of a tab bar (@p rect), with the line along its side
  // @p inner, next to the terminal.
  void DrawBarBackground(wxDC &dc, wxWindow *wnd, const wxRect &rect,
                         wxDirection inner);
  // The button that opens the list of the tabs, in @p rect. @p hot is true
  // while the mouse is on it.
  void DrawDropDownButton(wxDC &dc, wxWindow *wnd, const wxRect &rect,
                          bool hot);
  // The header of a group, in the row @p row: filled with the colour of the
  // group and with an outline of it, with a minus (open) or a plus (collapsed)
  // and the name in a smaller font, in a colour that can be read on it. It is
  // as high as a line of that font plus 3 DIPs above and below
  // (GetGroupHeaderHeight()). A click on it collapses or opens the group. Sets
  // group.rect (@p row) and group.chip (the part that is drawn).
  //
  // In a vertical bar every group has one, in the row before its first tab: a
  // plain rectangle, the whole row. In a horizontal bar only a collapsed group
  // has one: a small tab as wide as its content (GetGroupHeaderWidth()), with
  // rounded corners on the outer side, on the side @p inner of the row, next
  // to the pages.
  void DrawGroupHeader(wxDC &dc, wxWindow *wnd, GlyphGroupInfo &group,
                       const wxRect &row, wxDirection inner);
  // The line of the colour of a group (see GetGroupColour()) along the side of
  // the bar that is next to the pages. The line is over the tabs of the group.
  // A collapsed group has no line. Draw it after the tabs, or what a tab draws
  // (for example the hover) covers it. @p span is the part of the bar they
  // take.
  void DrawGroupLine(wxDC &dc, wxWindow *wnd, const wxRect &span,
                     const wxColour &colour, wxDirection inner);
  // The part of the row @p row that the header of a group takes (see
  // DrawGroupHeader()): the whole row in a vertical bar, the small tab in a
  // horizontal one. It is the area that reacts to the mouse (group.chip).
  // GlyphTabBar sets it in its layout, so it is right also before a paint.
  wxRect GetGroupHeaderRect(wxWindow *wnd, const wxRect &row,
                            wxDirection inner) const;
  // The height of the header of a group (see DrawGroupHeader()): the row in a
  // vertical bar, the small tab in a horizontal one.
  int GetGroupHeaderHeight(wxWindow *wnd);
  // The width of the header of a collapsed group in a horizontal bar, with the
  // gaps at both ends (see DrawGroupHeader()).
  int GetGroupHeaderWidth(wxWindow *wnd, const GlyphGroupInfo &group);
  // The size of a tab in a horizontal bar.
  wxSize GetTabSize(wxWindow *wnd, const GlyphTabInfo &tab);
  // The height of a row of a vertical tab bar.
  int GetVerticalTabHeight(wxWindow *wnd, const GlyphTabInfo &tab);

private:
  // The part of the row @p rect that is painted. @p inner is the side next to
  // the terminal.
  wxRect GetShapeRect(wxWindow *wnd, const wxRect &rect,
                      wxDirection inner) const;
  // The background of a tab: a browser tab that goes into the terminal on the
  // side @p inner.
  void DrawShape(wxDC &dc, wxWindow *wnd, const GlyphTabInfo &tab,
                 const wxRect &shape, wxDirection inner) const;
  // The icon, the label and the buttons of a tab inside @p shape.
  void DrawContent(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                   const wxRect &shape);
  // The buttons at the end of @p shape. Returns the x where they start (the
  // end of the room of the label), or the end of @p shape without buttons.
  int DrawButtons(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                  const wxRect &shape);
  // The button that collapses the group of the tab, if it has one. It takes no
  // room (it is not in GetButtonsWidth()): it is drawn after the label, over
  // its end, and only on the tab under the mouse.
  void DrawCollapseButton(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                          const wxRect &shape);
  // The size of a button, and the width of all the buttons of @p tab (0
  // without buttons).
  wxSize ButtonSize(wxWindow *wnd, const GlyphTabButton &button) const;
  int GetButtonsWidth(wxWindow *wnd, const GlyphTabInfo &tab) const;
  // The height of a line of the tab font.
  int LineHeight(wxWindow *wnd) const;
  // The width of a line (a pen, an outline, a strip): @p dips with
  // GlyphFromDIP(), and at least @p least pixels, so it is never 0.
  static int LineWidth(const wxWindow *wnd, int dips = 1, int least = 1);
  // The font of the name on the header of a group: smaller than the tab font.
  wxFont HeaderFont() const;
  // The height of a line of HeaderFont().
  int HeaderLineHeight(wxWindow *wnd) const;
  // The height of the small tab of the header of a group, without the gaps
  // around it.
  int HeaderTabHeight(wxWindow *wnd) const;
  // The size of the plus or the minus on the header of a group, in logical
  // pixels: 3/4 of HeaderLineHeight(), and at least 8 DIPs.
  int HeaderIndicatorSize(wxWindow *wnd) const;
  // The plus (or the minus) as a bitmap of @p size logical pixels, drawn from
  // an SVG that is made in memory. It has the content scale factor of @p wnd,
  // so it is sharp on Retina screens. It is empty without SVG support.
  wxBitmap GetIndicatorBitmap(wxWindow *wnd, bool collapsed,
                              const wxColour &colour, int size);
  // The space above and below the label, in pixels.
  int PaddingY(wxWindow *wnd) const;
  // The colours to draw @p tab with: its own, or the ones of the painter.
  struct TabColours {
    wxColour fill;   // The background; not valid for a tab with no background.
    wxColour text;   // The label and the close button.
    wxColour dimmed; // The close button of a tab that is not under the mouse.
  };
  TabColours ColoursOf(const GlyphTabInfo &tab) const;
  // The colour of the outline of the current tab @p tab, which is filled with
  // @p fill.
  wxColour OutlineOf(const GlyphTabInfo &tab, const wxColour &fill) const;
  // The size of the icon, the label and the buttons, without the padding.
  wxSize GetContentSize(wxWindow *wnd, const GlyphTabInfo &tab) const;

  int m_reservedIconSize{0};
  std::optional<int> m_paddingY{std::nullopt}; // See SetPaddingY().
  bool m_transparentBar{false}; // See SetTransparentBar().
  wxFont m_font;
  wxColour m_bgBar;      // Behind the tabs.
  wxColour m_bgActive;   // The current tab.
  wxColour m_bgHover;    // A tab under the mouse.
  wxColour m_bgTerminal; // The terminal background, for the current tab.
  // The text colour of the theme, for the derived colours.
  wxColour m_fgTheme;
  wxColour m_outline;  // Around the current tab; invalid: its own colour.
  wxColour m_fgActive; // Text of the current tab.
  wxColour m_fgNormal; // Text of the other tabs.
  wxColour m_fgDimmed; // Buttons of the other tabs.
  wxColour m_fgHover;  // Text of a tab under the mouse.
  // The signs that were made: by collapsed, colour, size and scale factor.
  std::map<std::tuple<bool, unsigned long, int, double>, wxBitmap>
      m_indicatorCache;
};
