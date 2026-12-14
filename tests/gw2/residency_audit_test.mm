// gw2-test: metal
// gw2-build: U=($(sed -n "/^winemetal_unix_src = files(/,/^)/s/^ *'\([a-z0-9_]*\.c\)'.*/\1/p" src/winemetal/unix/meson.build))
// gw2-build: (( ${#U} >= 1 ))
// gw2-build: [[ " ${U[*]} " == *" winemetal_unix.c "* ]]
// gw2-build: for arch in x86_64 arm64; do
// gw2-build:   for f in $U; do [[ -s $T/u_${f:r}_$arch.o ]] || clang -c -x objective-c -std=gnu17 -fblocks -fno-objc-arc -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Wno-unused-function -Isrc/airconv -Isrc/nativemetal -Isrc/winemetal src/winemetal/unix/$f -o $T/u_${f:r}_$arch.o; done
// gw2-build:   [[ -s $T/thunks_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal src/winemetal/winemetal_thunks.c -o $T/thunks_$arch.o
// gw2-build:   [[ -s $T/airconv_absent_$arch.o ]] || clang -c -std=gnu17 -arch $arch -mmacosx-version-min=26.0 -Wno-ignored-attributes -Isrc/airconv tests/gw2/shim/airconv_absent.c -o $T/airconv_absent_$arch.o
// gw2-build:   clang++ -std=c++20 -fobjc-arc -Wall -Wextra -arch $arch -mmacosx-version-min=26.0 -Itests/gw2/shim -Isrc/winemetal -Isrc/dxmt -Isrc/util -Iinclude tests/gw2/residency_audit_test.mm src/dxmt/dxmt_gw2_residency_audit.cpp src/dxmt/dxmt_gw2_residency.cpp src/dxmt/dxmt_gw2_switches.cpp src/dxmt/dxmt_gw2_mtl4_queue.cpp src/dxmt/dxmt_gw2_mtl4_encoding.cpp $T/thunks_$arch.o $T/u_*_$arch.o $T/airconv_absent_$arch.o -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation -framework CoreGraphics -framework ColorSync -framework Cocoa -lsqlite3 -o ${OUT}_$arch
// gw2-build: done
// gw2-run: ${OUT}_x86_64 && ${OUT}_arm64
//
// gw2 (#375): DXMT_MTL4_RESIDENCY_AUDIT on a real Metal 4 queue: the device's residency set
// (dxmt_gw2_residency.cpp), Mtl4Queue and Mtl4Encoding as DXMT runs them, the bridge's unix side
// (the replays that note what they name, MTL4Audit_check) through the real table. No Wine, no game.
//
// What it checks, one chunk each, in this order (each AUDIT: line is read back from stderr):
// - a clean frame logs nothing: a render pass whose attachment the device's set holds (left out of
//   the chunk's set), a buffer the device's set holds bound with WMT_CMD_RESIDENT, a texture an
//   argument buffer points at (a WMT_CMD_RESIDENT UseResource), Set*Bytes into the bytes arena, and
//   a fill of a buffer only the chunk's set holds;
// - noset: a render pass whose attachment no set holds, left out of the chunk's set
//   (WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
// - removed: a WMT_CMD_RESIDENT buffer that leaves the device's set after it was encoded and before
//   the commit;
// - released: the same, freed by DXMT after it was encoded (the test keeps the Metal object alive:
//   the audit sees DXMT's free, and a real release could fault the queue);
// - early: a buffer that leaves the device's set while a commit that uses it waits on an event;
// - allocator: a chunk that begins on the ring slot of one that hasn't retired, whose two command
//   buffers wait on an event; then retire() of a chunk whose command buffer waits on an event, so its
//   allocator is reset under a pending commit (last: Metal may then fault the queue);
// - not early: the same remove for a buffer that a blit of that commit also put into the chunk's set
//   logs nothing;
// - the AUDIT section counts one of each;
// - reuse: a ring block (DXMT's RingBumpState rewinds it), a rename queue's allocation and a Map fast
//   path page handed out again while a commit that reads them waits on an event: one `reuse` line of
//   each kind; after the commit completed, none; and one handed out after its encoder and before its
//   commit: found at the commit;
// - a clean refill: a Set*Bytes refill mid-encoder takes a block a ring just handed out again and
//   binds it: nothing;
// - a clean marshal: ring memory a render encoder takes after it began (a block handed out again),
//   then bound: nothing;
// - not early across split-off buffers: a resident buffer the chunk's first command buffer put into
//   the chunk's set, bound as left to the device's set in its second, leaves the device's set while
//   both wait: nothing;
// - repeats: 40,000 notes of 10 resident textures in one command buffer, past the log's 32,768, and
//   an attachment in no set in its last encoder: one line for it, nothing dropped.
// Then the cost, as a RESULT line: command buffers of 40 render encoders with 60 argument-buffer
// textures each (out of 3,000 in the device's set) and two bound buffers, on a queue with the audit
// and one without (and without the audit's UseResource packets, as DXMT then encodes none),
// alternating; the replays' and the commit's time per command buffer, and the check's own time
// from the AUDIT section.

#import <Metal/Metal.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include "dxmt_ring_bump_allocator.hpp"
#include "dxmt_gw2_mtl4_encoding.hpp"
#include "dxmt_gw2_mtl4_queue.hpp"
#include "dxmt_gw2_residency.hpp"
#include "dxmt_gw2_residency_audit.hpp"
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

// --- what DXMT's statistics and Metal 4 modules provide
static SectionFn g_audit_section = nullptr;
namespace dxmt::gw2 {
void
registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "AUDIT")
    g_audit_section = fn;
}
bool
statsEnabled() {
  return true;
}
bool
metal4Active() {
  return true;
}
} // namespace dxmt::gw2

template <typename T>
static obj_handle_t
H(T object) {
  return (obj_handle_t)(uintptr_t)(__bridge void *)object;
}

// stderr (the shim's Logger::err) into a file while `fn` runs; returns what it wrote
template <typename Fn>
static std::string
captureErr(Fn fn) {
  std::fflush(stderr);
  FILE *tmp = std::tmpfile();
  int saved = dup(2);
  dup2(fileno(tmp), 2);
  fn();
  std::fflush(stderr);
  dup2(saved, 2);
  close(saved);
  std::string text;
  std::rewind(tmp);
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), tmp)) > 0)
    text.append(buf, n);
  std::fclose(tmp);
  return text;
}

template <typename T>
static std::string
hex(T object) {
  char text[32];
  std::snprintf(text, sizeof(text), "%#llx", (unsigned long long)H(object));
  return text;
}

static unsigned
countLines(const std::string &text, const char *needle) {
  unsigned n = 0;
  for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    n++;
  return n;
}

static id<MTLDevice> g_device;

static id<MTLTexture>
newTexture(NSUInteger size) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                              width:size
                                                                             height:size
                                                                          mipmapped:NO];
  d.storageMode = MTLStorageModePrivate;
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  return [g_device newTextureWithDescriptor:d];
}

static id<MTLBuffer>
newBuffer(NSUInteger length) {
  return [g_device newBufferWithLength:length
                               options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
}

// into the device's set, as BufferAllocation and Texture::allocate add them
static void
deviceAdd(id<MTLResource> resource) {
  obj_handle_t handles[2] = {H(resource), 0};
  bool added = residencyAdd(WMT::Device{H(g_device)}, handles, 2, resource.allocatedSize);
  CHECK(added, "residencyAdd refused an allocation");
}

static void
deviceRemove(id<MTLResource> resource) {
  obj_handle_t handles[2] = {H(resource), 0};
  residencyRemove(handles, 2, resource.allocatedSize);
}

// the bytes arenas: shared buffers in no set but the chunk's, alive until the test ends
static std::vector<id<MTLBuffer>> g_arenas;
static Mtl4Encoding::BytesAllocator
bytesAllocator() {
  return [](uint64_t size) {
    id<MTLBuffer> buffer = newBuffer(size);
    g_arenas.push_back(buffer);
    return Mtl4Encoding::Bytes{WMT::Buffer{H(buffer)}, 0, false};
  };
}

static WMTRenderPassInfo
passInfo(id<MTLTexture> target) {
  WMTRenderPassInfo info{};
  info.colors[0].texture = H(target);
  info.colors[0].load_action = WMTLoadActionClear;
  info.colors[0].store_action = WMTStoreActionStore;
  info.default_raster_sample_count = 1;
  info.render_target_array_length = 0;
  info.render_target_width = uint32_t(target.width);
  info.render_target_height = uint32_t(target.height);
  return info;
}

// packets that live as long as the replay reads them
static wmtcmd_render_setbuffer
setFragmentBuffer(id<MTLBuffer> buffer, uint8_t index, uint16_t flags) {
  wmtcmd_render_setbuffer cmd{};
  cmd.type = WMTRenderCommandSetFragmentBuffer;
  WMT::setPacketFlags(cmd, flags);
  cmd.next.set(nullptr);
  cmd.buffer = H(buffer);
  cmd.offset = 0;
  cmd.index = index;
  return cmd;
}

static wmtcmd_render_useresource
useResource(id<MTLResource> resource, uint16_t flags) {
  wmtcmd_render_useresource cmd{};
  cmd.type = WMTRenderCommandUseResource;
  WMT::setPacketFlags(cmd, flags);
  cmd.next.set(nullptr);
  cmd.resource = H(resource);
  cmd.usage = WMTResourceUsageRead;
  cmd.stages = WMTRenderStageFragment;
  return cmd;
}

// waits for chunk `seq` and retires it; false if a commit failed
static bool
finish(Mtl4Queue &queue, uint64_t seq) {
  bool ok = true;
  for (auto *commit : queue.wait(seq))
    ok = ok && !commit->feedback.error;
  queue.retire(seq);
  return ok;
}

// the AUDIT section's field `name`, or -1
static long
field(const std::string &section, const char *name) {
  std::string key = std::string(" ") + name + "=";
  size_t at = (" " + section).find(key);
  if (at == std::string::npos)
    return -1;
  return std::strtol(section.c_str() + at + key.size() - 1, nullptr, 10);
}

static double
fieldDouble(const std::string &section, const char *name) {
  std::string key = std::string(" ") + name + "=";
  size_t at = (" " + section).find(key);
  return at == std::string::npos ? -1 : std::strtod(section.c_str() + at + key.size() - 1, nullptr);
}

// --- the cost: `encoders` render encoders, each with `per_encoder` argument-buffer textures of
// `textures` (a WMT_CMD_RESIDENT UseResource each, as DXMT encodes them with the audit on) and two
// bound buffers; one command buffer per chunk
// each command buffer's replays (encoders created, packets replayed, ended) and its commit, in µs
struct Times {
  std::vector<double> replay, commit;
};

static Times
costRun(Mtl4Queue &queue, uint64_t first_seq, unsigned chunks, const std::vector<id<MTLTexture>> &textures,
        id<MTLTexture> target, id<MTLBuffer> bound, bool audit_packets) {
  constexpr unsigned kEncoders = 40, kPerEncoder = 60;
  std::vector<wmtcmd_render_useresource> uses(kEncoders * kPerEncoder);
  std::vector<wmtcmd_render_setbuffer> binds(kEncoders * 2);
  Times times;
  for (unsigned c = 0; c < chunks; c++) {
    uint64_t seq = first_seq + c;
    for (unsigned e = 0; e < kEncoders; e++) {
      for (unsigned i = 0; i < kPerEncoder; i++) {
        auto &cmd = uses[e * kPerEncoder + i];
        cmd = useResource(textures[(c * 977 + e * kPerEncoder + i) % textures.size()], WMT_CMD_RESIDENT);
        if (i)
          uses[e * kPerEncoder + i - 1].next.set(&cmd);
      }
      binds[e * 2] = setFragmentBuffer(bound, 0, WMT_CMD_RESIDENT);
      binds[e * 2 + 1] = setFragmentBuffer(bound, 1, WMT_CMD_RESIDENT);
      binds[e * 2].next.set(&binds[e * 2 + 1]);
      // the UseResource packets exist only with the audit on (gw2::auditResident)
      binds[e * 2 + 1].next.set(audit_packets ? &uses[e * kPerEncoder] : nullptr);
    }
    {
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), 1000 + seq);
      encoding.open(); // the command buffer and its arena outside the times
      auto start = std::chrono::steady_clock::now();
      auto info = passInfo(target);
      for (unsigned e = 0; e < kEncoders; e++) {
        info.colors[0].load_action = e ? WMTLoadActionLoad : WMTLoadActionClear;
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        encoder.encodeCommands((const wmtcmd_render_nop *)&binds[e * 2]);
        encoder.endEncoding();
      }
      auto replayed = std::chrono::steady_clock::now();
      encoding.commitOpen();
      auto committed = std::chrono::steady_clock::now();
      times.replay.push_back(std::chrono::duration<double, std::micro>(replayed - start).count());
      times.commit.push_back(std::chrono::duration<double, std::micro>(committed - replayed).count());
    }
    CHECK(finish(queue, seq), "cost chunk %llu: a GPU error", (unsigned long long)seq);
  }
  return times;
}

static double
median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v.empty() ? 0 : v[v.size() / 2];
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
    // the device's set, as a D3D11 device's first queue makes it
    id<MTLCommandQueue> queue3 = [g_device newCommandQueue];
    residencyAttachQueue(device, WMT::CommandQueue{H(queue3)});
    CHECK(residencySetHandle() != 0, "no device residency set");
    if (!residencySetHandle())
      return 1;

    Mtl4Queue queue(device, 4, true);
    CHECK(queue.valid(), "Mtl4Queue isn't valid");
    if (!queue.valid())
      return 1;
    CHECK(residencyAttachMtl4Queue(device, queue.queue()), "the device's set wasn't attached to the Metal 4 queue");
    CHECK(!residencyAuditOn(), "the audit's hooks are on before any queue took it");
    queue.setAudit(newResidencyAudit(residencySetHandle()));
    CHECK(residencyAuditOn() && g_audit_section, "the audit isn't on, or has no AUDIT section");
    if (!g_audit_section)
      return 1;
    g_audit_section(2000, 120); // start the window

    uint64_t seq = 0;
    id<MTLTexture> resident_target = newTexture(256);
    deviceAdd(resident_target);
    id<MTLBuffer> resident_buffer = newBuffer(4096);
    deviceAdd(resident_buffer);
    id<MTLTexture> sampled = newTexture(64);
    deviceAdd(sampled);
    id<MTLBuffer> chunk_only = newBuffer(4096);

    // --- a clean frame
    std::string text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      auto info = passInfo(resident_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      auto bind = setFragmentBuffer(resident_buffer, 0, WMT_CMD_RESIDENT);
      auto use = useResource(sampled, WMT_CMD_RESIDENT);
      bind.next.set(&use);
      encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
      float bytes[4] = {1, 2, 3, 4};
      encoder.setFragmentBytes(bytes, sizeof(bytes), 1);
      encoder.endEncoding();
      auto blit = encoding.blitCommandEncoder();
      wmtcmd_blit_fillbuffer fill{};
      fill.type = WMTBlitCommandFillBuffer;
      fill.next.set(nullptr);
      fill.buffer = H(chunk_only);
      fill.offset = 0;
      fill.length = 4096;
      fill.value = 7;
      blit.encodeCommands((const wmtcmd_blit_nop *)&fill);
      blit.endEncoding();
      encoding.commitOpen();
      CHECK(finish(queue, seq), "clean frame: a GPU error");
    });
    CHECK(countLines(text, "AUDIT:") == 0, "clean frame: %u AUDIT lines:\n%s", countLines(text, "AUDIT:"),
          text.c_str());
    std::string section = g_audit_section(2000, 120);
    std::printf("clean frame: AUDIT %s\n", section.c_str());
    CHECK(field(section, "commits") == 1 && field(section, "unique") >= 5,
          "clean frame: the section saw %ld commits and %ld allocations, want 1 and at least 5 (target, buffer, "
          "sampled texture, arena, fill)",
          field(section, "commits"), field(section, "unique"));
    for (const char *name : {"noset", "removed", "released", "early", "reuse", "allocator", "dropped"})
      CHECK(field(section, name) == 0, "clean frame: %s=%ld", name, field(section, name));

    // --- noset: an attachment no set holds, left out of the chunk's set
    id<MTLTexture> loose_target = newTexture(256);
    text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      auto info = passInfo(loose_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      encoder.endEncoding();
      encoding.commitOpen();
      finish(queue, seq); // no GPU error expected or required: an attachment outside every set didn't fault (#353's probes)
    });
    std::printf("noset: %s", text.c_str());
    CHECK(countLines(text, "AUDIT: in no residency set at the commit: color attachment") == 1 &&
              text.find("left to another set") != std::string::npos,
          "noset: want one AUDIT line for the color attachment:\n%s", text.c_str());

    // --- removed: a WMT_CMD_RESIDENT buffer that leaves the device's set before the commit
    id<MTLBuffer> leaving = newBuffer(8192);
    deviceAdd(leaving);
    text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      auto info = passInfo(resident_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      auto bind = setFragmentBuffer(leaving, 0, WMT_CMD_RESIDENT);
      auto use = useResource(leaving, WMT_CMD_RESIDENT);
      bind.next.set(&use);
      encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
      encoder.endEncoding();
      deviceRemove(leaving);
      encoding.commitOpen();
      finish(queue, seq);
    });
    std::printf("removed: %s", text.c_str());
    CHECK(countLines(text, "AUDIT: in no residency set at the commit: it left the device's set after it was encoded: "
                           "bound buffer") == 1 &&
              text.find(hex(leaving)) != std::string::npos && text.find("also argument buffer entry") != std::string::npos,
          "removed: want one AUDIT line for the bound buffer %s:\n%s", hex(leaving).c_str(), text.c_str());

    // --- released: freed by DXMT after it was encoded
    id<MTLBuffer> freed = newBuffer(12288);
    deviceAdd(freed);
    text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      auto info = passInfo(resident_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      auto bind = setFragmentBuffer(freed, 2, WMT_CMD_RESIDENT);
      encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
      encoder.endEncoding();
      deviceRemove(freed); // as BufferAllocation::free: out of the set, then DXMT's reference goes
      obj_handle_t handle = H(freed);
      residencyAuditFreed(&handle, 1);
      encoding.commitOpen();
      finish(queue, seq);
    });
    std::printf("released: %s", text.c_str());
    CHECK(countLines(text, "AUDIT: freed by DXMT after it was encoded: bound buffer") == 1 &&
              countLines(text, "AUDIT:") == 1,
          "released: want one AUDIT line, for the freed bound buffer:\n%s", text.c_str());

    // --- early: a buffer leaves the device's set while a commit that uses it waits on an event
    id<MTLBuffer> early = newBuffer(16384);
    deviceAdd(early);
    id<MTLSharedEvent> gate = [g_device newSharedEvent];
    text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      encoding.encodeWaitForEvent(WMT::Event{H(gate)}, 1);
      auto info = passInfo(resident_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      auto bind = setFragmentBuffer(early, 3, WMT_CMD_RESIDENT);
      encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
      encoder.endEncoding();
      encoding.commitOpen();
      deviceRemove(early); // the GPU hasn't started the commit: the event holds it
      gate.signaledValue = 1;
      finish(queue, seq);
    });
    std::printf("early: %s", text.c_str());
    CHECK(countLines(text, "AUDIT: left the device's residency set while a commit that uses it may still run: bound "
                           "buffer") == 1 &&
              countLines(text, "AUDIT:") == 1,
          "early: want one AUDIT line, for the bound buffer:\n%s", text.c_str());

    // --- not early: a resident buffer bound as left to the device's set and also filled by a blit (so the
    // chunk's set holds it) leaves the device's set while its commit waits: nothing to report
    id<MTLBuffer> both = newBuffer(16384);
    deviceAdd(both);
    id<MTLSharedEvent> both_gate = [g_device newSharedEvent];
    text = captureErr([&] {
      seq++;
      Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
      encoding.encodeWaitForEvent(WMT::Event{H(both_gate)}, 1);
      auto info = passInfo(resident_target);
      auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
      auto bind = setFragmentBuffer(both, 3, WMT_CMD_RESIDENT);
      encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
      encoder.endEncoding();
      auto blit = encoding.blitCommandEncoder();
      wmtcmd_blit_fillbuffer cmd{};
      cmd.type = WMTBlitCommandFillBuffer;
      cmd.next.set(nullptr);
      cmd.buffer = H(both);
      cmd.offset = 0;
      cmd.length = 4096;
      cmd.value = 5;
      blit.encodeCommands((const wmtcmd_blit_nop *)&cmd);
      blit.endEncoding();
      encoding.commitOpen();
      deviceRemove(both);
      both_gate.signaledValue = 1;
      finish(queue, seq);
    });
    CHECK(countLines(text, "AUDIT:") == 0, "not early: AUDIT lines for a buffer the chunk's set holds:\n%s",
          text.c_str());

    section = g_audit_section(2000, 120);
    std::printf("planted: AUDIT %s\n", section.c_str());
    for (const char *name : {"noset", "removed", "released", "early"})
      CHECK(field(section, name) == 1, "the planted cases: %s=%ld, want 1", name, field(section, name));
    CHECK(field(section, "allocator") == 0, "the planted cases: allocator=%ld", field(section, "allocator"));

    // --- reuse: a ring block, a rename queue's allocation and a Map fast path page handed out again
    // while a commit that reads them waits on an event. The ring is DXMT's own RingBumpState (its
    // allocate_or_reuse_block calls the hook); the rename and map-page hooks are called as
    // dxmt_dynamic.cpp calls them (rename_trim_test checks those call sites). Once the commit
    // completed, the same reuse is silent.
    {
      dxmt::RingBumpState<dxmt::StagingBufferBlockAllocator, 4096, std::mutex> ring{dxmt::StagingBufferBlockAllocator(
          device, WMTResourceOptions(WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked), false
      )};
      auto first = ring.allocate(1, 0, 4096, 16); // fills a new block
      id<MTLBuffer> ring_block = (__bridge id<MTLBuffer>)(void *)first.first.buffer.handle;
      id<MTLBuffer> renamed = newBuffer(4096), page = newBuffer(4096);
      id<MTLSharedEvent> reuse_gate = [g_device newSharedEvent];
      auto reuse = [&] {
        obj_handle_t r = H(renamed), p = H(page);
        residencyAuditReused("rename", &r, 1);
        residencyAuditReused("map-page", &p, 1);
      };
      text = captureErr([&] {
        seq++;
        {
          Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
          encoding.encodeWaitForEvent(WMT::Event{H(reuse_gate)}, 1);
          auto info = passInfo(resident_target);
          auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
          auto a = setFragmentBuffer(ring_block, 0, 0), b = setFragmentBuffer(renamed, 1, 0),
               c = setFragmentBuffer(page, 2, 0);
          a.next.set(&b);
          b.next.set(&c);
          encoder.encodeCommands((const wmtcmd_render_nop *)&a);
          encoder.endEncoding();
          encoding.commitOpen();
        }
        ring.allocate(3, 2, 64, 16); // the block's chunk (1) is behind coherent 2: rewound
        reuse();
        reuse_gate.signaledValue = 1;
        finish(queue, seq);
      });
      std::printf("reuse: %s", text.c_str());
      for (const char *kind : {"ring", "rename", "map-page"})
        CHECK(countLines(text, (std::string("AUDIT: reuse (") + kind + "): handed out again for new contents while a "
                                "commit that uses it may still run").c_str()) == 1,
              "reuse: want one AUDIT line of kind %s:\n%s", kind, text.c_str());
      CHECK(countLines(text, "AUDIT:") == 3, "reuse: want 3 AUDIT lines:\n%s", text.c_str());
      text = captureErr([&] {
        ring.allocate(5, 4, 4096, 16); // past the rewound block's room: rewound again, its commit done
        reuse();
      });
      CHECK(countLines(text, "AUDIT:") == 0, "reuse after the commit completed: AUDIT lines:\n%s", text.c_str());
      section = g_audit_section(2000, 120);
      std::printf("reuse: AUDIT %s\n", section.c_str());
      CHECK(field(section, "reuse") == 3, "reuse: AUDIT %s", section.c_str());

      // handed out again after its encoder and before the commit: found at the commit
      id<MTLBuffer> page2 = newBuffer(4096);
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        auto info = passInfo(resident_target);
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        auto bind = setFragmentBuffer(page2, 0, 0);
        encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
        encoder.endEncoding();
        obj_handle_t p2 = H(page2);
        residencyAuditReused("map-page", &p2, 1);
        encoding.commitOpen();
        finish(queue, seq);
      });
      std::printf("reuse before the commit: %s", text.c_str());
      CHECK(countLines(text, "AUDIT: reuse (map-page): handed out again for new contents after it was encoded, before "
                             "the commit") == 1 &&
                countLines(text, "AUDIT:") == 1,
            "reuse before the commit: want one AUDIT line:\n%s", text.c_str());
      section = g_audit_section(2000, 120);
      CHECK(field(section, "reuse") == 1, "reuse before the commit: AUDIT %s", section.c_str());
    }

    // --- a clean refill: a Set*Bytes that doesn't fit its arena gets a new one mid-encoder, from a
    // block a ring hands out again (its last chunk retired), and binds it: nothing to report
    {
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(
            queue, seq,
            [](uint64_t size) {
              id<MTLBuffer> buffer = newBuffer(size);
              g_arenas.push_back(buffer);
              obj_handle_t handle = H(buffer);
              residencyAuditReused("ring", &handle, 1); // as RingBumpState rewinding a retired block
              return Mtl4Encoding::Bytes{WMT::Buffer{handle}, 0, false};
            },
            seq
        );
        auto info = passInfo(resident_target);
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        std::vector<uint8_t> big(300 * 1024, 1); // past the first arena's 256 KB: a refill
        encoder.setFragmentBytes(big.data(), big.size(), 1);
        encoder.endEncoding();
        encoding.commitOpen();
        finish(queue, seq);
      });
      CHECK(countLines(text, "AUDIT:") == 0, "clean refill: AUDIT lines:\n%s", text.c_str());
      g_audit_section(2000, 120);
    }

    // --- a clean marshal: as the GS/TS marshal tasks do, a render encoder takes ring memory after it
    // began (a block the ring hands out again) and then binds it: nothing to report
    {
      id<MTLBuffer> marshal = newBuffer(4096);
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        auto info = passInfo(resident_target);
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        obj_handle_t handle = H(marshal);
        residencyAuditReused("ring", &handle, 1);
        auto bind = setFragmentBuffer(marshal, 0, 0);
        encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
        encoder.endEncoding();
        encoding.commitOpen();
        finish(queue, seq);
      });
      CHECK(countLines(text, "AUDIT:") == 0, "clean marshal: AUDIT lines:\n%s", text.c_str());
      g_audit_section(2000, 120);
    }

    // --- not early across split-off buffers: the chunk's first command buffer fills a resident buffer
    // (into the chunk's set), its second binds it as left to the device's set; it leaves the device's
    // set while both wait on an event: the chunk's set still holds it, nothing to report
    {
      id<MTLBuffer> split = newBuffer(16384);
      deviceAdd(split);
      id<MTLSharedEvent> split_gate = [g_device newSharedEvent];
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        encoding.encodeWaitForEvent(WMT::Event{H(split_gate)}, 1);
        auto blit = encoding.blitCommandEncoder();
        wmtcmd_blit_fillbuffer cmd{};
        cmd.type = WMTBlitCommandFillBuffer;
        cmd.next.set(nullptr);
        cmd.buffer = H(split);
        cmd.offset = 0;
        cmd.length = 4096;
        cmd.value = 6;
        blit.encodeCommands((const wmtcmd_blit_nop *)&cmd);
        blit.endEncoding();
        encoding.commitOpen();
        auto info = passInfo(resident_target);
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        auto bind = setFragmentBuffer(split, 3, WMT_CMD_RESIDENT);
        encoder.encodeCommands((const wmtcmd_render_nop *)&bind);
        encoder.endEncoding();
        encoding.commitOpen();
        deviceRemove(split);
        split_gate.signaledValue = 1;
        finish(queue, seq);
      });
      CHECK(countLines(text, "AUDIT:") == 0, "not early across splits: AUDIT lines:\n%s", text.c_str());
      g_audit_section(2000, 120);
    }

    // --- repeats: 40 encoders that name the same 10 resident textures 1,000 times each (40,000 notes,
    // past the log's 32,768), then an attachment in no set in the last one: it is still found
    {
      std::vector<id<MTLTexture>> ten;
      for (unsigned i = 0; i < 10; i++) {
        ten.push_back(newTexture(16));
        deviceAdd(ten.back());
      }
      std::vector<wmtcmd_render_useresource> uses(1000);
      for (unsigned i = 0; i < uses.size(); i++) {
        uses[i] = useResource(ten[i % ten.size()], WMT_CMD_RESIDENT);
        if (i)
          uses[i - 1].next.set(&uses[i]);
      }
      id<MTLTexture> late_target = newTexture(64);
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        for (unsigned e = 0; e < 40; e++) {
          auto info = passInfo(e == 39 ? late_target : resident_target);
          auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
          encoder.encodeCommands((const wmtcmd_render_nop *)uses.data());
          encoder.endEncoding();
        }
        encoding.commitOpen();
        finish(queue, seq);
      });
      section = g_audit_section(2000, 120);
      std::printf("repeats: AUDIT %s\n", section.c_str());
      CHECK(countLines(text, "AUDIT: in no residency set at the commit: color attachment") == 1 &&
                countLines(text, "AUDIT:") == 1 && text.find(hex(late_target)) != std::string::npos,
            "repeats: want one AUDIT line, for the last encoder's attachment:\n%s", text.c_str());
      CHECK(field(section, "refs") >= 40000 && field(section, "dropped") == 0 && field(section, "unique") == 12,
            "repeats: want 40,000 notes or more, none dropped, 12 allocations (10 textures, 2 targets): AUDIT %s",
            section.c_str());
    }

    {
      std::vector<wmtcmd_render_useresource> uses(40001);
      id<MTLTexture> missing = newTexture(16);
      for (unsigned i = 0; i < uses.size(); ++i) {
        uses[i] = useResource(i == 40000 ? missing : sampled, WMT_CMD_RESIDENT);
        if (i)
          uses[i - 1].next.set(&uses[i]);
      }
      text = captureErr([&] {
        seq++;
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        auto info = passInfo(resident_target);
        auto encoder = encoding.renderCommandEncoder(info, WMT_MTL4_NO_ATTACHMENT_RESIDENCY);
        encoder.encodeCommands((const wmtcmd_render_nop *)uses.data());
        encoder.endEncoding();
        encoding.commitOpen();
        finish(queue, seq);
      });
      section = g_audit_section(2000, 120);
      CHECK(field(section, "refs") >= 40001 && field(section, "dropped") == 0 && field(section, "noset") == 1 &&
                text.find(hex(missing)) != std::string::npos,
            "single encoder: missing last root after 40,000 repeats: AUDIT %s\n%s", section.c_str(), text.c_str());
    }

    // --- the cost, before the allocator case (after it, Metal may refuse this queue's work)
    std::vector<id<MTLTexture>> many;
    for (unsigned i = 0; i < 3000; i++) {
      many.push_back(newTexture(16));
      deviceAdd(many.back());
    }
    // alternating rounds of 25 chunks on the audited queue and on one without the audit (the replays
    // get no log); medians per command buffer
    Times on, off;
    {
      Mtl4Queue plain(device, 4, true);
      CHECK(residencyAttachMtl4Queue(device, plain.queue()), "second queue: the device's set wasn't attached");
      uint64_t plain_seq = 0;
      text = captureErr([&] {
        auto add = [](Times &to, const Times &from) {
          to.replay.insert(to.replay.end(), from.replay.begin(), from.replay.end());
          to.commit.insert(to.commit.end(), from.commit.begin(), from.commit.end());
        };
        for (unsigned round = 0; round < 8; round++) {
          for (unsigned half = 0; half < 2; half++) {
            if ((round + half) % 2 == 0) {
              add(on, costRun(queue, seq + 1, 25, many, resident_target, resident_buffer, true));
              seq += 25;
            } else {
              add(off, costRun(plain, plain_seq + 1, 25, many, resident_target, resident_buffer, false));
              plain_seq += 25;
            }
          }
        }
      });
    }
    section = g_audit_section(2000, 120);
    CHECK(countLines(text, "AUDIT:") == 0, "cost run: AUDIT lines:\n%s", text.c_str());
    CHECK(field(section, "commits") == 200 && field(section, "dropped") == 0, "cost run: AUDIT %s", section.c_str());
    std::printf("RESULT cost per command buffer (40 encoders, %ld allocations noted, %ld after merging repeats; medians "
                "of 200, alternating): replay %.0f us without the audit, %.0f with it; commit %.0f us without, %.0f "
                "with; the check inside the commit %.0f us (mean; max %.0f)\n",
                field(section, "refs") / 200, field(section, "unique") / 200, median(off.replay), median(on.replay),
                median(off.commit), median(on.commit), fieldDouble(section, "us"), fieldDouble(section, "max"));

    // --- ring slot: a chunk begins on the slot of one that hasn't retired, whose two command buffers
    // (as the present split commits them) wait on an event
    auto fill = [&](Mtl4Encoding &encoding, uint8_t value) {
      auto blit = encoding.blitCommandEncoder();
      wmtcmd_blit_fillbuffer cmd{};
      cmd.type = WMTBlitCommandFillBuffer;
      cmd.next.set(nullptr);
      cmd.buffer = H(chunk_only);
      cmd.offset = 0;
      cmd.length = 4096;
      cmd.value = value;
      blit.encodeCommands((const wmtcmd_blit_nop *)&cmd);
      blit.endEncoding();
    };
    id<MTLSharedEvent> slot_gate = [g_device newSharedEvent];
    text = captureErr([&] {
      uint64_t first = ++seq;
      {
        Mtl4Encoding encoding(queue, first, bytesAllocator(), first);
        encoding.encodeWaitForEvent(WMT::Event{H(slot_gate)}, 1);
        fill(encoding, 1);
        encoding.commitOpen();
        fill(encoding, 2);
        encoding.commitOpen();
      }
      seq = first + 4; // the same slot of the ring of 4, while `first` hasn't retired
      {
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        fill(encoding, 3);
        encoding.commitOpen();
      }
      slot_gate.signaledValue = 1;
      finish(queue, seq); // waits for the slot's three commits, then resets its allocator once
    });
    std::printf("ring slot: %s", text.c_str());
    CHECK(countLines(text, "began on the ring slot and command allocator of a chunk that hadn't retired") == 1 &&
              countLines(text, "AUDIT:") == 1,
          "ring slot: want one AUDIT line:\n%s", text.c_str());

    // --- allocator: retire() while the chunk's command buffer waits on an event
    id<MTLSharedEvent> hold = [g_device newSharedEvent];
    text = captureErr([&] {
      seq++;
      {
        Mtl4Encoding encoding(queue, seq, bytesAllocator(), seq);
        encoding.encodeWaitForEvent(WMT::Event{H(hold)}, 1);
        fill(encoding, 9);
        encoding.commitOpen();
      }
      queue.retire(seq); // without wait(): the allocator is reset under the pending commit
      hold.signaledValue = 1;
      queue.waitIdle();
    });
    std::printf("allocator: %s", text.c_str());
    CHECK(countLines(text, "AUDIT: the command allocator was reset while a command buffer that took memory from it "
                           "hadn't completed") == 1,
          "allocator: want one AUDIT line:\n%s", text.c_str());

    section = g_audit_section(2000, 120);
    std::printf("allocator: AUDIT %s\n", section.c_str());
    CHECK(field(section, "noset") == 0 && field(section, "allocator") == 2,
          "the allocator case: AUDIT %s", section.c_str());
  }
  std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
  return failures ? 1 : 0;
}
