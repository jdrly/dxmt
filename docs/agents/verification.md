# Verification and fast local iteration

Keep the feedback loop short while holding the fork's quality bar.

## Shared host ccache

- **Native tests (`tests/gw2/run.zsh`):** automatically detects `ccache` on `PATH` and shares
  `${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache` across runs and fresh
  worktrees (`CCACHE_MAXSIZE=10G`, `CCACHE_BASEDIR=$PWD`, `CCACHE_NOHASHDIR=true`,
  `CCACHE_SLOPPINESS=time_macros`). Compile-and-link test headers are split transparently into
  per-source `ccache -c` calls plus a link step (with `dsymutil` for `-g` on macOS), and a `ccache:`
  hit/miss summary line prints after the build phase. Pass `GW2_TEST_NO_CCACHE=1` or set
  `CCACHE_DISABLE` to bypass it.
- **Local Meson/Ninja builds (`.github/gw2/ccache.zsh local`):** run
  `eval "$(.github/gw2/ccache.zsh local [build-win64.txt ...])"` before `meson setup` / `meson compile`
  to share the same host cache across worktrees (re-run `eval` if switching worktrees in the same
  shell so `CCACHE_BASEDIR` tracks `$PWD`). When `build-arm64ec.txt` is passed or picked up by
  default, `CCACHE_DEPEND=1` is exported for that shell so `-marm64x` caches without `-E` errors
  (ADR 0016; it also applies to x86 trees in the same shell, or pass `build-win64.txt` explicitly to
  omit it). Falls back cleanly if `ccache` is not installed. DXMT's `meson.build` defines no
  precompiled headers, so no PCH disable flag is needed.

## Diff-scoped test runs

- During local iteration, run only the tests touched by your diff:
  - `tests/gw2/run.zsh --scope auto` (classifies `git diff --name-only <base>...HEAD` plus working-tree
    edits against `origin/gw2-on-mac` via each test's `gw2-build` sources and transitive `#include`
    graph, falling back to `full` for core headers such as `src/winemetal/*.h` and `include/*`,
    `run.zsh`, `tests/gw2/shim/`, or unmatched paths).
  - `tests/gw2/run.zsh pure --scope auto` on Linux or when only pure tests apply. A `pure` test has to
    build and pass on Linux with clang (#426); one that needs a macOS header or framework but no Metal
    device is `macos`.
  - `tests/gw2/run.zsh --scope <area>[,<area>...]` (`bridge`, `cache`, `visibility`, `mtl4`,
    `residency`, `present`, `stats`, `compile`, `submission`, `deps`, `context`, `switches`, `util`).
  - `tests/gw2/run.zsh --filter <glob>` (repeatable) to run specific test names, or `--list` to
    preview selection without building.
- Run `tests/gw2/run.zsh all` (or `--scope full`) when verifying a final change that touches shared
  headers or the runner. On the PR, `GW2` CI runs every pure test on Linux and the `macos` and `metal`
  tests with `--scope auto`. The push after the merge runs the full suite on a Mac
  ([CI](../gw2/README.md#ci)).

## Lean verification discipline

1. **Fix real review findings directly.** Do not add bloated regression tests for trivial, obvious,
   or one-line fixes. Add or extend a native test only when it guards a real regression class that
   existing tests do not already cover.
2. **Skip multi-round benchmarks on non-perf deltas.** Do not run alternating A/B or multi-round
   benchmarks for docs, CI/build tooling, diagnostics, refactors, or code off the hot frame path.
   Benchmark only when a change claims a performance improvement or alters hot-path behaviour.
3. **One clean push after pre-PR review.** Use `--scope auto` and local syntax/lint checks while
   iterating, get the pre-PR review clean before pushing, and avoid churn pushes that burn CI
   minutes.
