#include "GlyphTabPainter.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <wx/control.h>
#include <wx/dc.h>
#include <wx/dcclient.h>
#include <wx/graphics.h>
#include <wx/window.h>

#ifdef __WXGTK__
// From <gdk/gdk.h>. The GTK headers are not on our include path, and these
// functions are in libgdk, which we link anyway (see also main.cpp).
extern "C" {
struct _GdkScreen;
_GdkScreen *gdk_screen_get_default(void);
double gdk_screen_get_resolution(_GdkScreen *screen);
}
#endif

namespace {

// How much bigger the fonts are than FromDIP() says: on GTK the resolution of
// the fonts, in logical pixels (Xft.dpi, or the text scaling of the desktop,
// times 96), over 96. 1 elsewhere: FromDIP() includes the scaling of the
// fonts there.
double FontScale() {
#ifdef __WXGTK__
  _GdkScreen *screen = gdk_screen_get_default();
  const double dpi = screen ? gdk_screen_get_resolution(screen) : -1.0;
  if (dpi > 0) {
    return dpi / 96.0;
  }
#endif
  return 1.0;
}

// Space in DIPs.
constexpr int kMargin = 4;
// The space between the label and the buttons.
constexpr int kButtonGap = 16;
constexpr int kPaddingX = 12;
// The right padding of a tab with buttons, so the close button sits near the
// end. The highlight of the button still fits inside the rounded corners.
constexpr int kButtonPaddingX = 6;
// The highlight around the close button is this much wider than the button.
constexpr int kCloseHighlightGrow = 4;
constexpr int kCloseHighlightRadius = 4;
// The size of the close button, in DIPs.
constexpr int kCloseSize = 16;
// The least width of the header of a group in a horizontal bar, in DIPs.
constexpr int kMinHeaderWidth = 36;
// The plus on the header of a group tells if the group is collapsed or not.
// It is 3/4 of the line height of the tab font, so it keeps its size next to
// the name on all platforms, but not less than this, in DIPs. The space between
// it and the name is also in DIPs.
constexpr int kMinIndicatorSize = 8;
constexpr int kIndicatorGap = 8;
#ifdef __WXGTK__
constexpr int kPaddingY = 10;
#else
constexpr int kPaddingY = 6;
#endif

// Browser: the space between the outer edge of the bar and the tab.
constexpr int kTopGap = 4;
// The radius of the corners of the current tab and of the highlight.
constexpr int kTabRadius = 8;
// Pills: the space around a pill, which is the gap between two pills, and the
// radius of its corners.
constexpr int kPillGapX = 3;
constexpr int kPillGapY = 4;
constexpr int kPillRadius = 2;
// Pills in a vertical bar: the space between a pill and the sides of the bar,
// and above and below a pill.
constexpr int kVPillGapX = 6;
constexpr int kVPillGapY = 2;

// The chip of a collapsed group is a small pill: how far it is from the sides of
// its row, in DIPs, in a horizontal bar and in a vertical one.
constexpr int kChipInsetX = 2;
constexpr int kChipInsetY = 4;
constexpr int kVChipInsetX = 6;
constexpr int kVChipInsetY = 3;
// The space at each side of the content of the pill in a vertical bar, in DIPs.
constexpr int kChipPaddingX = 8;


// The corners of a rectangle that are rounded (see DrawRoundedRect()).
enum Corner {
  kTopLeft = 1,
  kTopRight = 2,
  kBottomRight = 4,
  kBottomLeft = 8,
  kAllCorners = kTopLeft | kTopRight | kBottomRight | kBottomLeft
};

bool IsDark(const wxColour &c) {
  // Perceived luminance (ITU-R BT.601)
  double luminance = 0.299 * c.Red() + 0.587 * c.Green() + 0.114 * c.Blue();
  return luminance < 128.0;
}

// The colour @p t (0 to 1) of the way from @p a to @p b.
wxColour Mix(const wxColour &a, const wxColour &b, double t) {
  const auto mix = [t](unsigned char x, unsigned char y) {
    return static_cast<unsigned char>(x + (y - x) * t + 0.5);
  };
  return wxColour(mix(a.Red(), b.Red()), mix(a.Green(), b.Green()),
                  mix(a.Blue(), b.Blue()));
}

// The colour @p t (0 to 1) of the way from @p bg to black or to white, the one
// that is far from the brightness of @p bg. Text in it is readable on @p bg,
// whatever the theme text colour is.
wxColour TextOn(const wxColour &bg, double t) {
  const double luminance =
      0.299 * bg.Red() + 0.587 * bg.Green() + 0.114 * bg.Blue();
  return Mix(bg, luminance < 128.0 ? *wxWHITE : *wxBLACK, t);
}

// The strip of @p width pixels along the side @p inner of @p rect: the side
// next to the terminal (see DrawPageTab()).
wxRect InnerStrip(const wxRect &rect, wxDirection inner, int width) {
  switch (inner) {
  case wxBOTTOM:
    return wxRect(rect.x, rect.GetBottom() + 1 - width, rect.width, width);
  case wxTOP:
    return wxRect(rect.x, rect.y, rect.width, width);
  case wxRIGHT:
    return wxRect(rect.GetRight() + 1 - width, rect.y, width, rect.height);
  default:
    return wxRect(rect.x, rect.y, width, rect.height);
  }
}

bool IsHorizontal(wxDirection inner) {
  return inner == wxTOP || inner == wxBOTTOM;
}

// A rectangle with rounded @p corners (a mask of Corner) of @p radius.
void AddRoundedRect(wxGraphicsPath &path, double x, double y, double w,
                    double h, double radius, int corners) {
  const double r = std::min({radius, w / 2, h / 2});
  const auto rr = [&](int corner) { return (corners & corner) ? r : 0.0; };
  path.MoveToPoint(x + rr(kTopLeft), y);
  path.AddLineToPoint(x + w - rr(kTopRight), y);
  if (corners & kTopRight) {
    path.AddArcToPoint(x + w, y, x + w, y + r, r);
  }
  path.AddLineToPoint(x + w, y + h - rr(kBottomRight));
  if (corners & kBottomRight) {
    path.AddArcToPoint(x + w, y + h, x + w - r, y + h, r);
  }
  path.AddLineToPoint(x + rr(kBottomLeft), y + h);
  if (corners & kBottomLeft) {
    path.AddArcToPoint(x, y + h, x, y + h - r, r);
  }
  path.AddLineToPoint(x, y + rr(kTopLeft));
  if (corners & kTopLeft) {
    path.AddArcToPoint(x, y, x + r, y, r);
  }
  path.CloseSubpath();
}

// Fill @p rect with @p fill, with the @p corners (a mask of Corner) rounded
// with @p radius. With @p outline valid, a line of @p outlineWidth pixels is
// drawn inside the edge. The shape is anti-aliased (wxDC curves are jagged on
// Windows); without a graphics context it is drawn with the wxDC.
void DrawRoundedRect(wxDC &dc, const wxRect &rect, int radius, int corners,
                     const wxColour &fill, const wxColour &outline = {},
                     int outlineWidth = 1) {
  std::unique_ptr<wxGraphicsContext> gc{
      wxGraphicsContext::CreateFromUnknownDC(dc)};
  if (!gc) {
    dc.SetBrush(fill);
    dc.SetPen(outline.IsOk() ? wxPen(outline, outlineWidth)
                             : *wxTRANSPARENT_PEN);
    // The corners that are not rounded are drawn outside of the clipping
    // rectangle.
    wxRect r = rect;
    if (!(corners & (kTopLeft | kTopRight))) {
      r.y -= radius;
      r.height += radius;
    }
    if (!(corners & (kBottomLeft | kBottomRight))) {
      r.height += radius;
    }
    if (!(corners & (kTopLeft | kBottomLeft))) {
      r.x -= radius;
      r.width += radius;
    }
    if (!(corners & (kTopRight | kBottomRight))) {
      r.width += radius;
    }
    wxDCClipper clip(dc, rect);
    dc.DrawRoundedRectangle(r, radius);
    return;
  }

  gc->SetBrush(wxBrush(fill));
  double inset = 0;
  if (outline.IsOk()) {
    gc->SetPen(wxPen(outline, outlineWidth));
    // The line is centred on the path: keep it inside the rectangle, and
    // sharp.
    inset = outlineWidth / 2.0;
  } else {
    gc->SetPen(*wxTRANSPARENT_PEN);
  }
  wxGraphicsPath path = gc->CreatePath();
  AddRoundedRect(path, rect.x + inset, rect.y + inset, rect.width - 2 * inset,
                 rect.height - 2 * inset, radius, corners);
  gc->DrawPath(path);
}

// The close button: an X in the middle of @p rect, and with @p highlight
// valid, a filled rounded square around it. Both are anti-aliased (small
// wxDC curves are jagged on Windows); without a graphics context they are
// drawn with the wxDC. The square is @p grow pixels wider than @p rect, with
// corners of
// @p radius; the X keeps its size. With @p collapse it is the button that
// collapses a group: the same, with a minus instead of the X.
void DrawCloseButton(wxDC &dc, const wxRect &rect, const wxColour &highlight,
                     int grow, int radius, const wxColour &cross,
                     bool collapse = false) {
  std::unique_ptr<wxGraphicsContext> gc{
      wxGraphicsContext::CreateFromUnknownDC(dc)};
  if (!gc) {
    if (highlight.IsOk()) {
      dc.SetBrush(highlight);
      dc.SetPen(*wxTRANSPARENT_PEN);
      dc.DrawRoundedRectangle(rect.Inflate(grow / 2, grow / 2), radius);
    }
    const int cx = rect.x + rect.width / 2;
    const int cy = rect.y + rect.height / 2;
    const int half = std::max(1, std::min(rect.width, rect.height) / 5);
    dc.SetPen(
        wxPen(cross, std::max(1, std::min(rect.width, rect.height) / 10)));
    if (collapse) {
      dc.DrawLine(cx - half, cy, cx + half, cy);
      return;
    }
    dc.DrawLine(cx - half, cy - half, cx + half, cy + half);
    dc.DrawLine(cx - half, cy + half, cx + half, cy - half);
    return;
  }

  const double diameter = std::min(rect.width, rect.height);
  const double cx = rect.x + rect.width / 2.0;
  const double cy = rect.y + rect.height / 2.0;
  if (highlight.IsOk()) {
    const double side = diameter + grow;
    gc->SetBrush(wxBrush(highlight));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->DrawRoundedRectangle(cx - side / 2, cy - side / 2, side, side, radius);
  }
  // The X takes a little less than half of the button.
  const double half = diameter * 0.2;
  gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(cross)
                               .Width(std::max(1.0, diameter / 10))
                               .Cap(wxCAP_ROUND)));
  if (collapse) {
    gc->StrokeLine(cx - half, cy, cx + half, cy);
    return;
  }
  gc->StrokeLine(cx - half, cy - half, cx + half, cy + half);
  gc->StrokeLine(cx - half, cy + half, cx + half, cy - half);
}

} // namespace

int GlyphTabPainter::GlyphFromDIP(const wxWindow *wnd, int dips) {
  const int pixels = wnd->FromDIP(dips);
  const double scale = FontScale();
  return scale == 1.0 ? pixels
                      : static_cast<int>(std::lround(pixels * scale));
}

int GlyphTabPainter::LineWidth(const wxWindow *wnd, int dips, int least) {
  return std::max(least, GlyphFromDIP(wnd, dips));
}

GlyphTabPainter::GlyphTabPainter(const wxTerminalTheme &theme, Style style)
    : m_style(style), m_font(*wxNORMAL_FONT), m_fgActive(theme.fg) {
  m_bgTerminal = theme.bg;
  m_fgTheme = theme.fg;
  if (m_style == Style::Pills) {
    // The bar looks like the terminal.
    SetBarColour(theme.bg);
  } else {
    // The bar is darker than the terminal, like the bar of a browser.
    const double luminance = 0.299 * theme.bg.Red() + 0.587 * theme.bg.Green() +
                             0.114 * theme.bg.Blue();
    SetBarColour(Mix(theme.bg, *wxBLACK, luminance < 128.0 ? 0.35 : 0.08));
  }
}

void GlyphTabPainter::SetBarColour(const wxColour &colour) {
  // Both styles use the same colours: the current tab is the terminal
  // background, and a hovered tab is a mix of the bar and the text colour.
  // Only the shape and the outline differ.
  m_bgBar = colour;
  m_bgActive = m_bgTerminal;
  m_bgHover = Mix(colour, m_fgTheme, 0.12);
  // The text of the other tabs and their buttons is drawn on the bar, and the
  // text of a hovered tab on the hover colour. Their colours are chosen for
  // contrast with that background: a light text on a dark bar and a dark text
  // on a light bar, whatever the text colour of the theme is.
  m_fgNormal = TextOn(colour, 0.6);
  m_fgDimmed = TextOn(colour, 0.4);
  m_fgHover = TextOn(m_bgHover, 0.85);
}

void GlyphTabPainter::SetNormalColour(const wxColour &colour) {
  m_fgNormal = colour;
}

void GlyphTabPainter::SetActiveColour(const wxColour &colour) {
  m_fgActive = colour;
}

void GlyphTabPainter::DrawBarBackground(wxDC &dc, wxWindow *wnd,
                                        const wxRect &rect, wxDirection inner) {
  dc.SetPen(*wxTRANSPARENT_PEN);
  if (!m_transparentBar) {
    dc.SetBrush(m_bgBar);
    dc.DrawRectangle(rect);
  }
  // A line along the side next to the pages. The current tab covers it (see
  // DrawShape()), so it is not drawn under it. Pills have it only in a
  // vertical bar.
  if (m_style == Style::Browser || !IsHorizontal(inner)) {
    // Without an outline colour the line is the colour of the current tab, so
    // it is not seen next to it.
    dc.SetBrush(m_style == Style::Pills ? m_bgHover
                : m_outline.IsOk()      ? m_outline
                                        : m_bgActive);
    dc.DrawRectangle(InnerStrip(rect, inner, LineWidth(wnd)));
  }
}

void GlyphTabPainter::DrawTab(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                              const wxRect &rect, wxDirection inner) {
  wxDCClipper clip(dc, rect);
  tab.rect = rect;
  const wxRect shape = GetShapeRect(wnd, rect, inner);
  DrawShape(dc, wnd, tab, shape, inner);
  DrawContent(dc, wnd, tab, shape);
}

void GlyphTabPainter::DrawDropDownButton(wxDC &dc, wxWindow *wnd,
                                         const wxRect &rect, bool hot) {
  if (hot) {
    wxRect box = rect;
    box.Deflate(GlyphFromDIP(wnd, 3), GlyphFromDIP(wnd, 5));
    DrawRoundedRect(dc, box, GlyphFromDIP(wnd, kCloseHighlightRadius), kAllCorners,
                    m_bgHover);
  }
  const wxColour &fg = hot ? m_fgHover : m_fgNormal;
  const double cx = rect.x + rect.width / 2.0;
  const double cy = rect.y + rect.height / 2.0;
  const double half = GlyphFromDIP(wnd, 4);
  std::unique_ptr<wxGraphicsContext> gc{
      wxGraphicsContext::CreateFromUnknownDC(dc)};
  if (gc) {
    gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(fg)
                                 .Width(LineWidth(wnd) * 1.4)
                                 .Cap(wxCAP_ROUND)
                                 .Join(wxJOIN_ROUND)));
    wxGraphicsPath path = gc->CreatePath();
    path.MoveToPoint(cx - half, cy - half / 2);
    path.AddLineToPoint(cx, cy + half / 2);
    path.AddLineToPoint(cx + half, cy - half / 2);
    gc->StrokePath(path);
    return;
  }
  dc.SetPen(wxPen(fg, LineWidth(wnd)));
  dc.DrawLine(int(cx - half), int(cy - half / 2), int(cx), int(cy + half / 2));
  dc.DrawLine(int(cx), int(cy + half / 2), int(cx + half), int(cy - half / 2));
}

// The row @p rect without the gap on its outer side (the side away from the
// terminal): the shape of a tab of the Browser style, which touches the
// terminal on the inner side.
static wxRect WithoutOuterGap(wxWindow *wnd, const wxRect &rect,
                              wxDirection inner) {
  wxRect shape = rect;
  const int gap = GlyphTabPainter::GlyphFromDIP(wnd, kTopGap);
  switch (inner) {
  case wxBOTTOM:
    shape.y += gap;
    shape.height -= gap;
    break;
  case wxTOP:
    shape.height -= gap;
    break;
  case wxRIGHT:
    shape.x += gap;
    shape.width -= gap;
    break;
  default:
    shape.width -= gap;
    break;
  }
  return shape;
}

// The corners on the outer side (the side away from the terminal): the ones
// that are rounded in the Browser look.
static int OuterCorners(wxDirection inner) {
  switch (inner) {
  case wxBOTTOM:
    return kTopLeft | kTopRight;
  case wxTOP:
    return kBottomLeft | kBottomRight;
  case wxRIGHT:
    return kTopLeft | kBottomLeft;
  default:
    return kTopRight | kBottomRight;
  }
}

wxRect GlyphTabPainter::GetShapeRect(wxWindow *wnd, const wxRect &rect,
                                     wxDirection inner) const {
  wxRect shape = rect;
  if (m_style == Style::Pills) {
    // There is a gap around the pill.
    if (IsHorizontal(inner)) {
      shape.Deflate(GlyphFromDIP(wnd, kPillGapX), GlyphFromDIP(wnd, kPillGapY));
    } else {
      shape.Deflate(GlyphFromDIP(wnd, kVPillGapX), GlyphFromDIP(wnd, kVPillGapY));
    }
    return shape;
  }

  // Browser: the tab is a little away from the outer edge of the bar, and
  // touches the terminal on the inner edge.
  return WithoutOuterGap(wnd, rect, inner);
}

wxColour GlyphTabPainter::OutlineOf(const GlyphTabInfo &tab,
                                    const wxColour &fill) const {
  // The current tab of a group has the colour of the group. Other tabs have
  // the outline colour, and the colour of the tab itself when there is none.
  if (tab.groupColour.IsOk()) {
    return tab.groupColour;
  }
  return m_outline.IsOk() ? m_outline : fill;
}

void GlyphTabPainter::DrawShape(wxDC &dc, wxWindow *wnd,
                                const GlyphTabInfo &tab, const wxRect &shape,
                                wxDirection inner) const {
  const wxColour fill = ColoursOf(tab).fill;
  if (m_style == Style::Pills) {
    if (fill.IsOk()) {
      // The current pill has a thin outline.
      DrawRoundedRect(dc, shape, GlyphFromDIP(wnd, kPillRadius), kAllCorners, fill,
                      tab.active ? OutlineOf(tab, fill) : wxColour{},
                      LineWidth(wnd));
    }
    return;
  }

  if (fill.IsOk()) {
    // Rounded corners on the outer side only. The inner side touches the
    // terminal, so the tab looks like a part of it, also when it is hovered.
    const int corners = OuterCorners(inner);
    const int radius = GlyphFromDIP(wnd, kTabRadius);
    const int width = LineWidth(wnd);
    if (!tab.active) {
      // The hovered tab stops above the line along the side next to the pages,
      // so the line is still visible under it.
      wxRect hover = shape;
      switch (inner) {
      case wxBOTTOM:
        hover.height -= width;
        break;
      case wxTOP:
        hover.y += width;
        hover.height -= width;
        break;
      case wxRIGHT:
        hover.width -= width;
        break;
      default:
        hover.x += width;
        hover.width -= width;
        break;
      }
      DrawRoundedRect(dc, hover, radius, corners, fill);
      return;
    }
    // The current tab has the outline colour on its outer sides, so it stands
    // out from the bar (the colours of the bar and the tab can be close).
    DrawRoundedRect(dc, shape, radius, corners, fill, OutlineOf(tab, fill),
                    width);
    // The side next to the terminal has no outline: paint it with the tab
    // colour, so the tab joins the terminal.
    // The strip stops one line-width before each end of the side, so the two
    // outline sides keep their colour down to the line along the tab.
    wxRect strip = InnerStrip(shape, inner, width);
    if (IsHorizontal(inner)) {
      strip.x += width;
      strip.width -= 2 * width;
    } else {
      strip.y += width;
      strip.height -= 2 * width;
    }
    dc.SetBrush(fill);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(strip);
  }
}

void GlyphTabPainter::DrawContent(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                                  const wxRect &shape) {
  // The icon, if any.
  int xStart = shape.x + GlyphFromDIP(wnd, kPaddingX);
  if (tab.bitmap.IsOk()) {
    const wxBitmap bmp = tab.bitmap.GetBitmapFor(wnd);
    const wxSize bitmapSize = bmp.GetLogicalSize();
    dc.DrawBitmap(bmp, xStart, shape.y + (shape.height - bitmapSize.y) / 2,
                  true);
    xStart += bitmapSize.x + GlyphFromDIP(wnd, kMargin);
  }

  const int xEnd = DrawButtons(dc, wnd, tab, shape);

  // The text.
  // The current tab uses the normal font too: AUI makes the selected font
  // bold, and the bold measuring font would make every tab wider.
  dc.SetFont(m_font);
  dc.SetTextForeground(ColoursOf(tab).text);
  // The width of the tab comes from GetTextExtent(). Ellipsize() adds up the
  // width of each character, which on Windows is a few pixels more, so it would
  // cut a label that has all the room it measured. Use it only when the label
  // really does not fit.
  const int textRoom = std::max(xEnd - xStart, 0);
  wxString text = tab.caption;
  if (dc.GetTextExtent(text).x > textRoom) {
    text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, textRoom);
  }
  // The height of the font, not of the text, so labels with and without
  // emoji are on the same line.
  const int textHeight = dc.GetCharHeight();
  dc.DrawText(text, xStart, shape.y + (shape.height - textHeight) / 2);

  // Over the label, so after it.
  DrawCollapseButton(dc, wnd, tab, shape);
}

int GlyphTabPainter::GetButtonsWidth(wxWindow *wnd,
                                     const GlyphTabInfo &tab) const {
  int width = 0;
  for (const auto &button : tab.buttons) {
    // The button of the group takes no room: it is drawn over the label (see
    // DrawCollapseButton()).
    if (!button.collapse) {
      width += ButtonSize(wnd, button).x;
    }
  }
  return width;
}

wxSize GlyphTabPainter::ButtonSize(wxWindow *wnd,
                                   const GlyphTabButton &button) const {
  if (button.close || button.collapse) {
    // At least as tall as the text. On GTK and macOS FromDIP() does not scale
    // (the toolkit does), and a desktop that scales only the fonts (Xft.dpi,
    // the text scaling of GNOME or KDE, WSLg) would get a tiny X next to big
    // text. With a normal font the line is about 16 pixels: no change.
    const int side = std::max(GlyphFromDIP(wnd, kCloseSize), LineHeight(wnd));
    return wxSize(side, side);
  }
  return button.bitmap.IsOk() ? button.bitmap.GetBitmapFor(wnd).GetLogicalSize()
                              : wxSize();
}

int GlyphTabPainter::LineHeight(wxWindow *wnd) const {
  // The window measures the text, so this works also while a paint event runs.
  int lineHeight = 0;
  wnd->GetTextExtent(wxS("Xg"), nullptr, &lineHeight, nullptr, nullptr,
                     &m_font);
  return lineHeight;
}

int GlyphTabPainter::DrawButtons(wxDC &dc, wxWindow *wnd, GlyphTabInfo &tab,
                                 const wxRect &shape) {
  // The buttons, at the right end. Their room is always kept, so the width of
  // a tab does not change when the mouse moves over it, but they are drawn only
  // on the current tab and on the tab under the mouse.
  const int buttonsWidth = GetButtonsWidth(wnd, tab);
  int xEnd = shape.x + shape.width -
             GlyphFromDIP(wnd, buttonsWidth ? kButtonPaddingX : kPaddingX);
  if (!buttonsWidth) {
    return xEnd;
  }

  const bool showButtons = tab.active || tab.hover;
  xEnd -= buttonsWidth;
  int buttonX = xEnd;
  for (auto &button : tab.buttons) {
    if (button.collapse) {
      continue; // Drawn over the label, after it.
    }
    const wxSize buttonSize = ButtonSize(wnd, button);
    if (!showButtons) {
      // An empty rectangle cannot be clicked.
      button.rect = wxRect();
      buttonX += buttonSize.x;
      continue;
    }
    button.rect = wxRect(buttonX, shape.y + (shape.height - buttonSize.y) / 2,
                         buttonSize.x, buttonSize.y);
    // The state is a bit mask: a pressed button is also hovered.
    const bool pressed = (button.state & GlyphTabButton::kPressed) != 0;
    if (pressed) {
      // Move a pressed button a little, so it looks pressed.
      button.rect.Offset(1, 1);
    }
    if (button.close) {
      // The X is dimmed; while the mouse is over it, it is in the text
      // colour, inside a rounded square. The square is darker while the
      // button is pressed.
      const bool hot = pressed || (button.state & GlyphTabButton::kHover) != 0;
      const TabColours colours = ColoursOf(tab);
      const wxColour &tabBg = colours.fill;
      // The text colour of the tab, for the X on it.
      const wxColour &tabFg = colours.text;
      wxColour highlight;
      if (hot) {
        highlight = Mix(tabBg, tabFg, 0.25);
        if (pressed) {
          highlight = Mix(highlight, *wxBLACK, 0.25);
        }
      }
      DrawCloseButton(
          dc, button.rect, highlight, GlyphFromDIP(wnd, kCloseHighlightGrow),
          GlyphFromDIP(wnd, kCloseHighlightRadius), hot ? tabFg : colours.dimmed);
    } else if (button.bitmap.IsOk()) {
      dc.DrawBitmap(button.bitmap.GetBitmapFor(wnd), button.rect.GetPosition(),
                    true);
    }
    buttonX += buttonSize.x;
  }
  return xEnd - GlyphFromDIP(wnd, kButtonGap);
}

void GlyphTabPainter::DrawCollapseButton(wxDC &dc, wxWindow *wnd,
                                         GlyphTabInfo &tab,
                                         const wxRect &shape) {
  for (auto &button : tab.buttons) {
    if (!button.collapse) {
      continue;
    }
    // An empty rectangle cannot be clicked: the button is only for the tab
    // under the mouse.
    button.rect = wxRect();
    if (!tab.hover) {
      continue;
    }
    // It is at the end of the label, before the other buttons, or at the end of
    // the tab when there are none. It has no room of its own: it is drawn over
    // the label, with the colour of the tab behind it so the text under it does
    // not show.
    const wxSize size = ButtonSize(wnd, button);
    const int buttonsWidth = GetButtonsWidth(wnd, tab);
    int right = shape.x + shape.width - GlyphFromDIP(wnd, kButtonPaddingX);
    if (buttonsWidth) {
      right -= buttonsWidth + GlyphFromDIP(wnd, kMargin);
    }
    button.rect = wxRect(std::max(right - size.x, shape.x),
                         shape.y + (shape.height - size.y) / 2, size.x, size.y);

    const TabColours colours = ColoursOf(tab);
    wxRect cover = button.rect;
    cover.Inflate(GlyphFromDIP(wnd, kMargin), 1);
    dc.SetBrush(colours.fill.IsOk() ? colours.fill : m_bgHover);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawRectangle(cover);

    // The state is a bit mask: a pressed button is also hovered.
    const bool pressed = (button.state & GlyphTabButton::kPressed) != 0;
    const bool hot = pressed || (button.state & GlyphTabButton::kHover) != 0;
    wxRect drawn = button.rect;
    if (pressed) {
      // Move a pressed button a little, so it looks pressed.
      drawn.Offset(1, 1);
    }
    wxColour highlight;
    if (hot) {
      highlight = Mix(colours.fill, colours.text, 0.25);
      if (pressed) {
        highlight = Mix(highlight, *wxBLACK, 0.25);
      }
    }
    DrawCloseButton(dc, drawn, highlight, GlyphFromDIP(wnd, kCloseHighlightGrow),
                    GlyphFromDIP(wnd, kCloseHighlightRadius),
                    hot ? colours.text : colours.dimmed, true);
  }
}

wxSize GlyphTabPainter::GetContentSize(wxWindow *wnd,
                                       const GlyphTabInfo &tab) const {
  // The window measures the text, so this works also while a paint event runs
  // (a wxClientDC cannot be used then on some platforms). The height of the
  // font is the height of a line, so labels with and without emoji have the
  // same height.
  wxSize size;
  wnd->GetTextExtent(tab.caption, &size.x, &size.y, nullptr, nullptr, &m_font);
  size.y = std::max(size.y, LineHeight(wnd));

  if (const int buttonsWidth = GetButtonsWidth(wnd, tab)) {
    size.x += GlyphFromDIP(wnd, kButtonGap) + buttonsWidth;
  }

  if (tab.bitmap.IsOk()) {
    const wxSize bitmapSize = tab.bitmap.GetPreferredLogicalSizeFor(wnd);
    size.x += bitmapSize.x + GlyphFromDIP(wnd, kMargin);
    if (m_reservedIconSize == 0) {
      size.IncTo(bitmapSize);
    }
  }
  if (m_reservedIconSize > 0) {
    // The height of an icon is reserved in every tab, with or without an icon,
    // so the tab does not change its height when an icon is added. The width
    // is not reserved: the icon takes room only when it is there.
    size.y = std::max(size.y, GlyphFromDIP(wnd, m_reservedIconSize));
  }
  return size;
}

GlyphTabPainter::TabColours
GlyphTabPainter::ColoursOf(const GlyphTabInfo &tab) const {
  if (tab.colours && tab.colours->bg.IsOk() && tab.colours->fg.IsOk()) {
    const wxColour &bg = tab.colours->bg;
    const wxColour &fg = tab.colours->fg;
    // The tab under the mouse is a little lighter or darker, like a group
    // header.
    return {tab.hover && !tab.active ? Mix(bg, fg, 0.15) : bg, fg,
            Mix(bg, fg, 0.6)};
  }
  return {tab.active  ? m_bgActive
          : tab.hover ? m_bgHover
                      : wxColour(),
          tab.active  ? m_fgActive
          : tab.hover ? m_fgHover
                      : m_fgNormal,
          m_fgDimmed};
}

int GlyphTabPainter::PaddingY(wxWindow *wnd) const {
  return GlyphFromDIP(wnd, m_paddingY.value_or(kPaddingY));
}

wxSize GlyphTabPainter::GetTabSize(wxWindow *wnd, const GlyphTabInfo &tab) {
  wxSize size = GetContentSize(wnd, tab);

  // Each padding converted on its own, not the conversion of the sum: the
  // drawing uses each padding once per side, and the two can differ by a pixel
  // with a scale like 105% or 150%. With buttons, the right one is smaller.
  size.x +=
      GlyphFromDIP(wnd, kPaddingX) +
      GlyphFromDIP(wnd, GetButtonsWidth(wnd, tab) ? kButtonPaddingX : kPaddingX);
  size.y += 2 * PaddingY(wnd);
  if (m_style == Style::Pills) {
    size.x += 2 * GlyphFromDIP(wnd, kPillGapX);
    size.y += 2 * GlyphFromDIP(wnd, kPillGapY);
  } else {
    size.y += GlyphFromDIP(wnd, kTopGap);
  }
  return size;
}

int GlyphTabPainter::GetVerticalTabHeight(wxWindow *wnd,
                                          const GlyphTabInfo &tab) {
  int height = GetContentSize(wnd, tab).y + 2 * PaddingY(wnd);
  if (m_style == Style::Pills) {
    height += 2 * GlyphFromDIP(wnd, kVPillGapY);
  }
  return height;
}

namespace {
// The header of a group is measured like a tab with the icon and the name of
// the group.
GlyphTabInfo HeaderTab(const GlyphGroupInfo &group) {
  GlyphTabInfo tab;
  tab.caption = group.name;
  tab.bitmap = group.bitmap;
  return tab;
}

// True if the header shows something after the plus: an icon or a name.
bool HasHeaderLabel(const GlyphGroupInfo &group) {
  return !group.name.empty() || group.bitmap.IsOk();
}
} // namespace

wxSize GlyphTabPainter::GetGroupHeaderSize(wxWindow *wnd,
                                           const GlyphGroupInfo &group) {
  wxSize size = GetTabSize(wnd, HeaderTab(group));
  // The plus, and the space after it when there is an icon or a name. The
  // chip is as high as the tab.
  size.x += IndicatorSize(wnd) +
            (HasHeaderLabel(group) ? GlyphFromDIP(wnd, kIndicatorGap) : 0);
  // A tab puts a margin after its icon. A header without a name has none.
  if (group.bitmap.IsOk() && group.name.empty()) {
    size.x -= GlyphFromDIP(wnd, kMargin);
  }
  // The pill is inset from the row at both ends (see DrawGroupHeader()). Without
  // this room the name would not fit in the pill, and it would be cut with an
  // ellipsis.
  size.x += 2 * GlyphFromDIP(wnd, kChipInsetX);
  size.x = std::max(size.x, GlyphFromDIP(wnd, kMinHeaderWidth));
  return size;
}

int GlyphTabPainter::GetVerticalGroupHeaderHeight(wxWindow *wnd,
                                                  const GlyphGroupInfo &group) {
  return GetVerticalTabHeight(wnd, HeaderTab(group));
}

int GlyphTabPainter::IndicatorSize(wxWindow *wnd) const {
  // From the font, not from the height of the chip: on macOS the chip is low
  // (small padding), and 40% of it made a plus half as high as the name.
  return std::max(GlyphFromDIP(wnd, kMinIndicatorSize),
                  LineHeight(wnd) * 3 / 4);
}

wxBitmap GlyphTabPainter::GetIndicatorBitmap(wxWindow *wnd, bool collapsed,
                                             const wxColour &colour, int size) {
  // @p size is in logical pixels. On macOS (Retina) a logical pixel is two
  // pixels of the screen: make the bitmap that big and give it the scale
  // factor, or it is scaled up and blurred. On Windows and GTK this is 1, as
  // logical pixels are already pixels of the screen there.
  const double scale = wnd->GetContentScaleFactor();
  const auto key = std::make_tuple(collapsed, colour.GetRGB(), size, scale);
  if (const auto found = m_indicatorCache.find(key);
      found != m_indicatorCache.end()) {
    return found->second;
  }
  // The SVG is made here, in memory: no file is needed. The sign has the colour
  // of the text of the chip. A plus is a collapsed group (it opens when it is
  // clicked), a minus is a group that is shown, like the button on the tabs of
  // a group.
  const wxString path = collapsed ? wxS("M8 3.5 V12.5 M3.5 8 H12.5")
                                  : wxS("M3.5 8 H12.5");
  const wxString svg =
      wxString::Format(wxS("<svg xmlns=\"http://www.w3.org/2000/svg\" "
                           "width=\"16\" height=\"16\" "
                           "viewBox=\"0 0 16 16\"><path d=\"%s\" fill=\"none\" "
                           "stroke=\"#%02x%02x%02x\" stroke-width=\"2\" "
                           "stroke-linecap=\"round\" "
                           "stroke-linejoin=\"round\"/></svg>"),
                       path, colour.Red(), colour.Green(), colour.Blue());
  const wxScopedCharBuffer data = svg.utf8_str();
  const wxBitmapBundle bundle =
      wxBitmapBundle::FromSVG(data.data(), wxSize(size, size));
  wxBitmap bitmap;
  if (bundle.IsOk()) {
    const int pixels = static_cast<int>(std::lround(size * scale));
    bitmap = bundle.GetBitmap(wxSize(pixels, pixels));
    if (bitmap.IsOk()) {
      bitmap.SetScaleFactor(scale);
    }
  }
  // Few sizes and colours are used, but do not let the cache grow without end.
  if (m_indicatorCache.size() > 64) {
    m_indicatorCache.clear();
  }
  m_indicatorCache[key] = bitmap;
  return bitmap;
}

// A plus in @p rect for a collapsed group, and a minus for a group that is
// shown. Used when the SVG one cannot be made. It is anti-aliased when a
// graphics context is available.
static void DrawGroupIndicator(wxDC &dc, const wxRect &rect, bool collapsed,
                               const wxColour &colour) {
  const double cx = rect.x + rect.width / 2.0;
  const double cy = rect.y + rect.height / 2.0;
  // The length of the arms from the middle: like the SVG, 9/16 of the square.
  const double half = rect.width * 9.0 / 32.0;

  std::unique_ptr<wxGraphicsContext> gc{
      wxGraphicsContext::CreateFromUnknownDC(dc)};
  if (gc) {
    gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(colour)
                                 .Width(std::max(1.0, rect.width / 8.0))
                                 .Cap(wxCAP_ROUND)));
    gc->StrokeLine(cx - half, cy, cx + half, cy);
    if (collapsed) {
      gc->StrokeLine(cx, cy - half, cx, cy + half);
    }
    return;
  }
  const int x = static_cast<int>(cx);
  const int y = static_cast<int>(cy);
  const int arm = static_cast<int>(half);
  dc.SetPen(wxPen(colour, std::max(1, rect.width / 8)));
  dc.DrawLine(x - arm, y, x + arm, y);
  if (collapsed) {
    dc.DrawLine(x, y - arm, x, y + arm);
  }
}

wxColour GlyphTabPainter::GetGroupColour(const wxColour &colour) const {
  if (colour.IsOk()) {
    return colour;
  }
  const double luminance =
      0.299 * m_bgBar.Red() + 0.587 * m_bgBar.Green() + 0.114 * m_bgBar.Blue();
  return m_bgBar.ChangeLightness(luminance < 128.0 ? 115 : 80);
}

void GlyphTabPainter::DrawGroupLine(wxDC &dc, wxWindow *wnd, const wxRect &span,
                                    const wxColour &colour, wxDirection inner) {
  // The line is along the side of the bar that is next to the pages: at the
  // bottom of a bar above the pages, at the top of a bar below them, on the
  // right of a bar on the left, and on the left of a bar on the right.
  // The same thickness as the outline of the current tab.
  const int width = LineWidth(wnd);
  wxRect line;
  switch (inner) {
  case wxBOTTOM:
    line = wxRect(span.x, span.GetBottom() + 1 - width, span.width, width);
    break;
  case wxTOP:
    line = wxRect(span.x, span.y, span.width, width);
    break;
  case wxRIGHT:
    line = wxRect(span.GetRight() + 1 - width, span.y, width, span.height);
    break;
  default:
    line = wxRect(span.x, span.y, width, span.height);
    break;
  }
  dc.SetBrush(GetGroupColour(colour));
  dc.SetPen(*wxTRANSPARENT_PEN);
  dc.DrawRectangle(line);
}

void GlyphTabPainter::DrawGroupHeader(wxDC &dc, wxWindow *wnd,
                                      GlyphGroupInfo &group, const wxRect &rect,
                                      wxDirection inner) {
  wxDCClipper clip(dc, rect);
  const wxColour colour = GetGroupColour(group.colour);
  const wxColour penColour =
      IsDark(colour) ? colour.ChangeLightness(115) : colour.ChangeLightness(85);

  // The same in both styles: a small pill, inset from the row and rounded all
  // around, with no gloss. It must not look like a tab: the current tab of a
  // group is the one big block of colour in the bar.
  wxRect chip = rect;
  if (IsHorizontal(inner)) {
    chip.Deflate(GlyphFromDIP(wnd, kChipInsetX), GlyphFromDIP(wnd, kChipInsetY));
  } else {
    chip.Deflate(GlyphFromDIP(wnd, kVChipInsetX),
                 GlyphFromDIP(wnd, kVChipInsetY));
  }
  const wxColour textColour = TextOn(colour, 0.92);
  const wxColour fill = group.hover && !group.locked
                            ? Mix(colour, TextOn(colour, 1.0), 0.15)
                            : colour;

  dc.SetFont(m_font);
  dc.SetTextForeground(textColour);
  const int padding =
      GlyphFromDIP(wnd, IsHorizontal(inner) ? kPaddingX : kChipPaddingX);
  const int indicator = IndicatorSize(wnd);
  const int gap = HasHeaderLabel(group) ? GlyphFromDIP(wnd, kIndicatorGap) : 0;
  // The icon, and the margin between it and the name.
  wxBitmap icon;
  int iconWidth = 0;
  if (group.bitmap.IsOk()) {
    icon = group.bitmap.GetBitmapFor(wnd);
    iconWidth = icon.GetLogicalWidth() +
                (group.name.empty() ? 0 : GlyphFromDIP(wnd, kMargin));
  }
  wxString text = group.name;
  // In a vertical bar the pill of a shown group fits its content (like the
  // label of a group in Firefox), from the start of the row, and is not as wide
  // as the bar. A collapsed group has no tabs under it: its pill takes the
  // whole row, like a tab, so it is easy to see and to click. In a horizontal
  // bar the row is already as wide as the header needs.
  if (!IsHorizontal(inner) && !group.collapsed) {
    const int natural = 2 * padding + indicator + gap + iconWidth +
                        (text.empty() ? 0 : dc.GetTextExtent(text).x);
    chip.width = std::min(chip.width, natural);
  }
  DrawRoundedRect(dc, chip, std::min(chip.width, chip.height) / 2, kAllCorners,
                  fill, penColour);
  // The row, and the pill in it: only the pill reacts to the mouse.
  group.rect = rect;
  group.chip = chip;

  // The plus of a group that cannot be collapsed is dimmed: a mix of the
  // colour of the text and the colour of the chip.
  const wxColour arrowColour =
      group.locked ? Mix(fill, textColour, 0.5) : textColour;

  const int room =
      std::max(chip.width - 2 * padding - indicator - gap - iconWidth, 0);
  if (dc.GetTextExtent(text).x > room) {
    text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, room);
  }
  const int textWidth = text.empty() ? 0 : dc.GetTextExtent(text).x;
  // The plus, the icon and the name together: centred in the pill.
  const int content = indicator + gap + iconWidth + textWidth;
  const int x = chip.x + (chip.width - content) / 2;
  const wxRect indicatorRect(x, chip.y + (chip.height - indicator) / 2,
                             indicator, indicator);
  const wxBitmap arrow =
      GetIndicatorBitmap(wnd, group.collapsed, arrowColour, indicator);
  if (arrow.IsOk()) {
    dc.DrawBitmap(arrow, indicatorRect.GetPosition(), true);
  } else {
    // No SVG support: draw the plus.
    DrawGroupIndicator(dc, indicatorRect, group.collapsed, arrowColour);
  }
  if (icon.IsOk()) {
    dc.DrawBitmap(icon, x + indicator + gap,
                  chip.y + (chip.height - icon.GetLogicalHeight()) / 2, true);
  }
  if (!text.empty()) {
    dc.DrawText(text, x + indicator + gap + iconWidth,
                chip.y + (chip.height - dc.GetCharHeight()) / 2);
  }
}
