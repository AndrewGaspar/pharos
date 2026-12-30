#!/usr/bin/env bash
# Runs fsr_precompile.exe (src/fsr/precompile_main.cpp) under Wine: it compiles FSR 3.1's D3D11 shader
# variants to DXBC with Microsoft's d3dcompiler_47.dll and writes them as a C++ table.
#   fsr_precompile.sh <wine> <prefix> <fsr_precompile.exe> <d3dcompiler_47.dll> <out.inc>
# The Wine prefix is the build's own (build/wine-fxc), created on first use; no display is needed or
# used, and Wine's menu/desktop integration is off, so nothing outside the prefix is written.
set -euo pipefail
wine=$1 prefix=$2 tool=$3 dll=$4 out=$5
export WINEPREFIX=$prefix WINEDEBUG=-all
# No window system and no graphics driver either: when it starts, Wine's desktop looks at every card in the
# machine, also at one that somebody plays or measures on.
export WINEDLLOVERRIDES="d3dcompiler_47=n;winemenubuilder.exe,mscoree,mshtml,winex11.drv,winewayland.drv=d"
export __EGL_VENDOR_LIBRARY_FILENAMES=/dev/null VK_DRIVER_FILES=/dev/null VK_ICD_FILENAMES=/dev/null LIBGL_ALWAYS_SOFTWARE=1
unset DISPLAY WAYLAND_DISPLAY
wineserver=$(dirname "$(command -v "$wine")")/wineserver
[[ -x $wineserver ]] || wineserver=wineserver
mkdir -p "$prefix"
# This prefix's wineserver only, so the build doesn't wait for it to linger.
trap '"$wineserver" -k >/dev/null 2>&1 || true' EXIT
winpath() { local p; p=$(realpath -m "$1"); echo "Z:${p//\//\\}"; }
tmp=$out.tmp
log=$prefix/fsr_precompile.log
if ! "$wine" "$tool" "$(winpath "$dll")" "$(winpath "$tmp")" >"$log" 2>&1; then
  cat "$log" >&2
  echo "fsr_precompile.sh: failed (Wine prefix $prefix, log above)" >&2
  exit 1
fi
grep -a '^fsr_precompile' "$log" || true
mv "$tmp" "$out"
