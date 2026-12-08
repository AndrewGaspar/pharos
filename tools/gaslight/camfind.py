#!/usr/bin/env python3
"""Camera-like constant buffers in a capture (Gaslight or Lumiere events.jsonl).

camfind.py CAP FRAME [W H]

For every constant-buffer dump in the frame, lists rows that look like camera data: a
perspective row (0, 0, +-1, 0), a reciprocal render size (1/W, 1/H) and the (0.5, -0.5, 0.5, 0.5)
clip-to-UV row. Buffers are grouped by (stage, slot, size) with how many events bind them.
"""
import sys
from collections import defaultdict
sys.path.insert(0, __import__("os").path.dirname(__file__))
import cap as C


def near(a, b, tol=1e-4):
    return a is not None and abs(a - b) <= tol * max(1.0, abs(b))


def scan(vals, w, h):
    hits = []
    for r in range(0, len(vals) - 3, 4):
        x, y, z, q = vals[r:r + 4]
        if None in (x, y, z, q):
            continue
        if x == 0 and y == 0 and abs(abs(z) - 1) < 1e-6 and q == 0:
            hits.append((r // 4, f"persp w=({x:g},{y:g},{z:g},{q:g})"))
        if w and near(x, 1 / w) and near(y, 1 / h):
            hits.append((r // 4, "1/size"))
        if w and near(x, w, 1e-6) and near(y, h, 1e-6):
            hits.append((r // 4, "size"))
        if near(x, 0.5) and near(y, -0.5) and near(z, 0.5) and near(q, 0.5):
            hits.append((r // 4, "clip->uv"))
    return hits


def main():
    cap, frame = sys.argv[1], int(sys.argv[2])
    w = float(sys.argv[3]) if len(sys.argv) > 3 else 0
    h = float(sys.argv[4]) if len(sys.argv) > 4 else 0
    fr = C.frames(cap)[frame]
    groups = defaultdict(lambda: {"n": 0, "first": None, "hits": None, "rows": 0})
    for i, e in enumerate(fr):
        for k in ("vscbd", "pscbd", "cscbd"):
            for slot, vals in (e.get(k) or {}).items():
                hits = scan(vals, w, h)
                if not hits:
                    continue
                g = groups[(k[:2], slot, len(vals) * 4)]
                g["n"] += 1
                if g["first"] is None:
                    g["first"], g["hits"], g["rows"] = i, hits, len(vals) // 4
    for (stage, slot, size), g in sorted(groups.items(), key=lambda kv: -kv[1]["n"]):
        print(f"{stage} b{slot} {size} bytes ({g['rows']} rows): {g['n']} dumps, first event {g['first']}: "
              + "; ".join(f"row {r} {what}" for r, what in g["hits"]))


if __name__ == "__main__":
    main()
