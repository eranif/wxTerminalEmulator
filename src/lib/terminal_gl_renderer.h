#pragma once

// This header is only meaningful when the OpenGL rendering path is enabled at
// configure time (cmake -DUSE_OPENGL=ON). When USE_OPENGL is 0 the whole class
// compiles to nothing so the rest of the code base can include it freely.
#ifndef USE_OPENGL
#define USE_OPENGL 0
#endif

#if USE_OPENGL

#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>
#include <wx/colour.h>
#include <wx/font.h>
#include <wx/string.h>

struct wxTerminalTheme;
namespace terminal {
struct KittyDraw;
struct KittyImage;
}

/**
 * @brief GPU glyph-atlas renderer for the terminal grid.
 *
 * The renderer keeps a premultiplied RGBA texture atlas of rasterized glyphs
 * (monochrome glyphs as grey coverage, colour emoji with their own colours)
 * and batches the whole visible screen into two draw calls per frame:
 * one for the solid background/cursor/border quads and one for the textured
 * glyph quads. Glyphs are rasterized lazily on first sighting using the
 * wxWidgets font engine (wxMemoryDC -> wxImage) so the metrics match the
 * legacy wxDC path, then cached for the lifetime of the atlas.
 *
 * All coordinates passed to Add* are in logical pixels (the same units the
 * wxDC path uses); the renderer multiplies by the DPI scale supplied to
 * BeginFrame to position quads in the physical-pixel GL drawable.
 *
 * A current GL context must be bound by the caller before any method that
 * touches GL state (Init/BeginFrame/EndFrame/AddGlyph/ClearGlyphCache).
 */
class TerminalGLRenderer {
public:
  TerminalGLRenderer() = default;
  ~TerminalGLRenderer();

  TerminalGLRenderer(const TerminalGLRenderer &) = delete;
  TerminalGLRenderer &operator=(const TerminalGLRenderer &) = delete;

  /// Compile the shader program and allocate the atlas texture + vertex
  /// buffers. Requires a current GL context. Returns false (and logs) on
  /// failure; subsequent frames become no-ops.
  ///
  /// With @p withGlyphs false there is no atlas: only AddSolidRect() can be
  /// used (the progress bar draws nothing else). It saves the 4 MB texture.
  bool Init(bool withGlyphs = true);
  void Destroy();
  bool IsInitialized() const { return m_program != 0; }

  /// Call after Destroy(), while the context is still current and before the
  /// wxGLContext is freed: waits for the GPU to drain the queued work and, on
  /// Windows, unbinds the context so the driver never deletes a current one.
  static void ReleaseContext();

  /// Provide the four font variants used to rasterize glyphs. Does not clear
  /// already-cached glyphs; call ClearGlyphCache() after a real font change.
  void SetFonts(const wxFont &regular, const wxFont &bold,
                const wxFont &underlined, const wxFont &boldUnderlined);

  /// Drop every cached glyph and reset the atlas to its first size (e.g.
  /// after a font/theme change or a cell-size change). Requires a current GL
  /// context.
  void ClearGlyphCache();

  /// Start a new frame: set the viewport + orthographic projection for a
  /// physW x physH physical drawable and clear it to @p bg.
  void BeginFrame(int physW, int physH, double scale, const wxColour &bg);

  /// Queue a solid colored rectangle (logical pixel coordinates).
  void AddSolidRect(int x, int y, int w, int h, const wxColour &color);
  /// The same, blended over what is behind it with @p alpha (0 to 1).
  void AddSolidRect(int x, int y, int w, int h, const wxColour &color,
                    float alpha);

  /// Queue a glyph drawn at the top-left of a logical cell rectangle. With
  /// @p font the glyph is drawn with that font instead of the terminal fonts
  /// (the header strip uses it); @p bold and @p underlined are then ignored.
  void AddGlyph(char32_t ch, bool bold, bool underlined, int x, int y,
                int cellW, int cellH, const wxColour &fg,
                const wxFont *font = nullptr);

  /// Upload the queued geometry and issue the batched draw calls.
  void EndFrame();
  void DrawBackgrounds();
  void DrawGlyphs();
  void DrawImage(const terminal::KittyDraw &image, int yOffset,
                 const wxTerminalTheme &theme);
  // Drop palette-dependent textures next time the GL context is current.
  void InvalidateIndexedImages() { m_indexedImagesInvalid = true; }

  /// Call after EndFrame(). When the atlas is full (some glyphs were not
  /// drawn), grow it, or clear it once it has its largest size (at most once
  /// a second), and return true: the caller must then paint again. Requires a
  /// current GL context.
  bool RecoverFullAtlas();

  /// When RecoverFullAtlas() held back a clear of the full atlas, the time
  /// until a clear is allowed: the caller should paint again then. Zero when
  /// no clear is waiting.
  std::chrono::milliseconds AtlasRetryDelay() const;

private:
  struct Vertex {
    float x, y; // position (physical pixels)
    float u, v; // atlas texture coordinates
    float r, g, b, a;
  };

  struct GlyphInfo {
    float u0{0}, v0{0}, u1{0}, v1{0};
    int w{0}, h{0};     // physical pixel size of the tile
    bool ok{false};     // false => blank / failed, do not draw
    bool colour{false}; // true => colour glyph (emoji), do not tint
  };

  // Build a key combining codepoint and style bits.
  static std::uint64_t MakeKey(char32_t ch, bool bold, bool underlined,
                              int cellW);

  // Look up (or rasterize + insert) a glyph for the given cell size.
  const GlyphInfo &GetGlyph(char32_t ch, bool bold, bool underlined, int cellW,
                            int cellH, const wxFont *customFont = nullptr);

  // Rasterize a single glyph into a coverage buffer and pack it into the
  // atlas. Returns the resulting GlyphInfo.
  GlyphInfo RasterizeAndPack(char32_t ch, const wxFont &font, int cellWPhys,
                             int cellHPhys, double scale);

  // Give the atlas texture an empty size x size image and drop every glyph.
  void AllocateAtlas(int size);

  void PushQuad(std::vector<Vertex> &out, float x, float y, float w, float h,
                float u0, float v0, float u1, float v1, float r, float g,
                float b, float a);
  void DrawQuads(const std::vector<Vertex> &vertices, unsigned texture);

  // GL handles (0 == uninitialized).
  unsigned int m_program{0};
  unsigned int m_vao{0};
  unsigned int m_vbo{0};
  unsigned int m_atlasTex{0};
  int m_locOrtho{-1};
  int m_locUseTexture{-1};
  int m_locSampler{-1};

  // Atlas packing state (shelf packer).
  int m_atlasW{0};
  int m_atlasH{0};
  int m_penX{0};
  int m_penY{0};
  int m_shelfH{0};
  int m_atlasMaxSize{0};
  bool m_atlasFull{false}; // a glyph did not fit since the last reset
  std::chrono::steady_clock::time_point m_atlasLastClear{}; // full-size clear

  // Per-frame state.
  double m_scale{1.0};
  float m_ortho[16] = {0};
  float m_bgR{0}, m_bgG{0}, m_bgB{0};
  std::vector<Vertex> m_solidVerts;
  std::vector<Vertex> m_glyphVerts;
  struct ImageTexture {
    std::weak_ptr<const terminal::KittyImage> image;
    unsigned texture;
  };
  std::unordered_map<const terminal::KittyImage *, ImageTexture> m_imageTextures;
  bool m_indexedImagesInvalid{false};
  std::size_t m_solidVertsHWM{0};
  std::size_t m_glyphVertsHWM{0};

  // Fonts + glyph cache.
  wxFont m_fontRegular;
  wxFont m_fontBold;
  wxFont m_fontUnderlined;
  wxFont m_fontBoldUnderlined;
  wxFont m_fontFallback;
  std::unordered_map<std::uint64_t, GlyphInfo> m_glyphs;

  // Hash of the last custom (strip) font and tile height seen by GetGlyph.
  struct CustomFontKey {
    wxFont font;
    int cellH{0};
    std::size_t hash{0};
  };
  CustomFontKey m_customFontKey;
};

#endif // USE_OPENGL
