# A pull request takes one Mac, and the 0.1.x builds run at night

Decided 2026-12-24. Status: accepted (#426). Supersedes
[ADR 0013](0013-a-push-run-skips-tests-a-green-pull-request-ran.md) and extends
[ADR 0016](0016-ccache-for-pull-request-builds.md).

GitHub runs at most five macOS jobs at a time for my whole account, and the `xcode-27` runners are the
ones I wait for. A pull request here took three of them and a push up to four. In my last 30 runs a pull
request took a median of 14.1 to 22.6 minutes, and 18 jobs never got the runner they asked for, which
cost 453 minutes of waiting. Seven of those were `Build i386`, a build for 0.1.x. Run 50927693299 shows
the shape of it: `Build arm64` took 3:52 and `Build x86_64` 3:32, then `Native tests` got a Mac 28
minutes later and took 4:37, of which 186 s compiled 59 tests without a cache.

So every job that doesn't need a Mac leaves it, and what does need one shares one:

- **Linux** runs the 40 tests that are plain C or C++, the zsh and Python self-tests and the footprint.
- **One Mac**, `Build arm64`, builds, checks the build against Mach9, holds its warnings to a list, and
  then runs the tests that need macOS: 4 `macos`, 15 `metal`, and the meson `gw2` suite. The tests
  compile through the same ccache as the build. A pull request runs those its diff reaches
  (`run.zsh --scope auto`), a push runs all 59.
- **The 0.1.x builds** run in a nightly, once per commit, and in a pull request only when x86_64's own
  inputs change. Publish doesn't wait for them.
- **Only docs** (`*.md` and `docs/`) in a pull request: no Mac, no tests, only Lint.

`.github/gw2/changes.py` decides this from the event and the file list, and has a self-test.

## Consequences

- A push always runs every test. ADR 0013 let it skip them when a green pull request had tested the same
  tree. With tests picked by the diff, a green pull request no longer shows that. The push also runs the
  40 pure tests on the Mac, because Linux doesn't stand in for all of it: clang 18 with libstdc++ on
  x86_64 there, Apple's clang with libc++ on arm64 here. A pure test that fails only on the Mac now shows
  after the merge, and it stops Publish.
- An x86_64 or i386 regression shows up to a day after the merge. `gh workflow run gw2.yml --ref <branch>`
  builds both for a branch before it. A pull request that changes only `MINGW_GCC_VERSION` or the 0.1.x
  jobs in `gw2.yml` doesn't build them by itself.
- `Build x86_64` was the only job that ran the meson `gw2` suite (`bridge-native-smoke`,
  `bridge-manifest`, `airconv-gs-vertex`). `Build arm64` compiled the three all along and now runs them.
- `Build arm64` had no warnings list. `.github/gw2/warnings-arm64.txt` starts with the 13 its log had on
  2026-12-22. The cold push run (50933485292) and the warm pull request run (50927693299) had the same 13,
  so ccache replays them. Two are the linker's and name the engine's macOS, so a new Mach9 can move them.
- The broken-copy check tests `check-mach9.zsh`, not the build. A pull request runs it when it changes
  that script, one of its Python scripts or `gw2.yml`, where the pins are. A push and the nightly always do.
- A pull request's arm64 build stays an artifact, so I can play it before the merge. The 0.1.x artifact
  comes from the nightly.
- `Pure tests` installs zsh and ccache from Ubuntu's mirror, which #174 had avoided. apt retries five
  times. A mirror that stays down makes the job red, and no Mac time is lost with it.
- Each push, nightly and run by hand has a concurrency group of its own. In a shared one GitHub keeps one
  run waiting and cancels it when another arrives, so the second of three quick pushes lost its archive.
  Publish has its own group, so two pushes don't upload at once.
- GitHub disables scheduled workflows in a fork until I enable them, and in any public repository after 60
  days without activity. The schedule sits in `gw2.yml`, so the second would stop the pull request checks
  too. After the merge I check that the first nightly started, and enable it on the Actions page if not.
- The nightly skips a commit that a nightly already passed. A red one runs again the next night, and the
  red run stays in the list.

## Alternatives I rejected

- **Letting Publish wait for the 0.1.x builds.** Mach9's engine takes nothing from them, and they held up
  its archive.
- **Emulating Foundation and `os/lock.h` on Linux** to move the last four tests. They test
  `src/winemetal/unix/cache.c` and `visibility_slots.h`, which only ever run on macOS.
- **Keeping the pure tests on the pull request's Mac too.** It is the compile time I wanted to save.
- **A Mac of my own as the runner.** This repository is public, and a pull request's code would run on it.

## Evidence

- #426 and the CI audit of 2026-12-24 (GW2 on Mac workspace,
  `docs/research/ci-cd-council-redesign-2026-12-24.md`). It estimated 3.6 to 4.5 minutes for a warm pull
  request. Nothing has measured that yet: the first pull request after this one, with the caches its
  push saved, will.
- The audit counted 43 pure tests for Linux. 44 were registered as pure, and 40 build and pass there.
