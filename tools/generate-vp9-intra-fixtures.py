#!/usr/bin/env python3
"""Make hidden intra-only VP9 pictures from lossless key-frame payloads."""

import argparse
import os
from pathlib import Path
import re
import runpy
import subprocess


ivf = runpy.run_path(str(Path(__file__).with_name("add-vp9-show-existing.py")))


def key_fields(trace, field):
    pattern = rf"\]\s+(\d+)\s+{re.escape(field)}\s+[01]+\s*=\s*(-?\d+)"
    matches = [(int(offset), int(value)) for offset, value in re.findall(pattern, trace)]
    if len(matches) != 2:
        raise ValueError(f"expected two occurrences of {field}")
    return matches


def bits(packet):
    return "".join(f"{byte:08b}" for byte in packet)


def pack(header, payload):
    header += "0" * (-len(header) % 8)
    return int(header, 2).to_bytes(len(header) // 8, "big") + payload


def generate(output, depth, environment):
    profile = 0 if depth == 8 else 2
    pixel_format = "yuv420p" if depth == 8 else "yuv420p10le"
    source = output / f"{depth}.keys.ivf"
    ffmpeg = ["ffmpeg", "-nostdin", "-hide_banner"]
    subprocess.run(ffmpeg + ["-v", "error", "-xerror", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=24",
                              "-vf", f"format={pixel_format}", "-threads:v", "1", "-c:v", "libvpx-vp9",
                              "-profile:v", str(profile), "-lossless", "1", "-g", "1", "-lag-in-frames", "0",
                              "-auto-alt-ref", "0", "-frame-parallel", "1", "-frames:v", "2", "-f", "ivf", source],
                   env=environment, check=True)
    trace = subprocess.run(ffmpeg + ["-v", "info", "-i", source, "-map", "0:v:0", "-c", "copy", "-bsf:v",
                                      "trace_headers", "-f", "null", "-"], capture_output=True,
                           text=True, env=environment, check=True).stderr
    (output / f"{depth}.keys.headers").write_text(trace)
    if any(value != 0 for _, value in key_fields(trace, "frame_type")):
        raise ValueError("input must contain two key frames")
    if any(value != 0 for _, value in key_fields(trace, "error_resilient_mode")):
        raise ValueError("fixture encoder must emit ordinary key frames")
    refresh, second_refresh = [position for position, _ in key_fields(trace, "refresh_frame_context")]
    width = key_fields(trace, "frame_width_minus_1")[1][0]
    context = key_fields(trace, "frame_context_idx")[1][0]
    end = key_fields(trace, "header_size_in_bytes")[1][0] + 16
    data = source.read_bytes()
    key, donor = ivf["read_ivf"](data)
    donor_bits = bits(donor)
    # Keep context 0 at its defaults for all four reset modes.
    initial = bytearray(key)
    initial[refresh // 8] &= ~(1 << (7 - refresh % 8))
    # Profile 0 intra-only pictures omit color fields. Profile 2 retains them.
    color = donor_bits[32:width] if profile else ""
    sync = donor_bits[8:32]
    show_old = bytes([0x88 | (donor[0] & 0x30), 0])
    show_new = bytes([0x8D | (donor[0] & 0x30)])
    payload = donor[(end + 7) // 8:]

    for reset in (0, 1, 2, 3, "resilient"):
        resilient = reset == "resilient"
        prefix = donor_bits[:5] + ("1011" if resilient else "1001" + f"{reset:02b}")
        new_header = (prefix + sync + color + "00100000" + donor_bits[width:second_refresh] +
                      ("" if resilient else donor_bits[second_refresh:context]) + "10" + donor_bits[context + 2:end])
        intra = pack(new_header, payload)
        # Exercise indexed packets with two presentations. The old reference
        # remains slot zero and the hidden picture updates only slot five.
        packet = ivf["bundle"]([intra, show_old, show_new])
        packets = [initial, packet]
        (output / f"{depth}.{reset}.ivf").write_bytes(ivf["write_ivf"](data, packets))
        (output / f"{depth}.{reset}.split.ivf").write_bytes(
            ivf["write_ivf"](data, [initial, intra, show_old[:1], show_new]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(mode=0o700)
    (output / "tmp").mkdir(mode=0o700)
    environment = {**os.environ, "TMPDIR": str(output / "tmp")}
    for depth in (8, 10):
        generate(output, depth, environment)


if __name__ == "__main__":
    main()
