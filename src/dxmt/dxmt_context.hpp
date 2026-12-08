/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "Metal.hpp"
#include "dxmt_buffer.hpp"
#include "dxmt_command.hpp"
#include "dxmt_command_clear.hpp"
#include "dxmt_counter.hpp"
#include "dxmt_deptrack.hpp"
#include "dxmt_gw2_cmds.hpp"
#include "dxmt_gw2_rp_opt.hpp" // gw2 (sl-on-mac)
#include "dxmt_gw2_rebind.hpp"
#include "dxmt_gw2_residency.hpp"
#include "dxmt_gw2_mtl4_encoding.hpp"
#include "dxmt_gw2_metal4.hpp"
#include "dxmt_gw2_shown_wait.hpp"
#include "dxmt_gw2_present_fences.hpp" // gw2 (#353)
#include "dxmt_occlusion_query.hpp"
#include "dxmt_presenter.hpp"
#include "dxmt_residency.hpp"
#include "dxmt_sampler.hpp"
#include "util_env.hpp"
#include "dxmt_scaler.hpp"
#include "dxmt_statistics.hpp"
#include "dxmt_texture.hpp"
#include "log/log.hpp"
#include "rc/util_rc_ptr.hpp"
#include "airconv_public.h"
#include <cassert>
#include <type_traits>

#define DXMT_IMPLEMENT_ME __builtin_unreachable();
#define DXMT_UNREACHABLE __builtin_unreachable();

namespace dxmt {

constexpr size_t kCommandChunkCPUHeapSize = 0x400000;
constexpr size_t kCommandChunkGPUHeapSize = 0x400000;
constexpr size_t kEncodingContextCPUHeapSize = 0x100000;
constexpr size_t kEncodingContextCPUHeapLifetime = 600;

constexpr auto kIntrapassControlBitIgnoreUAVWaW = 1ull << 1;

inline std::size_t
align_forward_adjustment(const void *const ptr, const std::size_t &alignment) noexcept {
  const auto iptr = reinterpret_cast<std::uintptr_t>(ptr);
  const auto aligned = (iptr - 1u + alignment) & -alignment;
  return aligned - iptr;
}

inline void *
ptr_add(const void *const p, const std::uintptr_t &amount) noexcept {
  return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(p) + amount);
}

enum class PipelineStage { Vertex = 0, Pixel = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5 };

enum class PipelineKind { Ordinary, Tessellation, Geometry };

constexpr unsigned kStages = 6;
constexpr unsigned kSRVBindings = 128;
constexpr unsigned kUAVBindings = 64;
constexpr unsigned kVertexBufferSlots = 32;
constexpr unsigned kStreamOutputSlots = 4;

struct VertexBufferBinding {
  Rc<Buffer> buffer;
  unsigned offset;
  unsigned stride;
};

struct ConstantBufferBinding {
  Rc<Buffer> buffer;
  unsigned offset;
};

struct SamplerBinding {
  Rc<Sampler> sampler;
};

struct ResourceViewBinding {
  uint64_t viewId;
  Rc<Buffer> buffer;
  Rc<Texture> texture;
  BufferSlice slice;
};

struct UnorderedAccessViewBinding {
  uint64_t viewId;
  Rc<Buffer> buffer;
  Rc<Texture> texture;
  Rc<Counter> counter;
  BufferSlice slice;
};

struct StreamOutputBinding {
  Rc<Buffer> buffer;
  uint64_t offset;
  Rc<Buffer> counter;
};

enum class EncoderType {
  Null,
  Render,
  Compute,
  Blit,
  Clear,
  Resolve,
  Present,
  SpatialUpscale,
  SignalEvent,
  TemporalUpscale,
  WaitForEvent,
  SampleTimestamp,
};

struct EncoderData {
  EncoderType type;
  EncoderData *next = nullptr;
  EncoderId id;
  FenceSet fence_wait;
  FenceSet fence_update;
  EncoderBarrierState barrier_state;
  bool gw2_checkpoint = false; // gw2 (#132): a stage of this encoder is a checkpoint (DEPS only)
  // gw2 (#271): it writes the texture a present read (DXMT_MTL4_SHOWN_WAIT=write, dxmt_gw2_shown_wait.hpp)
  bool gw2_shown_wait = false;
};

struct GSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t vertex_count_per_warp;
};

struct TSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t control_point_count;
  uint32_t patch_per_group;
};

struct RenderEncoderColorAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  TextureViewRef resolve_attachment;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
  uint64_t gw2_clear_prev_reader_id = 0; // gw2 (sl-on-mac): Resolve dead-MSAA check across folded clears
  uint64_t gw2_clear_prev_writer_id = 0;
  uint64_t gw2_bind_prev_reader_id = 0; // gw2 (sl-on-mac): DXMT_FOLD_CLEAR_RESOLVE
  uint64_t gw2_bind_prev_writer_id = 0;
  uint64_t gw2_resolve_src_write_epoch = 0; // gw2 (sl-on-mac): DXMT_DEDUP_RESOLVE
  uint64_t gw2_resolve_dst_write_epoch = 0;
};

struct RenderEncoderDepthAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct RenderEncoderStencilAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

struct RenderEncoderData : EncoderData {
  std::array<RenderEncoderColorAttachmentData, 8> colors;
  RenderEncoderDepthAttachmentData depth;
  RenderEncoderStencilAttachmentData stencil;
  uint8_t default_raster_sample_count;
  uint16_t render_target_array_length;
  uint32_t render_target_height;
  uint32_t render_target_width;
  std::vector<GSDispatchArgumentsMarshal> gs_arg_marshal_tasks;
  std::vector<TSDispatchArgumentsMarshal> ts_arg_marshal_tasks;
  wmtcmd_render_nop cmd_head;
  wmtcmd_base *cmd_tail;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  bool allocated_argbuf_resident = false; // gw2 (#153): the device's residency set holds it
  uint64_t encoder_id_vertex;
  FenceSet fence_wait_vertex;
  FenceSet fence_update_vertex;
  void *allocated_argbuf_mapping;
  uint8_t dsv_planar_flags;
  uint8_t dsv_readonly_flags;
  uint8_t render_target_count;
  bool use_visibility_result = 0;
  bool use_tessellation = 0;
  bool use_geometry = 0;
  bool use_emulated_so = 0;
  uint8_t gw2_ds_used = 0;          // gw2 (#389): depth (1) / stencil (2) planes used by a draw in this pass
  uint8_t gw2_dead_color_store = 0; // gw2 (#389): colour slots whose store is overwritten by a later clear
  uint8_t gw2_dead_ds_store = 0;    // gw2 (sl-on-mac): depth (1) / stencil (2) planes overwritten by a later clear
  uint16_t gw2_merged_count = 0;    // gw2 (sl-on-mac): earlier encoders folded/merged into this pass
  gw2::FirstDrawDiag gw2_first_draw{}; // gw2 (sl-on-mac): DXMT_OPAQUE_FULLSCREEN_DONTCARE and PASSDUMP
  gw2::RenderShaderTracker gw2_shaders{}; // gw2 (sl-on-mac): PASSDUMP/PASSTIME shader hashes
  TileBarrierPSOKey tile_barrier_pso_key = {};
  WMT::RenderPipelineState last_pso = {};
  // gw2 (#30): the pipeline this encoder's command list has bound last through bindDrawPipeline, or
  // none: every other pipeline bind encoded into it clears it (encodeRenderCommand)
  WMT::RenderPipelineState bound_pso = {};
};

struct ComputeEncoderData : EncoderData {
  wmtcmd_compute_nop cmd_head;
  wmtcmd_base *cmd_tail;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  void *allocated_argbuf_mapping;
  bool allocated_argbuf_resident = false; // gw2 (#153)
  uint16_t gw2_merged_count = 0;          // gw2 (sl-on-mac): DXMT_BATCH_BLIT_COMPUTE
  gw2::ComputeShaderTracker gw2_shaders{}; // gw2 (sl-on-mac): PASSDUMP/PASSTIME shader hashes
};

struct BlitEncoderData : EncoderData {
  wmtcmd_blit_nop cmd_head;
  wmtcmd_base *cmd_tail;
  uint16_t gw2_merged_count = 0; // gw2 (sl-on-mac): DXMT_BATCH_BLIT_COMPUTE
};

struct ClearEncoderData : EncoderData {
  union {
    WMTClearColor color;
    std::pair<float, uint8_t> depth_stencil;
  };
  TextureViewRef attachment;
  unsigned clear_dsv;
  unsigned array_length;
  unsigned width;
  unsigned height;
  uint64_t gw2_prev_reader_id = 0; // gw2 (sl-on-mac): snapshot before clear access for Resolve dead-MSAA check
  uint64_t gw2_prev_writer_id = 0;

  ClearEncoderData() {}
};

struct ResolveEncoderData : EncoderData {
  TextureViewRef src;
  TextureViewRef dst;
  bool gw2_sole_reader = false;    // gw2 (sl-on-mac): no prior reader since last write to src
  bool gw2_dead_src_store = false; // gw2 (sl-on-mac): src overwritten by later clear
  bool gw2_discarded_src = false;  // gw2 (sl-on-mac): src discarded by DiscardView
  uint64_t gw2_src_last_writer_id = 0;     // gw2 (sl-on-mac): DXMT_FOLD_CLEAR_RESOLVE
  uint64_t gw2_dst_prev_reader_id = 0;
  uint64_t gw2_dst_prev_writer_id = 0;
  uint64_t gw2_src_write_epoch = 0;        // gw2 (sl-on-mac): DXMT_DEDUP_RESOLVE
  uint64_t gw2_dst_write_epoch_before = 0;
  uint64_t gw2_dst_write_epoch_after = 0;
};

class Presenter;

struct PresentData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  Rc<Presenter> presenter;
  double after;
  double deadline; // gw2: present at encode time + deadline (s) when no minimum duration applies; 0 = plain
  DXMTPresentMetadata metadata;
  // gw2 (#271): with DXMT_MTL4_SHOWN_WAIT=write, false when the wait for its `shown` is left to a write
  bool gw2_shown_now = true;
};

struct SpatialUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  WMT::Reference<WMT::Texture> upscaled;
  Rc<SpatialScaler> scaler;
};

struct SignalEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct WaitForEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct SampleTimestampData: EncoderData {
  uint64_t readback_index;
  // TODO: small_vector opt
  std::vector<Rc<TimestampQuery>> queries;
};

struct TemporalUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> input;
  WMT::Reference<WMT::Texture> output;
  WMT::Reference<WMT::Texture> depth;
  WMT::Reference<WMT::Texture> motion_vector;
  WMT::Reference<WMT::Texture> exposure;
  Rc<TemporalScaler> scaler;
  WMTFXTemporalScalerProps props;
};

template <PipelineKind kind>
constexpr DXMT_RESOURCE_RESIDENCY
GetResidencyMask(PipelineStage type, bool read, bool write) {
  switch (type) {
  case PipelineStage::Vertex:
    if constexpr (kind == PipelineKind::Tessellation)
      return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
    else if constexpr (kind == PipelineKind::Geometry)
      return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_GS_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_GS_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
    else
      return (read ? DXMT_RESOURCE_RESIDENCY_VERTEX_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_VERTEX_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Pixel:
    return (read ? DXMT_RESOURCE_RESIDENCY_FRAGMENT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_FRAGMENT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Hull:
    return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Geometry:
    return (read ? DXMT_RESOURCE_RESIDENCY_MESH_GS_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_MESH_GS_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Domain:
    return (read ? DXMT_RESOURCE_RESIDENCY_MESH_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_MESH_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Compute:
    return (read ? DXMT_RESOURCE_RESIDENCY_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  }
  DXMT_UNREACHABLE;
}

#include "dxmt_gw2_audit_resident.hpp" // gw2 (#375): after the helpers it uses

enum DXMT_ENCODER_LIST_OP {
  DXMT_ENCODER_LIST_OP_SWAP = 0,
  DXMT_ENCODER_LIST_OP_SYNCHRONIZE = 1,
};

class CommandQueue;

struct AllocatedTempBufferSlice {
  WMT::Buffer gpu_buffer;
  uint64_t offset;
  uint64_t gpu_address;
};

class ArgumentEncodingContext {
  friend struct SimpleCommandContext<ArgumentEncodingContext>;
private:
  template <PipelineStage stage> void track(GenericAccessTracker &tracker, int flags);

public:
  template <PipelineStage stage>
  void
  trackBuffer(BufferAllocation *allocation, int flags) {
    retainAllocation(allocation);
    if (allocation->flags().test(BufferAllocationFlag::GpuReadonly))
      return;
    auto &tracker = allocation->fenceTrackers[allocation->currentSuballocation()];
    track<stage>(tracker, flags);
  }

public:
  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Buffer> const &buffer, unsigned offset, unsigned length, int flags) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    return {allocation, allocation->currentSuballocationOffset()};
  }

  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferView const &, uint32_t>
  access(Rc<Buffer> const &buffer, uint64_t viewId, int flags) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    auto &view = buffer->view_(viewId, allocation);
    return {view, allocation->currentSuballocationOffset(view.suballocation_texel)};
  }

  template<PipelineStage stage = PipelineStage::Compute>
  WMT::Texture
  access(Rc<Texture> const &texture, unsigned level, unsigned slice, int flags) {
    auto allocation = texture->current();
    retainAllocation(allocation);
    gw2NoteShownWrite(allocation, flags); // gw2 (#271)
    gw2NoteTextureAccess(allocation, flags); // gw2 (sl-on-mac)
    if (!allocation->flags().test(TextureAllocationFlag::GpuReadonly)) {
      if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly))) {
        track<stage>(allocation->fenceTrackers[0], flags);
      } else {
        auto &tracker = allocation->fenceTrackers[slice * allocation->descriptor->miplevelCount() + level];
        track<stage>(tracker, flags);
      }
    }
    return allocation->texture();
  }

  template<PipelineStage stage = PipelineStage::Compute>
  TextureView &
  access(Rc<Texture> const &texture, uint64_t viewId, int flags) {
    assert(viewId);
    auto allocation = texture->current();
    retainAllocation(allocation);
    gw2NoteShownWrite(allocation, flags); // gw2 (#271)
    gw2NoteTextureAccess(allocation, flags); // gw2 (sl-on-mac)
    auto &view = texture->view(viewId, allocation);
    if (!allocation->flags().test(TextureAllocationFlag::GpuReadonly)) {
      if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly))) {
        track<stage>(allocation->fenceTrackers[0], flags);
      } else {
        TextureViewKey view = viewId;
        for (unsigned slice = view.array_start; slice < view.array_end; slice++) {
          for (unsigned level = view.mip_start; level < view.mip_end; level++) {
            auto &tracker = allocation->fenceTrackers[slice * view.mip_count + level];
            track<stage>(tracker, flags);
          }
        }
      }
    }
    return view;
  }

  CounterAllocation *getCounterAllocation(Rc<Counter> const &counter);

  // gw2 (#271): every texture access the encoders make passes here, so a write to the texture a
  // present read flags its encoder, whatever the command (DXMT_MTL4_SHOWN_WAIT=write; nothing is set
  // without it, and a source is only ever recorded with it)
  void
  gw2NoteShownWrite(TextureAllocation *allocation, int flags) {
    if (unlikely(gw2_shown_.source() != nullptr) && (flags & ResourceAccess::Write) && gw2_shown_.written(allocation))
      encoder_current->gw2_shown_wait = true;
  }

  // gw2 (sl-on-mac): track last reader/writer encoder id and invalidate pending DiscardView on texture access
  void
  gw2NoteTextureAccess(TextureAllocation *allocation, int flags) {
    if (unlikely(allocation->gw2PendingDiscard.active()))
      allocation->gw2PendingDiscard.clear();
    if (flags & ResourceAccess::Write)
      allocation->gw2WriteEpoch++;
    if (encoder_current && encoder_current->id != ~0ull) {
      uint64_t enc_id = encoder_current->id;
      if (flags & ResourceAccess::Read)
        allocation->gw2LastReaderId = enc_id;
      if (flags & ResourceAccess::Write)
        allocation->gw2LastWriterId = enc_id;
    }
  }

  // gw2 (sl-on-mac): defined in dxmt_gw2_rp_opt_ctx.cpp
  void gw2DiscardView(
      Rc<Texture> const &texture, uint64_t view_id, uint32_t depth_plane, uint32_t width, uint32_t height,
      uint32_t array_length, uint8_t planes
  );
  uint8_t gw2ConsumePendingDiscard(Rc<Texture> const &texture, uint64_t view_id, uint32_t depth_plane, uint8_t planes);
  void gw2ApplyFirstDraw(const gw2::FirstDrawDiag &diag, uint8_t eligible_mask);
  void gw2NoteRenderDrawShaders(const gw2::ShaderShortHash &vs, const gw2::ShaderShortHash &ps);
  void gw2NoteComputeDispatchShader(const gw2::ShaderShortHash &cs);

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter, Rc<Buffer> const &buffer_to_synchronize) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    trackBuffer<stage>(buffer_to_synchronize->current(), ResourceAccess::All);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage>
  void
  bindConstantBuffer(unsigned slot, unsigned offset, Rc<Buffer> &&buffer) {
    unsigned idx = slot + 14 * unsigned(stage);
    auto &entry = cbuf_[idx];
    entry.offset = offset;
    entry.buffer = std::move(buffer);
  }

  template <PipelineStage stage>
  void
  bindConstantBufferOffset(unsigned slot, unsigned offset) {
    unsigned idx = slot + 14 * unsigned(stage);
    auto &entry = cbuf_[idx];
    entry.offset = offset;
  }

  template <PipelineStage stage>
  void
  bindSampler(unsigned slot, Rc<Sampler> sampler) {
    unsigned idx = slot + 16 * unsigned(stage);
    auto &entry = sampler_[idx];
    entry.sampler = sampler;
  }

  template <PipelineStage stage>
  void
  bindBuffer(unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, BufferSlice slice) {
    unsigned idx = slot + kSRVBindings * unsigned(stage);
    auto &entry = resview_[idx];
    entry.texture = {};
    entry.buffer = std::move(buffer);
    entry.viewId = viewId;
    entry.slice = slice;
  }

  template <PipelineStage stage>
  void
  bindTexture(unsigned slot, Rc<Texture> &&texture, uint64_t viewId) {
    unsigned idx = slot + kSRVBindings * unsigned(stage);
    auto &entry = resview_[idx];
    entry.buffer = {};
    entry.texture = std::move(texture);
    entry.viewId = viewId;
  }

  template <PipelineStage stage>
  void bindOutputBuffer(unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice);

  template <PipelineStage stage> void bindOutputTexture(unsigned slot, Rc<Texture> &&texture, uint64_t viewId);

  void bindStreamOutputBuffer(unsigned slot, unsigned offset, Rc<Buffer> &&buffer, Rc<Buffer> &&counter) {
    auto &entry = so_[slot];
    entry.buffer = std::move(buffer);
    entry.offset = offset;
    entry.counter = std::move(counter);
  }
  
  void bindStreamOutputBufferOffset(unsigned slot, unsigned offset) {
    auto &entry = so_[slot];
    entry.offset = offset;
  }

  void
  bindVertexBuffer(unsigned slot, unsigned offset, unsigned stride, Rc<Buffer> &&buffer) {
    auto &entry = vbuf_[slot];
    entry.buffer = std::move(buffer);
    entry.offset = offset;
    entry.stride = stride;
  }

  void
  bindVertexBufferOffset(unsigned slot, unsigned offset, unsigned stride) {
    auto &entry = vbuf_[slot];
    entry.offset = offset;
    entry.stride = stride;
  }

  void
  bindIndexBuffer(Rc<Buffer> &&buffer) {
    ibuf_ = std::move(buffer);
  }

  std::pair<WMT::Buffer, uint64_t>
  currentIndexBuffer() {
    // because of indirect draw, we can't predicate the accessed buffer range
    auto [ibuf_alloc, offset] = access<PipelineStage::Vertex>(ibuf_, 0, ibuf_->length(), ResourceAccess::Read);
    return {ibuf_alloc->buffer(), offset};
  };

  // gw2 (#153): after currentIndexBuffer, for an indexed draw's packet: when the device's residency
  // set holds the index buffer (and `others_resident`, the packet's other buffers) on Metal 4, the
  // packet says so (WMT_CMD_RESIDENT) and carries the buffer's address and length, so Metal 4's
  // replay neither asks Metal for them nor adds the buffer to the chunk's set
  template <typename Cmd>
  void
  gw2IndexResident(Cmd &cmd, bool others_resident = true) {
    auto allocation = ibuf_->current();
    if (!others_resident || !allocation->gw2Resident || !gw2::mtl4DeviceResidency())
      return;
    cmd.index_buffer_address = allocation->gpuAddress();
    cmd.index_buffer_length = allocation->pageLength();
    WMT::setPacketFlags(cmd, WMT_CMD_RESIDENT); // 0 until here (encodeRenderCommand)
  }

  void clearState() {
    vbuf_ = {{}};
    ibuf_ = {};
    cbuf_ = {{}};
    sampler_ = {{}};
    resview_ = {{}};
    om_uav_ = {{}};
    cs_uav_ = {{}};
  }

  template <PipelineKind kind> void encodeVertexBuffers(uint32_t ia_slot_mask, uint64_t argument_buffer_offset);
  template <PipelineStage stage, PipelineKind kind>
  void encodeConstantBuffers(
      const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
      uint64_t argument_buffer_offset
  );
  template <PipelineStage stage, PipelineKind kind>
  void encodeShaderResources(
      const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments,
      uint64_t argument_buffer_offset
  );
  template <PipelineKind kind> void encodeStreamOutputBuffers(uint64_t offset);

  void retainAllocation(Allocation* allocation);

  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(WMT::Resource resource, DXMT_RESOURCE_RESIDENCY requested) {
    if constexpr (stage == PipelineStage::Compute) {
      auto &cmd = encodeComputeCommand<wmtcmd_compute_useresource>();
      cmd.type = WMTComputeCommandUseResource;
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
    } else {
      auto &cmd = encodeRenderCommand<wmtcmd_render_useresource>();
      cmd.type = WMTRenderCommandUseResource;
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
      cmd.stages = GetStagesFromResidencyMask(requested);
    }
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Counter *counter) {
    auto allocation = getCounterAllocation(counter)->buffer();
    if (allocation->gw2Resident) { // gw2 (#29): the residency set keeps it resident
      gw2::auditResident<stage, kind>(*this, allocation->buffer(), allocation->residencyState, true, true); // gw2 (#375)
      return;
    }
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, true, true);
    if (CheckResourceResidency(allocation->residencyState, encoder_id, requested)) {
      makeResident<stage, kind>(allocation->buffer(), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, bool read = true, bool write = false) {
    auto allocation = buffer->current();
    if (allocation->gw2Resident) { // gw2 (#29)
      gw2::auditResident<stage, kind>(*this, allocation->buffer(), allocation->residencyState, read, write); // gw2 (#375)
      return;
    }
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(allocation->residencyState, encoder_id, requested)) {
      makeResident<stage, kind>(allocation->buffer(), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, uint64_t viewId, bool read = true, bool write = false) {
    auto allocation = buffer->current();
    if (allocation->gw2Resident) { // gw2 (#29): a view of a buffer in the set
      gw2::auditResident<stage, kind>(*this, allocation->buffer(), allocation->residencyState, read, write); // gw2 (#375)
      return;
    }
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(buffer->residency(viewId, allocation), encoder_id, requested)) {
      makeResident<stage, kind>(buffer->view(viewId, allocation), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Texture *texture, uint64_t viewId, bool read = true, bool write = false) {
    auto allocation = texture->current();
    if (allocation->gw2Resident) { // gw2 (#29): views share the texture's memory, which the set holds
      if (gw2::residencyAuditOn()) { // gw2 (#375)
        auto &view = texture->view(viewId, allocation);
        gw2::auditResident<stage, kind>(*this, view.texture, view.residency, read, write);
      }
      return;
    }
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    auto &view = texture->view(viewId, allocation);
    if (CheckResourceResidency(view.residency, encoder_id, requested)) {
      makeResident<stage, kind>(view.texture, requested);
    };
  }

  // gw2 (#4): ENCODE's command counts, decided at compile time from the command's type: a plain
  // increment for the counted kinds, nothing for the others; nothing at all with DXMT_STATS=0.
  template <typename cmd_struct>
  void
  gw2CountCommand() {
    if (!gw2_enc_.on)
      return;
    if constexpr (std::is_same_v<cmd_struct, wmtcmd_render_draw> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_draw_indexed> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_draw_indirect> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_draw_indexed_indirect> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_geometry_draw> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_geometry_draw_indexed> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_geometry_draw_indirect> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_geometry_draw_indexed_indirect> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_tessellation_mesh_draw> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_tessellation_mesh_draw_indexed> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_tessellation_mesh_draw_indirect> ||
                  std::is_same_v<cmd_struct, wmtcmd_render_dxmt_tessellation_mesh_draw_indexed_indirect>)
      gw2_enc_.draws++;
    else if constexpr (std::is_same_v<cmd_struct, wmtcmd_compute_dispatch> ||
                       std::is_same_v<cmd_struct, wmtcmd_compute_dispatch_indirect>)
      gw2_enc_.dispatches++;
    else if constexpr (std::is_same_v<cmd_struct, wmtcmd_render_dispatch_threads_per_tile>)
      gw2_enc_.tile++;
    else if constexpr (std::is_same_v<cmd_struct, wmtcmd_render_setpso> ||
                       std::is_same_v<cmd_struct, wmtcmd_compute_setpso>)
      gw2_enc_.pso++;
    else if constexpr (std::is_same_v<cmd_struct, wmtcmd_render_useresource> ||
                       std::is_same_v<cmd_struct, wmtcmd_compute_useresource>)
      gw2_enc_.use_resource++;
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeRenderCommand() {
    assert(encoder_current->type == EncoderType::Render);
    gw2CountCommand<cmd_struct>();
    auto encoder = static_cast<RenderEncoderData *>(encoder_current);
    if constexpr (std::is_same_v<cmd_struct, wmtcmd_render_setpso>)
      encoder->bound_pso = {}; // gw2 (#30): bindDrawPipeline sets it again after its own bind
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    WMT::setPacketFlags(*storage, 0); // gw2 (#153): WMT_CMD_RESIDENT only where the builder sets it
    return *storage;
  }

  // gw2 (#30): a D3D11 draw's pipeline bind. A bind of the pipeline this render encoder already has
  // bound is left out with DXMT_SKIP_REBIND: Metal keeps the bound pipeline until the encoder ends
  // or another one is set, and a pipeline bind carries no other state (depth-stencil, rasterizer,
  // blend color, viewports and scissors are commands of their own, emitted by their dirty flags
  // whether or not the bind happens). bound_pso starts empty in every encoder and is cleared by any
  // other pipeline bind, so a skip only ever drops a bind that would set the bound pipeline again.
  // gw2 (#153): resident: the device's residency set holds pso (MTL_COMPILED_GRAPHICS_PIPELINE)
  void
  bindDrawPipeline(WMT::RenderPipelineState pso, bool resident = false) {
    auto encoder = currentRenderEncoder();
    encoder->last_pso = pso;
    bool same = encoder->bound_pso.handle == pso.handle;
    if (gw2_rebind_.on) {
      gw2_rebind_.binds++;
      gw2_rebind_.same += same;
    }
    if (same && skip_rebind_) {
      if (gw2_rebind_.on)
        gw2_rebind_.skipped++;
      if (!rebind_logged_) {
        rebind_logged_ = true;
        gw2::rebindActed();
      }
      return;
    }
    auto &cmd = encodeRenderCommand<wmtcmd_render_setpso>();
    cmd.type = WMTRenderCommandSetPSO;
    cmd.pso = pso;
    if (resident)
      WMT::setPacketFlags(cmd, WMT_CMD_RESIDENT);
    encoder->bound_pso = pso;
  }

  void
  encodeGSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t vertex_count_per_warp,
      WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id, uint32_t write_offset, uint64_t max_object_threadgroups
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->gs_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, vertex_count_per_warp}
    );
  }

  void
  encodeTSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t control_point_count,
      uint32_t patch_per_group, WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id, uint32_t write_offset,
      uint64_t max_object_threadgroups
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->ts_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, control_point_count, patch_per_group}
    );
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeComputeCommand() {
    assert(encoder_current->type == EncoderType::Compute);
    gw2CountCommand<cmd_struct>();
    auto encoder = static_cast<ComputeEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    WMT::setPacketFlags(*storage, 0); // gw2 (#153): WMT_CMD_RESIDENT only where the builder sets it
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeBlitCommand() {
    assert(encoder_current->type == EncoderType::Blit);
    if (gw2_enc_.on)
      gw2_enc_.blit_cmds++; // gw2 (#4)
    auto encoder = static_cast<BlitEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    WMT::setPacketFlags(*storage, 0); // gw2 (#153): WMT_CMD_RESIDENT only where the builder sets it
    return *storage;
  }

  template <typename T>
  T *
  allocate() {
    return (new (allocate_cpu_heap(sizeof(T), alignof(T))) T());
  };

  void present(
      Rc<Texture> &texture, Rc<Presenter> &presenter, double after, double deadline, DXMTPresentMetadata metadata
  );

  void upscale(Rc<Texture> &texture, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler);
  // gw2 (#56): the Subsample pass: input through one of its views (the game's SRV), on either Metal path
  void upscale(Rc<Texture> &input, TextureViewKey input_view, Rc<Texture> &output, Rc<SpatialScaler> &scaler);

  void upscaleTemporal(
      Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
      Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
  );

  void signalEvent(uint64_t value);
  void signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);
  void waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);

  uint64_t
  nextEncoderId() {
    return encoder_id_++;
  };

  void clearColor(Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, WMTClearColor color);
  void clearDepthStencil(
      Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
  );
  void resolveTexture(Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view);

  RenderEncoderData *startRenderPass(
      uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t argument_buffer_size
  );
  EncoderData *startComputePass(uint64_t argument_buffer_size);
  EncoderData *startBlitPass();

  void endPass();

  // gw2 (#2): the render pass's depth-stencil texture (DXMT_STATS on only), so encodeShaderResources can
  // log it once when a shader of the same pass reads it as a shader resource (DEPTHSRV)
  void gw2NotePassDepth(Texture *texture, uint8_t dsv_readonly_flags);

  constexpr EncoderData *
  currentEncoder() {
    assert(encoder_current);
    return encoder_current;
  }

  constexpr uint64_t
  currentEncoderId() {
    assert(encoder_current);
    return encoder_current->id;
  }

  constexpr RenderEncoderData *
  currentRenderEncoder() {
    assert(encoder_current && encoder_current->type == EncoderType::Render);
    return static_cast<RenderEncoderData *>(encoder_current);
  }

  void *
  allocate_cpu_heap(size_t size, size_t alignment) {
    assert(size < kEncodingContextCPUHeapSize);
    for (;;) {
      std::size_t adjustment = align_forward_adjustment((void *)cpu_buffer_offset_, alignment);
      auto aligned = cpu_buffer_offset_ + adjustment;
      cpu_buffer_offset_ = aligned + size;
      if (unlikely(cpu_buffer_offset_ >= kEncodingContextCPUHeapSize)) {
        current_buffer_chunk_++;
        while (current_buffer_chunk_ >= cpu_buffer_chunks_.size()) {
          cpu_buffer_chunks_.emplace_back();
        }
        auto &chunk = cpu_buffer_chunks_[current_buffer_chunk_];
        chunk.underused_times = 0;
        cpu_buffer_ = chunk.ptr;
        cpu_buffer_offset_ = 0;
        continue;
      }
      return ptr_add(cpu_buffer_, aligned);
    }
  }

  template <typename T, bool ComputeCommandEncoder = false>
  T *
  getMappedArgumentBuffer(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return reinterpret_cast<T *>(
          (char *)static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
      );
    return reinterpret_cast<T *>(
        (char *)static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
    );
  }

  template <bool ComputeCommandEncoder = false>
  uint64_t
  getFinalArgumentBufferOffset(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
  }

  template <bool ComputeCommandEncoder = false>
  WMT::Buffer
  getFinalArgumentBuffer() {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf;
  }

  std::pair<WMT::Buffer , size_t> allocateTempBuffer(size_t size, size_t alignment);
  
  AllocatedTempBufferSlice allocateTempBuffer1(size_t size, size_t alignment);

  // cmdbuf may be committed and replaced (the present split): the caller commits what it returns in
  // cmdbuf.
  QueryReadbacks flushCommands(WMT::CommandBuffer &cmdbuf, uint64_t seqId, uint64_t event_seq_id);
  // gw2 (#32): the same chunk on Metal 4: encoding begins and commits its command buffers; the caller
  // commits the one left open
  QueryReadbacks flushCommands(gw2::Mtl4Encoding &encoding, uint64_t seqId, uint64_t event_seq_id);

  uint64_t currentSeqId() {return seq_id_;}

  uint64_t currentFrameId() {return frame_id_;}

  CommandQueue& queue() { return queue_;}

  // gw2 (#3): DXMT_PRESENT_SPLIT, for the startup line
  bool presentSplit() const { return present_split_; }
  // gw2 (#389): DXMT_STATS, cached on the encode thread
  bool gw2StatsEnabled() const { return gw2_enc_.on; }

  void
  $$setEncodingContext(uint64_t seq_id, uint64_t frame_id);

  void bumpVisibilityResultOffset();
  void beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  void endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  void
  pushDeferredVisibilityQueries(Rc<VisibilityResultQuery> *list) {
    deferred_visibility_query_stack_.push_back(list);
  }
  void
  popDeferredVisibilityQueries() {
    assert(!deferred_visibility_query_stack_.empty());
    deferred_visibility_query_stack_.pop_back();
  }
  Rc<VisibilityResultQuery>
  currentDeferredVisibilityQuery(uint32_t query_id) {
    assert(!deferred_visibility_query_stack_.empty());
    return deferred_visibility_query_stack_.back()[query_id];
  }

  void sampleTimestamp(Rc<TimestampQuery> &&query);
  // gw2 (#24): DXMT_TIMESTAMP_MODE estimate: the query at its position, without an encoder
  void markTimestamp(Rc<TimestampQuery> &&query);

  void barrierOnQueue(WMT::CommandBuffer cmdbuf) {
    barrier_index_++;
    cmdbuf.encodeSignalEvent(barrier_event_, barrier_index_);
    cmdbuf.encodeWaitForEvent(barrier_event_, barrier_index_);
  };

  void resolveComputePassBarrier();

  void resolveRenderPassBarrier();

  FrameStatistics&
  currentFrameStatistics();

  void
  setCompatibilityFlag(FeatureCompatibility flag) {
    currentFrameStatistics().compatibility_flags.set(flag);
  }

  void
  setIntrapassBarrierControl(uint64_t control_bits) {
    intrapass_barrier_control_bits_ = control_bits;
  }

  ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib);
  ~ArgumentEncodingContext();

  uint32_t tess_num_output_control_point_element;
  uint32_t tess_threads_per_patch;

private:
  // Declared ahead of the command helpers below, which build their pipelines through this context
  // in their constructors (ClearUAV reaches device_ through getComputePipeline): members start in
  // declaration order, so declared after them it was still uninitialised memory there, and a game
  // could die at start in newComputePipelineStateWithDescriptor on a garbage device.
  WMT::Device device_;

public:
  InternalCommandLibrary &lib;
  EmulatedCommandContext emulated_cmd;
  ClearRTV<ArgumentEncodingContext> clear_rt_cmd;
  DepthStencilBlitContext blit_depth_stencil_cmd;
  ClearUAV<ArgumentEncodingContext> clear_uav_cmd;
  MTLFXMVScaleContext mv_scale_cmd;
  TileBarrierContext tile_barrier_cmd;

  // gw2 (#132): DXMT_DEPENDENCY_COMPRESSION's policy, chosen by the queue before the first encoder
  void
  setDependencyPolicy(bool compressed, bool counting) {
    fence_locality_.setCompressed(compressed);
    fence_locality_.setCounting(counting);
  }

private:
  // gw2 (#32): flushCommands for both: a WMT::CommandBuffer (Metal 3) or a gw2::Mtl4Encoding
  template <typename CommandBuffer>
  QueryReadbacks flushCommandsImpl(CommandBuffer &cmdbuf, uint64_t seqId, uint64_t event_seq_id);
  void gw2Metal4Unsupported(const char *what);

  DXMT_ENCODER_LIST_OP checkEncoderRelation(EncoderData* former, EncoderData* latter);
  bool hasDataDependency(EncoderData* from, EncoderData* to);
  // gw2 (#4): was isEncoderSignatureMatched; returns why the two can't merge, Refuse::None if they can
  gw2::Refuse encoderSignatureMismatch(RenderEncoderData* former, RenderEncoderData* latter);
  void gw2CountAttachments(RenderEncoderData *data);
  // gw2 (sl-on-mac): defined in dxmt_gw2_rp_opt_ctx.cpp
  DXMT_ENCODER_LIST_OP gw2CheckResolveRelation(ResolveEncoderData *resolve, EncoderData *latter);
  void gw2FoldClearResolves(EncoderData **encoders, unsigned encoder_count);
  void gw2DedupResolves(EncoderData **encoders, unsigned encoder_count);
  void gw2BatchBlitCompute(EncoderData **encoders, unsigned encoder_count);
  void gw2ElideDeadRenderStores(EncoderData **encoders, unsigned encoder_count);
  std::unique_ptr<gw2::PassTimingReadback>
  gw2DumpChunkPasses(EncoderData **encoders, unsigned encoder_count, uint64_t seq_id, bool is_metal4);
  bool gw2AttachmentsResident(RenderEncoderData *data); // gw2 (#153)
  RenderEncoderColorAttachmentData *isClearColorSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderDepthAttachmentData *isClearDepthSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderStencilAttachmentData *isClearStencilSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);

  class ResolveSignatureMatchResult {
  public:
    RenderEncoderColorAttachmentData *src{};
    TextureViewRef dst{};
  };
  ResolveSignatureMatchResult isResolveSignatureMatched(RenderEncoderData *former, ResolveEncoderData *latter);

  std::array<VertexBufferBinding, kVertexBufferSlots> vbuf_;
  Rc<Buffer> ibuf_;

  std::array<ConstantBufferBinding, 14 * kStages> cbuf_;
  std::array<SamplerBinding, 16 * kStages> sampler_;
  std::array<ResourceViewBinding, kSRVBindings * kStages> resview_;

  std::array<UnorderedAccessViewBinding, kUAVBindings> om_uav_;
  std::array<UnorderedAccessViewBinding, kUAVBindings> cs_uav_;

  std::array<StreamOutputBinding, kStreamOutputSlots> so_;

  WMT::Reference<WMT::SamplerState> dummy_sampler_;
  WMTSamplerInfo dummy_sampler_info_;
  WMT::Reference<WMT::Buffer> dummy_cbuffer_;
  void *dummy_cbuffer_host_;
  WMTBufferInfo dummy_cbuffer_info_;

  EncoderData encoder_head = {EncoderType::Null, nullptr, ~0ull};
  EncoderData *encoder_last = &encoder_head;
  EncoderData *encoder_current = nullptr;
  unsigned encoder_count_ = 0;

  // gw2 (#2): set by gw2NotePassDepth, cleared by endPass and after the first DEPTHSRV hit of a pass
  Texture *gw2_pass_depth_ = nullptr;
  uint8_t gw2_pass_dsv_readonly_ = 0;
  void gw2ReportDepthSrv(PipelineStage stage, unsigned slot, uint64_t viewId);
  
  uint64_t encoder_id_ = kParityLane; // actually important to not start from 0
  std::array<WMT::Reference<WMT::Fence>, kParityLane> fence_pool_;
  FenceLocalityCheck fence_locality_;

  uint64_t seq_id_;
  uint64_t frame_id_;

  struct chunk {
    void *ptr;
    size_t underused_times;

    chunk() {
      ptr = malloc(kEncodingContextCPUHeapSize);
      underused_times = 0;
    }
    chunk(const chunk &copy) = delete;
    chunk(chunk &&move) {
      ptr = move.ptr;
      underused_times = move.underused_times;
      move.ptr = nullptr;
    };
    ~chunk() {
      free(ptr);
      ptr = nullptr;
    }
  };
  std::vector<chunk> cpu_buffer_chunks_;
  uint32_t current_buffer_chunk_ = 0;
  void *cpu_buffer_;
  uint64_t cpu_buffer_offset_;

  VisibilityResultOffsetBumpState vro_state_;
  std::vector<Rc<VisibilityResultQuery>> pending_queries_;
  unsigned active_visibility_query_count_ = 0;
  Flags<FeatureCompatibility> compatibility_flag_;
  TimestampQueryState timestamp_state_;
  std::vector<Rc<VisibilityResultQuery> *> deferred_visibility_query_stack_;

  WMT::Reference<WMT::Event> barrier_event_;
  uint64_t barrier_index_ = 0;

  uint64_t intrapass_barrier_control_bits_ = 0;

  bool present_split_ = env::getEnvVar("DXMT_PRESENT_SPLIT") != "0";
  gw2::EncodeCounters gw2_enc_; // gw2 (#4): the encode thread's ENCODE counters
  // gw2 (#271): DXMT_MTL4_SHOWN_WAIT=write's state across chunks (encode thread)
  bool gw2_shown_write_ = gw2::mtl4ShownWaitWrite();
  gw2::ShownWait gw2_shown_;
  // gw2 (#353): DXMT_MTL4_PRESENT_FENCES and the chunk's present-fence record (encode thread); the
  // hooks are defined in dxmt_gw2_present_fences.cpp
  gw2::PresentFences gw2_present_fences_{gw2::mtl4PresentFences()};
  void gw2PresentFencesScan(EncoderData *current, bool deps_counting);
  void gw2PresentFencesRelay(gw2::Mtl4Encoding &cmdbuf, PresentData *data);
  void gw2PresentFencesPresented(PresentData *data, bool mtl3, uint64_t value, bool deps_counting);
  void gw2PresentFencesChunk(gw2::Mtl4Encoding &cmdbuf, QueryReadbacks &readbacks);
  gw2::RebindCounters gw2_rebind_; // gw2 (#30): the encode thread's REBIND counters
  bool skip_rebind_ = gw2::skipRebind(); // gw2 (#30): DXMT_SKIP_REBIND
  bool rebind_logged_ = false;           // gw2 (#30): the first skip is logged
  // gw2 (sl-on-mac): render-pass bandwidth switches and pass dump state (dxmt_gw2_rp_opt.hpp)
  bool elide_dead_store_ = gw2::elideDeadStore();
  bool discard_view_ = gw2::discardViewEnabled();
  bool fold_clear_resolve_ = gw2::foldClearResolve();
  bool dedup_resolve_ = gw2::dedupResolve();
  bool opaque_fs_dontcare_ = gw2::opaqueFullscreenDontCare();
  bool batch_blit_compute_ = gw2::batchBlitCompute() && !gw2::mtl4SerializeParts();
  uint32_t pass_dump_target_ = gw2::passDumpTargetFrame();
  bool pass_timing_ = gw2::passTimingEnabled();
  bool pass_dump_started_ = false;
  bool pass_dump_done_ = false;
  uint32_t pass_dump_chunks_ = 0;
  uint32_t pass_dump_encoders_ = 0;
  std::shared_ptr<gw2::PassTimingFrameAccumulator> pass_timing_accum_;

  CommandQueue& queue_;
};

template <>
inline void
ArgumentEncodingContext::bindOutputBuffer<PipelineStage::Compute>(
    unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice
) {
  auto &entry = cs_uav_[slot];
  entry.texture = {};
  entry.buffer = std::move(buffer);
  entry.viewId = viewId;
  entry.counter = std::move(counter);
  entry.slice = slice;
}
template <>
inline void
ArgumentEncodingContext::bindOutputBuffer<PipelineStage::Pixel>(
    unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice
) {
  auto &entry = om_uav_[slot];
  entry.texture = {};
  entry.buffer = std::move(buffer);
  entry.viewId = viewId;
  entry.counter = std::move(counter);
  entry.slice = slice;
}

template <>
inline void
ArgumentEncodingContext::bindOutputTexture<PipelineStage::Compute>(
    unsigned slot, Rc<Texture> &&texture, uint64_t viewId
) {
  auto &entry = cs_uav_[slot];
  entry.buffer = {};
  entry.texture = std::move(texture);
  entry.viewId = viewId;
}
template <>
inline void
ArgumentEncodingContext::bindOutputTexture<PipelineStage::Pixel>(
    unsigned slot, Rc<Texture> &&texture, uint64_t viewId
) {
  auto &entry = om_uav_[slot];
  entry.buffer = {};
  entry.texture = std::move(texture);
  entry.viewId = viewId;
}

template <PipelineStage stage>
inline void
ArgumentEncodingContext::track(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  auto id = current_encoder->encoder_id_vertex;
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusivePreRaster(
        id, current_encoder->fence_wait_vertex, barrier_state, flags & ResourceAccess::UAV,
        fence_locality_.horizon() // gw2 (#132)
    );
  else
    tracker.accessSharedPreRaster(id, current_encoder->fence_wait_vertex, barrier_state, fence_locality_.horizon());
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Compute>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentEncoder();
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusive(
        currentEncoderId(), current_encoder->fence_wait, barrier_state, flags & ResourceAccess::UAV,
        fence_locality_.horizon() // gw2 (#132)
    );
  else
    tracker.accessShared(currentEncoderId(), current_encoder->fence_wait, barrier_state, fence_locality_.horizon());
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Pixel>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusiveFragment(
        currentEncoderId(), current_encoder->fence_wait, barrier_state, flags & ResourceAccess::UAV,
        fence_locality_.horizon() // gw2 (#132)
    );
  else
    tracker.accessSharedFragment(currentEncoderId(), current_encoder->fence_wait, barrier_state, fence_locality_.horizon());
  return;
}

} // namespace dxmt