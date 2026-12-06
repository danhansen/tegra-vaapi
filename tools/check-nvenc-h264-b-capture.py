#!/usr/bin/env python3
"""Check progressive H.264 reference lists against NVIDIA's NVENC capture."""

import argparse
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class Job:
    words: list[int] = field(default_factory=list)
    moves: dict = field(default_factory=dict)
    setup: bytes = b""
    status: bytes = b""
    rate_before: bytes = b""
    rate_after: bytes = b""
    returned: bool = False

    def methods(self):
        return {self.words[i - 1] * 4: word for i, word in enumerate(self.words)
                if i >= 2 and self.words[i - 2] == 0x10100002}


def read_jobs(path):
    bindings, channels, jobs = {}, {}, {}
    with path.open() as trace:
        for line in trace:
            _, _, ident, fd, event, *tokens = line.split()
            fields = dict(token.split("=", 1) for token in tokens if "=" in token)
            if event == "ioctl.end" and "class" in fields:
                channels[fd, fields["ctx"]] = int(fields["class"], 0)
            elif event == "ioctl.end" and "backing_ino" in fields:
                key = fd, fields["ctx"], fields["mapping"]
                bindings[key] = int(fields["backing_dev"]), int(fields["backing_ino"])
            elif event == "submit.begin":
                ctx = fields["ctx"]
                if channels.get((fd, ctx)) in (0x21, 0x22):
                    jobs[ident] = ctx, Job()
            elif ident in jobs:
                ctx, job = jobs[ident]
                if event == "gather":
                    job.words = [int(token, 16) for token in tokens]
                elif event == "reloc":
                    i = int(fields["word"])
                    if 2 <= i < len(job.words) and job.words[i - 2] == 0x10100002:
                        method = job.words[i - 1] * 4
                        backing = bindings[fd, ctx, fields["mapping"]]
                        address = (*backing, int(fields["offset"]))
                        if job.moves.setdefault(method, address) != address:
                            raise ValueError(f"{ident}: conflicting relocations for {method:#x}")
                elif event == "submit.return":
                    job.returned = fields["rc"] == "0"
                elif (event, fields.get("method")) in (
                    ("config.before", "0x710"), ("status.after", "0x718"),
                    ("nvenc.rc.before", "0x724"), ("nvenc.rc.after", "0x724")
                ) and tokens[-1] != "unavailable":
                    payload = bytes.fromhex(" ".join(tokens[tokens.index("data") + 1:]))
                    if len(payload) != int(fields["size"]):
                        raise ValueError(f"{ident}: truncated {event}")
                    if event == "config.before":
                        job.setup = payload
                    elif event == "status.after":
                        job.status = payload
                    elif event == "nvenc.rc.before":
                        job.rate_before = payload
                    else:
                        job.rate_after = payload
    return [job for _, job in jobs.values()]


def read_slices(path):
    # These fixtures have exactly one slice per Annex B picture.
    slices = []
    active = False
    with path.open() as trace:
        for line in trace:
            if line.rstrip().endswith("Slice Header"):
                slices.append({})
                active = True
            elif active:
                match = re.search(
                    r"\b(nal_ref_idc|slice_type|frame_num|pic_order_cnt_lsb)\s+[01]+ = (\d+)\s*$",
                    line,
                )
                if match:
                    slices[-1][match[1]] = int(match[2])
                if len(slices[-1]) == 4:
                    active = False
    return slices


@dataclass
class Reference:
    poc: int
    colocated: tuple


def references(setup, offset, moves, decoded):
    pictures = []
    for desc in setup[offset:offset + 8]:
        if desc == 0xfe:
            pictures.append(None)
            continue
        if desc & 1 or desc >= 32:
            raise ValueError(f"unexpected reference descriptor {desc:#x}")
        y = moves[0x400 + 4 * (desc // 2)]
        uv = moves[0x440 + 4 * (desc // 2)]
        pictures.append(decoded[y, uv])
    return pictures


def check_temporal(setup, poc, l0, l1, poc_step):
    distances = bytes(((poc - ref.poc) // poc_step if ref else -1) & 255 for ref in l0 + l1)
    if setup[0xd8:0xe8] != distances:
        raise ValueError("signed temporal distances differ")

    scales, masks = [], []
    forward_only = not any(l1)
    for future in l1:
        mask = 0
        for col, past in enumerate(l0):
            if (not past and not future) or (past and future and past.poc == future.poc):
                mask |= 1 << col
            scale = -1
            if past and forward_only:
                scale = 256
            elif past and future and future.poc != past.poc:
                delta = (future.poc - past.poc) // poc_step
                if not 1 <= delta <= 127:
                    raise ValueError("fixture requires forward temporal scaling without clipping")
                reciprocal = (16384 + delta // 2) // delta
                scale = (((poc - past.poc) // poc_step) * reciprocal + 32) >> 6
            scales.append(scale)
        masks.append(mask)
    if struct.unpack_from("<64h", setup, 0xe8) != tuple(scales):
        raise ValueError("temporal Q8 scaling matrix differs")
    if setup[0x168:0x170] != bytes(masks):
        raise ValueError("equal-POC masks differ")


def check_capture(trace, headers, picture_count, b_count, expected_missing, reset_me_at_idr=False, poc_step=2):
    jobs, slices = read_jobs(trace), read_slices(headers)
    if len(jobs) != picture_count or len(slices) != picture_count:
        raise ValueError(f"expected {picture_count} jobs and slices, found {len(jobs)} and {len(slices)}")
    if sum(s["slice_type"] % 5 == 1 for s in slices) != b_count:
        raise ValueError(f"expected {b_count} B slices")

    decoded, colocated_owner = {}, {}
    previous_me_write = None
    missing = set()
    for index, (job, header) in enumerate(zip(jobs, slices)):
        if not job.returned:
            raise ValueError(f"picture {index}: submission failed")
        try:
            output = job.moves[0x730], job.moves[0x74c]
            colocated_write = job.moves[0x72c]
            picture = Reference(header["pic_order_cnt_lsb"], colocated_write)
            if header["slice_type"] % 5 != 2:
                me_read, me_write = job.moves[0x738], job.moves[0x73c]
                if me_read == me_write or (previous_me_write and me_read != previous_me_write):
                    raise ValueError("motion-estimation scratch does not alternate across inter submits")
                previous_me_write = me_write
            elif reset_me_at_idr:
                previous_me_write = None
            if not job.setup:
                if index not in expected_missing or header["slice_type"] % 5 != 0 or not header["nal_ref_idc"]:
                    raise ValueError("unexpected incomplete gather")
                missing.add(index)
                # Infer this generation from the emitted P slice and the captured output bindings.
                decoded[output] = picture
                colocated_owner[colocated_write] = picture
                continue

            if job.methods()[0x704] != index:
                raise ValueError("firmware submission index differs")
            setup = job.setup
            frame_num, poc = struct.unpack_from("<HH", setup, 0x17c)
            if (frame_num, poc) != (header["frame_num"], header["pic_order_cnt_lsb"]):
                raise ValueError("firmware frame_num or POC differs from the emitted slice")
            picture_type = (setup[0x1a8] >> 2) & 3
            if picture_type != {0: 0, 1: 1, 2: 3}[header["slice_type"] % 5]:
                raise ValueError("firmware picture type differs from the emitted slice")
            if bool(setup[0x1a8] & 0x10) != bool(header["nal_ref_idc"]):
                raise ValueError("firmware reference flag differs from the emitted slice")
            if struct.unpack_from("<I", job.status, 16)[0] != (0x10000 | picture_type):
                raise ValueError("firmware completion status differs")

            if picture_type == 3:
                decoded.clear()
            else:
                l0 = references(setup, 0xc8, job.moves, decoded)
                l1 = references(setup, 0xd0, job.moves, decoded)
                check_temporal(setup, poc, l0, l1, poc_step)
                anchor = l0[0]
                if picture_type == 1:
                    if not anchor or not l1[0] or not anchor.poc < poc < l1[0].poc:
                        raise ValueError("first L0 and L1 references do not bracket the B picture")
                    anchor = l1[0]
                colocated_read = job.moves[0x728]
                if colocated_owner.get(colocated_read) is not anchor or not anchor:
                    raise ValueError("co-located motion data does not belong to the anchor generation")
                if colocated_write == colocated_read:
                    raise ValueError("output overwrites the anchor's co-located motion data")
            colocated_owner[colocated_write] = picture
            decoded.pop(output, None)
            if header["nal_ref_idc"]:
                decoded[output] = picture
        except (ValueError, KeyError, struct.error) as error:
            raise ValueError(f"picture {index}: {error}") from error
    if missing != expected_missing:
        raise ValueError(f"unexpected incomplete gathers {sorted(missing)}")
    print(f"{trace}: {len(slices)} pictures, {b_count} B slices, {len(jobs) - len(missing)} complete gathers")


def check_rate_control(trace, reference):
    jobs, vendor = read_jobs(trace), read_jobs(reference)
    first = vendor[0]
    mode = first.methods()[0x700] >> 24
    if mode not in (17, 18) or len(first.setup) < 0xb4 or not first.rate_before:
        raise ValueError("missing vendor H.264 rate-control setup and initial state")
    for index, job in enumerate(jobs):
        if job.methods()[0x700] >> 24 != mode or job.setup[0x70:0xb4] != first.setup[0x70:0xb4]:
            raise ValueError(f"picture {index}: rate-control mode or firmware setup differs from the reference")
        expected = first.rate_before if index == 0 else jobs[index - 1].rate_after
        if not job.rate_after or not expected or job.rate_before != expected:
            raise ValueError(f"picture {index}: initial rate state or retained firmware history differs")
    print(f"{trace}: {len(jobs)} pictures match vendor rate setup and carry forward firmware state")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("headers", type=Path)
    parser.add_argument("--pictures", type=int, required=True)
    parser.add_argument("--b-pictures", type=int, required=True)
    parser.add_argument("--missing-gather", type=int, action="append", default=[])
    parser.add_argument("--reset-me-at-idr", action="store_true",
                        help="allow the direct driver's scratch rotation to restart at each IDR")
    parser.add_argument("--poc-step", type=int, choices=(1, 2), default=2)
    parser.add_argument("--rate-reference", type=Path, help="vendor DRM trace for identical rate and GOP settings")
    args = parser.parse_args()
    try:
        check_capture(args.trace, args.headers, args.pictures, args.b_pictures, set(args.missing_gather),
                      args.reset_me_at_idr, args.poc_step)
        if args.rate_reference:
            check_rate_control(args.trace, args.rate_reference)
    except (KeyError, ValueError, struct.error) as error:
        parser.exit(1, f"{args.trace}: {error}\n")


if __name__ == "__main__":
    main()
