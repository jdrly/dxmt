#pragma once

// Render-pass load/store optimization and one-shot per-frame pass dump:
// - DXMT_ELIDE_DEAD_STORE: drop colour and MSAA stores proven overwritten by a later full-target
//   clear or LoadActionClear with no intervening read in the same chunk.
// - DXMT_DISCARD_VIEW: implement full-view DiscardView/DiscardView1 for RTVs and DSVs, turning
//   discarded writes into StoreActionDontCare (or MultisampleResolve) and discarded next-pass
//   loads into LoadActionDontCare until any intervening access invalidates the pending discard.
// - DXMT_PASS_DUMP: one-shot per-frame encoder dump in bounded <=900-byte log lines.
//
// Pure C++20 (no Windows or Metal headers): tests/gw2/rp_opt_test.cpp builds it natively.

#include "dxmt_gw2_cmds.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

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
uint32_t passDumpTargetFrame();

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
};

struct PassDumpPlane {
  bool active = false;
  uint32_t format = 0;
  uint32_t load = 0;
  uint32_t store = 0;
};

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
};

inline std::string
formatPassDumpBegin(uint64_t frame, bool elide, bool discard) {
  return clampPassDumpLine(
      std::format("PASSDUMP frame={} begin elide={} discard={}", frame, int(elide), int(discard))
  );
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
  }
  if (r.depth.active)
    out += std::format(
        " d=fmt{}:{}/{}", r.depth.format, passDumpLoadTag(r.depth.load), passDumpStoreTag(r.depth.store)
    );
  if (r.stencil.active)
    out += std::format(
        " st=fmt{}:{}/{}", r.stencil.format, passDumpLoadTag(r.stencil.load), passDumpStoreTag(r.stencil.store)
    );
  return clampPassDumpLine(std::move(out));
}

inline std::string
formatPassDumpClear(
    uint64_t frame, uint32_t index, uint32_t width, uint32_t height, uint32_t layers, uint32_t samples,
    uint32_t format, uint32_t clear_dsv
) {
  const char *aspect = clear_dsv == 0 ? "color" : clear_dsv == 1 ? "depth" : clear_dsv == 2 ? "stencil" : "ds";
  return clampPassDumpLine(std::format(
      "PASSDUMP f={} #{} Clear dim={}x{}x{} s={} aspect={} fmt={}", frame, index, width, height,
      std::max(layers, 1u), std::max(samples, 1u), aspect, format
  ));
}

inline std::string
formatPassDumpResolve(
    uint64_t frame, uint32_t index, uint32_t width, uint32_t height, uint32_t samples, uint32_t src_format,
    uint32_t dst_format, uint32_t store_action, bool dead_src
) {
  return clampPassDumpLine(std::format(
      "PASSDUMP f={} #{} Resolve dim={}x{} s={} fmt={}>{} store={} dead={}", frame, index, width, height,
      std::max(samples, 1u), src_format, dst_format, passDumpStoreTag(store_action), int(dead_src)
  ));
}

inline std::string
formatPassDumpSimple(uint64_t frame, uint32_t index, std::string_view type, std::string_view detail) {
  if (detail.empty())
    return clampPassDumpLine(std::format("PASSDUMP f={} #{} {}", frame, index, type));
  return clampPassDumpLine(std::format("PASSDUMP f={} #{} {} {}", frame, index, type, detail));
}

} // namespace dxmt::gw2
