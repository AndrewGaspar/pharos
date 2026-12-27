#!/usr/bin/env python3
"""Runs the stand-in game (xr_session_test.cpp) on DisplayXR. Started by xr_session_test.sh."""
import json
import os
import pathlib
import sys
import time

import numpy as np
from PIL import Image

import nested
from nested import PANEL_M, PANEL_PX, Nested

REPO = pathlib.Path(__file__).resolve().parent.parent.parent
WORK = pathlib.Path(os.environ["XT_WORK"])
PROTON = pathlib.Path(os.environ["PROTON"])
failed = 0


def check(what, ok, detail=""):
    global failed
    failed += not ok
    print(f"  {'ok  ' if ok else 'FAIL'}  {what}" + (f"  ({detail})" if detail else ""), flush=True)


class Game:
    def __init__(self, n, name, ready, runtime: bool | dict = True, exe=os.environ.get("XT_EXE") or "build/xt/xr_session_test.exe", timeout=90, **env):
        self.n, self.log = n, n.logs / f"{name}.jsonl"
        self.log.unlink(missing_ok=True)
        prefix, stub = WORK / f"prefix-{PROTON.name}", WORK / "steam-stub"
        prefix.mkdir(exist_ok=True)
        stub.mkdir(exist_ok=True)
        xr = runtime if isinstance(runtime, dict) else n.xr_env(n.logs / f"{name}.csv") if runtime else {}
        gpu, start = os.environ["XT_GPU"], []
        if gpu == "nvidia":
            xr["VK_LOADER_DRIVERS_SELECT"] = "*nvidia*"
        elif gpu == "both":
            start = ["/usr/bin/env", "-u", "VK_LOADER_DRIVERS_SELECT"]
        xr |= dict(pair.split("=", 1) for pair in os.environ.get("XT_ENV", "").split())  # more of its environment
        self.proc = n.spawn(name, [*start, "/usr/bin/python3", PROTON / "proton", "run", REPO / exe], {
            **xr, "DISPLAY": n.display(), "STEAM_COMPAT_DATA_PATH": str(prefix), "WINEPREFIX": str(prefix),
            "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(stub), "STEAM_COMPAT_APP_ID": "0", "SteamAppId": "0", "SteamGameId": "0",
            "DXVK_LOG_LEVEL": "warn", "DXVK_LOG_PATH": f"Z:{n.logs}", "ACO_DLSS_OUT": f"Z:{n.logs}", "XT_LOG": f"Z:{self.log}", **{k: str(v) for k, v in env.items()}})
        n.wait(f"{name}: {ready.__name__}", lambda: (self.lines() and ready(self.last())) or self.proc.poll() is not None, timeout)
        if self.proc.poll() is not None:
            raise RuntimeError(f"{name} ended (log: {n.logs}/{name}.log)")

    def lines(self):
        text = self.log.read_text() if self.log.exists() else ""
        return [json.loads(line) for line in text.splitlines(keepends=True) if line.endswith("\n")]

    def last(self):
        return self.lines()[-1]

    def since(self, t):
        return [line for line in self.lines() if line.get("t", 0) > t]

    def fullscreen(self):
        if next(c for c in self.n.query("clients") if c["title"] == "Mod sample")["fullscreen"]:
            return time.sleep(2)  # Wine's Wayland driver has done it
        self.n.lua("hl.dispatch(hl.dsp.window.fullscreen({ window = 'title:^Mod sample' }))")
        time.sleep(2)

    def close(self):
        self.n.lua("hl.dispatch(hl.dsp.window.close({ window = 'title:^Mod sample' }))")
        self.n.wait("the game to end", lambda: self.lines()[-1].get("end"), 20)
        self.proc.wait(30)


def running(line):
    return line["session"]["session"] == "running" and line["session"]["pictures"] > 10


def failed_session(line):
    return line["session"]["session"] == "failed"


def pair(at, ipd=0.063):
    return [at[0] - ipd / 2, *at[1:], at[0] + ipd / 2, *at[1:]]


def off_by(got, want):
    return max(abs(a - b) for a, b in zip(got, want)) if got else 9


def picture(n, name):
    """The colours of the two halves and where each one's bar is, in the picture's own pixels."""
    n.ctl("dismissnotify")
    n.lua("hl.dispatch(hl.dsp.cursor.move({ x = 2100, y = 1300 }))")
    time.sleep(0.5)
    image = np.asarray(Image.open(n.grim(n.logs / f"{name}.png")).convert("RGB")).astype(int)
    half = PANEL_PX[0] // 2
    found = []
    for eye in (0, 1):
        pane = image[:, eye * half : (eye + 1) * half]
        y, x = np.nonzero(pane[:1700].min(axis=2) > 200)
        found.append((tuple(int(v) for v in np.median(pane[1200:1600], axis=(0, 1))), (int(x.min()), int(x.max()) + 1, int(y.min()), int(y.max()) + 1) if len(x) else None))
    return found


WANT = [((128, 0, 0), (480, 560, 540, 1080)), ((0, 0, 128), (520, 600, 540, 1080))]


def check_picture(n, name):
    got = picture(n, name)
    ok = all(g[1] and max(abs(a - b) for a, b in zip(g[0] + g[1], w[0] + w[1])) <= 2 for g, w in zip(got, WANT))
    check(f"{name}: each eye's picture, its colours and its place", ok, str(got))


def test_live():
    print("live: fullscreen 3840x2160, the picture and the eyes")
    for name, env in (("rgba", {}), ("bgra", {"XT_FORMAT": 87}), ("rgb10", {"XT_FORMAT": 24})):
        with Nested(xwayland=True) as n:
            at = (0.08, 0.12, 0.65)
            n.eyes("--at", ",".join(map(str, at)))
            g = Game(n, f"live-{name}", running, **env)
            g.fullscreen()
            check_picture(n, name)
            line = g.last()
            check("eyes by xrLocateViews", (e := off_by(line["eyes"], pair(at))) < 1e-4 and line["eyes"][6] == 1, f"{e:.1e} m off")
            check("eyes by the shared page", (e := off_by(line["page"], pair(at))) < 1e-4 and line["page"][6] == 1, f"{e:.1e} m off")
            check("the picture's width", abs(line["width"] - PANEL_M[0]) < 1e-3, str(line["width"]))
            print("       ", json.dumps(line))
            print("       ", *[said[14:] for said in (n.logs / "xt.log").read_text().splitlines() if "session on" in said][-1:])
            g.close()


def test_flat():
    print("flat: one picture for both eyes must not end the session, nor make the window 2D")
    with Nested(xwayland=True) as n:
        n.eyes("--at", "0,0.12,0.65")
        control = n.logs / "control.txt"
        control.write_text("flat")
        (n.logs / "xt.log").unlink(missing_ok=True)
        g = Game(n, "flat", running, XT_CONTROL=f"Z:{control}")
        g.fullscreen()
        time.sleep(2)
        # the whole picture, red left and blue right, in each half
        image = np.asarray(Image.open(n.grim(n.logs / "flat.png")).convert("RGB")).astype(int)
        at = [tuple(int(v) for v in image[1900, x]) for x in (480, 1440, 2400, 3360)]
        ok = all(max(abs(a - b) for a, b in zip(got, want)) <= 2 for got, want in zip(at, ((128, 0, 0), (0, 0, 128)) * 2))
        check("each eye sees the whole picture, after 2 s too", ok, str(at))
        control.write_text("squeezed")
        time.sleep(1)
        check_picture(n, "3D again")
        check("one session", (n.logs / "xt.log").read_text().count("session on") == 1)
        g.close()


def test_lost():
    print("lost: the viewer leaves, comes back elsewhere, and hypxr-eyes stops")
    with Nested(xwayland=True) as n:
        eyes = n.eyes("--at", "0.08,0.12,0.65")
        g = Game(n, "lost", running)
        g.fullscreen()
        n.end(eyes)
        t = g.last()["t"]
        time.sleep(1.6)
        held = g.last()
        for how in ("eyes", "page"):
            check(f"{how}: held after the eyes stop", off_by(held[how], pair((0.08, 0.12, 0.65))) < 1e-4 and held[how][6] == 0, str(held[how]))
        time.sleep(4)
        gone = g.last()
        check("page: back at the nominal viewer when the source stays away", off_by(gone["page"], pair((0, 0, 0.6))) < 1e-4, str(gone["page"]))
        print("        eyes by the session then:", gone["eyes"])
        eyes = n.eyes("--at", "-0.1,0.05,0.7")
        time.sleep(2)
        back = g.last()
        for how in ("eyes", "page"):
            check(f"{how}: follows a new hypxr-eyes", off_by(back[how], pair((-0.1, 0.05, 0.7))) < 1e-4 and back[how][6] == 1, str(back[how]))
        check("the game never stalled", max(line["worst_ms"] for line in g.since(t)) < 60, f"worst frame {max(line['worst_ms'] for line in g.since(t))} ms")
        g.close()


def test_hidden():
    print("hidden: the game's own pace while the session is slow, and stopping and starting the session")
    for name, env in (("hidden", {}), ("hidden-timeout", {"DXR_VK_ACQUIRE_TIMEOUT_MS": 50})):
        hidden(name, **env)
    restart()


def hidden(name, **env):
    with Nested(xwayland=True) as n:
        n.eyes("--at", "0,0.12,0.65")
        g = Game(n, name, running, XT_FPS=120, **env)
        g.fullscreen()
        shown = g.last()
        n.lua("hl.dispatch(hl.dsp.focus({ workspace = '9' }))")
        t = g.last()["t"]
        time.sleep(4)
        away = g.since(t + 1)
        frames = (away[-1]["session"]["frames"] - away[0]["session"]["frames"]) / (away[-1]["t"] - away[0]["t"])
        fps = min(line["fps"] for line in away)
        check(f"{name}: the game keeps its rate on a hidden workspace", fps > shown["fps"] * 0.8, f"{shown['fps']} fps shown, at least {fps} hidden; the session {frames:.1f} frames/s, {away[-1]['session']['refused']} refused; hand-over at most {max(line['show_ms'] for line in away)} ms")
        n.lua(f"hl.dispatch(hl.dsp.focus({{ workspace = 'previous' }}))")
        time.sleep(1.5)
        check("the session is still there", running(g.last()), g.last()["session"]["why"])
        check_picture(n, f"{name}, shown again")
        g.close()


def restart():
    with Nested(xwayland=True) as n:
        n.eyes("--at", "0,0.12,0.65")
        g = Game(n, "restart", running, XT_STOP=8, XT_AGAIN=11)
        n.wait("the session to be stopped", lambda: g.last()["session"]["session"] == "off", 20)
        time.sleep(1.5)
        check("stopped: no eyes, the game goes on", g.last()["eyes"] is None and g.last()["fps"] > 60, json.dumps(g.last()))
        n.wait("the session to be back", lambda: g.last()["t"] > 13 and running(g.last()), 20)
        check("started again", g.last()["eyes"] is not None, json.dumps(g.last()["session"]))
        g.close()


def test_none():
    print("none: no runtime, and Wine's Wayland driver")
    for name, runtime, env in (("no-runtime", False, {}), ("wayland", True, {"PROTON_ENABLE_WAYLAND": 1})):
        with Nested(xwayland=True) as n:
            g = Game(n, name, failed_session, runtime=runtime, **env)
            t = g.last()["t"]
            time.sleep(2)
            line = g.last()
            check(f"{name}: off, and the game goes on", line["fps"] > 60 and line["eyes"] is None, f"{line['fps']} fps, {line['session']['why']}")
            g.close()


def test_start():
    print("start: a new session every second in a running game, uncapped and at 165 fps; the game must never stop")
    for case in os.environ.get("XT_CASES", "0 165").split():  # frames per second; 'w' = plain second windows instead of sessions
        fps, plain = int(case.rstrip("w")), case.endswith("w")
        with Nested(xwayland=True, hz=165) as n:
            n.eyes("--at", "0,0.12,0.65")
            (n.logs / "xt.log").unlink(missing_ok=True)
            g = Game(n, "start", lambda line: True, XT_FPS=fps, XT_CYCLE=1, XT_SESSION=int(not plain), XT_WINDOWS=int(plain), XT_PRESENT=int(os.environ.get("XT_PRESENT", 1)))
            end = time.monotonic() + float(os.environ.get("XT_SECONDS", 50))
            while time.monotonic() < end:
                time.sleep(3)
                last = g.last()["t"]
                time.sleep(2)
                if g.last()["t"] == last or g.last().get("lost"):
                    break
            else:
                last = None
            said = (n.logs / "xt.log").read_text()
            check(f"{fps or 'uncapped'}{', plain windows' if plain else ''}: the game never stopped", last is None,
                  f"{said.count('session on') + said.count('a second window')} times, worst frame {max(line['worst_ms'] for line in g.lines())} ms" + ("" if last is None else f", {'its device was LOST' if g.last().get('lost') else 'STOPPED'} at {last} s"))
            if last is not None:
                time.sleep(float(os.environ.get("XT_HOLD", 0)))  # to look at it
                return  # Wine's processes are still there: nothing more in this prefix
            g.close()


def test_wayland():
    print("wayland: the plain path (viewer=eyes) on Wine's Wayland driver")
    with Nested(xwayland=True) as n:
        g = Game(n, "wayland", lambda line: line["t"] > 2, XT_SESSION=0, PROTON_ENABLE_WAYLAND=1)
        g.fullscreen()
        c = next(c for c in n.query("clients") if c["title"] == "Mod sample")
        print("       ", {k: c.get(k) for k in ("at", "size", "xwayland", "fullscreen", "floating")}, n.panel().get("scale"))
        check_picture(n, "wayland")
        g.close()


def test_load():
    print("load: the same frame of a busy GPU, fullscreen 4K at 165 Hz, never presented and presented")
    for name, env in (("not shown", {"XT_SESSION": 0, "XT_PRESENT": 0}), ("presented", {"XT_SESSION": 0}),
                      ("Wayland", {"XT_SESSION": 0, "PROTON_ENABLE_WAYLAND": 1}), ("session", {})):
        cost(165, name, {"XT_LOAD": os.environ.get("XT_LOAD", 900), **env})


def test_cost():
    print("cost: fullscreen 4K, nothing drawn but the bars; 'not shown' = the game never presents, 'Wayland' = presented by Wine's Wayland driver")
    for hz in (60, 165):
        for name, env in (("not shown", {"XT_SESSION": 0, "XT_PRESENT": 0}), ("presented", {"XT_SESSION": 0}),
                          ("presented, 165 fps", {"XT_SESSION": 0, "XT_FPS": 165}),
                          ("Wayland", {"XT_SESSION": 0, "PROTON_ENABLE_WAYLAND": 1}), ("Wayland, 165 fps", {"XT_SESSION": 0, "PROTON_ENABLE_WAYLAND": 1, "XT_FPS": 165}),
                          ("session", {}), ("session, 165 fps", {"XT_FPS": 165})):
            if hz == 60 and "165" not in name:
                continue
            cost(hz, name, env)


def cost(hz, name, env):
    with Nested(xwayland=True, hz=hz) as n:
        n.eyes("--at", "0,0.12,0.65")
        session = "XT_SESSION" not in env
        g = Game(n, "cost", running if session else lambda line: line["t"] > 2, **{"XT_FPS": 0, **env})
        g.fullscreen()
        time.sleep(4)
        lines = g.since(g.last()["t"] - 3)
        a, b = lines[0], lines[-1]
        rate = lambda key: (b["session"][key] - a["session"][key]) / (b["t"] - a["t"])
        mean = lambda get: sum(map(get, lines)) / len(lines)
        fps = mean(lambda line: line["fps"])
        print(f"      {hz} Hz  {name:19}{fps:7.1f} fps ({1000 / fps:.2f} ms), Present {mean(lambda line: line['present_ms']):.2f} ms, worst frame {max(line['worst_ms'] for line in lines):.1f} ms"
              + (f"; session {rate('frames'):.1f} frames/s, {rate('pictures'):.1f} new pictures/s, xrWaitFrame {mean(lambda line: line['session']['wait_ms']):.2f} ms, xrEndFrame {mean(lambda line: line['session']['end_ms']):.2f} ms" if session else ""), flush=True)
        if any(line.get("lost") for line in lines):
            check(f"{name}: valid", False, "the game's device was LOST")
        if hz == 165 and name in ("presented", "Wayland", "session"):
            check_picture(n, f"cost-{name}")
        g.close()


def test_pharos():
    print("pharos: the same through the built d3d11.dll, by its pharos.ini ([head] mode=miniature viewer=openxr, [stereo] mode=sbs)")
    with Nested(xwayland=True) as n:
        n.eyes("--at", "0,0.12,0.65")
        log = n.logs / "pharos.log"
        log.unlink(missing_ok=True)
        g = Game(n, "proxy", lambda line: line["t"] > 5, exe="build/xt/pharos/xr_session_test.exe", XT_PHAROS=1, WINEDLLOVERRIDES="d3d11,d3dcompiler_47=n,b")
        g.fullscreen()
        said = [line for line in log.read_text().splitlines() if "openxr" in line]
        allowed = "openxr_on_nvidia=1" in (REPO / "build/xt/pharos/pharos.ini").read_text()
        if os.environ["XT_GPU"] != "amd" and not allowed:
            check("Pharos refuses it on NVIDIA, and the game goes on", any("crash the game on NVIDIA" in line for line in said) and not any("session on" in line for line in said) and g.last()["fps"] > 80, " | ".join(said[-2:]))
            return g.close()
        check("Pharos started the session", any("session on" in line for line in said), " | ".join(said[-2:]))
        # [stereo] has no draw calls to repeat here, so it puts the whole picture in both halves
        got = picture(n, "pharos")
        check("both eyes see the game's picture", got[0] == got[1] and abs(got[0][1][0] - 240) <= 2, str(got))
        check("the game keeps its rate", g.last()["fps"] > 80, f"{g.last()['fps']} fps")
        g.close()


def main(tests, default):
    for name in sys.argv[1:] or default:
        tests[f"test_{name}"]()
    print("FAILED" if failed else "all passed", failed or "")
    sys.exit(failed > 0)


if __name__ == "__main__":
    main(globals(), ("live", "lost", "hidden", "none", "pharos"))
