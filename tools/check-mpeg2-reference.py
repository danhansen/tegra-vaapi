#!/usr/bin/env python3
"""Compare independent MPEG-1/2/4 firmware replay inputs with a decode trace."""

import argparse
import hashlib
import json
import re
from pathlib import Path
import struct


def read_jobs(path):
    jobs = {}
    with path.open() as trace:
        for line in trace:
            _, _, job, _, event, *fields = line.split()
            entry = jobs.setdefault(job, {})
            if event in {"config.before", "stream.before", "slices.before", "status.after"}:
                index = fields.index("data")
                metadata = dict(field.split("=", 1) for field in fields[:index])
                if event == "config.before" and metadata["method"] != "0x404":
                    continue
                if fields[index + 1:] == ["unavailable"] or event in entry:
                    raise ValueError(f"{job} {event}: missing or repeated capture")
                data = bytes.fromhex("".join(fields[index + 1:]))
                if len(data) != int(metadata["size"]):
                    raise ValueError(f"{job} {event}: incomplete capture")
                entry[event] = data
            elif event == "diagnostic_wait.end":
                entry["completed"] = "completed=1" in fields
            elif event == "submit.return":
                entry["submitted"] = "rc=0" in fields
    return {job: values for job, values in jobs.items() if "config.before" in values}


def mpeg4_body(stream, setup):
    if stream[:4] != b'\x00\x00\x01\xb6':
        raise ValueError('expected a VOP start code')
    header = ''.join(f'{byte:08b}' for byte in stream[4:16])
    vop_type = setup[0xa9]
    if int(header[:2], 2) != vop_type:
        raise ValueError('VOP type disagrees with the setup')
    # Skip the VOP header, including its unary time base. Keep the
    # first partial macroblock byte with the header bits masked.
    stop = header.index('0', 2)
    width = 14 + setup[0x5c] + (0, 4, 6)[vop_type] + stop - 2
    byte, offset = divmod(width, 8)
    body = stream[4 + byte:]
    if offset:
        body = bytes([body[0] & (255 >> offset)]) + body[1:]
    return body


def mpeg4_resync_packets(stream, setup, macroblocks):
    forward, backward = struct.unpack_from('<HH', setup, 0xa0)
    kind = setup[0xa9]
    # Number of leading zero bits, then one. These fixtures have
    # rectangular VOLs, 5-bit quantizers and no header-extension bit.
    zeros = 16 if kind == 0 else 15 + (forward if kind == 1 else max(2, forward, backward))
    address_bits = (macroblocks - 1).bit_length()
    header_bits = zeros + 1 + address_bits + 6
    mask = (1 << address_bits) - 1
    addresses = []
    body = mpeg4_body(stream, setup)[:-16]
    for match in re.finditer(rb'\x00\x00(?=[\x01-\xff])', body):
        start = match.start()
        prefix = body[start:start + 6]
        if len(prefix) * 8 < header_bits:
            continue
        value = int.from_bytes(prefix, 'big') >> (len(prefix) * 8 - header_bits)
        address = (value >> 6) & mask
        quant = (value >> 1) & 31
        if (value >> (address_bits + 6)) == 1 and 0 < address < macroblocks and quant and not (value & 1):
            addresses.append(address)
    if addresses != sorted(set(addresses)):
        raise ValueError('video-packet macroblock addresses are out of order')
    return addresses


def compare(trace, replay, size, codec, picture_types, packetized=False):
    visible_width, visible_height = size
    columns = (visible_width + 15) // 16
    rows = (visible_height + 15) // 16
    jobs = read_jobs(trace)
    if len(jobs) != 12 or len(list(replay.glob("*.setup"))) != len(jobs):
        raise ValueError("expected all 12 progressive MPEG pictures")
    pictures = {}
    for i, (job, entry) in enumerate(jobs.items()):
        setup = entry["config.before"]
        length, slices = struct.unpack_from("<II", setup, 0x48)
        width, height = struct.unpack_from("<HH", setup, 0x58 if codec == "mpeg4" else 0x54)
        blocks, error = struct.unpack_from("<II", entry["status.after"])
        if (width, height, blocks, error) != (columns * 16, rows * 16, columns * rows, 0):
            raise ValueError(f"{job}: unexpected geometry or completed block status")
        valid_slices = {
            "mpeg1": 0 < slices <= columns * rows,
            "mpeg2": slices == rows,
            "mpeg4": slices == 1,
        }
        if not valid_slices[codec]:
            raise ValueError(f"{job}: unexpected slice count {slices}")
        if not entry.get("submitted") or not entry.get("completed"):
            raise ValueError(f"{job}: missing hardware completion")
        records = {
            "setup": setup,
            "stream": entry["stream.before"][:length],
        }
        if codec != "mpeg4":
            records["slices"] = entry["slices.before"][:4 * slices]
            if len(records["slices"]) != 4 * slices:
                raise ValueError(f"{job}: insufficient captured slice offsets")
        if len(records["stream"]) != length:
            raise ValueError(f"{job}: insufficient captured stream")
        packets = []
        for name, expected in records.items():
            packed = (replay / f"{i}.{name}").read_bytes()
            if packetized and name == "stream":
                if mpeg4_body(packed, setup) != mpeg4_body(expected, setup):
                    raise ValueError(f"{job}: macroblock and video-packet bits differ")
                packets = mpeg4_resync_packets(expected, setup, blocks)
            elif packed != expected:
                raise ValueError(f"{job}: {name} differs")
        if packetized and (setup[0x5d] or not packets):
            raise ValueError(f"{job}: expected enabled resync and additional video packets")
        pictures[job] = {
            "coding_type": 1 + setup[0xa9] if codec == "mpeg4" else setup[0x59],
            "coded_bytes_including_eos": length,
            "slices": slices,
            "sha256": {key: hashlib.sha256(value).hexdigest() for key, value in records.items()},
        }
        if packetized:
            pictures[job]["video_packet_macroblocks"] = packets
    if {row["coding_type"] for row in pictures.values()} != set(picture_types):
        raise ValueError(f"replay did not match the required picture types {picture_types}")
    return pictures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("replay", type=Path)
    parser.add_argument("--size", default="320x240", help="visible fixture dimensions")
    codec = parser.add_mutually_exclusive_group()
    codec.add_argument("--mpeg1", action="store_const", const="mpeg1", dest="codec")
    codec.add_argument("--mpeg4", action="store_const", const="mpeg4", dest="codec")
    parser.set_defaults(codec="mpeg2")
    parser.add_argument("--mpeg4-resync", action="store_true",
                        help="ignore synthesized absolute VOP time and verify in-band video packets")
    parser.add_argument("--picture-types", nargs="+", type=int, choices=(1, 2, 3), default=(1, 2, 3))
    args = parser.parse_args()
    if args.mpeg4_resync and args.codec != "mpeg4":
        parser.error("--mpeg4-resync requires --mpeg4")
    try:
        size = tuple(int(value) for value in args.size.split("x"))
        print(json.dumps(compare(args.trace, args.replay, size, args.codec, args.picture_types, args.mpeg4_resync), indent=2))
    except (OSError, KeyError, ValueError, struct.error) as error:
        parser.exit(1, f"MPEG replay failed: {error}\n")


if __name__ == "__main__":
    main()
