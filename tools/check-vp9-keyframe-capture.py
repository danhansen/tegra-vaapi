#!/usr/bin/env python3
"""Compare independent VP9 key-frame parsing with a vendor submission trace."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess


def capture(path):
    jobs = {}
    for line in path.read_text().splitlines():
        _, _, job_id, _, kind, *fields = line.split()
        if kind == "diagnostic_wait.end":
            if "completed=1" in fields:
                jobs.setdefault(job_id, {})["completed"] = True
            continue
        if kind not in {"config.before", "stream.before", "probabilities.before",
                        "counts.after", "tiles.before", "status.after"}:
            continue
        metadata = dict(field.split("=", 1) for field in fields if "=" in field)
        if kind == "config.before" and metadata.get("method") != "0x404":
            continue
        raw = fields[fields.index("data") + 1:]
        if raw == ["unavailable"]:
            continue
        payload = bytes.fromhex("".join(raw))
        if len(payload) != int(metadata["size"]):
            raise ValueError(f"{path}: incomplete payload for {job_id} {kind}")
        jobs.setdefault(job_id, {})[kind] = payload
    return {id_: job for id_, job in jobs.items() if "config.before" in job}


def compare(trace, raw_frame, parsed):
    jobs = capture(trace)
    if len(jobs) != 12:
        raise ValueError(f"{trace}: expected 12 VP9 jobs, found {len(jobs)}")
    sizes = {"config.before": 256, "probabilities.before": 3744, "counts.after": 13264,
             "tiles.before": 1792, "status.after": 64}
    for id_, job in jobs.items():
        if not job.get("completed") or not all(len(job.get(name, b"")) == size for name, size in sizes.items()):
            raise ValueError(f"{trace}: missing capture or completion for {id_}")
        if not any(job["counts.after"]):
            raise ValueError(f"{trace}: no hardware counters for {id_}")
    id_, first = next(iter(jobs.items()))
    setup = first["config.before"]
    if not setup[0x68] & 1:
        raise ValueError(f"{trace}: first setup is not a VP9 key frame")
    values = dict((name, int(value)) for name, value in (field.split("=") for field in parsed[0].split()))
    width, height, pitch_y, pitch_uv = struct.unpack_from("<4H", setup, 0x60)
    loop_filter, sharpness, qindex, y_dc, uv_ac, uv_dc = struct.unpack_from("<3B3b", setup, 0x70)
    actual = (width, height, setup[0xf0] >> 1 & 15, loop_filter, sharpness,
              qindex, y_dc, uv_ac, uv_dc, setup[0x77])
    keys = ("width", "height", "depth", "filter_level", "filter_sharpness",
            "quantizer", "y_dc", "uv_ac", "uv_dc", "transform")
    expected = tuple(values[name] for name in keys)
    if actual != expected:
        raise ValueError(f"{trace}: keyframe fields differ: firmware {actual}, parser {expected}")
    stream_length = struct.unpack_from("<I", setup, 0x30)[0]
    tile_payload = raw_frame[values["header"] + values["compressed"]:]
    if stream_length != len(tile_payload) or first["stream.before"][:stream_length] != tile_payload:
        raise ValueError(f"{trace}: parser did not find the exact tile payload submitted to NVDEC")
    geometry = [tuple(map(int, line.removeprefix("tile=").split(",")))[2:] for line in parsed[1:]]
    if len(geometry) != values["tile_columns"] * values["tile_rows"]:
        raise ValueError(f"{trace}: unexpected number of tiles")
    for index, expected_tile in enumerate(geometry):
        if struct.unpack_from("<2H", first["tiles.before"], 4 * index) != expected_tile:
            raise ValueError(f"{trace}: tile {index} geometry differs")
    return {"keyframe_job": id_, "frames": len(jobs), "parser": values, "pitch_samples": [pitch_y, pitch_uv],
            "tile_payload_bytes": stream_length, "tile_geometry_sb": geometry,
            "probability_sha256": hashlib.sha256(first["probabilities.before"]).hexdigest(),
            "counter_sha256": hashlib.sha256(first["counts.after"]).hexdigest()}


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("probe", type=Path)
parser.add_argument("capture", type=Path)
args = parser.parse_args()
summary = {}
for depth in (8, 10):
    path = args.capture / f"key-{depth}.vp9"
    parsed = subprocess.run([args.probe.resolve(), path], check=True, capture_output=True, text=True)
    summary[depth] = compare(args.capture / f"vp9-{depth}.drm.log", path.read_bytes(), parsed.stdout.splitlines())
print(json.dumps(summary, indent=2))
