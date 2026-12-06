#!/usr/bin/env python3
"""Extract typed picture-order and reference metadata for a synthetic fixture."""

import argparse
import hashlib
from pathlib import Path
import struct


def paff_plan(payloads, parser):
    """Describe the 12 synthetic complementary field pairs as typed records."""
    if len(payloads) != 24:
        parser.error("expected 24 PAFF field submissions")
    backings = {}
    current_slot = None
    first_field = None
    for index, payload in enumerate(payloads):
        controls, current, top, bottom = struct.unpack_from("<IIii", payload, 176)
        if not (controls & (1 << 5)):
            parser.error("expected field-coded PAFF pictures")
        field = 1 + ((controls >> 6) & 1)
        second = bool(controls & (1 << 7))
        slot = (current >> 2) & 127
        if second != bool(index % 2):
            parser.error("field order does not match consecutive pairs")
        if second:
            if slot != current_slot or field == first_field:
                parser.error("complementary field changed backing or parity")
        else:
            current_slot, first_field = slot, field
        picture = index // 2 + 1
        refs = []
        for entry in range(16):
            flags, ref_top, ref_bottom, ref_number = struct.unpack_from("<IiiI", payload, 192 + 16 * entry)
            fields = (flags >> 12) & 3
            if fields:
                ref_slot = flags & 127
                ref_picture = picture if second and ref_slot == slot else backings.get(ref_slot)
                if ref_picture is None:
                    parser.error("PAFF reference has no earlier backing")
                refs.append((ref_picture, ref_number, ref_top, ref_bottom, (flags >> 14) & 1,
                             fields, (flags >> 16) & 1))
        reference = (controls >> 4) & 1
        frame_num = (current >> 14) & 65535
        print(picture, field, int(index == 0), reference, frame_num, top, bottom,
              len(refs), *(value for ref in refs for value in ref))
        if second and reference:
            backings[slot] = picture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--input", type=Path, help="original container fixture")
    parser.add_argument("--sha256", help="expected SHA-256 of the original container")
    parser.add_argument("--paff", action="store_true", help="synthetic complementary field fixture")
    args = parser.parse_args()
    if bool(args.input) != bool(args.sha256):
        parser.error("--input and --sha256 must be supplied together")
    if args.input and hashlib.sha256(args.input.read_bytes()).hexdigest() != args.sha256:
        parser.error("original fixture hash does not match the vendor trace fixture")
    payloads = []
    for line in args.log.read_text().splitlines():
        fields = line.split()
        if len(fields) < 9 or fields[4] != "config.before" or fields[6] != "size=1024":
            continue
        if "method=0x404" not in fields:
            parser.error("payload does not identify the NVDEC picture setup method")
        payloads.append(bytes.fromhex("".join(fields[fields.index("data") + 1:])))
    if args.paff:
        paff_plan(payloads, parser)
        return
    for payload in payloads:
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
    if len(payloads) != 12:
        parser.error(f"expected 12 fixture pictures, found {len(payloads)}")


if __name__ == "__main__":
    main()
