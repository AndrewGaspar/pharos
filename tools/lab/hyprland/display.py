#!/usr/bin/env python3
"""A stand-in for HypXRland's socket with one window on one display, for tools/lab/eyes-test.

display.py FOLDER RUN [silent]: listens at FOLDER/hypr/test/.socket.sock. RUN/xid is the X window; RUN/sternlight.ini may hold `display=`:
sbs (the default), mono, or unsplit (a 3D display that doesn't split the window). Ends when it is terminated.
With `silent` it takes each call, notes it in RUN/asked and never answers.
"""
import json
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

folder, run = Path(sys.argv[1]), Path(sys.argv[2])
place = folder / "hypr/test"
place.mkdir(parents=True)
tagged = False


def display():
    try:
        found = re.findall(r"^display=(\w+)", (run / "sternlight.ini").read_text(errors="replace"), re.M)
    except FileNotFoundError:  # the run hasn't begun
        found = []
    return found[-1] if found else "sbs"


def answer(request):
    global tagged
    if request.startswith("dispatch "):
        tag = re.search(r'tag = "([+-])stereo-hsbs"', request)
        if not tag:
            return "Invalid dispatcher"
        tagged = tag[1] == "+"
        return "ok"
    now = display()
    if request == "j/monitors":
        return json.dumps([dict(id=1, name="TEST-1", description="a display", width=640, height=360, refreshRate=60.0, x=0, y=0, scale=1.0,
                                stereo="mono" if now == "mono" else "sbs")])
    if not (run / "xid").exists() or not (run / "xid").read_text():
        return "[]"
    title = subprocess.run(["xprop", "-id", hex(int((run / "xid").read_text())), "_NET_WM_NAME"], capture_output=True, text=True).stdout.split('"', 1)[-1].rstrip().rstrip('"')
    split = tagged and now == "sbs"
    return json.dumps([dict(address="0x123", mapped=True, title=title, pid=1144, monitor=1, xwayland=True, at=[0, 0], size=[640, 360],
                            tags=["stereo-hsbs"] if tagged else [], stereo="hsbs" if split else "off")])


with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
    server.bind(str(place / ".socket.sock"))
    server.listen()
    while True:
        client, _ = server.accept()
        if "silent" in sys.argv[3:]:
            with (run / "asked").open("a") as calls:
                calls.write("x")
            time.sleep(4)
            client.close()
            continue
        with client:
            client.sendall(answer(client.recv(4096).decode()).encode())
