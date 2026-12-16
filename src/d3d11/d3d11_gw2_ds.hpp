#pragma once

#include "d3d11_pipeline.hpp"
#include "dxmt_gw2_ds_encode.hpp"
#include "DXBCParser/DXBCUtils.h"

namespace dxmt::gw2 {

inline DsPolicy
dsPolicy(ID3D11DeviceContext &context, MTLD3D11Device *device, bool stats) {
  bool ds = elideUnusedDS(), stencil = elideUnusedStencil();
  bool requested = ds || stencil;
  return DsPolicy::make(stats, ds, requested && device->GetDXMTDevice().queue().Metal4(),
                        requested && context.GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE, stencil);
}

inline uint8_t
shaderPlanes(const void *bytecode) {
  using namespace microsoft;
  CSignatureParser parser;
  if (FAILED(DXBCGetOutputSignature(bytecode, &parser)))
    return kDepthPlane | kStencilPlane;
  const D3D11_SIGNATURE_PARAMETER *params;
  auto count = parser.GetParameters(&params);
  uint8_t used = 0;
  for (unsigned i = 0; i < count; ++i) {
    auto name = params[i].SemanticName;
    used |= outputPlanes(name);
  }
  return used;
}

struct DsDraw {
  MTLCompiledGraphicsPipeline *variant = nullptr;
  MTLCompiledGraphicsPipeline *depth_only = nullptr;
  uint8_t exports = 0;

  template <typename Encoder>
  void
  bind(Encoder &enc, const MTL_COMPILED_GRAPHICS_PIPELINE &pipeline) const {
    auto render = enc.currentRenderEncoder();
    auto &pass = render->gw2_ds;
    auto tail = render->cmd_tail;
    enc.bindDrawPipeline(pipeline.PipelineState, pipeline.Resident);
    render->gw2_ds_used |= exports;
    pass.pipeline_seen = true;
    if (tail == render->cmd_tail || (!pass.enabled && !pass.stencil))
      return;
    pass.variants &= variant != nullptr;
    pass.stencil &= depth_only != nullptr;
    if (!(pass.enabled && pass.variants && !render->gw2_ds_used) && !pass.stencil)
      return;
    auto *p = enc.template allocate<DsPsoPatch>();
    p->bind = reinterpret_cast<wmtcmd_render_setpso *>(render->cmd_tail);
    p->variant = variant;
    p->depth_only = depth_only;
    p->next = pass.pso_patches;
    pass.pso_patches = p;
    pass.resolve = resolveDS<MTL_COMPILED_GRAPHICS_PIPELINE>;
  }
};

inline DsDraw
prepareDS(MTLCompiledGraphicsPipeline *base, const MTL_GRAPHICS_PIPELINE_DESC &key, MTLD3D11Device *device,
          DsPolicy candidate, IMTLD3D11DepthStencilState *state) {
  DsDraw draw;
  if (key.DepthStencilFormat == WMTPixelFormatInvalid)
    return draw;
  draw.exports = drawPlanes(key);
  if ((!candidate.elide && !candidate.stencil) || (draw.exports & kStencilPlane))
    return draw;
  uint8_t state_planes = state ? state->Gw2PlanesUsed() : kDepthPlane;
  if (candidate.stencil && key.DepthStencilFormat == WMTPixelFormatDepth32Float_Stencil8 &&
      !(state_planes & kStencilPlane)) {
    draw.depth_only = cachedDsVariant(base->gw2_no_stencil_variant_, [&] {
      auto alt = key;
      alt.gw2_no_stencil = true;
      MTLCompiledGraphicsPipeline *v = nullptr;
      device->CreateGraphicsPipeline(&alt, &v);
      return v;
    });
  }
  if (candidate.elide && !draw.exports && state_planes == 0) {
    draw.variant = cachedDsVariant(base->gw2_no_ds_variant_, [&] {
      auto alt = withoutDS(key, WMTPixelFormatInvalid);
      alt.gw2_no_ds = true;
      MTLCompiledGraphicsPipeline *v = nullptr;
      device->CreateGraphicsPipeline(&alt, &v);
      return v;
    });
  }
  return draw;
}

}
