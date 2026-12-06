#!/usr/bin/env python3
"""Check a twelve-frame NV12 MPEG fixture against software decoding."""

import argparse
import json
from pathlib import Path


def compare(actual, expected, width, height, field_pictures=False, mpeg4=False):
    if width <= 0 or height <= 0 or width % 2 or height % 2:
        raise ValueError("expected even positive NV12 dimensions")
    sizes = {"luma": width * height, "chroma": width * height // 2}
    results = {name: {"max": 0, "worst_frame_mean": 0.0} for name in sizes}
    with actual.open("rb") as hardware, expected.open("rb") as software:
        for _ in range(12):
            for name, count in sizes.items():
                left, right = hardware.read(count), software.read(count)
                if len(left) != count or len(right) != count:
                    raise ValueError("expected 12 complete NV12 pictures in both files")
                diffs = [abs(a - b) for a, b in zip(left, right)]
                results[name]["max"] = max(results[name]["max"], max(diffs))
                results[name]["worst_frame_mean"] = max(results[name]["worst_frame_mean"], sum(diffs) / count)
        if hardware.read(1) or software.read(1):
            raise ValueError("unexpected additional decoded bytes")
    # The previous independent Xavier survey observed a peak error of
    # six samples. Also bound per-picture mean error to detect shifts
    # and resampling even when individual sample errors are small.
    # Separate fields have slightly higher mean differences on this
    # encoder's I/P and P/P pairs. Keep the frame-picture threshold unchanged.
    mean_limit = 0.25 if mpeg4 else 0.075 if field_pictures else 0.05
    if any(row["max"] > 6 or row["worst_frame_mean"] > mean_limit for row in results.values()):
        raise ValueError(f"decoded pixels deviate from the software oracle: {results}")
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hardware", type=Path)
    parser.add_argument("software", type=Path)
    parser.add_argument("size")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--field-pictures", action="store_true")
    modes.add_argument("--mpeg4", action="store_true")
    args = parser.parse_args()
    try:
        width, height = map(int, args.size.split("x"))
        print(json.dumps(compare(args.hardware, args.software, width, height, args.field_pictures, args.mpeg4), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f"MPEG pixel check failed: {error}\n")


if __name__ == "__main__":
    main()
