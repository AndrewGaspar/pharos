"""Pack archived SDR pixels for the mono HDR fixture and verify its FP16 readback."""

import argparse
import json
from pathlib import Path
import struct

import numpy as np
from PIL import Image

from anvil11_hdr_curve_qa import highlight_gain

PAPER, PEAK = 203.0, 1000.0
LUMA = np.array([0.2126, 0.7152, 0.0722])


def bgra_bitmap(path):
    raw = path.read_bytes()
    offset, = struct.unpack_from("<I", raw, 10)
    w, h, planes, bits, compression = struct.unpack_from("<iiHHI", raw, 18)
    assert raw[:2] == b"BM" and planes == 1 and bits == 32 and compression == 0
    rows = np.frombuffer(raw, np.uint8, count=4 * w * abs(h), offset=offset).reshape(abs(h), w, 4)
    if h > 0:
        rows = rows[::-1]
    return rows[:, :, [2, 1, 0, 3]]


def decode(code):
    return np.where(code <= 0.04045, code / 12.92, ((code + 0.055) / 1.055) ** 2.4)


def to_sdr_codes(scrgb):
    linear = np.clip(scrgb * (80 / PAPER), 0, 1)
    encoded = np.where(linear <= 0.0031308, 12.92 * linear, 1.055 * linear ** (1 / 2.4) - 0.055)
    return np.rint(255 * encoded).astype(np.int16)


def pack(path, grade, hud, completed, movie, samples=None):
    h, w = grade.shape[:2]
    linear = np.ones((h, w, 4), dtype="<f2")
    samples = np.geomspace(0.005, 4096, w) if samples is None else samples
    linear[:, :, :3] = samples[None, :, None]
    with path.open("wb") as output:
        output.write(struct.pack("<II", w, h))
        output.write(linear.tobytes())
        for array in (grade, hud, completed, movie):
            assert array.shape == grade.shape and array.dtype == np.uint8
            output.write(array.tobytes())


def prepare(folder, archive, movie_path):
    stages = [
        bgra_bitmap(archive / f"title-probe-3-frame-{stage}.bmp")
        for stage in ("scene-before-ui", "ui-layer", "scene-after-ui")
    ]
    h, w = stages[0].shape[:2]
    with Image.open(movie_path) as source:
        # The recorded movie uses full SBS. Retain an exact crop of its left eye.
        assert source.width // 2 >= w and source.height >= h
        x, y = (source.width // 2 - w) // 2, (source.height - h) // 2
        movie = np.asarray(source.crop((x, y, x + w, y + h)).convert("RGBA"))
    pack(folder / "archived.bin", *stages, movie)
    white = np.full((4, 1024, 4), 255, np.uint8)
    pack(folder / "neutral.bin", white, np.zeros_like(white), white, white)
    white = np.full((1, 4, 4), 255, np.uint8)
    pack(folder / "nonfinite.bin", white, np.zeros_like(white), white, white,
         samples=np.array([np.nan, np.inf, -np.inf, 4.0]))


def verify_nonfinite(folder):
    tapped, world, fallback, movie, flat = np.fromfile(folder / "nonfinite.fp16", "<f2").reshape(5, 4, 4).astype(float)
    assert np.isnan(tapped[0, 0]) and np.isposinf(tapped[1, 0]) and np.isneginf(tapped[2, 0])
    nits = (world[:, :3] @ LUMA) * 80
    assert np.isfinite(nits).all() and nits.min() >= PAPER - 0.2
    assert nits[0] <= PAPER and nits[1] >= PEAK - 1 and nits[1] <= PEAK and nits[2] <= PAPER
    assert PAPER < nits[3] < PEAK / 2 and np.array_equal(fallback, movie) and np.array_equal(flat, movie)
    return {"input": ["NaN", "+Inf", "-Inf", "4.0"], "finite_output_nits": nits.tolist()}


def verify(folder, name):
    raw = (folder / f"{name}.bin").read_bytes()
    w, h = struct.unpack_from("<II", raw)
    ramp = np.frombuffer(raw, "<f2", offset=8, count=h * w * 4).reshape(h, w, 4)
    grade, hud, completed, movie = np.frombuffer(raw, np.uint8, offset=8 + ramp.nbytes).reshape(4, h, w, 4)
    tapped, world, fallback, video, flat = np.fromfile(folder / f"{name}.fp16", "<f2").reshape(5, h, w, 4).astype(float)
    # The fixture ran the guarded retail shader. Unity's fixed unit exposure and
    # zero bloom/vignette make the synthetic radiance its exact reference.
    np.testing.assert_array_equal(tapped, ramp)
    # With peak at paper white the world path is the native composite. With real headroom the shadows still are.
    flat_error = np.abs(to_sdr_codes(flat[:, :, :3]) - completed[:, :, :3].astype(np.int16))
    shadow = ramp[:, :, 0].astype(float) <= .1
    low_error = np.abs(to_sdr_codes(world[shadow, :3]) - completed[shadow, :3].astype(np.int16))
    fallback_error = np.abs(to_sdr_codes(fallback[:, :, :3]) - completed[:, :, :3].astype(np.int16))
    video_error = np.abs(to_sdr_codes(video[:, :, :3]) - movie[:, :, :3].astype(np.int16))
    assert flat_error.max() <= 1 and low_error.max() <= 1 and fallback_error.max() == 0 and video_error.max() == 0
    assert np.max(video[:, :, :3]) * 80 <= PAPER

    graded = grade[:, :, :3] / 255
    emission_code, alpha = hud[:, :, :3] / 255, hud[:, :, 3:4] / 255
    transmission = 1 - alpha
    graded_linear = decode(graded)
    shaded = decode(graded * transmission)
    transparency = np.divide(shaded, graded_linear, out=np.broadcast_to(transmission, graded.shape).copy(),
                             where=graded_linear > 1e-6)
    emission = decode(np.clip(graded * transmission + emission_code, 0, 1)) - shaded
    gain = highlight_gain(ramp[:, :, :3], PEAK / PAPER)
    expected = (graded_linear * gain * transparency + emission) * PAPER / 80
    gpu_bits = world[:, :, :3].astype("<f2").view("<u2").astype(np.int32)
    expected_bits = expected.astype("<f2").view("<u2").astype(np.int32)
    maximum_half_error = int(np.abs(gpu_bits - expected_bits).max())
    assert maximum_half_error <= 1
    nits = (world[:, :, :3] @ LUMA) * 80
    assert np.isfinite(nits).all() and np.max(nits) <= PEAK and np.max(nits) > PAPER
    clear = np.all(hud == 0, axis=2)
    additive = (alpha[:, :, 0] == 0) & np.any(emission_code != 0, axis=2)
    bright = clear & (nits > PAPER)
    expanded_color = world[bright, :3]
    stock_color = graded_linear[bright]
    color_error = np.max(np.abs(expanded_color / expanded_color.sum(axis=1, keepdims=True) -
                                stock_color / stock_color.sum(axis=1, keepdims=True)))
    assert color_error < 1e-3
    if name == "neutral":
        assert np.all(np.diff(nits, axis=1) >= 0) and nits.max() >= 995
    else:
        assert np.count_nonzero(additive) > 3000 and np.count_nonzero(nits[clear] > PAPER) > 1000
    return {
        "extent": [w, h],
        "exact_F16_tap_pixels": w * h,
        "peak_equals_paper_maximum_SDR_error_DN": int(flat_error.max()),
        "shadow_pixels": int(shadow.sum()),
        "shadow_maximum_SDR_error_DN": int(low_error.max()),
        "maximum_compose_error_FP16_ULP": maximum_half_error,
        "stale_grade_fallback_error_DN": int(fallback_error.max()),
        "movie_roundtrip_error_DN": int(video_error.max()),
        "zero_alpha_additive_HUD_pixels": int(additive.sum()),
        "clear_HUD_pixels_above_paper_white": int(np.count_nonzero(nits[clear] > PAPER)),
        "maximum_highlight_linear_chromaticity_error": float(color_error),
        "peak_world_nits": float(nits.max()),
        "peak_movie_channel_nits": float(np.max(video[:, :, :3]) * 80),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--movie", type=Path)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    if args.verify:
        result = {name: verify(args.folder, name) for name in ("neutral", "archived")}
        if (args.folder / "nonfinite.fp16").exists():
            result["nonfinite"] = verify_nonfinite(args.folder)
        result["source"] = "Synthetic radiance through the exact Unity tap, with archived r116 grade/HUD and r84 movie."
        report = json.dumps(result, indent=2) + "\n"
        (args.folder / "compose-receipt.json").write_text(report)
        print(report, end="")
    elif args.archive and args.movie:
        prepare(args.folder, args.archive, args.movie)
    else:
        parser.error("provide --archive and --movie to prepare, or --verify to score")


if __name__ == "__main__":
    main()
