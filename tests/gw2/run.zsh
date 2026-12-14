#!/bin/zsh
# gw2 (X1, architecture council): the fork's native test runner. Not part of the DLL build. The CI
# (.github/workflows/gw2.yml) runs pure and metal on a runner without Metal 4, where the Metal 4 tests
# skip (docs/gw2/README.md, CI). Run it on the Mac from anywhere in the checkout:
#
#   tests/gw2/run.zsh [pure|metal|display|all] [--scope auto|<area>,...|full]
#                     [--base <ref>] [--filter <glob>]... [--list] [--build-only]
#                     [--meson <build dir>]...
#
# A test registers in its own header. Every tests/gw2/*_test.* with these lines is one test:
#
#   // gw2-test: pure          (no Metal device needed) or: metal (a Metal device, or a real Mac; the
#                              Mac run), or: display (a window on a display in a GUI session; only
#                              by name, never in all)
#   // gw2-build: <command>    zsh, run from the checkout's root; several lines run as one script.
#                              $OUT is the test's output path (a file in the runner's directory; a
#                              test may write $OUT_<suffix> files too), $T that directory
#   // gw2-run: <command>      optional, as gw2-build; default: "$OUT"
#
# A failed build, or a nonzero exit, fails the run. Exit 77 is "skipped" (unsupported hardware or
# OS), and a skipped test is never counted as passed. --build-only builds the selected tests and runs
# none (the CI's check of the display tests). --list prints the selected tests without building or
# running. A test without the lines is listed as unregistered. Lines of a test's log that start with
# "RESULT " are printed under its status line.
# --meson <dir> also runs `meson test -C <dir> --suite gw2` (pure: the gw2 suite minus gw2-metal;
# metal: gw2-metal), e.g. B1's bridge-native-smoke in <build>/x64.
#
# Selection (#401):
#   --scope full               default: run every registered test of the chosen kind
#   --scope auto               classify changed files (git diff --name-only <base>...HEAD plus
#                              working-tree edits) and run only touched tests; falls back to full
#                              for core headers, runner/shim edits, or unknown paths
#   --scope <area>[,<area>...] run tests for one or more areas (repeatable):
#                              bridge, cache, visibility, mtl4, residency, present, stats, compile,
#                              submission, deps, context, switches, util
#   --base <ref>               base ref for --scope auto (default: origin/gw2-on-mac)
#   --filter <glob>            narrow to tests whose name matches any glob (repeatable)
#
# Shared host ccache (#401):
#   When ccache is on PATH (and GW2_TEST_NO_CCACHE != 1 and CCACHE_DISABLE != 1), builds run through
#   wrappers in $T/ccache-bin sharing ${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache
#   (CCACHE_MAXSIZE=10G, CCACHE_BASEDIR=$PWD, CCACHE_NOHASHDIR=true). Compile-and-link commands are
#   split into per-source `ccache -c` calls plus a link step so every translation unit is cached
#   across runs and fresh worktrees without editing individual // gw2-build: headers.
#
# The runner's directory is GW2_TEST_DIR, or a new one under $TMPDIR; it's kept for the logs.
#
# The selected tests are built first, GW2_TEST_JOBS at a time (default: the host's CPU count), then
# run one after the other in name order, so no test runs beside a compiler. A test whose build
# lines name a file in $T itself (not $OUT or ${OUT}_<suffix>) may share it with another test:
# those tests build one after the other, in name order, beside the rest. The tests that link the
# bridge's unix side share $T/u_<source>_<arch>.o, $T/thunks_<arch>.o and
# $T/airconv_absent_<arch>.o that way: build them only when missing. A run deletes them first.

emulate -L zsh
setopt pipefail nullglob

ROOT=${0:A:h:h:h}
cd "$ROOT" || exit 2

KIND=all
BUILD_ONLY=0
LIST_ONLY=0
BASE_REF=""
BASE_EXPLICIT=0
typeset -a MESON SCOPES FILTERS

while (( $# )); do
  case $1 in
    pure|metal|display|all) KIND=$1 ;;
    --meson)
      (( $# >= 2 )) || { print -u2 "run.zsh: --meson requires an argument"; exit 2; }
      shift; MESON+=("$1")
      ;;
    --scope)
      (( $# >= 2 )) || { print -u2 "run.zsh: --scope requires an argument"; exit 2; }
      shift; SCOPES+=(${(s:,:)1})
      ;;
    --scope=*)
      SCOPES+=(${(s:,:)${1#--scope=}})
      ;;
    --base)
      (( $# >= 2 )) || { print -u2 "run.zsh: --base requires an argument"; exit 2; }
      shift; BASE_REF=$1; BASE_EXPLICIT=1
      ;;
    --base=*)
      BASE_REF=${1#--base=}; BASE_EXPLICIT=1
      ;;
    --filter)
      (( $# >= 2 )) || { print -u2 "run.zsh: --filter requires an argument"; exit 2; }
      shift; FILTERS+=("$1")
      ;;
    --filter=*)
      FILTERS+=("${1#--filter=}")
      ;;
    --build-only) BUILD_ONLY=1 ;;
    --list) LIST_ONLY=1 ;;
    -h|--help)
      awk 'NR==1{next} /^#/{sub(/^# ?/,""); print; next} {exit}' "${0:A}"
      exit 0
      ;;
    *) print -u2 "run.zsh: unknown argument $1"; exit 2 ;;
  esac
  shift
done

# --- Diff-scoped and area-based test selection (#401) ---

typeset -A AREA_TESTS
AREA_TESTS=(
  bridge     "bridge_manifest_test visibility_slots_test cache_dir_test cache_enumerate_test autorelease_count_test shared_event_listener_test mtl4_bridge_test mtl4fx_test presenter_layer_alpha_test presenter_layer_set_test chunk_submission_test mtl4_queue_test paired_replay_test fence_relay_test residency_audit_test serialize_test present_section_test"
  cache      "cache_dir_test cache_enumerate_test warm_use_test"
  visibility "visibility_slots_test"
  mtl4       "mtl4_bridge_test mtl4_queue_test mtl4_specialize_test mtl4fx_test paired_replay_test fence_relay_test serialize_test chunk_submission_test residency_audit_test presenter_layer_set_test presenter_layer_alpha_test switches_test"
  residency  "residency_audit_test rename_trim_test switches_test"
  present    "present_section_test present_choice_test shown_wait_test layer_poll_test cadence_test presenter_layer_alpha_test presenter_layer_set_test dependency_compression_test switches_test present_cursor_test"
  stats      "api_thread_test create_line_test update_scope_test present_section_test rename_trim_test d24_bias_count_test rp_loadstore_count_test setter_count_test getdata_flush_test subsample_dxbc_test switches_test"
  compile    "compile_service_test compile_service_stop_test pipeline_recipe_test warm_test warm_use_test"
  submission "chunk_submission_test retirement_ledger_test retirement_recovery_test commit_record_test commit_record_metal_test presenter_layer_set_test"
  deps       "dependency_compression_test"
  context    "binding_hazard_test slot_walk_test texture_view_key_test emit_window_test residency_audit_test"
  switches   "switches_test api_thread_test create_line_test present_section_test rename_trim_test subsample_dxbc_test update_scope_test warm_test warm_use_test presenter_layer_alpha_test presenter_layer_set_test residency_audit_test"
  util       "com_assign_test log_split_test pipeline_recipe_test warm_test warm_use_test"
)

SCOPE_ACTIVE=0
SCOPE_ALL=1
SCOPE_NOTE=""
typeset -A SCOPED_SET

add_area_tests() {
  local area=$1 t
  if (( ! $+AREA_TESTS[$area] )); then
    local -a valid_areas=(${(ko)AREA_TESTS})
    print -u2 "run.zsh: unknown scope area '$area' (valid: auto, full, ${(j:, :)valid_areas})"
    exit 2
  fi
  for t in ${=AREA_TESTS[$area]}; do
    SCOPED_SET[$t]=1
  done
}

classify_diff() {
  local ref=$BASE_REF
  if (( ! BASE_EXPLICIT )); then
    if git rev-parse --verify --quiet "origin/gw2-on-mac^{commit}" >/dev/null 2>&1; then
      ref=origin/gw2-on-mac
    elif git rev-parse --verify --quiet "gw2-on-mac^{commit}" >/dev/null 2>&1; then
      ref=gw2-on-mac
    elif git rev-parse --verify --quiet "HEAD~1^{commit}" >/dev/null 2>&1; then
      ref=HEAD~1
    else
      SCOPE_ALL=1
      SCOPE_NOTE="auto (no base ref found; falling back to full)"
      return 0
    fi
  elif [[ -z $ref ]] || ! git rev-parse --verify --quiet "${ref}^{commit}" >/dev/null 2>&1; then
    print -u2 "run.zsh: --base ref '$ref' does not resolve to a commit"
    exit 2
  fi

  local diff_branch diff_wt diff_staged diff_untracked
  if ! diff_branch=$(git diff --name-only "$ref...HEAD" 2>/dev/null); then
    SCOPE_ALL=1
    SCOPE_NOTE="auto (git diff $ref...HEAD failed; falling back to full)"
    return 0
  fi
  diff_wt=$(git diff --name-only 2>/dev/null || true)
  diff_staged=$(git diff --cached --name-only 2>/dev/null || true)
  diff_untracked=$(git ls-files --others --exclude-standard -- src tests/gw2 2>/dev/null || true)

  local -a raw_files changed
  local line
  raw_files=(${(f)"$(
    printf '%s\n%s\n%s\n%s\n' "$diff_branch" "$diff_wt" "$diff_staged" "$diff_untracked" |
      LC_ALL=C sort -u
  )"})

  for line in $raw_files; do
    [[ -n $line ]] && changed+=("$line")
  done

  if (( ${#changed} == 0 )); then
    SCOPE_NOTE="auto (base $ref, 0 changed files)"
    return 0
  fi

  local f t fallback_reason=""
  for f in $changed; do
    case $f in
      tests/gw2/*_test.*)
        SCOPED_SET[${f:t:r}]=1
        ;;
      tests/gw2/warm_use_db.m)
        SCOPED_SET[warm_use_test]=1
        ;;
      tests/gw2/fixtures/present_cursor_test.plist)
        SCOPED_SET[present_cursor_test]=1
        ;;
      tests/gw2/run.zsh|tests/gw2/shim/*)
        fallback_reason=$f
        break
        ;;
      tests/gw2/*.zsh|tests/gw2/*.py|tests/gw2/stagecache_bench.m|tests/gw2/clock_bench.cpp|tests/gw2/bridge_native_smoke.c)
        ;;
      docs/*|*.md|.github/*)
        ;;
      src/winemetal/unix/cache.c|src/winemetal/unix/cache_dir.h|src/dxmt/dxmt_gw2_cache_dir.*)
        add_area_tests cache
        ;;
      src/winemetal/unix/visibility_slots.h)
        add_area_tests visibility
        ;;
      src/winemetal/*)
        add_area_tests bridge
        ;;
      src/dxmt/dxmt_gw2_stats.cpp)
        for t in api_thread_test create_line_test update_scope_test present_section_test rename_trim_test subsample_dxbc_test warm_test warm_use_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_gw2_stats.*)
        for t in api_thread_test create_line_test update_scope_test present_section_test rename_trim_test subsample_dxbc_test warm_test warm_use_test chunk_submission_test fence_relay_test mtl4_queue_test paired_replay_test presenter_layer_alpha_test presenter_layer_set_test residency_audit_test serialize_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_gw2_map*|src/dxmt/dxmt_dynamic.*|src/dxmt/dxmt_allocation.*|src/dxmt/dxmt_staging.*)
        for t in update_scope_test rename_trim_test api_thread_test present_section_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_compile_service*)
        for t in compile_service_test compile_service_stop_test warm_test warm_use_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_compile_recipe*|src/dxmt/dxmt_gw2_recipe*)
        for t in pipeline_recipe_test warm_test warm_use_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_gw2_warm*|src/dxmt/dxmt_compile_results.hpp|src/dxmt/dxmt_gw2_compile*)
        for t in warm_test warm_use_test compile_service_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      src/dxmt/dxmt_gw2_switches*)
        add_area_tests switches
        ;;
      src/dxmt/dxmt_gw2_mtl4_*|src/dxmt/dxmt_gw2_metal4*|src/dxmt/dxmt_gw2_serialize.hpp)
        add_area_tests mtl4
        ;;
      src/dxmt/dxmt_gw2_residency*|src/dxmt/dxmt_gw2_audit_resident.hpp|src/dxmt/dxmt_residency.hpp)
        add_area_tests residency
        ;;
      src/dxmt/dxmt_presenter.*|src/dxmt/dxmt_gw2_present.*|src/dxmt/dxmt_gw2_present_choice.hpp|src/dxmt/dxmt_gw2_shown_wait.hpp|src/dxmt/dxmt_gw2_layer_poll.hpp|src/dxmt/dxmt_gw2_cadence.hpp|src/dxmt/dxmt_command.metal|src/dxmt/dxmt_command_constants.hpp)
        add_area_tests present
        ;;
      src/dxmt/dxmt_gw2_present_fences*|src/dxmt/dxmt_deptrack*|src/dxmt/dxmt_gw2_deps*)
        add_area_tests deps
        ;;
      src/dxmt/dxmt_gw2_submission*|src/dxmt/dxmt_gw2_retirement*|src/dxmt/dxmt_gw2_completion*|src/dxmt/dxmt_gw2_commit_record*|src/dxmt/dxmt_gw2_lifetime*)
        add_area_tests submission
        ;;
      src/dxmt/dxmt_gw2_cmds*)
        SCOPED_SET[d24_bias_count_test]=1
        SCOPED_SET[rp_loadstore_count_test]=1
        ;;
      src/dxmt/dxmt_gw2_setters*)
        SCOPED_SET[setter_count_test]=1
        ;;
      src/dxmt/dxmt_gw2_timestamp*)
        SCOPED_SET[getdata_flush_test]=1
        ;;
      src/dxmt/dxmt_gw2_subsample*)
        SCOPED_SET[subsample_dxbc_test]=1
        ;;
      src/dxmt/dxmt_binding_set.hpp)
        SCOPED_SET[binding_hazard_test]=1
        SCOPED_SET[slot_walk_test]=1
        ;;
      src/dxmt/dxmt_texture_view_key.hpp)
        SCOPED_SET[texture_view_key_test]=1
        ;;
      src/dxmt/dxmt_gw2_emit_window.hpp|src/dxmt/dxmt_command_list.hpp|src/dxmt/dxmt_ring_bump_allocator.hpp)
        SCOPED_SET[emit_window_test]=1
        SCOPED_SET[residency_audit_test]=1
        ;;
      src/util/com/*)
        SCOPED_SET[com_assign_test]=1
        ;;
      src/util/log/*)
        SCOPED_SET[log_split_test]=1
        ;;
      src/util/sha1/*)
        for t in pipeline_recipe_test warm_test warm_use_test; do
          SCOPED_SET[$t]=1
        done
        ;;
      *)
        fallback_reason=$f
        break
        ;;
    esac
  done

  if [[ -n $fallback_reason ]]; then
    SCOPE_ALL=1
    SCOPE_NOTE="auto (base $ref, ${#changed} changed files, fallback to full for $fallback_reason)"
  else
    SCOPE_NOTE="auto (base $ref, ${#changed} changed files)"
  fi
}

if (( ${#SCOPES} )); then
  SCOPE_ACTIVE=1
  SCOPE_ALL=0
  typeset s
  typeset -a named_scopes
  for s in $SCOPES; do
    case $s in
      full)
        SCOPE_ALL=1
        SCOPE_NOTE="full"
        ;;
      auto)
        classify_diff
        ;;
      *)
        add_area_tests "$s"
        named_scopes+=("$s")
        ;;
    esac
  done
  if [[ -z $SCOPE_NOTE ]] && (( ${#named_scopes} )); then
    SCOPE_NOTE="${(j:,:)named_scopes}"
  fi
fi

# Discover registered tests and apply kind, scope, and filter selection.
typeset -a passed failed skipped built unregistered names chain pool
typeset -A kinds runs builds
for f in tests/gw2/*_test.*; do
  name=${f:t:r}
  kind=$(sed -n 's|^// gw2-test: *\([a-z]*\).*|\1|p' "$f" | head -1)
  build=$(sed -n 's|^// gw2-build: \{0,1\}||p' "$f")
  run=$(sed -n 's|^// gw2-run: \{0,1\}||p' "$f")
  if [[ -z $kind || -z $build ]]; then
    unregistered+=("$name")
    continue
  fi
  [[ $KIND == "$kind" || ( $KIND == all && $kind != display ) ]] || continue
  if (( SCOPE_ACTIVE && ! SCOPE_ALL )) && (( ! $+SCOPED_SET[$name] )); then
    continue
  fi
  if (( ${#FILTERS} )); then
    matched=0
    for pat in $FILTERS; do
      if [[ $name == ${~pat} ]]; then
        matched=1
        break
      fi
    done
    (( matched )) || continue
  fi
  [[ -n $run ]] || run='"$OUT"'
  names+=("$name")
  kinds[$name]=$kind
  runs[$name]=$run
  builds[$name]=$build
  if [[ $build == *'$T/'* ]]; then chain+=("$name"); else pool+=("$name"); fi
done

if (( SCOPE_ACTIVE || ${#FILTERS} )); then
  sel_msg="selected ${#names} tests"
  (( SCOPE_ACTIVE )) && sel_msg="scope: $SCOPE_NOTE -> $sel_msg"
  (( ${#FILTERS} )) && sel_msg="$sel_msg (filter: ${(j:, :)FILTERS})"
  print -r -- "$sel_msg"
fi

if (( LIST_ONLY )); then
  for name in $names; do
    print -r -- "$name ($kinds[$name])"
  done
  exit 0
fi

# macOS's TMPDIR ends in "/": strip it, so no test sees a "//" in its paths
T=${GW2_TEST_DIR:-$(mktemp -d "${${TMPDIR:-/tmp}%/}/gw2-tests.XXXXXX")}
mkdir -p "$T"

JOBS=${GW2_TEST_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || print 2)}

# The bridge's unix side, its thunks and the airconv stand-in are compiled once per run and
# shared by the tests that link them (their headers skip an object that is there). A kept
# directory from an earlier run must not hand over objects of older sources.
rm -f $T/u_*.o $T/thunks_*.o $T/airconv_absent_*.o

for name in $names; do
  print -r -- "set -e; $builds[$name]" >"$T/$name.build"
  rm -f "$T/$name.rc"
done

# --- Shared host ccache setup (#401) ---

CCACHE_ACTIVE=0
CCACHE_BIN=""
CCACHE_LOG=$T/ccache-stats.log
BUILD_PATH=$PATH

resolve_real_cc() {
  local tool=$1 d cand
  for d in $path; do
    [[ -z $d || $d == "$T/ccache-bin" ]] && continue
    cand=$d/$tool
    [[ -x $cand && ! -d $cand ]] || continue
    [[ ${cand:A} == ${CCACHE_BIN:A} ]] && continue
    print -r -- "$cand"
    return 0
  done
  return 1
}

if (( ${#names} )) && [[ ${GW2_TEST_NO_CCACHE:-0} != 1 && ${CCACHE_DISABLE:-0} != 1 ]] && (( $+commands[ccache] )); then
  CCACHE_BIN=$commands[ccache]
  CACHE_BASE=${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}
  export CCACHE_DIR=${CCACHE_DIR:-$CACHE_BASE/ccache}
  export CCACHE_MAXSIZE=${CCACHE_MAXSIZE:-10G}
  export CCACHE_BASEDIR=$PWD
  export CCACHE_NOHASHDIR=true
  export CCACHE_SLOPPINESS=${CCACHE_SLOPPINESS:-pch_defines,time_macros,include_file_mtime,include_file_ctime}
  export CCACHE_COMPILERCHECK=${CCACHE_COMPILERCHECK:-%compiler% --version}
  mkdir -p "$CCACHE_DIR"
  rm -f "$CCACHE_LOG"
  rm -rf "$T/ccache-bin"
  mkdir -p "$T/ccache-bin" "$T/.ccache-tmp"

  cat >"$T/ccache-bin/.gw2-ccache-wrap" <<'WRAP_EOF'
#!/bin/zsh
emulate -L zsh
setopt no_unset

tool=${0:t}
wrapdir=${0:h}
real_cc=$(<"$wrapdir/.real.$tool")
ccache_bin=$GW2_CCACHE_BIN

# Pass -c directly to ccache; pass non-compile calls directly to the real compiler.
typeset -i has_c=0
typeset arg
for arg in "$@"; do
  case $arg in
    -c) has_c=1 ;;
    -E|-S|-M|-MM|-fsyntax-only|--version|-v|-###|-dumpversion|-dumpfullversion|-dumpmachine|-print-*|-|@*)
      exec "$real_cc" "$@"
      ;;
  esac
done
if (( has_c )); then
  exec "$ccache_bin" "$real_cc" "$@"
fi

# Split compile-and-link commands into per-source `ccache -c` calls + a link step.
typeset -a compile_args link_items sources source_langs
typeset out="" cur_x="" next=""
typeset -i i=1 argc=$# arch_count=0 unsupported=0
while (( i <= argc )); do
  arg=$argv[i]
  case $arg in
    -o)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      out=$argv[i+1]
      link_items+=(-o "$out")
      (( i += 2 ))
      ;;
    -o?*)
      out=${arg#-o}
      link_items+=("$arg")
      (( i += 1 ))
      ;;
    -x)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      next=$argv[i+1]
      if [[ $next == none ]]; then cur_x=""; else cur_x=$next; fi
      (( i += 2 ))
      ;;
    -x?*)
      next=${arg#-x}
      if [[ $next == none ]]; then cur_x=""; else cur_x=$next; fi
      (( i += 1 ))
      ;;
    -I|-D|-U|-include|-isystem|-iquote|-idirafter|-imacros|-MF|-MT|-MQ)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      compile_args+=("$arg" "$argv[i+1]")
      (( i += 2 ))
      ;;
    -framework|-weak_framework|-reexport_framework|-L|-l|-rpath|-install_name|-exported_symbols_list|-unexported_symbols_list|-filelist|-force_load|-u|-Xlinker)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      link_items+=("$arg" "$argv[i+1]")
      (( i += 2 ))
      ;;
    -arch)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      (( arch_count += 1 ))
      compile_args+=("$arg" "$argv[i+1]")
      link_items+=("$arg" "$argv[i+1]")
      (( i += 2 ))
      ;;
    -F|-isysroot|--sysroot|-target|-mllvm)
      (( i + 1 <= argc )) || { unsupported=1; break; }
      compile_args+=("$arg" "$argv[i+1]")
      link_items+=("$arg" "$argv[i+1]")
      (( i += 2 ))
      ;;
    -l*|-L*|-Wl,*|-shared|-dynamiclib|-bundle|-static|-static-*|-pie|-no-pie|-rdynamic|-s|-dead_strip|-nostdlib|-nodefaultlibs)
      link_items+=("$arg")
      (( i += 1 ))
      ;;
    -fsanitize=*|-fno-sanitize=*|-fobjc-arc|-flto*|-fno-lto|-stdlib=*|--target=*|--sysroot=*|-pthread|-fopenmp|-F*|-m*)
      compile_args+=("$arg")
      link_items+=("$arg")
      (( i += 1 ))
      ;;
    -I*|-D*|-U*|-std=*|-O*|-g*|-W*|-f*|-pedantic*|-ansi|-w|-pipe)
      compile_args+=("$arg")
      (( i += 1 ))
      ;;
    -*)
      unsupported=1
      break
      ;;
    *)
      if [[ -n $cur_x || $arg == *.(c|cc|cpp|cxx|C|m|mm) ]]; then
        sources+=("$arg")
        source_langs+=("$cur_x")
        link_items+=("__GW2_OBJ_${#sources}__")
      else
        link_items+=("$arg")
      fi
      (( i += 1 ))
      ;;
  esac
done

if (( unsupported || arch_count > 1 || ${#sources} == 0 )) || [[ -z $out ]]; then
  exec "$real_cc" "$@"
fi

typeset objdir
objdir=$(mktemp -d "${GW2_CCACHE_TMP:-${TMPDIR:-/tmp}}/obj.XXXXXX") || exit 1
trap 'rm -rf -- "$objdir"' EXIT
trap 'rm -rf -- "$objdir"; exit 130' INT
trap 'rm -rf -- "$objdir"; exit 143' TERM

typeset -i k
typeset src lang obj
typeset -a extra
for (( k = 1; k <= ${#sources}; k++ )); do
  src=$sources[k]
  lang=$source_langs[k]
  obj=$objdir/$k.o
  extra=()
  [[ -n $lang ]] && extra=(-x "$lang")
  "$ccache_bin" "$real_cc" -c "${compile_args[@]}" "${extra[@]}" "$src" -o "$obj" || exit $?
done

typeset -a final_link
for arg in "${link_items[@]}"; do
  if [[ $arg == __GW2_OBJ_*__ ]]; then
    k=${${arg#__GW2_OBJ_}%__}
    final_link+=("$objdir/$k.o")
  else
    final_link+=("$arg")
  fi
done
"$real_cc" "${final_link[@]}" || exit $?
WRAP_EOF
  chmod +x "$T/ccache-bin/.gw2-ccache-wrap"

  typeset tool real_cc
  typeset -i wrapped=0
  for tool in clang clang++ cc c++ gcc g++; do
    if real_cc=$(resolve_real_cc "$tool"); then
      print -r -- "$real_cc" >"$T/ccache-bin/.real.$tool"
      ln -s .gw2-ccache-wrap "$T/ccache-bin/$tool"
      wrapped=1
    fi
  done
  if (( wrapped )); then
    CCACHE_ACTIVE=1
    BUILD_PATH="$T/ccache-bin:$PATH"
  fi
fi

# The builds. xargs starts one job per line: the first line is the chain, which one job builds in
# order, then one line per other test. Each build writes its exit status to <name>.rc.
if (( ${#names} )); then
  typeset -a build_env
  build_env=(PATH="$BUILD_PATH" T="$T")
  if (( CCACHE_ACTIVE )); then
    build_env+=(
      GW2_CCACHE_BIN="$CCACHE_BIN"
      GW2_CCACHE_TMP="$T/.ccache-tmp"
      CCACHE_STATSLOG="$CCACHE_LOG"
    )
  fi
  SECONDS=0
  {
    if (( ${#chain} )); then print -r -- $chain; fi
    if (( ${#pool} )); then print -rl -- $pool; fi
  } | env "${build_env[@]}" xargs -P "$JOBS" -L 1 zsh -c '
    for n in "$@"; do
      OUT=$T/$n zsh "$T/$n.build" >"$T/$n.log" 2>&1
      print $? >"$T/$n.rc"
    done' build
  print "built ${#names} tests in $SECONDS s, $JOBS at a time (${#chain} of them one after the other)"
  if (( CCACHE_ACTIVE )) && [[ -s $CCACHE_LOG ]]; then
    awk -v dir="$CCACHE_DIR" '
      $0 == "direct_cache_hit"       { direct++ }
      $0 == "preprocessed_cache_hit" { preproc++ }
      $0 == "cache_miss"             { miss++ }
      END {
        hits = direct + preproc
        total = hits + miss
        if (total > 0) {
          pct = (direct * 100.0) / total
          printf "ccache: %d/%d hits (%d direct, %d preprocessed, %d misses, %.1f%% direct) [%s]\n",
            hits, total, direct, preproc, miss, pct, dir
        } else {
          printf "ccache: 0 cacheable calls [%s]\n", dir
        }
      }
    ' "$CCACHE_LOG"
  fi
fi

for name in $names; do
  kind=$kinds[$name]
  run=$runs[$name]
  OUT=$T/$name
  log=$T/$name.log
  if [[ $(<"$T/$name.rc") != 0 ]]; then
    failed+=("$name (build)")
    print "FAIL  $name: build failed ($log)"
    tail -n 15 "$log" | sed 's/^/      /'
    continue
  fi
  if (( BUILD_ONLY )); then
    built+=("$name")
    print "built $name ($kind)"
    continue
  fi
  OUT=$OUT T=$T zsh -c "set -e; $run" >>"$log" 2>&1
  rc=$?
  case $rc in
    0) passed+=("$name"); print "ok    $name ($kind)" ;;
    77) skipped+=("$name"); print "skip  $name ($kind): unsupported here ($log)" ;;
    *) failed+=("$name (exit $rc)"); print "FAIL  $name: exit $rc ($log)"; tail -n 15 "$log" | sed 's/^/      /' ;;
  esac
  grep '^RESULT ' "$log" # a test's one-line results, if it prints them (present_cursor.zsh)
done

for dir in $MESON; do
  if (( BUILD_ONLY )); then
    print "none  meson test -C $dir: --build-only runs no test"
    continue
  fi
  case $KIND in
    pure) args=(--suite gw2 --no-suite gw2-metal) ;;
    metal) args=(--suite gw2-metal) ;;
    all) args=(--suite gw2) ;;
    display) print "none  meson test -C $dir: no display suite"; continue ;;
  esac
  log=$T/meson-${dir:t}.log
  if meson test -C "$dir" $args >"$log" 2>&1; then
    if grep -q '^No suitable tests defined' "$log"; then
      print "none  meson test -C $dir: no test in this selection"
    elif grep -q '^Ok: *[1-9]' "$log"; then
      passed+=("meson ${dir:t}")
      print "ok    meson test -C $dir ($(grep -E '^(Ok|Skipped):' "$log" | tr -s ' ' | tr '\n' ' '))"
    else
      skipped+=("meson ${dir:t}")
      print "skip  meson test -C $dir: nothing passed ($(grep -E '^(Ok|Skipped):' "$log" | tr -s ' ' | tr '\n' ' '))"
    fi
  else
    failed+=("meson ${dir:t}")
    print "FAIL  meson test -C $dir ($log)"
  fi
done

print
print "passed ${#passed}, failed ${#failed}, skipped ${#skipped} (not passed)${built:+, built and not run ${#built}}${unregistered:+, unregistered: ${(j:, :)unregistered}}"
print "logs: $T"
(( ${#failed} == 0 ))
