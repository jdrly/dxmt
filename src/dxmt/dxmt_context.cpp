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

#include "dxmt_context.hpp"
#include <chrono>
#include "Metal.hpp"
#include "dxmt_command_queue.hpp"
#include "dxmt_deptrack.hpp"
#include "dxmt_format.hpp"
#include "dxmt_gw2_metal4.hpp"
#include "dxmt_gw2_present.hpp"
#include "dxmt_gw2_present_choice.hpp"
#include "dxmt_gw2_residency.hpp"
#include "dxmt_gw2_stats.hpp"
#include "dxmt_names.hpp"
#include "dxmt_occlusion_query.hpp"
#include "dxmt_presenter.hpp"
#include "wsi_platform.hpp"
#include <cstdint>
#include <cfloat>
#include <algorithm>
#include <mutex>
#include <set>
#include <utility>

namespace dxmt {

ArgumentEncodingContext::ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib) :
    device_(device),
    lib(lib),
    emulated_cmd(device, lib, *this),
    clear_rt_cmd(device, *this),
    blit_depth_stencil_cmd(device, lib, *this),
    clear_uav_cmd(device, *this),
    mv_scale_cmd(device, lib, *this),
    tile_barrier_cmd(device, lib, *this),
    timestamp_state_(device),
    queue_(queue) {
  dummy_sampler_info_.support_argument_buffers = true;
  dummy_sampler_info_.border_color = WMTSamplerBorderColorTransparentBlack;
  dummy_sampler_info_.compare_function = WMTCompareFunctionNever;
  dummy_sampler_info_.normalized_coords = true;
  dummy_sampler_info_.r_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.s_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.t_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.min_filter = WMTSamplerMinMagFilterNearest;
  dummy_sampler_info_.mag_filter = WMTSamplerMinMagFilterNearest;
  dummy_sampler_info_.mip_filter = WMTSamplerMipFilterNotMipmapped;
  dummy_sampler_info_.lod_min_clamp = 0.0f;
  dummy_sampler_info_.lod_max_clamp = FLT_MAX;
  dummy_sampler_info_.max_anisotroy = 1;
  dummy_sampler_info_.lod_average = false;
  dummy_sampler_ = device.newSamplerState(dummy_sampler_info_);
  dummy_cbuffer_host_ = wsi::aligned_malloc(65536, DXMT_PAGE_SIZE);
  dummy_cbuffer_info_.length = 65536;
  dummy_cbuffer_info_.memory.set(dummy_cbuffer_host_);
  dummy_cbuffer_info_.options = WMTResourceOptionCPUCacheModeWriteCombined | WMTResourceStorageModeShared |
                                WMTResourceHazardTrackingModeUntracked;
  dummy_cbuffer_ = device.newBuffer(dummy_cbuffer_info_);
  std::memset(dummy_cbuffer_info_.memory.get(), 0, 65536);
  cpu_buffer_chunks_.emplace_back();
  barrier_event_ = device_.newEvent();
  for (unsigned i = 0; i < kParityLane; i++) {
    fence_pool_[i] = device.newFence();
  }
};

ArgumentEncodingContext::~ArgumentEncodingContext() {
  wsi::aligned_free(dummy_cbuffer_host_);
};

template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Ordinary>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Tessellation>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Geometry>(uint32_t slot_mask, uint64_t argument_buffer_offset);

template <PipelineKind kind>
void
ArgumentEncodingContext::encodeVertexBuffers(uint32_t slot_mask, uint64_t offset) {
  struct VERTEX_BUFFER_ENTRY {
    uint64_t buffer_handle;
    uint32_t stride;
    uint32_t length;
  };
  uint32_t max_slot = 32 - __builtin_clz(slot_mask);

  VERTEX_BUFFER_ENTRY *entries = getMappedArgumentBuffer<VERTEX_BUFFER_ENTRY>(offset);

  for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
    if (!(slot_mask & (1 << slot)))
      continue;
    auto &state = vbuf_[slot];
    auto &buffer = state.buffer;
    if (!buffer.ptr()) {
      entries[index].buffer_handle = 0;
      entries[index].stride = 0;
      entries[index++].length = 0;
      continue;
    }
    auto valid_length = buffer->length() > state.offset ? buffer->length() - state.offset : 0;
    auto [buffer_alloc, buffer_offset] =
        access<PipelineStage::Vertex>(buffer, state.offset, valid_length, ResourceAccess::Read);
    entries[index].buffer_handle = buffer_alloc->gpuAddress() + buffer_offset + state.offset;
    entries[index].stride = state.stride;
    entries[index++].length = valid_length;
    // FIXME: did we intended to use the whole buffer?
    makeResident<PipelineStage::Vertex, kind>(buffer.ptr());
  };
  {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
    if constexpr (kind == PipelineKind::Geometry || kind == PipelineKind::Tessellation)
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    else
      cmd.type = WMTRenderCommandSetVertexBufferOffset;
  }
}
struct SO_BUFFER_ENTRY {
  uint64_t buffer_handle;
  uint64_t counter_handle;
};

template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Ordinary>(uint64_t offset) {

  SO_BUFFER_ENTRY *entries = getMappedArgumentBuffer<SO_BUFFER_ENTRY>(offset);

  for (unsigned slot = 0; slot < kStreamOutputSlots; slot++) {
    auto &state = so_[slot];
    auto &buffer = state.buffer;
    if (!buffer.ptr()) {
      entries[slot].buffer_handle = 0;
      entries[slot].counter_handle = 0;
      continue;
    }
    auto [buffer_alloc, buffer_offset] = access<PipelineStage::Vertex>(buffer, state.offset, 0, ResourceAccess::Write);
    entries[slot].buffer_handle = buffer_alloc->gpuAddress() + buffer_offset + state.offset;
    entries[slot].counter_handle = 0; // TODO(stream-output): counter & buffer_filled_size
    makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(buffer.ptr(), false, true);
  };
  {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_STREAM_OUTPUT0;
    cmd.type = WMTRenderCommandSetVertexBufferOffset;
  }

  currentRenderEncoder()->use_emulated_so = 1;
}

template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Tessellation>(uint64_t offset) {
  ERR("unimplemented stream output from tessellation pipeline");
}
template <>
void
ArgumentEncodingContext::encodeStreamOutputBuffers<PipelineKind::Geometry>(uint64_t offset) {
  ERR("unimplemented stream output from geometry pipeline");
}

template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeConstantBuffers(const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT * constant_buffers, uint64_t offset) {
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);

  for (unsigned i = 0; i < reflection->NumConstantBuffers; i++) {
    auto &arg = constant_buffers[i];
    auto slot = 14 * unsigned(stage) + arg.SM50BindingSlot;
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      auto &cbuf = cbuf_[slot];
      if (!cbuf.buffer.ptr()) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_cbuffer_info_.gpu_address;
        makeResident<stage, kind>(dummy_cbuffer_, GetResidencyMask<kind>(stage, true, false));
        continue;
      }
      auto argbuf = cbuf.buffer;
      auto valid_length = argbuf->length() > cbuf.offset ? argbuf->length() - cbuf.offset : 0;
      auto [argbuf_alloc, argbuf_offset] = access<stage>(argbuf, cbuf.offset, valid_length, ResourceAccess::Read);
      encoded_buffer[arg.StructurePtrOffset] = argbuf_alloc->gpuAddress() + argbuf_offset + cbuf.offset;
      makeResident<stage, kind>(argbuf.ptr());
      break;
    }
    default:
      DXMT_UNREACHABLE
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
};

template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);

inline uint64_t
TextureMetadata(uint32_t array_length, float min_lod) {
  return ((uint64_t)array_length << 32) | (uint64_t)std::bit_cast<uint32_t>(min_lod);
}

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeShaderResources(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t offset
) {
  auto BindingCount = reflection->NumArguments;
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);

  auto &UAVBindingSet = stage == PipelineStage::Compute ? cs_uav_ : om_uav_;

  for (unsigned i = 0; i < BindingCount; i++) {
    auto &arg = arguments[i];
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      DXMT_UNREACHABLE
    }
    case SM50BindingType::Sampler: {
      auto slot = 16 * unsigned(stage) + arg.SM50BindingSlot;
      auto &sampler = sampler_[slot].sampler;
      if (unlikely(gw2::lifetime::check())) { // gw2 (#31): referenced by resource ID, never retained
        auto queue = queue_.LifetimeId();
        gw2::lifetime::use(queue, seq_id_, sampler ? sampler->sampler_state : dummy_sampler_, gw2::lifetime::Kind::SamplerState);
        if (sampler)
          gw2::lifetime::use(queue, seq_id_, sampler->sampler_state_cube, gw2::lifetime::Kind::SamplerState);
      }
      if (!sampler) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 1] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 2] = (uint64_t)std::bit_cast<uint32_t>(0.0f);
        break;
      }
      encoded_buffer[arg.StructurePtrOffset] = sampler->sampler_state_handle;
      encoded_buffer[arg.StructurePtrOffset + 1] = sampler->sampler_state_cube_handle;
      encoded_buffer[arg.StructurePtrOffset + 2] = (uint64_t)std::bit_cast<uint32_t>(sampler->lod_bias);
      break;
    }
    case SM50BindingType::SRV: {
      auto slot = 128 * unsigned(stage) + arg.SM50BindingSlot;
      auto &srv = resview_[slot];

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (srv.buffer.ptr()) {
          auto [srv_alloc, offset] = access<stage>(srv.buffer, srv.slice.byteOffset, srv.slice.byteLength, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = srv_alloc->gpuAddress() + offset + srv.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = srv.slice.byteLength;
          makeResident<stage, kind>(srv.buffer.ptr());
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (srv.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, offset] = access<stage>(srv.buffer, srv.viewId, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] =
              ((uint64_t)srv.slice.elementCount << 32) | (uint64_t)(srv.slice.firstElement + offset);
          makeResident<stage, kind>(srv.buffer.ptr(), srv.viewId);
        } else if (srv.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = srv.texture->checkViewUseArray(srv.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          encoded_buffer[arg.StructurePtrOffset] =
              access<stage>(srv.texture, viewIdChecked, ResourceAccess::Read).gpuResourceID;
          encoded_buffer[arg.StructurePtrOffset + 1] = TextureMetadata(srv.texture->arrayLength(viewIdChecked), 0);
          makeResident<stage, kind>(srv.texture.ptr(), viewIdChecked);
          // gw2 (#2): the pass's depth-stencil texture read as a shader resource (null unless DXMT_STATS)
          if constexpr (stage != PipelineStage::Compute) {
            if (unlikely(srv.texture.ptr() == gw2_pass_depth_))
              gw2ReportDepthSrv(stage, arg.SM50BindingSlot, viewIdChecked);
          }
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        assert(0 && "srv can not have counter associated");
      }
      break;
    }
    case SM50BindingType::UAV: {
      auto &uav = UAVBindingSet[arg.SM50BindingSlot];
      bool read = (arg.Flags >> 10) & 1, write = (arg.Flags >> 10) & 2;
      int access_flags =  ((arg.Flags >> 10) & 3) | ResourceAccess::UAV;

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (uav.buffer.ptr()) {
          auto [uav_alloc, offset] = access<stage>(uav.buffer, uav.slice.byteOffset, uav.slice.byteLength, access_flags);
          encoded_buffer[arg.StructurePtrOffset] = uav_alloc->gpuAddress() + offset + uav.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = uav.slice.byteLength;
          makeResident<stage, kind>(uav.buffer.ptr(), read, write);
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (uav.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, offset] = access<stage>(uav.buffer, uav.viewId, access_flags);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] =
              ((uint64_t)uav.slice.elementCount << 32) | (uint64_t)(uav.slice.firstElement + offset);
          makeResident<stage, kind>(uav.buffer.ptr(), uav.viewId, read, write);
        } else if (uav.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = uav.texture->checkViewUseArray(uav.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          encoded_buffer[arg.StructurePtrOffset] = access<stage>(uav.texture, viewIdChecked, access_flags).gpuResourceID;
          encoded_buffer[arg.StructurePtrOffset + 1] = TextureMetadata(uav.texture->arrayLength(viewIdChecked), 0);
          makeResident<stage, kind>(uav.texture.ptr(), viewIdChecked, read, write);
        } else {
          encoded_buffer[arg.StructurePtrOffset] = 0;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        if (uav.counter) {
          auto [counter_alloc, offset] = access<stage>(uav.counter);
          encoded_buffer[arg.StructurePtrOffset + 2] = counter_alloc->gpuAddress() + offset;
          makeResident<stage, kind>(uav.counter.ptr());
        } else {
          /*
           * potentially cause gpu pagefault, even providing a dummy buffer doesn't improve since the returned
           * counter value is likely to be used as an index to another read/write operation.
           */
          encoded_buffer[arg.StructurePtrOffset + 2] = 0;
        }
      }
      break;
    }
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
}

CounterAllocation *
ArgumentEncodingContext::getCounterAllocation(Rc<Counter> const &counter) {
  return queue_.counter_pool.getCurrentAllocation(counter);
}

void
ArgumentEncodingContext::retainAllocation(Allocation* allocation) {
  if (allocation->checkRetained(seq_id_))
    return;
  queue_.Retain(seq_id_, allocation);
}

void
ArgumentEncodingContext::clearColor(Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, WMTClearColor color) {
  assert(!encoder_current);
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = 0;
  encoder_info->color = color;
  SanitizeRTVClearColor(texture->pixelFormat(viewId), encoder_info->color);
  encoder_info->array_length = arrayLength;
  encoder_info->width = texture->width(viewId);
  encoder_info->height = texture->height(viewId);
  encoder_current = encoder_info;

  auto *clear_alloc = texture->current();
  encoder_info->gw2_prev_reader_id = clear_alloc->gw2LastReaderId;
  encoder_info->gw2_prev_writer_id = clear_alloc->gw2LastWriterId;
  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);

  currentFrameStatistics().clear_pass_count++;

  endPass();
}

void
ArgumentEncodingContext::clearDepthStencil(
    Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = flag & DepthStencilPlanarFlags(texture->pixelFormat());
  encoder_info->depth_stencil = {depth, stencil};
  encoder_info->array_length = arrayLength;
  encoder_info->width = texture->width(viewId);
  encoder_info->height = texture->height(viewId);
  encoder_current = encoder_info;

  auto *clear_alloc = texture->current();
  encoder_info->gw2_prev_reader_id = clear_alloc->gw2LastReaderId;
  encoder_info->gw2_prev_writer_id = clear_alloc->gw2LastWriterId;
  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);

  currentFrameStatistics().clear_pass_count++;
  
  endPass();
}

void
ArgumentEncodingContext::resolveTexture(
    Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ResolveEncoderData>();
  encoder_info->type = EncoderType::Resolve;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_current = encoder_info;

  auto *src_alloc = src->current();
  encoder_info->gw2_sole_reader = src_alloc->gw2LastReaderId <= src_alloc->gw2LastWriterId;
  encoder_info->src = access(src, src_view, ResourceAccess::Read);
  encoder_info->dst = access(dst, dst_view, ResourceAccess::Write);

  endPass();
};

void
ArgumentEncodingContext::present(
    Rc<Texture> &texture, Rc<Presenter> &presenter, double after, double deadline, DXMTPresentMetadata metadata
) {
  assert(!encoder_current);
  auto encoder_info = allocate<PresentData>();
  encoder_info->type = EncoderType::Present;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->presenter = presenter;
  encoder_info->after = after;
  encoder_info->deadline = deadline;
  encoder_info->metadata = metadata;

  encoder_current = encoder_info;
  // gw2 (#271): the texture this present reads, for the writes after it (DXMT_MTL4_SHOWN_WAIT=write)
  if (gw2_shown_write_)
    encoder_info->gw2_shown_now = gw2_shown_.presented(texture->current());
  encoder_info->backbuffer = access(texture, texture->fullView, ResourceAccess::Read).texture;
  endPass();
}

void
ArgumentEncodingContext::upscale(Rc<Texture> &texture, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler) {
  assert(!encoder_current);
  auto encoder_info = allocate<SpatialUpscaleData>();
  encoder_info->type = EncoderType::SpatialUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(texture, texture->fullView, ResourceAccess::Read).texture;
  encoder_info->upscaled = access(upscaled, upscaled->fullView, ResourceAccess::Write).texture;
  endPass();
}

void
ArgumentEncodingContext::upscale(
    Rc<Texture> &input, TextureViewKey input_view, Rc<Texture> &output, Rc<SpatialScaler> &scaler
) {
  assert(!encoder_current);
  auto encoder_info = allocate<SpatialUpscaleData>();
  encoder_info->type = EncoderType::SpatialUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(input, input_view, ResourceAccess::Read).texture;
  encoder_info->upscaled = access(output, output->fullView, ResourceAccess::Write).texture;
  endPass();
}

void
ArgumentEncodingContext::upscaleTemporal(
    Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
    Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
) {
  assert(!encoder_current);
  auto encoder_info = allocate<TemporalUpscaleData>();
  encoder_info->type = EncoderType::TemporalUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;
  encoder_info->props = props;

  encoder_current = encoder_info;
  encoder_info->input = access(input, input->fullView, ResourceAccess::Read).texture;
  encoder_info->depth = access(depth, depth->fullView, ResourceAccess::Read).texture;
  encoder_info->motion_vector = access(motion_vector, mvViewId, ResourceAccess::Read).texture;
  encoder_info->output = access(output, output->fullView, ResourceAccess::Write).texture;
  if (exposure) {
    encoder_info->exposure = access(exposure, exposure->fullView, ResourceAccess::Read).texture;
  }
  endPass();
}

void
ArgumentEncodingContext::signalEvent(uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = queue_.event;
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<WaitForEventData>();
  encoder_info->type = EncoderType::WaitForEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

RenderEncoderData *
ArgumentEncodingContext::startRenderPass(
    uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t encoder_argbuf_size
) {
  assert(!encoder_current);
  auto encoder_info = allocate<RenderEncoderData>();
  encoder_info->type = EncoderType::Render;
  encoder_info->encoder_id_vertex = nextEncoderId();
  encoder_info->fence_wait_vertex = {};
  encoder_info->fence_update_vertex = {encoder_info->encoder_id_vertex};
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTRenderCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_info->dsv_planar_flags = dsv_planar_flags;
  encoder_info->dsv_readonly_flags = dsv_readonly_flags;
  encoder_info->render_target_count = render_target_count;
  auto [gpu_buffer_contents, gpu_buffer_, offset] =
      queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size, &encoder_info->allocated_argbuf_resident);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;
  gw2_pass_depth_ = nullptr; // gw2 (#2): gw2NotePassDepth sets it once the pass has its attachments
  encoder_info->gw2_ds_used = dsv_planar_flags; // gw2 (#389): internal passes assume attached planes used; D3D11 clears it

  currentFrameStatistics().render_pass_count++;

  vro_state_.beginEncoder();

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startComputePass(uint64_t encoder_argbuf_size) {
  assert(!encoder_current);
  auto encoder_info = allocate<ComputeEncoderData>();
  encoder_info->type = EncoderType::Compute;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTComputeCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  auto [gpu_buffer_contents, gpu_buffer_, offset] =
      queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size, &encoder_info->allocated_argbuf_resident);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;

  currentFrameStatistics().compute_pass_count++;

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startBlitPass() {
  assert(!encoder_current);
  auto encoder_info = allocate<BlitEncoderData>();
  encoder_info->type = EncoderType::Blit;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTBlitCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_current = encoder_info;

  currentFrameStatistics().blit_pass_count++;

  return encoder_info;
}

void
ArgumentEncodingContext::gw2NotePassDepth(Texture *texture, uint8_t dsv_readonly_flags) {
  if (!gw2::statsEnabled())
    return;
  gw2_pass_depth_ = texture;
  gw2_pass_dsv_readonly_ = dsv_readonly_flags;
}

// gw2 (#2): one DEPTHSRV line per texture (at most kDepthSrvTextures, then one "suppressed" line) whose
// view is the render pass's depth-stencil attachment and is read by a shader in the same pass. The
// check is in encodeShaderResources because each new render pass marks every SRV dirty, so every SRV a
// shader of the pass uses is encoded there at least once; only the shader's own bindings count.
void
ArgumentEncodingContext::gw2ReportDepthSrv(PipelineStage stage, unsigned slot, uint64_t viewId) {
  constexpr size_t kDepthSrvTextures = 64;
  static const char *const stage_names[] = {"vertex", "pixel", "geometry", "hull", "domain", "compute"};
  Texture *texture = gw2_pass_depth_;
  gw2_pass_depth_ = nullptr; // once per pass is enough
  static std::mutex mutex;
  static std::set<Texture *> seen;
  static bool suppressed = false;
  {
    std::lock_guard lock(mutex);
    if (seen.count(texture))
      return;
    if (seen.size() >= kDepthSrvTextures) {
      if (!std::exchange(suppressed, true))
        Logger::info(str::format("DEPTHSRV: more than ", kDepthSrvTextures, " textures, the rest are suppressed"));
      return;
    }
    seen.insert(texture);
  }
  auto planes = [](uint32_t flags) {
    switch (flags & 3) {
    case 1:
      return "depth";
    case 2:
      return "stencil";
    case 3:
      return "depth+stencil";
    default:
      return "none";
    }
  };
  auto usage = texture->usage();
  auto view_format = texture->pixelFormat(TextureViewKey(viewId));
  Logger::info(str::format(
      "DEPTHSRV format=", (WMTPixelFormat)ORIGINAL_FORMAT(texture->pixelFormat()), " size=", texture->width(), "x",
      texture->height(), " pfv=", (usage & WMTTextureUsagePixelFormatView) ? 1 : 0,
      " readonly=", planes(gw2_pass_dsv_readonly_), " stage=", stage_names[(unsigned)stage], " slot=", slot,
      " view=", (WMTPixelFormat)ORIGINAL_FORMAT(view_format), " swizzled=", (view_format & WMTPixelFormatCustomSwizzle) ? 1 : 0,
      " aspect=", planes(DepthStencilPlanarFlags(view_format))
  ));
}

void
ArgumentEncodingContext::endPass() {
  assert(encoder_current);
  gw2_pass_depth_ = nullptr; // gw2 (#2)
  encoder_last->next = encoder_current;
  encoder_last = encoder_current;

  if (encoder_current->id != ~0ull) {
    if (encoder_current->type == EncoderType::Render) {
      vro_state_.endEncoder();
      auto render_encoder = static_cast<RenderEncoderData *>(encoder_current);

      if (render_encoder->depth.attachment && !(render_encoder->dsv_readonly_flags & 1))
        access<PipelineStage::Pixel>(
            render_encoder->depth.attachment->allocation->descriptor, render_encoder->depth.attachment->key,
            ResourceAccess::Write
        );
      if (render_encoder->stencil.attachment && !(render_encoder->dsv_readonly_flags & 2))
        access<PipelineStage::Pixel>(
            render_encoder->stencil.attachment->allocation->descriptor, render_encoder->stencil.attachment->key,
            ResourceAccess::Write
        );

      render_encoder->fence_wait_vertex =
          fence_locality_.collectAndSimplifyWaits(render_encoder->fence_wait_vertex, render_encoder->encoder_id_vertex);
      encoder_current->gw2_checkpoint = fence_locality_.lastWasCheckpoint(); // gw2 (#132)
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id, true);
      encoder_current->gw2_checkpoint |= fence_locality_.lastWasCheckpoint();
    } else {
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id);
      encoder_current->gw2_checkpoint = fence_locality_.lastWasCheckpoint(); // gw2 (#132)
    }
  }

  encoder_current = nullptr;
  encoder_count_++;
}

std::pair<WMT::Buffer, size_t>
ArgumentEncodingContext::allocateTempBuffer(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer(seq_id_, size, alignment);
};

AllocatedTempBufferSlice
ArgumentEncodingContext::allocateTempBuffer1(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer1(seq_id_, size, alignment);
};

void
ArgumentEncodingContext::beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->begin(seq_id_, vro_state_.getNextReadOffset());
  active_visibility_query_count_++;
  pending_queries_.push_back(std::move(query));
}
void
ArgumentEncodingContext::endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->end(seq_id_, vro_state_.getNextReadOffset());
  assert(active_visibility_query_count_);
  active_visibility_query_count_--;
}
void
ArgumentEncodingContext::bumpVisibilityResultOffset() {
  auto render_encoder = currentRenderEncoder();
  render_encoder->use_visibility_result = render_encoder->use_visibility_result || bool(active_visibility_query_count_);

  uint64_t offset;
  if (vro_state_.tryGetNextWriteOffset(active_visibility_query_count_, offset)) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setvisibilitymode>();
    cmd.type = WMTRenderCommandSetVisibilityMode;
    if (~offset == 0) {
      cmd.mode = WMTVisibilityResultModeDisabled;
      cmd.offset = 0;
    } else {
      cmd.mode = WMTVisibilityResultModeCounting;
      cmd.offset = offset << 3;
    }
  }
}

FrameStatistics&
ArgumentEncodingContext::currentFrameStatistics() {
  return queue_.statistics.at(frame_id_);
}

void
ArgumentEncodingContext::sampleTimestamp(Rc<TimestampQuery> &&query) {
  assert(!encoder_current);
  if (encoder_last && encoder_last->type == EncoderType::SampleTimestamp) {
    timestamp_state_.coalesceQuery(query.ptr());
    static_cast<SampleTimestampData *>(encoder_last)->queries.push_back(std::move(query));
    return;
  }
  auto encoder_info = allocate<SampleTimestampData>();
  encoder_info->type = EncoderType::SampleTimestamp;
  encoder_info->id = ~0ull;
  encoder_info->readback_index = timestamp_state_.addQuery(query.ptr());
  encoder_info->queries = {};
  encoder_info->queries.push_back(std::move(query));

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::markTimestamp(Rc<TimestampQuery> &&query) {
  // gw2 (#24): no encoder and no pass end; an open pass (encoder_current) stays open
  timestamp_state_.markQuery(query.ptr(), 2 * uint64_t(encoder_count_) + (encoder_current ? 1 : 0));
}

void
ArgumentEncodingContext::resolveComputePassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Compute);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_memory_barrier>();
    cmd.type = WMTComputeCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    barrier_state.barrierSet = 0;
  }
}

void
ArgumentEncodingContext::resolveRenderPassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Render);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierPreRasterAfterFragmentSet & ~intrapass_barrier_control_bits_) {
    // TODO(barrier): encoder split
    WARN("A fragment-vertex barrier is omitted");
    barrier_state.barrierSet = 0;
    barrier_state.barrierPreRasterSet = 0;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
    barrier_state.barrierPreRasterAfterFragmentSet = 0;
    return;
  }
  // Individual barriers
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    tile_barrier_cmd.dispatch();
    barrier_state.barrierSet = 0;
  }
  if (barrier_state.barrierPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStagePreRaster;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierPreRasterSet = 0;
  }
  if (barrier_state.barrierFragmentAfterPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStageFragment;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
  }
}

void
ArgumentEncodingContext::$$setEncodingContext(uint64_t seq_id, uint64_t frame_id) {
  current_buffer_chunk_ = 0;
  cpu_buffer_ = cpu_buffer_chunks_[current_buffer_chunk_].ptr;
  cpu_buffer_offset_ = 0;
  seq_id_ = seq_id;
  frame_id_ = frame_id;
}

// gw2 (#4): an attachment's bytes per pixel in one aspect, samples included. Uncompressed: an upper
// bound, since lossless compression and memoryless targets move less.
static uint64_t
gw2PixelBytes(TextureView *view, gw2::Aspect aspect) {
  auto texture = view->allocation->descriptor;
  uint32_t texel;
  switch (aspect) {
  case gw2::Aspect::Color:
    texel = MTLGetTexelSize(texture->pixelFormat());
    break;
  case gw2::Aspect::Depth:
    texel = texture->pixelFormat() == WMTPixelFormatDepth16Unorm ? 2 : 4;
    break;
  default:
    texel = 1;
    break;
  }
  return uint64_t(texel) * std::max(texture->sampleCount(), 1u);
}

// gw2 (#4, #389): whether a store action writes the attachment itself
static bool
gw2StoresAttachment(WMTStoreAction store) {
  return store == WMTStoreActionStore || store == WMTStoreActionStoreAndMultisampleResolve;
}

// gw2 (#4, #389): ENCODE's loadMB/storeMB, deadstoreMB, unusedMB and passes for one render pass:
// the render area times each attachment's pixel size, for a Load action and for a store (a resolve
// adds the resolved target).
void
ArgumentEncodingContext::gw2CountAttachments(RenderEncoderData *data) {
  uint64_t area = uint64_t(data->render_target_width) * data->render_target_height *
                  std::max<uint32_t>(data->render_target_array_length, 1);
  for (unsigned i = 0; i < data->colors.size(); i++) {
    auto &color = data->colors[i];
    if (!color.attachment)
      continue;
    uint64_t bytes = area * gw2PixelBytes(color.attachment.ptr(), gw2::Aspect::Color);
    uint64_t resolve_bytes = 0;
    if (color.resolve_attachment && (color.store_action == WMTStoreActionMultisampleResolve ||
                                     color.store_action == WMTStoreActionStoreAndMultisampleResolve))
      resolve_bytes = area * gw2PixelBytes(color.resolve_attachment.ptr(), gw2::Aspect::Color);
    gw2_enc_.countColorAttachment(
        bytes, color.load_action == WMTLoadActionLoad, gw2StoresAttachment(color.store_action),
        (data->gw2_dead_color_store & (1u << i)) != 0, resolve_bytes
    );
  }
  if (data->depth.attachment) {
    uint64_t bytes = area * gw2PixelBytes(data->depth.attachment.ptr(), gw2::Aspect::Depth);
    gw2_enc_.countDepthStencilPlane(
        gw2::Aspect::Depth, bytes, data->depth.load_action == WMTLoadActionLoad,
        gw2StoresAttachment(data->depth.store_action), data->depth.load_action == WMTLoadActionClear,
        (data->gw2_ds_used & gw2::kDepthPlane) != 0
    );
  }
  if (data->stencil.attachment) {
    uint64_t bytes = area * gw2PixelBytes(data->stencil.attachment.ptr(), gw2::Aspect::Stencil);
    gw2_enc_.countDepthStencilPlane(
        gw2::Aspect::Stencil, bytes, data->stencil.load_action == WMTLoadActionLoad,
        gw2StoresAttachment(data->stencil.store_action), data->stencil.load_action == WMTLoadActionClear,
        (data->gw2_ds_used & gw2::kStencilPlane) != 0
    );
  }
}

void
ArgumentEncodingContext::gw2DiscardView(
    Rc<Texture> const &texture, uint64_t view_id, uint32_t depth_plane, uint32_t width, uint32_t height,
    uint32_t array_length, uint8_t planes
) {
  if (!discard_view_ || !texture || !planes)
    return;
  auto *alloc = texture->current();
  auto &view = texture->view(view_id, alloc);
  if (encoder_last != &encoder_head) {
    if (encoder_last->type == EncoderType::Render) {
      auto *prev = static_cast<RenderEncoderData *>(encoder_last);
      if (gw2::tryElideDiscardOnRender(
              prev, &view, depth_plane, width, height, array_length, planes, alloc->gw2LastReaderId,
              alloc->gw2LastWriterId, WMTStoreActionStore, WMTStoreActionDontCare,
              WMTStoreActionStoreAndMultisampleResolve, WMTStoreActionMultisampleResolve
          ))
        gw2::discardViewActed();
    } else if (encoder_last->type == EncoderType::Resolve) {
      auto *prev = static_cast<ResolveEncoderData *>(encoder_last);
      if (prev->src) {
        auto *src_desc = prev->src->allocation->descriptor;
        if (gw2::tryElideDiscardOnResolve(
                prev, &view, width, height, array_length, src_desc->width(prev->src->key),
                src_desc->height(prev->src->key), src_desc->arrayLength(prev->src->key), planes,
                alloc->gw2LastReaderId, alloc->gw2LastWriterId
            ))
          gw2::discardViewActed();
      }
    }
  }
  alloc->gw2PendingDiscard.set(view_id, depth_plane, planes);
}

uint8_t
ArgumentEncodingContext::gw2ConsumePendingDiscard(
    Rc<Texture> const &texture, uint64_t view_id, uint32_t depth_plane, uint8_t planes
) {
  if (!discard_view_ || !texture || !planes)
    return 0;
  uint8_t matched = texture->current()->gw2PendingDiscard.consume(view_id, depth_plane, planes);
  if (matched)
    gw2::discardViewActed();
  return matched;
}

static uint32_t
gw2CountRenderDraws(const wmtcmd_base *head) {
  uint32_t draws = 0;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    switch (cmd->type) {
    case WMTRenderCommandDraw:
    case WMTRenderCommandDrawIndexed:
    case WMTRenderCommandDrawIndirect:
    case WMTRenderCommandDrawIndexedIndirect:
    case WMTRenderCommandDrawMeshThreadgroups:
    case WMTRenderCommandDrawMeshThreadgroupsIndirect:
    case WMTRenderCommandDXMTGeometryDraw:
    case WMTRenderCommandDXMTGeometryDrawIndexed:
    case WMTRenderCommandDXMTGeometryDrawIndirect:
    case WMTRenderCommandDXMTGeometryDrawIndexedIndirect:
    case WMTRenderCommandDXMTTessellationMeshDraw:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexed:
    case WMTRenderCommandDXMTTessellationMeshDrawIndirect:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect:
      draws++;
      break;
    default:
      break;
    }
  }
  return draws;
}

static uint32_t
gw2CountComputeDispatches(const wmtcmd_base *head) {
  uint32_t dispatches = 0;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    switch (cmd->type) {
    case WMTComputeCommandDispatch:
    case WMTComputeCommandDispatchIndirect:
    case WMTComputeCommandDispatchThreads:
      dispatches++;
      break;
    default:
      break;
    }
  }
  return dispatches;
}

static uint32_t
gw2CountBlitCommands(const wmtcmd_base *head) {
  uint32_t cmds = 0;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    if (cmd->type != WMTBlitCommandNop)
      cmds++;
  }
  return cmds;
}

void
ArgumentEncodingContext::gw2DumpChunkPasses(EncoderData **encoders, unsigned encoder_count, uint64_t seq_id) {
  if (pass_dump_done_ || !pass_dump_target_ || frame_id_ < pass_dump_target_)
    return;
  if (frame_id_ > pass_dump_target_) {
    if (pass_dump_started_)
      Logger::info(gw2::formatPassDumpEnd(pass_dump_target_, pass_dump_encoders_, pass_dump_chunks_));
    pass_dump_done_ = true;
    return;
  }
  if (!pass_dump_started_) {
    pass_dump_started_ = true;
    Logger::info(gw2::formatPassDumpBegin(frame_id_, elide_dead_store_, discard_view_));
  }
  uint32_t surviving = 0;
  for (unsigned k = 0; k < encoder_count; k++) {
    if (encoders[k]->type != EncoderType::Null)
      surviving++;
  }
  Logger::info(gw2::formatPassDumpChunk(frame_id_, pass_dump_chunks_++, seq_id, surviving, encoder_count));
  for (unsigned k = 0; k < encoder_count; k++) {
    EncoderData *enc = encoders[k];
    if (enc->type == EncoderType::Null)
      continue;
    uint32_t idx = pass_dump_encoders_++;
    switch (enc->type) {
    case EncoderType::Render: {
      auto *data = static_cast<RenderEncoderData *>(enc);
      gw2::PassDumpRenderInfo info{};
      info.frame = frame_id_;
      info.index = idx;
      info.draws = gw2CountRenderDraws(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      info.width = data->render_target_width;
      info.height = data->render_target_height;
      info.layers = data->render_target_array_length;
      info.samples = data->default_raster_sample_count;
      info.merged = data->gw2_merged_count;
      info.ds_used = data->gw2_ds_used;
      info.dead_store = data->gw2_dead_color_store;
      for (unsigned i = 0; i < data->colors.size(); i++) {
        const auto &c = data->colors[i];
        if (!c.attachment)
          continue;
        auto *tex = c.attachment->allocation->descriptor;
        info.samples = std::max(info.samples, tex->sampleCount());
        auto &slot = info.colors[i];
        slot.active = true;
        slot.format = uint32_t(tex->pixelFormat(c.attachment->key));
        slot.load = uint32_t(c.load_action);
        slot.store = uint32_t(c.store_action);
        if (c.resolve_attachment) {
          slot.has_resolve = true;
          auto *rtex = c.resolve_attachment->allocation->descriptor;
          slot.resolve_format = uint32_t(rtex->pixelFormat(c.resolve_attachment->key));
        }
      }
      if (data->depth.attachment) {
        auto *tex = data->depth.attachment->allocation->descriptor;
        info.samples = std::max(info.samples, tex->sampleCount());
        info.depth.active = true;
        info.depth.format = uint32_t(tex->pixelFormat(data->depth.attachment->key));
        info.depth.load = uint32_t(data->depth.load_action);
        info.depth.store = uint32_t(data->depth.store_action);
      }
      if (data->stencil.attachment) {
        auto *tex = data->stencil.attachment->allocation->descriptor;
        info.samples = std::max(info.samples, tex->sampleCount());
        info.stencil.active = true;
        info.stencil.format = uint32_t(tex->pixelFormat(data->stencil.attachment->key));
        info.stencil.load = uint32_t(data->stencil.load_action);
        info.stencil.store = uint32_t(data->stencil.store_action);
      }
      Logger::info(gw2::formatPassDumpRender(info));
      break;
    }
    case EncoderType::Clear: {
      auto *data = static_cast<ClearEncoderData *>(enc);
      uint32_t samples = 1, fmt = 0;
      if (data->attachment) {
        auto *tex = data->attachment->allocation->descriptor;
        samples = tex->sampleCount();
        fmt = uint32_t(tex->pixelFormat(data->attachment->key));
      }
      Logger::info(
          gw2::formatPassDumpClear(frame_id_, idx, data->width, data->height, data->array_length, samples, fmt, data->clear_dsv)
      );
      break;
    }
    case EncoderType::Resolve: {
      auto *data = static_cast<ResolveEncoderData *>(enc);
      uint32_t w = 0, h = 0, samples = 1, sfmt = 0, dfmt = 0;
      if (data->src) {
        auto *tex = data->src->allocation->descriptor;
        w = tex->width(data->src->key);
        h = tex->height(data->src->key);
        samples = tex->sampleCount();
        sfmt = uint32_t(tex->pixelFormat(data->src->key));
      }
      if (data->dst) {
        auto *tex = data->dst->allocation->descriptor;
        dfmt = uint32_t(tex->pixelFormat(data->dst->key));
      }
      bool elide_src = (elide_dead_store_ && data->gw2_dead_src_store) || (discard_view_ && data->gw2_discarded_src);
      uint32_t store =
          uint32_t(elide_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve);
      Logger::info(gw2::formatPassDumpResolve(
          frame_id_, idx, w, h, samples, sfmt, dfmt, store, data->gw2_dead_src_store || data->gw2_discarded_src
      ));
      break;
    }
    case EncoderType::Compute: {
      auto *data = static_cast<ComputeEncoderData *>(enc);
      uint32_t dispatches = gw2CountComputeDispatches(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Compute", std::format("dispatches={}", dispatches)));
      break;
    }
    case EncoderType::Blit: {
      auto *data = static_cast<BlitEncoderData *>(enc);
      uint32_t cmds = gw2CountBlitCommands(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Blit", std::format("cmds={}", cmds)));
      break;
    }
    case EncoderType::Present: {
      bool split = present_split_ && k > 0;
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Present", std::format("split={}", int(split))));
      break;
    }
    case EncoderType::SignalEvent: {
      auto *data = static_cast<SignalEventData *>(enc);
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Event", std::format("op=signal val={}", data->value)));
      break;
    }
    case EncoderType::WaitForEvent: {
      auto *data = static_cast<WaitForEventData *>(enc);
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Event", std::format("op=wait val={}", data->value)));
      break;
    }
    case EncoderType::SpatialUpscale:
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Upscale", "kind=spatial"));
      break;
    case EncoderType::TemporalUpscale:
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Upscale", "kind=temporal"));
      break;
    case EncoderType::SampleTimestamp: {
      auto *data = static_cast<SampleTimestampData *>(enc);
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Timestamp", std::format("queries={}", data->queries.size())));
      break;
    }
    case EncoderType::Null:
      break;
    }
  }
}

// gw2 (#153): every attachment the pass info names (colors, resolves, depth, stencil) is in the device's
// residency set, on Metal 4 (Metal 4's replay then leaves them out of the chunk's set)
bool
ArgumentEncodingContext::gw2AttachmentsResident(RenderEncoderData *data) {
  if (!gw2::mtl4DeviceResidency())
    return false;
  auto resident = [](const TextureViewRef &view) {
    return !view || (view->allocation && view->allocation->gw2Resident);
  };
  for (auto &color : data->colors)
    if (!resident(color.attachment) || !resident(color.resolve_attachment))
      return false;
  return resident(data->depth.attachment) && resident(data->stencil.attachment);
}

// gw2 (#4): ENCODE's enc= kind of a (non-null) encoder
static gw2::Enc
gw2EncoderKind(EncoderType type) {
  switch (type) {
  case EncoderType::Null: // not counted; the caller skips it
  case EncoderType::Render:
    return gw2::Enc::Render;
  case EncoderType::Compute:
    return gw2::Enc::Compute;
  case EncoderType::Blit:
    return gw2::Enc::Blit;
  case EncoderType::Clear:
    return gw2::Enc::Clear;
  case EncoderType::Resolve:
    return gw2::Enc::Resolve;
  case EncoderType::Present:
    return gw2::Enc::Present;
  case EncoderType::SpatialUpscale:
  case EncoderType::TemporalUpscale:
    return gw2::Enc::Upscale;
  case EncoderType::SignalEvent:
  case EncoderType::WaitForEvent:
    return gw2::Enc::Event;
  case EncoderType::SampleTimestamp:
    return gw2::Enc::Timestamp;
  }
  return gw2::Enc::Render;
}

constexpr unsigned kEncoderOptimizerThreshold = 64;

QueryReadbacks
ArgumentEncodingContext::flushCommands(WMT::CommandBuffer &cmdbuf, uint64_t seqId, uint64_t event_seq_id) {
  return flushCommandsImpl(cmdbuf, seqId, event_seq_id);
}

// gw2 (#32): Metal 4
QueryReadbacks
ArgumentEncodingContext::flushCommands(gw2::Mtl4Encoding &encoding, uint64_t seqId, uint64_t event_seq_id) {
  return flushCommandsImpl(encoding, seqId, event_seq_id);
}

// gw2 (#32): what the Metal 4 path can't encode yet, once per kind (an error: it draws wrong)
void
ArgumentEncodingContext::gw2Metal4Unsupported(const char *what) {
  static std::mutex mutex;
  static std::vector<std::string> seen;
  std::lock_guard lock(mutex);
  if (std::find(seen.begin(), seen.end(), what) != seen.end())
    return;
  seen.emplace_back(what);
  ERR("Metal 4: ", what, " isn't supported on the Metal 4 path; skipped (its fences still pass)");
}

// gw2 (#32): one body for both paths. CommandBuffer is WMT::CommandBuffer (Metal 3, upstream's code
// as before) or gw2::Mtl4Encoding (Metal 4), which has the same encoder and event calls; the few
// steps that differ are under `if constexpr (kMetal4)`.
template <typename CommandBuffer>
QueryReadbacks
ArgumentEncodingContext::flushCommandsImpl(CommandBuffer &cmdbuf, uint64_t seqId, uint64_t event_seq_id) {
  constexpr bool kMetal4 = std::is_same_v<CommandBuffer, gw2::Mtl4Encoding>;
  assert(!encoder_current);

  unsigned encoder_count = encoder_count_;
  unsigned encoder_index = 0;
  EncoderData **encoders =
      reinterpret_cast<EncoderData **>(allocate_cpu_heap(sizeof(EncoderData *) * encoder_count, alignof(EncoderData *))
      );

  {
    EncoderData *current = encoder_head.next;
    while (current) {
      encoders[encoder_index++] = current;
      current = current->next;
    }
    assert(encoder_index == encoder_count);
  }

  // gw2 (#132): DEPS times the relation scan and counts the fences the encoders emit after it
  const bool deps_counting = fence_locality_.counting();
  const auto deps_t0 = deps_counting ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  uint64_t deps_checks = 0;
  if (encoder_count > 1) {
    unsigned j, i;
    for (j = encoder_count - 2; j != ~0u; j--) {
      // TODO(fences): we don't actively move encoders other than clear and render
      if (encoders[j]->type != EncoderType::Clear && encoders[j]->type != EncoderType::Render &&
          !((gw2_enc_.on || elide_dead_store_) && encoders[j]->type == EncoderType::Resolve))
        continue;
      for (i = j + 1; i < encoder_count; i++) {
        if (encoders[i]->type == EncoderType::Null)
          continue;
        deps_checks++;
        if (checkEncoderRelation(encoders[j], encoders[i]) == DXMT_ENCODER_LIST_OP_SYNCHRONIZE)
          break;
      }
    }
  }
  if (deps_counting) {
    auto &counters = dependencyCounters();
    counters.relation_ns.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - deps_t0).count(),
        std::memory_order_relaxed
    );
    counters.relation_checks.fetch_add(deps_checks, std::memory_order_relaxed);
    uint64_t encoded = 0, waits = 0, updates = 0, checkpoint_waits = 0;
    for (unsigned k = 0; k < encoder_count; k++) {
      auto *data = encoders[k];
      if (data->type == EncoderType::Null)
        continue;
      uint32_t w, u;
      if (data->type == EncoderType::Render) {
        auto *render = static_cast<RenderEncoderData *>(data);
        w = emittedFences(render->fence_wait, &render->fence_wait_vertex);
        u = emittedFences(render->fence_update, &render->fence_update_vertex);
      } else {
        w = emittedFences(data->fence_wait);
        u = emittedFences(data->fence_update);
      }
      encoded++;
      waits += w;
      updates += u;
      if (data->gw2_checkpoint)
        checkpoint_waits += w;
    }
    counters.encoded.fetch_add(encoded, std::memory_order_relaxed);
    counters.waits.fetch_add(waits, std::memory_order_relaxed);
    counters.updates.fetch_add(updates, std::memory_order_relaxed);
    counters.checkpoint_waits.fetch_add(checkpoint_waits, std::memory_order_relaxed);
  }

  QueryReadbacks readbacks{};

  if (auto count = vro_state_.reset()) {
    readbacks.visibility = std::make_unique<VisibilityResultReadback>(
        device_, seqId, count, pending_queries_
    );
  }
  std::erase_if(pending_queries_, [=](auto &query) -> bool { return query->queryEndAt() == seqId; });

  if constexpr (!kMetal4) { // gw2 (#32): Metal 4 makes them from its commits, after the encoders
    readbacks.timestamp = timestamp_state_.flush(cmdbuf, frame_id_);
    readbacks.timestamp_estimate = timestamp_state_.flushEstimated(cmdbuf, 2 * uint64_t(encoder_count), frame_id_); // gw2 (#24)
  }

  // gw2 (#4): ENCODE's counters, only with DXMT_STATS
  bool gw2_stats = gw2_enc_.on;
  // gw2 (#31): DXMT_LIFETIME_CHECK stamps everything this chunk's command buffers use
  using LtKind = gw2::lifetime::Kind;
  using LtEncoder = gw2::lifetime::Encoder;
  const bool lt_on = gw2::lifetime::check(); // a compile-time false without the diagnostic build
  // gw2 (#31, #69): what a retained command buffer would hold, the chunk holds (CommandQueue::Hold)
  // when the queue's retention policy says so: DXMT_UNRETAINED=1, the check or Metal 4. Otherwise the
  // encoder data releases it here and the command buffer holds it.
  const uint32_t lt_queue = queue_.LifetimeId();
  auto lt = [&](obj_handle_t object, LtKind kind) { gw2::lifetime::use(lt_queue, seqId, object, kind); };
  if (lt_on) {
    for (auto &fence : fence_pool_) // the fences of this context's pool, any of which the chunk may use
      lt(fence, LtKind::Fence);
    lt(queue_.event, LtKind::Event);
    if (readbacks.visibility)
      lt(readbacks.visibility->visibility_result_heap, LtKind::Buffer);
    if (readbacks.timestamp && readbacks.timestamp->sampleBuffer())
      lt(readbacks.timestamp->sampleBuffer(), LtKind::CounterSampleBuffer);
  }

  if (elide_dead_store_) {
    for (unsigned k = 0; k < encoder_count; k++) {
      if (encoders[k]->type != EncoderType::Render)
        continue;
      auto *data = static_cast<RenderEncoderData *>(encoders[k]);
      if (!data->gw2_dead_color_store)
        continue;
      for (unsigned c = 0; c < data->colors.size(); c++) {
        if ((data->gw2_dead_color_store & (1u << c)) &&
            gw2::elideDeadStoreAction(
                data->colors[c].store_action, WMTStoreActionStore, WMTStoreActionDontCare,
                WMTStoreActionStoreAndMultisampleResolve, WMTStoreActionMultisampleResolve
            ))
          gw2::deadStoreElided();
      }
    }
  }
  if (unlikely(pass_dump_target_ != 0 && !pass_dump_done_))
    gw2DumpChunkPasses(encoders, encoder_count, seqId);

  if constexpr (kMetal4)
    gw2_present_fences_.begin(encoder_count); // gw2 (#353)
  while (encoder_index) {
    auto current = encoders[encoder_count - encoder_index];
    if constexpr (kMetal4) {
      cmdbuf.setPosition(2 * uint64_t(encoder_count - encoder_index)); // gw2 (#32): timestamp segments
      // gw2 (#271): DXMT_MTL4_SHOWN_WAIT=write: the first encoder that writes the texture a present read
      // waits for that present's `shown` (a merged-away encoder is Null and passed its flag on)
      if (current->gw2_shown_wait && current->type != EncoderType::Null && cmdbuf.queue().metal3Present()) {
        if (uint64_t value = gw2_shown_.waitBefore()) {
          cmdbuf.waitShown(value);
          gw2::metal4ShownWaited(encoder_count - encoder_index, encoder_count);
          gw2_present_fences_.shownWaited(encoder_count - encoder_index, value); // gw2 (#353)
        }
      }
      gw2PresentFencesScan(current, deps_counting); // gw2 (#353)
    }
    // gw2 (#4): the Metal encoders as they are encoded, after the optimizer's merges
    if (gw2_stats && current->type != EncoderType::Null) {
      gw2_enc_.encoders[(unsigned)gw2EncoderKind(current->type)]++;
      gw2_enc_.chunk_encoders++;
    }
    switch (current->type) {
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      WMTRenderPassInfo render_pass_info;
      WMT::InitializeRenderPassInfo(render_pass_info);
      {
        for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
          auto &color_data = data->colors[i];
          if (!color_data.attachment)
            continue;
          auto &color_info = render_pass_info.colors[i];
          color_info.texture = color_data.attachment.texture();
          color_info.load_action = color_data.load_action;
          color_info.store_action = color_data.store_action;
          color_info.level = color_data.level;
          color_info.slice = color_data.slice;
          color_info.depth_plane = color_data.depth_plane;
          color_info.clear_color = color_data.clear_color;
          color_info.resolve_texture = color_data.resolve_attachment.texture();
          color_info.resolve_level = color_data.resolve_level;
          color_info.resolve_slice = color_data.resolve_slice;
          color_info.resolve_depth_plane = color_data.resolve_depth_plane;
        }
        if (data->depth.attachment) {
          auto &depth_info = render_pass_info.depth;
          auto &depth_data = data->depth;
          depth_info.texture = depth_data.attachment.texture();
          depth_info.load_action = depth_data.load_action;
          depth_info.store_action = depth_data.store_action;
          depth_info.level = depth_data.level;
          depth_info.slice = depth_data.slice;
          depth_info.depth_plane = depth_data.depth_plane;
          depth_info.clear_depth = depth_data.clear_depth;
        }
        if (data->stencil.attachment) {
          auto &stencil_info = render_pass_info.stencil;
          auto &stencil_data = data->stencil;
          stencil_info.texture = stencil_data.attachment.texture();
          stencil_info.load_action = stencil_data.load_action;
          stencil_info.store_action = stencil_data.store_action;
          stencil_info.level = stencil_data.level;
          stencil_info.slice = stencil_data.slice;
          stencil_info.depth_plane = stencil_data.depth_plane;
          stencil_info.clear_stencil = stencil_data.clear_stencil;
        }
        render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
        render_pass_info.render_target_array_length = data->render_target_array_length;
        render_pass_info.render_target_width = data->render_target_width;
        render_pass_info.render_target_height = data->render_target_height;
      }
      if (data->use_visibility_result) {
        assert(readbacks.visibility);
        render_pass_info.visibility_buffer = readbacks.visibility->visibility_result_heap;
      }
      if (gw2_stats)
        gw2CountAttachments(data);
      auto gpu_buffer_ = data->allocated_argbuf;
      if (lt_on) { // gw2 (#31)
        for (auto &color : render_pass_info.colors) {
          lt(color.texture, LtKind::Texture);
          lt(color.resolve_texture, LtKind::Texture);
        }
        lt(render_pass_info.depth.texture, LtKind::Texture);
        lt(render_pass_info.stencil.texture, LtKind::Texture);
        lt(gpu_buffer_, LtKind::Buffer);
        for (auto &task : data->gs_arg_marshal_tasks) {
          lt(task.draw_arguments, LtKind::Buffer);
          lt(task.dispatch_arguments_buffer, LtKind::Buffer);
        }
        for (auto &task : data->ts_arg_marshal_tasks) {
          lt(task.draw_arguments, LtKind::Buffer);
          lt(task.dispatch_arguments_buffer, LtKind::Buffer);
        }
        gw2::lifetime::useCommands(lt_queue, seqId, (const wmtcmd_base *)&data->cmd_head, LtEncoder::Render);
      }
      auto encoder = [&] {
        if constexpr (kMetal4) // gw2 (#153): attachments the device's residency set holds stay out of the chunk's
          return cmdbuf.renderCommandEncoder(
              render_pass_info, gw2AttachmentsResident(data) ? WMT_MTL4_NO_ATTACHMENT_RESIDENCY : 0
          );
        else
          return cmdbuf.renderCommandEncoder(render_pass_info);
      }();
      data->fence_wait.forEach(
          data->fence_wait_vertex, // if a fence is waited pre-raster, no need to wait again at fragment
          [&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStagePreRaster); },
          [&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); }
      );
      uint16_t argbuf_flags = data->allocated_argbuf_resident ? WMT_CMD_RESIDENT : 0; // gw2 (#153)
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER, argbuf_flags);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER, argbuf_flags);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE, argbuf_flags);
      if (data->use_emulated_so)
        encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_STREAM_OUTPUT0, argbuf_flags);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER, argbuf_flags);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE, argbuf_flags);
      if constexpr (kMetal4) { // gw2 (#32): mesh draws through the replay, untested on Metal 4
        if (data->use_geometry)
          gw2::metal4Untested("geometry shader emulation");
        if (data->use_tessellation)
          gw2::metal4Untested("tessellation emulation");
      }
      if (data->use_geometry || data->use_tessellation) {
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER, argbuf_flags);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS, argbuf_flags);
        if (data->use_tessellation) {
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER2, argbuf_flags);
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE2, argbuf_flags);
        }
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER, argbuf_flags);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE, argbuf_flags);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER, argbuf_flags);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE, argbuf_flags);
      }
      if (data->gs_arg_marshal_tasks.size()) {
        auto task_count = data->gs_arg_marshal_tasks.size();
        struct GS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint32_t vertex_count_per_warp;
          uint32_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(GS_MARSHAL_TASK) * task_count);
        lt(task_data_buffer, LtKind::Buffer); // gw2 (#31)
        auto tasks_data = (GS_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->gs_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].vertex_count_per_warp = task.vertex_count_per_warp;
          tasks_data[i].end_of_command = 0;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        if (gw2_stats)
          gw2_enc_.use_resource += 2 * task_count; // gw2 (#4)
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalGSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->ts_arg_marshal_tasks.size()) {
        auto task_count = data->ts_arg_marshal_tasks.size();
        struct TS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint16_t control_point_count;
          uint16_t patch_per_group;
          uint32_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(TS_MARSHAL_TASK) * task_count);
        lt(task_data_buffer, LtKind::Buffer); // gw2 (#31)
        auto tasks_data = (TS_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->ts_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].control_point_count = task.control_point_count;
          tasks_data[i].patch_per_group = task.patch_per_group;
          tasks_data[i].end_of_command = 0;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        if (gw2_stats)
          gw2_enc_.use_resource += 2 * task_count; // gw2 (#4)
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalTSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->gs_arg_marshal_tasks.size() > 0 || data->ts_arg_marshal_tasks.size() > 0) {
        encoder.memoryBarrier(
            WMTBarrierScopeBuffers, WMTRenderStageVertex,
            WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageObject
        );
      }
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update_vertex.forEach(
          data->fence_update, // if a fence is updated at fragment, no need to update again pre-raster
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); },
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStagePreRaster); }
      );
      encoder.endEncoding();
      data->~RenderEncoderData();
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      if (lt_on) { // gw2 (#31)
        lt(data->allocated_argbuf, LtKind::Buffer);
        gw2::lifetime::useCommands(lt_queue, seqId, (const wmtcmd_base *)&data->cmd_head, LtEncoder::Compute);
      }
      auto encoder = cmdbuf.computeCommandEncoder(true);
      data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
      struct wmtcmd_compute_setbuffer setcmd;
      setcmd.type = WMTComputeCommandSetBuffer;
      // gw2 (#153): set here, not left as the stack's
      WMT::setPacketFlags(setcmd, data->allocated_argbuf_resident ? WMT_CMD_RESIDENT : 0);
      setcmd.next.set(nullptr);
      setcmd.buffer = data->allocated_argbuf;
      setcmd.offset = 0;
      setcmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      setcmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~ComputeEncoderData();
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      if (lt_on) // gw2 (#31)
        gw2::lifetime::useCommands(lt_queue, seqId, (const wmtcmd_base *)&data->cmd_head, LtEncoder::Blit);
      auto encoder = cmdbuf.blitCommandEncoder();
      data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~BlitEncoderData();
      break;
    }
    case EncoderType::Present: {
      auto data = static_cast<PresentData *>(current);
      if constexpr (kMetal4) {
        gw2PresentFencesRelay(cmdbuf, data); // gw2 (#353): DXMT_MTL4_PRESENT_FENCES=1, ahead of the split
        // gw2 (#32): present on Metal 4. The split commits the frame's work before nextDrawable, as on
        // Metal 3 (DXMT_PRESENT_SPLIT); the queue waits for the drawable before the present pass's
        // command buffer, which is committed on its own, then the drawable is signalled at the queue
        // and presented (the same deadline and minimum-duration branches).
        if (present_split_ && encoder_count - encoder_index > 0) {
          cmdbuf.commitOpen(); // timestamps after this point read the present's buffer (segments)
          currentFrameStatistics().present_split_count++;
        }
        // gw2 (#227): DXMT_MTL4_PRESENT=mtl3: Metal 3's present on this Metal 4 device. The frame's work
        // stays on the Metal 4 queue; the pass, the present call and the wait for the drawable are Metal
        // 3's, in a command buffer of the command queue's MTLCommandQueue. Two shared events order the
        // queues (Mtl4Encoding::beginMetal3Present): the buffer runs after every commit before it, and
        // the Metal 4 queue's commits from the first one that writes the presented texture run after it
        // (#271; with DXMT_MTL4_SHOWN_WAIT=next, every later commit). They replace the pass's fences, which
        // belong to the Metal 4 queue and aren't encoded. The layer's residency set isn't named: Metal 3
        // keeps the drawable resident.
        bool mtl3 = cmdbuf.queue().metal3Present();
        WMT::CommandBuffer mtl3_present{};
        uint64_t mtl3_value = 0;
        if (mtl3) {
          mtl3_present = queue_.CreateCommandBuffer();
          if (mtl3_present.handle) {
            mtl3_value = cmdbuf.beginMetal3Present(mtl3_present); // commits the frame's work first
          } else {
            // no Metal 3 buffer: nothing waits for `shown`, and this frame presents the Metal 4 way
            mtl3 = false;
            // gw2 (#271): with DXMT_MTL4_SHOWN_WAIT=write a present before it may still be left to a write,
            // and this one may have replaced its texture as the one writes are checked against: wait now
            if (gw2_shown_write_)
              if (uint64_t value = gw2_shown_.waitBefore()) {
                cmdbuf.waitShown(value);
                gw2_present_fences_.shownWaited(encoder_count - encoder_index, value); // gw2 (#353)
              }
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true, std::memory_order_relaxed))
              ERR("Metal 4: no Metal 3 command buffer for a present; it presents the Metal 4 way "
                  "(DXMT_MTL4_PRESENT=mtl3; logged once)");
          }
        }
        gw2PresentFencesPresented(data, mtl3, mtl3_value, deps_counting); // gw2 (#353)
        auto t0 = clock::now();
        auto drawable =
            mtl3 ? data->presenter->encodeCommands(
                       mtl3_present, data->backbuffer, data->metadata, [](WMT::RenderCommandEncoder) {},
                       [](WMT::RenderCommandEncoder) {}
                   )
                 : data->presenter->encodeCommandsMetal4(
                       cmdbuf, data->backbuffer, data->metadata,
                       [&](gw2::Mtl4RenderEncoder &encoder) {
                         data->fence_wait.forEach([&](auto id) {
                           encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment);
                         });
                       },
                       [&](gw2::Mtl4RenderEncoder &encoder) {
                         data->fence_update.forEach([&](auto id) {
                           encoder.updateFence(fence_pool_[id], WMTRenderStageFragment);
                         });
                       }
                   );
        auto t1 = clock::now();
        currentFrameStatistics().drawable_blocking_interval += (t1 - t0);
        bool stats = gw2::statsEnabled();
        if (stats)
          currentFrameStatistics().next_drawable_interval += data->presenter->lastNextDrawable();
        // gw2 (#324): the layer gave no drawable. Counted always; with DXMT_PRESENT_SKIP_NIL=1 the
        // presenter encoded no pass, and nothing is waited for, signalled or presented
        if (!drawable.handle && gw2::presentNoDrawable()) {
          if (mtl3) {
            // the Metal 3 buffer has no pass and no present, but it still signals `shown` as below: the
            // Metal 4 queue's `frame` signal and its later waits are paired with it
            const bool now = !gw2_shown_write_ || data->gw2_shown_now;
            cmdbuf.commitMetal3Present(mtl3_present, mtl3_value, now);
            if (now)
              gw2_present_fences_.shownWaited(encoder_count - encoder_index + 1, mtl3_value); // gw2 (#353)
            if (gw2_shown_write_) {
              gw2_shown_.flushed(mtl3_value, now);
              if (!now)
                gw2::metal4ShownDeferred();
            }
          } else {
            // the skipped pass's fences still pass, as for the encoders this path can't encode
            auto encoder = cmdbuf.blitCommandEncoder();
            data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
            data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
            encoder.endEncoding();
          }
          queue_.Hold(seqId, std::move(data->presenter));
          data->~PresentData();
          break;
        }
        if (stats) {
          gw2::presentTrack(drawable.handle, frame_id_);
          // gw2 (#224): the present pass is in the open command buffer, the chunk's last one begun. With
          // DXMT_MTL4_PRESENT=mtl3 it is in the Metal 3 buffer, whose record follows every commit (#227)
          readbacks.present_commit = mtl3 ? gw2::kPresentLastCommit : uint32_t(cmdbuf.segments().size() - 1);
        }
        if (!mtl3)
          cmdbuf.signalDrawable(drawable); // commits the present pass first
        // gw2 (#227): with mtl3 the command buffer presents, as on Metal 3: Metal calls the drawable's
        // present once it schedules the buffer
        // gw2 (#283): the kind of present is picked once, for the Metal 3 buffer and for the drawable
        const gw2::PresentChoice choice = gw2::presentChoice(data->after, data->deadline);
        if (mtl3)
          gw2::presentThrough(mtl3_present, drawable, choice);
        else
          drawable.present(choice.mode, choice.value);
        if (stats) {
          auto &frame_stats = currentFrameStatistics();
          if (choice.mode == WMTDrawablePresentAfterMinimumDuration)
            frame_stats.present_after++;
          else if (choice.mode == WMTDrawablePresentWithDeadline)
            frame_stats.present_deadline++;
          else
            frame_stats.present_plain++;
        }
        if (mtl3) {
          // the queue's next commits wait for it. gw2 (#271): with DXMT_MTL4_SHOWN_WAIT=write, only from
          // the next encoder that writes the presented texture, unless this present read another
          // texture than the one before it
          const bool now = !gw2_shown_write_ || data->gw2_shown_now;
          cmdbuf.commitMetal3Present(mtl3_present, mtl3_value, now);
          if (now)
            gw2_present_fences_.shownWaited(encoder_count - encoder_index + 1, mtl3_value); // gw2 (#353)
          if (gw2_shown_write_) {
            gw2_shown_.flushed(mtl3_value, now);
            if (!now)
              gw2::metal4ShownDeferred();
          }
        }
        if (lt_on) { // gw2 (#31)
          lt(drawable, LtKind::Drawable);
          lt(drawable.texture(), LtKind::DrawableTexture);
          lt(data->backbuffer, LtKind::Texture);
          data->presenter->gw2LifetimeUse(lt_queue, seqId);
        }
        // as on Metal 3: the drawable and the presenter stay held until the chunk retires (the policy
        // holds everything on Metal 4)
        queue_.HoldRetaining(seqId, drawable, gw2::HoldReason::Drawable);
        queue_.Hold(seqId, std::move(data->presenter));
      } else {
        // gw2: commit the frame's work before waiting for a drawable (as d9mt does), so the GPU
        // doesn't idle while nextDrawable blocks; the present gets a command buffer of its own.
        // Fences and the queue order keep it behind the frame. DXMT_PRESENT_SPLIT=0 turns it off.
        if (present_split_ && encoder_count - encoder_index > 0) {
          gw2::residencyBeforeCommit(); // gw2 (#29)
          cmdbuf.commit();
          // gw2 (#3, #10): the finish thread checks it for a GPU error; its GPU span counts for the frame
          queue_.HoldSplit(seqId, cmdbuf);
          cmdbuf = queue_.CreateCommandBuffer();
          // gw2 (#24): the timestamps estimated after this point read the present's buffer
          if (readbacks.timestamp_estimate)
            readbacks.timestamp_estimate->split(cmdbuf, 2 * uint64_t(encoder_count - encoder_index));
          currentFrameStatistics().present_split_count++;
        }
        auto t0 = clock::now();
        auto drawable = data->presenter->encodeCommands(
            cmdbuf, data->backbuffer, data->metadata,
            [&](WMT::RenderCommandEncoder encoder) {
              data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
            },
            [&](WMT::RenderCommandEncoder encoder) {
              data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
            }
        );
        auto t1 = clock::now();
        currentFrameStatistics().drawable_blocking_interval += (t1 - t0);
        // gw2 (#3): STATS2's nextdrawable and present branch, only with DXMT_STATS on
        bool stats = gw2::statsEnabled();
        if (stats)
          currentFrameStatistics().next_drawable_interval += data->presenter->lastNextDrawable();
        // gw2 (#324): as on Metal 4: no pass was encoded, its fences pass, nothing is presented
        if (!drawable.handle && gw2::presentNoDrawable()) {
          auto encoder = cmdbuf.blitCommandEncoder();
          data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
          data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
          encoder.endEncoding();
          queue_.Hold(seqId, std::move(data->presenter));
          data->~PresentData();
          break;
        }
        // gw2 (#7): when the drawable reaches the screen, for the PRESENT section. gw2 (#224): the
        // present pass is in the chunk's last command buffer
        if (stats) {
          gw2::presentTrack(drawable.handle, frame_id_);
          readbacks.present_commit = gw2::kPresentLastCommit;
        }
        if (data->after > 0) {
          cmdbuf.presentDrawableAfterMinimumDuration(drawable, data->after);
          if (stats)
            currentFrameStatistics().present_after++;
        } else if (data->deadline > 0) {
          cmdbuf.presentDrawableWithDeadline(drawable, data->deadline);
          if (stats)
            currentFrameStatistics().present_deadline++;
        } else {
          cmdbuf.presentDrawable(drawable);
          if (stats)
            currentFrameStatistics().present_plain++;
        }
        if (lt_on) { // gw2 (#31)
          lt(drawable, LtKind::Drawable);
          lt(drawable.texture(), LtKind::DrawableTexture);
          lt(data->backbuffer, LtKind::Texture);
          data->presenter->gw2LifetimeUse(lt_queue, seqId);
        }
        // gw2 (#31): the drawable (its texture is the pass's attachment) and the presenter (the present
        // pass's pipelines and gamma table) stay held until the chunk retires: Metal 4 and
        // DXMT_UNRETAINED=1 don't retain them, and Core Animation is no guarantee before the GPU is done
        queue_.HoldRetaining(seqId, drawable, gw2::HoldReason::Drawable);
        queue_.Hold(seqId, std::move(data->presenter));
      }
      data->~PresentData();
      break;
    }
    case EncoderType::Clear: {
      auto data = static_cast<ClearEncoderData *>(current);
      if (lt_on && data->attachment) // gw2 (#31)
        lt(data->attachment.texture(), LtKind::Texture);
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        if (data->clear_dsv) {
          if (data->clear_dsv & 1) {
            info.depth.clear_depth = data->depth_stencil.first;
            info.depth.texture = data->attachment.texture();
            info.depth.load_action = WMTLoadActionClear;
            info.depth.store_action = WMTStoreActionStore;
          }
          if (data->clear_dsv & 2) {
            info.stencil.clear_stencil = data->depth_stencil.second;
            info.stencil.texture = data->attachment.texture();
            info.stencil.load_action = WMTLoadActionClear;
            info.stencil.store_action = WMTStoreActionStore;
          }
          info.render_target_width = data->width;
          info.render_target_height = data->height;
        } else {
          info.colors[0].clear_color = data->color;
          info.colors[0].texture = data->attachment.texture();
          info.colors[0].load_action = WMTLoadActionClear;
          info.colors[0].store_action = WMTStoreActionStore;
        }
        info.render_target_array_length = data->array_length;
        if (gw2_stats && data->attachment) {
          // gw2 (#4): a clear pass loads nothing and stores the whole view
          uint64_t area = uint64_t(data->width) * data->height * std::max(data->array_length, 1u);
          if (data->clear_dsv & 1)
            gw2_enc_.store_bytes[(unsigned)gw2::Aspect::Depth] +=
                area * gw2PixelBytes(data->attachment.ptr(), gw2::Aspect::Depth);
          if (data->clear_dsv & 2)
            gw2_enc_.store_bytes[(unsigned)gw2::Aspect::Stencil] +=
                area * gw2PixelBytes(data->attachment.ptr(), gw2::Aspect::Stencil);
          if (!data->clear_dsv)
            gw2_enc_.store_bytes[(unsigned)gw2::Aspect::Color] +=
                area * gw2PixelBytes(data->attachment.ptr(), gw2::Aspect::Color);
        }
        auto encoder = cmdbuf.renderCommandEncoder(info);
        encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
        data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ClearEncoderData();
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);
      if (lt_on) { // gw2 (#31)
        if (data->src)
          lt(data->src.texture(), LtKind::Texture);
        if (data->dst)
          lt(data->dst.texture(), LtKind::Texture);
      }
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        bool elide_src = (elide_dead_store_ && data->gw2_dead_src_store) || (discard_view_ && data->gw2_discarded_src);
        if (elide_dead_store_ && data->gw2_dead_src_store)
          gw2::deadStoreElided();
        info.colors[0].texture = data->src.texture();
        info.colors[0].load_action = WMTLoadActionLoad;
        info.colors[0].store_action =
            elide_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve;
        info.colors[0].resolve_texture = data->dst.texture();
        if (gw2_stats && data->src && data->dst) {
          // gw2 (#4): loads the multisampled source, stores it (unless elided) and the resolved target
          auto src = data->src->allocation->descriptor;
          auto dst = data->dst->allocation->descriptor;
          uint64_t src_bytes = uint64_t(src->width(data->src->key)) * src->height(data->src->key) *
                               gw2PixelBytes(data->src.ptr(), gw2::Aspect::Color);
          uint64_t dst_bytes = uint64_t(dst->width(data->dst->key)) * dst->height(data->dst->key) *
                               gw2PixelBytes(data->dst.ptr(), gw2::Aspect::Color);
          gw2_enc_.load_bytes[(unsigned)gw2::Aspect::Color] += src_bytes;
          gw2_enc_.countColorAttachment(src_bytes, false, !elide_src, data->gw2_dead_src_store, dst_bytes);
        }

        auto encoder = cmdbuf.renderCommandEncoder(info);
        encoder.setLabel(WMT::String::string("ResolvePass", WMTUTF8StringEncoding));
        data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ResolveEncoderData();
      break;
    }
    case EncoderType::SpatialUpscale: {
      auto data = static_cast<SpatialUpscaleData *>(current);
      if constexpr (kMetal4) {
        if (data->scaler->metal4()) {
          // gw2 (#56): the Subsample pass's MTL4FXSpatialScaler, ordered as on Metal 3: DXMT's fences ->
          // the scaler's fence -> MetalFX -> the scaler's fence -> DXMT's fences
          auto begin_scaler = cmdbuf.blitCommandEncoder();
          data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
          begin_scaler.updateFence(data->scaler->fence());
          begin_scaler.endEncoding();

          cmdbuf.encodeSpatialScale(data->scaler->scaler(), data->backbuffer, data->upscaled, data->scaler->fence());

          auto end_scaler = cmdbuf.blitCommandEncoder();
          end_scaler.waitForFence(data->scaler->fence());
          data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
          end_scaler.endEncoding();
          if (lt_on) {
            lt(data->backbuffer, LtKind::Texture);
            lt(data->upscaled, LtKind::Texture);
            lt(data->scaler->scaler(), LtKind::Scaler);
            lt(data->scaler->fence(), LtKind::Fence);
          }
          queue_.Hold(seqId, std::move(data->scaler));
        } else {
          // gw2 (#32): MetalFX stays on Metal 3 (DXMT_METALFX_SPATIAL_SWAPCHAIN=1 keeps the device there);
          // a Metal 3 scaler can't be encoded here: its fences still pass
          gw2Metal4Unsupported("MetalFX spatial upscale");
          auto encoder = cmdbuf.blitCommandEncoder();
          data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
          data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
          encoder.endEncoding();
        }
      } else {

        auto begin_scaler = cmdbuf.blitCommandEncoder();
        begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
        data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
        begin_scaler.updateFence(data->scaler->fence());
        begin_scaler.endEncoding();

        cmdbuf.encodeSpatialScale(data->scaler->scaler(), data->backbuffer, data->upscaled, data->scaler->fence());

        auto end_scaler = cmdbuf.blitCommandEncoder();
        end_scaler.waitForFence(data->scaler->fence());
        end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
        data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
        end_scaler.endEncoding();

        if (lt_on) { // gw2 (#31)
          lt(data->backbuffer, LtKind::Texture);
          lt(data->upscaled, LtKind::Texture);
          lt(data->scaler->scaler(), LtKind::Scaler);
          lt(data->scaler->fence(), LtKind::Fence);
        }
        queue_.Hold(seqId, std::move(data->scaler)); // gw2 (#31): its scaler and fence
      }
      data->~SpatialUpscaleData();
      break;
    }
    case EncoderType::SignalEvent: {
      auto data = static_cast<SignalEventData *>(current);
      cmdbuf.encodeSignalEvent(data->event, data->value);
      lt(data->event, LtKind::Event); // gw2 (#31)
      queue_.Hold(seqId, std::move(data->event), gw2::HoldReason::Event); // gw2 (#31): an ID3D11Fence may go first
      data->~SignalEventData();
      break;
    }
    case EncoderType::WaitForEvent: {
      auto data = static_cast<WaitForEventData *>(current);
      cmdbuf.encodeWaitForEvent(data->event, data->value);
      lt(data->event, LtKind::Event); // gw2 (#31)
      queue_.Hold(seqId, std::move(data->event), gw2::HoldReason::Event); // gw2 (#31)
      data->~WaitForEventData();
      break;
    }
    case EncoderType::TemporalUpscale: {
      auto data = static_cast<TemporalUpscaleData *>(current);
      if constexpr (kMetal4) {
        // gw2 (#32): MetalFX stays on Metal 3 (DXMT_METALFX_SPATIAL_SWAPCHAIN=1 keeps the device there);
        // a MetalFX temporal upscale through the context extension can't be encoded: its fences still pass
        gw2Metal4Unsupported("MetalFX temporal upscale");
        auto encoder = cmdbuf.blitCommandEncoder();
        data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
        encoder.endEncoding();
      } else {

        auto begin_scaler = cmdbuf.blitCommandEncoder();
        begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
        data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
        begin_scaler.updateFence(data->scaler->fence());
        begin_scaler.endEncoding();

        cmdbuf.encodeTemporalScale(
            data->scaler->scaler(), data->input, data->output, data->depth, data->motion_vector, data->exposure,
            data->scaler->fence(), data->props
        );

        auto end_scaler = cmdbuf.blitCommandEncoder();
        end_scaler.waitForFence(data->scaler->fence());
        end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
        data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
        end_scaler.endEncoding();
        if (lt_on) { // gw2 (#31)
          lt(data->input, LtKind::Texture);
          lt(data->output, LtKind::Texture);
          lt(data->depth, LtKind::Texture);
          lt(data->motion_vector, LtKind::Texture);
          lt(data->exposure, LtKind::Texture);
          lt(data->scaler->scaler(), LtKind::Scaler);
          lt(data->scaler->fence(), LtKind::Fence);
        }
        queue_.Hold(seqId, std::move(data->scaler)); // gw2 (#31)
      }
      data->~TemporalUpscaleData();
      break;
    }
    case EncoderType::SampleTimestamp: {
      auto data = static_cast<SampleTimestampData *>(current);
      // gw2 (#32): Metal 4 has no counter sample buffers; this build's timestamps never use them
      if constexpr (!kMetal4) {
        if (auto readback = readbacks.timestamp.get(); readback->sampleBuffer()) {

          /**
          Since Metal driver may change the execution order of encoders, implement a "barrier" to prevent that
          FIXME: Not an elegant implementation, should get rid of it when fence-based synchronization is done
          */
          barrierOnQueue(cmdbuf);

          WMTSampleBufferAttachmentInfo sample_buffer_info{};
          sample_buffer_info.sample_buffer = readback->sampleBuffer();
          sample_buffer_info.start_of_encoder_sample_index = data->readback_index;
          sample_buffer_info.end_of_encoder_sample_index = ~0ull; /* MTLCounterDontSample */
          auto encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&sample_buffer_info, 1);
          encoder.setLabel(WMT::String::string("SampleTimestamp", WMTUTF8StringEncoding));
          {
            /**
            `sampleBufferAttachments` does not work when the blit encoder is empty, just do something
            FIXME: potential perf overhead? 
            */
            struct wmtcmd_blit_fillbuffer fill;
            fill.next.set(nullptr);
            fill.type = WMTBlitCommandFillBuffer;
            fill.buffer = dummy_cbuffer_;
            fill.offset = 0;
            fill.length = 4;
            fill.value = 0;
            MTLBlitCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)&fill);
            lt(dummy_cbuffer_, LtKind::Buffer); // gw2 (#31)
          }
          encoder.endEncoding();

        } else {
          // Use timestamp from command buffer's `gpuEndTime`
        }
      }
      data->~SampleTimestampData();
      break;
    }
    default:
      break;
    }
    encoder_index--;
  }
  encoder_head.next = nullptr;
  encoder_last = &encoder_head;
  encoder_count_ = 0;

  if constexpr (kMetal4) {
    // gw2 (#32): the timestamp readbacks read the chunk's commits' feedback: exact mode the last
    // command buffer's end, estimate each buffer's span from the position it began at. A chunk with
    // queries and no encoder still gets an (empty) command buffer for its times. gw2 (#154): queries
    // after the present read the present's buffer (DXMT_MTL4_TIMESTAMP_REUSE, on by default); with =0,
    // an empty one after it, as before.
    if (timestamp_state_.pending())
      cmdbuf.openForTimestamps(!gw2::mtl4TimestampReuse());
    auto &segments = cmdbuf.segments();
    if (!segments.empty()) {
      readbacks.timestamp = timestamp_state_.flush(segments.back().commit, frame_id_);
      readbacks.timestamp_estimate =
          timestamp_state_.flushEstimated(segments.front().commit, 2 * uint64_t(encoder_count), frame_id_);
      if (readbacks.timestamp_estimate)
        for (size_t i = 1; i < segments.size(); i++)
          readbacks.timestamp_estimate->split(segments[i].commit, segments[i].begin);
    }
    gw2PresentFencesChunk(cmdbuf, readbacks); // gw2 (#353): the record for a device error
  }

  cmdbuf.encodeSignalEvent(queue_.event, event_seq_id);

  for (size_t i = cpu_buffer_chunks_.size() - 1; i > current_buffer_chunk_; i--) {
    if (++cpu_buffer_chunks_[i].underused_times > kEncodingContextCPUHeapLifetime) {
      cpu_buffer_chunks_.pop_back();
    }
  }

  gw2_enc_.publishChunk(); // gw2 (#4): once per chunk
  gw2_rebind_.publishChunk(); // gw2 (#30)

  return readbacks;
}

DXMT_ENCODER_LIST_OP
ArgumentEncodingContext::checkEncoderRelation(EncoderData *former, EncoderData *latter) {

  if (former->type == EncoderType::Null)
    return DXMT_ENCODER_LIST_OP_SWAP;
  if (latter->type == EncoderType::Null)
    return DXMT_ENCODER_LIST_OP_SWAP;
  if (former->type == EncoderType::Resolve) {
    if (latter->type == EncoderType::SignalEvent || latter->type == EncoderType::WaitForEvent ||
        latter->type == EncoderType::SampleTimestamp)
      return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
    auto *resolve = static_cast<ResolveEncoderData *>(former);
    if (resolve->src) {
      auto *src_desc = resolve->src->allocation->descriptor;
      uint32_t src_w = src_desc->width(resolve->src->key);
      uint32_t src_h = src_desc->height(resolve->src->key);
      uint32_t src_layers = src_desc->arrayLength(resolve->src->key);
      if (latter->type == EncoderType::Clear) {
        gw2::markDeadResolveStoreByClear(resolve, static_cast<ClearEncoderData *>(latter), src_w, src_h, src_layers);
      } else if (latter->type == EncoderType::Render) {
        gw2::markDeadResolveStoreByRender(
            resolve, static_cast<RenderEncoderData *>(latter), src_w, src_h, src_layers,
            [](WMTLoadAction l) { return l == WMTLoadActionClear; }
        );
      }
    }
    return hasDataDependency(latter, former) ? DXMT_ENCODER_LIST_OP_SYNCHRONIZE : DXMT_ENCODER_LIST_OP_SWAP;
  }
  // gw2 (#4): an event or timestamp encoder ends the search for a merge partner (refuse=sync)
  if (former->type == EncoderType::SignalEvent || latter->type == EncoderType::SignalEvent ||
      former->type == EncoderType::WaitForEvent || latter->type == EncoderType::WaitForEvent ||
      former->type == EncoderType::SampleTimestamp || latter->type == EncoderType::SampleTimestamp) {
    if (gw2_enc_.on)
      gw2_enc_.refuse[(unsigned)gw2::Refuse::Sync]++;
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  }

  while (former->type != latter->type) {
    if (former->type == EncoderType::Clear && latter->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(latter);
      auto clear = reinterpret_cast<ClearEncoderData *>(former);

      if (render->render_target_array_length != clear->array_length)
        break;

      if (clear->clear_dsv) {
        if (auto depth_attachment = isClearDepthSignatureMatched(clear, render)) {
          if (depth_attachment->load_action == WMTLoadActionLoad) {
            depth_attachment->clear_depth = clear->depth_stencil.first;
            depth_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~1;
        }
        if (auto stencil_attachment = isClearStencilSignatureMatched(clear, render)) {
          if (stencil_attachment->load_action == WMTLoadActionLoad) {
            stencil_attachment->clear_stencil = clear->depth_stencil.second;
            stencil_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~2;
        }
        if (clear->clear_dsv == 0) {
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          render->gw2_checkpoint |= clear->gw2_checkpoint; // gw2 (#132)
          render->gw2_shown_wait |= clear->gw2_shown_wait; // gw2 (#271)
          render->gw2_merged_count++;
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      } else {
        if (auto attachment = isClearColorSignatureMatched(clear, render)) {
          if (attachment->load_action == WMTLoadActionLoad) {
            attachment->load_action = WMTLoadActionClear;
            attachment->clear_color = clear->color;
            attachment->gw2_clear_prev_reader_id = clear->gw2_prev_reader_id;
            attachment->gw2_clear_prev_writer_id = clear->gw2_prev_writer_id;
          }
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          render->gw2_checkpoint |= clear->gw2_checkpoint; // gw2 (#132)
          render->gw2_shown_wait |= clear->gw2_shown_wait; // gw2 (#271)
          render->gw2_merged_count++;
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      }
      break;
    }
    if (latter->type == EncoderType::Clear && former->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto clear = reinterpret_cast<ClearEncoderData *>(latter);

      // DontCare can be used because it's going to be cleared anyway
      // just keep in mind DontCare != DontStore
      if (clear->clear_dsv & 1 && render->depth.attachment == clear->attachment)
        render->depth.store_action = WMTStoreActionDontCare;
      if (clear->clear_dsv & 2 && render->stencil.attachment == clear->attachment)
        render->stencil.store_action = WMTStoreActionDontCare;
      if ((gw2_enc_.on || elide_dead_store_) && !clear->clear_dsv)
        gw2::markDeadColorStoreByClear(render, clear, gw2StoresAttachment); // gw2 (#389)
    }
    if (former->type == EncoderType::Render && latter->type == EncoderType::Resolve) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto resolve = reinterpret_cast<ResolveEncoderData *>(latter);
      auto result = isResolveSignatureMatched(render, resolve);
      if (result.src) {
        result.src->store_action = (discard_view_ && resolve->gw2_discarded_src)
                                       ? WMTStoreActionMultisampleResolve
                                       : WMTStoreActionStoreAndMultisampleResolve;
        result.src->resolve_attachment = result.dst;
        render->fence_update.merge(resolve->fence_update);
        render->fence_wait.merge(resolve->fence_wait);
        render->gw2_checkpoint |= resolve->gw2_checkpoint; // gw2 (#132)
        render->gw2_shown_wait |= resolve->gw2_shown_wait; // gw2 (#271)
        render->gw2_merged_count++;
        render->fence_wait.subtract(resolve->fence_update);

        currentFrameStatistics().resolve_pass_optimized++;
        resolve->~ResolveEncoderData();
        resolve->next = nullptr;
        resolve->type = EncoderType::Null;
        return DXMT_ENCODER_LIST_OP_SWAP; // carry on (RENDER -> RESOLVE -> RESOLVE -> ...)
      }
    }
    if (hasDataDependency(latter, former)) {
      if (gw2_enc_.on)
        gw2_enc_.refuse[(unsigned)gw2::Refuse::Dependency]++; // gw2 (#4)
      return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
    }
    return DXMT_ENCODER_LIST_OP_SWAP;
  }

  if (former->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);

    // gw2 (#4): the first reason the two can't merge counts in refuse=
    auto refuse = encoderSignatureMismatch(r0, r1);
    // can't merge if latter's vertex wait for former's fragment
    if (refuse == gw2::Refuse::None && r1->fence_wait_vertex.intersectedWith(r0->fence_update))
      refuse = gw2::Refuse::VertexFence;
    if (gw2_enc_.on && refuse != gw2::Refuse::None)
      gw2_enc_.refuse[(unsigned)refuse]++;
    if (refuse == gw2::Refuse::None) {
      for (unsigned i = 0; i < r0->render_target_count; i++) {
        auto &a0 = r0->colors[i];
        auto &a1 = r1->colors[i];
        a1.load_action = a0.load_action;
        a1.clear_color = a0.clear_color;
      }

      r1->depth.load_action = r0->depth.load_action;
      r1->depth.clear_depth = r0->depth.clear_depth;
      if (r1->depth.store_action != WMTStoreActionDontCare)
        r1->depth.store_action = r0->depth.store_action;
      r1->stencil.load_action = r0->stencil.load_action;
      r1->stencil.clear_stencil = r0->stencil.clear_stencil;
      if (r1->stencil.store_action != WMTStoreActionDontCare)
        r1->stencil.store_action = r0->stencil.store_action;

      if ((void *)r0->cmd_tail != &r0->cmd_head) {
        r0->cmd_tail->next.set(r1->cmd_head.next.get());
        r1->cmd_head.next.set(r0->cmd_head.next.get());
        r0->cmd_head.next.set(nullptr);
        r0->cmd_tail = (wmtcmd_base *)&r0->cmd_head;
      }
      r1->use_tessellation = r0->use_tessellation || r1->use_tessellation;
      r1->use_geometry = r0->use_geometry || r1->use_geometry;
      r1->use_emulated_so = r0->use_emulated_so || r1->use_emulated_so;
      std::move(
        r1->gs_arg_marshal_tasks.begin(),
        r1->gs_arg_marshal_tasks.end(),
        std::back_inserter(r0->gs_arg_marshal_tasks)
      );
      std::move(
        r1->ts_arg_marshal_tasks.begin(),
        r1->ts_arg_marshal_tasks.end(),
        std::back_inserter(r0->ts_arg_marshal_tasks)
      );
      r1->gs_arg_marshal_tasks = std::move(r0->gs_arg_marshal_tasks);
      r1->ts_arg_marshal_tasks = std::move(r0->ts_arg_marshal_tasks);
      r1->use_visibility_result = r0->use_visibility_result || r1->use_visibility_result;

      // gw2 (#132): moved to dxmt_deptrack.hpp unchanged, so the native test fuses the same way
      fuseRenderPassFences(
          r1->fence_wait, r1->fence_wait_vertex, r1->fence_update, r1->fence_update_vertex, r0->fence_wait,
          r0->fence_wait_vertex, r0->fence_update, r0->fence_update_vertex
      );
      r1->gw2_checkpoint |= r0->gw2_checkpoint;
      r1->gw2_shown_wait |= r0->gw2_shown_wait; // gw2 (#271)
      r1->gw2_ds_used |= r0->gw2_ds_used; // gw2 (#389)
      r1->gw2_merged_count += uint16_t(1 + r0->gw2_merged_count);

      currentFrameStatistics().render_pass_optimized++;
      r0->~RenderEncoderData();
      r0->next = nullptr;
      r0->type = EncoderType::Null;

      return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
    }
    if (gw2_enc_.on || elide_dead_store_)
      gw2::markDeadColorStoreByRender( // gw2 (#389)
          r0, r1, gw2StoresAttachment, [](WMTLoadAction l) { return l == WMTLoadActionClear; }
      );
  }

  if (hasDataDependency(latter, former)) {
    if (gw2_enc_.on)
      gw2_enc_.refuse[(unsigned)gw2::Refuse::Dependency]++; // gw2 (#4)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
  }
  return DXMT_ENCODER_LIST_OP_SWAP;
}

bool
ArgumentEncodingContext::hasDataDependency(EncoderData *latter, EncoderData *former) {
  if (former->type == EncoderType::Render) {
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);
    FenceSet fence_wait_r0 = r0->fence_wait.unionOf(r0->fence_wait_vertex);
    FenceSet fence_update_r0 = r0->fence_update_vertex.unionOf(r0->fence_update);
    if (latter->type == EncoderType::Render) {
      auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
      FenceSet fence_wait_r1 = r1->fence_wait.unionOf(r1->fence_wait_vertex);
      FenceSet fence_update_r1 = r1->fence_update_vertex.unionOf(r1->fence_update);
      return fence_update_r0.intersectedWith(fence_wait_r1) || fence_update_r1.intersectedWith(fence_wait_r0);
    }
    return fence_update_r0.intersectedWith(latter->fence_wait) || latter->fence_update.intersectedWith(fence_wait_r0);
  }
  if (latter->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    FenceSet fence_wait = r1->fence_wait.unionOf(r1->fence_wait_vertex);
    FenceSet fence_update = r1->fence_update_vertex.unionOf(r1->fence_update);
    return former->fence_update.intersectedWith(fence_wait) || fence_update.intersectedWith(former->fence_wait);
  }
  return former->fence_update.intersectedWith(latter->fence_wait) ||
         latter->fence_update.intersectedWith(former->fence_wait);
}

gw2::Refuse
ArgumentEncodingContext::encoderSignatureMismatch(RenderEncoderData *r0, RenderEncoderData *r1) {
  // FIXME: it can be different?
  if (r0->render_target_count != r1->render_target_count)
    return gw2::Refuse::Target;
  if (r0->dsv_planar_flags != r1->dsv_planar_flags)
    return gw2::Refuse::Target;
  if (r0->dsv_readonly_flags != r1->dsv_readonly_flags)
    return gw2::Refuse::Target;
  if (r0->render_target_array_length != r1->render_target_array_length)
    return gw2::Refuse::Target;
  /**
  In case two encoder has different argument buffer
  It can be further optimized by inserting extra setBuffer() calls
  but let's just simplify it, as it's a rather rare case.
  */
  if (r0->allocated_argbuf != r1->allocated_argbuf)
    return gw2::Refuse::ArgBuf;
  if (r0->dsv_planar_flags & 1) {
    if (r0->depth.attachment != r1->depth.attachment)
      return gw2::Refuse::Target;
    if (r0->dsv_readonly_flags & 1) {
      if (r1->depth.load_action == WMTLoadActionClear)
        return gw2::Refuse::Load;
    } else {
      if (r0->depth.store_action != WMTStoreActionStore)
        return gw2::Refuse::Store;
      if (r1->depth.load_action != WMTLoadActionLoad)
        return gw2::Refuse::Load;
    }
  }
  if (r0->dsv_planar_flags & 2) {
    if (r0->stencil.attachment != r1->stencil.attachment)
      return gw2::Refuse::Target;
    if (r0->dsv_readonly_flags & 2) {
      if (r1->stencil.load_action == WMTLoadActionClear)
        return gw2::Refuse::Load;
    } else {
      if (r0->stencil.store_action != WMTStoreActionStore)
        return gw2::Refuse::Store;
      if (r1->stencil.load_action != WMTLoadActionLoad)
        return gw2::Refuse::Load;
    }
  }
  for (unsigned i = 0; i < r0->render_target_count; i++) {
    auto &a0 = r0->colors[i];
    auto &a1 = r1->colors[i];
    if (a0.attachment != a1.attachment)
      return gw2::Refuse::Target;
    if (a0.depth_plane != a1.depth_plane)
      return gw2::Refuse::Target;
    if (!a0.attachment)
      continue;
    if (a0.store_action != WMTStoreActionStore)
      return gw2::Refuse::Store;
    if (a1.load_action != WMTLoadActionLoad)
      return gw2::Refuse::Load;
  }
  return gw2::Refuse::None;
}

RenderEncoderColorAttachmentData *
ArgumentEncodingContext::isClearColorSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &attachment = render->colors[i];
    if (attachment.attachment == clear->attachment) {
      return &attachment;
    }
  }
  return nullptr;
}

RenderEncoderDepthAttachmentData *
ArgumentEncodingContext::isClearDepthSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 1) == 0)
    return nullptr;
  if (render->depth.attachment != clear->attachment)
    return nullptr;
  return &render->depth;
}

RenderEncoderStencilAttachmentData *
ArgumentEncodingContext::isClearStencilSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 2) == 0)
    return nullptr;
  if (render->stencil.attachment != clear->attachment)
    return nullptr;
  return &render->stencil;
}

ArgumentEncodingContext::ResolveSignatureMatchResult
ArgumentEncodingContext::isResolveSignatureMatched(RenderEncoderData *render, ResolveEncoderData *resolve) {
  ResolveSignatureMatchResult ret{};
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &color = render->colors[i];
    if (!color.attachment)
      continue;
    if (color.store_action != WMTStoreActionStore)
      continue;
    if (color.resolve_attachment)
      continue;
    if (color.attachment->allocation != resolve->src->allocation)
      continue;
    if (color.attachment->key == resolve->src->key) {
      ret.src = &color;
      ret.dst = resolve->dst;
      break;
    };
    auto &descriptor_src = resolve->src->allocation->descriptor;
    auto &descriptor_dst = resolve->dst->allocation->descriptor;
    auto color_format = descriptor_src->pixelFormat(color.attachment->key);
    auto view_src_in_color_format = descriptor_src->checkViewUseFormat(resolve->src->key, color_format);
    if (color.attachment->key == view_src_in_color_format) {
      auto view_dst_in_color_format = descriptor_dst->checkViewUseFormat(resolve->dst->key, color_format);
      ret.src = &color;
      ret.dst = descriptor_dst->view(view_dst_in_color_format, resolve->dst->allocation);
      break;
    }
  }
  return ret;
}

template <>
WMT::Reference<WMT::ComputePipelineState>
SimpleCommandContext<ArgumentEncodingContext>::getComputePipeline(std::string name) {
  auto lib = ctx.lib.getLibrary();
  auto func = lib.newFunction(name.c_str());
  if (!func)
    return {};
  WMT::Reference<WMT::Error> err;
  auto pso = ctx.device_.newComputePipelineState(func, err);
  if (err) {
    ERR("Failed to create compute PSO: ", err.description().getUTF8String());
  }
  return pso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startComputePass() {
  ctx.startComputePass(0);
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::endPass() {
  ctx.endPass();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
  auto &setpso = ctx.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso;
  setpso.threadgroup_size = tgsize;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::dispatch(WMTSize size) {
  auto &dispatch = ctx.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = size;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags
) {
  auto &dst_ = ctx.access(texture, viewId, flags);
  auto &settex = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settex.type = WMTComputeCommandSetTexture;
  settex.texture = dst_.texture;
  settex.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexelBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags
) {
  auto [dst_, dst_sub_offset] = ctx.access(buffer, viewId, flags);
  auto &settexbuf = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settexbuf.type = WMTComputeCommandSetTexture;
  settexbuf.texture = dst_.texture;
  settexbuf.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint32_t offset, uint32_t length, int flags
) {
  auto [dst_, dst_sub_offset] = ctx.access(buffer, offset, length, flags);
  auto &setbuf = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = index;
  setbuf.offset = 0; // the `offset` and `length` parameter of this function are just for (potential) hazard tracking,
                     // which we don't need here
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setComputeBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setmeta.type = WMTComputeCommandSetBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
WMT::Library
SimpleCommandContext<ArgumentEncodingContext>::getDefaultLibrary() {
  return ctx.lib.getLibrary();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startRenderPass() {
  auto render = ctx.startRenderPass(0, 0, 0, 0);
  render->render_target_width = 16384;
  render->render_target_height = 16384;
  render->render_target_array_length = 0;
  render->default_raster_sample_count = 1;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setColorAttachment(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);

  encoder->colors[index].attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
  encoder->colors[index].depth_plane = depth_plane;
  encoder->colors[index].load_action = WMTLoadActionLoad;
  encoder->colors[index].store_action = WMTStoreActionStore;
  encoder->render_target_count = std::max<uint32_t>(encoder->render_target_count, index + 1);
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->textureType() == WMTTextureType3D
                                            ? (texture->depth(viewId) - depth_plane)
                                            : texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilAttachment(
    const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  if (dsv_flag & 1) {
    encoder->depth.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->depth.load_action = WMTLoadActionLoad;
    encoder->depth.store_action = WMTStoreActionStore;
  }
  if (dsv_flag & 2) {
    encoder->stencil.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->stencil.load_action = WMTLoadActionLoad;
    encoder->stencil.store_action = WMTStoreActionStore;
  }
  encoder->dsv_planar_flags = dsv_flag;
  encoder->gw2_ds_used = dsv_flag; // gw2 (#389): ClearRTV writes the planes it attaches
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setRenderPSO(WMT::RenderPipelineState pso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setpso>();
  cmd.type = WMTRenderCommandSetPSO;
  cmd.pso = pso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setViewport(WMTViewport viewport) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setviewport>();
  cmd.type = WMTRenderCommandSetViewport;
  cmd.viewport = viewport;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilState(WMT::DepthStencilState dsso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
  cmd.type = WMTRenderCommandSetDepthStencilState;
  cmd.depth_stencil_state = dsso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setScissorRect(WMTScissorRect rect) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setscissorrect>();
  cmd.type = WMTRenderCommandSetScissorRect;
  cmd.scissor_rect = rect;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setStencilReference(uint8_t stencil_ref) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setstencilref>();
  cmd.type = WMTRenderCommandSetStencilRef;
  cmd.stencil_ref = stencil_ref;
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setFragmentBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeRenderCommand<wmtcmd_render_setbytes>();
  setmeta.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::draw(
    WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
    uint32_t instance_count
) {
  auto &draw = ctx.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = primitive;
  draw.vertex_start = vertex_start;
  draw.vertex_count = vertex_count;
  draw.base_instance = base_instance;
  draw.instance_count = instance_count;
}

} // namespace dxmt