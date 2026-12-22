#!/usr/bin/env python3
# gw2 (#424): writes airconv_salt.h, which defines AIRCONV_SALT: a hash of what decides the code
# airconv generates. The AIR cache's table is cache_<AIRCONV_VERSION>_<AIRCONV_SALT>
# (src/winemetal/unix/cache.c), so a build never reads what another airconv wrote.
# The idea is athei/dxmt's (d9437dd).
#
#   airconv_salt.py OUTPUT SOURCE_ROOT LLVM_INCLUDE
#   airconv_salt.py --self-test
#
# It hashes every file under src/airconv (the sources, the Metal shaders, the build files), libs (the
# DXBC parser) and include (the headers), each with its path relative to SOURCE_ROOT, in sorted order.
# Names that start with a dot and __pycache__ are skipped. From LLVM it takes the version
# (llvm/Config/llvm-config.h) and the commit (llvm/Support/VCSRevision.h, which not every LLVM has).
# The rest of llvm-config.h says which host LLVM was built for, and the arm64 and the x86_64 build of
# one commit have to give one salt.
#
# The build runs it every time: Meson doesn't know a file one of the directories gains. The header is
# written only when the salt changes, so the same salt rebuilds nothing.
import hashlib
import os
import re
import sys
import tempfile

SOURCE_DIRS = ("src/airconv", "libs", "include")
LLVM_CONFIG = "llvm/Config/llvm-config.h"
LLVM_REVISION = "llvm/Support/VCSRevision.h"
LLVM_DEFINES = (
    (LLVM_CONFIG, re.compile(rb"^#define[ \t]+(LLVM_VERSION_\w+)[ \t]+(.*?)[ \t\r]*$", re.M), True),
    (LLVM_REVISION, re.compile(rb"^#define[ \t]+(LLVM_REVISION)[ \t]+(.*?)[ \t\r]*$", re.M), False),
)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def source_entries(root):
    for top in SOURCE_DIRS:
        base = os.path.join(root, top)
        if not os.path.isdir(base):
            raise SystemExit(f"airconv_salt: no {base}")
        for directory, names, files in os.walk(base):
            names[:] = [n for n in names if not n.startswith(".") and n != "__pycache__"]
            for name in files:
                if not name.startswith("."):
                    path = os.path.join(directory, name)
                    yield "src:" + os.path.relpath(path, root).replace(os.sep, "/"), read(path)


def llvm_entries(include):
    for header, define, required in LLVM_DEFINES:
        path = os.path.join(include, header)
        found = define.findall(read(path)) if os.path.isfile(path) else []
        if required and not found:
            raise SystemExit(f"airconv_salt: no LLVM version in {path}")
        for name, value in found:
            yield "llvm:" + name.decode(), value


def salt(root, include):
    digest = hashlib.sha256()
    for name, data in sorted([*source_entries(root), *llvm_entries(include)]):
        digest.update(b"%s\0%d\0" % (name.encode(), len(data)))
        digest.update(data)
    return digest.hexdigest()[:16]


def write(output, value):
    text = f'#define AIRCONV_SALT "{value}"\n'.encode()
    if os.path.isfile(output) and read(output) == text:
        return False
    with open(output, "wb") as f:
        f.write(text)
    return True


def self_test():
    failures = 0

    def check(ok, what):
        nonlocal failures
        if not ok:
            failures += 1
            print(f"FAIL {what}")

    def put(root, name, data):
        path = os.path.join(root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)

    config = b"#define LLVM_DEFAULT_TARGET_TRIPLE \"%s\"\n#define LLVM_VERSION_MAJOR %s\n#define LLVM_VERSION_STRING \"15.0.7\"\n"
    revision = b"#define LLVM_REVISION \"%s\"\n#define LLVM_REPOSITORY \"%s\"\n"
    tree = {
        "src/airconv/a.cpp": b"a",
        "src/airconv/nt/b.cpp": b"b",
        "libs/DXBCParser/p.cpp": b"p",
        "include/adt.hpp": b"h",
        "llvm/" + LLVM_CONFIG: config % (b"arm64-apple-darwin", b"15"),
        "llvm/" + LLVM_REVISION: revision % (b"8dfdcc7", b"one"),
    }

    def of(files):
        with tempfile.TemporaryDirectory() as root:
            for name, data in files:
                put(root, name, data)
            return salt(root, os.path.join(root, "llvm"))

    def with_(name, data):
        return of({**tree, name: data}.items())

    def without(name):
        return of((n, d) for n, d in tree.items() if n != name)

    def refused(files):
        try:
            of(files)
        except SystemExit:
            return True
        return False

    base = of(tree.items())
    check(re.fullmatch(r"[0-9a-f]{16}", base), "16 hex digits")
    check(of(reversed(tree.items())) == base, "another checkout, files made in another order: the same")
    for name in ("src/airconv/a.cpp", "src/airconv/nt/b.cpp", "libs/DXBCParser/p.cpp", "include/adt.hpp"):
        check(with_(name, b"changed") != base, f"{name} changes: another salt")
    check(with_("src/airconv/new.cpp", b"") != base, "an empty file is added: another salt")
    check(without("src/airconv/nt/b.cpp") != base, "a file is removed: another salt")
    renamed = [("src/airconv/z.cpp" if n == "src/airconv/a.cpp" else n, d) for n, d in tree.items()]
    check(of(renamed) != base, "a file is renamed: another salt")
    moved = {**tree, "src/airconv/a.cpp": b"", "src/airconv/nt/b.cpp": b"ab"}
    check(of(moved.items()) != base, "a byte moves to the next file: another salt")
    for name in ("src/airconv/.DS_Store", "libs/.git/HEAD", "src/airconv/__pycache__/x.pyc", "src/winemetal/w.c"):
        check(with_(name, b"x") == base, f"{name} doesn't count")
    llvm = "llvm/" + LLVM_CONFIG
    check(with_(llvm, config % (b"x86_64-apple-darwin", b"15")) == base, "LLVM for another host: the same")
    check(with_(llvm, config % (b"arm64-apple-darwin", b"16")) != base, "another LLVM version: another salt")
    llvm = "llvm/" + LLVM_REVISION
    check(with_(llvm, revision % (b"8dfdcc7", b"two")) == base, "LLVM from another remote: the same")
    check(with_(llvm, revision % (b"aaaaaaa", b"one")) != base, "another LLVM commit: another salt")
    check(without(llvm) != base, "LLVM without a commit: another salt, no error")
    check(refused((n, d) for n, d in tree.items() if n != "llvm/" + LLVM_CONFIG), "no LLVM: refused")
    check(refused((n, d) for n, d in tree.items() if not n.startswith("libs/")), "no libs: refused")

    with tempfile.TemporaryDirectory() as root:
        output = os.path.join(root, "airconv_salt.h")
        check(write(output, base), "a new header is written")
        check(read(output) == b'#define AIRCONV_SALT "%s"\n' % base.encode(), "the header's text")
        os.utime(output, ns=(1, 1))
        check(not write(output, base) and os.stat(output).st_mtime_ns == 1, "the same salt: not rewritten")
        check(write(output, "0" * 16), "another salt: rewritten")

    print("airconv_salt self-test: " + (f"{failures} failures" if failures else "ok"))
    return 1 if failures else 0


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if len(sys.argv) != 4:
        print("usage: airconv_salt.py OUTPUT SOURCE_ROOT LLVM_INCLUDE | --self-test", file=sys.stderr)
        return 2
    output, root, include = sys.argv[1:]
    write(output, salt(root, include))
    return 0


if __name__ == "__main__":
    sys.exit(main())
