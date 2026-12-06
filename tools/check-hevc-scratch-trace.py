#!/usr/bin/env python3
"""Compare HEVC scratch offsets and plane pitches from guarded DRM traces."""

from pathlib import Path
import struct
import sys


def setup(path):
    with Path(path).open() as trace:
        for line in trace:
            if " config.before " not in line or "method=0x404 " not in line or " data " not in line:
                continue
            data = line.split(" data ", 1)[1].strip()
            if data in ("unavailable", "no_completion"):
                continue
            return bytes.fromhex(data)
    raise ValueError(f"{path}: HEVC setup record missing")


def main(reference, candidate):
    fields = {
        "luma pitch": 0x44, "chroma pitch": 0x48, "motion slot": 0x4c,
        "SAO rows": 0x50, "BSD rows": 0x54, "filter above": 0xf0,
        "SAO above": 0xf4, "slice edge": 0x104,
    }
    baseline, trial = map(setup, (reference, candidate))
    for name, offset in fields.items():
        expected = struct.unpack_from("<I", baseline, offset)[0]
        actual = struct.unpack_from("<I", trial, offset)[0]
        if actual != expected:
            raise ValueError(f"{candidate}: {name} at {offset:#x}: expected {expected:#x}, got {actual:#x}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: check-hevc-scratch-trace.py NVIDIA_TRACE GUARDED_TRACE")
    main(*sys.argv[1:])
