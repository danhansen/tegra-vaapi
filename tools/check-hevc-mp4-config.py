#!/usr/bin/env python3
"""Verify an hvc1 sample entry against a reference Annex B parameter-set packet."""

import argparse
from pathlib import Path
import re
import struct


def boxes(data):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        header_size = 8
        if size == 1:
            size, = struct.unpack_from(">Q", data, offset + 8)
            header_size = 16
        elif size == 0:
            size = len(data) - offset
        if not header_size <= size <= len(data) - offset:
            raise ValueError(f"invalid {kind!r} box size")
        yield kind, data[offset + header_size:offset + size]
        offset += size


def child(data, kind):
    payload, = [payload for name, payload in boxes(data) if name == kind]
    return payload


def configuration(mp4, fragmented):
    top_level = list(boxes(mp4))
    kinds = [kind for kind, _ in top_level]
    if fragmented and not kinds.index(b"moov") < kinds.index(b"moof") < kinds.index(b"mdat"):
        raise ValueError("fragmented media precedes its initialization")
    sample_description = child(mp4, b"moov")
    for name in (b"trak", b"mdia", b"minf", b"stbl", b"stsd"):
        sample_description = child(sample_description, name)
    sample_entry = child(sample_description[8:], b"hvc1")
    config = child(sample_entry[78:], b"hvcC")
    if len(config) < 23 or config[0] != 1 or config[21] & 3 != 3:
        raise ValueError("invalid HEVC configuration record")

    nals = []
    offset = 23
    for _ in range(config[22]):
        array, count = struct.unpack_from(">BH", config, offset)
        offset += 3
        if array & 0x80 == 0:
            raise ValueError("incomplete hvc1 parameter-set array")
        for _ in range(count):
            size, = struct.unpack_from(">H", config, offset)
            offset += 2
            nal = config[offset:offset + size]
            if len(nal) != size or size < 2 or (nal[0] >> 1) & 63 != array & 63:
                raise ValueError("invalid HEVC parameter-set NAL")
            nals.append(nal)
            offset += size
    if offset != len(config):
        raise ValueError("extra bytes in HEVC configuration")
    return nals


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mp4", type=Path)
    parser.add_argument("reference", type=Path)
    parser.add_argument("--fragmented", action="store_true")
    args = parser.parse_args()
    reference = args.reference.read_bytes()
    prefix, *expected = re.split(rb"\x00\x00(?:\x00)?\x01", reference)
    if prefix or sorted((nal[0] >> 1) & 63 for nal in expected if len(nal) >= 2) != [32, 33, 34]:
        raise ValueError("reference must contain one Annex B VPS, SPS and PPS")
    if sorted(configuration(args.mp4.read_bytes(), args.fragmented)) != sorted(expected):
        raise ValueError("hvcC parameter sets differ from the reference")
    print("hvcC contains the reference VPS, SPS and PPS")


if __name__ == "__main__":
    main()
