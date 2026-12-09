#!/usr/bin/env python3
"""Check a Gaslight or Lumière gameplay triplet. Use a textured scene visible in both eyes."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image


def read_rgb(path):
    with Image.open(path) as image:
        return np.array(image.convert("RGB"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="directory containing stereo-packed*.bmp")
    parser.add_argument("--swapped", action="store_true", help="the right eye occupies the first pane")
    parser.add_argument("--identical", action="store_true", help="require an exact zero-separation control")
    parser.add_argument("--world", type=int, nargs=4, metavar=("X0", "Y0", "X1", "Y1"),
                        help="known textured area of each native eye (default: middle half)")
    args = parser.parse_args()
    left, right, output = [read_rgb(args.directory / f"stereo-packed{suffix}.bmp")
                           for suffix in ("-left", "-right", "")]
    height, width = left.shape[:2]
    if right.shape != left.shape or output.shape[0] != height:
        parser.error("eye sizes or output height differ")
    panes = [right, left] if args.swapped else [left, right]
    if output.shape[1] == width * 2:
        layout = "sbs"
    elif output.shape[1] == width and width % 2 == 0:
        layout = "hsbs"
        panes = [(eye[:, 0::2].astype(np.uint16) + eye[:, 1::2]) // 2 for eye in panes]
    else:
        parser.error("output width does not match a full or half side-by-side pair")
    expected = np.concatenate(panes, axis=1).astype(np.int16)
    pack_error = int(np.max(np.abs(expected - output)))
    x0, y0, x1, y1 = args.world or (width // 4, height // 4, width * 3 // 4, height * 3 // 4)
    if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
        parser.error("world box must lie inside each native eye")
    contrast = []
    for eye in (left, right):
        patch = eye[y0:y1, x0:x1]
        # Measure spatial contrast within each channel. A solid coloured rectangle has zero.
        low, high = np.percentile(patch, (1, 99), axis=(0, 1))
        contrast.append(float(np.max(high - low)))
    identical = np.array_equal(left, right)
    passed = (pack_error <= (1 if layout == "hsbs" else 0)
              and min(contrast) >= 2 and bool(identical) == args.identical)
    print(json.dumps({"passed": passed, "layout": layout, "pack_max_error_dn": pack_error,
                      "world_contrast_p99_minus_p1_dn": contrast, "identical_eyes": bool(identical)}))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
