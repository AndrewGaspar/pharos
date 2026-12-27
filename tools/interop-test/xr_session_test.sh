#!/usr/bin/env bash
# src/xr on DisplayXR under Proton, with simulated eyes: no game, no login, nothing of the session you are in.
# Uses HypXRland's isolated compositor (its tools/displayxr: nested.py, the image and the builds in its cache), all
# read-only; the prefix and the logs are ours. The compositor runs on the AMD GPU; so does the game, or with
# XT_GPU=nvidia it gets the NVIDIA one, as on a laptop whose display hangs on the AMD side. XT_GPU=both leaves the choice
# to DXVK and DisplayXR, as a normal launch does.
#   xr_session_test.sh [live] [lost] [hidden] [none] [pharos] [cost] [load] [start] [wayland]
# pharos needs build/xt/pharos: the test program, build/d3d11.dll, Microsoft's d3dcompiler_47.dll
# (third_party/winsdk-*) and a pharos.ini with [head] mode=miniature viewer=openxr and [stereo] mode=sbs.
# With XT_MONADO = a directory with a build of WiVRn's Monado in build/ (remote driver on), it runs xr_monado_test.py instead:
# a headset, and a panel, simulated by Monado as a service of its own in the container. DXR_IMAGE needs its libraries.
# With XT_LAB = a Quiver lab instance's lab/ folder too, it runs xr_lab_host.py: that Monado, for the game in the instance (tools/lab/openxr).
# HYPXR_TOOLS = HypXRland's tools/displayxr, PROTON = a Proton directory, XT_WORK = where the prefix and logs go.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
tools=${HYPXR_TOOLS:?HypXRland\'s tools/displayxr}
tree=$(cd "$tools/../.." && pwd)
cache=$HOME/.cache/hypxrland-worktrees/displayxr
work=${XT_WORK:-$HOME/.cache/ac-dlss-scratch/xr}
proton=${PROTON:-$HOME/.local/share/Steam/compatibilitytools.d/GE-Proton11-12-x86_64}
mkdir -p "$work/logs"
for d in /sys/class/drm/renderD*; do
  [[ $(basename "$(realpath "$d/device/driver")") == amdgpu ]] && node=/dev/dri/$(basename "$d") && break
done
options=()  # read by the .py
for name in XT_CASES XT_ENV XT_EXE XT_HOLD XT_LOAD XT_MONADO_CLIENT_GPU XT_MONADO_GPU XT_PRESENT XT_SECONDS; do
  [[ -n ${!name:-} ]] && options+=(-e "$name=${!name}")
done
script=xr_session_test.py
[[ -n ${XT_MONADO:-} ]] && options+=(-v "$XT_MONADO:/w:ro") && script=xr_monado_test.py
[[ -n ${XT_LAB:-} ]] && options+=(-v "$XT_LAB/xr:/xr") && script=xr_lab_host.py
gpu=()
if [[ ${XT_GPU:-amd} != amd ]]; then
  # waking the NVIDIA GPU can reset XREAL glasses that someone is wearing
  if grep -qsx 3318 /sys/bus/usb/devices/*/idVendor; then echo "XREAL glasses are plugged in: not run" >&2; exit 3; fi
  gpu=(--device nvidia.com/gpu=all)
fi
exec podman run --rm --init --name "pharos-xr-$$" --network none --userns=keep-id --security-opt label=disable \
  --entrypoint '' --device "${node:?no AMD render node}" --shm-size 2g \
  "${gpu[@]}" -e XT_GPU="${XT_GPU:-amd}" "${options[@]}" \
  -v "$repo:$repo:ro" -v "$tree:$tree:ro" -v "$cache:$cache:ro" -v "$work:$work" -v "$proton:$proton:O" -w "$repo" \
  -e HOME="$HOME" -e PYTHONDONTWRITEBYTECODE=1 -e DXR_RENDER_NODE="$node" -e DXR_LOGS="$work/logs" -e PROTON="$proton" \
  -e XT_WORK="$work" -e PYTHONPATH="$tools" -e OUT="$cache/proton/hypxr" -e VK_LOADER_DRIVERS_SELECT='*radeon*' \
  "${DXR_IMAGE:-localhost/hypxrland-ctr:session-dxr}" /usr/bin/python3 "tools/interop-test/$script" "$@"
