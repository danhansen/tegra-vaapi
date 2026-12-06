#!/usr/bin/env python3
"""Validate VP8 packet parsing and setup bytes without submitting hardware work."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess


def output(command, **kwargs):
    return subprocess.run(command, check=True, stdout=subprocess.PIPE, **kwargs).stdout


def packets(ivf):
    data = ivf.read_bytes()
    if data[:12] != b"DKIF\0\0\x20\0VP80":
        raise ValueError("unexpected VP8 IVF header")
    offset = 32
    while offset < len(data):
        size = struct.unpack_from("<I", data, offset)[0]
        offset += 12
        if size > len(data) - offset:
            raise ValueError("truncated fixture packet")
        yield data[offset:offset + size]
        offset += size


def check_stream(probe, oracle, fixture, directory):
    reported = output([probe, fixture])
    observed = output([oracle, fixture])
    setup = output([probe, "--setup", fixture])
    (directory / f"{fixture.stem}.metadata").write_bytes(reported)
    (directory / f"{fixture.stem}.oracle").write_bytes(observed)
    (directory / f"{fixture.stem}.setup").write_bytes(setup)
    rows = [json.loads(line) for line in reported.splitlines()]
    ref = [json.loads(line) for line in observed.splitlines()]
    if len(setup) != 0xC0 * len(rows):
        raise ValueError("missing VP8 setup record")
    for frame, expected, packet in zip(rows, ref, packets(fixture), strict=True):
        if any(frame[field] != expected[field] for field in ("frame", "refresh", "quantizer", "visible")):
            raise ValueError(f"{fixture}: header and libvpx differ at picture {frame['frame']}")
        if expected["visible"] and any(frame[field] != expected[field] for field in ("width", "height")):
            raise ValueError(f"{fixture}: decoded extents differ")
        prefix, first = frame["control"]
        size = len(packet)
        if prefix != (10 if frame["key"] else 3) or first != int.from_bytes(packet[:3], "little") >> 5:
            raise ValueError("control partition disagrees with VP8 tag")
        tokens = frame["tokens"]
        table = prefix + first
        cursor = table + 3 * (len(tokens) - 1)
        for number, (offset, length) in enumerate(tokens):
            entry = table + 3 * number
            encoded = size - cursor if number + 1 == len(tokens) else int.from_bytes(
                packet[entry:entry + 3], "little")
            if offset != cursor or length != encoded or length <= 0:
                raise ValueError("VP8 token span differs from its encoded length")
            cursor += length
        if cursor != size:
            raise ValueError("unaccounted VP8 packet bytes")
        at = 0xC0 * frame["frame"]
        width = (frame["width"] + 15) & ~15
        height = (frame["height"] + 15) & ~15
        pitch_units = ((width + 63) & ~63) // 16
        if struct.unpack_from("<HH", setup, at + 0x38) != (width, height):
            raise ValueError("incorrect VP8 firmware geometry")
        if struct.unpack_from("<5I", setup, at + 0x40) != (
                first, width // 8, size - prefix, pitch_units, pitch_units):
            raise ValueError("incorrect VP8 firmware pitch or input partition")
        if list(setup[at + 0x8C:at + 0x8E]) != [frame["segment_features"]] * 2:
            raise ValueError("incorrect VP8 firmware segment update")
    return rows


def verify_malformed(probe, oracle, fixture, frame, directory):
    data = fixture.read_bytes()
    packet = bytearray(next(packets(fixture)))
    prefix, first = frame["control"]
    table = prefix + first
    bad_length = packet[:]
    bad_length[table:table + 3] = b"\xff" * 3
    changes = (("oversized", bad_length, b"truncated VP8 token partition"),
               ("truncated-table", packet[:table + 2], b"truncated VP8 token partition table"),
               ("empty-final", packet[:frame["tokens"][-1][0]], b"empty or truncated VP8 token partition"))
    for name, bad, message in changes:
        path = directory / f"{name}.ivf"
        path.write_bytes(data[:32] + struct.pack("<IQ", len(bad), 0) + bad)
        result = subprocess.run([probe, path], capture_output=True)
        (directory / f"{name}.log").write_bytes(result.stderr)
        if result.returncode != 1 or message not in result.stderr:
            raise ValueError(f"probe did not reject malformed VP8 fixture {name}")

    short_packet = directory / "truncated-packet-tag.ivf"
    short_packet.write_bytes(data[:32] + b"\x80\x00")
    for tool in (probe, oracle):
        result = subprocess.run([tool, short_packet], capture_output=True)
        (directory / f"{tool.name}-truncated-packet-tag.log").write_bytes(result.stderr)
        if result.returncode != 1 or result.stdout:
            raise ValueError(f"{tool}: accepted truncated IVF packet tag")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("oracle", type=Path)
    parser.add_argument("fixtures", type=Path)
    parser.add_argument("vendor_pixels", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(mode=0o700)
    (args.output / "tmp").mkdir(mode=0o700)
    env = {**os.environ, "TMPDIR": str(args.output.resolve() / "tmp")}
    probe = args.probe.resolve()
    for name, count, hidden in (("vendor", 1, 0), ("tokens-1", 1, 0), ("tokens-2", 2, 0),
                                ("tokens-4", 4, 0), ("tokens-8", 8, 0), ("segmented", 4, 0),
                                ("alternate", 4, 3)):
        fixture = args.fixtures / f"{name}.ivf"
        rows = check_stream(probe, args.oracle.resolve(), fixture, args.output)
        if {len(frame["tokens"]) for frame in rows} != {count}:
            raise ValueError(f"{fixture} does not cover {count} token partitions")
        if sum(not frame["visible"] for frame in rows) != hidden:
            raise ValueError(f"{fixture}: unexpected hidden picture count")
        if name == "segmented" and not any(row["segmented"] and row["segment_features"] for row in rows):
            raise ValueError(f"{fixture}: no VP8 segmentation feature update")
        reference = None
        for decoder in ("vp8", "libvpx"):
            pixels = output(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-threads", "1", "-c:v", decoder,
                             "-i", fixture, "-map", "0:v:0", "-c:v", "rawvideo", "-threads:v", "1",
                             "-fps_mode", "passthrough", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"], env=env)
            (args.output / f"{name}.{decoder}.yuv").write_bytes(pixels)
            size = sum(frame["width"] * frame["height"] * 3 // 2 for frame in rows if frame["visible"])
            if len(pixels) != size or (reference is not None and pixels != reference):
                raise ValueError(f"{fixture}: software pixel mismatch")
            reference = pixels
        if name == "vendor" and reference != args.vendor_pixels.read_bytes():
            raise ValueError("software differs from retained Xavier VP8 pixels")
        if name == "tokens-8":
            verify_malformed(probe, args.oracle.resolve(), fixture, rows[0], args.output)
        print(f"{name}: {len(rows)} coded, {len(rows) - hidden} visible, {count} token partitions")


if __name__ == "__main__":
    main()
