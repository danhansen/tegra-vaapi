#!/usr/bin/env python3
"""Correlate fenced Tegra NVENC VP9 submissions with SDK IVF packets."""

import argparse
import hashlib
import json
import struct
import subprocess
from pathlib import Path


def read_ivf(path):
    data = path.read_bytes()
    if data[:12] != b"DKIF\x00\x00\x20\x00VP90":
        raise ValueError(f"{path}: expected a 32-byte VP9 IVF header")
    width, height, rate, scale = struct.unpack_from("<HHII", data, 12)
    frames = []
    pos = 32
    while pos < len(data):
        if len(data) - pos < 12:
            raise ValueError(f"{path}: truncated packet header")
        size, timestamp = struct.unpack_from("<IQ", data, pos)
        pos += 12
        if not size or pos + size > len(data):
            raise ValueError(f"{path}: invalid packet length")
        frames.append((timestamp, data[pos:pos + size]))
        pos += size
    return width, height, rate, scale, frames


def read_jobs(path, *, submission_order=False):
    bindings = {}
    channels = {}
    jobs = {}
    for line in path.read_text().splitlines():
        timestamp, _, job_id, fd, event, *tokens = line.split()
        values = dict(token.split("=", 1) for token in tokens if "=" in token)
        if event == "ioctl.end" and "class" in values:
            channels[fd, values["ctx"]] = int(values["class"], 0)
        elif event == "ioctl.end" and "backing_bytes" in values:
            bindings[fd, values["ctx"], values["mapping"]] = int(values["backing_bytes"])
        elif event == "submit.begin":
            jobs[job_id] = {"context": values["ctx"], "fd": fd, "started": float(timestamp),
                            "maps": {}, "payload": {}}
        elif event == "gather":
            words = [int(token, 16) for token in tokens]
            job = jobs[job_id]
            job["words"] = words
            job["methods"] = {4 * words[i - 1]: words[i] for i in range(2, len(words))
                              if words[i - 2] == 0x10100002}
            job["engine"] = channels.get((fd, job["context"]))
        elif event == "reloc":
            job = jobs[job_id]
            index = int(values["word"])
            words = job.get("words", [])
            if index < 2 or index >= len(words) or words[index - 2] != 0x10100002:
                continue
            method = 4 * words[index - 1]
            job["maps"][method] = {
                "mapping": int(values["mapping"]),
                "size": bindings.get((fd, job["context"], values["mapping"])),
                "offset": int(values["offset"]),
                "flags": int(values["flags"], 0),
            }
        elif event == "diagnostic_wait.end":
            jobs[job_id]["completed"] = values["completed"] == "1"
        elif event in ("config.before", "config.after", "status.after", "vp9.encode.before", "vp9.encode.after"):
            if "data" in tokens and tokens[-1] != "unavailable":
                payload = bytes.fromhex(" ".join(tokens[tokens.index("data") + 1:]))
                if len(payload) != int(values["size"]):
                    raise ValueError(f"{path}: truncated {event} for submit {job_id}")
                jobs[job_id]["payload"][event, int(values["method"], 0)] = payload
    encode_jobs = [job for job in jobs.values()
                   if job.get("engine") in (0x21, 0x22) and job["methods"].get(0x200) == 4]
    if submission_order:
        return dict(enumerate(encode_jobs))
    return {job["methods"][0x704]: job for job in encode_jobs}


def summarize(path, parser):
    width, height, rate, scale, frames = read_ivf(path)
    jobs = read_jobs(path.with_suffix(".drm.log"))
    subprocess.run([parser, "--check-keyframes", path], check=True)
    inspected = subprocess.check_output([parser, "--headers", path], text=True)
    headers = [list(map(int, line.split(","))) for line in inspected.splitlines()]
    if len(frames) != 8 or len(headers) != len(frames) or set(jobs) != set(range(len(frames))):
        raise ValueError(f"{path}: expected eight matching IVF packets and NVENC submissions")
    records = []
    for index, ((timestamp, packet), header) in enumerate(zip(frames, headers)):
        job = jobs[index]
        if not job.get("completed"):
            raise ValueError(f"{path}: frame {index} has no completed NVENC fence")
        samples = job["payload"]
        setup = samples["config.before", 0x710]
        status = samples["status.after", 0x718]
        coded = samples["vp9.encode.after", 0x71c]
        key, frame_width, frame_height, uncompressed, compressed, columns, rows, qindex, filter_level = header
        if timestamp != index or (frame_width, frame_height) != (width, height) or columns or rows:
            raise ValueError(f"{path}: unexpected IVF timestamp, displayed dimensions, or multiple tiles")
        abi, extent, pitches = struct.unpack_from("<III", setup)
        if abi != 0xc5b70006:
            raise ValueError(f"{path}: unknown VP9 picture setup ABI")
        completed_index, result, bytes_written = struct.unpack_from("<III", status)
        tile_offset = uncompressed + compressed
        if bytes_written <= 0 or len(coded) < 4 + bytes_written:
            raise ValueError(f"{path}: frame {index} exceeds the captured tile extent")
        tile = coded[4:4 + bytes_written]
        # The SDK prevents a terminal byte in the superframe marker range
        # from being mistaken for an index by adding a zero byte.
        padding = b"\x00" if tile[-1] & 0xe0 == 0xc0 else b""
        if ((completed_index, result) != (index, 2) or coded[:4] != bytes(4) or
                packet[tile_offset:] != tile + padding):
            raise ValueError(f"{path}: frame {index} firmware payload or status differs from the SDK tile")
        records.append({
            "frame": index, "key": bool(key), "engine": hex(job["engine"]),
            "coded_width": (extent & 0xffff) + 1, "coded_height": (extent >> 16) + 1,
            "luma_pitch": pitches & 0xffff, "uv_pitch": pitches >> 16,
            "quantizer": qindex, "filter": filter_level,
            "uncompressed_header": uncompressed, "compressed_header": compressed,
            "tile_bytes": bytes_written, "sdk_padding": len(padding),
            "bindings": {hex(method): info for method, info in job["maps"].items()},
            "auxiliary_prefix_hashes": {f"{event}:{method:#x}": hashlib.sha256(data).hexdigest()
                                        for (event, method), data in samples.items()
                                        if event.startswith("vp9.encode") and method != 0x71c},
        })
    return {"width": width, "height": height, "ivf_rate": [rate, scale], "pictures": records}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("header_parser", type=Path)
    parser.add_argument("streams", nargs="+", type=Path)
    args = parser.parse_args()
    print(json.dumps({str(path): summarize(path, args.header_parser.resolve())
                      for path in args.streams}, indent=2))


if __name__ == "__main__":
    main()
