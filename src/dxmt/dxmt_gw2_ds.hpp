#pragma once

#include "dxmt_gw2_cmds.hpp"
#include "dxmt_gw2_switches.hpp"

namespace dxmt::gw2 {

inline sw::Switch<bool> kElideUnusedDS{sw::elideUnusedDSName, false, sw::legacy::exactlyOne};

inline bool
elideUnusedDS() {
  static const bool enabled = kElideUnusedDS();
  return enabled;
}

struct DsPolicy {
  bool track;
  bool elide;

  static constexpr DsPolicy
  make(bool stats, bool requested, bool metal4, bool immediate) {
    return {stats || requested, requested && metal4 && immediate};
  }
};

template <typename Key, typename Format>
Key
withoutDS(Key key, Format invalid) {
  key.DepthStencilFormat = invalid;
  return key;
}

struct DsPlan {
  bool omit = false;
  uint8_t discard = 0;
};

constexpr DsPlan
planDS(bool enabled, uint8_t attached, uint8_t used, uint8_t folded, uint8_t overwritten,
       bool matching, unsigned samples, bool resolve, bool color, bool variants) {
  if (!enabled || !matching || samples != 1 || resolve)
    return {};
  if (attached && !used && !folded && color && variants)
    return {true, 0};
  return {false, uint8_t(attached & overwritten & ~(used | folded))};
}

template <typename Render, typename Clear>
uint8_t
overwrittenDS(const Render &render, const Clear &clear) {
  if (!clear.attachment || render.render_target_width != clear.width || render.render_target_height != clear.height ||
      render.render_target_array_length != clear.array_length)
    return 0;
  return clear.clear_dsv & ((render.depth.attachment.ptr() == clear.attachment.ptr() ? kDepthPlane : 0) |
                            (render.stencil.attachment.ptr() == clear.attachment.ptr() ? kStencilPlane : 0));
}

template <typename OM>
bool
matchingTargets(const OM &om) {
  auto matches = [&](const auto &desc) {
    return desc.Width == om.RenderTargetWidth && desc.Height == om.RenderTargetHeight &&
           desc.SampleCount == 1 && desc.RenderTargetArrayLength == om.ArrayLength;
  };
  if (!om.DSV || !matches(om.DSV->description()))
    return false;
  for (unsigned i = 0; i < om.NumRTVs; ++i)
    if (om.RTVs[i] && !matches(om.RTVs[i]->description()))
      return false;
  return true;
}

}
