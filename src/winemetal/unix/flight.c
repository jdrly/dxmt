/*
 * Flight recorder design from Mullion (dttdrv/mullion, 8afaf9bb), LGPL-2.1.
 * This implementation is part of DXMT, LGPL-2.1-or-later.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../winemetal.h"
#include <pthread.h>
#include <time.h>
#ifndef __APPLE__
#include <unistd.h>
#endif

_Static_assert(__atomic_always_lock_free(8, 0), "flight records require lock-free words");

struct Entry {
  uint64_t generation, time_ns, seq, frame, buffer, event;
};

static struct Ring {
  uint64_t owner, next, last_ns;
  struct Entry entries[WMTFlightCapacity];
} rings[WMTFlightThreads];

static void
record(const struct WMTFlightRow *row) {
#ifdef __APPLE__
  uint64_t thread;
  if (pthread_threadid_np(NULL, &thread))
    return;
  uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  uint64_t thread = gettid();
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  uint64_t ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
#endif
  for (unsigned i = 0; i < WMTFlightThreads; ++i) {
    struct Ring *ring = rings + i;
    uint64_t owner = __atomic_load_n(&ring->owner, __ATOMIC_RELAXED);
    if (!owner && !__atomic_compare_exchange_n(&ring->owner, &owner, thread, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      continue;
    if (owner && owner != thread)
      continue;
    if (ns <= ring->last_ns)
      ns = ring->last_ns + 1;
    ring->last_ns = ns;
    uint64_t n = ring->next++;
    struct Entry *e = &ring->entries[n % WMTFlightCapacity];
    __atomic_store_n(&e->generation, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&e->time_ns, ns, __ATOMIC_RELAXED);
    __atomic_store_n(&e->seq, row->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&e->frame, row->frame, __ATOMIC_RELAXED);
    __atomic_store_n(&e->buffer, row->buffer, __ATOMIC_RELAXED);
    __atomic_store_n(&e->event, row->event, __ATOMIC_RELAXED);
    __atomic_store_n(&e->generation, n + 1, __ATOMIC_RELEASE);
    return;
  }
}

int
_WMTFlight(void *obj) {
  struct WMTFlightRequest *request = obj;
  struct WMTFlightRow *rows = request->rows.ptr;
  if (!rows) {
    record(&request->row);
    return 0;
  }
  request->count = 0;
  for (unsigned i = 0; i < WMTFlightThreads; ++i) {
    struct Ring *ring = rings + i;
    uint64_t thread = __atomic_load_n(&ring->owner, __ATOMIC_RELAXED);
    if (!thread)
      continue;
    for (unsigned j = 0; j < WMTFlightCapacity; ++j) {
      struct Entry *e = &ring->entries[j];
      uint64_t before = __atomic_load_n(&e->generation, __ATOMIC_ACQUIRE);
      if (!before)
        continue;
      struct WMTFlightRow row = {
          __atomic_load_n(&e->time_ns, __ATOMIC_RELAXED), thread, __atomic_load_n(&e->seq, __ATOMIC_RELAXED),
          __atomic_load_n(&e->frame, __ATOMIC_RELAXED), __atomic_load_n(&e->buffer, __ATOMIC_RELAXED),
          __atomic_load_n(&e->event, __ATOMIC_RELAXED)};
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      if (before == __atomic_load_n(&e->generation, __ATOMIC_RELAXED))
        rows[request->count++] = row;
    }
  }
  return 0;
}
