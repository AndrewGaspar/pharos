#!/usr/bin/env python3
"""Monado with a scripted headset for a game in another container, its socket in /xr. Started by xr_session_test.sh with
XT_LAB, used by tools/lab/openxr. XT_FULL_PREVIEW needs a Monado whose Wayland window doesn't halve the headset's size.

Commands come as the file /xr/cmd, each answer goes to /xr/answer:
    at X Y Z [YAW] | shot NAME | recenter | stop | start | quit
"""
import os
import pathlib
import subprocess
import time
import traceback

from PIL import Image

import xr_monado_test as monado

XR = pathlib.Path("/xr")
PANE = 960, 1080


class Host(monado.Room):
    def service(self):
        (XR / "monado_comp_ipc").unlink(missing_ok=True)
        own = self.env
        self.env = {**own, "XDG_RUNTIME_DIR": str(XR), "WAYLAND_DISPLAY": str(self.rt / own["WAYLAND_DISPLAY"]), "XT_FULL_PREVIEW": "1"}
        try:
            super().service()
        finally:
            self.env = own

    def shot(self, name):
        w = self.wait("Monado's window", self.window)
        if not w["fullscreen"]:
            self.lua(f"hl.dispatch(hl.dsp.window.fullscreen({{ window = 'address:{w['address']}' }}))")
            time.sleep(1.5)
        self.ctl("dismissnotify")
        time.sleep(0.4)
        path = self.logs / f"{name}.png"
        Image.open(self.grim(self.logs / "whole.png")).convert("RGB").crop((0, 0, 2 * PANE[0], PANE[1])).save(path)
        return str(path)

    def answer(self, words):
        if words[0] == "at":
            v = [float(w) for w in words[1:]]
            self.head.move(tuple(v[:3]), *v[3:])
        elif words[0] == "shot":
            return self.shot(words[1])
        elif words[0] == "recenter":
            ctl = monado.BUILD / "src/xrt/targets/ctl/monado-ctl"
            return subprocess.run([str(ctl), "-c"], env={**self.env, "XDG_RUNTIME_DIR": str(XR)}, capture_output=True, text=True, timeout=10).stdout.strip()[-200:]
        elif words[0] == "stop":
            self.end(self.monado)
        elif words[0] == "start":
            self.service()
        return "ok"


with Host() as host:
    (XR / "ready").write_text("ready")
    words = [""]
    while words[0] != "quit":
        if not (XR / "cmd").exists():
            time.sleep(0.05)
            continue
        words = (XR / "cmd").read_text().split()
        (XR / "cmd").unlink()
        try:
            out = host.answer(words)
        except Exception:
            out = "FAILED " + traceback.format_exc()
        (XR / "answer.new").write_text(out + "\n")
        (XR / "answer.new").rename(XR / "answer")
