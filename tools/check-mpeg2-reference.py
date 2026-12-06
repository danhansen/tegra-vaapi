#!/usr/bin/env python3
"""Compare independent MPEG-1/2/4 firmware replay inputs with a decode trace."""

import argparse
import hashlib
import json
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


def compare(trace, replay, size, codec, picture_types):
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
        for name, expected in records.items():
            packed = (replay / f"{i}.{name}").read_bytes()
            if packed != expected:
                raise ValueError(f"{job}: {name} differs")
        pictures[job] = {
            "coding_type": 1 + setup[0xa9] if codec == "mpeg4" else setup[0x59],
            "coded_bytes_including_eos": length,
            "slices": slices,
            "sha256": {key: hashlib.sha256(value).hexdigest() for key, value in records.items()},
        }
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
    parser.add_argument("--picture-types", nargs="+", type=int, choices=(1, 2, 3), default=(1, 2, 3))
    args = parser.parse_args()
    try:
        size = tuple(int(value) for value in args.size.split("x"))
        print(json.dumps(compare(args.trace, args.replay, size, args.codec, args.picture_types), indent=2))
    except (OSError, KeyError, ValueError, struct.error) as error:
        parser.exit(1, f"MPEG replay failed: {error}\n")


if __name__ == "__main__":
    main()
