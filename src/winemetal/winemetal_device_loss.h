#pragma once

#include <stdint.h>

struct WMTResidencyTotals {
  uint64_t adds, removes, textures, commits;
};

static inline struct WMTResidencyTotals
WMTReadTotals(const struct WMTResidencyTotals *totals) {
  struct WMTResidencyTotals result = {
      __atomic_load_n(&totals->adds, __ATOMIC_RELAXED), __atomic_load_n(&totals->removes, __ATOMIC_RELAXED),
      __atomic_load_n(&totals->textures, __ATOMIC_RELAXED), __atomic_load_n(&totals->commits, __ATOMIC_RELAXED)};
  return result;
}

struct WMTFailure {
  int64_t code;
  uint64_t seq, split, expected, reached;
  double start, end;
  uint32_t present, timeout, page_fault, ignored;
};

struct WMTFailureLatch {
  uint32_t state, padding;
  struct WMTFailure first;
};

struct WMTDeviceLoss {
  struct WMTFailureLatch terminal, suspect, diagnostic;
  uint64_t counters;
  struct WMTResidencyTotals at_error;
};

#ifdef __cplusplus
static_assert(sizeof(WMTDeviceLoss) == 280);
#endif

static inline void
WMTRecordFailure(struct WMTFailureLatch *latch, struct WMTFailure failure) {
  uint32_t empty = 0;
  if (__atomic_compare_exchange_n(&latch->state, &empty, 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    latch->first = failure;
    __atomic_store_n(&latch->state, 2, __ATOMIC_RELEASE);
  }
}

static inline void
WMTReportFailure(struct WMTDeviceLoss *loss, struct WMTFailure failure, int victim, int fatal_present) {
  if (!loss)
    return;
  uint32_t empty = 0;
  if (__atomic_compare_exchange_n(&loss->diagnostic.state, &empty, 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    loss->diagnostic.first = failure;
    if (loss->counters)
      loss->at_error = WMTReadTotals((const struct WMTResidencyTotals *)(uintptr_t)loss->counters);
    __atomic_store_n(&loss->diagnostic.state, 2, __ATOMIC_RELEASE);
  }
  int terminal = failure.ignored || failure.page_fault || (!victim && (!failure.present || fatal_present));
  WMTRecordFailure(terminal ? &loss->terminal : &loss->suspect, failure);
}
