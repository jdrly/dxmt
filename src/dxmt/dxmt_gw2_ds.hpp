#pragma once

#include "dxmt_gw2_cmds.hpp"
#include "dxmt_gw2_switches.hpp"
#include <atomic>
#include <strings.h>

namespace dxmt::gw2 {

inline sw::Switch<bool> kElideUnusedDS{sw::elideUnusedDSName, false, sw::legacy::exactlyOne};

inline bool
elideUnusedDS() {
  static const bool enabled = kElideUnusedDS();
  return enabled;
}

inline sw::Switch<bool> kElideUnusedStencil{"DXMT_ELIDE_UNUSED_STENCIL", false, sw::legacy::exactlyOne};

inline bool
elideUnusedStencil() {
  static const bool enabled = kElideUnusedStencil();
  return enabled;
}

struct DsPolicy {
  bool track;
  bool elide;
  bool stencil;
  bool discard = false;

  static constexpr DsPolicy
  make(bool stats, bool requested, bool metal4, bool immediate, bool stencil = false) {
    return {stats || requested || stencil, requested && metal4 && immediate, stencil && metal4 && immediate, false};
  }
};

inline uint8_t
outputPlanes(const char *name) {
  if (!name)
    return kDepthPlane | kStencilPlane;
  if (!strcasecmp(name, "SV_Depth") || !strcasecmp(name, "SV_DepthGreaterEqual") ||
      !strcasecmp(name, "SV_DepthLessEqual"))
    return kDepthPlane;
  if (!strcasecmp(name, "SV_StencilRef"))
    return kStencilPlane;
  return !strcasecmp(name, "SV_Target") || !strcasecmp(name, "SV_Coverage") ? 0 : kDepthPlane | kStencilPlane;
}

template <typename Key>
uint8_t
drawPlanes(const Key &key) {
  if (key.GeometryShader || key.SOLayout)
    return kDepthPlane | kStencilPlane;
  return key.PixelShader ? key.PixelShader->gw2_exports : 0;
}

template <typename Key, typename Format>
Key
withoutDS(Key key, Format invalid) {
  key.DepthStencilFormat = invalid;
  return key;
}

template <typename Slot, typename MakeFn>
auto *
cachedDsVariant(Slot &slot, MakeFn &&make) {
  auto *v = slot.load(std::memory_order_acquire);
  if (!v) {
    v = make();
    if (v)
      slot.store(v, std::memory_order_release);
  }
  return v;
}

struct DsPlan {
  uint8_t omit = 0;
  uint8_t discard = 0;
};

constexpr DsPlan
planDS(bool enabled, uint8_t attached, uint8_t used, uint8_t folded, uint8_t overwritten,
       bool color, bool variants, bool stencil = false) {
  if (enabled && attached && !used && !folded && color && variants)
    return {attached, 0};
  if (stencil && attached == (kDepthPlane | kStencilPlane) && !(used & kStencilPlane) && !(folded & kStencilPlane))
    return {kStencilPlane, 0};
  if (!enabled)
    return {};
  return {0, uint8_t(attached & overwritten & ~(used | folded))};
}

template <typename Render, typename Clear>
uint8_t
overwrittenDS(const Render &render, const Clear &clear) {
  if (!clear.attachment || clear.width < render.render_target_width || clear.height < render.render_target_height)
    return 0;
  uint32_t render_layers = render.render_target_array_length ? render.render_target_array_length : 1u;
  uint32_t clear_layers = clear.array_length ? clear.array_length : 1u;
  if (clear_layers < render_layers)
    return 0;
  return clear.clear_dsv & ((render.depth.attachment.ptr() == clear.attachment.ptr() ? kDepthPlane : 0) |
                            (render.stencil.attachment.ptr() == clear.attachment.ptr() ? kStencilPlane : 0));
}

template <typename OM>
bool
dsvCoversTarget(const OM &om) {
  if (!om.DSV)
    return false;
  auto &desc = om.DSV->description();
  return desc.Width == om.RenderTargetWidth && desc.Height == om.RenderTargetHeight &&
         desc.RenderTargetArrayLength == om.ArrayLength;
}

}
