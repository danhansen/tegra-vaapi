#!/usr/bin/env python3
"""Add explicit HEVC reference-list entries to a synthetic Annex B stream."""

import argparse
from pathlib import Path
import re


def trace_fields(trace):
    slices = []
    pps_offsets = set()
    field = re.compile(r"\]\s+(\d+)\s+(\S+)\s+([01]+) = (-?\d+)$")
    for line in trace.splitlines():
        if line.endswith("Slice Segment Header"):
            slices.append({})
        if match := field.search(line):
            offset, name, encoding, value = match.groups()
            entry = (int(offset), encoding, int(value))
            if name == "lists_modification_present_flag":
                if entry[2]:
                    raise ValueError("input already enables list modification")
                pps_offsets.add(entry[0])
            if slices:
                slices[-1][name] = entry
    if len(pps_offsets) != 1:
        raise ValueError("expected one PPS list flag position")
    return pps_offsets.pop(), slices


def rewrite_slice(rbsp, fields, changed):
    kind = fields["slice_type"][2]
    total = sum(value for name, (_, _, value) in fields.items()
                if name.startswith(("used_by_curr_pic_s0_flag[", "used_by_curr_pic_s1_flag[")))
    if kind == 2 or total < 2:
        return rbsp
    if fields["short_term_ref_pic_set_sps_flag"][2]:
        raise ValueError("fixture must use explicit short-term sets")
    counts = [fields.get(f"num_ref_idx_l{i}_active_minus1", (0, "", 0))[2] + 1
              for i in range(2 if kind == 0 else 1)]
    count_fields = ("num_ref_idx_active_override_flag", "num_ref_idx_l0_active_minus1",
                    "num_ref_idx_l1_active_minus1")
    offset, encoding, _ = max(fields[name] for name in count_fields if name in fields)
    insertion = offset + len(encoding)
    alignment = fields["alignment_bit_equal_to_one"][0]
    header = "".join(f"{byte:08b}" for byte in rbsp[:alignment // 8 + 1])
    if not insertion <= alignment or header[alignment] != "1":
        raise ValueError("slice header disagrees with trace offsets")

    width = (total - 1).bit_length()
    # With multiple slices, keep the default order in the later slices.
    # This makes the choice of list observably local to each slice.
    if fields["first_slice_segment_in_pic_flag"][2]:
        entries = "".join("1" + "".join(f"{(i + 1) % total:0{width}b}" for i in range(count))
                          for count in counts)
        changed.add(kind)
    else:
        entries = "0" * len(counts)
    header = header[:insertion] + entries + header[insertion:alignment] + "1"
    header += "0" * (-len(header) % 8)
    return bytes(int(header[i:i + 8], 2) for i in range(0, len(header), 8)) + rbsp[alignment // 8 + 1:]


def rewrite(source, trace):
    pps_bit, slices = trace_fields(trace)
    stream = re.split(rb"(\x00\x00(?:\x00)?\x01)", source)
    changed = set()
    slice_index = 0
    for i in range(2, len(stream), 2):
        nal = stream[i]
        kind = (nal[0] >> 1) & 63
        if kind > 31 and kind != 34:
            continue
        rbsp = re.sub(rb"\x00\x00\x03(?=[\x00-\x03])", b"\x00\x00", nal)
        if kind == 34:
            mask = 1 << (7 - pps_bit % 8)
            if rbsp[pps_bit // 8] & mask:
                raise ValueError("PPS header disagrees with trace offsets")
            rbsp = rbsp[:pps_bit // 8] + bytes([rbsp[pps_bit // 8] | mask]) + rbsp[pps_bit // 8 + 1:]
        else:
            rbsp = rewrite_slice(rbsp, slices[slice_index], changed)
            slice_index += 1
        stream[i] = re.sub(rb"\x00\x00(?=[\x00-\x03])", b"\x00\x00\x03", rbsp)
    if slice_index != len(slices) or changed != {0, 1}:
        raise ValueError("input must exercise explicit list modification in both B and P slices")
    return b"".join(stream)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("trace_headers", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(rewrite(args.source.read_bytes(), args.trace_headers.read_text()))


if __name__ == "__main__":
    main()
