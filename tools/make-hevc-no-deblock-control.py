#!/usr/bin/env python3
"""Switch off deblocking in a vendor fast-preset fixture for software decoding."""

import argparse
from pathlib import Path
import runpy


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("trace_headers", type=Path)
    parser.add_argument("software_control", type=Path)
    parser.add_argument("--pictures", type=int, default=8)
    args = parser.parse_args()
    tools = Path(__file__).parent
    syntax = runpy.run_path(tools / "make-hevc-sps-long-term-fixture.py")
    escaping = runpy.run_path(tools / "signal-hevc-444-fixture.py")
    _, pictures, slices = syntax["trace_sections"](args.trace_headers.read_text())
    if args.pictures < 1 or len(slices) != args.pictures or not all(
        fields.get("slice_sao_luma_flag", (0, "", 0))[2] or fields.get("slice_sao_chroma_flag", (0, "", 0))[2]
        for fields in slices
    ):
        raise ValueError("expected the requested slices with SAO retaining the loop-filter-across-slices syntax")
    offsets = set()
    for fields in pictures:
        flag, encoding, disabled = fields["pps_deblocking_filter_disabled_flag"]
        if (encoding != "0" or disabled or fields["deblocking_filter_override_enabled_flag"][2]
                or fields["pps_beta_offset_div2"] != (flag + 1, "1", 0)
                or fields["pps_tc_offset_div2"] != (flag + 2, "1", 0)):
            raise ValueError("expected enabled PPS deblocking with zero offsets and no override")
        offsets.add(flag)
    offset, = offsets
    units = syntax["START"].split(args.source.read_bytes())
    rewritten = 0
    for i in range(2, len(units), 2):
        nal = units[i]
        if len(nal) < 2 or (nal[0] >> 1) & 63 != 34:
            continue
        rbsp = nal[:2] + escaping["unescape"](nal[2:])
        bits = "".join(f"{byte:08b}" for byte in rbsp).rstrip("0")
        if bits[offset - 1:offset + 3] != "0011" or len(bits) <= offset + 3:
            raise ValueError("PPS payload disagrees with its trace")
        encoded = syntax["pack"](bits[:offset] + "1" + bits[offset + 3:])
        units[i] = encoded[:2] + escaping["escape"](encoded[2:])
        rewritten += 1
    if rewritten != 1:
        raise ValueError("expected one PPS NAL in the source")
    args.software_control.write_bytes(b"".join(units))


if __name__ == "__main__":
    main()
