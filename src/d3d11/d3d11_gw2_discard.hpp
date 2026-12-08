#pragma once

// gw2 (sl-on-mac): full-view DiscardView/DiscardView1 helper for MTLD3D11DeviceContextImplBase
// (DXMT_DISCARD_VIEW, dxmt_gw2_rp_opt.hpp). Kept in a fork-owned header so d3d11_context_impl.cpp
// carries only a short hook.

#include "d3d11_view.hpp"
#include "dxmt_context.hpp"
#include "dxmt_format.hpp"
#include "dxmt_gw2_rp_opt.hpp"

namespace dxmt::gw2 {

template <typename ContextState, typename InvalidateFn, typename EmitFn>
inline void
discardView1Impl(
    ID3D11View *pResourceView, UINT NumRects, bool in_render, bool in_compute, const ContextState &state,
    InvalidateFn &&invalidate_pass, EmitFn &&emit_st
) {
  if (!pResourceView || NumRects != 0)
    return;
  auto close_if_uav_overlap = [&](const auto *view) {
    if (in_render && state.OutputMerger.UAVs.any_bound()) {
      for (unsigned slot = 0; slot < D3D11_1_UAV_SLOT_COUNT; slot++) {
        if (state.OutputMerger.UAVs.test_bound(slot) && CheckOverlap(state.OutputMerger.UAVs[slot].View.ptr(), view)) {
          invalidate_pass();
          return;
        }
      }
    } else if (in_compute && state.ComputeStageUAV.UAVs.any_bound()) {
      for (unsigned slot = 0; slot < D3D11_1_UAV_SLOT_COUNT; slot++) {
        if (state.ComputeStageUAV.UAVs.test_bound(slot) &&
            CheckOverlap(state.ComputeStageUAV.UAVs[slot].View.ptr(), view)) {
          invalidate_pass();
          return;
        }
      }
    }
  };

  if (auto expected = com_cast<ID3D11RenderTargetView>(pResourceView)) {
    auto *rtv = static_cast<D3D11RenderTargetView *>(expected.ptr());
    bool closed = false;
    if (in_render) {
      for (unsigned i = 0; i < state.OutputMerger.NumRTVs; i++) {
        if (CheckOverlap(state.OutputMerger.RTVs[i].ptr(), rtv)) {
          invalidate_pass();
          closed = true;
          break;
        }
      }
    }
    if (!closed)
      close_if_uav_overlap(rtv);
    auto &props = rtv->description();
    emit_st([texture = rtv->texture(), view = rtv->viewId(), depth_plane = props.DepthPlane, width = props.Width,
             height = props.Height, array_length = props.RenderTargetArrayLength](ArgumentEncodingContext &enc) {
      enc.gw2DiscardView(texture, view, depth_plane, width, height, array_length, kColorPlane);
    });
    return;
  }

  if (auto expected = com_cast<ID3D11DepthStencilView>(pResourceView)) {
    auto *dsv = static_cast<D3D11DepthStencilView *>(expected.ptr());
    uint8_t planes = uint8_t(DepthStencilPlanarFlags(dsv->pixelFormat()) & ~dsv->readonlyFlags());
    if (!planes)
      return;
    if (in_render && CheckOverlap(state.OutputMerger.DSV.ptr(), dsv))
      invalidate_pass();
    auto &props = dsv->description();
    emit_st([texture = dsv->texture(), view = dsv->viewId(), width = props.Width, height = props.Height,
             array_length = props.RenderTargetArrayLength, planes](ArgumentEncodingContext &enc) {
      enc.gw2DiscardView(texture, view, 0, width, height, array_length, planes);
    });
  }
}

} // namespace dxmt::gw2
