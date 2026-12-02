// gw2-test: metal
// gw2-build: U=($(sed -n "/^winemetal_unix_src = files(/,/^)/s/^ *'\([a-z0-9_]*\.c\)'.*/\1/p" src/winemetal/unix/meson.build))
// gw2-build: (( ${#U} >= 1 ))
// gw2-build: [[ " ${U[*]} " == *" winemetal_unix.c "* ]]
// gw2-build: for arch in x86_64 arm64; do
// gw2-build:   for f in $U; do [[ -s $T/u_${f:r}_$arch.o ]] || clang -c -x objective-c -std=gnu17 -fblocks -fno-objc-arc -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Wno-unused-function -Isrc/airconv -Isrc/nativemetal -Isrc/winemetal src/winemetal/unix/$f -o $T/u_${f:r}_$arch.o; done
// gw2-build:   [[ -s $T/thunks_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal src/winemetal/winemetal_thunks.c -o $T/thunks_$arch.o
// gw2-build:   [[ -s $T/airconv_absent_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -Wno-ignored-attributes -Isrc/airconv tests/gw2/shim/airconv_absent.c -o $T/airconv_absent_$arch.o
// gw2-build:   clang++ -std=c++20 -fobjc-arc -Wall -Wextra -arch $arch -mmacosx-version-min=26.0 -Itests/gw2/shim -Isrc/winemetal -Isrc/dxmt tests/gw2/fence_relay_test.mm src/dxmt/dxmt_gw2_mtl4_queue.cpp src/dxmt/dxmt_gw2_mtl4_encoding.cpp $T/thunks_$arch.o $T/u_*_$arch.o $T/airconv_absent_$arch.o -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation -framework CoreGraphics -framework ColorSync -framework Cocoa -lsqlite3 -o ${OUT}_$arch
// gw2-build: done
// gw2-run: ${OUT}_x86_64 && MTL_DEBUG_LAYER=1 ${OUT}_arm64
//
// gw2 (#384): the fence order DXMT relies on, on a real Metal 4 queue (Mtl4Queue, Mtl4Encoding and the
// bridge's replay as DXMT runs them; no Wine, no game). #384's probe of the ranked list's top three.
//
// A writer (a compute thread that spins for milliseconds, a render pass of a million fragments, or a
// 128 MB blit fill; each ends by writing a token) updates fence A. A reader copies the token: a compute
// dispatch, a blit, or a render pass whose fragment function reads it and that waits before its
// pre-raster stages, its fragment stage or both. Each round is one command buffer.
// - Relays between them: none (the reader doesn't wait), none needed (the reader waits on A), an
//   empty compute encoder that waits on A before the blit stage and updates B after it (the
//   present's relay, MetalFX's begin and end, a skipped pass), the same with a 4-byte copy between,
//   an empty clear pass that waits on A before the fragment stage and updates B after it. Every fenced
//   case must see the token in every round.
// - A compute writer and reader with an empty compute encoder between them or not, in one command
//   buffer or two: the fenced reader must see the token; the unfenced counts are printed.
// - Visibility: the token stored or loaded atomically, and a queue barrier with or without a cache
//   flush, with the fence and without it: every case must see the token.
// RESULT lines carry the counts.

#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "dxmt_gw2_mtl4_encoding.hpp"
#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_stats.hpp"
extern "C" {
#include "winemetal_thunks.h"
}

using namespace dxmt::gw2;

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

namespace dxmt::gw2 {
void
registerSection(const char *, SectionFn) {}
bool
statsEnabled() {
  return false;
}
void
residencyBeforeCommit() {}
bool
mtl4DeviceResidencyRequested() {
  return false;
}
} // namespace dxmt::gw2

template <typename T>
static obj_handle_t
H(T object) {
  return (obj_handle_t)(uintptr_t)(__bridge void *)object;
}

static const char *kSource = R"(
#include <metal_stdlib>
using namespace metal;
// data[0]: steps, data[2]: seed, data[4]: token. Writes data[1] = the token after the spin.
kernel void writer(device uint *data [[buffer(0)]]) {
  uint x = data[2];
  for (uint i = 0; i < data[0]; i++)
    x = x * 1664525u + 1013904223u;
  data[3] = x;
  data[1] = data[4];
}
// data[5]: fragments done, data[6]: fragments in all, data[7]: steps each, data[8]: the target's
// width. Each fragment keeps its result in a scratch word of its own; the last one writes data[1].
fragment float4 writer_fs(float4 pos [[position]], device uint *data [[buffer(0)]],
                          device uint *scratch [[buffer(1)]]) {
  uint x = data[2] + uint(pos.x) * 31u + uint(pos.y);
  for (uint i = 0; i < data[7]; i++)
    x = x * 1664525u + 1013904223u;
  scratch[uint(pos.y) * data[8] + uint(pos.x)] = x;
  uint done = atomic_fetch_add_explicit((device atomic_uint *)&data[5], 1u, memory_order_relaxed);
  if (done + 1u == data[6])
    data[1] = data[4];
  return float4(0.0);
}
vertex float4 fullscreen(uint vid [[vertex_id]]) {
  float2 p = float2((vid << 1) & 2, vid & 2);
  return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
kernel void writer_atomic(device uint *data [[buffer(0)]]) {
  uint x = data[2];
  for (uint i = 0; i < data[0]; i++)
    x = x * 1664525u + 1013904223u;
  data[3] = x;
  atomic_store_explicit((device atomic_uint *)&data[1], data[4], memory_order_relaxed);
}
kernel void reader_atomic(device uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = atomic_load_explicit((device atomic_uint *)src, memory_order_relaxed);
}
kernel void reader(device const uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = src[0];
}
fragment float4 reader_fs(device const uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = src[0];
  return float4(0.0);
}
)";

constexpr uint32_t kRounds = 8;
constexpr uint32_t kSpin = 4'000'000;     // milliseconds on an M1
constexpr uint64_t kFill = 128ull << 20;  // the blit writer's fill
constexpr uint32_t kWriterSize = 1024;    // the render writer's target, a fragment per pixel
constexpr uint32_t kFragmentSteps = 2048; // each of its fragments' steps

static id<MTLDevice> g_device;
static id<MTLComputePipelineState> g_writer, g_reader, g_writer_atomic, g_reader_atomic;
static id<MTLRenderPipelineState> g_reader_fs, g_writer_fs;
static id<MTLTexture> g_writer_target; // kWriterSize square
static id<MTLBuffer> g_scratch, g_big; // the render writer's words; the blit writer's fill
static id<MTLTexture> g_target; // 1x1: the render reader's one fragment, the clear relay's attachment
static id<MTLBuffer> g_word;    // the copy relay's 8 bytes

static id<MTLBuffer>
newBuffer(NSUInteger length) {
  return [g_device newBufferWithLength:length
                               options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
}

static std::vector<id<MTLBuffer>> g_arenas;
static Mtl4Encoding::BytesAllocator
bytesAllocator() {
  return [](uint64_t size) {
    id<MTLBuffer> buffer = newBuffer(size);
    g_arenas.push_back(buffer);
    return Mtl4Encoding::Bytes{WMT::Buffer{H(buffer)}, 0, false};
  };
}

struct Dispatch {
  wmtcmd_compute_setpso pso{};
  wmtcmd_compute_setbuffer buffers[2]{};
  wmtcmd_compute_dispatch dispatch{};

  Dispatch(id<MTLComputePipelineState> pipeline, std::vector<id<MTLBuffer>> bound, uint64_t offset0 = 0,
           uint64_t offset1 = 0) {
    pso.type = WMTComputeCommandSetPSO;
    pso.pso = H(pipeline);
    pso.threadgroup_size = {1, 1, 1};
    wmtcmd_base *last = (wmtcmd_base *)&pso;
    for (size_t i = 0; i < bound.size() && i < 2; i++) {
      buffers[i].type = WMTComputeCommandSetBuffer;
      buffers[i].buffer = H(bound[i]);
      buffers[i].index = uint8_t(i);
      buffers[i].offset = i ? offset1 : offset0;
      last->next.set(&buffers[i]);
      last = (wmtcmd_base *)&buffers[i];
    }
    dispatch.type = WMTComputeCommandDispatch;
    dispatch.size = {1, 1, 1};
    dispatch.next.set(nullptr);
    last->next.set(&dispatch);
  }
  const wmtcmd_compute_nop *
  head() const {
    return (const wmtcmd_compute_nop *)&pso;
  }
};

struct Draw {
  wmtcmd_render_setpso pso{};
  wmtcmd_render_setbuffer buffers[2]{};
  wmtcmd_render_draw draw{};

  Draw(id<MTLRenderPipelineState> pipeline, id<MTLBuffer> b0, uint64_t o0, id<MTLBuffer> b1, uint64_t o1) {
    pso.type = WMTRenderCommandSetPSO;
    pso.pso = H(pipeline);
    pso.next.set(&buffers[0]);
    buffers[0].type = buffers[1].type = WMTRenderCommandSetFragmentBuffer;
    buffers[0].buffer = H(b0);
    buffers[0].offset = o0;
    buffers[0].index = 0;
    buffers[1].buffer = H(b1);
    buffers[1].offset = o1;
    buffers[1].index = 1;
    buffers[0].next.set(&buffers[1]);
    buffers[1].next.set(&draw);
    draw.type = WMTRenderCommandDraw;
    draw.next.set(nullptr);
    draw.primitive_type = WMTPrimitiveTypeTriangle;
    draw.vertex_count = 3;
    draw.instance_count = 1;
  }
  const wmtcmd_render_nop *
  head() const {
    return (const wmtcmd_render_nop *)&pso;
  }
};

static wmtcmd_blit_copy_from_buffer_to_buffer
copyWord(id<MTLBuffer> src, uint64_t src_offset, id<MTLBuffer> dst, uint64_t dst_offset) {
  wmtcmd_blit_copy_from_buffer_to_buffer copy{};
  copy.type = WMTBlitCommandCopyFromBufferToBuffer;
  copy.next.set(nullptr);
  copy.src = H(src);
  copy.src_offset = src_offset;
  copy.dst = H(dst);
  copy.dst_offset = dst_offset;
  copy.copy_length = 4;
  return copy;
}

static WMTRenderPassInfo
targetPass(id<MTLTexture> target, WMTLoadAction load) {
  WMTRenderPassInfo info{};
  WMT::InitializeRenderPassInfo(info);
  info.colors[0].texture = H(target);
  info.colors[0].load_action = load;
  info.colors[0].store_action = WMTStoreActionStore;
  info.default_raster_sample_count = 1;
  info.render_target_width = uint32_t(target.width);
  info.render_target_height = uint32_t(target.height);
  return info;
}

enum Writer { kWriteCompute, kWriteRender, kWriteBlit, kWriters };
static const char *const kWriterNames[kWriters] = {"compute", "render", "blit"};
enum Relay { kUnfenced, kDirect, kEmpty, kCopy, kClear, kRelays };
static const char *const kRelayNames[kRelays] = {"unfenced", "none", "empty", "copy", "clear"};
// the render readers read in their fragment function and wait before the pre-raster stages, the
// fragment stage or both
enum Reader { kCompute, kBlit, kRenderPre, kRenderFrag, kRenderBoth, kReaders };
static const char *const kReaderNames[kReaders] = {"compute", "blit", "render@preraster", "render@fragment",
                                                   "render@both"};

static bool
finish(Mtl4Queue &queue, uint64_t seq) {
  static bool told = false;
  bool ok = true;
  for (auto *commit : queue.wait(seq)) {
    ok = ok && commit->done() && !commit->feedback.error;
    if (commit->feedback.error && !told) {
      told = true;
      std::printf("chunk %llu: %s\n", (unsigned long long)seq,
                  ((__bridge NSError *)(void *)(uintptr_t)commit->feedback.error).description.UTF8String);
    }
  }
  queue.retire(seq);
  return ok;
}

// rounds whose reader copied the token
static uint32_t
relayCase(Mtl4Queue &queue, uint64_t &seq, Writer w, Relay relay, Reader reader) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence_a = [g_device newFence], fence_b = [g_device newFence]; // alive for the case
  WMT::Fence a{H(fence_a)}, b{H(fence_b)};
  WMT::Fence wanted = relay == kDirect ? a : b;
  // where the writer's token lands
  id<MTLBuffer> src = w == kWriteBlit ? g_big : data;
  const uint64_t offset = w == kWriteBlit ? kFill - 4 : 4;
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    const uint32_t token = round + 1;
    uint32_t *d = (uint32_t *)data.contents;
    d[0] = kSpin;
    d[1] = 0;
    d[2] = token * 7919u;
    d[4] = token;
    d[5] = 0;
    d[6] = kWriterSize * kWriterSize;
    d[7] = kFragmentSteps;
    d[8] = kWriterSize;
    Dispatch compute_writer(g_writer, {data});
    Draw render_writer(g_writer_fs, data, 0, g_scratch, 0);
    wmtcmd_blit_fillbuffer fill{};
    fill.type = WMTBlitCommandFillBuffer;
    fill.next.set(nullptr);
    fill.buffer = H(g_big);
    fill.offset = 0;
    fill.length = kFill;
    fill.value = uint8_t(token);
    Dispatch compute_reader(g_reader, {src, out}, offset, round * 4);
    Draw render_reader(g_reader_fs, src, offset, out, round * 4);
    auto blit_reader = copyWord(src, offset, out, round * 4);
    auto relay_copy = copyWord(g_word, 0, g_word, 4);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      switch (w) {
      case kWriteCompute: {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(compute_writer.head());
        encoder.updateFence(a);
        encoder.endEncoding();
        break;
      }
      case kWriteRender: {
        auto info = targetPass(g_writer_target, WMTLoadActionDontCare);
        auto encoder = encoding.renderCommandEncoder(info);
        encoder.encodeCommands(render_writer.head());
        encoder.updateFence(a, WMTRenderStageFragment);
        encoder.endEncoding();
        break;
      }
      default: {
        auto encoder = encoding.blitCommandEncoder();
        encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&fill);
        encoder.updateFence(a);
        encoder.endEncoding();
        break;
      }
      }
      if (relay == kEmpty || relay == kCopy) {
        auto encoder = encoding.blitCommandEncoder();
        encoder.waitForFence(a);
        if (relay == kCopy)
          encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&relay_copy);
        encoder.updateFence(b);
        encoder.endEncoding();
      } else if (relay == kClear) {
        auto info = targetPass(g_target, WMTLoadActionClear);
        auto encoder = encoding.renderCommandEncoder(info);
        encoder.waitForFence(a, WMTRenderStageFragment);
        encoder.updateFence(b, WMTRenderStageFragment);
        encoder.endEncoding();
      }
      const bool fenced = relay != kUnfenced;
      switch (reader) {
      case kCompute: {
        auto encoder = encoding.computeCommandEncoder(false);
        if (fenced)
          encoder.waitForFence(wanted);
        encoder.encodeCommands(compute_reader.head());
        encoder.endEncoding();
        break;
      }
      case kBlit: {
        auto encoder = encoding.blitCommandEncoder();
        if (fenced)
          encoder.waitForFence(wanted);
        encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&blit_reader);
        encoder.endEncoding();
        break;
      }
      default: {
        auto info = targetPass(g_target, WMTLoadActionDontCare);
        auto encoder = encoding.renderCommandEncoder(info);
        if (fenced && reader != kRenderFrag)
          encoder.waitForFence(wanted, WMTRenderStagePreRaster);
        if (fenced && reader != kRenderPre)
          encoder.waitForFence(wanted, WMTRenderStageFragment);
        encoder.encodeCommands(render_reader.head());
        encoder.endEncoding();
        break;
      }
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "%s writer, relay %s, reader %s, chunk %llu: a GPU error", kWriterNames[w],
          kRelayNames[relay], kReaderNames[reader], (unsigned long long)seq);
    const uint32_t want = w == kWriteBlit ? token * 0x01010101u : token;
    ordered += ((const uint32_t *)out.contents)[round] == want;
  }
  return ordered;
}

// a writer and a reader of one kind (compute, or blit), the reader right after the writer
enum Vis { kFence, kFenceAtomicRead, kFenceAtomicWrite, kFenceAtomicBoth, kFenceExec, kFenceFlush, kExec, kFlush, kVis };
static const char *const kVisNames[kVis] = {"fence",      "fence+atomic-read", "fence+atomic-write", "fence+atomic-both",
                                            "fence+exec", "fence+flush",       "exec",               "flush"};
static uint32_t
visCase(Mtl4Queue &queue, uint64_t &seq, bool blit, Vis v) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence_a = [g_device newFence]; // alive for the case
  WMT::Fence a{H(fence_a)};
  const bool fence = v < kExec;
  const bool atomic_write = v == kFenceAtomicWrite || v == kFenceAtomicBoth;
  const bool atomic_read = v == kFenceAtomicRead || v == kFenceAtomicBoth;
  const bool barrier = v == kFenceExec || v == kFenceFlush || v == kExec || v == kFlush;
  const auto visibility = (v == kFenceFlush || v == kFlush) ? WMTMtl4VisibilityDevice : WMTMtl4VisibilityNone;
  id<MTLBuffer> src = blit ? g_big : data;
  const uint64_t offset = blit ? kFill - 4 : 4;
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    const uint32_t token = round + 1;
    uint32_t *d = (uint32_t *)data.contents;
    d[0] = kSpin;
    d[1] = 0;
    d[2] = token * 7919u;
    d[4] = token;
    Dispatch writer(atomic_write ? g_writer_atomic : g_writer, {data});
    Dispatch reader(atomic_read ? g_reader_atomic : g_reader, {src, out}, offset, round * 4);
    wmtcmd_blit_fillbuffer fill{};
    fill.type = WMTBlitCommandFillBuffer;
    fill.next.set(nullptr);
    fill.buffer = H(g_big);
    fill.offset = 0;
    fill.length = kFill;
    fill.value = uint8_t(token);
    auto blit_reader = copyWord(src, offset, out, round * 4);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      if (blit) {
        auto encoder = encoding.blitCommandEncoder();
        encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&fill);
        if (fence)
          encoder.updateFence(a);
        encoder.endEncoding();
      } else {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(writer.head());
        if (fence)
          encoder.updateFence(a);
        encoder.endEncoding();
      }
      if (blit) {
        auto encoder = encoding.blitCommandEncoder();
        if (barrier)
          encoder.barrier(WMTMtl4BarrierAfterQueue, WMTStageAll, WMTStageAll, visibility);
        if (fence)
          encoder.waitForFence(a);
        encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&blit_reader);
        encoder.endEncoding();
      } else {
        auto encoder = encoding.computeCommandEncoder(false);
        if (barrier)
          encoder.barrier(WMTMtl4BarrierAfterQueue, WMTStageAll, WMTStageAll, visibility);
        if (fence)
          encoder.waitForFence(a);
        encoder.encodeCommands(reader.head());
        encoder.endEncoding();
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "%s %s, chunk %llu: a GPU error", blit ? "blit" : "compute", kVisNames[v],
          (unsigned long long)seq);
    const uint32_t want = blit ? token * 0x01010101u : token;
    ordered += ((const uint32_t *)out.contents)[round] == want;
  }
  return ordered;
}

// compute writer, then (filler: an empty compute encoder with no fence op), then a compute reader;
// split: the reader in a command buffer of its own
static uint32_t
ctrlCase(Mtl4Queue &queue, uint64_t &seq, bool filler, bool fence, bool split) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence_a = [g_device newFence]; // alive for the case
  WMT::Fence a{H(fence_a)};
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    const uint32_t token = round + 1;
    uint32_t *d = (uint32_t *)data.contents;
    d[0] = kSpin;
    d[1] = 0;
    d[2] = token * 7919u;
    d[4] = token;
    Dispatch writer(g_writer, {data});
    Dispatch reader(g_reader, {data, out}, 4, round * 4);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(writer.head());
        if (fence)
          encoder.updateFence(a);
        encoder.endEncoding();
      }
      if (filler) {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.endEncoding();
      }
      if (split)
        encoding.commitOpen();
      {
        auto encoder = encoding.computeCommandEncoder(false);
        if (fence)
          encoder.waitForFence(a);
        encoder.encodeCommands(reader.head());
        encoder.endEncoding();
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "ctrl, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == token;

  }
  return ordered;
}

int
main() {
  @autoreleasepool {
    g_device = MTLCreateSystemDefaultDevice();
    if (!g_device) {
      std::printf("no Metal device: skipped\n");
      return 77;
    }
    WMT::Device device{H(g_device)};
    if (device.metal4Support() != WMTMetal4Supported) {
      std::printf("no Metal 4 here: skipped\n");
      return 77;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [g_device newLibraryWithSource:@(kSource) options:nil error:&err];
    CHECK(lib, "shader source: %s", err.description.UTF8String);
    if (!lib)
      return 1;
    g_writer = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"writer"] error:&err];
    g_reader = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"reader"] error:&err];
    g_writer_atomic = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"writer_atomic"]
                                                              error:&err];
    g_reader_atomic = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"reader_atomic"]
                                                              error:&err];
    MTLRenderPipelineDescriptor *rd = [[MTLRenderPipelineDescriptor alloc] init];
    rd.vertexFunction = [lib newFunctionWithName:@"fullscreen"];
    rd.fragmentFunction = [lib newFunctionWithName:@"reader_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    g_reader_fs = [g_device newRenderPipelineStateWithDescriptor:rd error:&err];
    rd.fragmentFunction = [lib newFunctionWithName:@"writer_fs"];
    g_writer_fs = [g_device newRenderPipelineStateWithDescriptor:rd error:&err];
    CHECK(g_writer && g_reader && g_reader_fs && g_writer_fs, "pipelines: %s", err.description.UTF8String);
    if (!g_writer || !g_reader || !g_reader_fs || !g_writer_fs)
      return 1;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:1
                                                                                 height:1
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    g_target = [g_device newTextureWithDescriptor:td];
    td.width = td.height = kWriterSize;
    g_writer_target = [g_device newTextureWithDescriptor:td];
    g_word = newBuffer(8);
    g_scratch = [g_device newBufferWithLength:4 * kWriterSize * kWriterSize
                                      options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
    g_big = [g_device newBufferWithLength:kFill
                                  options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];

    Mtl4Queue queue(device, 4);
    CHECK(queue.valid(), "the queue isn't valid");
    uint64_t seq = 1;
    for (int w = 0; w < kWriters; w++)
      for (int relay = 0; relay < kRelays; relay++) {
        std::string line;
        for (int reader = 0; reader < kReaders; reader++) {
          uint32_t seen = relayCase(queue, seq, Writer(w), Relay(relay), Reader(reader));
          CHECK(relay == kUnfenced || seen == kRounds, "%s writer, relay %s, %s reader: %u of %u rounds",
                kWriterNames[w], kRelayNames[relay], kReaderNames[reader], seen, kRounds);
          line += std::string(reader ? ", " : "") + kReaderNames[reader] + " " + std::to_string(seen);
        }
        std::printf("RESULT %s writer, relay %s, rounds of %u whose reader saw the token: %s\n", kWriterNames[w],
                    kRelayNames[relay], kRounds, line.c_str());
      }
    for (int split = 0; split < 2; split++)
      for (int filler = 0; filler < 2; filler++) {
        uint32_t fenced = ctrlCase(queue, seq, filler, true, split);
        uint32_t unfenced = ctrlCase(queue, seq, filler, false, split);
        CHECK(fenced == kRounds, "ctrl, filler %d, split %d: fenced %u of %u", filler, split, fenced, kRounds);
        std::printf("RESULT compute writer, %scompute reader%s: fenced %u, unfenced %u\n",
                    filler ? "an empty compute encoder, " : "", split ? " in a command buffer of its own" : "", fenced,
                    unfenced);
      }
    for (int blit = 0; blit < 2; blit++) {
      std::string line;
      for (int v = 0; v < kVis; v++) {
        if (blit && (v == kFenceAtomicRead || v == kFenceAtomicWrite || v == kFenceAtomicBoth))
          continue;
        uint32_t seen = visCase(queue, seq, blit, Vis(v));
        CHECK(seen == kRounds, "%s writer and reader, %s: %u of %u", blit ? "blit" : "compute", kVisNames[v], seen,
              kRounds);
        line += std::string(line.empty() ? "" : ", ") + kVisNames[v] + " " + std::to_string(seen);
      }
      std::printf("RESULT %s writer then %s reader, rounds of %u whose reader saw the token: %s\n",
                  blit ? "blit" : "compute", blit ? "blit" : "compute", kRounds, line.c_str());
    }
    queue.waitIdle();
  }
  std::printf("%s\n", failures ? "FAILED" : "PASSED");
  return failures ? 1 : 0;
}
