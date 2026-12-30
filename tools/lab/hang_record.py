"""What tools/lab/marker-look and tools/lab/half-check ask before they start Origins on a card: what hang-runs has recorded there about
the hang of 2026-12-28 (docs/HEAD_WINDOW.md), and the values of the profile it was found with."""
import hashlib, json, subprocess
from pathlib import Path

# hang-runs A with the constants fix, on rayblaster on 2026-12-28 from 07:28 to 07:50 (r4 to r11): 8 launches of 3 rounds, no Xid. It ran build
# 4a8177160fca, whose fix every build has that knows the log line below. Run A of the build before it hung and stays in A/.
clean, launches, fix = "A-fixed", 8, b"there an older one of its own"
build = "bc8f8d0cf353"  # v43-candidate at e036b37; only its own DLL is let through, another one is named with --build

# "Pharos G9 3D" on rayblaster (read 2026-12-28), where a plain package (scripts/package without --quiver) has other values or none
person = {"stereo.mode": "sbs", "stereo.output": "hsbs", "stereo.cursor": "depth", "upscaler.quality": "quality", "head.mode": "off", "fg.mode": "off",
          "world.lod_distance": "2", "world.npc_density": "40", "world.npc_units": "1", "cloth.mode": "render"}

def digest(mod): return hashlib.sha256((Path(mod) / "d3d11.dll").read_bytes()).hexdigest()[:12]
def refuses(gate, mod, wanted, *others):
    """Why nothing may start: "" when the recorded runs are clean, mod is the build that was meant, and nothing has hung since."""
    gate = Path(gate)
    for f in (gate / "HANG", *(Path(o) / "HANG" for o in others)):
        if f.exists(): return f"a hang, {f}: {f.read_text().strip()}"
    for f in gate.glob("[A-Z]*-*/hung"): return f"a build with the fix hung: {f}"
    results = [json.loads(f.read_text()).get("result") for f in (gate / clean).glob("r*/settings.json")]
    if results.count(0) < launches or any(results): return f"{gate / clean}: {results.count(0)} clean launches of {len(results)}, {launches} are recorded in docs/HEAD_WINDOW.md"
    if digest(mod) != wanted: return f"{mod} is build {digest(mod)}, not {wanted} (--build)"
    if fix not in (Path(mod) / "d3d11.dll").read_bytes(): return f"{mod} is a build without the fix"
    return ""
def replay(program="ACOrigins.exe"):  # Quiver's recording costs frame time: 5 to 7 % at 4K with both eyes (Quiver's measurement, r2840)
    said = []
    for d in Path("/proc").glob("[0-9]*"):
        try:
            if program.encode() not in (d / "cmdline").read_bytes().split(b"\0")[0]: continue
            env = dict(e.partition(b"=")[::2] for e in (d / "environ").read_bytes().split(b"\0"))
            where = env.get(b"QUIVER_REPLAY_CAPTURE_SOCKET", b"").decode()
            said.append(f"{d.name}: QUIVER_REPLAY_CAPTURE_SOCKET " + (f"set, {where} {'is there' if Path(where).exists() else 'is not there (seen from outside the instance)'}" if where else "not set") + (", QUIVER_STREAM_CAPTURE_SOCKET set" if env.get(b"QUIVER_STREAM_CAPTURE_SOCKET") else ""))
        except FileNotFoundError: pass
        except OSError as e: said.append(f"{d.name}: can't be read ({e.strerror})")
    ps = subprocess.run(["ps", "-eo", "pid,etime,args"], capture_output=True, text=True).stdout.splitlines()
    hosts = [l.strip()[:200] for l in ps if "quiver-stream-host" in l and "ps -eo" not in l and "/bash" not in l]
    return f"replay: {'; '.join(said) or program + ' not found'}. Recorders on this machine: {'; '.join(hosts) or 'none'}"
def machine():  # belongs beside every result
    ask = lambda *c: subprocess.run(c, capture_output=True, text=True).stdout.strip()
    return f"{ask('quiver', 'daemon', 'status').split(', commit')[0]}, up since {ask('uptime', '-s')}, driver {ask('modinfo', '-F', 'version', 'nvidia')}"
