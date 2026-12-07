#!/usr/bin/env python3
"""Measure independently decodable 480p HLS and progressive MP4 over loopback."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shlex
import runpy
import signal
import subprocess
import threading
import time
from urllib.error import URLError
from urllib.request import urlopen

TOOLS = Path(__file__).resolve().parent
vod = runpy.run_path(TOOLS / "check-go-vod-vaapi.py")
bench = runpy.run_path(TOOLS / "check-vaapi-concurrent-transcode.py")
QUALITY = "480p"


def run_container(network):
    return ["podman", "run", "--rm", "--pull=never", "--network", network,
            "--cap-drop", "ALL", "--group-add", "keep-groups",
            "--security-opt", "label=disable", "--security-opt", "no-new-privileges"]


@contextmanager
def daemon(args, output, origin, nvmpi):
    config = output / "govod.json"
    port = vod["local_port"]()
    config.write_text(json.dumps({"bind": f"127.0.0.1:{port}", "tempdir": str(output / "segments"),
                                  "cacheDir": str(output / "cache")}))
    (output / "tmp").mkdir()
    env = {"NEXTCLOUD_HOST": origin, "GO_VOD_BRIDGE_ENABLED": "false",
           "GO_VOD_JETSON_MMAPI": str(nvmpi).lower(), "CACHE_DIR": str(output / "cache"),
           "TMPDIR": str(output / "tmp")}
    name = f"tegra-vod-benchmark-{os.getpid()}"
    if nvmpi:
        command = [*run_container("host"), "--init", "--name", name, "-v", f"{output}:{output}"]
        for device in bench["DEVICES"]:
            command.extend(("--device", device))
        for key, value in env.items():
            command.extend(("-e", f"{key}={value}"))
        command.extend(("--entrypoint", "/usr/local/bin/go-vod", args.image, config))
    else:
        command = [args.daemon, config]
        env.update(GO_VOD_FFMPEG_PATH=str(args.ffmpeg), GO_VOD_FFPROBE_PATH=str(args.ffprobe),
                   LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(args.driver))
    (output / "daemon-command.json").write_text(json.dumps([str(arg) for arg in command], indent=2))
    base = f"http://127.0.0.1:{port}"
    with (output / "govod.log").open("wb") as log:
        child = subprocess.Popen(command, stdout=log, stderr=log, start_new_session=True,
                                 env=None if nvmpi else dict(os.environ, **env))
        try:
            for _ in range(50):
                if child.poll() is not None:
                    raise RuntimeError(f"Go-VOD exited with status {child.returncode}")
                try:
                    with urlopen(f"{base}/ping", timeout=1) as response:
                        if response.status == 200:
                            break
                except URLError:
                    time.sleep(0.1)
            else:
                raise RuntimeError("Go-VOD did not become ready")
            yield base
        finally:
            try:
                if nvmpi:
                    subprocess.run(["podman", "stop", "--ignore", "-t", "2", name],
                                   check=True, timeout=10, stdout=subprocess.DEVNULL)
            finally:
                stop_group(child)


def stop_group(child):
    try:
        os.killpg(child.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        child.wait(timeout=5)
    except subprocess.TimeoutExpired:
        pass
    finally:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        child.wait()


def trial(args, base, output, index):
    output.mkdir()
    result = {}
    if args.kind in ("hls", "both"):
        result.update(hls_trial(args, base, output, f"{2 * index:016x}"))
    if args.kind in ("mp4", "both"):
        result.update(progressive_trial(args, base, output, f"{2 * index + 1:016x}"))
    return result


def hls_trial(args, base, output, client):
    started = time.monotonic()

    def request(leaf):
        # The worker keeps going after HTTP 408. Retry the same client
        # and include the entire wait in the startup measurement.
        attempts = 3 if leaf.endswith(".m4s") else 1
        return vod["fetch"](base, leaf, client, QUALITY, True, output, attempts=attempts, timeout=65)

    master = request("index.m3u8")
    playlist = request(f"{QUALITY}.m3u8")
    segment = f"{QUALITY}-000000.m4s"
    if f"{QUALITY}.m3u8".encode() not in master or segment.encode() not in playlist:
        raise RuntimeError("first 480p segment is not in the playlist")
    media = request(segment)
    init = request(f"{QUALITY}-init.m4s")
    hls_complete = time.monotonic() - started
    timeouts = (output / "requests.log").read_text().count(" status=408 ")
    hls = output / "hls-first.mp4"
    hls.write_bytes(init + media)
    vod["check_media"](args.ffmpeg, args.ffprobe, hls, 480, 48, expected_width=854)
    return {"hls_init_and_first_segment_seconds": hls_complete, "hls_http_408s": timeouts}


def progressive_trial(args, base, output, client):
    progressive = output / "progressive.mp4"
    progressive.write_bytes(vod["fetch"](base, f"{QUALITY}.mp4", client, QUALITY, True, output,
                                        attempts=1, timeout=65))
    vod["check_media"](args.ffmpeg, args.ffprobe, progressive, 480, 336, expected_width=854)
    timings = json.loads((output / "progressive-boxes.json").read_text())
    first, pictures = verify_progressive_prefix(args.ffmpeg, progressive, timings)
    return {"mp4_first_fragment_seconds": first, "mp4_first_fragment_pictures": pictures,
            "mp4_eof_seconds": timings["eof_seconds"],
            "mp4_request_to_eof_fps": 336 / timings["eof_seconds"]}


def verify_progressive_prefix(ffmpeg, path, timings):
    first = next(box for box in timings["boxes"] if box["kind"] == "mdat")
    with path.open("rb") as source:
        prefix = source.read(first["offset"] + first["bytes"])
    result = subprocess.run(
        [ffmpeg, "-nostdin", "-v", "error", "-xerror", "-threads", "1", "-i", "pipe:0",
         "-map", "0:v:0", "-an", "-f", "framemd5", "-"],
        input=prefix, stdout=subprocess.PIPE, check=True,
    )
    pictures = sum(line.startswith(b"0,") for line in result.stdout.splitlines())
    if not pictures:
        raise RuntimeError(f"{path}: first complete media fragment yielded no video")
    path.with_name("first-fragment.frames").write_bytes(result.stdout)
    return first["seconds"], pictures


def verify_workers(log, backend, trials, input_codec, kind="both"):
    expected = {f"{2 * index + offset:016x}-{QUALITY}:": muxer
                for index in range(trials) for offset, muxer in enumerate(("hls", "mp4"))
                if kind in (muxer, "both")}
    completed = set()
    for line in log.splitlines():
        prefix = line.split(maxsplit=3)
        if len(prefix) != 4 or not prefix[2].endswith(f"-{QUALITY}:") or " -hide_banner " not in line:
            continue
        client = prefix[2]
        if client not in expected:
            raise RuntimeError(f"{backend} started an unexpected 480p worker for {client}")
        argv = shlex.split(prefix[3])
        input_index = argv.index("-i")
        output = argv[input_index + 2:]
        encoder = output[output.index("-c:v") + 1]
        muxer = output[output.index("-f") + 1]
        decoder_flag = "-hwaccel" if backend == "vaapi" else "-c:v"
        decoder = argv[argv.index(decoder_flag) + 1]
        expected_decoder = "vaapi" if backend == "vaapi" else f"{input_codec}_nvmpi"
        scale = "scale_vaapi=" if backend == "vaapi" else "scale="
        stages = output[output.index("-vf") + 1].split(",")
        if (argv.index(decoder_flag) >= input_index or encoder != f"h264_{backend}" or
                decoder != expected_decoder or muxer != expected[client] or
                not any(stage.startswith(scale) for stage in stages)):
            raise RuntimeError(f"{backend} used unexpected decoder, encoder or muxer for {client}")
        completed.add(client)
    if completed != expected.keys():
        raise RuntimeError(f"{backend} lacks hardware command evidence for {sorted(expected.keys() - completed)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("daemon", "driver", "ffmpeg", "ffprobe", "clip", "output"):
        parser.add_argument(field, type=lambda path: Path(path).resolve())
    parser.add_argument("--image", required=True)
    parser.add_argument("--trials", type=int, default=2)
    parser.add_argument("--kind", choices=("hls", "mp4", "both"), default="both")
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
    video, = json.loads(subprocess.check_output(
        [args.ffprobe, "-v", "error", "-select_streams", "v:0", "-count_packets",
         "-show_entries", "stream=codec_name,profile,width,height,pix_fmt,color_range,color_transfer,"
         "color_primaries,color_space,avg_frame_rate,nb_read_packets", "-of", "json", args.clip],
    ))["streams"]
    input_codec = video["codec_name"]
    if input_codec not in ("h264", "hevc") or video.get("avg_frame_rate") != "24/1" or video.get("nb_read_packets") != "336":
        parser.error("expected a 336-picture H.264 or HEVC fixture at 24 fps")
    expected = subprocess.check_output(
        [*run_container("none"), "--entrypoint", "/usr/bin/sha256sum",
         args.image, "/usr/local/bin/go-vod"], text=True,
    ).split()[0]
    with args.daemon.open("rb") as binary:
        if hashlib.file_digest(binary, "sha256").hexdigest() != expected:
            parser.error("host Go-VOD binary differs from the one in the nvmpi image")
    args.output.mkdir(mode=0o700)
    (args.output / "source.json").write_text(json.dumps(video, indent=2) + "\n")
    (args.output / "tmp").mkdir(mode=0o700)
    os.environ["TMPDIR"] = str(args.output / "tmp")
    files = [Path(__file__), TOOLS / "check-go-vod-vaapi.py", TOOLS / "check-vaapi-concurrent-transcode.py",
             args.daemon, args.driver / "tegra_direct_drv_video.so", args.ffmpeg, args.ffprobe, args.clip]
    with (args.output / "manifest.txt").open("w") as manifest:
        subprocess.run(["uname", "-r"], stdout=manifest, check=True)
        subprocess.run(["sha256sum", *files], stdout=manifest, check=True)
        subprocess.run(["podman", "image", "inspect", "--format", "{{.Id}} {{.Digest}}", args.image],
                       stdout=manifest, check=True)

    origin = vod["origin_for"](args.clip)
    thread = threading.Thread(target=origin.serve_forever, daemon=True)
    thread.start()
    try:
        for backend in ("vaapi", "nvmpi"):
            cursor = bench["cursor"]()
            output = args.output / backend
            output.mkdir()
            try:
                with daemon(args, output, f"http://127.0.0.1:{origin.server_port}", backend == "nvmpi") as base:
                    for index in range(args.trials):
                        folder = output / f"trial-{index + 1:02d}"
                        result = trial(args, base, folder, index)
                        (folder / "result.json").write_text(json.dumps(result, indent=2))
                        print(backend, folder.name, json.dumps(result), flush=True)
                        if bench["MEDIA_FAULT"].search(bench["read_kernel"](cursor)):
                            raise RuntimeError(f"media engine fault logged during {backend}")
            finally:
                kernel = bench["read_kernel"](cursor)
                (output / "kernel.log").write_text(kernel)
                if bench["MEDIA_FAULT"].search(kernel):
                    raise RuntimeError(f"media engine fault logged during {backend}")
            verify_workers((output / "govod.log").read_text(errors="replace"), backend,
                           args.trials, input_codec, args.kind)
    finally:
        origin.shutdown()
        origin.server_close()
        thread.join()


def interrupt(_signal, _frame):
    raise KeyboardInterrupt


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, interrupt)
    main()
