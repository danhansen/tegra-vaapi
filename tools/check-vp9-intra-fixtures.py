#!/usr/bin/env python3
"""Check software pixels and Tegra setup for the VP9 intra-only fixtures."""

import argparse
import os
from pathlib import Path
import struct
import subprocess


def software(path, decoder, pixel_format, environment):
    return subprocess.run(
        ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-c:v", decoder, "-i", path, "-map", "0:v:0",
         "-c:v", "rawvideo", "-threads:v", "1", "-vf", "settb=1/24,setpts=N", "-fps_mode", "passthrough",
         "-pix_fmt", pixel_format, "-f", "rawvideo", "-"],
        check=True, stdout=subprocess.PIPE, env=environment,
    ).stdout


def probe_output(probe, *args):
    return subprocess.run([probe, *args], check=True, capture_output=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("fixture_directory", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(mode=0o700)
    (args.output / "tmp").mkdir(mode=0o700)
    environment = {**os.environ, "TMPDIR": str(args.output.resolve() / "tmp")}
    counters = args.output / "unused-counters"
    counters.write_bytes(bytes(13264 * 2))
    probe = args.probe.resolve()
    for depth, format_ in ((8, "nv12"), (10, "p010le")):
        root = args.fixture_directory
        keys = root / f"{depth}.keys.ivf"
        pixels = software(keys, "vp9", format_, environment)
        frame_size = 320 * 240 * 3 // 2 * (1 if depth == 8 else 2)
        if len(pixels) != 2 * frame_size or pixels[:frame_size] == pixels[frame_size:]:
            raise ValueError("the seed key pictures must be distinct")
        expected = pixels[:frame_size] + pixels
        (args.output / f"{depth}.expected").write_bytes(expected)
        defaults = probe_output(probe, keys)
        for mode in (0, 1, 2, 3, "resilient"):
            packetized = root / f"{depth}.{mode}.ivf"
            split = root / f"{depth}.{mode}.split.ivf"
            for path, decoder, variant in ((packetized, "vp9", "bundled"),
                                           (split, "vp9", "split"), (split, "libvpx-vp9", "split")):
                result = software(path, decoder, format_, environment)
                (args.output / f"{depth}.{mode}.{variant}.{decoder}").write_bytes(result)
                if result != expected:
                    raise ValueError(f"{path}: {decoder} pixels differ")
            entropy = probe_output(probe, packetized)
            (args.output / f"{depth}.{mode}.probabilities").write_bytes(entropy)
            if entropy != defaults:
                raise ValueError(f"{packetized}: different probability tables from the seed picture data")
            setup = probe_output(probe, "--setup", counters, packetized)
            (args.output / f"{depth}.{mode}.setup").write_bytes(setup)
            if len(setup) != 512 or setup[0x68] != 1 or setup[256 + 0x68] != (0x3A if mode == "resilient" else 0x32):
                raise ValueError(f"{packetized}: incorrect firmware picture flags")
            if any(setup[256 + 0x48:256 + 0x60]):
                raise ValueError(f"{packetized}: intra-only setup declares inter references")
            for offset in (0, 256):
                if (struct.unpack_from("<HH", setup, offset + 0x60) != (320, 240) or
                        setup[offset + 0xF0] != depth * 2 or setup[offset + 0x76] != 1):
                    raise ValueError(f"{packetized}: incorrect firmware picture geometry")
            print(f"{depth}-bit reset {mode}: three software presentations, two coded-picture setups")


if __name__ == "__main__":
    main()
