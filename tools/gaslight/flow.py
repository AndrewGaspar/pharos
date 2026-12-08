#!/usr/bin/env python3
"""Pass flow of one frame: consecutive events with the same shaders and targets are folded.
usage: flow.py CAP FRAME [--all-srv]"""
import sys
sys.path.insert(0, __import__("os").path.dirname(__file__))
import cap as C


def key(e):
    return (e["op"][:4], e.get("vs"), e.get("ps"), e.get("cs"),
            tuple(sorted((k, v["r"]) for k, v in (e.get("rt") or {}).items())),
            (e.get("ds") or {}).get("r"), tuple(sorted((k, v["r"]) for k, v in (e.get("uav") or {}).items())))


def main():
    fr = C.frames(sys.argv[1])[int(sys.argv[2])]
    prev, start, n = None, 0, 0
    out = []

    def flush(i):
        if prev is None:
            return
        e = fr[start]
        op = e["op"]
        s = f"{start:5d}{'*' if e.get('in_cl') else ' '}{op[:12]:12s} x{n:<4d}"
        if op.startswith(("Draw", "Disp")):
            for k in ("vs", "ps", "cs"):
                if k in e:
                    s += f" {k}={e[k][:8]}"
            if e.get("rt"):
                s += " -> " + " ".join(C.tex(v) for k, v in sorted(e["rt"].items()))
            if e.get("uav"):
                s += " -> " + " ".join(C.tex(v) for k, v in sorted(e["uav"].items()))
            if e.get("ds"):
                s += f" ds={C.tex(e['ds'])}"
            if e.get("vp"):
                s += " vp=" + "x".join(f"{x:g}" for x in e["vp"][2:4])
                if e["vp"][0] or e["vp"][1]:
                    s += "@" + ",".join(f"{x:g}" for x in e["vp"][:2])
            if n <= 3 and not op.endswith("Indirect"):
                srv = e.get("srv") or {}
                big = [f"t{k}={C.tex(v)}" for k, v in sorted(srv.items(), key=lambda kv: int(kv[0]))
                       if v.get("t") == "2d" and v.get("w", 0) >= 256 and v.get("h", 0) >= 128 and v.get("w") != 9216]
                if big:
                    s += "  <= " + " ".join(big)
        elif op.startswith("Copy"):
            s += f" {C.tex(e.get('src'))} -> {C.tex(e.get('dst'))}"
        elif op.startswith("Clear"):
            s += f" {C.tex(e.get('view'))}"
        elif op == "ExecuteCommandList":
            s += f" n={e.get('n')}"
        out.append(s)

    for i, e in enumerate(fr):
        k = key(e)
        if k != prev:
            flush(i)
            prev, start, n = k, i, 0
        n += 1
    flush(len(fr))
    print("\n".join(out))


if __name__ == "__main__":
    main()
