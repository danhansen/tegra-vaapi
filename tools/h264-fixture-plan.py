#!/usr/bin/env python3
"""Extract typed picture-order and reference metadata for a synthetic fixture."""

import argparse
import hashlib
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--input", type=Path, help="original container fixture")
    parser.add_argument("--sha256", help="expected SHA-256 of the original container")
    args = parser.parse_args()
    if bool(args.input) != bool(args.sha256):
        parser.error("--input and --sha256 must be supplied together")
    if args.input and hashlib.sha256(args.input.read_bytes()).hexdigest() != args.sha256:
        parser.error("original fixture hash does not match the vendor trace fixture")
    count = 0
    for line in args.log.read_text().splitlines():
        fields = line.split()
        if len(fields) < 9 or fields[4] != "config.before" or fields[6] != "size=1024":
            continue
        if "method=0x404" not in fields:
            parser.error("payload does not identify the NVDEC picture setup method")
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
                if state != 3 or (flags & ((1 << 15) | (1 << 16))):
                    parser.error("fixture is not progressive")
                refs.append((ref_number, ref_top, ref_bottom, (flags >> 14) & 1))
        row = [frame_number, top, bottom, reference, len(refs)]
        print(*row, *(value for ref in refs for value in ref))
        count += 1
    if count != 12:
        parser.error(f"expected 12 fixture pictures, found {count}")


if __name__ == "__main__":
    main()
