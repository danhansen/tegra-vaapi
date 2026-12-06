#!/usr/bin/env python3
"""Replay the segmented fixtures against captured Xavier setup and entropy."""

import argparse
from pathlib import Path
import subprocess


SIZES = {"config.before": 256, "probabilities.before": 3744, "counts.after": 13264}


def capture(path):
    tables = {kind: [] for kind in SIZES}
    for line in path.read_text().splitlines():
        fields = line.split()
        kind = fields[4]
        if kind not in tables or (kind == "config.before" and "method=0x404" not in fields):
            continue
        payload = bytes.fromhex(line.split(" data ", 1)[1])
        if len(payload) != SIZES[kind]:
            raise ValueError(f"{path}: truncated {kind}")
        tables[kind].append(payload)
    if any(len(frames) != 12 for frames in tables.values()):
        raise ValueError(f"{path}: expected 12 complete submissions")
    return tables


def replay(probe, mode, counters, fixture, expected, output):
    with output.open("wb") as target:
        subprocess.run([probe, mode, counters, fixture], stdout=target, check=True)
    if output.read_bytes() != b"".join(expected):
        raise ValueError(f"{fixture}: {mode} replay differs from vendor")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("fixture_directory", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(mode=0o700)
    for depth in (8, 10):
        root = args.fixture_directory
        tables = capture(root / "capture" / f"vp9-{depth}.drm.log")
        flags = [tuple(setup[0x80:0x84]) for setup in tables["config.before"]]
        if flags != [(1, 1, 0, 0)] + [(1, 0, 0, 0)] * 5 + [(1, 1, 1, 0)] + [(1, 0, 0, 0)] * 5:
            raise ValueError(f"{depth}-bit fixture lacks the required segment-map transitions")
        counters = args.output / f"{depth}.vendor-counts"
        counters.write_bytes(b"".join(tables["counts.after"]))
        ivf = root / "inputs" / f"{depth}.ivf"
        for mode, kind in (("--setup", "config.before"), ("--counters", "probabilities.before")):
            expected = tables[kind]
            (args.output / f"{depth}.vendor-{kind}").write_bytes(b"".join(expected))
            replay(args.probe.resolve(), mode, counters, ivf, expected, args.output / f"{depth}.{kind}")
        print(f"{depth}-bit setup and entropy match all 12 segmented submissions")


if __name__ == "__main__":
    main()
