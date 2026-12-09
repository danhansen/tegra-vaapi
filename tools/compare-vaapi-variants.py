#!/usr/bin/env python3
"""Time matching VA modules in warm containers and verify each workload's output."""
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
parser.add_argument("--encoder", choices=["hevc", "vp9", "mjpeg"], help="override transcode output codec")
parser.add_argument("--input", type=Path, help="alternate hardware transcode input, with automatic decoder selection")
parser.add_argument("--sync-start", action="store_true", help="release timed workers together after container exec startup")
parser.add_argument("--input-residency", action="store_true",
                    help="compare file input, eight CPU frames and eight uploaded surfaces on one module (case 3)")
parser.add_argument("--perf-stat", action="store_true",
                    help="count worker cycles with the mounts and seccomp policy from profile-xavier-media.py")
parser.add_argument("--wrapped-download", action="store_true",
                    help="time CPU download without rawvideo packet preparation; hash raw pixels before timing")
args = parser.parse_args()
if args.wrapped_download and any(bench["CASES"][i][0] != "decode" for i in args.cases):
    parser.error("--wrapped-download requires decode workloads")
modes = [d.name for d in args.modules]
if len(set(modes)) != len(modes) or min(args.streams) < 1 or args.rounds < 1:
    parser.error("need distinct module names, positive streams and rounds")
if (args.input or args.encoder) and any(bench["CASES"][i][0] != "transcode" for i in args.cases):
    parser.error("--input and --encoder require transcode workloads")
if args.input_residency:
    if args.cases != [3] or len(modes) != 1:
        parser.error("--input-residency requires case 3 with a single module and the eight-frame NV12 fixture")
    modes = ["file", "cpu", "surface"]
invocation = json.loads(args.invocation.read_text())
if args.input_residency:
    raw = next(v.split(":", 1)[0] for v in invocation if ":/raw-1920x1080.nv12:" in v)
    if Path(raw).stat().st_size != 8 * 1920 * 1080 * 3 // 2:
        parser.error("--input-residency requires exactly eight 1920x1080 NV12 frames")
if args.sync_start:
    i = invocation.index("--entrypoint")
    invocation[i:i] = ["--tmpfs", "/start:rw,size=1m,mode=1777"]
if args.input:
    source = args.input.resolve(strict=True)
    i = invocation.index("--entrypoint")
    invocation[i:i] = ["--volume", f"{source}:/transcode-input:ro"]
k = next(i for i, v in enumerate(invocation) if "tegra_direct_drv_video.so:" in v)
out = args.output.resolve()
out.mkdir()
containers = {}


def start(mode, module):
    cmd = invocation.copy()
    container_path = cmd[k].split(":", 1)[1].rsplit(":", 1)[0]
    cmd[k] = f"{module.resolve()}:{container_path}:ro"
    (out / (mode + "-container.json")).write_text(json.dumps(cmd))
    cid = subprocess.check_output(cmd, text=True).strip()
    containers[mode] = cid
    # Jellyfin libva can override the ordinary search path. Bind the exact
    # image path and verify the mounted module from inside every container.
    digest = subprocess.check_output(["podman", "exec", cid, "sha256sum", container_path], text=True).split()[0]
    if digest != hashlib.sha256(module.read_bytes()).hexdigest():
        raise RuntimeError("driver mount differs from requested module")



# Each worker announces readiness before starting the packet timer. A unique
# prefix per trial prevents earlier arrivals from satisfying the next barrier.
barrier = """set -eu
prefix=$1; worker=$2; count=$3; shift 3
: > "/start/$prefix.$worker"
for peer in $(seq "$count"); do
    until [ -e "/start/$prefix.$peer" ]; do sleep 0.01; done
done
exec "$@"
"""


def run(case, mode, check=False, gate=None):
    cid = next(iter(containers.values())) if args.input_residency else containers[mode]
    cmd = bench["command"]("vaapi", cid, case, not check)
    if args.wrapped_download and not check:
        i = cmd.index("rawvideo")
        cmd[i:cmd.index("-map", i)] = ["wrapped_avframe"]
    if args.input_residency and mode != "file":
        i = cmd.index("-stream_loop")
        del cmd[i:i + 2]
        loop = "loop=loop=-1:size=8:start=0,setpts=N/(24*TB)"
        cmd[cmd.index("-vf") + 1] = ("format=nv12," + loop + ",hwupload" if mode == "cpu"
                                     else "format=nv12,hwupload," + loop)
    if args.input:
        i = cmd.index("-c:v")
        del cmd[i:i + 2]
        cmd[cmd.index("-i") + 1] = "/transcode-input"
    if args.encoder:
        if args.encoder == "mjpeg":
            cmd[cmd.index("-vf") + 1] += ":out_range=full"
        i = cmd.index("h264_vaapi")
        # VP9 CQP also runs on drivers built without optional libvpx RTC.
        settings = {
            "hevc": ["-profile:v", "main", "-rc_mode", "CBR", "-b:v", "2M", "-maxrate:v", "2M",
                     "-bufsize:v", "4M", "-g", "48", "-bf", "0"],
            "vp9": ["-rc_mode", "CQP", "-global_quality", "80", "-i_qfactor", "1",
                    "-i_qoffset", "0", "-bf", "0", "-refs", "1", "-g", "48"],
            "mjpeg": ["-global_quality", "85"],
        }
        cmd[i:cmd.index("-map", i)] = [args.encoder + "_vaapi", *settings[args.encoder]]
    if check:
        cmd[-2:] = ["hash", "-hash", "sha256", "-"]
    if args.perf_stat and not check:
        i = cmd.index("/usr/lib/jellyfin-ffmpeg/ffmpeg")
        cmd[i:i] = ["/hostld", "--library-path", "/ptool/lib64:/hostlibs", "/ptool/bin/perf",
                    "stat", "-x", ";", "-e", "cycles:u,cycles:k,task-clock,minor-faults", "--"]
    if gate:
        i = cmd.index("/packet-timer")
        cmd[i:i] = ["/bin/sh", "-c", barrier, "start", *map(str, gate)]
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
    worker = dict(start=int(start), first=int(first), last=int(last), end=int(end))
    if args.perf_stat:
        counts = {}
        for line in result.stderr.splitlines():
            fields = line.split(";")
            if len(fields) >= 3 and fields[2] in ("cycles:u", "cycles:k", "task-clock", "minor-faults"):
                counts[fields[2]] = float(fields[0])
        if len(counts) != 4:
            raise ValueError(f"incomplete perf counters: {result.stderr[-1200:]}")
        worker["perf"] = counts
    return worker


try:
    for directory in args.modules:
        start(directory.name, directory / "tegra_direct_drv_video.so")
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
                        futures = [
                            pool.submit(run, case, mode, gate=(f"{mode}-{idx}-{streams}-{trial}", worker, streams)
                                        if args.sync_start else None)
                            for worker in range(1, streams + 1)
                        ]
                        workers = [f.result() for f in futures]
                        wall = max(w["end"] for w in workers) - min(w["start"] for w in workers)
                        row = dict(case=idx, streams=streams, trial=trial, mode=mode, workers=workers,
                                   fps=case[-1]*streams*1e9/wall,
                                   first_ms=median((w["first"]-w["start"])/1e6 for w in workers))
                        print(json.dumps(row), file=rows)
finally:
    for cid in containers.values():
        subprocess.run(["podman", "stop", "--ignore", "-t", "0", cid], stdout=subprocess.DEVNULL)
