// gw2 (sl-on-mac): ArgumentEncodingContext hooks for render-pass dead-store elision,
// full-view DiscardView, and one-shot per-frame PASSDUMP (dxmt_gw2_rp_opt.hpp).

#include "dxmt_context.hpp"
#include "dxmt_gw2_rp_opt.hpp"
#include "log/log.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <memory>
#include <vector>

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

gw2::RenderGeomStats
inspectRenderCommands(const wmtcmd_base *head, uint32_t &pso_count) {
  gw2::RenderGeomStats stats{};
  std::vector<obj_handle_t> psos;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    switch (cmd->type) {
    case WMTRenderCommandSetPSO: {
      auto handle = reinterpret_cast<const wmtcmd_render_setpso *>(cmd)->pso;
      if (handle)
        psos.push_back(handle);
      break;
    }
    case WMTRenderCommandDraw: {
      auto *d = reinterpret_cast<const wmtcmd_render_draw *>(cmd);
      stats.recordDirectDraw(d->vertex_count, d->instance_count);
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      auto *d = reinterpret_cast<const wmtcmd_render_draw_indexed *>(cmd);
      stats.recordDirectDraw(d->index_count, d->instance_count);
      break;
    }
    case WMTRenderCommandDrawIndirect:
    case WMTRenderCommandDrawIndexedIndirect:
    case WMTRenderCommandDrawMeshThreadgroupsIndirect:
    case WMTRenderCommandDXMTGeometryDrawIndirect:
    case WMTRenderCommandDXMTGeometryDrawIndexedIndirect:
    case WMTRenderCommandDXMTTessellationMeshDrawIndirect:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect:
      stats.recordIndirectDraw();
      break;
    case WMTRenderCommandDrawMeshThreadgroups:
    case WMTRenderCommandDXMTGeometryDraw:
    case WMTRenderCommandDXMTGeometryDrawIndexed:
    case WMTRenderCommandDXMTTessellationMeshDraw:
    case WMTRenderCommandDXMTTessellationMeshDrawIndexed:
      stats.recordOtherDraw();
      break;
    case WMTRenderCommandWaitForFence:
    case WMTRenderCommandMemoryBarrier:
    case WMTRenderCommandDispatchThreadsPerTile:
      stats.recordBarrier();
      break;
    default:
      break;
    }
  }
  std::sort(psos.begin(), psos.end());
  psos.erase(std::unique(psos.begin(), psos.end()), psos.end());
  pso_count = uint32_t(psos.size());
  return stats;
}

uint32_t
countDistinctComputePsos(const wmtcmd_base *head) {
  std::vector<obj_handle_t> psos;
  for (auto *cmd = static_cast<const wmtcmd_base *>(head->next.ptr); cmd;
       cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    if (cmd->type == WMTComputeCommandSetPSO) {
      auto handle = reinterpret_cast<const wmtcmd_compute_setpso *>(cmd)->pso;
      if (handle)
        psos.push_back(handle);
    }
  }
  std::sort(psos.begin(), psos.end());
  psos.erase(std::unique(psos.begin(), psos.end()), psos.end());
  return uint32_t(psos.size());
}

bool
isSyncEncoder(EncoderType type) {
  return type == EncoderType::SignalEvent || type == EncoderType::WaitForEvent || type == EncoderType::SampleTimestamp;
}

gw2::BatchComputeCmdKind
classifyComputeCmd(uint16_t type) {
  switch (type) {
  case WMTComputeCommandSetPSO:
    return gw2::BatchComputeCmdKind::SetPSO;
  case WMTComputeCommandDispatch:
  case WMTComputeCommandDispatchIndirect:
  case WMTComputeCommandDispatchThreads:
    return gw2::BatchComputeCmdKind::Dispatch;
  case WMTComputeCommandSetBuffer:
  case WMTComputeCommandSetBytes:
  case WMTComputeCommandSetTexture:
  case WMTComputeCommandUpdateFence:
  case WMTComputeCommandWaitForFence:
  case WMTComputeCommandExecuteCommandsInBuffer:
    return gw2::BatchComputeCmdKind::Disallowed;
  default:
    return gw2::BatchComputeCmdKind::Other;
  }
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
  alloc->gw2WriteEpoch++;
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

void
ArgumentEncodingContext::gw2ApplyFirstDraw(const gw2::FirstDrawDiag &diag, uint8_t eligible_mask) {
  if (!encoder_current || encoder_current->type != EncoderType::Render)
    return;
  auto *encoder = static_cast<RenderEncoderData *>(encoder_current);
  if (encoder->gw2_first_draw.seen)
    return;
  encoder->gw2_first_draw = diag;
  encoder->gw2_first_draw.seen = true;
  encoder->gw2_first_draw.fsdc_mask = 0;
  if (!opaque_fs_dontcare_ || !eligible_mask)
    return;
  if (encoder->use_geometry || encoder->use_tessellation || encoder->use_emulated_so ||
      encoder->render_target_array_length > 1)
    return;
  if (countRenderDraws(reinterpret_cast<const wmtcmd_base *>(&encoder->cmd_head)) != 0)
    return;
  uint8_t applied = 0;
  unsigned count = std::min<unsigned>(encoder->render_target_count, unsigned(encoder->colors.size()));
  for (unsigned i = 0; i < count; i++) {
    if (!(eligible_mask & (1u << i)))
      continue;
    auto &color = encoder->colors[i];
    if (color.attachment && color.load_action == WMTLoadActionLoad) {
      color.load_action = WMTLoadActionDontCare;
      applied |= uint8_t(1u << i);
    }
  }
  encoder->gw2_first_draw.fsdc_mask = applied;
  if (applied)
    gw2::opaqueFullscreenDontCareActed();
}

void
ArgumentEncodingContext::gw2NoteRenderDrawShaders(const gw2::ShaderShortHash &vs, const gw2::ShaderShortHash &ps) {
  if (pass_dump_done_ || !pass_dump_target_ || frame_id_ != pass_dump_target_)
    return;
  if (!encoder_current || encoder_current->type != EncoderType::Render)
    return;
  static_cast<RenderEncoderData *>(encoder_current)->gw2_shaders.record(vs, ps);
}

void
ArgumentEncodingContext::gw2NoteComputeDispatchShader(const gw2::ShaderShortHash &cs) {
  if (pass_dump_done_ || !pass_dump_target_ || frame_id_ != pass_dump_target_)
    return;
  if (!encoder_current || encoder_current->type != EncoderType::Compute)
    return;
  static_cast<ComputeEncoderData *>(encoder_current)->gw2_shaders.record(cs);
}

void
ArgumentEncodingContext::gw2FoldClearResolves(EncoderData **encoders, unsigned encoder_count) {
  for (unsigned j = 0; j + 1 < encoder_count; j++) {
    if (encoders[j]->type != EncoderType::Clear)
      continue;
    auto *clear = static_cast<ClearEncoderData *>(encoders[j]);
    if (clear->clear_dsv != 0 || !clear->attachment)
      continue;
    auto *src_alloc = clear->attachment->allocation;
    auto *src_desc = src_alloc->descriptor;
    if (src_desc->sampleCount() <= 1)
      continue;
    TextureViewKey c_key = clear->attachment->key;
    uint32_t clear_fmt = uint32_t(src_desc->pixelFormat(c_key));

    bool blocked_before_resolve = false;
    for (unsigned i = j + 1; i < encoder_count; i++) {
      EncoderData *enc = encoders[i];
      if (enc->type == EncoderType::Null)
        continue;
      if (isSyncEncoder(enc->type))
        break;
      if (enc->type == EncoderType::Resolve) {
        auto *resolve = static_cast<ResolveEncoderData *>(enc);
        if (resolve->src && resolve->dst && resolve->src->allocation == src_alloc) {
          auto *dst_alloc = resolve->dst->allocation;
          auto *dst_desc = dst_alloc->descriptor;
          TextureViewKey s_key = resolve->src->key;
          TextureViewKey d_key = resolve->dst->key;
          uint32_t src_w = src_desc->width(s_key);
          uint32_t src_h = src_desc->height(s_key);
          uint32_t dst_w = dst_desc->width(d_key);
          uint32_t dst_h = dst_desc->height(d_key);
          gw2::ClearResolveCandidate cand{};
          cand.clear_alloc = src_alloc;
          cand.clear_dsv = clear->clear_dsv;
          cand.clear_mip_start = c_key.mip_start;
          cand.clear_mip_end = c_key.mip_end;
          cand.clear_array_start = c_key.array_start;
          cand.clear_array_end = c_key.array_end;
          cand.clear_width = clear->width;
          cand.clear_height = clear->height;
          cand.clear_format = clear_fmt;
          cand.clear_id = clear->id;
          cand.src_alloc = resolve->src->allocation;
          cand.src_mip_start = s_key.mip_start;
          cand.src_mip_end = s_key.mip_end;
          cand.src_array_start = s_key.array_start;
          cand.src_array_end = s_key.array_end;
          cand.src_width = src_w;
          cand.src_height = src_h;
          cand.src_format = uint32_t(src_desc->pixelFormat(s_key));
          cand.src_samples = src_desc->sampleCount();
          cand.src_last_writer_id = resolve->gw2_src_last_writer_id;
          cand.dst_alloc = dst_alloc;
          cand.dst_width = dst_w;
          cand.dst_height = dst_h;
          cand.dst_format = uint32_t(dst_desc->pixelFormat(d_key));
          cand.dst_render_target_usage = (dst_desc->usage() & WMTTextureUsageRenderTarget) != 0;

          if (gw2::canConvertClearResolve(cand)) {
            bool resolve_sole_reader = resolve->gw2_sole_reader;
            uint64_t resolve_id = resolve->id;
            auto *dst_clear = allocate<ClearEncoderData>();
            dst_clear->type = EncoderType::Clear;
            dst_clear->next = nullptr;
            dst_clear->id = resolve->id;
            dst_clear->fence_wait = resolve->fence_wait;
            dst_clear->fence_update = resolve->fence_update;
            dst_clear->barrier_state = {};
            dst_clear->gw2_checkpoint = resolve->gw2_checkpoint;
            dst_clear->gw2_shown_wait = resolve->gw2_shown_wait;
            dst_clear->clear_dsv = 0;
            dst_clear->color = clear->color;
            dst_clear->attachment = resolve->dst;
            dst_clear->width = dst_w;
            dst_clear->height = dst_h;
            dst_clear->array_length = d_key.array ? dst_desc->arrayLength(d_key) : 0u;
            dst_clear->gw2_prev_reader_id = resolve->gw2_dst_prev_reader_id;
            dst_clear->gw2_prev_writer_id = resolve->gw2_dst_prev_writer_id;

            resolve->~ResolveEncoderData();
            encoders[i] = dst_clear;
            currentFrameStatistics().resolve_pass_optimized++;
            gw2::foldClearResolveActed();

            // If Clear(src) had no other reader and a matching Render(src) follows with no
            // intervening access to src, detach Clear(dst) from Clear(src) (preserving Clear(src)'s
            // prior waits) and fold Clear(src) directly into Render(src) as LoadActionClear.
            if (!blocked_before_resolve && resolve_sole_reader && i + 1 < encoder_count) {
              std::vector<gw2::ClearFoldScanNode> nodes;
              nodes.reserve(encoder_count - (i + 1));
              for (unsigned k = i + 1; k < encoder_count; k++) {
                EncoderData *cand_enc = encoders[k];
                gw2::ClearFoldScanNode node{};
                if (cand_enc->type == EncoderType::Null) {
                  node.kind = gw2::ClearFoldNodeKind::Null;
                } else if (isSyncEncoder(cand_enc->type)) {
                  node.kind = gw2::ClearFoldNodeKind::Sync;
                } else if (cand_enc->type == EncoderType::Render) {
                  auto *render = static_cast<RenderEncoderData *>(cand_enc);
                  node.kind = gw2::ClearFoldNodeKind::Render;
                  node.id = render->id;
                  node.depends_on_clear = hasDataDependency(cand_enc, clear);
                  node.vertex_waits_on_clear = render->fence_wait_vertex.intersectedWith(clear->fence_update);
                  node.rt_array_length = render->render_target_array_length;
                  unsigned rt_count =
                      std::min<unsigned>(render->render_target_count, unsigned(render->colors.size()));
                  if (auto *att = isClearColorSignatureMatched(clear, render)) {
                    for (unsigned s = 0; s < rt_count; s++) {
                      if (&render->colors[s] == att) {
                        node.matched_slot = int(s);
                        node.matched_bind_prev_writer_id = att->gw2_bind_prev_writer_id;
                        node.matched_bind_prev_reader_id = att->gw2_bind_prev_reader_id;
                      } else if (render->colors[s].attachment &&
                                 render->colors[s].attachment->allocation == src_alloc) {
                        node.other_slot_uses_src = true;
                      }
                    }
                  }
                } else {
                  node.kind = gw2::ClearFoldNodeKind::Other;
                  node.depends_on_clear = hasDataDependency(cand_enc, clear);
                }
                nodes.push_back(node);
              }
              gw2::ClearFoldScanInput scan_in{};
              scan_in.clear_id = clear->id;
              scan_in.resolve_id = resolve_id;
              scan_in.clear_array_length = clear->array_length;
              scan_in.max_id_distance = kLane;
              scan_in.blocked_before_resolve = blocked_before_resolve;
              scan_in.resolve_sole_reader = resolve_sole_reader;
              int target_rel = gw2::findClearFoldRenderTarget(scan_in, nodes.data(), nodes.size());
              if (target_rel >= 0) {
                auto *render = static_cast<RenderEncoderData *>(encoders[i + 1 + unsigned(target_rel)]);
                auto &att = render->colors[unsigned(nodes[size_t(target_rel)].matched_slot)];
                gw2::detachClearFromConvertedResolveFences(
                    dst_clear->fence_wait, dst_clear->fence_update, clear->fence_wait, clear->fence_update
                );
                if (att.load_action == WMTLoadActionLoad) {
                  att.load_action = WMTLoadActionClear;
                  att.clear_color = clear->color;
                  att.gw2_clear_prev_reader_id = clear->gw2_prev_reader_id;
                  att.gw2_clear_prev_writer_id = clear->gw2_prev_writer_id;
                }
                gw2::foldClearFencesIntoRender(
                    render->fence_wait, render->fence_update, render->fence_update_vertex, clear->fence_wait,
                    clear->fence_update
                );
                render->gw2_checkpoint |= clear->gw2_checkpoint;
                render->gw2_shown_wait |= clear->gw2_shown_wait;
                render->gw2_merged_count++;
                currentFrameStatistics().clear_pass_optimized++;
                clear->~ClearEncoderData();
                clear->next = nullptr;
                clear->type = EncoderType::Null;
              }
            }
            if (clear->type == EncoderType::Null)
              break;
            blocked_before_resolve = true;
            continue;
          }
        }
      }
      if (hasDataDependency(enc, clear))
        blocked_before_resolve = true;
    }
  }
}

void
ArgumentEncodingContext::gw2DedupResolves(EncoderData **encoders, unsigned encoder_count) {
  std::vector<gw2::DedupScanEncoder> scan(encoder_count);
  for (unsigned k = 0; k < encoder_count; k++) {
    EncoderData *enc = encoders[k];
    auto &node = scan[k];
    switch (enc->type) {
    case EncoderType::Null:
      node.kind = gw2::DedupEncKind::Null;
      break;
    case EncoderType::WaitForEvent:
      node.kind = gw2::DedupEncKind::WaitForEvent;
      break;
    case EncoderType::Render: {
      node.kind = gw2::DedupEncKind::Render;
      auto *render = static_cast<RenderEncoderData *>(enc);
      unsigned count = std::min<unsigned>(render->render_target_count, unsigned(render->colors.size()));
      auto push_write = [&](const void *alloc) {
        if (alloc && node.written_count < node.written_allocs.size())
          node.written_allocs[node.written_count++] = alloc;
      };
      for (unsigned i = 0; i < count; i++) {
        if (render->colors[i].attachment)
          push_write(render->colors[i].attachment->allocation);
        if (render->colors[i].resolve_attachment)
          push_write(render->colors[i].resolve_attachment->allocation);
      }
      if (render->depth.attachment && !(render->dsv_readonly_flags & gw2::kDepthPlane))
        push_write(render->depth.attachment->allocation);
      if (render->stencil.attachment && !(render->dsv_readonly_flags & gw2::kStencilPlane))
        push_write(render->stencil.attachment->allocation);
      for (unsigned i = 0; i < count; i++) {
        const auto &c = render->colors[i];
        if (!c.attachment || !c.resolve_attachment || c.gw2_resolve_dst_write_epoch == 0)
          continue;
        if (c.store_action == WMTStoreActionStoreAndMultisampleResolve ||
            c.store_action == WMTStoreActionMultisampleResolve) {
          node.render_resolves[node.render_resolve_count++] = {
              c.attachment->allocation, uint64_t(c.attachment->key), c.resolve_attachment->allocation,
              uint64_t(c.resolve_attachment->key), c.gw2_resolve_src_write_epoch, c.gw2_resolve_dst_write_epoch
          };
        }
      }
      break;
    }
    case EncoderType::Clear: {
      node.kind = gw2::DedupEncKind::Clear;
      auto *clear = static_cast<ClearEncoderData *>(enc);
      node.clear_alloc = clear->attachment ? clear->attachment->allocation : nullptr;
      break;
    }
    case EncoderType::Resolve: {
      node.kind = gw2::DedupEncKind::Resolve;
      auto *resolve = static_cast<ResolveEncoderData *>(enc);
      if (resolve->src && resolve->dst) {
        node.src_alloc = resolve->src->allocation;
        node.src_key = uint64_t(resolve->src->key);
        node.dst_alloc = resolve->dst->allocation;
        node.dst_key = uint64_t(resolve->dst->key);
        node.src_write_epoch = resolve->gw2_src_write_epoch;
        node.dst_write_epoch_before = resolve->gw2_dst_write_epoch_before;
        node.dst_write_epoch_after = resolve->gw2_dst_write_epoch_after;
      }
      break;
    }
    case EncoderType::Compute:
    case EncoderType::Blit:
      node.kind = gw2::DedupEncKind::SafeHost;
      break;
    default:
      node.kind = gw2::DedupEncKind::Barrier;
      break;
    }
  }

  auto actions = gw2::planDedupResolves(scan.data(), scan.size());
  for (const auto &act : actions) {
    auto *resolve = static_cast<ResolveEncoderData *>(encoders[act.resolve_idx]);
    EncoderData *host = encoders[act.host_idx];
    if (act.host_is_prev) {
      if (host->type == EncoderType::Render) {
        auto *r = static_cast<RenderEncoderData *>(host);
        gw2::mergeEliminatedResolveIntoPrevious(
            r->fence_wait, r->fence_update, &r->fence_update_vertex, resolve->fence_wait, resolve->fence_update
        );
      } else {
        gw2::mergeEliminatedResolveIntoPrevious(
            host->fence_wait, host->fence_update, nullptr, resolve->fence_wait, resolve->fence_update
        );
      }
    } else {
      if (host->type == EncoderType::Render) {
        auto *r = static_cast<RenderEncoderData *>(host);
        gw2::mergeEliminatedResolveIntoNext(
            r->fence_wait, r->fence_update, &r->fence_wait_vertex, &r->fence_update_vertex, resolve->fence_wait,
            resolve->fence_update
        );
      } else {
        gw2::mergeEliminatedResolveIntoNext(
            host->fence_wait, host->fence_update, nullptr, nullptr, resolve->fence_wait, resolve->fence_update
        );
      }
    }
    host->gw2_checkpoint |= resolve->gw2_checkpoint;
    host->gw2_shown_wait |= resolve->gw2_shown_wait;
    resolve->~ResolveEncoderData();
    resolve->next = nullptr;
    resolve->type = EncoderType::Null;
    currentFrameStatistics().resolve_pass_optimized++;
    gw2::dedupResolveActed();
  }
}

void
ArgumentEncodingContext::gw2BatchBlitCompute(EncoderData **encoders, unsigned encoder_count) {
  std::vector<gw2::BatchScanEncoder<FenceSet>> scan(encoder_count);
  for (unsigned k = 0; k < encoder_count; k++) {
    EncoderData *enc = encoders[k];
    auto &node = scan[k];
    node.id = enc->id;
    node.is_barrier = enc->gw2_checkpoint || enc->gw2_shown_wait;
    node.fence_wait = enc->fence_wait;
    node.fence_update = enc->fence_update;
    switch (enc->type) {
    case EncoderType::Null:
      node.kind = gw2::BatchEncKind::Null;
      break;
    case EncoderType::Blit:
      node.kind = gw2::BatchEncKind::Blit;
      break;
    case EncoderType::Compute: {
      auto *comp = static_cast<ComputeEncoderData *>(enc);
      node.kind = gw2::BatchEncKind::Compute;
      node.compute_fusible = gw2::isComputeCommandListFusible(
          static_cast<const wmtcmd_base *>(comp->cmd_head.next.ptr), classifyComputeCmd
      );
      node.argbuf_handle = comp->allocated_argbuf.handle;
      node.argbuf_resident = comp->allocated_argbuf_resident;
      break;
    }
    default:
      node.kind = gw2::BatchEncKind::Barrier;
      node.is_barrier = true;
      break;
    }
  }

  auto actions = gw2::planBatchBlitCompute(scan.data(), scan.size(), kParityLane - 1);
  for (const auto &act : actions) {
    if (!act.is_compute) {
      auto *dst = static_cast<BlitEncoderData *>(encoders[act.dst_idx]);
      auto *src = static_cast<BlitEncoderData *>(encoders[act.src_idx]);
      if ((void *)src->cmd_tail != &src->cmd_head) {
        dst->cmd_tail->next.set(src->cmd_head.next.get());
        dst->cmd_tail = src->cmd_tail;
        src->cmd_head.next.set(nullptr);
        src->cmd_tail = (wmtcmd_base *)&src->cmd_head;
      }
      dst->fence_update.merge(src->fence_update);
      dst->fence_wait.merge(src->fence_wait);
      dst->fence_wait.subtract(dst->fence_update);
      dst->gw2_merged_count += uint16_t(1 + src->gw2_merged_count);
      src->~BlitEncoderData();
      src->next = nullptr;
      src->type = EncoderType::Null;
    } else {
      auto *dst = static_cast<ComputeEncoderData *>(encoders[act.dst_idx]);
      auto *src = static_cast<ComputeEncoderData *>(encoders[act.src_idx]);
      if ((void *)src->cmd_tail != &src->cmd_head) {
        dst->cmd_tail->next.set(src->cmd_head.next.get());
        dst->cmd_tail = src->cmd_tail;
        src->cmd_head.next.set(nullptr);
        src->cmd_tail = (wmtcmd_base *)&src->cmd_head;
      }
      dst->fence_update.merge(src->fence_update);
      dst->fence_wait.merge(src->fence_wait);
      dst->fence_wait.subtract(dst->fence_update);
      dst->gw2_merged_count += uint16_t(1 + src->gw2_merged_count);
      dst->gw2_shaders.mergeFrom(src->gw2_shaders);
      src->~ComputeEncoderData();
      src->next = nullptr;
      src->type = EncoderType::Null;
    }
    gw2::batchBlitComputeActed();
  }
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
    if (data->gw2_dead_color_store) {
      for (unsigned c = 0; c < data->colors.size(); c++) {
        if ((data->gw2_dead_color_store & (1u << c)) &&
            gw2::elideDeadStoreAction(
                data->colors[c].store_action, WMTStoreActionStore, WMTStoreActionDontCare,
                WMTStoreActionStoreAndMultisampleResolve, WMTStoreActionMultisampleResolve
            ))
          gw2::deadStoreElided();
      }
    }
    if ((data->gw2_dead_ds_store & gw2::kDepthPlane) && data->depth.store_action == WMTStoreActionStore) {
      data->depth.store_action = WMTStoreActionDontCare;
      gw2::deadStoreElided();
    }
    if ((data->gw2_dead_ds_store & gw2::kStencilPlane) && data->stencil.store_action == WMTStoreActionStore) {
      data->stencil.store_action = WMTStoreActionDontCare;
      gw2::deadStoreElided();
    }
  }
}

std::unique_ptr<gw2::PassTimingReadback>
ArgumentEncodingContext::gw2DumpChunkPasses(
    EncoderData **encoders, unsigned encoder_count, uint64_t seq_id, bool is_metal4
) {
  if (pass_dump_done_ || !pass_dump_target_ || frame_id_ < pass_dump_target_)
    return nullptr;
  if (frame_id_ > pass_dump_target_) {
    if (pass_dump_started_)
      Logger::info(gw2::formatPassDumpEnd(pass_dump_target_, pass_dump_encoders_, pass_dump_chunks_));
    pass_dump_done_ = true;
    gw2::markPassDumpDone();
    pass_timing_accum_.reset();
    return nullptr;
  }
  const bool want_timing = pass_timing_ && !is_metal4;
  if (!pass_dump_started_) {
    pass_dump_started_ = true;
    Logger::info(gw2::formatPassDumpBegin(
        frame_id_, elide_dead_store_, discard_view_, fold_clear_resolve_, dedup_resolve_, opaque_fs_dontcare_,
        batch_blit_compute_, want_timing
    ));
    if (pass_timing_ && is_metal4)
      Logger::info("PASSTIME: requires Metal 3 (DXMT_METAL4=0)");
  }
  uint32_t surviving = 0;
  for (unsigned k = 0; k < encoder_count; k++) {
    if (encoders[k]->type != EncoderType::Null)
      surviving++;
  }
  uint32_t chunk_idx = pass_dump_chunks_++;
  Logger::info(gw2::formatPassDumpChunk(frame_id_, chunk_idx, seq_id, surviving, encoder_count));

  std::vector<gw2::PassTimingEncoderMeta> metas;
  std::vector<int32_t> slot_to_meta;
  uint32_t next_sample = 0;
  if (want_timing) {
    metas.reserve(surviving);
    slot_to_meta.assign(encoder_count, -1);
  }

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
      info.geom = inspectRenderCommands(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head), info.pso_count);
      info.draws = info.geom.draws;
      info.width = data->render_target_width;
      info.height = data->render_target_height;
      info.layers = data->render_target_array_length;
      info.samples = data->default_raster_sample_count;
      info.merged = data->gw2_merged_count;
      info.ds_used = data->gw2_ds_used;
      info.dead_store = data->gw2_dead_color_store;
      auto dom = data->gw2_shaders.dominant();
      info.vs_sha1 = dom.vs;
      info.ps_sha1 = dom.ps;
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
        slot.alloc_id = gw2::shortAllocId(c.attachment->allocation);
        if (c.resolve_attachment) {
          slot.has_resolve = true;
          auto *rtex = c.resolve_attachment->allocation->descriptor;
          slot.resolve_format = uint32_t(rtex->pixelFormat(c.resolve_attachment->key));
          slot.resolve_alloc_id = gw2::shortAllocId(c.resolve_attachment->allocation);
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
      info.first_draw = data->gw2_first_draw;
      Logger::info(gw2::formatPassDumpRender(info));
      if (want_timing) {
        gw2::PassTimingEncoderMeta m{};
        m.kind = gw2::PassTimingKind::Render;
        m.index = idx;
        m.sample_base = next_sample;
        m.sample_count = 4;
        m.ops = info.draws;
        m.width = info.width;
        m.height = info.height;
        m.samples = std::max(info.samples, 1u);
        m.merged = info.merged;
        m.pso_count = info.pso_count;
        m.geom = info.geom;
        m.vs_sha1 = info.vs_sha1;
        m.ps_sha1 = info.ps_sha1;
        slot_to_meta[k] = int32_t(metas.size());
        metas.push_back(m);
        next_sample += 4;
      }
      break;
    }
    case EncoderType::Clear: {
      auto *data = static_cast<ClearEncoderData *>(enc);
      uint32_t samples = 1, fmt = 0;
      uint16_t alloc_id = 0;
      if (data->attachment) {
        auto *tex = data->attachment->allocation->descriptor;
        samples = tex->sampleCount();
        fmt = uint32_t(tex->pixelFormat(data->attachment->key));
        alloc_id = gw2::shortAllocId(data->attachment->allocation);
      }
      Logger::info(gw2::formatPassDumpClear(
          frame_id_, idx, data->width, data->height, data->array_length, samples, fmt, data->clear_dsv, alloc_id
      ));
      if (want_timing) {
        gw2::PassTimingEncoderMeta m{};
        m.kind = gw2::PassTimingKind::Clear;
        m.index = idx;
        m.sample_base = next_sample;
        m.sample_count = 4;
        m.width = data->width;
        m.height = data->height;
        m.samples = std::max(samples, 1u);
        slot_to_meta[k] = int32_t(metas.size());
        metas.push_back(m);
        next_sample += 4;
      }
      break;
    }
    case EncoderType::Resolve: {
      auto *data = static_cast<ResolveEncoderData *>(enc);
      uint32_t w = 0, h = 0, samples = 1, sfmt = 0, dfmt = 0;
      uint16_t src_id = 0, dst_id = 0;
      if (data->src) {
        auto *tex = data->src->allocation->descriptor;
        w = tex->width(data->src->key);
        h = tex->height(data->src->key);
        samples = tex->sampleCount();
        sfmt = uint32_t(tex->pixelFormat(data->src->key));
        src_id = gw2::shortAllocId(data->src->allocation);
      }
      if (data->dst) {
        auto *tex = data->dst->allocation->descriptor;
        dfmt = uint32_t(tex->pixelFormat(data->dst->key));
        dst_id = gw2::shortAllocId(data->dst->allocation);
      }
      bool elide_src = (elide_dead_store_ && data->gw2_dead_src_store) || (discard_view_ && data->gw2_discarded_src);
      uint32_t store =
          uint32_t(elide_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve);
      Logger::info(gw2::formatPassDumpResolve(
          frame_id_, idx, w, h, samples, sfmt, dfmt, store, data->gw2_dead_src_store || data->gw2_discarded_src,
          src_id, dst_id
      ));
      if (want_timing) {
        gw2::PassTimingEncoderMeta m{};
        m.kind = gw2::PassTimingKind::Resolve;
        m.index = idx;
        m.sample_base = next_sample;
        m.sample_count = 4;
        m.width = w;
        m.height = h;
        m.samples = std::max(samples, 1u);
        slot_to_meta[k] = int32_t(metas.size());
        metas.push_back(m);
        next_sample += 4;
      }
      break;
    }
    case EncoderType::Compute: {
      auto *data = static_cast<ComputeEncoderData *>(enc);
      uint32_t dispatches = countComputeDispatches(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      uint32_t pso_count = countDistinctComputePsos(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      auto dom = data->gw2_shaders.dominant();
      Logger::info(gw2::formatPassDumpCompute(frame_id_, idx, dispatches, data->gw2_merged_count, pso_count, dom.cs));
      if (want_timing) {
        gw2::PassTimingEncoderMeta m{};
        m.kind = gw2::PassTimingKind::Compute;
        m.index = idx;
        m.sample_base = next_sample;
        m.sample_count = 2;
        m.ops = dispatches;
        m.merged = data->gw2_merged_count;
        m.pso_count = pso_count;
        m.cs_sha1 = dom.cs;
        slot_to_meta[k] = int32_t(metas.size());
        metas.push_back(m);
        next_sample += 2;
      }
      break;
    }
    case EncoderType::Blit: {
      auto *data = static_cast<BlitEncoderData *>(enc);
      uint32_t cmds = countBlitCommands(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      Logger::info(gw2::formatPassDumpSimple(
          frame_id_, idx, "Blit", std::format("cmds={} merged={}", cmds, data->gw2_merged_count)
      ));
      if (want_timing) {
        gw2::PassTimingEncoderMeta m{};
        m.kind = gw2::PassTimingKind::Blit;
        m.index = idx;
        m.sample_base = next_sample;
        m.sample_count = 2;
        m.ops = cmds;
        m.merged = data->gw2_merged_count;
        slot_to_meta[k] = int32_t(metas.size());
        metas.push_back(m);
        next_sample += 2;
      }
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

  if (!want_timing || next_sample == 0)
    return nullptr;

  WMTTimestampCalibrationSample cal0 = device_.sampleTimestamps();
  if (!(cal0.flags & WMT_TIMESTAMP_STAGE_BOUNDARY)) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed))
      Logger::info("PASSTIME: device does not support stage-boundary timestamp sampling");
    return nullptr;
  }

  auto sbuf = device_.newCounterSampleBuffer(next_sample, true);
  if (!sbuf) {
    Logger::info(std::format("PASSTIME: failed to allocate CounterSampleBuffer (samples={})", next_sample));
    return nullptr;
  }
  if (!pass_timing_accum_)
    pass_timing_accum_ = std::make_shared<gw2::PassTimingFrameAccumulator>(frame_id_);

  return std::make_unique<gw2::PassTimingReadback>(
      device_, std::move(sbuf), next_sample, cal0, frame_id_, chunk_idx, seq_id, std::move(metas),
      std::move(slot_to_meta), pass_timing_accum_
  );
}

} // namespace dxmt
