#pragma once

#include <stdint.h>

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
  struct WMTFailureLatch terminal, suspect;
};

#ifdef __cplusplus
static_assert(sizeof(WMTDeviceLoss) == 160);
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
  int terminal = failure.ignored || failure.page_fault || (!victim && (!failure.present || fatal_present));
  WMTRecordFailure(terminal ? &loss->terminal : &loss->suspect, failure);
}
