#!/usr/bin/env python3
"""Report HEVC encoder GEM ranges and verify the captured completion records."""

import argparse
import json
import struct
from pathlib import Path


def word(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def surface(setup, offset):
    size = word(setup, offset)
    pitch = word(setup, offset + 4)
    return {"coded_width": (size & 0xffff) + 1, "coded_height": (size >> 16) + 1,
            "pitch_fields": [pitch & 0xffff, pitch >> 16],
            "block_layout": word(setup, offset + 28)}


RECONSTRUCTION_PLANES = {
    "hevc.encode.luma.after": "0x730",
    "hevc.encode.chroma.after": "0x74c",
}


def read_capture(path, *, reconstruction=False):
    mapped = {}
    jobs = {}
    for line in path.read_text().splitlines():
        _, _, job_id, fd, event, *tokens = line.split()
        params = dict(token.split("=", 1) for token in tokens if "=" in token)
        if event == "ioctl.end" and "backing_bytes" in params:
            mapped[fd, params["ctx"], params["mapping"]] = int(params["backing_bytes"])
        elif event == "submit.begin":
            jobs[job_id] = {"context": params["ctx"], "gather": [], "relocations": {}}
        elif event == "gather":
            jobs[job_id]["gather"] = [int(token, 16) for token in tokens]
        elif event == "reloc":
            job = jobs[job_id]
            index = int(params["word"])
            if index < 2 or job["gather"][index - 2] != 0x10100002:
                continue
            method = hex(4 * job["gather"][index - 1])
            backing = mapped.get((fd, job["context"], params["mapping"]))
            job["relocations"][method] = {"bytes": backing, "offset": int(params["offset"]),
                                          "flags": int(params["flags"], 0)}
            if reconstruction:
                job["relocations"][method].update(mapping=params["mapping"], word=params["word"])
        elif event == "diagnostic_wait.end" and params.get("completed") == "1":
            jobs[job_id]["completed"] = True
            if reconstruction:
                jobs[job_id]["waited_fence"] = (params["sync"], params["threshold"])
        elif (reconstruction and event == "ioctl.end" and params.get("rc") == "0"
              and params.get("request") in {"0xc0406454", "0xc0486454"}):
            jobs[job_id]["returned_fence"] = (params["sync"], params["value"])
        elif event in {"config.before", "status.after"} and "data" in tokens:
            if params.get("method") in {"0x710", "0x718"}:
                payload = bytes.fromhex("".join(tokens[tokens.index("data") + 1:]))
                if len(payload) != int(params["size"]):
                    raise ValueError(f"{path}: truncated {event} for {job_id}")
                jobs[job_id][event] = payload
        elif reconstruction and event in RECONSTRUCTION_PLANES:
            job = jobs[job_id]
            method = RECONSTRUCTION_PLANES[event]
            if (params["method"] != method or "data" not in tokens or tokens[-1] == "unavailable"
                    or not job.get("completed") or job.get("waited_fence") != job.get("returned_fence")):
                raise ValueError(f"{path}: unavailable or unfenced {event} for {job_id}")
            binding = job["relocations"][method]
            identity = (int(params["dev"]), int(params["inode"]))
            identities = job.setdefault("reconstruction_identities", {})
            if (params["map"] != binding["mapping"] or params["word"] != binding["word"]
                    or not identity[1] or identities.setdefault(event, identity) != identity):
                raise ValueError(f"{path}: inconsistent mapping for {event} on {job_id}")
            payload = bytes.fromhex("".join(tokens[tokens.index("data") + 1:]))
            chunks = job.setdefault(event, {})
            offset = int(params["offset"])
            if len(payload) != int(params["size"]) or offset in chunks:
                raise ValueError(f"{path}: invalid {event} chunk for {job_id}")
            chunks[offset] = payload
    return [job for job in jobs.values()
            if any(job["gather"][i:i + 3] == [0x10100002, 0x200 // 4, 3]
                   for i in range(len(job["gather"]) - 2))]


def analyze(path, frames):
    jobs = read_capture(path)
    if len(jobs) != frames:
        raise ValueError(f"{path}: expected {frames} HEVC submissions, got {len(jobs)}")
    pictures = []
    for index, job in enumerate(jobs):
        if not job.get("completed") or "config.before" not in job or "status.after" not in job:
            raise ValueError(f"{path}: missing submission data or completion evidence for frame {index}")
        setup = job["config.before"]
        status = job["status.after"]
        if word(setup, 0) != 0xc5b70006:
            raise ValueError(f"{path}: unexpected picture setup ABI")
        source = surface(setup, 0x24)
        area = source["coded_width"] * source["coded_height"]
        capacity = word(setup, 0x1a0)
        bits, start = word(status, 8), word(status, 32)
        counts = struct.unpack_from("<6I", status, 40)
        area_from_status = sum(count * pixels for count, pixels in
                               zip(counts, (1024, 1024, 256, 256, 64, 64)))
        report = {"index": word(status, 0), "status": word(status, 4),
                  "type": word(status, 16) & 0xffff, "slices": word(status, 16) >> 16,
                  "bits": bits, "start": start, "last_valid": word(status, 36),
                  "average_qp": word(status, 20) >> 16, "cu_counts": counts}
        if (report["index"] != index or report["status"] != 2 or report["slices"] != 1 or
                bits % 8 or not bits or start + bits // 8 > capacity or area_from_status != area):
            raise ValueError(f"{path}: invalid HEVC completion for frame {index}: {report}")
        pictures.append(report)
    first = jobs[0]
    setup = first["config.before"]
    return {"source": surface(setup, 0x24), "reference": surface(setup, 0x04),
            "reconstructed": surface(setup, 0x44), "idr_relocations": first["relocations"],
            "history_bytes": word(setup, 0x19c), "bitstream_capacity": word(setup, 0x1a0),
            "slice_status_offset": word(setup, 0x1b0),
            "setup_tables": {name: word(setup, offset) for name, offset in
                             (("slice", 0x18c), ("me", 0x190), ("md", 0x194), ("quant", 0x198))},
            "pictures": pictures}



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=8, help="expected submissions per capture")
    parser.add_argument("captures", type=Path, nargs="+")
    args = parser.parse_args()
    if args.frames < 1:
        parser.error("--frames must be positive")
    print(json.dumps({str(path): analyze(path, args.frames) for path in args.captures}, indent=2))


if __name__ == "__main__":
    main()
