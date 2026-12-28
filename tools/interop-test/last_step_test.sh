#!/usr/bin/env bash
# last_step_test.sh DXVK_DIR: builds last_step_test.cpp and runs it under Wine in build/wine-fxc, on DXVK's d3d11.dll and
# dxgi.dll from DXVK_DIR (a Proton's files/lib/wine/dxvk/x86_64-windows). Without a window. Keeps the GPU busy for a second.
# On a laptop's AMD GPU only, the other one out of reach (its render node and card from /sys/class/drm/*/device/vendor):
#   VK_DRIVER_FILES=/usr/share/vulkan/icd.d/radeon_icd.json bwrap --bind / / --dev /dev --dev-bind /dev/dri/renderD129{,} --dev-bind /dev/dri/card2{,} ...
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd) dxvk=${1:?DXVK dir}
out=$root/build/last-step-test; mkdir -p "$out"; rm -f "$out"/last-step*
x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -DUNICODE -D_UNICODE -DNOMINMAX -D__USE_MINGW_ANSI_STDIO=1 -I"$root/src" "$root/tools/interop-test/last_step_test.cpp" \
  "$root/src/core/last_step.cpp" "$root/src/core/log.cpp" -o "$out/test.exe" -ld3d11 -ld3dcompiler_47
cp -f "$dxvk/d3d11.dll" "$dxvk/dxgi.dll" "$out/"
cp -f "$(find -L "$root/third_party" -path '*x64*' -name d3dcompiler_47.dll | head -1)" "$out/"
export WINEPREFIX=$root/build/wine-fxc WINEDEBUG=-all WINEDLLOVERRIDES="d3d11,dxgi,d3dcompiler_47=n;winemenubuilder.exe=d" DXVK_LOG_LEVEL=none
unset DISPLAY WAYLAND_DISPLAY
cd "$out"; bad=0
want() { if grep -qE "$1" "$log"; then echo "ok    $2"; else echo "FAIL  $2 (/$1/ in $log)"; bad=1; fi; }
# Wine's server kills a program that takes longer than 31/64 s to be gone after its end (server/process.c, process_sigkill):
# 137, after all its work. NVIDIA's driver sometimes takes that long. The logs tell whether the work was done.
run() { local e=0; wine test.exe "$@" || e=$?; [[ $e == 0 || $e == 137 ]] || { echo "FAIL  test.exe $*: exit $e"; bad=1; }; }
log=run.log; run run; cp last-step-test.log run.log; cut -c1-260 run.log
want "the GPU has passed: .*right eye's calls 320; not yet: .*right eye's calls 384" "a busy GPU: the step it is in"
want "no Present for .*right eye's calls 448" "a stopped CPU: the step it is in"
want "still no Present: " "3 s: all steps"
want "eyes \(-32 10 620\) \(32 10 620\) mm" "the eyes' positions"
for how in kill "kill stalled"; do
  wine test.exe $how || true; cp last-step.bin "killed-${how// /-}.bin"; "$root/tools/lab/last-step" --steps 6 last-step.bin | tee "killed-${how// /-}.log"
done
log=killed-kill.log; want "right eye's calls 384" "killed in a frame: the file's last step"
run after; cp last-step-test.log after.log; cut -c1-260 after.log
log=after.log; want "ended while no Present came" "the next start tells how the last run ended"
want "that run's: .*Reflex sleep 77" "and its last step"
[[ $bad == 0 ]] && echo PASSED; exit $bad
