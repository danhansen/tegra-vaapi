#!/usr/bin/env python3
"""Insert presentation commands around hidden alternate-reference pictures."""

import argparse
import struct
from pathlib import Path


def read_ivf(data):
    if data[:12] != b"DKIF\x00\x00\x20\x00VP90" or len(data) < 32:
        raise ValueError("expected a 32-byte VP9 IVF header")
    offset = 32
    while offset < len(data):
        size, _ = struct.unpack_from("<IQ", data, offset)
        offset += 12
        if not size or size > len(data) - offset:
            raise ValueError("invalid IVF packet size")
        yield data[offset:offset + size]
        offset += size


def members(packet):
    marker = packet[-1]
    if marker & 0xE0 != 0xC0:
        return [packet]
    count, size = (marker & 7) + 1, ((marker >> 3) & 3) + 1
    start = len(packet) - (2 + count * size)
    if start < 1 or packet[start] != marker:
        raise ValueError("missing VP9 superframe marker")
    frames, offset = [], 0
    for cursor in range(start + 1, len(packet) - 1, size):
        length = int.from_bytes(packet[cursor:cursor + size], "little")
        frames.append(packet[offset:offset + length])
        offset += length
    if offset != start or not all(frames):
        raise ValueError("invalid VP9 superframe lengths")
    return frames


def bundle(frames):
    magnitude = max(1, (max(map(len, frames)).bit_length() + 7) // 8)
    marker = bytes([0xC0 | ((magnitude - 1) << 3) | (len(frames) - 1)])
    index = b"".join(len(frame).to_bytes(magnitude, "little") for frame in frames)
    return b"".join(frames) + marker + index + marker


def write_ivf(data, packets):
    header = bytearray(data[:32])
    struct.pack_into("<I", header, 24, len(packets))
    return bytes(header) + b"".join(struct.pack("<IQ", len(packet), timestamp) + packet
                                   for timestamp, packet in enumerate(packets))


def rewrite(data):
    packets, modifications = [], 0
    for packet in read_ivf(data):
        frames = members(packet)
        hidden = len(frames) == 2 and not (frames[0][0] & 0x0A) and (frames[1][0] & 0x02)
        if not hidden or modifications == 2:
            packets.append(packet)
            continue
        # Retain the profile bits and present logical reference slot zero.
        show = bytes([0x88 | (frames[0][0] & 0x30)])
        if not modifications:
            packets.append(bundle([frames[0], show, frames[1]]))
        else:
            packets.extend([frames[0], show, frames[1]])
        modifications += 1
    if modifications != 2:
        raise ValueError("expected at least two packets with a hidden member")

    return write_ivf(data, packets)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--split-oracle", type=Path)
    args = parser.parse_args()
    updated = rewrite(args.input.read_bytes())
    args.output.write_bytes(updated)
    if args.split_oracle:
        packets = [frame for packet in read_ivf(updated) for frame in members(packet)]
        args.split_oracle.write_bytes(write_ivf(updated, packets))
