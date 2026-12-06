#!/usr/bin/env python3
"""Set Main 4:4:4 profile constraints on the SDK's verified HEVC fixtures."""

import argparse
from pathlib import Path
import re


def unescape(data):
    out = bytearray()
    zeros = 0
    for value in data:
        if zeros == 2 and value == 3:
            zeros = 0
            continue
        out.append(value)
        zeros = zeros + 1 if value == 0 else 0
    return out


def escape(data):
    out = bytearray()
    zeros = 0
    for value in data:
        if zeros == 2 and value <= 3:
            out.append(3)
            zeros = 0
        out.append(value)
        zeros = zeros + 1 if value == 0 else 0
    return out


def signal(data, depth):
    start_codes = list(re.finditer(b"\x00\x00(?:\x00)?\x01", data))
    changed = set()
    out = bytearray(data[:start_codes[0].start()]) if start_codes else bytearray()
    for i, marker in enumerate(start_codes):
        end = start_codes[i + 1].start() if i + 1 < len(start_codes) else len(data)
        nal = data[marker.end():end]
        if len(nal) < 2:
            raise ValueError("truncated HEVC NAL")
        nal_type = (nal[0] >> 1) & 63
        out += marker[0]
        if nal_type not in (32, 33):
            out += nal
            continue
        rbsp = bytearray(unescape(nal[2:]))
        ptl = 4 if nal_type == 32 else 1
        if len(rbsp) < ptl + 12 or rbsp[ptl] & 31 != 4:
            raise ValueError("expected an SDK HEVC Range Extensions parameter set")
        # The SDK fixture leaves the six-byte general constraints unset.
        # Supply the bit-depth bounds and the lower-bit-rate constraint
        # required by the Main 4:4:4 profiles. Leave every slice unchanged.
        flags = rbsp[ptl + 5:ptl + 11]
        if flags[0] & 0x0F or any(flags[1:]):
            raise ValueError("unexpected preexisting HEVC range-extension constraints")
        rbsp[ptl + 5] |= 0x0E if depth == 8 else 0x0C
        rbsp[ptl + 6] = 0x08
        out += nal[:2] + escape(rbsp)
        changed.add(nal_type)
    if changed != {32, 33}:
        raise ValueError("expected HEVC VPS and SPS")
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("depth", choices=(8, 10), type=int)
    args = parser.parse_args()
    args.output.write_bytes(signal(args.source.read_bytes(), args.depth))


if __name__ == "__main__":
    main()
