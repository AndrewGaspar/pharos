#!/usr/bin/env python3
"""Runs the stand-in game (xr_session_test.cpp) on Monado with a scripted headset. Started by xr_session_test.sh.

The game draws points around the screen for the eyes the session gives it. What the headset shows is compared with
where those points are from the head's real place: eyes, screen, layers and each eye's picture have to fit together.
"""
import json
import math
import os
import pathlib
import shutil
import socket
import struct
import subprocess
import time

import numpy as np
from PIL import Image

import xr_session_test
from nested import Nested
from xr_session_test import Game, check, off_by, running

BUILD = pathlib.Path("/w/build")
IPD = 0.063
PANE = 480, 540  # what Monado's window has for an eye, in its top left corner
TAN = math.tan(math.radians(42.5)), math.tan(math.radians(42.5)) * 0.035 / 0.0325  # half of what an eye sees
POINTS = {"on the glass": ((-0.2, 0.1, 0), (255, 255, 0)), "1 m behind": ((0, -0.1, -1), (0, 255, 255)),
          "20 m behind": ((2, 1.5, -20), (255, 0, 255)), "0.3 m in front": ((0.1, 0.15, 0.3), (255, 255, 255))}


class Head:
    """Monado's remote driver: the head's place, its yaw in degrees, and if given each eye's place and angles."""

    def __init__(self):
        self.sock = socket.create_connection(("127.0.0.1", 4242), 5)
        self.at = (0, 1.6, 0), 0

    def move(self, at, yaw=0, views=None):
        self.at = at, yaw
        half = math.radians(yaw) / 2
        data = struct.pack("<Q", int.from_bytes(b"mndrmt3\0", "little"))
        for i in range(2):
            fov, pose = views[i] if views else ((-0.7, 0.7, 0.7, -0.7), (0, 0, 0))
            data += struct.pack("<4f7fI", *fov, 0, 0, 0, 1, *pose, 0)
        data += struct.pack("<7f4B", 0, math.sin(half), 0, math.cos(half), *at, bool(views), 0, 0, 0)
        data += bytes(240)
        assert len(data) == 376
        self.sock.sendall(data)


def turn(yaw, v):
    s, c = math.sin(math.radians(yaw)), math.cos(math.radians(yaw))
    return np.array([c * v[0] + s * v[2], v[1], -s * v[0] + c * v[2]])


class Room(Nested):
    """The nested compositor with Monado in it, and where the screen has to be."""

    def __init__(self, hz=90, monado=None, **kw):
        super().__init__(xwayland=True, plugin=False, side_scale=1, scale=1, **kw)
        self.rate, self.monado_env = hz, monado or {}

    def __enter__(self):
        super().__enter__()
        self.control = self.logs / "control.txt"
        self.say("full")
        self.service()
        return self

    def service(self):
        (self.rt / "monado_comp_ipc").unlink(missing_ok=True)
        # Both GPUs visible: the service stays on the display's and tells games to use the other, as WiVRn is set up.
        split = {"VK_LOADER_DRIVERS_SELECT": "*radeon*,*nvidia*", "NODEVICE_SELECT": "1", "DISPLAY": self.display(), "XRT_COMPOSITOR_FORCE_GPU_INDEX": os.environ.get("XT_MONADO_GPU", "1"),
                 "XRT_COMPOSITOR_FORCE_CLIENT_GPU_INDEX": os.environ.get("XT_MONADO_CLIENT_GPU", "0")} if os.environ["XT_GPU"] == "both" else {}
        self.monado = self.spawn("monado", [BUILD / "src/xrt/targets/service/monado-service"], {
            "P_OVERRIDE_ACTIVE_CONFIG": "remote", "XRT_COMPOSITOR_FORCE_WAYLAND": "1", "XRT_NO_STDIN": "1",
            "XRT_COMPOSITOR_DEFAULT_FRAMERATE": str(self.rate), "XRT_COMPOSITOR_LOG": "info", **split, **self.monado_env})

        def up():
            try:
                return Head()
            except OSError:
                if self.monado.poll() is not None:
                    raise RuntimeError(f"Monado ended (log: {self.logs}/monado.log)")

        self.head = self.wait("Monado", up)
        self.head.move((0, 1.6, 0))

    def say(self, words):
        self.control.with_suffix(".new").write_text(words)
        self.control.with_suffix(".new").rename(self.control)

    def game(self, name, ready=running, **env):
        (self.logs / "xt.log").unlink(missing_ok=True)
        env = {"XT_SCENE": 1, "XT_W": 3840, "XT_H": 1080, "XT_FPS": 60, "XT_CONTROL": f"Z:{self.control}", **env}
        return Game(self, name, ready, runtime={"XR_RUNTIME_JSON": str(BUILD / "openxr_monado-dev.json")}, **env)

    def window(self):
        return next((c for c in self.query("clients") if "monado" in (c["title"] + c["class"]).lower()), None)

    def shot(self, name):
        """What the two eyes see."""
        w = self.wait("Monado's window", self.window)
        if not w["fullscreen"]:
            self.lua(f"hl.dispatch(hl.dsp.window.fullscreen({{ window = 'address:{w['address']}' }}))")
            time.sleep(1.5)
        self.ctl("dismissnotify")
        time.sleep(0.5)
        image = np.asarray(Image.open(self.grim(self.logs / f"{name}.png")).convert("RGB")).astype(int)
        return image[:PANE[1], : PANE[0]], image[:PANE[1], PANE[0] : 2 * PANE[0]]


def said(n, text):
    return sum(text in line for line in (n.logs / "xt.log").read_text(errors="replace").splitlines())


class Screen:
    """Where the screen has to stand after the head was at `seat`."""

    def __init__(self, seat, distance=2.0, height=0.0):
        self.yaw = seat[1]
        self.at = np.array(seat[0]) + turn(self.yaw, (0, height, -distance))
        self.up = height

    def expect(self, head, eye, point, drawn_for=None):
        """Where in its pane an eye sees the point, in a picture drawn for this head or an older one."""
        def eye_at(h):
            return np.array(h[0]) + turn(h[1], ((-IPD / 2, IPD / 2)[eye], 0, 0))
        # The mark is on the glass where the eye's line of sight crossed it. A raised screen shows the seat's view.
        e = turn(-self.yaw, eye_at(drawn_for or head) - self.at) + (0, self.up, 0)
        t = e[2] / (e[2] - point[2])
        v = turn(-head[1], self.at + turn(self.yaw, (e[0] + (point[0] - e[0]) * t, e[1] + (point[1] - e[1]) * t, 0)) - eye_at(head))
        return PANE[0] / 2 * (1 - v[0] / v[2] / TAN[0]), PANE[1] / 2 * (1 + v[1] / v[2] / TAN[1])


def marks(pane):
    found = {}
    for name, (_, color) in POINTS.items():
        on = np.abs(pane - color).max(axis=2) < 90
        y, x = np.nonzero(on)
        found[name] = (x.mean() + 0.5, y.mean() + 0.5) if len(x) else None
    return found


def errors(n, name, screen, drawn_for=None, skip=()):
    """Per point: how far from its place it is seen, the worse eye, in pixels (one is about 0.2 degrees)."""
    out = {}
    for eye, pane in enumerate(n.shot(name)):
        for point, at in marks(pane).items():
            want = screen.expect(n.head.at, eye, POINTS[point][0], drawn_for)
            if point not in skip:
                out[point] = max(out.get(point, 0), 99 if at is None else math.dist(at, want))
    return out


def waits(g, t):
    lines = g.since(t)
    check("the game never waited for the session", max(line["show_ms"] for line in lines) < 3,
          f"hand-over at most {max(line['show_ms'] for line in lines)} ms, worst frame {max(line['worst_ms'] for line in lines)} ms")


def show(e):
    return ", ".join(f"{k} {v:.1f}" for k, v in e.items()) + " px off"


def test_window():
    print("window: every point is seen where it is in the room, from wherever the head is")
    with Room() as n:
        g = n.game("window")
        screen = Screen(((0, 1.6, 0), 0))
        for how, at, yaw in (("sitting still", (0, 1.6, 0), 0), ("leaning right and forward", (0.3, 1.5, -0.4), 0),
                             ("leaning left, the head turned", (-0.35, 1.7, -0.1), 20)):
            n.head.move(at, yaw)
            time.sleep(0.8)
            for layout in ("full", "squeezed"):
                n.say(layout)
                time.sleep(0.3)
                e = errors(n, f"window-{layout}", screen)
                check(f"{how}, {layout}", max(e.values()) < 1.5, show(e))
        g.close()


def test_place():
    print("place: size, distance and height, live; recentred by the player and by the runtime")
    with Room() as n:
        g = n.game("place")
        n.say("full distance=1.5 width=1.2 height=0.3")
        time.sleep(1)
        e = errors(n, "place-moved", Screen(((0, 1.6, 0), 0), 1.5, 0.3))
        check("a smaller, nearer, raised screen", max(e.values()) < 1.5 and g.last()["session"]["screen"] == [1.2, 1.5], show(e))
        n.head.move((1, 1.2, 0.5), 60)
        time.sleep(0.5)
        n.say("full recentre=1")
        time.sleep(1)
        e = errors(n, "place-recentred", Screen(n.head.at))
        check("recentred by the player", max(e.values()) < 1.5 and said(n, "is placed again") == 1, show(e))
        n.head.move((-1, 1.5, 0), -30)
        time.sleep(0.5)
        print("       ", subprocess.run([str(BUILD / "src/xrt/targets/ctl/monado-ctl"), "-c"], env=n.env, capture_output=True, text=True, timeout=10).stdout.strip()[-200:])
        time.sleep(1.5)
        e = errors(n, "place-runtime", Screen(n.head.at))
        check("recentred by the runtime", max(e.values()) < 1.5 and said(n, "the runtime recentred") >= 1, show(e))
        check("one session through all of it", said(n, "session on") == 1)
        g.close()


def test_late():
    print("late: the game stops drawing, then the head moves 10 cm to the right: what an old picture looks like")
    for how in ("quad", "projection"):
        with Room() as n:
            words = "full" + (" projection" if how == "projection" else "")
            n.say(words)
            g = n.game(f"late-{how}")
            time.sleep(1)
            screen = Screen(((0, 1.6, 0), 0))
            e = errors(n, f"late-{how}-0", screen)
            if how == "quad":
                check("quad: right while the head is still", max(e.values()) < 1.5, show(e))
            n.say(words + " freeze")
            time.sleep(0.5)
            old = n.head.at
            n.head.move((0.1, 1.6, 0))
            time.sleep(0.5)
            e = errors(n, f"late-{how}-1", screen)
            print(f"        {how}, from where they should be: {show(e)}"
                  + (" (on the glass: wrong, the other eye's strip counts too; the picture has it 13 px off)" if how == "projection" else ""))
            if how == "quad":
                e = errors(n, f"late-{how}-1", screen, drawn_for=old)
                check("quad: the glass stays in the room, with the old picture on it", max(e.values()) < 1.5, show(e))
            g.close()


def test_switch():
    print("switch: 3D, flat, nothing: one session, and the game never waits")
    with Room() as n:
        g = n.game("switch")
        screen = Screen(((0, 1.6, 0), 0))
        t = g.last()["t"]
        for words in ("flat", "full", "blank", "squeezed", "flat", "full"):
            n.say(words)
            time.sleep(1.5)
            if words == "blank":
                check("blank: nothing is shown", not any(marks(p)["on the glass"] for p in n.shot("switch-blank")))
                continue
            if words == "flat":
                panes = [marks(p)["on the glass"] for p in n.shot("switch-flat")]
                want = [screen.expect(n.head.at, eye, POINTS["on the glass"][0]) for eye in (0, 1)]
                ok = all(p for p in panes) and max(math.dist(a, b) for a, b in zip(panes, want)) < 1.5
                check("flat: both eyes see one picture on the same screen", ok, str(panes))
                continue
            e = errors(n, f"switch-{words}", screen)
            check(f"{words}: right again", max(e.values()) < 1.5, show(e))
        check("one session", said(n, "session on") == 1)
        waits(g, t)
        g.close()


def test_resize():
    print("resize: the game changes its resolution again and again, idle and with a busy GPU: a new swapchain each time")
    for load in (0, int(os.environ.get("XT_LOAD", 900))):
        with Room() as n:
            g = n.game(f"resize-{load}", XT_LOAD=load, XT_FPS=0 if load else 60)
            t, screen, worst = g.last()["t"], Screen(((0, 1.6, 0), 0)), 0
            for i in range(12):
                n.say(f"full size={(0.5, 0.75, 1)[i % 3]}")
                n.wait("the new swapchain", lambda: said(n, "pictures, format") == i + 2, 10)
                if i > 8:
                    time.sleep(0.5)
                    worst = max(worst, *errors(n, f"resize-{load}-{i}", screen).values())
            line = g.last()
            check("right at every size, in one session", worst < 1.5 and said(n, "session on") == 1 and running(line) and not line["lost"],
                  f"load {load}: {said(n, 'pictures, format')} swapchains, {worst:.1f} px off")
            # not waits(): the game's thread makes the new shared pictures, a few ms
            most = max(line["show_ms"] for line in g.since(t))
            check("the game never waited for the session", most < 16, f"hand-over at most {most} ms")
            g.close()


def test_gone():
    print("gone: the runtime dies under the game, comes back, and is not there at first")
    with Room() as n:
        g = n.game("gone")
        t = g.last()["t"]
        n.end(n.monado)
        n.wait("the session to notice", lambda: g.last()["session"]["session"] == "waiting", 15)
        time.sleep(1)
        line = g.last()
        check("the game goes on without it", not line["lost"], f"{line['fps']} fps, {line['session']['why']}")
        n.service()
        n.wait("a new session", lambda: g.last()["session"]["session"] == "running" and g.last()["eyes"], 20)
        time.sleep(1)
        e = errors(n, "gone-back", Screen(((0, 1.6, 0), 0)))
        check("it is back, and right", max(e.values()) < 1.5, show(e))
        waits(g, t)
        g.close()
    with Room() as n:
        n.end(n.monado)
        g = n.game("late-start", lambda line: line["session"]["session"] in ("waiting", "failed"))
        time.sleep(1)
        line = g.last()
        print("       ", line["session"]["session"], line["session"]["why"])
        check("no service at launch: the game goes on", line["fps"] > 55, f"{line['fps']} fps")
        n.service()
        try:
            n.wait("a session", lambda: g.last()["session"]["session"] == "running", 15)
            print("        the service started later: the session starts then")
        except TimeoutError:
            print("        the service started later: nothing happens until the game is started again")
        g.close()


def panel_views(left, right, width, height):
    return [((math.atan((-width / 2 - e[0]) / e[2]), math.atan((width / 2 - e[0]) / e[2]), math.atan((height / 2 - e[1]) / e[2]),
              math.atan((-height / 2 - e[1]) / e[2])), e) for e in (left, right)]


def test_panel():
    print("panel: a 3D display that says only poses and angles (display=panel)")
    with Room() as n:
        n.say("full display=2")
        width, height = 1.3 * 16 / 9, 1.3  # a larger window further away, as DisplayXR presents it
        l, r = (0.1, 0.2, 2.1), (0.163, 0.2, 2.05)
        n.head.move((0, 0, 0), 0, panel_views(l, r, width, height))
        g = n.game("panel")
        time.sleep(1)
        line = g.last()
        check("its glass and the eyes follow from the views", off_by(line["eyes"], [*l, *r]) < 1e-3 and abs(line["width"] - width) < 1e-3,
              f"{off_by(line['eyes'], [*l, *r]) * 1000:.2f} mm off, glass {line['width']} m wide, nominal viewer at {line['session']['screen'][1]} m")
        n.head.move((0, 0, 0), 0, panel_views((0, 0, 2), (0, 0, 2), width, height))
        time.sleep(1)
        one = g.last()
        check("both eyes in one place is no viewer: the view stays", off_by(one["eyes"], [*l, *r]) < 1e-3 and one["eyes"][6] == 0, str(one["eyes"]))
        n.head.move((0, 0, 0), 0, panel_views(l, r, width, height))
        time.sleep(1.5)
        check("and follows again, in one session", off_by(g.last()["eyes"], [*l, *r]) < 1e-3 and said(n, "session on") == 1)
        check("flat pictures are taken too", (n.say("flat display=2"), time.sleep(1), running(g.last()))[2])
        g.close()


def test_pace():
    print("pace: the headset at 90 Hz, the game at its own rate, idle and with a busy GPU")
    for name, env in (("60 fps", {}), ("60 fps, no prediction", {"words": "full predict=0"}), ("45 fps", {"XT_FPS": 45}), ("uncapped", {"XT_FPS": 0}),
                      ("busy GPU, uncapped", {"XT_FPS": 0, "XT_LOAD": os.environ.get("XT_LOAD", 900)}),
                      ("half busy GPU, 60 fps", {"XT_LOAD": int(os.environ.get("XT_LOAD", 900)) // 2}),
                      ("busy GPU, no session", {"XT_FPS": 0, "XT_LOAD": os.environ.get("XT_LOAD", 900), "XT_SESSION": 0})):
        with Room() as n:
            n.say(env.pop("words", "full"))
            g = n.game("pace", (lambda line: line["t"] > 2) if "XT_SESSION" in env else running, **env)
            time.sleep(5)
            lines = g.since(g.last()["t"] - 3)
            a, b = lines[0], lines[-1]
            rate = lambda key: (b["session"][key] - a["session"][key]) / (b["t"] - a["t"])
            fps = sum(line["fps"] for line in lines) / len(lines)
            s = b["session"]
            print(f"        {name:24} game {fps:6.1f} fps, worst frame {max(line['worst_ms'] for line in lines):5.1f} ms, hand-over at most {max(line['show_ms'] for line in lines):.2f} ms; headset {rate('frames'):5.1f} frames/s, "
                  f"{rate('pictures'):5.1f} new pictures/s; eyes {s['age_ms']:.1f} ms old when seen, predicted {s['ahead_ms']:.1f} ms; xrWaitFrame {s['wait_ms']:.2f}, xrEndFrame {s['end_ms']:.2f} ms", flush=True)
            check(f"{name}: valid", not b["lost"])
            g.close()


def test_cycle():
    print("cycle: a new session every second in a running game; the game's device must survive")
    with Room() as n:
        g = n.game("cycle", lambda line: True, XT_FPS=0, XT_CYCLE=1, XT_SECONDS=float(os.environ.get("XT_SECONDS", 50)) + 20)
        end = time.monotonic() + float(os.environ.get("XT_SECONDS", 50))
        while time.monotonic() < end and not g.last().get("lost"):
            time.sleep(2)
        check("the game's device survived", not g.last().get("lost"), f"{said(n, 'session on')} sessions, worst frame {max(line['worst_ms'] for line in g.lines())} ms")
        g.close()


def test_pharos():
    print("pharos: the built d3d11.dll by its pharos.ini, which changes while the game runs")
    place = xr_session_test.WORK / "pharos"
    shutil.copytree(xr_session_test.REPO / "build/xt/pharos", place, dirs_exist_ok=True)

    def ini(stereo="sbs", output="sbs", more=""):
        (place / "pharos.ini").write_text(f"[head]\nmode=miniature\nviewer=openxr\n[stereo]\nmode={stereo}\noutput={output}\n[openxr]\n{more}\n")
        time.sleep(2.5)

    with Room() as n:
        log = n.logs / "pharos.log"
        log.unlink(missing_ok=True)
        ini()
        said = lambda text: [line for line in log.read_text(errors="replace").splitlines() if text in line]
        g = n.game("pharos", lambda line: line["t"] > 5, exe=place / "xr_session_test.exe", XT_SCENE=0, XT_W=1920, XT_H=1080, XT_PHAROS=1,
                   WINEDLLOVERRIDES="d3d11,d3dcompiler_47=n,b")
        check("Pharos started the session, the eyes side by side at full size", len(said("session on")) == 1 and any("3840x1080" in line for line in said("pictures, format")),
              " | ".join(line[14:] for line in said("openxr:")))

        def frame(pane):  # the lit part: width and height, and the middle
            y, x = np.nonzero(pane.max(axis=2) > 60)
            return (x.max() - x.min() + 1, y.max() - y.min() + 1, (x.max() + x.min() + 1) / 2) if len(x) else None
        want = (2 / 2 / (2 * TAN[0]) * PANE[0], 2 * 9 / 16 / 2 / (2 * TAN[1]) * PANE[1])
        fits = lambda f, w=want: f and abs(f[0] - w[0]) < 3 and abs(f[1] - w[1]) < 3
        f = [frame(p) for p in n.shot("pharos-3d")]
        check("the screen has the picture's shape", all(map(fits, f)), str(f))
        ini(stereo="off")
        f = [frame(p) for p in n.shot("pharos-flat")]
        check("[stereo] mode=off: flat, the same screen", all(map(fits, f)), str(f))
        ini(more="width=1\ndistance=2")
        f = [frame(p) for p in n.shot("pharos-small")]
        check("[openxr] width=1", all(fits(e, (want[0] / 2, want[1] / 2)) for e in f), str(f))
        n.head.move((0.5, 1.6, 0), 40)
        n.lua(f"hl.dispatch(hl.dsp.window.fullscreen({{ window = 'address:{n.window()['address']}' }}))")  # not any more
        n.lua("hl.dispatch(hl.dsp.focus({ window = 'title:^Mod sample' }))")
        time.sleep(1)
        keys = n.keyboard()
        time.sleep(1)
        for down in (1, 0):  # F8, held like a finger does
            keys._send(6, 1, struct.pack("<III", keys._ms(), 66, down))
            time.sleep(0.1)
        time.sleep(1.5)
        check("F8 puts the screen in front of the player", len(said("is placed again")) == 1, " | ".join(line[14:] for line in said("placed")))
        check("one session through all of it, and the game kept its rate", len(said("session on")) == 1 and g.last()["fps"] > 55, f"{g.last()['fps']} fps")
        g.close()


def test_launch():
    count = int(os.environ.get("XT_CASES", 20))
    print(f"launch: {count} launches, each with one session to its end; nothing may be lost or hang")
    with Room() as n:
        lost = shown = 0
        for i in range(count):
            g = n.game("launch", XT_FPS=0)
            time.sleep(1.5)
            lost += bool(g.last()["lost"])
            shown += running(g.last())
            g.close()
        check("every one ran and ended", lost == 0 and shown == count, f"{count} launches, {shown} with pictures at the end, {lost} lost devices")


if __name__ == "__main__":
    xr_session_test.main(globals(), ("window", "place", "late", "switch", "resize", "gone", "panel", "pace"))
