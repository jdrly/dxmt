// gw2-test: pure
// gw2-build: clang++ -std=c++20 -DGW2_TEST_REAL_ENV -Wall -Wextra -Itests/gw2/shim -Isrc/dxmt -Isrc/winemetal tests/gw2/elide_ds_test.cpp src/dxmt/dxmt_gw2_cmds.cpp src/dxmt/dxmt_gw2_switches.cpp -o $OUT
// gw2-run: env -u DXMT_ELIDE_UNUSED_DS -u DXMT_ELIDE_UNUSED_STENCIL "$OUT" 00
// gw2-run: DXMT_ELIDE_UNUSED_DS=0 DXMT_ELIDE_UNUSED_STENCIL=1 "$OUT" 01
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=0 "$OUT" 10
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=1 "$OUT" 11

#include "dxmt_gw2_ds_encode.hpp"
#include <cassert>
#include <memory>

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
struct Encoder { Kind type; };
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
  bool TryGetPipeline(Result *out) {
    *out = {31, true};
    return ready;
  }
  void GetPipeline(Result *) { std::abort(); }
};
struct Render : Encoder {
  DsPass gw2_ds;
  Plane depth, stencil;
  uint8_t dsv_planar_flags = 3, gw2_ds_used = 0, dsv_readonly_flags = 0;
  unsigned render_target_width = 1000, render_target_height = 1000, render_target_array_length = 1;
  struct { unsigned raster_sample_count = 1; } tile_barrier_pso_key;
  struct { bool resolve_attachment = false; } colors[1];
};
struct TestContext {
  Render &render;
  Render *currentRenderEncoder() { return &render; }
  template <typename T> T *allocate() { std::abort(); }
};
struct State {
  bool stencil;
  bool Gw2StencilEnabled() { return stencil; }
  uint8_t Gw2PlanesUsed() { return kDepthPlane; }
  obj_handle_t GetDepthStencilState(unsigned) { std::abort(); }
};
struct ClearEncoderData : Encoder {
  ViewRef attachment;
  unsigned clear_dsv = 3, width = 1000, height = 1000, array_length = 1;
};
}

using namespace dxmt;
using namespace dxmt::gw2;

int main(int argc, char **argv) {
  assert(argc == 2);
  bool on = argv[1][0] == '1';
  assert(elideUnusedDS() == on);
  bool stencil = argv[1][1] == '1';
  assert(elideUnusedStencil() == stencil);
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
    DsPatch state{.state = &ds, .replacement = 22};
    DsPatch patch{.next = &state, .bind = &cmd, .resolve = [](DsPatch &p, bool depth_only) {
      assert(!depth_only);
      p.replacement = 21;
      p.resident = true;
      return true;
    }};
    Render base{};
    base.type = Kind::Render;
    base.depth.attachment = base.stencil.attachment = view;
    base.gw2_ds = {.patches = &patch, .track = policy.track, .enabled = policy.elide, .matching = true,
                   .state_seen = true, .pipeline_seen = true, .color = true};
    ClearEncoderData clear{{Kind::Clear}, view};
    Encoder read{Kind::Read};
    Encoder *next[] = {&read, &clear};
    auto end = next + 2;
    EncodeCounters counts;
    auto r = base;
    r.gw2_ds.begin(policy, true, 1, 3);
    assert(finishDS(r, end, end, counts) == on);
    assert(bool(r.depth.attachment) == !on && bool(r.stencil.attachment) == !on);
    assert(cmd.pso == (on ? 21 : 11) && ds.dsso == (on ? 22 : 12));
    assert(cmd.reserved[0] == (on ? WMT_CMD_RESIDENT : 0));
    if (on) noDsPipelineBuilt();
    counts.publishChunk();
    auto line = encode(2000, 1);
    assert(line.find(on && stats ? "elidedMB=depth:8.0,stencil:2.0 elided_passes=1.0 no_ds_builds=1.0"
                                : "elidedMB=depth:0.0,stencil:0.0 elided_passes=0.0 no_ds_builds=0.0") != std::string::npos);
    if (stencil) {
      MTLCompiledGraphicsPipeline ready{true}, pending;
      wmtcmd_render_setpso second{};
      second.pso = 41;
      cmd.pso = 11;
      cmd.reserved[0] = 0;
      ds.dsso = 12;
      DsPatch first{.bind = &cmd, .depth_only = &ready, .resolve = resolveDS<Result>};
      DsPatch last{.next = &state, .bind = &second, .depth_only = &pending, .resolve = resolveDS<Result>};
      r = base;
      r.gw2_ds.begin(policy, true, 1, 3);
      r.gw2_ds.patches = &last;
      auto earlier = r.gw2_ds;
      earlier.patches = &first;
      r.gw2_ds.merge(earlier);
      TestContext ctx{r};
      State depth{false};
      recordDS(ctx, &depth, ds);
      auto rejected = r;
      TestContext other{rejected};
      State enabled{true};
      recordDS(other, &enabled, ds);
      assert(!finishDS(rejected, end, end, counts));
      rejected = r;
      rejected.stencil.load_action = WMTLoadActionClear;
      assert(!finishDS(rejected, end, end, counts));
      rejected = r;
      rejected.gw2_ds_used |= outputPlanes("SV_StencilRef");
      assert(!finishDS(rejected, end, end, counts));
      assert(!finishDS(r, end, end, counts));
      assert(cmd.pso == 11 && !cmd.reserved[0] && second.pso == 41 && ds.dsso == 12);
      assert(r.stencil.attachment && r.stencil.store_action == WMTStoreActionStore);
      pending.ready = true;
      noStencilPipelineBuilt();
      r.depth.load_action = WMTLoadActionClear;
      assert(finishDS(r, end, end, counts));
      assert(cmd.pso == 31 && cmd.reserved[0] == WMT_CMD_RESIDENT && second.pso == 31 && ds.dsso == 12);
      assert(r.depth.attachment && r.depth.load_action == WMTLoadActionClear && !r.stencil.attachment);
      counts.publishChunk();
      line = encode(2000, 1);
      assert(line.find(stats ? "elidedMB=depth:0.0,stencil:2.0 elided_passes=1.0" : "elided_passes=0.0") != std::string::npos);
      assert(line.find(stats ? "no_stencil_passes=1.0 no_stencil_builds=1.0 no_stencil_fallback=1.0"
                             : "no_stencil_passes=0.0 no_stencil_builds=0.0 no_stencil_fallback=0.0") != std::string::npos);
    }
    if (!on) continue;
    for (unsigned readonly : {0, 3}) {
      r = base;
      r.dsv_readonly_flags = readonly;
      r.depth.store_action = r.stencil.store_action = WMTStoreActionDontCare;
      EncodeCounters saved;
      assert(finishDS(r, next, end, saved));
      assert(saved.elided_bytes[(unsigned)Aspect::Depth] == (stats ? 4000000 : 0));
      assert(saved.elided_bytes[(unsigned)Aspect::Stencil] == (stats ? 1000000 : 0));
    }
    for (auto plane : {kDepthPlane, kStencilPlane}) {
      r = base;
      r.gw2_ds_used = plane;
      assert(!finishDS(r, end, end, counts));
      assert(r.depth.attachment && r.stencil.attachment);
      auto &live = plane == kDepthPlane ? r.depth : r.stencil;
      auto &dead = plane == kDepthPlane ? r.stencil : r.depth;
      dead.store_action = WMTStoreActionDontCare;
      assert(!finishDS(r, next, end, counts));
      assert(dead.store_action == WMTStoreActionDontCare);
      r.dsv_readonly_flags = 3 ^ plane;
      assert(!finishDS(r, next, end, counts));
      assert(dead.store_action == WMTStoreActionStore);
      clear.width--;
      assert(!finishDS(r, next + 1, end, counts));
      clear.width++;
      assert(finishDS(r, next + 1, end, counts));
      assert(dead.load_action == WMTLoadActionDontCare && dead.store_action == WMTStoreActionDontCare);
      assert(live.load_action == WMTLoadActionLoad && live.store_action == WMTStoreActionStore);
    }
    Render folded = base;
    folded.stencil.load_action = WMTLoadActionClear;
    Encoder *later[] = {&folded};
    r = base;
    r.gw2_ds_used = kDepthPlane;
    assert(finishDS(r, later, later + 1, counts));
    assert(r.stencil.load_action == WMTLoadActionDontCare && r.depth.load_action == WMTLoadActionLoad);
    for (int i = 0; i < 6; ++i) {
      r = base;
      if (i == 0) r.depth.load_action = WMTLoadActionClear;
      if (i == 1) r.tile_barrier_pso_key.raster_sample_count = 4;
      if (i == 2) r.colors[0].resolve_attachment = true;
      if (i == 3) r.gw2_ds.matching = false;
      if (i == 4) r.gw2_ds.state_seen = false;
      if (i == 5) { DsPass deferred{}; r.gw2_ds.merge(deferred); }
      assert(!finishDS(r, end, end, counts));
    }
    cmd.pso = 11;
    ds.dsso = 12;
    DsPatch fail{.bind = &cmd, .resolve = [](DsPatch &, bool) { return false; }};
    DsPass earlier{.patches = &fail, .enabled = true, .matching = true, .state_seen = true, .pipeline_seen = true, .color = true};
    r = base;
    r.gw2_ds.merge(earlier);
    assert(!finishDS(r, end, end, counts));
    assert(cmd.pso == 11 && ds.dsso == 12 && r.depth.attachment && r.stencil.attachment);
  }
}
