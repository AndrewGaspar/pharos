#!/usr/bin/env bash
# head_markers_test.sh HOST DXVK_DIR: builds head_markers_test.cpp here, then runs it on HOST over ssh
# (Wine, in its own prefix there) on DXVK's d3d11.dll and dxgi.dll from DXVK_DIR on HOST, e.g. a Proton's
# files/lib/wine/dxvk/x86_64-windows. It opens a Vulkan device. HOST must be a machine where that is
# harmless: DXVK enumerates every GPU, so on a hybrid laptop it wakes the NVIDIA one, which can reset
# displays attached to it. Choosing a Vulkan driver by environment did not prevent that.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd) host=${1:?host} dxvk=${2:?DXVK dir on the host}
if [[ $host == localhost || $host == "$(uname -n)" ]]; then
  gpus=$(cat /sys/class/drm/card[0-9]/device/vendor 2>/dev/null | sort -u | wc -l)
  ((gpus < 2)) || { echo "head_markers_test: not on a machine with two GPUs (see the comment)" >&2; exit 2; }
fi
out=$root/build/head-markers-test there=.cache/pharos-head-markers-test
mkdir -p "$out"
x86_64-w64-mingw32-g++ -std=c++20 -O1 -static -I"$root/src" "$root/tools/interop-test/head_markers_test.cpp" -o "$out/test.exe" -ld3d11 -ld3dcompiler_47
cp -f "$(find -L "$root/third_party" -path '*x64*' -name d3dcompiler_47.dll | head -1)" "$out/"
cp -f "$root/src/stereo/markers.cpp" "$out/"
rsync -a --exclude 'd3d11.dll' --exclude 'dxgi.dll' "$out/" "$host:$there/"
ssh -o BatchMode=yes "$host" "set -e; cd $there; cp -f '$dxvk/d3d11.dll' '$dxvk/dxgi.dll' .
  export WINEPREFIX=\$PWD/prefix WINEDEBUG=-all DXVK_LOG_LEVEL=none
  export WINEDLLOVERRIDES='d3d11,dxgi,d3dcompiler_47=n;winemenubuilder.exe=d;mscoree=d;mshtml=d'
  unset DISPLAY WAYLAND_DISPLAY
  wine test.exe markers.cpp 2>/dev/null; s=\$?; wineserver -k; exit \$s"
