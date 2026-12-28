#!/usr/bin/env bash
# ui_dump_test.sh DXVK_DIR: builds and runs ui_dump_test.cpp under Wine in build/wine-fxc, on
# DXVK's d3d11.dll and dxgi.dll from DXVK_DIR (e.g. a Proton's files/lib/wine/dxvk/x86_64-windows).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd) dxvk=${1:?DXVK dir}
out=$root/build/ui-dump-test; mkdir -p "$out"
x86_64-w64-mingw32-g++ -std=c++20 -O1 -static -I"$root/src" "$root/tools/interop-test/ui_dump_test.cpp" "$root/src/trace/ui_dump.cpp" -o "$out/test.exe" -ld3d11 -ld3dcompiler_47
cp -f "$dxvk/d3d11.dll" "$dxvk/dxgi.dll" "$out/"
cp -f "$(find -L "$root/third_party" -path '*x64*' -name d3dcompiler_47.dll | head -1)" "$out/"
export WINEPREFIX=$root/build/wine-fxc WINEDEBUG=-all WINEDLLOVERRIDES="d3d11,dxgi,d3dcompiler_47=n;winemenubuilder.exe=d" DXVK_LOG_LEVEL=none
unset DISPLAY WAYLAND_DISPLAY
rm -rf "$out/uidump"
cd "$out" && exec wine test.exe
