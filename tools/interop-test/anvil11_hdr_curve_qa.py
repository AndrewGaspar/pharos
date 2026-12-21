"""Score the Anvil11 HDR highlight curve offline (docs/ANVIL11_HDR.md, "The highlight curve").

  table                      old and new curve on neutral light, with local log-log slope
  captures DUMP...           per-luminance medians on saved `hdr dump world-inputs` folders
  paths DUMP FP16 PAPER PEAK check the GPU readback of anvil11_hdr_compose_test --paths against this reference
  synthetic OUT DUMP...      SYNTHETIC: scale the captured light 2-4 stops up and regrade it through a fit
                             of the captured light -> grade response; writes old/new previews to OUT
  preview OUT DUMP...        old/new previews of the captures themselves

Dumps and previews contain game images: keep them in build/, never commit them.
"""

import argparse
from pathlib import Path
import struct

import numpy as np

PAPER, PEAK = 203.0, 1000.0
LUMA = np.array([0.2126, 0.7152, 0.0722])
SHOULDER_A, SHOULDER_B = 0.97709924, 1.46564889  # both retail tone maps: light / (A light + B)


def decode(code):
    return np.where(code <= 0.04045, code / 12.92, ((code + 0.055) / 1.055) ** 2.4)


def encode(light):
    return np.where(light <= 0.0031308, 12.92 * light, 1.055 * np.maximum(light, 1e-12) ** (1 / 2.4) - 0.055)


def highlight_gain(light, ratio):
    """CPU reference for highlightGain in src/ports/anvil11_hdr_curve.h."""
    light = np.asarray(light, float)
    light = np.where(np.isnan(light).any(-1, keepdims=True), 0, light).clip(0, 65504)
    luma = (light @ LUMA)[..., None]
    safe = np.maximum(luma, 1e-4)
    x = safe * np.maximum(light / safe, 1e-3) ** (safe**2 / (safe**2 + 4))
    gain = 1 + (ratio - 1) * x / (x + 2.5 * ratio) * x**2 / (x**2 + 1)
    return np.where(luma > 1e-4, gain, 1.0)


def old_gain(light, ratio):
    """The curve up to Gaslight dev.12 and Lumiere dev.10: a luminance knee at 4, half way at 16."""
    q = np.maximum(0, np.asarray(light, float).clip(0, 65504) @ LUMA - 4)[..., None] / 12
    return 1 + (ratio - 1) * q**2 / (1 + q**2)


CURVES = {"old": old_gain, "new": highlight_gain}


def read_dump(path):
    raw = Path(path).read_bytes()
    w, h, fmt = struct.unpack_from("<3I", raw)
    dtype, scale = {10: ("<f2", 1.0), 28: (np.uint8, 255.0)}[fmt]
    return np.frombuffer(raw, dtype, offset=12).reshape(h, w, 4)[..., :3].astype(float) / scale


def capture(folder):
    return np.maximum(read_dump(Path(folder) / "hdr-exposed.bin"), 0), read_dump(Path(folder) / "hdr-grade.bin")


def saturation(color):
    return 1 - color.min(-1) / np.maximum(color.max(-1), 1e-6)


# Syndicate's SDR grade luminance for near-neutral light: medians over eight saved Whitechapel captures
# (measured up to 17.7; 64 is where the retail shoulder reaches white).
RESPONSE_L = np.array([.0001, .011, .029, .059, .12, .194, .312, .496, .632, .787, .991, 1.265, 1.601, 2.016, 2.568,
                       3.252, 4.173, 5.231, 6.589, 8.288, 10.563, 13.34, 17.683, 64])
RESPONSE_Y = np.array([.00005, .006, .0131, .0255, .0576, .1006, .179, .297, .3823, .4616, .5468, .6341, .7178, .7841,
                       .8416, .8859, .9204, .9393, .956, .9647, .9747, .9816, .9865, 1])


def table(paper, peak):
    # Smooth the measured medians before differentiating them; the curve itself is evaluated exactly.
    grid = np.linspace(np.log(.004), np.log(256), 1200)
    smooth = np.interp(grid, np.log(RESPONSE_L), np.log(RESPONSE_Y))
    kernel = np.exp(-0.5 * (np.arange(-150, 151) * (grid[1] - grid[0]) / .25) ** 2)
    padded = np.concatenate([smooth[0] + (np.arange(-150, 0)) * (smooth[1] - smooth[0]), smooth, np.full(150, smooth[-1])])
    smooth = np.convolve(padded, kernel / kernel.sum(), "valid")
    light = np.exp(grid)[:, None].repeat(3, 1)
    out = {"SDR": np.exp(smooth) * paper}
    out |= {k: np.exp(smooth) * paper * f(light, peak / paper)[:, 0] for k, f in CURVES.items()}
    print(f"neutral light, paper {paper:g}, peak {peak:g}; nits (local log-log slope)")
    print("    L " + "".join(f"{k:>17}" for k in out))
    for l in (.01, .02, .05, .1, .2, .35, .5, .75, 1, 1.5, 2, 3, 4, 5.5, 8, 11, 16, 23, 32, 45, 64):
        i = np.argmin(abs(grid - np.log(l)))
        print(f"{l:6.2f}" + "".join(f"{y[i]:9.1f} ({np.gradient(np.log(y), grid)[i]:5.2f})" for y in out.values()))
    for name, y in out.items():
        slope = np.gradient(np.log(y), grid)
        bright = (grid > np.log(.5)) & (grid < np.log(200))
        rise = (slope[bright] - np.minimum.accumulate(slope[bright])).max()
        print(f"{name}: monotone={bool((np.diff(y) >= -1e-9).all())}, largest slope rebound above L 0.5 = {rise:.3f}")


BINS = [(.01, .03), (.05, .1), (.18, .25), (.5, .6), (.9, 1.1), (1.5, 2), (2.5, 3), (3.5, 4), (5, 6), (8, 10), (14, 18),
        (25, 64)]


def captures(folders, paper, peak):
    for folder in folders:
        light, grade = capture(folder)
        luma, linear = light @ LUMA, decode(grade)
        world = {k: linear * f(light, peak / paper) for k, f in CURVES.items()}
        assert all(np.isfinite(v).all() and v.min() >= 0 and v.max() <= peak / paper * 1.0001 for v in world.values())
        print(f"\n{folder} {light.shape[1]}x{light.shape[0]}, light max {luma.max():.1f}, above 4: {100*(luma > 4).mean():.2f}%")
        print("      L          pixels |  SDR nits    old    new | sat: light   SDR   old   new")
        for lo, hi in BINS:
            m = (luma >= lo) & (luma < hi)
            if m.sum() < 100:
                continue
            nits = [np.median(c[m] @ LUMA) * paper for c in (linear, world["old"], world["new"])]
            sat = [np.median(saturation(c[m])) for c in (light, linear, world["old"], world["new"])]
            print(f"{lo:5.2f}-{hi:5.2f} {m.sum():10d} | " + " ".join(f"{n:8.1f}" for n in nits) + " |    "
                  + " ".join(f"{s:5.2f}" for s in sat))
        for k, v in world.items():
            y = v @ LUMA * paper
            print(f"  {k}: frame mean {y.mean():.1f} nits, 99% {np.percentile(y, 99):.0f}, max {y.max():.0f}")


class Regrade:
    """The LUT after the retail shoulder, fitted from captures: a per-channel curve plus a coarse residual."""

    N = 13

    def __init__(self, folders):
        code, grade = [], []
        for folder in folders:
            light, g = capture(folder)
            code.append(self.shoulder(light).reshape(-1, 3))
            grade.append(g.reshape(-1, 3))
        code, grade = np.concatenate(code), np.concatenate(grade)
        self.knots = np.linspace(0, 1, 65)
        near = code.min(1) > .85 * code.max(1)
        self.curves = []
        for c in range(3):
            at = np.rint(code[near, c] * 64).astype(int)
            known = [(k, np.median(grade[near, c][at == k])) for k in range(65) if (at == k).sum() > 60]
            x, y = np.array([k / 64 for k, _ in known]), np.array([v for _, v in known])
            keep = (x > 0) & (x < 1)
            self.curves.append(np.interp(self.knots, np.r_[0, x[keep], 1], np.r_[0, y[keep], 1]))
        cell = np.rint(code * (self.N - 1)).astype(int) @ [self.N**2, self.N, 1]
        count = np.bincount(cell, minlength=self.N**3)
        rest = grade - self.separable(code)
        self.rest = np.stack([np.bincount(cell, rest[:, c], self.N**3) / (count + 50) for c in range(3)], -1)
        error = self(np.concatenate([capture(f)[0].reshape(-1, 3)[::7] for f in folders])) - \
            np.concatenate([capture(f)[1].reshape(-1, 3)[::7] for f in folders])
        self.rms = float(np.sqrt((error**2).mean()) * 255)

    @staticmethod
    def shoulder(light):
        return np.minimum(light / (SHOULDER_A * light + SHOULDER_B), 1) ** (1 / 2.2)

    def separable(self, code):
        return np.stack([np.interp(code[..., c], self.knots, self.curves[c]) for c in range(3)], -1)

    def __call__(self, light):
        code = self.shoulder(light)
        at = np.minimum(code * (self.N - 1), self.N - 1.0001)
        low, f, rest = at.astype(int), at % 1, 0
        for corner in range(8):
            bit = np.array([corner >> 2 & 1, corner >> 1 & 1, corner & 1])
            weight = np.prod(np.where(bit, f, 1 - f), -1, keepdims=True)
            rest = rest + weight * self.rest[(low + bit) @ [self.N**2, self.N, 1]]
        return np.rint((self.separable(code) + rest).clip(0, 1) * 255) / 255


def sdr_view(world, ratio):
    """One fixed operator for every image: per-channel extended Reinhard, half exposure, peak at white."""
    x, top = world * .5, ratio * .5
    return encode((x * (1 + x / top**2) / (1 + x) * 1.25).clip(0, 1))


def nits_view(world, paper):
    """False colour: grey up to paper white, then yellow > 203, orange > 400, red > 600, magenta > 800."""
    y = world @ LUMA * paper
    out = np.repeat((y / 203 * .62).clip(0, .62)[..., None], 3, -1)
    for level, color in ((203, (1, .87, 0)), (400, (1, .5, 0)), (600, (1, 0, 0)), (800, (1, 0, 1))):
        out[y > level] = color
    return out


def sheet(path, light, grade, paper, peak, width=960):
    from PIL import Image
    ratio, linear = peak / paper, decode(grade)
    rows = [linear] + [linear * f(light, ratio) for f in CURVES.values()]
    height = round(width * light.shape[0] / light.shape[1])
    out = Image.new("RGB", (2 * width, 3 * height))
    for i, world in enumerate(rows):
        for j, view in enumerate((sdr_view(world, ratio), nits_view(world, paper))):
            image = Image.fromarray((view * 255).astype(np.uint8)).resize((width, height))
            out.paste(image, (j * width, i * height))
    out.save(path)
    print(f"{path}: rows SDR, old, new; left tone-mapped identically, right nits")


def synthetic(out, folders, paper, peak):
    fit = Regrade(folders)
    print(f"SYNTHETIC regrade fit from {len(folders)} capture(s): {fit.rms:.2f} code values RMS on the captures")
    light, _ = capture(folders[0])
    for stops in (2, 3, 4):
        scaled = light * 2.0**stops
        grade = fit(scaled)
        luma = scaled @ LUMA
        print(f"\nSYNTHETIC +{stops} stops: light median {np.median(luma):.2f}, above 4: {100*(luma > 4).mean():.1f}%")
        for k, f in CURVES.items():
            y = decode(grade) * f(scaled, peak / paper)
            assert np.isfinite(y).all() and y.min() >= 0
            n, sat = y @ LUMA * paper, saturation(y)
            band = (luma > 4) & (luma < 16)
            local = np.log(np.maximum(n, 1e-3))[band].std() / np.log(luma[band]).std()
            print(f"  {k}: mean {n.mean():.0f} nits, 50/90/99% {np.percentile(n, [50, 90, 99]).round(0)}, above 80% of "
                  f"peak {100*(n > .8*peak).mean():.1f}%; L 4-16: contrast {local:.2f} of the light's, saturation "
                  f"{np.median(sat[band]):.2f} (light {np.median(saturation(scaled[band])):.2f})")
        sheet(out / f"synthetic-plus{stops}.png", scaled, grade, paper, peak)


def paths(folder, readback, paper, peak):
    light, grade = read_dump(Path(folder) / "hdr-exposed.bin"), read_dump(Path(folder) / "hdr-grade.bin")
    h, w = grade.shape[:2]
    names = ("mono", "alias", "flat", "stock", "sr", "fg")
    images = np.fromfile(readback, "<f2").reshape(len(names), h, w, 4)[..., :3].astype(float)
    got = {k: v * 80 for k, v in zip(names, images)}
    assert np.isfinite(images).all() and images.min() >= 0
    linear, clear = decode(grade), slice(h // 4, None)
    expected = (linear * highlight_gain(light, peak / paper) * paper)[clear]
    result = {}
    for name in ("mono", "sr", "fg"):
        result[f"{name} world vs CPU, max relative error"] = float((abs(got[name][clear] - expected) / np.maximum(expected, 1)).max())
    # The alias pass filters horizontally by the native UV, so its rounding lets in a little of a neighbour.
    error = np.maximum(0, abs(got["alias"][clear] - expected) - 4e-3 * np.maximum(expected, 1))
    padded = np.pad(expected, ((0, 0), (1, 1), (0, 0)), "edge")
    step = np.maximum(abs(padded[:, 2:] - expected), abs(padded[:, :-2] - expected))
    result["alias world vs CPU, largest neighbour weight"] = float((error / np.maximum(step, 1)).max())
    result["mono vs SR vs FG with half-covered HUD, max nits"] = float(max(
        abs(got["mono"][h // 8:h // 4] - got[k][h // 8:h // 4]).max() for k in ("sr", "fg")))
    result["peak = paper vs the stock image, max nits"] = float(abs(got["flat"][clear] - got["stock"][clear]).max())
    result["opaque white HUD nits"] = [float(got[k][:h // 8].min()) for k in ("mono", "alias", "sr", "fg")] + \
        [float(got[k][:h // 8].max()) for k in ("mono", "alias", "sr", "fg")]
    result["world max nits"] = float((got["mono"] @ LUMA).max())
    for key, value in result.items():
        print(f"{key}: {value}")
    for name in ("mono", "sr", "fg"):
        assert result[f"{name} world vs CPU, max relative error"] < 4e-3, name
    assert result["alias world vs CPU, largest neighbour weight"] < .02
    assert result["peak = paper vs the stock image, max nits"] <= .13
    assert all(abs(v - paper) < .13 for v in result["opaque white HUD nits"])
    assert got["mono"].max() <= peak + .3


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=("table", "captures", "paths", "synthetic", "preview"))
    parser.add_argument("args", nargs="*")
    parser.add_argument("--paper", type=float, default=PAPER)
    parser.add_argument("--peak", type=float, default=PEAK)
    o = parser.parse_args()
    if o.mode == "table":
        table(o.paper, o.peak)
    elif o.mode == "captures":
        captures(o.args, o.paper, o.peak)
    elif o.mode == "paths":
        folder, readback, paper, peak = o.args
        paths(folder, readback, float(paper), float(peak))
    else:
        out = Path(o.args[0])
        out.mkdir(parents=True, exist_ok=True)
        if o.mode == "synthetic":
            synthetic(out, o.args[1:], o.paper, o.peak)
        else:
            for folder in o.args[1:]:
                name = "-".join(Path(folder).parts[-2:])
                sheet(out / f"{name}.png", *capture(folder), o.paper, o.peak)


if __name__ == "__main__":
    main()
