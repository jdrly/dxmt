#include "dxmt_gw2_rp_opt.hpp"
#include "dxmt_gw2_switches.hpp"
#include "log/log.hpp"

#include <atomic>

namespace dxmt::gw2 {

namespace {

sw::Switch<bool> kElideDeadStore{"DXMT_ELIDE_DEAD_STORE", true, sw::legacy::notZero};
sw::Switch<bool> kDiscardView{"DXMT_DISCARD_VIEW", true, sw::legacy::notZero};
sw::Switch<bool> kFoldClearResolve{"DXMT_FOLD_CLEAR_RESOLVE", true, sw::legacy::notZero};
sw::Switch<bool> kDedupResolve{"DXMT_DEDUP_RESOLVE", true, sw::legacy::notZero};
sw::Switch<bool> kOpaqueFullscreenDontCare{"DXMT_OPAQUE_FULLSCREEN_DONTCARE", true, sw::legacy::notZero};
sw::Switch<bool> kBatchBlitCompute{"DXMT_BATCH_BLIT_COMPUTE", true, sw::legacy::notZero};
sw::Switch<uint32_t> kPassDump{"DXMT_PASS_DUMP", 0, sw::legacy::strtoul32};
sw::Switch<bool> kPassTiming{"DXMT_PASS_TIMING", false, sw::legacy::notZero};
std::atomic<bool> g_pass_dump_done{false};

} // namespace

bool
elideDeadStore() {
  static const bool on = [] {
    bool v = kElideDeadStore();
    Logger::info(
        v ? "Render passes: dead colour/MSAA/depth-stencil store elision on (DXMT_ELIDE_DEAD_STORE)"
          : "Render passes: dead colour/MSAA/depth-stencil store elision off (DXMT_ELIDE_DEAD_STORE=0)"
    );
    return v;
  }();
  return on;
}

void
deadStoreElided() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: elided the first dead colour, MSAA, or depth/stencil store overwritten by a later clear");
}

bool
discardViewEnabled() {
  static const bool on = [] {
    bool v = kDiscardView();
    Logger::info(
        v ? "Render passes: full-view DiscardView on (DXMT_DISCARD_VIEW)"
          : "Render passes: DiscardView off (DXMT_DISCARD_VIEW=0): no-op, as upstream"
    );
    return v;
  }();
  return on;
}

void
discardViewActed() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: applied the first DiscardView load/store elision");
}

bool
foldClearResolve() {
  static const bool on = [] {
    bool v = kFoldClearResolve();
    Logger::info(
        v ? "Render passes: Clear+Resolve folding on (DXMT_FOLD_CLEAR_RESOLVE)"
          : "Render passes: Clear+Resolve folding off (DXMT_FOLD_CLEAR_RESOLVE=0)"
    );
    return v;
  }();
  return on;
}

void
foldClearResolveActed() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: converted the first Clear+Resolve pair into a direct Clear of the resolve target");
}

bool
dedupResolve() {
  static const bool on = [] {
    bool v = kDedupResolve();
    Logger::info(
        v ? "Render passes: redundant Resolve elimination on (DXMT_DEDUP_RESOLVE)"
          : "Render passes: redundant Resolve elimination off (DXMT_DEDUP_RESOLVE=0)"
    );
    return v;
  }();
  return on;
}

void
dedupResolveActed() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: eliminated the first redundant Resolve pass");
}

bool
opaqueFullscreenDontCare() {
  static const bool on = [] {
    bool v = kOpaqueFullscreenDontCare();
    Logger::info(
        v ? "Render passes: opaque fullscreen LoadActionDontCare on (DXMT_OPAQUE_FULLSCREEN_DONTCARE)"
          : "Render passes: opaque fullscreen LoadActionDontCare off (DXMT_OPAQUE_FULLSCREEN_DONTCARE=0)"
    );
    return v;
  }();
  return on;
}

void
opaqueFullscreenDontCareActed() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: upgraded the first opaque fullscreen colour load to LoadActionDontCare");
}

bool
batchBlitCompute() {
  static const bool on = [] {
    bool v = kBatchBlitCompute();
    Logger::info(
        v ? "Render passes: Blit/Compute encoder batching on (DXMT_BATCH_BLIT_COMPUTE)"
          : "Render passes: Blit/Compute encoder batching off (DXMT_BATCH_BLIT_COMPUTE=0)"
    );
    return v;
  }();
  return on;
}

void
batchBlitComputeActed() {
  static std::atomic<bool> logged{false};
  if (logged.load(std::memory_order_relaxed) || logged.exchange(true, std::memory_order_relaxed))
    return;
  Logger::info("Render passes: batched the first independent Blit or Compute encoder");
}

uint32_t
passDumpTargetFrame() {
  static const uint32_t target = [] {
    uint32_t v = resolvePassDumpFrame(kPassDump());
    if (v)
      Logger::info(str::format("Render passes: one-shot pass dump armed for frame ", v, " (DXMT_PASS_DUMP)"));
    return v;
  }();
  return target;
}

bool
passDumpPending() {
  return passDumpTargetFrame() != 0 && !g_pass_dump_done.load(std::memory_order_relaxed);
}

void
markPassDumpDone() {
  g_pass_dump_done.store(true, std::memory_order_relaxed);
}

bool
passTimingEnabled() {
  static const bool on = [] {
    bool v = kPassTiming();
    if (v) {
      Logger::info("Render passes: per-encoder GPU timestamp profiling on for DXMT_PASS_DUMP frame (DXMT_PASS_TIMING)");
      if (passDumpTargetFrame() == 0)
        Logger::info("PASSTIME: DXMT_PASS_TIMING=1 requires DXMT_PASS_DUMP=<frame>");
    }
    return v;
  }();
  return on;
}

} // namespace dxmt::gw2
