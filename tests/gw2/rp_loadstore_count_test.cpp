// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -Itests/gw2/shim -Isrc/dxmt tests/gw2/rp_loadstore_count_test.cpp src/dxmt/dxmt_gw2_cmds.cpp -o $OUT
// gw2-run: "$OUT" on
// gw2-run: "$OUT" off
//
// gw2 (#389): ENCODE's deadstoreMB, unusedMB and passes fields (src/dxmt/dxmt_gw2_cmds.hpp).
// The encoding context needs Metal and the PE toolchain, so this test runs the real fork helpers
// (depthStencilPlanesUsed, colorStoreOverwrittenByClear, markDeadColorStoreByClear,
// markDeadColorStoreByRender, EncodeCounters::countColorAttachment,
// EncodeCounters::countDepthStencilPlane, EncodeCounters::publishChunk and the ENCODE section)
// through a chunk optimizer mirroring ArgumentEncodingContext::flushCommandsImpl and
// checkEncoderRelation:
//
// - acceptance 3-pass chunk: draw with depth on; draw with depth and stencil off but attached;
//   clear of the colour target.
// - folded clear (Render -> Clear -> Render) where the clear folds into the second render pass's
//   load action before the first pass is scanned.
// - intervening read (Render -> Reader -> Clear): dependency stops the scan, store is not dead.
// - folded depth-stencil clear into a render pass whose draws leave stencil off: the clear's store
//   is kept out of unusedMB because dropping the plane would lose the clear.
// - merged render passes: depth-stencil usage unions across the merge, passes and deadstoreMB
//   count once on the surviving pass.
// - MSAA resolve folded into a render pass followed by a clear of the MSAA target: deadstoreMB
//   counts only the MSAA store, not the resolved target.
// - mismatched slot, partial layer clear, multi-frame window division, drain reset, and DXMT_STATS=0.
//
// Run: tests/gw2/run.zsh pure, or the commands above with $OUT set.

#include "dxmt_gw2_cmds.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

// --- what the rest of DXMT provides
static bool g_stats = false;
namespace dxmt::gw2 {
static SectionFn g_encode = nullptr;
void
registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "ENCODE")
    g_encode = fn;
}
bool
statsEnabled() {
  return g_stats;
}
} // namespace dxmt::gw2

using namespace dxmt::gw2;

namespace {

// D3D11 constants for depthStencilPlanesUsed
constexpr uint32_t kCmpNever = 1, kCmpLess = 2, kCmpEqual = 3, kCmpAlways = 8;
constexpr uint32_t kOpKeep = 1, kOpReplace = 3, kOpIncrSat = 4;

struct FakeStencilOpDesc {
  uint32_t StencilFailOp = kOpKeep;
  uint32_t StencilDepthFailOp = kOpKeep;
  uint32_t StencilPassOp = kOpKeep;
  uint32_t StencilFunc = kCmpAlways;
};

struct FakeDepthStencilDesc {
  int DepthEnable = 0;
  uint32_t DepthWriteMask = 0;
  uint32_t DepthFunc = kCmpLess;
  int StencilEnable = 0;
  uint8_t StencilReadMask = 0xff;
  uint8_t StencilWriteMask = 0xff;
  FakeStencilOpDesc FrontFace{};
  FakeStencilOpDesc BackFace{};
};

struct FakeView {
  uint32_t color_bpp = 4;
  uint32_t depth_bpp = 4;
  uint32_t stencil_bpp = 1;
  uint32_t samples = 1;
};

struct FakeViewRef {
  const FakeView *p = nullptr;
  const FakeView *ptr() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  bool operator==(const FakeViewRef &o) const { return p == o.p; }
  bool operator!=(const FakeViewRef &o) const { return p != o.p; }
};

enum class LoadAct { Load, Clear, DontCare };
enum class StoreAct { Store, DontCare, Resolve, StoreAndResolve };

static bool
storesAttachment(StoreAct s) {
  return s == StoreAct::Store || s == StoreAct::StoreAndResolve;
}

struct ColorSlot {
  FakeViewRef attachment;
  LoadAct load_action = LoadAct::Load;
  StoreAct store_action = StoreAct::Store;
  uint32_t depth_plane = 0;
  FakeViewRef resolve_attachment;
};

struct PlaneSlot {
  FakeViewRef attachment;
  LoadAct load_action = LoadAct::Load;
  StoreAct store_action = StoreAct::Store;
};

enum class EncType { Null, Render, Clear, Resolve };

struct FakeEncoder {
  EncType type = EncType::Null;
  // resources read/written by this encoder (for dependency tracking)
  std::set<const FakeView *> reads;
  std::set<const FakeView *> writes;

  // Render fields (matching RenderEncoderData names used by markDeadColorStoreBy*)
  std::array<ColorSlot, 8> colors{};
  PlaneSlot depth{};
  PlaneSlot stencil{};
  uint8_t render_target_count = 0;
  uint32_t render_target_width = 0;
  uint32_t render_target_height = 0;
  uint16_t render_target_array_length = 0;
  uint8_t dsv_planar_flags = 0;
  uint8_t gw2_ds_used = 0;
  uint8_t gw2_dead_color_store = 0;
  uint32_t draws = 0;

  // Clear fields (matching ClearEncoderData names used by markDeadColorStoreByClear)
  FakeViewRef attachment;
  unsigned clear_dsv = 0;
  unsigned array_length = 0;
  unsigned width = 0;
  unsigned height = 0;

  // Resolve fields
  FakeViewRef resolve_src;
  FakeViewRef resolve_dst;
};

bool
hasDep(const FakeEncoder &latter, const FakeEncoder &former) {
  for (auto *w : former.writes)
    if (latter.reads.count(w) || latter.writes.count(w))
      return true;
  for (auto *w : latter.writes)
    if (former.reads.count(w))
      return true;
  return false;
}

void
mergeDeps(FakeEncoder &dst, const FakeEncoder &src) {
  dst.reads.insert(src.reads.begin(), src.reads.end());
  dst.writes.insert(src.writes.begin(), src.writes.end());
}

// Mirrors ArgumentEncodingContext::flushCommandsImpl's scan, checkEncoderRelation, and counting.
void
flushChunk(std::vector<FakeEncoder> &encs, EncodeCounters &counters) {
  auto n = encs.size();
  if (n > 1) {
    for (size_t j = n - 2; j != ~size_t(0); j--) {
      if (encs[j].type != EncType::Clear && encs[j].type != EncType::Render)
        continue;
      for (size_t i = j + 1; i < n; i++) {
        if (encs[i].type == EncType::Null)
          continue;
        auto &former = encs[j];
        auto &latter = encs[i];
        bool sync = false;

        if (former.type != latter.type) {
          if (former.type == EncType::Clear && latter.type == EncType::Render) {
            if (latter.render_target_array_length == former.array_length) {
              if (former.clear_dsv) {
                if ((former.clear_dsv & 1) && latter.depth.attachment == former.attachment) {
                  if (latter.depth.load_action == LoadAct::Load)
                    latter.depth.load_action = LoadAct::Clear;
                  former.clear_dsv &= ~1u;
                }
                if ((former.clear_dsv & 2) && latter.stencil.attachment == former.attachment) {
                  if (latter.stencil.load_action == LoadAct::Load)
                    latter.stencil.load_action = LoadAct::Clear;
                  former.clear_dsv &= ~2u;
                }
                if (former.clear_dsv == 0) {
                  mergeDeps(latter, former);
                  former.type = EncType::Null;
                  sync = true;
                }
              } else {
                for (unsigned c = 0; c < latter.render_target_count; c++) {
                  if (latter.colors[c].attachment == former.attachment) {
                    if (latter.colors[c].load_action == LoadAct::Load)
                      latter.colors[c].load_action = LoadAct::Clear;
                    mergeDeps(latter, former);
                    former.type = EncType::Null;
                    sync = true;
                    break;
                  }
                }
              }
            }
          } else if (former.type == EncType::Render && latter.type == EncType::Clear) {
            if ((latter.clear_dsv & 1) && former.depth.attachment == latter.attachment)
              former.depth.store_action = StoreAct::DontCare;
            if ((latter.clear_dsv & 2) && former.stencil.attachment == latter.attachment)
              former.stencil.store_action = StoreAct::DontCare;
            if (counters.on && !latter.clear_dsv)
              markDeadColorStoreByClear(&former, &latter, storesAttachment);
          } else if (former.type == EncType::Render && latter.type == EncType::Resolve) {
            for (unsigned c = 0; c < former.render_target_count; c++) {
              auto &col = former.colors[c];
              if (col.attachment == latter.resolve_src && col.store_action == StoreAct::Store &&
                  !col.resolve_attachment) {
                col.store_action = StoreAct::StoreAndResolve;
                col.resolve_attachment = latter.resolve_dst;
                mergeDeps(former, latter);
                latter.type = EncType::Null;
                break;
              }
            }
            if (latter.type == EncType::Null)
              continue; // SWAP: carry on (RENDER -> RESOLVE -> ...)
          }
          if (!sync && hasDep(latter, former)) {
            if (counters.on)
              counters.refuse[(unsigned)Refuse::Dependency]++;
            sync = true;
          }
        } else if (former.type == EncType::Render) {
          Refuse refuse = Refuse::None;
          if (former.render_target_count != latter.render_target_count ||
              former.dsv_planar_flags != latter.dsv_planar_flags ||
              former.render_target_array_length != latter.render_target_array_length)
            refuse = Refuse::Target;
          if (refuse == Refuse::None && (former.dsv_planar_flags & 1)) {
            if (former.depth.attachment != latter.depth.attachment)
              refuse = Refuse::Target;
            else if (former.depth.store_action != StoreAct::Store)
              refuse = Refuse::Store;
            else if (latter.depth.load_action != LoadAct::Load)
              refuse = Refuse::Load;
          }
          if (refuse == Refuse::None && (former.dsv_planar_flags & 2)) {
            if (former.stencil.attachment != latter.stencil.attachment)
              refuse = Refuse::Target;
            else if (former.stencil.store_action != StoreAct::Store)
              refuse = Refuse::Store;
            else if (latter.stencil.load_action != LoadAct::Load)
              refuse = Refuse::Load;
          }
          for (unsigned c = 0; refuse == Refuse::None && c < former.render_target_count; c++) {
            auto &a0 = former.colors[c];
            auto &a1 = latter.colors[c];
            if (a0.attachment != a1.attachment || a0.depth_plane != a1.depth_plane)
              refuse = Refuse::Target;
            else if (a0.attachment && a0.store_action != StoreAct::Store)
              refuse = Refuse::Store;
            else if (a0.attachment && a1.load_action != LoadAct::Load)
              refuse = Refuse::Load;
          }
          if (counters.on && refuse != Refuse::None)
            counters.refuse[(unsigned)refuse]++;
          if (refuse == Refuse::None) {
            for (unsigned c = 0; c < former.render_target_count; c++)
              latter.colors[c].load_action = former.colors[c].load_action;
            latter.depth.load_action = former.depth.load_action;
            latter.depth.store_action = former.depth.store_action;
            latter.stencil.load_action = former.stencil.load_action;
            latter.stencil.store_action = former.stencil.store_action;
            latter.draws += former.draws;
            latter.gw2_ds_used |= former.gw2_ds_used;
            mergeDeps(latter, former);
            former.type = EncType::Null;
            sync = true;
          } else {
            if (counters.on)
              markDeadColorStoreByRender(
                  &former, &latter, storesAttachment, [](LoadAct l) { return l == LoadAct::Clear; }
              );
            if (hasDep(latter, former)) {
              if (counters.on)
                counters.refuse[(unsigned)Refuse::Dependency]++;
              sync = true;
            }
          }
        } else if (hasDep(latter, former)) {
          if (counters.on)
            counters.refuse[(unsigned)Refuse::Dependency]++;
          sync = true;
        }

        if (sync)
          break;
      }
    }
  }

  for (auto &e : encs) {
    if (e.type == EncType::Null)
      continue;
    if (!counters.on)
      continue;
    counters.chunk_encoders++;
    if (e.type == EncType::Render) {
      counters.encoders[(unsigned)Enc::Render]++;
      counters.draws += e.draws;
      uint64_t area = uint64_t(e.render_target_width) * e.render_target_height *
                      std::max<uint32_t>(e.render_target_array_length, 1);
      for (unsigned i = 0; i < e.colors.size(); i++) {
        auto &c = e.colors[i];
        if (!c.attachment)
          continue;
        uint64_t bytes = area * c.attachment.ptr()->color_bpp * c.attachment.ptr()->samples;
        uint64_t resolve_bytes = 0;
        if (c.resolve_attachment &&
            (c.store_action == StoreAct::Resolve || c.store_action == StoreAct::StoreAndResolve))
          resolve_bytes = area * c.resolve_attachment.ptr()->color_bpp * c.resolve_attachment.ptr()->samples;
        counters.countColorAttachment(
            bytes, c.load_action == LoadAct::Load, storesAttachment(c.store_action),
            (e.gw2_dead_color_store & (1u << i)) != 0, resolve_bytes
        );
      }
      if (e.depth.attachment) {
        uint64_t bytes = area * e.depth.attachment.ptr()->depth_bpp * e.depth.attachment.ptr()->samples;
        counters.countDepthStencilPlane(
            Aspect::Depth, bytes, e.depth.load_action == LoadAct::Load, storesAttachment(e.depth.store_action),
            e.depth.load_action == LoadAct::Clear, (e.gw2_ds_used & kDepthPlane) != 0
        );
      }
      if (e.stencil.attachment) {
        uint64_t bytes = area * e.stencil.attachment.ptr()->stencil_bpp * e.stencil.attachment.ptr()->samples;
        counters.countDepthStencilPlane(
            Aspect::Stencil, bytes, e.stencil.load_action == LoadAct::Load, storesAttachment(e.stencil.store_action),
            e.stencil.load_action == LoadAct::Clear, (e.gw2_ds_used & kStencilPlane) != 0
        );
      }
    } else if (e.type == EncType::Clear) {
      counters.encoders[(unsigned)Enc::Clear]++;
      if (e.attachment) {
        uint64_t area = uint64_t(e.width) * e.height * std::max(e.array_length, 1u);
        if (e.clear_dsv & 1)
          counters.store_bytes[(unsigned)Aspect::Depth] +=
              area * e.attachment.ptr()->depth_bpp * e.attachment.ptr()->samples;
        if (e.clear_dsv & 2)
          counters.store_bytes[(unsigned)Aspect::Stencil] +=
              area * e.attachment.ptr()->stencil_bpp * e.attachment.ptr()->samples;
        if (!e.clear_dsv)
          counters.store_bytes[(unsigned)Aspect::Color] +=
              area * e.attachment.ptr()->color_bpp * e.attachment.ptr()->samples;
      }
    } else if (e.type == EncType::Resolve) {
      counters.encoders[(unsigned)Enc::Resolve]++;
    }
  }
  counters.publishChunk();
}

FakeEncoder
makeRender(uint32_t w, uint32_t h, const FakeView *color0, const FakeView *ds, uint8_t ds_used,
           uint16_t array_len = 0, uint32_t draws = 1) {
  FakeEncoder e;
  e.type = EncType::Render;
  e.render_target_width = w;
  e.render_target_height = h;
  e.render_target_array_length = array_len;
  e.draws = draws;
  if (color0) {
    e.render_target_count = 1;
    e.colors[0].attachment = FakeViewRef{color0};
    e.reads.insert(color0);
    e.writes.insert(color0);
  }
  if (ds) {
    e.dsv_planar_flags = 0b11;
    e.depth.attachment = FakeViewRef{ds};
    e.stencil.attachment = FakeViewRef{ds};
    e.reads.insert(ds);
    e.writes.insert(ds);
  }
  e.gw2_ds_used = ds_used;
  return e;
}

FakeEncoder
makeClearColor(uint32_t w, uint32_t h, const FakeView *color, unsigned array_len = 0) {
  FakeEncoder e;
  e.type = EncType::Clear;
  e.clear_dsv = 0;
  e.attachment = FakeViewRef{color};
  e.width = w;
  e.height = h;
  e.array_length = array_len;
  e.writes.insert(color);
  return e;
}

FakeEncoder
makeClearDS(uint32_t w, uint32_t h, const FakeView *ds, unsigned flags, unsigned array_len = 0) {
  FakeEncoder e;
  e.type = EncType::Clear;
  e.clear_dsv = flags;
  e.attachment = FakeViewRef{ds};
  e.width = w;
  e.height = h;
  e.array_length = array_len;
  e.writes.insert(ds);
  return e;
}

FakeEncoder
makeResolve(const FakeView *src, const FakeView *dst) {
  FakeEncoder e;
  e.type = EncType::Resolve;
  e.resolve_src = FakeViewRef{src};
  e.resolve_dst = FakeViewRef{dst};
  e.reads.insert(src);
  e.writes.insert(dst);
  return e;
}

std::string
field(const std::string &line, const char *name) {
  auto at = line.find(std::string(" ") + name + "=");
  if (at == std::string::npos) {
    if (line.rfind(std::string(name) + "=", 0) == 0)
      at = 0;
    else
      return "(missing)";
    at += std::strlen(name) + 1;
  } else {
    at += std::strlen(name) + 2;
  }
  return line.substr(at, line.find(' ', at) - at);
}

void
testDepthStencilPlanesUsed() {
  FakeDepthStencilDesc d{};
  // Both disabled, even with non-trivial func/write masks
  d.DepthEnable = 0;
  d.DepthWriteMask = 1;
  d.DepthFunc = kCmpLess;
  d.StencilEnable = 0;
  d.StencilWriteMask = 0xff;
  d.FrontFace.StencilFunc = kCmpEqual;
  d.FrontFace.StencilPassOp = kOpReplace;
  CHECK(depthStencilPlanesUsed(d) == 0);

  // Depth enabled, ALWAYS + ZERO write -> unused
  d = {};
  d.DepthEnable = 1;
  d.DepthWriteMask = 0;
  d.DepthFunc = kCmpAlways;
  CHECK(depthStencilPlanesUsed(d) == 0);

  // Depth enabled, ALWAYS + ALL write -> used
  d.DepthWriteMask = 1;
  CHECK(depthStencilPlanesUsed(d) == kDepthPlane);

  // Depth enabled, LESS + ZERO write -> used (test)
  d.DepthWriteMask = 0;
  d.DepthFunc = kCmpLess;
  CHECK(depthStencilPlanesUsed(d) == kDepthPlane);

  // Depth enabled, NEVER + ZERO write -> used (rejects fragments)
  d.DepthFunc = kCmpNever;
  CHECK(depthStencilPlanesUsed(d) == kDepthPlane);

  // Stencil enabled, ALWAYS + write_mask 0 -> unused
  d = {};
  d.StencilEnable = 1;
  d.StencilWriteMask = 0;
  d.FrontFace.StencilFunc = kCmpAlways;
  d.FrontFace.StencilPassOp = kOpReplace;
  d.BackFace.StencilFunc = kCmpAlways;
  d.BackFace.StencilDepthFailOp = kOpIncrSat;
  CHECK(depthStencilPlanesUsed(d) == 0);

  // Stencil enabled, ALWAYS + write_mask 0xff, only StencilFailOp != KEEP -> unused (ALWAYS never fails)
  d = {};
  d.StencilEnable = 1;
  d.StencilWriteMask = 0xff;
  d.FrontFace.StencilFunc = kCmpAlways;
  d.FrontFace.StencilFailOp = kOpReplace;
  d.BackFace.StencilFunc = kCmpAlways;
  d.BackFace.StencilFailOp = kOpReplace;
  CHECK(depthStencilPlanesUsed(d) == 0);

  // Stencil enabled, FrontFace test only -> used
  d = {};
  d.StencilEnable = 1;
  d.StencilWriteMask = 0;
  d.FrontFace.StencilFunc = kCmpEqual;
  CHECK(depthStencilPlanesUsed(d) == kStencilPlane);

  // Stencil enabled, BackFace pass write only -> used
  d = {};
  d.StencilEnable = 1;
  d.StencilWriteMask = 0xff;
  d.BackFace.StencilPassOp = kOpReplace;
  CHECK(depthStencilPlanesUsed(d) == kStencilPlane);

  // Stencil enabled, FrontFace depth-fail write only -> used
  d = {};
  d.StencilEnable = 1;
  d.StencilWriteMask = 0xff;
  d.FrontFace.StencilDepthFailOp = kOpIncrSat;
  CHECK(depthStencilPlanesUsed(d) == kStencilPlane);

  // Both depth and stencil used
  d.DepthEnable = 1;
  d.DepthFunc = kCmpLess;
  CHECK(depthStencilPlanesUsed(d) == (kDepthPlane | kStencilPlane));
}

void
testColorStoreOverwrittenByClear() {
  FakeView v1{}, v2{};
  CHECK(!colorStoreOverwrittenByClear(nullptr, true, 0, 100, 100, 0, &v1, 0, 100, 100, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, false, 0, 100, 100, 0, &v1, 0, 100, 100, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 0, &v2, 0, 100, 100, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, true, 1, 100, 100, 0, &v1, 0, 100, 100, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 0, &v1, 0, 50, 100, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 0, &v1, 0, 100, 50, 0));
  CHECK(!colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 6, &v1, 0, 100, 100, 1));
  CHECK(colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 0, &v1, 0, 100, 100, 0));
  CHECK(colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 0, &v1, 0, 100, 100, 1));
  CHECK(colorStoreOverwrittenByClear(&v1, true, 0, 100, 100, 1, &v1, 0, 100, 100, 6));
  CHECK(colorStoreOverwrittenByClear(&v1, true, 2, 100, 100, 1, &v1, 2, 200, 200, 1));
}

} // namespace

int
main(int argc, char **argv) {
  bool on = argc > 1 && std::strcmp(argv[1], "on") == 0;
  if (argc < 2 || (!on && std::strcmp(argv[1], "off") != 0)) {
    std::printf("usage: %s on|off\n", argv[0]);
    return 2;
  }
  g_stats = on;

  testDepthStencilPlanesUsed();
  testColorStoreOverwrittenByClear();

  CHECK(g_encode != nullptr);
  if (!g_encode)
    return 1;

  // 1000x1000 = 1,000,000 pixels: 4 B/px color = 4.0 MB, 4 B/px depth = 4.0 MB, 1 B/px stencil = 1.0 MB.
  constexpr uint32_t W = 1000, H = 1000;
  FakeView c1{4, 0, 0, 1}, c2{4, 0, 0, 1}, ds{0, 4, 1, 1};
  FakeView msaa_c{4, 0, 0, 4}, resolved_c{4, 0, 0, 1};

  // --- Test 1: issue #389 acceptance scenario (3 passes)
  // Pass 1: draw with depth ON, stencil OFF (color c1 + ds)
  // Pass 2: draw with depth OFF, stencil OFF (color c2 + ds)
  // Pass 3: clear of colour target c2
  {
    FakeDepthStencilDesc depth_on{};
    depth_on.DepthEnable = 1;
    depth_on.DepthWriteMask = 1;
    depth_on.DepthFunc = kCmpLess;
    FakeDepthStencilDesc ds_off{};

    std::vector<FakeEncoder> chunk = {
        makeRender(W, H, &c1, &ds, depthStencilPlanesUsed(depth_on), 0, 3),
        makeRender(W, H, &c2, &ds, depthStencilPlanesUsed(ds_off), 0, 2),
        makeClearColor(W, H, &c2),
    };
    EncodeCounters enc;
    CHECK(enc.on == on);
    flushChunk(chunk, enc);

    std::string line = g_encode(2000.0, 1);
    std::printf("RESULT ENCODE(3-pass, %s) %s\n", argv[1], line.c_str());
    CHECK(line.rfind("draws=", 0) == 0);
    CHECK(line.find(" d24slope=") < line.find(" deadstoreMB="));
    CHECK(line.find(" deadstoreMB=") < line.find(" unusedMB="));
    CHECK(line.find(" unusedMB=") < line.find(" passes="));

    // Existing ENCODE fields stay unchanged
    CHECK(field(line, "draws") == (on ? "5.0" : "0.0"));
    CHECK(field(line, "enc") == (on ? "render:2.0,clear:1.0" : "none"));
    CHECK(field(line, "perchunk") == (on ? "3.0/3" : "0.0/0"));
    CHECK(field(line, "loadMB") == (on ? "color:8.0,depth:8.0,stencil:2.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "storeMB") == (on ? "color:12.0,depth:8.0,stencil:2.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "d24bias") == "0.0");
    CHECK(field(line, "d24slope") == "0.0");

    // New #389 fields:
    // - deadstoreMB: pass 2's 4.0 MB store to c2 is overwritten by pass 3
    // - unusedMB: depth 8.0 MB (pass 2 load+store); stencil 4.0 MB (pass 1 + pass 2 load+store)
    // - passes: 2 render passes carry depth, 2 carry stencil
    CHECK(field(line, "deadstoreMB") == (on ? "color:4.0" : "color:0.0"));
    CHECK(field(line, "unusedMB") == (on ? "depth:8.0,stencil:4.0" : "depth:0.0,stencil:0.0"));
    CHECK(field(line, "passes") == (on ? "depth:2.0,stencil:2.0" : "depth:0.0,stencil:0.0"));

    // Drained: next window reads 0.0
    std::string next = g_encode(2000.0, 1);
    CHECK(field(next, "deadstoreMB") == "color:0.0");
    CHECK(field(next, "unusedMB") == "depth:0.0,stencil:0.0");
    CHECK(field(next, "passes") == "depth:0.0,stencil:0.0");
  }

  // --- Test 2: folded colour clear (Render -> Clear -> Render, the refuse=load pair)
  {
    std::vector<FakeEncoder> chunk = {
        makeRender(W, H, &c1, nullptr, 0),
        makeClearColor(W, H, &c1),
        makeRender(W, H, &c1, nullptr, 0),
    };
    EncodeCounters enc;
    flushChunk(chunk, enc);
    std::string line = g_encode(2000.0, 1);
    CHECK(field(line, "enc") == (on ? "render:2.0" : "none"));
    CHECK(field(line, "loadMB") == (on ? "color:4.0,depth:0.0,stencil:0.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "storeMB") == (on ? "color:8.0,depth:0.0,stencil:0.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "refuse") ==
          (on ? "target:0.0,argbuf:0.0,load:1.0,store:0.0,vfence:0.0,dep:1.0,sync:0.0"
              : "target:0.0,argbuf:0.0,load:0.0,store:0.0,vfence:0.0,dep:0.0,sync:0.0"));
    CHECK(field(line, "deadstoreMB") == (on ? "color:4.0" : "color:0.0"));
    CHECK(field(line, "passes") == "depth:0.0,stencil:0.0");
  }

  // --- Test 3: intervening reader prevents dead-store classification
  {
    FakeEncoder reader = makeRender(W, H, &c2, nullptr, 0);
    reader.reads.insert(&c1); // reads c1 as SRV
    std::vector<FakeEncoder> chunk = {
        makeRender(W, H, &c1, nullptr, 0),
        reader,
        makeClearColor(W, H, &c1),
    };
    EncodeCounters enc;
    flushChunk(chunk, enc);
    std::string line = g_encode(2000.0, 1);
    CHECK(field(line, "deadstoreMB") == "color:0.0");
  }

  // --- Test 4: folded depth-stencil clear into a pass that leaves stencil off
  // Stencil has load_action=Clear, store_action=Store -> performs the clear, NOT unused.
  {
    std::vector<FakeEncoder> chunk = {
        makeClearDS(W, H, &ds, 0b11),
        makeRender(W, H, &c1, &ds, kDepthPlane),
    };
    EncodeCounters enc;
    flushChunk(chunk, enc);
    std::string line = g_encode(2000.0, 1);
    CHECK(field(line, "enc") == (on ? "render:1.0" : "none"));
    CHECK(field(line, "loadMB") == (on ? "color:4.0,depth:0.0,stencil:0.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "storeMB") == (on ? "color:4.0,depth:4.0,stencil:1.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "unusedMB") == "depth:0.0,stencil:0.0");
    CHECK(field(line, "passes") == (on ? "depth:1.0,stencil:1.0" : "depth:0.0,stencil:0.0"));
  }

  // --- Test 5: merged render passes union gw2_ds_used and keep deadstoreMB on surviving pass
  // Pass 0 (depth ON, stencil OFF) merges into Pass 1 (depth OFF, stencil OFF), followed by Clear(c1).
  {
    std::vector<FakeEncoder> chunk = {
        makeRender(W, H, &c1, &ds, kDepthPlane),
        makeRender(W, H, &c1, &ds, 0),
        makeClearColor(W, H, &c1),
    };
    EncodeCounters enc;
    flushChunk(chunk, enc);
    std::string line = g_encode(2000.0, 2); // 2 frames in window: per-frame division
    CHECK(field(line, "enc") == (on ? "render:0.5,clear:0.5" : "none"));
    // 1 surviving render pass: depth used (0 unused), stencil unused (load 1 + store 1 = 2 MB / 2 frames = 1.0),
    // deadstoreMB = 4.0 MB / 2 frames = 2.0, passes = 1 / 2 = 0.5
    CHECK(field(line, "deadstoreMB") == (on ? "color:2.0" : "color:0.0"));
    CHECK(field(line, "unusedMB") == (on ? "depth:0.0,stencil:1.0" : "depth:0.0,stencil:0.0"));
    CHECK(field(line, "passes") == (on ? "depth:0.5,stencil:0.5" : "depth:0.0,stencil:0.0"));
  }

  // --- Test 6: MSAA render -> Resolve(msaa_c -> resolved_c) -> Clear(msaa_c)
  // Resolve folds into Render (StoreAndResolve: 16 MB MSAA + 4 MB resolved). Clear(msaa_c) makes
  // only the 16 MB MSAA store dead, not the 4 MB resolved target.
  {
    std::vector<FakeEncoder> chunk = {
        makeRender(W, H, &msaa_c, nullptr, 0),
        makeResolve(&msaa_c, &resolved_c),
        makeClearColor(W, H, &msaa_c),
    };
    EncodeCounters enc;
    flushChunk(chunk, enc);
    std::string line = g_encode(2000.0, 1);
    CHECK(field(line, "enc") == (on ? "render:1.0,clear:1.0" : "none"));
    // storeMB: render stores 16 (MSAA) + 4 (resolved) + clear stores 16 (MSAA) = 36.0
    CHECK(field(line, "storeMB") == (on ? "color:36.0,depth:0.0,stencil:0.0" : "color:0.0,depth:0.0,stencil:0.0"));
    CHECK(field(line, "deadstoreMB") == (on ? "color:16.0" : "color:0.0"));
  }

  // --- Test 7: folded clear at a different colour slot (slot 1 in r0, slot 0 in r1) + partial layer clear ignored
  {
    FakeEncoder r0 = makeRender(W, H, &c1, nullptr, 0);
    r0.render_target_count = 2;
    r0.colors[1].attachment = FakeViewRef{&c2};
    r0.reads.insert(&c2);
    r0.writes.insert(&c2);

    std::vector<FakeEncoder> chunk1 = {
        r0,
        makeClearColor(W, H, &c2),
        makeRender(W, H, &c2, nullptr, 0),
    };
    EncodeCounters enc;
    flushChunk(chunk1, enc);
    std::string line = g_encode(2000.0, 1);
    CHECK(field(line, "deadstoreMB") == (on ? "color:4.0" : "color:0.0"));

    // Partial array clear: render writes 6 layers, clear only clears 1 layer -> not a full-target clear
    std::vector<FakeEncoder> chunk2 = {
        makeRender(W, H, &c1, nullptr, 0, 6),
        makeClearColor(W, H, &c1, 1),
    };
    flushChunk(chunk2, enc);
    line = g_encode(2000.0, 1);
    CHECK(field(line, "deadstoreMB") == "color:0.0");
  }

  std::printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
