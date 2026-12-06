#!/usr/bin/env python3
"""Check HEVC SPS timing in a trace_headers log."""

from fractions import Fraction
from pathlib import Path
import re
import sys


def main(path, fps):
    ratio = Fraction(fps)
    expected = {
        "vui_parameters_present_flag": 1,
        "vui_timing_info_present_flag": 1,
        "vui_num_units_in_tick": ratio.denominator,
        "vui_time_scale": ratio.numerator,
        "vui_hrd_parameters_present_flag": 0,
    }
    trace = Path(path).read_text()
    for field, value in expected.items():
        observed = {int(match) for match in re.findall(rf" {field} +[01]+ = (\d+)", trace)}
        if observed != {value}:
            raise SystemExit(f"{path}: {field} expected {value}, observed {sorted(observed)}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: check-hevc-sps-timing.py TRACE_HEADERS_LOG FPS")
    main(*sys.argv[1:])
