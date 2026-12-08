// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Wall -Wextra -Itests/gw2/shim -Isrc/dxmt tests/gw2/rp_opt_test.cpp src/dxmt/dxmt_gw2_cmds.cpp -o $OUT
// gw2-run: "$OUT" on
// gw2-run: "$OUT" off
//
// Pure C++20 unit tests for render-pass load/store optimizations and PASSDUMP formatting
// (src/dxmt/dxmt_gw2_rp_opt.hpp):
// - Dead colour store elision (Store -> DontCare, StoreAndResolve -> Resolve, folded clears,
//   intervening reads, partial array clears, DXMT_ELIDE_DEAD_STORE=0 toggle, DXMT_STATS=0).
// - Standalone Resolve dead-MSAA store elision (Resolve -> Clear, Resolve -> folded Clear,
//   intervening reader after Resolve, concurrent reader before Resolve, intervening write).
// - Full-view DiscardView load/store state machine (discard before bind -> LoadActionDontCare,
//   consume on bind, view/depth-plane mismatch, intervening write/clear/copy/blit/read
//   invalidation, discard during/after pass -> StoreActionDontCare, intervening read preservation,
//   discard after standalone Resolve, merged pass DontCare preservation, partial-rect & toggle).
// - DXMT_PASS_DUMP target frame mapping and <=900-byte line formatting.
//
// Run: tests/gw2/run.zsh pure, or compile directly with g++ -std=c++20 -Wall -Wextra -Werror.

#include "dxmt_gw2_rp_opt.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

// --- hooks expected by dxmt_gw2_cmds.cpp
static bool g_stats = false;
namespace dxmt::gw2 {
static SectionFn g_encode = nullptr;
void
registerSection(const char *name, SectionFn fn) {
  if (std::string(name) == "ENCODE")
    g_encode = fn;
}
bool
statsEnabled() {
  return g_stats;
}
} // namespace dxmt::gw2

using namespace dxmt::gw2;

namespace {

struct FakeTexAlloc {
  uint32_t width = 1000;
  uint32_t height = 1000;
  uint32_t layers = 1;
  uint32_t color_bpp = 4;
  uint32_t depth_bpp = 4;
  uint32_t stencil_bpp = 1;
  uint32_t samples = 1;
  uint64_t gw2LastReaderId = 0;
  uint64_t gw2LastWriterId = 0;
  PendingDiscard gw2PendingDiscard{};
};

struct FakeView {
  FakeTexAlloc *alloc = nullptr;
  uint64_t view_id = 1;
  uint32_t depth_plane = 0;
  uint32_t width = 1000;
  uint32_t height = 1000;
  uint32_t layers = 1;
};

struct FakeViewRef {
  FakeView *p = nullptr;
  FakeView *ptr() const { return p; }
  FakeView *operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  bool operator==(const FakeViewRef &o) const { return p == o.p; }
  bool operator!=(const FakeViewRef &o) const { return p != o.p; }
};

enum class LoadAct : uint32_t { DontCare = 0, Load = 1, Clear = 2 };
enum class StoreAct : uint32_t { DontCare = 0, Store = 1, Resolve = 2, StoreAndResolve = 3 };

static bool
storesAttachment(StoreAct s) {
  return s == StoreAct::Store || s == StoreAct::StoreAndResolve;
}

struct ColorSlot {
  FakeViewRef attachment;
  LoadAct load_action = LoadAct::Load;
  StoreAct store_action = StoreAct::Store;
  uint32_t depth_plane = 0;
  FakeViewRef resolve_attachment;
  uint64_t gw2_clear_prev_reader_id = 0;
  uint64_t gw2_clear_prev_writer_id = 0;
};

struct PlaneSlot {
  FakeViewRef attachment;
  LoadAct load_action = LoadAct::Load;
  StoreAct store_action = StoreAct::Store;
};

enum class EncType { Null, Render, Clear, Resolve, Blit, Event };

struct FakeEncoder {
  EncType type = EncType::Null;
  uint64_t id = 0;
  std::set<const FakeTexAlloc *> reads;
  std::set<const FakeTexAlloc *> writes;

  // Render fields
  std::array<ColorSlot, 8> colors{};
  PlaneSlot depth{};
  PlaneSlot stencil{};
  uint8_t render_target_count = 0;
  uint32_t render_target_width = 0;
  uint32_t render_target_height = 0;
  uint16_t render_target_array_length = 0;
  uint8_t dsv_planar_flags = 0;
  uint8_t dsv_readonly_flags = 0;
  uint8_t gw2_ds_used = 0;
  uint8_t gw2_dead_color_store = 0;
  uint16_t gw2_merged_count = 0;

  // Clear fields
  FakeViewRef attachment;
  unsigned clear_dsv = 0;
  unsigned array_length = 0;
  unsigned width = 0;
  unsigned height = 0;
  uint64_t gw2_prev_reader_id = 0;
  uint64_t gw2_prev_writer_id = 0;

  // Resolve fields
  FakeViewRef src;
  FakeViewRef dst;
  bool gw2_sole_reader = false;
  bool gw2_dead_src_store = false;
  bool gw2_discarded_src = false;
};

// Minimal simulation of ArgumentEncodingContext recording + flushCommandsImpl
struct FakeContext {
  bool elide_dead_store = true;
  bool discard_view = true;
  uint64_t next_id = 256;
  std::vector<FakeEncoder> encs;
  uint32_t dead_elided_events = 0;
  uint32_t discard_acted_events = 0;

  void
  noteAccess(FakeEncoder &e, FakeTexAlloc *alloc, bool read, bool write) {
    if (alloc->gw2PendingDiscard.active())
      alloc->gw2PendingDiscard.clear();
    if (read) {
      alloc->gw2LastReaderId = e.id;
      e.reads.insert(alloc);
    }
    if (write) {
      alloc->gw2LastWriterId = e.id;
      e.writes.insert(alloc);
    }
  }

  uint8_t
  consumePendingDiscard(FakeTexAlloc *alloc, uint64_t view_id, uint32_t depth_plane, uint8_t planes) {
    if (!discard_view || !alloc || !planes)
      return 0;
    uint8_t matched = alloc->gw2PendingDiscard.consume(view_id, depth_plane, planes);
    if (matched)
      discard_acted_events++;
    return matched;
  }

  FakeEncoder &
  recordRender(
      FakeView *color0, FakeView *dsv, uint8_t dsv_planes = 0, uint8_t dsv_readonly = 0, uint16_t layers = 0,
      FakeView *srv_read = nullptr, FakeView *color1 = nullptr
  ) {
    FakeEncoder e;
    e.type = EncType::Render;
    e.id = next_id += 2;
    e.render_target_array_length = layers;
    e.dsv_planar_flags = dsv_planes;
    e.dsv_readonly_flags = dsv_readonly;
    if (color0) {
      e.render_target_width = color0->width;
      e.render_target_height = color0->height;
      e.render_target_count = color1 ? 2 : 1;
      bool disc = consumePendingDiscard(color0->alloc, color0->view_id, color0->depth_plane, kColorPlane) != 0;
      noteAccess(e, color0->alloc, true, true);
      e.colors[0].attachment = FakeViewRef{color0};
      e.colors[0].depth_plane = color0->depth_plane;
      e.colors[0].load_action = disc ? LoadAct::DontCare : LoadAct::Load;
      e.colors[0].store_action = StoreAct::Store;
    }
    if (color1) {
      bool disc = consumePendingDiscard(color1->alloc, color1->view_id, color1->depth_plane, kColorPlane) != 0;
      noteAccess(e, color1->alloc, true, true);
      e.colors[1].attachment = FakeViewRef{color1};
      e.colors[1].depth_plane = color1->depth_plane;
      e.colors[1].load_action = disc ? LoadAct::DontCare : LoadAct::Load;
      e.colors[1].store_action = StoreAct::Store;
    }
    if (dsv && dsv_planes) {
      if (!color0) {
        e.render_target_width = dsv->width;
        e.render_target_height = dsv->height;
      }
      uint8_t writable = uint8_t(dsv_planes & ~dsv_readonly);
      uint8_t dsv_disc = consumePendingDiscard(dsv->alloc, dsv->view_id, 0, writable);
      noteAccess(e, dsv->alloc, true, writable != 0);
      if (dsv_planes & kDepthPlane) {
        e.depth.attachment = FakeViewRef{dsv};
        e.depth.load_action = (dsv_disc & kDepthPlane) ? LoadAct::DontCare : LoadAct::Load;
        e.depth.store_action = StoreAct::Store;
      }
      if (dsv_planes & kStencilPlane) {
        e.stencil.attachment = FakeViewRef{dsv};
        e.stencil.load_action = (dsv_disc & kStencilPlane) ? LoadAct::DontCare : LoadAct::Load;
        e.stencil.store_action = StoreAct::Store;
      }
    }
    if (srv_read)
      noteAccess(e, srv_read->alloc, true, false);
    encs.push_back(e);
    return encs.back();
  }

  FakeEncoder &
  recordClearColor(FakeView *v, uint32_t layers = 0) {
    FakeEncoder e;
    e.type = EncType::Clear;
    e.id = ++next_id;
    e.attachment = FakeViewRef{v};
    e.clear_dsv = 0;
    e.width = v->width;
    e.height = v->height;
    e.array_length = layers;
    e.gw2_prev_reader_id = v->alloc->gw2LastReaderId;
    e.gw2_prev_writer_id = v->alloc->gw2LastWriterId;
    noteAccess(e, v->alloc, false, true);
    encs.push_back(e);
    return encs.back();
  }

  FakeEncoder &
  recordResolve(FakeView *src, FakeView *dst) {
    FakeEncoder e;
    e.type = EncType::Resolve;
    e.id = ++next_id;
    e.src = FakeViewRef{src};
    e.dst = FakeViewRef{dst};
    e.gw2_sole_reader = src->alloc->gw2LastReaderId <= src->alloc->gw2LastWriterId;
    noteAccess(e, src->alloc, true, false);
    noteAccess(e, dst->alloc, false, true);
    encs.push_back(e);
    return encs.back();
  }

  FakeEncoder &
  recordBlitCopy(FakeTexAlloc *src, FakeTexAlloc *dst) {
    FakeEncoder e;
    e.type = EncType::Blit;
    e.id = ++next_id;
    if (src)
      noteAccess(e, src, true, false);
    if (dst)
      noteAccess(e, dst, false, true);
    encs.push_back(e);
    return encs.back();
  }

  void
  recordDiscardView(FakeView *v, uint8_t planes, uint32_t num_rects = 0) {
    if (!discard_view || !v || !planes || num_rects != 0)
      return;
    FakeTexAlloc *alloc = v->alloc;
    if (!encs.empty()) {
      auto &last = encs.back();
      if (last.type == EncType::Render) {
        if (tryElideDiscardOnRender(
                &last, v, v->depth_plane, v->width, v->height, v->layers, planes, alloc->gw2LastReaderId,
                alloc->gw2LastWriterId, StoreAct::Store, StoreAct::DontCare, StoreAct::StoreAndResolve,
                StoreAct::Resolve
            ))
          discard_acted_events++;
      } else if (last.type == EncType::Resolve && last.src) {
        if (tryElideDiscardOnResolve(
                &last, v, v->width, v->height, v->layers, last.src->width, last.src->height, last.src->layers, planes,
                alloc->gw2LastReaderId, alloc->gw2LastWriterId
            ))
          discard_acted_events++;
      }
    }
    alloc->gw2PendingDiscard.set(v->view_id, v->depth_plane, planes);
  }

  static bool
  hasDep(const FakeEncoder &latter, const FakeEncoder &former) {
    for (auto *w : former.writes)
      if (latter.reads.count(w) || latter.writes.count(w))
        return true;
    for (auto *w : latter.writes)
      if (former.reads.count(w))
        return true;
    return false;
  }

  static void
  mergeDeps(FakeEncoder &dst, const FakeEncoder &src) {
    dst.reads.insert(src.reads.begin(), src.reads.end());
    dst.writes.insert(src.writes.begin(), src.writes.end());
  }

  void
  flush(EncodeCounters &counters) {
    size_t n = encs.size();
    if (n > 1) {
      for (size_t j = n - 2; j != ~size_t(0); j--) {
        if (encs[j].type != EncType::Clear && encs[j].type != EncType::Render &&
            !((counters.on || elide_dead_store) && encs[j].type == EncType::Resolve))
          continue;
        for (size_t i = j + 1; i < n; i++) {
          if (encs[i].type == EncType::Null)
            continue;
          auto &former = encs[j];
          auto &latter = encs[i];
          if (former.type == EncType::Resolve) {
            if (latter.type == EncType::Event)
              break;
            if (former.src) {
              if (latter.type == EncType::Clear) {
                markDeadResolveStoreByClear(&former, &latter, former.src->width, former.src->height, former.src->layers);
              } else if (latter.type == EncType::Render) {
                markDeadResolveStoreByRender(
                    &former, &latter, former.src->width, former.src->height, former.src->layers,
                    [](LoadAct l) { return l == LoadAct::Clear; }
                );
              }
            }
            if (hasDep(latter, former))
              break;
            continue;
          }
          if (latter.type == EncType::Event)
            break;

          bool sync = false;
          if (former.type != latter.type) {
            if (former.type == EncType::Clear && latter.type == EncType::Render && !former.clear_dsv &&
                latter.render_target_array_length == former.array_length) {
              for (unsigned c = 0; c < latter.render_target_count; c++) {
                if (latter.colors[c].attachment == former.attachment) {
                  if (latter.colors[c].load_action == LoadAct::Load) {
                    latter.colors[c].load_action = LoadAct::Clear;
                    latter.colors[c].gw2_clear_prev_reader_id = former.gw2_prev_reader_id;
                    latter.colors[c].gw2_clear_prev_writer_id = former.gw2_prev_writer_id;
                  }
                  mergeDeps(latter, former);
                  latter.gw2_merged_count++;
                  former.type = EncType::Null;
                  sync = true;
                  break;
                }
              }
            } else if (former.type == EncType::Render && latter.type == EncType::Clear) {
              if ((counters.on || elide_dead_store) && !latter.clear_dsv)
                markDeadColorStoreByClear(&former, &latter, storesAttachment);
            } else if (former.type == EncType::Render && latter.type == EncType::Resolve) {
              for (unsigned c = 0; c < former.render_target_count; c++) {
                auto &col = former.colors[c];
                if (col.attachment == latter.src && col.store_action == StoreAct::Store && !col.resolve_attachment) {
                  col.store_action =
                      (discard_view && latter.gw2_discarded_src) ? StoreAct::Resolve : StoreAct::StoreAndResolve;
                  col.resolve_attachment = latter.dst;
                  mergeDeps(former, latter);
                  former.gw2_merged_count++;
                  latter.type = EncType::Null;
                  break;
                }
              }
              if (latter.type == EncType::Null)
                continue;
            }
            if (!sync && hasDep(latter, former))
              sync = true;
          } else if (former.type == EncType::Render) {
            bool can_merge = former.render_target_count == latter.render_target_count &&
                             former.dsv_planar_flags == latter.dsv_planar_flags &&
                             former.dsv_readonly_flags == latter.dsv_readonly_flags &&
                             former.render_target_array_length == latter.render_target_array_length;
            if (can_merge && (former.dsv_planar_flags & kDepthPlane)) {
              if (former.depth.attachment != latter.depth.attachment)
                can_merge = false;
              else if (!(former.dsv_readonly_flags & kDepthPlane) &&
                       (former.depth.store_action != StoreAct::Store || latter.depth.load_action != LoadAct::Load))
                can_merge = false;
            }
            if (can_merge && (former.dsv_planar_flags & kStencilPlane)) {
              if (former.stencil.attachment != latter.stencil.attachment)
                can_merge = false;
              else if (!(former.dsv_readonly_flags & kStencilPlane) &&
                       (former.stencil.store_action != StoreAct::Store || latter.stencil.load_action != LoadAct::Load))
                can_merge = false;
            }
            for (unsigned c = 0; can_merge && c < former.render_target_count; c++) {
              auto &a0 = former.colors[c];
              auto &a1 = latter.colors[c];
              if (a0.attachment != a1.attachment || a0.depth_plane != a1.depth_plane)
                can_merge = false;
              else if (a0.attachment && (a0.store_action != StoreAct::Store || a1.load_action != LoadAct::Load))
                can_merge = false;
            }
            if (can_merge) {
              for (unsigned c = 0; c < former.render_target_count; c++)
                latter.colors[c].load_action = former.colors[c].load_action;
              latter.depth.load_action = former.depth.load_action;
              if (latter.depth.store_action != StoreAct::DontCare)
                latter.depth.store_action = former.depth.store_action;
              latter.stencil.load_action = former.stencil.load_action;
              if (latter.stencil.store_action != StoreAct::DontCare)
                latter.stencil.store_action = former.stencil.store_action;
              mergeDeps(latter, former);
              latter.gw2_ds_used |= former.gw2_ds_used;
              latter.gw2_merged_count += uint16_t(1 + former.gw2_merged_count);
              former.type = EncType::Null;
              sync = true;
            } else {
              if (counters.on || elide_dead_store)
                markDeadColorStoreByRender(&former, &latter, storesAttachment, [](LoadAct l) {
                  return l == LoadAct::Clear;
                });
              if (hasDep(latter, former))
                sync = true;
            }
          } else {
            if (hasDep(latter, former))
              sync = true;
          }
          if (sync)
            break;
        }
      }
    }

    if (elide_dead_store) {
      for (auto &e : encs) {
        if (e.type != EncType::Render || !e.gw2_dead_color_store)
          continue;
        for (unsigned c = 0; c < e.colors.size(); c++) {
          if ((e.gw2_dead_color_store & (1u << c)) &&
              elideDeadStoreAction(
                  e.colors[c].store_action, StoreAct::Store, StoreAct::DontCare, StoreAct::StoreAndResolve,
                  StoreAct::Resolve
              ))
            dead_elided_events++;
        }
      }
    }

    // Account attachment bytes
    for (auto &e : encs) {
      if (e.type == EncType::Null || !counters.on)
        continue;
      if (e.type == EncType::Render) {
        uint64_t area = uint64_t(e.render_target_width) * e.render_target_height *
                        std::max<uint32_t>(e.render_target_array_length, 1);
        for (unsigned c = 0; c < e.colors.size(); c++) {
          auto &col = e.colors[c];
          if (!col.attachment)
            continue;
          auto *a = col.attachment->alloc;
          uint64_t bytes = area * a->color_bpp * a->samples;
          uint64_t rbytes = 0;
          if (col.resolve_attachment &&
              (col.store_action == StoreAct::Resolve || col.store_action == StoreAct::StoreAndResolve)) {
            auto *ra = col.resolve_attachment->alloc;
            rbytes = area * ra->color_bpp * ra->samples;
          }
          counters.countColorAttachment(
              bytes, col.load_action == LoadAct::Load, storesAttachment(col.store_action),
              (e.gw2_dead_color_store & (1u << c)) != 0, rbytes
          );
        }
        if (e.depth.attachment) {
          auto *a = e.depth.attachment->alloc;
          uint64_t bytes = area * a->depth_bpp * a->samples;
          counters.countDepthStencilPlane(
              Aspect::Depth, bytes, e.depth.load_action == LoadAct::Load, storesAttachment(e.depth.store_action),
              e.depth.load_action == LoadAct::Clear, (e.gw2_ds_used & kDepthPlane) != 0
          );
        }
        if (e.stencil.attachment) {
          auto *a = e.stencil.attachment->alloc;
          uint64_t bytes = area * a->stencil_bpp * a->samples;
          counters.countDepthStencilPlane(
              Aspect::Stencil, bytes, e.stencil.load_action == LoadAct::Load, storesAttachment(e.stencil.store_action),
              e.stencil.load_action == LoadAct::Clear, (e.gw2_ds_used & kStencilPlane) != 0
          );
        }
      } else if (e.type == EncType::Clear && e.attachment && !e.clear_dsv) {
        auto *a = e.attachment->alloc;
        uint64_t area = uint64_t(e.width) * e.height * std::max(e.array_length, 1u);
        counters.store_bytes[(unsigned)Aspect::Color] += area * a->color_bpp * a->samples;
      } else if (e.type == EncType::Resolve && e.src && e.dst) {
        bool elide_src = (elide_dead_store && e.gw2_dead_src_store) || (discard_view && e.gw2_discarded_src);
        auto *sa = e.src->alloc;
        auto *da = e.dst->alloc;
        uint64_t src_bytes = uint64_t(e.src->width) * e.src->height * sa->color_bpp * sa->samples;
        uint64_t dst_bytes = uint64_t(e.dst->width) * e.dst->height * da->color_bpp * da->samples;
        counters.load_bytes[(unsigned)Aspect::Color] += src_bytes;
        counters.countColorAttachment(src_bytes, false, !elide_src, e.gw2_dead_src_store, dst_bytes);
      }
    }
    counters.publishChunk();
  }
};

std::string
field(const std::string &line, const std::string &key) {
  std::string needle = key + "=";
  size_t pos = line.find(needle);
  if (pos == std::string::npos)
    return "";
  pos += needle.size();
  size_t end = line.find(' ', pos);
  return line.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

void
testDeadColorStoreElision(bool stats_on) {
  // 1. Render(c1) -> Clear(c1): elide=on drops store to DontCare, elide=off preserves Store and deadstoreMB
  for (bool elide : {true, false}) {
    FakeTexAlloc a1{};
    FakeView c1{&a1, 1, 0, 1000, 1000, 1};
    FakeContext ctx;
    ctx.elide_dead_store = elide;
    ctx.recordRender(&c1, nullptr);
    ctx.recordClearColor(&c1);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(ctx.encs[0].colors[0].store_action == (elide ? StoreAct::DontCare : StoreAct::Store));
    CHECK(ctx.dead_elided_events == (elide ? 1u : 0u));

    std::string line = g_encode(2000.0, 1);
    if (stats_on) {
      // Clear stores 4.0 MB; Render stores 0.0 MB when elided, 4.0 MB when not elided.
      CHECK(field(line, "storeMB") == (elide ? "color:4.0,depth:0.0,stencil:0.0" : "color:8.0,depth:0.0,stencil:0.0"));
      CHECK(field(line, "deadstoreMB") == (elide ? "color:0.0" : "color:4.0"));
    } else {
      CHECK(field(line, "storeMB") == "color:0.0,depth:0.0,stencil:0.0");
      CHECK(field(line, "deadstoreMB") == "color:0.0");
    }
  }

  // 2. Folded MSAA resolve: Render(msaa) -> Resolve(msaa -> dst) -> Clear(msaa)
  // StoreAndResolve -> Resolve (keeps 4 MB resolved target, drops 16 MB MSAA store)
  for (bool elide : {true, false}) {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    FakeView msaa{&amsaa, 1, 0, 1000, 1000, 1};
    FakeView dst{&adst, 2, 0, 1000, 1000, 1};
    FakeContext ctx;
    ctx.elide_dead_store = elide;
    ctx.recordRender(&msaa, nullptr);
    ctx.recordResolve(&msaa, &dst);
    ctx.recordClearColor(&msaa);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(ctx.encs[1].type == EncType::Null); // folded into Render
    CHECK(ctx.encs[0].colors[0].store_action == (elide ? StoreAct::Resolve : StoreAct::StoreAndResolve));
    std::string line = g_encode(2000.0, 1);
    if (stats_on) {
      // Elided: 4 (resolved) + 16 (clear) = 20.0; Non-elided: 16 (msaa) + 4 (resolved) + 16 (clear) = 36.0
      CHECK(field(line, "storeMB") == (elide ? "color:20.0,depth:0.0,stencil:0.0" : "color:36.0,depth:0.0,stencil:0.0"));
      CHECK(field(line, "deadstoreMB") == (elide ? "color:0.0" : "color:16.0"));
    }
  }

  // 3. Intervening read preserves store: Render(c1) -> Render(c2, reads c1) -> Clear(c1)
  {
    FakeTexAlloc a1{}, a2{};
    FakeView c1{&a1, 1}, c2{&a2, 2};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordRender(&c1, nullptr);
    ctx.recordRender(&c2, nullptr, 0, 0, 0, &c1);
    ctx.recordClearColor(&c1);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Store);
    CHECK(ctx.dead_elided_events == 0u);
    (void)g_encode(2000.0, 1);
  }

  // 4. Folded clear into Render1: Render0(c1) -> Clear(c1) -> Render1(c1)
  {
    FakeTexAlloc a1{};
    FakeView c1{&a1, 1};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordRender(&c1, nullptr);
    ctx.recordClearColor(&c1);
    ctx.recordRender(&c1, nullptr);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[1].type == EncType::Null); // Clear folded into Render1
    CHECK(ctx.encs[2].colors[0].load_action == LoadAct::Clear);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::DontCare);
    CHECK(ctx.dead_elided_events == 1u);
    (void)g_encode(2000.0, 1);
  }

  // 5. Partial array clear does NOT elide 6-layer render store
  {
    FakeTexAlloc a1{};
    a1.layers = 6;
    FakeView c1{&a1, 1, 0, 1000, 1000, 6};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordRender(&c1, nullptr, 0, 0, 6);
    ctx.recordClearColor(&c1, 1);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Store);
    CHECK(ctx.dead_elided_events == 0u);
    (void)g_encode(2000.0, 1);
  }
}

void
testStandaloneResolveElision(bool stats_on) {
  // 1. Standalone Resolve(msaa -> dst) -> Clear(msaa) (e.g. Render happened in previous chunk)
  for (bool elide : {true, false}) {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    amsaa.gw2LastWriterId = 100;
    amsaa.gw2LastReaderId = 100;
    FakeView msaa{&amsaa, 1}, dst{&adst, 2};
    FakeContext ctx;
    ctx.elide_dead_store = elide;
    ctx.recordResolve(&msaa, &dst);
    ctx.recordClearColor(&msaa);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(ctx.encs[0].gw2_sole_reader);
    CHECK(ctx.encs[0].gw2_dead_src_store == (stats_on || elide));
    std::string line = g_encode(2000.0, 1);
    if (stats_on) {
      CHECK(field(line, "storeMB") == (elide ? "color:20.0,depth:0.0,stencil:0.0" : "color:36.0,depth:0.0,stencil:0.0"));
      CHECK(field(line, "deadstoreMB") == (elide ? "color:0.0" : "color:16.0"));
    }
  }

  // 2. Standalone Resolve(msaa -> dst) -> Clear(msaa) -> Render(msaa) (Clear folds into Render)
  {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    amsaa.gw2LastWriterId = 100;
    amsaa.gw2LastReaderId = 100;
    FakeView msaa{&amsaa, 1}, dst{&adst, 2};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordResolve(&msaa, &dst);
    ctx.recordClearColor(&msaa);
    ctx.recordRender(&msaa, nullptr);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(ctx.encs[1].type == EncType::Null); // Clear folded into Render
    CHECK(ctx.encs[0].gw2_dead_src_store);
    (void)g_encode(2000.0, 1);
  }

  // 3. Intervening reader AFTER standalone Resolve prevents elision
  {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    FakeTexAlloc aother{};
    amsaa.gw2LastWriterId = 100;
    amsaa.gw2LastReaderId = 100;
    FakeView msaa{&amsaa, 1}, dst{&adst, 2}, other{&aother, 3};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordResolve(&msaa, &dst);
    ctx.recordRender(&other, nullptr, 0, 0, 0, &msaa); // reads msaa as SRV
    ctx.recordClearColor(&msaa);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(!ctx.encs[0].gw2_dead_src_store);
    (void)g_encode(2000.0, 1);
  }

  // 4. Concurrent reader BEFORE standalone Resolve prevents elision (gw2_sole_reader = false)
  {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    FakeTexAlloc aother{};
    amsaa.gw2LastWriterId = 100;
    amsaa.gw2LastReaderId = 100;
    FakeView msaa{&amsaa, 1}, dst{&adst, 2}, other{&aother, 3};
    FakeContext ctx;
    ctx.elide_dead_store = true;
    ctx.recordRender(&other, nullptr, 0, 0, 0, &msaa); // reads msaa before Resolve
    ctx.recordResolve(&msaa, &dst);
    ctx.recordClearColor(&msaa);
    EncodeCounters enc;
    ctx.flush(enc);

    CHECK(!ctx.encs[1].gw2_sole_reader);
    CHECK(!ctx.encs[1].gw2_dead_src_store);
    (void)g_encode(2000.0, 1);
  }
}

void
testDiscardViewStateMachine() {
  // 1. Discard before bind -> LoadActionDontCare, consumed so second bind gets LoadActionLoad
  {
    FakeTexAlloc a_col{}, a_ds{};
    FakeView rtv{&a_col, 10, 0}, dsv{&a_ds, 20, 0};
    FakeContext ctx;
    ctx.recordDiscardView(&rtv, kColorPlane);
    ctx.recordDiscardView(&dsv, kDepthPlane | kStencilPlane);
    CHECK(a_col.gw2PendingDiscard.active());
    CHECK(a_ds.gw2PendingDiscard.active());

    ctx.recordRender(&rtv, &dsv, kDepthPlane | kStencilPlane);
    CHECK(ctx.encs[0].colors[0].load_action == LoadAct::DontCare);
    CHECK(ctx.encs[0].depth.load_action == LoadAct::DontCare);
    CHECK(ctx.encs[0].stencil.load_action == LoadAct::DontCare);
    CHECK(!a_col.gw2PendingDiscard.active());
    CHECK(!a_ds.gw2PendingDiscard.active());

    // Subsequent render pass without another DiscardView must load
    ctx.recordRender(&rtv, &dsv, kDepthPlane | kStencilPlane);
    CHECK(ctx.encs[1].colors[0].load_action == LoadAct::Load);
    CHECK(ctx.encs[1].depth.load_action == LoadAct::Load);
    CHECK(ctx.encs[1].stencil.load_action == LoadAct::Load);
  }

  // 2. View id / depth-plane mismatch does NOT apply LoadActionDontCare
  {
    FakeTexAlloc a_col{};
    FakeView rtv_p0{&a_col, 10, 0}, rtv_p1{&a_col, 10, 1}, rtv_mip1{&a_col, 11, 0};
    FakeContext ctx;
    ctx.recordDiscardView(&rtv_p0, kColorPlane);
    ctx.recordRender(&rtv_p1, nullptr);
    CHECK(ctx.encs[0].colors[0].load_action == LoadAct::Load);

    ctx.recordDiscardView(&rtv_p0, kColorPlane);
    ctx.recordRender(&rtv_mip1, nullptr);
    CHECK(ctx.encs[1].colors[0].load_action == LoadAct::Load);
  }

  // 3. Intervening Clear, Blit copy, or SRV read invalidates pending discard
  {
    // Intervening Clear -> LoadActionLoad -> folds into LoadActionClear (clear color preserved!)
    FakeTexAlloc a1{};
    FakeView rtv{&a1, 10};
    FakeContext ctx;
    ctx.recordDiscardView(&rtv, kColorPlane);
    ctx.recordClearColor(&rtv);
    CHECK(!a1.gw2PendingDiscard.active());
    ctx.recordRender(&rtv, nullptr);
    CHECK(ctx.encs[1].colors[0].load_action == LoadAct::Load);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[0].type == EncType::Null);
    CHECK(ctx.encs[1].colors[0].load_action == LoadAct::Clear);
    (void)g_encode(2000.0, 1);

    // Intervening Blit copy to texture invalidates pending discard
    FakeTexAlloc src{}, dst{};
    FakeView dst_v{&dst, 10};
    FakeContext ctx2;
    ctx2.recordDiscardView(&dst_v, kColorPlane);
    ctx2.recordBlitCopy(&src, &dst);
    CHECK(!dst.gw2PendingDiscard.active());
    ctx2.recordRender(&dst_v, nullptr);
    CHECK(ctx2.encs[1].colors[0].load_action == LoadAct::Load);

    // Intervening SRV read invalidates pending discard
    FakeTexAlloc t1{}, t2{};
    FakeView v1{&t1, 10}, v2{&t2, 20};
    FakeContext ctx3;
    ctx3.recordDiscardView(&v1, kColorPlane);
    ctx3.recordRender(&v2, nullptr, 0, 0, 0, &v1);
    CHECK(!t1.gw2PendingDiscard.active());
    ctx3.recordRender(&v1, nullptr);
    CHECK(ctx3.encs[1].colors[0].load_action == LoadAct::Load);
  }

  // 4. Discard immediately after pass (no intervening read) -> StoreActionDontCare on color/depth/stencil
  {
    FakeTexAlloc a_col{}, a_ds{};
    FakeView rtv{&a_col, 10}, dsv{&a_ds, 20};
    FakeContext ctx;
    ctx.recordRender(&rtv, &dsv, kDepthPlane | kStencilPlane);
    ctx.recordDiscardView(&rtv, kColorPlane);
    ctx.recordDiscardView(&dsv, kDepthPlane | kStencilPlane);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::DontCare);
    CHECK(ctx.encs[0].depth.store_action == StoreAct::DontCare);
    CHECK(ctx.encs[0].stencil.store_action == StoreAct::DontCare);
    CHECK(a_col.gw2PendingDiscard.active());
    CHECK(a_ds.gw2PendingDiscard.active());
  }

  // 5. Discard after pass WITH intervening read does NOT elide earlier pass's store
  {
    FakeTexAlloc a1{}, a2{};
    FakeView c1{&a1, 10}, c2{&a2, 20};
    FakeContext ctx;
    ctx.recordRender(&c1, nullptr);
    ctx.recordRender(&c2, nullptr, 0, 0, 0, &c1); // reads c1
    ctx.recordDiscardView(&c1, kColorPlane);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Store);
    CHECK(a1.gw2PendingDiscard.active()); // still discards next load
  }

  // 6. Discard after Render -> Resolve folds into Render as MultisampleResolve (even without Clear)
  {
    FakeTexAlloc amsaa{1000, 1000, 1, 4, 4, 1, 4};
    FakeTexAlloc adst{1000, 1000, 1, 4, 4, 1, 1};
    FakeView msaa{&amsaa, 1}, dst{&adst, 2};
    FakeContext ctx;
    ctx.elide_dead_store = false; // prove DiscardView alone handles this
    ctx.recordRender(&msaa, nullptr);
    ctx.recordResolve(&msaa, &dst);
    ctx.recordDiscardView(&msaa, kColorPlane);
    CHECK(ctx.encs[1].gw2_discarded_src);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[1].type == EncType::Null);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Resolve);
    (void)g_encode(2000.0, 1);
  }

  // 7. Merged render passes preserve DontCare depth/stencil store set by DiscardView on r1
  {
    FakeTexAlloc a_col{}, a_ds{};
    FakeView rtv{&a_col, 10}, dsv{&a_ds, 20};
    FakeContext ctx;
    ctx.recordRender(&rtv, &dsv, kDepthPlane | kStencilPlane);
    ctx.recordRender(&rtv, &dsv, kDepthPlane | kStencilPlane);
    ctx.recordDiscardView(&dsv, kDepthPlane | kStencilPlane);
    CHECK(ctx.encs[1].depth.store_action == StoreAct::DontCare);
    CHECK(ctx.encs[1].stencil.store_action == StoreAct::DontCare);
    EncodeCounters enc;
    ctx.flush(enc);
    CHECK(ctx.encs[0].type == EncType::Null); // merged into encs[1]
    CHECK(ctx.encs[1].depth.store_action == StoreAct::DontCare);
    CHECK(ctx.encs[1].stencil.store_action == StoreAct::DontCare);
    (void)g_encode(2000.0, 1);
  }

  // 8. Partial-rect DiscardView (NumRects > 0) and DXMT_DISCARD_VIEW=0 are no-ops
  {
    FakeTexAlloc a1{};
    FakeView rtv{&a1, 10};
    FakeContext ctx;
    ctx.recordRender(&rtv, nullptr);
    ctx.recordDiscardView(&rtv, kColorPlane, 1); // partial rect -> ignored
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Store);
    CHECK(!a1.gw2PendingDiscard.active());

    ctx.discard_view = false; // DXMT_DISCARD_VIEW=0 -> ignored
    ctx.recordDiscardView(&rtv, kColorPlane, 0);
    CHECK(ctx.encs[0].colors[0].store_action == StoreAct::Store);
    CHECK(!a1.gw2PendingDiscard.active());
  }
}

void
testPassDumpFormatting() {
  CHECK(resolvePassDumpFrame(0) == 0u);
  CHECK(resolvePassDumpFrame(1) == 120u);
  CHECK(resolvePassDumpFrame(2) == 2u);
  CHECK(resolvePassDumpFrame(500) == 500u);

  std::string begin = formatPassDumpBegin(120, true, true, true, true, true, true);
  CHECK(begin == "PASSDUMP frame=120 begin elide=1 discard=1 fold=1 dedup=1 fsdc=1 batch=1");
  CHECK(begin.size() <= kPassDumpMaxLine);

  std::string chunk = formatPassDumpChunk(120, 0, 42, 26, 34);
  CHECK(chunk == "PASSDUMP frame=120 chunk=0 seq=42 encoders=26/34");
  CHECK(chunk.size() <= kPassDumpMaxLine);

  // Worst-case 8 color RTs with resolves + depth + stencil
  PassDumpRenderInfo r{};
  r.frame = 120;
  r.index = 7;
  r.draws = 1234;
  r.width = 3840;
  r.height = 2160;
  r.layers = 6;
  r.samples = 4;
  r.merged = 3;
  r.ds_used = kDepthPlane | kStencilPlane;
  r.dead_store = 0x5;
  for (unsigned i = 0; i < 8; i++) {
    r.colors[i] = {true, 115, 2, 2, true, 70};
  }
  r.depth = {true, 260, 2, 0};
  r.stencil = {true, 260, 0, 0};
  std::string rline = formatPassDumpRender(r);
  CHECK(rline.size() <= kPassDumpMaxLine);
  CHECK(rline.find("Render draws=1234 dim=3840x2160x6 s=4 merged=3 ds_used=ds dead=0x5") != std::string::npos);
  CHECK(rline.find("rt0=fmt115:C/R+r70") != std::string::npos);
  CHECK(rline.find("rt7=fmt115:C/R+r70") != std::string::npos);
  CHECK(rline.find("d=fmt260:C/DC") != std::string::npos);
  CHECK(rline.find("st=fmt260:DC/DC") != std::string::npos);

  std::string cline = formatPassDumpClear(120, 8, 1920, 1080, 1, 1, 70, 0);
  CHECK(cline == "PASSDUMP f=120 #8 Clear dim=1920x1080x1 s=1 aspect=color fmt=70");
  CHECK(cline.size() <= kPassDumpMaxLine);

  std::string resline = formatPassDumpResolve(120, 9, 1920, 1080, 4, 115, 70, 2, true);
  CHECK(resline == "PASSDUMP f=120 #9 Resolve dim=1920x1080 s=4 fmt=115>70 store=R dead=1");
  CHECK(resline.size() <= kPassDumpMaxLine);

  std::string pline = formatPassDumpSimple(120, 10, "Present", "split=1");
  CHECK(pline == "PASSDUMP f=120 #10 Present split=1");
  CHECK(pline.size() <= kPassDumpMaxLine);

  std::string end = formatPassDumpEnd(120, 26, 2);
  CHECK(end == "PASSDUMP frame=120 end encoders=26 chunks=2");
  CHECK(end.size() <= kPassDumpMaxLine);

  // Oversized line clamp test
  std::string huge(2000, 'x');
  std::string clamped = clampPassDumpLine(huge);
  CHECK(clamped.size() == kPassDumpMaxLine);
  CHECK(clamped.substr(clamped.size() - 3) == "...");
}

} // namespace

int
main(int argc, char **argv) {
  if (argc != 2 || (std::strcmp(argv[1], "on") != 0 && std::strcmp(argv[1], "off") != 0)) {
    std::printf("usage: %s on|off\n", argv[0]);
    return 2;
  }
  g_stats = std::strcmp(argv[1], "on") == 0;
  CHECK(g_encode != nullptr);

  testDeadColorStoreElision(g_stats);
  testStandaloneResolveElision(g_stats);
  testDiscardViewStateMachine();
  testPassDumpFormatting();

  std::printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
