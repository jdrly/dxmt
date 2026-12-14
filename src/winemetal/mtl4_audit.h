#pragma once

#include "winemetal.h"
#include <stdlib.h>
#include <string.h>

#define WMT_AUDIT_INITIAL_CAPACITY 32768u

static inline uint32_t *
WMTAuditSlots(struct WMTMtl4AuditLog *log) {
  return (uint32_t *)((struct WMTMtl4AuditRecord *)log->records.ptr + log->capacity);
}

static inline uint32_t *
WMTAuditSlot(struct WMTMtl4AuditLog *log, obj_handle_t root, uint64_t clock, uint8_t ref, uint8_t kind, uint8_t flags) {
  uint32_t *slots = WMTAuditSlots(log);
  uint32_t mask = 2 * log->capacity - 1;
  uint64_t hash = (root ^ (root >> 16) ^ (root >> 32) ^ clock ^ (ref << 8) ^ (kind << 4) ^ flags);
  hash *= UINT64_C(0x9e3779b97f4a7c15);
  uint32_t i = (uint32_t)(hash >> 32) & mask;
  while (slots[i]) {
    const struct WMTMtl4AuditRecord *r = (struct WMTMtl4AuditRecord *)log->records.ptr + slots[i] - 1;
    if (r->root == root && r->clock == clock && r->ref == ref && r->kind == kind && r->flags == flags)
      break;
    i = (i + 1) & mask;
  }
  return slots + i;
}

static inline struct WMTMtl4AuditRecord *
WMTNoteAudit(struct WMTMtl4AuditLog *log, obj_handle_t root, uint64_t clock, uint8_t ref, uint8_t kind, uint8_t flags) {
  log->refs++;
  uint32_t *slot = log->capacity ? WMTAuditSlot(log, root, clock, ref, kind, flags) : NULL;
  if (slot && *slot)
    return NULL;
  if (log->count == log->capacity) {
    log->dropped++;
    return NULL;
  }
  struct WMTMtl4AuditRecord *r = (struct WMTMtl4AuditRecord *)log->records.ptr + log->count;
  *slot = ++log->count;
  r->root = root;
  r->clock = clock;
  r->encoder = log->encoder;
  r->ref = ref;
  r->accesses = UINT64_C(1) << ref;
  r->kind = kind;
  r->flags = flags;
  return r;
}

static inline void
WMTReserveAudit(struct WMTMtl4AuditLog *log, uint64_t extra) {
  if (extra <= log->capacity - log->count)
    return;
  uint32_t capacity = log->capacity ? log->capacity : WMT_AUDIT_INITIAL_CAPACITY;
  while (extra > capacity - log->count) {
    if (capacity >= (1u << 30))
      return;
    capacity *= 2;
  }
  struct WMTMtl4AuditRecord *records =
      (struct WMTMtl4AuditRecord *)calloc(capacity, sizeof(*records) + 2 * sizeof(uint32_t));
  if (!records)
    return;
  if (log->count)
    memcpy(records, log->records.ptr, log->count * sizeof(*records));
  free(log->records.ptr);
  WMT_MEMPTR_SET(log->records, records);
  log->capacity = capacity;
  for (uint32_t i = 0; i < log->count; ++i) {
    const struct WMTMtl4AuditRecord *r = records + i;
    *WMTAuditSlot(log, r->root, r->clock, r->ref, r->kind, r->flags) = i + 1;
  }
}
