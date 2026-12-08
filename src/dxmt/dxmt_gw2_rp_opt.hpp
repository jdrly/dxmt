#pragma once

// Render-pass load/store optimization and one-shot per-frame pass dump:
// - DXMT_ELIDE_DEAD_STORE: drop colour and MSAA stores proven overwritten by a later full-target
//   clear or LoadActionClear with no intervening read in the same chunk.
// - DXMT_DISCARD_VIEW: implement full-view DiscardView/DiscardView1 for RTVs and DSVs, turning
//   discarded writes into StoreActionDontCare (or MultisampleResolve) and discarded next-pass
//   loads into LoadActionDontCare until any intervening access invalidates the pending discard.
// - DXMT_FOLD_CLEAR_RESOLVE: convert a standalone Resolve of a freshly cleared MSAA target into a
//   direct Clear of the resolve destination, letting the source Clear fold into a later Render pass.
// - DXMT_DEDUP_RESOLVE: eliminate redundant standalone Resolve passes whose (src, dst) pair is
//   already up to date with no intervening write to either allocation, preserving all fences.
// - DXMT_OPAQUE_FULLSCREEN_DONTCARE: upgrade LoadActionLoad to LoadActionDontCare on colour slots
//   overwritten by a Render pass's first procedural opaque fullscreen draw.
// - DXMT_PASS_DUMP: one-shot per-frame encoder dump in bounded <=900-byte log lines.
//
// Pure C++20 (no Windows or Metal headers): tests/gw2/rp_opt_test.cpp and rp_wave2_test.cpp
// build it natively.

#include "dxmt_gw2_cmds.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace dxmt::gw2 {

// Plane bit for colour attachments; complements kDepthPlane (1) and kStencilPlane (2).
constexpr uint8_t kColorPlane = 4;

// Hard line-length ceiling for PASSDUMP log lines (Wine stderr truncates past 1020 bytes,
// and the fork splits stderr lines at 900 bytes).
constexpr size_t kPassDumpMaxLine = 900;

// Switches (declared with sw::Switch in dxmt_gw2_rp_opt.cpp).
bool elideDeadStore();
void deadStoreElided();
bool discardViewEnabled();
void discardViewActed();
bool foldClearResolve();
void foldClearResolveActed();
bool dedupResolve();
void dedupResolveActed();
bool opaqueFullscreenDontCare();
void opaqueFullscreenDontCareActed();
bool batchBlitCompute();
void batchBlitComputeActed();
uint32_t passDumpTargetFrame();
bool passDumpPending();
void markPassDumpDone();
bool passTimingEnabled();

// Maps raw DXMT_PASS_DUMP value: 0 = disabled, 1 = frame 120, N >= 2 = frame N.
constexpr uint32_t
resolvePassDumpFrame(uint32_t raw) {
  return raw == 0 ? 0u : (raw == 1 ? 120u : raw);
}

// Rewrites a dead colour/MSAA store action:
// - Store -> DontCare
// - StoreAndMultisampleResolve -> MultisampleResolve (keeps resolve target intact)
// Returns true iff `action` was changed.
template <typename StoreAction>
constexpr bool
elideDeadStoreAction(
    StoreAction &action, StoreAction store_val, StoreAction dont_care_val, StoreAction store_and_resolve_val,
    StoreAction resolve_val
) {
  if (action == store_val) {
    action = dont_care_val;
    return true;
  }
  if (action == store_and_resolve_val) {
    action = resolve_val;
    return true;
  }
  return false;
}

template <typename Render, typename StoresFn, typename ClearsFn>
inline uint8_t
markDeadDepthStencilStoreByRender(Render *r0, const Render *r1, StoresFn &&stores, ClearsFn &&clears) {
  if (!r0 || !r1)
    return 0;
  if (r0->render_target_width == 0 || r0->render_target_height == 0)
    return 0;
  if (r0->render_target_width != r1->render_target_width ||
      r0->render_target_height != r1->render_target_height ||
      r0->render_target_array_length != r1->render_target_array_length)
    return 0;
  if (r1->fence_wait_vertex.intersectedWith(r0->fence_update))
    return 0;

  uint8_t marked = 0;
  if ((r0->dsv_planar_flags & kDepthPlane) && (r1->dsv_planar_flags & kDepthPlane) &&
      !(r0->dsv_readonly_flags & kDepthPlane) && !(r1->dsv_readonly_flags & kDepthPlane) &&
      r0->depth.attachment && r0->depth.attachment == r1->depth.attachment &&
      r0->depth.depth_plane == r1->depth.depth_plane && r0->depth.level == r1->depth.level &&
      r0->depth.slice == r1->depth.slice && stores(r0->depth.store_action) && clears(r1->depth.load_action)) {
    r0->gw2_dead_ds_store |= kDepthPlane;
    marked |= kDepthPlane;
  }
  if ((r0->dsv_planar_flags & kStencilPlane) && (r1->dsv_planar_flags & kStencilPlane) &&
      !(r0->dsv_readonly_flags & kStencilPlane) && !(r1->dsv_readonly_flags & kStencilPlane) &&
      r0->stencil.attachment && r0->stencil.attachment == r1->stencil.attachment &&
      r0->stencil.depth_plane == r1->stencil.depth_plane && r0->stencil.level == r1->stencil.level &&
      r0->stencil.slice == r1->stencil.slice && stores(r0->stencil.store_action) && clears(r1->stencil.load_action)) {
    r0->gw2_dead_ds_store |= kStencilPlane;
    marked |= kStencilPlane;
  }
  return marked;
}

// Mark a standalone Resolve encoder's MSAA src store dead when a later standalone colour Clear
// overwrites the full src view with no intervening read or write, and Resolve was the sole reader
// since the last write (no concurrent reader before Resolve).
template <typename Resolve, typename Clear>
inline bool
markDeadResolveStoreByClear(
    Resolve *resolve, const Clear *clear, uint32_t src_width, uint32_t src_height, uint32_t src_layers
) {
  if (!resolve->gw2_sole_reader || !resolve->src)
    return false;
  if (clear->clear_dsv)
    return false;
  if (clear->gw2_prev_reader_id != resolve->id || clear->gw2_prev_writer_id >= resolve->id)
    return false;
  if (!colorStoreOverwrittenByClear(
          resolve->src.ptr(), true, 0, src_width, src_height, src_layers, clear->attachment.ptr(), 0, clear->width,
          clear->height, clear->array_length
      ))
    return false;
  resolve->gw2_dead_src_store = true;
  return true;
}

// Mark a standalone Resolve encoder's MSAA src store dead when a later Render encoder clears the
// full src view via a folded LoadActionClear, with no intervening read or write and no other slot
// in `render` loading `resolve->src`.
template <typename Resolve, typename Render, typename ClearsFn>
inline bool
markDeadResolveStoreByRender(
    Resolve *resolve, const Render *render, uint32_t src_width, uint32_t src_height, uint32_t src_layers,
    ClearsFn &&clears
) {
  if (!resolve->gw2_sole_reader || !resolve->src)
    return false;
  unsigned count = render->render_target_count < render->colors.size() ? render->render_target_count
                                                                       : unsigned(render->colors.size());
  bool matched = false;
  for (unsigned k = 0; k < count; k++) {
    const auto &a1 = render->colors[k];
    if (!a1.attachment || a1.attachment.ptr() != resolve->src.ptr())
      continue;
    if (!clears(a1.load_action))
      return false;
    if (a1.gw2_clear_prev_reader_id != resolve->id || a1.gw2_clear_prev_writer_id >= resolve->id)
      continue;
    if (colorStoreOverwrittenByClear(
            resolve->src.ptr(), true, 0, src_width, src_height, src_layers, a1.attachment.ptr(), a1.depth_plane,
            render->render_target_width, render->render_target_height, render->render_target_array_length
        ))
      matched = true;
  }
  if (!matched)
    return false;
  resolve->gw2_dead_src_store = true;
  return true;
}

// Per-TextureAllocation pending full-view DiscardView state (encode thread only).
// Any GPU access (read, write, clear, copy, blit, resolve, present) clears it so valid contents
// written or read after DiscardView are never dropped.
struct PendingDiscard {
  uint64_t view_id = 0;
  uint32_t depth_plane = 0;
  uint8_t planes = 0; // bitmask of kDepthPlane, kStencilPlane, kColorPlane

  constexpr bool
  active() const {
    return planes != 0;
  }

  constexpr void
  clear() {
    planes = 0;
  }

  constexpr void
  set(uint64_t view, uint32_t plane, uint8_t discard_planes) {
    if (!discard_planes)
      return;
    if (planes != 0 && view_id == view && depth_plane == plane) {
      planes |= discard_planes;
    } else {
      view_id = view;
      depth_plane = plane;
      planes = discard_planes;
    }
  }

  // Consume matching discarded planes for the next render pass bind on (view, plane) and clear
  // all pending discard state on this allocation.
  constexpr uint8_t
  consume(uint64_t view, uint32_t plane, uint8_t want_planes) {
    uint8_t matched = 0;
    if (planes != 0 && view_id == view && depth_plane == plane)
      matched = uint8_t(planes & want_planes);
    planes = 0;
    return matched;
  }
};

// Try to elide attachment store action(s) on the immediately preceding Render encoder in the chunk
// when DiscardView targets `view_ptr` with full target coverage and no encoder after `render` has
// read or written the allocation.
template <typename Render, typename StoreAction>
inline bool
tryElideDiscardOnRender(
    Render *render, const void *view_ptr, uint32_t depth_plane, uint32_t width, uint32_t height,
    uint32_t array_length, uint8_t planes, uint64_t last_reader_id, uint64_t last_writer_id, StoreAction store_val,
    StoreAction dont_care_val, StoreAction store_and_resolve_val, StoreAction resolve_val
) {
  if (!render || !view_ptr || !planes)
    return false;
  if (last_writer_id != render->id || last_reader_id > render->id)
    return false;
  uint32_t render_layers = render->render_target_array_length ? render->render_target_array_length : 1u;
  uint32_t discard_layers = array_length ? array_length : 1u;
  if (width < render->render_target_width || height < render->render_target_height || discard_layers < render_layers)
    return false;

  bool changed = false;
  if (planes & kColorPlane) {
    unsigned count = render->render_target_count < render->colors.size() ? render->render_target_count
                                                                         : unsigned(render->colors.size());
    for (unsigned i = 0; i < count; i++) {
      auto &color = render->colors[i];
      if (color.attachment.ptr() == view_ptr && color.depth_plane == depth_plane) {
        if (elideDeadStoreAction(color.store_action, store_val, dont_care_val, store_and_resolve_val, resolve_val))
          changed = true;
      }
    }
  }
  if ((planes & kDepthPlane) && !(render->dsv_readonly_flags & kDepthPlane) &&
      render->depth.attachment.ptr() == view_ptr) {
    if (render->depth.store_action == store_val) {
      render->depth.store_action = dont_care_val;
      changed = true;
    }
  }
  if ((planes & kStencilPlane) && !(render->dsv_readonly_flags & kStencilPlane) &&
      render->stencil.attachment.ptr() == view_ptr) {
    if (render->stencil.store_action == store_val) {
      render->stencil.store_action = dont_care_val;
      changed = true;
    }
  }
  return changed;
}

// Try to mark the immediately preceding standalone Resolve encoder's MSAA src discarded when
// DiscardView targets its src with full coverage and no intervening read/write.
template <typename Resolve>
inline bool
tryElideDiscardOnResolve(
    Resolve *resolve, const void *view_ptr, uint32_t width, uint32_t height, uint32_t array_length,
    uint32_t src_width, uint32_t src_height, uint32_t src_layers, uint8_t planes, uint64_t last_reader_id,
    uint64_t last_writer_id
) {
  if (!resolve || !view_ptr || !(planes & kColorPlane))
    return false;
  if (!resolve->gw2_sole_reader || resolve->src.ptr() != view_ptr)
    return false;
  if (last_reader_id != resolve->id || last_writer_id >= resolve->id)
    return false;
  if (!colorStoreOverwrittenByClear(
          resolve->src.ptr(), true, 0, src_width, src_height, src_layers, view_ptr, 0, width, height, array_length
      ))
    return false;
  resolve->gw2_discarded_src = true;
  return true;
}

// --- Wave 2: Clear+Resolve folding (DXMT_FOLD_CLEAR_RESOLVE)

struct ClearResolveCandidate {
  const void *clear_alloc = nullptr;
  uint32_t clear_dsv = 0;
  uint32_t clear_mip_start = 0;
  uint32_t clear_mip_end = 0;
  uint32_t clear_array_start = 0;
  uint32_t clear_array_end = 0;
  uint32_t clear_width = 0;
  uint32_t clear_height = 0;
  uint32_t clear_format = 0;
  uint64_t clear_id = 0;

  const void *src_alloc = nullptr;
  uint32_t src_mip_start = 0;
  uint32_t src_mip_end = 0;
  uint32_t src_array_start = 0;
  uint32_t src_array_end = 0;
  uint32_t src_width = 0;
  uint32_t src_height = 0;
  uint32_t src_format = 0;
  uint32_t src_samples = 1;
  uint64_t src_last_writer_id = 0;

  const void *dst_alloc = nullptr;
  uint32_t dst_width = 0;
  uint32_t dst_height = 0;
  uint32_t dst_format = 0;
  bool dst_render_target_usage = false;
};

// Returns true iff a standalone Resolve(src -> dst) after a full-target colour Clear(src)
// with no intervening write to src can be converted into a direct Clear(dst) with the same colour.
constexpr bool
canConvertClearResolve(const ClearResolveCandidate &c) {
  if (c.clear_dsv != 0)
    return false;
  if (!c.clear_alloc || !c.src_alloc || !c.dst_alloc)
    return false;
  if (c.clear_alloc != c.src_alloc || c.dst_alloc == c.src_alloc)
    return false;
  if (c.src_samples <= 1)
    return false;
  if (c.src_last_writer_id != c.clear_id)
    return false;
  if (c.clear_mip_start > c.src_mip_start || c.clear_mip_end < c.src_mip_end)
    return false;
  if (c.clear_array_start > c.src_array_start || c.clear_array_end < c.src_array_end)
    return false;
  if (c.src_width == 0 || c.src_height == 0 || c.src_width != c.dst_width || c.src_height != c.dst_height)
    return false;
  if (c.clear_width < c.src_width || c.clear_height < c.src_height)
    return false;
  if (c.clear_format == 0 || c.clear_format != c.src_format || c.src_format != c.dst_format)
    return false;
  return c.dst_render_target_usage;
}

// Detach a converted Clear(dst) from Clear(src) while preserving all transitive waits that
// Clear(src) carried (so later encoders depending on Clear(dst)'s id still wait on everything
// before Clear(src)).
template <typename FenceSet>
inline void
detachClearFromConvertedResolveFences(
    FenceSet &dst_clear_wait, const FenceSet &dst_clear_update, const FenceSet &src_clear_wait,
    const FenceSet &src_clear_update
) {
  dst_clear_wait.subtract(src_clear_update);
  dst_clear_wait.merge(src_clear_wait);
  dst_clear_wait.subtract(dst_clear_update);
}

// Fold Clear(src)'s fences into a subsequent Render(src) pass without leaving self-waits.
template <typename FenceSet>
inline void
foldClearFencesIntoRender(
    FenceSet &render_wait, FenceSet &render_update, const FenceSet &render_update_vertex, const FenceSet &clear_wait,
    const FenceSet &clear_update
) {
  render_update.merge(clear_update);
  render_wait.merge(clear_wait);
  render_wait.subtract(render_update);
  render_wait.subtract(render_update_vertex);
}

// Lightweight per-encoder view for pure Clear(src) -> Render(src) fold target scanning
// after Resolve(src -> dst) has been converted to Clear(dst).
enum class ClearFoldNodeKind : uint8_t { Null, Sync, Render, Other };

struct ClearFoldScanNode {
  ClearFoldNodeKind kind = ClearFoldNodeKind::Other;
  uint64_t id = 0;
  bool depends_on_clear = false;
  bool vertex_waits_on_clear = false;
  uint32_t rt_array_length = 0;
  int matched_slot = -1; // colour slot matching clear->attachment, or -1
  bool other_slot_uses_src = false;
  uint64_t matched_bind_prev_writer_id = 0;
  uint64_t matched_bind_prev_reader_id = 0;
};

struct ClearFoldScanInput {
  uint64_t clear_id = 0;
  uint64_t resolve_id = 0;
  uint32_t clear_array_length = 0;
  uint64_t max_id_distance = 64; // matches kLane
  bool blocked_before_resolve = false;
  bool resolve_sole_reader = false;
};

// Scans `nodes` (encoders strictly after the converted Resolve) and returns the index of the
// Render pass that can fold Clear(src), or -1 if Clear(src) must remain in place.
inline int
findClearFoldRenderTarget(const ClearFoldScanInput &in, const ClearFoldScanNode *nodes, size_t count) {
  if (in.blocked_before_resolve || !in.resolve_sole_reader || !nodes || count == 0)
    return -1;
  for (size_t k = 0; k < count; k++) {
    const auto &node = nodes[k];
    if (node.kind == ClearFoldNodeKind::Null)
      continue;
    if (node.kind == ClearFoldNodeKind::Sync)
      return -1;
    if (node.kind == ClearFoldNodeKind::Render) {
      if (node.rt_array_length == in.clear_array_length && node.id > in.clear_id &&
          (node.id - in.clear_id) < in.max_id_distance && !node.vertex_waits_on_clear && node.matched_slot >= 0 &&
          !node.other_slot_uses_src && node.matched_bind_prev_writer_id == in.clear_id &&
          node.matched_bind_prev_reader_id == in.resolve_id) {
        return int(k);
      }
    }
    if (node.depends_on_clear)
      return -1;
  }
  return -1;
}

// --- Wave 2: Redundant standalone Resolve elimination (DXMT_DEDUP_RESOLVE)

struct ResolveDedupEntry {
  const void *src_alloc = nullptr;
  uint64_t src_key = 0;
  const void *dst_alloc = nullptr;
  uint64_t dst_key = 0;
  uint64_t src_write_epoch = 0;
  uint64_t dst_write_epoch = 0;
};

class ResolveDedupTracker {
public:
  void
  clear() {
    entries_.clear();
  }

  void
  invalidate(const void *alloc) {
    if (!alloc)
      return;
    std::erase_if(entries_, [alloc](const ResolveDedupEntry &e) {
      return e.src_alloc == alloc || e.dst_alloc == alloc;
    });
  }

  void
  record(
      const void *src_alloc, uint64_t src_key, const void *dst_alloc, uint64_t dst_key, uint64_t src_write_epoch,
      uint64_t dst_write_epoch
  ) {
    if (!src_alloc || !dst_alloc || src_alloc == dst_alloc)
      return;
    invalidate(dst_alloc);
    entries_.push_back({src_alloc, src_key, dst_alloc, dst_key, src_write_epoch, dst_write_epoch});
  }

  bool
  isClean(
      const void *src_alloc, uint64_t src_key, const void *dst_alloc, uint64_t dst_key, uint64_t src_write_epoch,
      uint64_t dst_write_epoch_before
  ) const {
    if (!src_alloc || !dst_alloc || src_alloc == dst_alloc)
      return false;
    for (const auto &e : entries_) {
      if (e.src_alloc == src_alloc && e.src_key == src_key && e.dst_alloc == dst_alloc && e.dst_key == dst_key &&
          e.src_write_epoch == src_write_epoch && e.dst_write_epoch == dst_write_epoch_before)
        return true;
    }
    return false;
  }

  // Advance dst_write_epoch after eliminating a redundant Resolve whose recording bumped
  // dst's write epoch, so a third identical Resolve in the same chunk also matches.
  void
  advanceDstEpoch(
      const void *src_alloc, uint64_t src_key, const void *dst_alloc, uint64_t dst_key, uint64_t new_dst_write_epoch
  ) {
    for (auto &e : entries_) {
      if (e.src_alloc == src_alloc && e.src_key == src_key && e.dst_alloc == dst_alloc && e.dst_key == dst_key)
        e.dst_write_epoch = new_dst_write_epoch;
    }
  }

  size_t
  size() const {
    return entries_.size();
  }

private:
  std::vector<ResolveDedupEntry> entries_;
};

// Transfer an eliminated duplicate Resolve's waits and updates to the immediately preceding
// surviving fenced encoder. Every fence in dup_wait is updated at or before that encoder, so
// merging preserves all transitive ordering without cycles or self-waits.
template <typename FenceSet>
inline void
mergeEliminatedResolveIntoPrevious(
    FenceSet &prev_wait, FenceSet &prev_update, std::type_identity_t<const FenceSet *> prev_update_vertex,
    const FenceSet &dup_wait, const FenceSet &dup_update
) {
  prev_update.merge(dup_update);
  prev_wait.merge(dup_wait);
  prev_wait.subtract(prev_update);
  if (prev_update_vertex)
    prev_wait.subtract(*prev_update_vertex);
}

// Transfer an eliminated duplicate Resolve's waits and updates to the immediately following
// surviving fenced encoder (used only when no preceding fenced encoder is adjacent).
template <typename FenceSet>
inline void
mergeEliminatedResolveIntoNext(
    FenceSet &next_wait, FenceSet &next_update, std::type_identity_t<FenceSet *> next_wait_vertex,
    std::type_identity_t<const FenceSet *> next_update_vertex, const FenceSet &dup_wait, const FenceSet &dup_update
) {
  if (next_wait_vertex && next_wait_vertex->intersectedWith(dup_update)) {
    next_wait_vertex->merge(dup_wait);
    next_wait_vertex->subtract(dup_update);
    if (next_update_vertex)
      next_wait_vertex->subtract(*next_update_vertex);
  }
  next_update.merge(dup_update);
  next_wait.merge(dup_wait);
  next_wait.subtract(next_update);
  if (next_update_vertex)
    next_wait.subtract(*next_update_vertex);
}

// Lightweight per-encoder view for pure chunk-order redundant Resolve planning.
enum class DedupEncKind : uint8_t { Null, Render, Clear, Resolve, WaitForEvent, SafeHost, Barrier };

constexpr bool
isDedupSafeHostKind(DedupEncKind k) {
  return k == DedupEncKind::Render || k == DedupEncKind::Clear || k == DedupEncKind::Resolve ||
         k == DedupEncKind::SafeHost;
}

struct DedupScanRenderResolve {
  const void *src_alloc = nullptr;
  uint64_t src_key = 0;
  const void *dst_alloc = nullptr;
  uint64_t dst_key = 0;
  uint64_t src_write_epoch = 0;
  uint64_t dst_write_epoch = 0;
};

struct DedupScanEncoder {
  DedupEncKind kind = DedupEncKind::Barrier;
  // Render writes (up to 8 colour + 8 resolve + depth + stencil = 18) and resolved slots.
  std::array<const void *, 18> written_allocs{};
  uint8_t written_count = 0;
  std::array<DedupScanRenderResolve, 8> render_resolves{};
  uint8_t render_resolve_count = 0;
  // Clear target.
  const void *clear_alloc = nullptr;
  // Standalone Resolve operands and write epochs.
  const void *src_alloc = nullptr;
  uint64_t src_key = 0;
  const void *dst_alloc = nullptr;
  uint64_t dst_key = 0;
  uint64_t src_write_epoch = 0;
  uint64_t dst_write_epoch_before = 0;
  uint64_t dst_write_epoch_after = 0;
};

struct DedupResolveAction {
  uint32_t resolve_idx = 0;
  uint32_t host_idx = 0;
  bool host_is_prev = true;
};

// Scans a chunk's encoders in order and returns the list of redundant standalone Resolve passes
// to eliminate along with the adjacent surviving fenced host encoder that inherits their fences.
inline std::vector<DedupResolveAction>
planDedupResolves(const DedupScanEncoder *encs, size_t count) {
  std::vector<DedupResolveAction> actions;
  if (!encs || count < 2)
    return actions;
  ResolveDedupTracker tracker;
  std::vector<bool> eliminated(count, false);

  for (size_t k = 0; k < count; k++) {
    const auto &enc = encs[k];
    switch (enc.kind) {
    case DedupEncKind::Null:
      break;
    case DedupEncKind::WaitForEvent:
      tracker.clear();
      break;
    case DedupEncKind::Render: {
      for (uint8_t i = 0; i < enc.written_count; i++)
        tracker.invalidate(enc.written_allocs[i]);
      for (uint8_t i = 0; i < enc.render_resolve_count; i++) {
        const auto &r = enc.render_resolves[i];
        if (r.src_alloc && r.dst_alloc && r.dst_write_epoch != 0)
          tracker.record(r.src_alloc, r.src_key, r.dst_alloc, r.dst_key, r.src_write_epoch, r.dst_write_epoch);
      }
      break;
    }
    case DedupEncKind::Clear:
      tracker.invalidate(enc.clear_alloc);
      break;
    case DedupEncKind::Resolve: {
      if (!enc.src_alloc || !enc.dst_alloc)
        break;
      if (tracker.isClean(
              enc.src_alloc, enc.src_key, enc.dst_alloc, enc.dst_key, enc.src_write_epoch, enc.dst_write_epoch_before
          )) {
        int prev_host = -1;
        for (size_t m = k; m-- > 0;) {
          if (encs[m].kind == DedupEncKind::Null || eliminated[m])
            continue;
          if (isDedupSafeHostKind(encs[m].kind))
            prev_host = int(m);
          break;
        }
        int next_host = -1;
        if (prev_host < 0) {
          for (size_t n = k + 1; n < count; n++) {
            if (encs[n].kind == DedupEncKind::Null || eliminated[n])
              continue;
            if (isDedupSafeHostKind(encs[n].kind))
              next_host = int(n);
            break;
          }
        }
        if (prev_host >= 0) {
          actions.push_back({uint32_t(k), uint32_t(prev_host), true});
          eliminated[k] = true;
          tracker.advanceDstEpoch(enc.src_alloc, enc.src_key, enc.dst_alloc, enc.dst_key, enc.dst_write_epoch_after);
          break;
        }
        if (next_host >= 0) {
          actions.push_back({uint32_t(k), uint32_t(next_host), false});
          eliminated[k] = true;
          tracker.advanceDstEpoch(enc.src_alloc, enc.src_key, enc.dst_alloc, enc.dst_key, enc.dst_write_epoch_after);
          break;
        }
      }
      tracker.record(
          enc.src_alloc, enc.src_key, enc.dst_alloc, enc.dst_key, enc.src_write_epoch, enc.dst_write_epoch_after
      );
      break;
    }
    case DedupEncKind::SafeHost:
    case DedupEncKind::Barrier:
      break;
    }
  }
  return actions;
}

// --- Wave 2: Opaque procedural fullscreen LoadActionDontCare (DXMT_OPAQUE_FULLSCREEN_DONTCARE)

// Required D3D11_COLOR_WRITE_ENABLE bitmask (R=1, G=2, B=4, A=8) to overwrite every channel of
// a WMTPixelFormat. Returns 0xFF for invalid/unknown-invalid format 0.
constexpr uint8_t
colorFormatRequiredWriteMask(uint32_t wmt_pixel_format) {
  constexpr uint32_t kCustomSwizzleMask = 0xFFFu << 12;
  uint32_t base = wmt_pixel_format & ~kCustomSwizzleMask;
  switch (base) {
  case 0: // WMTPixelFormatInvalid
    return 0xFFu;
  case 1: // WMTPixelFormatA8Unorm
    return 0x8u;
  case 10: // R8Unorm
  case 11: // R8Unorm_sRGB
  case 12: // R8Snorm
  case 13: // R8Uint
  case 14: // R8Sint
  case 20: // R16Unorm
  case 22: // R16Snorm
  case 23: // R16Uint
  case 24: // R16Sint
  case 25: // R16Float
  case 53: // R32Uint
  case 54: // R32Sint
  case 55: // R32Float
    return 0x1u;
  case 30:  // RG8Unorm
  case 31:  // RG8Unorm_sRGB
  case 32:  // RG8Snorm
  case 33:  // RG8Uint
  case 34:  // RG8Sint
  case 60:  // RG16Unorm
  case 62:  // RG16Snorm
  case 63:  // RG16Uint
  case 64:  // RG16Sint
  case 65:  // RG16Float
  case 103: // RG32Uint
  case 104: // RG32Sint
  case 105: // RG32Float
    return 0x3u;
  case 40:  // B5G6R5Unorm
  case 92:  // RG11B10Float
  case 93:  // RGB9E5Float
  case 554: // BGR10_XR
  case 555: // BGR10_XR_sRGB
    return 0x7u;
  default:
    return 0xFu;
  }
}

// First-draw diagnostic summary stored on RenderEncoderData for PASSDUMP.
struct FirstDrawDiag {
  bool seen = false;
  uint32_t vertex_count = 0;
  bool no_input_layout = false;
  uint8_t cull_mode = 0; // D3D11_CULL_MODE: 1=NONE, 2=FRONT, 3=BACK
  bool blend_blocks = false;
  bool discard_or_cov = false;
  bool ds_blocks = false;
  bool vp_covers = false;
  bool vs_const = false; // non-indexed, start_vertex==0, resource-free VS (SV_VertexID only)
  uint8_t fsdc_mask = 0; // colour slots actually upgraded from Load -> DontCare
};

struct OpaqueFullscreenSlotInput {
  bool active = false;
  uint32_t pixel_format = 0;
  bool blend_enable = false;
  bool logic_op_enable = false;
  uint8_t write_mask = 0;
};

struct OpaqueFullscreenDrawInput {
  bool ordinary_pipeline = false;
  bool has_input_layout = false;
  bool has_predicate = false;
  bool is_indexed = false;
  uint32_t start_vertex = 0;
  uint32_t topology = 0; // D3D11_PRIMITIVE_TOPOLOGY (4=TRIANGLELIST, 5=TRIANGLESTRIP)
  uint32_t vertex_count = 0;
  uint32_t instance_count = 0;

  bool has_vertex_shader = false;
  uint16_t vs_cbuf_mask = 0;
  uint16_t vs_sampler_mask = 0;
  uint64_t vs_srv_lo = 0;
  uint64_t vs_srv_hi = 0;
  uint64_t vs_uav_mask = 0;

  bool has_pixel_shader = false;
  bool ps_has_discard = false;
  bool ps_has_coverage_output = false;
  uint32_t ps_valid_render_targets = 0;

  bool alpha_to_coverage = false;
  uint32_t sample_mask = 0xffffffffu;
  uint32_t sample_count = 1;

  uint8_t dsv_planar_flags = 0; // kDepthPlane (1), kStencilPlane (2)
  bool depth_enable = false;
  uint32_t depth_func = 0; // D3D11_COMPARISON_ALWAYS == 8
  bool stencil_enable = false;

  uint32_t fill_mode = 0; // D3D11_FILL_SOLID == 3
  uint32_t cull_mode = 0; // D3D11_CULL_NONE == 1, FRONT == 2, BACK == 3
  bool scissor_enable = false;

  uint32_t rt_width = 0;
  uint32_t rt_height = 0;
  uint32_t rt_array_length = 0;

  uint32_t num_viewports = 0;
  float vp_x = 0.0f;
  float vp_y = 0.0f;
  float vp_w = 0.0f;
  float vp_h = 0.0f;

  uint32_t num_scissors = 0;
  int32_t sc_left = 0;
  int32_t sc_top = 0;
  int32_t sc_right = 0;
  int32_t sc_bottom = 0;

  uint32_t num_rtvs = 0;
  std::array<OpaqueFullscreenSlotInput, 8> slots{};
};

// Evaluates all safety preconditions for upgrading colour attachments from LoadActionLoad to
// LoadActionDontCare on a Render pass's first draw. Populates `diag` for PASSDUMP and returns the
// bitmask of colour slots eligible for DontCare.
constexpr uint8_t
evaluateOpaqueFullscreenDontCare(const OpaqueFullscreenDrawInput &in, FirstDrawDiag &diag) {
  constexpr uint32_t kTriangleList = 4;
  constexpr uint32_t kTriangleStrip = 5;
  constexpr uint32_t kComparisonAlways = 8;
  constexpr uint32_t kFillSolid = 3;
  constexpr uint32_t kCullNone = 1;

  diag = {};
  diag.seen = true;
  diag.vertex_count = in.vertex_count;
  diag.no_input_layout = !in.has_input_layout;
  diag.cull_mode = uint8_t(in.cull_mode);

  bool vs_resource_free = in.has_vertex_shader && in.vs_cbuf_mask == 0 && in.vs_sampler_mask == 0 &&
                          in.vs_srv_lo == 0 && in.vs_srv_hi == 0 && in.vs_uav_mask == 0;
  diag.vs_const = !in.is_indexed && in.start_vertex == 0 && vs_resource_free;

  bool geom_ok = !in.has_input_layout && diag.vs_const && in.instance_count == 1 &&
                 ((in.topology == kTriangleList && (in.vertex_count == 3 || in.vertex_count == 6)) ||
                  (in.topology == kTriangleStrip && in.vertex_count == 4));

  bool ps_ok = in.has_pixel_shader && !in.ps_has_discard && !in.ps_has_coverage_output;
  diag.discard_or_cov = !ps_ok;

  bool depth_rejects = (in.dsv_planar_flags & kDepthPlane) != 0 && in.depth_enable && in.depth_func != kComparisonAlways;
  bool stencil_rejects = (in.dsv_planar_flags & kStencilPlane) != 0 && in.stencil_enable;
  diag.ds_blocks = depth_rejects || stencil_rejects;

  bool rs_ok = (in.fill_mode == kFillSolid) && (in.cull_mode == kCullNone);

  bool vp_ok = in.rt_width > 0 && in.rt_height > 0 && in.num_viewports >= 1 && in.vp_x <= 0.0f && in.vp_y <= 0.0f &&
               (in.vp_x + in.vp_w) >= float(in.rt_width) && (in.vp_y + in.vp_h) >= float(in.rt_height);
  bool sc_ok = !in.scissor_enable ||
               (in.num_scissors >= 1 && in.sc_left <= 0 && in.sc_top <= 0 &&
                in.sc_right >= int32_t(in.rt_width) && in.sc_bottom >= int32_t(in.rt_height));
  diag.vp_covers = vp_ok && sc_ok;

  uint32_t sample_count = in.sample_count > 1u ? in.sample_count : 1u;
  uint32_t req_samples = sample_count >= 32u ? 0xffffffffu : ((1u << sample_count) - 1u);
  bool global_blend_ok = !in.alpha_to_coverage && ((in.sample_mask & req_samples) == req_samples);

  uint8_t candidate_slots = 0;
  bool any_slot_blocked = false;
  uint32_t count = in.num_rtvs < in.slots.size() ? in.num_rtvs : uint32_t(in.slots.size());
  for (uint32_t i = 0; i < count; i++) {
    const auto &s = in.slots[i];
    if (!s.active)
      continue;
    uint8_t req_channels = colorFormatRequiredWriteMask(s.pixel_format);
    bool ps_writes = (in.ps_valid_render_targets & (1u << i)) != 0;
    bool slot_ok = global_blend_ok && ps_writes && !s.blend_enable && !s.logic_op_enable && req_channels != 0xFFu &&
                   ((s.write_mask & req_channels) == req_channels);
    if (slot_ok)
      candidate_slots |= uint8_t(1u << i);
    else
      any_slot_blocked = true;
  }
  diag.blend_blocks = !global_blend_ok || any_slot_blocked;

  bool pass_ok = in.ordinary_pipeline && !in.has_predicate && in.rt_array_length <= 1;
  if (!pass_ok || !geom_ok || !ps_ok || diag.ds_blocks || !rs_ok || !diag.vp_covers)
    return 0;
  return candidate_slots;
}

constexpr uint64_t kBatchMaxFenceIdSpan = 255;

enum class BatchEncKind : uint8_t { Null, Blit, Compute, Barrier };

enum class BatchComputeCmdKind : uint8_t { Other, SetPSO, Dispatch, Disallowed };

template <typename CmdNode, typename ClassifyFn>
inline bool
isComputeCommandListFusible(const CmdNode *first, ClassifyFn &&classify) {
  if (!first)
    return false;
  bool has_pso = false;
  bool has_dispatch = false;
  for (auto *cmd = first; cmd; cmd = static_cast<const CmdNode *>(cmd->next.ptr)) {
    switch (classify(cmd->type)) {
    case BatchComputeCmdKind::SetPSO:
      has_pso = true;
      break;
    case BatchComputeCmdKind::Dispatch:
      if (!has_pso)
        return false;
      has_dispatch = true;
      break;
    case BatchComputeCmdKind::Disallowed:
      return false;
    case BatchComputeCmdKind::Other:
      break;
    }
  }
  return has_pso && has_dispatch;
}

template <typename FenceSet> struct BatchScanEncoder {
  BatchEncKind kind = BatchEncKind::Barrier;
  uint64_t id = 0;
  bool is_barrier = false;
  bool compute_fusible = true;
  uint64_t argbuf_handle = 0;
  bool argbuf_resident = false;
  FenceSet fence_wait{};
  FenceSet fence_update{};
};

struct BatchFuseAction {
  uint32_t src_idx = 0;
  uint32_t dst_idx = 0;
  bool is_compute = false;
};

template <typename FenceSet>
inline std::vector<BatchFuseAction>
planBatchBlitCompute(
    const BatchScanEncoder<FenceSet> *encs, size_t count, uint64_t max_id_distance = kBatchMaxFenceIdSpan
) {
  std::vector<BatchFuseAction> actions;
  if (!encs || count < 2)
    return actions;

  std::vector<BatchScanEncoder<FenceSet>> work(encs, encs + count);

  auto isRunBarrier = [](const BatchScanEncoder<FenceSet> &e) {
    if (e.kind == BatchEncKind::Null)
      return false;
    return e.kind == BatchEncKind::Barrier || e.is_barrier || e.id == ~0ull;
  };
  auto hasDep = [](const BatchScanEncoder<FenceSet> &a, const BatchScanEncoder<FenceSet> &b) {
    return a.fence_update.intersectedWith(b.fence_wait) || b.fence_update.intersectedWith(a.fence_wait);
  };

  size_t pos = 0;
  while (pos < count) {
    while (pos < count && (work[pos].kind == BatchEncKind::Null || isRunBarrier(work[pos])))
      pos++;
    size_t run_begin = pos;
    while (pos < count && !isRunBarrier(work[pos]))
      pos++;
    size_t run_end = pos;
    if (run_end - run_begin < 2)
      continue;

    for (size_t j = run_begin; j < run_end; j++) {
      if (work[j].kind != BatchEncKind::Blit)
        continue;
      int best = -1;
      for (size_t k = j; k-- > run_begin;) {
        if (work[k].kind == BatchEncKind::Null)
          continue;
        if (work[j].id <= work[k].id || (work[j].id - work[k].id) >= max_id_distance)
          break;
        if (hasDep(work[j], work[k]))
          break;
        if (work[k].kind == BatchEncKind::Blit)
          best = int(k);
      }
      if (best >= 0) {
        auto &dst = work[size_t(best)];
        const auto &src = work[j];
        dst.fence_update.merge(src.fence_update);
        dst.fence_wait.merge(src.fence_wait);
        dst.fence_wait.subtract(dst.fence_update);
        work[j].kind = BatchEncKind::Null;
        actions.push_back({uint32_t(j), uint32_t(best), false});
      }
    }

    for (size_t j = run_begin; j < run_end; j++) {
      if (work[j].kind != BatchEncKind::Compute || !work[j].compute_fusible)
        continue;
      int best = -1;
      for (size_t k = j; k-- > run_begin;) {
        if (work[k].kind == BatchEncKind::Null)
          continue;
        if (work[j].id <= work[k].id || (work[j].id - work[k].id) >= max_id_distance)
          break;
        if (hasDep(work[j], work[k]))
          break;
        if (work[k].kind == BatchEncKind::Compute && work[k].compute_fusible &&
            work[k].argbuf_handle == work[j].argbuf_handle && work[k].argbuf_resident == work[j].argbuf_resident)
          best = int(k);
      }
      if (best >= 0) {
        auto &dst = work[size_t(best)];
        const auto &src = work[j];
        dst.fence_update.merge(src.fence_update);
        dst.fence_wait.merge(src.fence_wait);
        dst.fence_wait.subtract(dst.fence_update);
        work[j].kind = BatchEncKind::Null;
        actions.push_back({uint32_t(j), uint32_t(best), true});
      }
    }
  }
  return actions;
}

// Compact deterministic non-zero 16-bit ID for PASSDUMP allocation correlation (0 for null).
inline uint16_t
shortAllocId(const void *alloc) {
  if (!alloc)
    return 0;
  uint64_t v = reinterpret_cast<uintptr_t>(alloc);
  v ^= v >> 16;
  v *= 0x45d9f3bu;
  v ^= v >> 16;
  uint16_t id = uint16_t(v);
  return id ? id : 1u;
}

// --- PASSDUMP formatting (pure C++, bounded <= kPassDumpMaxLine bytes)

inline std::string
clampPassDumpLine(std::string line) {
  if (line.size() <= kPassDumpMaxLine)
    return line;
  line.resize(kPassDumpMaxLine - 3);
  line += "...";
  return line;
}

inline const char *
passDumpLoadTag(uint32_t load_action) {
  // Matches WMTLoadAction: 0=DontCare, 1=Load, 2=Clear
  switch (load_action) {
  case 0:
    return "DC";
  case 1:
    return "L";
  case 2:
    return "C";
  default:
    return "?";
  }
}

inline const char *
passDumpStoreTag(uint32_t store_action) {
  // Matches WMTStoreAction: 0=DontCare, 1=Store, 2=MultisampleResolve, 3=StoreAndMultisampleResolve
  switch (store_action) {
  case 0:
    return "DC";
  case 1:
    return "S";
  case 2:
    return "R";
  case 3:
    return "SR";
  default:
    return "?";
  }
}

inline const char *
passDumpDsUsedTag(uint8_t ds_used) {
  switch (ds_used & (kDepthPlane | kStencilPlane)) {
  case kDepthPlane | kStencilPlane:
    return "ds";
  case kDepthPlane:
    return "d";
  case kStencilPlane:
    return "s";
  default:
    return "none";
  }
}

struct PassDumpColorSlot {
  bool active = false;
  uint32_t format = 0;
  uint32_t load = 0;
  uint32_t store = 0;
  bool has_resolve = false;
  uint32_t resolve_format = 0;
  uint16_t alloc_id = 0;
  uint16_t resolve_alloc_id = 0;
};

struct PassDumpPlane {
  bool active = false;
  uint32_t format = 0;
  uint32_t load = 0;
  uint32_t store = 0;
};

struct ShaderShortHash {
  bool valid = false;
  std::array<uint8_t, 6> bytes{};

  constexpr bool
  operator==(const ShaderShortHash &other) const = default;
};

inline ShaderShortHash
makeShaderShortHash(const uint8_t *sha1_20) {
  ShaderShortHash h{};
  if (!sha1_20)
    return h;
  h.valid = true;
  for (size_t i = 0; i < h.bytes.size(); i++)
    h.bytes[i] = sha1_20[i];
  return h;
}

inline std::string
formatShortSha1(const ShaderShortHash &h) {
  if (!h.valid)
    return {};
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(12, '0');
  for (size_t i = 0; i < h.bytes.size(); i++) {
    out[2 * i] = kHex[h.bytes[i] >> 4];
    out[2 * i + 1] = kHex[h.bytes[i] & 0xf];
  }
  return out;
}

struct ShaderPairCount {
  ShaderShortHash vs{};
  ShaderShortHash ps{};
  uint32_t draws = 0;
};

struct RenderShaderTracker {
  static constexpr size_t kMaxTrackedPairs = 64;
  ShaderShortHash first_vs{};
  ShaderShortHash first_ps{};
  std::vector<ShaderPairCount> pairs;

  void
  record(const ShaderShortHash &vs, const ShaderShortHash &ps, uint32_t count = 1) {
    if ((!vs.valid && !ps.valid) || count == 0)
      return;
    if (!first_vs.valid && !first_ps.valid) {
      first_vs = vs;
      first_ps = ps;
    }
    for (auto &e : pairs) {
      if (e.vs == vs && e.ps == ps) {
        e.draws += count;
        return;
      }
    }
    if (pairs.size() < kMaxTrackedPairs)
      pairs.push_back({vs, ps, count});
  }

  void
  mergeFrom(const RenderShaderTracker &latter) {
    if (!first_vs.valid && !first_ps.valid) {
      first_vs = latter.first_vs;
      first_ps = latter.first_ps;
    }
    for (const auto &e : latter.pairs)
      record(e.vs, e.ps, e.draws);
  }

  ShaderPairCount
  dominant() const {
    if (pairs.empty())
      return {first_vs, first_ps, 0};
    const ShaderPairCount *best = &pairs[0];
    for (size_t i = 1; i < pairs.size(); i++) {
      if (pairs[i].draws > best->draws)
        best = &pairs[i];
    }
    return *best;
  }
};

struct ComputeShaderCount {
  ShaderShortHash cs{};
  uint32_t dispatches = 0;
};

struct ComputeShaderTracker {
  static constexpr size_t kMaxTrackedShaders = 64;
  ShaderShortHash first_cs{};
  std::vector<ComputeShaderCount> shaders;

  void
  record(const ShaderShortHash &cs, uint32_t count = 1) {
    if (!cs.valid || count == 0)
      return;
    if (!first_cs.valid)
      first_cs = cs;
    for (auto &e : shaders) {
      if (e.cs == cs) {
        e.dispatches += count;
        return;
      }
    }
    if (shaders.size() < kMaxTrackedShaders)
      shaders.push_back({cs, count});
  }

  void
  mergeFrom(const ComputeShaderTracker &latter) {
    if (!first_cs.valid)
      first_cs = latter.first_cs;
    for (const auto &e : latter.shaders)
      record(e.cs, e.dispatches);
  }

  ComputeShaderCount
  dominant() const {
    if (shaders.empty())
      return {first_cs, 0};
    const ComputeShaderCount *best = &shaders[0];
    for (size_t i = 1; i < shaders.size(); i++) {
      if (shaders[i].dispatches > best->dispatches)
        best = &shaders[i];
    }
    return *best;
  }
};

struct RenderGeomStats {
  uint32_t draws = 0;
  uint64_t verts = 0;
  uint64_t inst = 0;
  uint32_t max_inst = 0;
  uint32_t ind = 0;
  uint64_t maxv = 0;
  uint64_t maxv_vc = 0;
  uint32_t maxv_ic = 0;
  uint32_t bar = 0;

  constexpr void
  recordDirectDraw(uint64_t count, uint32_t instance_count) {
    draws++;
    uint64_t total = count * uint64_t(instance_count);
    verts += total;
    inst += instance_count;
    if (instance_count > max_inst)
      max_inst = instance_count;
    if (total > maxv) {
      maxv = total;
      maxv_vc = count;
      maxv_ic = instance_count;
    }
  }

  constexpr void
  recordIndirectDraw() {
    draws++;
    ind++;
  }

  constexpr void
  recordOtherDraw() {
    draws++;
  }

  constexpr void
  recordBarrier() {
    bar++;
  }
};

inline void
appendRenderGeomStats(std::string &out, const RenderGeomStats &g) {
  if (g.verts == 0 && g.ind == 0 && g.bar == 0)
    return;
  if (g.verts > 0 || g.ind > 0) {
    out += std::format(" verts={}", g.verts);
    if (g.inst > 0)
      out += std::format(" inst={} max_inst={}", g.inst, g.max_inst);
    out += std::format(" ind={}", g.ind);
    if (g.maxv > 0)
      out += std::format(" maxv={}({}x{})", g.maxv, g.maxv_vc, g.maxv_ic);
  }
  if (g.bar > 0)
    out += std::format(" bar={}", g.bar);
}

struct PassDumpRenderInfo {
  uint64_t frame = 0;
  uint32_t index = 0;
  uint32_t draws = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t layers = 1;
  uint32_t samples = 1;
  uint16_t merged = 0;
  uint8_t ds_used = 0;
  uint8_t dead_store = 0;
  std::array<PassDumpColorSlot, 8> colors{};
  PassDumpPlane depth{};
  PassDumpPlane stencil{};
  FirstDrawDiag first_draw{};
  RenderGeomStats geom{};
  uint32_t pso_count = 0;
  ShaderShortHash vs_sha1{};
  ShaderShortHash ps_sha1{};
};

inline std::string
formatPassDumpBegin(
    uint64_t frame, bool elide, bool discard, bool fold, bool dedup, bool fsdc, bool batch, bool timing = false
) {
  std::string out = std::format(
      "PASSDUMP frame={} begin elide={} discard={} fold={} dedup={} fsdc={} batch={}", frame, int(elide), int(discard),
      int(fold), int(dedup), int(fsdc), int(batch)
  );
  if (timing)
    out += " timing=1";
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassDumpChunk(uint64_t frame, uint32_t chunk, uint64_t seq, uint32_t surviving, uint32_t total) {
  return clampPassDumpLine(
      std::format("PASSDUMP frame={} chunk={} seq={} encoders={}/{}", frame, chunk, seq, surviving, total)
  );
}

inline std::string
formatPassDumpEnd(uint64_t frame, uint32_t encoders, uint32_t chunks) {
  return clampPassDumpLine(std::format("PASSDUMP frame={} end encoders={} chunks={}", frame, encoders, chunks));
}

inline std::string
formatPassDumpRender(const PassDumpRenderInfo &r) {
  std::string out = std::format(
      "PASSDUMP f={} #{} Render draws={} dim={}x{}x{} s={} merged={} ds_used={} dead=0x{:x}", r.frame, r.index,
      r.draws, r.width, r.height, std::max(r.layers, 1u), std::max(r.samples, 1u), r.merged,
      passDumpDsUsedTag(r.ds_used), r.dead_store
  );
  for (unsigned i = 0; i < r.colors.size(); i++) {
    const auto &c = r.colors[i];
    if (!c.active)
      continue;
    out += std::format(" rt{}=fmt{}:{}/{}", i, c.format, passDumpLoadTag(c.load), passDumpStoreTag(c.store));
    if (c.has_resolve)
      out += std::format("+r{}", c.resolve_format);
    if (c.alloc_id) {
      out += std::format(":id=0x{:04x}", c.alloc_id);
      if (c.has_resolve && c.resolve_alloc_id)
        out += std::format(">0x{:04x}", c.resolve_alloc_id);
    }
  }
  if (r.depth.active)
    out += std::format(
        " d=fmt{}:{}/{}", r.depth.format, passDumpLoadTag(r.depth.load), passDumpStoreTag(r.depth.store)
    );
  if (r.stencil.active)
    out += std::format(
        " st=fmt{}:{}/{}", r.stencil.format, passDumpLoadTag(r.stencil.load), passDumpStoreTag(r.stencil.store)
    );
  if (r.first_draw.seen)
    out += std::format(
        " d0=vc:{},noil:{},cull:{},blend:{},disc:{},ds:{},vp:{},vsconst:{},fsdc:0x{:x}", r.first_draw.vertex_count,
        int(r.first_draw.no_input_layout), r.first_draw.cull_mode, int(r.first_draw.blend_blocks),
        int(r.first_draw.discard_or_cov), int(r.first_draw.ds_blocks), int(r.first_draw.vp_covers),
        int(r.first_draw.vs_const), r.first_draw.fsdc_mask
    );
  appendRenderGeomStats(out, r.geom);
  if (r.pso_count)
    out += std::format(" psos={}", r.pso_count);
  if (r.vs_sha1.valid)
    out += std::format(" vs={}", formatShortSha1(r.vs_sha1));
  if (r.ps_sha1.valid)
    out += std::format(" ps={}", formatShortSha1(r.ps_sha1));
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassDumpClear(
    uint64_t frame, uint32_t index, uint32_t width, uint32_t height, uint32_t layers, uint32_t samples,
    uint32_t format, uint32_t clear_dsv, uint16_t alloc_id = 0
) {
  const char *aspect = clear_dsv == 0 ? "color" : clear_dsv == 1 ? "depth" : clear_dsv == 2 ? "stencil" : "ds";
  std::string out = std::format(
      "PASSDUMP f={} #{} Clear dim={}x{}x{} s={} aspect={} fmt={}", frame, index, width, height,
      std::max(layers, 1u), std::max(samples, 1u), aspect, format
  );
  if (alloc_id)
    out += std::format(" id=0x{:04x}", alloc_id);
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassDumpResolve(
    uint64_t frame, uint32_t index, uint32_t width, uint32_t height, uint32_t samples, uint32_t src_format,
    uint32_t dst_format, uint32_t store_action, bool dead_src, uint16_t src_alloc_id = 0, uint16_t dst_alloc_id = 0
) {
  std::string out = std::format(
      "PASSDUMP f={} #{} Resolve dim={}x{} s={} fmt={}>{} store={} dead={}", frame, index, width, height,
      std::max(samples, 1u), src_format, dst_format, passDumpStoreTag(store_action), int(dead_src)
  );
  if (src_alloc_id || dst_alloc_id)
    out += std::format(" id=0x{:04x}>0x{:04x}", src_alloc_id, dst_alloc_id);
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassDumpSimple(uint64_t frame, uint32_t index, std::string_view type, std::string_view detail) {
  if (detail.empty())
    return clampPassDumpLine(std::format("PASSDUMP f={} #{} {}", frame, index, type));
  return clampPassDumpLine(std::format("PASSDUMP f={} #{} {} {}", frame, index, type, detail));
}

inline std::string
formatPassDumpCompute(
    uint64_t frame, uint32_t index, uint32_t dispatches, uint16_t merged, uint32_t pso_count = 0,
    const ShaderShortHash &cs_sha1 = {}
) {
  std::string out = std::format("PASSDUMP f={} #{} Compute dispatches={} merged={}", frame, index, dispatches, merged);
  if (pso_count)
    out += std::format(" psos={}", pso_count);
  if (cs_sha1.valid)
    out += std::format(" cs={}", formatShortSha1(cs_sha1));
  return clampPassDumpLine(std::move(out));
}

constexpr uint64_t kCounterErrorValue = ~0ull;
constexpr size_t kPassTimeTopN = 15;

enum class PassTimingKind : uint8_t {
  None = 0,
  Render,
  Clear,
  Resolve,
  Compute,
  Blit,
};

inline const char *
passTimingKindName(PassTimingKind kind) {
  switch (kind) {
  case PassTimingKind::Render:
    return "Render";
  case PassTimingKind::Clear:
    return "Clear";
  case PassTimingKind::Resolve:
    return "Resolve";
  case PassTimingKind::Compute:
    return "Compute";
  case PassTimingKind::Blit:
    return "Blit";
  case PassTimingKind::None:
    return "None";
  }
  return "?";
}

struct TimestampCalibrationPoint {
  uint64_t cpu_timestamp = 0;
  uint64_t gpu_timestamp = 0;
  uint64_t host_ns = 0;
  uint32_t mach_numer = 0;
  uint32_t mach_denom = 0;
};

inline double
computeGpuNsPerTick(const TimestampCalibrationPoint &start, const TimestampCalibrationPoint &end) {
  if (end.gpu_timestamp <= start.gpu_timestamp)
    return 1.0;
  double d_gpu = double(end.gpu_timestamp - start.gpu_timestamp);
  bool has_host = end.host_ns > start.host_ns;
  double d_host = has_host ? double(end.host_ns - start.host_ns) : 0.0;
  bool has_cpu = end.cpu_timestamp > start.cpu_timestamp;
  if (has_cpu) {
    double d_cpu = double(end.cpu_timestamp - start.cpu_timestamp);
    double d_cpu_mach = (start.mach_numer > 0 && start.mach_denom > 0)
                            ? d_cpu * double(start.mach_numer) / double(start.mach_denom)
                            : d_cpu;
    if (has_host) {
      double err_raw = std::abs(d_cpu - d_host) / d_host;
      double err_mach = std::abs(d_cpu_mach - d_host) / d_host;
      if (err_raw <= err_mach && err_raw <= 0.1)
        return d_cpu / d_gpu;
      if (err_mach < err_raw && err_mach <= 0.1)
        return d_cpu_mach / d_gpu;
      return d_host / d_gpu;
    }
    return d_cpu_mach / d_gpu;
  }
  if (has_host)
    return d_host / d_gpu;
  return 1.0;
}

struct PassTimingStageDelta {
  bool valid = false;
  bool v_valid = false;
  bool f_valid = false;
  uint64_t gpu_ticks = 0;
  uint64_t v_ticks = 0;
  uint64_t f_ticks = 0;
};

constexpr bool
isValidCounterSample(uint64_t sample) {
  return sample != 0 && sample != kCounterErrorValue;
}

constexpr PassTimingStageDelta
computeRenderTimingDelta(uint64_t v_start, uint64_t v_end, uint64_t f_start, uint64_t f_end) {
  PassTimingStageDelta out{};
  out.v_valid = isValidCounterSample(v_start) && isValidCounterSample(v_end) && v_end >= v_start;
  out.f_valid = isValidCounterSample(f_start) && isValidCounterSample(f_end) && f_end >= f_start;
  if (out.v_valid)
    out.v_ticks = v_end - v_start;
  if (out.f_valid)
    out.f_ticks = f_end - f_start;
  if (out.v_valid && out.f_valid) {
    out.valid = true;
    if (v_start <= f_end && f_start <= v_end) {
      uint64_t lo = v_start < f_start ? v_start : f_start;
      uint64_t hi = v_end > f_end ? v_end : f_end;
      out.gpu_ticks = hi - lo;
    } else {
      out.gpu_ticks = out.v_ticks + out.f_ticks;
    }
  } else if (out.v_valid) {
    out.valid = true;
    out.gpu_ticks = out.v_ticks;
  } else if (out.f_valid) {
    out.valid = true;
    out.gpu_ticks = out.f_ticks;
  }
  return out;
}

constexpr PassTimingStageDelta
computeEncoderTimingDelta(uint64_t start, uint64_t end) {
  PassTimingStageDelta out{};
  if (isValidCounterSample(start) && isValidCounterSample(end) && end >= start) {
    out.valid = true;
    out.gpu_ticks = end - start;
  }
  return out;
}

struct PassTimingEncoderMeta {
  PassTimingKind kind = PassTimingKind::None;
  uint32_t index = 0;
  uint32_t sample_base = 0;
  uint32_t sample_count = 0;
  uint32_t ops = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t samples = 1;
  uint16_t merged = 0;
  uint32_t pso_count = 0;
  RenderGeomStats geom{};
  ShaderShortHash vs_sha1{};
  ShaderShortHash ps_sha1{};
  ShaderShortHash cs_sha1{};
};

struct PassTimingResolvedEntry {
  PassTimingEncoderMeta meta{};
  bool valid = false;
  bool v_valid = false;
  bool f_valid = false;
  bool e_valid = false;
  double gpu_ms = 0.0;
  double v_ms = 0.0;
  double f_ms = 0.0;
  double v_start_ms = 0.0;
  double v_end_ms = 0.0;
  double f_start_ms = 0.0;
  double f_end_ms = 0.0;
  double e_start_ms = 0.0;
  double e_end_ms = 0.0;
};

struct TimingIntervalMs {
  double start = 0.0;
  double end = 0.0;
};

inline std::vector<TimingIntervalMs>
mergeTimingIntervals(std::vector<TimingIntervalMs> intervals) {
  std::vector<TimingIntervalMs> merged;
  if (intervals.empty())
    return merged;
  std::sort(intervals.begin(), intervals.end(), [](const TimingIntervalMs &a, const TimingIntervalMs &b) {
    if (a.start != b.start)
      return a.start < b.start;
    return a.end < b.end;
  });
  for (const auto &iv : intervals) {
    if (iv.end < iv.start)
      continue;
    if (merged.empty() || iv.start > merged.back().end) {
      merged.push_back(iv);
    } else if (iv.end > merged.back().end) {
      merged.back().end = iv.end;
    }
  }
  return merged;
}

inline double
sumTimingIntervals(const std::vector<TimingIntervalMs> &merged) {
  double total = 0.0;
  for (const auto &iv : merged)
    total += iv.end - iv.start;
  return total;
}

inline double
intersectTimingIntervals(const std::vector<TimingIntervalMs> &a, const std::vector<TimingIntervalMs> &b) {
  double total = 0.0;
  size_t i = 0;
  size_t j = 0;
  while (i < a.size() && j < b.size()) {
    double lo = a[i].start > b[j].start ? a[i].start : b[j].start;
    double hi = a[i].end < b[j].end ? a[i].end : b[j].end;
    if (hi > lo)
      total += hi - lo;
    if (a[i].end < b[j].end)
      i++;
    else
      j++;
  }
  return total;
}

struct PassTimingChunkSummary {
  uint32_t valid_count = 0;
  uint32_t total_count = 0;
  double gpu_sum_ms = 0.0;
  double wall_ms = 0.0;
  double busy_ms = 0.0;
  double v_sum_ms = 0.0;
  double f_sum_ms = 0.0;
  double vf_ovlp_ms = 0.0;
};

inline PassTimingChunkSummary
summarizePassTimingChunk(const std::vector<PassTimingResolvedEntry> &entries) {
  PassTimingChunkSummary s{};
  s.total_count = uint32_t(entries.size());
  std::vector<TimingIntervalMs> v_ivs;
  std::vector<TimingIntervalMs> f_ivs;
  std::vector<TimingIntervalMs> all_ivs;
  v_ivs.reserve(entries.size());
  f_ivs.reserve(entries.size());
  all_ivs.reserve(entries.size() * 2);
  bool has_span = false;
  double min_start = 0.0;
  double max_end = 0.0;
  auto note_span = [&](double lo, double hi) {
    if (!has_span) {
      min_start = lo;
      max_end = hi;
      has_span = true;
    } else {
      if (lo < min_start)
        min_start = lo;
      if (hi > max_end)
        max_end = hi;
    }
  };
  for (const auto &e : entries) {
    if (!e.valid)
      continue;
    s.valid_count++;
    s.gpu_sum_ms += e.gpu_ms;
    if (e.v_valid) {
      s.v_sum_ms += e.v_ms;
      v_ivs.push_back({e.v_start_ms, e.v_end_ms});
      all_ivs.push_back({e.v_start_ms, e.v_end_ms});
      note_span(e.v_start_ms, e.v_end_ms);
    }
    if (e.f_valid) {
      s.f_sum_ms += e.f_ms;
      f_ivs.push_back({e.f_start_ms, e.f_end_ms});
      all_ivs.push_back({e.f_start_ms, e.f_end_ms});
      note_span(e.f_start_ms, e.f_end_ms);
    }
    if (e.e_valid) {
      all_ivs.push_back({e.e_start_ms, e.e_end_ms});
      note_span(e.e_start_ms, e.e_end_ms);
    }
  }
  auto v_merged = mergeTimingIntervals(std::move(v_ivs));
  auto f_merged = mergeTimingIntervals(std::move(f_ivs));
  auto all_merged = mergeTimingIntervals(std::move(all_ivs));
  s.wall_ms = has_span ? (max_end - min_start) : 0.0;
  s.busy_ms = sumTimingIntervals(all_merged);
  s.vf_ovlp_ms = intersectTimingIntervals(v_merged, f_merged);
  return s;
}

inline std::vector<PassTimingResolvedEntry>
resolvePassTimingEntries(
    const PassTimingEncoderMeta *metas, size_t count, const uint64_t *raw_samples, size_t raw_count,
    double ns_per_tick
) {
  std::vector<PassTimingResolvedEntry> out;
  if (!metas || count == 0)
    return out;
  if (!(ns_per_tick > 0.0))
    ns_per_tick = 1.0;
  const double ms_per_tick = ns_per_tick * 1e-6;
  out.reserve(count);

  bool has_min = false;
  uint64_t chunk_min_tick = 0;
  auto note_tick = [&](uint64_t t) {
    if (!has_min || t < chunk_min_tick) {
      chunk_min_tick = t;
      has_min = true;
    }
  };
  for (size_t i = 0; i < count; i++) {
    const auto &m = metas[i];
    if (m.kind == PassTimingKind::None || m.sample_count == 0)
      continue;
    if (!raw_samples || size_t(m.sample_base) + size_t(m.sample_count) > raw_count)
      continue;
    if (m.sample_count == 4) {
      auto d = computeRenderTimingDelta(
          raw_samples[m.sample_base], raw_samples[m.sample_base + 1], raw_samples[m.sample_base + 2],
          raw_samples[m.sample_base + 3]
      );
      if (d.v_valid)
        note_tick(raw_samples[m.sample_base]);
      if (d.f_valid)
        note_tick(raw_samples[m.sample_base + 2]);
    } else if (m.sample_count == 2) {
      auto d = computeEncoderTimingDelta(raw_samples[m.sample_base], raw_samples[m.sample_base + 1]);
      if (d.valid)
        note_tick(raw_samples[m.sample_base]);
    }
  }

  for (size_t i = 0; i < count; i++) {
    const auto &m = metas[i];
    if (m.kind == PassTimingKind::None || m.sample_count == 0)
      continue;
    PassTimingResolvedEntry e{};
    e.meta = m;
    if (raw_samples && size_t(m.sample_base) + size_t(m.sample_count) <= raw_count) {
      PassTimingStageDelta d{};
      if (m.sample_count == 4) {
        uint64_t vs = raw_samples[m.sample_base];
        uint64_t ve = raw_samples[m.sample_base + 1];
        uint64_t fs = raw_samples[m.sample_base + 2];
        uint64_t fe = raw_samples[m.sample_base + 3];
        d = computeRenderTimingDelta(vs, ve, fs, fe);
        if (d.v_valid && has_min) {
          e.v_start_ms = double(vs - chunk_min_tick) * ms_per_tick;
          e.v_end_ms = double(ve - chunk_min_tick) * ms_per_tick;
        }
        if (d.f_valid && has_min) {
          e.f_start_ms = double(fs - chunk_min_tick) * ms_per_tick;
          e.f_end_ms = double(fe - chunk_min_tick) * ms_per_tick;
        }
      } else if (m.sample_count == 2) {
        uint64_t es = raw_samples[m.sample_base];
        uint64_t ee = raw_samples[m.sample_base + 1];
        d = computeEncoderTimingDelta(es, ee);
        if (d.valid && has_min) {
          e.e_valid = true;
          e.e_start_ms = double(es - chunk_min_tick) * ms_per_tick;
          e.e_end_ms = double(ee - chunk_min_tick) * ms_per_tick;
        }
      }
      e.valid = d.valid;
      e.v_valid = d.v_valid;
      e.f_valid = d.f_valid;
      e.gpu_ms = double(d.gpu_ticks) * ms_per_tick;
      e.v_ms = double(d.v_ticks) * ms_per_tick;
      e.f_ms = double(d.f_ticks) * ms_per_tick;
    }
    out.push_back(e);
  }
  return out;
}

inline std::vector<PassTimingResolvedEntry>
selectTopPassTimings(const std::vector<PassTimingResolvedEntry> &entries, size_t top_n = kPassTimeTopN) {
  std::vector<PassTimingResolvedEntry> ranked;
  ranked.reserve(entries.size());
  for (const auto &e : entries) {
    if (e.valid)
      ranked.push_back(e);
  }
  std::stable_sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
    if (a.gpu_ms != b.gpu_ms)
      return a.gpu_ms > b.gpu_ms;
    return a.meta.index < b.meta.index;
  });
  if (ranked.size() > top_n)
    ranked.resize(top_n);
  return ranked;
}

inline std::string
formatPassTimeChunk(
    uint64_t frame, uint32_t chunk, uint64_t seq, const PassTimingChunkSummary &s, double ns_per_tick
) {
  return clampPassDumpLine(std::format(
      "PASSTIME frame={} chunk={} seq={} encoders={}/{} gpu_sum={:.2f}ms wall={:.2f}ms busy={:.2f}ms "
      "v_sum={:.2f}ms f_sum={:.2f}ms vf_ovlp={:.2f}ms scale={:.4f}ns/t",
      frame, chunk, seq, s.valid_count, s.total_count, s.gpu_sum_ms, s.wall_ms, s.busy_ms, s.v_sum_ms, s.f_sum_ms,
      s.vf_ovlp_ms, ns_per_tick
  ));
}

inline std::string
formatPassTimeEntry(uint64_t frame, const PassTimingResolvedEntry &e, bool is_top = false) {
  const auto &m = e.meta;
  std::string out = is_top ? std::format("PASSTIME top #{} {}", m.index, passTimingKindName(m.kind))
                           : std::format("PASSTIME f={} #{} {}", frame, m.index, passTimingKindName(m.kind));
  if (e.valid)
    out += std::format(" gpu={:.2f}ms", e.gpu_ms);
  else
    out += " gpu=n/a";
  if (m.kind == PassTimingKind::Render || m.kind == PassTimingKind::Clear || m.kind == PassTimingKind::Resolve) {
    std::string v_str = e.v_valid ? std::format("{:.2f}ms", e.v_ms) : "n/a";
    std::string f_str = e.f_valid ? std::format("{:.2f}ms", e.f_ms) : "n/a";
    out += std::format(" (v={} f={})", v_str, f_str);
    if (e.v_valid)
      out += std::format(" vt=[{:.2f}..{:.2f}]", e.v_start_ms, e.v_end_ms);
    if (e.f_valid)
      out += std::format(" ft=[{:.2f}..{:.2f}]", e.f_start_ms, e.f_end_ms);
  } else if (e.e_valid) {
    out += std::format(" et=[{:.2f}..{:.2f}]", e.e_start_ms, e.e_end_ms);
  }
  switch (m.kind) {
  case PassTimingKind::Render:
    out += std::format(
        " draws={} dim={}x{} s={} merged={}", m.ops, m.width, m.height, std::max(m.samples, 1u), m.merged
    );
    appendRenderGeomStats(out, m.geom);
    if (m.pso_count)
      out += std::format(" psos={}", m.pso_count);
    if (m.vs_sha1.valid)
      out += std::format(" vs={}", formatShortSha1(m.vs_sha1));
    if (m.ps_sha1.valid)
      out += std::format(" ps={}", formatShortSha1(m.ps_sha1));
    break;
  case PassTimingKind::Clear:
  case PassTimingKind::Resolve:
    out += std::format(" dim={}x{} s={}", m.width, m.height, std::max(m.samples, 1u));
    break;
  case PassTimingKind::Compute:
    out += std::format(" dispatches={} merged={}", m.ops, m.merged);
    if (m.pso_count)
      out += std::format(" psos={}", m.pso_count);
    if (m.cs_sha1.valid)
      out += std::format(" cs={}", formatShortSha1(m.cs_sha1));
    break;
  case PassTimingKind::Blit:
    out += std::format(" cmds={} merged={}", m.ops, m.merged);
    break;
  case PassTimingKind::None:
    break;
  }
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassTimeEnd(
    uint64_t frame, uint32_t chunks, const std::vector<PassTimingResolvedEntry> &entries,
    const PassTimingChunkSummary *totals = nullptr
) {
  PassTimingChunkSummary computed{};
  const PassTimingChunkSummary &s = totals ? *totals : (computed = summarizePassTimingChunk(entries));
  uint32_t valid = 0;
  double sum_ms = 0.0;
  double render_ms = 0.0;
  double compute_ms = 0.0;
  double blit_ms = 0.0;
  double clear_ms = 0.0;
  double resolve_ms = 0.0;
  for (const auto &e : entries) {
    if (!e.valid)
      continue;
    valid++;
    sum_ms += e.gpu_ms;
    switch (e.meta.kind) {
    case PassTimingKind::Render:
      render_ms += e.gpu_ms;
      break;
    case PassTimingKind::Compute:
      compute_ms += e.gpu_ms;
      break;
    case PassTimingKind::Blit:
      blit_ms += e.gpu_ms;
      break;
    case PassTimingKind::Clear:
      clear_ms += e.gpu_ms;
      break;
    case PassTimingKind::Resolve:
      resolve_ms += e.gpu_ms;
      break;
    case PassTimingKind::None:
      break;
    }
  }
  return clampPassDumpLine(std::format(
      "PASSTIME frame={} end encoders={}/{} chunks={} gpu_sum={:.2f}ms wall={:.2f}ms busy={:.2f}ms "
      "v_sum={:.2f}ms f_sum={:.2f}ms vf_ovlp={:.2f}ms render={:.2f}ms compute={:.2f}ms "
      "blit={:.2f}ms clear={:.2f}ms resolve={:.2f}ms",
      frame, valid, entries.size(), chunks, sum_ms, s.wall_ms, s.busy_ms, s.v_sum_ms, s.f_sum_ms, s.vf_ovlp_ms,
      render_ms, compute_ms, blit_ms, clear_ms, resolve_ms
  ));
}

} // namespace dxmt::gw2
