#!/usr/bin/env python3
"""Small helpers over a Gaslight capture (events.jsonl).

cap.py CAP frames                      -> events per frame
cap.py CAP list FRAME [FROM [TO]]      -> one line per event with shaders, targets (with sample count), viewport
cap.py CAP cb FRAME INDEX              -> constant buffer floats of one event, as float4 rows
cap.py CAP find FRAME HASHPREFIX       -> events using a shader
cap.py CAP stereo                     -> binary b2 blocks from traced camera-motion draws
"""
import json
import math
import struct
import sys
from pathlib import Path

DXGI = {2: "RGBA32F", 10: "RGBA16F", 11: "RGBA16", 16: "RG32F", 24: "RGB10A2", 26: "R11G11B10F", 28: "RGBA8",
        29: "RGBA8s", 34: "RG16F", 35: "RG16", 39: "R32TL", 40: "D32F", 41: "R32F", 42: "R32U", 44: "R24G8TL",
        45: "D24S8", 46: "R24X8", 49: "RG8", 54: "R16F", 56: "R16", 61: "R8", 62: "R8U", 65: "A8", 71: "BC1",
        77: "BC3", 83: "BC5", 87: "BGRA8", 91: "BGRA8s", 95: "BC6H", 98: "BC7", 31: "RGBA8U", 72: "BC1s", 78: "BC3s"}
alias = {}


def al(p):
    if p not in alias:
        alias[p] = f"r{len(alias)}"
    return alias[p]


def tex(d):
    if not d:
        return "?"
    t = d.get("t")
    f = DXGI.get(d.get("vfmt") or d.get("fmt"), str(d.get("vfmt") or d.get("fmt")))
    if t == "2d":
        s = f"{d['w']}x{d['h']}:{f}"
        if d.get("ms", 1) > 1:
            s += f"x{d['ms']}ms"
        if d.get("arr", 1) > 1:
            s += f"[{d['arr']}]"
    elif t == "3d":
        s = f"{d['w']}x{d['h']}x{d['d']}:{f}"
    elif t == "buf":
        s = f"buf{d['size']}"
    else:
        s = str(t)
    return f"{s}@{al(d['r'])}"


def frames(cap):
    ev = [json.loads(l) for l in open(Path(cap) / "events.jsonl")]
    out, cur = [], []
    for e in ev:
        if e["op"] == "Present":
            out.append(cur)
            cur = []
        else:
            cur.append(e)
    return out


def line(i, e):
    op = e["op"]
    s = f"{i:5d}{'*' if e.get('in_cl') else ' '}{op[:14]:14s}"
    if op.startswith("Draw") or op.startswith("Disp"):
        s += f" args={e.get('args')}"
        for k in ("vs", "ps", "cs"):
            if k in e:
                s += f" {k}={e[k][:8]}"
        if e.get("rt"):
            s += " rt[" + " ".join(f"{k}={tex(v)}" for k, v in sorted(e["rt"].items())) + "]"
        if e.get("uav"):
            s += " uav[" + " ".join(f"{k}={tex(v)}" for k, v in sorted(e["uav"].items(), key=lambda kv: int(kv[0]))) + "]"
        if e.get("ds"):
            s += f" ds={tex(e['ds'])}"
        if e.get("srv"):
            s += " srv[" + " ".join(f"{k}={tex(v)}" for k, v in sorted(e["srv"].items(), key=lambda kv: int(kv[0]))) + "]"
        if e.get("vp"):
            s += " vp=" + ",".join(f"{x:g}" for x in e["vp"][:4])
        for k in ("pscb", "vscb", "cscb"):
            if e.get(k):
                s += f" {k}=" + ",".join(f"{sl}:{v[1]}" for sl, v in e[k].items())
    elif op.startswith("Copy"):
        s += f" {tex(e.get('src'))} -> {tex(e.get('dst'))}"
    elif op.startswith("Clear"):
        s += f" {tex(e.get('view'))} {e.get('color', e.get('depth', ''))}"
    elif op == "ExecuteCommandList":
        s += f" n={e.get('n')}"
    return s


def stereo_blocks(cap):
    motion = {"059d6806949c811c", "4dea28cc11b4b6a9", "a052ac84d5e58a49", "217208ec8865c6a7"}
    with (Path(cap) / "events.jsonl").open() as events:
        for line in events:
            event = json.loads(line)
            if event.get("ps") not in motion:
                continue
            data = event.get("pscbd", {}).get("2", [])
            bound = event.get("pscb", {}).get("2")
            view = event.get("vp", [])
            if len(data) != 164 or not bound or bound[1:3] != [656, 0] or len(view) != 6:
                continue
            if view[:2] != [0, 0] or view[2] <= 0 or view[3] <= 0:
                continue
            if not all(v is not None and math.isclose(v * pixels, 1, rel_tol=1e-3)
                       for v, pixels in zip(data[128:130], view[2:4])):
                continue
            sys.stdout.buffer.write(struct.pack("<164f", *(math.nan if x is None else x for x in data)))


def main():
    cap, cmd = sys.argv[1], sys.argv[2]
    if cmd == "stereo":
        stereo_blocks(cap)
        return
    fr = frames(cap)
    if cmd == "frames":
        print([len(f) for f in fr])
        return
    f = fr[int(sys.argv[3])]
    if cmd == "list":
        a = int(sys.argv[4]) if len(sys.argv) > 4 else 0
        b = int(sys.argv[5]) if len(sys.argv) > 5 else len(f)
        for i in range(len(f)):
            s = line(i, f[i])
            if a <= i < b:
                print(s)
    elif cmd == "cb":
        e = f[int(sys.argv[4])]
        print(line(int(sys.argv[4]), e))
        for k in ("vscbd", "pscbd", "cscbd"):
            for slot, vals in (e.get(k) or {}).items():
                print(f"{k} b{slot}: {len(vals) // 4} rows")
                for r in range(0, len(vals), 4):
                    row = vals[r:r + 4]
                    print(f"  [{r // 4:3d}] " + " ".join(f"{x:12.6g}" if x is not None else "         nan" for x in row))
    elif cmd == "find":
        for i, e in enumerate(f):
            if any(str(e.get(k, "")).startswith(sys.argv[4]) for k in ("vs", "ps", "cs")):
                print(line(i, e))


if __name__ == "__main__":
    main()
