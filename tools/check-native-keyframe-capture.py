#!/usr/bin/env python3
"""Verify guarded native VP8/VP9 key-picture captures against retained references."""

import argparse
import errno
import hashlib
import json
from pathlib import Path
import struct


SUBMIT_COMMANDS = {0x6448, 0x6454}

# Capture windows for the archived 1280x720 VP8 and 320x240 VP9 keys.
VP8_BINDINGS = {
    "config": (0x404, 192, 0),
    "stream": (0x408, 57344, 0),
    "status": (0x424, 64, 0),
    "probabilities": (0x540, 19200, 0),
    "history": (0x418, 42240, 19200),
}
VP9_BINDINGS = {
    "config": (0x404, 256, 0),
    "stream": (0x408, 12288, 0),
    "status": (0x424, 64, 0),
    "probabilities": (0x5c0, 3744, 0),
    "counts": (0x5c4, 13264, 0),
    "tiles": (0x5d0, 1792, 0),
}


def metadata(fields):
    result = dict(field.split("=", 1) for field in fields)
    if len(result) != len(fields):
        raise ValueError("duplicate trace metadata")
    return result


def read_jobs(path):
    jobs = {}
    with path.open() as trace:
        for line in trace:
            _, _, job_id, _, kind, *fields = line.split()
            if kind == "ioctl.end":
                request = int(metadata(fields)["request"], 16)
                if (request & 0xffff) not in SUBMIT_COMMANDS:
                    continue
            elif kind not in {"submit.begin", "submit.return", "gather", "reloc", "diagnostic_wait.end"}:
                if not kind.endswith((".before", ".after")):
                    continue
            records = jobs.setdefault(job_id, {})
            if kind == "reloc":
                relocation = metadata(fields)
                kind = f"reloc.{relocation['word']}"
            if kind in records:
                raise ValueError(f"{path}: duplicate {kind} for {job_id}")
            records[kind] = fields
    return jobs


def read_binding(job, kind, bindings):
    method, size, offset = bindings[kind.split(".")[0]]
    fields = job[kind]
    end = fields.index("data")
    info = metadata(fields[:end])
    if (int(info["method"], 16), int(info["size"]), int(info["offset"])) != (method, size, offset):
        raise ValueError(f"{kind}: unexpected method, size or offset")
    word = int(info["word"])
    gather = job["gather"]
    relocation = metadata(job[f"reloc.{word}"])
    if (not 2 <= word < len(gather) or
            tuple(int(command, 16) for command in gather[word - 2:word]) != (0x10100002, method // 4) or
            int(relocation["mapping"]) != int(info["map"]) or int(relocation["offset"]) != offset or
            relocation["shift"] != "8"):
        raise ValueError(f"{kind}: capture does not agree with the gather and relocation")
    return fields[end + 1:], size


def payload(job, kind, bindings):
    raw, size = read_binding(job, kind, bindings)
    result = bytes.fromhex("".join(raw))
    if len(result) != size:
        raise ValueError(f"{kind}: unexpected capture size {len(result)}")
    return result


def check_gather(job, codec):
    gather = job["gather"]
    if len(gather) != int(metadata(job["submit.begin"])["words"]):
        raise ValueError("incomplete gather")
    codecs = [int(gather[word + 2], 16) for word in range(len(gather) - 2)
              if gather[word:word + 2] == ["10100002", "00000080"]]
    if codecs != [codec]:
        raise ValueError("unexpected gather codec")


def guarded_job(path, codec, bindings, expected_after):
    jobs = read_jobs(path)
    if len(jobs) != 1:
        raise ValueError(f"{path}: expected one job, found {len(jobs)}")
    job = next(iter(jobs.values()))
    check_gather(job, codec)
    result = metadata(job["submit.return"])
    ioctl = metadata(job["ioctl.end"])
    canceled = "-1", str(errno.ECANCELED)
    if ((result.get("rc"), result.get("errno")) != canceled or result.get("blocked") != "1" or
            (ioctl.get("rc"), ioctl.get("errno")) != canceled or "diagnostic_wait.end" in job):
        raise ValueError(f"{path}: submit was not blocked by the observer")
    recorded_after = {kind for kind in job if kind.endswith(".after")}
    if expected_after != recorded_after or any(
            read_binding(job, kind, bindings)[0] != ["unavailable"] for kind in recorded_after):
        raise ValueError(f"{path}: expected only unavailable post-submit payloads")
    return job


def require_bytes(label, actual, expected, padded=False):
    if padded:
        expected = expected.ljust(len(actual), b"\0")
    if actual != expected:
        raise ValueError(f"{label}: byte comparison failed")
    return {"bytes": len(actual), "sha256": hashlib.sha256(actual).hexdigest()}


def verify_vp8(args):
    job = guarded_job(args.vp8_trace, 5, VP8_BINDINGS,
                      {"status.after", "config.after", "probabilities.after", "history.after"})
    ivf = args.vp8_ivf.read_bytes()
    if ivf[:12] != b"DKIF\0\0\x20\0VP80":
        raise ValueError("invalid VP8 IVF header")
    size = struct.unpack_from("<I", ivf, 32)[0]
    frame = ivf[44:44 + size]
    if len(frame) != size or len(frame) <= 10 or frame[0] & 1 or frame[3:6] != b"\x9d\x01\x2a":
        raise ValueError("expected a complete VP8 key picture")

    setup = args.vp8_setup.read_bytes()[:192]
    seed = args.vp8_seed.read_bytes()
    if len(seed) != 1228:
        raise ValueError("invalid VP8 entropy bootstrap size")
    history = payload(job, "history.before", VP8_BINDINGS)
    return {
        "setup": require_bytes("VP8 setup", payload(job, "config.before", VP8_BINDINGS), setup),
        "stream": require_bytes("VP8 stream", payload(job, "stream.before", VP8_BINDINGS), frame[10:], padded=True),
        "seed": require_bytes("VP8 seed", payload(job, "probabilities.before", VP8_BINDINGS), seed, padded=True),
        "history": require_bytes("VP8 history", history, b"", padded=True),
    }


def verify_vp9(args):
    job = guarded_job(args.vp9_trace, 9, VP9_BINDINGS, {"status.after", "counts.after"})
    vendor_id = json.loads(args.vp9_manifest.read_text())["8"]["keyframe_job"]
    vendor = read_jobs(args.vp9_vendor)[vendor_id]
    check_gather(vendor, 9)
    vendor_bindings = {**VP9_BINDINGS, "stream": (0x408, 65536, 0)}
    setup = payload(vendor, "config.before", vendor_bindings)
    if (not setup[0x68] & 1 or "rc=0" not in vendor["submit.return"] or
            "rc=0" not in vendor["ioctl.end"] or "completed=1" not in vendor["diagnostic_wait.end"]):
        raise ValueError("expected a successful vendor VP9 key submission")
    stream_length = struct.unpack_from("<I", setup, 0x30)[0]
    vendor_stream = payload(vendor, "stream.before", vendor_bindings)
    if not 0 < stream_length <= len(vendor_stream):
        raise ValueError("vendor VP9 stream capture is incomplete")
    result = {"stream": require_bytes("VP9 stream", payload(job, "stream.before", VP9_BINDINGS),
                                     vendor_stream[:stream_length], padded=True)}
    for kind in ("config.before", "probabilities.before", "tiles.before"):
        result[kind] = require_bytes(f"VP9 {kind}", payload(job, kind, VP9_BINDINGS),
                                     payload(vendor, kind, vendor_bindings))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("vp8-trace", "vp8-ivf", "vp8-setup", "vp8-seed", "vp9-trace", "vp9-vendor", "vp9-manifest"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps({"vp8": verify_vp8(args), "vp9": verify_vp9(args)}, indent=2))
    except (KeyError, OSError, ValueError, struct.error) as error:
        parser.exit(1, f"capture comparison failed: {error}\n")


if __name__ == "__main__":
    main()
