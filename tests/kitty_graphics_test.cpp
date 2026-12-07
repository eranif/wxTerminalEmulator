#include "terminal_core.h"

#include <cstdio>
#include <string>
#include <wx/base64.h>
#include <wx/imagpng.h>
#include <wx/mstream.h>
#include <wx/zstream.h>

namespace {

int failures = 0;
#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::fprintf(stderr, "Line %d: %s\n", __LINE__, #condition);             \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

std::string Command(std::string_view command) {
  return "\033_G" + std::string(command) + "\033\\";
}

struct Session {
  terminal::TerminalCore core{4, 8, 8};
  std::string reply;

  Session() {
    core.SetCellSize(8, 16);
    core.SetResponseCallback(
        [this](const std::string &bytes) { reply += bytes; });
  }

  std::string Send(std::string_view command) {
    reply.clear();
    core.PutData(Command(command));
    return reply;
  }

  auto Visible() const { return core.GetVisibleGraphics(); }
};

void ParserAndQuery() {
  Session s;
  const auto query = Command("a=q,i=31,f=24,s=1,v=1;AAAA");
  s.core.PutData("a");
  for (char c : query)
    s.core.PutData(std::string(1, c));
  s.core.PutData("\033[cb");
  CHECK(s.reply.starts_with(Command("i=31;OK")));
  CHECK(s.reply.find("\033[?", Command("i=31;OK").size()) != std::string::npos);
  CHECK(s.core.Cursor() == wxPoint(2, 0));
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=p,i=31").find("ENOENT") != std::string::npos);
  CHECK(s.Send("a=q,i=4,e=T,C=1,U=1,f=8,t=f") ==
        Command("i=4,e=T,C=1,U=1,f=8;OK"));
  CHECK(s.Send("a=q,i=4,e=f") == Command("i=4;OK"));
  CHECK(s.Send("a=q,i=4,t=f;L2V0Yy9wYXNzd2Q=").find("ENOTSUP") !=
        std::string::npos);
  CHECK(s.Send("a=T,i=4,q=2,s=1,v=1;%%%=").empty());
  CHECK(s.Send("a=T,i=4,q=1,s=1,v=1;%%%=").find("EINVAL") != std::string::npos);
  CHECK(s.Send("a=q,i=4,s=1,v=1;AAAA/w=?").find("EINVAL") != std::string::npos);
  CHECK(s.Send("a=q,i=4,f=24,s=1,v=1;AAAA====").find("EINVAL") !=
        std::string::npos);
  s.reply.clear();
  s.core.PutData("\033[14t\033[16t");
  CHECK(s.reply == "\033[4;64;64t\033[6;16;8t");
  s.reply.clear();
  for (char byte : std::string("\033[>q\033[>0q\033[>1q\033[0q"))
    s.core.PutData(std::string(1, byte));
  CHECK(s.reply ==
        "\033P>|wxTerminalEmulator\033\\\033P>|wxTerminalEmulator\033\\");

  s.reply.clear();
  s.core.PutData("\033_Ga=q,i=3,s=1,v=1;AAAA\030x");
  s.core.PutData("\033_ignored\033\\");
  s.core.PutData("\033_G" + std::string(132 * 1024, 'x') + "\033\\y");
  CHECK(s.reply.empty());
  CHECK(s.core.Cursor() == wxPoint(4, 0));
}

void TransferAndPlacement() {
  Session s;
  CHECK(s.Send("a=T,f=24,s=2,v=1,i=42,p=7,m=1;/wAA").empty());
  CHECK(s.Visible().empty());
  s.core.PutData("\033[2;3H");
  CHECK(s.Send("a=q,i=6,e=p,C=1") == Command("i=6,e=p,C=1;OK"));
  CHECK(s.Send("m=0;AP8A") == Command("i=42,p=7;OK"));
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination.m_x == 16);
    CHECK(draws[0].destination.m_y == 16);
    const auto rgba = draws[0].image->Rgba(s.core.GetTheme());
    CHECK((rgba == std::vector<unsigned char>{255, 0, 0, 255, 0, 255, 0, 255}));
  }
  CHECK(s.core.Cursor() == wxPoint(3, 2));

  CHECK(s.Send("a=p,i=42,p=7,C=1,x=1,w=1,c=2,r=1,z=-2") ==
        Command("i=42,p=7;OK"));
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].source.m_x == 1);
    CHECK(draws[0].destination.m_width == 16);
    CHECK(draws[0].destination.m_height == 16);
    CHECK(draws[0].z == -2);
  }
  CHECK(s.core.Cursor() == wxPoint(3, 2));

  CHECK(s.Send("a=T,i=42,s=1,v=1,x=3;AAAA/w==").find("EINVAL") !=
        std::string::npos);
  CHECK(s.Visible().size() == 1);
  CHECK(s.Send("a=d,d=q,x=4,y=3,z=-2").empty());
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=p,i=42,C=1") == Command("i=42;OK"));
  CHECK(s.Send("a=d,d=I,i=42").empty());
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=p,i=42").find("ENOENT") != std::string::npos);

  CHECK(s.Send("a=T,f=24,s=2,v=1,i=42,m=1;/wAA").empty());
  CHECK(s.Send("a=d").empty());
  CHECK(s.Send("m=0;AP8A").empty());
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=t,I=8,s=1,v=1;AAAA/w==") == Command("i=1,I=8;OK"));
  CHECK(s.Send("a=t,I=8,s=1,v=1;AAAA/w==") == Command("i=2,I=8;OK"));
  CHECK(s.Send("a=p,I=8,C=1") == Command("i=2,I=8;OK"));
  CHECK(s.Send("a=t,i=2,s=1,v=1;AAAA/w==") == Command("i=2;OK"));
  CHECK(s.Visible().empty());
}

void Formats() {
  Session s;
  wxImage image(1, 1);
  image.SetRGB(0, 0, 12, 34, 56);
  image.InitAlpha();
  image.SetAlpha(0, 0, 78);
  wxMemoryOutputStream png;
  wxPNGHandler handler;
  CHECK(handler.SaveFile(&image, png, false));
  const auto pngSize = png.GetSize();
  const auto *pngBytes = png.GetOutputStreamBuffer()->GetBufferStart();
  const auto base64 = [](const void *bytes, std::size_t length) {
    return wxBase64Encode(bytes, length).ToStdString();
  };
  CHECK(s.Send("a=T,i=1,f=100,C=1;" + base64(pngBytes, pngSize)) ==
        Command("i=1;OK"));
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK((draws[0].image->Rgba(s.core.GetTheme()) ==
           std::vector<unsigned char>{12, 34, 56, 78}));

  const unsigned char rgb[] = {11, 22, 33};
  wxMemoryOutputStream compressed;
  wxZlibOutputStream deflate(compressed);
  deflate.Write(rgb, sizeof(rgb));
  CHECK(deflate.Close());
  const auto encoded =
      base64(compressed.GetOutputStreamBuffer()->GetBufferStart(),
             compressed.GetSize());
  CHECK(s.Send("a=T,i=2,f=24,s=1,v=1,o=z,C=1;" + encoded) == Command("i=2;OK"));
  CHECK(s.Send("a=q,i=3,f=32,s=1,v=1,o=z;" + encoded).find("EINVAL") !=
        std::string::npos);
  CHECK(s.Send("a=T,i=3,f=16,s=1,v=1,C=1;+H8=") == Command("i=3;OK"));
  draws = s.Visible();
  CHECK(draws.size() == 3);
  if (draws.size() == 3) {
    CHECK((draws[1].image->Rgba(s.core.GetTheme()) ==
           std::vector<unsigned char>{11, 22, 33, 255}));
    auto theme = s.core.GetTheme();
    theme.bg = wxColour(1, 2, 3);
    CHECK((draws[2].image->Rgba(theme) ==
           std::vector<unsigned char>{1, 2, 3, 127}));
  }
  CHECK(s.Send("a=q,i=9,s=1,v=1,m=1;AAAA/w==").empty());
  CHECK(s.Send("m=0;") == Command("i=9;OK"));
  CHECK(s.Send("a=q,i=9,s=1,v=1,m=1;AAAA/w==").empty());
  CHECK(s.Send("m=0;AAAA").find("EINVAL") != std::string::npos);

  s.core.Reset();
  CHECK(s.Send("a=T,q=2,i=44,f=100,U=1;" + base64(pngBytes, pngSize)).empty());
  s.core.PutData("\033[38;5;44m\U0010EEEE");
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination == wxRect2DDouble(0, 4, 8, 8));
    CHECK((draws[0].image->Rgba(s.core.GetTheme()) ==
           std::vector<unsigned char>{12, 34, 56, 78}));
  }
}

void IcatStream() {
  Session s;
  // Ubuntu 24.04's icat repeats a=T and q=2 on every chunk and omits m
  // on the final chunk. The first 4096 characters encode 3072 RGB bytes.
  CHECK(s.Send("a=T,q=2,f=24,m=1,C=1,s=32,v=33;" +
               std::string(4096, 'A')).empty());
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=T,q=2;" + std::string(128, 'A')).empty());
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK(draws.front().image->pixels.size() == 32 * 33 * 3);

  // Newer icat versions use larger chunks and omit Base64 padding.
  s.core.Reset();
  CHECK(s.Send("a=T,q=2,m=1,C=1,s=257,v=97;" +
               std::string(128 * 1024, 'A')).empty());
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=T,q=2;" + std::string(1883, 'A')).empty());
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK(draws.front().image->pixels.size() == 257 * 97 * 4);
  CHECK(s.Send("a=q,i=9,s=1,v=1;AAAA/w") == Command("i=9;OK"));
  CHECK(s.Send("a=q,i=9,f=16,s=1,v=1;+H8") == Command("i=9;OK"));
  CHECK(s.Send("a=q,i=9,s=1,v=1;AAAA/wAAB").find("EINVAL") !=
        std::string::npos);
  CHECK(s.Send("a=q,i=9,s=1,v=1,m=1;AAAA/w").find("EINVAL") !=
        std::string::npos);
  CHECK(s.Send("a=T,i=9,f=24,s=2,v=1,m=1;AAAA").empty());
  CHECK(s.Send("a=t;AAAA").find("EINVAL") != std::string::npos);
  CHECK(s.Send("a=T,i=9,f=24,s=2,v=1,m=1;AAAA").empty());
  CHECK(s.Send("a=T,i=10,f=24,s=1,v=1,C=1;/wAA") == Command("i=10;OK"));
  CHECK(s.Send("a=p,i=9").find("ENOENT") != std::string::npos);
  CHECK(s.Visible().size() == 2);
}

void ScrollAndErase() {
  Session s;
  CHECK(s.Send("a=T,i=1,s=1,v=1,C=1,c=4,r=2;AAAA/w==") == Command("i=1;OK"));
  s.core.PutData("\033[4;1H\n");
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination.m_height == 16);
    CHECK(draws[0].source.m_y == 0.5);
  }
  s.core.SetViewStart(0);
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK(draws[0].destination.m_height == 32);
  s.core.PutData("\033[?1049h");
  CHECK(s.Visible().empty());
  CHECK(s.Send("a=T,i=2,s=1,v=1,C=1;AAAA/w==") == Command("i=2;OK"));
  CHECK(s.Visible().size() == 1);
  s.core.PutData("\033[?1049l");
  CHECK(s.Visible().size() == 1);
  s.core.PutData("\033[H\033[2K\033[1X");
  CHECK(s.Visible().size() == 1);
  s.core.PutData("\033[2J");
  CHECK(s.Visible().empty());
  s.core.SetViewStart(0);
  CHECK(s.Visible().size() == 1);
  s.core.PutData("\033[3");
  s.core.PutData("J");
  CHECK(s.Visible().empty());
  s.core.PutData("\033c");
  CHECK(s.Send("a=p,i=1").find("ENOENT") != std::string::npos);

  s.core.PutData("\033[4;1H");
  CHECK(s.Send("a=T,i=1,s=1,v=1,c=4,r=2;AAAA/w==") == Command("i=1;OK"));
  CHECK(s.core.ShellStart() == 2);
  CHECK(s.core.Cursor() == wxPoint(4, 3));
  CHECK(s.Visible().size() == 1);
}

void UnicodePlaceholders() {
  Session s;
  const std::string placeholder = "\U0010EEEE";
  CHECK(s.Send("a=T,i=42,U=1,c=2,r=2,f=24,s=2,v=4;" + std::string(32, 'A')) ==
        Command("i=42;OK"));
  CHECK(s.Visible().empty());
  CHECK(s.core.Cursor() == wxPoint(0, 0));
  CHECK(s.Send("a=p,i=42,U=2,c=2,r=2").find("ENOTSUP") != std::string::npos);

  // The second cell in each row inherits its image position from the first.
  const auto cells = "\033[1;3H\033[38;5;42m" + placeholder + "\u0305\u0305" +
                     placeholder + "\033[2;3H" + placeholder + "\u030D" +
                     placeholder + "\033[39m";
  for (char byte : cells)
    s.core.PutData(std::string(1, byte));
  CHECK(s.core.Cursor() == wxPoint(4, 1));
  CHECK(s.core.ViewBufferRow(0)[2].ch == U' ');
  auto draws = s.Visible();
  CHECK(draws.size() == 2);
  if (draws.size() != 2)
    return;
  for (unsigned row = 0; row < 2; ++row) {
    CHECK(draws[row].z == -1);
    CHECK(draws[row].destination == wxRect2DDouble(16, row * 16, 16, 16));
    CHECK(draws[row].source == wxRect2DDouble(0, row * 2, 2, 2));
  }

  s.core.PutData("\033[4;1H\n\n");
  CHECK(s.Visible().empty());
  s.core.SetViewStart(0);
  draws = s.Visible();
  CHECK(draws.size() == 2);
  if (draws.size() == 2)
    CHECK(draws[1].source == wxRect2DDouble(0, 2, 2, 2));
  CHECK(s.core.ViewBufferRow(0)[2].ch == U' ');
  s.core.PutData("\033[3J");
  CHECK(s.Visible().empty());
}

void UnicodePlaceholderIds() {
  Session s;
  const std::string placeholder = "\U0010EEEE";
  const std::string imageId = "33620483"; // 0x02010203
  CHECK(s.Send("a=T,q=2,U=1,c=3,r=1,f=24,s=3,v=2,p=513,i=" + imageId + ";" +
               std::string(24, 'A'))
            .empty());
  // Truecolor carries the low 24 bits, the third mark carries the high
  // byte, and the underline color picks placement 513.
  s.core.PutData("\033[1;6H\033[38;2;1;2;3m\033[58:2::0:2:1m" + placeholder +
                 "\u0305\u0305\u030E" + placeholder + "\u0305\u030D" +
                 placeholder + "\u0305\u030E");
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination == wxRect2DDouble(40, 0, 24, 16));
    CHECK(draws[0].source == wxRect2DDouble(0, 0, 3, 2));
  }
  CHECK(s.Send("a=d,d=a").empty());
  CHECK(s.Visible().size() == 1);
  s.core.PutData("\033[1;6H\033[3X");
  CHECK(s.Visible().empty());
  s.core.PutData("\033[1;8H" + placeholder + "\u0305\u030E\u030E");
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination == wxRect2DDouble(56, 0, 8, 16));
    CHECK(draws[0].source == wxRect2DDouble(2, 0, 1, 2));
  }
  CHECK(s.Send("a=d,d=i,p=513,i=" + imageId).empty());
  CHECK(s.Visible().empty());
}

void LayerOrderAndClipping() {
  Session s;
  s.core.PutData("\033[1;8H");
  CHECK(s.Send("a=T,i=8,s=1,v=1,C=1,c=4,r=2;AAAA/w==") ==
        Command("i=8;OK"));
  CHECK(s.Send("a=T,i=7,s=1,v=1,C=1,z=-9;AAAA/w==") ==
        Command("i=7;OK"));
  CHECK(s.Send("a=T,i=6,s=1,v=1,C=1,c=4,r=2;AAAA/w==") ==
        Command("i=6;OK"));
  const auto draws = s.Visible();
  CHECK(draws.size() == 3);
  if (draws.size() == 3) {
    CHECK(draws[0].z == -9);
    CHECK(draws[1].destination.m_x == 56);
    CHECK(draws[1].destination.m_width == 8);
    CHECK(draws[1].source.m_width == 0.25);
    CHECK(draws[1].image != draws[2].image);
  }
}

void TallImageAndCellResize() {
  Session s;
  CHECK(s.Send("a=T,i=1,s=1,v=1,r=10;AAAA/w==") == Command("i=1;OK"));
  CHECK(s.core.ShellStart() == 7);
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].source.m_y + draws[0].source.m_height == 1);
    CHECK(draws[0].destination.m_height == 48);
  }
  s.core.SetViewStart(0);
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].source.m_y == 0);
    CHECK(draws[0].destination.m_height == 64);
  }

  s.core.Reset();
  CHECK(s.Send("a=T,i=1,s=1,v=1,r=10,C=1;AAAA/w==") == Command("i=1;OK"));
  CHECK(s.core.ShellStart() == 0);
  CHECK(s.core.Cursor() == wxPoint(0, 0));
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK(draws[0].destination.m_height == 64);

  s.core.Reset();
  CHECK(s.Send("a=T,i=2,f=24,s=2,v=32,C=1,X=2;" +
               std::string(256, 'A')) == Command("i=2;OK"));
  s.core.SetCellSize(4, 8);
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].source.m_height == 32);
    CHECK(draws[0].destination.m_height == 16);
    CHECK(draws[0].destination.m_width == 1);
    CHECK(draws[0].destination.m_x == 1);
  }
}

void ImageBelowScrollRegion() {
  Session s;
  s.core.PutData("\033[1;2r\033[4;1H");
  CHECK(s.Send("a=T,i=1,s=1,v=1,r=100;AAAA/w==") == Command("i=1;OK"));
  const auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1) {
    CHECK(draws[0].destination.m_y == 48);
    CHECK(draws[0].destination.m_height == 16);
    CHECK(draws[0].source.m_y == 0);
  }
}

void SharedRowEviction() {
  Session s;
  CHECK(s.Send("a=T,C=1,s=1,v=1,z=1;AAAA/w==").empty());
  CHECK(s.Send("a=T,C=1,s=1,v=1,z=2;AAAA/w==").empty());
  auto draws = s.Visible();
  CHECK(draws.size() == 2);
  if (draws.size() != 2)
    return;
  const std::weak_ptr<const terminal::KittyImage> first = draws[0].image;
  const std::weak_ptr<const terminal::KittyImage> second = draws[1].image;
  draws.clear();
  s.core.PutData("\033[2;1H");
  CHECK(s.Send("a=T,C=1,s=1,v=1,z=3;AAAA/w==").empty());

  // Keep eight lines of scrollback. The ninth scroll drops the shared row
  // while the next row and its placement remain available.
  s.core.PutData("\033[4;1H" + std::string(9, '\n'));
  CHECK(first.expired());
  CHECK(second.expired());
  s.core.SetViewStart(0);
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() == 1)
    CHECK(draws[0].z == 3);
}

void PlacementLimit() {
  Session s;
  CHECK(s.Send("a=t,i=1,s=1,v=1;AAAA/w==") == Command("i=1;OK"));
  for (unsigned p = 1; p <= 1025; ++p) {
    const auto number = std::to_string(p);
    CHECK(s.Send("a=p,i=1,C=1,p=" + number + ",z=" + number) ==
          Command("i=1,p=" + number + ";OK"));
  }
  const auto draws = s.Visible();
  CHECK(draws.size() == 1024);
  if (!draws.empty()) {
    CHECK(draws.front().z == 2);
    CHECK(draws.back().z == 1025);
  }
}

void ImageStorageLimit() {
  Session s;
  wxMemoryOutputStream compressed;
  wxZlibOutputStream deflate(compressed);
  const std::string row(4096, '\0');
  for (int i = 0; i < 4096; ++i)
    deflate.Write(row.data(), row.size());
  CHECK(deflate.Close());
  const auto base64 = wxBase64Encode(
      compressed.GetOutputStreamBuffer()->GetBufferStart(),
      compressed.GetSize()).ToStdString();
  // Each image costs 64 MiB of the store's budget, including anonymous images.
  const auto payload = ",f=8,s=4096,v=4096,o=z,C=1,c=1;" + base64;
  CHECK(s.Send("a=T" + payload).empty());
  CHECK(s.Visible().size() == 1);
  auto draws = s.Visible();
  if (draws.size() != 1)
    return;
  std::weak_ptr<const terminal::KittyImage> anonymous = draws[0].image;
  draws.clear();
  CHECK(s.Send("a=T,i=1" + payload) == Command("i=1;OK"));
  CHECK(s.Send("a=t" + payload).empty());
  CHECK(!anonymous.expired());
  CHECK(s.Visible().size() == 2);
  CHECK(s.Send("a=T,i=2" + payload) == Command("i=2;OK"));
  CHECK(anonymous.expired());
  CHECK(s.Visible().size() == 2);
  CHECK(s.Send("a=T,i=3" + payload) == Command("i=3;OK"));
  CHECK(s.Send("a=p,i=1").find("ENOENT") != std::string::npos);
  CHECK(s.Visible().size() == 2);
}

void AnonymousImageLifetime() {
  Session s;
  CHECK(s.Send("a=T,C=1,s=1,v=1;AAAA/w==").empty());
  auto draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() != 1)
    return;
  std::weak_ptr<const terminal::KittyImage> image = draws[0].image;
  draws.clear();
  s.core.PutData("\033[2J");
  CHECK(s.Visible().empty());
  CHECK(image.expired());

  CHECK(s.Send("a=T,C=1,s=1,v=1;AAAA/w==").empty());
  draws = s.Visible();
  CHECK(draws.size() == 1);
  if (draws.size() != 1)
    return;
  image = draws[0].image;
  draws.clear();
  CHECK(s.Send("a=d").empty());
  CHECK(s.Visible().empty());
  CHECK(image.expired());
}

} // namespace

int main() {
  ParserAndQuery();
  TransferAndPlacement();
  Formats();
  IcatStream();
  ScrollAndErase();
  UnicodePlaceholders();
  UnicodePlaceholderIds();
  LayerOrderAndClipping();
  TallImageAndCellResize();
  ImageBelowScrollRegion();
  SharedRowEviction();
  PlacementLimit();
  ImageStorageLimit();
  AnonymousImageLifetime();
  return failures ? 1 : 0;
}
