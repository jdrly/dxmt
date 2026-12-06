// gw2-test: metal
// gw2-build: U=($(sed -n "/^winemetal_unix_src = files(/,/^)/s/^ *'\([a-z0-9_]*\.c\)'.*/\1/p" src/winemetal/unix/meson.build))
// gw2-build: (( ${#U} >= 1 ))
// gw2-build: [[ " ${U[*]} " == *" winemetal_unix.c "* ]]
// gw2-build: for arch in x86_64 arm64; do
// gw2-build:   for f in $U; do [[ -s $T/u_${f:r}_$arch.o ]] || clang -c -x objective-c -std=gnu17 -fblocks -fno-objc-arc -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Wno-unused-function -Isrc/airconv -Isrc/nativemetal -Isrc/winemetal src/winemetal/unix/$f -o $T/u_${f:r}_$arch.o; done
// gw2-build:   [[ -s $T/thunks_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal src/winemetal/winemetal_thunks.c -o $T/thunks_$arch.o
// gw2-build:   [[ -s $T/airconv_absent_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -Wno-ignored-attributes -Isrc/airconv tests/gw2/shim/airconv_absent.c -o $T/airconv_absent_$arch.o
// gw2-build:   clang++ -std=c++20 -fobjc-arc -Wall -arch $arch -mmacosx-version-min=26.0 -DDXMT_PAGE_SIZE=4096 -DGW2_TEST_REAL_ENV=1 -Itests/gw2/shim -Isrc/winemetal -Isrc/dxmt -Isrc/util -Iinclude tests/gw2/presenter_layer_alpha_test.mm src/dxmt/dxmt_presenter.cpp src/dxmt/dxmt_gw2_present.cpp src/dxmt/dxmt_gw2_switches.cpp src/dxmt/dxmt_gw2_mtl4_queue.cpp src/dxmt/dxmt_gw2_mtl4_encoding.cpp $T/thunks_$arch.o $T/u_*_$arch.o $T/airconv_absent_$arch.o -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation -framework CoreGraphics -framework ColorSync -framework Cocoa -lsqlite3 -o ${OUT}_$arch
// gw2-build: done
// gw2-run: for arch in x86_64 arm64; do ${OUT}_$arch; DXMT_LAYER_ALPHA=0 ${OUT}_$arch; DXMT_LAYER_ALPHA=true ${OUT}_$arch; DXMT_LAYER_ALPHA=1 ${OUT}_$arch; done
// gw2-run: MTL_DEBUG_LAYER=1 DXMT_LAYER_ALPHA=1 ${OUT}_arm64
//
// gw2 (#371): DXMT_LAYER_ALPHA on DXMT's Presenter (src/dxmt/dxmt_presenter.cpp,
// src/dxmt/dxmt_gw2_present.cpp) through the real bridge (_MetalLayer_setProps,
// _MetalLayer_getProps) and the real present shader (src/dxmt/dxmt_command.metal) on a real
// Metal 3 queue and CAMetalLayer. Runs on GitHub's runner (AppleParavirtDevice) and on a real Mac.
//
// What it checks, in both states (unset/0/true -> opaque=YES, 1 -> opaque=NO):
// - Before constructing Presenter, the layer starts at the opposite opacity, so Presenter and
//   _MetalLayer_setProps must actively set it.
// - Presenter::Presenter writes the expected info line (`Presenter: layer opaque=1` without
//   naming DXMT_LAYER_ALPHA when off; `Presenter: layer opaque=0 (DXMT_LAYER_ALPHA=1)` when on).
// - Presenting a half-transparent premultiplied back buffer (BGRA8 {32, 64, 128, 128}) leaves
//   layer.opaque and WMTLayerProps.opaque at the expected value and preserves the pixel RGBA and
//   alpha in the drawable (1x and 4x MSAA).
// - Subsequent setProps calls (resize via changeLayerProperties, changeDisplaySync) keep the same
//   layer.opaque.
//
// Exit 77 (skipped): no Metal device, or a layer without a window gave no drawable.

#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include "dxmt_gw2_lifetime.hpp"
#include "dxmt_gw2_present.hpp"
#include "dxmt_gw2_stats.hpp"
#include "dxmt_presenter.hpp"
#include "log/log.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                  \
      std::printf(__VA_ARGS__);                                                                    \
      std::printf("\n");                                                                           \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

// --- what the rest of DXMT provides (same stubs as presenter_layer_set_test.mm)
namespace dxmt::gw2 {
void
registerSection(const char *, SectionFn) {}
bool
statsEnabled() {
  return false;
}
int64_t
nowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
void
residencyBeforeCommit() {}
bool
mtl4DeviceResidencyRequested() {
  return false;
}
namespace lifetime {
void
useSlow(uint32_t, uint64_t, obj_handle_t, Kind) {}
void
completedSlow(uint32_t, uint64_t) {}
} // namespace lifetime
} // namespace dxmt::gw2

namespace dxmt {
WMTPixelFormat
Forget_sRGB(WMTPixelFormat format) {
  return format == WMTPixelFormatBGRA8Unorm_sRGB ? WMTPixelFormatBGRA8Unorm : format;
}

static std::string
readFile(const char *path) {
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

InternalCommandLibrary::InternalCommandLibrary(WMT::Device device) {
  std::string source = readFile("src/dxmt/dxmt_command.metal");
  const std::string include = "#include \"dxmt_command_constants.hpp\"";
  auto at = source.find(include);
  if (at == std::string::npos) {
    std::printf("FAIL: src/dxmt/dxmt_command.metal not found or changed (run from the checkout's root)\n");
    std::exit(1);
  }
  source.replace(at, include.size(), readFile("src/dxmt/dxmt_command_constants.hpp"));
  NSError *error = nil;
  id<MTLDevice> mtl = (__bridge id<MTLDevice>)(void *)device.handle;
  id<MTLLibrary> library = [mtl newLibraryWithSource:@(source.c_str()) options:nil error:&error];
  if (!library) {
    std::printf("FAIL: dxmt_command.metal: %s\n", error.localizedDescription.UTF8String);
    std::exit(1);
  }
  library_ = WMT::Reference<WMT::Library>((obj_handle_t)(__bridge_retained void *)library);
}
} // namespace dxmt

using dxmt::Presenter;
using dxmt::Rc;

template <typename T>
static obj_handle_t
H(T object) {
  return (obj_handle_t)(__bridge void *)object;
}

static std::vector<std::string> *g_info_lines = nullptr;
static void
captureInfo(const std::string &line) {
  if (g_info_lines)
    g_info_lines->push_back(line);
}

constexpr uint32_t kSize = 64;

static bool
samePixel(const uint8_t *got, const uint8_t (&want)[4]) {
  for (int c = 0; c < 4; c++)
    if (std::abs(int(got[c]) - int(want[c])) > 1)
      return false;
  return true;
}

static void
presentAndCheck(
    id<MTLDevice> device, id<MTLCommandQueue> queue, CAMetalLayer *layer, Presenter &presenter,
    uint8_t sample_count, bool expect_opaque, const char *label
) {
  // Half-transparent premultiplied BGRA8: B=32, G=64, R=128, A=128 (0.5 alpha).
  const uint8_t want[4] = {32, 64, 128, 128};

  MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:kSize
                                                                                 height:kSize
                                                                              mipmapped:NO];
  desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  desc.storageMode = MTLStorageModePrivate;
  if (sample_count > 1) {
    desc.textureType = MTLTextureType2DMultisample;
    desc.sampleCount = sample_count;
  }
  id<MTLTexture> backbuffer = [device newTextureWithDescriptor:desc];
  CHECK(backbuffer != nil, "%s: backbuffer creation failed", label);
  if (!backbuffer)
    return;

  presenter.changeLayerProperties(WMTPixelFormatBGRA8Unorm, WMTColorSpaceSRGB, kSize, kSize, sample_count);
  auto state = presenter.synchronizeLayerProperties();

  const BOOL want_opaque_objc = expect_opaque ? YES : NO;
  CHECK(layer.opaque == want_opaque_objc, "%s: layer.opaque=%d before present, expected %d", label,
        int(layer.opaque), int(want_opaque_objc));
  WMTLayerProps props{};
  WMT::MetalLayer{H(layer)}.getProps(props);
  CHECK(props.opaque == expect_opaque, "%s: WMTLayerProps.opaque=%d, expected %d", label, int(props.opaque),
        int(expect_opaque));

  id<MTLBuffer> readback = [device newBufferWithLength:kSize * kSize * 4 options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> mtl_cb = [queue commandBuffer];
  {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = backbuffer;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor =
        MTLClearColorMake(want[2] / 255.0, want[1] / 255.0, want[0] / 255.0, want[3] / 255.0);
    id<MTLRenderCommandEncoder> clear = [mtl_cb renderCommandEncoderWithDescriptor:rpd];
    [clear endEncoding];
  }

  WMT::CommandBuffer cmdbuf{H(mtl_cb)};
  auto drawable = presenter.encodeCommands(
      cmdbuf, WMT::Texture{H(backbuffer)}, state.metadata, [](WMT::RenderCommandEncoder) {},
      [](WMT::RenderCommandEncoder) {}
  );
  CHECK(drawable.handle != 0, "%s: nextDrawable returned nil", label);
  if (!drawable.handle)
    return;

  {
    id<MTLBlitCommandEncoder> blit = [mtl_cb blitCommandEncoder];
    [blit copyFromTexture:(__bridge id<MTLTexture>)(void *)drawable.texture().handle
                   sourceSlice:0
                   sourceLevel:0
                  sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(kSize, kSize, 1)
                      toBuffer:readback
             destinationOffset:0
        destinationBytesPerRow:kSize * 4
      destinationBytesPerImage:kSize * kSize * 4];
    [blit endEncoding];
  }

  cmdbuf.presentDrawable(drawable);
  cmdbuf.commit();
  cmdbuf.waitUntilCompleted();
  CHECK(cmdbuf.status() == WMTCommandBufferStatusCompleted, "%s: command buffer status %u", label,
        unsigned(cmdbuf.status()));

  CHECK(layer.opaque == want_opaque_objc, "%s: layer.opaque=%d after present, expected %d", label,
        int(layer.opaque), int(want_opaque_objc));

  const auto *pixels = static_cast<const uint8_t *>(readback.contents);
  uint32_t bad = 0;
  for (uint32_t p = 0; p < kSize * kSize; p++) {
    if (!samePixel(pixels + p * 4, want))
      bad++;
  }
  CHECK(bad == 0, "%s: %u of %u pixels differed from BGRA {%u, %u, %u, %u} (first: {%u, %u, %u, %u})", label,
        bad, kSize * kSize, want[0], want[1], want[2], want[3], pixels[0], pixels[1], pixels[2], pixels[3]);
}

int
main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      std::printf("skip: no Metal device\n");
      return 77;
    }
    {
      CAMetalLayer *probe = [CAMetalLayer layer];
      probe.device = device;
      probe.drawableSize = CGSizeMake(kSize, kSize);
      if (![probe nextDrawable]) {
        std::printf("skip: a layer without a window gave no drawable\n");
        return 77;
      }
    }

    const char *raw = std::getenv("DXMT_LAYER_ALPHA");
    const bool expect_alpha = raw && std::string(raw) == "1";
    const bool expect_opaque = !expect_alpha;
    const char *raw_show = raw ? raw : "<unset>";

    std::printf("device: %s (%s), DXMT_LAYER_ALPHA=%s\n", device.name.UTF8String,
#if defined(__x86_64__)
                "x86_64"
#else
                "arm64"
#endif
                ,
                raw_show);

    WMT::Device wmt_device{H(device)};
    dxmt::InternalCommandLibrary lib(wmt_device);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CHECK(queue != nil, "newCommandQueue");
    if (!queue)
      return 1;

    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(kSize, kSize);
    // Start at the opposite opacity so Presenter and _MetalLayer_setProps must actively set it.
    layer.opaque = expect_opaque ? NO : YES;

    std::vector<std::string> info_lines;
    g_info_lines = &info_lines;
    dxmt::Logger::on_info = captureInfo;
    Rc<Presenter> presenter = new Presenter(wmt_device, WMT::MetalLayer{H(layer)}, lib, 1.0f, 1);
    dxmt::Logger::on_info = nullptr;
    g_info_lines = nullptr;

    const std::string want_line =
        expect_alpha ? "Presenter: layer opaque=0 (DXMT_LAYER_ALPHA=1)" : "Presenter: layer opaque=1";
    CHECK(info_lines.size() == 1, "Presenter::Presenter logged %zu info lines, expected 1", info_lines.size());
    if (!info_lines.empty()) {
      CHECK(info_lines[0] == want_line, "log line was '%s', expected '%s'", info_lines[0].c_str(),
            want_line.c_str());
      if (!expect_alpha)
        CHECK(info_lines[0].find("DXMT_LAYER_ALPHA") == std::string::npos,
              "off log line must not name DXMT_LAYER_ALPHA: '%s'", info_lines[0].c_str());
    }

    presentAndCheck(device, queue, layer, *presenter, 1, expect_opaque, "1x");

    uint8_t last_samples = 1;
    if ([device supportsTextureSampleCount:4]) {
      presentAndCheck(device, queue, layer, *presenter, 4, expect_opaque, "4x-msaa");
      last_samples = 4;
    } else {
      std::printf("note: 4x MSAA unsupported on %s; skipped 4x check\n", device.name.UTF8String);
    }

    // Subsequent setProps calls (resize with unchanged format/samples and display sync toggle) must preserve layer.opaque.
    presenter->changeLayerProperties(WMTPixelFormatBGRA8Unorm, WMTColorSpaceSRGB, kSize / 2, kSize / 2, last_samples);
    CHECK(layer.opaque == (expect_opaque ? YES : NO), "layer.opaque changed after resize");
    presenter->changeDisplaySync(true);
    CHECK(layer.opaque == (expect_opaque ? YES : NO), "layer.opaque changed after changeDisplaySync");

    std::printf("RESULT layer-alpha (DXMT_LAYER_ALPHA=%s): opaque=%d log=\"%s\"\n", raw_show, int(layer.opaque),
                info_lines.empty() ? "" : info_lines[0].c_str());
  }
  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("ok\n");
  return 0;
}
