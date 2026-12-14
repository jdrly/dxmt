#pragma once

#include "dxmt_gw2_ds.hpp"
#include "Metal.hpp"

namespace dxmt {
struct ClearEncoderData;
class MTLCompiledGraphicsPipeline;

namespace gw2 {

struct DsPatch {
  DsPatch *next{};
  wmtcmd_render_setdsso *state{};
  obj_handle_t replacement{};
  wmtcmd_render_setpso *bind{};
  MTLCompiledGraphicsPipeline *variant{};
  bool resident{};
  bool (*resolve)(DsPatch &){};
};

struct DsPass {
  DsPatch *patches = nullptr;
  bool track = false;
  bool enabled = false;
  bool matching = false;
  bool state_seen = false;
  bool pipeline_seen = false;
  bool variants = true;
  bool color = false;

  void
  begin(DsPolicy policy, bool targets_match, unsigned colors, unsigned planes) {
    track = policy.track;
    enabled = policy.elide && planes;
    matching = targets_match;
    color = colors != 0;
  }

  void
  merge(DsPass &earlier) {
    enabled &= earlier.enabled;
    variants &= earlier.variants;
    matching &= earlier.matching;
    state_seen &= earlier.state_seen;
    pipeline_seen &= earlier.pipeline_seen;
    color &= earlier.color;
    if (enabled && earlier.patches) {
      auto tail = earlier.patches;
      while (tail->next)
        tail = tail->next;
      tail->next = patches;
      patches = earlier.patches;
    }
  }

  bool
  apply() {
    for (auto p = patches; p; p = p->next)
      if (p->bind && !p->resolve(*p))
        return false;
    for (auto p = patches; p; p = p->next) {
      if (p->bind) {
        p->bind->pso = p->replacement;
        WMT::setPacketFlags(*p->bind, p->resident ? WMT_CMD_RESIDENT : 0);
      } else {
        p->state->dsso = p->replacement;
      }
    }
    return true;
  }
};

template <typename Encoder, typename State>
void
recordDS(Encoder &enc, State *state, wmtcmd_render_setdsso &cmd) {
  auto render = enc.currentRenderEncoder();
  auto &pass = render->gw2_ds;
  if (pass.track)
    render->gw2_ds_used |= state->Gw2PlanesUsed();
  pass.state_seen = true;
  if (pass.enabled && pass.matching && pass.color && !render->gw2_ds_used) {
    auto p = enc.template allocate<DsPatch>();
    p->state = &cmd;
    p->replacement = state->GetDepthStencilState(0);
    pass.variants &= p->replacement != 0;
    p->next = pass.patches;
    pass.patches = p;
  }
}

template <typename Render, typename Encoder>
bool
finishDS(Render &r, Encoder **next, Encoder **end, EncodeCounters &stats) {
  auto &pass = r.gw2_ds;
  if (!pass.enabled)
    return false;
  using Type = decltype(r.type);
  while (next != end && (*next)->type == Type::Null)
    ++next;
  uint8_t dead = 0;
  if (next != end && (*next)->type == Type::Clear)
    dead = overwrittenDS(r, *static_cast<ClearEncoderData *>(*next));
  if (next != end && (*next)->type == Type::Render) {
    auto &later = *static_cast<Render *>(*next);
    if (later.gw2_ds.matching && later.render_target_width == r.render_target_width &&
        later.render_target_height == r.render_target_height && later.render_target_array_length == r.render_target_array_length) {
      if (later.depth.load_action == WMTLoadActionClear && later.depth.attachment == r.depth.attachment)
        dead |= kDepthPlane;
      if (later.stencil.load_action == WMTLoadActionClear && later.stencil.attachment == r.stencil.attachment)
        dead |= kStencilPlane;
    }
  }
  auto &d = r.depth;
  auto &s = r.stencil;
  uint8_t stored = (d.store_action == WMTStoreActionStore ? kDepthPlane : 0) |
                   (s.store_action == WMTStoreActionStore ? kStencilPlane : 0);
  uint8_t preserve = r.dsv_readonly_flags & ~dead;
  if ((preserve & kDepthPlane) && d.store_action == WMTStoreActionDontCare)
    d.store_action = WMTStoreActionStore;
  if ((preserve & kStencilPlane) && s.store_action == WMTStoreActionDontCare)
    s.store_action = WMTStoreActionStore;
  bool resolve = false;
  for (auto &c : r.colors)
    if (c.resolve_attachment)
      resolve = true;
  uint8_t folded = (d.load_action == WMTLoadActionClear ? kDepthPlane : 0) |
                   (s.load_action == WMTLoadActionClear ? kStencilPlane : 0);
  auto plan = planDS(pass.state_seen && pass.pipeline_seen, r.dsv_planar_flags, r.gw2_ds_used, folded, dead,
                     pass.matching, r.tile_barrier_pso_key.raster_sample_count, resolve, pass.color, pass.variants && pass.patches);
  if (plan.omit && !pass.apply())
    return false;
  if (!plan.omit && !plan.discard)
    return false;
  if (stats.on)
    stats.elided_passes++;
  auto change = [&](auto &plane, uint8_t bit, Aspect aspect) {
    if (!plane.attachment || (!plan.omit && !(plan.discard & bit)))
      return;
    if (stats.on) {
      auto bytes = uint64_t(r.render_target_width) * r.render_target_height *
                   std::max<unsigned>(1, r.render_target_array_length) * gw2PixelBytes(plane.attachment.ptr(), aspect);
      stats.elided_bytes[(unsigned)aspect] += bytes * ((plane.load_action == WMTLoadActionLoad) + bool(stored & bit));
    }
    if (plan.omit)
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
