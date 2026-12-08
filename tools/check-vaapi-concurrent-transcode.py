#!/usr/bin/env python3
"""Compare isolated and simultaneous 480p hardware transcodes on Xavier."""

import argparse
from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import threading
import time


ENGINES = ("0xf0", "0xf5", "0x5d", "0x21", "0x22")
MEDIA_FAULT = re.compile(r"Unhandled context fault|VPR violation|cdma_timeout_handler|EMEM address decode error", re.I)
DEVICES = ("/dev/dri/renderD128", "/dev/host1x-fence", "/dev/nvmap", "/dev/nvsciipc",
           "/dev/nvgpu/igpu0/ctrl", "/dev/nvgpu/igpu0/power", "/dev/null:/dev/v4l2-nvdec", "/dev/null:/dev/v4l2-nvenc")
TOOLS = Path(__file__).resolve().parent


def memory():
    return {name: int(value) for name, value in re.findall(
        r"^(MemAvailable|SwapFree|CmaFree):\s+(\d+)", Path("/proc/meminfo").read_text(), re.M)}


def read_kernel(cursor):
    return subprocess.check_output(["journalctl", "-k", "-b", "--no-pager", "--after-cursor", cursor], text=True, timeout=5)


def cursor():
    log = subprocess.check_output(["journalctl", "-k", "-b", "-n1", "--show-cursor", "--no-pager"], text=True, timeout=5)
    return next(line.removeprefix("-- cursor: ") for line in log.splitlines() if line.startswith("-- cursor: "))


def command(args, backend, clip, run, trace):
    common = ["-nostdin", "-hide_banner", "-v", "error", "-xerror", "-nostats", "-stats_period", "0.05",
              "-progress", "pipe:1"]
    encoding = ["-map", "0:v:0", "-an", "-profile:v", "main", "-level:v", "3.1",
                "-g", "48", "-refs", "1", "-bf", "0", "-b:v", "2M", "-maxrate:v", "2M", "-bufsize:v", "4M",
                "-fps_mode", "passthrough", "-f", "mp4"]
    env = dict(os.environ, TMPDIR=str(run.parent.parent / "tmp"))
    if backend == "vaapi":
        env.update(LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(args.driver))
        if trace:
            env.update(LD_PRELOAD=str(args.va_observer), TEGRA_DRM_TRACE=str(run / "drm.log"))
        return ["timeout", "-k", "2", "75", str(args.ffmpeg), *common,
                "-init_hw_device", "vaapi=va:/dev/dri/renderD128", "-filter_hw_device", "va",
                "-hwaccel", "vaapi", "-hwaccel_device", "va", "-hwaccel_output_format", "vaapi", "-threads", "1",
                "-c:v", "h264", "-i", str(clip), "-vf", "scale_vaapi=w=854:h=480:format=nv12",
                "-c:v", "h264_vaapi", "-coder", "cabac", "-rc_mode", "CBR", *encoding, str(run / "video.mp4")], env
    warm_input = "a" if clip == args.clip_a else "b"
    nvmpi = ["/usr/bin/timeout", "-k", "2", "75", "/usr/bin/jetson-ffmpeg",
             *common, "-c:v", "h264_nvmpi", "-output_format", "nv12", "-resize", "854x480",
             "-i", f"/input-{warm_input}.mp4" if args.warm_container else "/input.mp4",
             "-c:v", "h264_nvmpi", "-cabac", "1", "-rc", "cbr", *encoding]
    if args.warm_container:
        # Vendor libraries may log to stdout. Reserve a descriptor for MP4
        # and send ordinary stdout to the same diagnostic log as stderr.
        return ["podman", "exec", args.warm_container, "/bin/sh", "-c",
                'exec "$@" 3>&1 1>&2', "sh", *nvmpi, "pipe:3"], env
    container = podman_run()
    container.extend(("-v", f"{clip}:/input.mp4:ro", "-v", f"{run}:/output"))
    if trace:
        container.extend(("-v", f"{args.nv_observer}:/observer.so:ro",
                          "-e", "LD_PRELOAD=/observer.so", "-e", "TEGRA_DRM_TRACE=/output/drm.log"))
    return [*container, "--entrypoint", nvmpi[0], args.image, *nvmpi[1:], "/output/video.mp4"], env


def podman_run():
    command = ["podman", "run", "--rm", "--pull=never", "--network", "none", "--cap-drop", "ALL",
               "--group-add", "keep-groups", "--security-opt", "label=disable", "--security-opt", "no-new-privileges"]
    for device in DEVICES:
        command.extend(("--device", device))
    return command


@contextmanager
def warm_nvmpi(args):
    if not args.packet_timing or args.backend == "vaapi":
        yield None
        return
    container = subprocess.check_output(
        [*podman_run(), "-d", "--init", "-v", f"{args.clip_a}:/input-a.mp4:ro", "-v", f"{args.clip_b}:/input-b.mp4:ro",
         "--entrypoint", "/usr/bin/sleep", args.image, "600"], text=True,
    ).strip()
    try:
        subprocess.run(["podman", "exec", container, "/usr/bin/jetson-ffmpeg", "-version"],
                       stdout=subprocess.DEVNULL, check=True)
        yield container
    finally:
        subprocess.run(["podman", "stop", "-t", "2", container], stdout=subprocess.DEVNULL, check=True)


def mp4_children(data, wanted):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        if not 8 <= size <= len(data) - offset:
            raise ValueError(f"invalid MP4 child box {kind!r}")
        if kind == wanted:
            yield data[offset + 8:offset + size]
        offset += size


def read_fragments(stream, media):
    first = last = None
    frames = 0
    pending = False
    for header in iter(lambda: stream.read(8), b""):
        if len(header) != 8:
            raise ValueError("truncated MP4 box header")
        size, kind = struct.unpack(">I4s", header)
        if not 8 <= size <= 32 * 1024 * 1024:
            raise ValueError(f"unexpected MP4 box size {size}")
        data = stream.read(size - 8)
        if len(data) != size - 8:
            raise ValueError(f"truncated MP4 box {kind!r}")
        if kind == b"moof":
            traf, = mp4_children(data, b"traf")
            trun, = mp4_children(traf, b"trun")
            samples, = struct.unpack_from(">I", trun, 4)
            if pending or samples != 1:
                raise ValueError("expected one video sample per MP4 fragment")
            pending = True
        elif kind == b"mdat":
            if not pending or not data:
                raise ValueError("expected nonempty media for the pending MP4 fragment")
            last = time.monotonic()
            if first is None:
                first = last
            frames += 1
            pending = False
        media.write(header)
        media.write(data)
    if pending:
        raise ValueError("missing media for the final MP4 fragment")
    return first, last, frames


def transcode(args, backend, clip, run, trace, start):
    run.mkdir()
    argv, env = command(args, backend, clip, run, trace)
    if args.packet_timing:
        progress = argv.index("-progress")
        del argv[progress:progress + 2]
        argv[-1:] = ["-movflags", "+delay_moov+default_base_moof+frag_every_frame",
                     "-flush_packets", "1", argv[-1] if args.warm_container and backend == "nvmpi" else "pipe:1"]
    (run / "command.json").write_text(json.dumps(argv, indent=2))
    start.wait(timeout=10)
    begun = time.monotonic()
    first = None
    frames = 0
    first_count = 1
    last = None
    with (run / "ffmpeg.log").open("w") as errors:
        with subprocess.Popen(argv, env=env, stdout=subprocess.PIPE, stderr=errors) as child:
            try:
                if args.packet_timing:
                    with (run / "video.mp4").open("wb") as media:
                        first, last, frames = read_fragments(child.stdout, media)
                else:
                    with (run / "progress.txt").open("wb") as progress:
                        for line in child.stdout:
                            progress.write(line)
                            if line.startswith(b"frame="):
                                frames = int(line.split(b"=", 1)[1])
                                if frames and first is None:
                                    first = time.monotonic()
                                    first_count = frames
            except BaseException:
                child.kill()
                raise
            status = child.wait()
    done = time.monotonic()
    if status or first is None or frames != args.frames:
        raise RuntimeError(f"{run} exited {status} with {frames} frames")
    delivery_end = last if last is not None else done
    return {"frames": frames, "delivery_end": delivery_end, "started": begun, "first": first, "finished": done,
            "first_seconds": first - begun, "fps": frames / (done - begun),
            "fps_after_first": (frames - first_count) / (delivery_end - first), "first_frame_count": first_count}


def validate(args, run):
    path = run / "video.mp4"
    base = [str(args.ffprobe), "-v", "error", "-select_streams", "v:0"]
    stream, = json.loads(subprocess.check_output(
        [*base, "-count_packets", "-show_entries", "stream=width,height,profile,nb_read_packets", "-of", "json", path]))["streams"]
    if stream != {"profile": "Main", "width": 854, "height": 480, "nb_read_packets": str(args.frames)}:
        raise RuntimeError(f"{path} has unexpected parameters {stream}")
    subprocess.run([str(args.ffmpeg), "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode", "-threads", "1",
                    "-c:v", "h264", "-i", path, "-an", "-pix_fmt", "nv12", "-f", "framemd5", run / "decoded.md5"],
                   check=True, timeout=45)
    checksums = (run / "decoded.md5").read_bytes()
    if sum(not line.startswith(b"#") for line in checksums.splitlines()) != args.frames:
        raise RuntimeError(f"{path} software decode frame count is wrong")
    return checksums


def engine_counts(run):
    trace = run / "drm.log"
    return {engine: int(subprocess.check_output(["bash", str(TOOLS / "count-engine-submits"), engine,
                                                trace, "--exclude-fence-only"])) for engine in ENGINES}


def batch(args, backend, label, clips, trace):
    root = args.output / f"{backend}-{label}"
    root.mkdir()
    start = threading.Barrier(len(clips) + 1)
    previous = cursor()
    samples = [memory()]
    with ThreadPoolExecutor(max_workers=len(clips)) as pool:
        workers = [pool.submit(transcode, args, backend, clip, root / key, trace, start) for key, clip in clips]
        start.wait(timeout=10)
        while any(not worker.done() for worker in workers):
            samples.append(memory())
            time.sleep(0.05)
        kernel = read_kernel(previous)
        (root / "kernel.log").write_text(kernel)
        if MEDIA_FAULT.search(kernel):
            raise RuntimeError(f"media engine fault logged under {root}")
        results = [worker.result() for worker in workers]
    samples.append(memory())
    (root / "memory-kib.json").write_text(json.dumps(samples))
    overlap = min(r["finished"] for r in results) - max(r["first"] for r in results)
    if len(results) > 1 and overlap <= 0:
        raise RuntimeError(f"transcodes did not overlap for {root}")
    aggregate = sum(r["frames"] for r in results) / (max(r["finished"] for r in results) - min(r["started"] for r in results))
    checksums = {}
    submit_times = []
    for (key, _), result in zip(clips, results, strict=True):
        run = root / key
        checksums[key] = validate(args, run)
        if trace:
            counts = engine_counts(run)
            result["engine_submits"] = counts
            if backend == "vaapi" and (counts["0xf0"] + counts["0xf5"], counts["0x5d"], counts["0x21"] + counts["0x22"]) != (
                    args.frames, 2 * args.frames, args.frames):
                raise RuntimeError(f"{run} did not use the expected VA-API pipeline: {counts}")
            if not (counts["0xf0"] + counts["0xf5"] and counts["0x5d"] and counts["0x21"] + counts["0x22"]):
                raise RuntimeError(f"{run} is missing decoder, VIC or encoder submissions: {counts}")
            with (run / "drm.log").open() as events:
                submit_times.append([float(line.split()[0]) for line in events if "submit.return rc=0" in line])
    if trace and len(submit_times) > 1:
        first_shared = max(min(times) for times in submit_times)
        last_shared = min(max(times) for times in submit_times)
        jobs_shared = [sum(first_shared <= value <= last_shared for value in times) for times in submit_times]
        if min(jobs_shared) < 2:
            raise RuntimeError(f"{root} did not submit jobs from both processes in the same interval")
        for result, jobs in zip(results, jobs_shared, strict=True):
            result["submits_in_overlap"] = jobs
    (root / "result.json").write_text(json.dumps({"streams": results, "aggregate_fps": aggregate,
                                                 "overlap_seconds": overlap}, indent=2))
    print(f"{backend} {label}: {aggregate:.1f} aggregate fps, first output "
          + ", ".join(f"{r['first_seconds']:.2f}s" for r in results), flush=True)
    return checksums


def soak(args, backend, clips, isolated):
    for index in range(1, args.soak_rounds + 1):
        label = f"soak-{index:03d}"
        if batch(args, backend, label, clips, False) != isolated:
            raise RuntimeError(f"{backend} {label} changed decoded output relative to the isolated runs")
        discard_verified_media(args.output / f"{backend}-{label}", clips)


def discard_verified_media(root, clips):
    # Keep commands, timings and decoded hashes even when removing verified output.
    with (root / "output.sha256").open("w") as manifest:
        for key, _ in clips:
            path = root / key / "video.mp4"
            with path.open("rb") as media:
                digest = hashlib.file_digest(media, "sha256").hexdigest()
            manifest.write(f"{digest}  {path.relative_to(root)}\n")
    for key, _ in clips:
        (root / key / "video.mp4").unlink()


def scale(args, backend, clips, isolated):
    for index in range(1, args.scale_rounds + 1):
        for count in args.stream_counts:
            sources = [clips[i % len(clips)] for i in range(count)]
            streams = [(f"{key}{i + 1}", clip) for i, (key, clip) in enumerate(sources)]
            label = f"scale-{count:02d}-{index:03d}"
            expected = {stream: isolated[source] for (stream, _), (source, _) in zip(streams, sources, strict=True)}
            if batch(args, backend, label, streams, False) != expected:
                raise RuntimeError(f"{backend} {label} changed decoded output relative to the isolated runs")
            discard_verified_media(args.output / f"{backend}-{label}", streams)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("driver", "ffmpeg", "ffprobe", "va_observer", "nv_observer", "clip_a", "clip_b", "output"):
        parser.add_argument(arg, type=lambda value: Path(value).resolve())
    parser.add_argument("--image", required=True)
    parser.add_argument("--backend", choices=("both", "vaapi", "nvmpi"), default="both")
    parser.add_argument("--frames", type=int, default=336)
    parser.add_argument("--packet-timing", action="store_true",
                        help="time the first complete one-frame MP4 fragment with nvmpi in a warm container")
    parser.add_argument("--soak-rounds", type=int, default=0, metavar="N",
                        help="add N concurrent pairs, retaining decoded hashes and discarding verified media")
    parser.add_argument("--stream-counts", type=int, nargs="+", default=(), metavar="N",
                        help="measure a scaling sweep at these stream counts, cycling through the two inputs")
    parser.add_argument("--scale-rounds", type=int, default=3, metavar="N",
                        help="repeat each stream count N times when measuring scaling")
    args = parser.parse_args()
    if any(n < 1 for n in args.stream_counts) or len(set(args.stream_counts)) != len(args.stream_counts):
        parser.error("--stream-counts must be distinct positive integers")
    if args.scale_rounds < 1:
        parser.error("--scale-rounds must be positive")
    if args.stream_counts and args.soak_rounds:
        parser.error("choose a scale sweep or a two-stream soak")
    if args.soak_rounds < 0:
        parser.error("--soak-rounds must be nonnegative")
    if args.frames < 2:
        parser.error("the clips must contain at least two frames")
    args.output.mkdir(mode=0o700)
    (args.output / "tmp").mkdir(mode=0o700)
    files = [args.driver / "tegra_direct_drv_video.so", args.ffmpeg, args.ffprobe, args.va_observer,
             args.nv_observer, args.clip_a, args.clip_b]
    with (args.output / "manifest.txt").open("w") as manifest:
        print("timing:", "first complete media fragment" if args.packet_timing else "first positive progress report", file=manifest)
        subprocess.run(["uname", "-r"], stdout=manifest, check=True)
        subprocess.run(["sha256sum", *files], stdout=manifest, check=True)
        subprocess.run(["podman", "image", "inspect", "--format", "{{.Id}} {{.Digest}}", args.image],
                       stdout=manifest, check=True)
    clips = [("a", args.clip_a), ("b", args.clip_b)]
    backends = ("vaapi", "nvmpi") if args.backend == "both" else (args.backend,)
    with warm_nvmpi(args) as args.warm_container:
        for backend in backends:
            isolated = {}
            for case in clips:
                isolated.update(batch(args, backend, f"single-{case[0]}", [case], False))
            if args.stream_counts:
                scale(args, backend, clips, isolated)
                continue
            cases = (("dual", False),) if args.packet_timing else (("dual", False), ("dual-traced", True))
            for label, trace in cases:
                observed = batch(args, backend, label, clips, trace)
                if observed != isolated:
                    raise RuntimeError(f"{backend} {label} changed decoded output relative to the isolated runs")
            soak(args, backend, clips, isolated)



if __name__ == "__main__":
    main()
