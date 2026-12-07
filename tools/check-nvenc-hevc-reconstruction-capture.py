#!/usr/bin/env python3
"""Compare fenced vendor NVENC reference surfaces with native HEVC decoding."""

import argparse
import hashlib
from pathlib import Path
import runpy
import struct


WIDTH, HEIGHT = 320, 240


def linear_plane(chunks, offset, row_bytes, rows, pitch):
    payload = bytearray()
    for start, chunk in sorted(chunks.items()):
        if start != offset + len(payload):
            raise ValueError("noncontiguous reconstruction chunks")
        payload.extend(chunk)
    if pitch < row_bytes or pitch % 64:
        raise ValueError("unexpected reconstruction pitch")
    # Two 8-row GOBs per block. Vendor linear mappings use XBAR sectors.
    result = bytearray()
    for y in range(rows):
        base = (y // 16) * pitch * 16 + ((y % 16) // 8) * 512
        base += ((y % 8) // 4) * 128 + (y % 4) * 16
        for x in range(0, row_bytes, 16):
            address = base + (x // 64) * 1024 + ((x % 64) // 32) * 256 + ((x % 32) // 16) * 64
            length = min(16, row_bytes - x)
            if address + length > len(payload):
                raise ValueError("reconstruction capture does not span the visible plane")
            result.extend(payload[address:address + length])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("software", type=Path, help="native decoded NV12 or P010 LE frames")
    parser.add_argument("--depth", type=int, choices=(8, 10), required=True)
    args = parser.parse_args()
    support = runpy.run_path(Path(__file__).with_name("summarize-hevc-nvenc.py"))
    jobs = support["read_capture"](args.capture, reconstruction=True)
    if len(jobs) != 8:
        raise ValueError("expected eight 320x240 I/P submissions")
    sample_bytes = 1 if args.depth == 8 else 2
    row_bytes = WIDTH * sample_bytes
    frame_bytes = row_bytes * HEIGHT * 3 // 2
    with args.software.open("rb") as expected:
        for index, job in enumerate(jobs):
            status = job["status.after"]
            setup = job["config.before"]
            if (not job.get("completed") or struct.unpack_from("<II", status) != (index, 2)
                    or struct.unpack_from("<I", status, 16)[0] != (0x10000 | (3 if index == 0 else 0))
                    or struct.unpack_from("<I", setup, 0x44)[0] != ((WIDTH - 1) | (255 << 16))
                    or ((struct.unpack_from("<I", setup, 0x68)[0] >> 5) & 7) != args.depth - 8):
                raise ValueError(f"invalid I/P completion, bit depth or geometry for picture {index}")
            pitches = struct.unpack_from("<HH", setup, 0x48)
            image = bytearray()
            for (event, method), rows, pitch in zip(support["RECONSTRUCTION_PLANES"].items(),
                                                    (HEIGHT, HEIGHT // 2), pitches, strict=True):
                binding = job["relocations"][method]
                if binding["flags"] != 1:
                    raise ValueError(f"unexpected sector mapping for picture {index}")
                image.extend(linear_plane(job[event], binding["offset"], row_bytes, rows, pitch * sample_bytes))
            software = expected.read(frame_bytes)
            if len(software) != frame_bytes:
                raise ValueError(f"short software decode at picture {index}")
            if image != software:
                difference = next(i for i, (a, b) in enumerate(zip(image, software, strict=True)) if a != b)
                plane = "luma" if difference < row_bytes * HEIGHT else "chroma"
                raise ValueError(f"picture {index}: {plane} differs from software at byte {difference}")
            print(f"{index}\t{hashlib.sha256(image).hexdigest()}")
        if expected.read(1):
            raise ValueError("unexpected extra software frames")


if __name__ == "__main__":
    main()
