#pragma once

#include "d3d11_pipeline.hpp"
#include "dxmt_gw2_ds_encode.hpp"
#include "DXBCParser/DXBCUtils.h"

namespace dxmt::gw2 {

inline DsPolicy
dsPolicy(ID3D11DeviceContext &context, MTLD3D11Device *device, bool stats) {
  bool requested = elideUnusedDS();
  return DsPolicy::make(stats, requested, requested && device->GetDXMTDevice().queue().Metal4(),
                        requested && context.GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE);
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
    if (!name)
      return kDepthPlane | kStencilPlane;
    if (!strcasecmp(name, "SV_Depth") || !strcasecmp(name, "SV_DepthGreaterEqual") ||
        !strcasecmp(name, "SV_DepthLessEqual"))
      used |= kDepthPlane;
    else if (!strcasecmp(name, "SV_StencilRef"))
      used |= kStencilPlane;
    else if (strcasecmp(name, "SV_Target") && strcasecmp(name, "SV_Coverage"))
      return kDepthPlane | kStencilPlane;
  }
  return used;
}

struct DsDraw {
  MTLCompiledGraphicsPipeline *variant = nullptr;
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
    if (!pass.enabled || render->gw2_ds_used || tail == render->cmd_tail)
      return;
    if (!variant) {
      pass.variants = false;
      return;
    }
    auto p = enc.template allocate<DsPatch>();
    p->bind = reinterpret_cast<wmtcmd_render_setpso *>(render->cmd_tail);
    p->variant = variant;
    p->resolve = [](DsPatch &patch) {
      MTL_COMPILED_GRAPHICS_PIPELINE alt{};
      patch.variant->GetPipeline(&alt);
      patch.replacement = alt.PipelineState;
      patch.resident = alt.Resident;
      return patch.replacement != 0;
    };
    p->next = pass.patches;
    pass.patches = p;
  }
};

inline DsDraw
prepareDS(const MTL_GRAPHICS_PIPELINE_DESC &key, MTLD3D11Device *device, bool candidate,
          IMTLD3D11DepthStencilState *state) {
  DsDraw draw;
  if (key.DepthStencilFormat == WMTPixelFormatInvalid)
    return draw;
  draw.exports = key.PixelShader ? key.PixelShader->gw2_exports : 0;
  if (key.GeometryShader || key.SOLayout)
    draw.exports = kDepthPlane | kStencilPlane;
  if (candidate && !draw.exports && state && !state->Gw2PlanesUsed()) {
    auto alt = withoutDS(key, WMTPixelFormatInvalid);
    alt.gw2_no_ds = true;
    device->CreateGraphicsPipeline(&alt, &draw.variant);
  }
  return draw;
}

}
