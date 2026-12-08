/* gw2 (sl-on-mac): DXMT_PASS_TIMING Metal 3 per-encoder timestamp sampling, unix side. */
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <string.h>
#include <time.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "pass_timing.h"

#define STATUS_SUCCESS 0

NTSTATUS
_MTLCommandBuffer_renderCommandEncoderWithSampleBuffers(void *obj) {
  struct unixcall_mtlcommandbuffer_rendercommandencoderwithsamplebuffers *params = obj;
  const struct WMTRenderPassInfo *info = params->info.ptr;
  const struct WMTRenderSampleBufferAttachmentInfo *attachments = params->attachments.ptr;
  if (!params->cmdbuf || !info) {
    params->ret = NULL_OBJECT_HANDLE;
    return STATUS_SUCCESS;
  }

  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].clearColor = MTLClearColorMake(
        info->colors[i].clear_color.r, info->colors[i].clear_color.g, info->colors[i].clear_color.b,
        info->colors[i].clear_color.a
    );
    descriptor.colorAttachments[i].level = info->colors[i].level;
    descriptor.colorAttachments[i].slice = info->colors[i].slice;
    descriptor.colorAttachments[i].depthPlane = info->colors[i].depth_plane;
    descriptor.colorAttachments[i].texture = (id<MTLTexture>)info->colors[i].texture;
    descriptor.colorAttachments[i].loadAction = (MTLLoadAction)info->colors[i].load_action;
    descriptor.colorAttachments[i].storeAction = (MTLStoreAction)info->colors[i].store_action;
    descriptor.colorAttachments[i].resolveTexture = (id<MTLTexture>)info->colors[i].resolve_texture;
    descriptor.colorAttachments[i].resolveLevel = info->colors[i].resolve_level;
    descriptor.colorAttachments[i].resolveSlice = info->colors[i].resolve_slice;
    descriptor.colorAttachments[i].resolveDepthPlane = info->colors[i].resolve_depth_plane;
  }

  if (info->depth.texture) {
    descriptor.depthAttachment.clearDepth = info->depth.clear_depth;
    descriptor.depthAttachment.depthPlane = info->depth.depth_plane;
    descriptor.depthAttachment.level = info->depth.level;
    descriptor.depthAttachment.slice = info->depth.slice;
    descriptor.depthAttachment.texture = (id<MTLTexture>)info->depth.texture;
    descriptor.depthAttachment.loadAction = (MTLLoadAction)info->depth.load_action;
    descriptor.depthAttachment.storeAction = (MTLStoreAction)info->depth.store_action;
  }

  if (info->stencil.texture) {
    descriptor.stencilAttachment.clearStencil = info->stencil.clear_stencil;
    descriptor.stencilAttachment.depthPlane = info->stencil.depth_plane;
    descriptor.stencilAttachment.level = info->stencil.level;
    descriptor.stencilAttachment.slice = info->stencil.slice;
    descriptor.stencilAttachment.texture = (id<MTLTexture>)info->stencil.texture;
    descriptor.stencilAttachment.loadAction = (MTLLoadAction)info->stencil.load_action;
    descriptor.stencilAttachment.storeAction = (MTLStoreAction)info->stencil.store_action;
  }

  descriptor.defaultRasterSampleCount = info->default_raster_sample_count;
  descriptor.renderTargetArrayLength = info->render_target_array_length;
  descriptor.renderTargetHeight = info->render_target_height;
  descriptor.renderTargetWidth = info->render_target_width;
  descriptor.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;

  if (info->tile_height && info->tile_width) {
    descriptor.tileWidth = info->tile_width;
    descriptor.tileHeight = info->tile_height;
  }

  if (attachments) {
    for (uint64_t i = 0; i < params->num_attachments; i++) {
      MTLRenderPassSampleBufferAttachmentDescriptor *att = descriptor.sampleBufferAttachments[i];
      att.sampleBuffer = (id<MTLCounterSampleBuffer>)attachments[i].sample_buffer;
      att.startOfVertexSampleIndex = attachments[i].start_of_vertex_sample_index;
      att.endOfVertexSampleIndex = attachments[i].end_of_vertex_sample_index;
      att.startOfFragmentSampleIndex = attachments[i].start_of_fragment_sample_index;
      att.endOfFragmentSampleIndex = attachments[i].end_of_fragment_sample_index;
    }
  }

  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->cmdbuf renderCommandEncoderWithDescriptor:descriptor];
  [descriptor release];
  return STATUS_SUCCESS;
}

NTSTATUS
_MTLCommandBuffer_computeCommandEncoderWithSampleBuffers(void *obj) {
  struct unixcall_mtlcommandbuffer_computecommandencoderwithsamplebuffers *params = obj;
  const struct WMTSampleBufferAttachmentInfo *attachments = params->attachments.ptr;
  if (!params->cmdbuf) {
    params->ret = NULL_OBJECT_HANDLE;
    return STATUS_SUCCESS;
  }

  MTLComputePassDescriptor *desc = [[MTLComputePassDescriptor alloc] init];
  desc.dispatchType = params->concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial;
  if (attachments) {
    for (uint64_t i = 0; i < params->num_attachments; i++) {
      MTLComputePassSampleBufferAttachmentDescriptor *att = desc.sampleBufferAttachments[i];
      att.sampleBuffer = (id<MTLCounterSampleBuffer>)attachments[i].sample_buffer;
      att.startOfEncoderSampleIndex = attachments[i].start_of_encoder_sample_index;
      att.endOfEncoderSampleIndex = attachments[i].end_of_encoder_sample_index;
    }
  }

  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->cmdbuf computeCommandEncoderWithDescriptor:desc];
  [desc release];
  return STATUS_SUCCESS;
}

NTSTATUS
_MTLDevice_sampleTimestamps(void *obj) {
  struct unixcall_mtldevice_sampletimestamps *params = obj;
  struct WMTTimestampCalibrationSample *out = params->out.ptr;
  if (!out)
    return STATUS_SUCCESS;
  memset(out, 0, sizeof(*out));
  mach_timebase_info_data_t tb = {0, 0};
  mach_timebase_info(&tb);
  out->mach_numer = tb.numer;
  out->mach_denom = tb.denom;

  id<MTLDevice> device = (id<MTLDevice>)params->device;
  if (device) {
    if ([device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary])
      out->flags |= WMT_TIMESTAMP_STAGE_BOUNDARY;
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    MTLTimestamp cpu_ts = 0;
    MTLTimestamp gpu_ts = 0;
    if ([device respondsToSelector:@selector(sampleTimestamps:gpuTimestamp:)])
      [device sampleTimestamps:&cpu_ts gpuTimestamp:&gpu_ts];
    uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    out->cpu_timestamp = cpu_ts;
    out->gpu_timestamp = gpu_ts;
    out->host_ns = t0 + ((t1 >= t0) ? ((t1 - t0) / 2) : 0);
  }
  return STATUS_SUCCESS;
}
