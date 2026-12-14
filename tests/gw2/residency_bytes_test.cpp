// gw2-test: pure
// gw2-build: awk '/^(IsBlockCompressionFormat|MTLGetTexelSize|gw2TextureBytes)\(/{print prev; emit=1} emit{print} /^}/{emit=0} {prev=$0}' src/dxmt/dxmt_format.cpp src/dxmt/dxmt_texture.cpp >$T/residency_bytes.inc
// gw2-build: clang++ -std=c++20 -I$T -Isrc/dxmt -Isrc/winemetal tests/gw2/residency_bytes_test.cpp -o $OUT

#include "dxmt_format.hpp"
#include <algorithm>
#include <cassert>

namespace dxmt {
#include "residency_bytes.inc"
}

int
main() {
  using namespace dxmt;
  WMTTextureInfo info{};
  info.width = 3840;
  info.height = 2160;
  info.pixel_format = WMTPixelFormatDepth32Float_Stencil8;
  assert(MTLGetTexelSize(info.pixel_format) == 0);
  assert(gw2TextureBytes(info) == 66'355'200);

  info.width = 8;
  info.height = 4;
  info.array_length = 3;
  info.mipmap_level_count = 3;
  info.pixel_format = WMTPixelFormatDepth24Unorm_Stencil8;
  assert(gw2TextureBytes(info) == (32 + 8 + 2) * 3 * 4);
  info.pixel_format = WMTPixelFormatX24_Stencil8;
  assert(gw2TextureBytes(info) == (32 + 8 + 2) * 3 * 4);
  info.pixel_format = WMTPixelFormatX32_Stencil8;
  assert(gw2TextureBytes(info) == (32 + 8 + 2) * 3 * 8);

  info.mipmap_level_count = 1;
  info.sample_count = 4;
  info.pixel_format = WMTPixelFormatStencil8;
  assert(gw2TextureBytes(info) == 32 * 3 * 4);
  info.pixel_format = WMTPixelFormatRGBA8Unorm;
  assert(gw2TextureBytes(info) == 32 * 3 * 4 * 4);
}
