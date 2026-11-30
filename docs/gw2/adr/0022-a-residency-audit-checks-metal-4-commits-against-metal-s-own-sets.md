# A residency audit checks Metal 4 commits against Metal's own sets

Decided 2026-11-30. Status: accepted, as a diagnostic (#375).

One tester's M2 Max on macOS 26.6.2 faults on Metal 4 at the Lion's Arch aerodrome after two or three
minutes: `kIOGPUCommandBufferCallbackErrorPageFault`, always in the frame's first command buffer, then
`SubmissionsIgnored` and a frozen picture (#353, #374). Metal 3 doesn't fault there, my M5 doesn't
fault at all, and nobody can make it happen on demand. A page fault is the GPU touching memory that
isn't resident or was freed. Metal's validation layer can't look: GW2 doesn't get past its launcher
with it on. So DXMT has to check itself, in the tester's own session, and name what it finds.

I decided:

- **Metal answers, not DXMT's bookkeeping.** At each commit, after the device set's and the chunk
  set's commits and before the queue commit, one bridge call asks `containsAllocation` of each set
  the command buffer sees: the device's (on the queue), the chunk's (if the command buffer uses it)
  and one it uses directly (the layer's, for a Metal 4 present). The flags that leave an allocation
  out of the chunk's set (#153) are DXMT's own claims, and a hole in them is what this looks for, so
  checking them against a model of the same rules would miss it.
- **The replay says what a command buffer uses.** Metal 4's replays already resolve every allocation
  they name to what the sets hold (a view's parent, a buffer-backed texture's buffer, a heap). With
  the audit on, they note each one in a log the encoding hands them, also what they leave to another
  set. What an argument buffer points at and the device's set holds has no packet at all, so with the
  audit on, `ArgumentEncodingContext` encodes a `UseResource` flagged `WMT_CMD_RESIDENT` for it, once
  per encoder, which the replay notes and Metal never sees.
- **Time comes from a registry of handles.** Device-set adds and removes and DXMT's frees of buffers
  and textures are kept per Metal handle, with the frame and the last commit that used it. That tells
  a removal or a free after the encoder (Metal isn't asked about a freed handle), and a removal or a
  free while that commit hasn't completed, by the queue's event.
- **The command allocator is checked too.** The study ranks the allocator pool first. A reset while
  one of the chunk's command buffers, the split-off ones included, hasn't completed or is open, and a
  chunk begun on an allocator not reset since its last use, are violations.
- **Off by default, turned on by a line.** `DXMT_MTL4_RESIDENCY_AUDIT=1` in the tester's
  `compatdb.local`; the app gets nothing. It logs the first 20 violations as `AUDIT:` lines and counts
  all of them in the `AUDIT` section.

## Consequences

- Off, the replays get no log and check one null pointer where they name an allocation, the queue has
  no audit object and checks one null pointer per begin, commit and retire, and the hooks in
  `residency.cpp` and the two frees are one relaxed load each. `Metal4.hpp`'s `UseResource` now zeroes
  its packet flags, which the replay reads for `UseResource` since this change.
- On, a command buffer that names about 2,400 allocations costs the encode thread 1.0 to 1.5 ms more
  in the replays and 1.6 to 1.9 ms more at the commit on the rented M1 (`residency_audit_test`,
  x86_64 and arm64). That can change the timing of a race, so a session with the audit that doesn't
  fault says less than one without it.
- `residency_audit_test` plants each kind and a clean frame on a real Metal 4 queue. It joins the Mac
  run's Metal 4 tests.
- **Reuse is checked too.** A rename queue's allocation (`rename`), a `Map` fast path page
  (`map-page`) or an allocation ring's block (`ring`) handed out again for new contents while a commit
  that reads it hasn't completed is a `reuse` violation. That isn't a residency hole, but it gives the
  GPU garbage: an index or indirect-argument buffer overwritten under a pending commit fetches out of
  bounds (a page fault) or runs garbage draws (a hang), and two of 0.2.1's four errors were hangs.
  The check compares the allocation's last commit with the queue's event at the moment DXMT hands it
  out, and a commit with any reuse after its encoder. Staging resources' own queue counts as `rename`. The GPU-private copy-temp ring's blocks report their free as well.
- The Metal 3 present's command buffer and MetalFX's encode aren't audited: Metal 3 retains what it
  uses, and MetalFX puts its two textures into the chunk's set itself.

## Alternatives I rejected

- **Metal's validation layer.** GW2 doesn't reach Direct3D 11 with it on, and the lines it gave came
  from the launcher's Direct3D 9 layer (#353's study).
- **Shader validation (`MTL_SHADER_VALIDATION`).** It names a draw that reads outside the residency
  sets, and the study proposes it for my M5. It slows every draw, it doesn't see the allocator or a
  free under a running commit, and it needs a run I set up by hand. The audit can ship in the tester's
  build. Both can run.
- **The lifetime check (`DXMT_LIFETIME_CHECK`).** It exists only in a diagnostic build, and it checks
  DXMT's references, not residency.

## Evidence

- #353 and its study (`advisor-plans/2026-11-30-metal4-fault/STUDY.md` in my workspace): a
  never-resident sampled texture faults on the M1 and the M5 alike; a pending remove already makes
  `containsAllocation` false.
- `tests/gw2/residency_audit_test.mm` on the rented M1 (macOS 26.7.3), x86_64 and arm64.
