#!/usr/bin/env python3
"""Check HEVC NVENC rate settings and persistent state in fenced DRM traces."""

from collections import defaultdict
import gzip
from pathlib import Path
import re
import struct
import sys


def captures(path):
    jobs = defaultdict(dict)
    trace = Path(path)
    open_trace = gzip.open if trace.suffix == ".gz" else open
    with open_trace(trace, "rt") as stream:
        for line in stream:
            if " data " not in line and " gather " not in line:
                continue
            _, _, job, _, tag, detail = line.split(maxsplit=5)
            if tag == "gather":
                mode = re.search(r"10100002 000001c0 ([0-9a-f]{8})", detail)
                if mode:
                    jobs[job]["mode"] = int(mode[1], 16) >> 24
            elif tag.startswith("nvenc.rc.") or (tag == "config.before" and "method=0x710 " in detail):
                if " data " in detail:
                    payload = detail.split(" data ", 1)[1].strip()
                    if payload not in ("no_completion", "unavailable"):
                        jobs[job][tag] = bytes.fromhex(payload)
    return [job for job in jobs.values() if "mode" in job]


def verify_fixed_rate(jobs, vendor, mode, frames, full_chroma_ip=False):
    if len(jobs) != frames or any(job["mode"] != mode for job in jobs):
        raise ValueError(f"expected {frames} HEVC encoder gathers with the requested rate mode")
    reference = next(job["config.before"] for job in vendor if "config.before" in job)
    expected = bytearray(reference[0x74:0xb8])
    if full_chroma_ip:
        for setup in [reference, *(job["config.before"] for job in jobs)]:
            intra, predicted = struct.unpack_from("<II", setup, 0xa4)
            if setup[0x64] & 3 != 3 or predicted != intra - 1:
                raise ValueError("expected a 4:4:4 I/P rate record")
        if expected[2] != 31:
            raise ValueError("unexpected NVIDIA seed for the unused B quantizer")
        expected[2] = 23  # The driver's I/P setup uses this seed for the unused B quantizer.
    if any(job["config.before"][0x74:0xb8] != expected for job in jobs):
        raise ValueError("HEVC firmware rate setup differs from the matching NVIDIA trace")
    observed = jobs[0]["nvenc.rc.before"]
    seed = next(job["nvenc.rc.before"] for job in vendor if "nvenc.rc.before" in job)
    # Bavg starts at the zero center documented by NVIDIA, including in VBR.
    if observed[:0x48] != seed[:0x48] or observed[0x48:0x4c] != bytes(4) or observed[0x4c:] != seed[0x4c:]:
        raise ValueError("unexpected HEVC initial rate state")
    for index, (left, right) in enumerate(zip(jobs, jobs[1:])):
        if left["nvenc.rc.after"] != right["nvenc.rc.before"]:
            raise ValueError(f"picture {index + 1} did not inherit the previous fenced state")


def verify_reset(jobs):
    if len(jobs) != 4 or any(job["mode"] != 18 for job in jobs):
        raise ValueError("expected four CBR submissions")
    peaks = [struct.unpack_from("<I", job["config.before"], 0x98)[0] for job in jobs]
    if peaks != [250000, 250000, 350000, 350000]:
        raise ValueError(f"unexpected queued peak bitrate sequence {peaks}")
    state = [job["nvenc.rc.before"] for job in jobs]
    fullness = [struct.unpack_from("<II", state[index]) for index in (0, 2, 3)]
    if fullness != [(800000, 800000), (1120000, 1120000), (1120000, 1120000)]:
        raise ValueError(f"unexpected initial CPB levels {fullness}")
    if state[1] != jobs[0]["nvenc.rc.after"]:
        raise ValueError("an unchanged request lost the previous fenced state")
    if state[2] == jobs[1]["nvenc.rc.after"] or state[3] != state[2] or state[3] == jobs[2]["nvenc.rc.after"]:
        raise ValueError("the changed settings or explicit reset failed to reseed state")


def main(args):
    if len(args) == 2 and args[0] == "--reset":
        verify_reset(captures(args[1]))
    elif len(args) in (3, 4) and args[2] in ("cbr", "vbr", "vbr-444-ip"):
        frames = int(args[3]) if len(args) == 4 else 96
        verify_fixed_rate(captures(args[0]), captures(args[1]), 18 if args[2] == "cbr" else 17,
                          frames, full_chroma_ip=args[2] == "vbr-444-ip")
    else:
        raise SystemExit("usage: check-hevc-rate-trace.py TRACE VENDOR_TRACE cbr|vbr|vbr-444-ip [FRAMES] or --reset TRACE")


if __name__ == "__main__":
    main(sys.argv[1:])
