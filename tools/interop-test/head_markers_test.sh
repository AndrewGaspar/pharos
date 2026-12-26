#!/usr/bin/env bash
# head_markers_test.sh DXVK_DIR: builds and runs head_markers_test.cpp under Wine in build/wine-fxc, on
# DXVK's d3d11.dll and dxgi.dll from DXVK_DIR (e.g. a Proton's files/lib/wine/dxvk/x86_64-windows).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd) dxvk=${1:?DXVK dir}
out=$root/build/head-markers-test; mkdir -p "$out"
x86_64-w64-mingw32-g++ -std=c++20 -O1 -static -I"$root/src" "$root/tools/interop-test/head_markers_test.cpp" -o "$out/test.exe" -ld3d11 -ld3dcompiler_47
cp -f "$dxvk/d3d11.dll" "$dxvk/dxgi.dll" "$out/"
cp -f "$(find -L "$root/third_party" -path '*x64*' -name d3dcompiler_47.dll | head -1)" "$out/"
export WINEPREFIX=$root/build/wine-fxc WINEDEBUG=-all WINEDLLOVERRIDES="d3d11,dxgi,d3dcompiler_47=n;winemenubuilder.exe=d" DXVK_LOG_LEVEL=none
unset DISPLAY WAYLAND_DISPLAY
# Leave a hybrid laptop's sleeping NVIDIA GPU alone: any Mesa driver will do.
for icd in /usr/share/vulkan/icd.d/{radeon,intel,lvp}*.json; do
  [[ -e $icd ]] && export VK_DRIVER_FILES=$icd VK_ICD_FILENAMES=$icd && break
done
export __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json
cd "$out" && exec wine test.exe "$(winepath -w "$root/src/stereo/markers.cpp" 2>/dev/null)"
