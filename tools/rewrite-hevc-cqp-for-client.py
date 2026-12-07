#!/usr/bin/env python3
"""Verify a captured FFmpeg CQP header using untouched Xavier CABAC payloads."""

import argparse
from pathlib import Path
import runpy
import subprocess


def syntax_value(fields, name, default=None):
    return fields[name][2] if name in fields else default


def one_parameter_set(records):
    if not records:
        raise ValueError("missing parameter set in trace")
    values = [[(name, field[2]) for name, field in record.items()] for record in records]
    if any(item != values[0] for item in values[1:]):
        raise ValueError("changing parameter sets are outside the fixture")
    return records[0]



def trace_input(ffmpeg, path, header_only=False):
    result = subprocess.run(
        [ffmpeg, "-nostdin", "-hide_banner", "-v", "info", "-f", "hevc", "-i", path,
         "-map", "0:v:0", "-c:v", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"],
        text=True, capture_output=True,
    )
    if result.returncode and (not header_only or "dimensions not set" not in result.stderr):
        raise ValueError(f"could not trace {path}: {result.stderr[-1000:]}")
    return result.stderr


def validate_vps(trace, pattern, profile):
    records = []
    fields = None
    for line in trace.splitlines():
        if line.endswith("Video Parameter Set"):
            fields = {}
            records.append(fields)
        elif line.endswith(("NAL Unit Header", "Sequence Parameter Set", "Picture Parameter Set", "Slice Segment Header")):
            fields = None
        elif fields is not None and (match := pattern.search(line)):
            offset, name, bits, value = match.groups()
            fields[name] = int(offset), bits, int(value)
    vps = one_parameter_set(records)
    required = {
        "vps_video_parameter_set_id": 0, "vps_max_layers_minus1": 0,
        "vps_max_sub_layers_minus1": 0, "vps_extension_flag": 0,
        "general_profile_idc": profile, "general_tier_flag": 0,
        "vps_max_dec_pic_buffering_minus1[0]": 1, "vps_max_num_reorder_pics[0]": 0,
    }
    if any(syntax_value(vps, name) != value for name, value in required.items()):
        raise ValueError("unexpected VPS layer, profile or decoded-picture limits")

def sps_tools(fields):
    reference_fields = {
        "log2_max_pic_order_cnt_lsb_minus4", "sps_sub_layer_ordering_info_present_flag",
        "num_short_term_ref_pic_sets", "num_negative_pics", "num_positive_pics",
        "delta_poc_s0_minus1[0]", "used_by_curr_pic_s0_flag[0]",
    }
    start = fields["sps_seq_parameter_set_id"][0]
    end = fields["vui_parameters_present_flag"][0]
    geometry_and_tools = {
        name: value for name, (offset, _, value) in fields.items()
        if start <= offset < end and name not in reference_fields
    }
    for name in ("sps_video_parameter_set_id", "sps_max_sub_layers_minus1",
                 "sps_temporal_id_nesting_flag", "general_profile_idc", "general_tier_flag",
                 "sps_extension_present_flag"):
        geometry_and_tools[name] = syntax_value(fields, name)
    return geometry_and_tools


def pps_tools(fields):
    syntax_only = {
        "init_qp_minus26", "deblocking_filter_control_present_flag",
        "deblocking_filter_override_enabled_flag", "pps_deblocking_filter_disabled_flag",
        "pps_beta_offset_div2", "pps_tc_offset_div2",
    }
    return {name: value for name, (_, _, value) in fields.items()
            if name not in syntax_only and not name.startswith("rbsp_")}


def validate_sets(source, client):
    source_sps, source_pps = (one_parameter_set(records) for records in source[:2])
    client_sps, client_pps = (one_parameter_set(records) for records in client[:2])
    if sps_tools(source_sps) != sps_tools(client_sps) or pps_tools(source_pps) != pps_tools(client_pps):
        raise ValueError("client parameter sets change the coded geometry or decode tools")
    for sps in (source_sps, client_sps):
        required = {
            "sps_seq_parameter_set_id": 0, "sps_video_parameter_set_id": 0,
            "sps_max_sub_layers_minus1": 0, "chroma_format_idc": 1,
            "sps_max_dec_pic_buffering_minus1[0]": 1,
            "long_term_ref_pics_present_flag": 0, "sps_temporal_mvp_enabled_flag": 0,
            "log2_min_luma_coding_block_size_minus3": 1,
            "log2_diff_max_min_luma_coding_block_size": 1,
            "sample_adaptive_offset_enabled_flag": 1,
            "sps_max_num_reorder_pics[0]": 0,
            "sps_extension_present_flag": 0,
        }
        if any(syntax_value(sps, name) != value for name, value in required.items()):
            raise ValueError("expected the native single-layer 16×16-minimum-CU I/P mode")
    for pps in (source_pps, client_pps):
        for name in ("deblocking_filter_override_enabled_flag", "pps_deblocking_filter_disabled_flag",
                     "pps_beta_offset_div2", "pps_tc_offset_div2"):
            if syntax_value(pps, name, 0):
                raise ValueError("different deblocking reconstruction is outside the fixture")
        required = {
            "pps_pic_parameter_set_id": 0, "pps_seq_parameter_set_id": 0,
            "num_ref_idx_l0_default_active_minus1": 0, "cu_qp_delta_enabled_flag": 0,
            "pps_loop_filter_across_slices_enabled_flag": 1, "pps_extension_present_flag": 0,
            "dependent_slice_segments_enabled_flag": 0, "output_flag_present_flag": 0,
            "num_extra_slice_header_bits": 0, "cabac_init_present_flag": 0,
            "weighted_pred_flag": 0, "weighted_bipred_flag": 0, "tiles_enabled_flag": 0,
            "entropy_coding_sync_enabled_flag": 0, "pps_slice_chroma_qp_offsets_present_flag": 0,
            "transquant_bypass_enabled_flag": 0, "slice_segment_header_extension_present_flag": 0,
        }
        if any(syntax_value(pps, name) != value for name, value in required.items()):
            raise ValueError("expected the native no-delta CQP picture tools")
    source_refs = {
        "log2_max_pic_order_cnt_lsb_minus4": 4, "num_short_term_ref_pic_sets": 1,
        "num_negative_pics": 1, "num_positive_pics": 0, "delta_poc_s0_minus1[0]": 0,
        "used_by_curr_pic_s0_flag[0]": 1,
    }
    if any(syntax_value(source_sps, name) != value for name, value in source_refs.items()):
        raise ValueError("expected the native one-predecessor SPS reference")
    if (syntax_value(client_sps, "num_short_term_ref_pic_sets") != 0 or
            syntax_value(client_sps, "log2_max_pic_order_cnt_lsb_minus4") != 8):
        raise ValueError("expected FFmpeg's explicit references and 12-bit POC")
    if source_pps["init_qp_minus26"][2] != 0:
        raise ValueError("expected native CQP initialization at QP 26")
    return 26 + client_pps["init_qp_minus26"][2]


def slice_header(nal, size):
    """Return unescaped header bytes and the untouched escaped slice payload."""
    raw = bytearray(nal[:2])
    offset, zeros = 2, 0
    while len(raw) < size:
        if offset >= len(nal):
            raise ValueError("truncated HEVC header")
        value = nal[offset]
        offset += 1
        if zeros == 2 and value <= 3:
            if value != 3 or offset >= len(nal) or nal[offset] > 3:
                raise ValueError("invalid HEVC header emulation prevention")
            value = nal[offset]
            offset += 1
            zeros = 0
        raw.append(value)
        zeros = zeros + 1 if value == 0 else 0
    if not raw[-1] or offset >= len(nal):
        raise ValueError("expected a nonzero alignment byte and slice payload")
    return raw, nal[offset:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("client_headers", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rewriter", type=Path, required=True, help="tegra-hevc-cqp-slice binary")
    parser.add_argument("--ffmpeg", type=Path, required=True, help="FFmpeg with trace_headers")
    args = parser.parse_args()
    tools = Path(__file__).parent
    syntax = runpy.run_path(tools / "make-hevc-sps-long-term-fixture.py")
    source_trace = trace_input(args.ffmpeg, args.source)
    client_trace = trace_input(args.ffmpeg, args.client_headers, header_only=True)
    source, target = [syntax["trace_sections"](trace) for trace in (source_trace, client_trace)]
    client_initial_qp = validate_sets(source, target)
    profile = source[0][0]["general_profile_idc"][2]
    for trace in (source_trace, client_trace):
        validate_vps(trace, syntax["FIELD"], profile)
    args.output.with_suffix(".source.trace").write_text(source_trace)
    args.output.with_suffix(".client.trace").write_text(client_trace)
    client = args.client_headers.read_bytes()
    kinds = lambda data: [(nal[0] >> 1) & 63 for nal in syntax["START"].split(data)[2::2] if nal]
    if kinds(client) != [32, 33, 34]:
        raise ValueError("expected one client VPS/SPS/PPS")
    units = syntax["START"].split(args.source.read_bytes())
    output = bytearray(units[0])
    payloads = []
    expected_poc = 0
    for marker, nal in zip(units[1::2], units[2::2], strict=True):
        if len(nal) < 2:
            raise ValueError("truncated source NAL")
        kind = nal[0] >> 1 & 63
        if kind in (32, 33, 34):
            continue
        if kind not in (19, 1) or (not payloads and kind != 19) or len(payloads) >= len(source[2]):
            raise ValueError("expected the captured IDR/P stream")
        fields = source[2][len(payloads)]
        if kind == 19:
            expected_poc = 0
            output.extend(client)
        else:
            expected_poc += 1
            if expected_poc > 255 or syntax_value(fields, "slice_pic_order_cnt_lsb") != expected_poc:
                raise ValueError("native CQP POC must increase without wrapping inside each IDR GOP")
        alignment = fields["alignment_bit_equal_to_one"][0]
        _, payload = slice_header(nal, alignment // 8 + 1)
        payloads.append(payload)
        result = subprocess.run([args.rewriter.resolve(), "12", str(client_initial_qp)], input=marker + nal,
                                check=True, capture_output=True).stdout
        if not result.startswith(b"\x00\x00\x00\x01"):
            raise ValueError("rewriter did not return an Annex B slice")
        output.extend(marker)
        output.extend(result[4:])
    if len(payloads) != len(source[2]) or not payloads:
        raise ValueError("source stream and trace have different slice counts")
    args.output.write_bytes(output)

    translated_trace = trace_input(args.ffmpeg, args.output)
    parsed = syntax["trace_sections"](translated_trace)
    translated = [nal for nal in syntax["START"].split(output)[2::2] if nal[0] >> 1 & 63 < 32]
    for original, result, nal, payload in zip(source[2], parsed[2], translated, payloads, strict=True):
        start = result["alignment_bit_equal_to_one"][0] // 8 + 1
        if slice_header(nal, start)[1] != payload:
            raise ValueError("the parsed translated CABAC payload differs from the original")
        if (client_initial_qp + result["slice_qp_delta"][2] != 26 + original["slice_qp_delta"][2] or
                syntax_value(original, "slice_pic_order_cnt_lsb") != syntax_value(result, "slice_pic_order_cnt_lsb")):
            raise ValueError("translated slice changed the effective QP or picture order")
    args.output.with_suffix(".translated.trace").write_text(translated_trace)
    print(f"{len(payloads)} rewritten slices, {sum(map(len, payloads))} original escaped payload bytes retained")


if __name__ == "__main__":
    main()
