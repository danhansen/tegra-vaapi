#!/usr/bin/env python3
"""Summarize real firmware payloads from the serialized diagnostic pass."""

import argparse
from collections import Counter, defaultdict
import json
import sys
from pathlib import Path


ENGINE_NAMES = {
    0x21: "NVENC",
    0x22: "NVENC1",
    0x5D: "VIC",
    0xF0: "NVDEC",
    0xF5: "NVDEC1",
}


def attributes(tokens):
    return dict(token.split("=", 1) for token in tokens if "=" in token)


def summarize(path, incomplete):
    channels = {}
    jobs = {}
    totals = Counter()
    setup_magic = defaultdict(Counter)
    frame_indices = defaultdict(list)
    completed_waits = set()
    successful_submits = set()
    samples = defaultdict(Counter)

    for line in path.read_text().splitlines():
        _, _, job, fd, event, *tokens = line.split()
        values = attributes(tokens)
        if event == "ioctl.end" and "class" in values:
            engine = int(values["class"], 16)
            channels[(fd, values["ctx"])] = ENGINE_NAMES.get(engine, f"{engine:#x}")
        elif event == "ioctl.end" and values.get("request") == "0xc0086451":
            if values.get("rc") == "0":
                channels.pop((fd, values["ctx"]), None)
        elif event == "submit.begin":
            engine = channels.get((fd, values["ctx"]), "unknown")
            jobs[job] = engine
            totals[(engine, "jobs")] += 1
        elif event == "submit.return" and values.get("rc") == "0":
            successful_submits.add(job)
        elif event == "diagnostic_wait.end" and values.get("completed") == "1":
            completed_waits.add(job)
        elif event in {"config.before", "status.after"}:
            engine = jobs[job]
            raw = tokens[tokens.index("data") + 1:] if "data" in tokens else tokens[2:]
            totals[(engine, event)] += 1
            samples[job][event] += 1
            if event == "status.after" and "data" in tokens and job not in completed_waits:
                totals[(engine, "status.after.no_completion")] += 1
                samples[job]["status.after.no_completion"] += 1
            if raw == ["unavailable"]:
                totals[(engine, f"{event}.unavailable")] += 1
                samples[job][f"{event}.unavailable"] += 1
                continue
            payload = bytes.fromhex("".join(raw))
            if len(payload) != int(values["size"]):
                raise ValueError(f"{path}: truncated {event} for {job}")
            if engine.startswith("NVENC"):
                word = int.from_bytes(payload[:4], "little")
                if event == "config.before":
                    setup_magic[engine][f"{word:#010x}"] += 1
                else:
                    frame_indices[engine].append(word)

    if not jobs:
        incomplete.append(f"{path.name}: no engine jobs")
    for job, engine in jobs.items():
        expected = Counter({"config.before": 1})
        if engine != "VIC":
            expected["status.after"] = 1
        if (engine not in ENGINE_NAMES.values() or samples[job] != expected or
                job not in successful_submits or (engine != "VIC" and job not in completed_waits)):
            incomplete.append(f"{path.name}: {job} {engine}: "
                              f"samples={dict(samples[job])}, expected={dict(expected)}, "
                              f"submit_ok={job in successful_submits}, "
                              f"fenced={job in completed_waits}")

    engines = defaultdict(dict)
    for (engine, event), count in sorted(totals.items()):
        engines[engine][event] = count
    for engine in setup_magic:
        engines[engine]["setup_magic"] = dict(setup_magic[engine])
    for engine in frame_indices:
        engines[engine]["status_first_words"] = frame_indices[engine]
    return dict(engines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="directory with *.drm.log files")
    parser.add_argument("--require-complete", action="store_true",
                        help="fail if any individual job lacks an attributable capture")
    args = parser.parse_args()
    paths = sorted(args.capture.glob("*.drm.log"))
    if not paths:
        parser.error("no DRM logs found")
    incomplete = []
    print(json.dumps({path.name: summarize(path, incomplete) for path in paths}, indent=2))
    if args.require_complete and incomplete:
        print("\n".join(incomplete), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
