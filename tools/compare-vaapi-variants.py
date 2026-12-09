#!/usr/bin/env python3
"""Time matching VA modules in one warm container and verify each workload's output."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import runpy
from statistics import median
import subprocess

bench = runpy.run_path(str(Path(__file__).with_name("benchmark-xavier-media.py")))
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("invocation", type=Path, help="saved VA container invocation with fixtures and packet timer")
parser.add_argument("output", type=Path)
parser.add_argument("modules", type=Path, nargs="+", help="driver directories (unique names); first is control")
parser.add_argument("--cases", type=int, nargs="+", choices=range(len(bench["CASES"])), required=True)
parser.add_argument("--streams", type=int, nargs="+", default=[1, 2])
parser.add_argument("--rounds", type=int, default=6)
parser.add_argument("--frames", type=int)
args = parser.parse_args()
modes = [d.name for d in args.modules]
if len(set(modes)) != len(modes) or min(args.streams) < 1 or args.rounds < 1:
    parser.error("need distinct module names, positive streams and rounds")
invocation = json.loads(args.invocation.read_text())
k = next(i for i, v in enumerate(invocation) if "tegra_direct_drv_video.so:" in v)
del invocation[k-1:k+1]
for path in args.modules:
    invocation[invocation.index("--entrypoint"):invocation.index("--entrypoint")] = [
        "--volume", f"{path.resolve()}/tegra_direct_drv_video.so:/{path.name}/tegra_direct_drv_video.so:ro"]
out = args.output.resolve()
out.mkdir()
(out / "container.json").write_text(json.dumps(invocation))
cid = subprocess.check_output(invocation, text=True).strip()


def run(case, mode, check=False):
    cmd = bench["command"]("vaapi", cid, case, not check)
    k = cmd.index("exec") + 1
    cmd[k:k] = ["--env", f"LIBVA_DRIVERS_PATH=/{mode}"]
    if check:
        cmd[-2:] = ["hash", "-hash", "sha256", "-"]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError((mode, case, result.returncode, result.stderr[-2000:]))
    if check:
        lines = result.stdout.splitlines()
        assert int([l[6:] for l in lines if l.startswith("frame=")][-1]) == case[-1]
        return next(l for l in lines if l.startswith("SHA256="))
    _, count, start, first, last, end = next(l.split() for l in result.stdout.splitlines() if l.startswith("PACKETS "))
    if int(count) != case[-1]:
        raise ValueError(count)
    return dict(start=int(start), first=int(first), last=int(last), end=int(end))


try:
    with ThreadPoolExecutor(max(args.streams)) as pool, (out / "rows.jsonl").open("x", buffering=1) as rows:
        for idx in args.cases:
            case = bench["CASES"][idx]
            if args.frames:
                case = (*case[:-1], args.frames)
            hashes = {m: run(case, m, True) for m in modes}
            (out / f"hashes-{idx}.json").write_text(json.dumps(hashes))
            if len(set(hashes.values())) != 1:
                raise ValueError(hashes)
            for streams in args.streams:
                for trial in range(args.rounds):
                    order = modes[trial % len(modes):] + modes[:trial % len(modes)]
                    for mode in order:
                        futures = [pool.submit(run, case, mode) for _ in range(streams)]
                        workers = [f.result() for f in futures]
                        wall = max(w["end"] for w in workers) - min(w["start"] for w in workers)
                        row = dict(case=idx, streams=streams, trial=trial, mode=mode, workers=workers,
                                   fps=case[-1]*streams*1e9/wall,
                                   first_ms=median((w["first"]-w["start"])/1e6 for w in workers))
                        print(json.dumps(row), file=rows)
finally:
    subprocess.run(["podman", "stop", "--ignore", "-t", "0", cid], check=True, stdout=subprocess.DEVNULL)
