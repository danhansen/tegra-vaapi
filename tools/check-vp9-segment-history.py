#!/usr/bin/env python3
"""Verify the eight-picture segmented VP9 incident control from observer snapshots."""

import argparse
from hashlib import sha256
from pathlib import Path
import struct


def capture(payload, fields, size):
    data = bytes.fromhex(payload)
    if len(data) != size or int(fields["size"]) != size or fields["capture_errno"] != "0":
        raise ValueError("missing or incomplete payload")
    return data


def segment_jobs(trace):
    mappings, jobs = {}, {}
    with trace.open() as stream:
        for line in stream:
            _, _, call, fd, event, tail = line.split(maxsplit=5)
            header, _, payload = tail.partition(" data ")
            fields = dict(item.split("=", 1) for item in header.split() if "=" in item)
            key = fd, call
            if event == "ioctl.end" and fields["rc"] == "0":
                request = fields["request"]
                if request == "0xc0106452":
                    mappings[fd, fields["ctx"], fields["mapping"]] = fields
                elif request == "0xc0086453":
                    mappings.pop((fd, fields["ctx"], fields["mapping"]))
                elif request in {"0xc0406454", "0xc0486454"} and key in jobs:
                    jobs[key]["completed_submit"] = fields
            elif event == "submit.begin":
                jobs[key] = {"context": fields["ctx"], "relocations": {}}
            elif event == "gather":
                jobs[key]["gather"] = [int(word, 16) for word in tail.split()]
            elif event == "reloc":
                mapping = mappings[fd, jobs[key]["context"], fields["mapping"]]
                jobs[key]["relocations"][fields["word"]] = fields, mapping
            elif event == "config.before" and fields["method"] == "0x404":
                size = int(fields["size"])
                if size not in {256, 1024}:
                    raise ValueError("unexpected VP9 configuration capture size")
                jobs[key]["config"] = capture(payload, fields, size)
            elif event == "diagnostic_wait.end":
                jobs[key]["wait"] = fields
            elif event == "status.after" and fields["method"] == "0x424":
                jobs[key]["status"] = capture(payload, fields, 64)
            elif event.startswith("segment."):
                if event in jobs[key] or event.endswith(".after") != ("wait" in jobs[key]):
                    raise ValueError(f"duplicate or out-of-order snapshot {key} {event}")
                jobs[key][event] = fields, payload
    return [job for job in jobs.values() if "segment.input.before" in job]


def segment(job, role, phase, method):
    fields, payload = job[f"segment.{role}.{phase}"]
    reloc, mapping = job["relocations"][fields["word"]]
    word = int(fields["word"])
    gather = job["gather"]
    if (word < 2 or word >= len(gather) or gather[word - 2] != 0x10100002 or
            gather[word - 1] * 4 != int(method, 16) or fields["method"] != method or
            fields["map"] != reloc["mapping"] or
            fields["offset"] != reloc["offset"] or reloc["flags"] != "0" or reloc["shift"] != "8"):
        raise ValueError(f"{role} {phase}: snapshot does not match its segment relocation")
    identity = fields["dev"], fields["inode"], fields["offset"]
    if (identity[:2] != (mapping["backing_dev"], mapping["backing_ino"]) or
            mapping["flags"] != "0x3" or int(fields["offset"]) != 0 or
            int(mapping["backing_bytes"]) != 4096):
        raise ValueError(f"{role} {phase}: unexpected backing, offset or permissions")
    return identity, capture(payload, fields, 4096)


def check(trace):
    jobs = segment_jobs(trace)
    controls = [(1, 1, 0, 0)] + [(1, 0, 0, 0)] * 5 + [(1, 1, 1, 0), (1, 0, 0, 0)]
    if len(jobs) != len(controls):
        raise ValueError(f"expected eight segmented jobs, found {len(jobs)}")
    committed = None
    for index, (job, expected) in enumerate(zip(jobs, controls, strict=True)):
        if tuple(job["config"][0x80:0x84]) != expected:
            raise ValueError(f"picture {index}: unexpected segment controls")
        wait, submit = job["wait"], job["completed_submit"]
        if (wait["completed"] != "1" or wait["sync"] != submit["sync"] or
                wait["threshold"] != submit["value"]):
            raise ValueError(f"picture {index}: no matching successful diagnostic wait")
        status = job["status"]
        macroblock_errors, _, error, intra, inter = struct.unpack_from("<5I", status, 4)
        slice_error, = struct.unpack_from("<I", status, 52)
        # 320x240 has 1,200 visible 8x8 blocks in twenty 64x64 superblocks.
        if (macroblock_errors or error or slice_error or
                not 1200 <= intra + inter <= 1280 or (index == 0 and inter)):
            raise ValueError(f"picture {index}: unsuccessful firmware picture status")

        input_before = segment(job, "input", "before", "0x5c8")
        input_after = segment(job, "input", "after", "0x5c8")
        output_before = segment(job, "output", "before", "0x5cc")
        output_after = segment(job, "output", "after", "0x5cc")
        if input_before != input_after or output_before[0] != output_after[0]:
            raise ValueError(f"picture {index}: changed input or inconsistent output identity")
        if input_before[0][:2] == output_after[0][:2]:
            raise ValueError(f"picture {index}: aliased read and write maps")
        if committed is None:
            if any(input_before[1]) or any(output_before[1]):
                raise ValueError("initial update did not start with zeroed maps")
        elif input_before != committed:
            raise ValueError(f"picture {index}: input differs from the last committed output")
        if expected[1]:
            if not any(output_after[1]) or output_before[1] == output_after[1]:
                raise ValueError(f"picture {index}: map update did not produce a changed nonzero map")
            committed = output_after
        print(f"{index}\tmap={expected[1]}\ttemporal={expected[2]}"
              f"\tinput={sha256(input_before[1]).hexdigest()}"
              f"\toutput={sha256(output_after[1]).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    args = parser.parse_args()
    try:
        check(args.trace)
    except (OSError, KeyError, ValueError, struct.error) as error:
        parser.exit(2, f"{args.trace}: {error}\n")


if __name__ == "__main__":
    main()
