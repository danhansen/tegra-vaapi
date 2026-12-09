#!/usr/bin/env python3
"""Trace one isolated Xavier FFmpeg worker through a private tracefs instance."""
import argparse
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import time
import uuid


def write_probe_command(path, command):
    # Python append streams seek to EOF on open. Tracefs seq_files reject
    # SEEK_END. Append a single control command without seeking or truncating.
    data = (command + "\n").encode("ascii")
    fd = os.open(path, os.O_WRONLY | os.O_APPEND)
    try:
        if os.write(fd, data) != len(data):
            raise OSError(f"short tracefs write to {path}")
    finally:
        os.close(fd)


def register_timings(root, inst, symbols, dynamic):
    group = "tegra_va_" + uuid.uuid4().hex[:10]
    active = []
    for name, qualified in symbols.items():
        # Fprobe entry and return events use function names. Only select a
        # bare name when it resolves to one traceable function on this host.
        for control_name, entry, ret in (
            ("dynamic_events", ("f", name), ("f", name + "%return")),
            ("kprobe_events", ("p", qualified), ("r", qualified)),
        ):
            control = root / control_name
            pair = []
            try:
                for (kind, target), suffix in zip((entry, ret), ("entry", "return")):
                    event = f"{group}/{name.strip('_')}_{suffix}"
                    command = f"{kind}:{event} {target}"
                    write_probe_command(control, command)
                    dynamic.append((control, event))
                    pair.append(event)
                for event in pair:
                    command = f"enable {event}"
                    (inst / "events" / event / "enable").write_text("1\n")
            except OSError as err:
                print(f"{control_name}: {command}: {err}", file=sys.stderr)
                try:
                    detail = (root / "error_log").read_text().strip().splitlines()
                    if detail:
                        print("\n".join(detail[-8:]), file=sys.stderr)
                except OSError:
                    pass
                for event in reversed(pair):
                    (inst / "events" / event / "enable").write_text("0\n")
                    write_probe_command(control, f"-:{event}")
                    dynamic.remove((control, event))
                continue
            active.append(name)
            print(f"enabled {control_name} entry/return pair for {qualified}", file=sys.stderr)
            break
    if not active:
        raise RuntimeError("no function timing pair could be enabled; worker was not released")


def capture(pid, graph):
    # Only this branch runs under sudo. It writes exclusively to a new trace instance.
    if os.geteuid() != 0 or "SUDO_UID" not in os.environ:
        raise RuntimeError("capture requires sudo from the benchmark account")
    proc = Path(f"/proc/{pid}")
    owner = int(next(l.split()[1] for l in (proc / "status").read_text().splitlines() if l.startswith("Uid:")))
    if owner != int(os.environ["SUDO_UID"]) or b"tegra-profile-gate" not in (proc / "cmdline").read_bytes().split(b"\0"):
        raise RuntimeError("expected the stopped benchmark gate owned by the invoking user")
    root = Path("/sys/kernel/tracing")
    inst = root / "instances" / ("tegra-profile-" + uuid.uuid4().hex[:12])
    pidfd = os.pidfd_open(pid)
    inst.mkdir()
    dynamic = []
    try:
        def put(name, value):
            (inst / name).write_text(str(value) + "\n")
        put("tracing_on", 0)
        put("buffer_size_kb", 1024)
        put("trace_clock", "mono")
        put("set_event_pid", pid)
        put("options/event-fork", 1)
        for event in ("syscalls/sys_enter_ioctl", "syscalls/sys_exit_ioctl", "sched/sched_switch",
                      "sched/sched_wakeup", "dma_fence/dma_fence_wait_start", "dma_fence/dma_fence_wait_end"):
            enable = inst / "events" / event / "enable"
            if enable.exists():
                enable.write_text("1\n")
                print("enabled", event, file=sys.stderr)
            elif event.startswith("syscalls/"):
                # On AArch64 ioctl is syscall 29. Filter before enabling the raw event.
                if os.uname().machine != "aarch64":
                    raise RuntimeError("missing ioctl tracepoint")
                raw = "raw_syscalls/" + ("sys_enter" if "enter" in event else "sys_exit")
                put("events/" + raw + "/filter", "id == 29")
                put("events/" + raw + "/enable", 1)
        if graph:
            candidates = ("tegra_drm_ioctl_channel_map", "tegra_drm_ioctl_channel_unmap",
                          "__nvmap_dmabuf_begin_cpu_access", "__nvmap_dmabuf_end_cpu_access")
            symbols = {}
            duplicates = set()
            for row in (root / "available_filter_functions").read_text().splitlines():
                words = row.split()
                if words and words[0] in candidates:
                    if words[0] in symbols:
                        duplicates.add(words[0])
                    module = words[1].strip("[]") if len(words) > 1 else ""
                    symbols[words[0]] = (module + ":" if module else "") + words[0]
            for name in duplicates:
                del symbols[name]
            if graph == "--graph" and (inst / "set_graph_function").exists() and "function_graph" in (inst / "available_tracers").read_text().split():
                if not symbols:
                    raise RuntimeError("no traceable graph roots")
                put("set_graph_function", "\n".join(symbols))
                put("set_ftrace_pid", pid)
                put("options/function-fork", 1)
                put("max_graph_depth", 3)
                put("current_tracer", "function_graph")
                print("graph roots", *symbols, file=sys.stderr)
            else:
                # Probe definitions have unique names. Only enable them inside
                # the PID-filtered instance. Never select the global tracer.
                register_timings(root, inst, symbols, dynamic)
        put("tracing_on", 1)
        print("READY", flush=True)
        if not select.select([pidfd], [], [], 45)[0]:
            raise TimeoutError("benchmark did not exit within the capture window")
        put("tracing_on", 0)
        for stats in sorted((inst / "per_cpu").glob("cpu*/stats")):
            print(stats.parent.name, stats.read_text(), file=sys.stderr)
        with (inst / "trace").open() as trace:
            for line in trace:
                sys.stdout.write(line)
    finally:
        try:
            (inst / "tracing_on").write_text("0\n")
        finally:
            os.close(pidfd)
            try:
                inst.rmdir()
            finally:
                for path, event in reversed(dynamic):
                    write_probe_command(path, f"-:{event}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("invocation", type=Path)
    parser.add_argument("recorded_command", type=Path)
    parser.add_argument("output", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--graph", action="store_true")
    mode.add_argument("--probes", action="store_true")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("launch as the normal Podman user; only the capture helper uses sudo")
    subprocess.run(["sudo", "-v"], check=True)
    out = args.output.resolve()
    out.mkdir(mode=0o700)
    cid = subprocess.check_output(json.loads(args.invocation.read_text()), text=True).strip()
    try:
        cmd = json.loads(args.recorded_command.read_text())
        binary = next(i for i, s in enumerate(cmd) if s.endswith("/ffmpeg"))
        with (out / "worker.log").open("w") as log, (out / "progress").open("w") as progress:
            worker = subprocess.Popen(["podman", "exec", cid, "/bin/sh", "-c",
                'kill -STOP $$; exec "$@"', "tegra-profile-gate", *cmd[binary:]], stdout=progress, stderr=log)
            for _ in range(40):
                rows = subprocess.check_output(["podman","top",cid,"hpid","args"],text=True).splitlines()
                hits = [int(l.split()[0]) for l in rows if "tegra-profile-gate" in l]
                if len(hits) == 1 and Path(f"/proc/{hits[0]}/status").read_text().split("State:")[1].strip().startswith("T"):
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError("could not identify stopped container worker")
            with (out / "capture.log").open("w") as errors, (out / "trace.txt").open("wb") as trace:
                priv = ["sudo","-n","/usr/bin/python3","-I","-B",str(Path(__file__).resolve()),"--capture",str(hits[0])]
                if args.graph or args.probes:
                    priv.append("--probes" if args.probes else "--graph")
                with subprocess.Popen(priv,stdout=subprocess.PIPE,stderr=errors) as helper:
                    if helper.stdout.readline() != b"READY\n":
                        raise RuntimeError(f"capture setup failed; see {errors.name}")
                    os.kill(hits[0], signal.SIGCONT)
                    import shutil
                    shutil.copyfileobj(helper.stdout, trace)
                    if helper.wait() or worker.wait(timeout=10):
                        raise RuntimeError("capture or worker failed")
        print(out)
    finally:
        subprocess.run(["podman","stop","--ignore","-t","0",cid],check=True,stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--capture"]:
        capture(int(sys.argv[2]), next((s for s in sys.argv[3:] if s in ("--graph", "--probes")), ""))
    else:
        main()
