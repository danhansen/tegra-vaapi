#!/usr/bin/env python3
"""Benchmark matched Xavier decode, encode and transcode with warm containers."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
from statistics import median
import subprocess
import time


DEVICES = ("/dev/dri/renderD128", "/dev/host1x-fence", "/dev/nvmap", "/dev/nvsciipc",
           "/dev/nvgpu/igpu0/ctrl", "/dev/nvgpu/igpu0/power",
           "/dev/null:/dev/v4l2-nvdec", "/dev/null:/dev/v4l2-nvenc")
CASES = (
    ("decode", "720p AVC", "h264", "nv12", 120),
    ("decode", "4K HEVC Main10", "hevc", "p010le", 48),
    ("encode", "480p AVC", "h264", "854x480", 120),
    ("encode", "1080p HEVC Main", "hevc", "1920x1080", 72),
    ("transcode", "720p AVC to 480p AVC", "h264", "nv12", 120),
    ("transcode", "4K HEVC Main10 to 480p AVC", "hevc", "p010le", 48),
)


# Eight NV12 frames used by the published encoder comparisons.
RAW_FIXTURE_SHA256 = {
    "854x480": "89c82abd12749da9ea37506115283f0b690e1ce161cb53bf143295d3c0349937",
    "1920x1080": "63a76a9f81dc2cf90edd142462b5d331de5015250f35f6f2695add06f9d9ad1a",
}


def generate_raw_fixture(size, directory):
    path = directory / f"{size}.nv12"
    with path.open("x+b") as output:
        try:
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-filter_threads", "1",
                            "-f", "lavfi", "-i", f"testsrc2=size={size}:rate=24",
                            "-frames:v", "8", "-threads:v", "1", "-pix_fmt", "nv12",
                            "-f", "rawvideo", "pipe:1"], stdout=output, check=True)
            output.seek(0)
            checksum = hashlib.sha256()
            for block in iter(lambda: output.read(1024 * 1024), b""):
                checksum.update(block)
            if checksum.hexdigest() != RAW_FIXTURE_SHA256[size]:
                raise ValueError(f"{size} generated pixels differ from the reference fixture")
        except BaseException:
            path.unlink()
            raise
    return path


def start(backend, image, avc, hevc, raw, stack, packet_timer=None, va_driver=None):
    devices = DEVICES if backend == "nvmpi" else (DEVICES[0], DEVICES[2])
    args = ["podman", "run", "--detach", "--rm", "--pull=never", "--network", "none",
            "--read-only", "--read-only-tmpfs=false", "--userns", "host", "--user", "0:0",
            "--cap-drop", "all", "--security-opt", "label=disable", "--security-opt", "no-new-privileges", "--group-add", "keep-groups",
            "--volume", f"{avc}:/avc.mp4:ro", "--volume", f"{hevc}:/hevc.mp4:ro"]
    for size, path in raw.items():
        if path:
            args += ["--volume", f"{path.resolve()}:/raw-{size}.nv12:ro"]
    if packet_timer:
        args += ["--volume", f"{packet_timer.resolve()}:/packet-timer:ro"]
    if backend == "vaapi" and va_driver:
        args += ["--volume", f"{va_driver.resolve()}:/usr/lib/jellyfin-ffmpeg/lib/dri/tegra_direct_drv_video.so:ro"]
    for dev in devices:
        args += ["--device", dev]
    if backend == "vaapi":
        args += ["--env", "LIBVA_DRIVER_NAME=tegra_direct",
                 "--env", "LIBVA_DRIVERS_PATH=/usr/lib/jellyfin-ffmpeg/lib/dri"]
    args += ["--entrypoint", "/bin/sleep", image, "infinity"]
    container = subprocess.check_output(args, text=True, timeout=30).strip()
    stack.callback(subprocess.run, ["podman", "stop", "--ignore", "-t", "2", container],
                   check=True, timeout=10, stdout=subprocess.DEVNULL)
    return container, args


def command(backend, container, case, packet_timer=False, va_async_depth=None):
    operation, _, codec, fmt, frames = case
    va = backend == "vaapi"
    binary = "/usr/lib/jellyfin-ffmpeg/ffmpeg" if va else "/usr/bin/jetson-ffmpeg"
    args = ["timeout", "-k", "3", "85", "podman", "exec", container]
    if packet_timer:
        args.append("/packet-timer")
    args += [binary, "-nostdin", "-hide_banner", "-v", "warning", "-xerror", "-threads", "1", "-filter_threads", "1"]
    if operation == "encode":
        if va:
            args += ["-vaapi_device", DEVICES[0]]
        args += ["-stream_loop", "-1", "-f", "rawvideo", "-pixel_format", "nv12", "-video_size",
                 fmt, "-framerate", "24", "-i", f"/raw-{fmt}.nv12"]
        if va:
            args += ["-vf", "format=nv12,hwupload"]
    else:
        if va:
            args += ["-hwaccel", "vaapi", "-hwaccel_device", DEVICES[0], "-hwaccel_output_format", "vaapi",
                     "-c:v", codec]
        else:
            args += ["-c:v", codec + "_nvmpi", "-output_format", fmt]
        args += ["-i", f"/{'avc' if codec == 'h264' else 'hevc'}.mp4"]
        if operation == "decode":
            if va:
                args += ["-vf", f"hwdownload,format={fmt}"]
            args += ["-c:v", "rawvideo", "-threads:v", "1", "-pix_fmt", fmt]
        else:
            args += ["-vf", "scale_vaapi=w=854:h=480:format=nv12" if va else "scale=854:480,format=nv12"]
    if operation != "decode":
        target = codec if operation == "encode" else "h264"
        args += ["-c:v", f"{target}_{backend}", "-profile:v", "main", "-g", "48", "-bf", "0",
                 "-b:v", "2M", "-maxrate:v", "2M", "-bufsize:v", "4M"]
        args += ["-rc_mode", "CBR"] if va else ["-rc", "cbr"]
        if va and va_async_depth is not None:
            args += ["-async_depth", str(va_async_depth)]
    stats = (["-stats_mux_pre", "pipe:1", "-stats_mux_pre_fmt", "MUXPOINT {n}"] if packet_timer else
             ["-stats_period", "0.05", "-progress", "pipe:1"])
    return args + ["-map", "0:v:0", "-an", "-frames:v", str(frames), "-fps_mode", "passthrough",
                   "-nostats", *stats, "-f", "null", "-"]


def measure(args, stem, expected):
    stem.with_suffix(".command.json").write_text(json.dumps(args, indent=2))
    progress = []
    samples = []
    with stem.with_suffix(".log").open("wb") as log:
        start_at = time.monotonic()
        with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=log) as child:
            for line in child.stdout:
                progress.append(line)
                if line.startswith(b"frame="):
                    count = int(line.split(b"=", 1)[1])
                    if count > 0 and (not samples or count > samples[-1][0]):
                        samples.append((count, time.monotonic()))
            rc = child.wait()
        end = time.monotonic()
    stem.with_suffix(".progress").write_bytes(b"".join(progress))
    if "/packet-timer" in args and rc == 0:
        record = next((line.split() for line in progress if line.startswith(b"PACKETS ")), [])
        if len(record) == 6:
            count, launch, first, last, finish = map(int, record[1:])
            if count == expected and launch <= first <= last <= finish:
                return dict(start=launch / 1e9, end=finish / 1e9, rc=rc, frames=count,
                            first_ms=(first - launch) / 1e6, first_reported_frames=1,
                            host_start=start_at, host_end=end, host_first_ms=(first / 1e9 - start_at) * 1000)
    frames = samples[-1][0] if samples else 0
    result = {"start": start_at, "end": end, "rc": rc, "frames": frames}
    if rc == 0 and frames == expected:
        count, stamp = samples[0]
        result.update(first_ms=1000 * (stamp - start_at), first_reported_frames=count)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("avc", type=Path)
    p.add_argument("hevc", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--va-image", default="localhost/go-vod-tegra-vaapi:eec99b3-stock")
    p.add_argument("--nvmpi-image", default="ghcr.io/danhansen/go-vod-jetson:11.1.4-l4t36.5.2-r6")
    p.add_argument("--rounds", type=int, default=2)
    p.add_argument("--packet-timer", type=Path, help="compiled measure-ffmpeg-packets executable for in-container timing")
    p.add_argument("--va-async-depth", type=int, help="VA encoder queue depth (uses the FFmpeg default when omitted)")
    p.add_argument("--va-driver", type=Path, help="override the VA image driver with this ARM64 shared module")
    p.add_argument("--min-available-mib", type=int, help="stop the owned benchmark container if host memory falls below this level")
    p.add_argument("--frames", type=int, help="override the frame count for a selected workload")
    p.add_argument("--streams", nargs="+", type=int, default=[1, 2])
    p.add_argument("--workload", choices=[case[1] for case in CASES])
    p.add_argument("--backend", choices=("vaapi", "nvmpi"))
    p.add_argument("--raw480", type=Path, help="854x480 NV12 raw frames for the AVC encode case")
    p.add_argument("--raw1080", type=Path, help="1920x1080 NV12 raw frames for the HEVC encode case")
    opts = p.parse_args()
    if opts.va_async_depth is not None and opts.va_async_depth < 1:
        p.error("--va-async-depth must be positive")
    if opts.rounds < 1:
        p.error("--rounds must be positive")
    if opts.frames is not None and (opts.frames < 2 or not opts.workload):
        p.error("--frames requires a selected workload and at least two frames")
    raw = {"854x480": opts.raw480, "1920x1080": opts.raw1080}
    required_sizes = [size for operation, workload, _, size, _ in CASES
                      if operation == "encode" and (opts.workload is None or workload == opts.workload)]
    for size in required_sizes:
        if raw[size] is not None and not raw[size].is_file():
            p.error(f"raw NV12 fixture does not exist: {raw[size]}")
    if min(opts.streams) < 1 or len(set(opts.streams)) != len(opts.streams):
        p.error("--streams requires distinct positive counts")
    opts.output.mkdir(mode=0o700)
    for size in required_sizes:
        if raw[size] is None:
            raw[size] = generate_raw_fixture(size, opts.output)
    rows = []
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=max(opts.streams)) as pool:
        containers = {}
        for backend, image in (("vaapi", opts.va_image), ("nvmpi", opts.nvmpi_image)):
            if opts.backend and opts.backend != backend:
                continue
            containers[backend], invocation = start(backend, image, opts.avc.resolve(), opts.hevc.resolve(), raw, stack,
                                                   opts.packet_timer, opts.va_driver)
            (opts.output / f"{backend}-container.json").write_text(json.dumps(invocation, indent=2))
        for case_index, case in enumerate(CASES):
            if opts.workload and opts.workload != case[1]:
                continue
            if opts.frames is not None:
                case = (*case[:-1], opts.frames)
            for streams in opts.streams:
                for round_index in range(opts.rounds):
                    order = list(containers)
                    if round_index % 2:
                        order.reverse()
                    for backend in order:
                        args = command(backend, containers[backend], case, opts.packet_timer, opts.va_async_depth)
                        prefix = opts.output / f"{case_index}-{streams}-{round_index}-{backend}"
                        futures = [pool.submit(measure, args, prefix.with_name(f"{prefix.name}-{i}"), case[-1])
                                   for i in range(streams)]
                        memory_limited = False
                        while opts.min_available_mib and not all(future.done() for future in futures):
                            lines = Path("/proc/meminfo").read_text().splitlines()
                            available = next(int(line.split()[1]) for line in lines if line.startswith("MemAvailable:"))
                            if available < 1024 * opts.min_available_mib:
                                memory_limited = True
                                subprocess.run(["podman", "stop", "--ignore", "-t", "2", containers[backend]],
                                               check=True, timeout=10, stdout=subprocess.DEVNULL)
                                break
                            time.sleep(0.1)
                        workers = [future.result() for future in futures]
                        row = dict(operation=case[0], workload=case[1], streams=streams,
                                   backend=backend, trial=round_index+1, workers=workers)
                        if memory_limited:
                            row["memory_limited"] = True
                        if not memory_limited and all("first_ms" in worker for worker in workers):
                            wall = max(w["end"] for w in workers) - min(w["start"] for w in workers)
                            row.update(first_ms=median(w["first_ms"] for w in workers),
                                       aggregate_fps=streams * case[-1] / wall)
                        rows.append(row)
                        (opts.output / "trials.json").write_text(json.dumps(rows, indent=2))
                        print(case[0], case[1], streams, backend, round_index+1,
                              (round(row["first_ms"]), round(row["aggregate_fps"], 1))
                              if "first_ms" in row else "memory limited" if memory_limited else "failed", flush=True)
                        if memory_limited:
                            return


if __name__ == "__main__":
    main()
