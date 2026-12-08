#!/usr/bin/env python3
"""Create the exact first Apple MV-HEVC inputs for the CPU mock transport."""

import argparse
from pathlib import Path
import re
import runpy
import struct


ARRAYS = (
    ("ScalingList4x4", 6, 4), ("ScalingList8x8", 6, 8),
    ("ScalingList16x16", 6, 8), ("ScalingList32x32", 2, 8),
    ("ScalingListDC16x16", 6, 1), ("ScalingListDC32x32", 2, 1),
)


def eye_trace(path):
    lines = [line.split("]", 2)[-1].strip()
             for line in path.read_bytes().decode(errors="replace").splitlines()]
    start = lines.index("--VAIQMatrixBufferHEVC")
    values = {}
    cursor = start + 1
    for name, count, width in ARRAYS:
        if not lines[cursor].startswith(name + "["):
            raise ValueError(f"{path}: expected {name} in the IQ record")
        cursor += 1
        raster = []
        while cursor < len(lines) and re.fullmatch(r"[0-9\s]+", lines[cursor]):
            raster.extend(int(value) for value in lines[cursor].split())
            cursor += 1
        if len(raster) != count * width * width:
            raise ValueError(f"{path}: unexpected {name} size")
        values[name] = bytes(raster[n * width * width + x * width + y]
                             for n in range(count) for y in range(width) for x in range(width))
    matrices = values["ScalingListDC16x16"] + values["ScalingListDC32x32"] + bytes(8)
    matrices += b"".join(values[name] for name, _, _ in ARRAYS[:4])
    props = {}
    for line in lines:
        if field := re.fullmatch(r"([\w.]+)\s*=\s*(-?\d+)", line):
            props[field[1]] = int(field[2])
    return matrices, props


def vcl_pictures(path, lengths):
    stream = path.read_bytes()
    markers = list(re.finditer(rb"\x00\x00(?:\x00)?\x01", stream))
    pictures = []
    for index, marker in enumerate(markers):
        end = markers[index + 1].start() if index + 1 < len(markers) else len(stream)
        nal = stream[marker.end():end]
        if len(nal) < 2:
            raise ValueError("truncated NAL header")
        kind = (nal[0] >> 1) & 63
        if kind < 32:
            layer = ((nal[0] & 1) << 5) | (nal[1] >> 3)
            if layer >= len(lengths) or lengths[layer] < 2:
                raise ValueError("unexpected VCL picture extent")
            payload_end = marker.end() + lengths[layer]
            # A trailing payload zero can look like the first byte of a
            # four-byte prefix. Preserve the length provided by the VA client.
            if payload_end > end:
                if (index + 1 >= len(markers) or payload_end != end + 1 or
                        len(markers[index + 1].group()) != 4):
                    raise ValueError("VCL payload overlaps the next start code")
            elif any(stream[payload_end:end]):
                raise ValueError("unexpected data after the VCL payload")
            pictures.append((kind, layer, b"\x00\x00\x00\x01" + stream[marker.end():payload_end]))
    if [(kind, layer) for kind, layer, _ in pictures] != [(20, 0), (21, 1)]:
        raise ValueError("expected just the base IDR and dependent CRA")
    return [packet for _, _, packet in pictures]


def prepare(args):
    reader = runpy.run_path(Path(__file__).with_name("check-native-keyframe-capture.py"))
    eyes = [eye_trace(path) for path in (args.base_va, args.dependent_va)]
    packets = vcl_pictures(args.access_unit, [props["slice_data_size"] for _, props in eyes])
    for eye, ((_, props), packet) in enumerate(zip(eyes, packets, strict=True)):
        expected = {
            "pic_width_in_luma_samples": 1280, "pic_height_in_luma_samples": 1280,
            "bit_depth_luma_minus8": 2, "bit_depth_chroma_minus8": 2, "chroma_format_idc": 1,
            "log2_min_luma_coding_block_size_minus3": 0, "log2_diff_max_min_luma_coding_block_size": 2,
            "log2_min_transform_block_size_minus2": 0, "log2_diff_max_min_transform_block_size": 3,
            "max_transform_hierarchy_depth_inter": 1, "max_transform_hierarchy_depth_intra": 0,
            "scaling_list_enabled_flag": 1, "num_ref_idx_l0_default_active_minus1": 1,
            "num_ref_idx_l1_default_active_minus1": 0, "diff_cu_qp_delta_depth": 2,
            "log2_max_pic_order_cnt_lsb_minus4": 7, "lists_modification_present_flag": eye,
            "sample_adaptive_offset_enabled_flag": 1, "sps_temporal_mvp_enabled_flag": 1,
            "entropy_coding_sync_enabled_flag": 1, "pic_fields": 164881, "num_extra_slice_header_bits": 0,
            "num_short_term_ref_pic_sets": 0, "long_term_ref_pics_present_flag": 0, "init_qp_minus26": 0,
            "pps_cb_qp_offset": 0, "pps_cr_qp_offset": 0, "pps_beta_offset_div2": 0,
            "pps_tc_offset_div2": 0, "log2_parallel_merge_level_minus2": 0,
            "slice_data_size": len(packet) - 4, "LongSliceFlags.fields.slice_type": 2 - eye, "IdrPicFlag": 1 - eye,
        }
        if mismatched := [key for key, val in expected.items() if props.get(key) != val]:
            raise ValueError(f"eye {eye}: unsupported Apple fixture properties {mismatched}")
    if eyes[0][0] != eyes[1][0]:
        raise ValueError("the two eyes use different scaling lists")
    size = (len(packets[0]) + 8191) & ~4095
    bindings = {"config": (0x404, 4096, 0), "stream": (0x408, min(size, 65536), 0),
                "status": (0x424, 64, 0), "scaling": (0x580, 4096, 0), "tiles": (0x584, 4096, 0)}
    job = reader["guarded_job"](args.drm, 7, bindings, {"status.after"})
    def capture(kind):
        return reader["payload"](job, kind + ".before", bindings)

    setup = capture("config")
    if setup[0xfc:0x100] != bytes(4) or struct.unpack_from("<I", setup, 0x30)[0] != len(packets[0]):
        raise ValueError("unexpected stock base setup")
    if capture("stream") != packets[0].ljust(bindings["stream"][1], b"\0"):
        raise ValueError("captured base stream differs from the access unit")
    if capture("scaling") != eyes[0][0].ljust(4096, b"\0"):
        raise ValueError("VA and guarded firmware scaling lists differ")
    args.output.mkdir(mode=0o700)
    for name, data in (("base.hevc", packets[0]), ("dependent.hevc", packets[1]), ("base-setup.bin", setup),
                       ("scaling.bin", eyes[0][0]), ("tiles.bin", capture("tiles"))):
        (args.output / name).write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("access_unit", "base_va", "dependent_va", "drm", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        prepare(args)
    except (OSError, AttributeError, KeyError, ValueError, struct.error) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
