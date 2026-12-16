// gw2-test: pure
// gw2-build: clang++ -std=c++20 -DGW2_TEST_REAL_ENV -Wall -Wextra -Itests/gw2/shim -Isrc/dxmt -Isrc/winemetal tests/gw2/elide_ds_test.cpp src/dxmt/dxmt_gw2_cmds.cpp src/dxmt/dxmt_gw2_switches.cpp -o $OUT
// gw2-run: env -u DXMT_ELIDE_UNUSED_DS -u DXMT_ELIDE_UNUSED_STENCIL "$OUT" 00
// gw2-run: DXMT_ELIDE_UNUSED_DS=0 DXMT_ELIDE_UNUSED_STENCIL=1 "$OUT" 01
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=0 "$OUT" 10
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=1 "$OUT" 11

#include "dxmt_gw2_ds_encode.hpp"
#include <atomic>
#include <cassert>
#include <memory>
#include <thread>
#include <vector>

namespace dxmt::gw2 {
static bool stats;
static SectionFn encode;
bool statsEnabled() { return stats; }
void registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "ENCODE")
    encode = fn;
}
}

namespace dxmt {
using namespace gw2;
enum class Kind { Render, Clear, Null, Read };
struct Encoder { Kind type; uint64_t id = 10; };
struct View {};
struct ViewRef : std::shared_ptr<View> { using std::shared_ptr<View>::shared_ptr; View *ptr() const { return get(); } };
uint64_t gw2PixelBytes(View *, Aspect a) { return a == Aspect::Depth ? 4 : 1; }
struct Plane {
  ViewRef attachment;
  WMTLoadAction load_action = WMTLoadActionLoad;
  WMTStoreAction store_action = WMTStoreActionStore;
};
struct Result { obj_handle_t PipelineState; bool Resident; };
class MTLCompiledGraphicsPipeline {
public:
  bool ready = false;
  obj_handle_t handle = 31;
  bool resident = true;
  bool TryGetPipeline(Result *out) {
    *out = {handle, resident};
    return ready;
  }
  void GetPipeline(Result *out) { *out = {handle, resident}; }
};
struct Render : Encoder {
  DsPass gw2_ds;
  Plane depth, stencil;
  uint8_t dsv_planar_flags = 3, gw2_ds_used = 0, gw2_dead_ds = 0, dsv_readonly_flags = 0;
  unsigned render_target_width = 1000, render_target_height = 1000, render_target_array_length = 1;
  uint64_t gw2_clear_depth_last_read = ~0ull, gw2_clear_stencil_last_read = ~0ull;
};
struct TestContext {
  Render &render;
  std::vector<std::unique_ptr<DsStatePatch>> state_allocs{};
  Render *currentRenderEncoder() { return &render; }
  template <typename T> T *allocate() {
    static_assert(std::is_same_v<T, DsStatePatch>);
    state_allocs.push_back(std::make_unique<DsStatePatch>());
    return state_allocs.back().get();
  }
};
struct State {
  bool stencil_enable = false;
  uint8_t planes_used = kDepthPlane;
  obj_handle_t dsso0 = 22;
  obj_handle_t dsso1 = 23;
  bool Gw2StencilEnabled() const { return stencil_enable; }
  uint8_t Gw2PlanesUsed() const { return planes_used; }
  obj_handle_t GetDepthStencilState(unsigned flags) const {
    return flags == 0 ? dsso0 : flags == 1 ? dsso1 : 12;
  }
};
struct ClearEncoderData : Encoder {
  ViewRef attachment;
  unsigned clear_dsv = 3, width = 1000, height = 1000, array_length = 1;
  uint64_t gw2_last_read_encoder = 10;
};
}

using namespace dxmt;
using namespace dxmt::gw2;

static void
testAtomicVariantCache() {
  std::atomic<MTLCompiledGraphicsPipeline *> slot{nullptr};
  MTLCompiledGraphicsPipeline variant{true, 99, true};
  std::atomic<int> creates{0};
  auto fetch = [&] {
    return cachedDsVariant(slot, [&] {
      creates.fetch_add(1, std::memory_order_relaxed);
      return &variant;
    });
  };
  assert(fetch() == &variant);
  assert(creates.load() == 1);
  for (int i = 0; i < 64; ++i)
    assert(fetch() == &variant);
  assert(creates.load() == 1);

  // Concurrent first bind always returns the same variant pointer.
  std::atomic<MTLCompiledGraphicsPipeline *> race_slot{nullptr};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&] {
      while (!go.load(std::memory_order_acquire)) {}
      for (int k = 0; k < 32; ++k)
        assert(cachedDsVariant(race_slot, [&] { return &variant; }) == &variant);
    });
  }
  go.store(true, std::memory_order_release);
  for (auto &t : threads)
    t.join();
  assert(race_slot.load(std::memory_order_acquire) == &variant);
}

int main(int argc, char **argv) {
  assert(argc == 2);
  bool on = argv[1][0] == '1';
  assert(elideUnusedDS() == on);
  bool stencil = argv[1][1] == '1';
  assert(elideUnusedStencil() == stencil);

  testAtomicVariantCache();
  static_assert(sizeof(DsPsoPatch) <= 32);
  static_assert(sizeof(DsStatePatch) <= 32);

  struct Shader { uint8_t gw2_exports; } ps{outputPlanes("SV_StencilRef")};
  struct Draw { Shader *PixelShader; bool GeometryShader, SOLayout; };
  assert(drawPlanes(Draw{&ps, false, false}) == kStencilPlane);
  ps.gw2_exports = outputPlanes("SV_Depth");
  assert(drawPlanes(Draw{&ps, false, false}) == kDepthPlane);
  assert(drawPlanes(Draw{&ps, true, false}) == 3);
  assert(drawPlanes(Draw{&ps, false, true}) == 3);
  struct Key { WMTPixelFormat DepthStencilFormat; int color; };
  auto key = withoutDS(Key{WMTPixelFormatDepth32Float_Stencil8, 42}, WMTPixelFormatInvalid);
  assert(key.DepthStencilFormat == WMTPixelFormatInvalid && key.color == 42);

  // planDS: MSAA, color resolves, mismatched RTV/DSV are allowed; used == 0 prefers full DS when enabled,
  // falls back to stencil-only when full DS is disabled/ineligible (no color target or folded depth clear).
  assert(planDS(true, 3, 0, 0, 0, true, true, true).omit == 3);
  assert(planDS(false, 3, 0, 0, 0, true, false, true).omit == kStencilPlane);
  assert(planDS(true, 3, 0, 0, 0, false, true, true).omit == kStencilPlane);
  assert(planDS(true, 3, 0, kDepthPlane, 0, true, true, true).omit == kStencilPlane);
  assert(planDS(true, 3, kDepthPlane, 0, 0, true, true, true).omit == kStencilPlane);
  assert(planDS(true, 3, kStencilPlane, 0, 0, true, true, true).omit == 0);

  for (bool measuring : {false, true}) {
    stats = measuring;
    auto policy = DsPolicy::make(stats, on, true, true, stencil);
    assert(policy.track == (stats || on || stencil));
    assert(!DsPolicy::make(stats, on, true, false, true).stencil);
    assert(!DsPolicy::make(stats, on, false, true, true).stencil);
    assert(!DsPolicy::make(stats, true, true, false).elide);
    assert(!DsPolicy::make(stats, true, false, true).elide);

    ViewRef view(new View);
    wmtcmd_render_setpso cmd{};
    cmd.pso = 11;
    wmtcmd_render_setdsso ds{};
    ds.dsso = 12;
    MTLCompiledGraphicsPipeline no_ds_pso{true, 21, true};
    MTLCompiledGraphicsPipeline no_stencil_pso{true, 31, true};
    DsStatePatch state_patch{.state = &ds, .no_ds = 22, .no_stencil = 0};
    DsPsoPatch pso_patch{.bind = &cmd, .variant = &no_ds_pso, .depth_only = &no_stencil_pso};

    Render base{};
    base.type = Kind::Render;
    base.depth.attachment = base.stencil.attachment = view;
    base.gw2_ds = {.pso_patches = &pso_patch, .state_patches = &state_patch,
                   .resolve = resolveDS<Result>, .track = policy.track, .enabled = policy.elide,
                   .stencil = policy.stencil, .dsv_full = true, .state_seen = true,
                   .pipeline_seen = true, .color = true};
    ClearEncoderData clear{{Kind::Clear}, view};

    EncodeCounters counts;
    auto r = base;
    r.gw2_ds.begin(policy, true, true, 1, 3);
    bool acted = finishDS(r, counts);
    assert(acted == (on || stencil));
    if (on) {
      assert(!r.depth.attachment && !r.stencil.attachment);
      assert(cmd.pso == 21 && ds.dsso == 22 && cmd.reserved[0] == WMT_CMD_RESIDENT);
      noDsPipelineBuilt();
    } else if (stencil) {
      // DXMT_ELIDE_UNUSED_DS=0, DXMT_ELIDE_UNUSED_STENCIL=1 with used == 0 elides stencil!
      assert(r.depth.attachment && !r.stencil.attachment);
      assert(cmd.pso == 31 && ds.dsso == 12 && cmd.reserved[0] == WMT_CMD_RESIDENT);
    } else {
      assert(r.depth.attachment && r.stencil.attachment);
      assert(cmd.pso == 11 && ds.dsso == 12 && cmd.reserved[0] == 0);
    }
    counts.publishChunk();
    auto line = encode(2000, 1);
    if (on) {
      assert(line.find(stats ? "elidedMB=depth:8.0,stencil:2.0 elided_passes=1.0 no_ds_builds=1.0"
                             : "elidedMB=depth:0.0,stencil:0.0 elided_passes=0.0 no_ds_builds=0.0") != std::string::npos);
    }

    if (stencil) {
      MTLCompiledGraphicsPipeline ready{true, 31, true}, pending{false, 31, true};
      wmtcmd_render_setpso second{};
      second.pso = 41;
      cmd.pso = 11;
      cmd.reserved[0] = 0;
      ds.dsso = 12;
      DsPsoPatch first{.bind = &cmd, .depth_only = &ready};
      DsPsoPatch last{.bind = &second, .depth_only = &pending};
      r = base;
      r.gw2_ds.begin(policy, true, false /* mismatched RTV/DSV size still allowed! */, 1, 3);
      r.gw2_ds.pso_patches = &last;
      r.gw2_ds.state_patches = nullptr;
      auto earlier = r.gw2_ds;
      earlier.pso_patches = &first;
      r.gw2_ds.merge(earlier);
      TestContext ctx{r};
      // Depth-only state with StencilEnable=FALSE: zero DsStatePatch allocated.
      State depth_plain{false, kDepthPlane, 22, 12};
      recordDS(ctx, &depth_plain, ds);
      assert(ctx.state_allocs.empty());

      // No-op StencilEnable=TRUE (Gw2PlanesUsed() == kDepthPlane): allowed and patches dsso -> GetDepthStencilState(1)!
      wmtcmd_render_setdsso noop_ds{};
      noop_ds.dsso = 12;
      State noop_stencil{true, kDepthPlane, 22, 23};
      recordDS(ctx, &noop_stencil, noop_ds);
      assert(ctx.state_allocs.size() == 1);
      assert(r.gw2_ds.stencil);

      // Real stencil usage rejects stencil elision.
      auto rejected = r;
      TestContext other{rejected};
      State real_stencil{true, kDepthPlane | kStencilPlane, 22, 23};
      recordDS(other, &real_stencil, ds);
      assert(!finishDS(rejected, counts));

      rejected = r;
      rejected.stencil.load_action = WMTLoadActionClear;
      assert(!finishDS(rejected, counts));

      rejected = r;
      rejected.gw2_ds_used |= outputPlanes("SV_StencilRef");
      assert(!finishDS(rejected, counts));

      // Pending PSO causes whole-pass fallback without mutating commands.
      assert(!finishDS(r, counts));
      assert(cmd.pso == 11 && !cmd.reserved[0] && second.pso == 41 && ds.dsso == 12 && noop_ds.dsso == 12);
      assert(r.stencil.attachment && r.stencil.store_action == WMTStoreActionStore);

      // Once ready, stencil is omitted and no-op StencilEnable=TRUE dsso is patched to 23.
      pending.ready = true;
      noStencilPipelineBuilt();
      r.depth.load_action = WMTLoadActionClear;
      assert(finishDS(r, counts));
      assert(cmd.pso == 31 && cmd.reserved[0] == WMT_CMD_RESIDENT && second.pso == 31);
      assert(ds.dsso == 12 && noop_ds.dsso == 23);
      assert(r.depth.attachment && r.depth.load_action == WMTLoadActionClear && !r.stencil.attachment);
      counts.publishChunk();
      line = encode(2000, 1);
      assert(line.find(stats ? "elidedMB=depth:0.0,stencil:2.0 elided_passes=1.0" : "elided_passes=0.0") != std::string::npos);
      assert(line.find(stats ? "no_stencil_passes=1.0 no_stencil_builds=1.0 no_stencil_fallback=1.0"
                             : "no_stencil_passes=0.0 no_stencil_builds=0.0 no_stencil_fallback=0.0") != std::string::npos);

      // Large pass (>64 PSO binds, e.g. GW2 depth pass): zero-allocation double-walk rolls back cleanly if any PSO is pending.
      constexpr size_t kLargeBinds = 96;
      std::vector<wmtcmd_render_setpso> large_cmds(kLargeBinds);
      std::vector<DsPsoPatch> large_patches(kLargeBinds);
      MTLCompiledGraphicsPipeline tail_pending{false, 31, true};
      for (size_t k = 0; k < kLargeBinds; ++k) {
        large_cmds[k].pso = 11;
        large_cmds[k].reserved[0] = 0;
        large_patches[k].bind = &large_cmds[k];
        large_patches[k].depth_only = (k + 1 == kLargeBinds) ? &tail_pending : &ready;
        large_patches[k].next = (k + 1 < kLargeBinds) ? &large_patches[k + 1] : nullptr;
      }
      r = base;
      r.gw2_ds.begin(policy, true, true, 1, 3);
      r.gw2_ds.pso_patches = &large_patches[0];
      r.gw2_ds.state_patches = nullptr;
      r.gw2_ds_used = kDepthPlane;
      assert(!finishDS(r, counts));
      for (const auto &c : large_cmds)
        assert(c.pso == 11 && c.reserved[0] == 0);
      tail_pending.ready = true;
      assert(finishDS(r, counts));
      assert(r.depth.attachment && !r.stencil.attachment);
      for (const auto &c : large_cmds)
        assert(c.pso == 31 && c.reserved[0] == WMT_CMD_RESIDENT);
    }

    if (!on) continue;

    // Elided byte accounting when upstream already set WMTStoreActionDontCare.
    for (unsigned readonly : {0u, 3u}) {
      r = base;
      r.dsv_readonly_flags = readonly;
      r.depth.store_action = r.stencil.store_action = WMTStoreActionDontCare;
      EncodeCounters saved;
      assert(finishDS(r, saved));
      assert(saved.elided_bytes[(unsigned)Aspect::Depth] == (stats ? 4000000 : 0));
      assert(saved.elided_bytes[(unsigned)Aspect::Stencil] == (stats ? 1000000 : 0));
    }

    // Multi-encoder dead-clear proof from checkEncoderRelation:
    // 1. Read-only DSV with intervening unrelated encoder + later Clear preserves WMTStoreActionDontCare
    //    and discards unused plane load+store.
    for (auto plane : {kDepthPlane, kStencilPlane}) {
      r = base;
      r.gw2_ds.stencil = false; // test DS dead-clear path directly
      r.gw2_ds_used = plane;
      auto &live = plane == kDepthPlane ? r.depth : r.stencil;
      auto &dead = plane == kDepthPlane ? r.stencil : r.depth;
      assert(!finishDS(r, counts));
      assert(r.depth.attachment && r.stencil.attachment);

      // Writable plane DontCare without dead-clear stays DontCare.
      dead.store_action = WMTStoreActionDontCare;
      assert(!finishDS(r, counts));
      assert(dead.store_action == WMTStoreActionDontCare);

      // Read-only plane DontCare with NO dead-clear proof (e.g., intervening reader) is safely restored to Store.
      r.dsv_readonly_flags = uint8_t(3 ^ plane);
      assert(!finishDS(r, counts));
      assert(dead.store_action == WMTStoreActionStore);

      // Now simulate checkEncoderRelation across an intervening unrelated encoder reaching Clear:
      // Clear sets DontCare and markDeadDsByClear sets gw2_dead_ds.
      dead.store_action = WMTStoreActionDontCare;
      clear.width--;
      markDeadDsByClear(r, clear);
      assert(r.gw2_dead_ds == 0);
      clear.width++;
      markDeadDsByClear(r, clear);
      assert(r.gw2_dead_ds == 3);
      assert(finishDS(r, counts));
      // Read-only DontCare is preserved (never reverted to Store) and unused load is discarded too!
      assert(dead.load_action == WMTLoadActionDontCare && dead.store_action == WMTStoreActionDontCare);
      assert(live.load_action == WMTLoadActionLoad && live.store_action == WMTStoreActionStore);

      // If an intervening encoder (compute SRV, blit CopyResource, resolve, or render SRV/DSV) read the DSV
      // allocation after r (clear.gw2_last_read_encoder > r.id), read-only planes must NOT be marked dead,
      // while writable planes still are, and read-only DontCare is safely restored to Store.
      r = base;
      r.gw2_ds.stencil = false;
      r.gw2_ds_used = plane;
      uint8_t ro_plane = uint8_t(3 ^ plane);
      r.dsv_readonly_flags = ro_plane;
      auto &dead2 = plane == kDepthPlane ? r.stencil : r.depth;
      dead2.store_action = WMTStoreActionDontCare;
      ClearEncoderData clear_after_reader = clear;
      clear_after_reader.gw2_last_read_encoder = r.id + 2; // intervening compute/blit/SRV reader
      markDeadDsByClear(r, clear_after_reader);
      assert((r.gw2_dead_ds & ro_plane) == 0);
      assert((r.gw2_dead_ds & plane) == plane);
      assert(!finishDS(r, counts));
      assert(dead2.store_action == WMTStoreActionStore);
    }

    // Folded clear in a later render pass (with or without intervening unrelated encoders).
    Render folded = base;
    folded.id = 20;
    folded.stencil.load_action = WMTLoadActionClear;
    folded.gw2_clear_stencil_last_read = base.id;
    folded.gw2_ds.dsv_full = false;
    r = base;
    r.gw2_ds.stencil = false;
    r.gw2_ds_used = kDepthPlane;
    r.dsv_readonly_flags = kStencilPlane;
    r.stencil.store_action = WMTStoreActionDontCare;
    markDeadDsByRender(r, folded);
    assert(r.gw2_dead_ds == 0); // partial clear does not prove dead
    folded.gw2_ds.dsv_full = true;
    // Intervening reader before the folded clear blocks read-only plane dead-clear proof.
    folded.gw2_clear_stencil_last_read = r.id + 2;
    markDeadDsByRender(r, folded);
    assert(r.gw2_dead_ds == 0);
    assert(!finishDS(r, counts));
    assert(r.stencil.store_action == WMTStoreActionStore);
    // No intervening reader: folded clear proves read-only plane dead and preserves DontCare + discards load.
    r.stencil.store_action = WMTStoreActionDontCare;
    folded.gw2_clear_stencil_last_read = r.id;
    markDeadDsByRender(r, folded);
    assert(r.gw2_dead_ds == kStencilPlane);
    assert(finishDS(r, counts));
    assert(r.stencil.load_action == WMTLoadActionDontCare && r.stencil.store_action == WMTStoreActionDontCare);
    assert(r.depth.load_action == WMTLoadActionLoad);

    // Clear covering larger DSV than smaller RTV still proves dead.
    r = base;
    r.gw2_ds.stencil = false;
    r.gw2_ds_used = kDepthPlane;
    r.render_target_width = 500;
    r.render_target_height = 500;
    markDeadDsByClear(r, clear);
    assert(r.gw2_dead_ds == 3);
    assert(finishDS(r, counts));
    assert(r.stencil.load_action == WMTLoadActionDontCare && r.stencil.store_action == WMTStoreActionDontCare);

    // Rejection gates that still hold: folded clear on plane, missing state_seen, deferred merge.
    for (int i = 0; i < 3; ++i) {
      r = base;
      r.gw2_ds.stencil = false;
      if (i == 0) r.depth.load_action = WMTLoadActionClear;
      if (i == 1) r.gw2_ds.state_seen = false;
      if (i == 2) { DsPass deferred{}; r.gw2_ds.merge(deferred); }
      assert(!finishDS(r, counts));
    }

    // Failed PSO resolve leaves commands and attachments untouched.
    cmd.pso = 11;
    ds.dsso = 12;
    MTLCompiledGraphicsPipeline bad_pso{true, 0, false};
    DsPsoPatch fail{.bind = &cmd, .variant = &bad_pso};
    DsPass earlier{.pso_patches = &fail, .resolve = resolveDS<Result>, .enabled = true,
                   .state_seen = true, .pipeline_seen = true, .color = true};
    r = base;
    r.gw2_ds.stencil = false;
    r.gw2_ds.merge(earlier);
    assert(!finishDS(r, counts));
    assert(cmd.pso == 11 && ds.dsso == 12 && r.depth.attachment && r.stencil.attachment);
  }
}
