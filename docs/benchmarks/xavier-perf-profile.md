# Xavier media CPU profile

The 4K Main10 CPU-output path is the strongest candidate for further work.
The device-resident 4K transcode has a different profile. There, mapping and
allocation deserve more attention than pixel copying.

## Measurements

Driver `92929ca` in the stock Go-VOD VA-API image on Xavier NX. Each row
covers the existing input and frame count in `benchmark-xavier-media.py`.
One or two fresh FFmpeg processes ran in a warm container. The driver
and production services were unchanged during collection.

The Carmel PMU counted user and kernel cycles per worker and inherited new
threads. The kernel column is its share of counted CPU cycles. Copy and
zero are percentages of sampled **user** cycles in a separate flat profile.
They include the stock image's resolved AArch64 libc memcpy/memmove and
memset instruction ranges. Driver self is the user-cycle share executing
in the driver DSO. Some work the driver requests executes in libc or the
kernel. None of these percentages represents engine busy time. For two
streams the counters and sampled periods are summed before calculating
percentages. Control fps is the mean aggregate fps of two uninstrumented
runs bracketing the kernel-inclusive profiles on the shared board.

| Workload | Streams | Control fps | Kernel cycles | User copy | User zero | Driver self | Minor faults/frame |
|---|---:|---:|---:|---:|---:|---:|---:|
| Decode 720p AVC to NV12 | 1 | 185.7 | 64.7% | 32.9% | 6.6% | 6.9% | 44 |
| Decode 720p AVC to NV12 | 2 | 283.9 | 65.4% | 34.1% | 7.6% | 8.0% | 57 |
| Decode 4K HEVC Main10 to P010 | 1 | 29.0 | 64.0% | 68.6% | 16.8% | 2.3% | 2138 |
| Decode 4K HEVC Main10 to P010 | 2 | 28.7 | 63.9% | 66.6% | 20.2% | 2.1% | 2202 |
| Encode 480p AVC | 1 | 249.1 | 70.5% | 22.3% | 7.6% | 12.4% | 21 |
| Encode 480p AVC | 2 | 340.0 | 71.9% | 21.6% | 4.3% | 13.2% | 23 |
| Encode 1080p HEVC Main | 1 | 56.6 | 72.4% | 46.4% | 7.1% | 3.8% | 62 |
| Encode 1080p HEVC Main | 2 | 99.5 | 71.7% | 40.9% | 7.1% | 8.0% | 62 |
| Transcode 720p AVC to 480p AVC | 1 | 169.3 | 75.1% | 8.2% | 3.5% | 18.1% | 44 |
| Transcode 720p AVC to 480p AVC | 2 | 251.6 | 75.7% | 8.0% | 4.7% | 18.3% | 44 |
| Transcode 4K HEVC Main10 to 480p AVC | 1 | 47.4 | 78.1% | 3.0% | 16.2% | 16.2% | 250 |
| Transcode 4K HEVC Main10 to 480p AVC | 2 | 79.1 | 78.7% | 4.6% | 14.2% | 14.7% | 251 |

The flat run requested 399 Hz and the separate user/kernel frame-pointer
stack run 199 Hz. All 36 worker records reported zero lost samples.
Short runs have limited resolution for small symbols. Kernel-inclusive
record fps ranged from about 10% below to 7% above the corresponding mean
control on this shared host. Treat small differences as noise. Incomplete
stacks and stripped client libraries also limit attribution.

## Opportunities

The [Xavier follow-up experiments](xavier-profile-followup.md) record the mapping, readback and encoder-input results on the generalized scheduler.

1. **Reduce full-frame passes at the 4K CPU boundary.** The one-worker
   stack sample attributed 22% of sampled user+kernel periods to paths
   through FFmpeg's `av_image_copy_to_buffer`, 17% through the driver's
   `transfer_linear_image`, and 12% through other `av_image_copy` paths.
   In the two-worker sample those shares were 32%, 13% and 7%.
   A driver experiment worth testing is detiling directly into independently
   owned, CPU-cacheable VAImage storage for a compatible full-image download.
   Preserve the image snapshot if the VA surface is reused, honor the
   advertised pitch/offsets and DMA synchronization, and check the entire
   P010 output. This targets the driver's staging-to-image copy. FFmpeg can
   still copy into its own frame or packet. Where CPU pixels are optional,
   the device-resident path already avoids this readback.
2. **Measure reuse of mappings in the 4K-to-480p transcode.** Approximately
   16% and 14% of all sampled periods at one and two streams respectively
   fell under PRIME import or Tegra channel map/unmap stacks, after separating
   cache-maintenance paths. Fault/population stacks accounted for about
   25% and 23%. Copying represented only 3–5% of *user* cycles here.
   A separate DRM trace of 48 output frames recorded 605 successful channel
   mappings. In 344 cases (57%) the same live GEM handle was mapped again on
   the same channel with the same permissions after an unmap. NVDEC contributed
   169/257, VIC 129/196, and NVENC 46/152. The count tracked handle closes and
   channel generations to avoid counting recycled IDs. A repeated map can
   cost less than a first map, so the count alone gives no speedup estimate.
   A small context-local experiment on one of the first two engines is
   justified. It should release mappings at teardown, preserve permissions
   and prove a wall-time or CPU benefit.
   The previous private reconstruction experiment reduced imports without
   consistent end-to-end gains.
3. **Distinguish encoder input cost from encoder work.** In 1080p HEVC
   encode, about 11% and 13% of all sampled periods were in kernel
   `__arch_copy_to_user` beneath `filemap_read`. This workload loops a raw
   NV12 file. A resident-input control is appropriate before attributing
   that cost to NVENC. The flat profile also put 41–46% of user cycles in
   libc copies. Across these short runs loader work is visible, especially
   in the transcodes. Neither finding points to a specific hot driver
   branch that would justify more inlining or branch hints.

## Matched 4K output controls

Three rotating single-stream trials used the same 48 input frames. The
wrapped-frame modes use the null muxer. Resident output does not require
a CPU pixel buffer. All modes completed 48 packet records. CPU accounting
covers process start through exit.

| Output | Median fps | User Mcycles/frame | Kernel Mcycles/frame | Minor faults/frame |
|---|---:|---:|---:|---:|
| Device-resident wrapped frame | 63.6 | 3.8 | 13.4 | 244 |
| Downloaded P010 wrapped frame | 28.8 | 26.2 | 31.1 | 619 |
| Downloaded P010 rawvideo packet | 28.9 | 36.4 | 37.3 | 873 |

The major throughput drop came from requesting CPU-visible pixels. Raw
packet preparation increased CPU cycles even though its median fps was
similar to plain download in this control. Faults per frame varied across
runs, so they should be checked alongside CPU time and output bytes.

## Kernel timing

A separate private tracefs instance captured all 48 output frames and
6,135 events with zero ring overruns or reported dropped events. Per-thread
ioctl entry and exit were paired on the monotonic clock and intersected with
that thread's scheduler switch intervals. Totals across threads can overlap.

| 4K readback ioctl | Calls | Total wall ms | Median ms | P95 ms | Off-CPU ms |
|---|---:|---:|---:|---:|---:|
| Tegra syncpoint wait | 103 | 441.0 | 4.675 | 4.956 | 426.3 |
| DMA-BUF CPU sync | 738 | 92.6 | 0.008 | 0.871 | 0.2 |
| Tegra channel map | 357 | 63.9 | 0.039 | 0.570 | 0.4 |
| Tegra channel submit | 103 | 27.3 | 0.191 | 0.288 | 3.0 |
| Tegra channel unmap | 357 | 8.0 | 0.013 | 0.040 | 0.1 |

The 103 paired DMA fence waits totaled 431.6 ms and overlap the syncpoint
waits. About 6.9 ms of the 426.3 off-CPU ms in syncpoint waits was identified
as runnable time. This points toward overlapping independent engine work
where legal, rather than optimizing the CPU instructions in the wait call.
The 357 maps and unmaps include setup and teardown and do not by themselves
prove that the same mappings can be reused.

## Reproducing the pass

`tools/profile-xavier-media.py` takes the stock benchmark's saved VA container
invocation, the driver module, the host perf installation's usr directory,
a profiling seccomp JSON and a new output directory. The run used Fedora
perf 7.3.8 on the 7.3.1 Xavier kernel. The temporary container allowed
perf_event_open in addition to the existing seccomp policy and dropped all
capabilities. Use `--kernel --stacks` for the combined per-process counters
and frame-pointer call chains. Kernel sampling on this host required
`kernel.perf_event_paranoid=1`; its original value was 2.

`tools/trace-media-worker.py` starts FFmpeg as the Podman user. Its privileged
helper selects only the stopped worker and its future threads inside a new
tracefs instance. The event-only pass succeeded. This kernel refused the
private instance's `set_graph_function` write, so function-graph timing
was not part of the event-only figures. The `--probes` option requests entry
and return events for the four named NvMap/DRM functions, enables them in
the private instance, and removes the definitions on exit.

The SSD-backed evidence directory on raptorbox is
`~/Containers/recognize-backend/state/vaapi-tegra-review/perf-final-p98ncV/`.
It includes the per-worker commands via the benchmark recipe and invocation,
all perf records, reports and counters, CPU-library symbol lookup, before/after
controls, the stage-isolation runs, mapping-identity trace and tracefs output.

### Function timing follow-up

The verified fprobe capture in `readback-functions-3/` recorded all four
entry/return pairs, 48 output frames and 8,930 events with zero reported
overruns or drops. Durations below are paired by function and thread for
this 4K Main10 readback. Each pair fell inside its corresponding ioctl.

| Function | Calls | Median µs | P95 µs | Summed wall ms |
|---|---:|---:|---:|---:|
| NvMap begin CPU access | 369 | 5 | 837 | 45.488 |
| NvMap end CPU access | 369 | 4 | 837 | 43.088 |
| Tegra channel map | 357 | 36 | 560 | 56.646 |
| Tegra channel unmap | 357 | 9 | 43 | 9.085 |

Exactly 49 begins and 49 ends took at least 100 µs. All were on the same
thread and descriptor number (0x17). Together they accounted for 85.178 ms
of the 88.576 ms inside the two NvMap functions. No scheduler switch-out
was recorded inside those slow calls. This identifies the CPU-access pair
to correlate with the staging allocation and access direction on the next
optimization experiment. The trace does not identify the buffer object or
establish that either synchronization operation can be omitted. Channel
mapping also showed a tail: 106 calls of at least 100 µs contributed 49.475 ms.
These are sums of instrumented call durations and can overlap across threads.

## Overlap across transcode codecs

On Xavier NX, commit `4d8953a` lets the encoder worker and media worker
run concurrently when their private surfaces are disjoint. This check
includes reconstruction surfaces, reference pictures and both multiview
destinations. Shared surfaces retain serial execution because distinct VA
surface IDs can alias one allocation. The encoder worker starts when the
display has received both decode and encode work.

The control is the HEVC-to-AVC overlap driver on main at `694f46d`.
Both drivers produced identical encoded packet hashes on every timed
workload. Values are medians of alternating trials, shown as control →
candidate. FPS includes process startup and exit. First-packet latency is
in milliseconds. The two-stream rate is aggregate. MJPEG used three
trials per driver, HEVC and VP9 four. All outputs were 854×480.

| Input | Encoder | Streams | fps | First packet, ms |
|---|---|---:|---:|---:|
| 720p AVC | HEVC | 1 | 86.4 → 107.8 | 197.6 → 226.9 |
| 720p AVC | HEVC | 2 | 105.5 → 106.0 | 316.7 → 354.7 |
| 720p AVC | VP9 | 1 | 49.3 → 63.0 | 253.7 → 248.0 |
| 720p AVC | VP9 | 2 | 73.9 → 99.4 | 271.7 → 243.5 |
| 720p AVC | MJPEG | 1 | 73.7 → 93.6 | 179.2 → 183.9 |
| 720p AVC | MJPEG | 2 | 132.1 → 151.1 | 186.0 → 186.7 |
| 4K Main10 | HEVC | 1 | 31.7 → 44.3 | 475.7 → 302.1 |
| 4K Main10 | HEVC | 2 | 58.4 → 51.9 | 366.0 → 462.8 |
| 4K Main10 | VP9 | 1 | 28.6 → 38.7 | 332.8 → 354.0 |
| 4K Main10 | VP9 | 2 | 40.4 → 47.5 | 396.1 → 438.9 |
| 4K Main10 | MJPEG | 1 | 36.5 → 50.2 | 293.0 → 286.8 |
| 4K Main10 | MJPEG | 2 | 58.8 → 79.6 | 318.8 → 299.5 |

Two-stream 4K Main10 → HEVC changed direction in a separate six-pair
repeat (70.1 → 82.4 fps and 310.7 → 307.1 ms). The shared-host runs
establish no consistent gain for that combination. In a separate trace
of the single-stream workload, NVDEC submission returned between NVENC
submission and observed fence completion for 5 of 48 encode jobs, versus
0 of 48 on the control. These counts measure submission timing. Engine
busy cycles require a hardware counter measurement.

The native suite passed 29/29 and the worker test passed 20 repeated runs.
The test holds VP9 decode at its fence and verifies independent private JPEG
input can complete, while shared input waits. Additional Xavier input checks
matched encoded bytes for VP9, MPEG-2, MPEG-4, MJPEG and VC-1 → AVC.
The VP8 fixture failed FFmpeg filter negotiation on both builds.

Reproduce with `tools/compare-vaapi-variants.py`, cases 4 and 5, streams
1 and 2, with `--encoder hevc`, `vp9` or `mjpeg`. The saved container
invocations, hashes, timings and compressed traces are under
`paired-media-profile/three-XCEGQw` in the Xavier profiling archive.
