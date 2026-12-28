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
def machine():  # belongs beside every result
    ask = lambda *c: subprocess.run(c, capture_output=True, text=True).stdout.strip()
    return f"{ask('quiver', 'daemon', 'status').split(', commit')[0]}, up since {ask('uptime', '-s')}, driver {ask('modinfo', '-F', 'version', 'nvidia')}"
