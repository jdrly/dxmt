#!/bin/zsh
# gw2 (#305, #401): ccache for the builds of my CI (.github/workflows/gw2.yml), for the native
# tests its Mac runs (#426, tests/gw2/run.zsh finds it on PATH) and for local meson/ninja builds, so a pull request or local rebuild compiles only what changed.
#
#   ccache.zsh setup <name> <cross file>...
#       CI mode: requires the pinned $PWD/toolchains/ccache/ccache binary; puts ccache in front of
#       the C and C++ compilers the cross files name (a directory of links, $CCACHE_LINKS, which the
#       Build step puts ahead of PATH), writes the cache's settings to $GITHUB_ENV, ccache's
#       directory to $GITHUB_PATH and the cache's keys to $GITHUB_OUTPUT (prefix, key)
#   ccache.zsh local [cross file...]
#       Local mode (#401): prefers system ccache on PATH and prints shell exports for a shared host
#       cache under ${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache (10G max,
#       CCACHE_BASEDIR=$PWD, CCACHE_NOHASHDIR=true, CCACHE_SLOPPINESS=time_macros) with compiler
#       symlinks ahead of PATH. Use as:
#         eval "$(.github/gw2/ccache.zsh local [build-win64.txt ...])"
#       Re-run eval if you switch worktrees in the same shell so CCACHE_BASEDIR tracks $PWD.
#       Exports CCACHE_DEPEND=1 whenever an arm64ec cross file is in play (explicit or via default
#       build-*.txt) because clang refuses -marm64x with -E (ADR 0016); pass a specific non-arm64ec
#       cross file (e.g. build-win64.txt) to omit it. Falls back cleanly (no-op) if ccache is not
#       installed. DXMT's meson.build defines no precompiled headers (cpp_pch/c_pch).
#   ccache.zsh stats
#       print the host's core count, this run's hits and misses (ccache's statistics log,
#       $CCACHE_STATSLOG: the counters inside a restored cache are those of the push that saved it;
#       or `ccache --show-stats` locally when CCACHE_STATSLOG is unset) and the cache's size.
#       A Build step with two trees gives each its own log, named <$CCACHE_STATSLOG without
#       .log>-<tree>.log (#307), and each log is printed under its name
#
# A cache is valid for one toolchain: macOS's major version and the runner's architecture (#426),
# Xcode with its SDK and clang, the macOS floor, the llvm-mingw pin and
# the cross compilers, each by its resolved path and version line. The runner image's version isn't
# in it (#346): a new image with the same compilers keeps the cache. That text is
# in the cache's key and, as CCACHE_COMPILERCHECK, in every object's hash. ccache's own check is the
# size and time of the file it runs. That is a wrapper script for llvm-mingw, a link into the Cellar
# for Homebrew's GCC and the /usr/bin shim for Apple's clang, so it would see none of them change.
# llvm-mingw's path holds no version, and a new pin can keep its clang and change the flags its
# wrapper adds, so the pin is in the text. It is in every job's text, so a new pin also starts new
# caches for the two GCC builds.
emulate -L zsh
setopt err_exit pipe_fail no_unset

ci_ccache=$PWD/toolchains/ccache/ccache

resolve_local_ccache() {
  if (( $+commands[ccache] )); then
    print -r -- "$commands[ccache]"
  elif [[ -x $ci_ccache ]]; then
    print -r -- "$ci_ccache"
  fi
}

setup() {
  local ccache=$ci_ccache
  if [[ ! -x $ccache ]]; then
    print -u2 "ccache.zsh: pinned CI ccache not found at $ccache"
    exit 1
  fi
  local name=$1 links=$RUNNER_TEMP/ccache-links cc id
  shift
  local -a compilers
  compilers=(${(f)"$(sed -n -E "s/^(c|cpp) = '([^']+)'.*/\2/p" "$@" | LC_ALL=C sort -u)"})
  if (( ${#compilers} < 2 )); then
    print -u2 "ccache.zsh: no c and cpp compiler in $*"
    exit 1
  fi
  for cc in $compilers; do
    if (( ! $+commands[$cc] )); then
      print -u2 "ccache.zsh: $cc is not on PATH"
      exit 1
    fi
  done
  "$ccache" --version | head -1
  {
    print -r -- "macOS ${$(sw_vers -productVersion)%%.*} $(uname -m)"
    xcodebuild -version | tr '\n' ' '
    print
    print -r -- "cc: $(/usr/bin/cc --version | head -1)"
    print -r -- "floor ${MACOSX_DEPLOYMENT_TARGET:-?}"
    print -r -- "llvm-mingw ${LLVM_MINGW_VERSION:-?}"
    for cc in $compilers; do print -r -- "$cc -> ${commands[$cc]:A}: $($cc --version | head -1)"; done
  } >"$RUNNER_TEMP/ccache-toolchain.txt"
  cat "$RUNNER_TEMP/ccache-toolchain.txt"
  id=$(shasum -a 256 <"$RUNNER_TEMP/ccache-toolchain.txt" | cut -c1-16)
  rm -rf "$links"
  mkdir -p "$links"
  for cc in $compilers; do ln -s "$ccache" "$links/$cc"; done
  {
    print -r -- "CCACHE_DIR=$RUNNER_TEMP/ccache"
    print -r -- "CCACHE_MAXSIZE=400M"
    print -r -- "CCACHE_COMPILERCHECK=string:$id"
    print -r -- "CCACHE_STATSLOG=$RUNNER_TEMP/ccache-stats.log"
    print -r -- "CCACHE_LINKS=$links"
  } >>"$GITHUB_ENV"
  # meson finds ccache on PATH by itself for the build machine's cc and c++ (airconv, winemetal.so)
  print -r -- "${ccache:h}" >>"$GITHUB_PATH"
  # one cache per commit (#346): a push saves one, and a pull request restores the newest by prefix
  {
    print -r -- "prefix=ccache-$name-$id-"
    print -r -- "key=ccache-$name-$id-$COMMIT"
  } >>"$GITHUB_OUTPUT"
  print -r -- "cache key: ccache-$name-$id-$COMMIT"
}

local_setup() {
  local ccache
  ccache=$(resolve_local_ccache)
  if [[ -z $ccache ]]; then
    print -u2 "ccache.zsh: ccache not found on PATH; continuing without compiler cache"
    return 0
  fi

  local cache_base=${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}
  local cache_dir=${CCACHE_DIR:-$cache_base/ccache}
  local links=${CCACHE_LINKS:-$cache_base/ccache-links}
  local maxsize=${CCACHE_MAXSIZE:-10G}
  local sloppiness=${CCACHE_SLOPPINESS:-time_macros}
  local compilercheck=${CCACHE_COMPILERCHECK:-%compiler% --version}
  local need_depend=0

  mkdir -p "$cache_dir" "$links"

  local -a cross_files compilers unique_compilers
  if (( $# )); then
    cross_files=("$@")
  else
    cross_files=(build-*.txt(N))
  fi

  local f
  for f in $cross_files; do
    if [[ ! -r $f ]]; then
      print -u2 "ccache.zsh: cross file not readable: $f"
      exit 1
    fi
    [[ ${f:t} == *arm64ec* ]] && need_depend=1
  done

  if (( ${#cross_files} )); then
    compilers+=(${(f)"$(sed -n -E "s/^(c|cpp) = '([^']+)'.*/\2/p" "${cross_files[@]}" | LC_ALL=C sort -u)"})
  fi
  compilers+=(clang clang++ cc c++ gcc g++)
  unique_compilers=(${(u)compilers})

  # Find each compiler outside $links (and not already pointing to ccache) before linking.
  local cc d cand link
  local -a clean_path
  local -A active_links
  for d in $path; do
    [[ -n $d && $d != "$links" ]] && clean_path+=("$d")
  done

  for cc in $unique_compilers; do
    [[ -n $cc ]] || continue
    for d in $clean_path; do
      cand=$d/$cc
      if [[ -x $cand && ! -d $cand && ${cand:A} != ${ccache:A} ]]; then
        ln -sf "$ccache" "$links/$cc"
        active_links[$cc]=1
        break
      fi
    done
  done

  # Prune stale symlinks left behind by earlier runs or uninstalled compilers.
  for link in "$links"/*(N@); do
    if (( ! $+active_links[${link:t}] )) || [[ ! -e $link ]]; then
      rm -f "$link"
    fi
  done

  print -r -- "export CCACHE_DIR=${(q+)cache_dir}"
  print -r -- "export CCACHE_MAXSIZE=${(q+)maxsize}"
  print -r -- "export CCACHE_BASEDIR=${(q+)PWD}"
  print -r -- "export CCACHE_NOHASHDIR=true"
  print -r -- "export CCACHE_SLOPPINESS=${(q+)sloppiness}"
  print -r -- "export CCACHE_COMPILERCHECK=${(q+)compilercheck}"
  print -r -- "export CCACHE_LINKS=${(q+)links}"
  if (( need_depend )) && [[ -z ${CCACHE_DEPEND:-} ]]; then
    # ADR 0016 (#307): clang refuses -marm64x with -E; depend mode avoids preprocessing.
    print -r -- "export CCACHE_DEPEND=1"
  fi
  print -r -- "case \":\$PATH:\" in *:${(q+)links}:*) ;; *) export PATH=${(q+)links}:\"\$PATH\" ;; esac"
}

stats() {
  local ccache
  if [[ -x $ci_ccache ]]; then
    ccache=$ci_ccache
  else
    ccache=$(resolve_local_ccache)
  fi
  if [[ -z $ccache ]]; then
    print -u2 "ccache.zsh: ccache not found at $ci_ccache or on PATH"
    exit 1
  fi
  local log cache_dir
  cache_dir=${CCACHE_DIR:-${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache}
  print -r -- "cores: $(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || print ?)"
  if [[ -n ${CCACHE_STATSLOG:-} ]]; then
    for log in ${CCACHE_STATSLOG%.log}*.log(N); do
      print -r -- "${log:t}:"
      CCACHE_STATSLOG=$log "$ccache" --show-log-stats --verbose
    done
  else
    CCACHE_DIR=$cache_dir "$ccache" --show-stats
  fi
  if [[ -d $cache_dir ]]; then
    du -sh "$cache_dir"
  fi
}

case ${1:-} in
  setup | stats) "$@" ;;
  local) shift; local_setup "$@" ;;
  *)
    print -u2 "usage: ccache.zsh setup <name> <cross file>... | local [cross file...] | stats"
    exit 2
    ;;
esac
