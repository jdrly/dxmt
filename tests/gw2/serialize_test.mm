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
// gw2 (#382, #384): DXMT_MTL4_SERIALIZE's parts on a real Metal 4 queue: Mtl4Queue and Mtl4Encoding as
// DXMT runs them, the bridge's unix side through the real table. No Wine, no game. The shaders are MSL.
//
// A writer is a slow pass that ends by writing a token: a compute dispatch's one thread that spins
// for milliseconds first, a render pass of a million fragments whose last one to finish writes it
// (one fragment can't spin that long without Metal calling it a hang), or a blit that fills 128 MB
// (the token is its last word). A reader is a pass right after it that copies the token's word: a
// compute dispatch, a render pass's one fragment, or a blit. Each part is on alone, on a queue of its
// own (Mtl4Queue::enableSerialize), and each check is one producer and one consumer per round:
// - barriers, exec: every writer kind before every reader kind, nine pairs, each pair alone in a
//   command buffer through Mtl4Encoding with no fence, so only the reader's own queue barrier can
//   hold it: the reader copies the token in every round; METAL4 counts one barrier per encoder under
//   the part's name;
// - split: a writer in a chunk's first command buffer and a reader in its second (Mtl4Queue only, so
//   no encoder barrier orders them): the second waits for the first, and starts on the GPU after the
//   first ended (both with GPU times); METAL4 waits counts every commit but the queue's first;
// - present: the writer is a Metal 3 present's command buffer (beginMetal3Present, then
//   commitMetal3Present with the wait the context passes, from the decision the pure suite checks),
//   the reader a Metal 4 blit after it; METAL4 present counts one per present;
// - stages: a render pass that reads the token in its vertex function and waits on the writer's
//   fence only before its fragment stage, and a slow render pass whose fragment function writes the
//   token and updates a fence only after its pre-raster stages before a compute reader: with the
//   part (and with DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1, tested before any serialize part so METAL4
//   keeps no serialize field) both waits and updates cover all render stages; METAL4 stages counts
//   only DXMT_MTL4_SERIALIZE's;
// - relays: the writer writes the token into a relay slot's first word (Mtl4Queue::relayWord), then an
//   encoder that only waits on the writer's fence and updates another, then a reader waiting on that
//   one reads the slot's second word: it holds the token only if the relay's copy ran after the
//   writer and before the reader. METAL4 relays counts one copy per relay and none for a blit encoder
//   with a copy of its own. The same relay without its wait runs as an unchecked control;
// - `1` (barriers,split,present): the nine pairs and the split case, as #382 checked them.
// The same rounds without any part run first and print how often each reader came too early. They
// aren't checked: they show what each part takes away.
// Then the cost, as RESULT lines: chunks of 46 independent compute encoders (each 4,096 threads of
// arithmetic into words of its own) in two command buffers, as GW2's aerodrome frame has,
// alternately with a part and without, for `1`, `barriers` and `exec`; and chunks of 37 fenced
// render passes in two command buffers alternately with DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1 and
// without; the GPU span of a chunk and its encoding time on the CPU, medians.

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
// data[0]: steps, data[2]: seed, data[4]: token. Writes data[1] = the token after the spin.
static void spin_write(device uint *data) {
  uint x = data[2];
  for (uint i = 0; i < data[0]; i++)
    x = x * 1664525u + 1013904223u;
  data[3] = x;
  data[1] = data[4];
}
kernel void writer(device uint *data [[buffer(0)]]) {
  spin_write(data);
}
// gw2 (#384): the same spin, the token into dst[0]
kernel void writer_to(device uint *data [[buffer(0)]], device uint *dst [[buffer(1)]]) {
  spin_write(data);
  dst[0] = data[4];
}
// a full-screen triangle
vertex float4 fullscreen(uint vid [[vertex_id]]) {
  float2 p = float2((vid << 1) & 2, vid & 2);
  return float4(p * 2.0 - 1.0, 0.0, 1.0);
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
// the stages reader: its vertex function copies the token, its fragment function writes nothing
vertex float4 reader_vs(uint vid [[vertex_id]], device const uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  if (vid == 0)
    out[0] = src[0];
  float2 p = float2((vid << 1) & 2, vid & 2);
  return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
fragment float4 quiet_fs() {
  return float4(0.0);
}
// the readers: src[0] into out[0]
kernel void reader(device const uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = src[0];
}
fragment float4 reader_fs(device const uint *src [[buffer(0)]], device uint *out [[buffer(1)]]) {
  out[0] = src[0];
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

constexpr uint32_t kRounds = 8;
constexpr uint32_t kSpin = 4'000'000;       // the spinning writers' steps: milliseconds on an M1
constexpr uint64_t kFill = 128ull << 20;    // the blit writer's fill
constexpr uint32_t kWriterSize = 1024;      // the render writer's target, a fragment per pixel
constexpr uint32_t kFragmentSteps = 2048;   // each of its fragments' steps

static id<MTLDevice> g_device;
static id<MTLComputePipelineState> g_writer, g_writer_to, g_reader, g_work;
static id<MTLRenderPipelineState> g_writer_fs, g_reader_fs, g_reader_vs;
static id<MTLTexture> g_writer_target; // kWriterSize square
static id<MTLBuffer> g_scratch;        // a word per render-writer fragment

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

// one full-screen draw of `pipeline` with fragment buffers 0 (and 1, if `b1`)
struct Draw {
  wmtcmd_render_setpso pso{};
  wmtcmd_render_setbuffer buffers[2]{};
  wmtcmd_render_draw draw{};

  Draw(id<MTLRenderPipelineState> pipeline, id<MTLBuffer> b0, uint64_t o0, id<MTLBuffer> b1 = nil, uint64_t o1 = 0,
       bool vertex = false) {
    pso.type = WMTRenderCommandSetPSO;
    pso.pso = H(pipeline);
    pso.next.set(&buffers[0]);
    buffers[0].type = buffers[1].type = vertex ? WMTRenderCommandSetVertexBuffer : WMTRenderCommandSetFragmentBuffer;
    buffers[0].buffer = H(b0);
    buffers[0].offset = o0;
    buffers[0].index = 0;
    buffers[1].buffer = H(b1);
    buffers[1].offset = o1;
    buffers[1].index = 1;
    buffers[0].next.set(b1 ? (void *)&buffers[1] : (void *)&draw);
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

// the blit reader, or the split case's: 4 bytes of `src` at `offset` into out[slot]
static wmtcmd_blit_copy_from_buffer_to_buffer
copyWord(id<MTLBuffer> src, uint64_t offset, id<MTLBuffer> out, uint32_t slot) {
  wmtcmd_blit_copy_from_buffer_to_buffer copy{};
  copy.type = WMTBlitCommandCopyFromBufferToBuffer;
  copy.next.set(nullptr);
  copy.src = H(src);
  copy.src_offset = offset;
  copy.dst = H(out);
  copy.dst_offset = slot * 4;
  copy.copy_length = 4;
  return copy;
}

static void
armWriter(id<MTLBuffer> data, uint32_t token) {
  uint32_t *d = (uint32_t *)data.contents;
  d[0] = kSpin;
  d[1] = 0;
  d[2] = token * 7919u;
  d[4] = token;
  d[5] = 0;
  d[6] = kWriterSize * kWriterSize;
  d[7] = kFragmentSteps;
  d[8] = kWriterSize;
}

// waits for chunk `seq` and retires it; false if a commit failed (the first failure says why)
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

static std::string
metal4Section() {
  return g_metal4_section ? g_metal4_section(2000.0, 120) : std::string();
}

// METAL4's serialize=<name>:<n>,... count for `name`; -1 if the field or the name is absent
static long
serialCount(const std::string &section, const char *name) {
  size_t at = section.find(" serialize=");
  if (at == std::string::npos)
    return -1;
  size_t end = section.find(' ', at + 1);
  std::string field = "," + section.substr(at + std::strlen(" serialize="), end == std::string::npos ? end : end - at - 11);
  size_t hit = field.find("," + std::string(name) + ":");
  if (hit == std::string::npos)
    return -1;
  return std::strtol(field.c_str() + hit + std::strlen(name) + 2, nullptr, 10);
}

enum Kind { kCompute, kRender, kBlit, kKinds };
static const char *const kKindNames[kKinds] = {"compute", "render", "blit"};

// the encoders a pass of `kind` takes, its packets already built
struct Pass {
  Kind kind;
  const void *head;
};

static void
encodePass(Mtl4Encoding &encoding, const Pass &pass, id<MTLTexture> target) {
  switch (pass.kind) {
  case kCompute: {
    auto encoder = encoding.computeCommandEncoder(false);
    encoder.encodeCommands((const wmtcmd_compute_nop *)pass.head);
    encoder.endEncoding();
    break;
  }
  case kRender: {
    WMTRenderPassInfo info{};
    info.colors[0].texture = H(target);
    info.colors[0].load_action = WMTLoadActionDontCare;
    info.colors[0].store_action = WMTStoreActionDontCare;
    info.default_raster_sample_count = 1;
    info.render_target_width = uint32_t(target.width);
    info.render_target_height = uint32_t(target.height);
    auto encoder = encoding.renderCommandEncoder(info);
    encoder.encodeCommands((const wmtcmd_render_nop *)pass.head);
    encoder.endEncoding();
    break;
  }
  default: {
    auto encoder = encoding.blitCommandEncoder();
    encoder.encodeBlitCommands((const wmtcmd_blit_nop *)pass.head);
    encoder.endEncoding();
    break;
  }
  }
}

// a writer of kind `w` and a reader of kind `r`, alone in one command buffer each round; how many
// rounds the reader copied the token
static uint32_t
pairCase(Mtl4Queue &queue, uint64_t &seq, Kind w, Kind r, id<MTLTexture> target, id<MTLBuffer> big) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  const uint32_t *seen = (const uint32_t *)out.contents;
  // where the writer's token lands
  id<MTLBuffer> src = w == kBlit ? big : data;
  const uint64_t offset = w == kBlit ? kFill - 4 : 4;
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    const uint32_t token = round + 1;
    armWriter(data, token);
    Dispatch compute_writer(g_writer, {data}, {1, 1, 1}, {1, 1, 1});
    Draw render_writer(g_writer_fs, data, 0, g_scratch, 0);
    wmtcmd_blit_fillbuffer fill{};
    fill.type = WMTBlitCommandFillBuffer;
    fill.next.set(nullptr);
    fill.buffer = H(big);
    fill.offset = 0;
    fill.length = kFill;
    fill.value = uint8_t(token);
    Dispatch compute_reader(g_reader, {src, out}, {1, 1, 1}, {1, 1, 1}, offset);
    compute_reader.buffers[1].offset = round * 4;
    Draw render_reader(g_reader_fs, src, offset, out, round * 4);
    auto blit_reader = copyWord(src, offset, out, round);
    const void *writers[kKinds] = {compute_writer.head(), render_writer.head(), &fill};
    const void *readers[kKinds] = {compute_reader.head(), render_reader.head(), &blit_reader};
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      encodePass(encoding, {w, writers[w]}, g_writer_target);
      encodePass(encoding, {r, readers[r]}, target);
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "%s then %s, chunk %llu: a GPU error", kKindNames[w], kKindNames[r],
          (unsigned long long)seq);
    const uint32_t want = w == kBlit ? token * 0x01010101u : token;
    ordered += seen[round] == want;
  }
  return ordered;
}

// every pair; seen[w][r]: rounds whose reader copied the token
static void
allPairs(Mtl4Queue &queue, uint64_t &seq, id<MTLTexture> target, id<MTLBuffer> big, uint32_t seen[kKinds][kKinds]) {
  for (int w = 0; w < kKinds; w++)
    for (int r = 0; r < kKinds; r++)
      seen[w][r] = pairCase(queue, seq, Kind(w), Kind(r), target, big);
}

static std::string
pairsText(const uint32_t seen[kKinds][kKinds]) {
  std::string text;
  for (int w = 0; w < kKinds; w++)
    for (int r = 0; r < kKinds; r++)
      text += std::string(text.empty() ? "" : ", ") + kKindNames[w] + ">" + kKindNames[r] + " " +
              std::to_string(seen[w][r]);
  return text;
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
    auto copy = copyWord(data, 4, out, r);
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

// gw2 (#384), `present`: the writer in a Metal 3 present's command buffer (DXMT_MTL4_PRESENT=mtl3's
// path: beginMetal3Present, the present's work, commitMetal3Present), the reader a Metal 4 blit after
// it. `wait`: commitMetal3Present's, as the context passes it (the part makes it true). How many
// rounds the reader copied the token.
static uint32_t
presentCase(Mtl4Queue &queue, id<MTLCommandQueue> mtl3, uint64_t &seq, bool wait) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    armWriter(data, round + 1);
    auto copy = copyWord(data, 4, out, round);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      id<MTLCommandBuffer> present = [mtl3 commandBufferWithUnretainedReferences];
      WMT::CommandBuffer cmdbuf{H(present)};
      uint64_t value = encoding.beginMetal3Present(cmdbuf);
      id<MTLComputeCommandEncoder> compute = [present computeCommandEncoder];
      [compute setComputePipelineState:g_writer];
      [compute setBuffer:data offset:0 atIndex:0];
      [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      [compute endEncoding];
      encoding.commitMetal3Present(cmdbuf, value, wait);
      auto reader = encoding.blitCommandEncoder();
      reader.encodeCommands((const wmtcmd_blit_nop *)&copy);
      reader.endEncoding();
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "present, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == round + 1;
  }
  return ordered;
}

// gw2 (#384), `stages`: a compute writer that updates a fence, then a render pass whose vertex
// function copies the token and that waits on the fence only before its fragment stage
static uint32_t
stagesCase(Mtl4Queue &queue, uint64_t &seq, id<MTLTexture> target) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence = [g_device newFence]; // alive for the case
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    armWriter(data, round + 1);
    Dispatch writer(g_writer, {data}, {1, 1, 1}, {1, 1, 1});
    Draw reader(g_reader_vs, data, 4, out, round * 4, true);
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(writer.head());
        encoder.updateFence(WMT::Fence{H(fence)});
        encoder.endEncoding();
      }
      WMTRenderPassInfo info{};
      info.colors[0].texture = H(target);
      info.colors[0].load_action = WMTLoadActionDontCare;
      info.colors[0].store_action = WMTStoreActionDontCare;
      info.default_raster_sample_count = 1;
      info.render_target_width = uint32_t(target.width);
      info.render_target_height = uint32_t(target.height);
      auto encoder = encoding.renderCommandEncoder(info);
      encoder.waitForFence(WMT::Fence{H(fence)}, WMTRenderStageFragment);
      encoder.encodeCommands(reader.head());
      encoder.endEncoding();
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "stages, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == round + 1;
  }
  return ordered;
}

// gw2 (#384), `stages` and DXMT_MTL4_RENDER_FENCE_ALL_STAGES: a slow render pass whose fragment
// function writes the token and updates a fence only after its pre-raster stages, then a compute
// reader waiting on that fence
static uint32_t
stagesUpdateCase(Mtl4Queue &queue, uint64_t &seq) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence = [g_device newFence]; // alive for the case
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    armWriter(data, round + 1);
    Draw writer(g_writer_fs, data, 0, g_scratch, 0);
    Dispatch reader(g_reader, {data, out}, {1, 1, 1}, {1, 1, 1}, 4);
    reader.buffers[1].offset = round * 4;
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      {
        WMTRenderPassInfo info{};
        info.colors[0].texture = H(g_writer_target);
        info.colors[0].load_action = WMTLoadActionDontCare;
        info.colors[0].store_action = WMTStoreActionDontCare;
        info.default_raster_sample_count = 1;
        info.render_target_width = kWriterSize;
        info.render_target_height = kWriterSize;
        auto encoder = encoding.renderCommandEncoder(info);
        encoder.encodeCommands(writer.head());
        encoder.updateFence(WMT::Fence{H(fence)}, WMTRenderStagePreRaster);
        encoder.endEncoding();
      }
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.waitForFence(WMT::Fence{H(fence)});
        encoder.encodeCommands(reader.head());
        encoder.endEncoding();
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "stages update, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == round + 1;
  }
  return ordered;
}

// gw2 (#384), `relays`, on a queue with the part: a compute writer spins and writes the token into
// the first of the two words the chunk's relay will copy between (Mtl4Queue::relayWord, asked before
// the chunk is encoded) and updates fence A; then an encoder that only waits on A and updates B, whose
// relay copy moves the first word into the second; then a compute reader that waits on B and copies
// the second word. The reader sees the token only if the wait held the copy and the update followed
// it. `wait` false: the relay doesn't wait on A (the control: the copy may run before the writer).
// How many rounds the reader saw the token.
static uint32_t
relaysCase(Mtl4Queue &queue, uint64_t &seq, bool wait) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence_a = [g_device newFence], fence_b = [g_device newFence]; // alive for the case
  WMT::Fence a{H(fence_a)}, b{H(fence_b)};
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    armWriter(data, round + 1);
    auto where = queue.relayWord(seq, false);
    CHECK(where.buffer.handle, "relays, chunk %llu: no relay buffer", (unsigned long long)seq);
    if (!where.buffer.handle)
      return ordered;
    id<MTLBuffer> words = (__bridge id<MTLBuffer>)(void *)where.buffer.handle;
    uint32_t *word = (uint32_t *)((char *)words.contents + where.offset);
    word[0] = word[1] = 0;
    Dispatch writer(g_writer_to, {data, words}, {1, 1, 1}, {1, 1, 1});
    writer.buffers[1].offset = where.offset;
    Dispatch reader(g_reader, {words, out}, {1, 1, 1}, {1, 1, 1}, where.offset + 4);
    reader.buffers[1].offset = round * 4;
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(writer.head());
        encoder.updateFence(a);
        encoder.endEncoding();
      }
      {
        auto relay = encoding.blitCommandEncoder();
        if (wait)
          relay.waitForFence(a);
        relay.updateFence(b);
        relay.endEncoding();
      }
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.waitForFence(b);
        encoder.encodeCommands(reader.head());
        encoder.endEncoding();
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "relays, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == round + 1;
  }
  return ordered;
}

// gw2 (#384), `relays`: a chunk with more relays than its slot's first buffer has words gets a larger
// buffer; no two of them copy between the same words, and retire() hands the words back
static void
relayWords(Mtl4Queue &queue, uint64_t seq) {
  const uint32_t n = 3 * Mtl4Queue::kRelayWords;
  std::vector<std::pair<obj_handle_t, uint64_t>> seen;
  for (uint32_t i = 0; i < n; i++) {
    auto word = queue.relayWord(seq);
    CHECK(word.buffer.handle, "relay words: no buffer for relay %u", i);
    seen.emplace_back(word.buffer.handle, word.offset);
  }
  std::sort(seen.begin(), seen.end());
  CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end(), "relay words: two of %u relays of one chunk share "
        "their words", n);
  queue.retire(seq);
  auto first = queue.relayWord(seq + 4 * 4, false); // the same ring slot (4 slots), after the retire
  CHECK(first.offset == 0, "relay words: after retire() the slot's next relay copies at offset %llu, want 0",
        (unsigned long long)first.offset);
}

// gw2 (#384), `relays`: a blit encoder with a copy of its own (the writer's token into a word of the
// test's) gets no relay copy; the reader after it, waiting on its fence, copies that word
static uint32_t
ownCopyCase(Mtl4Queue &queue, uint64_t &seq) {
  id<MTLBuffer> data = newBuffer(64), out = newBuffer(4 * kRounds), word = newBuffer(4);
  std::memset(out.contents, 0, 4 * kRounds);
  id<MTLFence> fence_a = [g_device newFence], fence_b = [g_device newFence]; // alive for the case
  WMT::Fence a{H(fence_a)}, b{H(fence_b)};
  uint32_t ordered = 0;
  for (uint32_t round = 0; round < kRounds; round++, seq++) {
    armWriter(data, round + 1);
    *(uint32_t *)word.contents = 0;
    Dispatch writer(g_writer, {data}, {1, 1, 1}, {1, 1, 1});
    auto copy = copyWord(data, 4, word, 0);
    Dispatch reader(g_reader, {word, out}, {1, 1, 1}, {1, 1, 1});
    reader.buffers[1].offset = round * 4;
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.encodeCommands(writer.head());
        encoder.updateFence(a);
        encoder.endEncoding();
      }
      {
        auto blit = encoding.blitCommandEncoder();
        blit.waitForFence(a);
        blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
        blit.updateFence(b);
        blit.endEncoding();
      }
      {
        auto encoder = encoding.computeCommandEncoder(false);
        encoder.waitForFence(b);
        encoder.encodeCommands(reader.head());
        encoder.endEncoding();
      }
      encoding.commitOpen();
    }
    CHECK(finish(queue, seq), "relays, own copy, chunk %llu: a GPU error", (unsigned long long)seq);
    ordered += ((const uint32_t *)out.contents)[round] == round + 1;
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

// gw2 (#384): one aerodrome-sized chunk of 37 fenced render passes in two command buffers, for the
// cost of DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1 against narrow stage masks
static void
renderCostChunk(Mtl4Queue &queue, uint64_t seq, id<MTLTexture> target, id<MTLBuffer> data, id<MTLBuffer> out,
                const std::vector<id<MTLFence>> &fences, Cost &cost) {
  constexpr unsigned kPasses = 37, kSplit = 35;
  std::vector<Draw> draws;
  draws.reserve(kPasses);
  for (unsigned e = 0; e < kPasses; e++)
    draws.emplace_back(g_reader_vs, data, 0, out, uint64_t(e) * 4, true);
  WMTRenderPassInfo info{};
  info.colors[0].texture = H(target);
  info.colors[0].load_action = WMTLoadActionDontCare;
  info.colors[0].store_action = WMTStoreActionStore;
  info.default_raster_sample_count = 1;
  info.render_target_width = uint32_t(target.width);
  info.render_target_height = uint32_t(target.height);
  {
    Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
    encoding.open();
    auto start = std::chrono::steady_clock::now();
    for (unsigned e = 0; e < kPasses; e++) {
      if (e == kSplit)
        encoding.commitOpen();
      auto encoder = encoding.renderCommandEncoder(info);
      if (e > 0)
        encoder.waitForFence(WMT::Fence{H(fences[e - 1])}, WMTRenderStageFragment);
      encoder.encodeCommands(draws[e].head());
      if (e + 1 < kPasses)
        encoder.updateFence(WMT::Fence{H(fences[e])}, WMTRenderStageFragment);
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
  CHECK(ok, "render cost chunk %llu: %zu commits, or a GPU error, or no GPU times", (unsigned long long)seq,
        commits.size());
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
    g_writer_to = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"writer_to"] error:&err];
    g_work = [g_device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"work"] error:&err];
    auto renderPipeline = [&](NSString *fragment) {
      MTLRenderPipelineDescriptor *rd = [[MTLRenderPipelineDescriptor alloc] init];
      rd.vertexFunction = [lib newFunctionWithName:@"fullscreen"];
      rd.fragmentFunction = [lib newFunctionWithName:fragment];
      rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
      return [g_device newRenderPipelineStateWithDescriptor:rd error:&err];
    };
    g_writer_fs = renderPipeline(@"writer_fs");
    g_reader_fs = renderPipeline(@"reader_fs");
    {
      MTLRenderPipelineDescriptor *rd = [[MTLRenderPipelineDescriptor alloc] init];
      rd.vertexFunction = [lib newFunctionWithName:@"reader_vs"];
      rd.fragmentFunction = [lib newFunctionWithName:@"quiet_fs"];
      rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
      g_reader_vs = [g_device newRenderPipelineStateWithDescriptor:rd error:&err];
    }
    CHECK(g_writer && g_writer_to && g_reader && g_work && g_writer_fs && g_reader_fs && g_reader_vs, "pipelines: %s",
          err.description.UTF8String);
    if (!g_writer || !g_writer_to || !g_reader || !g_work || !g_writer_fs || !g_reader_fs || !g_reader_vs)
      return 1;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:1
                                                                                 height:1
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [g_device newTextureWithDescriptor:td]; // 1x1: the render reader's one fragment
    td.width = td.height = kWriterSize;
    g_writer_target = [g_device newTextureWithDescriptor:td];
    g_scratch = [g_device newBufferWithLength:4 * kWriterSize * kWriterSize
                                      options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
    id<MTLBuffer> big = [g_device newBufferWithLength:kFill
                                              options:MTLResourceStorageModePrivate |
                                                      MTLResourceHazardTrackingModeUntracked];

    constexpr uint32_t kPairChunks = kKinds * kKinds * kRounds;
    id<MTLCommandQueue> mtl3 = [g_device newCommandQueue];

    // without any part first: METAL4 has no serialize field until a queue enables one
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && !queue.serialParts(), "the queue without the switch isn't valid, or serializes");
      CHECK(queue.enableMetal3Present(), "the Metal 3 present's events");
      uint64_t seq = 1;
      uint32_t overlapped = 0;
      uint32_t pairs[kKinds][kKinds];
      allPairs(queue, seq, target, big, pairs);
      uint32_t two = twoBuffers(queue, seq, overlapped);
      // as the context: DXMT_MTL4_SHOWN_WAIT=write (the default) with mtl3, no part
      uint32_t present = presentCase(queue, mtl3, seq, !shownWaitWriteInEffect(true, true, queue.serialParts()));
      uint32_t stages = stagesCase(queue, seq, target);
      uint32_t stages_update = stagesUpdateCase(queue, seq);
      CHECK(serialCount(metal4Section(), "barriers") == -1, "METAL4 has a serialize field without the switch");
      std::printf("RESULT without DXMT_MTL4_SERIALIZE (not checked), rounds of %u whose reader saw the token: %s; "
                  "across two command buffers %u, the second started before the first ended in %u; after a "
                  "Metal 3 present without its wait %u; a vertex read behind a fragment-only fence wait %u; a "
                  "compute read behind a pre-raster-only fence update %u\n",
                  kRounds, pairsText(pairs).c_str(), two, overlapped, present, stages, stages_update);
      queue.waitIdle();
    }

    // DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1 (before any enableSerialize sets METAL4's serialize field)
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && !queue.renderFenceAllStages() && !queue.serialParts(),
            "all-stages: initial queue state");
      queue.enableRenderFenceAllStages();
      CHECK(queue.renderFenceAllStages() && !queue.serialParts(), "all-stages: enableRenderFenceAllStages");
      metal4Section();
      uint64_t seq = 1;
      uint32_t wait_seen = stagesCase(queue, seq, target);
      uint32_t update_seen = stagesUpdateCase(queue, seq);
      CHECK(wait_seen == kRounds, "all-stages: the vertex read saw the token in %u of %u rounds", wait_seen, kRounds);
      CHECK(update_seen == kRounds, "all-stages: the compute read saw the fragment token in %u of %u rounds",
            update_seen, kRounds);
      std::string section = metal4Section();
      CHECK(section.find(" serialize=") == std::string::npos,
            "all-stages: METAL4 has a serialize field without DXMT_MTL4_SERIALIZE: %s", section.c_str());
      std::printf("with DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1, vertex read behind fragment-only wait %u of %u, "
                  "compute read behind pre-raster-only update %u of %u, no serialize field\n",
                  wait_seen, kRounds, update_seen, kRounds);
      queue.waitIdle();
    }

    // barriers, then exec: the nine pairs, nothing else
    for (uint32_t part : {uint32_t(kSerializeBarriers), uint32_t(kSerializeExec)}) {
      const char *name = part == kSerializeBarriers ? "barriers" : "exec";
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize(part) == part && queue.serialParts() == part, "%s: enableSerialize", name);
      metal4Section(); // the window so far
      uint64_t seq = 1;
      uint32_t pairs[kKinds][kKinds];
      allPairs(queue, seq, target, big, pairs);
      for (int w = 0; w < kKinds; w++)
        for (int r = 0; r < kKinds; r++)
          CHECK(pairs[w][r] == kRounds, "%s: %s then %s: the reader saw the token in %u of %u rounds", name,
                kKindNames[w], kKindNames[r], pairs[w][r], kRounds);
      std::string section = metal4Section();
      CHECK(serialCount(section, name) == 2 * kPairChunks, "%s: %ld queue barriers, want %u (one per encoder)", name,
            serialCount(section, name), 2 * kPairChunks);
      CHECK(serialCount(section, part == kSerializeBarriers ? "exec" : "barriers") == -1 &&
                serialCount(section, "waits") == -1,
            "%s: METAL4 counts another part: %s", name, section.c_str());
      std::printf("with DXMT_MTL4_SERIALIZE=%s, rounds of %u whose reader saw the token: %s\n", name, kRounds,
                  pairsText(pairs).c_str());
      queue.waitIdle();
    }

    // split
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize(kSerializeSplit) == kSerializeSplit, "split: enableSerialize");
      metal4Section();
      uint64_t seq = 1;
      uint32_t overlapped = 0;
      uint32_t two = twoBuffers(queue, seq, overlapped);
      CHECK(two == kRounds, "split: the reader saw the token in %u of %u rounds", two, kRounds);
      CHECK(overlapped == 0, "split: the second started on the GPU before the first ended in %u of %u rounds",
            overlapped, kRounds);
      std::string section = metal4Section();
      CHECK(serialCount(section, "waits") == 2 * kRounds - 1, "split: %ld commit waits, want %u",
            serialCount(section, "waits"), 2 * kRounds - 1);
      CHECK(serialCount(section, "barriers") == -1, "split: METAL4 counts barriers: %s", section.c_str());
      std::printf("with DXMT_MTL4_SERIALIZE=split, across two command buffers %u of %u, the second never before "
                  "the first ended\n",
                  two, kRounds);
      queue.waitIdle();
    }

    // present: the context passes commitMetal3Present's wait as true with the part (mtl4ShownWaitWrite)
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableMetal3Present() && queue.enableSerialize(kSerializePresent) == kSerializePresent,
            "present: the events, or enableSerialize");
      metal4Section();
      uint64_t seq = 1;
      // as the context passes commitMetal3Present's wait: DXMT_MTL4_SHOWN_WAIT=write (the default) with
      // mtl3, through the decision the pure suite checks (dxmt_gw2_serialize.hpp)
      const bool wait = !shownWaitWriteInEffect(true, true, queue.serialParts());
      CHECK(wait, "present: the part doesn't turn `write` into the wait right after the present");
      uint32_t seen = presentCase(queue, mtl3, seq, wait);
      CHECK(seen == kRounds, "present: the reader saw the token in %u of %u rounds", seen, kRounds);
      std::string section = metal4Section();
      CHECK(serialCount(section, "present") == kRounds, "present: %ld counted, want %u",
            serialCount(section, "present"), kRounds);
      std::printf("with DXMT_MTL4_SERIALIZE=present, after a Metal 3 present %u of %u\n", seen, kRounds);
      queue.waitIdle();
    }

    // stages
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize(kSerializeStages) == kSerializeStages, "stages: enableSerialize");
      metal4Section();
      uint64_t seq = 1;
      uint32_t seen = stagesCase(queue, seq, target);
      uint32_t update_seen = stagesUpdateCase(queue, seq);
      CHECK(seen == kRounds, "stages: the vertex read saw the token in %u of %u rounds", seen, kRounds);
      CHECK(update_seen == kRounds, "stages: the compute read saw the fragment token in %u of %u rounds", update_seen,
            kRounds);
      std::string section = metal4Section();
      CHECK(serialCount(section, "stages") == 2 * kRounds,
            "stages: %ld widened, want %u (one wait and one update a round)", serialCount(section, "stages"),
            2 * kRounds);
      std::printf("with DXMT_MTL4_SERIALIZE=stages, a vertex read behind a fragment-only fence wait %u of %u, a "
                  "compute read behind a pre-raster-only fence update %u of %u\n",
                  seen, kRounds, update_seen, kRounds);
      queue.waitIdle();
    }

    // relays
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize(kSerializeRelays) == kSerializeRelays, "relays: enableSerialize");
      metal4Section();
      uint64_t seq = 1;
      uint32_t seen = relaysCase(queue, seq, true);
      std::string section = metal4Section();
      CHECK(seen == kRounds, "relays: the reader saw the relay's copy of the token in %u of %u rounds", seen, kRounds);
      CHECK(serialCount(section, "relays") == kRounds, "relays: %ld copies, want %u (one a relay)",
            serialCount(section, "relays"), kRounds);
      uint32_t unwaited = relaysCase(queue, seq, false);
      uint32_t own = ownCopyCase(queue, seq);
      section = metal4Section();
      CHECK(own == kRounds, "relays, a blit encoder with a copy of its own: the reader saw the token in %u of %u",
            own, kRounds);
      CHECK(serialCount(section, "relays") == kRounds, "relays: %ld copies for the unwaited relays and the encoders "
            "with blit work of their own, want %u (the relays only)", serialCount(section, "relays"), kRounds);
      relayWords(queue, seq);
      std::printf("with DXMT_MTL4_SERIALIZE=relays, the relay's copy of the token %u of %u; with the relay not "
                  "waiting on the writer (not checked) %u\n",
                  seen, kRounds, unwaited);
      queue.waitIdle();
    }

    // `1`: #382's checks
    {
      Mtl4Queue queue(device, 4);
      CHECK(queue.valid() && queue.enableSerialize(kSerializeOne) == kSerializeOne, "1: enableSerialize");
      metal4Section();
      uint64_t seq = 1;
      uint32_t pairs[kKinds][kKinds];
      allPairs(queue, seq, target, big, pairs);
      for (int w = 0; w < kKinds; w++)
        for (int r = 0; r < kKinds; r++)
          CHECK(pairs[w][r] == kRounds, "1: %s then %s: the reader saw the token in %u of %u rounds", kKindNames[w],
                kKindNames[r], pairs[w][r], kRounds);
      std::string section = metal4Section();
      CHECK(serialCount(section, "barriers") == 2 * kPairChunks, "1, pairs: %ld queue barriers, want %u",
            serialCount(section, "barriers"), 2 * kPairChunks);
      // one command buffer a chunk, so each waits for the one before, but the queue's first
      CHECK(serialCount(section, "waits") == kPairChunks - 1, "1, pairs: %ld commit waits, want %u",
            serialCount(section, "waits"), kPairChunks - 1);
      CHECK(serialCount(section, "present") == 0, "1, pairs: %ld presents", serialCount(section, "present"));
      uint32_t overlapped = 0;
      uint32_t two = twoBuffers(queue, seq, overlapped);
      CHECK(two == kRounds && overlapped == 0, "1, two buffers: %u of %u, overlapped in %u", two, kRounds, overlapped);
      section = metal4Section();
      CHECK(serialCount(section, "barriers") == 0, "1, two buffers: %ld queue barriers without Mtl4Encoding",
            serialCount(section, "barriers"));
      CHECK(serialCount(section, "waits") == 2 * kRounds, "1, two buffers: %ld commit waits, want %u",
            serialCount(section, "waits"), 2 * kRounds);
      std::printf("with DXMT_MTL4_SERIALIZE=1, rounds of %u whose reader saw the token: %s; across two command "
                  "buffers %u, the second never before the first ended\n",
                  kRounds, pairsText(pairs).c_str(), two);
      queue.waitIdle();
    }

    // the cost: two queues, chunks alternating between them
    for (uint32_t parts : {uint32_t(kSerializeOne), uint32_t(kSerializeBarriers), uint32_t(kSerializeExec)}) {
      Mtl4Queue off(device, 4), on(device, 4);
      CHECK(off.valid() && on.valid() && on.enableSerialize(parts) == parts, "the cost's queues");
      id<MTLBuffer> out = newBuffer(46 * 4 * 4096), steps = newBuffer(4);
      *(uint32_t *)steps.contents = 2000;
      Cost cost_off, cost_on;
      for (uint64_t seq = 1; seq <= 40; seq++) {
        costChunk(off, seq, out, steps, cost_off);
        costChunk(on, seq, out, steps, cost_on);
      }
      std::printf("RESULT cost, 40 chunks each of 46 compute encoders in 2 command buffers: GPU span %.2f ms "
                  "without, %.2f ms with DXMT_MTL4_SERIALIZE=%s; encoding %.0f us without, %.0f us with (medians)\n",
                  median(cost_off.gpu_ms), median(cost_on.gpu_ms), parts == kSerializeOne ? "1" : serializePartNames(parts).c_str(),
                  median(cost_off.encode_us), median(cost_on.encode_us));
      off.waitIdle();
      on.waitIdle();
    }
    // gw2 (#384): render-pass fence widening cost (DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1)
    {
      Mtl4Queue off(device, 4), on(device, 4);
      CHECK(off.valid() && on.valid(), "render cost queues");
      on.enableRenderFenceAllStages();
      td.width = td.height = 128;
      id<MTLTexture> render_target = [g_device newTextureWithDescriptor:td];
      id<MTLBuffer> data = newBuffer(16), out = newBuffer(37 * 4);
      *(uint32_t *)data.contents = 1;
      std::vector<id<MTLFence>> fences;
      fences.reserve(36);
      for (unsigned i = 0; i < 36; i++)
        fences.push_back([g_device newFence]);
      Cost cost_off, cost_on;
      for (uint64_t seq = 1; seq <= 40; seq++) {
        renderCostChunk(off, seq, render_target, data, out, fences, cost_off);
        renderCostChunk(on, seq, render_target, data, out, fences, cost_on);
      }
      std::printf("RESULT cost, 40 chunks each of 37 fenced render passes in 2 command buffers: GPU span %.2f ms "
                  "without, %.2f ms with DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1; encoding %.0f us without, %.0f us "
                  "with (medians)\n",
                  median(cost_off.gpu_ms), median(cost_on.gpu_ms), median(cost_off.encode_us),
                  median(cost_on.encode_us));
      off.waitIdle();
      on.waitIdle();
    }
  }
  std::printf("%s\n", failures ? "FAILED" : "PASSED");
  return failures ? 1 : 0;
}
