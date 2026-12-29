#!/usr/bin/env python3
"""Feeds every b2 camera of Unity or Syndicate captures to flat_camera_check (docs/LUMIERE.md, "The minimap in 3D").

    python3 tools/lumiere/flat_camera_check.py RUNS/r*/cap-0* | build/flat-camera-check

What a camera was used for comes from the draw, not from its contents: a draw into the 256x256 RGBA8 target with one of the
map's vertex shaders, or into the 2x MSAA HUD target. Markers in the world are drawn into the HUD
target with the world's camera, and count as others. Our own copies in 3D (768 bytes) are left out.
"""
import json
import struct
import sys

MAP = {"a73304b2", "6034c5e3", "2b35a949", "6fa8e8bb", "6a9ef026"}
n = 0
for run in sys.argv[1:]:
    for line in open(run + "/events.jsonl"):
        if 'cbd"' not in line:
            continue
        e = json.loads(line)
        t = (e.get("rt") or {}).get("0") or {}
        use = 1 if t.get("ms") == 2 else 2 if (t.get("w"), t.get("h"), t.get("fmt")) == (256, 256, 28) and str(e.get("vs"))[:8] in MAP else 0
        for stage in ("vs", "ps"):
            size = ((e.get(stage + "cb") or {}).get("2") or [0, 0])[1]
            data = (e.get(stage + "cbd") or {}).get("2")
            if size not in (608, 656) or not data or len(data) * 4 != size:
                continue
            kind = 0 if use == 1 and any(data[:3]) else use  # the HUD's eye is the origin
            sys.stdout.buffer.write(struct.pack("<ii", size, kind) + struct.pack("<164f", *data, *[0.0] * (164 - len(data))))
            n += 1
print(f"{n} cameras", file=sys.stderr)
