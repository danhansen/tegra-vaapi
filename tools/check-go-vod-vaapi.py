#!/usr/bin/env python3
"""Exercise a pinned Go-VOD daemon against a synthetic loopback origin."""

import argparse
from concurrent.futures import ThreadPoolExecutor, wait
import errno
import filecmp
from fractions import Fraction
import http.server
from http.client import IncompleteRead
import json
import mimetypes
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen


HLS_SEGMENT_SECONDS = 2

ORIGIN_REQUESTS = (
    ("hls", "480p-000003.m4s", "0123456789abcdef", 408),
    ("mp4", "480p.mp4", "1123456789abcdef", 500),
)


def local_port():
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        return server.getsockname()[1]


def before_media_data(clip):
    # The fast-start fixture places its complete moov before the first mdat.
    with clip.open("rb") as file:
        have_moov = False
        while header := file.read(8):
            if len(header) != 8:
                break
            size, kind = struct.unpack(">I4s", header)
            header_size = 8
            if size == 1:
                size = struct.unpack(">Q", file.read(8))[0]
                header_size = 16
            if size < header_size:
                break
            if kind == b"mdat" and have_moov:
                return file.tell()
            have_moov |= kind == b"moov"
            file.seek(size - header_size, os.SEEK_CUR)
    raise ValueError("origin fault test needs a fast-start MP4 fixture")


def partial_origin_cutoff(ffprobe, clip, seconds):
    # Provide a playable prefix. The origin withholds the rest until the
    # client receives the selected progressive fragment or HLS segment.
    data = subprocess.check_output([ffprobe, "-v", "error", "-select_streams", "v:0",
                                    "-read_intervals", f"0%+{seconds}", "-show_packets", "-show_entries",
                                    "packet=pos,size", "-of", "json", clip])
    packets = json.loads(data)["packets"]
    cutoff = max(int(packet["pos"]) + int(packet["size"]) for packet in packets)
    if not before_media_data(clip) < cutoff < clip.stat().st_size:
        raise ValueError(f"origin interruption needs a fast-start MP4 longer than {seconds} seconds")
    return cutoff


def origin_for(clip, fault=None, release=None, fault_log=None, *, cutoff=None, interrupt=None, daemon=None):
    size = clip.stat().st_size
    content_type = mimetypes.guess_type(clip.name)[0] or "application/octet-stream"
    if cutoff is None:
        cutoff = before_media_data(clip) if fault else size

    class Origin(http.server.BaseHTTPRequestHandler):
        def do_HEAD(self):
            self.serve(False)

        def do_GET(self):
            self.serve(True)

        def serve(self, body):
            if daemon and self.path == f"/index.php/apps/memories/static/go-vod?arch={os.uname().machine}":
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(daemon.stat().st_size))
                self.end_headers()
                if body:
                    with daemon.open("rb") as file:
                        shutil.copyfileobj(file, self.wfile)
                return
            if self.path == "/index.php/apps/memories/api/describe":
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", "2")
                self.end_headers()
                if body:
                    self.wfile.write(b"{}")
                return
            if self.path != "/index.php/apps/memories/api/stream/1":
                self.send_error(404)
                return
            if self.headers.get("X-Memories-Service-Token") != "fixture":
                self.send_error(403)
                return
            start, end = 0, size - 1
            requested = self.headers.get("Range")
            if requested:
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
                if not match:
                    self.send_error(416)
                    return
                start = int(match[1])
                if match[2]:
                    end = min(end, int(match[2]))
                if start > end:
                    self.send_error(416)
                    return
            self.send_response(206 if requested else 200)
            self.send_header("Content-Type", content_type)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(end - start + 1))
            if requested:
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.end_headers()
            if body:
                agent = self.headers.get("User-Agent", "")
                rendition = agent.removeprefix("GoVOD-Origin-Fault-Fixture/")
                faulted = (fault and not release.is_set() and rendition != agent
                           and rendition in ("hls", "mp4") and end >= cutoff)
                remaining = max(0, min(end + 1, cutoff) - start) if faulted else end - start + 1
                sent = remaining
                try:
                    with clip.open("rb") as file:
                        file.seek(start)
                        while remaining and (chunk := file.read(min(remaining, 65536))):
                            self.wfile.write(chunk)
                            remaining -= len(chunk)
                    if faulted:
                        self.wfile.flush()
                        with fault_log.open("a") as log:
                            print(f"{rendition} {fault} range={start}-{end} sent={sent - remaining} declared={end - start + 1}",
                                  file=log)
                        if interrupt is not None:
                            interrupt.wait()
                        if fault == "stall":
                            release.wait()
                        self.close_connection = True
                except (BrokenPipeError, ConnectionResetError):
                    pass

        def log_message(self, *args):
            pass

    return http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin)


class AllocationSignal:
    def __init__(self, path):
        self.path = path

    def set(self):
        if not self.path.exists():
            self.path.touch()

    def is_set(self):
        return self.path.exists()


def read_progressive(response, begun, output, *, first_fragment_only=False, interrupt=None):
    data = bytearray()
    boxes = []
    offset = 0
    aborted = False
    interruption_offset = None
    try:
        while chunk := response.read1(65536):
            data.extend(chunk)
            while len(data) - offset >= 8:
                size, kind = struct.unpack_from(">I4s", data, offset)
                if size == 1:
                    if len(data) - offset < 16:
                        break
                    size = struct.unpack_from(">Q", data, offset + 8)[0]
                if size < 8:
                    raise RuntimeError("progressive stream has an invalid MP4 box size")
                if size > len(data) - offset:
                    break
                boxes.append({"kind": kind.decode("ascii"), "offset": offset, "bytes": size,
                              "seconds": time.monotonic() - begun})
                offset += size
                if interrupt is not None and interruption_offset is None and kind == b"mdat":
                    interruption_offset = offset
                    interrupt.set()
                if first_fragment_only and kind == b"mdat":
                    del data[offset:]
                    break
            if first_fragment_only and boxes and boxes[-1]["kind"] == "mdat":
                break
    except IncompleteRead as error:
        data.extend(error.partial)
        (output / "progressive.partial.mp4").write_bytes(data)
        (output / "progressive-boxes.json").write_text(json.dumps({"boxes": boxes, "truncated": True}, indent=2))
        if interrupt is None or not interrupt.is_set():
            raise RuntimeError(f"progressive HTTP body truncated after {len(data)} bytes") from error
        aborted = True
        del data[offset:]
    ended = time.monotonic() - begun
    timing = "prefix_seconds" if first_fragment_only else "abort_seconds" if aborted else "eof_seconds"
    metadata = {"boxes": boxes, timing: ended}
    if interruption_offset is not None:
        metadata["interruption_offset"] = interruption_offset
    if aborted:
        metadata["truncated"] = True
    (output / "progressive-boxes.json").write_text(json.dumps(metadata, indent=2))
    if interrupt is not None and not aborted:
        (output / "progressive.unexpected-success.mp4").write_bytes(data)
        raise RuntimeError("interrupted progressive response ended as a successful HTTP body")
    if offset != len(data):
        raise RuntimeError("progressive stream ends inside an MP4 box")
    try:
        first_moov = next(box for box in boxes if box["kind"] == "moov")
        first_moof = next(box for box in boxes if box["kind"] == "moof")
        first_mdat = next(box for box in boxes if box["kind"] == "mdat")
    except StopIteration as error:
        raise RuntimeError("progressive response has no complete initialization and media fragment") from error
    if not first_moov["offset"] < first_moof["offset"] < first_mdat["offset"]:
        raise RuntimeError("progressive files must initialize before shipping media")
    moov = data[first_moov["offset"]:first_moov["offset"] + first_moov["bytes"]]
    avcc = moov.find(b"avcC")
    if avcc < 4:
        raise RuntimeError("progressive MP4 has no AVC configuration record")
    size = struct.unpack_from(">I", moov, avcc - 4)[0]
    config = moov[avcc + 4:avcc - 4 + size]
    if len(config) < 7 or config[0] != 1 or config[4] & 3 != 3 or not config[5] & 31:
        raise RuntimeError("progressive MP4 has missing or invalid AVC configuration")
    print(f"Progressive moov at {first_moov['seconds']:.3f}s, first media at {first_mdat['seconds']:.3f}s"
          + ("" if first_fragment_only else f", {'abort' if aborted else 'EOF'} at {ended:.3f}s"))
    return bytes(data)


def verify_initial_avc_sample(ffprobe, path, output):
    boxes = json.loads((output / "progressive-boxes.json").read_text())["boxes"]
    moov = next(box for box in boxes if box["kind"] == "moov")
    with path.open("rb") as file:
        file.seek(moov["offset"])
        header = file.read(moov["bytes"])
        avcc = header.index(b"avcC")
        length = struct.unpack_from(">I", header, avcc - 4)[0]
        config = header[avcc + 4:avcc - 4 + length]
        position = 6
        expected = []
        for kind, count in ((7, config[5] & 31), (8, None)):
            if count is None:
                count = config[position]
                position += 1
            for _ in range(count):
                size = struct.unpack_from(">H", config, position)[0]
                position += 2
                nal = config[position:position + size]
                if len(nal) != size or not nal or (nal[0] & 31) != kind:
                    raise RuntimeError("invalid SPS/PPS in initial AVC configuration")
                expected.append(nal)
                position += size
        if len(expected) != 2:
            raise RuntimeError("expected exactly one SPS and one PPS in initial AVC configuration")
        probe = subprocess.run([ffprobe, "-v", "error", "-select_streams", "v:0", "-read_intervals", "%+#1",
                                "-show_packets", "-show_entries", "packet=pos,size,flags", "-of", "json", path],
                               check=True, capture_output=True)
        packet = json.loads(probe.stdout)["packets"][0]
        if "K" not in packet["flags"]:
            raise RuntimeError("the first progressive video sample is not independently decodable")
        file.seek(int(packet["pos"]))
        sample = file.read(int(packet["size"]))
    pos = 0
    actual = []
    while pos < len(sample):
        size = struct.unpack_from(">I", sample, pos)[0]
        pos += 4
        nal = sample[pos:pos + size]
        if len(nal) != size or not nal:
            raise RuntimeError("invalid AVC sample NAL length")
        if nal[0] & 31 in (7, 8):
            actual.append(nal)
        pos += size
    if actual != expected:
        raise RuntimeError("the initial AVC parameter sets differ from the first video sample")
    print("Initial AVC SPS/PPS exactly match the first encoded video sample")


def rendition_request(base, leaf, client, vaapi, transpose, *, use_gop_size=True):
    spec = {"client": client, "fileid": 1, "etag": "fixture1", "serviceToken": "fixture",
            "profile": leaf, "config": {"chunkSize": HLS_SEGMENT_SECONDS, "qf": 22, "vaapi": vaapi,
                                         "useGopSize": use_gop_size}}
    if transpose:
        spec["config"].update(useTranspose=True, forceSwTranspose=transpose == "software")
    return Request(f"{base}/vod", data=json.dumps(spec).encode(),
                   headers={"Content-Type": "application/json"})


def fetch(base, leaf, client, quality, vaapi, out, reject_status=None, attempts=3, timeout=30, transpose=None, *, use_gop_size=True):
    request = rendition_request(base, leaf, client, vaapi, transpose, use_gop_size=use_gop_size)
    for attempt in range(1, attempts + 1):
        started = time.monotonic()
        try:
            with urlopen(request, timeout=timeout) as response:
                status = response.status
                try:
                    data = read_progressive(response, started, out) if leaf.endswith(".mp4") else response.read()
                except (IncompleteRead, RuntimeError) as error:
                    with (out / "requests.log").open("a") as log:
                        print(f"{leaf} attempt={attempt} status={status} error={error}", file=log)
                    raise
        except HTTPError as error:
            data, status = error.read(), error.code
        with (out / "requests.log").open("a") as log:
            print(f"{leaf} attempt={attempt} status={status} bytes={len(data)} "
                  f"seconds={time.monotonic() - started:.3f}", file=log)
        if reject_status is not None:
            if status != reject_status or data:
                raise RuntimeError(f"{leaf}: expected empty HTTP {reject_status}, got {status} with {len(data)} bytes")
            if status != 408 or attempt == attempts:
                return data
            continue
        if status == 200 and data:
            return data
        if status != 408 or not leaf.endswith(".m4s"):
            raise RuntimeError(f"{leaf}: HTTP {status}, {data[:300]!r}")
    raise RuntimeError(f"{leaf}: timed out waiting for {quality} rendition")


def check_media(ffmpeg, ffprobe, path, height, expected_frames, profile=None, *, hdr10=False, expected_width=None, silent=False):
    args = [ffprobe, "-v", "error", "-count_frames", "-show_entries",
            "stream=codec_name,codec_type,profile,width,height,pix_fmt,channels,nb_read_frames,"
            "color_primaries,color_transfer,color_space:stream_side_data=rotation", "-of", "json", path]
    meta = subprocess.run(args, check=True, capture_output=True).stdout
    path.with_suffix(".json").write_bytes(meta)
    streams = json.loads(meta)["streams"]
    videos = [stream for stream in streams if stream["codec_type"] == "video"]
    audios = [stream for stream in streams if stream["codec_type"] == "audio"]
    if len(videos) != 1 or len(audios) != (0 if silent else 1):
        raise RuntimeError(f"{path}: unexpected number of video or audio streams")
    video = videos[0]
    if audios and (audios[0]["codec_name"] != "aac" or audios[0]["channels"] != 2):
        raise RuntimeError(f"{path}: expected stereo AAC, got {audios[0]}")
    if (video["codec_name"] != "h264" or (profile and video.get("profile") != profile) or
            video["height"] != height or video["pix_fmt"] != "yuv420p"
            or int(video.get("nb_read_frames", 0)) != expected_frames):
        raise RuntimeError(f"{path}: unexpected stream properties {streams}")
    if hdr10 and any(video.get(field) != "bt709" for field in ("color_space", "color_transfer", "color_primaries")):
        raise RuntimeError(f"{path}: HDR10 rendition did not signal BT.709 SDR")
    if expected_width is not None and (video.get("width") != expected_width or
            any(side.get("rotation", 0) for side in video.get("side_data_list", []))):
        raise RuntimeError(f"{path}: display rotation was not baked into the expected {expected_width}×{height} pixels")
    decode = [ffmpeg, "-nostdin", "-v", "error", "-xerror", "-threads", "1", "-i", path, "-map", "0:v:0"]
    if audios:
        decode += ["-map", "0:a:0", "-c:a", "aac"]
    subprocess.run([*decode, "-f", "null", "-"], check=True)


def video_digest(ffmpeg, video, destination):
    subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-xerror", "-threads", "1",
                    "-i", video, "-map", "0:v:0", "-an", "-fps_mode", "passthrough",
                    "-c:v", "rawvideo", "-threads:v", "1", "-f", "framemd5", destination], check=True)
    return destination.read_bytes()


def video_packets(ffprobe, path):
    data = subprocess.check_output([ffprobe, "-v", "error", "-select_streams", "v:0",
                                    "-show_packets", "-show_entries",
                                    "stream=time_base:packet=pts,dts,duration,size,data_hash",
                                    "-show_data_hash", "sha256", "-of", "json", path])
    result = json.loads(data)
    packets = result.get("packets", [])
    streams = result.get("streams", [])
    if len(streams) != 1 or any(not re.fullmatch(r"SHA256:[0-9a-f]{64}", packet.get("data_hash", ""))
                                or "pts" not in packet for packet in packets):
        raise RuntimeError("missing video packet hashes, timestamps or time base")
    return Fraction(streams[0]["time_base"]), packets


def video_pts(ffprobe, path):
    time_base, packets = video_packets(ffprobe, path)
    return sorted(int(packet["pts"]) * time_base for packet in packets)


def frames_by_pts(digest):
    frames = {}
    time_base = None
    for row in digest.splitlines():
        if row.startswith(b"#tb 0:"):
            time_base = Fraction(row.partition(b":")[2].strip().decode("ascii"))
        if row.startswith(b"#"):
            continue
        columns = [column.strip() for column in row.split(b",")]
        if len(columns) != 6:
            raise RuntimeError("invalid video frame digest")
        pts = int(columns[2])
        if pts in frames:
            raise RuntimeError("duplicate video presentation timestamp")
        frames[pts] = (columns[3], columns[4], columns[5])
    if not time_base:
        raise RuntimeError("missing decoded video time base")
    return time_base, frames


def verify_cancelled_prefixes(ffmpeg, ffprobe, mp4, out, cancelled):
    packet_time_base, packets = video_packets(ffprobe, mp4)
    frame_time_base, frames = frames_by_pts(video_digest(ffmpeg, mp4, out / "video.framemd5"))
    for attempt in cancelled:
        prefix = attempt / "first-fragment.mp4"
        received_time_base, received = video_packets(ffprobe, prefix)
        if (received_time_base != packet_time_base or not 0 < len(received) < len(packets) or
                received != packets[:len(received)]):
            raise RuntimeError("cancelled fragment's encoded packets differ from the retried rendition")
        decoded_time_base, decoded = frames_by_pts(video_digest(ffmpeg, prefix, attempt / "video.framemd5"))
        # A fragment ends in decode order. A reference picture in that fragment
        # can be displayed after a B picture carried by the next fragment.
        packet_times = {packet["pts"] * packet_time_base for packet in received}
        if (decoded_time_base != frame_time_base or len(decoded) != len(received) or
                {pts * decoded_time_base for pts in decoded} != packet_times or
                any(frames.get(pts) != row for pts, row in decoded.items())):
            raise RuntimeError("cancelled fragment's decoded frames differ from the retried rendition")
        print(f"{attempt.name}: {len(received)} encoded packets and {len(decoded)} decoded frames match the retry")


def active_progressive_workers(output):
    workers = []
    for invocation in output.glob("ffmpeg-*.args.json"):
        pid = invocation.name.split("-", 1)[1].split(".", 1)[0]
        process = Path("/proc", pid)
        try:
            argv = effective_worker_args(invocation)
            if argv[-3:] == ["-f", "mp4", "pipe:1"] and (process / "cmdline").read_bytes():
                workers.append(process)
        except (FileNotFoundError, ProcessLookupError, json.JSONDecodeError):
            continue
    return workers


def cancel_progressive(args, base, quality, client, out, *, start_peer=None):
    out.mkdir()
    request = rendition_request(base, f"{quality}.mp4", client, True, args.transpose)
    started = time.monotonic()
    def sole_worker():
        workers = active_progressive_workers(args.output)
        if len(workers) != 1:
            raise RuntimeError(f"expected one active progressive worker before cancellation, found {len(workers)}")
        return workers[0]

    with urlopen(request, timeout=30) as response:
        if start_peer:
            process = sole_worker()
            start_peer()
        prefix = read_progressive(response, started, out, first_fragment_only=True)
        if not start_peer:
            process = sole_worker()
        peer = None
        if start_peer:
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                for candidate in active_progressive_workers(args.output):
                    if candidate == process:
                        continue
                    trace = args.output / f"ffmpeg-{candidate.name}.drm.log"
                    if trace.exists() and "submit.return rc=0" in trace.read_text():
                        peer = candidate
                        break
                if peer:
                    break
                time.sleep(0.05)
            if not peer:
                raise RuntimeError("peer submitted no hardware work before cancellation")
        if not process.exists():
            raise RuntimeError(f"progressive worker {process.name} finished before client disconnect")
        memory_before = Path("/proc/meminfo").read_text()
        cancelled = time.monotonic()
    while process.exists():
        if time.monotonic() - cancelled >= 5:
            raise RuntimeError(f"progressive worker {process.name} survived client disconnect")
        time.sleep(0.05)
    exited = time.monotonic() - cancelled
    (out / "first-fragment.mp4").write_bytes(prefix)
    worker = {"pid": int(process.name), "exit_seconds": exited}
    if peer:
        worker["peer_pid"] = int(peer.name)
        worker["closed_at"] = cancelled
    (out / "worker.json").write_text(json.dumps(worker, indent=2))
    (out / "before-close.meminfo").write_text(memory_before)
    (out / "after-exit.meminfo").write_text(Path("/proc/meminfo").read_text())
    verify_initial_avc_sample(args.ffprobe, out / "first-fragment.mp4", out)
    print(f"Cancelled progressive worker {process.name} exited in {exited:.3f}s")


def verify_concurrent_cancellation(args, base, quality, profile):
    cancelled = args.output / "cancelled"
    peer_output = args.output / "peer"
    retry_output = args.output / "retry"
    peer_output.mkdir()
    retry_output.mkdir()
    client, peer_client = "1123456789abcdef", "2123456789abcdef"
    leaf = f"{quality}.mp4"

    with ThreadPoolExecutor(max_workers=1) as pool:
        def start_peer():
            nonlocal peer_response
            peer_response = pool.submit(fetch, base, leaf, peer_client, quality, True, peer_output,
                                        attempts=1, timeout=60)

        peer_response = None
        cancel_progressive(args, base, quality, client, cancelled, start_peer=start_peer)
        peer_video = peer_output / "progressive.mp4"
        peer_video.write_bytes(peer_response.result())

    retry_video = retry_output / "progressive.mp4"
    retry_video.write_bytes(fetch(base, leaf, client, quality, True, retry_output, attempts=1))
    for directory, video in ((peer_output, peer_video), (retry_output, retry_video)):
        check_media(args.ffmpeg, args.ffprobe, video, args.expect_height, 336, profile,
                    hdr10=args.expect_hdr10_tonemap, expected_width=args.expect_width)
        verify_initial_avc_sample(args.ffprobe, video, directory)
    verify_cancelled_prefixes(args.ffmpeg, args.ffprobe, retry_video, retry_output, [cancelled])
    if video_digest(args.ffmpeg, peer_video, peer_output / "video.framemd5") != (
            retry_output / "video.framemd5").read_bytes():
        raise RuntimeError("peer and retried MP4 frames or timestamps differ")

    workers = json.loads((cancelled / "worker.json").read_text())
    roles = {workers["pid"]: "cancelled", workers["peer_pid"]: "peer"}
    counter = Path(__file__).with_name("count-engine-submits")
    counts = {}
    peer_jobs = []
    for invocation in args.output.glob("ffmpeg-*.args.json"):
        if effective_worker_args(invocation)[-3:] != ["-f", "mp4", "pipe:1"]:
            continue
        pid = int(invocation.name.split("-", 1)[1].split(".", 1)[0])
        role = roles.get(pid, "retry")
        if role in counts:
            raise RuntimeError(f"unexpected second {role} progressive worker")
        trace = args.output / f"ffmpeg-{pid}.drm.log"
        counts[role] = [int(subprocess.check_output([counter, engine, trace]))
                        for engine in ("nvdec", "0x5d", "nvenc")]
        if role == "peer":
            with trace.open() as records:
                peer_jobs = [float(line.split()[0]) for line in records if "submit.return rc=0" in line]
    if (set(counts) != {"cancelled", "peer", "retry"} or
            counts["peer"] != [336, 672, 336] or counts["retry"] != [336, 672, 336] or
            not all(0 < n < limit for n, limit in zip(counts["cancelled"], counts["retry"], strict=True))):
        raise RuntimeError(f"unexpected progressive hardware work after cancellation: {counts}")
    before = sum(stamp < workers["closed_at"] for stamp in peer_jobs)
    after = sum(stamp > workers["closed_at"] + workers["exit_seconds"] for stamp in peer_jobs)
    if not before or not after:
        raise RuntimeError("peer must submit jobs before cancellation and after the cancelled worker exits")
    evidence = {"engine_counts": counts, "peer_jobs_before_close": before, "peer_jobs_after_exit": after}
    (args.output / "cancel-overlap-engines.json").write_text(json.dumps(evidence, indent=2))
    print(f"Peer submitted {before} jobs before disconnect and {after} after the cancelled worker exited")
    print("Peer and retry each decoded 336 matching pictures with stereo AAC")


def fetch_concurrent_progressive(args, base, quality, profile, height, width):
    start = threading.Barrier(2)

    def rendition(client):
        out = args.output / f"progressive-{client}"
        out.mkdir()
        start.wait(timeout=10)
        data = fetch(base, f"{quality}.mp4", client, quality, True, out, attempts=1, timeout=60, transpose=args.transpose)
        mp4 = out / "progressive.mp4"
        mp4.write_bytes(data)
        return out, mp4

    samples = []
    begun = time.monotonic()

    def sample_memory():
        meminfo = Path("/proc/meminfo").read_text()
        vmstat = Path("/proc/vmstat").read_text()
        samples.append({
            "seconds": time.monotonic() - begun,
            "memory_kib": {name: int(value) for name, value in re.findall(
                r"^(MemAvailable|SwapFree|CmaFree|NvMapMemUsed):\s+(\d+)", meminfo, re.M)},
            "swap_pages": {name: int(value) for name, value in re.findall(r"^(pswpin|pswpout) (\d+)", vmstat, re.M)},
        })

    sample_memory()
    with ThreadPoolExecutor(max_workers=2) as pool:
        workers = [pool.submit(rendition, client) for client in ("1123456789abcdef", "2123456789abcdef")]
        pending = workers
        while pending:
            _, pending = wait(pending, timeout=0.25)
            sample_memory()
        (args.output / "progressive-memory.json").write_text(json.dumps(samples, indent=2))
        videos = [worker.result() for worker in workers]

    digests = []
    for out, mp4 in videos:
        check_media(args.ffmpeg, args.ffprobe, mp4, height, 336, profile,
                    hdr10=args.expect_hdr10_tonemap, expected_width=width)
        verify_initial_avc_sample(args.ffprobe, mp4, out)
        digests.append(video_digest(args.ffmpeg, mp4, out / "video.framemd5"))
    if digests[0] != digests[1]:
        raise RuntimeError("simultaneous progressive responses have different video frames or timestamps")
    print("Both simultaneous progressive responses decoded all 336 matching video frames and stereo AAC")


def effective_worker_args(args_path):
    effective = args_path.with_name(args_path.name.replace(".args.json", ".effective.json"))
    return json.loads((effective if effective.exists() else args_path).read_text())


def verify_progressive_overlap(output):
    counter = Path(__file__).with_name("count-engine-submits")
    streams = []
    for args_path in sorted(output.glob("ffmpeg-*.args.json")):
        argv = effective_worker_args(args_path)
        if "-f" not in argv or argv[argv.index("-f") + 1] != "mp4":
            continue
        trace = args_path.with_name(args_path.name.replace(".args.json", ".drm.log"))
        counts = [int(subprocess.check_output([counter, engine, trace])) for engine in ("nvdec", "0x5d", "nvenc")]
        filters = argv[argv.index("-vf") + 1].split(",") if "-vf" in argv else []
        rotations = sum(stage.startswith("transpose_vaapi=") for stage in filters)
        if counts != [336, 336 * (2 + rotations), 336]:
            raise RuntimeError(f"{trace}: unexpected engine counts {counts}")
        with trace.open() as records:
            times = [float(line.split()[0]) for line in records if "submit.return rc=0" in line]
        streams.append((trace.name, counts, times))
    if len(streams) != 2:
        raise RuntimeError(f"expected two progressive encoder processes, got {len(streams)}")
    start = max(min(times) for _, _, times in streams)
    end = min(max(times) for _, _, times in streams)
    results = [{"trace": trace, "engine_counts": counts,
                "submits_in_overlap": sum(start <= t <= end for t in times)} for trace, counts, times in streams]
    if min(row["submits_in_overlap"] for row in results) < 2:
        raise RuntimeError("progressive FFmpeg processes did not submit overlapping engine jobs")
    (output / "progressive-overlap.json").write_text(json.dumps({"seconds": end - start, "streams": results}, indent=2))
    print(f"Progressive hardware submissions overlapped for {end - start:.2f}s")


def verify_native_gem(trace):
    create = imported = 0
    with trace.open() as records:
        for line in records:
            if "ioctl.end request=0xc0106440 rc=0 " in line:
                create += 1
            if "ioctl.end request=0xc00c642e rc=0 " in line:
                imported += 1
    if not create or imported:
        raise RuntimeError(f"{trace}: expected native GEM backing, saw {create} creates and {imported} PRIME imports")


def rendition_engine_counts(output, required_workers=(), software_decode=False, native_gem=False):
    counter = Path(__file__).with_name("count-engine-submits")
    totals = {"hls": [0, 0, 0], "mp4": [0, 0, 0]}
    for args_path in sorted(output.glob("ffmpeg-*.args.json")):
        argv = json.loads(args_path.read_text())
        if "-f" not in argv:
            continue
        kind = argv[argv.index("-f") + 1]
        if kind == "segment" and "-segment_list_type" in argv:
            kind = "hls"
        trace = args_path.with_name(args_path.name.replace(".args.json", ".drm.log"))
        if kind not in totals:
            continue
        if not trace.exists():
            if kind in required_workers:
                raise RuntimeError(f"{kind} worker {args_path.name} has no engine trace")
            continue
        counts = [
            int(subprocess.check_output([counter, engine, trace]))
            for engine in ("nvdec", "0x5d", "nvenc")
        ]
        if kind in required_workers and (bool(counts[0]) == software_decode or not all(counts[1:])):
            raise RuntimeError(f"{kind} worker {args_path.name}: NVDEC/VIC/NVENC counts {counts}")
        if native_gem and kind in required_workers:
            verify_native_gem(trace)
        for index, count in enumerate(counts):
            totals[kind][index] += count
    (output / "engine-counts.json").write_text(json.dumps(totals))
    return totals


def verify_engine_traces(output, software, expected, software_decode=False, require_each=False, native_gem=False):
    totals = rendition_engine_counts(output, required_workers=expected if require_each else (),
                                     software_decode=software_decode, native_gem=native_gem)
    for kind in expected:
        if software and any(totals[kind]):
            raise RuntimeError(f"{kind}: software control submitted hardware jobs")
        if not software:
            nvdec, vic, nvenc = totals[kind]
            if bool(nvdec) == software_decode or not vic or not nvenc:
                raise RuntimeError(f"{kind}: unexpected NVDEC/VIC/NVENC counts {totals[kind]}")
        print(f"{kind}: NVDEC, VIC and NVENC counts {totals[kind]}")


def verify_transpose(output, mode, expected):
    counter = Path(__file__).with_name("count-engine-submits")
    completed = set()
    expected_filter = "transpose_vaapi=" if mode == "vaapi" else "transpose="
    for args_path in output.glob("ffmpeg-*.args.json"):
        argv = effective_worker_args(args_path)
        if "-f" not in argv or "-vf" not in argv:
            continue
        kind = argv[argv.index("-f") + 1]
        trace = args_path.with_name(args_path.name.replace(".args.json", ".drm.log"))
        if kind not in expected or not trace.exists() or not int(subprocess.check_output([counter, "nvenc", trace])):
            continue
        filters = argv[argv.index("-vf") + 1].split(",")
        if mode == "fused":
            rotated = any(stage.startswith("scale_vaapi=") and ":rotation=" in stage for stage in filters)
            rotated = rotated and not any(stage.startswith("transpose_vaapi=") for stage in filters)
        else:
            rotated = any(stage.startswith(expected_filter) for stage in filters)
        if "-noautorotate" not in argv or not rotated:
            raise RuntimeError(f"{kind}: expected explicit {mode} transpose, got {filters}")
        completed.add(kind)
    if completed != set(expected):
        raise RuntimeError(f"missing {mode} transpose evidence: {sorted(set(expected) - completed)}")
    print(f"Verified explicit {mode} transpose in {', '.join(sorted(completed))} rendition workers")


def verify_blocked_renditions(output, expected):
    blocked_jobs = {kind: 0 for kind in expected}
    canceled = f"rc=-1 errno={errno.ECANCELED}"
    for args_path in output.glob("ffmpeg-*.args.json"):
        argv = json.loads(args_path.read_text())
        trace = args_path.with_name(args_path.name.replace(".args.json", ".drm.log"))
        records = trace.read_text().splitlines() if trace.exists() else []
        begins, gathers, submits, blocked, channels = {}, {}, {}, {}, {}
        for line in records:
            _, _, job, fd, event, *fields = line.split()
            if event == "gather":
                gathers[job] = fields
            elif event == "submit.begin":
                ctx = next(field for field in fields if field.startswith("ctx="))
                begins[job] = channels.get((fd, ctx))
            elif event == "submit.return":
                blocked[job] = fields
            elif event == "ioctl.end":
                if re.fullmatch(r"request=0x[0-9a-f]*64(?:48|54)", fields[0]):
                    submits[job] = fields
                elif fields[0] == "request=0xc0186450" and "rc=0" in fields:
                    ctx = next(field for field in fields if field.startswith("ctx="))
                    channels[fd, ctx] = next(field for field in fields if field.startswith("class="))
                elif fields[0] == "request=0xc0086451" and "rc=0" in fields:
                    ctx = next(field for field in fields if field.startswith("ctx="))
                    channels.pop((fd, ctx), None)
        if not begins.keys() == submits.keys() == blocked.keys():
            raise RuntimeError(f"{trace}: incomplete Tegra submit evidence")
        if any(not set(canceled.split()).issubset(fields) for fields in submits.values()) or any(
                fields != canceled.split() + ["blocked=1"] for fields in blocked.values()):
            raise RuntimeError(f"{trace}: unexpected Tegra submit result")
        kind = argv[argv.index("-f") + 1] if "-f" in argv else None
        if kind not in blocked_jobs:
            continue
        if "h264_vaapi" not in argv:
            raise RuntimeError(f"{args_path}: unexpected software retry in the pinned Go-VOD build")
        blocked_jobs[kind] += sum(engine in ("class=0xf0", "class=0xf5") and
                                  any(gathers[job][i:i+3] == ["10100002", "00000080", "00000003"]
                                      for i in range(len(gathers.get(job, []))))
                                  for job, engine in begins.items())
    if not all(blocked_jobs.values()):
        raise RuntimeError(f"not every requested rendition reached a blocked submission: {blocked_jobs}")
    (output / "blocked-submits.json").write_text(json.dumps(blocked_jobs, indent=2) + "\n")
    print(f"Blocked submissions {blocked_jobs}")


def verify_software_fallback(output, expected, failure):
    probes = []
    renditions = set()
    blocked = 0
    commands = sorted(output.glob("ffmpeg-*.args.json"), key=lambda path: int(path.name.split(".")[0].split("-")[1]))
    for args_path in commands:
        argv = json.loads(args_path.read_text())
        if "-f" not in argv:
            continue
        kind = argv[argv.index("-f") + 1]
        decode_hw = "-hwaccel" in argv and argv[argv.index("-hwaccel") + 1] == "vaapi"
        encode_hw = "h264_vaapi" in argv
        trace = args_path.with_name(args_path.name.replace(".args.json", ".drm.log"))
        records = trace.read_text().splitlines() if trace.exists() else []
        if kind == "null":
            probes.append((decode_hw, encode_hw))
            if failure == "allocation":
                denied = [line.split(" request=")[1] for line in records if " allocation.inject " in line]
                expected_types = {f"{request} errno={errno.ENOMEM}" for request in ("0x40144e03", "0xc0106440")}
                if (decode_hw or encode_hw) and set(denied) != expected_types:
                    raise RuntimeError(f"{trace}: expected both allocation paths to fail, got {denied}")
                if not (decode_hw or encode_hw) and denied:
                    raise RuntimeError(f"{trace}: software probe attempted hardware allocation")
                if any(" submit.begin " in line for line in records):
                    raise RuntimeError(f"{trace}: allocation-failed probe attempted a submission")
                blocked += len(denied)
            elif failure == "submission":
                returns = [line for line in records if " submit.return " in line]
                canceled = f"rc=-1 errno={errno.ECANCELED} blocked=1"
                if any(not line.endswith(canceled) for line in returns):
                    raise RuntimeError(f"{trace}: probe attempted an unguarded submission")
                blocked += len(returns)
        elif kind in expected:
            if decode_hw or encode_hw or "libx264" not in argv or any(" submit.begin " in line for line in records):
                raise RuntimeError(f"{args_path}: final rendition did not use software")
            renditions.add(kind)
    chain = [(True, True), (False, True), (True, False), (False, False)]
    if probes != chain * len(expected) or renditions != set(expected):
        raise RuntimeError(f"incomplete fallback evidence: probes={probes}, renditions={renditions}")
    result = {"probes": probes}
    if failure:
        if blocked < 3 * len(expected):
            raise RuntimeError(f"incomplete injected fallback evidence: {blocked} failures")
        count_key = "denied_allocations" if failure == "allocation" else "blocked"
        result[count_key] = blocked
    (output / "fallback.json").write_text(json.dumps(result, indent=2) + "\n")
    print("Both hardware axes degraded in order and the final rendition used software")


def check_progressive_abort(args, base, output, interrupt):
    _, leaf, client, _ = ORIGIN_REQUESTS[1]
    request = rendition_request(base, leaf, client, True, None)
    started = time.monotonic()
    with urlopen(request, timeout=65) as response:
        if response.status != 200:
            raise RuntimeError(f"expected HTTP 200 before interruption, got {response.status}")
        prefix = read_progressive(response, started, output, interrupt=interrupt)
    path = output / "interrupted.mp4"
    path.write_bytes(prefix)
    verify_initial_avc_sample(args.ffprobe, path, output)
    digest = video_digest(args.ffmpeg, path, output / "interrupted.frames")
    count = sum(not line.startswith(b"#") for line in digest.splitlines())
    if not 0 < count < 336:
        raise RuntimeError(f"expected an independently decodable prefix, got {count} pictures")
    cause = "allocation failure" if args.interrupt_progressive_allocation else "origin interruption"
    print(f"Progressive {cause} aborted HTTP 200 after {count} decodable frames")


def verify_interrupted_prefix(output, recovered, ffmpeg, *, allocation=False):
    digest = video_digest(ffmpeg, recovered / "progressive.mp4", recovered / "progressive.frames")
    partial = [line for line in (output / "interrupted.frames").read_bytes().splitlines() if not line.startswith(b"#")]
    complete = [line for line in digest.splitlines() if not line.startswith(b"#")][:len(partial)]
    metadata = json.loads((output / "progressive-boxes.json").read_text())
    media = [box for box in metadata["boxes"] if box["kind"] == "mdat"]
    if allocation:
        # FFmpeg can flush more than one fragment after ENOMEM. The
        # fragment that armed the fault is known to precede all of them.
        end = metadata["interruption_offset"]
        if partial != complete:
            raise RuntimeError("interrupted video frames differ from the recovered stream")
    else:
        timing = lambda rows: [line.rsplit(b",", 1)[0] for line in rows]
        if timing(partial) != timing(complete):
            raise RuntimeError("interrupted frame timestamps differ from the recovered stream")
        stable = media[:-1] or media
        end = stable[-1]["offset"] + stable[-1]["bytes"]
    with (output / "interrupted.mp4").open("rb") as prefix, (recovered / "progressive.mp4").open("rb") as full:
        if prefix.read(end) != full.read(end):
            raise RuntimeError("previously completed media differs from the recovered stream")
    if allocation:
        print(f"The triggering fragment matches byte for byte and all {len(partial)} decoded video frames match")
    else:
        print(f"{len(stable)} earlier fragments match byte for byte, and all {len(partial)} timestamps match")


def verify_allocation_failure(output, muxer):
    workers = []
    for path in output.glob("ffmpeg-*.args.json"):
        argv = json.loads(path.read_text())
        if "-f" in argv and argv[argv.index("-f") + 1] == muxer:
            workers.append(path.with_name(path.name.replace(".args.json", ".drm.log")))
    if len(workers) != 1:
        raise RuntimeError(f"expected one interrupted {muxer} worker, found {len(workers)}")
    lines = workers[0].read_text().splitlines(keepends=True)
    faults = [i for i, line in enumerate(lines) if " allocation.inject " in line]
    denied = {lines[i].split(" request=", 1)[1].strip() for i in faults}
    expected = {f"{request} errno={errno.ENOMEM}" for request in ("0x40144e03", "0xc0106440")}
    if not expected.issubset(denied):
        raise RuntimeError(f"{workers[0]}: expected both allocation refusals, got {sorted(denied)}")

    counter = Path(__file__).with_name("count-engine-submits")
    before = "".join(lines[:faults[0]])
    counts = [int(subprocess.check_output([counter, engine, "/dev/stdin"], input=before, text=True))
              for engine in ("nvdec", "0x5d", "nvenc")]
    if not all(counts):
        raise RuntimeError(f"{workers[0]}: allocation failed before hardware work was observed")
    for trace in (output / "recovered").glob("ffmpeg-*.drm.log"):
        if " allocation.inject " in trace.read_text():
            raise RuntimeError(f"{trace}: allocation fault still armed during recovery")
    print(f"{muxer} worker reached NVDEC/VIC/NVENC counts {counts} before both allocations were denied")


def save_hls_segment(args, base, output, client, leaf, media):
    init = fetch(base, "480p-init.m4s", client, "480p", True, output)
    path = output / leaf.replace(".m4s", ".mp4")
    path.write_bytes(init + media)
    check_media(args.ffmpeg, args.ffprobe, path, args.expect_height, 48, "High",
                expected_width=args.expect_width)
    return path


def hls_workers(output):
    for invocation in output.glob("ffmpeg-*.args.json"):
        argv = effective_worker_args(invocation)
        if "-f" in argv and argv[argv.index("-f") + 1] == "hls":
            pid = invocation.name.split("-", 1)[1].split(".", 1)[0]
            yield Path("/proc", pid)


def stopped_hls_worker_start(process):
    try:
        # The name in parentheses can contain spaces, unlike the trailing fields.
        fields = (process / "stat").read_text().rsplit(")", 1)[1].split()
        return fields[19] if fields[0] == "T" else None
    except (FileNotFoundError, ProcessLookupError):
        return None


def wait_for_paused_hls_worker(output):
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        stopped = [(process, start) for process in hls_workers(output)
                   if (start := stopped_hls_worker_start(process)) is not None]
        if len(stopped) == 1:
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("HLS worker did not pause after filling the segment buffer")

    return stopped[0]


def check_hls_idle(args, base, output):
    client = "0123456789abcdef"
    first = "480p-000000.m4s"
    save_hls_segment(args, base, output, client, first, fetch(base, first, client, "480p", True, output))
    worker, start = wait_for_paused_hls_worker(output)
    paused = time.monotonic()
    end = paused + args.hls_idle_seconds
    while True:
        if stopped_hls_worker_start(worker) != start:
            raise RuntimeError("the HLS worker did not stay paused during the idle interval")
        remaining = end - time.monotonic()
        if remaining <= 0:
            break
        time.sleep(min(remaining, 0.1))
    resumed = time.monotonic()
    later = "480p-000005.m4s"
    save_hls_segment(args, base, output, client, later, fetch(base, later, client, "480p", True, output))
    if list(hls_workers(output)) != [worker]:
        raise RuntimeError("the follow-on segment used a replacement HLS worker")
    trace = output / f"ffmpeg-{worker.name}.drm.log"
    with trace.open() as records:
        if any(paused <= float(line.split()[0]) < resumed for line in records if "submit.return rc=0" in line):
            raise RuntimeError("the paused HLS worker submitted hardware jobs during the idle interval")
    counter = Path(__file__).with_name("count-engine-submits")
    encodes = subprocess.check_output([counter, "nvenc", trace, "--exclude-fence-only", "--timestamps"])
    resumed_jobs = sum(float(stamp) >= resumed for stamp in encodes.split())
    if not resumed_jobs:
        raise RuntimeError("the HLS worker did not submit more NVENC jobs after the follow-on request")
    (output / "hls-idle.json").write_text(json.dumps({
        "pid": int(worker.name), "paused": paused, "resume_request": resumed, "resumed_nvenc_jobs": resumed_jobs,
    }, indent=2))
    print("HLS: same worker stayed paused, resumed and produced the next requested segment")


def check_hls_origin_abort(args, base, output, interrupt):
    _, _, client, _ = ORIGIN_REQUESTS[0]
    first = "480p-000000.m4s"
    media = fetch(base, first, client, "480p", True, output)
    interrupt.set()
    save_hls_segment(args, base, output, client, first, media)
    earlier = "480p-000001.m4s"
    save_hls_segment(args, base, output, client, earlier, fetch(base, earlier, client, "480p", True, output))

    check_hls_rejected_segment(base, output, client, "480p-000002.m4s")


def check_hls_allocation_abort(args, base, output, interrupt):
    _, _, client, _ = ORIGIN_REQUESTS[0]
    first = "480p-000000.m4s"
    save_hls_segment(args, base, output, client, first, fetch(base, first, client, "480p", True, output))
    worker, start = wait_for_paused_hls_worker(output)
    argv = effective_worker_args(output / f"ffmpeg-{worker.name}.args.json")
    playlist = Path(argv[-1]).read_text().splitlines()
    if "#EXT-X-ENDLIST" in playlist or "480p-000005.m4s" in playlist:
        raise RuntimeError("the paused HLS worker already generated the target segment")
    if stopped_hls_worker_start(worker) != start:
        raise RuntimeError("the HLS worker resumed before the allocation refusal was armed")
    interrupt.set()
    check_hls_rejected_segment(base, output, client, "480p-000005.m4s")
    if list(hls_workers(output)) != [worker]:
        raise RuntimeError("the faulted seek did not use the original paused worker")


def check_hls_rejected_segment(base, output, client, tail):
    request = rendition_request(base, tail, client, True, None)
    started = time.monotonic()
    try:
        with urlopen(request, timeout=65) as response:
            media = response.read()
    except HTTPError as error:
        body = error.read()
        with (output / "requests.log").open("a") as log:
            print(f"{tail} attempt=1 status={error.code} bytes={len(body)} "
                  f"seconds={time.monotonic() - started:.3f}", file=log)
        if error.code != 408 or body:
            raise RuntimeError(f"{tail}: expected empty HTTP 408, got {error.code} with {len(body)} bytes") from error
        workers = list(hls_workers(output))
        deadline = time.monotonic() + 5
        while any(process.exists() for process in workers):
            if time.monotonic() >= deadline:
                raise RuntimeError("a faulted HLS worker remained alive after the rejected segment")
            time.sleep(0.05)
        if not workers:
            raise RuntimeError("no HLS worker was recorded for the rejected segment")
        print(f"HLS: completed segments decoded, the interrupted segment returned empty HTTP 408, "
              f"and all {len(workers)} recorded workers exited")
        return
    init = fetch(base, "480p-init.m4s", client, "480p", True, output)
    (output / "unexpected-tail.mp4").write_bytes(init + media)
    raise RuntimeError("HLS published the interrupted segment as a successful response")


def check_origin_recovery(args, base, output, expected):
    for kind, leaf, client, _ in ORIGIN_REQUESTS:
        if kind not in expected:
            continue
        if kind == "hls":
            # The failed seek can recover through an existing FFmpeg retry.
            # A backward seek then requires a new worker beyond that retry.
            retry = leaf
            if args.interrupt_hls_origin:
                retry = "480p-000002.m4s"
            elif args.interrupt_hls_allocation:
                retry = "480p-000005.m4s"
            segments = [retry, "480p-000000.m4s"]
            if args.interrupt_hls_origin or args.interrupt_hls_allocation:
                segments.append("480p-000006.m4s")
            for segment in segments:
                media = fetch(base, segment, client, "480p", True, output)
                save_hls_segment(args, base, output, client, segment, media)
            print("HLS: the original client recovered the failed segment and a backward seek")
        else:
            path = output / "progressive.mp4"
            path.write_bytes(fetch(base, leaf, client, "480p", True, output))
            check_media(args.ffmpeg, args.ffprobe, path, args.expect_height, 336, "High",
                        expected_width=args.expect_width)
            verify_initial_avc_sample(args.ffprobe, path, output)
            print("Progressive MP4: the original client recovered all 336 frames")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("daemon", "ffmpeg", "ffprobe", "driver", "observer", "clip", "output"):
        parser.add_argument(name, type=lambda x: Path(x).resolve())
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--software", action="store_true")
    mode.add_argument("--hls-idle-seconds", type=int, metavar="SECONDS",
                      help="hold a paused HLS worker before requesting its next segment")
    mode.add_argument("--concurrent-progressive", action="store_true",
                      help="open two simultaneous hardware MP4 renditions in one daemon")
    mode.add_argument("--cancel-concurrent-progressive", action="store_true",
                      help="disconnect one MP4 client while a peer transcodes, then retry the cancelled client")
    mode.add_argument("--cancel-progressive", nargs="?", const=1, default=0, type=int, metavar="COUNT",
                      help="disconnect after the first complete MP4 fragment COUNT times, then retry on the same client")
    mode.add_argument("--va-fallback", action="store_true",
                      help="verify that VA requests fall back to software when Tegra submissions are denied")
    mode.add_argument("--allocation-fallback", action="store_true",
                      help="verify software fallback when both Tegra allocation paths return ENOMEM")
    mode.add_argument("--expect-software-fallback", action="store_true",
                      help="request VA-API and verify fallback to software without injecting failures")
    mode.add_argument("--blocked-va", action="store_true",
                      help="verify that the pinned daemon rejects media when VA submissions are denied")
    mode.add_argument("--origin-fault", choices=("truncate", "stall"),
                      help="deny media bytes only to HLS and progressive rendition workers")
    mode.add_argument("--interrupt-progressive-origin", action="store_true",
                      help="truncate a progressive source after the client has received its first fragment")
    mode.add_argument("--interrupt-progressive-allocation", action="store_true",
                      help="deny Tegra allocations after the first complete MP4 fragment and retry the same client")
    mode.add_argument("--interrupt-hls-origin", action="store_true",
                      help="truncate an HLS source after the client receives a complete segment")
    mode.add_argument("--interrupt-hls-allocation", action="store_true",
                      help="deny Tegra allocations after the first HLS segment and retry the same client")
    parser.add_argument("--recover-origin", action="store_true",
                        help="restore the same origin and retry the same clients after the injected failure")
    mode.add_argument("--qualified-main", action="store_true",
                      help="explicitly select the qualified Main CQP encoder configuration")
    parser.add_argument("--delay-progressive-moov", action="store_true",
                        help="delay the progressive MP4 header without changing encoder arguments")
    fragmentation = parser.add_mutually_exclusive_group()
    fragmentation.add_argument("--progressive-fragment-ms", type=int,
                               help="cap progressive MP4 fragment duration in milliseconds")
    fragmentation.add_argument("--progressive-gop", type=int,
                               help="set the progressive keyframe interval in frames")
    parser.add_argument("--expect-software-decode", action="store_true",
                        help="require software input decode with hardware scaling and encoding")
    parser.add_argument("--expect-hdr10-tonemap", action="store_true",
                        help="require BT.709 video from the HDR10 fixture")
    parser.add_argument("--expect-height", type=int, default=480,
                        help="expected rendition height when the source is rotated")
    parser.add_argument("--expect-width", type=int,
                        help="require this output width with display rotation cleared")
    parser.add_argument("--kind", choices=("hls", "mp4", "both"), default="both")
    parser.add_argument("--expect-progressive-frames", type=int,
                        help="expected video frame count for an ordinary single MP4 request")
    parser.add_argument("--timestamp-keyframes", action="store_true",
                        help="request time-based keyframes for the ordinary HLS checks")
    parser.add_argument("--verify-hls-timestamps", action="store_true",
                        help="require each HLS segment to match the source presentation timestamps in its interval")
    parser.add_argument("--hls-source-start", type=Fraction, default=Fraction(0),
                        help="source timestamp in seconds that corresponds to elapsed HLS playback time zero")
    parser.add_argument("--hls-segment", dest="hls_segments", action="append", type=int,
                        nargs=2, metavar=("INDEX", "FRAMES"),
                        help="check the HLS frame count, using zero for an empty HTTP 204 response")
    parser.add_argument("--silent-hls", action="store_true", help="require video-only HLS segments")
    parser.add_argument("--transpose", choices=("vaapi", "software", "fused"),
                        help="request explicit rotation and verify the corresponding FFmpeg filter during VA encoding")
    parser.add_argument("--drm-trace-only", action="store_true",
                        help="skip verbose libva buffers while retaining engine submissions")
    parser.add_argument("--startup-entrypoint", type=Path, metavar="SCRIPT",
                        help="serve the daemon binary to the Go-VOD image entrypoint (isolated port 47788)")
    parser.add_argument("--require-hardware-workers", action="store_true",
                        help="require the expected decode path and hardware scaling and encoding for every worker")
    parser.add_argument("--expect-native-gem", action="store_true",
                        help="require native GEM backing in every rendition worker with NvMap absent")
    parser.add_argument("--encoder-vpp-output", action="store_true",
                        help="request encoder usage on AVC VAAPI scale outputs using the patched client")
    args = parser.parse_args()
    guarded = args.blocked_va or args.va_fallback
    software_fallback = args.va_fallback or args.allocation_fallback or args.expect_software_fallback
    forced_failure = guarded or args.allocation_fallback
    interrupt_origin = args.interrupt_progressive_origin or args.interrupt_hls_origin
    interrupt_progressive = args.interrupt_progressive_origin or args.interrupt_progressive_allocation
    interrupt_hls = args.interrupt_hls_origin or args.interrupt_hls_allocation
    allocation_interruption = args.interrupt_progressive_allocation or args.interrupt_hls_allocation
    interrupt_test = interrupt_progressive or interrupt_hls
    origin_test = args.origin_fault or interrupt_origin
    fault_test = origin_test or allocation_interruption
    recover_fault = args.recover_origin or interrupt_test
    if (args.timestamp_keyframes or args.verify_hls_timestamps) and (
            args.kind == "mp4" or args.hls_idle_seconds or fault_test or args.blocked_va):
        parser.error("timestamp keyframes and timestamp verification require ordinary HLS")
    if args.hls_source_start and not args.verify_hls_timestamps:
        parser.error("--hls-source-start requires --verify-hls-timestamps")
    if args.hls_segments and (args.kind == "mp4" or args.hls_idle_seconds or fault_test or
                              args.blocked_va or any(index < 0 or frames < 0 for index, frames in args.hls_segments)):
        parser.error("--hls-segment requires ordinary HLS and nonnegative indices and frame counts")
    if args.silent_hls and args.kind != "hls":
        parser.error("--silent-hls requires --kind hls")
    if args.expect_progressive_frames is not None:
        if (args.expect_progressive_frames < 1 or args.kind != "mp4" or args.concurrent_progressive or
                args.cancel_progressive or forced_failure or fault_test):
            parser.error("--expect-progressive-frames requires one ordinary MP4 request")
    if interrupt_progressive and args.kind != "mp4":
        parser.error("progressive interruption requires --kind mp4")
    if args.hls_idle_seconds is not None and (args.kind != "hls" or args.hls_idle_seconds < 1 or
                                               args.transpose or args.expect_software_decode):
        parser.error("--hls-idle-seconds requires a positive interval and ordinary hardware HLS")
    if interrupt_hls and args.kind != "hls":
        parser.error("HLS interruption requires --kind hls")
    if args.recover_origin and not args.origin_fault:
        parser.error("--recover-origin requires --origin-fault")
    if args.expect_native_gem and (not args.require_hardware_workers or Path("/dev/nvmap").exists()):
        parser.error("--expect-native-gem requires --require-hardware-workers and no /dev/nvmap")
    if args.require_hardware_workers and (args.software or software_fallback or forced_failure or
                                          fault_test or args.cancel_progressive):
        parser.error("--require-hardware-workers requires hardware scaling and encoding for every rendition")
    if args.cancel_progressive < 0:
        parser.error("cancellation count must be nonnegative")
    if args.transpose and (args.software or software_fallback or forced_failure or fault_test):
        parser.error("transpose verification requires active VA-API encoding")
    if args.cancel_concurrent_progressive and (args.kind != "mp4" or args.transpose or args.expect_software_decode
                                               or args.expect_progressive_frames is not None):
        parser.error("concurrent cancellation requires ordinary hardware MP4")
    if (args.concurrent_progressive or args.cancel_progressive) and (args.kind == "hls" or args.expect_software_decode):
        parser.error("concurrent and cancellation gates require progressive MP4 with hardware decode")
    if args.expect_software_decode and (args.software or software_fallback or forced_failure):
        parser.error("software-decode evidence requires live hardware encoding")
    if args.encoder_vpp_output and (args.software or software_fallback or forced_failure or fault_test):
        parser.error("encoder-oriented VPP evidence requires live hardware encoding")
    if forced_failure and (args.delay_progressive_moov or args.progressive_fragment_ms is not None or
                           args.progressive_gop is not None):
        parser.error("forced failure modes require unmodified rendition arguments")
    for value in (args.progressive_fragment_ms, args.progressive_gop):
        if value is not None and value < 1:
            parser.error("fragment duration and keyframe interval must be positive")
    out = args.output
    block_guard = Path(__file__).resolve().with_name("block-tegra-submits.py")
    out.mkdir(mode=0o700)
    (out / "tmp").mkdir(mode=0o700)
    (out / "ffmpeg.observe").write_text(f"""#!/usr/bin/env python3
import json
import os
import pathlib
import sys
folder = pathlib.Path({str(out)!r})
if (folder / "origin-restored").exists():
    folder = folder / "recovered"
base = folder / ("ffmpeg-" + str(os.getpid()))
argv = sys.argv[1:]
base.with_suffix(".args.json").write_text(json.dumps(argv))
if {args.qualified_main!r} and "h264_vaapi" in argv:
    pos = argv.index("h264_vaapi") + 1
    argv[pos:pos] = ["-profile:v", "main", "-coder", "cabac", "-rc_mode", "CQP", "-refs", "1"]
    if "-g" not in argv:
        argv[pos:pos] = ["-g", "48", "-bf", "0"]
if {bool(args.qualified_main or args.delay_progressive_moov)!r} and "h264_vaapi" in argv and "-movflags" in argv:
    # In-band SPS/PPS arrive with the first encoded IDR. Let the
    # progressive muxer see them before writing the initial moov.
    argv[argv.index("-movflags") + 1] = "frag_keyframe+delay_moov"
fragment_ms = {args.progressive_fragment_ms!r}
gop = {args.progressive_gop!r}
if "-movflags" in argv and "-f" in argv and argv[argv.index("-f") + 1] == "mp4":
    if fragment_ms is not None:
        pos = argv.index("-movflags")
        argv[pos:pos] = ["-frag_duration", str(fragment_ms * 1000)]
    if gop is not None:
        if "-g" in argv:
            argv[argv.index("-g") + 1] = str(gop)
        else:
            pos = argv.index("-movflags")
            argv[pos:pos] = ["-g", str(gop)]
if {bool(origin_test)!r} and "-f" in argv and argv[argv.index("-f") + 1] in ("hls", "mp4"):
    pos = argv.index("-i")
    argv[pos:pos] = ["-user_agent", "GoVOD-Origin-Fault-Fixture/" + argv[argv.index("-f") + 1]]
if {args.encoder_vpp_output!r} and "h264_vaapi" in argv and "-vf" in argv:
    vf = argv.index("-vf") + 1
    argv[vf] = ",".join(stage + ":encoder_output=1" if stage.startswith("scale_vaapi=") else stage
                        for stage in argv[vf].split(","))
if {(args.transpose == "fused")!r} and "h264_vaapi" in argv and "-vf" in argv:
    pos = argv.index("-vf") + 1
    stages = argv[pos].split(",")
    rotation_names = {{"1": "clock", "2": "cclock", "4": "reversal",
                       "clock": "clock", "cclock": "cclock", "reversal": "reversal"}}
    for i in range(len(stages) - 1):
        if stages[i].startswith("scale_vaapi=") and stages[i + 1].startswith("transpose_vaapi="):
            direction = stages[i + 1].split("=", 1)[1].removeprefix("dir=")
            rotation = rotation_names.get(direction)
            if rotation:
                stages[i:i + 2] = [stages[i] + ":rotation=" + rotation]
                argv[pos] = ",".join(stages)
            break
if argv != sys.argv[1:]:
    base.with_suffix(".effective.json").write_text(json.dumps(argv))
ffmpeg = {str(args.ffmpeg)!r}
trace_env = {{"LD_PRELOAD": {str(args.observer)!r}, "TEGRA_DRM_TRACE": str(base.with_suffix(".drm.log"))}}
if {args.drm_trace_only!r}:
    os.environ.pop("LIBVA_TRACE", None)
else:
    trace_env["LIBVA_TRACE"] = str(base) + ".va"
if {guarded!r}:
    trace_env["TEGRA_DRM_BLOCK_SUBMIT"] = "1"
os.environ.pop("TEGRA_DRM_FAIL_ALLOCATIONS", None)
os.environ.pop("TEGRA_DRM_FAIL_ALLOCATIONS_FILE", None)
if {args.allocation_fallback!r}:
    trace_env["TEGRA_DRM_FAIL_ALLOCATIONS"] = "1"
if {allocation_interruption!r} and folder == pathlib.Path({str(out)!r}):
    trace_env["TEGRA_DRM_FAIL_ALLOCATIONS_FILE"] = str(folder / "deny-allocations")
os.environ.update(trace_env)
os.execv(ffmpeg, [ffmpeg, *argv])
""")
    (out / "ffmpeg.observe").chmod(0o700)
    release = threading.Event()
    fault_log = out / "origin-fault.log"
    origin_signal = threading.Event() if interrupt_origin else None
    interrupt = AllocationSignal(out / "deny-allocations") if allocation_interruption else origin_signal
    cutoff = None
    if interrupt_origin:
        cutoff = partial_origin_cutoff(args.ffprobe, args.clip, 5.25 if args.interrupt_hls_origin else 6)
    fault = "truncate" if origin_signal is not None else args.origin_fault
    origin = origin_for(args.clip, fault, release, fault_log, cutoff=cutoff, interrupt=origin_signal,
                        daemon=args.daemon if args.startup_entrypoint else None)
    thread = threading.Thread(target=origin.serve_forever, daemon=True)
    thread.start()
    port = 47788 if args.startup_entrypoint else local_port()
    env = dict(os.environ, NEXTCLOUD_HOST=f"http://127.0.0.1:{origin.server_port}",
               GO_VOD_BRIDGE_ENABLED="false", GO_VOD_JETSON_MMAPI="false", CACHE_DIR=str(out / "cache"),
               GO_VOD_FFMPEG_PATH=str(out / "ffmpeg.observe"), GO_VOD_FFPROBE_PATH=str(args.ffprobe),
               LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(args.driver), TMPDIR=str(out / "tmp"))
    base = f"http://127.0.0.1:{port}"
    errors = []
    completed = []
    fault_totals = None
    try:
        with (out / "govod.log").open("wb") as log:
            if args.startup_entrypoint:
                daemon = [args.startup_entrypoint.resolve()]
                env.update(NEXTCLOUD_ALLOW_INSECURE="true", GO_VOD_TEMP_DIR=str(out / "segments"))
            else:
                config = out / "govod.json"
                config.write_text(json.dumps({"bind": f"127.0.0.1:{port}", "tempdir": str(out / "segments"),
                                              "cacheDir": str(out / "cache")}))
                daemon = [args.daemon, config]
            if guarded:
                env.pop("LD_PRELOAD", None)
                daemon = [sys.executable, "-I", "-B", block_guard, *daemon]
            child = subprocess.Popen(daemon, cwd=out if args.startup_entrypoint else None,
                                     env=env, stdout=log, stderr=log, start_new_session=True)
            try:
                for _ in range(50):
                    if child.poll() is not None:
                        raise RuntimeError(f"go-vod exited with status {child.returncode}")
                    try:
                        with urlopen(f"{base}/ping", timeout=1) as ping:
                            if ping.status == 200:
                                break
                    except URLError:
                        time.sleep(0.1)
                else:
                    raise RuntimeError("go-vod did not become ready")
                if args.startup_entrypoint:
                    if not filecmp.cmp(args.daemon, out / "go-vod.bin", shallow=False):
                        raise RuntimeError("entrypoint did not download the pinned Go-VOD binary")
                    with urlopen(f"{base}/health", timeout=3) as health:
                        if json.load(health)["status"] != "healthy":
                            raise RuntimeError("downloaded Go-VOD did not pass its Nextcloud health check")
                    print("Go-VOD entrypoint downloaded the pinned binary and passed /health")
                quality = "480p"
                vaapi = not args.software
                profile = None if args.software or software_fallback else "Main" if args.qualified_main else "High"
                if args.blocked_va or args.origin_fault:
                    for kind, leaf, client, status in ORIGIN_REQUESTS:
                        if args.kind not in (kind, "both"):
                            continue
                        completed.append(kind)
                        try:
                            fetch(base, leaf, client, quality, True, out, reject_status=status,
                                  attempts=1 if args.origin_fault else 3, timeout=65 if args.origin_fault else 30)
                            cause = args.origin_fault or "blocked VA-API"
                            print(f"{kind}: {cause} request returned empty HTTP {status}")
                        except (IncompleteRead, RuntimeError) as error:
                            errors.append(f"{kind}: {error}")
                if interrupt_test:
                    try:
                        if args.interrupt_hls_origin:
                            check_hls_origin_abort(args, base, out, interrupt)
                        elif args.interrupt_hls_allocation:
                            check_hls_allocation_abort(args, base, out, interrupt)
                        else:
                            check_progressive_abort(args, base, out, interrupt)
                        completed.append(args.kind)
                    except (RuntimeError, OSError, subprocess.CalledProcessError) as error:
                        errors.append(f"{args.kind} interruption: {error}")
                if recover_fault and not errors:
                    fault_totals = rendition_engine_counts(out)
                    recovered = out / "recovered"
                    recovered.mkdir()
                    (out / "origin-restored").touch()
                    release.set()
                    try:
                        check_origin_recovery(args, base, recovered, completed)
                        if args.interrupt_hls_allocation:
                            first = "480p-000000.mp4"
                            if (out / first).read_bytes() != (recovered / first).read_bytes():
                                raise RuntimeError("the previously delivered HLS segment changed after retry")
                            print("The previously delivered HLS segment and init match byte for byte after retry")
                        if interrupt_progressive:
                            verify_interrupted_prefix(out, recovered, args.ffmpeg,
                                                      allocation=args.interrupt_progressive_allocation)
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        errors.append(f"Recovery: {error}")
                if args.hls_idle_seconds:
                    try:
                        check_hls_idle(args, base, out)
                        completed.append("hls")
                    except (RuntimeError, OSError, subprocess.CalledProcessError) as error:
                        errors.append(f"HLS idle: {error}")
                elif args.kind != "mp4" and not (args.blocked_va or fault_test):
                    try:
                        request = lambda leaf: fetch(base, leaf, "0123456789abcdef", quality, vaapi, out,
                                                     transpose=args.transpose, use_gop_size=not args.timestamp_keyframes)
                        master = request("index.m3u8")
                        (out / "index.m3u8").write_bytes(master)
                        playlist = request(f"{quality}.m3u8")
                        (out / f"{quality}.m3u8").write_bytes(playlist)
                        if f"{quality}.m3u8".encode() not in master:
                            raise RuntimeError("missing requested rendition")
                        source_pts = None
                        if args.verify_hls_timestamps:
                            source_pts = [pts - args.hls_source_start for pts in video_pts(args.ffprobe, args.clip)]
                        segments = args.hls_segments or [(index, 48) for index in (3, 0, 5, 1, 6)]
                        for index, expected_frames in segments:
                            leaf = f"{quality}-{index:06d}.m4s"
                            if leaf.encode() not in playlist:
                                raise RuntimeError(f"playlist does not include {leaf}")
                            start = index * HLS_SEGMENT_SECONDS
                            expected_pts = None if source_pts is None else [
                                pts for pts in source_pts if start <= pts < start + HLS_SEGMENT_SECONDS]
                            if expected_frames == 0:
                                if b"#EXT-X-GAP\n" + leaf.encode() not in playlist:
                                    raise RuntimeError(f"{leaf}: missing EXT-X-GAP tag")
                                if expected_pts:
                                    raise RuntimeError(f"{leaf}: source interval contains video")
                                fetch(base, leaf, "0123456789abcdef", quality, vaapi, out, reject_status=204,
                                      transpose=args.transpose, use_gop_size=not args.timestamp_keyframes)
                                continue
                            media = request(leaf)
                            init = request(f"{quality}-init.m4s")
                            (out / leaf).write_bytes(media)
                            segment = out / f"{quality}-{index:06d}.mp4"
                            segment.write_bytes(init + media)
                            check_media(args.ffmpeg, args.ffprobe, segment, args.expect_height, expected_frames, profile,
                                        hdr10=args.expect_hdr10_tonemap, expected_width=args.expect_width,
                                        silent=args.silent_hls)
                            if expected_pts is not None and video_pts(args.ffprobe, segment) != expected_pts:
                                raise RuntimeError(f"{leaf}: presentation timestamps differ from the source interval")
                        completed.append("hls")
                        print(f"HLS: verified all {len(segments)} requested intervals")
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        errors.append(f"HLS: {error}")
                if args.cancel_concurrent_progressive:
                    try:
                        verify_concurrent_cancellation(args, base, quality, profile)
                        completed.append("mp4")
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        errors.append(f"concurrent MP4 cancellation: {error}")
                elif args.concurrent_progressive:
                    try:
                        fetch_concurrent_progressive(args, base, quality, profile, args.expect_height, args.expect_width)
                        verify_progressive_overlap(out)
                        completed.append("mp4")
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        errors.append(f"concurrent MP4: {error}")
                elif args.kind != "hls" and not (args.blocked_va or fault_test):
                    try:
                        client = "1123456789abcdef"
                        cancelled = []
                        for index in range(args.cancel_progressive):
                            name = "cancelled" if args.cancel_progressive == 1 else f"cancelled-{index + 1}"
                            cancelled.append(out / name)
                            cancel_progressive(args, base, quality, client, cancelled[-1])
                        data = fetch(base, f"{quality}.mp4", client, quality, vaapi, out,
                                     transpose=args.transpose)
                        mp4 = out / "progressive.mp4"
                        mp4.write_bytes(data)
                        expected_frames = args.expect_progressive_frames or 336
                        check_media(args.ffmpeg, args.ffprobe, mp4, args.expect_height, expected_frames, profile,
                                    hdr10=args.expect_hdr10_tonemap, expected_width=args.expect_width)
                        if vaapi and not software_fallback:
                            verify_initial_avc_sample(args.ffprobe, mp4, out)
                        if cancelled:
                            verify_cancelled_prefixes(args.ffmpeg, args.ffprobe, mp4, out, cancelled)
                        completed.append("mp4")
                        print(f"Progressive MP4 decoded all {expected_frames} frames with stereo AAC")
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        errors.append(f"MP4: {error}")
            finally:
                try:
                    os.killpg(child.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()
    finally:
        release.set()
        if origin_signal is not None:
            origin_signal.set()
        origin.shutdown()
        origin.server_close()
        thread.join()
    if args.blocked_va:
        verify_blocked_renditions(out, completed)
    elif fault_test:
        if allocation_interruption and not errors:
            try:
                verify_allocation_failure(out, args.kind)
            except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
                errors.append(f"{args.kind} allocation evidence: {error}")
        elif not allocation_interruption:
            observed = {line.split()[0] for line in fault_log.read_text().splitlines()} if fault_log.exists() else set()
            if not set(completed).issubset(observed):
                errors.append(f"renditions missing origin fault evidence: {sorted(set(completed) - observed)}")
        address = f"127.0.0.1:{origin.server_port}".encode()
        totals = fault_totals if fault_totals is not None else rendition_engine_counts(out)
        for kind in completed:
            if interrupt_hls:
                if not all(totals[kind]):
                    errors.append(f"{kind}: expected hardware activity before interruption, got {totals[kind]}")
                print(f"Interrupted {kind}: NVDEC, VIC and NVENC counts {totals[kind]}")
            elif interrupt_progressive:
                if not all(0 < count < limit for count, limit in zip(totals[kind], (336, 672, 336), strict=True)):
                    errors.append(f"{kind}: expected partial hardware activity, got {totals[kind]}")
                print(f"Interrupted {kind}: NVDEC, VIC and NVENC counts {totals[kind]}")
            elif totals[kind][2]:
                errors.append(f"{kind}: faulted rendition submitted {totals[kind][2]} encode jobs")
        if recover_fault and not errors:
            restored = out / "recovered"
            expected = completed if interrupt_hls else set(completed) & {"mp4"}
            verify_engine_traces(restored, False, expected, require_each=args.interrupt_hls_allocation)
            if "hls" in completed and not interrupt_hls:
                counts = json.loads((restored / "engine-counts.json").read_text())["hls"]
                print(f"hls recovery: NVDEC, VIC and NVENC counts {counts}")
        for invocation in out.rglob("ffmpeg-*.args.json"):
            pid = invocation.name.split("-", 1)[1].split(".", 1)[0]
            try:
                command = Path("/proc", pid, "cmdline").read_bytes()
            except FileNotFoundError:
                continue
            if address in command:
                errors.append(f"fixture FFmpeg process {pid} survived daemon teardown")
    else:
        verify_engine_traces(out, args.software or software_fallback, completed, args.expect_software_decode,
                             require_each=args.require_hardware_workers, native_gem=args.expect_native_gem)
        if args.transpose and not errors:
            verify_transpose(out, args.transpose, completed)
    if errors:
        raise SystemExit("\n".join(errors))
    if software_fallback:
        failure = "allocation" if args.allocation_fallback else "submission" if args.va_fallback else None
        verify_software_fallback(out, completed, failure)


if __name__ == "__main__":
    main()
