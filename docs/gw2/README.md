# The GW2 fork's switches and log lines

Everything the fork adds on top of upstream DXMT. A pull request that adds or changes a switch
or a log line updates this file in the same PR.

[SERIES.md](SERIES.md) sorts every commit of the fork into topics, with each topic's switches,
evidence and whether I keep it.

GW2 on Mac sets `DXMT_LOG_PATH` to its `work/logs`, so the lines below land in
`Gw2-64_d3d11.log` there. The file is rewritten each time the game creates its device.

Every line also goes to Wine's debug output (stderr), cut there into pieces of at most 900 bytes,
because Wine raises `0x80000005` (`STATUS_BUFFER_OVERFLOW`) for a line over its 1020-byte buffer
(#43). A continuation starts with the level prefix and `... `, and there a NUL byte is written as
`\0`; the log file keeps whole lines and their bytes.

## Switches

The Status column says where a switch stands, with the issue or note that says so. `default`: how my fork runs, at the Default column's value; the other value is the way back for a bisect. `experiment`: not decided; by default it stays at upstream's or the earlier behaviour, and my dev builds may turn it on. `diagnostic`: it measures, logs or pins something for a test run and changes nothing a player sees. `test`: it exists to answer one question and is meant to stay off. `settled`: the question is answered and the cell says how; a settled row is a removal ticket, and its code goes with it. A PR that adds a switch gives its row a status.

| Variable | Default | What it does | Off restores | Status |
|---|---|---|---|---|
| `DXMT_STATS` | on | The 2 s statistics lines (`STATS`, `STATS2`, `PACE`, `GPU`, the sections), `HITCH` lines, the startup line, and all their measuring (the fork's timers, the `nextDrawable` timer, the present-branch counts, the split-off command buffers' GPU timestamps) | none of it, and no measuring beyond upstream's frame statistics | `diagnostic`: on, the app's session report reads its lines |
| `DXMT_HITCH_MS` | 50 | A `HITCH` line for a Present-to-Present interval (game's render thread) at least this long; `0` turns them off | — | `diagnostic` |
| `DXMT_PRESENT_SPLIT` | on | Commit the frame's command buffer before `nextDrawable` and present from a new one | the present in the frame's last buffer | `default` |
| `DXMT_DISPLAY_SYNC` | on | A present with a sync interval uses `CAMetalLayer`'s vsync (`displaySyncEnabled`); a minimum duration only for intervals over one refresh, half a refresh short | DXMT's own pacing (minimum duration of exactly one refresh, display sync off) | `default` |
| `DXMT_PRESENT_DEADLINE` | one refresh | A present without a minimum duration goes out with `presentDrawable:atTime:` now + the deadline, so macOS can raise the GPU clock; `=<ms>` sets it. A value that isn't finite or is over 1000 ms (`inf`, `100000`) means one refresh, with one warning, since #314; a negative number or text that isn't a number means one refresh, as it always did | `=0`: a plain `presentDrawable:` | `default` |
| `DXMT_STENCIL_PFV` | off | `=1` keeps `PixelFormatView` (no lossless compression) on typeless depth-stencil targets with a stencil plane | unset or not `1`: my fork's behaviour since `007a574`, not upstream's. These targets get no `PixelFormatView`, so Metal compresses them losslessly. Upstream sets the flag on every typeless format, so `=1` is upstream's behaviour. #2's A/B of 2026-10-28 found the fire and smoke smudges the same either way | `default`: off is my fork's behaviour (#2), `=1` is upstream's |
| `DXMT_BG_FPS` | 30 | Present sleeps to this rate while another process's window is in the foreground | `=0`: no throttle | `default` |
| `DXMT_BG_FPS_MINIMIZED` | 10 | The same while GW2's window is minimized | `=0`: no throttle | `default` |
| `DXMT_DEPTH_PFV` | off | `=1` keeps `PixelFormatView` (no lossless compression) on typeless single-plane depth targets (`R32_TYPELESS`, `R16_TYPELESS` bound as depth), the part `DXMT_STENCIL_PFV` doesn't cover (#2) | unset or not `1`: my fork's behaviour since `9688571`, not upstream's. These targets get no `PixelFormatView`, so Metal compresses them losslessly, and `=1` is upstream's behaviour, as for `DXMT_STENCIL_PFV` above | `default`: off is my fork's behaviour (#2), `=1` is upstream's |
| `DXMT_BG_POLICY` | `focus` | What "in the background" means for `DXMT_BG_FPS`. `focus`: another process's window is in the foreground, or none is (pid 0, counted as another process). The process that owns the toplevel my swap chain draws into counts as mine (#422), so Steam's GPU process isn't throttled while Steam's window is in front. `occlusion`: GW2's window isn't visible on screen (`NSWindow.occlusionState` without `Visible`, read through the bridge at most 10 times a second) or is miniaturized (`DXMT_BG_FPS_MINIMIZED`), whoever has the focus, as d9mt does. A window drawn through another process's layer (#422) has no state to read and counts as visible. A minimized window (`IsIconic`) throttles under both | `focus` | `default` |
| `DXMT_PSO_BLEND_HASH` | on | The pipeline key's hash includes a fingerprint of the blend state (exactly what the key's equality compares: disabled fields left out, one render target without independent blend, else one per color attachment) and `RasterizationEnabled`; computed once per blend state object. The equality rejects keys whose fingerprints differ without reading both blend descriptions | `=0`: the upstream hash (no blend, no `RasterizationEnabled`) and equality | `default` |
| `DXMT_PSO_MRU` | on | Each context keeps its last 4 plain (VS/PS) pipelines with their keys and checks them, with the cache's own equality, before the device's pipeline cache (its lock, hash and bucket) | `=0`: every pipeline change looks up the cache | `default` |
| `DXMT_SKIP_SAME_STATE` | on | (#146) Setters that change nothing return before they invalidate the pipeline or emit a command: `IASetInputLayout` with the layout already bound (null included), `XXSetShader(NULL)` on a stage that has no shader (any stage, compute included; with class instances it still logs its error), a vertex buffer slot set again with the same buffer, stride and offset (no `bindVertexBufferOffset`), and `IASetIndexBuffer` with the same buffer, format and offset (no index buffer command). (#206) `XXSetShader` given the pointer the stage was last given, while the stage still holds the shader bound from it, returns before its `QueryInterface` (it returned after it before, so nothing else changes). The state, its references and the encode thread's bindings are what they were, so later draws bind the same. `IASetInputLayout` with another layout stores it without a `QueryInterface`. (#369) `OMSetBlendState` with the blend state, blend factor (bit for bit, null as 1, 1, 1, 1) and sample mask the context has, and `OMSetDepthStencilState` with its state and stencil reference, return before they mark their state, so the next draw emits no blend factor or depth-stencil command for them. The `PSO` line counts these calls either way (`samelayout`, `nullshader`, `sameshader`, `samevb`, `sameib`, `samefactor`, `samedss`) | `=0`: each of these calls invalidates, marks or emits as upstream, and `XXSetShader` runs its `QueryInterface` first | `default` (#146) |
| `DXMT_SKIP_SAME_SRV` | off | (#147) `=1`: `XXSetShaderResources` leaves a slot whose bound view is the incoming one and whose hazard bit is clear before it validates the view: no view load, no hazard check, no `bind()`. A clear bit means the bound view can't be an output (render target, depth-stencil, UAV or stream output), so validation would pass it at once; a view that can be an output is always validated. That holds only because the switch also sets the bit when a bound slot gets a view that can be an output where it held one that can't: upstream's `BindingSet::bind` sets the bit only when an empty slot is bound, so `ResolveSRVHazard` missed that slot when the texture was then bound as an output, and the view stayed bound until the game set it again (when `ValidateSRVHazard` unbound it). With the switch on, the output's bind unbinds it at once, as D3D11 specifies. Off by default because that changes what is bound in that case; the `PSO` line's `srv` field counts the case (its fifth number) either way. The sampler setters already compare the pointer first and only gain counters | off: the setters and the hazard bits as upstream | `experiment`: its counters are on, the skip waits for a visual check (#147) |
| `DXMT_SKIP_EMPTY_SLOTS` | on | (#203) `XXSetShaderResources` and `XXSetSamplers` of 1 to 64 slots first collect the non-null entries and the slots the range already holds, and visit only those, in ascending order. A null entry for a slot that holds nothing is never visited: the full walk only finds the slot empty there, and no counter moves. A visited slot runs the setter's code as before (hazard check, `bind()`, `unbind()`, the counters). A visit changes only its own slot, so the slots collected before the first visit are still the right ones when their turn comes. On by default because the binds, unbinds and bits come out the same, which `slot_walk_test.cpp` checks; GW2 sets 32 SRV and 16 sampler slots a call and fills a few. Wider calls take the full walk | `=0`: every slot of the call is visited, as upstream | `default` (#203) |
| `DXMT_CAP_LIMITER` | on | With display sync, a frame cap (`d3d11.preferredMaxFrameRate`) below the refresh rate that isn't a whole number of refreshes (50 fps on 60 Hz) is kept by a frame limiter on the render thread: Present sleeps to a fixed cadence before it takes the device lock, and the present goes out with display sync and the deadline. Whole numbers (30, 20 fps on 60 Hz) keep the minimum duration, half a refresh short, as before | the cap is dropped (`vsync_duration` 0: uncapped to the refresh rate) | `default` |
| `DXMT_REFRESH_REQUERY` | off | (#314) `=1` (exactly): when the game leaves exclusive fullscreen (`RestoreDisplayMode`), and when it enters a fullscreen mode of 0 Hz (`ChangeDisplayMode`), the swap chain reads the monitor's refresh rate again, as its constructor does, and logs the rate it got after leaving. Without it a 60 fps cap at sync interval 1 on a 120 Hz display counts as one frame per refresh after fullscreen, and the cap is dropped | unset: the rate is unknown after exclusive fullscreen and 60 Hz is assumed, and a 0 Hz mode is taken as it is | `experiment` (#314) |
| `DXMT_STEADY_SLEEP` | off | (#314) `=1` (exactly): the frame limiter (`DXMT_CAP_LIMITER`) and the background throttle keep their deadlines on `QueryPerformanceCounter` (`gw2::nowNs`, `src/dxmt/dxmt_gw2_cadence.hpp`) and sleep for what is left with `sleep_for`, in the same steps as before. This matters for the mingw-GCC build (0.1.x), whose `std::chrono::high_resolution_clock` is the wall clock: if that clock steps back by S seconds, a Present sleeps S seconds longer on the render thread | unset: deadlines on that clock with `sleep_until`, as before | `experiment` (#314) |
| `DXMT_COMPILE_DEMAND` | off | The compile service's `declared` policy (C2; see [COMPILE](#compile)). `=1` (exactly): a pipeline's shader variants are taken as its dependencies when it is submitted, and it waits for them unqueued instead of running and parking; a demand (the encode thread waiting in `GetPipeline`) moves the pipeline and its queued variants ahead of everything else, once each, and reaches what a demanded job parks on and dependencies submitted later; a speculative lane for warming (W2/W3) admits one job at a time and none while a demand waits, and a parked speculative job resumes through that admission again. Changes the order of compile jobs, not what is built. Parsed once per process | unset or anything but `1`: the `legacy` policy, the scheduler as before (C1) | `experiment` (#73); shader warming turns it on |
| `DXMT_WARM` | off | Shader warming W2/W3 (see [WARM](#warm)). `functions`: at device creation a lowest-priority thread reads the recipes #57 recorded (`recipes_1.db`, first-use order, bridge call 193) and queues a speculative job per recorded vertex and pixel variant that makes its MTLFunction from the AIR in the shader cache (never a translation). `all`: also a job per recipe that builds its pipeline from those functions through the pipeline builder (C3); with `DXMT_ELIDE_UNUSED_STENCIL=1` on Metal 4, it also warms the `stencil_pixel_format = Invalid` variant of recorded `Depth32Float_Stencil8` recipes (#418). Results go into shared tables keyed by stable key (C4) that the live variant and pipeline jobs consult when they are created (a done result completes them without a job) and when they run: each key is built once per process, whoever comes first; a live job that finds a warm job building its key waits for it (a demand promotes it). Speculative jobs run one at a time (more with `DXMT_WARM_JOBS`) and never while a demand waits. Turns on the declared compile policy (as `DXMT_COMPILE_DEMAND=1`). Pipelines are built with the device's `newRenderPipelineState` on both the Metal 3 and Metal 4 queue paths. Parsed once per process | unset, `off` or anything else: no thread, no tables, nothing read | `experiment`: the app's Shader warming setting sets `all`; judged in my normal play (#128) |
| `DXMT_WARM_MAX` | 16384 | With `DXMT_WARM`: recipes planned at most (so at most this many base pipelines and twice as many functions); the rest is counted as `capped`. #124 raised it from 2048 to 8192, and #418 raised it to 16384 for growing multi-session recipe counts and `gw2_no_stencil` variants | — | `experiment`: only with `DXMT_WARM` |
| `DXMT_COMPILE_WAIT_MS` | 2 | A `COMPILE frame=…` line for a frame whose encode-thread pipeline waits add up to at least this many ms (at most 5 lines a second); `0` turns them off. Needs `DXMT_STATS` | — | `diagnostic` |
| `DXMT_TIMESTAMP_MODE` | `estimate` | How a timestamp query `End` (and a timestamp-disjoint one) is taken. `estimate`: the open pass stays open and nothing is committed; the value is interpolated between the GPU start and end of the command buffer the query lands in, by its position among the chunk's encoders. It keeps the values monotonic and makes a disjoint query ready only after its chunk's timestamps are resolved; see [TIMESTAMP](#timestamp) | `exact` (or `0`): upstream, a pass split and a commit per timestamp, the value the buffer's GPU end | `default`: `estimate` (#26) |
| `DXMT_GETDATA_SKIP_FLUSH` | on | In `DXMT_TIMESTAMP_MODE=estimate`: a `GetData` without `DONOTFLUSH` that finds a timestamp or timestamp-disjoint query unresolved flushes only while the query's chunk is still the one being recorded. Once that chunk is committed, the query resolves without help (the GPU, then the finish thread), so the poll goes on as a `DONOTFLUSH` poll: no `Flush` and no `STATS stall`. The first poll of a query in the current chunk still flushes, which commits it, so a poll loop always ends. CMDS `getskip` counts the skipped flushes, `getflush` the ones left (see [CMDS](#cmds)). No effect in `exact` | `=0`: every unresolved poll without `DONOTFLUSH` flushes, as before #158 | `default` (#158) |
| `DXMT_MAP_FAST` | on | The Map/Unmap fast path for buffers (see [MAP](#map)): the immediate context maps a dynamic or default-usage buffer from fields the buffer sets at creation (no virtual lookup, no reference count), `Unmap` of a buffer returns at once, the end of a page renames under one lock, a buffer that uses up its page within one chunk gets pages twice as large (up to 64 KB, at least two suballocations each), and a default-usage buffer's renames (`UpdateSubresource` of the whole buffer) come from CPU-visible suballocated pages, so an update is a `memcpy` instead of a new Metal buffer written through a unix call. `UpdateSubresource` of such a buffer (a discard or no-overwrite update) is handled by the immediate context in one call under one device lock, without its own `Map` and `Unmap` (#145; until #287 `DXMT_UPDATE_ONE_CALL=0` could turn that off). `PACE`'s `map` times one fast-path call in 64 and scales it (#150, #390; non-fast-path `Map` and `Unmap`, including blocking staging maps, are timed every time and never scaled; `draw` and `dispatch` one in 16, `set` one in 64) | `=0`: upstream's Map, Unmap and renames, `map` timed on every call | `default` (#25) |
| `DXMT_RENAME_TRIM` | off | (#265) `=<age>`, in sequence ids (chunks): every 2 s, the `dxmt-rename-queues` thread gives back the allocations waiting in the rename queues of every live dynamic buffer and dynamic linear texture that the GPU finished with more than `<age>` ids ago. Per queue, from its front, until the first that is younger: an allocation goes when its `will_free_at` is at most the coherent id of the command queue the resource was last mapped through, and more than `<age>` ids behind it. A resource's current allocation is never touched, a chunk that used an allocation holds its own reference until it retires, and the thread frees the ones it took after dropping the list's lock and the resources' locks. The resources are listed with this switch on even with `DXMT_STATS=0`. Counted in `MAP`'s `swept` and `swept.mb` ([MAP](#map)). 600 is jakeliu's default, about 10 s at the 55 ids a second my sessions show. A queue in use hands out its oldest page first, so its spare pages don't get old and the sweep doesn't shrink it; it reaches queues that `Map` no longer touches. Read once per process. Port of jakeliu's idle sweep ([`bcc382f5`](https://github.com/jakeliu/dxmt/commit/bcc382f5b412b145fb71bc9928f4590325610e0e)), run on the walk's thread instead of the finish thread | unset or `=0`: the queues keep their allocations until the resource is destroyed; nothing is listed and no thread starts without `DXMT_STATS` | `experiment` (#265) |
| `DXMT_SKIP_REBIND` | on | A draw's pipeline bind is left out when its render encoder already has that pipeline bound (see [REBIND](#rebind)). Each encoder tracks the pipeline its own command list bound last; a new encoder starts with none, and any other pipeline bind in it (an internal pass's, the tile barrier's) clears it, so the first draw after those always binds. Only the bind is dropped: depth-stencil, rasterizer, blend color, viewports and scissors are separate commands, emitted as before | `=0`: every pipeline change binds, as upstream | `default` |
| `DXMT_RESIDENCY_SET` | on | One `MTLResidencySet` for the Metal device, attached to every DXMT command queue on it (macOS 15+; see [RESIDENCY](#residency)). Buffers and textures enter it when they are created and leave it when they are freed, which happens only after the last chunk that used them has retired; the set's changes are committed right before a command buffer commit, only when it changed. `makeResident` emits no `useResource` for them (`ENCODE useres` near 0). Left out, with `useResource` as before: heap-placed and shared (IOSurface) resources, CPU-placed memory (i386), DXMT's bare Metal buffers (dummy constant buffer, GS marshal). Drawables never enter it. Texture views and buffer views ride on their parent | `=0`: no set, a `useResource` per resource and encoder (upstream) | `default` |
| `DXMT_RELEASE_POOL` | on | (#269) A release through the bridge (`NSObject_release`, call 1) that frees its object drains an autorelease pool of its own around it. Apple's drivers autorelease their device whenever a buffer, texture or view is freed (the M1's `AGXG13GDevice`, the runner's `AppleParavirtDevice`), and GW2's render thread, its other threads, `dxmt-finish-thread` and `dxmt-rename-queues` have no pool, so each freed resource used to leave one entry on that thread's pool page until the thread exits. A release that only drops a reference (`retainCount` above 1, such as an indirect GS or tessellation draw's arguments buffer) pushes none, and neither does the release of an `NSAutoreleasePool`. `dxmt-finish-thread` also drains one around each chunk's retirement, which covers what a Metal 4 chunk's residency set frees when its allocations leave it. The unix side reads the switch from the process environment, once per process (as `DXMT_CACHE_DIR` is); the queue reads it at its creation, and the startup line shows that value | `=0`: a bare `release` and no pool on the finish thread, as upstream | `default` (#269) |
| `DXMT_UNRETAINED` | on | A chunk's command buffers (the frame's and the present split's) come from `commandBufferWithUnretainedReferences` (bridge call 154), so Metal retains nothing they use; DXMT holds it until the finish thread retires the chunk (see [LIFECHECK](#lifecheck)): the drawable, the presenter, events and MetalFX scalers are held in the retirement ledger until the chunk retires instead of being released after encoding, and device teardown waits for every committed chunk before the D3D11 device's pipeline, depth-stencil and sampler caches go. Since #316 the device waits for its committed chunks with `=0` too: the encode thread may otherwise still wait on a compile job in `GetPipeline` while the pipeline cache and its compile service go. Metal 4 plan phase 1 (#31), groundwork for the Metal 4 queue (#32). On by default since the lifetime check (20+ min of busy Lion's Arch with a map change and alt-tabs) found 0 early releases | `=0`: `[queue commandBuffer]`, as upstream | `default` |
| `DXMT_LIFETIME_CHECK` | off | **Diagnostic build only** (meson `-Dgw2_lifetime_check=true`; in any other build it is compiled out and `=1` is ignored with a warning). `=1`: as d9mt's `D9MT_LIFETIME_CHECK`. Every object a chunk's command buffers use is stamped with the chunk's sequence on the encode thread; releasing DXMT's last reference to one before the GPU completed that chunk logs a `LIFETIME` line (once per object type) and counts in [LIFECHECK](#lifecheck). Works with `DXMT_UNRETAINED` on or off (it checks DXMT's own bookkeeping, not Metal's retains). It also turns on the ledger's holds and the Metal 3 drain's teardown waits that `DXMT_UNRETAINED=1` uses. Costs a lock and a hash lookup per stamp, retain and release: for test runs only | `=0`: no stamps, no counting; a normal build has no code for them at all | `diagnostic`: a diagnostic build only |
| `DXMT_METAL4` | on | Metal 4 for this process's devices (Metal 4 plan phase 2, #32; see [Metal 4](#metal-4)): an `MTL4CommandQueue` with a pool of `MTL4CommandAllocator`s (one per chunk slot with `DXMT_MTL4_ALLOCATOR_POOL=0`) and one residency set per chunk slot, Metal 4 command buffers with commit feedback, today's packets replayed on Metal 4 encoders through argument tables, and present through `waitForDrawable`/`signalDrawable` and the drawable's own present (the same deadline, minimum-duration and present-split behaviour). Decided once per process at the first command queue. Stays on Metal 3, with a warning, on a device without Metal 4 (macOS before 26, or not `MTLGPUFamilyMetal4`), without the residency set (`DXMT_RESIDENCY_SET`), without `DXMT_UNRETAINED=1`, or with `DXMT_METALFX_SPATIAL_SWAPCHAIN=1`. **On by default since 2026-11-04** (#32's follow-up), after my 10-minute in-game session on it: no device errors, no missed resources, no visual problems | `=0`: Metal 3, exactly as before; no bridge call, no log line | `default` (#54) |
| `DXMT_MTL4_ALLOCATOR_POOL` | on | (#204) On unless exactly `0`; the default since #301, after a 2.6-hour session with it on showed `METAL4 allocators=4` and `errors` and `slow` at 0. Until then it was on only for exactly `1`, so unset and any text but `0` and `1` changed meaning. A Metal 4 queue's chunk slots have no command allocator of their own. A chunk takes one from the queue's pool at its first command buffer (all its command buffers use it, as before) and gives it back when it retires, after the finish thread reset it (every command buffer that took memory from it has completed by then). The pool makes an allocator only when none is idle and keeps at most 8 idle: one given back beyond that is released. A reset keeps an allocator's memory, so with one allocator per slot every slot the ring went through holds the largest chunk's command memory (`allocmb`, up to 14.3 MB measured), 32 slots by default, while the ring holds 1.6 chunks on average. The pool holds as many allocators as chunks were in flight at once, plus up to 8 idle. `METAL4 allocators` and `allocheld` show what is alive (with or without it). Read once per command queue; the queue's `Metal 4: on` line says which policy it has. The ring and the residency sets per slot are unchanged | `=0`: one allocator per chunk slot, made with the queue, as before #204 | `default` (#204) |
| `DXMT_FLIGHT` | off | (#262) Exactly `1` at first queue creation keeps a [flight recorder](#flight-recorder) on both queues. It also enables the Metal 4 chunk run line without turning on device removal | Unset or any other value records nothing and writes no flight file | `diagnostic` (#262) |
| `DXMT_MTL4_DEVICE_LOSS` | off | (#374) Exactly `1` at queue creation on Metal 4 watches completion and stops submission on device loss. See [Device loss](#device-loss) for the timeouts, quarantine and log fields | Unset or any other value keeps the blocking waits (polled with `DXMT_FLIGHT=1`), error reports, shown repair and command buffer reuse. Metal 3 devices always keep their existing path | `experiment` (#374) |
| `DXMT_MTL4_DEVICE_RESIDENCY` | on | (#153) On unless exactly `0`; the default since #301, after a 2.6-hour session with it on showed `METAL4 missed`, `unsupported` and `errors` at 0. Until then it was on only for exactly `1`, so unset and any text but `0` and `1` changed meaning. On Metal 4, what the device's residency set holds stays out of each chunk's own set: d3d11's graphics and compute pipelines enter the device's set when they are built (and leave it when the device destroys them, after its last chunk retired), the argument-buffer ring's blocks when the ring makes them (and leave when it frees them), and the packets that name what the set holds say so (`WMT_CMD_RESIDENT`: pipeline binds, argument-buffer binds, indexed draws, which also carry the index buffer's address and length so the replay doesn't ask Metal; the bytes arena and a pass's attachments through the binding state). The chunk's set is committed, used and emptied only when it has allocations (bridge call `MTLResidencySet_allocationCount`, manifest line 201). It adds no residency set to the queue: the queue keeps only the device's set (with #184's layer sets on the present passes' command buffers, not the queue), however many swap chains a program makes. Still added per chunk: `UseResource`, unmarked blit operands, the visibility buffer, set textures, internal pipelines (clears, the present pass, GS/TS emulation) and whatever the device's set leaves out. `METAL4 resadds` counts them. A hole here (an allocation marked but in no set) is a GPU read of memory nobody keeps resident; see [Metal 4](#metal-4) for what Metal's validation does and doesn't catch. Read once per process | `=0`: every allocation a packet names goes into the chunk's set, and the set is committed, used and emptied with every command buffer, as before | `default` (#153) |
| `DXMT_MTL4_BLIT_RESIDENT_SKIP` | off | (#377, #418) Exactly `1`, read once per process on Metal 4 with device residency enabled. I mark each copy operand whose allocation the device set holds, including `StagingResource` buffers and Metal 4 staging/copy-temp ring allocator blocks. A view uses its parent's claim and a linear texture enters the set with its buffer. The replay skips the marked adds, including mipmap generation for a resident texture, and still audits the roots. Unknown or non-resident operands stay in the chunk set. The barriers between copies stay in place | Unset, anything except `1`, or `DXMT_MTL4_DEVICE_RESIDENCY=0` keeps all blit adds | `experiment` (#377) |
| `DXMT_MTL4_PRESENT` | `mtl4` | (#227) `mtl4` is my fork's default and what 0.1.x runs. The GW2 on Mac app sets `mtl3` for the arm64 engine on Metal 4, where a moving pointer makes the native order lose a refresh (#223). `mtl3` (exactly): a device on Metal 4 presents the way Metal 3 does, and keeps everything else on Metal 4. The frame's work stays on the Metal 4 queue. The present pass, the drawable's wait and the present call go into a command buffer of the command queue's `MTLCommandQueue` (`Presenter::encodeCommands`, `presentDrawable:atTime:` and the other two branches), so Metal waits for the drawable and calls its present when it schedules the buffer. Two shared events order the queues: the Metal 4 queue signals `frame` after the frame's commits and the Metal 3 buffer waits for it; the Metal 3 buffer signals `shown` after the pass and the Metal 4 queue waits for it before its first commit that writes the back buffer (`DXMT_MTL4_SHOWN_WAIT`, #271; with `=next`, before its next commit), so the next frame can't write the back buffer under the pass. The pass's fences aren't encoded (they belong to the Metal 4 queue; `DXMT_MTL4_PRESENT_FENCES=1` puts them on it, #353) and the layer's residency set isn't named (Metal 3 keeps the drawable resident). The Metal 3 buffer is the chunk's last commit record: the finish thread waits for it before the chunk retires, and the `GPU` line and `PRESENT aftergpu` read it as on Metal 3. With it the frame's work is committed before `nextDrawable` even with `DXMT_PRESENT_SPLIT=0`. A failed Metal 3 buffer counts in `METAL4 errors`, gets its `Device error` line, and the CPU signals `shown` in its place so the Metal 4 queue goes on. Logs `Metal 4: present through a Metal 3 command buffer (DXMT_MTL4_PRESENT=mtl3)` once per device; `METAL4 present` says which present is in use. Read once per process | unset, `mtl4` or anything else: the Metal 4 present (`waitForDrawable`, `signalDrawable`, the drawable's present from the encode thread), as before; no event, no new bridge call, no new line | `default`: `mtl4`, which 0.1.x runs; the app sets `mtl3` for the arm64 engine (#227) |
| `DXMT_MTL4_PRESENT_FENCES` | off | (#353, ADR 0018) `=1` (exactly), with `DXMT_MTL4_PRESENT=mtl3` on Metal 4: the present's fence waits and its fence update go to the Metal 4 queue, in an empty encoder of their own at the end of the frame's commit (ahead of the present split), where the Metal 3 present pass encodes none. A present is an encoder of the fence chain (`ArgumentEncodingContext::present`): it gets an ID and a fence, and it can be a checkpoint. Without its fences on the queue, a Metal 4 wait on its slot waits for that slot's update 256 IDs earlier, and the waits simplification dropped through it order nothing: the checkpoint whose window covers it (64 to 127 IDs later) and, when it is a checkpoint itself, every encoder up to the next one, can run while the passes the present waited for still run. With `DXMT_MTL4_SHOWN_WAIT=write` the next frame's work before its first back-buffer write waits for no event that would cover it either. `tests/gw2/dependency_compression_test.cpp` shows the misses against its fence oracle and none with the switch. The encoder's fence says that what the present waited for has finished, not that the pass ran: the back buffer's writers still wait for `shown`. Logs `Metal 4: a present's fence waits and update go to the Metal 4 queue, in an encoder of their own before the frame's commit (DXMT_MTL4_PRESENT_FENCES=1)` once per device. Read once per process. The startup line shows `unused` for `1` without `mtl3` on Metal 4 | unset, or anything but `1`: no fence-only encoder; the present's fences don't reach the Metal 4 queue, as before | `experiment` (#353): off in my fork, on in my dev builds for the aerodrome A/B |
| `DXMT_ELIDE_UNUSED_STENCIL` | off | (#414, #418) Exactly `1` lets the Metal 4 D3D11 immediate context omit stencil on D32FS8 passes (including MSAA, color resolves, and mismatched RTV/DSV sizes) whose draws do not use stencil (`!(used & kStencilPlane)`), patching no-op `StencilEnable=TRUE` states to stencil-disabled depth-stencil state. Read once per process. I keep both planes for a stencil export, a folded stencil clear, a DSV read through an SRV or an unsupported pipeline. Depth-only variants are cached atomically per base pipeline, recorded in `DXMT_PSO_RECORD`, warmed by `DXMT_WARM=all`, and requested in the background with fallback to the original pass if any variant is unavailable. | Unset or anything except `1` leaves stencil attached on depth-only passes. `DXMT_ELIDE_UNUSED_DS` still controls full omission and discards before proven clears independently. Metal 3 stays unchanged. | `experiment` (#414) |
| `DXMT_ELIDE_UNUSED_DS` | off | (#412, #418) Exactly `1` enables unused depth/stencil elision on the Metal 4 D3D11 immediate context. Read once per process. After pass merging, a colour pass (including MSAA, color resolves, and mismatched RTV/DSV sizes) with neither plane used and no DSV clear can omit the DSV and bind atomically cached matching pipelines with invalid depth/stencil formats. An unused plane kept attached can skip load and store when `checkEncoderRelation` proves a later clear in the chunk overwrites that whole view (preserving read-only DSV `WMTStoreActionDontCare` across unrelated intervening encoders). | Unset or anything except `1` keeps the original attachments, pipeline keys and actions. Metal 3 stays unchanged. | `experiment` (#412) |
| `DXMT_MTL4_RENDER_FENCE_ALL_STAGES` | off | (#384, ADR 0025) `=1` (exactly), on Metal 4: every render pass (render, clear, resolve, Metal 4 present) waits on each fence before all render stages and updates each fence after all render stages (`Mtl4RenderEncoder::kAllStages`: vertex, fragment, tile, object, mesh) instead of narrow `PreRaster` or `Fragment` masks. The 5-step bisect on the M2 Max showed `DXMT_MTL4_SERIALIZE=stages` alone stops #353's Metal 4 hang and page faults. Widens stage masks inside `Mtl4RenderEncoder` with no diagnostic warning and no `METAL4 serialize` counter (unlike `DXMT_MTL4_SERIALIZE=stages`, which stays working as a diagnostic). Logs `Metal 4: render passes wait on fences before all render stages and update them after all render stages (DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1)` once per device. Read once per process. The startup line shows `unused` for `1` off Metal 4 | unset, or anything but `1`: narrow `PreRaster` and `Fragment` render fence stage masks as upstream (unless `DXMT_MTL4_SERIALIZE=stages` is set) | `experiment` (#384): off in my fork (ADR 0007); the app enables it in 0.2.3-dev.8 for verification and keeps it on in 0.2.3 once verified |
| `DXMT_MTL4_RESIDENCY_AUDIT` | off | (#375) `=1` (exactly), on Metal 4: every commit checks what its command buffer uses against what Metal holds resident for it, in the player's own session (#353's page faults, which nobody can reproduce on demand and Metal's validation layer can't reach). The replays note every allocation their packets and render passes name, as the residency sets see it (a view's parent, a buffer-backed texture's buffer, a heap), also what they leave to another set; with the audit on, a texture or buffer the device's set holds and an argument buffer points at gets a `UseResource` packet flagged `WMT_CMD_RESIDENT` that the replay only notes. Before the queue commit one bridge call (`MTL4Audit_check`) asks Metal which of the sets the command buffer sees (the device's, the chunk's if it uses it, a set it uses directly) holds each one. Device-set adds and removes and DXMT's frees (`BufferAllocation::free`, `TextureAllocation::free`, the staging and copy-temp rings' blocks) are kept per Metal handle, with the frame and the last commit that used it. A remove while a commit that left the allocation to the device's set hasn't completed, a free while any commit that used it hasn't, a rename queue's allocation (dynamic buffers and textures, staging resources), a `Map` fast path page or an allocation ring's block handed out again while a commit that used it hasn't, or between an encoder that uses it and its commit (`reuse`), and a command allocator reset while one of its chunk's command buffers hasn't completed (the split-off ones too) or a chunk begun on one not reset since, are violations too. The first 20 log an `AUDIT:` line, the [AUDIT](#audit) section counts them. On the rented M1 (`residency_audit_test`, about 2,400 allocations a command buffer) it adds 1.0 to 1.5 ms to the replays (the notes and the audit's `UseResource` packets) and 1.6 to 1.9 ms to the commit, on the encode thread. Turned on with a `compatdb.local` line; the app sets nothing. Logs `Metal 4: residency audit on (DXMT_MTL4_RESIDENCY_AUDIT=1): …` once per device. Read once per process | unset, or anything but `1`: no audit object, no log for the replays, the hooks one relaxed load each | `diagnostic` (#375) |
| `DXMT_MTL4_SERIALIZE` | off | (#382, #384, ADRs 0023 and 0024) On Metal 4, orders the classes of work it names, each a part: `barriers` (every encoder `Mtl4Encoding` begins, render, compute and blit on a compute encoder, gets a queue barrier first, from all stages to all stages with device visibility: `barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll`, the existing bridge call `MTL4CommandEncoder_barrier`); `exec` (the same barrier without the cache flush, `MTL4VisibilityOptionNone`; `barriers` wins if both are named); `split` (every command buffer, the split-off ones and each chunk's first, waits at the queue for the one committed before it: the queue signals an event of its own at each commit's value after it and waits for the previous value before it); `present` (with `DXMT_MTL4_PRESENT=mtl3`, the next frame's Metal 4 work waits for each Metal 3 present's `shown` right after it, as `DXMT_MTL4_SHOWN_WAIT=next` does, whatever `DXMT_MTL4_SHOWN_WAIT` says; each frame then waits for the present's drawable, as before #332; the present's buffer already waits for the frame's work, `frame`); `relays` (a blit encoder that updates a fence before any blit command of its own, the present's relay with `DXMT_MTL4_PRESENT_FENCES=1`, MetalFX's begin and end, the passes the Metal 4 path skips, copies 4 bytes between two words of its own first, in a buffer of its chunk's ring slot that the slot reuses only after the chunk retired, so the update has blit work behind its waits); `stages` (a render pass waits on each fence before all its stages and updates each after all of them, where DXMT asks for pre-raster or fragment as the trackers filed the access; clear and resolve passes too). `1` is `barriers,split,present`, #382's switch. The value is `1` or the part names, comma-separated, exactly, in any order. Metal 4 has no hazard tracking, and DXMT orders passes with its own fences and barriers; #382's `1` made the tester's M2 hang go away, and the parts let a session per class say which one it needs (the plan is in #384's pull request). On the rented M1 (`serialize_test`) a chunk of 46 independent compute encoders in two command buffers took about 0.5 ms more GPU time with `1` (2.7 ms without), and 1.0 to 1.5 ms more with `barriers` alone or `exec` alone (3.0 to 4.9 ms without, a busy shared machine), and up to 20 µs more to encode. Turned on with a `compatdb.local` line; the app sets nothing. Logs `Metal 4: <what each part does> (DXMT_MTL4_SERIALIZE=<parts>, a diagnostic)` once per device; if Metal gives no event for `split`, the device runs without that part, keeps the others and logs an error; a value that doesn't parse logs an error and orders nothing. [METAL4](#metal4)'s `serialize` field counts what each part adds. Read once per process | unset, empty, `0`, or a value that doesn't parse: no event, no copy, no barrier, no wait; the encoders and the commit test the queue's parts | `diagnostic` (#382) |
| `DXMT_MTL4_SHOWN_WAIT` | `write` | (#271) The default since #332 (ADR 0017): with it, dev.18 and dev.20 held 60 in combat where dev.17 dipped. Until then only exactly `write` turned it on, so unset, empty and any text but `write` and `next` changed meaning. With `DXMT_MTL4_PRESENT=mtl3` on Metal 4, the Metal 4 queue waits for a present's `shown` only before the next encoder that writes the texture the present read (the back buffer), not right after the present. The Metal 3 present buffer waits on the GPU for its drawable, which on 0.2 comes back a refresh late (`PRESENT drawwait` 16.3 ms), so with the wait right after the present the next frame's GPU work waited for the drawable too and each frame's work had one refresh; with `write` the work before its first write to the back buffer runs while the pass waits. A write is found where the encoders track every texture they use: both texture overloads of `ArgumentEncodingContext::access` flag the encoder when it names the presented texture with `ResourceAccess::Write`, whatever the command (render target, clear, UAV clear, CopyResource, CopySubresourceRegion, UpdateSubresource, a compute or pixel UAV, a resolve, a MetalFX output; Map can't write the back buffer, which is `D3D11_USAGE_DEFAULT`). The optimizer's merges hand the flag on. One texture at a time: a present that reads another texture than the present before it (a second swap chain, a resize) waits right after it, as before, and a present that finds no Metal 3 command buffer (it presents the Metal 4 way) places a deferred wait at once. Logs `Metal 4: the next frame waits for a Metal 3 present only before it writes the presented texture (DXMT_MTL4_SHOWN_WAIT=write)` once per device; `METAL4 shown` counts it. Read once per process. Without `DXMT_MTL4_PRESENT=mtl3` on Metal 4 it does nothing, and the startup line shows `unused`: since #332 that is what 0.1.x's line shows, where it showed `next` | `next` (exactly): the wait right after the present, as before #332; no flag is set and no line or field is added | `default`: `write`, which acts only with `mtl3`, and only the app's 0.2 sets that (#332) |
| `DXMT_MTL4_TIMESTAMP_REUSE` | on | (#154) On unless exactly `0`; the default since #301, after a 2.6-hour session with it on showed `METAL4 buffers=2`, `errors` at 0 and `STATS stall=0`. Until then it was on only for exactly `1`, so unset and any text but `0` and `1` changed meaning. On Metal 4, a chunk's timestamp queries read its last command buffer: after a present, the present pass's, so queries after the present read its times (exact: its GPU end; estimate: the end of its span). The chunk opens a command buffer for its queries only when it has none, or when a queue-level wait (`ID3D11Fence` or the context's barrier) came after its last one, so the queries read a time after the wait. Until #154 a chunk whose last buffer was already committed (the present's, in every GW2 frame, which always has queries pending) began an empty one for them, which the chunk's completion signal committed: three commits a frame. `METAL4 commits` and `buffers` show the difference. Read once per process | `=0`: that empty command buffer after the present, as before #154 | `default` (#154) |
| `DXMT_SUBSAMPLE_METALFX` | off | GW2's Render Sampling: Subsample pass with MetalFX (#56; see [SUBSAMPLE](#subsample)). `log`: capture only, every candidate draw's shape is logged once and nothing changes. `1`: an accepted pass (the full-screen draw that samples the low-resolution 3D scene into a target of the swapchain's size) samples a MetalFX spatial upscale of its source instead, on Metal 3 (`MTLFXSpatialScaler`) and Metal 4 (`MTL4FXSpatialScaler`, bridge calls 190–192); the game's pixel shader still runs, and the UI drawn after it is untouched. Anything that doesn't match runs unchanged | unset or `=0`: no detection, no counting, no bridge call | `experiment`: the app's MetalFX setting sets it; needs an in-game capture of the pass (#56) |
| `DXMT_SUBSAMPLE_METALFX_PS` | unset | With `DXMT_SUBSAMPLE_METALFX`: only a pass whose pixel shader's SHA-1 (as the candidate line prints it) starts with this hex prefix is accepted (`no(pin)` otherwise) | any pixel shader that passes the other checks | `diagnostic`: pins one shader for a capture |
| `DXMT_PSO_RECORD` | on | Shader warming W1 (#57; see [RECORD](#record)): records, durably, what each pipeline was built from, so later stages (W2/W3) can prepare shaders and pipelines before GW2 asks for them. Into `$(getconf DARWIN_USER_CACHE_DIR)dxmt/<exe>/recipes_1.db` (its own sqlite file, through the bridge's cache writer): each shader's DXBC by its SHA-1, each variant's translation inputs (VS, PS, plain) by shader SHA-1, variant digest and Metal target, and each plain graphics pipeline's recipe by the SHA-1 of an explicit serialization of the target, the vertex/pixel identities and every field of the descriptor Metal gets. Once per key and process. The callers never wait on the recorder: a fixed lock-free table of key fingerprints (2 MB) and a bounded lock-free queue (16,384 records or 128 MB), then counted drops. One lowest-priority writer thread skips rows the file already has and stops at a 256 MB file, or after 8 failed writes in a row; it never calls the logger (Present logs its lines). Changes nothing that is built or drawn | `=0`: no recording, no thread, no database opened | `default` (#57) |
| `DXMT_RETIRE_RECOVERY` | on | A refused retirement (#113; never expected, a bug) recovers instead of holding every later chunk until teardown. The retirement ledger then retires by sequence with the completion the refused token proves: the finish thread waits for every chunk in order, so a token of the queue's submission for chunk `S` means every chunk up to `S` completed, and their holds go in sequence order (the ring resumes at `S + 1`); an empty or another queue's token proves nothing, and the next chunk's token recovers. A refused hold goes once the last chunk that may use it completed (its own chunk while unretired; for a retired sequence, every chunk the ring may still have in flight), not at teardown. A refused submission retirement retires the chunk the submission last waited for. One error line per failure (see *Other log lines*); the normal path is unchanged | `0`: refused holds and retirements are kept until the queue goes, as before | `default` (#113) |
| `DXMT_DRAIN_SPLITS` | off | (#316) `=1` (exactly): at teardown on Metal 3, when the drain waits at all (the residency set, `DXMT_UNRETAINED=1` or the lifetime check), it also waits for the split-off command buffers the retirement ledger still holds (the present split's, of chunks committed and not retired), before each chunk's last command buffer. Metal runs a queue's buffers in commit order but doesn't promise they complete in that order, so a split buffer can still run when its chunk's last one completed, and the teardown would then free what it uses. One info line when it had to wait (see *Other log lines*). Not the splits a refused hold kept aside (a logged error, #113). Read at each command queue's creation. Off by default until it has run in my Metal 3 sessions; a valid program can see it as a slower exit | off: the drain waits for each chunk's last command buffer only, as before | `experiment` (#316) |
| `DXMT_WARM_JOBS` | 1 | (#159) With `DXMT_WARM`: speculative jobs the compile service runs at once while the warm builds are slow, 1 to 8. Slow is how a cold Metal cache shows: the moving average (1/8) of the completed speculative runs' time is 1 ms or more (a warm cache builds a pipeline in 0.03–0.12 ms, a cold one in 6–17 ms). Below that, and before the first speculative job completes, one at a time; never while a demand waits; a demanded speculative job runs at once, as before. Above 1 the service starts this many workers plus one, so speculative jobs never hold every worker, and reads the clock around each speculative run. Whether more than one is worth having is the cold-cache benchmark's to decide (`tests/gw2/stagecache_bench.m`). Parsed once per process | `1`, unset or anything outside 1–8: one at a time, today's rule, no clock read | `experiment` (#159) |
| `DXMT_PSO_RECORD_USE` | on | (#124) With `DXMT_PSO_RECORD`: the recipes' use data, as d9mt's state cache keeps it. One row per recipe ever used, `U` + the recipe's SHA-1 → schema, lastSession, sessionsUsed, firstUseMs (u32 each), rewritten in place; and a session counter, `Ssession` → schema, the last session's number. When it opens the file, the writer reads both (bridge call 193), takes the counter + 1 as this session's number and writes it back. A newer session always has a larger number; no clock is involved. It then merges each recipe this session used (built when its recipe is recorded, or taken from warming's shared results through `warmPipelineHit`) into its row, once per recipe and session. Bounded by the number of recipes; about 3,000–5,000 merges a session on the writer thread (`RECORD uses=`). Warming's plan ranks by them | `=0`: no new use data. Warming still ranks by the use rows already in the file, and plans by rowid when there are none | `default` (#124) |
| `DXMT_DEPENDENCY_COMPRESSION` | off | `=1` (exactly), Metal 4 only (#132, after GameSir `3170d0349a`; see [DEPS](#deps)): encoder fences follow a **checkpoint chain** instead of the per-encoder weak window. About every 64 encoder IDs one encoder (the checkpoint) waits on every encoder from the previous checkpoint's coverage to 64 IDs back, and on the previous checkpoint; every other encoder depends on the latest checkpoint (simplification usually removes that wait). So when an encoder runs, everything 127+ IDs back has finished, and the trackers keep direct dependencies up to 127 IDs back (legacy: 63). The trackers stay bounded, so the dropped dependencies need this cover (GameSir instead tracks every reader and writer by explicit ID). It also records a pass's fragment read of something the same pass wrote at pre-raster, which the legacy trackers forget. Read once per device; on Metal 3 the startup line says `unsupported` and the legacy policy stays. Encoder merging (the flush-time relation scan) is unchanged | the legacy weak window (each encoder waits on the encoders 64-127 IDs back that simplification can't reach) | `experiment`: off in my fork, the app sets it in every build (#133) |
| `DXMT_CACHE_DIR` | unset | (#134) An absolute unix path that replaces `$(getconf DARWIN_USER_CACHE_DIR)` as the base of DXMT's caches, so each setup of the game on one Mac (the GW2 on Mac app's bottle, a development bottle) keeps its own: the AIR cache `<base>/dxmt/<exe>/shaders_*.db`, the recipes `<base>/dxmt/<exe>/recipes_1.db`, and Metal's `<base>/dxmt/<exe>/com.apple.metal` (when Metal takes it). The `dxmt/` level stays, so the layout under the base is unchanged. Read by the bridge's unix side on each cache open (`dxmt_cache_base`, `src/winemetal/unix/cache_dir.h`). Neither the paths nor the file names depend on the airconv build: only the AIR cache's table does, `cache_<AIRCONV_VERSION>_<AIRCONV_SALT>` (#424, see [Native tests](#native-tests)); an absolute `DXMT_SHADER_CACHE_PATH` still wins for its cache. Empty or relative: ignored, with one warning (`Caches:` lines). A value longer than `PATH_MAX` makes the opens fail. The startup line shows the base in effect, `ignored` or `default` | unset: `$(getconf DARWIN_USER_CACHE_DIR)`, byte for byte | `default`: unset in my fork, the app sets it (#134) |
| `DXMT_DEFERRED_DESTROY` | on | (#424, athei `bbf9ddf`) On unless exactly `0`. A buffer or texture that nothing holds any more is destroyed when the immediate context next commits (a `Flush` with or without work, a `Present`, a wait), as Direct3D 11 documents for `Flush`, so a call the game makes on it after its last `Release` finds it whole. Only the D3D11 object waits: its `Buffer` or `Texture`, their allocations and their residency are counted by the chunks that use them, as before. The objects then go on the thread that commits instead of the one that released, so a burst of releases on a loading thread costs the render thread its destruction; that cost isn't measured. The device destroys what is left before its own teardown, and a resource released after that, or after a device loss, goes at once. Read when a D3D11 device is created | every resource goes at its last reference, on the releasing thread | `default` |
| `DXMT_PIN_MODULE` | on | (#137) A DLL of DXMT (`d3d11.dll` for GW2) pins itself for the process (`GetModuleHandleExW`, `GET_MODULE_HANDLE_EX_FLAG_PIN`) just before it starts its first thread (`dxmt::ThreadFn`). Its threads run its own code and some never end (the recipe writer), so a `FreeLibrary` that unmapped it crashed them (GW2 at exit: the recipe writer returned from its `Sleep` into freed code). Pinned, `FreeLibrary` only drops a reference: the module and its threads stay until the process exits, and its static destructors run at process exit instead. Read once per DLL | `FreeLibrary` can unload the module while its threads run (upstream) | `default` (#137) |
| `DXMT_VIEW_KEY_ARRAY_BIT` | on | (#155) For every texture a shader reads, the encode thread checks whether the bound view's type is an array type, as the shader wants it. A texture view's key carries the answer in one bit (taken from the view index, which keeps 27 bits: 134,217,728 views per texture, and creating one more ends the process with an error line), set from the view's type wherever a key is built, so a match returns without the texture's lock. A mismatch still reads the view's descriptor under the lock and binds the array or non-array view of it, as before. Read once per process | `=0`: every check takes the texture's lock and reads the view's descriptor (upstream); the key keeps the bit | `default` (#155) |
| `DXMT_LAYER_PROPS_POLL_MS` | 250 | (#156) How often Present asks the bridge for the layer's screen values (`WMTQueryDisplaySettingForLayer`: the display setting's version, colour space and HDR metadata, and the screen's two EDR values), in ms. Between asks the last answer stands; a resize (`ResizeBuffers`) asks again at the next Present. The call walks the layer's view, window and screen and builds the screen's device description, about 28 µs under Rosetta, under the device mutex. A display, colour space or EDR change reaches the present pass within one interval | `=0`: every Present asks, as before | `default` (#156) |
| `DXMT_PRESENT_SKIP_NIL` | off | (#324) `=1` (exactly): a present whose layer gave no drawable (`nextDrawable` returned nil: its one-second timeout, or a drawable size of zero) is skipped. The presenter encodes no pass, and nothing is waited for, signalled or presented: on Metal 4 no `waitForDrawable:` or `signalDrawable:`, no present call on either path, and no presented handler (`PRESENT` has no record for it). The pass's fences still pass, through an empty blit encoder; with `DXMT_MTL4_PRESENT=mtl3` the Metal 3 buffer has no pass and no present but still signals `shown`, with the same `DXMT_MTL4_SHOWN_WAIT` bookkeeping as a present. The first nil drawable of a process logs one warning, and `PRESENT nodrawable` counts them with the switch on or off. Off by default until it has run in my sessions | unset, or anything but `1`: the nil drawable goes to Metal as before (upstream's behaviour on Metal 3) | `experiment` (#324) |
| `DXMT_LAYER_ALPHA` | off | (#371) `=1` (exactly): sets `layer_props_.opaque = false` at swap chain creation, so `CAMetalLayer.opaque` is `NO` and the back buffer's premultiplied alpha composites over what is behind the window (for transparent overlays such as Blish HUD; `fs_present_quad` already preserves alpha). `Gw2-64.exe` never gets it. Read at swap chain creation | unset, or anything but `1`: `layer_props_.opaque = true`, as upstream | `experiment` (#371) |

Not switchable: `SetMaximumFrameLatency(0)` means the default, 3 (DXGI's definition). Typeless depth targets without stencil
(`R32_TYPELESS`, `R16_TYPELESS` as depth) get `PixelFormatView` only with `DXMT_DEPTH_PFV=1`.

## The STATS line

`STATS fps= ms=avg/max cb= rp=(+ merged) clear= split= drawable=avg/max commit=avg/max
sync=Nx avg/max stall= encode=prepare+flush/max latency=avg/max maxlatency= interval= deadline=`

Averages are per frame over the 2 s window; times are ms.

| Field | Meaning |
|---|---|
| `fps`, `ms` | Present-to-present on the **encode thread**, not the game's own Present interval |
| `cb` | Chunks committed per frame. A chunk the present split cut has two Metal command buffers, so Metal's count is `cb` + `split`; `GPU buffers` counts every one, the split-off buffers included |
| `rp` | Render passes per frame; `+ merged` = passes the optimizer merged away |
| `clear` | Clear passes that weren't folded into a render pass |
| `split` | Present splits per frame (`DXMT_PRESENT_SPLIT`) |
| `drawable` | All of `Presenter::encodeCommands`: `nextDrawable` **and** the present copy's encoding |
| `commit` | The render thread waiting for a free chunk (ring backpressure), **not** the cost of `commit` |
| `sync` | CPU waits for the GPU (Map, GetData) per frame, and their time |
| `stall` | Event stalls in the window: `GetData` calls that found their query unresolved and flushed (CMDS `getflush` breaks them down by query) |
| `encode` | Encode-thread time per frame: preparing + flushing (drawable excluded), and the flush's max |
| `latency` | The render thread waiting in `PresentBoundary` for frame N − `maxlatency` to finish on the GPU |
| `maxlatency` | The frame latency in effect |
| `interval` | The sync interval of the last Present |
| `deadline` | The deadline requested (ms); a present that takes the minimum-duration branch ignores it |

## The other 2 s lines

All are written right after `STATS`, from the same window.

| Line | Field | Meaning |
|---|---|---|
| `STATS2` | `nextdrawable` | `nextDrawable` alone, avg/max ms per frame (part of `drawable`) |
| | `present` | Presents per branch in the window: `plain`, `deadline` (`presentDrawable:atTime:`), `after` (minimum duration) |
| | `wait` | The render thread's waits per frame, `commit` + `sync` + `latency`, avg/max (per frame-statistics slot, as `STATS`) |
| `PACE` | `app` | The **game's** Present-to-Present interval on its render thread: p50/p95/p99/max ms (p99 over ~100 frames is noisy). An interval runs from the top of one Present to the top of the next |
| | `slow33`, `slow50`, `n` | Intervals over 33.4 and 50 ms, and how many intervals |
| | `dxmt` | The **presenting thread's** time inside DXMT's entry points within those same intervals (each interval is stored with its own time, so calls and durations can't fall into different windows), ms per frame, then per category `ms/calls` per frame. **Exact (timed every call, unscaled):** `present` (Present's own work, without the background throttle's and the frame limiter's sleeps and the latency wait), `presentwait` (Present's wait in `PresentBoundary` for frame N − `maxlatency`, the same wait as `STATS`' `latency`; `present` + `presentwait` is the whole Present, they don't overlap), `flush`, `create` (`Create*` on this thread; by kind in `CREATE`), and non-fast-path `map` (staging `Map` and `Unmap`, which can wait on a fence, dynamic textures, unmappable resources, and all `Map`/`Unmap` calls when `DXMT_MAP_FAST=0`; #390). **Sampled and scaled:** `draw` and `dispatch` (1 in 16 of their own calls, scaled by 16), fast-path `map` (buffer `Map`, `Unmap`, and one-call `UpdateSubresource` including its copy with `DXMT_MAP_FAST` on, 1 in 64, scaled by 64; #150, #390), and `set` (`XXSetShaderResources` and `XXSetSamplers` across all stages, 1 in 64, scaled by 64; #390). `map` includes its waits. All calls are counted, never sampled. The sample is a per-thread pseudo-random draw, so it doesn't alias with call sequences that repeat; the per-thread state is found without `thread_local` (#28). Nested calls count once. Every interval an entry point's scope times (all but `present` and `presentwait`, which Present times itself over milliseconds) loses the clock's own cost, the startup line's `clockfloor` (#150), so an empty call reads 0 on average and a category can read a hair below 0. A Present is counted in the interval its own work and wait fall into, so a frame's interval holds the previous Present |
| | `other` | Every other thread's time inside DXMT (worker threads' `Create*`, deferred contexts' draws, …), ms per frame of the window, then the non-zero categories `ms/calls` per frame. Not part of `dxmt`, and not paired with intervals: it is drained when the line is written |
| `CREATE` | | PACE's `create` by what the call made (#202), written right after `PACE` from the same window and frames, only in a window with a create. The presenting thread's fields come first and hold the same calls and time as `dxmt`'s `create`. The other threads' follow with an `other.` prefix (only if they had a create) and match `other`'s `create`, except a create in flight on another thread when the line is written, which can fall into the next window. A nested `Create*` (`CreateTexture2D` calling `CreateTexture2D1`) counts once, under the outer call. With `DXMT_STATS=0` nothing is counted and no clock is read |
| | `calls`, `ms`, `total` | All creates per frame, their time (ms per frame), and the window's count of creates |
| | `<kind>` | A kind that had a create: calls/ms per frame. Kinds: `buffer`, `texture` (1D, 2D, 3D), `view` (shader-resource, unordered-access, render-target, depth-stencil), `shader` (every stage, stream output included), `state` (blend, depth-stencil, rasterizer, sampler, input layout), `query` (queries and predicates) |
| | `buffer.kb`, `texture.kb` | KB (1024 bytes) created per frame: a buffer's `ByteWidth`; a texture estimated from its description, as `RESIDENCY`'s `mb` (every mip, layer and sample, uncompressed; BC by 4×4 block) |
| | `buffer.init`, `texture.init` | Creates per frame with initial data |
| | `buffer.size`, `texture.size` | Creates per frame by size: `<64k`, `<1m` (64 KB to 1 MB), `<=16m` (1 to 16 MB), `>16m` |
| | `buffer.usage` | Buffer creates per frame by usage: `default`, `immutable`, `dynamic`, `staging` |
| | `texture.rt`, `texture.ds` | Texture creates per frame bound as a render target, as a depth-stencil target (one with both counts in both) |
| `GPU` | `gpuspan` | Per frame, the union of the GPU execution spans (`GPUStartTime`..`GPUEndTime`) of **all** of the frame's command buffers on this device's queue, the ones the present split committed included, avg/max ms over the complete frames. A span union, not the GPU's active time; never compare it with Instruments' fragment/vertex busy time. `unavailable` when no frame in the window was complete |
| | `gpugap` | The gap between one complete frame's last GPU end and the next complete frame's first GPU start, avg/max ms over the positive gaps (frames that overlap count as no gap); `0.00/0.0` if every pair overlapped, `unavailable` without two consecutive complete frames. Gaps are taken on the finish thread, so the one across two windows counts too |
| | `frames`, `incomplete` | Complete frames (every buffer had timestamps) and frames with a buffer without timestamps; incomplete frames are left out of `gpuspan` and `gpugap` |
| | `buffers`, `missing`, `dropped` | Metal command buffers per frame (all frames; the split-off ones included, about STATS `cb` + `split`), buffers without timestamps, and (only if non-zero) frames the queue's bounded handoff (1024) dropped before the line was written |
| sections | | A feature's own line, `<NAME> k=v …` (see below) |

Sections: a feature registers a function with `gw2::SectionRegistrar` (`src/dxmt/dxmt_gw2_stats.hpp`) that returns its part of the window; each non-empty one is logged as its own line after `GPU`. A feature that adds a section documents it here.

## Other log lines

| Line | When |
|---|---|
| `GW2 fork <commit>: DXMT_STATS=1 DXMT_HITCH_MS=… DXMT_PRESENT_SPLIT=… DXMT_DISPLAY_SYNC=… DXMT_PRESENT_DEADLINE=… DXMT_CAP_LIMITER=… DXMT_STENCIL_PFV=… DXMT_DEPTH_PFV=… DXMT_BG_FPS=… DXMT_BG_FPS_MINIMIZED=… DXMT_BG_POLICY=… DXMT_PSO_BLEND_HASH=… DXMT_PSO_MRU=… DXMT_COMPILE_WAIT_MS=… DXMT_TIMESTAMP_MODE=… DXMT_MAP_FAST=… DXMT_SKIP_REBIND=… DXMT_RESIDENCY_SET=… DXMT_UNRETAINED=… DXMT_LIFETIME_CHECK=… DXMT_METAL4=… DXMT_SUBSAMPLE_METALFX=… DXMT_PSO_RECORD=… DXMT_CACHE_DIR=… DXMT_COMPILE_DEMAND=… DXMT_DEFERRED_DESTROY=… DXMT_DRAIN_SPLITS=… DXMT_ELIDE_UNUSED_DS=… DXMT_ELIDE_UNUSED_STENCIL=… DXMT_FLIGHT=… DXMT_GETDATA_SKIP_FLUSH=… DXMT_LAYER_ALPHA=… DXMT_LAYER_PROPS_POLL_MS=… DXMT_MTL4_ALLOCATOR_POOL=… DXMT_MTL4_BLIT_RESIDENT_SKIP=… DXMT_MTL4_DEVICE_LOSS=… DXMT_MTL4_DEVICE_RESIDENCY=… DXMT_MTL4_PRESENT=… DXMT_MTL4_PRESENT_FENCES=… DXMT_MTL4_RENDER_FENCE_ALL_STAGES=… DXMT_MTL4_RESIDENCY_AUDIT=… DXMT_MTL4_SERIALIZE=… DXMT_MTL4_SHOWN_WAIT=… DXMT_MTL4_TIMESTAMP_REUSE=… DXMT_PRESENT_SKIP_NIL=… DXMT_PSO_RECORD_USE=… DXMT_REFRESH_REQUERY=… DXMT_RELEASE_POOL=… DXMT_RENAME_TRIM=… DXMT_RETIRE_RECOVERY=… DXMT_SKIP_EMPTY_SLOTS=… DXMT_SKIP_SAME_SRV=… DXMT_SKIP_SAME_STATE=… DXMT_STEADY_SLEEP=… DXMT_VIEW_KEY_ARRAY_BIT=… DXMT_WARM=… DXMT_WARM_JOBS=… DXMT_WARM_MAX=… cpus=… refresh=… clockfloor=…` then `GW2 fork <commit> set: …` | Two lines (#43; one before), once per process, at the first Present: the build, the **effective** value of every switch above (defaults included; `DXMT_PRESENT_DEADLINE=refresh` is one refresh, `DXMT_TIMESTAMP_MODE` is `exact` or `estimate`, `DXMT_MAP_FAST` and `DXMT_SKIP_REBIND` are `1` or `0`, `DXMT_RESIDENCY_SET` is `1` when the set is on, `0` when switched off, `failed` when asked for but unavailable, `DXMT_UNRETAINED` is `1` or `0`, `DXMT_LIFETIME_CHECK` is `1`, `0` or `unbuilt` (asked for in a build without it), `DXMT_METAL4` is `1` (Metal 4 in use, the default), `0` (`DXMT_METAL4=0`), or `unsupported` (on, but the device, macOS or another setting keeps Metal 3; a warning says which), `DXMT_SUBSAMPLE_METALFX` is `0`, `log` or `1`, `DXMT_PSO_RECORD` is `1` or `0`, `DXMT_CACHE_DIR` the cache base in effect, `ignored` (empty or relative) or `default` (#134), `DXMT_COMPILE_DEMAND` is `1` or `0`, `DXMT_DEFERRED_DESTROY` is `1` or `0`, `DXMT_DRAIN_SPLITS` is `1` or `0`, `DXMT_GETDATA_SKIP_FLUSH` is `1` or `0`, `DXMT_LAYER_ALPHA` is `1` or `0`, `DXMT_LAYER_PROPS_POLL_MS` the interval in ms, `DXMT_MTL4_ALLOCATOR_POOL`, `DXMT_MTL4_DEVICE_LOSS`, `DXMT_MTL4_DEVICE_RESIDENCY` and `DXMT_MTL4_TIMESTAMP_REUSE` are `1` or `0`, `DXMT_ELIDE_UNUSED_DS` and `DXMT_ELIDE_UNUSED_STENCIL` show the requested value (`0` or `1`, ignored on Metal 3), `DXMT_MTL4_BLIT_RESIDENT_SKIP` is `0`, `1` or `unused` (requested without Metal 4 device residency), `DXMT_MTL4_PRESENT` is `mtl4` or `mtl3`, `DXMT_MTL4_PRESENT_FENCES` is `1`, `0` or `unused` (`1` without `DXMT_MTL4_PRESENT=mtl3` on Metal 4), `DXMT_MTL4_RENDER_FENCE_ALL_STAGES` is `1`, `0` or `unused` (`1` off Metal 4), `DXMT_MTL4_RESIDENCY_AUDIT` is `1` or `0`, `DXMT_MTL4_SERIALIZE` is the parts on by name (`1` reads `barriers,split,present`), `0`, `invalid` (a value that doesn't parse), `unused` (parts off Metal 4) or `failed` (a queue couldn't create `split`'s event), `DXMT_MTL4_SHOWN_WAIT` is `next`, `write` or `unused` (`write` without `DXMT_MTL4_PRESENT=mtl3` on Metal 4; `next` when `DXMT_MTL4_SERIALIZE`'s `present` part overrides `write`), `DXMT_PRESENT_SKIP_NIL` is `1` or `0`, `DXMT_REFRESH_REQUERY` is `1` or `0`, `DXMT_RELEASE_POOL` is `1` or `0`, `DXMT_RENAME_TRIM` the sweep's age in sequence ids (`0`: off), `DXMT_RETIRE_RECOVERY` is `1` or `0`, `DXMT_SKIP_EMPTY_SLOTS`, `DXMT_SKIP_SAME_SRV` and `DXMT_SKIP_SAME_STATE` are `1` or `0`, `DXMT_STEADY_SLEEP` is `1` or `0`, `DXMT_VIEW_KEY_ARRAY_BIT` is `1` or `0`, `DXMT_WARM` is `off`, `functions` or `all`, `DXMT_WARM_JOBS` the speculative jobs at most (1 to 8), `DXMT_WARM_MAX` the cap, `DXMT_PSO_RECORD_USE` is `1` or `0`), the CPUs the game sees, the refresh rate (0 if unknown), the clock's own cost in ns (#150: the median of 9 batches' mean of 256 back-to-back `QueryPerformanceCounter` reads, measured once; every `MAP` interval and every `PACE` interval but `present`'s and `presentwait`'s loses it); the second line lists every `DXMT_*`, `WINENCPU` and `WINEMSYNC` variable set (`set: none` if none). Since #60 the line is generated from the switch registry (`src/dxmt/dxmt_gw2_switches.hpp`) in this order, unchanged: a PR that adds a switch declares it with `sw::Switch` (its effective value through `sw::provideEffective` if it differs from the parsed one) and doesn't edit `LogStartup`; such switches follow `DXMT_PSO_RECORD`, sorted by name, before `cpus`, `refresh` and `clockfloor`. It adds the name here |
| `HITCH frame=… ms=… commit=…x… sync=…x… bgsleep=… dxmt(ms/calls): …` | A Present-to-Present interval of at least `DXMT_HITCH_MS`, logged at the top of the Present that ends it. `frame` is the frame that Present presents (1-based, as the latency fence counts); the interval holds the previous Present and the game's work on this frame. `commit` (waits for a free chunk) and `sync` (Map's waits for the GPU) are ms × count, from the same interval; they overlap the categories they happen in. `bgsleep` is whether the background throttle was on. The categories are as `PACE`'s `dxmt` (`presentwait` is the latency wait). Exact (unscaled): `present`, `presentwait`, `flush`, `create`, and non-fast-path `map` (including blocking staging maps that wait on `WaitCPUFence`, #390). Sampled and scaled: `draw` and `dispatch` (1 in 16, scaled by 16), fast-path `map` (buffer `Map`, `Unmap`, and one-call `UpdateSubresource`, 1 in 64, scaled by 64), and `set` (1 in 64, scaled by 64) |
| `SetMaximumFrameLatency(n)` | Every call; 0 is taken as 3 |
| `CommandQueue: chunks=32 metalbuffers=32 maxlatency=3 (until the game sets it)` | Once per device: the ring's size, the Metal queue's bound on command buffers, and the frame latency it starts with. #363 dropped `DXMT_CHUNKS` and `DXMT_MAX_FRAME_LATENCY`, so all three are upstream's |
| `CommandQueue: teardown waited for N split-off command buffers (DXMT_DRAIN_SPLITS)` | Info, with `DXMT_DRAIN_SPLITS=1` (#316), at most once per command queue, at its teardown on Metal 3: the drain found `N` split-off command buffers of unretired chunks still committed or scheduled and waited for them. No line when every one had completed |
| `Presenter: display sync on/off` | When `DXMT_DISPLAY_SYNC` switches the layer's vsync |
| `Presenter: display setting version=V colorspace=C edr=E potential=P` | (#156) When an ask (`DXMT_LAYER_PROPS_POLL_MS`) returns a display setting version, colour space or EDR value other than the last ask's, and once at the first ask. `V` is the HDR setting's version (0: none set), `C` the `WMTColorSpace` number, `E` the screen's current EDR headroom (1 unless the layer wants EDR), `P` its potential headroom. Without a view, window or screen, the layer reports version 0, sRGB and 1 for both headroom values (#191) |
| `Presenter: layer opaque=1`, `Presenter: layer opaque=0 (DXMT_LAYER_ALPHA=1)` | (#371) Once per swap chain, at its creation (`Presenter::Presenter`): `1` when the layer is forced opaque (default, without naming `DXMT_LAYER_ALPHA`), `0` when `DXMT_LAYER_ALPHA=1` lets back-buffer alpha composite |
| `CreateSwapChain: window H of another process: window pid N, toplevel pid T, ours M` | (#422) Once per swap chain whose window, or that window's toplevel, belongs to another process, as in Steam's GPU process. Never for GW2's own window |
| `Present: background throttle policy P (DXMT_BG_POLICY), N fps in the background (DXMT_BG_FPS), M fps minimized (DXMT_BG_FPS_MINIMIZED)` | Once, at the first Present (a warning before it if `DXMT_BG_POLICY` is neither `focus` nor `occlusion`) |
| `Present: <reason>, throttling to N fps (policy …, <details>)` | The background throttle engages, or its rate or reason changes. Reasons: `window minimized` (details `IsIconic`); `another process in the foreground` (focus: `foreground window H pid N, ours M`, or `no foreground window (pid 0), counted as another process; ours M`); `window not visible (occluded)` and `window miniaturized` (occlusion: `visibility 0x…: visible= miniaturized= activeSpace=`) |
| `Present: presenting normally again (was: …)` | It lets go |
| `PixelFormatView (no lossless compression): format F bind B WxH` | Once per format and bind flags of a render or depth target that keeps the flag |
| `DXMT_DEPTH_PFV=1: keeping PixelFormatView on typeless single-plane depth targets (first: format F bind B WxH)` | Once, the first time `DXMT_DEPTH_PFV` keeps the flag (the `PixelFormatView` line above then follows per format and bind flags) |
| `DEPTHVIEW base=… view=… swizzle=… type=… size=… usage=… pfv=… aspect=… nil=… d24=…` | Once per distinct view of a depth/stencil texture, and for any view that came back nil (a warning then); at most 64, then `DEPTHVIEW: more than 64 distinct views, the rest are suppressed`. Replaces the old stencil-only `TextureView` warning. Fields below |
| `DEPTHSRV format=… size=… pfv=… readonly=… stage=… slot=… view=… swizzled=… aspect=…` | Once per texture (with `DXMT_STATS` on) that is a render pass's depth-stencil attachment and is read by a shader of the same pass as a shader resource; at most 64, then `DEPTHSRV: more than 64 textures, the rest are suppressed`. Fields below |
| `RASTER bias=… slope=… clamp=… fill=… cull=…` | (#266) Once per distinct rasterizer state created with a nonzero `DepthBias` or `SlopeScaledDepthBias`, with `DXMT_STATS` on: `DepthBias`, `SlopeScaledDepthBias`, `DepthBiasClamp`, the fill mode (`solid`, `wireframe`) and the cull mode (`none`, `front`, `back`). The device's state cache makes each distinct description once, so a state the game creates again isn't logged again; two states that differ only outside these five fields (scissor, winding, …) give two equal lines. Never for a state with both values 0 |
| `PSO: blend hash on/off (DXMT_PSO_BLEND_HASH), MRU on, 4 entries/off (DXMT_PSO_MRU), skip same state on/off (DXMT_SKIP_SAME_STATE), skip same srv on/off (DXMT_SKIP_SAME_SRV), skip empty slots on/off (DXMT_SKIP_EMPTY_SLOTS)` | Once per device: the effective pipeline lookup settings |
| `Present pacing: mode=… rate=… refresh=… cap=… interval=… duration=… ms limiter=… ms deadline=…` | At the first Present and whenever one of its values changes. `mode`: `vsync` (display sync alone), `vsync+after` (display sync and a minimum duration of `duration`), `vsync+limiter` (display sync and the frame limiter at `limiter`, `DXMT_CAP_LIMITER`), `vsync (cap dropped)` (`DXMT_CAP_LIMITER=0` and a cap that isn't a whole number of refreshes), `after` and `plain` (display sync off: DXMT's own minimum duration, or none). `rate`: the frame rate the pacing aims for (`uncapped` without a limit). `refresh`: the display's rate, `(assumed)` when DXMT didn't get one and uses 60. `cap`: `d3d11.preferredMaxFrameRate` (0 = none). `interval`: the game's sync interval. `deadline`: what a present without a minimum duration asks `presentDrawable:atTime:` for (`DXMT_PRESENT_DEADLINE`: one refresh by default, `=8` → `8.0 ms`, `=12` → `12.0 ms`, `=0` → `off`); `- (minimum duration)` when the minimum-duration branch ignores it |
| `Present: refresh rate after leaving fullscreen: <Hz> (DXMT_REFRESH_REQUERY)` | (#314) With `DXMT_REFRESH_REQUERY=1`, each time the game leaves exclusive fullscreen: the rate the monitor reports right after the mode is restored (six decimals), or `unknown, 60 assumed` when the query fails or reports 0 Hz |
| `Present: frame limiter and background throttle sleep on QueryPerformanceCounter (DXMT_STEADY_SLEEP=1)` | (#314) Once per process, at the first swap chain, with `DXMT_STEADY_SLEEP=1` |
| `Present deadline: DXMT_PRESENT_DEADLINE=<value> isn't 0 or a number of ms up to 1000; one refresh is used` | (#314) Warning, once per process, at the first swap chain whose `DXMT_PRESENT_DEADLINE` is a number that isn't finite or is over 1000 ms. The startup line then shows `DXMT_PRESENT_DEADLINE=refresh` |
| `Timestamp queries: exact\|estimate (DXMT_TIMESTAMP_MODE): …` | Once per process, when the first immediate context is created: the mode in effect and what it does (a warning before it for a value that isn't `exact`, `estimate` or `0`) |
| `Timestamp queries: the first query End in M mode kept its pass open[ and requested no commit]` | Once per process, the first time `estimate` handles a timestamp or timestamp-disjoint `End` |
| `Resources: a released buffer or texture is destroyed when the immediate context next commits (DXMT_DEFERRED_DESTROY=1, the default)`, `Resources: destroyed at their last reference (DXMT_DEFERRED_DESTROY=0)` | (#424) One of them, once per device |
| `Map fast path: on (DXMT_MAP_FAST): …` | Once per device, when `DXMT_MAP_FAST` is on (the default) |
| `UpdateSubresource one call: on (with DXMT_MAP_FAST): …` | (#145) Once per device, when `DXMT_MAP_FAST` is on (the default) |
| `Rename trim: on (DXMT_RENAME_TRIM=<age>): every 2 s, dxmt-rename-queues gives back …` | (#265) Once per process, when the first dynamic buffer or linear texture is listed with `DXMT_RENAME_TRIM` on |
| `Metal shader cache: <path> (Metal fixed it before DXMT loaded: …)` | Once per process (`dxgi.dll` load), unless `DXMT_USE_DEFAULT_METAL_CACHE=1` (#46). Replaces upstream's `Failed to set Metal cache path, fallback to system default`. Metal fixes its shader cache path at its first device creation, and Wine's display code (winemac's GPU enumeration) creates Metal devices in every GUI process before `dxgi.dll` loads, so DXMT's own `dxmt/<exe>/com.apple.metal` can't take. The line gives the path Metal really uses (bridge call 152, `MTLGetShaderCachePath`): for GW2 on Mac, `$(getconf DARWIN_USER_CACHE_DIR)com.codeweavers.CrossOver.wineloader/com.apple.metal`, keyed by the Wine loader's bundle ID and shared by every process of the engine. That cache persists across sessions and grows. A build without the private Metal API (`DXMT_NO_PRIVATE_API`) can neither set nor read the path and logs `Metal shader cache: Metal's default (dxmt/<exe>/com.apple.metal didn't take, and this build can't read Metal's path: no private Metal API)` |
| `Pipeline binds: skip rebind on (DXMT_SKIP_REBIND): …`, `Pipeline binds: skip rebind off (DXMT_SKIP_REBIND=0): …` | Once per process, when the first encoding context is created |
| `Pipeline binds: skipped the first bind of a pipeline already bound in its encoder` | Once per process, the first time `DXMT_SKIP_REBIND` leaves a bind out |
| `Residency: one residency set on (DXMT_RESIDENCY_SET=1), attached to this device's queue: N allocations[, X MB] resident. …` | Once per device (command queue): the set is attached; its size at that moment (MB only with `DXMT_STATS` on). When a device's queue is destroyed with the set on, it first waits for its committed command buffers, so their resources stay in the set until the GPU is done with them |
| `Residency: off (DXMT_RESIDENCY_SET=0): a useResource per resource and encoder, as upstream` | Once per device, when switched off |
| `Residency: off: residency sets need macOS 15 …`, `Residency: off: newResidencySet failed (…) …`, `Residency: off for this device: the set belongs to another Metal device …` | Warnings: the set couldn't start (once per process) or a device on another Metal device (once per device); `useResource` as upstream |
| `Device error at frame F (chunk S, split-off buffer i of n, split error k, m not logged since the last line): <error>` | An error (`MTLCommandBufferStatusError`) in a command buffer the present split committed off chunk `S` of frame `F` (#10), found by the finish thread, which checks every split-off buffer when its chunk completes, with `DXMT_STATS` on or off. Followed by the buffer's logs, `Frame F (chunk S, split-off buffer i): <log>`, if it has any. The first 8 are logged, then at most one a second; `k` counts all of them since the device started, `m` those left out since the previous line. The chunk's last buffer keeps upstream's `Device error at frame F: <error>`. On the Metal 4 path (#32) both lines come from the commits' feedback (`split-off buffer i of n` counts the chunk's earlier commits), without the logs (Metal 4 has none per command buffer). Both paths write these lines from the chunk's commit records (#77; [GLOSSARY](GLOSSARY.md)) |
| `Command buffers: unretained references (DXMT_UNRETAINED=1, the default): …`, `Command buffers: retained references (DXMT_UNRETAINED=0), as upstream` | Once per device (command queue), at its creation |
| `Lifetime check: on (DXMT_LIFETIME_CHECK=1): …` | Once per process, at the first command queue, with the check on |
| `Lifetime check: DXMT_LIFETIME_CHECK=1 ignored: this build doesn't have it (…)` | Warning, once per process: the variable is set in a build without `-Dgw2_lifetime_check=true` |
| `LIFETIME <type> 0x<address> released while chunk S of queue Q may still use it (GPU completed C): the first <type> released early, N early releases so far (…)` | An error, with `DXMT_LIFETIME_CHECK=1`: DXMT released its last reference to an object that chunk `S` used, before the GPU completed it (`C` < `S`). Logged once per type; `N` and `LIFECHECK`'s `early` count all of them. See [LIFECHECK](#lifecheck) |
| `Metal 4: unavailable (Metal 4 needs macOS 26 \| the GPU isn't in MTLGPUFamilyMetal4), staying on Metal 3` | Warning, once per process at the first command queue, with `DXMT_METAL4` on (the default) on a device without Metal 4 |
| `Metal 4: needs the residency set (DXMT_RESIDENCY_SET=0\|failed: Metal 4 encoders have no useResource), staying on Metal 3` | Warning, once per process at the first command queue, with `DXMT_METAL4` on (the default) and the residency set off or unavailable (so `DXMT_RESIDENCY_SET=0`, as for a Metal System Trace, also means Metal 3) |
| `Metal 4: DXMT_METALFX_SPATIAL_SWAPCHAIN=1: MetalFX upscaling stays on Metal 3, staying on Metal 3`, `Metal 4: needs DXMT_UNRETAINED=1 (the default): …; staying on Metal 3` | Warnings, once per process at the first command queue, with `DXMT_METAL4` on (the default) |
| `Metal 4: <what> isn't supported on the Metal 4 path; skipped (its fences still pass)` | An error, once per kind (`MetalFX temporal upscale`, `MetalFX spatial upscale`): the Metal 4 path met a MetalFX encoder from DXMT's context extension, which it can't encode; it draws wrong |
| `Metal 4: geometry shader emulation \| tessellation emulation \| deferred command lists (ExecuteCommandList) run on the Metal 4 path through the packet replay, untested there` | Warning, once per kind, the first time a Metal 4 device encodes a GS or tessellation draw or executes a deferred command list (#32: the coordinator's scope decision of 2026-11-04) |
| `Metal 4: the layer has no residency set; drawables may not be resident` | Warning, on the Metal 4 path, at a presenter's first present, if `CAMetalLayer.residencySet` is nil |
| `Metal 4: unavailable (<what> failed), staying on Metal 3` | Warning, once: the Metal 4 queue, its event or allocators couldn't be created, the residency set couldn't be attached to it, or (#227) `DXMT_MTL4_PRESENT=mtl3`'s two events couldn't be created |
| `Metal 4: on (DXMT_METAL4=1, the default): this device's chunks go to an MTL4CommandQueue, with command allocators from a pool (made when none is idle, at most 8 kept idle; DXMT_MTL4_ALLOCATOR_POOL=1) and commit feedback` | Once per device (command queue), when it takes the Metal 4 path (#204). With `DXMT_MTL4_ALLOCATOR_POOL=0` it says `with N command allocators (one per chunk slot; DXMT_MTL4_ALLOCATOR_POOL=0)` instead of `with command allocators from a pool (made when none is idle, at most 8 kept idle; DXMT_MTL4_ALLOCATOR_POOL=1)` |
| `Metal 4: drawables stay resident through their layer's residency set, used by each present's command buffer; the queue holds no layer's set` | Once per device, right after it (#184). A Metal 4 queue takes at most 32 residency sets; the queue holds only the device's (`Residency:`), so a program may make any number of swap chains. Until #184 each presenter added its layer's set to the queue for the rest of the process, and Steam's browser hit the limit at its 32nd swap chain |
| `Metal 4: timestamp queries read the chunk's last command buffer, the present's after a present (DXMT_MTL4_TIMESTAMP_REUSE=1)` | Once per device, after it (#154). With `DXMT_MTL4_TIMESTAMP_REUSE=0` it is `Metal 4: a chunk with timestamp queries commits an empty command buffer for them after its last one (DXMT_MTL4_TIMESTAMP_REUSE=0)` |
| `Metal 4: present through a Metal 3 command buffer (DXMT_MTL4_PRESENT=mtl3)` | Once per device, after it, only with `DXMT_MTL4_PRESENT=mtl3` (#227) |
| `Metal 4: the next frame waits for a Metal 3 present only before it writes the presented texture (DXMT_MTL4_SHOWN_WAIT=write)` | Once per device, after it, with `DXMT_MTL4_PRESENT=mtl3` unless `DXMT_MTL4_SHOWN_WAIT=next` (#271; the default since #332) |
| `Metal 4: a present's fence waits and update go to the Metal 4 queue, in an encoder of their own before the frame's commit (DXMT_MTL4_PRESENT_FENCES=1)` | Once per device, after it, with `DXMT_MTL4_PRESENT=mtl3` and `DXMT_MTL4_PRESENT_FENCES=1` (#353) |
| `Metal 4: elided unused stencil (DXMT_ELIDE_UNUSED_STENCIL=1)` | Once on the first depth-only pass where I detach stencil (#414), even with stats off |
| `Metal 4: elided unused depth/stencil (DXMT_ELIDE_UNUSED_DS=1)` | Once on the first pass that omits an attachment or skips an unused plane’s load and store (#412), even with stats off |
| `Metal 4: render passes wait on fences before all render stages and update them after all render stages (DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1)` | Once per device, after it, on Metal 4 with `DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1` (#384) |
| `Present fences at a device error: chunk S (frame F): <record>; the chunk before, chunk S-1 (frame F-1): <record> (DXMT_MTL4_PRESENT_FENCES=0\|1\|unused; the first 8 are logged)` | An error, on Metal 4, after the `Device error` lines of a chunk with a failed commit (#353): what ordered that chunk and the one before it. `the chunk before, not recorded` when the finish thread didn't report it just before. The first 8 such chunks get the line. `<record>` is `encoders=N commits=P,… shown=P:V present=ID:KIND[,checkpoint],reached\|unreached [frame=V] stale=K[:ID]`: `encoders`, the chunk's encoder list (merged-away encoders included; every position below is in it); `commits`, the position each of its first four Metal 4 command buffers began at (`-`: none); `shown`, the position the chunk's first wait of the queue for a Metal 3 present's `shown` event went before, and its value (`-`: no wait in the chunk; the chunk may still start behind an earlier chunk's wait); `present`, the chunk's present encoder's ID, `mtl3` (its pass in a Metal 3 buffer) or `mtl4`, `checkpoint` if it was one, and whether its fences reached the Metal 4 queue (`DXMT_MTL4_PRESENT_FENCES`), `-` for none; `frame`, with `mtl3`, the value the Metal 3 buffer waits for (`frame`, signalled after the chunk's commits before it) and signals (`shown`); `stale`, the encoders that waited on the fence of a present whose fences didn't reach the queue while no shown wait ordered them behind it, with the latest such present's ID. With mtl3 and the switch off a stale wait is the normal case (about a third of GW2's frames, by my estimate; `DEPS presentstale` counts them): the line says what ordered the chunk, not that a race happened |
| `Present fences after the device error in chunk S: chunk S+1 (frame F): <record>` | An error, on Metal 4, at the chunk after one that got the line above (#353): the same record for the next chunk that completes |
| `Metal 4: the Metal 3 present command buffer V failed before signalling; signalled it from the CPU so the Metal 4 queue goes on (DXMT_MTL4_PRESENT=mtl3; only the first 8 are logged)` | Error, with `DXMT_MTL4_PRESENT=mtl3` (#227): a present's Metal 3 command buffer completed with an error and left the `shown` event short of its value `V`, which the Metal 4 queue waits for. The buffer's own `Device error` line follows from the chunk's report |
| `Metal 4: the shown event was below the completed Metal 3 present V: a CPU signal for an earlier failed present overtook the GPU's; raised it (DXMT_MTL4_PRESENT=mtl3; only the first 8 are logged)` | Error, with `DXMT_MTL4_PRESENT=mtl3` (#316), only after the line above: the event's setter assigns, so the CPU's signal for a failed present can land after the GPU signalled a later present `V` and lower `shown` again. From the first CPU signal on, every completed present checks `shown` and raises it to its own value if it is below it, so the Metal 4 queue doesn't wait for a value that already passed. Shares the line above's count of 8. A process without a failed present makes no extra bridge call |
| `Metal 4: no Metal 3 command buffer for a present; it presents the Metal 4 way (DXMT_MTL4_PRESENT=mtl3; logged once)` | Error, once, with `DXMT_MTL4_PRESENT=mtl3` (#227): the command queue's `MTLCommandQueue` gave no command buffer for a present. That present goes the Metal 4 way, so nothing waits for an event no buffer will signal |
| `Present: the layer gave no drawable (nextDrawable timed out, or its drawable size is zero); the present is skipped (DXMT_PRESENT_SKIP_NIL; logged once, PRESENT nodrawable counts them)` | Warning (#324), once per process, at the first present whose layer gave no drawable. Without `DXMT_PRESENT_SKIP_NIL=1` it ends `the nil goes to Metal as before (…)` instead |
| `Metal 4: newCommandBuffer failed after N command buffers; DXMT can't continue on Metal 4, aborting` | Error, on the Metal 4 path, when Metal returns no command buffer after the queue's first ones (one per slot and two spares, made with the queue): the process aborts, since earlier chunks may still be on the GPU |
| `Residency: the residency set is attached to this device's Metal 4 queue too (DXMT_METAL4); pipelines and argument buffers enter it, and what it holds stays out of each chunk's set (DXMT_MTL4_DEVICE_RESIDENCY=1)` | Once per device, on the Metal 4 path, after the usual `Residency:` line (#153). With `DXMT_MTL4_DEVICE_RESIDENCY=0` it ends `; every allocation a packet names also goes into its chunk's set (DXMT_MTL4_DEVICE_RESIDENCY=0)` instead |
| `Metal 4: chunk S's completion event not signalled after 1 s; still waiting` | Warning, on the Metal 4 path: the finish thread waits for a chunk's completion event (after its commits) over a second |
| `Metal 4: chunk S not complete after 1 s (its command buffer's value V, the queue event at E); still waiting` | Warning, on the Metal 4 path, the first 8 times the finish thread waits over a second for a chunk (a GPU hang or a very long frame); counted in [METAL4](#metal4)'s `slow`. Metal 3's `waitUntilCompleted` blocks the same way without a line |
| `Metal 4: blits leave marked operands to the device set (DXMT_MTL4_BLIT_RESIDENT_SKIP=1)` | Once per Metal 4 queue using the blit switch (#377) |
| `Metal 4: residency audit on (DXMT_MTL4_RESIDENCY_AUDIT=1): every commit checks what its command buffer uses against the residency sets it sees; the first 20 violations log an AUDIT: line, the AUDIT section counts them` | Warning, once per device that takes the Metal 4 path with `DXMT_MTL4_RESIDENCY_AUDIT=1` (#375) |
| `Metal 4: <clauses> (DXMT_MTL4_SERIALIZE=<parts>, a diagnostic)` | Warning, once per device that takes the Metal 4 path with `DXMT_MTL4_SERIALIZE` (#382, #384). `<parts>` names the parts on (`1` reads `barriers,split,present`), and each part adds its clause, in this order, joined by `; `: `every encoder begins with a queue barrier after all earlier work, caches flushed` (`barriers`) or `… caches not flushed` (`exec`); `every command buffer waits for the one committed before it` (`split`); `the next frame waits for each Metal 3 present right after it, as with DXMT_MTL4_SHOWN_WAIT=next` (`present`, or `present orders nothing here (DXMT_MTL4_PRESENT isn't mtl3)` without `mtl3`); `an encoder with only fence waits and updates copies 4 bytes before its update` (`relays`); `render passes wait on fences before all their stages and update them after all of them` (`stages`). If Metal gives no event for `split`, the device runs without that part, keeps the others, logs the error `Metal 4: DXMT_MTL4_SERIALIZE's split couldn't create its event; this device runs without it`, and the startup line shows `failed`: that session can't answer for `split`. If Metal refuses a buffer for a chunk's relay words, that relay goes without its copy, and the first refusal on a queue logs the error `Metal 4: DXMT_MTL4_SERIALIZE's relays got no buffer for chunk S's relay words (B bytes); that relay and any others without one go without their copy (only the first is logged)`: that session tested `relays` only in part. A value that doesn't parse logs the error `Metal 4: DXMT_MTL4_SERIALIZE=<value> isn't 1 or a list of barriers, exec, split, present, relays, stages; nothing is serialized`, and the startup line shows `invalid` |
| `AUDIT: in no residency set at the commit[: it left the device's set after it was encoded]: <ref> <handle> (<kind>[, left to another set], B bytes, format F, usage U), created in frame C\|created before frame C (first used then), last added to the device's set in frame A, last removed from it in frame R[, added to the chunk's set in frame F]; <render\|compute\|blit> encoder E of chunk S, command buffer N, frame F` | Error, the first 20 violations per process with `DXMT_MTL4_RESIDENCY_AUDIT=1` (#375): at a Metal 4 commit, an allocation the command buffer names that none of the sets it sees holds. `<ref>`: what named it (`color attachment`, `resolve attachment`, `depth attachment`, `stencil attachment`, `visibility buffer`, `bound buffer`, `bound texture`, `index buffer`, `indirect buffer`, `pipeline`, `bytes arena`, `argument buffer entry`, `blit operand`, `indirect command buffer`); `<kind>`: `buffer`, `texture`, `heap` or `object`; `left to another set`: the replay didn't add it to the chunk's set because a flag said another set holds it. `F` is a `MTLPixelFormat`, `U` a `MTLTextureUsage`; frames are the encode thread's (`-`: none known). `created` is its first add to the device's set; one never in it says when a commit first used it. `added to the chunk's set` is there when the replay added it (it wasn't left to another set): then even the chunk's set didn't hold it at the commit. `E` counts the chunk's encoders from 0, `N` its command buffers from 1 (`1` is #353's "split-off buffer 1") |
| `AUDIT: freed by DXMT after it was encoded: <allocation as above>, freed in frame R; <encoder> E of chunk S, command buffer N, frame F` | Error, as above: DXMT freed the allocation between its encoder and the commit. Metal isn't asked about it, since the handle may dangle |
| `AUDIT: left the device's residency set while a commit that uses it may still run: <allocation as above>; used by <encoder> E in command buffer N of chunk S (frame F), committed at V, the queue's event at Q; now frame G`, `AUDIT: freed by DXMT while a commit that uses it may still run: …` | Error, as above: the last commit that used it (value `V` of the queue's event) hadn't completed (`Q` < `V`) when it left the device's set (a commit for which only the device's set held it, by Metal's answer at that commit), or when DXMT freed it (any commit that used it; not again if its removal said so) |
| `AUDIT: reuse (ring\|rename\|map-page): handed out again for new contents while a commit that uses it may still run: <allocation as above>; committed at V, the queue's event at Q; last used by <encoder> E in command buffer N of chunk S (frame F); now frame G` | Error, as above: an allocation ring rewound a block (`ring`: the argument-buffer, staging and copy-temp rings), a rename queue handed a buffer's or a linear texture's allocation out again (`rename`), or the `Map` fast path took a queued page for a discard (`map-page`), while the last commit that used it hadn't completed. A staging resource's own queue counts as `rename`. One handed out after its encoder and before its commit is reported at that commit: `AUDIT: reuse (<kind>): handed out again for new contents after it was encoded, before the commit: <allocation as above>, handed out in frame R; <encoder> E of chunk S, command buffer N, frame F`. A commit still reading it reads the new contents; an index or indirect-argument buffer overwritten that way runs garbage draws |
| `AUDIT: the command allocator was reset while a command buffer that took memory from it hadn't completed: chunk S, command buffer N of M, committed at V, the queue's event at Q; frame F`, `AUDIT: the command allocator was reset under an open command buffer: …`, `AUDIT: a chunk began on a ring slot whose chunk hadn't retired, with its command allocator: chunk S, command buffer N of N, committed at V, the queue's event at Q; frame F`, `AUDIT: a chunk began on a command allocator that wasn't reset since its last use: chunk S; frame F` | Error, as above: a chunk's command allocator (`DXMT_MTL4_ALLOCATOR_POOL`'s or the slot's) reset while one of the chunk's command buffers, the split-off ones included, hadn't completed or was still open; a chunk begun on a ring slot whose chunk (and its command buffers on that allocator) hadn't retired; or an allocator used again without a reset |
| `RetirementLedger: refused a hold\|split hold\|retirement\|drain for chunk S (ring slot R, retired up to N, refusal K; only the first 8 are logged)`, `ChunkSubmission: refused a retirement for chunk S (…)` | An error, never expected (a bug), the first 8 per command queue. The retirement ledger (#66) refused a hold (its ring slot belongs to an unretired chunk, or chunk `S` already retired: the object is kept until teardown, never released early; with `DXMT_RETIRE_RECOVERY`, #113, until the last chunk that may use it completed), a retirement (#91: not the next sequence, or not the token of this queue's submission's wait), or teardown's drain (#91: not the submission's drained token; the holds then go with the queue, `S` is 0); or the chunk submission refused to take back a token it didn't issue for its last wait. A refused retirement releases nothing. With `DXMT_RETIRE_RECOVERY=0` the retirement lines are these; with it on (the default), the lines below |
| `RetirementLedger: refused a retirement for chunk S (ring slot R, retired up to N, refusal K; only the first 8 are logged); recovered: retired up to M by sequence (C chunks with holds released), H refused holds released, P still refused[; ChunkSubmission: refused it too, recovered: retired the chunk it last waited for] (DXMT_RETIRE_RECOVERY)` | An error, never expected (#113), with the default `DXMT_RETIRE_RECOVERY`: **one line per failure** (`gw2::retireDiagnostic`). The ledger refused chunk `S`'s retirement and recovered with the completion its token proves: the chunks `N + 1 .. M` retired by sequence (`C` of them had holds), `H` refused holds released because their last chunk completed, `P` refused holds left (their chunks still in flight). `M` = `N` when the token was at or behind the ledger (nothing to release). When the submission refused the same token (an empty one is refused by both), the line ends with the submission's part instead of a second line. Counted with the lines above (the first 8 per queue) |
| `RetirementLedger: refused a retirement for chunk S (…); not recovered: its token proves no completion (empty or another queue's); the next chunk's recovers[; ChunkSubmission: refused it too, …] (DXMT_RETIRE_RECOVERY)` | The same error, when the refused token was empty or another queue's: nothing is known complete, so the ledger releases nothing; the submission's part says whether it retired the chunk its last wait proved complete (Metal 4: the ring slot's allocator resets). The next chunk's retirement recovers the ledger (the line below) |
| `RetirementLedger: chunk S follows the refused retirement before it (retired up to N); recovered: retired up to M by sequence (…), H refused holds released, P still refused (DXMT_RETIRE_RECOVERY)` (or `not recovered: …`) | Info (#113): a refusal while an earlier one still left the ledger behind (the next token catching up after an empty one, each later chunk of a longer failure): part of the same failure, no new error line. A recovery that moves the ledger ends the failure; the next refusal is a new error. Counted with the lines above |
| `RetirementLedger: released H refused holds once chunk S completed (DXMT_RETIRE_RECOVERY; logged once per queue)` | Info (#113), once per command queue: refused holds (logged above as refused holds) were released at a normal retirement, once the last chunk that may use them completed |
| `ChunkSubmission: refused a retirement for chunk S (ring slot R, retired up to N, refusal K; only the first 8 are logged); recovered: retired the chunk it last waited for (DXMT_RETIRE_RECOVERY)` (or `not recovered: it didn't last wait for this chunk, or retired it already`) | An error, never expected (#113): the submission alone refused its token (the ledger took it), and recovered by retiring the chunk its last wait proved complete. With `DXMT_RETIRE_RECOVERY=0`, the ledger's and the submission's refusals are separate lines, as before |
| `Caches: under <dir>/dxmt/ (DXMT_CACHE_DIR, instead of $(getconf DARWIN_USER_CACHE_DIR)dxmt/)` | (#134) Once per process, when `dxgi.dll` loads (before its first cache path resolves), with an absolute `DXMT_CACHE_DIR`. `<dir>` without trailing slashes |
| `Caches: DXMT_CACHE_DIR="<value>" isn't an absolute unix path; ignored, the caches stay under $(getconf DARWIN_USER_CACHE_DIR)dxmt/` | (#134) Warning, once per process, when `dxgi.dll` loads, with an empty or relative `DXMT_CACHE_DIR` |
| `Lifetime: pinned for the process before its first thread; FreeLibrary no longer unloads it (DXMT_PIN_MODULE)` | (#137) Once per DLL, at its first thread |
| `Lifetime: not pinned (DXMT_PIN_MODULE=0); FreeLibrary can unmap code its threads still run` | (#137) Once per DLL, at its first thread, with the pin off |
| `Lifetime: can't pin the module (error E); its threads may outlive FreeLibrary (DXMT_PIN_MODULE)` | (#137) Warning, once per DLL, if `GetModuleHandleExW` fails (`E` is `GetLastError`) |

### DEPTHVIEW and DEPTHSRV (#2)

They look for what makes fire and smoke draw dark smudges since `007a574`: GW2's soft particles read
the depth buffer, which no longer has `PixelFormatView` (so Metal compresses it).

`DEPTHVIEW` is written where DXMT makes a Metal texture view (`TextureView`, `src/dxmt/dxmt_texture.cpp`),
which happens once per view and allocation, never per draw. A tuple is (base format, view format,
texture type, size, usage, nil, d24).

| Field | Meaning |
|---|---|
| `base` | The texture's Metal pixel format |
| `view` | The view's Metal pixel format, without DXMT's swizzle bits (`R32X8X32` shows as `Depth32Float_Stencil8`) |
| `swizzle` | The view's swizzle (`0`, `1`, `R`, `G`, `B`, `A` per channel): `RGBA` for a plain view, `R001` for a depth view of a depth-stencil buffer (`R24_UNORM_X8_TYPELESS`, `R32_FLOAT_X8X24_TYPELESS`), `0R01` for its stencil view |
| `type` | The view's `MTLTextureType` (2 = 2D, 3 = 2D array, …) |
| `size` | The texture's mip 0 width × height |
| `usage`, `pfv` | The texture's `MTLTextureUsage` bits (1 read, 2 write, 4 render target, 16 pixel format view, 32 atomic), and whether `PixelFormatView` is among them (0: Metal may compress it losslessly) |
| `aspect` | The planes the view covers: `depth`, `stencil`, `depth+stencil`, `none` (not a depth/stencil view) |
| `nil` | 1 if `newTextureView` returned nil: the shader then reads nothing from that view |
| `d24` | (#266) 1 if the texture was created with an emulated D24 format (`R24G8_TYPELESS` or `D24_UNORM_S8_UINT`, whose `MTL_DXGI_FORMAT_EMULATED_D24` flag the views' formats share), which DXMT stores as `Depth32Float_Stencil8` like a D32S8 one. Set when the texture is created (with `DXMT_STATS` on or off, as the line is); a shared texture imported from another process shows 0 |

`DEPTHSRV` is checked where DXMT encodes a shader's resources into the argument buffer
(`encodeShaderResources`, `src/dxmt/dxmt_context.cpp`): each new render pass marks every SRV dirty,
so each texture a shader of the pass actually uses is encoded there at least once, and only the
shader's own bindings count. The front end notes the pass's depth-stencil texture when it sets up the
pass; the check is one pointer comparison per encoded texture, and it stops for the rest of a pass after
its first hit. With `DXMT_STATS=0` it isn't armed at all. A texture is recognised by its address, so a
new texture at a freed one's address isn't logged again. The check compares textures, not
subresources: a pass that writes one mip or slice while reading another also shows up.

| Field | Meaning |
|---|---|
| `format`, `size`, `pfv` | The depth-stencil texture's Metal format, mip 0 size, and whether it has `PixelFormatView` |
| `readonly` | The pass's read-only planes from the DSV flags (`depth`, `stencil`, `depth+stencil`, `none`). D3D11 only lets a plane be read while it's bound as depth if it's read-only, so `depth` or `depth+stencil` is the soft-particle case |
| `stage`, `slot` | The shader stage and SRV slot that reads it |
| `view`, `swizzled`, `aspect` | The SRV's Metal format (without swizzle bits), whether it's one of DXMT's swizzled formats, and the planes it covers |

### BG

`BG throttled=T/N share=S% bgsleep=avg/max fps=F reason=R policy=P`, only for a 2 s window in
which the background throttle engaged. **A `BG` line marks that window's `STATS`, `PACE` and `GPU`
lines as throttled: they aren't game performance.** From one process-wide sample fed by every
swapchain's throttle on the game's render thread: each Present adds its counts and its sleep under
one lock after it slept, and the section drains the sample under the same lock (#19), so
`throttled` never exceeds the Presents and `bgsleep` averages over the same window's Presents. A
Present falls into the window in which its sleep ended.

| Field | Meaning |
|---|---|
| `throttled` | Presents with the throttle engaged / all Presents in the window |
| `share` | The share of the window spent throttled (each Present-to-Present interval counts under the decision of the Present that started it) |
| `bgsleep` | ms the throttle slept per Present (all Presents of the window), avg/max |
| `fps` | The throttle's rate at the window's last Present; `0`: it had let go |
| `reason` | Why it last engaged: `minimized`, `foreground` (another process), `noforeground` (no foreground window, pid 0), `occluded`, `miniaturized` |
| `policy` | `DXMT_BG_POLICY` |

### PSO

`PSO builds= mru= lookups= equal= depth=avg/max new= topokept= lock=wait/held samelayout= nullshader= sameshader= samevb= sameib= srv=calls/slots/same/set/missed smp=calls/slots/set samefactor= samedss= nullrs= soset= blendcmd= dsscmd= rscmd=` (jdrly/dxmt #6, #146, #147, #206, #365):
the pipeline lookup on the render thread. Counts are per frame (encode-thread frames of the
window) unless noted; all contexts and all three pipeline caches (plain, geometry,
tessellation) together. Omitted when the window had no builds, lookups, `topokept`, `same…`
counts, shader resource or sampler calls, and none of #365's seven fields. Each context counts `builds`, `mru`, `topokept`, the
`same…` fields of #146 and #206, #147's `srv` and `smp` and #365's seven fields with plain increments and hands them over once per chunk, a deferred context at `FinishCommandList` (#149). #365's fields
live in `dxmt_gw2_setters.hpp` and always print together, zeros included.

| Field | Meaning |
|---|---|
| `builds` | Pipeline keys built (`InitializeGraphicsPipelineDesc`): one per pipeline change that reached a draw |
| `mru` | Of those, hits in the context's MRU (`DXMT_PSO_MRU`): no cache lookup |
| `lookups` | Lookups in the device's pipeline caches |
| `equal` | Key equality calls inside the caches (libc++ compares a node only when its full hash matches, so with the upstream hash every blend variant of a key costs one). The MRU's own compares are not counted |
| `depth` | Nodes in the looked-up key's bucket, average/max, over one lookup in 16 (counted per pipeline cache, across its threads; #28) |
| `new` | Pipelines created in the window (a total, not per frame) |
| `topokept` | Topology changes that kept the pipeline: `IASetPrimitiveTopology` keeps the current pipeline when the new topology has the same class (point, line, triangle) and the pipeline is a plain one (no GS, HS or DS). Always on since #363 dropped its switch, `DXMT_PSO_TOPOLOGY_KEEP` |
| `lock` | The caches' lock: time waiting for it / holding it (unlock included), ms per frame, one lookup in 16 timed and scaled |
| `samelayout` | (#146) `IASetInputLayout` calls with the layout already bound (null on null included) |
| `nullshader` | (#146) `XXSetShader(NULL)` calls on a stage that has no shader, all stages |
| `sameshader` | (#206) `XXSetShader` calls given the pointer the stage was last given while it still holds the shader bound from it, all stages |
| `samevb` | (#146) Vertex buffer slots set again with the same buffer, stride and offset (one per slot) |
| `sameib` | (#146) `IASetIndexBuffer` calls with the same buffer, format and offset (null on null included) |
| `srv` | (#147) `XXSetShaderResources`, all stages: calls, slots (the sum of their `NumViews`), slots whose bound view was the incoming one with a clear hazard bit, the ones the switch leaves (`same`; with the switch off, a slot in `missed`'s case set again counts too), slots that emitted a bind or an unbind (`set`), each per frame; then `missed`, a **window total**: bound slots given a view that can be an output while the slot's hazard bit was clear (the case `DXMT_SKIP_SAME_SRV` corrects) |
| `smp` | (#147) `XXSetSamplers`, all stages: calls, slots, slots that emitted a bind or an unbind, per frame |
| `samefactor` | (#365) `OMSetBlendState` calls whose blend factor is the context's, bit for bit (a null factor is 1, 1, 1, 1; `-0` for `0` is a change), whatever the blend state and sample mask |
| `samedss` | (#365) `OMSetDepthStencilState` calls with the state and the stencil reference the context has (null on null included) |
| `nullrs` | (#365) `RSSetState(NULL)` calls while no rasterizer state is set. `RSSetState` with the bound state already returns before it marks anything, so it isn't counted |
| `soset` | (#365) `SOSetTargets` calls, refused ones included |
| `blendcmd` | (#365) Blend factor and stencil reference commands the draws emit (`PreDraw`) |
| `dsscmd` | (#365) Depth-stencil state commands the draws emit |
| `rscmd` | (#365) Rasterizer state commands the draws emit |

With both switches off the numbers measure the upstream lookup, except that a kept topology change
(`topokept`) builds no key: `mru=0`, `lookups` = `builds` (give or take the chunk in flight at the window's edge).

The `same…` fields count with `DXMT_SKIP_SAME_STATE` on or off. With it on, the calls
`samelayout` and `nullshader` count no longer invalidate the pipeline, so `builds` and `REBIND same`
fall by the share of them that a draw followed; with it off, they say how many there are to save.
The calls `sameshader` counts never invalidated the pipeline: the switch only saves their
`QueryInterface`, so `builds`, `samelayout` and `REBIND` read as before #206.

`srv` and `smp` count with `DXMT_SKIP_SAME_SRV` on or off. Slots a call is `slots` / `calls`. Wide
calls with `same` close to `slots` are what the switch saves; narrow calls that mostly `set` leave it
little to do. `missed` at 0 through play says the hazard-bit correction never acts in GW2. `DXMT_SKIP_EMPTY_SLOTS`
changes none of these numbers: `slots` still adds each call's `NumViews` and `NumSamplers`, and the
slots it doesn't visit would have moved no counter.

#365's fields have no switch of their own. A draw emits one command for each marked state, so
`blendcmd`, `dsscmd` and `rscmd` are what the marks cost. A new render pass marks all three too, so a
skip saves at most the `same…` count, and fewer where a pass begins before the next draw. Since #369,
with `DXMT_SKIP_SAME_STATE` on, the `samefactor` calls that also keep the blend state and sample mask
mark nothing, and neither do the `samedss` calls (a state object that isn't DXMT's falls through to
upstream's path, and `samedss` may still count it). The commands can fall by fewer than those calls: a
draw emits one command for any number of marks, and a changing call before the draw marks again.
`RSSetState(NULL)` still marks on every call. A `same…` count under a tenth of its command count says a skip in that
setter would save little. `soset=0.0` in every window says GW2 calls `SOSetTargets` fewer than once in 20 frames, not that it never does. A deferred context's
commands count when it records them, not when the immediate context executes its list.

### RING

`RING chunks= occupancy=avg/peak stalls= stalled= ms=avg/max` (#8): the chunk ring the render
thread commits into. A chunk is in flight from `CommitCurrentChunk` until the finish thread has
seen its command buffer complete (waiting to encode, encoding, on the GPU, or done but not yet
retired). A line holds whole frames only: a frame's totals join the window at the next frame's
first commit, so it can land one window late, and "per frame" divides by the frames the line
holds, not STATS' `frames`. No line in a window without commits.

| Field | Meaning |
|---|---|
| `chunks` | The ring's size, upstream's 32; at most `chunks` − 1 are in flight |
| `occupancy` | Chunks in flight right after each commit: the mean over the window's commits, and the peak (high-water mark). A peak of `chunks` − 1 means the ring filled |
| `stalls` | Commits that found the ring full and blocked, per frame |
| `stalled` | Frames in the window with at least one ring stall |
| `ms` | Time blocked on a full ring, ms per frame (avg over the window's frames), and the longest one frame's total. Part of STATS' `commit`, which also counts the non-blocking commits' tiny cost |

### PRESENT

`PRESENT presented=avg/p95/max aftergpu=avg/max nogpu= missed= starved= target=NxR n= dropped= lost= drawwait=avg/max early= inuse= nodrawable=`

When the drawables reached the screen (#7). Just before each present the encode thread adds a
presented handler to the drawable (unix call 148, `MTLDrawable_trackPresented`); the handler
records the drawable's `presentedTime` together with the time the present was encoded (the unix
side's `CACurrentMediaTime()` right before `presentDrawable*`), in a ring of 64 on the unix side.
Since #224 the record also carries the drawable texture's IOSurface id and whether the surface was
in use, read in the same call (no bridge call more, and none without `DXMT_STATS`).
The encode thread collects the finished records at the next present, without waiting (a trylock;
if a handler holds the ring, they come next time). The line covers the records collected in the
window, so it trails the frames by a present or two. Off with `DXMT_STATS=0` (no handlers then).

| Field | Meaning |
|---|---|
| `presented` | `presentedTime` minus the present's encode time, avg/p95/max ms over the shown frames: the queue to the screen. With `vsync+after` it includes the minimum duration |
| `aftergpu` | `presentedTime` minus the frame's last GPU end that DXMT records, avg/max ms: the wait for the vsync and the compositor after the GPU finished. Each chunk records its last command buffer's end. On Metal 3 with the present split that is the present buffer's (#224 corrected this text, which said the opposite). On Metal 4 it is the chunk's last commit's: after a present, the present's, or with `DXMT_MTL4_TIMESTAMP_REUSE=0` the empty command buffer for timestamp queries. With `DXMT_MTL4_PRESENT=mtl3` it is the Metal 3 present buffer's, whose record follows the chunk's commits (#227). The GPU ends are kept per frame until the frame's record is joined (up to 2048 frames). A record whose frame the finish thread hasn't finished yet is joined in the next window, so a few frames can count in the window after the one they were shown in |
| `nogpu` | Shown frames left out of `aftergpu`: no GPU end recorded for the frame (or only `GPUEndTime` 0), still unfinished a window later, or a GPU end that isn't before `presentedTime` (should stay near 0) |
| `missed` | Refreshes skipped between two consecutive shown frames beyond the `target`, when the later frame had been encoded **before** the earlier one reached the screen: it was queued and still missed the vsync (the GPU or the compositor was late) |
| `starved` | The same skipped refreshes when the later frame was encoded **after** the earlier one reached the screen: the game or the encode thread delivered it late, or its deadline (encode time + `DXMT_PRESENT_DEADLINE`) lay past the next vsync |
| `target` | `N`x`R`: the refreshes a frame is meant to stay on screen times the refresh period in ms. `N` is 1 at a plain vsync and 2 or 3 for a 30 or 20 fps cap on 60 Hz. With the frame limiter (`vsync+limiter`) it is the limiter interval in refreshes, such as `1.20` for a 50 fps cap on 60 Hz, whose frames alternate between one and two refreshes. `missed=- starved=- target=-` with display sync off, where there is no vsync grid |
| `n`, `dropped` | Records collected, and drawables with `presentedTime` 0 (never shown). A dropped frame isn't paired with its neighbours |
| `lost` | Records the ring or the collector dropped because they weren't collected in time (should stay 0) |
| `drawwait` | (#224) The present pass's GPU start minus the present's encode time, avg/max ms over the shown frames whose pass time is known: how long the pass waited before it drew into the drawable. The finish thread gives each frame's present pass its own span: on Metal 3 the present buffer (with `DXMT_PRESENT_SPLIT=0`, the chunk's whole last buffer), on Metal 4 the pass's commit (with the split off, the frame's work is in it too), and with `DXMT_MTL4_PRESENT=mtl3` the Metal 3 present buffer. `drawwait=-` when no shown frame had one |
| `early` | (#224) Shown frames whose present pass ended on the GPU before the surface's previous frame left the screen. The surface is the drawable texture's IOSurface id. Its previous frame left the screen when the next shown frame after it was presented, by the layer's own `presentedTime`. So the pass drew into a surface the display may still have been showing. A frame is left out when a time is unknown and when its surface is seen for the first time. A gap in the frame numbers (a lost record) starts every surface's history over, since the missing frame may have shown on any of them. With three drawables at a locked 60, a frame's surface last showed the frame three before it |
| `inuse` | (#224) Drawables, shown or dropped, whose surface `IOSurfaceIsInUse` reported in use when the present was tracked (after `nextDrawable`, and on Metal 4 after `waitForDrawable`, before the pass's commit) |
| `nodrawable` | (#324) Presents since the last `PRESENT` line whose `nextDrawable` returned nil (its timeout, or a drawable size of zero), counted with `DXMT_PRESENT_SKIP_NIL` on or off. 0 in a normal session. A window that prints no line (no record came) leaves its count to the next line |

With a whole `N`, each gap is rounded to whole refreshes and whatever lies beyond `N` counts. With the
frame limiter, the gaps are counted against its cadence instead: each gap's lateness against the
limiter interval adds up (never below 0), and each time the sum reaches a refresh (less 0.25 ms
for `presentedTime` jitter), that is one skipped refresh. A steady 30 fps under a 50 fps cap on
60 Hz therefore counts about 4 skipped refreshes in 5 frames, and a steady 50 counts none. On a
120 Hz display some caps, such as 103 fps, put a frame's legitimate wait within 0.25 ms of a
refresh, and those can now and then count one skipped refresh too many.
Deadlines aren't anchored to the vsync grid yet;
that comes after the deadline A/B (`DXMT_PRESENT_DEADLINE` default, `=8`, `=12`) is measured with
this line.

### COMPILE

Shader and pipeline compiles (jdrly/dxmt #5). GW2 creates shaders just before it draws with
them; DXMT compiles each shader variant and each pipeline on its compile workers, and the encode
thread waits in `GetPipeline` when the draw that needs a pipeline is encoded before the
pipeline is built. A frame with such waits is a hitch DXMT causes.

`COMPILE variants= air=hit/miss pso=hit/miss built= failed= build=shader:ms/max pipeline:ms/max
queue=now/max threads= wait=Nx ms/max slow= [waitcause=queued:N/ms,variantq:N/ms,variant:N/ms,building:N/ms[,other:N/ms]]
[variant=lock:N/ms/max,air:…,lib:…,fn:…,xlate:…,store:…] [promoted=N]`

Counts are **totals in the 2 s window**; the `COMPILE frame=` line below has them per frame. Times are ms. Without `DXMT_STATS` nothing is counted or timed (no clock reads).

| Field | Meaning |
|---|---|
| `variants` | New shader variants (a shader with a new input layout, blend or output setup): each one is a compile task |
| `air` | DXMT's AIR disk cache (`DXMT_SHADER_CACHE`): variants loaded from it / compiled by airconv (a cache entry Metal refuses counts as a miss) |
| `pso` | DXMT's in-memory pipeline caches, at draw time on the render thread: lookups that found a pipeline / new pipelines (each one is a compile task). Hits in a context's MRU (`DXMT_PSO_MRU`) never reach the caches and aren't counted here; the `PSO` section counts them as `mru` |
| `built`, `failed` | Pipelines Metal built (render, compute, geometry and tessellation emulation), and failed builds |
| `build` | Compile-worker time: `shader` = AIR cache lookup or airconv compile plus `newLibrary`/`newFunction`, total/max per variant; `pipeline` = `newRenderPipelineState`/`newComputePipelineState`, total/max per pipeline. Workers run in parallel, so totals can exceed the window |
| `queue` | Compile tasks submitted and not yet finished (variants and pipelines, those waiting for their shaders included): now / max in the window. A device's teardown takes the tasks it settles unrun out too (#114), so a later device starts from 0 |
| `threads` | Compile workers (the pool starts with 2 and grows while all of them are busy) |
| `wait` | The encode thread's waits in `GetPipeline` for a pipeline that wasn't ready: count, total ms, max ms. A ready pipeline costs no wait and isn't counted |
| `slow` | Frames whose waits reached `DXMT_COMPILE_WAIT_MS` |
| `variant` | (W0) Only in a window with variant builds: their stages, each count / total ms / max ms, elapsed on the compile workers (waits and compiler services included; not CPU time). `lock`: waiting for the AIR cache reader's lock (one reader, shared by all workers); `air`: the AIR read; `lib`: `newLibrary`; `fn`: `newFunction`; `xlate`: airconv's translation, on an AIR miss; `store`: writing the new AIR (its lock included). Warm jobs (#88) aren't counted here |
| `promoted` | (C2) Only with `DXMT_COMPILE_DEMAND=1`: compile jobs a demand moved ahead (a waited-for pipeline and its unfinished variants, each once). Under the declared policy `queued` waits also include a pipeline waiting for its variants, unqueued (its state stays `queued` until a worker starts it) |
| `waitcause` | (#46) Only in a window with waits: the same waits by what the waited-for pipeline task was doing when the wait started, count / total ms. `queued`: submitted, no worker had started it (behind other compile tasks). `variantq`: started, parked on its vertex or pixel shader variant, and that variant was still queued. `variant`: parked on a variant that was compiling (or between the two). `building`: inside Metal's pipeline build (`newRenderPipelineState`/`newComputePipelineState`). `other`: not classified (submitted while `DXMT_STATS` was off, or done but not yet flagged); shown only when non-zero. The counts add up to `wait`: both come from one drain of the per-cause counters, so a wait finishing during the drain lands in one window for both |

**`COMPILE frame=N wait=Nx ms/max queue=Q variants= air=hit/miss pso=hit/miss built= failed=
build=shader:ms pipeline:ms created=N/min/max cause=queued:N,variantq:N,variant:N,building:N,other:N longest=<cause>
lead:ms queue:ms parked:ms build:ms varq:ms varc:ms depth:N [dropped=D]`** (with
`DXMT_STATS`): a frame whose encode-thread
waits in `GetPipeline` added up to at least `DXMT_COMPILE_WAIT_MS` (2 ms): their count, total
and longest wait, and the compile queue when the next frame's encoding started. `variants` to
`build` are the section's fields, counted on all threads while the encode thread was on this
frame (from the start of its encoding to the start of the next frame's). The render thread
records ahead of the encode thread, so a variant or lookup can belong to a later frame of the
game; the counts say what was compiling during the hitch, not which draw asked for it. At
most one line per 200 ms; `dropped` = qualifying frames since the last line that weren't logged
(`slow` in the section counts them all). The line is written when the encode thread starts the
next frame. Nothing is skipped: the draw still waits for its pipeline.

`created` (#160): the shaders whose first variant was made while the encode thread was on this
frame (counted like `variants`), and the shortest and longest time, ms, from each one's creation to
that first variant: how much earlier its compile could have started if it began at `CreateShader`
instead of at the first draw that needs it. A shader is created once per device and bytecode (a
later `CreateShader` of the same bytecode gets the same shader), after DXBC parsing. A variant
taken from the shared results (`DXMT_WARM`) counts too. `created=0` when there were none. The
other half of that question, what a Metal 4 specialization of a pipeline built without its color
state costs, is `tests/gw2/mtl4_specialize_test.m`'s benchmark.

`cause` and `longest` (#46): the frame's waits by cause (as `waitcause`), and the timeline of its
longest wait's pipeline task, ms, `-` where not known:

| Field | Meaning |
|---|---|
| `lead` | From the pipeline's submission (on the render thread, when its draw was recorded) to the start of the wait: how much head start the compile had |
| `queue` | From submission until a worker first started the task |
| `parked` | Time the task spent parked on its shader variant |
| `build` | Metal's pipeline build (0 or close to it when Metal's own shader cache has it) |
| `varq`, `varc` | The variant it was last parked on: its time in the queue, and its compile (AIR cache lookup or airconv, `newLibrary`, `newFunction`) |
| `depth` | Compile tasks submitted and not finished when the wait started |

The stamps (#46) cost one clock read per task submission, start, park, build and completion, and
only with `DXMT_STATS`. Since C1 the compile service (`src/dxmt/dxmt_compile_service.hpp`) owns the tasks'
records: their state (queued, running, parked, building, complete, and what a task is parked on) is
kept with `DXMT_STATS` off too, a few atomic stores per task; the timestamps and the classification
above are unchanged and still need `DXMT_STATS` from the task's submission.

### CMDS

`CMDS cb= cbwhy=k:v,… close=k:v,… getflush=k:v,… getskip=k:v,…` (jdrly/dxmt #4). Why the game's render
thread commits chunks (command buffers) and closes encoder passes. Counted with plain increments in
the immediate context and handed over once per chunk (`getflush` and `getskip`: a relaxed atomic add
per poll); with `DXMT_STATS=0` nothing is counted. `cb`
and `cbwhy` come from one drain of the totals, so they always agree.

| Field | Meaning |
|---|---|
| `cb` | Chunks committed per frame, the sum of `cbwhy` (should match STATS `cb`) |
| `cbwhy` | Commits per frame by reason; reasons that didn't occur are left out, `other` is always shown and should stay 0 |
| `close` | Encoder passes (render, compute, blit) closed per frame, by what closed them |
| `getflush` | `GetData` calls per frame that found their query unresolved and flushed (without `DONOTFLUSH`, or a stalled poll), by query: `event`, `occlusion`, `timestamp`, `disjoint` (#158). The same polls STATS `stall` counts as a window total; a flush commits only when the chunk has work, and those commits are `cbwhy` `getdata` |
| `getskip` | The same polls whose flush `DXMT_GETDATA_SKIP_FLUSH` skipped because the query's chunk was already committed (`timestamp`, `disjoint`) |

`cbwhy` reasons. The issue's `query` is `occlusion` + `timestamp`. A commit counts once, under the
outermost reason (a staging `Map` that waits commits through `Flush()` as `map`).

| Key | The commit |
|---|---|
| `flush` | The game's `Flush`/`Flush1` (and D3D10's) |
| `getdata` | `GetData` without `DONOTFLUSH` on a query that isn't ready (except the polls `DXMT_GETDATA_SKIP_FLUSH` lets go: CMDS `getskip`), or an event query that stalls (after 64 polls `DONOTFLUSH` is ignored), or a timestamp query that stalls the same way in `DXMT_TIMESTAMP_MODE` `estimate` (see [TIMESTAMP](#timestamp)) |
| `map` | `Map` of a staging resource that has to wait for the GPU |
| `occlusion`, `timestamp`, `event` | Speculative (`promote_flush`): the next pass change after an occlusion, timestamp (or timestamp-disjoint), event query `End` |
| `staging`, `readback` | Speculative: after a staging → staging copy, after a device → staging copy (readback) |
| `cmdlist` | Speculative: after `ExecuteCommandList` of a list that ended a query or copied to staging |
| `present` | Present (an occluded one too) |
| `fence`, `keyedmutex`, `idle` | `ID3D11Fence` Signal/Wait; `AcquireSync`/`ReleaseSync`; `WaitUntilGPUIdle` (resize, fullscreen switch) |
| `other` | None of these: a commit path nobody attributed (a bug in the counting) |

`close` keys: `render` (a draw needs a render pass), `compute` (a dispatch or a UAV clear), `blit`
(a copy or update), `targets` (`OMSetRenderTargets*`), `clear`, `resolve`, `query` (event/timestamp
`End`), `flush` (Flush, fences, keyed mutex, `WaitUntilGPUIdle`), `present`,
`state` (`ExecuteCommandList`, `SwapDeviceContextState`), `upscale` (MetalFX through the context
extension), `copy` (depth-stencil copy to or from staging), `other`.

### ENCODE

`ENCODE draws= dispatches= tile= pso= useres= blitcmds= enc=k:v,… perchunk=avg/max loadMB=… storeMB=…
refuse=k:v,… d24bias= d24slope= deadstoreMB=color:… unusedMB=depth:…,stencil:… passes=depth:…,stencil:… elidedMB=depth:…,stencil:… elided_passes= no_ds_builds= no_stencil_passes= no_stencil_builds= no_stencil_fallback=` (jdrly/dxmt #4, #266, #389, #412, #414). What the encode thread encodes, per frame. The command counts are
plain increments decided at compile time; the encode thread hands its totals over once per chunk.
With `DXMT_STATS=0` nothing is counted.

| Field | Meaning |
|---|---|
| `draws`, `dispatches` | Draw and dispatch commands encoded, DXMT's internal ones (clears, emulation) included |
| `tile` | Tile dispatches (tile barriers inside a render pass) |
| `pso` | Render and compute pipeline binds |
| `useres` | `useResource` commands (render and compute) |
| `blitcmds` | Blit commands |
| `enc` | Metal encoders per frame by type, as encoded after the optimizer's merges: `render`, `compute`, `blit`, `clear`, `resolve`, `present`, `upscale`, `event` (signal/wait), `timestamp` |
| `perchunk` | Encoders per chunk: average, and the most in one chunk |
| `loadMB`, `storeMB` | Attachment bytes per frame (MB = 10⁶) loaded (`Load` action) and stored (`Store`, plus resolved targets), by aspect `color`/`depth`/`stencil`: render area × layers × texel size × samples. Uncompressed, an upper bound (lossless compression moves less); clear and resolve passes included, the present pass not |
| `refuse` | Why the encoder optimizer (`checkEncoderRelation`) didn't merge, per frame. Per render → render pair it tried: `target` (different targets, planes, read-only flags, array length: the usual case), `argbuf` (argument buffers in different blocks), `load` (the later pass clears or doesn't load), `store` (the earlier pass doesn't store), `vfence` (the later pass's vertex stage waits for the earlier one's fragments). For any pair: `dep` (a data dependency ends the search) and `sync` (an event or timestamp encoder ends it) |
| `d24bias`, `d24slope` | (#266) Per frame, the game's triangle draws into an emulated D24 depth target (`DEPTHVIEW`'s `d24=1`) with a rasterizer state that has a nonzero `DepthBias` (`d24bias`, whatever its slope), or only a `SlopeScaledDepthBias` (`d24slope`). DXMT hands the bias to Metal unchanged, and Metal scales the constant bias of such a target, stored as `Depth32Float_Stencil8`, by the primitive's depth exponent instead of D3D's 1/(2²⁴−1): athei's `7429bb9` puts it at 0.25, 0.5 and 2 times D3D's at depths 0.125, 0.25 and 1.0. These two fields say whether GW2 reaches that case at all. Counted by the immediate context, not the encode thread: when it applies the rasterizer state (at each new render pass and each `RSSetState`) it notes whether the pass's draws get such a bias, and each draw then costs one branch on that note. Triangles are judged by the topology the game set (triangle lists and strips, with or without adjacency, and patch lists), not by a geometry or domain shader's output. Internal draws (clears, emulation) and deferred contexts' draws aren't counted |
| `deadstoreMB` | (#389) Colour attachment bytes per frame (MB = 10⁶, same formula as `storeMB`, excluding resolved targets) stored by a render pass whose next use in the chunk is a clear of the whole target: either a standalone clear pass or a clear already folded into a later render pass's `LoadActionClear`, found during `checkEncoderRelation`'s scan. Counts only, no action changes |
| `unusedMB` | (#389) Depth and stencil attachment bytes per frame (MB = 10⁶) loaded and stored by render passes where every draw had that plane's test and write off (`DepthEnable` off or `ALWAYS` with zero write mask; `StencilEnable` off or both faces `ALWAYS` with zero write mask or `KEEP` on pass and depth-fail). A plane whose `load_action` is `Clear` (a folded clear) is left out because dropping it would lose the clear. Internal passes, unsupported pipelines and DSV reads through an SRV count both planes as used. Pixel shader depth and stencil outputs count as uses of their planes. Tracking runs with either stats or elision on |
| `elidedMB` | (#412) Depth and stencil load plus store bytes removed per frame in decimal MB, using the same uncompressed estimate as `loadMB`. Excludes stores already discarded by the relation scan. The other attachment counters describe the resulting pass |
| `elided_passes` | (#412) Passes per frame that omit the DSV, omit just stencil or discard at least one unused plane. No extra pass splits |
| `no_stencil_passes` | (#414) Depth-only passes per frame where I detached stencil. Included in `elided_passes` and the stencil part of `elidedMB` |
| `no_stencil_builds` | (#414) Metal pipeline builds per frame for depth-only variants, including speculative builds. Cache hits add nothing |
| `no_stencil_fallback` | (#414) Eligible passes per frame kept intact because at least one depth-only pipeline was pending or failed |
| `no_ds_builds` | (#412) Metal pipeline builds per frame originating from no-DS variant requests, including speculative builds for passes later kept intact. Cache hits add nothing |
| `passes` | (#389) Surviving render passes per frame (after the optimizer's merges) that carry a depth attachment (`depth`) and a stencil attachment (`stencil`), so `unusedMB` and the depth and stencil parts of render-pass `loadMB` and `storeMB` can be read as pass counts |

### TIMESTAMP

`TIMESTAMP mode= ends= disjoint= kept= saved= clamped= tsspan=avg/max` (jdrly/dxmt #24): GW2's GPU
timestamp queries and what `DXMT_TIMESTAMP_MODE` did with them. Counts are per frame (encode-thread
frames of the window). No line in a window without timestamp queries.

DXMT samples no GPU counter for a timestamp: the value is a command buffer's GPU end time. In `exact`
mode (upstream) each `End` therefore closes the open encoder pass and asks for a commit at the next
pass change, so each query gets a buffer of its own (in busy Lion's Arch, CMDS showed
`cbwhy=timestamp:34 close=query:30`). `estimate` leaves the pass open and marks the
query at its position in the chunk's encoder list (2 × the encoders closed before it, + 1 inside an
open pass). When the chunk's command buffer completes, the finish thread sets the query to the
buffer's GPU start + (end − start) × the query's share of the buffer's positions, as if each encoder
took the same GPU time. With the present split, a chunk has two buffers, and a query reads the one
its position falls in (at the split point: the first buffer's end). A value is never below one
handed out before it on that queue's finish thread (the rule `exact` already has), so the values are
monotonic. `estimate` asks for no commit: a frame's queries resolve when its last chunk has finished
(at Present, a Flush, or a GetData that flushes), about a frame later than `exact`'s.

Progress for a game that only polls: in `exact` the draw after a timestamp opens a new pass, which
commits the query's chunk. `estimate` keeps the pass, so a timestamp query counts its
unresolved `GetData(DONOTFLUSH)` polls while its chunk is still the one being recorded, and after 64
of them (the stall rule event queries already have) such a poll flushes: the chunk is committed and
CMDS counts it as `getdata`. `DONOTFLUSH` polls of a query whose chunk is already committed never
flush, and with `DXMT_GETDATA_SKIP_FLUSH` (#158) neither do polls without it: a game that polls without
`DONOTFLUSH` flushes once, at its first unresolved poll while the query's chunk is being recorded.

A timestamp-disjoint query (`Frequency` 1 GHz, `Disjoint` FALSE, as upstream) signals no event in
`estimate`. It becomes ready when the chunk it ended in has finished on the finish
thread, which resolves that chunk's timestamps first, so the game never sees a frame's disjoint data
before its timestamps. A Flush commits that chunk even without other work in it, and the event
queries' stall rule (64 unresolved polls) makes a polling `GetData` flush.

| Field | Meaning |
|---|---|
| `mode` | `DXMT_TIMESTAMP_MODE` in effect |
| `ends`, `disjoint` | Timestamp and timestamp-disjoint query `End`s (all modes) |
| `kept` | `End`s that found an encoder pass open and left it open (`estimate`; `exact` closes it and CMDS counts `close=query`). A disjoint `End` counts only where `exact` would signal an event (work since the last one) |
| `saved` | `estimate` only: pass changes at which `exact` would have committed for a timestamp and nothing was committed, i.e. command buffers saved. A pass change inside an explicit commit (Flush, Map, GetData, fence, `WaitUntilGPUIdle`) isn't counted, since that commit follows. An estimate: CMDS `cb` in `exact` against `estimate` is the measurement |
| `clamped` | Queries whose value was raised to an earlier one to stay monotonic (finish thread) |
| `tsspan` | Per frame, the last timestamp value minus the first (what the game sees from its first timestamp of the frame to its last), avg/max ms over the frames whose queries resolved in the window, in every mode; `unavailable` if none. Compare with `GPU gpuspan`: `exact` and `estimate` should be close |

Not covered: a deferred context's command list with timestamp queries still commits in `exact`
(as upstream); in `estimate` it no longer asks for a commit for them.

### MAP

`MAP fast= calls= ms= renames= created= grown= dropped= queued= queued.mb= queued.age= [swept= swept.mb=] <kind>.<op>=calls/ms …` (jdrly/dxmt #25, #251, #265).
The game's `Map` and `Unmap` calls on the immediate context, per frame, by what they map and how.
Every call is counted. With `DXMT_MAP_FAST`, fast-path buffer calls (`Map`, `Unmap`, and one-call
`UpdateSubresource`, including its `copy` phase, #390) are sampled 1 in 64 and scaled by 64; every
other call (staging, textures, unmappable, and all calls with `DXMT_MAP_FAST=0`) is timed on every
call and never scaled (#390). A timed call costs two clock reads (three for a timed one-call
`UpdateSubresource`, covering both the map and copy phases), and in Wine each is a crossing into its
unix side (`QueryPerformanceCounter`, about 52 ns headless under the engine; #28). The 1 in 64 is
pseudo-random, so repeating sequences (Map/Unmap pairs, kinds in turn, a rename every n maps) are
sampled evenly. Since #150 and #390 the two lines time the same calls: when `PACE` times a call,
`MAP` takes that interval instead of reading the clock again, so it starts before the device lock is
taken. Only a nested call that the outer `PACE` scope doesn't time is timed by `MAP` alone, from
after the lock. Every interval loses the clock's own cost (`clockfloor` on the startup line), so an
empty `Unmap` reads near 0 ms instead of one clock read, and a bucket can read a hair below 0. Counted
with plain increments in the immediate context and handed over once per chunk; with `DXMT_STATS=0`
nothing is counted. Deferred contexts' maps aren't in it. The `queued` fields (#251) come from a list of
the live dynamic buffers and linear textures that DXMT keeps with `DXMT_STATS` or `DXMT_RENAME_TRIM` on
(a resource enters it when it is created and leaves when it is destroyed). A thread of their own, `dxmt-rename-queues`,
started with the first listed resource, sleeps 2 s between walks. A walk takes each resource's lock in
turn, sweeps its queue with `DXMT_RENAME_TRIM` on (#265), adds up what stays, and holds the list's lock for 256 resources at a time, which is what
creating or destroying a resource can wait for. The `MAP` line shows the last finished walk's totals;
the presenting thread does no walking. A resource destroyed during a walk can make that walk miss one other resource. `Map`
itself does nothing new for them; the immediate context stores its sequence id once per chunk.

| Field | Meaning |
|---|---|
| `fast` | `DXMT_MAP_FAST` (1 or 0) |
| `calls`, `ms` | All of `MAP`'s `Map` and `Unmap` calls per frame (`copy` is part of an `UpdateSubresource` already counted as `discard`/`nooverwrite` plus `unmap`), and the summed time of all buckets including `copy` (ms per frame; sampled 1 in 64 and scaled by 64 for fast-path buffer calls and `copy`, exact and unscaled for staging, textures, unmappable, and `DXMT_MAP_FAST=0`). Both `calls` and `ms` match `PACE`'s `map` (#150, #390) |
| `renames` | Map(`WRITE_DISCARD`)s per frame that used up the buffer's page and took a new allocation (the others step to the next suballocation of the page) |
| `created` | Of those, the ones that found no free allocation and made a new Metal buffer, per frame (should be near 0 after the first seconds) |
| `grown`, `dropped` | Window totals: renames that doubled a buffer's page (`DXMT_MAP_FAST`), and renames that dropped free allocations instead of reusing them (smaller pages after growth, a default-usage buffer's first allocation) |
| `queued`, `queued.mb`, `queued.age` | (#251) At the last walk (walks are 2 s apart), not per frame: the allocations waiting in the rename queues of every live dynamic buffer (dynamic textures that `Map` through a buffer included) and dynamic linear texture, their bytes in MB (10⁶ bytes, as `RESIDENCY`'s `mb`: a buffer's whole page, a linear texture's image), and the oldest one's age in sequence ids (chunks): the immediate context's sequence id at its last commit before the walk ended, minus the id the allocation was given back in. 0 when nothing is queued. Reuse doesn't shrink a queue: a rename takes one allocation for each it gives back, and drops others only when they no longer fit (`dropped`), so a buffer keeps the queue of its busiest moment until it's destroyed. Counted are the allocations the GPU may still use too (given back within the last few chunks) and the ones a deferred context's command list gave back; a resource's current allocation isn't. Read next to `RESIDENCY`'s `mb`: `queued.mb` is the memory a trim of the queues could give back at most, and a large `queued.age` means queues no `Map` reaches any more |
| `swept`, `swept.mb` | (#265) Only with `DXMT_RENAME_TRIM` on, so with it off the line is as before. Window totals: the allocations the sweeps gave back, and their bytes in MB (as `queued.mb`). `queued` counts what stays after them |
| `<kind>.<op>` | A bucket that had calls: calls per frame / ms per frame. Kinds: `cb`, `vb`, `ib`, `buf` (dynamic-usage buffers by bind flag: constant, else vertex, else index, else other), `dcb`, `dvb`, `dib`, `dbuf` (default-usage buffers by the same flags: their maps are `UpdateSubresource`'s, a whole-buffer update is a `discard`), `tex` (dynamic texture), `lintex` (dynamic linear texture), `staging` (staging buffer or texture), `other` (nothing `Map` maps). Ops: `discard` (`WRITE_DISCARD`), `nooverwrite`, `read`, `write`, `readwrite`, `invalid` (another map type), `unmap`, `copy` (the `UpdateSubresource` copy on the fast path, e.g. `dcb.copy`, sampled 1 in 64 and scaled by 64; #390). Fast-path buffer buckets (`cb..dbuf` with `DXMT_MAP_FAST` on) are sampled 1 in 64 and scaled by 64; `tex`, `lintex`, `staging`, `other`, and all buckets with `DXMT_MAP_FAST=0`, are timed every call and never scaled |

`UpdateSubresource` of a buffer counts as one `Map` and one `Unmap`, as in `PACE`. With
`DXMT_MAP_FAST` an update on the fast path makes neither call (#145), and the
immediate context counts the two itself. On one 1-in-64 draw (scaled by 64), `UpdateScope` times
both the map phase (from after the device lock to before the copy, put on `dcb.discard` or
`dcb.nooverwrite`) and the copy phase (`updateContents`, put on `dcb.copy`, #390), adding both to
`PACE`'s `map` so `MAP`'s `ms` matches `PACE`'s `map`. `dcb.unmap` keeps its count and reads 0 ms
for those updates, and `MAP`'s `calls` stays at two per update (it doesn't count `copy` again). Reading it: the
bucket with the most calls is the path to look at. `dcb.discard` + `dcb.unmap` would be bgfx's
uniform upload (`UpdateSubresource` of a default-usage constant buffer per draw); `cb.discard` the
game's own `Map(WRITE_DISCARD)` of a dynamic constant buffer; `staging.read` readbacks, whose GPU waits are in
`STATS`' `sync`. An A/B of `DXMT_MAP_FAST=1` and `=0` compares `MAP`'s `ms` and `PACE`'s `map` per
call; `renames` falls with growth, `created` should stay near 0 in both.

### READBACK

With `DXMT_STATS` on, the first blocking staging `Map` fence wait after the previous sample
goes into the next eligible stats report (#409). I keep one pending sample across devices and
print at most one line every 2 s and 128 per session. `HITCH` and `STATS` still count every wait.
A `DO_NOT_WAIT` call that returns `DXGI_ERROR_WAS_STILL_DRAWING` records nothing.

```
READBACK frame=15 kind=tex2d format=28 size=16x8x1 bytes=512 seq=73 map=read flags=0 coherent=70 required=73 flush=map wait.ms=49.125 age.frames=3 age.ms=1.250
```

- `frame` is the frame of the Map. `kind` (`buf`, `tex1d`, `tex2d`, `tex3d`), numeric DXGI
  `format`, `size` and `bytes` describe the last GPU copy into that staging subresource. Texture
  sizes are the source region in texels and bytes exclude row padding, counting whole blocks
  for compressed formats. Buffers use format 0 and width in bytes, including 4 for a structure count.
- `seq` is the copy's chunk sequence. `age.frames` and `age.ms` run from queuing the copy to
  entering Map, before its flush and wait. Deferred copies start at command list execution.
  Each list retains source descriptions for its last 32 staging writes. Earlier ones report
  `kind=unknown` and zero format, size and bytes while keeping their sequence and timing.
- `map` is `read`, `write` or `readwrite`. `flags` is the effective decimal mask.
  `coherent` is the completed sequence seen by Map and `required` its fence target, which can
  be later than `seq` for a write. `flush=map` means Map committed a chunk, `none` that Flush
  left the sequence unchanged. `wait.ms` times only the fence wait counted in `sync`.

With `DXMT_STATS=0` the cached switch skips source inspection, timestamps, sample capture and logging.

### REBIND

`REBIND skip= binds= same= samepct= skipped=` (jdrly/dxmt #30). The D3D11 draw path's pipeline
binds on the encode thread, per frame. A draw binds its pipeline whenever the pipeline state changed
on the render thread (or a new render encoder started); `same` are the binds whose pipeline the
render encoder already had bound. Each encoder tracks the pipeline its own command list bound last:
a new encoder starts with none, and any other pipeline bind encoded into it (a clear or copy pass's,
the tile barrier's and its restore) clears it. Merging two render passes later only puts the earlier
pass's commands in front of the later one's, which starts with its own bind, so the tracking stays
exact. Counted with plain increments on the encode thread and handed over once per chunk; with
`DXMT_STATS=0` nothing is counted (the skip still acts). Not logged in a window without binds.

| Field | Meaning |
|---|---|
| `skip` | `DXMT_SKIP_REBIND` (1 or 0) |
| `binds` | The draw path's pipeline binds per frame (ordinary, geometry and tessellation pipelines), skipped ones included |
| `same` | Of those, binds of the pipeline already bound in the encoder, per frame, counted with the skip on or off |
| `samepct` | `same` as a percentage of `binds` |
| `skipped` | The binds the skip left out, per frame (`same` with `skip=1`, 0 with `skip=0`) |

Reading it: `ENCODE`'s `pso` counts the binds that reach the command list (internal and compute ones
included), so with `skip=1` it is lower by `skipped` than with `skip=0` at the same spot. An A/B of
`DXMT_SKIP_REBIND=1` and `=0` compares `ENCODE pso` and the encode thread's AGX pipeline rows
(`setRenderPipelineState`) in Time Profiler; nothing should draw differently.

### RESIDENCY

`RESIDENCY resident= mb= adds= removes= commits= devmb=` (jdrly/dxmt #29). The device's residency
set (`DXMT_RESIDENCY_SET`), logged only while it is on. Counts are window totals (2 s), not per
frame. `mb` and the window totals are counted only with `DXMT_STATS` on; with it off, texture bytes
aren't estimated either.

| Field | Meaning |
|---|---|
| `resident` | DXMT allocations in the set now (a linear texture and its buffer count once); on Metal 4 (#153) also d3d11's pipelines and the argument-buffer ring's blocks, unless `DXMT_MTL4_DEVICE_RESIDENCY=0` |
| `mb` | Their bytes (MB = 10⁶): buffers by length (a suballocated page whole), linear textures by their buffer, other textures estimated from the descriptor (all mips, layers and samples, uncompressed; BC by block). Depth-stencil textures count at Metal's size (#217), including 8 bytes per texel for `Depth32Float_Stencil8` |
| `adds`, `removes` | Allocations that entered and left the set in the window |
| `commits` | Set commits in the window: at most one per command buffer commit, only when the set changed |
| `devmb` | `MTLDevice currentAllocatedSize`: all the Metal memory of the device, DXMT's own buffers and the drawables included |

Reading it: once warm, `adds` and `removes` stay near 0 (renames reuse pages) and `commits` with
them; a map change shows a burst of both. `resident` and `mb` should follow GW2's own working set
and come back down after a map change; growth over a long session would be a leak (an allocation
that never left). With the set on, `ENCODE useres` counts only the `useResource`s left (the dummy
constant buffer, the GS marshal, resources outside the set). An A/B of `DXMT_RESIDENCY_SET=1` and
`=0` compares `ENCODE useres`, STATS `encode` and the encode thread's resource-list rows
(`IOGPUResourceListAddResource`, `MTLResourceListAddResource`) in Time Profiler.

### RECORD

`RECORD shaders= variants= recipes= unsupported=variants:N,pipelines:N written= present= failed= queued= dropped=queue:N,seen:N,stopped:N [stopped=budget|writer] uses=`
(#57), with `DXMT_PSO_RECORD` on: the 2 s window's recording. Not logged in a window with nothing to
report.

| Field | Meaning |
|---|---|
| `shaders` | Shaders new in this process whose DXBC was queued (once per SHA-1 and process) |
| `variants` | Shader variants whose translation inputs were queued: VS (global flags, GS pass-through, rasterization disabled, the input layout's slot mask and each element's index, slot, offset, format, step function and rate), PS (global flags, sample mask, UNORM output mask, dual-source blending, no depth), plain (global flags) |
| `recipes` | Plain graphics pipelines (a VS, an optional PS) whose recipe was queued, right before Metal builds them |
| `uses` | (#124) Use rows written (`DXMT_PSO_RECORD_USE`): recipes this session used for the first time, built or taken from warming's results, merged into their U row. A use the session already counted, or one while the use data couldn't be read, counts as `present` |
| `unsupported` | Variants (tessellation, stream-out, geometry) and pipelines (compute, geometry, tessellation, stream-out, and any whose VS or PS variant wasn't admitted) not recorded |
| `written`, `present`, `failed` | Records the writer stored in the window; records it skipped because the file already had them (an earlier session's); writes SQLite refused (they may be queued again if seen again) |
| `queued` | Records waiting for the writer now |
| `dropped` | `queue`: the queue was full (queued again if seen again); `seen`: the fingerprint table's probe run was full; `stopped`: recording had stopped |
| `seen` (collisions) | Keys are deduplicated by a 63-bit fingerprint, not the key itself (#103): two different keys with the same fingerprint count as one. At 30,000 keys a session that is about 5×10⁻¹¹; because fingerprints are deterministic, such a pair would collide in every session, so the second key's row is never recorded and its pipeline is built at first use, as without recording. Warming's tables (C4) use full digests |
| `stopped=budget`, `stopped=writer` | Recording stopped for this process: the file reached 256 MB (delete it to start over), or it couldn't be opened, or 8 writes in a row failed (a warning says which) |

Keys in `recipes_1.db` (table `cache_1`), all content addressed (a key always holds the same value, so a
key the file has is skipped): `D` + shader SHA-1 → DXBC; `V` + shader SHA-1 + variant digest + Metal
target (u32, `SM50_SHADER_METAL_VERSION`) → schema (u32), target (u32), the `AIRCONV_VERSION` it was
first recorded with (u32, provenance only: a warm stage translates the DXBC with its own airconv), kind
(u8: 1 VS, 2 PS, 3 plain) + inputs; `R` + SHA-1 of the recipe → the recipe; (#124) `U` + SHA-1 of the recipe → schema, lastSession, sessionsUsed, firstUseMs (u32 each; the one row the writer replaces) and `Ssession` → schema, the last session's number (`src/dxmt/dxmt_gw2_recipe_use.hpp`). A recipe is, in this order,
little-endian: schema and Metal target (u32), VS shader SHA-1 and variant digest, a PS flag (u8) and the PS's SHA-1 and digest, then for each of the 8 color attachments
the pixel format, RGB and alpha blend operations, the four blend factors (u32 each), write mask and
blending (u8), then alpha-to-coverage, logic operation enabled (u8), logic operation (u32),
rasterization, sample count (u8), depth and stencil formats, immutable vertex and fragment buffer
masks, topology class, tessellation partition mode (u32), max tessellation factor (u8), winding and
factor step (u32), indirect command buffer support (u8). Never pointers or padding, so the same pipeline
gets the same key in every process. Since C3 the recipe is `compile::PipelineRecipe` (`src/dxmt/dxmt_compile_recipe.hpp`), built from the
exact descriptor; the recorder and the pipeline build share it, and its serializer
(`compile::serialize`) is the one above, byte for byte (`tests/gw2/pipeline_recipe_test.cpp` pins it
against #57's code and a golden key).

| Line | When |
|---|---|
| `Recipes: recording into $(getconf DARWIN_USER_CACHE_DIR)dxmt/<exe>/recipes_1.db (DXMT_PSO_RECORD; schema 1, airconv N, M of 256 MB)` | Once, when the writer starts (the first record); logged at the next Present. With `DXMT_CACHE_DIR` (#134) the path starts with that directory instead (also in the `can't open` and budget lines) |
| `Recipes: can't open …; recording stops (DXMT_PSO_RECORD)` | Warning: the database couldn't be opened |
| `Recipes: session N (M recipes with use data; DXMT_PSO_RECORD_USE)` | (#124) Once, when the writer starts: this session's number and the recipes the file has use data for |
| `Recipes: can't read or start the use data (error E); no use rows this session (DXMT_PSO_RECORD_USE)` | (#124) Warning: the U or S rows couldn't be read (SQLite's code) or the counter not written; recording goes on without use data |
| `Recipes: … holds N MB, its budget is 256 MB; recording stops. Delete the file to start over` / `… reached its budget …` | Warning: the file is full, at the start or during the session |
| `Recipes: 8 writes in a row into … failed; recording stops (DXMT_PSO_RECORD)` | Warning: SQLite refused the writes (disk full, I/O error); `[CacheWriter] Failed to insert` lines say why |

A recipe refers to `D` and `V` rows by key. A row that was dropped or failed leaves a recipe without
its inputs; a warm stage skips such a recipe.

### WARM

`WARM functions= pipelines= skipped= airmiss= failed= nofunctions= live=variants:N,pipelines:N joins=
jobs=N/M [planned=recipes:N,functions:N,pipelines:N read=ms capped= othertarget= malformed= readerror= busy= oversized=
buffer=KB order=use used=N/M newest= oldest= useerror=]` (W2/W3), with
`DXMT_WARM` on, every 2 s window.

| Field | Meaning |
|---|---|
| `functions`, `pipelines` | Functions and pipelines the warm jobs made in the window |
| `skipped` | Warm jobs whose key was already done, or being built by a live job |
| `airmiss` | Recorded variants without AIR in the shader cache: left to their first use (which translates them) |
| `failed` | Warm builds Metal refused: left to their first use |
| `nofunctions` | Warm pipelines whose functions couldn't be warmed: left to their first use |
| `live` | Live variant and pipeline jobs that found their result done in the shared tables (each one a build saved): when they were created (then they aren't submitted, and a demand needs no worker), or when they ran |
| `joins` | Live jobs that found a warm job building their key and waited for it instead of building it again |
| `jobs` | (#159) The most speculative jobs that ran at once in the window (a job still running from the window before counts) / `DXMT_WARM_JOBS`. Above 1 only with `DXMT_WARM_JOBS` above 1 and warm builds averaging 1 ms or more: the cold cache's sign. `0/1` once the plan is done |
| `planned` | Once, after the warm thread's read: recipes planned (by use, #124; up to `DXMT_WARM_MAX`), functions and pipelines queued, the read's time, and records skipped (`capped`: every recipe over `DXMT_WARM_MAX`, since the read goes on to the end of the file; before, only the rest of the 1 MiB batch that reached the cap was counted, so the 2026-11-04 UAT's `capped=575` was really 1,624 of 3,672; another Metal target; malformed) |
| `readerror` | With `planned` (#114): 0 when the recipes were read to the end; else SQLite's result code of the batch that failed, e.g. `5` (`SQLITE_BUSY`, still locked after the retries), and the read stopped there: the recipes before it are planned, the rest are left to their first use. `1` also when the bridge gave an answer the read couldn't step past. #117: a recipe file that exists but won't open or prepare is reported too, e.g. `26` (`SQLITE_NOTADB`: damaged or not a database), `11` (`SQLITE_CORRUPT`), `14` (`SQLITE_CANTOPEN`); `0` with an empty plan means no recipe file or no recipe table yet (a new or empty file) |
| `busy` | With `planned` (#114): `SQLITE_BUSY` retries bridge call 193 made (2 ms apart, at most 50 per batch) before it read on or gave up |
| `oversized` | With `planned` (#114): rows larger than 16 MiB, skipped (a recipe is about 420 B); the rows after them are still read |
| `buffer` | With `planned` (#114): the read buffer's final size: 1024 KB, or larger when a row didn't fit in 1 MiB (the buffer grows to it, up to 16 MiB) |
| `order` | With `planned` (#124): always `use`. The plan takes the use rows first (`DXMT_PSO_RECORD_USE`), then every recipe of the target; ranked by the newest session that used it, then by the number of sessions, then rowid; the first `DXMT_WARM_MAX` are planned and submitted in first-use order (the character select first), recipes without use rows (recorded before #124, or unused since) after them in rowid order. A file without use rows plans the oldest recipes first |
| `used` | With `order=use`: planned recipes that have use rows / every recipe of the target that has them |
| `newest` | With `order=use`: the newest session number in the use rows (the file's counter) |
| `oldest` | With `order=use`: how many sessions before `newest` the planned recipe used longest ago was last used (0: all in the newest session); `-` when no planned recipe has use data |
| `useerror` | With `order=use`: the use rows' read, as `readerror`; the plan goes on with the rows read before it |

The warm thread never calls the logger: this section is its report.

### LIFECHECK

`LIFECHECK stamps= objects= queues= early= total=` (jdrly/dxmt #31). Logged only with
`DXMT_LIFETIME_CHECK=1` in a diagnostic build (meson `-Dgw2_lifetime_check=true`); counts are window
totals (2 s). It shows the check is running; the
`LIFETIME` lines are its findings.

| Field | Meaning |
|---|---|
| `stamps` | Uses stamped in the window: each object a chunk's command buffers reference, once per command, attachment or binding that names it (an allocation once per chunk) |
| `objects` | Objects the check tracks now: Metal objects DXMT holds references to, objects a chunk used, and DXMT allocations a chunk held |
| `queues` | Command queues being checked |
| `early`, `total` | Releases of DXMT's last reference to an object before the GPU completed the last chunk that used it: in the window, and since the start. Both should stay 0 |

What a chunk uses and who holds it until the finish thread retires the chunk
(`src/dxmt/dxmt_gw2_lifetime.hpp`). The retirement ledger's holds (`src/dxmt/dxmt_gw2_retirement.hpp`) and the Metal 3 drain's teardown waits act only
with `DXMT_UNRETAINED=1` (the default) or the check; with both off the retained command buffers hold those objects,
as upstream. The device's wait for its committed chunks before its caches go runs either way (#316).
Since #424 (athei `9a0af65`) the device first commits the chunk still being recorded, so work after the
last `Flush` reaches the GPU and its commands are destroyed while the device is whole; CMDS counts that
commit as `idle`. During DLL detach at process exit it does neither, because the queue's threads are gone:

| Object | Stamped as | Held by |
|---|---|---|
| Buffers, textures, their views, UAV counters | the allocation (once per chunk), and each buffer and texture a command, attachment or argument names | the chunk's allocation references (`retainAllocation`) |
| What the D3D11 commands captured (resources, the presenter's frame state, scalers) | — | the chunk's command list, destroyed at retire |
| Argument, temporary and staging buffers | `buffer` | the ring allocators, freed by sequence after retire |
| Render and compute pipelines, depth-stencil states | `pipeline`, `depth-stencil state` | the D3D11 device's caches (never evicted) or the queue's encoding context (internal passes) |
| Sampler states (bound by resource ID in argument buffers) | `sampler state` | the D3D11 device's sampler cache; the dummy sampler: the encoding context |
| The drawable, its texture | `drawable`, `drawable texture` | the retirement ledger (the drawable; its texture with it) |
| The present pass's pipelines and gamma table | `pipeline`, `texture` | the presenter, held in the retirement ledger; its pipelines are rebuilt only after every earlier present's chunk retired |
| Events (`ID3D11Fence` Signal and Wait, keyed mutexes, the queue's and the initializer's) | `event` | the retirement ledger; the queue's own: the queue |
| MetalFX scalers and their fences | `MetalFX scaler`, `fence` | the retirement ledger |
| The fence pool, the occlusion and timestamp readbacks | `fence`, `buffer`, `counter sample buffer` | the encoding context; the chunk's readbacks |

Reading it: with `DXMT_UNRETAINED=1` an early release can draw wrong or fault the GPU; with `=0`
Metal still retains what it set directly, so the same line is a bookkeeping gap that phase 2 (the
Metal 4 queue) would hit. The check counts references per module (`d3d11.dll`, where DXMT encodes):
a reference taken in another module (`dxgi.dll`) isn't counted, and such an object is never reported.
A drawable's texture is held by Core Animation, not by DXMT, so it is stamped but never reported.

### Metal 4

`DXMT_METAL4` (jdrly/dxmt #32, the Metal 4 plan's phase 2; GW2 on Mac
`docs/research/dxmt-metal4-plan-2026-11-03.md`), in four pull requests (#48, #49, #50 and part 4).
On by default since 2026-11-04 (#32's follow-up): I played 10 minutes on it with no device
errors, no `missed` resources and no visual problems, and waived the separate A/B. `DXMT_METAL4=0`
restores Metal 3 exactly.

**Part 1, the bridge** (`src/winemetal`, unix side `src/winemetal/unix/mtl4.c`, bridge calls
155–178 of #32's 155–189; 179–189 are held for the later parts). DXMT keeps building today's
`wmtcmd_*` packets, and three replays run them on Metal 4 encoders:

| Today's packet | On a Metal 4 encoder |
|---|---|
| `Set{Vertex,Fragment,Object,Mesh}Buffer`, compute `SetBuffer` | `setAddress:` (the buffer's `gpuAddress` + offset) in that stage's argument table; the address is kept per index |
| `Set*BufferOffset` | `setAddress:` at the index's kept address + the new offset |
| `SetFragmentTexture`, compute `SetTexture` | `setTexture:` with the texture's `gpuResourceID` |
| `SetFragmentBytes`, compute `SetBytes` | a copy into the encoder's bytes buffer (256-byte aligned) and `setAddress:` |
| `UseResource` | nothing: residency sets make resources resident. Counted (`use_resource_dropped`): a resource the sets miss would read as zeros or fault. Pipeline states are allocations too and must be in a set on Metal 4 (Apple, WWDC25; d9mt adds every pipeline it builds): part 3 adds DXMT's |
| `WaitForFence`, `UpdateFence` | `waitForFence:beforeEncoderStages:`, `updateFence:afterEncoderStages:` (render stages as given, `Dispatch` for compute, `Blit` for copies) |
| render and compute `MemoryBarrier` | `barrierAfterEncoderStages:beforeEncoderStages:` with device visibility |
| indexed and indirect draws and dispatches | the buffers' GPU addresses (index buffer: address + offset, length − offset) |
| blit packets | the same copies, fills and mipmaps on an `MTL4ComputeCommandEncoder`, with a blit-to-blit barrier between consecutive ones (Metal 4 may overlap them; a Metal 3 blit encoder ran them in order). `ResolveCounters` is not supported (Metal 3 counter sample buffers) |

Everything else (pipelines, depth-stencil state, rasterizer state, viewports, scissors, blend color,
stencil reference, visibility mode, mesh draws of the GS and tessellation emulation, indirect
command buffers) maps one to one. The bridge also has the queue (`commit:count:` with a per-commit
`MTL4CommitOptions` whose feedback handler writes the GPU times and error and then signals a shared
event), allocators, residency on the queue and the command buffer, the layer's residency set,
`waitForDrawable`/`signalDrawable`, and a drawable present without a command buffer.

`tests/gw2/mtl4_bridge_test.m` runs the replays natively on a real Metal 4 queue (build and run
instructions in its header) and probes whether airconv's metallibs (a copy of DXMT's shader cache)
build and bind on Metal 4 encoders. Its blit test copies through two buffers and two textures
to a readback buffer. I check the bytes, all three barriers, the chunk set and the audit with
both, either and neither operand marked and with the skip off.

**Part 2, the queue and submission** (`src/dxmt/dxmt_gw2_mtl4_queue.*`, `CommandQueue`). On the
Metal 4 path a device's command queue gets an `Mtl4Queue`:

- one `MTL4CommandQueue`, with the residency set attached (Metal 4 needs it: no `useResource`);
- one `MTL4CommandAllocator` per chunk slot (the ring's size, 32): a chunk's command
  buffers take their memory from their slot's allocator, which the finish thread resets when it
  retires the chunk, after every buffer of it completed;
- per commit, an `Mtl4Commit` record: the command buffer (recycled after completion) and the
  feedback its commit's handler writes (GPU start and end, error) before it raises the queue's shared
  event to the commit's value;
- the encode thread commits a chunk: a queue-level `waitForEvent` for the initializer's uploads
  (Metal 3 encodes it in the command buffer), `begin` on the slot's allocator, the encoders (part 3),
  the residency set's pending changes, `commit` with feedback. The present split (part 4) commits
  and begins again within the chunk;
- the finish thread waits on the event for each of the chunk's commits (no `waitUntilCompleted`),
  logs their errors as the Metal 3 path does, hands their GPU spans to the GPU line and PRESENT's
  `aftergpu`, destroys the chunk's readbacks (the timestamp readbacks read the commits' feedback
  instead of a command buffer's times), then resets the allocator;
- teardown waits for every commit before the chunks and the queue go.

`tests/gw2/mtl4_queue_test.mm` runs `Mtl4Queue` natively through the real PE thunks and the real
unix side (since B3, #76: the production table through `wmt_native_dispatch`, airconv stubbed): a
ring of 4 slots over 24 chunks, split commits, a queue-level event wait.

**Part 3, the encoders and argument tables** (`ArgumentEncodingContext::flushCommands`,
`src/dxmt/dxmt_gw2_mtl4_encoding.*`). `flushCommands` is one template for both paths: on Metal 3 it
encodes into a `WMT::CommandBuffer` as before (upstream's code, only re-indented where Metal 4
branches off), on Metal 4 into a `gw2::Mtl4Encoding` with the same encoder and event calls:

- Command buffers begin when an encoder needs one, on the allocator the chunk took from the queue's
  pool (#204; with `DXMT_MTL4_ALLOCATOR_POOL=0`, on the chunk slot's allocator); a queue-level
  event (`SignalEvent`, `WaitForEvent`, the chunk's own completion event) commits the open buffer
  and signals or waits at the queue, which is where Metal 4 has them. The chunk's completion event
  is its last queue operation, so the finish thread waits for it as well as for every commit's
  feedback before it retires the chunk: a chunk without a command buffer, or with queue waits after
  its last one, is covered too (`Metal 4: chunk S's completion event not signalled after 1 s; still
  waiting` if it takes long).
- Render, compute and blit encoders replay today's packets (part 1) through one binding state: the
  queue's argument tables (render: vertex, fragment, object, mesh; compute: one; created with the
  queue, reused by every encoder), and a bytes arena from the argument-buffer ring for `Set*Bytes`
  (at least 64 KB free before each encoder). A replay that fills the arena stops at the `Set*Bytes`
  that didn't fit; the encoder gets a new arena (at least as large as that packet needs) and the
  replay resumes there, so no update is skipped (a `ClearView` with 1,025 rects, one 256-byte slot
  each, takes several arenas). The arenas stay in the ring until the chunk retires.
- **Residency** (the issue's prerequisite): Metal 4 makes nothing resident by itself, not even what
  an encoder names directly. Besides the device's set (#29), each chunk slot has a residency set,
  committed with every commit and used by its command buffers, emptied when the chunk retires. The
  replays put into it every allocation a packet names: pipelines, bound buffers and textures, index
  and indirect buffers, blit operands, the bytes arena, the attachments and visibility buffer of
  each pass, and every `UseResource`'s resource (a texture view's parent, a buffer-backed texture's
  buffer, a heap-placed resource's heap). So what the device set leaves out (heap-placed, IOSurface,
  CPU-placed, DXMT's bare buffers, the argument-buffer ring, internal pipelines) is resident for the
  chunk that uses it. `METAL4 missed` counts a `UseResource` with no set: it must stay 0. Since
  #153 what the device's set holds stays out of the chunk's set, and a chunk's set is committed,
  used and emptied only when it has allocations (the default; `DXMT_MTL4_DEVICE_RESIDENCY=0` puts every allocation back into the chunk's set).
- **What validation catches** (#153, my M5 Max, macOS 27, `tests/gw2/mtl4_bridge_test.m`): with an
  allocation marked resident but left out of every set, `MTL_DEBUG_LAYER=1` alone reports nothing.
  A buffer left out (the argument buffer) still drew right under it; `MTL_SHADER_VALIDATION=1`
  caught it (the draw read zeros). A pipeline left out ran right under both, unreported. So a
  residency hole has to be ruled out by how allocations enter and leave the sets, not by the layers.
- The timestamp readbacks read the chunk's commits' feedback (exact: the last buffer's end;
  estimate: each buffer's span from the position it began at). A chunk with queries and no command
  buffer begins one for them. A chunk whose last buffer is already committed (the present's, in a
  GW2 frame) begins one only when a queue-level wait came after that buffer, so queries after the
  present read the present's (#154, the default). With `DXMT_MTL4_TIMESTAMP_REUSE=0` it always begins
  an empty one after it, as before #154.
- MetalFX stays on Metal 3: `DXMT_METALFX_SPATIAL_SWAPCHAIN=1` keeps the device there, and a device
  on Metal 4 doesn't offer the temporal scaler of DXMT's context extension (`CheckFeatureSupport`
  says no; `TemporalUpscale` logs once and does nothing). A MetalFX encoder that still reaches the
  Metal 4 path logs once and is skipped with its fences kept.
- Geometry and tessellation emulation and deferred command lists run on Metal 4 through the same
  replay (mesh draws and object/mesh buffers; a deferred list becomes the same packets), untested
  there, with a warning once per kind. Issue #32 kept them on Metal 3 "at first"; they can't be
  known when a device picks its queue, and the coordinator chose on 2026-11-04 to let them run
  rather than refuse them (GW2 uses none).
- Metal 4 needs `DXMT_UNRETAINED=1` (the default): its command buffers retain nothing, so the
  retirement ledger must hold what it uses.

**Part 4, present** (`Presenter::encodeCommandsMetal4`, the `Present` encoder in `flushCommands`):

- The present split commits the frame's open command buffer before `nextDrawable`, as on Metal 3
  (`DXMT_PRESENT_SPLIT`).
- The queue waits for the drawable (`waitForDrawable`: the command buffers committed after it), the
  present pass is encoded into a command buffer of its own (the drawable's texture stays out of the
  chunk's residency set: a driver-owned set would pin drawables and starve `nextDrawable`, d9mt;
  the layer's own residency set covers them, used by the present pass's command buffer, #184),
  committed, then `signalDrawable` and the drawable's own
  present: `presentAfterMinimumDuration:` (the cap), `presentAtTime:` now + the deadline
  (`DXMT_PRESENT_DEADLINE`), or `present`. PRESENT's presented handler, the
  pacing and the background throttle are unchanged (they live in the swapchain and on the
  drawable).
- With it the path is complete: `DXMT_METAL4=1` takes it on a device that has Metal 4.
- This sequence is `DXMT_MTL4_PRESENT=mtl4`, my fork's default and what 0.1.x runs. The GW2 on Mac
  app sets `mtl3` (#227) for the arm64 engine, where a moving pointer made this order lose a refresh
  (#223, ADR 0008): it replaces the sequence with Metal 3's on the same device. See the switch table.

`tests/gw2/mtl4_bridge_test.m` also checks that an `MTLFence` orders two separately committed
command buffers (the present split and queue-level events depend on it), that an encoder with no
command in a command buffer of its own passes a fence's order on to a third one (#353: the
`DXMT_MTL4_PRESENT_FENCES` and `DXMT_PRESENT_SKIP_NIL` encoders), and runs the present sequence on a
layer without a window.

### Device loss

With `DXMT_MTL4_DEVICE_LOSS=1` I get `Metal 4: watching for device loss (DXMT_MTL4_DEVICE_LOSS=1)` once
per Metal 4 queue. A Metal 4 error other than an innocent victim removes the device. A page fault,
revoked access, device removal or ignored submissions can also end it through the Metal 3 present.
An isolated failed present still gets its shown repair. An innocent victim can retire only after
completion, and I discard the failed command buffer instead of reusing it.

I allow 30 seconds without progress in a wait, shortened to 5 seconds after a recoverable error on
that device. A second alone never declares loss. This also covers a missing callback, a chunk
with only events and a missing final signal. A long legitimate stall can trip the limit.

The first observer logs `Metal 4: device removed code=C reason=R chunk=S split=N present=P expected=V
reached=A gpu=B..E timeout=T (DXMT_MTL4_DEVICE_LOSS=1)` once. C is the underlying Metal code
(0 if unavailable, -1 for an invalid retirement or open buffer). R is `PageFault`, `SubmissionsIgnored`,
`error`, `open` or `no-progress`. S is the chunk sequence (0 for a CPU wait without a chunk), N the
one-based buffer number (0 if unknown), P is 1 for a Metal 3 present. V and A are the target
and observed values of the feedback event, shown event or stalled wait. B and E are GPU start
and end in seconds (0 if unavailable). T is 1 for a timeout, which reports the stalled wait
and any earlier suspect error's code, buffer and GPU times.

`Present`, `Present1`, blocking staging `Map` and `GetDeviceRemovedReason` report
`DXGI_ERROR_DEVICE_REMOVED`. A failed wait gives no completion token. I keep the affected
swapchain and device, including the ring, ledger, caches and callback storage, until process exit.
This costs memory if the game creates another device. Bridge call 204 observes the present.
Both sides need the same build.

### Chunk run

With `DXMT_MTL4_DEVICE_LOSS=1` or `DXMT_FLIGHT=1`, the first Metal error on a Metal 4 queue
(including a recoverable one) gives me one more line. The first observer reads the failure
without waiting for the other buffers, the present or the final event.

`Metal 4: chunk run seq=S frame=F split=N resetBytes=B resetAge=A inFlight=D adds=I removes=R textureRemoves=T commits=C chunkSet=U allocations=L cb=K queueMs=Q gpuMs=G …`

- S and F identify the chunk and frame. N is the failing buffer, counting from 1 in submission
  order, including Metal 3 presents. Each K names a buffer, newest first. Q measures queue
  submission to GPU start and G measures GPU start to end, in milliseconds on the
  `CACurrentMediaTime` clock. For a Metal 3 present I timestamp installation of its completion
  handler just before commit. Missing, reversed or pending times give `unknown`.
- B is the allocator size in bytes at its last reset and A the difference in chunk sequences
  since that reset. A fresh allocator shows 0 and `unknown`. D samples the queue's outstanding
  chunk count at the first commit.
- I, R and C count device set additions, removals and commits from the first commit to error
  feedback. T counts texture removals within R. I count DXMT allocations as RESIDENCY does,
  independently of STATS windows. U is 1 if the last submitted Metal 4 buffer used the chunk
  set. L is its allocation count then.

### Flight recorder

The startup line includes `DXMT_FLIGHT=0` or `DXMT_FLIGHT=1`. With it on I keep the last 128
records on each of the first 32 recording threads, through bridge call 205. Later threads
drop their records. Both bridge halves must come from the same build. On Metal 4 I poll for
feedback even with removal off, with no removal deadline in that case.

The first command buffer error and first retirement error each append one snapshot to
`<executable>.flight` beside my DXMT log. I use the log's executable base name and
`DXMT_LOG_PATH` rules, including no file for `none` or console-only output. Each snapshot
starts with `reason=command-buffer` or `reason=retirement`, then records in time order
(`ns thread=T event seq=S frame=F cb=K`). Time is monotonic nanoseconds, T a numeric thread ID.
The event is `commit`, `completed`, `error` or `present` suffixed with the Metal version (3 or 4),
or `RetirementRefused` or `RetireRecovered` for the two retirement error paths (frame and buffer
0). A snapshot skips entries being overwritten. It contains no object addresses or paths.

I measure native cost with `tests/gw2/run.zsh pure --filter flight_test`. For the PE cost
I install both bridge halves in the matching engine, put llvm-mingw on PATH for arm64, then run
`tests/gw2/flight_bench.zsh x86_64 "$X64_ENGINE"` and
`tests/gw2/flight_bench.zsh arm64 "$ARM64_ENGINE"` on my Mac. Each uses a temporary engine
clone and prefix. The design comes from Mullion (dttdrv/mullion, 8afaf9bb, LGPL-2.1).

### METAL4

`METAL4 commits= buffers= allocmb= allocators= allocheld= slow= errors= resadds= missed= unsupported= bytesover= blitbar= present= [shown=] [serialize=]` (jdrly/dxmt #32), only on the Metal 4 path, with
`DXMT_STATS`; window totals (2 s).

| Field | Meaning |
|---|---|
| `commits` | Metal 4 commits (command buffers) in the window |
| `buffers` | The most command buffers one chunk committed (1, or 2 with the present split, more when a queue-level event falls between encoders). 2 in GW2 (#154). With `DXMT_MTL4_TIMESTAMP_REUSE=0` a frame with timestamp queries adds an empty one after the present: 3 |
| `allocmb` | The largest command allocator's memory (MB) at its reset: how much command memory a chunk's slot holds |
| `allocators` | (#204) Metal 4 command allocators alive now, every queue's: the pool's, in use and idle (#204), or with `DXMT_MTL4_ALLOCATOR_POOL=0` the chunk slots' (32 per queue by default). A gauge, not a window total |
| `allocheld` | (#204) The sum of those allocators' memory (MB) at their last reset (an allocator not reset yet counts 0). A reset keeps the memory, so this is the command memory they hold between chunks. A gauge |
| `slow` | Chunks the finish thread waited for over a second |
| `errors` | Commits whose feedback had an error (each also logged as a `Device error` line). With `DXMT_MTL4_PRESENT=mtl3` (#227), failed Metal 3 present buffers too |
| `resadds` | Allocations the replays added to the chunks' residency sets (repeats within one replay call left out). Since #153 (and #418 for Clear/Resolve passes, `StagingResource`, and staging/copy-temp rings) this includes unmarked allocations such as the present pass's pipeline, backbuffer and gamma texture, `UseResource`, unmarked blit operands, the visibility buffer, set textures and internal pipelines. With `DXMT_MTL4_DEVICE_RESIDENCY=0` every allocation a packet names: about 250,000 a window |
| `missed` | `UseResource` packets with no residency set to take them: a resource the GPU may read as zeros or fault on. Must stay 0 |
| `unsupported` | Packets the replays couldn't encode on Metal 4 (skipped). Must stay 0 |
| `bytesover` | `Set*Bytes` with no bytes arena to go to (skipped). Must stay 0 |
| `blitbar` | Barriers the blit replay put between consecutive copies |
| `present` | (#227) `mtl4`: the Metal 4 present. `mtl3`: `DXMT_MTL4_PRESENT=mtl3` is in use, and the Metal 3 present buffers aren't in `commits` or `buffers` |
| `shown` | (#271) Only with `DXMT_MTL4_SHOWN_WAIT=write` in effect (the default with `DXMT_MTL4_PRESENT=mtl3` on Metal 4, #332): `deferred:` Metal 3 presents whose wait for `shown` was left to a later write, `waited:` those waits placed before an encoder that writes the presented texture, `at:` where in their chunk, the share of the chunk's encoders encoded before the wait (0 to 1; 0.00 when none was placed). `at` near 1 means most of a frame runs before it touches the back buffer, so a long GPU frame can use the time the present pass waits for its drawable; near 0 the switch gains little. `deferred` above `waited` over a window: frames that didn't write the back buffer (the next write waits for the newest present) |
| `serialize` | (#382, #384) Only with `DXMT_MTL4_SERIALIZE` on a Metal 4 queue: one `<name>:<n>` per part on, comma-separated, in the order `barriers`, `exec`, `waits`, `present`, `relays`, `stages`. `barriers:` and `exec:` the queue barriers placed, one per encoder (46 a chunk at the aerodrome; with both parts named, the barriers count under `barriers` and `exec` stays 0); `waits:` (`split`) the command buffers that waited for the one committed before them, every commit but the queue's first, so it follows `buffers`; `present:` the Metal 3 presents the next frame waited for right after, one a frame with `mtl3`; `relays:` the copies fence-only encoders made (about 3 a frame with `DXMT_MTL4_PRESENT_FENCES=1` and MetalFX on); `stages:` the render fence waits and updates widened to all stages (0 for those DXMT already asked at all stages). A zip's METAL4 lines thus say which parts ran and that each acted |

### AUDIT

`AUDIT commits= refs= unique= noset= removed= released= early= reuse= allocator= dropped= us= max=` (jdrly/dxmt #375),
only with `DXMT_MTL4_RESIDENCY_AUDIT=1` on the Metal 4 path, with `DXMT_STATS`; window totals (2 s). The
violation fields count every violation, also past the 20 that log an `AUDIT:` line.

| Field | Meaning |
|---|---|
| `commits` | Metal 4 commits the audit checked |
| `refs`, `unique` | Notes during replay and distinct roots at commit. I merge repeats by root, clock, access class, kind and claim during replay. At commit I check each root once, keep its earliest note and list further access classes as `also <ref>` on a violation (#381) |
| `noset` | An allocation in none of the sets its command buffer sees, at the commit |
| `removed` | The same, for one that left the device's set after it was encoded |
| `released` | One DXMT freed after it was encoded and before the commit |
| `early` | One that left the device's set, or that DXMT freed, while the last commit that used it hadn't completed |
| `reuse` | One that a rename queue, the `Map` fast path or an allocation ring handed out again for new contents while the last commit that used it hadn't completed |
| `allocator` | A command allocator reset while one of its chunk's command buffers hadn't completed or was open, a chunk begun on a ring slot whose chunk hadn't retired, or one begun on an allocator not reset since its last use |
| `dropped` | Notes I could not store if the log failed to grow before a replay. Only `dropped=0` means the check covered the whole log |
| `us`, `max` | The check's time per commit (sort, the bridge call, the registry), mean and longest, µs. The replays' notes come on top, inside the encoders' time |

### SUBSAMPLE

`SUBSAMPLE mode= candidates= accepted= upscaled=` (jdrly/dxmt #56), with `DXMT_SUBSAMPLE_METALFX` set
and `DXMT_STATS`; per frame over the window.

GW2's Render Sampling: Subsample draws the 3D scene into a target smaller than the backbuffer, then
one full-screen draw samples it into a target of the swapchain's size, and the UI is drawn on top of
that. The idea is World of Warcraft's render scale: only the 3D scene is below 4K, the UI stays
native. `DXMT_METALFX_SPATIAL_SWAPCHAIN` is not this: it upscales the whole swapchain, UI included.

At `Draw`, `DrawIndexed`, and `DrawInstanced`/`DrawIndexedInstanced` with one instance (bgfx, GW2's renderer, draws single instances through the instanced calls), before the pipeline is set up; never indirect draws:

- **Candidate**: at most 6 vertices or indices (per instance), triangle list or strip, no GS/HS/DS, a pixel shader,
  a render target in slot 0, and among the pixel shader's bound 2D SRVs one at least 1.25× smaller
  than that target on both axes. With `=1`, a pixel shader already disqualified by `pin`,
  `ps_unparsed` or `ps_load` returns before scanning its SRVs (#386); `=log` still scans and logs it.
- **Accepted** if, in this order (the first failure is the reason): exactly one render target
  (`rtvs`); its size is the swapchain's buffers' (`swapchain`); viewport 0 is the whole target
  (`viewport`); exactly one SRV is smaller like that (`srvs`); no SRV as large as the target, which
  would make it a composite with a native-resolution image (`fullsize`); the SRV is the same fraction
  on both axes (within 2%) and at most 4× smaller (`ratio`); blending and logic ops are off on render
  target 0 (`blend`); `DXMT_SUBSAMPLE_METALFX_PS` matches (`pin`); the shader's DXBC could be read
  (`ps_unparsed`) and has no `ld`/`ld_ms`, which fetch texels at integer coordinates and would read
  the wrong ones from a larger texture (`ps_load`); the SRV is mip 0 of a texture with one mip
  (`mips`); nothing is multisampled (`msaa`); the view has no component swizzle (`swizzle`); the
  texture can be sampled (`usage`); with `=1`, MetalFX takes the format (`metalfx`).
- **With `=1`**, an accepted draw closes the open render pass, encodes a MetalFX spatial upscale of the
  SRV's view into a private texture of the target's size and the view's format (one scaler and
  texture per shape, kept by the context; sRGB and UNORM formats in perceptual mode, which MetalFX
  requires for sRGB; float formats in HDR mode), points the encoder's binding of that pixel shader
  slot at it, and runs the draw in a new pass on the same target (load action Load). When the draw
  call returns, the slot is bound to the game's SRV again. The D3D11 state never changes. The game's
  pixel shader still runs: whatever it does besides sampling (tone mapping, grading) is kept; it now
  samples a texture at the target's resolution with the same normalized coordinates.
- On Metal 4 the scaler is an `MTL4FXSpatialScaler`, built with an `MTL4Compiler` and encoded into the
  chunk's open `MTL4CommandBuffer` between two compute encoders that carry the fences (as Metal 3's
  `BeginScaler`/`EndScaler`); its input and output go into the chunk's residency set.
  `tests/gw2/mtl4fx_test.m` runs the bridge natively on both paths.

| Field | Meaning |
|---|---|
| `mode` | `log` or `1` |
| `candidates` | Candidate draws per frame (accepted or not) |
| `accepted` | Of those, the ones every check passed |
| `upscaled` | MetalFX upscales encoded per frame (0 with `log`) |

| Line | When |
|---|---|
| `SUBSAMPLE: capture only (…)`, `SUBSAMPLE: on (…)` | Once, when the switch is read |
| `SUBSAMPLE: DXMT_SUBSAMPLE_METALFX=… is not 0, log or 1; off` | Once, a warning for any other value |
| `SUBSAMPLE: only a pass whose pixel shader's SHA-1 starts with … (DXMT_SUBSAMPLE_METALFX_PS)` | Once, when the pin is set |
| `SUBSAMPLE candidate: accept=yes\|no(<reason>) draw= n= rtv=WxH f<format> swapchain=WxH viewport=x,y WxH dsv=none\|WxH blend=on\|off ps=<sha1> sample= ld= resinfo= instr= src=t<slot> WxH f<format> ratio=XxY srvs=[t<slot> WxH f<format> m<mips>,…]` | Once per distinct shape (sizes, formats, draw kind and count, pixel shader, outcome), at most 64 per process. Formats are `MTLPixelFormat` numbers (80 BGRA8Unorm, 81 its sRGB, 70 RGBA8Unorm, 71 its sRGB, 92 RG11B10Float, 115 RGBA16Float). `sample`, `ld`, `resinfo`, `instr` are the pixel shader's DXBC counts (`instr` includes declarations) |
| `SUBSAMPLE: upscaling t<slot> WxH -> WxH with MetalFX for pixel shader <sha1>` | With `=1`, after the candidate line of each accepted shape |
| `SUBSAMPLE: MetalFX spatial scaler WxH -> WxH format F (Metal 3\|Metal 4, perceptual\|HDR)` | Once per shape, when its scaler is built |
| `SUBSAMPLE: MetalFX refused format F WxH -> WxH (…); not upscaled`, `SUBSAMPLE: MetalFX spatial scaling isn't supported on this device (…); not upscaled` | Once per shape (errors); that shape is then rejected as `metalfx` |
| `SUBSAMPLE: 64 candidate shapes logged; no more candidate lines` | Once |
| `RetirementLedger: refused a hold\|split hold\|retirement for chunk S (ring slot R, retired up to T, refusal N; only the first 8 are logged)` | An error, never expected (#66): a hold for a chunk that already retired or into a ring slot another unretired chunk still owns, or a retirement out of sequence. A refused hold is kept until the device's queue goes (never released early; with `DXMT_RETIRE_RECOVERY`, #113, until the last chunk that may use it completed); a refused retirement releases nothing (with `DXMT_RETIRE_RECOVERY`, it recovers: see *Other log lines*). The first 8 per command queue are logged |

### DEPS

`DEPS policy=legacy|compressed stages/f= strong/f= full/f= simplified/f= checkpoints/f= gaps= simplify_us/f=
relation_checks/f= relation_us/f= encoders/f= waits/f= updates/f= checkpoint_waits/f= [presentcp= presentstale=]` (#132), after STATS with
`DXMT_STATS` (counting is decided when the device is made), per frame of the 2 s window. Both policies
report every field, so the two can be compared in the same place:

- At `endPass` (API thread), per encoder stage (one per compute/blit/clear/present encoder, two per render
  pass: pre-raster and fragment): `stages`; `strong`, the dependencies the resource trackers reported;
  `full`, after the weak window (legacy) or the checkpoint (compressed) were added; `simplified`, the waits
  left after simplification, before encoder fusion; `checkpoints`, compressed only, checkpoint stages
  (about one per 64 IDs); `gaps` (a count), an encoder ID that didn't follow the previous one (never
  expected; it only widens the next checkpoint's window); `simplify_us`, time in
  `collectAndSimplifyWaits`.
- At `flushCommands` (encode thread), per chunk after the relation scan fused encoders:
  `relation_checks`, `checkEncoderRelation` calls; `relation_us`, time in the relation scan;
  `encoders`, encoders left to encode; `waits` and `updates`, the `waitForFence`/`updateFence` they emit
  (a render pass once per fence of its pre-raster and fragment sets together); `checkpoint_waits`, of
  `waits`, those of encoders holding a checkpoint stage (the checkpoints' cost).
- (#353) Only on Metal 4 (Metal 3's line has neither), counts in the window, not per frame: `presentcp`, the
  presents that were checkpoints and whose fences didn't reach the Metal 4 queue (`DXMT_MTL4_PRESENT=mtl3`
  with `DXMT_MTL4_PRESENT_FENCES` off); `presentstale`, the encoders (not frames) that waited on such a
  present's fence before a shown wait ordered them behind it. Both are 0 with the switch on and without `mtl3`.

Log lines: `Dependency compression: on (DXMT_DEPENDENCY_COMPRESSION=1): …` once when it acts, or
`Dependency compression: requested but the queue is on Metal 3; …` once.

Tests: `tests/gw2/dependency_compression_test.cpp` drives the production trackers and
`FenceLocalityCheck` under both policies against a hazard oracle that models Metal fences (a wait on a
slot waits for every earlier update of that slot, as Metal 4 documents) and checks every RAW/WAR/WAW pair;
a control without window or checkpoint must fail it. A fusion case (the production
`fuseRenderPassFences`) checks that waits on a fused pass's own updates aren't counted as emitted.
Since #353 it also has presents: the Metal 4 present's fences, `mtl3`'s (none reach the queue; the Metal 3
buffer runs after every earlier commit and the next frame's first back-buffer write after its `shown`), and
`DXMT_MTL4_PRESENT_FENCES=1`'s. A present on a checkpoint, the checkpoint that covers a present, and
120 seeds of random frames must miss dependencies with `mtl3`'s, none with the other two, and
`PresentFences` must count a stale wait wherever `mtl3`'s miss.

## CI

`.github/workflows/gw2.yml` (#162) checks every pull request into `gw2-on-mac` and every push to it on
GitHub's runners, so nothing has to build on my Mac. The macOS jobs run on the `xcode-27` image (macOS 27)
with Xcode 27.2, the one I build with. The toolchains are cached under their versions,
so only the first run after a version change builds LLVM (about 25 minutes per architecture).

A pull request and a push each take one Mac (#426,
[ADR 0026](adr/0026-one-mac-per-pull-request-and-the-0.1.x-builds-at-night.md)):

| | Pull request | Push | Nightly, or by hand |
|---|---|---|---|
| **Changes**, **Lint** | yes | yes | yes |
| **Pure tests** (Linux) | unless only docs changed | yes | yes |
| **Build arm64** (Mac) | unless only docs changed; the macOS tests by the diff | every test | every test |
| its broken-copy check | when the check or a pin changed | yes | yes |
| **Build x86_64** (Mac) | when its inputs changed | no | yes |
| **Build i386** (Mac), **Artifact** | no | no | yes |
| **Publish** | no | yes | no |

- **Changes**: `.github/gw2/changes.py` turns the event and the pull request's file list into those
  flags. Only docs means every file is Markdown or under `docs/`. The check is `check-mach9.zsh`,
  its Python scripts (`exclusive-pairs.py`, `patchable-calls.py`, `zero-export.py`) and `gw2.yml`, which holds the pins. The x86_64 inputs are
  `build-win64.txt`, `build-win32.txt`, `warnings-x86_64.txt` and `ci.yml`. When I can't list the files,
  everything runs. The nightly (03:23 UTC) runs once per commit: on one that a nightly already passed it
  starts no other job but Lint. `gh workflow run gw2.yml -R jdrly/dxmt --ref <branch>` runs everything
  but Publish on any branch, which is how I try a change to the 0.1.x builds before its merge.
- **Build x86_64, Build i386**: the build `scripts/build-dxmt.zsh` (GW2 on Mac) makes for 0.1.x. 0.2's
  i386 DLLs come from Build arm64. No job but Artifact waits for these two (#426). Release,
  stripped, NVEXT off, Homebrew's mingw-w64 (GCC 16.2, which the job checks: `MINGW_GCC_VERSION`),
  meson 1.12.1, LLVM 15.0.7 built for macOS 26.0 as airconv needs it. Wine's import libraries,
  `winebuild`, `winemac.so` and `ntdll.so` come from 3Shain's Wine 8.16, as in upstream's CI. My
  CrossOver engine isn't downloadable. The job checks that `winemetal.so` still loads both through
  `@rpath`, so it finds the engine's copies. A compiler warning
  fails the job unless `.github/gw2/warnings-<arch>.txt` lists it. The list keys a warning on its file
  and message without the line, so moved code keeps its warnings, and a second warning of the same kind
  in the same file gets through. The job prints the build's whole list. When a change removes a warning,
  or has to keep a new one, that list replaces the file.
  x86_64 also runs the meson `gw2` suite, `bridge-native-smoke` included, on the runner's Metal 3
  device. `.github/gw2/unix-call.py` preprocesses `winemetal_thunks.c` with the build's own command
  and requires `NSObject_retain`'s call to go through `__wine_unix_call_dispatcher` (#205).
- **Build arm64** (#182, #215): the build for GW2 on Mac 0.3.0's engine, Mach9 0.8.1, made the way
  Mach9's `bin/build-dxmt.sh` makes its own DXMT. One meson tree with `build-arm64ec.txt` builds the
  ARM64X DLLs and the arm64 `winemetal.so`, a second with `build-win32.txt` the i386 DLLs, both with
  llvm-mingw 20261117 (Mach9's pin). `build-arm64ec.txt` compiles for `-march=armv8.4-a` (#200). An M1
  has every instruction that allows, and the ARM64X DLLs' atomics become LSE instructions (`ldadd`,
  `cas`, `swp`) instead of load-exclusive/store-exclusive loops. `-mcpu=apple-m1` would be the exact
  target, but the previous llvm-mingw's clang stopped with "Failed to evaluate function length in SEH unwind
  info" on any Windows ARM64 target with Apple's tuning. `winemetal.so` is built by Apple's clang,
  which targets Apple's cores already. They link against the engine's own `winemac.so`, `ntdll.so` and
  import libraries, taken from its `-dev` release tarball (pinned by SHA-256). `winebuild` comes from 3Shain's
  Wine 11.2, since nothing of Mach9's engine is ever run. Then `.github/gw2/check-mach9.zsh` compares the
  result with the engine's DXMT, without Wine: every DLL's machine (ARM64X or i386, as the engine's) and
  builtin marker, every export of the engine's DLL of the same name in each view, `winemetal.so`'s
  architecture, macOS floor and libraries, every symbol it imports from `winemac.so` and `ntdll.so`, and
  the three names it looks up in `winemac.so` at run time (`macdrv_functions` and #422's two). It checks that `winemetal.so` names the AIR cache's table with a hash (#424). It also compares `winemetal.dll` with the engine's `ntdll.dll`, per view: every
  name it imports from it, and `__wine_unix_call_dispatcher`, which winecrt0 looks up at the first unix
  call (#205). An export counts only with an address.
  For Mach9 0.7.0 I ported Alexander Theißen’s shared port broker and four exports from
  [athei/dxmt 09606d440c0](https://github.com/athei/dxmt/commit/09606d440c0f10c9d9e2496b05df2d8fb1e8f7a4)
  (#409). Bridge calls 206–209 publish, open and revoke a shared port and deallocate a send right.
  The broker starts on first publication. My D3D callers keep using the existing bootstrap calls.
  I ship both sides of the bridge together.
  For Mach9 0.8.1 I ported athei's cross-process swap chains from
  [athei/dxmt 1308b66e930](https://github.com/athei/dxmt/commit/1308b66e9304f9f12aa9b36cd196522b50308b0c)
  (#422). Since 0.8.0 the engine's rule for `steamwebhelper.exe` no longer adds `--in-process-gpu`, so
  Steam's GPU process draws into a window whose toplevel another process owns. `winemac.so` hands out a
  layer for such a window through `macdrv_create_remote_metal_layer`, and
  `macdrv_release_remote_metal_layer` takes it back. My `winemetal.so` looks both up at run time and
  uses the view in the window when `winemac.so` has no such export or returns no layer, as it does for
  GW2's own window. `CreateSwapChain` returns `DXGI_ERROR_INVALID_CALL` for a handle that isn't a
  window, and `E_FAIL` in place of an abort for a window without a view. The port has no switch.
  `.github/gw2/exclusive-pairs.py` counts the
  `ldxr`/`ldaxr` and `stxr`/`stlxr` in each ARM64X DLL's ARM64 and ARM64EC code (the CHPE code map's
  ranges, so the x64 thunks aren't read), and the script prints the count per DLL and fails above a
  fixed ceiling: the loops of the static libraries built for ARMv8.0, which aren't rebuilt (libc++ and
  libc++abi, the mingw-w64 CRT, Mach9's winecrt0). The ceilings are 1,842 for `d3d11.dll`, 1,822 for
  `dxgi.dll`, 1,774 for `d3d10core.dll` and 30 for `winemetal.dll`; without the flag `d3d11.dll` had
  6,308. `.github/gw2/patchable-calls.py` (#248) reads each ARM64X DLL's x64 entries, those of its
  `DXMT_HOTPATCHABLE` functions and exports, from the CHPE redirection metadata, follows every direct
  call and tail call from each entry's ARM64EC body, and fails when one reaches another entry's x64
  address. On ARM64EC a call to a patchable function enters its x64 entry even from inside the
  module, so `Present` calling `Present1` ran a hook on both (the Steam overlay's) twice a frame.
  `DXMT_HOTPATCHABLE_SHARED` in `src/util/util_hotpatch.h` gives such a pair a shared body on ARM64EC
  only, so the x86_64 and i386 builds compile as before. The job then breaks a copy
  (`.github/gw2/zero-export.py` clears two exports' addresses, an i386 DLL takes an ARM64X one's
  place, the i386 `winemetal.dll`'s import of `NtQueryVirtualMemory` gets another name, and the
  published 2483559 build's `dxgi.dll`, built without the flag and before #248, replaces the ARM64X
  one) and requires the script to fail on exactly nine checks: those five, the misplaced i386 DLL's
  exclusive pairs and x64 entries, which it can't read, and the old `dxgi.dll`'s exclusive pairs and
  `CreateSwapChain` entering `CreateSwapChainForHwnd`. It also requires `patchable-calls.py` to find
  the four crossings of that build's `d3d11.dll`, `Present` to `Present1` and `ResizeBuffers1` to
  `ResizeBuffers` in both swap chains. Before that, `.github/gw2/unix-call.py`
  shows what a bridge thunk calls in each tree: the ARM64EC half has to preprocess to
  `__wine_unix_call_arm64ec`, and `#NSObject_retain`, disassembled from the unstripped
  `winemetal.dll`, has to make no indirect call and branch straight to winecrt0's ARM64EC routine.
  The script checks the target's address three ways: `llvm-nm` names it `__wine_unix_call_arm64ec`,
  the image's CHPE code map puts it in an ARM64EC range (a native function of the same name would sit
  in an ARM64 one), and the routine ends in winecrt0's `br x16`. The
  i386 tree keeps `__wine_unix_call_dispatcher`. The engine's table has the 10 entries in the order `winemetal_unix.c` declares,
  and its window data the same first four fields (athei/wine `ba2c1c0c41e`,
  `dlls/winemac.drv/window.c`, which asserts both). A pull request runs the broken-copy part only when it changes the check or a
  pin (#426). A compiler or linker warning of either tree fails the job unless
  `.github/gw2/warnings-arm64.txt` lists it (#426), by the rules above. llvm-mingw's clang words some
  warnings differently from GCC, so the list is this job's own.
  Then, on the same Mac, the tests that need one. The meson `gw2` suite runs from `build-arm64`:
  `bridge-native-smoke` on the runner's Metal 3 device, `bridge-manifest` and `airconv-gs-vertex`. A pull
  request runs `tests/gw2/run.zsh macos metal`, with `--scope auto`, or with `--scope full` when it
  changes the workflow, its ccache or toolchain scripts, `changes.py` or `run.zsh`. A push and a nightly
  run `tests/gw2/run.zsh all`, so the pure tests also run built by Apple's clang with libc++ on arm64.
  These steps run even when a check before them failed, so one run shows everything there is to fix.
  The runner's GPU is an Apple Paravirtual device
  with Metal 3 and no Metal 4. There, `autorelease_count_test`, `commit_record_metal_test`,
  `presenter_layer_alpha_test` and `shared_event_listener_test` pass. `chunk_submission_test` and `mtl4fx_test` run their Metal 3 half and
  skip, while `mtl4_bridge_test`, `mtl4_queue_test`, `mtl4_specialize_test` and `paired_replay_test` skip
  outright (no Metal 4). A skip shows as `skip`
  with the test's reason. It never counts as a pass. The Metal 4 paths are still tested only on my Mac.
  The display tests (`present_cursor_test`) only build here, with `tests/gw2/run.zsh display --build-only`.
- **Pure tests** (#426): `zsh -n` on the zsh scripts, the self-check of `.github/gw2/warnings.zsh`, the
  footprint of my fork in upstream's files (#318), then `tests/gw2/run.zsh pure` on `ubuntu-24.04`, with
  its clang 18 and GCC 14's libstdc++. It installs zsh and ccache from Ubuntu's mirror.
- **ccache** (#305, [ADR 0016](adr/0016-ccache-for-pull-request-builds.md)): the builds and the native tests compile
  through ccache 4.14.3, ccache's own macOS release pinned by sha256, set up by `.github/gw2/ccache.zsh`.
  The cross files name their compilers, so a directory of links named like them, ahead of `PATH` in the
  `Build` step, puts ccache in front. meson adds it to Apple's `cc` and `c++` by itself, since it finds
  ccache on `PATH`, and `run.zsh` finds it there too (#426), so `Build arm64`'s cache holds the macOS
  tests' objects as well. There is one cache per job, toolchain and commit (#346). Every push to
  `gw2-on-mac` saves `Build arm64`'s and `Pure tests`', the nightly saves `Build x86_64`'s, nothing saves
  `Build i386`'s, and only a pull request reads one, the newest of its
  job and toolchain. The toolchain text (macOS's major version, Xcode and its clang, the macOS floor, the llvm-mingw pin,
  each cross compiler's resolved path and version line, not the runner image's version) is in the
  cache key and, as `CCACHE_COMPILERCHECK`, in every object's hash.
  ccache's own check looks at the file it runs, which is a wrapper for llvm-mingw, a link for Homebrew's
  GCC and a shim for Apple's clang, so it wouldn't see a compiler change. llvm-mingw's path holds no
  version, so its pin is in every Mac job's text, and a new pin starts new caches for all three. `Pure tests` has a
  key of its own, a hash of `clang -v`, and Ubuntu's ccache. A push
  never reads a cache: it compiles through an empty ccache and saves it, so a published archive is
  always its commit's own compile. A hit trusts headers recorded at an earlier compile, and ADR 0016
  says where that can go stale. Each build job prints ccache's statistics for its own run and the
  runner's core count into its summary.
  `Build arm64` prints one block per tree (#307). Its ARM64X tree, `build-arm64`, compiles in ccache's
  depend mode (`CCACHE_DEPEND=1`): clang refuses `-marm64x` together with `-E`, so ccache couldn't
  preprocess the tree's 106 cross compiles and cached none of them. Depend mode reads the headers
  from the `-MD` file the compile writes instead. That file holds the ARM64EC half's headers only, so
  a header that only the AArch64 half includes goes unhashed (ADR 0016).
  For local builds outside GitHub Actions (#401), `eval "$(.github/gw2/ccache.zsh local [cross file...])"`
  uses system `ccache` with a shared host cache at
  `${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache` (`CCACHE_MAXSIZE=10G`,
  `CCACHE_BASEDIR=$PWD`, `CCACHE_NOHASHDIR=true`, `CCACHE_SLOPPINESS=time_macros`), falling back
  cleanly when `ccache` is absent. When `build-arm64ec.txt` is passed or picked up by default, it
  exports `CCACHE_DEPEND=1` for that shell (which also covers any x86 tree built in the same shell;
  pass `build-win64.txt` explicitly to omit it).
- **Lint**: actionlint on the workflow (`.github/actionlint.yaml` names the `xcode-27` label it doesn't
  know yet), and the self-tests of `changes.py`, `tools/gw2/upstream-bridge-calls.py` and
  `tools/gw2/airconv_salt.py` (#424). `.github/gw2/switch-table.py` fails it when
  the [switch table](#switches) and the `DXMT_*` names `src/` reads differ, when a declared bool or
  number default differs from the table's Default column, or when a row's Status doesn't start with
  one of the five words. It runs for a docs-only pull request too, since that can change the table.
- **Artifact** `dxmt-<commit>`: the 0.1.x build as `build-dxmt.zsh` stages it (`x86_64-windows`,
  `i386-windows`, `x86_64-unix`, `VERSION`, the licenses), kept 7 days. Only a nightly or a run by hand
  makes it (#426). To play it, unzip it into a directory, then
  run `scripts/dxmt-use.zsh save <name> <dir>` and `scripts/dxmt-use.zsh <name>`.
- **Artifact** `dxmt-arm64-<commit>` (#182, #215): the arm64 build in the layout of the engine's
  `lib/wine/dxgi/dxmt` (`aarch64-windows`, `i386-windows`, `aarch64-unix`), the licenses and `VERSION`:
  its first line is the `git describe` that `d3d11.dll` carries, then `commit:`, `engine:` (the tarball,
  its SHA-256 and the Wine version its `ntdll.so` carries) and `toolchain:`. Kept 7 days. A pull request
  has it too, to play before the merge. Its commit is the branch's head, not GitHub's merge
  commit, so `VERSION` and the startup line name it. In the engine
  the tree's `aarch64-unix/winemetal.so` is a link to `lib/wine/aarch64-unix/winemetal.so`, which serves
  the i386 DLLs too.
- **Publish** (#194, #416) runs only on a push (#426), after **Build arm64**, **Lint** and
  **Pure tests** passed. It packs `dxmt-arm64-<commit>` into
  `dxmt-arm64-<commit>.tar.xz` (the same files at the archive's root, owner 0, directories and `.so`
  755, the rest 644), checks that it unpacks to the artifact's files sha256 for sha256, and prints the
  list and the archive's sha256. Then it adds the archive to the pre-release
  `arm64-builds` of my fork, so a build stays downloadable past the artifact's 7 days, without a
  token:
  `https://github.com/jdrly/dxmt/releases/download/arm64-builds/dxmt-arm64-<sha>.tar.xz`, with the
  full sha. GitHub reports each asset's sha256 as its `digest`
  (`gh release view arm64-builds -R jdrly/dxmt --json assets`). One release, one asset per commit, the 30
  newest kept. An asset that's there already is never replaced. The release is never marked latest, and
  its tag is a lightweight one, which `git describe` and so `VERSION` skip. GW2 on Mac's dev build
  (jdrly/gw2-on-mac) takes its DXMT from this asset. Builds from before #215 stay in the pre-release
  `mach9-builds`, which this workflow no longer touches.

### Moving to a new Mach9

The arm64 build is held to the engine it goes into, so a new Mach9 release moves these values
together, in this fork and outside it. Line numbers drift, so search for the names. My Wine fork
keeps the same list for its side: [`.github/gw2/MOVING.md`](https://github.com/jdrly/wine/blob/gw2-on-mac/.github/gw2/MOVING.md)
on its `gw2-on-mac`. Its step 1 finds the Wine commit the new engine was built from, which two
items here need.

- `MACH9_VERSION` and `MACH9_SHA256` in `.github/workflows/gw2.yml`: the new tag, and the sha256 of
  its `wine-<tag>-macos-arm64-dev.tar.xz` (which carries the import libraries alongside the Wine tree
  under `wine/wine.app/Contents/SharedSupport/wine`), computed from the download.
- `LLVM_MINGW_VERSION` and `LLVM_MINGW_SHA256` in the same `env:` block: Mach9's `pins/redist.env`
  at the new tag, and the sha256 of llvm-mingw's `ucrt-macos-universal` tarball of that version.
- `WINE_ARM64EC_VERSION` and `WINE_ARM64EC_SHA256`, only if winebuild's `--builtin` marker changed
  in the new engine's Wine. The job takes nothing else from it.
- `pair_ceiling` in `.github/gw2/check-mach9.zsh`, the exclusive-pair ceilings, and the comment
  above it, which names both versions. They move when llvm-mingw's static libraries or Mach9's
  winecrt0 do. I take the new counts from the first run's printed numbers and say in the pull
  request why they moved.
- `.github/gw2/warnings-arm64.txt`. Two of its lines are the linker's, and they name the macOS that
  the engine's `ntdll.so` and `winemac.so` were built for (27.0 in Mach9 0.8.1). llvm-mingw's clang can
  bring new ones.
- The link-order comment at the top of `src/winemetal/meson.build`. It names Wine 11.21, whose
  winebuild generates the CHPE metadata that decided the order. If the new Wine's winebuild or
  winecrt0 changed there, the link may fail on a symbol defined twice again.
- `-march=armv8.4-a` in `build-arm64ec.txt`, and whether the new llvm-mingw's clang takes
  `-mcpu=apple-m1` without the SEH unwind error.
- The `macdrv_functions` table and the window data that `winemetal_unix.c` declares. The check sees
  only the name, so I read the new Wine commit's `dlls/winemac.drv/window.c` by hand and move the
  commit named in "Build arm64" above (athei/wine `ba2c1c0c41e`). The same goes for the signatures of
  `macdrv_create_remote_metal_layer` and `macdrv_release_remote_metal_layer` (#422) in that file.
- The broken-copy step's old build (`UNFLAGGED`, the published 2483559 build in `mach9-builds`).
  It stays valid as long as that release exists. The step requires exactly nine failures, so if the
  new engine's exports make the old `dxgi.dll` fail another check too, the count moves.
- The text of "Build arm64" above: Mach9 0.8.1, llvm-mingw 20261117, the four ceilings and
  the Wine commit.
- Outside this fork, in the same evening: the same Mach9 and llvm-mingw pins in my Wine fork's and
  my FEX fork's workflows (both in that list), and the engine pin in my app on its `arm64` branch:
  the `ENGINE_*` block and `MACOS_MIN` in `src/gw2om.sh`, the `engine:` lines of
  `.github/workflows/checks.yml`, the engine in `scripts/test-sandbox.sh`, and `README.md`. The app
  moves in one dev build with all three forks' archives.

Two things need no edit. The footprint step reads `origin/main`, upstream's mirror, so Mach9 doesn't
touch it. ccache's key holds the llvm-mingw pin and each cross compiler's resolved path and version
line, read on the runner: a new llvm-mingw pin starts new caches for all three Mac builds, and a new
Homebrew GCC for the two GCC builds, by themselves. The Mach9 version isn't in the key.

I keep the shared deployment target at macOS 26.0. `check-mach9.zsh` requires my
`winemetal.so` to need no newer macOS than the engine's own. Mach9 0.8.1's library needs 27.0,
so the lower target passes that check.

## Native tests

`elide_ds_test.cpp` exercises the post-merge decision, pipeline and state replacements, clear proof and
ENCODE counters. On a Metal 4 Mac I run `tests/gw2/run.zsh metal --filter elide_ds_metal_test` with
validation enabled by the test. I check the colour draw and byte-compare both seeded D32FS8 planes
with the DSV omitted, then check depth writes and bit-exact stencil preservation with only stencil
omitted. DXMT also uses D32FS8 for emulated D24S8.
I still need a game session to verify the D3D11 pipeline cache and pass recording.

`device_loss_test.cpp` runs the Metal 4 queue and submission against a scripted bridge dispatcher.
It tests either split faulting ahead of a present, out-of-order and late callbacks, missing signals,
open buffers, concurrent CPU waiters, drain, slow success and switch-off reuse. On a Metal 4 Mac
I run `tests/gw2/run.zsh metal`, then `DXMT_MTL4_DEVICE_LOSS=1 tests/gw2/run.zsh metal --filter chunk_submission_test --filter presenter_layer_set_test`
to exercise the new waits and present callback on both architectures.

`tests/gw2/run.zsh [pure|macos|metal|display|all]... [--scope auto|<area>,...|full] [--base <ref>]`
`(also [--filter <glob>]... [--list] [--build-only] [--meson <build dir>])` (X1, #401) builds and
runs registered tests under `tests/gw2/`, with no Wine and no game: the pure ones on a Mac or on Linux, the others on a Mac. The CI runs it too
([CI](#ci)). `--scope auto` classifies `git diff --name-only <base>...HEAD` (default base
`origin/gw2-on-mac`) plus working-tree edits via each test's `gw2-build` sources and transitive
`#include` graph, falling back to `full` for core headers (`src/winemetal/*.h`, `include/*`),
`run.zsh`, `tests/gw2/shim/`, or unmatched paths; `--scope <area>[,...]` selects named subsystems,
`--filter <glob>` narrows by test name (repeatable), and `--list` prints the selection without
building. When `ccache` is on `PATH` (unless `GW2_TEST_NO_CCACHE=1` or `CCACHE_DISABLE` is set),
`run.zsh` wraps the compilers through `$T/ccache-bin` using the shared host cache at
`${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache`, splits compile-and-link
test commands into per-source `ccache -c` calls plus a link step (with `dsymutil` for `-g` on
macOS), and prints a `ccache:` hit/miss summary line after the build phase. A test registers in its header: `// gw2-test: pure` (plain C or C++, which has to build and pass on Linux too), `macos` (#426: macOS headers or frameworks, but no Metal device), `metal` (a Metal
device; `run.zsh metal` is the Mac run in
[CONTRIBUTING](../../.github/CONTRIBUTING.md#the-mac-run)), or `display` (a full-screen window in a GUI session; run only by name, never by `all`). `--build-only`
builds the selected tests and runs none. Then come one or more `// gw2-build:` lines (zsh, from the
checkout's root, writing `$OUT`) and optional `// gw2-run:` lines (default `"$OUT"`). A failed build or
a nonzero exit fails the run; exit 77 is *skipped*, never counted as passed; a test without the lines
is listed as unregistered. `--meson <build>/x64` adds the meson tests of the `gw2` suite (B1's
`bridge-native-smoke`). Native tests take their threads from `tests/gw2/shim/thread.hpp` (X2):
`dxmt::thread`, `mutex` and `condition_variable` are `std::`'s and priorities are no-ops, so a test
checks coordination, not Wine's scheduling. I build the selected tests first, `GW2_TEST_JOBS` at a
time (default: my Mac's CPU count), print `built <n> tests in <s> s`, and then run them one after the
other in name order, so no test runs beside a compiler. A test whose build lines name a file in `$T`
itself, not `$OUT` or `${OUT}_<suffix>`, may share that file with another such test, so I build those
in a chain, one after the other (#308). The tests that link the bridge's unix side share its objects
that way (#326): each skips an object that is already there, and every run deletes them first, so a
kept `GW2_TEST_DIR` never hands over objects of older sources. `autorelease_count_test.m` compiles
its own with `-O2`.

`compile_service_test.cpp` (C1) runs scripted job graphs (GW2-shaped bursts of pipelines sharing
variants, parking, failures, the spurious-dependency rerun, growth to 2 × CPUs) through the compile
service, with every worker's job held at a gate and released one at a time. No scenario may get
stuck, every job completes exactly once, and the queue's count returns to zero. Until #198 it also
ran them through the scheduler the service replaced and compared the traces
([ADR 0015](adr/0015-compile-service-tests-without-the-old-scheduler.md)). Since #303 no check
depends on how fast a worker reaches the gate: a scenario's step is settled when the jobs at the gate
are as many as can run and the service counts exactly those as running, and the declared cases wait
for the set of jobs they expect at the gate, then 8 ms more, and compare. Since #159 it checks `DXMT_WARM_JOBS` (`Options::speculative_jobs`) on the
declared policy: one speculative job at a time while the runs are fast, and at 1 while they are
slow; at 3 with slow runs, three at once beside a normal job on the extra worker, none started
while a demand waits even with slots free, a demanded speculative job ahead of the one queued before
it, and admission back to three when the demands end. A run's time comes from the fake clock (each
job adds its `cost` while it runs), so no real time decides admission.

`retirement_ledger_test.cpp` (L1, #66) checks the retirement ledger (`src/dxmt/dxmt_gw2_retirement.hpp`)
with counting owners: nothing is released before its chunk retires, today's cross-category release
order, ring wrap at 32, 64 and 128 with a stale generation refused, two queues with the same
sequence, repeated and out-of-order retirements refused, no hold after retirement began (even from a
release), and teardown's slot-by-slot drain. Since L2 (#69) also the retention policy against every
hold call site's former gate in each reachable configuration (Metal 3 retained or unretained, the
lifetime check, the residency set, Metal 4), with the scripted release-trace parity run per
configuration. Since L3 (#91) retirement and drain take the completion tokens: an unbound ledger,
another issuer's token (two queues, the same sequence), an empty (moved-from) token and another
issuer's drained token are refused and release nothing. Since #316 `forEachHeldSplit` lists the split
buffers of the unretired chunks for teardown's drain (`DXMT_DRAIN_SPLITS`), and none once their chunk
retired or the ledger drained.

`retirement_recovery_test.cpp` (#113) checks `DXMT_RETIRE_RECOVERY`'s recovery (`retireOrRecover`): a
scripted queue with Metal 4's holds (drawable, presenter, present split) at rings of 32, 64 and 128,
with one injected refusal (an empty token, a missed retirement, a token behind the ledger), gives one
refused retirement that doesn't follow another (one error line), live holds within the ring's worth
afterwards and nothing left refused, where plain `retire()` piles every later hold up until drain; a
refusal lasting two rings (stale generations refused) releases them as their chunks complete; a hold
refused for a retired sequence goes once every chunk the ring may have in flight completed; every
owner checks that its chunk's completion was proved before its release; without refusals, the release
trace equals `retire()`'s. A threaded case (an encode thread holding under the ring discipline while
the finish thread stalls for three rings and recovers, with a ring slot left free until recovery scans
it) runs a second time under ThreadSanitizer (`${OUT}_tsan`): no data race, no early release, nothing
left (the ring slots' owners are atomic since the review of #116).

`chunk_submission_test.mm` (Q2, #78) runs both production adapters on real Metal through the real
bridge table, and a scripted adapter; since L3 (#91) a retirement ledger bound to each adapter is
retired with its `wait` tokens and drained with its `drain` token, and another issuer's token is
refused by the ledger and by the adapter. Since #86 it checks, for every Metal 4 commit, that the
residency hook runs before the commit is submitted (the open commit's queue value still 0). Since #113
the scripted adapter's `retireWaited` (the recovery after a refused retirement) retires the last wait's
chunk once, with that wait's records, and nothing else; and `gw2::retireStep` as `RetireChunk` runs it,
with empty tokens at a middle chunk and at the last committed one: the CPU fence follows the finish
loop's sequence (so `WaitCommittedRetired` returns), the submission retires every chunk once, and the
ledger releases only with a token's completion. Since #316 the Metal 3 adapter gets the ledger's held
split buffers at drain (`held_splits`, as `DXMT_DRAIN_SPLITS=1` passes them), and after `drain()` every
split buffer of the two chunks never waited for has completed.

`paired_replay_test.mm` (B4, #105) replays one frame's packet stream through both interpreters of the
bridge's unix side, through the real table: Metal 3 (`winemetal_unix.c`, on `MTLCommandQueue` command
buffers) and Metal 4 (`mtl4.c`, through the production `gw2::Mtl4Queue` and `gw2::Mtl4Encoding`). The
frame is GW2-shaped: a load chunk retired before it, UpdateSubresource uploads, a scene pass with
argument buffers, `UseResource`, Map'd ring constants moved by `Set*BufferOffset`, `SetFragmentBytes`,
indexed, depth-rejected, instanced and blended draws, 256 KB of `SetFragmentBytes` in one pass (Metal 4's
bytes arena resumes), compute with a barrier, blits, mipmaps, and the present split into a drawable of a
windowless layer. The scene, the rows pass, mip 2, the compute output and the drawable are read back and
compared byte for byte between the backends and with the CPU's values at sample points. The arm64 run
uses `MTL_SHADER_VALIDATION=1`: without it a missing residency doesn't show. A known divergence goes
into the test's `kKnown` list (by readback) with its issue: the comparison and Metal 4's CPU checks of
that readback are reported as XFAIL, Metal 3's still count, and XPASS fails the run (#107). If the layer
gives no drawable, the rest is compared and the test exits 77 (skipped) unless something failed.
A third run (#227) encodes the same frame on Metal 4 with the present as `DXMT_MTL4_PRESENT=mtl3`
encodes it, in a Metal 3 command buffer ordered by the two events; its drawable must equal the Metal 4
run's. `presenter_layer_set_test.mm` runs its swap-chain phases with both presents, then presents 320
frames through the Metal 3 present, each with a back buffer of its own colour cleared on the Metal 4
queue, with and without the frame's commit before the present, and checks that every drawable holds its
own frame's colour, not the next frame's. It runs the colour check through the Metal 4 present too
(#242), with fences ordering the clear, the pass and the next clear as the context's do and the drawable
read back in the pass's command buffer.

`shared_event_listener_test.m` (#127) runs the shared-event listener's real unix handlers
(`winemetal_unix.c`'s `#ifndef DXMT_NATIVE` block, cut out of the source by its build lines, with a
stand-in `NtSetEvent`) as the PE side drives them: start on a thread of its own, destroy from another,
then a join under a watchdog. Destroy before start, destroy racing start (3,000 times, 0–200 µs apart),
delivery on the listener thread, a notification before start, and notifications still pending at
destroy (dropped); the arm64 binary runs under AddressSanitizer. Before the port of athei/dxmt
`0cd8b76e9a`, the joins hung. The last three need a Metal device: without one it runs the first two and
exits 77, skipped, not passed (#131); a third run with `LISTENER_TEST_NO_DEVICE=1` checks that path.

`deferred_destroy_test.cpp` (pure, #424) runs `DXMT_DEFERRED_DESTROY`'s list with the real `ComObject`: a
resource stays whole after its last `Release` until the commit and is destroyed once; a bound one isn't
kept; one taken up again survives; a closed list, or none, destroys at once; and threads that release
while another one commits or closes the list lose and repeat nothing. It also checks that a list goes
with its last reference, which athei's doesn't.

`com_assign_test.cpp` (#247) assigns a `Com` its own raw pointer while it holds the only reference,
for the public and the private flavour, and checks that the object stays alive with one reference
(`SwapDeviceContextState` does this with `state_object_`). Its objects count their references and
mark themselves dead at zero without freeing, so the order before the port of athei/dxmt `dd7c5aa`
(release, then reference) shows as a reference taken on a dead object. `tests/gw2/shim/unknwn.h`
stands in for the names `com_pointer.hpp` takes from `<unknwn.h>`.

`autorelease_count_test.m` (#252) counts what the bridge's creation calls autorelease on a thread
without an autorelease pool, as GW2's render thread is. It links the real bridge like
`paired_replay_test` and makes each call through its thunk on a plain pthread, with
`OBJC_DEBUG_MISSING_POOLS=YES`: the runtime then writes a `MISSING POOLS` line for each object
autoreleased with no pool, and the test counts that thread's lines around each call. On arm64 the
runtime parks an autoreleased object in a thread-local slot until the thread's next autorelease, so
each window ends with a sentinel's autorelease that pushes it out. The calls are
those the front end makes when the game creates a resource or a state object: `newBuffer` (shared,
private, CPU-placed), `newTexture`, `MTLBuffer newTexture`, `newTextureView`, `newSharedTexture`,
`newSamplerState`, `newDepthStencilState`, and the residency set's `addAllocations` that follows a
creation. Each runs once cold and then 100 times, and its release is counted apart. It prints a
`RESULT <arch> <call>: first n, then n in 100; release n in 101` line per call, with the classes the
runtime named, for x86_64 and arm64. A nonzero creation count doesn't fail it. Two controls must each count one
(an object autoreleased on the fresh thread, and one after a pool was pushed and popped there), or the
test fails. Since #269 a release count other than 0 fails it too: Apple's drivers autorelease their
device on every release of a buffer, texture or view (the M1's `AGXG13GDevice`, the runner's
`AppleParavirtDevice`), so the bridge's `NSObject_release` drains a pool of its own around a release
that frees its object (`DXMT_RELEASE_POOL`). Checks that don't depend on the device come first: an
object whose `-dealloc` autoreleases one must count one after a plain `-release` and none after
`NSObject_release`, and a pool released through `NSObject_release` must drain without the runtime
aborting.

`clock_bench.cpp` (#28) is not a native test: it is a Windows .exe that measures the clocks PE code
can read (ns per call, step size, backward steps), and `tests/gw2/clock_bench.zsh <engine> <scratch dir>`
runs it headless under an APFS clone of the engine in a throwaway prefix (winemac disabled). It chose
`gw2::nowNs`'s clock, `QueryPerformanceCounter`: 52 ns a read with 100 ns steps, against `steady_clock`'s
55 ns with 1 µs steps on the wall clock. Every clock finer than Wine's server tick is a crossing into
the unix side; `KUSER_SHARED_DATA`'s interrupt time is a 1.4 ns read but changes only when the
wineserver wakes (about every 18 ms in an idle process).

`stagecache_bench.m` (#159) is not a native test either: it needs DXMT's recorded recipes and the AIR
they use. It replays the R rows of `recipes_1.db` with their AIR from `shaders_320.db` on the real
device, as warming does (every function, then every pipeline), on 1 to 16 threads, and prints each
phase's wall time, the builds by class (both functions new, one seen, …) and a `RESULT threads=
wall=` line. Its header has the build line and where Metal keeps the tool's own cache, which has to
be deleted before each cold run. It started as the perf review's one-thread `stagecache` (2026-11-10).

`cache_dir_test.mm` (macos, #134) checks `DXMT_CACHE_DIR` through the bridge's unix side: absolute, a
cache open (`CacheWriter`, `CacheReader`) creates `<dir>/dxmt/<exe>/<file>` and nothing in the user cache
dir, a trailing `/` changes nothing; unset, the base is `$(getconf DARWIN_USER_CACHE_DIR)`; empty or
relative, it is ignored (no directory created relative to the working directory); longer than the
buffer, the base is refused, not truncated. The PE side's parse (`dxmt_gw2_cache_dir.hpp`, which logs
and shows the base) agrees with the unix side on each value. Since #424 it also reads the table names:
the AIR cache's (`shaders_*.db`) carries the airconv hash, the recipes' (`recipes_1.db`) stays `cache_1`.

That hash is `AIRCONV_SALT` (#424, athei `d9437dd`). `tools/gw2/airconv_salt.py` computes it in every
build, over `src/airconv`, `libs`, `include` and LLVM's version and commit, and the AIR cache's table is
`cache_<AIRCONV_VERSION>_<AIRCONV_SALT>`. A build whose airconv differs starts an empty table, so it never
runs AIR another one generated, and nobody has to bump `AIRCONV_VERSION` for a change of mine. The arm64
and the x86_64 build of a commit have the same hash. An older build's table stays in the file until the
cache is cleared. `airconv_salt.py --self-test` checks what changes the hash and what doesn't.

`update_scope_test.cpp` (pure, #145) checks `gw2::UpdateScope`, the counting of a one-call update:
`MAP`'s buckets and `PACE`'s `map` calls come out the same as the nested
`Map` and `Unmap` scopes give for the same updates, an update inside another entry point's scope is
left to that scope in `PACE`, and the 1 in 64 timing, scaled, lands near the true time, with `MAP` and
`PACE` taking the same interval. Since #150 it also checks the clock's floor (an empty interval reads 0
on average, though the clock steps 100 ns), that a buffer's `Map` reads the clock twice a timed call
(the shim counts `QueryPerformanceCounter` calls) with `MAP` and `PACE` on the same interval, and that
a texture's `Map` is still timed on every call at scale 1. Since #390 it also checks one unsampled
staging `Map` alongside 1,000 sampled fast-path maps in the same presenting-thread frame (`map=`
stays within 10% of the real total and matches `MAP`, with two clock reads for the staging call),
`UpdateScope::beginCopy()`'s separate map and `dcb.copy` timing (three clock reads per timed update,
`MAP` `calls=` unchanged, `MAP` `ms=` equal to `PACE` `map=`), and `Api::Set`'s 1 in 64 sampling.
For #409 it checks the READBACK fields, block rounding and both log limits. With `DXMT_STATS=0`
the copy must leave its record untouched without querying the source or reading the clock.

`create_line_test.cpp` (pure, #202) checks the `CREATE` line's counting: the size classes at their
edges, the buffer usage split, the render and depth targets, and the texture bytes estimate (mip
chains, BC blocks, 3D, layers, and the depth formats' bytes on the Metal formats D3D11's depth formats map to). The kinds' calls and time must equal `PACE`'s `create` on the
presenting thread's interval and in the other threads' pool; a nested `Create*` counts once, under the
outer call's kind and description, and a `Create*` inside another entry point counts in neither. It
runs a second time with `DXMT_STATS=0`, where a create must read no clock and leave every counter at 0.

`rename_trim_test.cpp` (pure, #265) builds the real `DynamicBuffer` and `DynamicLinearTexture`
(`src/dxmt/dxmt_dynamic.cpp`) natively against fake `Buffer`, `Texture` and allocations defined in the
test, with AddressSanitizer: each fake allocation records its birth and its free, and a free of one that
isn't alive fails. A command queue is a `gw2::RenameClock` the test moves. It runs three times. With
`DXMT_RENAME_TRIM=600` and `DXMT_STATS=0`: a burst of 20 renames on each kind, the clock 700 ids on, one
walk empties the queue, `swept` counts the 20 and their bytes, and the current name stays; an allocation
given back 601 ids before the clock goes and one 600 before stays, as does one ahead of the clock; a
resource last mapped through another queue isn't swept by that queue's clock; then a thread destroys
2,000 resources while the main thread walks, and each of their 22,000 allocations is freed once. With
`DXMT_STATS=1` and the switch unset the queue stays at its peak and nothing is freed; first (#375), an
allocation the queues hand out again reaches the residency audit's reuse hook as `rename` (`allocate`)
or `map-page` (`renameImmediate`), and a new one doesn't. With both off a
walk counts nothing, because nothing is listed.

`getdata_flush_test.cpp` (pure, #158) checks `gw2::getDataSkipsFlush`, the rule of
`DXMT_GETDATA_SKIP_FLUSH`: a poll of a query whose chunk is still being recorded flushes, a committed
one's skips, and the switch off, `exact` or an unknown chunk flush as before. A loop of polls without
`DONOTFLUSH` on a query of the current chunk flushes once and then skips.

`texture_view_key_test.cpp` (pure, #155) checks the texture view key's array bit
(`dxmt_texture_view_key.hpp`): for each of Metal's texture types, the bit of a key built from a view of
that type matches the mask `checkViewUseArray` used before, and the key's other fields are unchanged;
the index keeps 27 bits. It then drives `resolveViewUseArray`, the body of `Texture::checkViewUseArray`,
over a fake texture with `createView`'s search, for every type, both of the shader's wishes and both
values of `DXMT_VIEW_KEY_ARRAY_BIT`: a match returns the key, without reading a descriptor when the bit
is trusted; a mismatch returns the counterpart view (type and slice count from the test's own table),
created once and found again; 3D and texture buffers keep their key.

`binding_hazard_test.cpp` (pure, #147) drives the real `BindingSet` (`dxmt_binding_set.hpp`) through
what the context does with a texture bound as a shader resource and then as a render target, with
`DXMT_SKIP_SAME_SRV`'s skip test and `ResolveSRVHazard`'s unbind loop copied from the context (the
setters themselves need the PE toolchain and Metal). A plain view set again is skipped. A view that
can be an output is never skipped, is unbound by the render target, and is bound again afterwards. A
slot that held a plain view and was given one that can be an output keeps upstream's clear hazard bit,
so the render target's unbind misses it and the skip's test would match; with the switch's
`set_hazard`, neither happens.

`slot_walk_test.cpp` (pure, #203) checks `DXMT_SKIP_EMPTY_SLOTS`'s walk (`visit_settable_slots` and
`BindingSet::bound_range` in `dxmt_binding_set.hpp`), with the per-slot bodies of `SetShaderResource`
and `SetSamplers` copied from the context. `bound_range` matches `test_bound` for every range of 1 to
64 slots, across the 64-slot word. 200 runs of 400 random steps (calls of 1 to 64 slots, some of 0 or
more than 64, null and non-null entries, the last call repeated or partly replaced, both values of
`DXMT_SKIP_SAME_SRV`, draws that clear the dirty bits, render targets that unbind their views) go
through the full and the skipping walk on two sets; after every step both emitted the same binds and
unbinds in the same order, moved the same counters, and hold the same views and bound, dirty and hazard
bits. It prints both walks' ns a call on GW2's shape (32 slots, 3 non-null) without asserting on them.

`setter_count_test.cpp` (pure, #365) checks the PSO line's seven setter fields (`dxmt_gw2_setters.hpp`).
The context's part of `OMSetBlendState`, `OMSetDepthStencilState`, `RSSetState`, `SOSetTargets`, a new
render pass and `PreDraw` is copied from the context, with the counting hooks where the context has
them. Each state is set twice, next to a changed factor, a factor of `-0` for `0`, a changed state, a
changed reference and `RSSetState(NULL)` with a state bound, which don't count. The counts go out over
two chunks, and the fields read back from `setterFields` equal the expected calls and the commands the
draws emitted. The next window reads 0. A second run with `DXMT_STATS` off reads 0 everywhere.

`emit_window_test.cpp` (pure, #148) checks the emit window (`dxmt_gw2_emit_window.hpp`) over the
fork's own ring allocator and command list, with a fake queue that commits and completes chunks as
`CommandQueue` does and a ring of 64 KB blocks. Nothing the ring hands out may overlap a command of a
chunk that hasn't completed, and each command runs in its own chunk with its payload intact. It covers
a commit in the middle of a run of emits (each side in a slab taken while its own chunk was current),
three chunks sharing a block whose first two complete before another user takes most of a block (run
once more without the reset on commit, where the check must catch the reuse), commands larger than a
slab, and 300,000 random steps of emits, other users' allocations, commits and late completions. It
prints the ns an emit before #148 (an out-of-line ring allocation per command) and through the window.

`present_cursor_test.m` (display, #225, for #223) is a probe, not a check of my code: a borderless
full-screen window with one `CAMetalLayer` set up as my presenter sets it up, a frame pass with a GPU
cost calibrated to `--gpu-ms` (13 ms by default) and a present pass, presented the Metal 3 way
(`--present mtl3`), the Metal 4 way (`--present mtl4`, with `--layer-set queue`, `--empty-commit off`,
`--present-thread queue`, and #230's `--present-at done` and `--wait-for-drawable off` as one-flag
variants that combine), or the frame on Metal 4 and the present through a
Metal 3 command buffer joined by two shared events, as #227's `DXMT_MTL4_PRESENT=mtl3` does
(`--present mtl3-on-mtl4`), while `--pointer wave` moves the pointer 80 times a
second. Each second it prints the frame interval, missed refreshes, `presentedTime` minus the take,
how long Metal held the present pass, how many passes started while their surface may still have been
on screen, and the layer's private `displayCompositingInternalStatus`; a line on a composited layer says
that run can't show #223. For #230 it also has, on every way, what the game's process has and it didn't:
`--hud-lines on` (DXMT's five Metal HUD label lines a frame, private), `--encode-thread wine` (wineserver's
Mach policies for a time-critical thread), `--layer wine` (the layer and view tree of Mach9's Mac driver),
and the arm64 binary in a bundle with Game Mode's keys. `tests/gw2/run.zsh display` runs both ways and each
variant for 600 frames with `MTL_DEBUG_LAYER=1` (`--wait-for-drawable off` plain, and once with the layer,
whose stop doesn't fail the run), as arm64 and x86_64, with the pointer still, and prints one `RESULT` line
a run. `tests/gw2/present_cursor.zsh <test arguments>` is one run with `sudo sample WindowServer 10 10`
beside it: its `RESULT` line puts `passwait` and `early` first, then (#237) `refreshes 1=… 2=… 3=… 4+=…
max=…` (the summary's intervals by whole refreshes of the display's rate, from the test's `intervals:`
line; `refreshes=none` from a binary without it) and `shown p50=… p95=…`, then the window server's
frame-info thread counted as in #223 (`tests/gw2/ws_sample_count.py`). It needs a logged-in GUI session, a display and,
for the Metal 4 ways, Metal 4, and exits 77 without them. The source's header has the flags, the fields,
what each #230 variant's result means and what it can't tell.

`layer_poll_test.cpp` (pure, #156) checks when the presenter asks the bridge for its layer's screen
values (`dxmt_gw2_layer_poll.hpp`): at every Present with `DXMT_LAYER_PROPS_POLL_MS=0`; with 250 ms at
the first Present, then not before 250 ms after the last ask (8 asks in 2 s at 60 fps); and at the
next Present after a resize, which restarts the interval.

`present_section_test.cpp` (pure, #224) builds the PRESENT section (`dxmt_gw2_present.cpp`) with the
bridge's presented records scripted. It checks `drawwait`, `early` and `inuse` on made-up times with
three surfaces in turn: a pass that ends before, at and after its surface's previous frame left the
screen, a surface seen the first time, a frame without a pass time, a frame whose GPU times come a
window late, a lost record and a dropped frame. It also feeds 200 windows of made-up sessions (drops,
losses, late or missing GPU ends, the vsync grid, the frame limiter, no grid) to the section and to a
copy of it from `215e15a`: everything before ` drawwait=` must be the same, so `presented`,
`aftergpu`, `nogpu`, `missed` and `starved` keep their values. It also checks the skip count the
section uses (`skippedRefreshes`, `skipWasQueued`) on known values. Since #324 it checks
`nodrawable`: 0 in a window where every present had a drawable, the count of `presentNoDrawable`
calls in the next line (none skipped with `DXMT_PRESENT_SKIP_NIL` unset), kept while no line prints,
and 0 again in the line after. Since #371 it also checks `presentLayerAlpha` and
`presentApplyLayerOpaque` with `DXMT_LAYER_ALPHA` unset, verifying that `opaque` stays true and the
off log line does not name `DXMT_LAYER_ALPHA`.

`present_choice_test.cpp` (pure, #283) checks the kind of present the Metal 4 branch of the context's
present case picks once (`dxmt_gw2_present_choice.hpp`): a minimum duration over a deadline over a
plain present, and that each choice calls exactly one of a Metal 3 command buffer's three presents.

`shown_wait_test.cpp` (pure, #271) checks `DXMT_MTL4_SHOWN_WAIT` (`dxmt_gw2_shown_wait.hpp`) through a model of the encoding context's two halves (the flag on a texture write, the wait in the flush). With `next`, the wait follows every present. With `write`, a frame that writes only offscreen textures doesn't wait, and each kind of write to the back buffer (render target, clears, UAV clear, CopyResource, CopySubresourceRegion, UpdateSubresource, compute and pixel UAV, resolve, MetalFX output) waits right before its encoder, once; a read doesn't; a merged encoder hands the wait on; a write after the present in the same chunk waits for it; a second swap chain's present waits right away, and one that falls back to the Metal 4 way places the first texture's deferred wait. Then the queue arithmetic: 600 frames at 60 Hz, 13.6 ms of GPU work, every 10th 18 ms, three drawables that come back a refresh late (flip) or on time (copy), and a pass that must end by 1 ms after a vsync. These timings are a model (it gives `aftergpu` 33 ms with flip and 50 with copy; my logs read 32.2 and 48.3). With flip, `next` skips a refresh for each long frame and `write` none, also with 12 ms of back-buffer writes; with copy, `next` skips none; a 35 ms frame still skips with `write`. Its `RESULT` line gives the counts. Since #316 it also checks `ShownRepair`, the CPU's signal for a failed Metal 3 present, against a scripted event: without a failure no call reaches the event; a failure raises `shown`; when the GPU signals a later present between the CPU's read and its set, the set lowers `shown`, and that later present raises it back to the highest value.

`cadence_test.cpp` (pure, #314) checks `DXMT_STEADY_SLEEP`'s deadline arithmetic (`dxmt_gw2_cadence.hpp`) against `LimitFrameRate`'s and `ThrottleBackground`'s wall-clock steps, replayed on plain integers: the first frame arms, a fixed cadence, an oversleep that comes back on the next frame, an overrun that restarts it, an interval of 0 that disarms, and the throttle's restart. Then 1,000 random frames of each agree step for step. No real time is read.

`presenter_layer_set_test.mm` (metal, #184, #185, #224) runs DXMT's presenter on a real Metal 4
queue. Since #224 it ends with 8
tracked presents on each path, Metal 4, Metal 4 with `DXMT_MTL4_PRESENT=mtl3` and plain Metal 3, and
prints each one's PRESENT line. Since #324 a run with `DXMT_PRESENT_SKIP_NIL=1` (arm64) resizes a
swap chain to 0 x 0 and presents twice on Metal 4 and twice with `mtl3`, each skipped as the context
skips it, without a command buffer error or a hang. Its `RESULT nil-drawable` lines say how many
were skipped, or that the layer still gave a drawable at that size. Since #384 it also runs the Metal 4 colour check once on a queue with
`DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1` (`enableRenderFenceAllStages`: every frame shows its own
colour and `METAL4` has no `serialize=` field) and once more on a queue with
`DXMT_MTL4_SERIALIZE`'s `stages`: the present pass's fence wait and update reach `Mtl4RenderEncoder`
through `encodeCommandsMetal4`'s callbacks, so `METAL4 serialize` counts four widened fence
operations a frame (the clear's two and the present pass's two), and every frame still shows its own
colour.

`presenter_layer_alpha_test.mm` (metal, #371) runs DXMT's presenter (`dxmt_presenter.cpp`,
`dxmt_gw2_present.cpp`) through the real bridge (`_MetalLayer_setProps`, `_MetalLayer_getProps`) and
`dxmt_command.metal` on a Metal 3 queue and `CAMetalLayer`, so it runs on GitHub's runner as well as
on a real Mac. It runs on x86_64 and arm64 with `DXMT_LAYER_ALPHA` unset, `0`, `true` and `1` (plus
`MTL_DEBUG_LAYER=1` on arm64 with `1`), starting the layer at the opposite opacity each time, checks
the `Presenter: layer opaque=…` log line in both states, presents a half-transparent premultiplied
back buffer (1x and 4x MSAA), reads back both `CAMetalLayer.opaque` and the drawable pixels, and
checks that resizing and toggling display sync keep the layer's opacity.

`residency_audit_test.mm` (metal, #375) runs `DXMT_MTL4_RESIDENCY_AUDIT` on a real Metal 4 queue with
the device's residency set, `Mtl4Queue`, `Mtl4Encoding` and the bridge's unix side as DXMT runs them,
and reads the `AUDIT:` lines back from stderr. A clean frame (a render pass whose attachment the
device's set holds, a `WMT_CMD_RESIDENT` buffer and argument-buffer texture, `Set*Bytes`, a fill of a
buffer only the chunk's set holds) logs nothing. Each planted case logs its one line: an attachment in
no set (`noset`), a resident buffer removed from the device's set between its encoder and the commit
(`removed`), one freed there (`released`), one removed while its commit waits on an event (`early`),
a chunk begun on the ring slot of one whose two command buffers wait on an event, and `retire()` of
a chunk whose commit waits on an event (`allocator`, last, since Metal may then fault the queue). A
ring block DXMT's `RingBumpState` rewinds, a rename queue's allocation and a `Map` fast path page handed
out again while a commit that reads them waits on an event log one `reuse` line each, and none once it
completed. The test checks a missing root after 40,000 notes both across encoders and within one.
`mtl4_audit_log_test.cpp` also exercises 40,000 distinct roots and checks that growth preserves the
earlier notes. The Metal test’s `RESULT cost` line gives the replays' and the commit's time per command buffer
with and without the audit (40 render encoders, about 2,400 allocations, alternating queues; without
it, none of the audit's `UseResource` packets) and the check's own time from the AUDIT section.

`serialize_test.mm` (metal, #382, #384) runs each part of `DXMT_MTL4_SERIALIZE`
(`Mtl4Queue::enableSerialize`) alone, on a queue of its own, on a real Metal 4 queue with `Mtl4Queue`,
`Mtl4Encoding` and the bridge's unix side. A writer is a slow pass that ends by writing a token (a
compute thread that spins for milliseconds, a render pass of a million fragments, each with a scratch
word of its own, whose last one writes it, or a 128 MB blit fill), a reader a pass right after it that
copies that word. Each check is one writer and one reader a round, with nothing else to order them:
`barriers` and `exec` each run every writer kind before every reader kind (compute, a render pass's
one fragment, blit), each pair alone in a command buffer with no fence, so only the reader's queue
barrier can hold it; `split` puts the writer and the reader in a chunk's two command buffers straight
on `Mtl4Queue`, and the second must start on the GPU after the first ended; `present` makes the writer
a Metal 3 present's command buffer (`beginMetal3Present`, `commitMetal3Present` with the wait the part
asks for) and the reader a Metal 4 blit after it; `stages` reads the token in a render pass's vertex function behind a fence waited only before its
fragment stage, and writes the token in a render pass's fragment function behind a fence updated
only after its pre-raster stages before a compute reader (checked both through
`DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1` with `enableRenderFenceAllStages()`, where `METAL4` keeps no
`serialize=` field, and through `DXMT_MTL4_SERIALIZE=stages`); `relays` has the writer put the token
in a relay slot's first word and the reader read the slot's second word, which only the relay's own
copy fills (the same relay without its wait runs as an unchecked control). Each reader must copy the
token in every round, and
`METAL4 serialize` must count each part's barriers, waits, presents, widened fence operations and
copies, and nothing for parts that are off. `1` runs #382's checks again. The same rounds without any
part run first and print, unchecked, how often each reader came too early (on the M1: 8 of the 9
pairs, the second command buffer, the reader after a Metal 3 present and the vertex read, in every
round). Its `RESULT
cost` lines give the GPU span and the encoding time of chunks of 46 independent compute encoders in
two command buffers, with and without `1`, `barriers` and `exec`, alternating, and of chunks of 37
fenced render passes in two command buffers, with and without `DXMT_MTL4_RENDER_FENCE_ALL_STAGES=1`,
alternating.

`fence_relay_test.mm` (metal, #384) checks the fence order DXMT relies on, on the same real queue, as
#384's probe of its ranked list. A writer of each kind updates a fence; a reader of each kind (compute,
blit, a render pass that reads in its fragment function and waits before its pre-raster stages, its
fragment stage or both) waits on it directly, or through a relay: an empty compute encoder that waits
before the blit stage and updates after it (the present's relay, MetalFX's begin and end, a skipped
pass), the same with a 4-byte copy, or an empty clear pass. Every fenced reader must see the token in
every round. A compute pair with and without an empty compute encoder between them, in one command
buffer or two, and a pair with the token stored or loaded atomically, or behind a queue barrier with or
without a cache flush, must too. The unfenced counts are printed: on the M1 an empty compute encoder
between two passes orders them by itself.
