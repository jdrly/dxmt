#pragma once

// gw2 (#375): DXMT_MTL4_RESIDENCY_AUDIT's packet for what the device's residency set holds and an
// argument buffer points at (dxmt_gw2_residency_audit.hpp). makeResident emits nothing for such an
// allocation; with the audit on it gets makeResident's own UseResource, once per encoder (`state`,
// which the set otherwise leaves unused), flagged WMT_CMD_RESIDENT, so Metal 4's replay only notes it.
//
// dxmt_context.hpp includes this inside its namespace dxmt, after its residency helpers
// (GetResidencyMask, the encoder data) and before ArgumentEncodingContext, whose public members
// `context` uses; residencyAuditOn comes with dxmt_gw2_residency.hpp, which it includes at its top.

namespace gw2 {

template <PipelineStage stage, PipelineKind kind, typename Context>
inline void
auditResident(Context &context, WMT::Resource resource, DXMT_RESOURCE_RESIDENCY_STATE &state, bool read, bool write) {
  if (!residencyAuditOn())
    return;
  DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
  if (!CheckResourceResidency(state, context.currentEncoderId(), requested))
    return;
  context.template makeResident<stage, kind>(resource, requested);
  // makeResident's packet is the encoder's last, flagged through its own type
  if constexpr (stage == PipelineStage::Compute)
    WMT::setPacketFlags(
        *(wmtcmd_compute_useresource *)static_cast<ComputeEncoderData *>(context.currentEncoder())->cmd_tail,
        WMT_CMD_RESIDENT
    );
  else
    WMT::setPacketFlags(*(wmtcmd_render_useresource *)context.currentRenderEncoder()->cmd_tail, WMT_CMD_RESIDENT);
}

} // namespace gw2
