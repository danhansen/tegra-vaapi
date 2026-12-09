# Xavier mapping, image download and encoder input experiments

The control used the generalized scheduler from `4d8953a`. Each candidate
changed one driver path. One or two FFmpeg processes ran in warm containers
on Xavier NX. Multi-stream starts were synchronized. The harness checked the
mounted driver hash, matched the output SHA-256 before timing, and counted
every timed packet. FPS includes startup and drain. CPU measurements are from
separate `perf stat` runs (three trials per configuration). Mcycles/frame
sums user and kernel cycles across workers and divides by total output frames.

## HEVC reference mappings

`perf/current-maps` (`225ffc1`) retains a read-only channel mapping with
each HEVC reference. On 48 frames of 4K HEVC Main10 → 480p AVC, NVDEC map
calls fell from 257 to 88. VIC and NVENC stayed at 196 and 152 respectively.

| Streams | Aggregate fps, main → candidate | First packet, ms | Mcycles/frame |
|---|---:|---:|---:|
| 1 | 54.39 → 54.90 | 297.8 → 300.3 | 22.44 → 22.53 |
| 2 | 92.36 → 87.53 | 306.2 → 319.9 | 25.51 → 25.50 |

Eight alternating timing trials per driver gave no consistent throughput,
latency or CPU advantage. Keep this on the research branch. The map count
alone does not justify extending retention to VIC.

## Image-owned VIC readback

`perf/current-images` detiles directly into independently owned VAImage
pixels when the image layout matches. The guarded version (`1048482`) also
requires a confirmed cacheable CPU mapping. The table shows median aggregate
fps. Each arrow compares the variant to its own contemporary main control.

| CPU output | Streams | Initial prototype (six trials) | Cacheable-only version (four trials) |
|---|---:|---:|---:|
| 720p NV12 | 1 | 182.7 → 186.1 | 169.5 → 187.6 |
| 720p NV12 | 2 | 301.9 → 331.1 | 334.8 → 326.4 |
| 4K P010 | 1 | 29.4 → 34.0 | 28.3 → 32.1 |
| 4K P010 | 2 | 38.7 → 23.9 | 32.8 → 22.8 |

The snapshot test passed on both main and the guarded candidate for tight
and padded widths, NV12 and P010, source destruction/reuse, writable mappings
and upload replay. Two-stream 4K raw output regressed in both comparisons.
Keep direct readback on its research branch.

* **Buffer identity and direction.** Each worker reused one large DMA-BUF
  for 49 CPU-access pairs. Main used a 25,006,080-byte staging allocation
  with READ. The initial candidate used a 24,883,200-byte writable snapshot
  with READ|WRITE. Begin plus end ioctl time per worker was 104–109 ms on
  main and 100–101 ms on the candidate. These syncs accounted for little
  of the difference between the fast and slow workers.
* **Output stage.** In a separate five-trial two-stream control, delivering
  the downloaded P010 frame via `wrapped_avframe` rose from 49.0 to 56.6
  aggregate fps. Adding rawvideo packet creation gave 22.6 and 22.5 fps
  in the same comparison. Rawvideo timings were highly variable.
* **Fault location.** With one sample per 97 minor faults in a two-worker
  run, the slow guarded worker had 1,121 samples beneath FFmpeg's
  `av_image_copy_to_buffer`; the other guarded worker had 123 and the main
  workers 124 and 126. Samples beneath `av_buffer_allocz` were 248 and 250
  for the guarded workers. This locates the excess faults during packet
  copying. The stacks alone do not establish why those pages faulted.

In a four-round, rotating two-stream allocator control, raising glibc's
mmap threshold to 32 MiB inside FFmpeg changed main from 28.2 to 45.7 fps
and the guarded candidate from 31.4 to 50.8 fps (separate batch medians).
A sampled repeat found 62 packet-copy fault samples in each guarded worker,
but one main worker still had 1,812. This demonstrates sensitivity to
userspace allocation behavior. It did not eliminate every slow worker or
qualify a production allocator policy. Long-run RSS under that setting
was not measured.

## 1080p HEVC encoder input

Each run encoded 72 frames drawn from the same eight NV12 inputs. The file
mode repeated the raw file through the demuxer. CPU mode looped frames
before `hwupload`. VA mode looped the same eight surfaces after upload.
All three modes produced the same encoded byte hash. Medians use six
rotating timing trials per mode.

| Input | 1-stream fps | 2-stream fps | Mcycles/frame, 1 / 2 streams | CPU ms/frame, 1 / 2 streams |
|---|---:|---:|---:|---:|
| Raw file loop | 47.87 | 102.81 | 15.89 / 15.94 | 11.09 / 11.04 |
| Resident CPU frames | 48.75 | 93.00 | 12.70 / 12.73 | 8.56 / 8.70 |
| Resident VA surfaces | 49.09 | 103.45 | 8.89 / 8.97 | 6.25 / 6.51 |

The FFmpeg input reported 261,273,600 bytes read for the file loop and
24,883,200 bytes for each resident mode, including read-ahead. Write-access
pairs on the 3,342,336-byte upload buffers fell from 73 to eight only with
VA-surface reuse. All modes issued 151 NVENC channel maps. Reusing an
already uploaded frame saves about 44% of CPU cycles versus file replay.
Applications with repeated frames can use this today. Ordinary video with
distinct frames still needs a producer for each frame.

## Reproduction

Use `tools/compare-vaapi-variants.py` with `--sync-start --streams 1 2`.
Use case 5 for mapping, cases 1 and 0 for downloads, and
`--cases 3 --input-residency` with one control module for the encoder.
Add `--perf-stat` in a separate pass using the perf-enabled invocation
saved by `tools/profile-xavier-media.py`. For sync attribution, preload the
project's DRM observer, set `TEGRA_DRM_TRACE` to a writable log path and
enable `TEGRA_DRM_CPU_SYNC=1`.

The [trial measurements](xavier-profile-followup.csv) include throughput, first-packet latency and the separate counter passes.

The Xavier evidence directory is
`state/vaapi-tegra-review/paired-media-profile/three-XCEGQw/followup-RytQek`.
It contains worker timestamps and counters, output hashes, per-inode traces,
the stage controls, and fault profiles. Timings are short-run measurements
on a shared board.

## Two- and three-stream repeat on Xavier NX

Eight alternating trial pairs used synchronized FFmpeg starts. The arrows compare main with its corresponding research variant. FPS is aggregate. Paired change is the median of each trial’s percentage change. Separate column medians can give a different percentage, particularly for 4K rawvideo. The first-packet column is in milliseconds. All output hash checks matched, every worker emitted the requested packet count, and the timestamps confirm concurrent workers in every batch. The CPU-frame control used the same raw-pixel hash check before timing the wrapped frames.

| Workload and variant | Streams | Aggregate fps | Paired change | Candidate wins | First packet, ms |
|---|---:|---:|---:|---:|---:|
| 4K Main10 → 480p AVC, reference mappings | 2 | 95.0 → 94.8 | -0.1% | 3/8 | 297 → 308 |
| 4K Main10 → 480p AVC, reference mappings | 3 | 125.5 → 119.8 | -4.7% | 3/8 | 316 → 310 |
| 4K P010 raw packets, direct readback | 2 | 45.6 → 23.9 | -25.7% | 3/8 | 549 → 544 |
| 4K P010 raw packets, direct readback | 3 | 46.6 → 35.8 | -8.2% | 2/8 | 593 → 589 |
| 720p NV12 raw packets, direct readback | 2 | 244.5 → 307.5 | +4.7% | 6/8 | 229 → 201 |
| 720p NV12 raw packets, direct readback | 3 | 389.6 → 445.2 | +11.2% | 7/8 | 222 → 205 |
| 4K P010 CPU frames, direct readback | 2 | 55.0 → 60.1 | +9.7% | 8/8 | 386 → 409 |
| 4K P010 CPU frames, direct readback | 3 | 65.6 → 74.4 | +13.4% | 7/8 | 433 → 413 |

Median million CPU cycles per output frame in three separate counter trials per driver and count:

- HEVC mapping, streams 2: 22.96 → 22.57
- HEVC mapping, streams 3: 26.87 → 26.70
- P010 raw packets, streams 2: 80.11 → 96.65
- P010 raw packets, streams 3: 111.37 → 82.98
- NV12 raw packets, streams 2: 8.91 → 8.57
- NV12 raw packets, streams 3: 9.76 → 9.23

Mapping reuse offered little CPU relief. Direct readback helped 4K CPU-frame delivery but performed worse when FFmpeg also formed rawvideo packets. Preserve the existing default. The [per-trial CSV](xavier-profile-repeat23.csv) contains all 164 batches. The raw records are archived under `repeat23-n2Weao` alongside the original experiment directory.

## Release decision and cases to revisit

The default direct-readback path is limited to cacheable, tightly packed NV12
images with at most 1280×720 pixels. That pixel budget bounds the optimization
to the size tested on Xavier. P010 applications that consume CPU frames can
evaluate the complete guarded implementation at `1048482` on
`perf/current-images`. A VA image download does not communicate whether the
caller will subsequently create rawvideo packets.

* **4K P010 rawvideo.** Revisit the slow worker with the same clip, synchronized
  two- and three-worker starts, and separate wrapped-frame and raw-packet
  controls. Attribute packet allocation, first writes and minor faults per
  worker. Compare allocator settings with long-run RSS and time to first
  packet before changing any default.
* **HEVC reference mapping reuse.** Retain `225ffc1` as the reproducing change.
  At three streams it reduced median paired throughput by 4.7% despite fewer
  mapping ioctls. A further attempt should correlate mapping lifetime and
  memory pressure with submission gaps and CPU cycles per frame.
* **NV12 coverage.** The initial two-stream NV12 comparisons varied. Recheck
  larger frames and other pitches against ordinary readback before widening
  the pixel budget. Keep upload/snapshot lifetime and byte-identity checks.
