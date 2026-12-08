// gw2 (sl-on-mac): ArgumentEncodingContext hooks for render-pass dead-store elision,
// full-view DiscardView, and one-shot per-frame PASSDUMP (dxmt_gw2_rp_opt.hpp).

#include "dxmt_context.hpp"
#include "dxmt_gw2_rp_opt.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <format>

namespace dxmt {

namespace {

uint32_t
countRenderDraws(const wmtcmd_base *head) {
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

uint32_t
countComputeDispatches(const wmtcmd_base *head) {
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

uint32_t
countBlitCommands(const wmtcmd_base *head) {
  uint32_t cmds = 0;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    if (cmd->type != WMTBlitCommandNop)
      cmds++;
  }
  return cmds;
}

} // namespace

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

DXMT_ENCODER_LIST_OP
ArgumentEncodingContext::gw2CheckResolveRelation(ResolveEncoderData *resolve, EncoderData *latter) {
  if (latter->type == EncoderType::SignalEvent || latter->type == EncoderType::WaitForEvent ||
      latter->type == EncoderType::SampleTimestamp)
    return DXMT_ENCODER_LIST_OP_SYNCHRONIZE;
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
  return hasDataDependency(latter, resolve) ? DXMT_ENCODER_LIST_OP_SYNCHRONIZE : DXMT_ENCODER_LIST_OP_SWAP;
}

void
ArgumentEncodingContext::gw2ElideDeadRenderStores(EncoderData **encoders, unsigned encoder_count) {
  if (!elide_dead_store_)
    return;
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
      info.draws = countRenderDraws(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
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
      uint32_t dispatches = countComputeDispatches(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      Logger::info(gw2::formatPassDumpSimple(frame_id_, idx, "Compute", std::format("dispatches={}", dispatches)));
      break;
    }
    case EncoderType::Blit: {
      auto *data = static_cast<BlitEncoderData *>(enc);
      uint32_t cmds = countBlitCommands(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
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

} // namespace dxmt
