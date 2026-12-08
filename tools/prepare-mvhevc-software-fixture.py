#!/usr/bin/env python3
"""Prepare a separate Apple spatial MOV for a two-view software decode oracle."""

import argparse
from pathlib import Path
import struct


def boxes(data, start, end):
    while start < end:
        if end - start < 8:
            raise ValueError("truncated box header")
        size, kind = struct.unpack_from(">I4s", data, start)
        if size < 8 or start + size > end:
            raise ValueError(f"{kind!r}: expected a bounded 32-bit box")
        yield kind, start, start + size
        start += size


def sample_entries(movie):
    payloads = [(0, len(movie))]
    for tag in (b"moov", b"trak", b"mdia", b"minf", b"stbl", b"stsd"):
        payloads = [(first + 8, last) for start, end in payloads
                    for kind, first, last in boxes(movie, start, end) if kind == tag]
    for start, end in payloads:
        # Skip the stsd version, flags and sample-entry count.
        yield from (box for box in boxes(movie, start + 8, end)
                    if box[0] in (b"hvc1", b"hev1"))


def arrays(config, header):
    if len(config) < header or config[0] != 1:
        raise ValueError("invalid HEVC decoder configuration")
    found = {}
    cursor = header
    for _ in range(config[header - 1]):
        flags, count = struct.unpack_from(">BH", config, cursor)
        kind = flags & 63
        if kind in found or count == 0:
            raise ValueError("duplicate or empty NAL array")
        cursor += 3
        units = []
        for _ in range(count):
            length, = struct.unpack_from(">H", config, cursor)
            cursor += 2
            nal = config[cursor:cursor + length]
            if len(nal) != length or length < 2 or ((nal[0] >> 1) & 63) != kind:
                raise ValueError("invalid NAL unit in configuration")
            units.append(nal)
            cursor += length
        found[kind] = (flags, units)
    if cursor != len(config):
        raise ValueError("trailing HEVC configuration data")
    return found


def box_bytes(kind, data):
    return struct.pack(">I4s", len(data) + 8, kind) + data


def prepare(movie):
    candidates = []
    for _, start, end in sample_entries(movie):
        # VisualSampleEntry has a 78-byte payload prefix before child boxes.
        children = list(boxes(movie, start + 86, end))
        if any(kind == b"lhvC" for kind, _, _ in children):
            candidates.append(children)
    if len(candidates) != 1:
        raise ValueError("expected one HEVC sample entry with a layered configuration")
    children = candidates[0]
    configs = {}
    for kind, start, end in children:
        if kind in (b"hvcC", b"lhvC"):
            if kind in configs:
                raise ValueError(f"duplicate {kind!r} box")
            configs[kind] = movie[start + 8:end]
    base, layered = configs[b"hvcC"], configs[b"lhvC"]
    merged = arrays(base, 23)
    extra = arrays(layered, 6)
    if ((base[21] & 3) != (layered[4] & 3) or set(extra) != {33, 34} or
            any(((nal[0] & 1) << 5 | nal[1] >> 3) != 1 for _, units in extra.values() for nal in units)):
        raise ValueError("expected layer-one SPS and PPS with a matching sample length size")
    for kind, (flags, units) in extra.items():
        old_flags, old_units = merged[kind]
        merged[kind] = (kind | (flags & old_flags & 128), old_units + units)

    config = bytearray(base[:22]) + bytes([len(merged)])
    for flags, units in merged.values():
        config.extend(struct.pack(">BH", flags, len(units)))
        for nal in units:
            config.extend(struct.pack(">H", len(nal)))
            config.extend(nal)
    replacement = box_bytes(b"hvcC", config)
    original_bytes = len(base) + len(layered) + 16
    free_bytes = original_bytes - len(replacement)
    if free_bytes < 8:
        raise ValueError("cannot preserve original sample offsets")
    start, end = children[0][1], children[-1][2]
    patched = bytearray()
    for kind, first, last in children:
        if kind == b"hvcC":
            patched.extend(replacement)
        elif kind == b"lhvC":
            patched.extend(box_bytes(b"free", bytes(free_bytes - 8)))
        else:
            patched.extend(movie[first:last])
    if len(patched) != end - start:
        raise ValueError("sample entry size changed")
    return movie[:start] + patched + movie[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        fixture = prepare(args.source.read_bytes())
        with args.output.open("xb") as target:
            target.write(fixture)
    except (OSError, KeyError, ValueError, struct.error) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
