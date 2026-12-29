#!/usr/bin/env bash
# odyssey_markers_test.sh DXVK_DIR [FRAMES]: builds and runs odyssey_markers_test.cpp under Wine in build/wine-fxc, on DXVK's
# d3d11.dll and dxgi.dll from DXVK_DIR. FRAMES: a folder of marker-look's frames (NNNN.json), replayed as well.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd) dxvk=${1:?DXVK dir}
out=$root/build/odyssey-markers-test; mkdir -p "$out"
x86_64-w64-mingw32-g++ -std=c++20 -O1 -static -DAEGIS_ODYSSEY -I"$root/src" "$root/tools/interop-test/odyssey_markers_test.cpp" -o "$out/test.exe" -ld3d11 -ld3dcompiler_47
cp -f "$dxvk/d3d11.dll" "$dxvk/dxgi.dll" "$out/"
cp -f "$(find -L "$root/third_party" -path '*x64*' -name d3dcompiler_47.dll | head -1)" "$out/"
args=("$root/src/stereo/markers.cpp")
if [[ ${2:-} ]]; then
  python3 - "$2" > "$out/frames.txt" <<'PY'
import json, pathlib, sys
kinds = {"8040438b60d002e2": 0, "c2d0ef4d50bd3bcf": 0, "76b57ce1598793e5": 1, "0970382431fed6e6": 2, "d0a1f52991574ea0": 2, "ec4421bb1ac101d3": 2, "071ebcc4dbc6e377": 3}
for f in sorted(pathlib.Path(sys.argv[1]).glob("[0-9]*.json")):
    print("frame"); w = 2.5
    for d in json.loads(f.read_text())["draws"]:
        t = d["tri"]
        if d["vs"] not in kinds: continue
        w = t[0][4] if t else w  # a sprite without a size is listed without triangles; it belongs to the draw before it
        tex = [(x or "-").split("@")[0] for x in d["tex"][:2]]
        print("draw", kinds[d["vs"]], w, int(abs(w - 2.5) < .02), *tex, *(d.get("origin") or (99, 99)), len(t), *(v for q in t for v in q[:4]))
PY
  args+=("$out/frames.txt")
fi
export WINEPREFIX=$root/build/wine-fxc WINEDEBUG=-all WINEDLLOVERRIDES="d3d11,dxgi,d3dcompiler_47=n;winemenubuilder.exe=d" DXVK_LOG_LEVEL=none
unset DISPLAY WAYLAND_DISPLAY
cd "$out" && for i in "${!args[@]}"; do args[i]=$(winepath -w "${args[i]}" 2>/dev/null); done && exec wine test.exe "${args[@]}"
