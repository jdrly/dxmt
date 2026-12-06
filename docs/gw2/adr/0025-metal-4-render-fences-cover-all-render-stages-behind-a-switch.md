# Metal 4 render fences cover all render stages behind a switch

Decided 2026-12-06. Status: accepted (#384). Follows [ADR 0024](0024-the-serialize-switch-takes-parts.md) and [ADR 0007](0007-metal-4-changes-merge-with-their-switch-off.md).

## Context

In [ADR 0024](0024-the-serialize-switch-takes-parts.md) I split `DXMT_MTL4_SERIALIZE` into six parts so a tester on an M2 Max (macOS 26.6.2, 75 Hz) could bisect the Metal 4 hang and page faults of #353. Five sessions on 0.2.3-dev.4 (DXMT `da715463`) settled the cause:

1. `DXMT_DEPENDENCY_COMPRESSION=0`: froze at frame 4654 (about 62 s; a second tester on an M3 also froze at frame 465). Dependency compression is not the cause.
2. `DXMT_MTL4_SERIALIZE=barriers`: clean for about 100 minutes (594,415 commits, 0 device errors).
3. `DXMT_MTL4_SERIALIZE=exec`: clean for about 4 hours (0 device errors). Execution order alone stops the hang; cache visibility (`MTL4VisibilityOptionDevice`) is not the cause.
4. `DXMT_MTL4_SERIALIZE=relays`: froze at frame 2263 (about 30 s, PageFault and Hang). Empty blit relays are not the cause.
5. `DXMT_MTL4_SERIALIZE=stages`: clean and stable.

Widening Metal 4 render fence waits and updates from narrow stage masks (`WMTRenderStagePreRaster` or `WMTRenderStageFragment`) to all render stages (`Mtl4RenderEncoder::kAllStages`) stops the M2 hang by itself without queue barriers or commit serialization.

## Audit of Metal 4 render fence stage masks

Every Metal 4 render pass in DXMT acquires its encoder through `Mtl4Encoding::renderCommandEncoder` (`src/dxmt/dxmt_gw2_mtl4_encoding.cpp`), which returns `Mtl4RenderEncoder`. No code encodes `WMTRenderCommandWaitForFence` or `WMTRenderCommandUpdateFence` directly into a render command list (`cmd_head`); all render fence waits and updates call `Mtl4RenderEncoder::waitForFence` and `Mtl4RenderEncoder::updateFence`, which replay onto `[encoder waitForFence:beforeEncoderStages:(MTLStages)body->stages]` and `[encoder updateFence:afterEncoderStages:(MTLStages)body->stages]` in `src/winemetal/unix/mtl4.c`.

The four render encoder call sites in `src/dxmt/dxmt_context.cpp` (and the internal passes `DepthStencilBlitContext::copyFromBuffer` in `src/dxmt/dxmt_command.cpp:166`, opening its render pass at `:196`, and `ClearRTV` via `SimpleCommandContext::startRenderPass` in `src/dxmt/dxmt_context.cpp:2391`, which both create `EncoderType::Render`) emit narrow masks:

- **`EncoderType::Render` waits (`dxmt_context.cpp:1308-1312`).** `data->fence_wait.forEach(data->fence_wait_vertex, ...)` waits on each fence in `fence_wait_vertex` with `WMTRenderStagePreRaster` (`Vertex | Object | Mesh`, `0x19`) and each remaining fence in `fence_wait` with `WMTRenderStageFragment` (`0x02`).
- **`EncoderType::Render` updates (`dxmt_context.cpp:1404-1408`).** `data->fence_update_vertex.forEach(data->fence_update, ...)` updates each fence in `fence_update` (`id`) after `WMTRenderStageFragment` and each fence in `fence_update_vertex` (`encoder_id_vertex`) after `WMTRenderStagePreRaster`.
- **`EncoderType::Clear` (`dxmt_context.cpp:1710-1714`).** Empty render pass with `WMTLoadActionClear` and `WMTStoreActionStore`; waits and updates only on `WMTRenderStageFragment`.
- **`EncoderType::Resolve` (`dxmt_context.cpp:1746-1750`).** Empty render pass with `WMTLoadActionLoad` and `WMTStoreActionStoreAndMultisampleResolve`; waits and updates only on `WMTRenderStageFragment`.
- **`EncoderType::Present` on Metal 4 (`dxmt_context.cpp:1500-1512`, `dxmt_presenter.cpp:273-290`).** Full-screen draw (`vs_present_quad`, `fs_present_quad`); waits and updates only on `WMTRenderStageFragment` (with `DXMT_MTL4_PRESENT=mtl3` the Metal 3 present runs on its own command queue and uses `frame`/`shown` events, with `DXMT_MTL4_PRESENT_FENCES=1` relaying fences on a blit encoder at `MTLStageBlit`).

Non-render encoders are unaffected: `EncoderType::Compute` uses `MTLStageDispatch` (`mtl4.c:1128,1133`), `EncoderType::Blit` and fence relays use `MTLStageBlit` (`mtl4.c:1284,1289`), and `ResourceInitializer::encode` (`dxmt_resource_initializer.cpp:431`) runs on a Metal 3 command buffer with no fences.

Narrow `WMTRenderStagePreRaster` and `WMTRenderStageFragment` masks miss ordering on Metal 4 in four ways:

1. **Pre-raster wait deduplication drops `Fragment` and `Tile`.** In `ArgumentEncodingContext::endPass` (`dxmt_context.cpp:828-833`), the fragment stage (`id`) calls `collectAndSimplifyWaits` with `implicit_pre_raster_wait = true`, which absorbs every dependency already covered by `encoder_id_vertex` (`summary_[id - 1]` in `dxmt_deptrack.cpp:276-302,369-412`), including weak-window and checkpoint-chain waits. At encode time (`dxmt_context.cpp:1308-1312`), `FenceSet::forEach` also emits only `WMTRenderStagePreRaster` for any fence in both `fence_wait_vertex` and `fence_wait`. On Metal 4, waiting only before `Vertex | Object | Mesh` does not hold `Fragment` or `Tile`, so attachment loads, clears, tile work, or fragment reads can overlap the producing pass when pre-raster does not gate them.
2. **Fragment-only waits do not hold pre-raster stages, and index or indirect fetch stages are undocumented.** Any fence left in `fence_wait` alone waits only before `MTLStageFragment`, so on Metal 4 the GPU can run the pass's `Vertex`, `Object`, and `Mesh` stages while fragment waits. Separately, DXMT tracks index buffers (`dxmt_context.hpp:545`) and indirect draw arguments (`d3d11_context_impl.cpp:1677-1844`) under `PipelineStage::Vertex` (`fence_wait_vertex`, waiting before `WMTRenderStagePreRaster`), while Apple's Metal 4 `MTLStages` documentation names no dedicated stage bit for index fetch or indirect-argument reads; pre-raster waits cover those fetches only if `MTLStageVertex` includes them, whereas widening to `kAllStages` covers every render stage either way.
3. **`WMTRenderStageTile` (`MTLStageTile`, bit `0x04`) is absent from every mask.** Neither `WMTRenderStagePreRaster` nor `WMTRenderStageFragment` includes `WMTRenderStageTile`. DXMT dispatches tile shaders inside render passes through `TileBarrierContext::dispatch` (`dxmt_context.cpp:945`, `dxmt_command.cpp:398-415`), so tile work is omitted from every render fence mask. (Apple ties `MTLStageTile` to tile shaders rather than attachment load or store actions; whether attachment load, clear, store, or resolve ordering is affected by omitting `MTLStageTile` is a hypothesis rather than documented behaviour.)
4. **Split updates release fences before the whole pass completes.** Updating `encoder_id_vertex` after `WMTRenderStagePreRaster` releases that fence before fragment or tile work completes, while updating `id` (and `Clear`, `Resolve`, and Metal 4 `Present`) after `WMTRenderStageFragment` alone omits `PreRaster` and `Tile`.

`Mtl4RenderEncoder::kAllStages` (`WMTRenderStageVertex | WMTRenderStageFragment | WMTRenderStageTile | WMTRenderStageObject | WMTRenderStageMesh`, all five render stage bits in `MTLStages`) covers every render stage on both waits and updates.

## Decision

- **Dedicated production switch, off by default.** Add `DXMT_MTL4_RENDER_FENCE_ALL_STAGES` (`=1` only, off by default per [ADR 0007](0007-metal-4-changes-merge-with-their-switch-off.md), declared with `sw::Switch<bool>` in `src/dxmt/dxmt_gw2_metal4.cpp` per [ADR 0004](0004-switches-declared-by-their-module.md)). The startup line reports `0`, `1` on Metal 4, or `unused` off Metal 4. Device setup logs one info line when active on Metal 4, with no warning.
- **Widen inside `Mtl4RenderEncoder`, with no diagnostic overhead.** `Mtl4Queue::enableRenderFenceAllStages()` sets a flag on the queue (`render_fence_all_stages_`). `Mtl4Encoding::renderCommandEncoder` sets `Mtl4RenderEncoder::all_stages` from either `queue_.renderFenceAllStages()` or `DXMT_MTL4_SERIALIZE`'s `stages`, and sets `count_stages` only from `DXMT_MTL4_SERIALIZE`'s `stages`. When enabled through `DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1` alone, `Mtl4RenderEncoder::widen` returns `kAllStages` with no atomic counter increment and no `METAL4 serialize=` field.
- **No upstream file changes and no bridge changes.** All code lives in fork-owned `dxmt_gw2_*` files ([ADR 0012](0012-fork-code-stays-out-of-upstream-files-and-off-their-ends.md)).
- **Keep `DXMT_MTL4_SERIALIZE=stages` working.** Existing diagnostic sessions and tests using `DXMT_MTL4_SERIALIZE=stages` keep counting `METAL4 serialize=stages:<n>` until #353 closes and the diagnostic switch is removed.
- **Rollout.** The GW2 on Mac app enables `DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1` in `0.2.3-dev.8` for verification, and keeps it on in release `0.2.3` once verified. After the Mac test run and play confirmation, a follow-up change flips the default per [ADR 0007](0007-metal-4-changes-merge-with-their-switch-off.md) and [ADR 0010](0010-a-tested-switch-is-deleted-or-becomes-the-default.md).

## Consequences

- Off (the fork default until flipped), `Mtl4RenderEncoder::all_stages` stays false unless `DXMT_MTL4_SERIALIZE=stages` is set; existing behaviour is unchanged.
- On (`DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1`), every Metal 4 render, clear, resolve, and Metal 4 present pass waits on its fences before all five render stages and updates its fences after all five render stages. Encoding adds no extra bridge calls, packets, fences, barriers, or atomic counters.
- On the GPU, a render pass cannot overlap its vertex stage ahead of its own fragment-only fence wait, and a pass waiting on a prior pass's `encoder_id_vertex` fence waits for the prior pass's fragment and tile stages as well. The M2 Max bisect session with `DXMT_MTL4_SERIALIZE=stages` ran clean; `tests/gw2/serialize_test.mm` measures the GPU span and CPU encoding cost on 37 fenced render passes in two command buffers with and without the switch during the Mac run.
- `tests/gw2/switches_test.cpp` checks the switch grammar and startup line values; `tests/gw2/serialize_test.mm` checks both wait widening and update widening with `enableRenderFenceAllStages()` (verifying `METAL4` carries no `serialize=` field), checks `DXMT_MTL4_SERIALIZE=stages`, and benchmarks fenced render passes with and without the switch; `tests/gw2/presenter_layer_set_test.mm` checks the Metal 4 present colour pass with `enableRenderFenceAllStages()` and no `serialize=` field.

## Alternatives I rejected

- **Shipping `DXMT_MTL4_SERIALIZE=stages` in the app.** `DXMT_MTL4_SERIALIZE` is a diagnostic switch that logs a warning on every device, adds atomic increments on every render fence operation, emits a `METAL4 serialize=` field, and is slated for deletion when #353 closes.
- **Editing `dxmt_context.cpp` directly to pass `kAllStages`.** That would modify an upstream file (adding merge conflicts on upstream syncs, contrary to [ADR 0012](0012-fork-code-stays-out-of-upstream-files-and-off-their-ends.md)) and would also alter Metal 3, which does not hang.
- **Widening only `waitForFence` or only adding `WMTRenderStageTile`.** The bisect proved all-stage waits and updates (`stages`) clean on the M2 Max. Narrowing further without a deterministic reproducer risks reintroducing the hang on a subset of passes (for example split updates or attachment load/store overlap).
- **Enabling the switch by default immediately.** [ADR 0007](0007-metal-4-changes-merge-with-their-switch-off.md) requires Metal 4 changes to merge off by default until `tests/gw2/run.zsh metal` runs on a Mac with Metal 4 and play testing confirms it.

## Evidence

- #353, #384, and the 5-step M2 Max (macOS 26.6.2, 0.2.3-dev.4, DXMT `da715463`) and M3 bisect results recorded in #384.
- [ADR 0023](0023-a-switch-orders-every-metal-4-pass-after-the-one-before.md) and [ADR 0024](0024-the-serialize-switch-takes-parts.md).
- `src/dxmt/dxmt_context.cpp`, `src/dxmt/dxmt_deptrack.cpp`, `src/dxmt/dxmt_gw2_mtl4_encoding.{hpp,cpp}`, and `src/winemetal/unix/mtl4.c`.
