#!/usr/bin/env bash
# Builds fg_pacing_test.cpp and runs it in a hidden 3840x1080 display with its own prefix. Needs an NVIDIA GPU, a
# GE-Proton (PROTON=<its folder>) and the fetched third_party. Usage: fg_pacing_test.sh <work folder> build
#        fg_pacing_test.sh <work folder> <3d 0|1> <off|inline|thread> <work ms> <target Hz> <seconds> [multiplier] [trace]
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=$(realpath -m "$1"); shift
mkdir -p "$out/prefix"
if [[ $1 == build ]]; then
  cd "$root"
  dlss=$(echo third_party/DLSS-*/include) vulkan=$(echo third_party/Vulkan-Headers-*/include) ffx=$(echo third_party/FidelityFX-SDK-1*/sdk/include)
  nice x86_64-w64-mingw32-g++ -std=gnu++20 -O2 -static -DANVIL11_FG -DFFX_GCC -DNOMINMAX -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN \
    -D__USE_MINGW_ANSI_STDIO=1 -Isrc -I"$dlss" -I"$vulkan" -I"$ffx" tools/interop-test/fg_pacing_test.cpp \
    src/fg/{fg_d3d12,camera,color,color_space,startup_watch,device_gate}.cpp src/dlss/{kernels,ngx}.cpp src/core/{hook,vtidx,log,iat,waits}.cpp \
    -ld3d11 -ldxgi -ldxguid -luuid -lole32 -luser32 -lgdi32 -o "$out/fg_pacing_test.exe"
  cp third_party/DLSS-*/lib/Windows_x86_64/rel/nvngx_dlssg.dll "$out/"
  exit
fi
export STEAM_COMPAT_DATA_PATH=$out/prefix STEAM_COMPAT_CLIENT_INSTALL_PATH=$HOME/.local/share/Steam SteamGameId=0
export PROTON_ENABLE_NVAPI=1 DXVK_LOG_LEVEL=none WINEDEBUG=-all
unset WAYLAND_DISPLAY
# Not under nice: other builds would then set the numbers.
exec gamescope --backend headless -W 3840 -H 1080 -w 3840 -h 1080 -r 240 -- \
  "$PROTON/proton" run "$out/fg_pacing_test.exe" "$@"
