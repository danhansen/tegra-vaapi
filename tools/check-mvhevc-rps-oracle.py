#!/usr/bin/env python3
"""Check the two-layer reference trace from the pinned CPU FFmpeg decoder."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import re


RECORD = re.compile(r"^\[hevc @ ([^\]]+)\] MV_(PICTURE|SLICE|REFERENCE|UNRESOLVED) (.*)$")


def read_trace(path, pairs):
    workers = defaultdict(list)
    with path.open() as stream:
        for line in stream:
            if match := RECORD.match(line):
                worker, event, fields = match.groups()
                workers[worker].append((event, dict(field.split("=", 1) for field in fields.split())))
    matches = [records for records in workers.values()
               if sum(event == "PICTURE" for event, _ in records) == 2 * pairs
               and any(fields.get("layer") == "1" for event, fields in records if event == "PICTURE")]
    if len(matches) != 1:
        raise ValueError("expected one full two-view decode context")
    return matches[0]


def check(records):
    pictures = []
    slots = {}
    for event, fields in records:
        if event == "UNRESOLVED":
            raise ValueError(f"unresolved reference identity {fields}")
        if event == "PICTURE":
            info = {key: int(value) for key, value in fields.items()}
            layer = info["layer"]
            if info["view"] != layer or layer != len(pictures) % 2:
                raise ValueError("expected paired views zero and one in decode order")
            if layer and info["poc"] != pictures[-1]["info"]["poc"]:
                raise ValueError("layer pair has mismatched POCs")
            current = {"info": info, "sets": defaultdict(list), "slices": []}
            pictures.append(current)
            continue
        if not pictures:
            raise ValueError("reference record precedes its picture")
        if event == "SLICE":
            if any(int(fields[key]) != current["info"][key] for key in ("layer", "poc")):
                raise ValueError("slice belongs to a different picture")
            current["slices"].append({"address": int(fields["address"]), "L0": [], "L1": []})
            continue

        if int(fields["unavailable"]) or int(fields["corrupt"]):
            raise ValueError(f"unavailable or corrupt reference {fields}")
        use = fields["use"]
        layer, slot, poc = (int(fields[key]) for key in ("layer", "slot", "poc"))
        if use == "current":
            if (layer, poc) != (current["info"]["layer"], current["info"]["poc"]) or "slot" in current:
                raise ValueError("current picture does not match its decoded slot")
            slots[layer, slot] = (poc, len(pictures) - 1)
            current["slot"] = slot
            continue
        if (layer, slot) not in slots or slots[layer, slot][0] != poc:
            raise ValueError(f"reference does not match a previously decoded slot generation {fields}")
        reference = {"layer": layer, "poc": poc, "picture": slots[layer, slot][1]}
        if use in {"L0", "L1"}:
            current["slices"][-1][use].append(reference)
        else:
            current["sets"][use].append(reference)

    for index, picture in enumerate(pictures):
        info = picture["info"]
        layer = info["layer"]
        active = picture["sets"]["inter-layer0"] + picture["sets"]["inter-layer1"]
        if "slot" not in picture or len(active) != info["inter_pred"] or (
                active and (layer != 1 or active[0]["picture"] != index - 1)):
            raise ValueError(f"picture {index}: incorrect current or inter-layer reference")
        if (info["type"] != 2) != bool(picture["slices"]):
            raise ValueError(f"picture {index}: missing or unexpected prediction lists")
        candidates = [ref for refs in picture["sets"].values() for ref in refs]
        for slice_refs in picture["slices"]:
            if any(ref not in candidates for name in ("L0", "L1") for ref in slice_refs[name]):
                raise ValueError(f"picture {index}: slice reference is absent from the picture sets")
        # A candidate from the public HEVC v2 ABI, for offline comparison only.
        picture["public_v2_word"] = hex(
            1 | (layer << 1) | (info["default_layers"] << 7) | (info["direct_layers"] << 8)
            | (info["max_one"] << 14) | (len(active) << 15) | (info["poc_lsb_absent"] << 21)
        )

    first = pictures[1]
    l0 = first["slices"][0]["L0"]
    if first["info"]["type"] != 1 or first["info"]["poc"] != 0 or (
            l0 != [{"layer": 0, "poc": 0, "picture": 0}]):
        raise ValueError("the first dependent slice does not use only the matching base-layer picture")
    return pictures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--pairs", required=True, type=int)
    args = parser.parse_args()
    try:
        pictures = check(read_trace(args.trace, args.pairs))
    except (OSError, KeyError, IndexError, ValueError) as error:
        parser.exit(2, f"{args.trace}: {error}\n")
    print(json.dumps(pictures, indent=2))


if __name__ == "__main__":
    main()
