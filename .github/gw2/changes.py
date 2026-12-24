#!/usr/bin/env python3
"""gw2 (#426): what a run of .github/workflows/gw2.yml has to check, as lines for $GITHUB_OUTPUT.

  changes.py <event> <green>   the pull request's changed files on stdin, one per line
  changes.py --self-test

<event> is GitHub's event name. <green> is the number of nightly runs that already passed on this
commit. The flags are 1 or 0:

  run_mac          the pure tests on Linux and Build arm64 with the macOS tests. 0 for a pull request
                   that changes only Markdown and docs/
  run_broken_copy  check-mach9.zsh also has to fail on a broken copy of the build
  run_legacy_x86   the 0.1.x builds under Rosetta: Build x86_64, and Build i386 outside a pull request
  test_scope       the macOS tests' --scope: auto (by the diff) or full

Only a pull request is narrowed. An empty list, or one as long as GitHub's limit, means I don't know
what changed, so everything runs. A nightly on a commit that a nightly already passed runs nothing.
"""
import sys

# GitHub lists at most 3,000 files of a pull request
LIMIT = 3000

WORKFLOW = ".github/workflows/gw2.yml"  # holds the Mach9 and toolchain pins too
BROKEN_COPY = {
    WORKFLOW,
    ".github/gw2/check-mach9.zsh",
    ".github/gw2/exclusive-pairs.py",
    ".github/gw2/patchable-calls.py",
    ".github/gw2/zero-export.py",
}
LEGACY_X86 = {
    ".github/gw2/warnings-x86_64.txt",
    ".github/workflows/ci.yml",
    "build-win32.txt",
    "build-win64.txt",
}
# run.zsh falls back to full by itself for its own files; it can't see the CI's
FULL_TESTS = {
    WORKFLOW,
    ".github/gw2/ccache.zsh",
    ".github/gw2/changes.py",
    ".github/gw2/toolchain.zsh",
    "tests/gw2/run.zsh",
    "tests/gw2/stagecache_bench.m",
}


def is_doc(path):
    return path.endswith(".md") or path.startswith("docs/")


def flags(event, green, files):
    if event == "schedule" and green:
        mac = broken = legacy = False
        full = True
    elif event != "pull_request":
        mac = broken = full = True
        legacy = event != "push"
    elif not files or len(files) >= LIMIT:
        mac = broken = legacy = full = True
    else:
        changed = set(files)
        mac = not all(map(is_doc, changed))
        broken = bool(changed & BROKEN_COPY)
        legacy = bool(changed & LEGACY_X86)
        full = bool(changed & FULL_TESTS)
    return {
        "run_mac": int(mac),
        "run_broken_copy": int(broken),
        "run_legacy_x86": int(legacy),
        "test_scope": "full" if full else "auto",
    }


def self_test():
    pr = "pull_request"
    cases = [
        # event, green nightlies, files -> mac, broken copy, legacy, scope
        (pr, 0, ["README.md", "docs/gw2/adr/0001.md", "docs/a.png"], (0, 0, 0, "auto")),
        (pr, 0, ["docs/gw2/README.md", "src/dxmt/dxmt_format.cpp"], (1, 0, 0, "auto")),
        (pr, 0, ["mydocs/a.txt"], (1, 0, 0, "auto")),
        (pr, 0, [WORKFLOW], (1, 1, 0, "full")),
        (pr, 0, [".github/gw2/check-mach9.zsh"], (1, 1, 0, "auto")),
        (pr, 0, ["tests/gw2/run.zsh"], (1, 0, 0, "full")),
        (pr, 0, ["build-win64.txt"], (1, 0, 1, "auto")),
        (pr, 0, [".github/workflows/ci.yml"], (1, 0, 1, "auto")),
        (pr, 0, [], (1, 1, 1, "full")),
        (pr, 0, ["docs/a.md"] * LIMIT, (1, 1, 1, "full")),
        ("push", 0, [], (1, 1, 0, "full")),
        ("push", 1, [], (1, 1, 0, "full")),
        ("schedule", 0, [], (1, 1, 1, "full")),
        ("schedule", 1, [], (0, 0, 0, "full")),
        ("workflow_dispatch", 1, [], (1, 1, 1, "full")),
    ]
    for event, green, files, want in cases:
        got = tuple(flags(event, green, files).values())
        if got != want:
            sys.exit(f"changes.py: {event}, {green}, {files[:3]}: {got}, expected {want}")
    print(f"changes.py: {len(cases)} cases ok")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    elif len(sys.argv) == 3:
        files = [line for line in sys.stdin.read().splitlines() if line]
        for name, value in flags(sys.argv[1], int(sys.argv[2]), files).items():
            print(f"{name}={value}")
    else:
        sys.exit(__doc__)
