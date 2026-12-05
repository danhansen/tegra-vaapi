#!/usr/bin/env python3
"""Extract typed picture-order and reference metadata for a synthetic fixture."""

import argparse
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    count = 0
    for line in args.log.read_text().splitlines():
        fields = line.split()
        if len(fields) < 9 or fields[4] != "config.before" or fields[6] != "size=1024":
            continue
        payload = bytes.fromhex("".join(fields[fields.index("data") + 1:]))
        controls, current, top, bottom = struct.unpack_from("<IIii", payload, 176)
        reference = (controls >> 4) & 1
        frame_number = (current >> 14) & 65535
        refs = []
        for index in range(16):
            flags, ref_top, ref_bottom, ref_number = struct.unpack_from(
                "<IiiI", payload, 192 + 16 * index)
            state = (flags >> 12) & 3
            if state:
                if state != 3 or (flags & (1 << 16)):
                    parser.error("fixture is not progressive")
                refs.append((ref_number, ref_top, ref_bottom, (flags >> 14) & 1))
        row = [frame_number, top, bottom, reference, len(refs)]
        print(*row, *(value for ref in refs for value in ref))
        count += 1
    if count != 12:
        parser.error(f"expected 12 fixture pictures, found {count}")


if __name__ == "__main__":
    main()
