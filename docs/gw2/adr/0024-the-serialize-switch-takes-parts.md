# The serialize switch takes parts

Decided 2026-12-02. Status: accepted, as a diagnostic (#384). Amends ADR 0023.

On 0.2.3-dev.2 the tester's M2 Max (macOS 26.6.2) ran `DXMT_MTL4_SERIALIZE=1` at 75 Hz on Metal 4
for hours, big metas included: 0 device errors in 678,612 commits. Without it the same Mac hangs
within about a minute, and dev.1's residency audit found nothing. So some Metal 4 pass starts before
work it depends on has finished. `1` costs too much to ship (a median 30 fps against 60 to 75), and it
orders three things at once, so it can't say which order is missing.

## Where Metal 3 and Metal 4 differ in what orders two passes

I read DXMT's Metal 4 path and Apple's Metal 4 documentation and ranked the places where the two
paths differ, by how well each fits the faults (always in a frame's first command buffer of two, hangs
as well as page faults, a fast GPU) and how often GW2's frame takes it. The frame at the aerodrome has
no dispatches: 37 render passes, 4 to 5 blits, 3 clears, a MetalFX upscale and the present.

1. **Dependency compression.** It acts only on Metal 4 (`dxmt_gw2_deps.cpp`,
   `dependencyCompressionAttach`), and the app turns it on (`DXMT_DEPENDENCY_COMPRESSION=1`), so it
   is the one place where the waits DXMT emits differ between the paths: a checkpoint chain about
   every 64 encoder IDs in place of the per-encoder weak window (`dxmt_deptrack.cpp`,
   `collectCompressed`). Its invariant holds only if every pass's fence update follows the waits it
   was given, since the simplification drops a wait that an earlier wait reaches through another
   pass. Apple: "The GPU pauses before running the commands you encode in the consuming pass after the
   wait command until the GPU runs all update commands you encode for the same fence in the other
   relevant, producing passes." The chain has one known hole: a Metal 3 present's fences never reach
   the Metal 4 queue (ADR 0018), which the 0.2.1 run that faulted left open and
   `DXMT_MTL4_PRESENT_FENCES=1` closes with a relay. Both runs that faulted had compression on.
2. **Fence-only encoders.** The present's relay (`dxmt_gw2_present_fences.cpp`,
   `gw2PresentFencesRelay`), MetalFX's begin and end (`dxmt_context.cpp`, `begin_scaler` and
   `end_scaler`) and the passes the Metal 4 path skips are compute encoders that wait before
   `MTLStageBlit` and update after it, with nothing between (`mtl4.c`, `WMTBlitCommandWaitForFence`
   and `WMTBlitCommandUpdateFence`). Apple: `waitForFence:beforeEncoderStages:` "instructs the GPU to
   pause before starting one or more stages of the pass until a pass updates a fence", and
   `updateFence:afterEncoderStages:` acts "after the stages you pass to the afterEncoderStages run all
   their memory store operations". With no blit work, nothing Apple documents holds the update behind
   the wait; the barrier pages say only that "a fence update or a fence wait in that stage counts as
   work". On Metal 3 the whole pass waits and then updates. The present's relay is what closes #1's
   known hole, so a relay that doesn't hold reopens it in the next frame's first command buffer.
3. **Stage-scoped render waits.** A render pass waits on each fence before its pre-raster stages or
   its fragment stage, as the trackers filed the access (`dxmt_context.cpp`, `fence_wait.forEach`).
   Apple: "a GPU can run the vertex stage of a pass while the fragment stage waits until another pass
   updates a fence"; draws "apply to vertex, fragment"; attachment loads and stores "run in primitive
   order for each fragment". Apple names no stage for index fetch or indirect arguments; DXMT files
   both under vertex. Metal 3's wording is the same, but Metal 4 overlaps passes more.
4. **The Metal 3 present on the other queue.** With `DXMT_MTL4_PRESENT=mtl3` the Metal 4 queue
   signals `frame` after the frame's commits, the Metal 3 buffer waits for it, runs the present pass
   and signals `shown`, and the Metal 4 queue waits for `shown` only before its first commit that
   writes the presented texture (`DXMT_MTL4_SHOWN_WAIT=write`, ADR 0017). Until then the next frame's
   Metal 4 work runs beside the present pass, and the pass's fences don't order it (#1). Apple: Metal
   3's fences "work across multiple command queues that belong to the same device; to synchronize
   across multiple command queues in Metal 4, use MTLEvent or MTLSharedEvent instances", and
   `signalEvent` signals "after all GPU work prior to this point is complete".
5. **Fences carry no cache option.** Barriers take `MTL4VisibilityOptions` ("device: Flushes caches
   to the GPU (device) memory coherence point"; none "turns it into an execution barrier"); fences
   take none. Apple's "Resource synchronization" says of every mechanism that "the memory operations
   from one stage completely finish before another stage can run its memory operations", so by the
   documentation a fence orders memory too. #382's barriers flushed, though, so its clean session
   can't tell order from caches on the M2.
6. **The split command buffers** (`Mtl4Queue::commit`). Apple: "When submitting the producing and
   consuming passes in different command buffers, commit the command buffers with the producing
   passes before those with the consuming passes." DXMT commits in that order.
7. **The blit replay's copies** (`mtl4.c`, `BLIT_ORDER`) run concurrently in one compute pass, and
   DXMT orders them with barriers.

## What the M1 says

`tests/gw2/fence_relay_test.mm` on the rented M1 (macOS 26.7.3), through `Mtl4Queue`,
`Mtl4Encoding` and the bridge's replay, eight rounds a case, x86_64 and arm64 with Metal's validation
layer. Every fenced reader saw the writer's token in every round: compute, render and blit writers;
compute, blit and render readers; waiting directly, through an empty relay, a relay with a copy, or an
empty clear pass; the render wait at pre-raster, at fragment or both. Atomic stores and loads and a
barrier with or without a flush changed nothing. Without a fence the reader came early in every
round, except a render reader after a blit writer, and except across an empty compute encoder, which
the M1 orders by itself. So #2, #3 and #5 hold on the M1 for what the probe reads: a word of an
ordinary buffer read by a shader or a copy. It doesn't read index buffers, indirect arguments,
attachment loads and stores or the geometry and tessellation marshal buffers, it doesn't run #1's
chain, and the M1 can't speak for the M2 on macOS 26.6.2.

## Decision

- **`DXMT_MTL4_SERIALIZE` takes parts**, one class of order each: `barriers`, `exec`, `split`,
  `present`, `relays`, `stages` (`dxmt_gw2_serialize.hpp`). `1` stays `barriers,split,present`, ADR
  0023's switch. The value is `1` or the names, comma-separated, exactly; anything else logs an error
  and orders nothing, so a typo can't pass for a session of another part.
- **`exec` splits order from caches**: `barriers`' queue barrier without the flush.
- **`relays` and `stages` are narrow**: they add no barrier and no wait. `relays` gives each
  fence-only encoder one 4-byte copy between its waits and its update, so Apple's documented chain
  holds through it. Each copy has two words of its own in a buffer of its chunk's ring slot, which
  the slot reuses only after `retire()`, so no two relays in flight write the same bytes. `stages`
  makes every render fence wait and update cover all render stages. Both
  live in `Mtl4Encoding`'s encoders (`Mtl4BlitEncoder`, `Mtl4RenderEncoder`); no bridge change.
- **A zip says what ran.** The device's warning names the parts on and what each does, the startup
  line shows them by name, and METAL4's `serialize` field counts each part's barriers, waits,
  presents, copies and widened fence operations.
- **Compression needs no part.** `DXMT_DEPENDENCY_COMPRESSION=0` already takes #1 away; the session
  plan uses it once the parts have narrowed the class to waits inside the queue.
- **No fix in this change.** The M1 shows no hole for what it can test, so a fix now would guess. The
  tester's sessions name the class, and the fix for it is a change of its own, behind its own switch
  until a session confirms it (ADR 0007).

## Consequences

- Off, the encoders and the commit test the queue's parts; nothing else changes.
- Each part costs what its class costs. On the M1 a chunk of 46 independent compute encoders in two
  command buffers took about 0.5 ms more GPU time with `1` and 1.0 to 1.5 ms more with `barriers` or
  `exec` alone, on a shared machine whose baseline moved from 2.7 to 4.9 ms between runs. `split`,
  `present`, `relays` and `stages` add a wait per commit, a wait per frame, three 4-byte copies a frame
  and nothing, respectively.
- A session per part needs the same place and refresh rate as the sessions that hung, and a clean
  one is weak evidence alone (ADR 0023).

## Alternatives I rejected

- **Barriers only between encoder kinds.** It mixes classes again: a hang that goes away wouldn't say
  whether a fence, a stage or a flush was missing.
- **The relay copy as the fix now.** It closes a hole the M1 doesn't have; if the M2 has it, `relays`
  alone shows that in one session.
- **A part per encoder kind pair** (render after blit, and so on). Nine parts are too many sessions
  for one tester, and `barriers` already contains them; they're the step after a part names the class.

## Evidence

- #353, #382, #384; ADR 0023.
- `tests/gw2/fence_relay_test.mm` and `tests/gw2/serialize_test.mm` on the rented M1.
- Apple's Metal documentation: `MTLStages`, `MTL4CommandEncoder`'s fence and barrier methods,
  `MTL4VisibilityOptions`, `MTLFence`, "Resource synchronization", "Synchronizing passes with a
  fence", "Synchronizing passes with consumer barriers", `MTL4RenderCommandEncoder`.
