#pragma once

#include "dxmt_gw2_ds.hpp"
#include "Metal.hpp"
#include <algorithm>
#include <atomic>

namespace dxmt {
class MTLCompiledGraphicsPipeline;

namespace gw2 {

struct DsPsoPatch {
  DsPsoPatch *next{};
  wmtcmd_render_setpso *bind{};
  MTLCompiledGraphicsPipeline *variant{};
  MTLCompiledGraphicsPipeline *depth_only{};
};
static_assert(sizeof(DsPsoPatch) <= 32);

struct DsStatePatch {
  DsStatePatch *next{};
  wmtcmd_render_setdsso *state{};
  obj_handle_t no_ds{};
  obj_handle_t no_stencil{};
};
static_assert(sizeof(DsStatePatch) <= 32);

using DsResolveFn = bool (*)(MTLCompiledGraphicsPipeline *, bool depth_only, obj_handle_t &pso, bool &resident);

template <typename Result, typename Pipeline = MTLCompiledGraphicsPipeline>
bool
resolveDS(MTLCompiledGraphicsPipeline *raw, bool depth_only, obj_handle_t &pso, bool &resident) {
  auto *pipeline = static_cast<Pipeline *>(raw);
  Result alt{};
  if (depth_only) {
    if (!pipeline->TryGetPipeline(&alt))
      return false;
  } else {
    pipeline->GetPipeline(&alt);
  }
  pso = alt.PipelineState;
  resident = alt.Resident;
  return pso != 0;
}

struct DsPass {
  DsPsoPatch *pso_patches = nullptr;
  DsStatePatch *state_patches = nullptr;
  DsResolveFn resolve = nullptr;
  bool track = false;
  bool enabled = false;
  bool stencil = false;
  bool dsv_full = false;
  bool state_seen = false;
  bool pipeline_seen = false;
  bool variants = true;
  bool color = false;

  void
  begin(DsPolicy policy, bool has_dsv, bool dsv_covers_target, unsigned colors, unsigned planes) {
    track = policy.track;
    enabled = policy.elide && has_dsv && planes;
    stencil = policy.stencil && has_dsv && planes == (kDepthPlane | kStencilPlane);
    dsv_full = has_dsv && dsv_covers_target;
    color = colors != 0;
  }

  void
  merge(DsPass &earlier) {
    enabled &= earlier.enabled;
    stencil &= earlier.stencil;
    dsv_full &= earlier.dsv_full;
    variants &= earlier.variants;
    state_seen &= earlier.state_seen;
    pipeline_seen &= earlier.pipeline_seen;
    color &= earlier.color;
    if (!resolve)
      resolve = earlier.resolve;
    if ((enabled || stencil) && earlier.pso_patches) {
      auto *tail = earlier.pso_patches;
      while (tail->next)
        tail = tail->next;
      tail->next = pso_patches;
      pso_patches = earlier.pso_patches;
    }
    if ((enabled || stencil) && earlier.state_patches) {
      auto *tail = earlier.state_patches;
      while (tail->next)
        tail = tail->next;
      tail->next = state_patches;
      state_patches = earlier.state_patches;
    }
  }

  bool
  apply(bool depth_only) {
    if (!pso_patches || !resolve)
      return false;
    for (auto *p = pso_patches; p; p = p->next) {
      auto *pipeline = depth_only ? p->depth_only : p->variant;
      obj_handle_t pso = 0;
      bool resident = false;
      if (!pipeline || !resolve(pipeline, depth_only, pso, resident) || !pso)
        return false;
    }
    for (auto *p = pso_patches; p; p = p->next) {
      auto *pipeline = depth_only ? p->depth_only : p->variant;
      obj_handle_t pso = 0;
      bool resident = false;
      resolve(pipeline, depth_only, pso, resident);
      p->bind->pso = pso;
      WMT::setPacketFlags(*p->bind, resident ? WMT_CMD_RESIDENT : 0);
    }
    for (auto *p = state_patches; p; p = p->next) {
      obj_handle_t replacement = depth_only ? p->no_stencil : p->no_ds;
      if (replacement)
        p->state->dsso = replacement;
    }
    return true;
  }
};

template <typename Encoder, typename State>
void
recordDS(Encoder &enc, State *state, wmtcmd_render_setdsso &cmd) {
  auto render = enc.currentRenderEncoder();
  auto &pass = render->gw2_ds;
  if (!pass.track)
    return;
  uint8_t used = state->Gw2PlanesUsed();
  render->gw2_ds_used |= used;
  if (!pass.enabled && !pass.stencil)
    return;
  pass.state_seen = true;
  if (pass.stencil && (used & kStencilPlane))
    pass.stencil = false;
  obj_handle_t no_ds = 0;
  obj_handle_t no_stencil = 0;
  if (pass.enabled && pass.color && !render->gw2_ds_used) {
    no_ds = state->GetDepthStencilState(0);
    pass.variants &= no_ds != 0;
  }
  if (pass.stencil && state->Gw2StencilEnabled()) {
    no_stencil = state->GetDepthStencilState(1);
    if (!no_stencil)
      pass.stencil = false;
  }
  if ((no_ds && no_ds != cmd.dsso) || (no_stencil && no_stencil != cmd.dsso)) {
    auto *p = enc.template allocate<DsStatePatch>();
    p->state = &cmd;
    p->no_ds = no_ds;
    p->no_stencil = no_stencil;
    p->next = pass.state_patches;
    pass.state_patches = p;
  }
}

template <typename Render, typename Clear>
void
markDeadDsByClear(Render &render, const Clear &clear) {
  if (!clear.clear_dsv)
    return;
  uint8_t mask = overwrittenDS(render, clear);
  if (clear.gw2_last_read_encoder > render.id)
    mask &= uint8_t(~render.dsv_readonly_flags);
  render.gw2_dead_ds |= mask;
}

template <typename Render>
void
markDeadDsByRender(Render &r0, const Render &r1) {
  uint32_t r0_layers = r0.render_target_array_length ? r0.render_target_array_length : 1u;
  uint32_t r1_layers = r1.render_target_array_length ? r1.render_target_array_length : 1u;
  if (!r1.gw2_ds.dsv_full || r1.render_target_width < r0.render_target_width ||
      r1.render_target_height < r0.render_target_height || r1_layers < r0_layers)
    return;
  auto check = [&](const auto &p0, const auto &p1, uint64_t last_read, uint8_t bit) {
    if (!p0.attachment || p0.attachment.ptr() != p1.attachment.ptr() || p1.load_action != WMTLoadActionClear)
      return;
    if ((r0.dsv_readonly_flags & bit) && last_read > r0.id)
      return;
    r0.gw2_dead_ds |= bit;
  };
  check(r0.depth, r1.depth, r1.gw2_clear_depth_last_read, kDepthPlane);
  check(r0.stencil, r1.stencil, r1.gw2_clear_stencil_last_read, kStencilPlane);
}

template <typename Render>
bool
finishDS(Render &r, EncodeCounters &stats) {
  auto &pass = r.gw2_ds;
  if (!pass.enabled && !pass.stencil)
    return false;
  uint8_t dead = r.gw2_dead_ds;
  auto &d = r.depth;
  auto &s = r.stencil;
  uint8_t stored = (d.store_action == WMTStoreActionStore ? kDepthPlane : 0) |
                   (s.store_action == WMTStoreActionStore ? kStencilPlane : 0);
  uint8_t preserve = r.dsv_readonly_flags & ~dead;
  if ((preserve & kDepthPlane) && d.store_action == WMTStoreActionDontCare)
    d.store_action = WMTStoreActionStore;
  if ((preserve & kStencilPlane) && s.store_action == WMTStoreActionDontCare)
    s.store_action = WMTStoreActionStore;
  uint8_t folded = (d.load_action == WMTLoadActionClear ? kDepthPlane : 0) |
                   (s.load_action == WMTLoadActionClear ? kStencilPlane : 0);
  bool seen = pass.state_seen && pass.pipeline_seen;
  auto plan = planDS(pass.enabled && seen, r.dsv_planar_flags, r.gw2_ds_used, folded, dead,
                     pass.color, pass.variants && pass.pso_patches, pass.stencil && seen && pass.pso_patches);
  bool depth_only = plan.omit == kStencilPlane;
  if (plan.omit && !pass.apply(depth_only)) {
    if (depth_only && stats.on)
      stats.no_stencil_fallback++;
    plan.omit = 0;
    if (pass.enabled && seen)
      plan.discard = uint8_t(r.dsv_planar_flags & dead & ~(r.gw2_ds_used | folded));
  }
  if (!plan.omit && !plan.discard)
    return false;
  if (stats.on)
    stats.elided_passes++;
  if (stats.on && depth_only && plan.omit)
    stats.no_stencil_passes++;
  auto change = [&](auto &plane, uint8_t bit, Aspect aspect) {
    if (!plane.attachment || !((plan.omit | plan.discard) & bit))
      return;
    if (stats.on) {
      auto bytes = uint64_t(r.render_target_width) * r.render_target_height *
                   std::max<unsigned>(1, r.render_target_array_length) * gw2PixelBytes(plane.attachment.ptr(), aspect);
      stats.elided_bytes[(unsigned)aspect] += bytes * ((plane.load_action == WMTLoadActionLoad) + bool(stored & bit));
    }
    if (plan.omit & bit)
      plane.attachment = {};
    else {
      plane.load_action = WMTLoadActionDontCare;
      plane.store_action = WMTStoreActionDontCare;
    }
  };
  change(d, kDepthPlane, Aspect::Depth);
  change(s, kStencilPlane, Aspect::Stencil);
  return true;
}

}
}
