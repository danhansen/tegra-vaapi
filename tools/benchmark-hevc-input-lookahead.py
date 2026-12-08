#!/usr/bin/env python3
"""Compare two local VA modules using two independent 1080p HEVC I/P workers."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time


def worker(ffmpeg, module, stem, frames, observer):
    env = dict(os.environ, LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(module),
               TMPDIR=str(stem.parent / "tmp"))
    if observer:
        env.update(LD_PRELOAD=str(observer), TEGRA_DRM_OBSERVE_ENCODER_FENCES="1",
                   TEGRA_DRM_TRACE=str(stem.with_suffix(".drm")))
    command = [ffmpeg, "-nostdin", "-hide_banner", "-v", "info", "-benchmark", "-xerror",
               "-filter_threads", "1", "-vaapi_device", "/dev/dri/renderD128",
               "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=24,format=nv12",
               "-vf", "hwupload", "-an", "-frames:v", str(frames), "-c:v", "hevc_vaapi",
               "-profile:v", "main", "-rc_mode", "CBR", "-b:v", "2M", "-maxrate", "2M",
               "-bufsize", "4M", "-bf", "0", "-g", "48", "-f", "hevc", "pipe:1"]
    with stem.with_suffix(".log").open("wb") as log:
        data = subprocess.check_output(command, env=env, stderr=log, timeout=90)
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("baseline", "candidate", "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--observer", type=Path, help="add a separate traced 72-picture pair")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(mode=0o700)
    (out / "tmp").mkdir()
    rows = []
    with ThreadPoolExecutor(max_workers=2) as pool:
        for trial in range(3 + int(bool(args.observer))):
            traced = trial == 3
            frames = 72 if traced else 192
            order = ("candidate", "baseline") if trial % 2 else ("baseline", "candidate")
            hashes = set()
            for name in order:
                module = getattr(args, name).resolve()
                start = time.monotonic()
                tasks = [pool.submit(worker, args.ffmpeg, module, out / f"{name}-{trial}-{i}",
                                     frames, args.observer.resolve() if traced else None) for i in range(2)]
                hashes.update(task.result() for task in tasks)
                fps = 2 * frames / (time.monotonic() - start)
                rows.append(dict(trial=trial, driver=name, traced=traced, aggregate_fps=fps))
            if len(hashes) != 1:
                raise RuntimeError(f"encoded output differs in trial {trial}")
            (out / "results.json").write_text(json.dumps(rows, indent=2) + "\n")


if __name__ == "__main__":
    main()
