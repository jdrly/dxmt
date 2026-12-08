#include "dxmt_gw2_rp_opt.hpp"
#include "dxmt_gw2_switches.hpp"
#include "log/log.hpp"

#include <atomic>

namespace dxmt::gw2 {

namespace {

sw::Switch<bool> kElideDeadStore{"DXMT_ELIDE_DEAD_STORE", true, sw::legacy::notZero};
sw::Switch<bool> kDiscardView{"DXMT_DISCARD_VIEW", true, sw::legacy::notZero};
sw::Switch<uint32_t> kPassDump{"DXMT_PASS_DUMP", 0, sw::legacy::strtoul32};

} // namespace

bool
elideDeadStore() {
  static const bool on = [] {
    bool v = kElideDeadStore();
    Logger::info(
        v ? "Render passes: dead colour/MSAA store elision on (DXMT_ELIDE_DEAD_STORE)"
          : "Render passes: dead colour/MSAA store elision off (DXMT_ELIDE_DEAD_STORE=0)"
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
  Logger::info("Render passes: elided the first dead colour or MSAA store overwritten by a later clear");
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

} // namespace dxmt::gw2
