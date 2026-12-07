#!/usr/bin/env python3
"""Compare HEVC SPS/PPS syntax and firmware words across vendor presets."""

import argparse
from collections import defaultdict
from pathlib import Path
import re
import runpy
import struct


FIELDS = (
    "log2_min_luma_coding_block_size_minus3",
    "log2_diff_max_min_luma_coding_block_size",
    "cu_qp_delta_enabled_flag",
    "diff_cu_qp_delta_depth",
    "deblocking_filter_control_present_flag",
    "pps_deblocking_filter_disabled_flag",
    "cabac_init_present_flag",
    "num_ref_idx_l0_default_active_minus1",
    "lists_modification_present_flag",
)
OFFSETS = (0x64, 0x68, 0x6c)


def summarize(run, read_capture):
    log = (run / "headers.log").read_text()
    values = []
    for field in FIELDS:
        found = set(re.findall(rf" {field}\s+[01]+ = (-?\d+)$", log, re.M))
        if len(found) != 1:
            raise ValueError(f"{run}: expected one value for {field}, got {sorted(found)}")
        values.append(found.pop())
    jobs = read_capture(run / "vendor.drm")
    if len(jobs) != 8 or not all(job.get("completed") for job in jobs):
        raise ValueError(f"{run}: expected eight completed NVENC submissions")
    setups = [job["config.before"] for job in jobs]
    words, = {tuple(struct.unpack_from("<I", setup, offset)[0] for offset in OFFSETS)
              for setup in setups}
    print(run.name, *values, *(hex(word) for word in words), sep="\t")
    return [tuple(word for word, in struct.iter_unpack("<I", setup)) for setup in setups]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture_dir", type=Path)
    args = parser.parse_args()
    read_capture = runpy.run_path(Path(__file__).with_name("summarize-hevc-nvenc.py"))["read_capture"]
    print("case", *FIELDS, *(hex(offset) for offset in OFFSETS), sep="\t")
    captures = {}
    for profile in ("main", "main10"):
        for preset in ("ultrafast", "fast", "medium", "slow"):
            case = f"{profile}-{preset}"
            captures[case] = summarize(args.capture_dir / case, read_capture)
    print("\nprofile\toffset\tchanged_frames\tfirst_fast_word\tfirst_medium_word")
    for profile in ("main", "main10"):
        changes = defaultdict(list)
        for fast, medium in zip(captures[f"{profile}-fast"], captures[f"{profile}-medium"], strict=True):
            for index, (a, b) in enumerate(zip(fast, medium, strict=True)):
                if a != b:
                    changes[index * 4].append((a, b))
        for offset, pairs in sorted(changes.items()):
            a, b = pairs[0]
            print(profile, f"{offset:#x}", len(pairs), f"{a:#010x}", f"{b:#010x}", sep="\t")


if __name__ == "__main__":
    main()
