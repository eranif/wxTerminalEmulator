#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <wx/geometry.h>
#include <wx/gdicmn.h>

struct tsm_screen;
struct wxTerminalTheme;

namespace terminal {

struct KittyImage {
  unsigned width{};
  unsigned height{};
  unsigned format{};
  std::vector<unsigned char> pixels;

  // Straight-alpha RGBA, resolved against the current palette for indexed images.
  std::vector<unsigned char> Rgba(const wxTerminalTheme &theme) const;
};

struct KittyDraw {
  std::shared_ptr<const KittyImage> image;
  wxRect2DDouble destination;
  wxRect2DDouble source;
  int z{};
};

class KittyGraphics {
public:
  explicit KittyGraphics(tsm_screen *screen);
  ~KittyGraphics();

  void SetCellSize(int width, int height);
  std::string Handle(std::string_view apc);
  void Reset();
  std::vector<KittyDraw> Visible(unsigned start, unsigned rows) const;

private:
  struct Command;
  struct Upload;
  struct Image;
  struct Placement;
  using Placements = std::list<Placement>;
  struct RowReference {
    Placements::iterator placement;
    std::size_t index;
  };

  Image *FindImage(uint32_t id, uint32_t number);
  const char *CheckPlacement(const KittyImage &image, const Command &cmd,
                             uint32_t imageId) const;
  void Place(const Image &image, const Command &cmd);
  void TagPlacementRow(Placements::iterator placement, uint64_t tag);
  Placements::iterator RemovePlacement(Placements::iterator placement);
  template <class Predicate> void RemovePlacementsIf(Predicate matches);
  void Delete(const Command &cmd);
  void Erase(uint64_t tag);
  bool MakeRoom(std::size_t bytes, uint32_t replacing);
  wxRect2DDouble Destination(const Placement &placement) const;
  void AppendVirtualDraws(unsigned start, unsigned rows,
                          std::vector<KittyDraw> &result) const;

  tsm_screen *m_screen;
  wxSize m_cell{1, 1};
  uint32_t m_nextId{0};
  uint64_t m_nextSerial{0};
  std::vector<Image> m_images;
  Placements m_placements;
  std::unordered_multimap<uint64_t, RowReference> m_rowIndex;
  // Scrolling can erase rows before the new placement is finished.
  Placement *m_placing{nullptr};
  std::unique_ptr<Upload> m_upload;
};

} // namespace terminal
