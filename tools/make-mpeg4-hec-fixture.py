#!/usr/bin/env python3
"""Add redundant video-packet headers to FFmpeg's progressive resync fixtures.

The source must use rectangular pictures, 5-bit quantizers, no data
partitioning and basic packet headers. Verify identical software
output before using the rewritten fixture on hardware.
"""

import argparse
from pathlib import Path
import re


START_CODE = re.compile(rb"\x00\x00\x01(.)", re.S)
RESYNC = re.compile(rb"\x00\x00(?=[\x01-\xff])")


def add_packet_headers(payload, time_bits, macroblocks):
    bits = "".join(f"{byte:08b}" for byte in payload)
    picture_type = int(bits[:2], 2)
    if picture_type == 3:
        raise ValueError("sprite VOP")
    modulo_end = bits.index("0", 2) + 1
    clock_end = modulo_end + time_bits + 2
    if bits[modulo_end] != "1" or bits[clock_end - 1:clock_end + 1] != "11":
        raise ValueError("missing VOP marker or uncoded VOP")
    threshold = clock_end + 1 + (picture_type == 1)
    quant_end = threshold + 8
    motion_end = quant_end + 3 * picture_type
    motion_codes = [int(bits[start:start + 3], 2)
                    for start in range(quant_end, motion_end, 3)]
    if 0 in motion_codes:
        raise ValueError("zero VOP motion code")
    marker_zeros = 16
    if motion_codes:
        marker_zeros = 15 + max(len(motion_codes), *motion_codes)
    marker = "0" * marker_zeros + "1"
    address_bits = (macroblocks - 1).bit_length()
    extension = bits[2:clock_end] + bits[:2] + bits[threshold:threshold + 3] + bits[quant_end:motion_end]

    positions = []
    for match in RESYNC.finditer(payload):
        start = match.start() * 8
        if start < motion_end or not bits.startswith(marker, start):
            continue
        field = start + len(marker)
        flag = field + address_bits + 5
        if flag >= len(bits):
            continue
        address = int(bits[field:field + address_bits], 2)
        if 0 < address < macroblocks and int(bits[flag - 5:flag], 2):
            if bits[flag] == "1":
                raise ValueError("source already contains a video-packet header extension")
            positions.append((start, flag, address))

    if not positions:
        return payload, 0
    addresses = [address for _, _, address in positions]
    if addresses != sorted(set(addresses)):
        raise ValueError("expected ordered video packet addresses")
    output = [bits[:positions[0][0]]]
    for index, (start, flag, _) in enumerate(positions):
        end = positions[index + 1][0] if index + 1 < len(positions) else len(bits)
        # Drop the old byte-alignment stuffing and regenerate it after adding
        # the extension. This keeps the next resync marker byte-aligned.
        content = bits[flag + 1:end].rstrip("1")
        if not content.endswith("0") or end - (flag + 1) - len(content) >= 8:
            raise ValueError("missing video packet stuffing")
        packet = bits[start:flag] + "1" + extension + content[:-1]
        output.append(packet + "0" + "1" * ((7 - len(packet)) % 8))
    result = "".join(output)
    return int(result, 2).to_bytes(len(result) // 8), len(positions)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--time-bits", type=int, required=True, help="bit width from the VOL time resolution")
    parser.add_argument("--size", required=True, help="coded picture width and height, e.g. 320x240")
    args = parser.parse_args()
    width, height = map(int, args.size.split("x"))
    macroblocks = ((width + 15) // 16) * ((height + 15) // 16)
    source = args.source.read_bytes()
    codes = list(START_CODE.finditer(source))
    if not codes or not 1 <= args.time_bits <= 16 or min(width, height) <= 0 or macroblocks < 2:
        parser.error("invalid MPEG-4 fixture parameters")
    result = bytearray(source[:codes[0].start()])
    pictures = packets = 0
    for index, code in enumerate(codes):
        end = codes[index + 1].start() if index + 1 < len(codes) else len(source)
        result.extend(code[0])
        payload = source[code.end():end]
        if code[1] == b"\xb6":
            payload, count = add_packet_headers(payload, args.time_bits, macroblocks)
            pictures += 1
            packets += count
        result.extend(payload)
    if not packets:
        parser.error("no MPEG-4 video packets to extend")
    args.output.write_bytes(result)
    print(f"{pictures} pictures with {packets} redundant video-packet headers")


if __name__ == "__main__":
    main()
