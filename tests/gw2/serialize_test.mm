// gw2-test: metal
// gw2-build: U=($(sed -n "/^winemetal_unix_src = files(/,/^)/s/^ *'\([a-z0-9_]*\.c\)'.*/\1/p" src/winemetal/unix/meson.build))
// gw2-build: (( ${#U} >= 1 ))
// gw2-build: [[ " ${U[*]} " == *" winemetal_unix.c "* ]]
// gw2-build: for arch in x86_64 arm64; do
// gw2-build:   for f in $U; do [[ -s $T/u_${f:r}_$arch.o ]] || clang -c -x objective-c -std=gnu17 -fblocks -fno-objc-arc -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Wno-unused-function -Isrc/airconv -Isrc/nativemetal -Isrc/winemetal src/winemetal/unix/$f -o $T/u_${f:r}_$arch.o; done
// gw2-build:   [[ -s $T/thunks_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal src/winemetal/winemetal_thunks.c -o $T/thunks_$arch.o
// gw2-build:   [[ -s $T/airconv_absent_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -Wno-ignored-attributes -Isrc/airconv tests/gw2/shim/airconv_absent.c -o $T/airconv_absent_$arch.o
// gw2-build:   clang++ -std=c++20 -fobjc-arc -Wall -Wextra -arch $arch -mmacosx-version-min=26.0 -Itests/gw2/shim -Isrc/winemetal -Isrc/dxmt tests/gw2/serialize_test.mm src/dxmt/dxmt_gw2_mtl4_queue.cpp src/dxmt/dxmt_gw2_mtl4_encoding.cpp $T/thunks_$arch.o $T/u_*_$arch.o $T/airconv_absent_$arch.o -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation -framework CoreGraphics -framework ColorSync -framework Cocoa -lsqlite3 -o ${OUT}_$arch
// gw2-build: done
// gw2-run: ${OUT}_x86_64 && MTL_DEBUG_LAYER=1 ${OUT}_arm64
//
// gw2 (#382): DXMT_MTL4_SERIALIZE on a real Metal 4 queue: Mtl4Queue and Mtl4Encoding as DXMT runs
// them, the bridge's unix side through the real table. No Wine, no game. The shaders are MSL.
//
// A writer is one thread that spins for a few milliseconds and then writes a token; a reader copies
// that word in an encoder that starts right after it. What it checks, with the queue's
// enableSerialize():
// - in one command buffer (Mtl4Encoding): the writer (compute), then a reader of each encoder kind,
//   each in an encoder of its own: a compute dispatch, a render pass whose fragments copy it, and a
//   blit. Each reader's queue barrier holds it until the writer finished, so each copies the token,
//   every round; METAL4's serialize field counts one barrier per encoder;
// - across two command buffers of one chunk (Mtl4Queue only, so no encoder barrier orders them):
//   the second waits for the first, so the reader copies the token every round, and the second
//   starts on the GPU after the first ended (both with GPU times); METAL4 counts one wait per commit
//   but the queue's first.
// The same rounds without it run first and print how often each reader came too early: Metal 4
// runs such passes at once, which is what the switch takes away. They aren't checked.
// Then the cost, as a RESULT line: chunks of 46 independent compute encoders (each 4,096 threads of
// arithmetic into words of its own) in two command buffers, as GW2's aerodrome frame has,
// alternately with the switch and without; the GPU span of a chunk and its encoding time on the
// CPU, medians.

#import <Metal/Metal.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

// --- what DXMT's statistics and residency modules provide
static SectionFn g_metal4_section = nullptr;
namespace dxmt::gw2 {
void
registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "METAL4")
    g_metal4_section = fn;
}
bool
statsEnabled() {
  return true;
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
// data[0]: iterations, data[2]: seed, data[4]: token. Writes data[1] = the token after the spin.
kernel void writer(device uint *data [[buffer(0)]]) {
  uint x = data[2];
  for (uint i = 0; i < data[0]; i++)
    x = x * 1664525u + 1013904223u;
  data[3] = x;
  data[1] = data[4];
}
// a compute reader: the token into out[0]
kernel void reader(device const uint *data [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = data[1];
}
// a full-screen triangle whose fragments copy the token into out[0] (a render reader)
vertex float4 fullscreen(uint vid [[vertex_id]]) {
  float2 p = float2((vid << 1) & 2, vid & 2);
  return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
fragment float4 copy_token(device const uint *data [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = data[1];
  return float4(0.0);
}
// the cost's pass: every thread does n[0] steps and writes its word
kernel void work(device uint *out [[buffer(0)]], device const uint *n [[buffer(1)]],
                 uint tid [[thread_position_in_grid]]) {
  uint x = tid;
  for (uint i = 0; i < n[0]; i++)
    x = x * 1664525u + 1013904223u;
  out[tid] = x;
}
)";

constexpr uint32_t kRounds = 12;
constexpr uint32_t kSpin = 4'000'000; // the writer's steps: milliseconds on an M1

static id<MTLDevice> g_device;
static id<MTLComputePipelineState> g_writer, g_reader, g_work;
static id<MTLRenderPipelineState> g_copy_token;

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

// one dispatch of `pso` with `buffers` at 0.. (packets alive while the replay reads them); `offset`:
// the first buffer's
struct Dispatch {
  wmtcmd_compute_setpso pso{};
  wmtcmd_compute_setbuffer buffers[2]{};
  wmtcmd_compute_dispatch dispatch{};

  Dispatch(id<MTLComputePipelineState> pipeline, std::vector<id<MTLBuffer>> bound, WMTSize groups, WMTSize group,
           uint64_t offset = 0) {
    pso.type = WMTComputeCommandSetPSO;
    pso.pso = H(pipeline);
    pso.threadgroup_size = group;
    wmtcmd_base *last = (wmtcmd_base *)&pso;
    for (size_t i = 0; i < bound.size() && i < 2; i++) {
      buffers[i].type = WMTComputeCommandSetBuffer;
      buffers[i].buffer = H(bound[i]);
      buffers[i].index = uint8_t(i);
      buffers[i].offset = i ? 0 : offset;
      last->next.set(&buffers[i]);
      last = (wmtcmd_base *)&buffers[i];
    }
    dispatch.type = WMTComputeCommandDispatch;
    dispatch.size = groups;
    dispatch.next.set(nullptr);
    last->next.set(&dispatch);
  }
  const wmtcmd_compute_nop *
  head() const {
    return (const wmtcmd_compute_nop *)&pso;
  }
};

// the reader: the writer's token (data[1]) into out[slot]
static wmtcmd_blit_copy_from_buffer_to_buffer
copyToken(id<MTLBuffer> data, id<MTLBuffer> out, uint32_t slot) {
  wmtcmd_blit_copy_from_buffer_to_buffer copy{};
  copy.type = WMTBlitCommandCopyFromBufferToBuffer;
  copy.next.set(nullptr);
  copy.src = H(data);
  copy.src_offset = 4;
  copy.dst = H(out);
  copy.dst_offset = slot * 4;
  copy.copy_length = 4;
  return copy;
}

// the render reader's draw: its pipeline, data at fragment buffer 0 and out at 1, one triangle
struct Draw {
  wmtcmd_render_setpso pso{};
  wmtcmd_render_setbuffer buffers[2]{};
  wmtcmd_render_draw draw{};

  Draw(id<MTLBuffer> data, id<MTLBuffer> out, uint32_t slot) {
    pso.type = WMTRenderCommandSetPSO;
    pso.pso = H(g_copy_token);
    pso.next.set(&buffers[0]);
    for (unsigned i = 0; i < 2; i++) {
      buffers[i].type = WMTRenderCommandSetFragmentBuffer;
      buffers[i].buffer = H(i ? out : data);
      buffers[i].offset = i ? slot * 4 : 0;
      buffers[i].index = uint8_t(i);
      buffers[i].next.set(i ? (void *)&draw : (void *)&buffers[1]);
    }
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

static void
armWriter(id<MTLBuffer> data, uint32_t token) {
  uint32_t *d = (uint32_t *)data.contents;
  d[0] = kSpin;
  d[1] = 0;
  d[2] = token * 7919u;
  d[4] = token;
}

static bool
finish(Mtl4Queue &queue, uint64_t seq) {
  bool ok = true;
  for (auto *commit : queue.wait(seq))
    ok = ok && commit->done() && !commit->feedback.error;
  queue.retire(seq);
  return ok;
}

static std::string
metal4Section() {
  return g_metal4_section ? g_metal4_section(2000.0, 120) : std::string();
}

// B and W of the METAL4 section's serialize=barriers:B,waits:W; -1 if absent
static void
serialField(const std::string &section, long &barriers, long &waits) {
  barriers = waits = -1;
  size_t at = section.find(" serialize=barriers:");
  if (at == std::string::npos)
    return;
  const char *p = section.c_str() + at + std::strlen(" serialize=barriers:");
  char *end = nullptr;
  barriers = std::strtol(p, &end, 10);
  if (end && std::strncmp(end, ",waits:", 7) == 0)
    waits = std::strtol(end + 7, nullptr, 10);
}

// the writer, then a compute, a render and a blit reader, each in an encoder of its own, in one
// command buffer through Mtl4Encoding; how many rounds each reader copied the token
struct Readers {
  uint32_t compute = 0, render = 0, blit = 0;
};

static Readers
oneBuffer(Mtl4Queue &queue, uint64_t &seq, id<MTLTexture> target) {
  enum { kCompute, kRender, kBlit, kKinds };
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kKinds * kRounds);
  std::memset(out.contents, 0, 4 * kKinds * kRounds);
  const uint32_t *seen = (const uint32_t *)out.contents;
  Readers readers;
  for (uint32_t r = 0; r < kRounds; r++, seq++) {
    armWriter(data, r + 1);
    Dispatch writer(g_writer, {data}, {1, 1, 1}, {1, 1, 1});
    Dispatch compute_reader(g_reader, {data, out}, {1, 1, 1}, {1, 1, 1});
    compute_reader.buffers[1].offset = (kCompute * kRounds + r) * 4;
    Draw render_reader(data, out, kRender * kRounds + r);
    auto copy = copyToken(data, out, kBlit * kRounds + r);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      auto compute = encoding.computeCommandEncoder(false);
      compute.encodeCommands(writer.head());
      compute.endEncoding();
      auto compute2 = encoding.computeCommandEncoder(false);
      compute2.encodeCommands(compute_reader.head());
      compute2.endEncoding();
      WMTRenderPassInfo info{};
      info.colors[0].texture = H(target);
      info.colors[0].load_action = WMTLoadActionClear;
      info.colors[0].store_action = WMTStoreActionStore;
      info.default_raster_sample_count = 1;
      info.render_target_width = uint32_t(target.width);
      info.render_target_height = uint32_t(target.height);
      auto render = encoding.renderCommandEncoder(info);
      render.encodeCommands(render_reader.head());
      render.endEncoding();
      auto blit = encoding.blitCommandEncoder();
      blit.encodeBlitCommands((const wmtcmd_blit_nop *)&copy);
      blit.endEncoding();
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "one buffer, chunk %llu: a GPU error", (unsigned long long)seq);
    readers.compute += seen[kCompute * kRounds + r] == r + 1;
    readers.render += seen[kRender * kRounds + r] == r + 1;
    readers.blit += seen[kBlit * kRounds + r] == r + 1;
  }
  return readers;
}

// writer in a chunk's first command buffer, reader in its second, straight on Mtl4Queue (no
// Mtl4Encoding, so no encoder barrier); how many rounds the reader copied the token, and how many
// had the second start on the GPU before the first ended
static uint32_t
twoBuffers(Mtl4Queue &queue, uint64_t &seq, uint32_t &overlapped) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  uint32_t ordered = 0;
  overlapped = 0;
  for (uint32_t r = 0; r < kRounds; r++, seq++) {
    armWriter(data, r + 1);
    Dispatch writer(g_writer, {data}, {1, 1, 1}, {1, 1, 1});
    auto copy = copyToken(data, out, r);
    WMTMtl4BindingState state{};
    state.residency_set = queue.residency(seq).handle;
    state.tables[WMTMtl4TableCompute] = queue.tables().compute.handle;
    {
      auto &first = queue.begin(seq);
      auto encoder = WMT::MTL4CommandBuffer{first.cmdbuf.handle}.computeCommandEncoder(&state);
      encoder.encodeCommands(writer.head());
      encoder.endEncoding();
      queue.commit(seq);
    }
    {
      auto &second = queue.begin(seq);
      auto encoder = WMT::MTL4CommandBuffer{second.cmdbuf.handle}.computeCommandEncoder(&state);
      encoder.encodeBlitCommands((const wmtcmd_blit_nop *)&copy);
      encoder.endEncoding();
      queue.commit(seq);
    }
    auto &commits = queue.wait(seq);
    CHECK(commits.size() == 2, "two buffers, chunk %llu: %zu commits", (unsigned long long)seq, commits.size());
    CHECK(commits.size() == 2 && commits[0]->gpuStartNs() && commits[0]->gpuEndNs() && commits[1]->gpuStartNs(),
          "two buffers, chunk %llu: no GPU times", (unsigned long long)seq);
    if (commits.size() == 2 && commits[1]->gpuStartNs() < commits[0]->gpuEndNs())
      overlapped++;
    bool ok = true;
    for (auto *commit : commits)
      ok = ok && !commit->feedback.error;
    CHECK(ok, "two buffers, chunk %llu: a GPU error", (unsigned long long)seq);
    queue.retire(seq);
    if (((uint32_t *)out.contents)[r] == r + 1)
      ordered++;
  }
  return ordered;
}

struct Cost {
  std::vector<double> gpu_ms, encode_us;
};

// one aerodrome-sized chunk: 46 independent compute encoders, the last 3 in a second command buffer
static void
costChunk(Mtl4Queue &queue, uint64_t seq, id<MTLBuffer> out, id<MTLBuffer> steps, Cost &cost) {
  constexpr unsigned kEncoders = 46, kSplit = 43;
  std::vector<Dispatch> work;
  work.reserve(kEncoders);
  for (unsigned e = 0; e < kEncoders; e++) // each into 4,096 words of its own
    work.emplace_back(g_work, std::vector<id<MTLBuffer>>{out, steps}, WMTSize{64, 1, 1}, WMTSize{64, 1, 1},
                      uint64_t(e) * 4 * 4096);
  {
    Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
    encoding.open();
    auto start = std::chrono::steady_clock::now();
    for (unsigned e = 0; e < kEncoders; e++) {
      if (e == kSplit)
        encoding.commitOpen();
      auto encoder = encoding.computeCommandEncoder(false);
      encoder.encodeCommands(work[e].head());
      encoder.endEncoding();
    }
    encoding.commitOpen();
    cost.encode_us.push_back(
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count()
    );
  }
  auto &commits = queue.wait(seq);
  bool ok = commits.size() == 2;
  uint64_t first = ~0ull, last = 0;
  for (auto *commit : commits) {
    ok = ok && !commit->feedback.error && commit->gpuStartNs();
    first = std::min(first, commit->gpuStartNs());
    last = std::max(last, commit->gpuEndNs());
  }
  CHECK(ok, "cost chunk %llu: %zu commits, or a GPU error, or no GPU times", (unsigned long long)seq, commits.size());
  if (ok)
    cost.gpu_ms.push_back((last - first) / 1e6);
  queue.retire(seq);
}

static double
median(std::vector<double> v) {
  if (v.empty())
    return 0;
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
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
    g_work = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"work"] error:&err];
    MTLRenderPipelineDescriptor *rd = [[MTLRenderPipelineDescriptor alloc] init];
    rd.vertexFunction = [lib newFunctionWithName:@"fullscreen"];
    rd.fragmentFunction = [lib newFunctionWithName:@"copy_token"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    g_copy_token = [g_device newRenderPipelineStateWithDescriptor:rd error:&err];
    CHECK(g_writer && g_reader && g_work && g_copy_token, "pipelines: %s", err.description.UTF8String);
    if (!g_writer || !g_reader || !g_work || !g_copy_token)
      return 1;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:16
                                                                                 height:16
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [g_device newTextureWithDescriptor:td];

    // without the switch first: METAL4 has no serialize field until a queue enables it
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && !queue.serialize(), "the queue without the switch isn't valid, or serializes");
      uint64_t seq = 1;
      uint32_t overlapped = 0;
      Readers one = oneBuffer(queue, seq, target);
      uint32_t two = twoBuffers(queue, seq, overlapped);
      long barriers, waits;
      serialField(metal4Section(), barriers, waits);
      CHECK(barriers == -1, "METAL4 has a serialize field without the switch");
      std::printf("RESULT without DXMT_MTL4_SERIALIZE: the readers saw the token in %u (compute), %u (render) and "
                  "%u (blit) of %u rounds in one command buffer and %u of %u across two; the second started "
                  "before the first ended in %u of %u (not checked)\n",
                  one.compute, one.render, one.blit, kRounds, two, kRounds, overlapped, kRounds);
      queue.waitIdle();
    }

    // with it
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize() && queue.serialize(), "enableSerialize failed");
      metal4Section(); // the window so far
      uint64_t seq = 1;
      Readers one = oneBuffer(queue, seq, target);
      CHECK(one.compute == kRounds, "one buffer: the compute reader saw the token in %u of %u rounds", one.compute,
            kRounds);
      CHECK(one.render == kRounds, "one buffer: the render reader saw the token in %u of %u rounds", one.render,
            kRounds);
      CHECK(one.blit == kRounds, "one buffer: the blit reader saw the token in %u of %u rounds", one.blit, kRounds);
      long barriers, waits;
      serialField(metal4Section(), barriers, waits);
      CHECK(barriers == 4 * kRounds, "one buffer: %ld queue barriers, want %u (one per encoder)", barriers,
            4 * kRounds);
      // one command buffer a chunk, so each waits for the one before, but the queue's first
      CHECK(waits == kRounds - 1, "one buffer: %ld commit waits, want %u", waits, kRounds - 1);
      uint32_t overlapped = 0;
      uint32_t two = twoBuffers(queue, seq, overlapped);
      CHECK(two == kRounds, "two buffers: the reader saw the token in %u of %u rounds", two, kRounds);
      CHECK(overlapped == 0, "two buffers: the second started on the GPU before the first ended in %u of %u rounds",
            overlapped, kRounds);
      serialField(metal4Section(), barriers, waits);
      CHECK(barriers == 0, "two buffers: %ld queue barriers without Mtl4Encoding", barriers);
      CHECK(waits == 2 * kRounds, "two buffers: %ld commit waits, want %u", waits, 2 * kRounds);
      std::printf("with DXMT_MTL4_SERIALIZE: the token in %u, %u and %u of %u rounds in one command buffer (compute, "
                  "render, blit) and %u of %u across two, the second never before the first ended\n",
                  one.compute, one.render, one.blit, kRounds, two, kRounds);
      queue.waitIdle();
    }

    // the cost: two queues, chunks alternating between them
    {
      Mtl4Queue off(device, 4), on(device, 4);
      CHECK(off.valid() && on.valid() && on.enableSerialize(), "the cost's queues");
      id<MTLBuffer> out = newBuffer(46 * 4 * 4096), steps = newBuffer(4);
      *(uint32_t *)steps.contents = 2000;
      Cost cost_off, cost_on;
      for (uint64_t seq = 1; seq <= 40; seq++) {
        costChunk(off, seq, out, steps, cost_off);
        costChunk(on, seq, out, steps, cost_on);
      }
      std::printf("RESULT cost, 40 chunks each of 46 compute encoders in 2 command buffers: GPU span %.2f ms "
                  "without, %.2f ms with DXMT_MTL4_SERIALIZE; encoding %.0f us without, %.0f us with (medians)\n",
                  median(cost_off.gpu_ms), median(cost_on.gpu_ms), median(cost_off.encode_us),
                  median(cost_on.encode_us));
      off.waitIdle();
      on.waitIdle();
    }
  }
  std::printf("%s\n", failures ? "FAILED" : "PASSED");
  return failures ? 1 : 0;
}
