#!/usr/bin/env python3
"""Generate planar Main10 input or verify the downscaled P010 plateaus."""
import argparse
import struct
from pathlib import Path

FRAMES = 12
BASES = (336, 480, 640)


def level(frame, quadrant, component):
    return BASES[component] + (frame + quadrant) % 4


def generate(path):
    with path.open("wb") as output:
        for frame in range(FRAMES):
            for component in range(3):
                width, height = (320, 240) if component == 0 else (160, 120)
                for y in range(height):
                    quadrant = 2 * (y >= height // 2)
                    left = struct.pack("<H", level(frame, quadrant, component))
                    right = struct.pack("<H", level(frame, quadrant + 1, component))
                    output.write(left * (width // 2) + right * (width // 2))


def verify(path):
    data = path.read_bytes()
    width, height = 160, 120
    frame_samples = width * height * 3 // 2
    if len(data) != FRAMES * frame_samples * 2:
        raise SystemExit(f"{path}: unexpected output size {len(data)}")
    if any(word & 63 for (word,) in struct.iter_unpack("<H", data)):
        raise SystemExit(f"{path}: nonzero P010 padding bits")
    for frame in range(FRAMES):
        for component in range(3):
            for quadrant in range(4):
                if component == 0:
                    x = width * (1 + 2 * (quadrant % 2)) // 4
                    y = height * (1 + 2 * (quadrant // 2)) // 4
                    offset = y * width + x
                else:
                    x = width * (1 + 2 * (quadrant % 2)) // 8
                    y = height * (1 + 2 * (quadrant // 2)) // 8
                    offset = width * height + y * width + 2 * x + component - 1
                (word,) = struct.unpack_from("<H", data, 2 * (frame * frame_samples + offset))
                expected = level(frame, quadrant, component)
                if word >> 6 != expected:
                    raise SystemExit(f"frame {frame}, component {component}, quadrant {quadrant}: "
                                     f"expected {expected}, got {word >> 6}")
    print(f"{FRAMES} P010 frames preserve all luma and chroma precision steps")


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("mode", choices=("generate", "verify"))
parser.add_argument("path", type=Path)
args = parser.parse_args()
if args.mode == "generate":
    generate(args.path)
else:
    verify(args.path)
