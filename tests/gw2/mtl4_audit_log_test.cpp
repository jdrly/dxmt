// gw2-test: pure
// gw2-build: clang++ -std=c++20 -Isrc/winemetal tests/gw2/mtl4_audit_log_test.cpp -o $OUT

#include "mtl4_audit.h"
#include <cassert>

int
main() {
  WMTMtl4AuditLog log{};
  WMTReserveAudit(&log, UINT64_MAX);
  assert(!WMTNoteAudit(&log, 1, 0, WMTMtl4AuditResource, WMTMtl4AuditKindBuffer, 0));
  assert(log.dropped == 1 && !log.count);
  log = {};
  WMTReserveAudit(&log, 32768);
  auto note = [&](obj_handle_t root, uint64_t clock = 0, uint8_t ref = WMTMtl4AuditResource,
                  uint8_t kind = WMTMtl4AuditKindBuffer, uint8_t flags = WMT_MTL4_AUDIT_CLAIMED) {
    return WMTNoteAudit(&log, root, clock, ref, kind, flags);
  };
  for (unsigned i = 0; i < 40000; ++i)
    note(1);
  assert(log.count == 1 && log.refs == 40000 && !log.dropped);
  assert(note(2));
  assert(note(1, 1));
  assert(note(1, 0, WMTMtl4AuditBlit));
  assert(note(1, 0, WMTMtl4AuditResource, WMTMtl4AuditKindHeap));
  assert(note(1, 0, WMTMtl4AuditResource, WMTMtl4AuditKindBuffer, 0));
  assert(log.count == 6);

  WMTReserveAudit(&log, 40000);
  for (unsigned i = 1; i <= 40000; ++i)
    note(i);
  assert(log.count == 40004 && !log.dropped);
  for (unsigned i = 1; i <= 40000; ++i)
    assert(!note(i));
  assert(!log.dropped);
  free(log.records.ptr);
}
