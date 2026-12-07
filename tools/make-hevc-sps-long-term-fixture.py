#!/usr/bin/env python3
"""Move inline HEVC long-term references into an SPS table without changing pictures."""

import argparse
from pathlib import Path
import re


FIELD = re.compile(r"\]\s+(\d+)\s+(\S+)\s+([01]+) = (-?\d+)$")
START = re.compile(rb"(\x00\x00(?:\x00)?\x01)")
ESCAPE = re.compile(rb"\x00\x00(?=[\x00-\x03])")
UNESCAPE = re.compile(rb"\x00\x00\x03(?=[\x00-\x03])")


def trace_sections(trace):
    sps, pps, slices = [], [], []
    fields = None
    for line in trace.splitlines():
        if line.endswith("Sequence Parameter Set"):
            fields = {}
            sps.append(fields)
        elif line.endswith("Picture Parameter Set"):
            fields = {}
            pps.append(fields)
        elif line.endswith("Slice Segment Header"):
            fields = {}
            slices.append(fields)
        elif line.endswith(("NAL Unit Header", "Video Parameter Set")):
            fields = None
        elif fields is not None and (match := FIELD.search(line)):
            offset, name, bits, value = match.groups()
            fields[name] = int(offset), bits, int(value)
    return sps, pps, slices


def ue(value):
    bits = f"{value + 1:b}"
    return "0" * (len(bits) - 1) + bits


def pack(bits):
    aligned = bits + "0" * (-len(bits) % 8)
    return bytes(int(aligned[i:i + 8], 2) for i in range(0, len(aligned), 8))


def long_refs(fields):
    count = fields.get("num_long_term_pics", (0, "", 0))[2]
    return [(fields[f"poc_lsb_lt[{i}]"][2], fields[f"used_by_curr_pic_lt_flag[{i}]"][2])
            for i in range(count)]


def reference_modifiers(fields, defaults, original, selected):
    kind = fields["slice_type"][2]
    if kind == 2:
        return 0, ""
    if fields["short_term_ref_pic_set_sps_flag"][2]:
        raise ValueError("mixed fixture needs inline short-term reference sets")
    short = sum(value for name, (_, _, value) in fields.items()
                if name.startswith(("used_by_curr_pic_s0_flag[", "used_by_curr_pic_s1_flag[")))
    total = short + len(original)
    count_fields = ("num_ref_idx_active_override_flag", "num_ref_idx_l0_active_minus1",
                    "num_ref_idx_l1_active_minus1")
    offset, encoding, _ = max(fields[name] for name in count_fields if name in fields)
    if total <= 1:
        return offset + len(encoding), ""
    width = (total - 1).bit_length()

    def entry(n):
        index = n % total
        return index if index < short else short + selected.index(original[index - short])

    modifiers = ""
    for which in range(2 if kind == 0 else 1):
        name = f"num_ref_idx_l{which}_active_minus1"
        active = 1 + fields.get(name, (0, "", defaults[which]))[2]
        modifiers += "1" + "".join(f"{entry(n):0{width}b}" for n in range(active))
    return offset + len(encoding), modifiers


def rewrite_slice(rbsp, fields, table, defaults):
    alignment = fields["alignment_bit_equal_to_one"][0]
    header = "".join(f"{byte:08b}" for byte in rbsp[:alignment // 8 + 1])
    if header[alignment] != "1":
        raise ValueError("slice alignment disagrees with the trace")
    start, _, count = fields.get("num_long_term_pics", (0, "", 0))
    refs = long_refs(fields)
    order = list(range(len(refs)))
    sps_count = count
    if defaults is not None and count >= 3 and not any(
            fields[f"delta_poc_msb_present_flag[{i}]"][2] for i in order):
        # With no MSB-cycle flags, moving the final entry between the SPS
        # and inline groups has no effect on cycle accumulation.
        sps_count -= 1
        order = list(reversed(order[:sps_count])) + order[sps_count:]
    width = (len(table) - 1).bit_length()
    replacement = ue(sps_count) + ue(count - sps_count) if start else ""
    end = start + len(ue(count)) if start else 0
    for n, i in enumerate(order):
        offset, flag, present = fields[f"delta_poc_msb_present_flag[{i}]"]
        cycle = fields[f"delta_poc_msb_cycle_lt[{i}]"][1] if present else ""
        if n < sps_count:
            replacement += f"{table.index(refs[i]):0{width}b}"
        else:
            inline_at = fields[f"poc_lsb_lt[{i}]"][0]
            replacement += header[inline_at:offset]
        replacement += flag + cycle
        end = max(end, offset + len(flag) + len(cycle))
    if (start and header[start:start + len(ue(count))] != ue(count)) or end > alignment:
        raise ValueError("long-term syntax disagrees with the trace")

    if defaults is not None:
        original = [i for i, ref in enumerate(refs) if ref[1]]
        selected = [i for i in order if refs[i][1]]
        insertion, modifiers = reference_modifiers(fields, defaults, original, selected)
        if modifiers:
            if not end <= insertion <= alignment:
                raise ValueError("reference list modifier is outside the slice header")
            header = header[:insertion] + modifiers + header[insertion:]
            alignment += len(modifiers)
    changed = header[:start] + replacement + header[end:alignment]
    # The CABAC payload starts at the original byte-aligned boundary.
    original_alignment = fields["alignment_bit_equal_to_one"][0]
    return pack(changed + "1") + rbsp[original_alignment // 8 + 1:]


def fixtures(source, trace, pictures, mixed_lists):
    sps, pps, slices = trace_sections(trace)
    selected = slices[:pictures]
    if not sps or len(selected) != pictures or any(not f["first_slice_segment_in_pic_flag"][2] for f in selected):
        raise ValueError("expected complete pictures with one slice each")
    settings = {(fields["num_long_term_ref_pics_sps"], fields["log2_max_pic_order_cnt_lsb_minus4"][2])
                for fields in sps}
    if len(settings) != 1:
        raise ValueError("expected one SPS long-term table layout")
    ((offset, encoding, count), poc_minus4), = settings
    table = sorted({ref for fields in selected for ref in long_refs(fields)})
    if encoding != "1" or count != 0 or not 2 <= len(table) <= 32:
        raise ValueError("fixture requires an initially empty SPS table and 2–32 distinct entries")
    if any("num_long_term_sps" in fields for fields in selected) or not any(len(long_refs(f)) >= 2 for f in selected):
        raise ValueError("fixture must select multiple originally inline long-term references")
    poc_bits = poc_minus4 + 4
    sps_entries = ue(len(table)) + "".join(f"{poc:0{poc_bits}b}{used}" for poc, used in table)

    defaults = None
    pps_offset = None
    if mixed_lists:
        pps_settings = {(fields["lists_modification_present_flag"],
                         fields["num_ref_idx_l0_default_active_minus1"][2],
                         fields["num_ref_idx_l1_default_active_minus1"][2]) for fields in pps}
        if len(pps_settings) != 1:
            raise ValueError("mixed fixture needs one PPS list layout")
        ((pps_offset, flag, enabled), l0, l1), = pps_settings
        if flag != "0" or enabled:
            raise ValueError("mixed fixture expects initially disabled list modification")
        defaults = l0, l1

    stream = START.split(source)
    if stream[0]:
        raise ValueError("expected Annex B input")
    original, changed = bytearray(), bytearray()
    index = 0
    for start, nal in zip(stream[1::2], stream[2::2], strict=True):
        kind = (nal[0] >> 1) & 63
        original.extend(start + nal)
        if kind == 33:
            bits = "".join(f"{byte:08b}" for byte in UNESCAPE.sub(b"\x00\x00", nal)).rstrip("0")
            if bits[offset] != "1":
                raise ValueError("SPS header disagrees with the trace")
            updated = pack(bits[:offset] + sps_entries + bits[offset + 1:])
            nal = ESCAPE.sub(b"\x00\x00\x03", updated)
        elif kind == 34 and pps_offset is not None:
            rbsp = bytearray(UNESCAPE.sub(b"\x00\x00", nal))
            rbsp[pps_offset // 8] |= 1 << (7 - pps_offset % 8)
            nal = ESCAPE.sub(b"\x00\x00\x03", rbsp)
        elif kind <= 31:
            updated = rewrite_slice(UNESCAPE.sub(b"\x00\x00", nal), selected[index], table, defaults)
            nal = ESCAPE.sub(b"\x00\x00\x03", updated)
            index += 1
        changed.extend(start + nal)
        if index == pictures:
            return original, changed
    raise ValueError("source ended before the requested picture count")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("trace_headers", type=Path)
    parser.add_argument("reference_prefix", type=Path)
    parser.add_argument("sps_variant", type=Path)
    parser.add_argument("--pictures", type=int, default=30)
    parser.add_argument("--mixed-lists", action="store_true",
                        help="mix inline and SPS references, preserving effective lists with explicit modifiers")
    args = parser.parse_args()
    original, changed = fixtures(args.source.read_bytes(), args.trace_headers.read_text(),
                                 args.pictures, args.mixed_lists)
    args.reference_prefix.write_bytes(original)
    args.sps_variant.write_bytes(changed)


if __name__ == "__main__":
    main()
