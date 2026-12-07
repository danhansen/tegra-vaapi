#!/usr/bin/env python3
"""Verify HEVC configuration in an hvc1 sample entry or packed CQP Matroska track."""

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess


def box_extents(data):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        header_size = 8
        if size == 1:
            size, = struct.unpack_from(">Q", data, offset + 8)
            header_size = 16
        elif size == 0:
            size = len(data) - offset
        if not header_size <= size <= len(data) - offset:
            raise ValueError(f"invalid {kind!r} box size")
        yield kind, offset + header_size, offset + size
        offset += size


def boxes(data):
    for kind, start, end in box_extents(data):
        yield kind, data[start:end]


def child(data, kind):
    payload, = [payload for name, payload in boxes(data) if name == kind]
    return payload


def configuration(mp4, fragmented):
    top_level = list(boxes(mp4))
    kinds = [kind for kind, _ in top_level]
    if fragmented and not kinds.index(b"moov") < kinds.index(b"moof") < kinds.index(b"mdat"):
        raise ValueError("fragmented media precedes its initialization")
    sample_description = child(mp4, b"moov")
    for name in (b"trak", b"mdia", b"minf", b"stbl", b"stsd"):
        sample_description = child(sample_description, name)
    sample_entry = child(sample_description[8:], b"hvc1")
    return child(sample_entry[78:], b"hvcC")


def parameter_sets(config, require_complete):
    if len(config) < 23 or config[0] != 1 or config[21] & 3 != 3:
        raise ValueError("invalid HEVC configuration record")

    nals = []
    offset = 23
    for _ in range(config[22]):
        array, count = struct.unpack_from(">BH", config, offset)
        offset += 3
        if require_complete and array & 0x80 == 0:
            raise ValueError("incomplete hvc1 parameter-set array")
        for _ in range(count):
            size, = struct.unpack_from(">H", config, offset)
            offset += 2
            nal = config[offset:offset + size]
            if len(nal) != size or size < 2 or (nal[0] >> 1) & 63 != array & 63:
                raise ValueError("invalid HEVC parameter-set NAL")
            nals.append(nal)
            offset += size
    if offset != len(config):
        raise ValueError("extra bytes in HEVC configuration")
    return nals


def hex_dump(value):
    return bytes.fromhex("".join(line.split(": ", 1)[1].split("  ", 1)[0]
                                 for line in value.strip().splitlines()))


def length_prefixed_nals(data):
    offset = 0
    while offset < len(data):
        size, = struct.unpack_from(">I", data, offset)
        offset += 4
        nal = data[offset:offset + size]
        if size < 2 or len(nal) != size:
            raise ValueError("invalid length-prefixed HEVC packet")
        yield (nal[0] >> 1) & 63, nal
        offset += size


def matroska_parameter_sets(ffprobe, path, expected_frames):
    scan = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_data",
         "-show_entries", "format=format_name:stream=codec_name,extradata:packet=flags,data",
         "-read_intervals", f"%+#{expected_frames + 1}", "-of", "json", path],
        capture_output=True, check=True,
    )
    if scan.stderr:
        raise ValueError(f"ffprobe reported a demuxing error: {scan.stderr.decode(errors='replace').strip()}")
    fields = json.loads(scan.stdout)
    if "matroska" not in fields["format"]["format_name"].split(","):
        raise ValueError("expected a Matroska container")
    stream, = fields["streams"]
    packets = fields.get("packets", [])
    if stream["codec_name"] != "hevc" or len(packets) != expected_frames:
        raise ValueError(f"expected {expected_frames} HEVC packets, found {len(packets)}")
    expected = parameter_sets(hex_dump(stream["extradata"]), require_complete=False)
    if sorted((nal[0] >> 1) & 63 for nal in expected) != [32, 33, 34]:
        raise ValueError("Matroska CodecPrivate must contain one VPS, SPS and PPS")

    keyframes = 0
    for number, packet in enumerate(packets):
        nals = list(length_prefixed_nals(hex_dump(packet["data"])))
        in_band = [nal for kind, nal in nals if 32 <= kind <= 34]
        picture_nals = [kind for kind, _ in nals if kind <= 34]
        if "K" in packet["flags"]:
            if picture_nals != [32, 33, 34, 19] or sorted(in_band) != sorted(expected):
                raise ValueError(f"IDR packet {number} differs from Matroska CodecPrivate")
            keyframes += 1
        elif number == 0 or picture_nals != [1]:
            raise ValueError(f"unexpected packed CQP picture at packet {number}")
    print(f"{len(packets)} HEVC packets. All {keyframes} IDR packets match Matroska CodecPrivate.")
    return expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("container", type=Path)
    parser.add_argument("reference", type=Path, nargs="?")
    parser.add_argument("--fragmented", action="store_true")
    parser.add_argument("--first-fragment-output", type=Path)
    parser.add_argument("--matroska-ffprobe", type=Path)
    parser.add_argument("--frames", type=int)
    args = parser.parse_args()
    if args.first_fragment_output and not args.fragmented:
        parser.error("first-fragment output requires --fragmented")
    if args.matroska_ffprobe:
        if args.fragmented or not args.frames or args.frames < 1:
            parser.error("Matroska verification requires --frames and excludes --fragmented")
        actual = matroska_parameter_sets(args.matroska_ffprobe, args.container, args.frames)
    else:
        if not args.reference or args.frames:
            parser.error("MP4 verification requires an Annex B reference")
        mp4 = args.container.read_bytes()
        actual = parameter_sets(configuration(mp4, args.fragmented), require_complete=True)
    if args.reference:
        prefix, *expected = re.split(rb"\x00\x00(?:\x00)?\x01", args.reference.read_bytes())
        if prefix or sorted((nal[0] >> 1) & 63 for nal in expected if len(nal) >= 2) != [32, 33, 34]:
            raise ValueError("reference must contain one Annex B VPS, SPS and PPS")
        if sorted(actual) != sorted(expected):
            raise ValueError("configuration parameter sets differ from the reference")
        print("HEVC configuration contains the reference VPS, SPS and PPS")
    if args.first_fragment_output:
        # The configuration check already requires the first moov and moof before this mdat.
        end = next(end for kind, _, end in box_extents(mp4) if kind == b"mdat")
        args.first_fragment_output.write_bytes(mp4[:end])


if __name__ == "__main__":
    main()
