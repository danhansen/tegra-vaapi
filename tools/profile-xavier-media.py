#!/usr/bin/env python3
"""Profile each matched VA workload in a warm stock Go-VOD container on Xavier."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import runpy
import subprocess

bench = runpy.run_path(str(Path(__file__).with_name("benchmark-xavier-media.py")))
parser = argparse.ArgumentParser(description=__doc__)
for name in ("invocation", "driver", "perf_usr", "seccomp", "output"):
    parser.add_argument(name, type=Path)
parser.add_argument("--cases", type=int, nargs="+", choices=range(len(bench["CASES"])),
                    default=range(len(bench["CASES"])))
parser.add_argument("--streams", type=int, nargs="+", choices=(1, 2), default=(1, 2))
parser.add_argument("--stacks", action="store_true", help="capture frame-pointer call chains in a separate diagnostic run")
parser.add_argument("--kernel", action="store_true", help="include kernel cycles and host kernel symbols")
opts = parser.parse_args()
out = opts.output.resolve()
out.mkdir(exist_ok=False)
args = json.loads(opts.invocation.read_text())
i = next(i for i, v in enumerate(args) if "tegra_direct_drv_video.so:" in v)
args[i] = str(opts.driver.resolve()) + ":" + args[i].split(":", 1)[1]
i = args.index("--entrypoint")
args[i:i] = ["--security-opt", f"seccomp={opts.seccomp.resolve()}",
             "-v", "/usr/lib/ld-linux-aarch64.so.1:/hostld:ro", "-v", "/usr/lib64:/hostlibs:ro",
             "-v", f"{opts.perf_usr.resolve()}:/ptool:ro", "-v", f"{out}:/capture:rw"]
symbols = []
if opts.kernel:
    k = args.index("--entrypoint")
    args[k:k] = ["-v", "/proc/kallsyms:/host.kallsyms:ro"]
    symbols = ["--kallsyms", "/host.kallsyms"]
perf = ["/hostld", "--library-path", "/ptool/lib64:/hostlibs", "/ptool/bin/perf"]
(out / "invocation.json").write_text(json.dumps(args))
cid = subprocess.check_output(args, text=True).strip()
events = "task-clock:u,cycles:u,instructions:u,branches:u,branch-misses:u,minor-faults:u"
if opts.kernel:
    events += ",cycles:k,instructions:k"


def worker(index, streams, mode, number):
    prefix = f"{index}-{streams}-{mode}-{number}"
    case = bench["CASES"][index]
    cmd = bench["command"]("vaapi", cid, case, True)
    cmd.insert(cmd.index("-xerror"), "-benchmark")
    cmd[cmd.index("warning")] = "info"
    k = cmd.index("/packet-timer")
    if mode == "stat":
        cmd[k:k] = perf + ["stat", "-x", ";", "-o", f"/capture/{prefix}.stat", "-e", events, "--"]
    if mode == "record":
        stack_args = ["--call-graph", "fp"] if opts.stacks else []
        cmd[k:k] = perf + ["record", "--no-buildid-cache", *stack_args, "-F", "199" if opts.stacks else "399", "-e", "cycles" if opts.kernel else "cycles:u",
                           "-o", f"/capture/{prefix}.data", "--"]
    (out / (prefix + ".command.json")).write_text(json.dumps(cmd, indent=2))
    with (out / (prefix + ".log")).open("w") as log:
        result = subprocess.check_output(cmd, text=True, stderr=log)
    line, = [l for l in result.splitlines() if l.startswith("PACKETS ")]
    _, count, start, first, last, end = line.split()
    if int(count) != case[-1]:
        raise ValueError((case, count))
    return dict(prefix=prefix, frames=int(count), start=int(start), first=int(first), last=int(last), end=int(end))

try:
    with ThreadPoolExecutor(2) as pool, (out / "timings.jsonl").open("x", buffering=1) as timings:
        for index in opts.cases:
            case = bench["CASES"][index]
            for streams in opts.streams:
                for mode in ("before", "stat", "record", "after"):
                    futures = [pool.submit(worker, index, streams, mode, n) for n in range(streams)]
                    workers = [f.result() for f in futures]
                    print(json.dumps(dict(index=index, streams=streams, mode=mode, workers=workers)), file=timings)
                # Resolve shared-library symbols in the same mount namespace as the workers.
                for n in range(streams):
                    name = f"{index}-{streams}-record-{n}"
                    with (out / (name + ".report")).open("w") as report:
                        subprocess.run(["podman", "exec", cid, *perf, "report", "--stdio", "--no-children",
                                        *symbols, "--no-demangle-kernel", "--show-nr-samples", "--show-total-period",
                                        "--sort", "dso,symbol", "--field-separator", ";", "--percent-limit", "0",
                                        "-i", f"/capture/{name}.data"], check=True, stdout=report)
                    if opts.stacks:
                        with (out / (name + ".stacks")).open("w") as stacks:
                            subprocess.run(["podman", "exec", cid, *perf, "script", *symbols, "-F", "period,ip,sym,dso",
                                            "-i", f"/capture/{name}.data"], check=True, stdout=stacks)
                print(f"{case[1]}: {streams} stream(s) finished", flush=True)
finally:
    subprocess.run(["podman", "stop", "--ignore", "-t", "0", cid], check=True, stdout=subprocess.DEVNULL)
