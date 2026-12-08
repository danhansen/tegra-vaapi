#!/usr/bin/env python3
"""Prepare and verify the full Apple MV-HEVC sequence without writing raw frames."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess


def checksums(path):
    lines = path.read_text().splitlines()
    if "#tb 0: 1/30000" not in lines or "#hash: SHA256" not in lines:
        raise ValueError(f"{path}: unexpected framehash time base or digest")
    hashes = {}
    for line in lines:
        if line.startswith("#"):
            continue
        _, _, timestamp, _, length, digest = (value.strip() for value in line.split(","))
        pts = int(timestamp)
        if pts in hashes or int(length) != 4915200:
            raise ValueError(f"{path}: repeated PTS or unexpected P010 size")
        hashes[pts] = digest
    return hashes


def split_packet(data):
    pos = 0
    slices = []
    while pos < len(data):
        length, = struct.unpack_from(">I", data, pos)
        pos += 4
        nal = data[pos:pos + length]
        pos += length
        if length < 2 or len(nal) != length:
            raise ValueError("invalid length-prefixed HEVC NAL")
        kind = (nal[0] >> 1) & 63
        layer = ((nal[0] & 1) << 5) | (nal[1] >> 3)
        if kind < 32:
            if layer != len(slices):
                raise ValueError("expected just one VCL unit per layer, base first")
            slices.append((kind, b"\x00\x00\x00\x01" + nal))
    if len(slices) != 2:
        raise ValueError("expected two VCL units")
    return slices


def prepare(args):
    metadata = json.loads((args.software / "packets.json").read_text())
    packets = metadata["packets"]
    oracle = json.loads(args.oracle.read_text())
    refs = [checksums(args.software / f"eye-{eye}.framehash") for eye in range(2)]
    pts = {packet["pts"] for packet in packets}
    if len(packets) != 124 or len(oracle) != 248 or len(pts) != 124 or any(r.keys() != pts for r in refs):
        raise ValueError("the recorded packets, decoded picture oracle and software PTS do not agree")

    args.output.mkdir(mode=0o700)
    for name in ("base.hevc", "dependent.hevc", "scaling.bin"):
        shutil.copyfile(args.initial / name, args.output / name)

    plan = []
    expected = []
    with args.clip.open("rb") as clip:
        for index, packet in enumerate(packets):
            clip.seek(int(packet["pos"]))
            size = int(packet["size"])
            if not 0 < size < 16 * 1024 * 1024:
                raise ValueError("unsupported compressed packet size")
            payload = clip.read(size)
            if len(payload) != size:
                raise ValueError("truncated MOV sample")
            for layer, (nal, bytes_) in enumerate(split_packet(payload)):
                number = 2 * index + layer
                row = oracle[number]
                info = row["info"]
                if info["layer"] != layer or info["nal"] != nal or packet["pts"] != info["poc"] * 1001:
                    raise ValueError(f"unexpected packet identity for picture {number}")
                if index == 0:
                    name = ("base", "dependent")[layer]
                    qualified = (args.initial / f"{name}.hevc").read_bytes()
                    if qualified not in (bytes_, bytes_ + b"\0"):
                        raise ValueError("first access unit disagrees with the qualified fixture")
                    # Reproduce the initial stock VA job's Annex B padding.
                    bytes_ = qualified
                temporal = [ref["picture"] + 1 for kind, entries in row["sets"].items()
                            if not kind.startswith("inter-layer") for ref in entries]
                fields = (number + 1, info["poc"], nal, len(temporal), *temporal)
                plan.append(" ".join(map(str, fields)))
                expected.append({"id": number + 1, "layer": layer, "poc": info["poc"], "pts": packet["pts"],
                                 "sha256": refs[layer][packet["pts"]]})
                (args.output / f"{number + 1}.hevc").write_bytes(bytes_)
    (args.output / "pictures.tsv").write_text("\n".join(plan) + "\n")
    (args.output / "expected.json").write_text(json.dumps(expected, indent=2) + "\n")
    print(f"Prepared {len(expected)} pictures in coded order, with per-eye references keyed by PTS")


def verify(args):
    expected = json.loads((args.fixture / "expected.json").read_text())[:2 * args.pairs]
    size = 4915200
    args.output.mkdir(mode=0o700)
    command = [str(args.probe), args.node, str(args.fixture), str(args.pairs)]
    (args.output / "command.json").write_text(json.dumps(command, indent=2))
    with (args.output / "probe.log").open("wb") as log, (args.output / "matched.tsv").open("w") as matched:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log) as worker:
            try:
                for row in expected:
                    header = worker.stdout.readline().decode().split()
                    if header != ["FRAME", str(row["id"]), str(row["poc"]), str(size)]:
                        raise ValueError(f"unexpected probe output after {row['id'] - 1} verified pictures: {header}")
                    pixels = worker.stdout.read(size)
                    digest = hashlib.sha256(pixels).hexdigest()
                    if len(pixels) != size or digest != row["sha256"]:
                        raise ValueError(f"picture {row['id']} layer {row['layer']} POC {row['poc']}: P010 mismatch ({digest})")
                    print(row["id"], row["layer"], row["poc"], row["pts"], digest, sep="\t", file=matched, flush=True)
                    worker.stdin.write(b"OK\n")
                    worker.stdin.flush()
                worker.stdin.close()
                if worker.wait(timeout=5) or worker.stdout.read():
                    raise ValueError("probe did not exit cleanly after the requested pictures")
            finally:
                if worker.poll() is None:
                    worker.stdin.close()
                    worker.wait(timeout=5)
    print(f"{len(expected)} P010 frames match software in coded order")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(required=True)
    builder = modes.add_parser("prepare")
    for name in ("clip", "oracle", "software", "initial", "output"):
        builder.add_argument(name, type=Path)
    builder.set_defaults(run=prepare)
    checker = modes.add_parser("verify")
    checker.add_argument("probe", type=Path)
    checker.add_argument("node")
    checker.add_argument("fixture", type=Path)
    checker.add_argument("output", type=Path)
    checker.add_argument("--pairs", type=int, choices=range(1, 125), default=124, metavar="1–124")
    checker.set_defaults(run=verify)
    args = parser.parse_args()
    try:
        args.run(args)
    except (OSError, ValueError, KeyError, struct.error, subprocess.TimeoutExpired) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
