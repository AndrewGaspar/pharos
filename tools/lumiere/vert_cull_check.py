#!/usr/bin/env python3
"""Feeds a Lumière capture's culling dispatches to vert_cull_check (docs/LUMIERE.md, "Vert+").

    python3 tools/lumiere/vert_cull_check.py RUN/cap-001/events.jsonl --zoom 0.9 [--done] \
        | build/vert_cull_check

--zoom: the k Vert+ applied to b2 in that run (aspect / (16/9); 1 when it was off).
--done: the capture was taken with the culling correction on (b7/b8 are compared as captured).
--b2-native: the capture's b2 is native (Vert+ off); --zoom is then the k to test with.
Every compute dispatch that binds a 608-byte b2 and a 560-byte b8 or a 272-byte b7 is sent.
"""
import argparse
import json
import struct
import sys

ap = argparse.ArgumentParser()
ap.add_argument("events")
ap.add_argument("--zoom", type=float, required=True)
ap.add_argument("--done", action="store_true")
ap.add_argument("--b2-native", action="store_true", help="the run's b2 was not widened (Vert+ off): widen it for the comparison")
a = ap.parse_args()

out = sys.stdout.buffer
n = 0
with open(a.events) as f:
    for line in f:
        if '"cscbd"' not in line:
            continue
        e = json.loads(line)
        cb, data = e.get("cscb", {}), e.get("cscbd", {})
        if cb.get("2", [0, 0])[1] != 608 or "2" not in data:
            continue
        has7 = cb.get("7", [0, 0])[1] == 272 and "7" in data
        has8 = cb.get("8", [0, 0])[1] == 560 and "8" in data
        if not (has7 or has8):
            continue
        flags = (1 if has7 else 0) | (2 if has8 else 0) | (4 if a.done else 0) | (8 if a.b2_native else 0)
        b7 = data["7"] if has7 else [0.0] * 68
        b8 = data["8"] if has8 else [0.0] * 140
        rec = struct.pack("<if", flags, a.zoom)
        for block, count in ((data["2"], 152), (b7, 68), (b8, 140)):
            if len(block) != count:
                sys.exit(f"unexpected block size {len(block)} (want {count})")
            rec += struct.pack(f"<{count}f", *block)
        out.write(rec)
        n += 1
print(f"{n} dispatches", file=sys.stderr)
