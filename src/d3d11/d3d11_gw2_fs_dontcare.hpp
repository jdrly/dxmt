#pragma once

// gw2 (sl-on-mac): first-draw opaque procedural fullscreen LoadActionDontCare helper and
// PASSDUMP first-draw diagnostic summary for MTLD3D11DeviceContextImplBase
// (DXMT_OPAQUE_FULLSCREEN_DONTCARE, dxmt_gw2_rp_opt.hpp). Kept in a fork-owned header so
// d3d11_context_impl.cpp carries only narrow hooks.

#include "d3d11_state_object.hpp"
#include "dxmt_context.hpp"
#include "dxmt_format.hpp"
#include "dxmt_gw2_rp_opt.hpp"

#include <algorithm>

namespace dxmt::gw2 {

template <typename ContextState, typename EmitFn>
inline void
onFirstRenderPassDraw(
    ContextState &state, IMTLD3D11BlendState *default_blend_state, IMTLD3D11DepthStencilState *default_dss,
    IMTLD3D11RasterizerState *default_rs, bool is_ordinary_draw, bool is_indexed, uint32_t start_vertex,
    uint32_t vertex_count, uint32_t instance_count, bool enable_opt, bool pass_dump_pending, EmitFn &&emit_st
) {
  if (!enable_opt && !pass_dump_pending)
    return;
  if (!pass_dump_pending && state.OutputMerger.NumRTVs == 0)
    return;

  OpaqueFullscreenDrawInput in{};
  bool has_gs = bool(state.ShaderStages[PipelineStage::Geometry].Shader);
  bool has_hs = bool(state.ShaderStages[PipelineStage::Hull].Shader);
  bool has_ds = bool(state.ShaderStages[PipelineStage::Domain].Shader);
  bool has_so = state.StreamOutput.Targets.any_bound();
  in.ordinary_pipeline = is_ordinary_draw && !has_gs && !has_hs && !has_ds && !has_so;
  in.has_input_layout = bool(state.InputAssembler.InputLayout);
  in.has_predicate = bool(state.predicate);
  in.is_indexed = is_indexed;
  in.start_vertex = start_vertex;
  in.topology = uint32_t(state.InputAssembler.Topology);
  in.vertex_count = vertex_count;
  in.instance_count = instance_count;

  auto &vs_stage = state.ShaderStages[PipelineStage::Vertex];
  const MTL_SHADER_REFLECTION *vs_refl = nullptr;
  if (vs_stage.Shader) {
    vs_refl = vs_stage.ShaderReflection;
    if (!vs_refl) {
      if (auto managed = vs_stage.Shader->GetManagedShader())
        vs_refl = &managed->reflection();
    }
  }
  if (vs_refl) {
    in.has_vertex_shader = true;
    in.vs_cbuf_mask = vs_refl->ConstantBufferSlotMask;
    in.vs_sampler_mask = vs_refl->SamplerSlotMask;
    in.vs_srv_lo = vs_refl->SRVSlotMaskLo;
    in.vs_srv_hi = vs_refl->SRVSlotMaskHi;
    in.vs_uav_mask = vs_refl->UAVSlotMask;
  }

  auto &ps_stage = state.ShaderStages[PipelineStage::Pixel];
  const MTL_SHADER_REFLECTION *ps_refl = nullptr;
  if (ps_stage.Shader) {
    ps_refl = ps_stage.ShaderReflection;
    if (!ps_refl) {
      if (auto managed = ps_stage.Shader->GetManagedShader())
        ps_refl = &managed->reflection();
    }
  }
  if (ps_refl) {
    in.has_pixel_shader = true;
    in.ps_has_discard = ps_refl->PixelShader.HasDiscard != 0;
    in.ps_has_coverage_output = ps_refl->PixelShader.HasCoverageOutput != 0;
    in.ps_valid_render_targets = ps_refl->PixelShader.ValidRenderTargets;
  }

  auto *bs = state.OutputMerger.BlendState ? state.OutputMerger.BlendState : default_blend_state;
  D3D11_BLEND_DESC1 bd{};
  bs->GetDesc1(&bd);
  in.alpha_to_coverage = bd.AlphaToCoverageEnable != 0;
  in.sample_mask = state.OutputMerger.SampleMask;
  in.sample_count = state.OutputMerger.SampleCount;

  auto *dss = state.OutputMerger.DepthStencilState ? state.OutputMerger.DepthStencilState : default_dss;
  D3D11_DEPTH_STENCIL_DESC dsd{};
  dss->GetDesc(&dsd);
  in.dsv_planar_flags =
      state.OutputMerger.DSV ? uint8_t(DepthStencilPlanarFlags(state.OutputMerger.DSV->pixelFormat())) : 0u;
  in.depth_enable = dsd.DepthEnable != 0;
  in.depth_func = uint32_t(dsd.DepthFunc);
  in.stencil_enable = dsd.StencilEnable != 0;

  auto *rs = state.Rasterizer.RasterizerState ? state.Rasterizer.RasterizerState : default_rs;
  D3D11_RASTERIZER_DESC2 rsd{};
  rs->GetDesc2(&rsd);
  in.fill_mode = uint32_t(rsd.FillMode);
  in.cull_mode = uint32_t(rsd.CullMode);
  in.scissor_enable = rsd.ScissorEnable != 0;

  in.rt_width = state.OutputMerger.RenderTargetWidth;
  in.rt_height = state.OutputMerger.RenderTargetHeight;
  in.rt_array_length = state.OutputMerger.ArrayLength;

  in.num_viewports = state.Rasterizer.NumViewports;
  if (in.num_viewports >= 1) {
    const auto &vp = state.Rasterizer.viewports[0];
    in.vp_x = vp.TopLeftX;
    in.vp_y = vp.TopLeftY;
    in.vp_w = vp.Width;
    in.vp_h = vp.Height;
  }
  in.num_scissors = state.Rasterizer.NumScissorRects;
  if (in.num_scissors >= 1) {
    const auto &sc = state.Rasterizer.scissor_rects[0];
    in.sc_left = int32_t(sc.left);
    in.sc_top = int32_t(sc.top);
    in.sc_right = int32_t(sc.right);
    in.sc_bottom = int32_t(sc.bottom);
  }

  uint32_t num_rtvs = std::min<uint32_t>(state.OutputMerger.NumRTVs, 8u);
  in.num_rtvs = num_rtvs;
  for (uint32_t i = 0; i < num_rtvs; i++) {
    auto &rtv = state.OutputMerger.RTVs[i];
    if (!rtv)
      continue;
    const auto &rt_blend = bd.IndependentBlendEnable ? bd.RenderTarget[i] : bd.RenderTarget[0];
    auto &slot = in.slots[i];
    slot.active = true;
    slot.pixel_format = uint32_t(rtv->pixelFormat());
    slot.blend_enable = rt_blend.BlendEnable != 0;
    slot.logic_op_enable = (!bd.IndependentBlendEnable && bd.RenderTarget[0].LogicOpEnable != 0) ||
                           (rt_blend.LogicOpEnable != 0);
    slot.write_mask = uint8_t(rt_blend.RenderTargetWriteMask);
  }

  FirstDrawDiag diag{};
  uint8_t eligible = evaluateOpaqueFullscreenDontCare(in, diag);
  uint8_t apply_mask = enable_opt ? eligible : 0u;
  if (!apply_mask && !pass_dump_pending)
    return;
  emit_st([diag, apply_mask](ArgumentEncodingContext &enc) { enc.gw2ApplyFirstDraw(diag, apply_mask); });
}

} // namespace dxmt::gw2
