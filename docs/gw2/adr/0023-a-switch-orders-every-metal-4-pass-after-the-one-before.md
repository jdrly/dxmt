# A switch orders every Metal 4 pass after the one before

Decided 2026-11-30. Status: accepted, as a diagnostic (#382). Amended by [ADR 0024](0024-the-serialize-switch-takes-parts.md) (#384): the switch takes parts, and `1` keeps this ADR's meaning.

The tester's M2 Max on macOS 26.6.2 hangs or page-faults on Metal 4 within about a minute at 75 Hz,
always in a frame's first command buffer of two, and Metal 3 never does (#353). On 0.2.3-dev.1 the
residency audit (#375, ADR 0022) ran the whole session that hung and logged nothing of any kind. So
what the GPU uses is resident, alive and not reused, as far as DXMT can tell. What's left on the
study's list is order. Metal 4 tracks no hazards: DXMT orders its passes itself, with the dependency
trackers' fences, the replays' barriers and the queue-level events. A pass that reads what an earlier
one is still writing gets garbage indices, draw arguments or colours, which hang, fault or flash. A
faster GPU overlaps more passes, which fits the M2 at 75 fps and not the slow M1.

I decided:

- **One question, one session.** `DXMT_MTL4_SERIALIZE=1` makes every pass start after everything
  before it finished, the Metal 3 present included. If the tester's one-minute repro stays clean with
  it, a missing order between passes is the likely cause. If it still hangs, no two passes
  overlapped, so order between passes isn't the cause; commands inside one pass keep the order they
  have today (a compute encoder's dispatches, a render pass's draws, the blit replay's barriers). Which pair of passes is missing it is a later issue, found by narrowing the barrier (only between
  encoder kinds, only around blits and compute).
- **A queue barrier before every encoder.** `Mtl4Encoding` creates every Metal 4 encoder (render,
  compute, and blit on a compute encoder), and each gets `barrierAfterQueueStages:MTLStageAll
  beforeStages:MTLStageAll` with device visibility first, through the existing bridge call. No new
  bridge call, no change to the replays.
- **Every command buffer waits for the one before.** Metal 4 runs separately committed command
  buffers at once (`mtl4_queue_test` saw the second of a split chunk end first). The queue gets an
  event of its own: it signals each commit's value after the commit and waits for the previous value
  before the next. That covers the split-off buffers and each chunk's first buffer after the last
  chunk, so the barrier doesn't have to be trusted across command buffers.
- **Off by default, turned on by a line.** The tester's `compatdb.local` sets it; the app gets
  nothing. One log line per device when on, and `METAL4 serialize=barriers:,waits:` counts both. If
  Metal gives no event for it, the device stays on Metal 4 unserialized and says so in an error line
  and in the startup line (`failed`): a diagnostic doesn't take Metal 4 away. The present's `next`
  wait still applies then, since it is decided per process before any queue exists.
- **The Metal 3 present is ordered too.** With `DXMT_MTL4_PRESENT=mtl3` the present's command buffer
  is on the other queue. It already waits for the frame's Metal 4 work (`frame`). With the switch the
  next frame's Metal 4 work waits for the present buffer's `shown` right after it, as
  `DXMT_MTL4_SHOWN_WAIT=next` does, whatever `DXMT_MTL4_SHOWN_WAIT` says. With `write`, the next
  frame's work before its first back-buffer write would run beside the present pass, and a hang under
  the switch would prove nothing. The tester sets one line; `DXMT_MTL4_SHOWN_WAIT=next` alone stays a
  separate experiment (the study's fourth candidate). The switch's log line says so.

## Consequences

- Off, the encoders and the commit test one flag the queue holds (whether its event exists); nothing
  else changes.
- On, the GPU loses the overlap between passes. On the rented M1 a chunk of 46 independent compute
  encoders in two command buffers took 0.5 to 0.7 ms more GPU time (2.7 to 3.2 ms without, 3.2 to
  3.8 with, over six runs) and 9 to 67 µs more to encode (`serialize_test`). GW2's passes depend on each other more than these, so a frame
  should lose less than that share, but on the M2 at 75 Hz a lost frame now and then is expected.
  With the Metal 3 present the next frame also waits for each present pass, whose drawable comes
  back about a refresh late on 0.2 (#271), so expect frame rates like 0.2 before ADR 0017. Slower
  frames change a race's timing too, so a clean session is strong evidence only next to the sessions
  that faulted within a minute, at the same place and refresh rate.
- MetalFX's own passes (`encodeSpatialScale`) get no barrier of their own; the encoder after them
  waits for them, and its fence bracket orders it against the passes around it. The tester's 0.2.1 run
  faulted with MetalFX off.
- `serialize_test` shows the order on a real Metal 4 queue, for every writer kind (compute, render,
  blit) before every reader kind, each pair alone in a command buffer so only the reader's own
  barrier can hold it, and for a reader in a chunk's second command buffer. With the switch every
  reader gets the writer's token in every round. Without it on the M1, 8 of the 9 pairs and the
  second command buffer came too early in every round. It joins the Mac run's Metal 4 tests. The
  Metal 3 present's part is the `next` path, the default before ADR 0017; no native test drives it
  with the switch.

## Alternatives I rejected

- **Barriers only between encoder kinds, or around blits and compute.** That is the narrowing step.
  Starting there needs several sessions to rule order out, where this needs one.
- **Leaving the present to `DXMT_MTL4_SHOWN_WAIT=next`.** Two lines for the tester, and a session
  with only one of them leaves passes overlapping.
- **`DXMT_DEPENDENCY_COMPRESSION=0`.** It tests only the compressed fence chain, not the blit
  barriers, the split or the present's events (the study's row "a missing order elsewhere").
- **Committing a chunk in one command buffer.** It would change `DXMT_MTL4_SHOWN_WAIT` and the
  present split, and still leave passes inside a command buffer unordered.

## Evidence

- #353, #382 and the study (`advisor-plans/2026-11-30-metal4-fault/STUDY.md` in my workspace).
- `tests/gw2/serialize_test.mm` on the rented M1 (macOS 26.7.3), x86_64 and arm64 with Metal's
  validation layer.
