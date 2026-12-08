#!/usr/bin/env python3
"""Compare standalone and overlapping cropped P010 VPP and Main10 sessions."""

import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import runpy
import signal
import subprocess
import time

TOOLS = Path(__file__).resolve().parent
bench = runpy.run_path(TOOLS / "check-vaapi-concurrent-transcode.py")
FRAME_COUNT = 48
WORKERS = ("encode", "scale")


def command(args, name, output):
    argv = ["timeout", "-k", "2", "30", args.ffmpeg, "-nostdin", "-hide_banner", "-v", "error",
            "-xerror", "-filter_threads", "1", "-init_hw_device", f"vaapi=tegra:{args.device}",
            "-filter_hw_device", "tegra", "-f", "lavfi", "-i",
            "testsrc2=size=854x478:rate=24,format=p010le", "-frames:v", str(FRAME_COUNT), "-an"]
    if name == "encode":
        return [*argv, "-vf", "hwupload", "-c:v", "hevc_vaapi", "-profile:v", "main10",
                "-rc_mode", "CQP", "-qp", "24", "-bf", "0", "-refs", "1", "-g", "12",
                "-f", "matroska", output / "main10.mkv"]
    return [*argv, "-vf", "hwupload,scale_vaapi=w=320:h=180:format=p010le,hwdownload,format=p010le",
            "-f", "framemd5", output / "scale.frames"]


def signal_group(child, signum):
    try:
        os.killpg(child.pid, signum)
    except ProcessLookupError:
        pass


def stop(jobs):
    for child in jobs:
        signal_group(child, signal.SIGTERM)
    for child in jobs:
        try:
            child.wait(timeout=3)
        except subprocess.TimeoutExpired:
            pass
        finally:
            signal_group(child, signal.SIGKILL)
            child.wait()


def media_timestamps(trace, engine):
    output = subprocess.check_output([TOOLS / "count-engine-submits", engine, trace,
                                      "--exclude-fence-only", "--timestamps"], text=True, timeout=5)
    return [float(line) for line in output.splitlines()]


def verify_trace(output):
    stamps = {}
    for worker, engine in (("encode", "nvenc"), ("scale", "0x5d")):
        trace = output / f"{worker}.drm"
        stamps[worker] = media_timestamps(trace, engine)
        total = len(stamps[worker])
        if worker == "encode":
            vic = len(media_timestamps(trace, "0x5d"))
            if total != FRAME_COUNT or vic != FRAME_COUNT:
                raise RuntimeError(f"expected {FRAME_COUNT} encode and tiling jobs, got {total} and {vic}")
        elif total < FRAME_COUNT:
            raise RuntimeError(f"too few VIC scaling jobs: {total}")
    first = max(times[0] for times in stamps.values())
    last = min(times[-1] for times in stamps.values())
    shared = {name: sum(first <= stamp <= last for stamp in times) for name, times in stamps.items()}
    if last <= first or min(shared.values()) < 2:
        raise RuntimeError("media-engine submissions from the two workers did not overlap")
    (output / "overlap.json").write_text(json.dumps({"seconds": last - first, "jobs": shared}, indent=2))


def run(args, label, workers, trace=False):
    output = args.output / label
    output.mkdir()
    cursor = bench["cursor"]()
    jobs = {}
    env = dict(os.environ, LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(args.driver),
               TMPDIR=str(args.output / "tmp"))
    for key in tuple(env):
        if key == "LD_PRELOAD" or key.startswith("TEGRA_DRM_"):
            del env[key]
    samples = []
    processes_overlapped = False
    with ExitStack() as files:
        try:
            for worker in workers:
                argv = command(args, worker, output)
                (output / f"{worker}.command.json").write_text(json.dumps(list(map(str, argv)), indent=2))
                error_log = files.enter_context((output / f"{worker}.log").open("wb"))
                job_env = dict(env)
                if trace:
                    job_env.update(LD_PRELOAD=str(args.observer), TEGRA_DRM_TRACE=str(output / f"{worker}.drm"))
                jobs[worker] = subprocess.Popen(argv, env=job_env, stdout=error_log, stderr=error_log,
                                                start_new_session=True)
            while any(job.poll() is None for job in jobs.values()):
                processes_overlapped |= len(jobs) > 1 and all(job.poll() is None for job in jobs.values())
                samples.append(bench["memory"]())
                if any(job.poll() not in (None, 0) for job in jobs.values()):
                    break
                if bench["MEDIA_FAULT"].search(bench["read_kernel"](cursor)):
                    break
                time.sleep(0.1)
        finally:
            stop(jobs.values())
            kernel = bench["read_kernel"](cursor)
            (output / "kernel.log").write_text(kernel)
            (output / "memory.json").write_text(json.dumps(samples))
    if bench["MEDIA_FAULT"].search(kernel) or any(job.returncode for job in jobs.values()):
        raise RuntimeError(f"media fault or worker failure during {label}")

    if len(workers) > 1 and not processes_overlapped:
        raise RuntimeError(f"{label}: no overlapping worker lifetimes")

    if "encode" in workers:
        media = output / "main10.mkv"
        probe = subprocess.check_output(
            [args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
             "stream=codec_name,profile,pix_fmt", "-of", "json", media], timeout=10,
        )
        expected = {"codec_name": "hevc", "profile": "Main 10", "pix_fmt": "yuv420p10le"}
        if json.loads(probe)["streams"] != [expected]:
            raise RuntimeError(f"{label}/encode is missing Main10 video")
        (output / "encode-profile.json").write_bytes(probe)
        subprocess.run([args.native, "-nostdin", "-v", "error", "-xerror", "-threads", "1",
                        "-c:v", "hevc", "-i", media, "-fps_mode", "passthrough", "-an", "-f", "framemd5",
                        output / "encode.frames"], env=env, check=True, timeout=30)
        with media.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        (output / "media.sha256").write_text(f"{digest}  main10.mkv\n")
    hashes = {}
    for worker in workers:
        data = (output / f"{worker}.frames").read_bytes()
        width, height = (854, 478) if worker == "encode" else (320, 180)
        lines = data.splitlines()
        frames = [line.split(b",") for line in lines if line.startswith(b"0,")]
        if (f"#dimensions 0: {width}x{height}".encode() not in lines or b"#tb 0: 1/24" not in lines or
                len(frames) != FRAME_COUNT or
                any(int(fields[2]) != i or int(fields[3]) != 1 or int(fields[4]) != width * height * 3
                    for i, fields in enumerate(frames))):
            raise RuntimeError(f"{label}/{worker}: unexpected output dimensions, count or timestamps")
        hashes[worker] = data
    if trace:
        verify_trace(output)
    return hashes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=lambda value: Path(value).resolve(),
                        help="driver built with TEGRA_EXPERIMENTAL_HEVC_PACKED_CQP=ON")
    for name in ("ffmpeg", "native", "ffprobe", "observer", "output"):
        parser.add_argument(name, type=lambda value: Path(value).resolve())
    parser.add_argument("--device", default="/dev/dri/renderD128")
    parser.add_argument("--rounds", type=int, default=4)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    args.output.mkdir(mode=0o700)
    (args.output / "tmp").mkdir(mode=0o700)
    (args.output / "boot-id.txt").write_text(Path("/proc/sys/kernel/random/boot_id").read_text())
    with (args.output / "inputs.sha256").open("w") as manifest:
        subprocess.run(["sha256sum", args.driver / "tegra_direct_drv_video.so", args.ffmpeg,
                        args.native, args.ffprobe, args.observer, Path(__file__),
                        TOOLS / "check-vaapi-concurrent-transcode.py", TOOLS / "count-engine-submits"], stdout=manifest, check=True)
    baseline = {}
    for worker in WORKERS:
        baseline.update(run(args, f"standalone-{worker}", [worker]))
    for index in range(args.rounds + 1):
        label = "shared-traced" if index == 0 else f"shared-{index:03d}"
        if run(args, label, WORKERS, trace=index == 0) != baseline:
            raise RuntimeError(f"{label} output differs from the standalone controls")
        # Keep the standalone and traced media. The soak copies have
        # validated frame and file hashes and can be discarded.
        if index:
            (args.output / label / "main10.mkv").unlink()
        print(f"{label}: {FRAME_COUNT} encode and {FRAME_COUNT} scale frames match", flush=True)


def interrupt(_signal, _frame):
    raise KeyboardInterrupt


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, interrupt)
    main()
