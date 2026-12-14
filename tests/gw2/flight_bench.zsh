#!/bin/zsh
emulate -L zsh
setopt err_exit pipe_fail no_unset
(( $# == 2 )) || { print -u2 "usage: $0 x86_64|arm64 <engine with this DXMT build>"; exit 2 }
case $1 in
  x86_64) compiler=x86_64-w64-mingw32-g++ ;;
  arm64) compiler=aarch64-w64-mingw32-clang++ ;;
  *) exit 2 ;;
esac
export PATH="/opt/homebrew/bin:$PATH"
scratch=$(mktemp -d)
engine=$scratch/engine
export WINEPREFIX=$scratch/prefix WINEDEBUG=-all WINEDLLOVERRIDES="winemac.drv=d;winemenubuilder.exe=d;mscoree,mshtml=d"
trap 'rm -rf "$scratch"' EXIT
"$compiler" -O2 -std=c++20 -static -I"${0:A:h:h:h}/src/winemetal" "${0:A:h}/flight_bench.cpp" -o "$scratch/flight.exe"
cp -c -R "${2:A}" "$engine"
export WINEDLLPATH="$engine/lib/wine/dxgi/dxmt"
trap '"$engine/bin/wineserver" -k 2>/dev/null || true; "$engine/bin/wineserver" -w; rm -rf "$scratch"' EXIT
"$engine/bin/wine" wineboot -i
"$engine/bin/wine" reg add 'HKCU\Software\Wine\WineDbg' /v ShowCrashDialog /t REG_DWORD /d 0 /f
"$engine/bin/wine" "$scratch/flight.exe"
