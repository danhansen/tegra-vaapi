#!/usr/bin/env python3
"""Compare two libva driver directories with identical synthetic inputs."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time


def run(driver, codec, size, frames):
    pixel = "p010le" if codec == "main10" else "nv12"
    encoder = "hevc" if codec == "main10" else codec
    rate = ["-rc_mode", "CBR", "-b:v", "2M", "-maxrate", "2M", "-bufsize", "4M"]
    if codec == "vp9":
        rate = ["-rc_mode", "CQP", "-global_quality", "80", "-i_qfactor", "1", "-i_qoffset", "0", "-refs", "1"]
    output = {"vp9": "ivf", "h264": "h264", "hevc": "hevc"}[encoder]
    args = ["ffmpeg", "-nostdin", "-hide_banner", "-v", "error", "-xerror", "-filter_threads", "1",
            "-vaapi_device", "/dev/dri/renderD128", "-f", "lavfi", "-i",
            f"testsrc2=size={size}:rate=24,format={pixel}", "-vf", "hwupload",
            "-c:v", encoder + "_vaapi", *rate, "-bf", "0", "-g", "48",
            "-frames:v", str(frames), "-f", output, "pipe:1"]
    env = dict(os.environ, LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(driver.resolve()))
    start = time.monotonic()
    payload = subprocess.check_output(args, env=env, timeout=90)
    elapsed = time.monotonic() - start
    return dict(driver=str(driver), codec=codec, size=size, fps=frames / elapsed,
                sha256=hashlib.sha256(payload).hexdigest(), command=args)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("control", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--frames", type=int, default=240)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--streams", type=int, choices=(1, 2), default=1)
    opts = parser.parse_args()
    for codec, size in [("h264", "854x480"), ("h264", "1920x1080"), ("vp9", "1280x720"),
                        ("hevc", "1920x1080"), ("main10", "1920x1080")]:
        for trial in range(opts.rounds):
            order = [opts.control, opts.candidate]
            if trial % 2:
                order.reverse()
            hashes = []
            for driver in order:
                if opts.streams == 1:
                    result = run(driver, codec, size, opts.frames)
                else:
                    start = time.monotonic()
                    with ThreadPoolExecutor(opts.streams) as pool:
                        futures = [pool.submit(run, driver, codec, size, opts.frames) for _ in range(opts.streams)]
                        workers = [future.result() for future in futures]
                    elapsed = time.monotonic() - start
                    if len({worker["sha256"] for worker in workers}) != 1:
                        raise ValueError("concurrent streams produced different output")
                    result = dict(workers[0], fps=opts.streams * opts.frames / elapsed)
                print(json.dumps(dict(trial=trial, streams=opts.streams, **result)), flush=True)
                hashes.append(result["sha256"])
            if hashes[0] != hashes[1]:
                raise ValueError(f"{codec} {size}: encoded output differed")
