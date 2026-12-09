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
