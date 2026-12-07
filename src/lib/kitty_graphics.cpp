#include "kitty_graphics.h"

#include "libtsm.h"
#include "terminal_theme.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <wx/base64.h>
#include <wx/imagpng.h>
#include <wx/log.h>
#include <wx/mstream.h>
#include <wx/zstream.h>

namespace terminal {
namespace {

constexpr std::size_t kImageLimit = 64 * 1024 * 1024;
constexpr std::size_t kStoreLimit = 128 * 1024 * 1024;
constexpr unsigned kMaxDimension = 8192;
constexpr unsigned kMaxCells = 8192;
constexpr std::size_t kMaxImages = 1024;
constexpr std::size_t kMaxPlacements = 1024;
constexpr std::size_t kMaxChunk = 128 * 1024;
constexpr char kInvalid[] = "EINVAL:Invalid graphics command";
constexpr char kMissing[] = "ENOENT:Image not found";
constexpr char kUnsupported[] = "ENOTSUP:Graphics feature not supported";
constexpr char kNoSpace[] = "ENOSPC:Graphics limit exceeded";

uint32_t ReadBigEndian(const unsigned char *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

bool ValidSize(unsigned w, unsigned h, unsigned channels) {
  return w && h && w <= kMaxDimension && h <= kMaxDimension &&
         std::size_t(w) * h * channels <= kImageLimit;
}

std::size_t ImageBytes(const KittyImage &image) {
  return std::size_t(image.width) * image.height * 4;
}

std::shared_ptr<KittyImage> Decode(unsigned format, unsigned w, unsigned h,
                                  unsigned pngSize, bool compressed,
                                  std::vector<unsigned char> bytes) {
  if (format != 100 && !ValidSize(w, h, 4))
    return {};
  const unsigned channels = format == 100 ? 0 : format / 8;
  const std::size_t expected =
      format == 100 ? pngSize : std::size_t(w) * h * channels;
  if (compressed) {
    if (!expected || expected > kImageLimit)
      return {};
    // A malformed payload is reported through the protocol, not a wx dialog.
    const wxLogNull quiet;
    wxMemoryInputStream input(bytes.data(), bytes.size());
    wxZlibInputStream inflate(input, wxZLIB_ZLIB);
    std::vector<unsigned char> decoded(expected + 1);
    inflate.Read(decoded.data(), decoded.size());
    if (inflate.LastRead() != expected || !inflate.Eof())
      return {};
    decoded.resize(expected);
    bytes = std::move(decoded);
  }
  if (format != 100) {
    if (bytes.size() != expected)
      return {};
    return std::make_shared<KittyImage>(
        KittyImage{w, h, format, std::move(bytes)});
  }

  constexpr std::array<unsigned char, 16> pngHeader{
      137, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
  if (bytes.size() < 24 ||
      !std::equal(pngHeader.begin(), pngHeader.end(), bytes.begin()) ||
      !ValidSize(ReadBigEndian(bytes.data() + 16),
                 ReadBigEndian(bytes.data() + 20), 4))
    return {};

  wxMemoryInputStream input(bytes.data(), bytes.size());
  wxImage png;
  wxPNGHandler handler;
  if (!handler.LoadFile(&png, input, false) || !png.IsOk())
    return {};
  w = png.GetWidth();
  h = png.GetHeight();
  const auto count = std::size_t(w) * h;
  std::vector<unsigned char> rgba(count * 4);
  const auto *rgb = png.GetData();
  const auto *alpha = png.HasAlpha() ? png.GetAlpha() : nullptr;
  for (std::size_t i = 0; i < count; ++i) {
    std::copy_n(rgb + i * 3, 3, rgba.data() + i * 4);
    rgba[i * 4 + 3] = alpha ? alpha[i] : 255;
    if (png.HasMask() && rgb[i * 3] == png.GetMaskRed() &&
        rgb[i * 3 + 1] == png.GetMaskGreen() &&
        rgb[i * 3 + 2] == png.GetMaskBlue())
      rgba[i * 4 + 3] = 0;
  }
  return std::make_shared<KittyImage>(KittyImage{w, h, 32, std::move(rgba)});
}

} // namespace

std::vector<unsigned char> KittyImage::Rgba(const wxTerminalTheme &theme) const {
  if (format == 32)
    return pixels;
  std::array<wxColour, 256> palette;
  if (format <= 16) {
    for (unsigned i = 0; i < 248; ++i) {
      const auto rgb = theme.Get256Color(i);
      palette[i] = wxColour(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255);
    }
    palette[248] = theme.bg;
    palette[249] = theme.fg;
    palette[250] = theme.selectionBg;
    palette[251] = theme.selectionFg;
    palette[252] = theme.cursorColour;
    palette[253] = theme.bg;
    palette[254] = theme.linkColour;
    palette[255] = theme.fg;
  }
  std::vector<unsigned char> rgba(std::size_t(width) * height * 4);
  for (std::size_t i = 0; i < rgba.size() / 4; ++i) {
    if (format == 24) {
      std::copy_n(pixels.data() + i * 3, 3, rgba.data() + i * 4);
    } else {
      const auto &colour = palette[pixels[i * (format / 8)]];
      rgba[i * 4] = colour.Red();
      rgba[i * 4 + 1] = colour.Green();
      rgba[i * 4 + 2] = colour.Blue();
    }
    rgba[i * 4 + 3] = format == 16 ? pixels[i * 2 + 1] : 255;
  }
  return rgba;
}

struct KittyGraphics::Command {
  std::map<char, std::string_view> keys;

  bool Parse(std::string_view header) {
    while (!header.empty()) {
      const auto comma = header.find(',');
      const auto pair = header.substr(0, comma);
      if (pair.size() < 3 || pair[1] != '=' ||
          !keys.emplace(pair[0], pair.substr(2)).second)
        return false;
      if (comma == header.npos)
        break;
      header.remove_prefix(comma + 1);
      if (header.empty())
        return false;
    }
    for (const auto &[key, value] : keys) {
      if (std::string_view("adeto").find(key) != std::string_view::npos) {
        if (value.size() != 1)
          return false;
      } else if (std::string_view("zHV").find(key) != std::string_view::npos) {
        if (!Number<int32_t>(key))
          return false;
      } else if (!Number<uint32_t>(key)) {
        return false;
      }
    }
    return true;
  }

  template <class T> std::optional<T> Number(char key) const {
    auto it = keys.find(key);
    if (it == keys.end())
      return {};
    T number{};
    const auto value = it->second;
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end)
      return {};
    return number;
  }

  uint32_t Get(char key, uint32_t fallback = 0) const {
    return Number<uint32_t>(key).value_or(fallback);
  }
  char Char(char key, char fallback = 0) const {
    auto it = keys.find(key);
    return it == keys.end() ? fallback : it->second.front();
  }
  int Z() const { return Number<int32_t>('z').value_or(0); }

  std::string Reply(std::string_view status, uint32_t id = 0,
                    std::string_view features = {}) const {
    const auto number = Get('I');
    if (!id)
      id = Get('i');
    if ((!id && !number) || Get('q') == 2 ||
        (Get('q') == 1 && status == "OK"))
      return {};
    std::string response = "\x1b_G";
    if (id)
      response += "i=" + std::to_string(id);
    if (number) {
      if (id)
        response += ',';
      response += "I=" + std::to_string(number);
    }
    if (const auto pid = Get('p'); pid && id && !keys.contains('e'))
      response += ",p=" + std::to_string(pid);
    response += features;
    response += ';';
    response += status;
    response += "\x1b\\";
    return response;
  }

  std::string Features() const {
    const char action = Char('e');
    const bool transfer = action == 't' || action == 'T' || action == 'q';
    const bool place = action == 'p' || action == 'T';
    const std::string_view deletions = "aAiInNcCpPqQrRxXyYzZ";
    if (!transfer && !place && action != 'd')
      return Reply("OK");
    std::string features = ",e=";
    features += action;
    for (const auto &[key, value] : keys) {
      bool supported = false;
      if (transfer) {
        const auto format = Get('f', 32);
        supported = (key == 'f' && (format == 8 || format == 16 ||
                                    format == 24 || format == 100)) ||
                    (key == 'o' && Char('o') == 'z') ||
                    (key == 'N' && Get(key) == 1) ||
                    (std::string_view("svS").find(key) != value.npos && Get(key));
      }
      if (place) {
        supported = supported ||
                    (std::string_view("pxywhXYcr").find(key) != value.npos &&
                     Get(key)) ||
                    (key == 'U' && Get(key) == 1) ||
                    (key == 'C' && Get(key) == 1) || (key == 'z' && Z());
      }
      if (action == 'd') {
        supported = (key == 'd' && Char('d') != 'a' &&
                     deletions.find(Char('d')) != value.npos) ||
                    ((key == 'p' || key == 'x' || key == 'y') && Get(key)) ||
                    (key == 'z' && Z());
      }
      if (supported) {
        features += ',';
        features += key;
        features += '=';
        features += value;
      }
    }
    return Reply("OK", 0, features);
  }
};

struct KittyGraphics::Upload {
  // The first header owns the strings for all control keys.
  std::string header;
  Command command;
  std::vector<unsigned char> bytes;
  bool padded{};
};

struct KittyGraphics::Image {
  uint32_t id{};
  uint32_t number{};
  uint64_t serial{};
  std::shared_ptr<KittyImage> data;
};

struct KittyGraphics::Placement {
  uint32_t imageId{};
  uint32_t id{};
  uint64_t serial{};
  std::shared_ptr<KittyImage> image;
  wxRect2DDouble source;
  wxRect2DDouble cellRect;
  std::optional<wxSize> virtualGrid;
  int z{};
  std::vector<uint64_t> tags;
  std::size_t liveRows{};
};

KittyGraphics::KittyGraphics(tsm_screen *screen) : m_screen(screen) {
  tsm_screen_set_row_erase_cb(
      m_screen,
      [](uint64_t tag, void *data) {
        static_cast<KittyGraphics *>(data)->Erase(tag);
      },
      this);
}

KittyGraphics::~KittyGraphics() = default;

void KittyGraphics::Reset() {
  m_upload.reset();
  m_rowIndex.clear();
  m_placements.clear();
  m_images.clear();
}

void KittyGraphics::SetCellSize(int width, int height) {
  m_cell = {std::max(1, width), std::max(1, height)};
}

KittyGraphics::Image *KittyGraphics::FindImage(uint32_t id, uint32_t number) {
  if (!id && !number)
    return nullptr;
  auto it = std::find_if(m_images.rbegin(), m_images.rend(),
                         [=](const Image &image) {
                           return id ? image.id == id : image.number == number;
                         });
  return it == m_images.rend() ? nullptr : &*it;
}

wxRect2DDouble KittyGraphics::Destination(const Placement &p) const {
  return {p.cellRect.m_x * m_cell.x, p.cellRect.m_y * m_cell.y,
          p.cellRect.m_width * m_cell.x, p.cellRect.m_height * m_cell.y};
}

const char *KittyGraphics::CheckPlacement(const KittyImage &image,
                                          const Command &cmd,
                                          uint32_t imageId) const {
  if (cmd.Get('U') > 1 || cmd.Get('P') || cmd.Get('Q') || cmd.Get('C') > 1)
    return kUnsupported;
  if (cmd.Get('U') && !imageId)
    return kInvalid;
  if (cmd.Get('x') >= image.width || cmd.Get('y') >= image.height ||
      cmd.Get('c') > kMaxCells ||
      cmd.Get('r') > kMaxCells || cmd.Get('X') >= unsigned(m_cell.x) ||
      cmd.Get('Y') >= unsigned(m_cell.y))
    return kInvalid;
  return nullptr;
}

void KittyGraphics::Place(const Image &image, const Command &cmd) {
  const auto x = cmd.Get('x'), y = cmd.Get('y');
  const unsigned w = image.data->width, h = image.data->height;
  Placement p;
  p.imageId = image.id;
  p.serial = image.serial;
  p.id = image.id ? cmd.Get('p') : 0;
  p.image = image.data;
  const auto cropW = cmd.Get('w'), cropH = cmd.Get('h');
  p.source = {double(x), double(y), double(cropW ? std::min(w - x, cropW) : w - x),
              double(cropH ? std::min(h - y, cropH) : h - y)};
  const auto columns = cmd.Get('c'), rows = cmd.Get('r');
  const bool isVirtual = cmd.Get('U') == 1;
  if (p.id || isVirtual) {
    const auto previous = std::find_if(
        m_placements.begin(), m_placements.end(), [&](const Placement &old) {
          return old.serial == p.serial && old.id == p.id &&
                 (p.id || old.virtualGrid);
        });
    if (previous != m_placements.end())
      RemovePlacement(previous);
  }
  if (isVirtual) {
    p.virtualGrid = wxSize(columns, rows);
    m_placements.push_back(std::move(p));
    if (m_placements.size() > kMaxPlacements)
      RemovePlacement(m_placements.begin());
    return;
  }

  const auto column = std::min(tsm_screen_get_cursor_x(m_screen),
                               tsm_screen_get_width(m_screen) - 1);
  const auto dx = cmd.Get('X'), dy = cmd.Get('Y');
  const double scaleX = (double(columns) * m_cell.x - dx) / p.source.m_width;
  const double scaleY = (double(rows) * m_cell.y - dy) / p.source.m_height;
  double scale = 1;
  if (columns && rows)
    scale = std::min(scaleX, scaleY);
  else if (columns)
    scale = scaleX;
  else if (rows)
    scale = scaleY;
  const double cellWidth = p.source.m_width * scale / m_cell.x;
  const double cellHeight = p.source.m_height * scale / m_cell.y;
  p.cellRect = {column + double(dx) / m_cell.x, double(dy) / m_cell.y,
                cellWidth, cellHeight};
  p.z = cmd.Z();

  const auto cellSpan = [](double cells) {
    return static_cast<unsigned>(std::min<double>(kMaxCells, std::ceil(cells)));
  };
  const auto height = rows ? rows : cellSpan(p.cellRect.m_y + cellHeight);
  const auto width =
      columns ? columns : cellSpan(double(dx) / m_cell.x + cellWidth);
  const auto row = tsm_screen_get_cursor_y(m_screen);
  const auto screenHeight = tsm_screen_get_height(m_screen);
  const bool moveCursor = !cmd.Get('C');
  const auto tagCount =
      moveCursor ? height : std::min(height, screenHeight - row);
  p.tags.reserve(tagCount);
  const auto placement = m_placements.insert(m_placements.end(), std::move(p));
  if (moveCursor) {
    // Make room as the image advances down the screen. At the bottom, each
    // advance scrolls the rows that already carry part of the image.
    m_placing = &*placement;
    for (unsigned i = 0; i < tagCount; ++i) {
      const auto tag = tsm_screen_tag_row(m_screen,
                                         tsm_screen_get_cursor_y(m_screen));
      // Below the scroll region, moving down can leave us on the same row.
      if (!placement->tags.empty() && tag == placement->tags.back())
        break;
      TagPlacementRow(placement, tag);
      tsm_screen_move_down(m_screen, 1, true);
    }
    m_placing = nullptr;
    tsm_screen_move_right(m_screen, width);
  } else {
    for (unsigned i = 0; i < tagCount; ++i)
      TagPlacementRow(placement, tsm_screen_tag_row(m_screen, row + i));
  }
  if (!placement->liveRows)
    m_placements.erase(placement);
  else if (m_placements.size() > kMaxPlacements)
    RemovePlacement(m_placements.begin());
}

void KittyGraphics::TagPlacementRow(Placements::iterator placement, uint64_t tag) {
  if (tag) {
    m_rowIndex.emplace(tag, RowReference{placement, placement->tags.size()});
    ++placement->liveRows;
  }
  placement->tags.push_back(tag);
}

KittyGraphics::Placements::iterator
KittyGraphics::RemovePlacement(Placements::iterator placement) {
  for (const auto tag : placement->tags) {
    if (!tag)
      continue;
    const auto [begin, end] = m_rowIndex.equal_range(tag);
    const auto match = std::find_if(begin, end, [&](const auto &entry) {
      return entry.second.placement == placement;
    });
    if (match != end)
      m_rowIndex.erase(match);
  }
  return m_placements.erase(placement);
}

template <class Predicate>
void KittyGraphics::RemovePlacementsIf(Predicate matches) {
  for (auto it = m_placements.begin(); it != m_placements.end();) {
    if (matches(*it))
      it = RemovePlacement(it);
    else
      ++it;
  }
}

void KittyGraphics::Erase(uint64_t tag) {
  const auto [begin, end] = m_rowIndex.equal_range(tag);
  for (auto it = begin; it != end; ++it) {
    const auto [placement, index] = it->second;
    placement->tags[index] = 0;
    if (--placement->liveRows == 0 && &*placement != m_placing)
      m_placements.erase(placement);
  }
  m_rowIndex.erase(begin, end);
}

bool KittyGraphics::MakeRoom(std::size_t bytes, uint32_t replacing) {
  std::size_t used = 0, count = 0;
  for (const auto &image : m_images) {
    if (image.id != replacing) {
      used += ImageBytes(*image.data);
      ++count;
    }
  }
  // An anonymous image has only one placement and lives as long as it does.
  for (const auto &p : m_placements) {
    if (!p.imageId) {
      used += ImageBytes(*p.image);
      ++count;
    }
  }
  if (used + bytes <= kStoreLimit && count < kMaxImages)
    return true;

  std::unordered_set<uint64_t> placed;
  for (const auto &p : m_placements)
    placed.insert(p.serial);
  while (used + bytes > kStoreLimit || count >= kMaxImages) {
    // Prefer unused images, then evict the oldest image and its placements.
    auto image = std::find_if(m_images.begin(), m_images.end(),
                              [&](const Image &i) {
                                return i.id != replacing &&
                                       !placed.contains(i.serial);
                              });
    if (image == m_images.end()) {
      image = std::find_if(m_images.begin(), m_images.end(),
                           [=](const Image &i) { return i.id != replacing; });
      auto anonymous = std::find_if(m_placements.begin(), m_placements.end(),
                                    [](const Placement &p) { return !p.imageId; });
      if (anonymous != m_placements.end() &&
          (image == m_images.end() || anonymous->serial < image->serial)) {
        used -= ImageBytes(*anonymous->image);
        --count;
        RemovePlacement(anonymous);
        continue;
      }
      if (image == m_images.end())
        return false;
      RemovePlacementsIf([&](const Placement &p) {
        return p.serial == image->serial;
      });
    }
    used -= ImageBytes(*image->data);
    --count;
    m_images.erase(image);
  }
  return true;
}

std::string KittyGraphics::Handle(std::string_view apc) {
  if (apc.empty()) {
    m_upload.reset();
    return {};
  }
  if (!apc.starts_with('G'))
    return {};
  apc.remove_prefix(1);
  const auto semicolon = apc.find(';');
  const auto header = apc.substr(0, semicolon);
  const auto payload = semicolon == apc.npos ? std::string_view{}
                                             : apc.substr(semicolon + 1);
  Command cmd;
  if (!cmd.Parse(header) || cmd.Get('q') > 2 || cmd.Get('m') > 1 ||
      (cmd.keys.contains('i') && cmd.keys.contains('I'))) {
    m_upload.reset();
    return cmd.Reply(kInvalid);
  }
  const auto action = cmd.Char('a', 't');
  if (cmd.keys.contains('e'))
    return action == 'q' && cmd.Get('i') ? cmd.Features() : cmd.Reply(kInvalid);
  if (action == 'd') {
    m_upload.reset();
    Delete(cmd);
    return {};
  }
  if (action == 'p') {
    m_upload.reset();
    auto *image = FindImage(cmd.Get('i'), cmd.Get('I'));
    if (!image)
      return cmd.Reply(kMissing);
    if (const auto *error = CheckPlacement(*image->data, cmd, image->id))
      return cmd.Reply(error, image->id);
    Place(*image, cmd);
    return cmd.Reply("OK", image->id);
  }
  if (action != 't' && action != 'T' && action != 'q') {
    m_upload.reset();
    return cmd.Reply(kUnsupported);
  }

  // A full header starts a new transfer if the previous one was interrupted.
  if (m_upload &&
      std::any_of(cmd.keys.begin(), cmd.keys.end(), [](const auto &key) {
        return key.first != 'm' && key.first != 'q' && key.first != 'a';
      }))
    m_upload.reset();
  auto upload = std::move(m_upload);
  if (upload) {
    // icat repeats the action even though the first chunk sets it.
    if (cmd.keys.contains('a') &&
        action != upload->command.Char('a', 't'))
      return upload->command.Reply(kInvalid);
    if (cmd.keys.contains('q'))
      upload->command.keys['q'] = cmd.Get('q') == 2 ? "2" :
                                    cmd.Get('q') == 1 ? "1" : "0";
  } else {
    upload = std::make_unique<Upload>();
    upload->header = header;
    upload->command.Parse(upload->header);
  }
  const auto &first = upload->command;
  if (first.Char('t', 'd') != 'd')
    return first.Reply(kUnsupported);
  const unsigned format = first.Get('f', 32);
  if (first.Char('a') == 'q' && !first.Get('i'))
    return first.Reply(kInvalid);
  if ((format != 8 && format != 16 && format != 24 && format != 32 &&
       format != 100) || first.Char('o', 'z') != 'z')
    return first.Reply(kUnsupported);
  if (payload.size() > kMaxChunk || (upload->padded && !payload.empty()))
    return first.Reply(kInvalid);
  const auto remainder = payload.size() % 4;
  const auto padding = payload.find('=');
  if (remainder == 1 ||
      (remainder && (cmd.Get('m') || padding != payload.npos)))
    return first.Reply(kInvalid);
  if (padding != payload.npos &&
      (payload.size() - padding > 2 ||
       payload.find_first_not_of('=', padding) != payload.npos))
    return first.Reply(kInvalid);
  if (!payload.empty()) {
    // wxBase64Decode requires complete groups of four. Recent icat versions
    // omit the trailing '=' characters from the last group.
    std::string padded;
    auto encoded = payload;
    auto padCount = padding == payload.npos ? 0 : payload.size() - padding;
    if (remainder) {
      padCount = 4 - remainder;
      padded = payload;
      padded.append(padCount, '=');
      encoded = padded;
    }
    const auto chunk = wxBase64Decode(encoded.data(), encoded.size());
    if (chunk.GetDataLen() != encoded.size() / 4 * 3 - padCount)
      return first.Reply(kInvalid);
    if (upload->bytes.size() + chunk.GetDataLen() > kImageLimit)
      return first.Reply(kNoSpace);
    const auto *bytes = static_cast<const unsigned char *>(chunk.GetData());
    upload->bytes.insert(upload->bytes.end(), bytes, bytes + chunk.GetDataLen());
    upload->padded = padCount != 0;
  }
  if (cmd.Get('m')) {
    m_upload = std::move(upload);
    return {};
  }
  auto data = Decode(format, first.Get('s'), first.Get('v'), first.Get('S'),
                     first.keys.contains('o'), std::move(upload->bytes));
  if (!data)
    return first.Reply(kInvalid);
  const auto firstAction = first.Char('a', 't');
  if (firstAction == 'q')
    return first.Reply("OK");
  auto id = first.Get('i');
  const auto number = first.Get('I');
  if (firstAction == 't' && !id && !number)
    return {};
  if (!id && number) {
    do {
      ++m_nextId;
    } while (!m_nextId || FindImage(m_nextId, 0));
    id = m_nextId;
  }
  if (firstAction == 'T') {
    if (const auto *error = CheckPlacement(*data, first, id))
      return first.Reply(error, id);
  }
  if (!MakeRoom(ImageBytes(*data), id))
    return first.Reply(kNoSpace, id);
  if (id) {
    RemovePlacementsIf([=](const Placement &p) { return p.imageId == id; });
    std::erase_if(m_images, [=](const Image &image) { return image.id == id; });
  }
  Image image{id, number, ++m_nextSerial, std::move(data)};
  if (firstAction == 'T')
    Place(image, first);
  if (id)
    m_images.push_back(std::move(image));
  return first.Reply("OK", id);
}

void KittyGraphics::Delete(const Command &cmd) {
  const auto selector = cmd.Char('d', 'a');
  const bool freeData = selector >= 'A' && selector <= 'Z';
  const char mode = freeData ? selector + ('a' - 'A') : selector;
  const auto *image = mode == 'n' ? FindImage(0, cmd.Get('I')) : nullptr;
  const auto id = image ? image->id : (mode == 'n' ? 0 : cmd.Get('i'));
  const auto cursorX = tsm_screen_get_cursor_x(m_screen);
  const auto cursorY = tsm_screen_get_cursor_y(m_screen);
  const auto rows = tsm_screen_get_height(m_screen);
  const auto cols = tsm_screen_get_width(m_screen);
  std::vector<uint64_t> tags(rows);
  tsm_screen_get_row_tags(m_screen, tsm_screen_sb_get_line_count(m_screen),
                          rows, tags.data());
  const auto x = cmd.Get('x');
  const auto y = cmd.Get('y');
  const auto pid = cmd.Get('p');
  auto matchesImage = [&](uint32_t imageId) {
    if (mode == 'i' || mode == 'n')
      return id && imageId == id;
    return mode == 'r' && imageId && imageId >= x && imageId <= y;
  };
  std::vector<uint64_t> removed;
  RemovePlacementsIf([&](const Placement &p) {
    if (p.virtualGrid) {
      if (!matchesImage(p.imageId) || (pid && p.id != pid))
        return false;
      removed.push_back(p.serial);
      return true;
    }
    bool erase = false;
    const auto rect = Destination(p);
    auto atColumn = [&](unsigned column) {
      return column < cols && double(column) * m_cell.x < rect.m_x + rect.m_width &&
             double(column + 1) * m_cell.x > rect.m_x;
    };
    auto atRow = [&](unsigned row) {
      return row < rows && tags[row] &&
             std::find(p.tags.begin(), p.tags.end(), tags[row]) != p.tags.end();
    };
    switch (mode) {
    case 'i': case 'n': case 'r':
      erase = matchesImage(p.imageId) && (!pid || p.id == pid);
      break;
    case 'a': case 'x': case 'z':
      erase = (mode != 'x' || (x && atColumn(x - 1))) &&
              (mode != 'z' || p.z == cmd.Z()) &&
              std::any_of(p.tags.begin(), p.tags.end(), [&](uint64_t tag) {
                return tag && std::find(tags.begin(), tags.end(), tag) != tags.end();
              });
      break;
    case 'c': erase = atColumn(cursorX) && atRow(cursorY); break;
    case 'p': case 'q':
      erase = x && y && atColumn(x - 1) && atRow(y - 1) &&
              (mode != 'q' || p.z == cmd.Z());
      break;
    case 'y': erase = y && atRow(y - 1); break;
    }
    if (erase)
      removed.push_back(p.serial);
    return erase;
  });
  if (freeData) {
    std::erase_if(m_images, [&](const Image &entry) {
      return ((!pid && matchesImage(entry.id)) ||
              std::find(removed.begin(), removed.end(), entry.serial) != removed.end()) &&
             std::none_of(m_placements.begin(), m_placements.end(),
                          [&](const Placement &p) { return p.serial == entry.serial; });
    });
  }
}

void KittyGraphics::AppendVirtualDraws(unsigned start, unsigned rows,
                                       std::vector<KittyDraw> &result) const {
  struct Position {
    unsigned col{}, row{}, imageCol{}, imageRow{}, highByte{};
    uint32_t foreground{}, underline{};
  };
  struct Run {
    Position first;
    const Placement *placement{};
    unsigned length{};
  };
  struct Scan {
    std::vector<KittyDraw> &draws;
    wxSize cell;
    std::unordered_map<uint64_t, const Placement *> placements{};
    std::optional<Position> previous{};
    Run run{};

    wxSize Grid(const Placement &p) const {
      const auto &grid = *p.virtualGrid;
      return {grid.x ? grid.x : int(std::ceil(p.source.m_width / cell.x)),
              grid.y ? grid.y : int(std::ceil(p.source.m_height / cell.y))};
    }

    void Flush() {
      if (!run.length)
        return;
      const auto &p = *run.placement;
      const auto &pos = run.first;
      const auto grid = Grid(p);
      const double gridWidth = double(grid.x) * cell.x;
      const double gridHeight = double(grid.y) * cell.y;
      const double scale = std::min(gridWidth / p.source.m_width,
                                    gridHeight / p.source.m_height);
      const double width = p.source.m_width * scale;
      const double height = p.source.m_height * scale;
      const double left = (gridWidth - width) / 2;
      const double top = (gridHeight - height) / 2;
      const double tileX = double(pos.imageCol) * cell.x;
      const double tileY = double(pos.imageRow) * cell.y;
      wxRect2DDouble clip(left, top, width, height);
      clip.Intersect(
          {tileX, tileY, double(run.length) * cell.x, double(cell.y)});
      if (clip.m_width > 0 && clip.m_height > 0) {
        draws.push_back({p.image,
                         {double(pos.col) * cell.x + clip.m_x - tileX,
                          double(pos.row) * cell.y + clip.m_y - tileY,
                          clip.m_width, clip.m_height},
                         {p.source.m_x + (clip.m_x - left) / scale,
                          p.source.m_y + (clip.m_y - top) / scale,
                          clip.m_width / scale, clip.m_height / scale},
                         -1});
      }
      run.length = 0;
    }
  } scan{result, m_cell};

  for (const auto &p : m_placements) {
    if (!p.virtualGrid)
      continue;
    const auto key = uint64_t(p.imageId) << 32;
    scan.placements.try_emplace(key, &p);
    if (p.id)
      scan.placements.emplace(key | p.id, &p);
    else
      scan.placements[key] = &p;
  }
  if (scan.placements.empty())
    return;

  tsm_screen_visit_kitty_placeholders(
      m_screen, start, rows,
      [](unsigned col, unsigned row, const tsm_screen_attr *attr, void *data) {
        auto &scan = *static_cast<Scan *>(data);
        constexpr unsigned bits = TSM_KITTY_MARK_BITS;
        constexpr unsigned mask = (1u << bits) - 1;
        constexpr uint32_t rgbMask = 0xffffff;
        const auto marks = attr->kitty_marks;
        const auto rowMark = marks & mask;
        const auto colMark = (marks >> bits) & mask;
        const auto highMark = marks >> (2 * bits);

        uint32_t foreground = 0;
        if (attr->fccode >= 0 && attr->fccode < 16)
          foreground = TSM_KITTY_INDEXED_COLOR | uint32_t(attr->fccode);
        else if (attr->fccode < 0 && attr->fg_palette_index)
          foreground = TSM_KITTY_INDEXED_COLOR | attr->fg_palette_index;
        else if (attr->fccode < 0)
          foreground = TSM_KITTY_RGB_COLOR | (uint32_t(attr->fr) << 16) |
                       (uint32_t(attr->fg) << 8) | attr->fb;

        Position pos{col,
                     row,
                     colMark ? colMark - 1 : 0,
                     rowMark ? rowMark - 1 : 0,
                     highMark ? highMark - 1 : 0,
                     foreground,
                     attr->underline_color};
        // Omitted diacritics can inherit their values from the cell to the left.
        if (const auto &prev = scan.previous;
            prev && col && prev->col == col - 1 && prev->row == row &&
            prev->foreground == pos.foreground &&
            prev->underline == pos.underline &&
            (!rowMark || prev->imageRow == pos.imageRow)) {
          if (!rowMark)
            pos.imageRow = prev->imageRow;
          if (!colMark)
            pos.imageCol = prev->imageCol + 1;
          if (!highMark && pos.imageCol == prev->imageCol + 1)
            pos.highByte = prev->highByte;
        }
        scan.previous = pos;
        if (pos.highByte > 255)
          return;

        const auto imageId = (pos.highByte << 24) | (foreground & rgbMask);
        const auto key = (uint64_t(imageId) << 32) | (pos.underline & rgbMask);
        const auto placement = scan.placements.find(key);
        if (placement == scan.placements.end())
          return;
        const auto *p = placement->second;
        const auto grid = scan.Grid(*p);
        if (pos.imageCol >= unsigned(grid.x) ||
            pos.imageRow >= unsigned(grid.y))
          return;

        auto &run = scan.run;
        // Draw consecutive tiles from the same image row in one operation.
        if (run.length && run.placement == p && run.first.row == row &&
            run.first.col + run.length == col &&
            run.first.imageRow == pos.imageRow &&
            run.first.imageCol + run.length == pos.imageCol) {
          ++run.length;
        } else {
          scan.Flush();
          run = {pos, p, 1};
        }
      },
      &scan);
  scan.Flush();
}

std::vector<KittyDraw> KittyGraphics::Visible(unsigned start, unsigned rows) const {
  std::vector<KittyDraw> result;
  if (m_placements.empty() || !rows)
    return result;
  std::vector<uint64_t> tags(rows);
  tsm_screen_get_row_tags(m_screen, start, rows, tags.data());
  std::unordered_map<uint64_t, unsigned> rowByTag;
  for (unsigned row = 0; row < rows; ++row) {
    if (tags[row])
      rowByTag.emplace(tags[row], row);
  }
  std::vector<const Placement *> ordered;
  for (const auto &p : m_placements)
    if (!p.virtualGrid)
      ordered.push_back(&p);
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const Placement *a, const Placement *b) {
                     return std::pair(a->z, a->imageId) < std::pair(b->z, b->imageId);
                   });
  const double right = double(tsm_screen_get_width(m_screen)) * m_cell.x;
  for (const auto *p : ordered) {
    const auto dest = Destination(*p);
    const auto width = std::min(dest.m_width, right - dest.m_x);
    if (width <= 0)
      continue;
    for (std::size_t i = 0; i < p->tags.size();) {
      const auto at = rowByTag.find(p->tags[i]);
      if (at == rowByTag.end()) {
        ++i;
        continue;
      }
      auto end = i + 1;
      while (end < p->tags.size() && at->second + end - i < rows &&
             p->tags[end] && p->tags[end] == tags[at->second + end - i])
        ++end;
      const double top = std::max(dest.m_y, double(i) * m_cell.y);
      const double bottom = std::min(dest.m_y + dest.m_height, double(end) * m_cell.y);
      if (top < bottom) {
        const auto &src = p->source;
        result.push_back(
            {p->image,
             {dest.m_x, (double(at->second) - i) * m_cell.y + top, width, bottom - top},
             {src.m_x, src.m_y + (top - dest.m_y) * src.m_height / dest.m_height,
              width * src.m_width / dest.m_width,
              (bottom - top) * src.m_height / dest.m_height},
             p->z});
      }
      i = end;
    }
  }
  const auto fixedCount = result.size();
  AppendVirtualDraws(start, rows, result);
  if (result.size() != fixedCount) {
    std::inplace_merge(
        result.begin(), result.begin() + fixedCount, result.end(),
        [](const KittyDraw &a, const KittyDraw &b) { return a.z < b.z; });
  }
  return result;
}

} // namespace terminal
