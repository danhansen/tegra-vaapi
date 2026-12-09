# Acceptance plan

## Reproduction and result rules

Pin the kernel, firmware/package identity, FFmpeg and libva builds, module revision, reference decoder and fixture hashes. Use synthetic or public samples with reproducible provenance. Store commands, device evidence, exit status, logs and hashes on disk. Separate capabilities advertised by the module from operations actually exercised. A case is complete when it either passes through the intended hardware path or has a documented, reproduced hardware/firmware limit and the tested caller takes its fallback. A skipped or unattempted case remains open.

Run against Tegra194 on the target kernel. Use stock libva and an FFmpeg build with VA-API. Record a hardware job/fence for positive cases so an FFmpeg software fallback cannot qualify as hardware. Cross-check a known input with software and the currently qualified production MMAPI build. Absolute byte equality is expected where lossless decoding is deterministic under the same semantics. For codecs with permitted arithmetic differences, publish thresholds and prove any deviations are small and localized before qualifying. For lossy encode compare decoded frames and bitstream properties rather than encoded bytes.

## Qualification evidence index

| Requirement | Evidence and scope |
|---|---|
| Trace the vendor MMAPI/V4L2 stack | The [first Xavier capture](references.md#first-xavier-capture) records V4L2 negotiation and queue lifetimes. The [reproduced gather captures](references.md#reproduced-captures-and-firmware-inventory) identify the lower DRM operations and firmware and retain software comparison hashes. |
| Collect interface documentation and review prior implementations | The [source inventory](references.md#official-sources) covers libva, Tegra DRM, NVIDIA firmware records and vendor material. The [implementation review](references.md#other-implementations) covers the earlier Tegra VA driver and other approaches. |
| Specify the independently implemented driver | The [design](design.md) details VA object ownership, storage, command submission, completion, locking, configuration and per-codec parameters. The [ownership review](references.md#adversarial-ownership-review-and-encode-publication) records adversarial findings and the changes they prompted. |
| Qualify codecs on the target | The inventory below separates build exposure from board results. The [eec99b3 Runtime and package replay](references.md#eec99b3-runtime-and-stock-package-replay) exercises the codec-family witnesses and the normal Go-VOD entrypoint with the HEVC retirement fix. |
| Qualify sustained concurrent use | The [concurrent soak](references.md#repeated-concurrent-transcodes-on-the-hardened-module) and [mixed-codec replay](references.md#vp9-in-concurrent-avc-and-hevc-hardware-transcodes) verify hardware overlap, exact decoded outputs and release counts at their recorded workloads. The [eec99b3 package replay](references.md#eec99b3-runtime-and-stock-package-replay) repeats the three-way mixed codec gate on the rebuilt driver. The [six-worker replay](references.md#six-worker-mixed-codec-playback-on-the-current-default-module) checks the shared-host ceiling on the current default module. |
| Verify teardown and failure behavior | The [privileged VIC retirement test](references.md#kernel-retirement-after-pending-vic-teardown) follows observed exports from active work through normal draining and worker exit. Host mocks below exercise failure paths. [HLS recovery](references.md#go-vod-recovery-after-hls-publication-stalls) and [progressive recovery](references.md#progressive-mp4-read-and-process-exit-deadlines) cover worker and HTTP behavior. |

The final adversarial review found a completion error publication
gap. The repair and its host and Xavier replays are recorded in
[the final review evidence](references.md#final-adversarial-review-and-cpu-synchronization-repair).
Physical retirement after a genuine engine stall is an open
hardware condition. Historical fault evidence and the remaining
verification are listed below.

## Xavier NX capability audit

This snapshot counts one archived live VA-API witness per codec family
in NVIDIA's Xavier NX multimedia table. Profile, bit depth, geometry,
rate control and resilience have separate acceptance requirements in
the sections below. The driver has a live witness for **6 of 6 listed
decode families** across its build options and **4 of 4 listed encode
families**. The default build exposes **5 of the 6 listed decode
families** and all four listed encode families.
[NVIDIA Xavier NX multimedia specifications](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html#multimedia)

| Direction and family | Build exposure | Representative board evidence and scope |
|---|---|---|
| AVC decode | Default | Constrained Baseline, Main and High through 4K. MBAFF, PAFF and MVC have separate tests within their narrower limits. |
| HEVC decode | Default Main, Main10, Main12 and Main 4:4:4 at 8, 10 and 12 bits | Main, Main10 and Main12 4:2:0 match software through 8K, including cropped and uncropped Main12 P012 output. All three Main 4:4:4 depths match at 3840×2176 coded, including UHD crops. |
| JPEG decode | Default | NVJPG baseline and mixed-header MJPEG. Grayscale, 4:2:0, both 4:2:2 orientations and 4:4:4 match the software IDCT tolerance through 4096×4096. |
| VP8 decode | Experimental | Exact NV12 pixels through 4096×4096. Keyframe resize qualification also uses a patched FFmpeg client. |
| VP9 decode | Default Profile 0 and Profile 2, including P012 | Profile 0 and Profile 2 through 7680×4320, including 8-, 10- and 12-bit cases. |
| MPEG-4 Part 2 decode | Default | Simple and Advanced Simple through 1920×1080, with separate packet and interlace cases. |
| AVC encode | Default | 4K Constrained Baseline, Main and High CQP. Main CBR and VBR at 4K60 settings for I/P. Main and High CQP B pictures pass at cropped and full 4K. High also passes 4K60 CBR and VBR with B pictures. Lossless 4:4:4 I/P matches the source through 3840×2160. |
| HEVC encode | Default I/P and B pictures | Main and Main10 I/P through 4K, including tested CQP, CBR and VBR cases. Main and Main10 B pictures pass at 4K60 in CBR and VBR, with separate native cropped Main10 CQP qualification. Main 4:4:4 and Main 4:4:4 10 pass CQP, CBR and VBR at 3840×2160 and 24 fps, including B-picture GOPs. |
| JPEG encode | Default | Baseline NV12 from 16×16 through 4096×4096, with quality and packed-header checks and MJPEG table reuse. |
| VP9 encode | Default | Profile 0 NV12 I/P in CQP through 3840×2160, with per-picture Q index. Coded height can reach 2176. CBR and VBR through 4K30 pass in builds linked with libvpx RTC. |

MPEG-1, MPEG-2 and VC-1 have additional evidence outside the six
decode families in this count. MPEG-2 Main and VC-1 Simple, Main
and Advanced are available in the default build. The HEVC 4:2:2, VP9 Profile
1/3 and AV1 fallback cases have their own records in
[the profile fallback results](references.md#validation-of-unadvertised-profiles-and-real-playback-fallback).

Use the `tegra-va-capabilities` tool with `--check-bounds` under
`tools/block-tegra-submits.py`. For each exposed pair it queries
the formats and context bounds through stock libva, creates
contexts at both reported endpoints, and checks rejection above
each maximum. Require zero engine submits. The snapshot records
30 profile/entrypoint pairs by default and 31 when VP8 is enabled. Both builds expose ten encode pairs
and one VPP pair.

The [hardened module checks](references.md#codec-family-checks-on-the-hardened-module)
repeat the codec-family witnesses with one installed driver binary.

The family witnesses establish functional coverage at the cited
test points. Full acceptance still requires the remaining profile
and mode checks below, including B-picture encoding, hardware
limit cases and the integrated, concurrency and failure tests.

## Remaining hardening checks

The [ea4074f Runtime stages](references.md#ea4074f-runtime-and-packaged-playback)
pass installed capability checks, the stock codec replay, both
Go-VOD playback paths, and the six-stream mixed-codec replay on
Xavier. The
[426a321 release replay](references.md#clean-426a321-arm64-runtime-and-stock-package-replay)
also covers two concurrent 8K Main10 progressive streams.
Matched WAIT_SYNCPT and synchronous sweeps
cover mixed readers, one to eight streams and CPU contention.
The gated VIC probe also measures progress with a dependency
held pending. The [kernel inventory replay](references.md#kernel-retirement-after-pending-vic-teardown)
verifies physical retirement after ordinary VIC copies
whose VA IDs were removed while the engine was active.
Retirement after a stalled engine and the isolated
incident comparisons below remain open. The normal-exit
DMA-BUF inventory, synthetic allocation failure, and
completed-fence error tests cover distinct conditions.
The [full Apple MV-HEVC clip](references.md#full-apple-mv-hevc-clip-on-xavier)
matches both software eyes on Xavier, including reordered pictures
and concurrent playback. The [opt-in libva client](references.md#opt-in-libva-multiview-on-xavier)
matches the same sequence. The [experimental FFmpeg path](references.md#original-apple-mov-through-ffmpeg)
verifies ordinary view selection using the versioned hook with
the original Apple MOV. Both orders of the MOV configuration
boxes pass. Unmodified FFmpeg still needs integration with the
VA driver for two-view hardware decode.

## Direct capture and unit tests

Use `tools/measure-vaapi-decode-startup` to compare two installed
modules with alternating fresh FFmpeg processes on the same clip.
Require identical first-frame hashes and record wall time and the
time in GEM and NvMap allocation ioctls. Test small and large cases.
Repeat full decode, readback, and encode checks to qualify a policy
across the video engines.

| Area | Required cases and assertions |
|---|---|
| Vendor reference | One baseline and one forced-IDR H.264 encode, HEVC Main10 encode, and known-good H.264 and HEVC decode. Record V4L2 queues, DRM channel classes, exact gather words and relocation descriptors, completion status and timestamps. Capture bounded initialized config bytes immediately before submission and status bytes after completion. Map buffer lifetime and reference reuse across multiple pictures. |
| DRM and engine objects | Device discovery, wrong device, invalid class, working channel and firmware checks, channel open/map/submit/wait teardown. Inject all allocation and ioctl failures in a fake transport. Confirm cleanup order and no ID/fd reuse with outstanding jobs. |
| libva boundary | Vtable load via vainfo, correct capability pairs, invalid/stale and wrong-type IDs, invalid attributes and arithmetic bounds, partial batches, multi-call picture assembly, incomplete render data, map/unmap and image ownership. Run ASan/UBSan and separate TSan where supported. |
| Buffer and sync | Linear NV12 and P010/P012 transfer when exposed, pitch and crop of odd/even sizes as applicable, PRIME import/export plane offsets and modifiers, multibuffer layouts if advertised, CPU cache ownership, finish/error/timeout, no reuse after a watchdog timeout, repeat startup, two simultaneous contexts, independently imported aliases, and VIC/codec workloads. Hold a fake fence pending, queue a second picture and poll with timeout zero before delivering both completions. Simulate a job accepted by the kernel whose submit ioctl reports an error. |
| Video processing | NV12 scaling and rotations, aspect ratio, crop, padded planes, BT.601/BT.709 and full/limited range. Verify against known patterns. HDR metadata and supported-depth surfaces must survive processing to the CPU tone-map fallback. |

Run the host `tegra-gem-allocation` test for NvMap open,
handle creation, allocation, export, import, and mmap failures.
Require the failed attempt to release its descriptors and handles
before native GEM allocation. Check that errors during GEM creation
or mapping reach the caller and that a created GEM handle is closed
on failure. For cacheable readback, check the write-combined retry.

For pending PRIME synchronization, run
`tegra-vic-probe DRM_RENDER_NODE --pending-sync-file`.
Require a ready read dependency before attachment and a pending
DMA-BUF read dependency immediately after importing the actual
VIC completion fence. Keep both sync-file descriptors through
the normal VIC wait and require signaled status plus exact
ARGB output. Test native Tegra GEM and a separately imported
NvMap allocation, checking the latter's exporter identity.
The probe isolates explicit attachment and checks the consumer
readiness interface. A hardware consumer and failed-job
retirement have separate acceptance requirements.

For the direct wait command, run
`tegra-vic-probe DRM_RENDER_NODE --syncpoint-wait` on the
installed kernel. Use two channels with distinct output
buffers on one DRM file and the actual threshold returned
by the successfully submitted producer. Require the
consumer submit to return while the producer is still
pending, then require the producer threshold to be reached
by consumer retirement and both fills to match their
references. Trace the command list separately, as its
overhead can hide the pending observation. This probe
establishes enqueue behavior. Verify ordering with dependent
pixels in a separate shared-buffer gate.

For scheduling with a deliberately pending dependency, use
`tegra-vic-probe DRM_NODE --syncpoint-independent`. Verify
the CPU release on an unused private syncpoint before queuing
work. Require the real producer threshold on the dependent
VIC job and report independent submission and completion
separately. The guardian releases on request or at its
150 ms deadline. Check exact output after both VIC fences
retire. Repeat with `tegra-vic-probe --syncpoint-independent-jpeg
DRM_NODE INPUT.jpg REFERENCE.yuv` to check independent progress
on NVJPG. Require an NVJPG completion and a subsequent
zero-timeout poll showing the dependency still pending.

For the shared-buffer gate, run
`timeout -k 2 20 tegra-vic-probe DRM_RENDER_NODE --syncpoint-copy`.
The processes use separate DRM opens and import the same NV12
DMA-BUF. The producer replaces a sentinel with a deterministic
1920×1080 pattern. Require the consumer command to carry the
producer's returned absolute threshold and queue while that
threshold is pending. Both the intermediate surface and the
consumer's own destination must match every visible Y and UV
byte after retirement. Record the command list separately if
tracing prevents a pending observation. An ambiguous submit or
wait ends the run. Successful process exit after the verified
wait qualifies this gate; process exit after failure provides
no evidence of hardware retirement.

For NVDEC-to-VIC on one DRM file, run the ordinary AVC
Baseline fixture with `tegra-nvdec-idr` in both default mode
and with `TEGRA_H264_EARLY_VIC=1`. The early path may queue
a detile into private staging after the accepted NVDEC
submission. The fixture may read or publish those bytes
only after the VIC wait and successful NVDEC status check.
Require exact software-reference output, identical NVDEC
and VIC job counts, and an absolute wait in the early
consumer command. Check the pending observation without
trace overhead and keep timing evidence separate.

For teardown during ordinary submitted work, run
`va-prime-xavier DRM_RENDER_NODE --cancel-copy` under the
DRM observer with `TEGRA_DRM_TRACE` set. The test publishes
only the real threshold of the successful VIC submit. Poll
it at zero timeout before and after destroying the parameter
buffer, context and both VA surfaces. Require at least one
still-pending threshold after ID removal, exact visible NV12
bytes through the retained export after `vaTerminate`, and
one successful VIC job per iteration. If all jobs complete
before the second poll, the timing result is inconclusive.
This checks asynchronous ID teardown and ordinary draining.
Watchdog failures and backing reclamation remain separate
gates.

For same-size AVC retile, run the AVC Baseline direct
fixture with `TEGRA_H264_CHECK_RETILE=1`. Compare one-pass
VIC output against the full staged NVENC allocation with
normal padding and independently detile both visible planes.
Then compare the installed candidate with the staged control
through ordinary VA decode and encode at aligned progressive
extents, including 240p, 720p and 4K. Require matching coded
packet digests, one VIC job per frame, and unchanged NVDEC
and NVENC job counts. Repeat with right-only and bottom-only
cropped AVC at 854×480 and 1920×1080. Require one VIC job per
frame and matching encoded output. Use 3834×2150 as the
cropped UHD control and require two VIC jobs and matching
output. A failed or ambiguous retile uses the ordinary terminal
error path. Do not retry the job through staging.

For scaled tiled NV12 output, run the same direct AVC fixture
with `TEGRA_H264_CHECK_RETILE=scale`. Verify the complete
854×480 encoder-shaped allocation and all visible bytes
after independent detiling against a 1280×720-to-854×480
staged VIC scale and upload. This is a VIC output gate.
Qualify encoded packets, client negotiation and end-to-end
throughput separately before selecting the path in VPP.

For the normal VA worker's AVC-to-VIC dependency, trace a
stock FFmpeg VA decode, scale and encode. Match each
observed VIC absolute wait to a successfully submitted
NVDEC syncpoint on that display. Compare coded output with
the synchronous module. When the consumer is queued too
late, require the usual synchronous path and identical
output. Compare packet-delivery gaps with and without
controlled CPU contention using
`tools/compare-vaapi-worker-latency`. Report the paired
results, CPU affinity, and observed use of hardware waits
separately from display or decode-to-frame latency.

For an encoder-oriented VPP pool, supply the standard VA
usage hints `VPP_WRITE | ENCODER` on the 854×480 scaled
NV12 output. A test-only FFmpeg adapter can supply the
attributes when exercising the stock decoder, scaler and
encoder. Require identical packets, with one VIC job per
frame for the hinted pool and two for the unhinted pool.
An explicit linear modifier must retain the two-job path.
Separately request writable PRIME export, modify one luma
byte via the exported FD, and verify that the next reader
sees that byte. Reuse the VA surface and require the same
DMA-BUF identity to receive the new frame. Compare
startup, throughput and packet-gap percentiles separately.

Apply `tools/patches/ffmpeg-scale-vaapi-encoder-output.patch`
and clean-build the FFmpeg client before testing
`--encoder-vpp-output` with the Go-VOD loopback harness.
Compare encodes using the same staged driver and client
with and without the switch. Confirm the effective scale
arguments and actual pool-creation hint. Require one VIC
job per frame for eligible progressive AVC and matching
complete MP4 and HLS output against the controls. Check
the HLS seeks and EOF segments using software decode.

### Choosing a synchronization and scheduling path

Use the same kernel for both comparison arms. Compare the
current userspace wait with an absolute Host1x syncpoint wait
for an internal driver-owned handoff. The producer must have
submitted successfully, and its syncpoint object must stay
owned through dependent retirement. Evaluate a patched
input-syncobj path separately for external fences. Keep
fixtures, producer and consumer operations, clocks, buffer
budgets, and queue limits matched. Measure separate changes to
queue depth separately. A hardware result must prove that a
naturally pending dependency was translated into a hardware
wait, or that the consumer's submit returned while that exact
producer fence remained pending. Require ordered retirement
and matching output for each stream.

Run at one, two and four simultaneous streams, then increase
concurrency while the board has headroom and the gain continues.
Include both matching streams and a mixed workload with a slow
consumer. Record startup latency and frame latency percentiles,
per-stream and aggregate throughput, CPU time, and peak and
retained memory. Check whether an independent stream continues
to make progress while another stream waits. Repeat measurements
without tracing and record which fraction of dependencies used
the intended hardware path in the traced runs.

Require correct producer and consumer status, bounded queue
admission, ownership through retirement, and clean cancellation
and restart. Compare idle and saturated memory, retained
DMA-BUFs and descriptors, kernel logs, and behavior with older
kernels and foreign fences. Use the existing host fault tests
for ambiguous submits and withheld completions. The supported
synchronous path remains the fallback for a new session
when the faster path cannot qualify, or when its dependency
type is unknown. Never replay an ambiguous submission.

Check the kernel fix provenance, module ABI compatibility,
and userspace maintenance cost when selecting a default. A
Host1x threshold establishes completion order. Verify codec
status separately before publishing the dependent output.
Select the path that meets these requirements and yields a
reproducible benefit on the workloads it will serve.

For the GEM PRIME lifetime gate, run `tegra-prime-nv12 DRM_RENDER_NODE`
under the submit guard and then live on Xavier. Require duplicate
descriptors to resolve to one backing with a shared CPU reservation.
Keep the exported descriptors open after dropping the original
wrappers, reimport them, and check every visible NV12 byte after
one VIC copy. Retain the PRIME and DMA-BUF synchronization trace.

Run `tests/va_prime_xavier.c` with `--linear-padding` at 10 and
12 bits under the submission guard to check image ownership.
Direct buffer destruction must fail while its image is live.
Image destruction must report busy during a map. After unmap,
pixel transfers must succeed. Destroying the image must retire
both IDs, so a later map and a second image destroy must fail.
Repeat with `--linear-padding-vpp` to confirm one live VIC job
and exact visible pixels and padding.

For the linear VA PRIME2 gate, build `tests/va_prime_xavier.c`
against libva and libva-drm. Run it at 8 and 10 bits under
the submit guard and then live. Require one VIC copy between
imported surfaces with nonzero plane offsets. Check malformed
descriptor rejection, image readback, and external readback after
surface and display teardown. Compare `tests/va_hevc_encode_xavier.c`
with and without `--prime` at each depth. Require matching
bitstreams and reconstructions from imported and native sources.
Repeat the image/VIC test with `--split` and the HEVC SDK test
with `--prime-split`. Use different luma and chroma pitches, nonzero
plane offsets, and both PRIME2 layer representations. Require one
VIC job for the split-to-split copy and matching bytes after VA
teardown. Reject aliased descriptors, missing chroma storage and bad
object indices without submitting jobs for those inputs. Compare
split-source HEVC output and reconstruction with the native control.

Test caller-imported codec destinations by setting
`VA_PRIME_TEST_TARGETS=single` or `split` with the FFmpeg preload
probe below. Use AVC NV12 and HEVC Main10 P010 clips and the
baseline 4:2:0 JPEG libva client. Require each hardware decoder
to match its software or qualified native control in the exported
DMA-BUF. For the HEVC SDK encoder, use `--prime-target` and
`--prime-split-target` and compare both the coded stream and bytes
read from the original imported FDs. The host worker test pauses
and faults the final split VIC copy to check that it gates readiness
and invalidates both plane backings on a timeout.

Run `tests/va_prime_xavier.c` with `--shared-file` and
`--separate-file` for NV12, P010 and P012. Import the same DMA-BUF
on both VA displays and close the first before copying on the
second. Compare pixels after VPP and confirm matched GEM imports
and closes. Repeat the NV12 case with the file query unavailable
to check the independent-open fallback.

Build the same client with `-pthread` and run
`--race-shared-file` and `--race-separate-file` at each depth.
Alternate imports before and after the first owner releases
its surface with races that start both operations together.
Check the imported pixels after each handoff and terminate the
first display during the last import. Require the surviving
display's VIC copy to produce exact pixels. Use the ioctl trace
to verify every PRIME import has a matching GEM close and that
holding both owners alive on duplicate DRM descriptors avoids
a second import.

For native block-linear NV12 and P010, run `tests/va_prime_xavier.c`
with `--tiled` and `--tiled-seeded`. Pass the log2 GOB block height
as the final argument and test values 0 through 5 in the seeded case.
The seeded case writes the source using the published GOB equations.
Both cases check the destination's physical bytes and modifier after
VA teardown. Reject the older sector order and unaligned chroma
without submitting an operation for the rejected descriptor. Run
the decode probe with `VA_PRIME_TEST_TARGETS=tiled` and the HEVC
encoder with `--prime-tiled` and `--prime-tiled-target`. Compare the
software or native reference for every frame and retain guard,
engine and kernel traces.

For native allocation, run the same decode fixtures through stock
FFmpeg using `hwmap=derive_device=drm:mode=read,format=drm_prime`
and `-f null -`, with the readback probe set to
`VA_PRIME_TEST_TARGETS=allocated`. Derive the VA device from the
DRM render node. Require one NVDEC submit and zero VIC submits per
frame, and compare the probe's raw output with software. The probe
retains the first exported descriptor for each VA ID and verifies
its bytes after the application reuses IDs and tears down VA. Repeat
with `VA_PRIME_TEST_TARGETS=allocated-copy` to request a mismatched
GOB height and require the two VIC jobs per frame for conversion.
Run `tests/va_prime_xavier.c --allocated` at all supported depths
to verify blank download and export, VPP using an untouched source
and destination, upload, and retention of the exported blank snapshot.
Compare allocation counts before a guarded decode to verify the
decoder does not allocate an empty native backing just to replace it.
Repeat the matching-modifier case on the six-picture 7680×4352
Main12 fixture. Compare a streamed SHA-256 from the preload with
raw P012 software output and require six NVDEC and zero VIC jobs.
Use `VA_PRIME_TEST_ALLOW_NO_REUSE=1` for this clip because each
frame gets a separate VA surface. Run the 12-frame AVC tests
separately with mandatory reuse checks for both modifiers.

At 12 bits, run the image and VIC fixture in single, split, tiled and
tiled-seeded modes. Check that the four low padding bits and all
significant P012 bits survive export. Repeat VP9 and HEVC decode using
caller-owned single, split and tiled destinations, and compare software
hashes for every frame. Pass `--p012` to
`tools/check-vaapi-prime-hwmap` to qualify the stock FFmpeg path.

For codec PRIME2 export, run the HEVC SDK test at each depth with
`--prime-recon`. Export a completed reconstruction as read-only,
then submit another IDR into that surface. Compare the original
DMA-BUF bytes with a tiled-only control for the new IDR, and
check the object identity again after re-export. Require write-only
export to fail. For decode, build `tests/va_prime_decode_readback.c`
as a shared library linked to libva and libdl. Preload it into stock
FFmpeg using VA decode and `hwdownload`, and redirect its standard
output to a file. Send the normal FFmpeg output to `-f null -`.
Decode a finite AVC NV12 clip and a finite HEVC Main10 P010 clip
with `-fps_mode passthrough`. Require the exported planes to match
native software decode for every presented frame. Require no
output with submissions blocked and no new media faults live.
Run `tools/check-vaapi-prime-hwmap` on the same finite inputs
with stock FFmpeg configured for VA-API and libdrm. Set
`FFMPEG_DRM_HEADERS` to the unpacked libdrm development include
root when using [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg). The FFmpeg test
derives the VA device from the render node's DRM context, forces
`drm_prime` after the read-only mapping, and requires matching
frame digests, presentation timestamps, and engine counts.

The host `tegra-transport` test uses a fake DMA-BUF sync ioctl
to check successful completion and a failed CPU handoff. Require
the failure to be reported once, poison the backing, and reject
its channel range. Check the destructor path on a separate buffer.
Verify that an alias from another DRM file shares the reservation
and the failure state. After both wrappers release their GEM
handles, re-import of the still-open DMA-BUF must fail before the
kernel PRIME import. Verify that the installed module remains
loaded across libva driver teardown.

The host `tegra-nvdec-faults` test checks a successful reference
followed by an untouched picture status for AVC, HEVC and VP9.
VP9 also covers an ambiguous submit result, a wait timeout, a
reported macroblock error and a report with statistics but no valid
block counts. The HEVC cases include a reported macroblock error.
The fake ioctl transport uses shared CPU mappings and checks what
overlapping storage and later submissions do in each case.

The host `tegra-va-worker-vp9` test covers HEVC encode with an
undersized coded destination and an imported reconstruction target.
Require the coded buffer and surface to report insufficient capacity,
with no partial packet and no reconstruction projection. A fresh
IDR with a sufficient coded buffer must complete.

The host `tegra-va-worker-vp9` test runs the display worker
against controlled waits. It checks zero-time polling while two
pictures are queued, pinning of a destroyed surface through its
queued consumer, hidden-picture reference use, stale-generation
rejection and recovery after skipped dependencies. It also holds
a VIC wait during readback, queues a dependent decode and injects
a timeout. The dependent decode must inherit the existing backing
failure without submitting an NVDEC job, and a fresh key picture
must restore the NVDEC prediction chain.
The same test queues an HEVC B-picture while its earlier anchor is
reserved for image readback. Require the coded buffer to remain
pending with no new engine submissions. Release the readback and
require successful B-picture completion.

The host `tegra-drm-capture` test exercises the pipe copy with readable and
protected pages and checks overlap detection using independent and duplicated
DMA-BUF identities. For native VP8 setup diagnostics, use
`TEGRA_DRM_BUFFERS=1 TEGRA_DRM_VP8_SETUP=1` with the DRM observer.
Capture the setup, bounded stream and history ranges, and entropy seed before
submission. For live runs, compare the selected writable ranges only after
verified completion. In dry runs, deny Tegra submission ioctls and require every
post-submit payload to be unavailable. Use `tools/check-native-keyframe-capture.py`
on the retained single-key-picture native traces to check the captured bytes and
emit their hashes. The checker expects one observer-blocked submission and all
expected post-submit records marked unavailable. Use the inherited
`tools/block-tegra-submits.py` guard when generating fresh dry-run traces.
Leave `TEGRA_DRM_VP9_SEGMENTS` unset for this fixed keyframe comparison.

For same-process session retirement, build
`tests/vaapi_session_churn.c` against FFmpeg 9.0.2 with
libavformat, libavcodec, libavutil and VA-API. Use the
12-picture AVC Baseline fixture and one retained VA display.
Recreate both codec contexts and their frame pools for each
round. Require native hardware decode frames, 12 matching
encoded packets by SHA-256, and a stable open-FD count after
warmup. Under `strace -f -s 128 -e trace=ioctl,write -e raw=ioctl`,
run `tools/check-vaapi-session-retirement TRACE ROUNDS` to
balance successful resource ioctls per session and across
display teardown. A measured session ends after its idle
interval. Net ioctl counts complement the separate kernel
DMA-BUF inventory. To check individual DRM object lifetimes,
run the same fixture with the DRM observer and its stderr
both appending to the observer trace. After successful
fixture exit, run `tools/check-vaapi-session-identities
OBSERVER_TRACE ROUNDS --raw-ioctls STRACE_TRACE`. Require
the same live GEM, mapping, channel and syncpoint generations
at both measured boundaries, and an empty ledger after
display teardown. Reconcile the observer and strace events
by thread and request. The checker is for this fixture's
one retained DRM file and verifies userspace-visible
identities. A separate DMA-BUF inventory checks kernel
backing lifetime.

Repeat on one retained display with the optional trailing
`HEVC_FIXTURE HEVC_FRAMES` arguments. Use the 24-picture weighted-B
HEVC Main10 fixture alongside the AVC fixture. A round contains
one complete session for each codec. Verify each packet digest
independently, and apply the same boundary and display-teardown
checks to the mixed run.

## Decode inventory

| Family | Coverage required |
|---|---|
| H.264 | Baseline, Main, High, both common container and Annex-B input, short and long GOP, multiple slices, B-frame order, mid-GOP seek, clean drain, interlacing/fields as supported, MVC base and explicit view behavior. |
| HEVC | Main 8, Main10 and Main12 4:2:0, 4:2:2 and 4:4:4 variants at 8/10/12 as separate rows, multiple references and slices, B-frame seek and exact output order, dynamic resolution/range changes, optional multi-view base/right-view behavior. Treat workspace fixture qualification as input evidence, not as validation of the new driver. |
| VP8 and VP9 | VP8 8-bit, VP9 profiles 0 and 2 with 8/10/12-bit fixtures as applicable. Profiles 1/3 and chroma variants where relevant, ref-frame reuse and show-existing behavior, resolution changes, and depth confirmation. |
| JPEG and MJPEG | 4:2:0, horizontal 4:2:2, vertical 4:2:2, 4:4:4 and gray, standalone and motion streams, abbreviated JPEG/table reuse, full range and chroma integrity. |
| MPEG-1/2 and MPEG-4 | MPEG-1, MPEG-2 progressive/interlaced, MPEG-4 SP/ASP and available DivX-tagged controls. Test actual codec bytes and distinguish genuine legacy bitstreams from a tag variation. |
| VC-1 and AV1 | Document availability of reproducible fixtures and probe advertised support. Exercise a known-good fixture through software fallback when the engine or frontend lacks support. Distinguish fixture gaps from a codec limitation. |

Decode acceptance checks include actual pixel depth, frame count, expected output extent/range, sample checksums or accepted differences, and correct presentation order after seeks and changes. For an unsupported profile or a midstream failure, verify a deterministic error and successful playback through the general fallback where applicable.

For progressive H.264 at 4K, generate the Constrained Baseline,
Main, High 60 fps and cropped High fixtures with
`tools/generate-h264-uhd-fixtures`. Capture each through NVIDIA
and run `tools/check-vaapi-h264-uhd` against those traces. The
guarded picture setup must match the vendor macroblock dimensions,
GOB layout, pitches, MBHIST and HISTORY values. Require all 16
pictures for each fixture to match software at the visible extent
in display order. Exercise 4K decode through VIC scaling and
1080p hardware encoding as a separate integration check.

Use `tools/check-vaapi-h264-mbaff` for frame-coded H.264 interlace.
Exercise both field orders and two slices per picture at 320×240 and
854×480, with genuinely time-separated fields. Also exercise spatial
and temporal B prediction with and without implicit weighting. Require
the MBAFF flag in the VA trace, blocked setup in dry runs, twelve
completed NVDEC and VIC jobs per live fixture, and byte-exact output
against native software in display order. The host slot test covers
reference reordering, dropped entries and all sixteen retained
references.

Use `tools/check-vaapi-h264-paff` for separately coded H.264 fields.
The complementary I/P pair and all later I/P/B fields from the synthetic
JM stream must match native software in display order. The three full
conformance streams also exercise output across frame/field transitions.
Require a blocked dry submission, equal successful VA and NVDEC picture
counts, one VIC job per output frame, and exact NV12 pixels. The direct
probe uses the typed plan from `tools/h264-fixture-plan.py --paff`; the
VA test reads the bitstreams directly. Run the same VA tool with the
ITU-T `cama1_vtc_c.zip` as the fixture argument and `--bottom-first` as
the final argument to check the complementary bottom/top I/P pair
followed by MBAFF. Require five NVDEC jobs and four VIC readbacks.
Compare the planar output with both native FFmpeg and the published
reconstruction. Keep separate qualification rows for additional
reference modes.

Use `tools/check-nvdec-h264-mvc` with the validated two-view JM
fixture. Run `tools/check-vaapi-h264-mvc` with the Stereo High
libva client on the I/P and B-picture fixtures. Require twelve
exact pictures per requested view against JM. Both-view mode
requires 24 NVDEC and 24 VIC jobs. Base-only mode requires 12 of
each. Dependent-only mode requires 24 NVDEC and 12 VIC jobs.
Both elementary stream cases must reach a blocked gather in the
guarded check. The pinned stock FFmpeg base-only VA result is a
separate client check.

Use `tools/check-vaapi-vc1` with native FFmpeg VC-1 VLD
and sequence-header extraction enabled. The four FATE progressive
Advanced streams cover 176×144, 320×240, 720×480 and 704×480.
Require a blocked gather and full live decode with every VA
picture, NVDEC job and VIC readback accounted for. Compare all
visible NV12 samples against software and verify drain. The
direct `tegra-vc1-setup` probe independently verifies the first
twelve SA00040 pictures against the qualified OMX reference.
Use `tools/check-vaapi-vc1-main` for the progressive Main fixtures.
Require an exact native software comparison for SMM0015 and an exact
NVIDIA OMX comparison for SMM0005. Check output and hardware counts
for both. Compare SMM0005 against software as a separate check and
record the known B-picture differences.

Run `tools/check-vaapi-wmv3-reduction` with SMM0015 and the
normalized SMM0005 RCV fixtures. Generate the variants using
`tools/signal-wmv3-reduction-fixture.py`. The frame flags in the
I/P/B variant follow the subsequent display-order anchor for
each B picture. Require exact native baseline output when range
reduction is enabled in the sequence but off for every picture.
Require exact NVIDIA OMX output for both real-motion sequences
with range switches. Independently calculate the all-skipped
P-picture outputs from the first native I picture using the
reference conversion and display expansion rules of SMPTE 421M.
Require one VA picture, NVDEC job and VIC readback per output.

Use `tools/check-vaapi-vc1 --simple` for the three archived
`sb-spl` sequences, remuxed to Matroska using
`ffmpeg -i INPUT.avi -map 0:v:0 -c:v copy OUTPUT.mkv`.
Require a blocked gather, exact native software output and one
successful VA picture, NVDEC job and VIC readback per remuxed
packet. Keep the coded sequence dimensions and report the
original samples' level conformance separately. Put
`--checksums` before the paths to compare streamed SHA-256
digests and require the full NV12 byte extent without saving
duplicate raw videos.

Run `tools/check-vaapi-vc1` with `--interlaced` on FATE's
SA10143.vc1 and ilaced_twomv.vc1. Require 60 successful NVDEC
submissions for the 30 field pairs in SA10143 and 19 submissions
for the seven frame pictures and six field pairs in ilaced_twomv.
Require one VIC readback per displayed picture and byte-exact
visible NV12 against native software for both complete clips.
The direct SA10143 probe must also match those 30 pictures after
drain. Verify both field jobs return zero firmware errors and
check kernel logs.

Run `tools/check-vaapi-vc1-range` for luma-only, chroma-only and
combined maps. Include the wider SA10091 and both interlaced
fixtures. The fixture generator changes only entry-point mapping
flags. Apply the SMPTE 421M integer transform to native software
decodes of the original clips for the exact NV12 oracle. Verify
one VIC readback per display frame and two NVDEC jobs per paired
field. The chroma-only fixture must retain exact unscaled luma
through all inter-predicted pictures.

Run `tools/check-vaapi-vc1-bi` for the verified disposable
intra pictures. The fixture generator reuses intra data to
produce one progressive Advanced BI, one WMV3 Main BI
and three field-pair variants. Require exact native software
for Advanced, exact NVIDIA OMX for Main, and no extra output
or loss of presentation order. The host transport test must
reject supplying the decoded BI picture as a later P anchor.

Use `tools/check-vaapi-hevc-transitions` for independent HEVC
slices and sequence transitions. Encode four closed twelve-frame
GOPs for each of Main and Main10. Use 24 Hz `testsrc2` and
x265 parameters `keyint=12:min-keyint=12:scenecut=0:open-gop=0:
bframes=2:b-adapt=0:ref=3:slices=2:repeat-headers=1:qp=4:sao=0:
deblock=0:amp=0:tskip=0:weightb=0`. Set visible geometry,
range and matrix to 320×240 limited SMPTE 170M, 854×480 full
BT.709, 854×480 limited BT.709, and 320×240 full SMPTE 170M.
Preserve each elemental GOP and concatenate them in that order.
Require two VA slices per picture, four contexts, and exactly
48 NVDEC and VIC jobs for each stream. Compare the downloaded
frames' plane checksums, timestamps, visible geometry, pixel
type and range/matrix with four separate native software
decodes. Take checksums before downstream color conversion.

Run `tools/check-vaapi-hevc-open-gop` with 320×240 Main and
Main10 Matroska fixtures. Encode 72 frames of 24 Hz `testsrc2`
with x265 arguments `keyint=12:min-keyint=12:scenecut=0:
open-gop=1:bframes=2:b-adapt=0:ref=3:repeat-headers=1:
qp=4:sao=0:deblock=0:amp=0:tskip=0:weightb=0`.
Require an initial IDR, CRA pictures and RASL pictures in the
continuous trace. Accurate seeks at 0.667 and 1.625 seconds
must start from a CRA, omit its undecodable leading pictures,
and leave 56 and 33 output pictures per depth. Verify byte-exact
frame hashes and timestamps against the same native software
seeks and distinguish decoded seek preroll from displayed frames.

Run `tools/check-vaapi-hevc-tiles` with Kvazaar 2.3.2 Main and
Main10 fixtures at 832×512 and 24 Hz. Build the Main10 encoder
with `KVZ_BIT_DEPTH=10`. Encode twelve pictures from `testsrc2`
with `--preset fast --gop 0 --period 12 --ref 2 --qp 14
--no-open-gop --no-tmvp --no-wpp --no-info --hash none`.
Try `--tiles 3x2` with the default slice layout and with
`--slices tiles`, then use `--tiles-width-split 256,576
--tiles-height-split 128,320 --slices tiles` for nonuniform
tiles. Name the streams `DEPTH-single.hevc`,
`DEPTH-tile-slices.hevc` and `DEPTH-nonuniform.hevc`.
Repeat Main10 nonuniform with `--period 0` and 36 pictures as
`10-wrap.hevc`. Require one initial IDR, a four-bit POC-LSB
field, and VA POC reaching 32. Verify exact software frame
hashes, coded slice counts, and every firmware tile-table entry.

Run `tools/check-vaapi-hevc-tiles --wavefront` with the
same 832×512 Kvazaar input format and encoder settings. Enable
`--wpp` with no tiles. For each bit depth, generate the ordinary
single-slice control and a fixture using `--slices wpp`.
Name them `DEPTH-independent.hevc` and `DEPTH-dependent.hevc`.
Require twelve exact frame hashes, seven dependent segments
per picture in the dependent fixtures, and one NVDEC and
VIC submission per picture. Check the firmware wavefront and
dependent-segment settings.

Use `tools/check-vaapi-hevc-base-view` with the two-layer 1280×720
MV-HEVC Annex B fixture. Keep the views distinct in the native
software oracle. Require the base view to reach a blocked gather,
then decode 12 pictures through NVDEC and VIC with exact visible
pixels. The fixture exercises two PPS extra header bits. The
guarded dependent-view request must fail before a hardware gather.
Use the [firmware ABI audit](references.md#mv-hevc-firmware-layout-and-apple-software-oracle)
to compare the installed firmware's picture setup with the published
multiview fields. A dependent-view hardware test must bind the
matching base-layer reference and match the independent dependent-eye
software output. Standard VA-API client support also requires a
documented multiview picture and reference interface. Start with the
[one-access-unit Apple fixture](references.md#mv-hevc-layer-and-slice-reference-oracle).
It has one base IDR and one dependent P picture with only the base
picture in L0. Preserve separate layer identities despite their
equal POC. Run `tegra-nvdec-hevc-idr --inspect-apple-mvhevc FIRST_AU`
to check both slice headers without opening the render node. Confirm
the dependent CRA P slice has one L0 entry, no temporal references
and the expected temporal-header span. Confirm both software frame
digests and use the submit guard for preparation checks until the
target firmware's multiview record and slot bindings are established.

In the host transport test, require the candidate's initial pair to
preflight both inputs, then submit the base and dependent pictures in
that order. Verify the public v2 words and the temporal reference
count. Match both dependent reference planes to the previously
committed base backing with read-only channel permissions. Verify a
different writable destination for the dependent picture. Reject a
second enhancement slice that changes the active list before either
submit. Verify pair publication on success and mapping lifetime after
a confirmed dependent error or an unresolved wait.

For the Apple sample, prepare the actual pair with
`tools/prepare-apple-mvhevc-transport-fixture.py` using both VA
traces and the blocked base DRM capture. Run
`tegra-nvdec-faults-test --apple-mvhevc FIXTURE_DIR` under the
submission guard. Require the base setup to match the complete
guarded record outside the v2 word. Verify both slice payloads,
the full scaling lists, tile records and bounded plane bindings
before running it through the firmware.

Run `tegra-nvdec-hevc-idr --run-apple-mvhevc base DRM_NODE FIXTURE_DIR REFERENCES_DIR`
to compare the ordinary IDR with its CPU P010 reference. Then use
`pair` with the same paths. After the multiview base matches every
byte, the probe submits the dependent picture. Require both exact
eye references, two NVDEC and two VIC completions, and a replay
without observer diagnostic waits. This qualifies the initial
access unit. Use `sequence` to test the first two Apple access units
in coded order, POC zero then POC four. Require four exact P010 frames
and four NVDEC and VIC completions. The
[temporal experiment](references.md#first-apple-mv-hevc-temporal-access-unit)
isolated a reference-count error on the dependent B picture. The
[corrected replay](references.md#mv-hevc-mixed-reference-count-on-xavier)
matches both eyes at both POCs. A longer sequence test must verify
reference retirement and both output timelines.

Use `tools/check-apple-mvhevc-sequence.py` to prepare the complete
124-access-unit Apple fixture from length-prefixed MOV packets and
its per-eye CPU framehash manifests. Feed the verified picture plan
to `tegra-nvdec-hevc-multiview`. Require every coded P010 picture to
match by layer and PTS before the verifier allows another submission.
Check both edited presentation sequences against the original
122-frame software reports. The concurrent run must match both
isolated sequences and show overlapping NVDEC submissions.

Build the opt-in extension with `TEGRA_EXPERIMENTAL_MV_HEVC=ON`.
Use `tegra-va-hevc-multiview-client` with the same sequence verifier.
Require lookup through `vaGetLibFunc`, normal VA image readback for
both eyes, and the same per-eye checksums and PTS. With the option
disabled, require the client to exit before submitting a picture.
Both builds must also pass ordinary HEVC through an unmodified
VA client.

Use [`make-go-vod-mvhevc-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-mvhevc-fixture) to repeat the
twelve-picture two-layer MP4 and add stereo AAC. Require 336
coded pictures in each layer. Verify the default stock FFmpeg
VA-API output against the independent base view, with the
explicit software view selections as controls. Run the stock
Go-VOD entrypoint for five independently decodable HLS seek
segments and a 336-frame progressive MP4. Require one base
view per output picture and NVDEC, VIC and NVENC activity.
This gate concerns 2D transcoding of a two-layer input.

For the unmodified Apple spatial video sample, compare the
stock VA-API output against software over all 122 presented
Main10 pictures. Run the Go-VOD progressive gate with
`--expect-progressive-frames 122`. For HLS, use
`--hls-segment INDEX FRAMES` to check indices zero, one
and two for 60, 60 and two pictures. Start with index zero
for one client and index two for another. Check the combined
presentation timestamps at 30000/1001 fps and require GPU
decode, scaling and encode. Confirm the fixed-GOP worker
uses 60 pictures on two-second segments. This qualifies
monoscopic delivery when a source has Apple spatial metadata.
For a two-eye software oracle, run
`tools/prepare-mvhevc-software-fixture.py SOURCE OUTPUT` on a copy
of the Apple sample. Stock FFmpeg must decode 122 frames per eye,
with identical timing and distinct frame hashes. The base-eye
hashes must match software decoding of the untouched sample.
Keep the original compressed media bytes and timing intact.

Use [`make-go-vod-vfr-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-vfr-fixture) for variable-frame-rate
HLS seeks with a first frame at 187/30 s after a six-second
restart. Request `--timestamp-keyframes --verify-hls-timestamps`
and pass the expected segment indices and counts from
`source-segments.tsv`. Request all seven indices in order for
one client. Request index four first for a separate client.
Each output segment must contain the exact source presentation
timestamps in its two-second interval. The current cold-seek
control reproduces a failed timestamp comparison for index four.

To qualify the FFmpeg HLS timing-origin prototype, apply
`tools/patches/ffmpeg-hls-time-origin.patch` to FFmpeg 9.0.2
and run `tools/check-ffmpeg-hls-time-origin` against a matched
unpatched binary. Use the VFR fixture above. Verify the
unset option preserves the control and that explicit origins
produce the source timeline from zero and after a cold seek,
with audio and with video alone. Supply matching absolute
encoder keyframes. Decode each generated segment in the
unmodified stock Jellyfin image. This tests the muxer option
independently of Go-VOD integration.

For the opt-in Go-VOD integration, also apply
`tools/patches/ffmpeg-keyframe-presentation-time.patch`
and start Go-VOD with `GO_VOD_HLS_SOURCE_TIME=true`.
Request timestamp keyframes through the HLS test harness.
Verify both the zero-start VFR fixture and a stream-copy
remux with a nonzero origin. To create the second fixture,
remux the synthetic input with `-c copy -output_ts_offset 3.2`
and read its format start time with FFprobe. Pass that
timestamp as `--hls-source-start` for exact comparisons.
Start from zero and with a cold request for segment four.
Use the stock image again to check the default and fixed-GOP
paths. The fixed-GOP test should also set the opt-in flag
to verify that the experimental arguments remain scoped to
timestamp-keyframe HLS.

Use `tools/check-nvjpg-decode` with the SDK decoder captures and
extended JPEG fixtures. It verifies 4:2:0, horizontal and vertical
4:2:2, 4:4:4, grayscale, restart markers on a cropped picture, and
table reuse in a two-picture sequence. Native planes may differ from
software JPEG IDCT by at most one code value on these fixtures.
Require one completed NVJPG job per coded picture and reject
unqualified MCU layouts before submission. Run
`tools/check-vaapi-jpeg-decode` to validate stock FFmpeg negotiation
and readback for the six fixtures, a mixed-header MJPEG stream,
and a libva client that queues the second image without any table
buffers. VA and direct NVJPG outputs must agree byte for byte after
repacking 4:2:0 as NV12.

Run `tools/check-vaapi-jpeg-video-concurrency` in the stock
Go-VOD image with the qualified driver and synthetic AVC input.
It generates a baseline MJPEG sequence and compares four concurrent
NVJPG and AVC transcodes with isolated references. Require exact
frame hashes and dimensions for each output, separate NVJPG encode
and decode submission counts, and successful submissions from both
workers in their common time window. Capture FFmpeg elapsed times
and distinguish engine submission intervals from media delivery.

For JPEG readback performance, alternate the candidate and
control images on the same baseline MJPEG sequence. Use stock
FFmpeg with one decode thread, hardware MJPEG decode, NV12
`hwdownload`, and `-benchmark -f framehash`. Check every frame
hash and compare elapsed CPU and wall times for several pairs.
Repeat the byte comparison on grayscale, both 4:2:2 orientations,
4:4:4, minimum-size, cropped near-limit and maximum-size JPEG.
If diagnosing the allocation path, sample the NvMap flags in a
separate traced run so tracing does not enter the timing results.

For terminal JPEG byte stuffing, verify that the generated sequence
includes an entropy scan ending in `FF 00` immediately before EOI.
Capture the NVJPG report to confirm that the hardware's byte count
omits only the final stuffing byte and both error words are zero.
Compare the decoded pixels of those pictures directly against a
native software oracle within the existing one-code-value IDCT
tolerance.

Use `tools/generate-jpeg-boundary-fixtures` and
`tools/check-vaapi-jpeg-boundary` for minimum-size, MCU-cropped
and maximum-size quality-90 baseline 4:2:0 roundtrips, plus the
other four decode layouts at 4096×4096. Require one NVJPG job for
each encode or decode, correct visible dimensions and at most
one sample value of difference from native software IDCT on
every plane.

For four-component JPEG client fallback, apply
`tools/patches/ffmpeg-mjpeg-four-components.patch` to FFmpeg 9.0.2.
Run `tools/check-ffmpeg-mjpeg-four-components` with matched stock
and patched binaries and 320×240 CMYK, YCCK, progressive and
baseline inputs. Require exact software pixels for both four-component
fixtures with VA requested, no attempted hardware submission for
those frames, and one NVJPG job for an isolated baseline image. In
the mixed stream, require both baseline images to use NVJPG and both
four-component images to match explicit software decode.

Use `tools/check-nvdec-hevc-444` with the SDK HEVC encode captures
to verify 8-bit and 10-bit 4:4:4 native decode of eight-picture
I/P sequences at 320×240 and 854×480. Require byte-exact NV24
and P410 readback, active low bits in every P410 component, and
eight NVDEC and VIC completions per fixture. Then run
`tools/check-vaapi-hevc-444` to check the Main 4:4:4 and Main
4:4:4 10 profiles through stock FFmpeg. The gate compares all
32 VA pictures with the verified native NV24 and P410 samples,
accounting for planar 444P and packed Y410 readback.

Run `tools/check-vaapi-vp9-config.py` against the default build and
the VP9-disabled build, then
`tools/check-vaapi-vp9` on isolated complete-frame IVF fixtures
using stock FFmpeg. The revised alternate-reference stream has 52
coded jobs and 50 presentations at each depth. Its repeated-reference
presentations must match software while adding zero NVDEC jobs.
Generate the fixed-size VP9 matrix with `tools/generate-vp9-geometry-fixtures`
and run `tools/check-vaapi-vp9-geometry` on Xavier. The matrix covers
8-, 10-, and 12-bit readback through 3840×2160, even sizes near
allocation boundaries, and tile grids up to eight columns and four
rows. Pass `--8k` to the generator for the separate 7680×4320
matrix at all three depths with sixteen tile columns. Use
`--8k-detail` for a Profile 0 clip whose first compressed frame
exceeds both former software buffer limits.
Require six correctly timed, SHA-256-matching frames and six
NVDEC and VIC submits for each input. Confirm both tile dimensions in
the VA trace. Compare the firmware pitches, chroma offsets, scratch
offsets and tile shape records with matching NVIDIA captures.

Run the segmented and intra-only cases after direct transport
qualification. On controlled captures with `TEGRA_DRM_BUFFERS=1` and
`TEGRA_DRM_VP9_SEGMENTS=1`, confirm the read and write segment backings
and offsets, and record each region before and after the diagnostic
fence. An overlapping region is reported as unavailable. Follow each temporal update with map
reuse and check the read binding and bytes against the last committed
write. Keep compressed-header-only VA inputs, resolution changes,
incompatible slot generations, and failed dependencies in the broader
acceptance matrix.

The VP8 offline gate checks 1, 2, 4 and 8 token partitions,
segmentation, hidden alternate references and malformed partition
framing. It compares quantizer, visibility and refresh flags with
independent libvpx controls and verifies the candidate setup bytes.
The direct transport test checks exact gather bindings, opaque
state persistence and reference recovery through fake DRM. After
NVDEC recovery, run the known-good decode control and capture the
same vendor streams on Xavier, including probability and history
data. Use `tools/check-nvdec-vp8` to compare direct NV12 output
with the retained I420 software reference and count actual
NVDEC and VIC jobs before enabling the VA profile by default.
The experimental VA profile builds with
`-DTEGRA_EXPERIMENTAL_VP8=ON`. Use `tools/check-vaapi-vp8`
in dry mode to verify stock FFmpeg's prefix-free input with
transmission blocked. Live mode must pass exact pixels and
engine counts after the direct decoder qualifies.

Use `tools/generate-vp8-geometry-fixtures` and
`tools/check-vaapi-vp8-geometry` to exercise 48×16 through
4096×4096, including DCI 4K and even dimensions that require
macroblock padding. Cover one, two, four and eight token
partitions. For each clip, require six successful NVDEC and VIC
jobs and byte-exact software readback after the blocked-submit
control. Verify matching firmware dimensions, history span,
partition lengths and pitches against the NVIDIA captures.
Run the generator with `--versions` for the four VP8 bitstream
versions exposed under the single VA profile. The same board gate
must verify each packet's version and match all six software
pictures, including five inter pictures, for each version.

Generate keyframe-aligned VP8 and VP9 resize fixtures with
`tools/generate-vpx-resize-fixtures`. Run `tools/check-vaapi-vpx-resize`
on a clean kernel log with VP8, VP9 and P012 enabled. The gate requires three VA contexts and exactly 36 successful
VA pictures, NVDEC submits and VIC submits per stream. Compare visible
luma and chroma checksums, resolution and presentation order with
software decoding of the three source segments. Stock FFmpeg 9.0.2
passes VP9 Profile 0 and Profile 2 at 8, 10 and 12 bits. VP8 passes
with `tools/patches/ffmpeg-vp8-resize.patch` applied to the hardware
client. Run the software oracle with the unmodified FFmpeg binary. Repeat the patched VP8 gate with
decoder thread requests of 1, 2, 4 and 0 for automatic. Record
thread participation from the libva trace, in addition to the
three contexts and exact frame comparison.
Repeat VP8 with one picture at each size using
`--frames-per-part 1` in the generator and a final frame-count
argument of `1` in the checker. Use the same four decoder-thread
settings. Require one new VA context per coded size transition and
exact software pixel and timestamp agreement. Use a fixed-size clip
with four threads to verify reuse of one VA context.
Also request VA through unmodified FFmpeg with the default driver.
Require all 36 resized frames to use software with the same plane
checksums and no submitted Tegra jobs. With VP8 forced on, record
the unmodified client's context handling at the first resize.
For VP9 changes that retain active references at another resolution,
build `tools/generate-vp9-inter-resize.c` with libvpx and feed its IVF
output to `tools/check-vaapi-vp9-inter-resize`. It requires an initial
keyframe followed by 23 inter pictures, two size changes, three VA
contexts, 24 NVDEC submits, 24 VIC submits and exact software bytes
and timestamps. Generate separate 8-, 10- and 12-bit fixtures and
pass the depth to the gate. All three depths qualify 1280×720 to
854×480 and back. Add the generator's `uhd` argument to exercise
3840×2160 to 1920×1080 and back. Verify 24 byte-exact frames at
every depth through the native decoder and the VA client. The 8-bit
VA cases pass with and without ROI. At 10 and 12 bits, repeat the
stock FFmpeg gate with the observer's `TEGRA_DRM_FAIL_FIRST_GEM=1`
setting. Require exactly one injected ENOMEM per FFmpeg decode,
successful PRIME imports and DMA-buf CPU synchronization in the
syscall trace, the same image hashes and timestamps, and no engine
fault. Repeat under ordinary CMA pressure to verify that a real
GEM allocation failure also reaches the fallback.

Use the generator's `grow` argument to start at 1920×1080, grow
at an inter picture to 3840×2160, and return to 1920×1080.
Use all three depths and the 8-bit temporal segmentation variant.
The resize gate compares all 24 picture hashes and timestamps with
software. For the segmented run, verify zeroed input maps on both
transitions and the correct larger map after growth. Confirm the
first 4K submission retains 1920-sample reference pitches and sets
a 3840-sample output pitch. Repeat with the generator's `roi` argument and
the gate's matching `roi` argument at each depth. This variant uses
temporal segmentation on both resize pictures. Require the input map
to be zero on those pictures and the next picture to bind the
completed update. The gate checks both map contents after the fence
and all visible samples and timestamps.

For fragmented VP9 submissions, build FFmpeg 9.0.2 with
`tools/patches/ffmpeg-test-vp9-va-fragments.patch`. The test client
splits a picture within the uncompressed header and again before its
last tile bytes. Run the same resize gate with the patched FFmpeg and
`roi-fragments` at all three depths. The gate verifies the ordered
buffer pairs as well as the completed pictures, pixel output and
segmentation maps. The host tests exercise incomplete, out-of-order
and oversized frame assembly.

For MPEG-2, start with `tools/capture-mpeg2-decode`. Run
`tegra-mpeg2-setup` on both progressive elementary streams, then use
`tools/check-mpeg2-reference.py` to require exact setup, logical coded
stream, and slice offsets for every fenced I/P/B picture. Exercise both
default and custom matrices. The direct and VA gates must check open-GOP
references, reordered display, extent, pixel tolerance and real engine
counts. Qualify interlaced frame and separate field pictures independently.

Use the default build for the MPEG-2 frame picture gate.
Check the default and an explicitly disabled module with
`tools/check-vaapi-vp9-config.py --codec mpeg2`. Run
`tools/check-vaapi-mpeg2` with the vendor capture directory in dry and
live modes. Dry mode requires a blocked gather for progressive and
interlaced frame pictures. Live mode requires twelve successful VA
callbacks, NVDEC jobs and VIC readbacks per fixture. Compare progressive
fixtures with the qualified vendor output and interlaced frame fixtures
with independent software in display order.
Use the optional visible size argument on the additional geometry
captures. Exercise interlaced frame pictures with both field orders.
Compare encoded bytes and mapping extents with the vendor trace and
validate pixels against independent software. The geometry
gate allows a peak error of six samples and a worst per-frame plane
mean absolute error of 0.05. Confirm an intra-started size transition
reallocates scratch and preserves display order.

For separately coded fields, generate both field orders with
`tools/make-mpeg2-field-fixtures` and the MPEG Software Simulation Group
reference encoder. Require alternating picture structures 1 and 2 in
the correct order. Run `tegra-mpeg2-setup --decode DRM_NODE INPUT.m2v`
and `tools/check-mpeg2-pixels.py --field-pictures` for independent NV12
comparisons. Each 12-frame fixture requires 24 fenced NVDEC jobs and 12
VIC readbacks in display order. Exercise I/P, P/P and B/B pairs, and
reject an incomplete pair or a duplicate parity. The direct gate bounds
peak error at six code values and per-frame mean at 0.075 per plane for
separate fields. Run the guarded and live VA gates with
`tools/check-vaapi-mpeg2 --field-pictures` as the final argument. Each
fixture must have 24 successful EndPicture callbacks, 24 NVDEC jobs and
12 VIC readbacks, and match the direct output byte for byte. The host
worker test covers destination ownership after one field, publication
after two fields, a failed second submission, parity rejection and
cleanup on context destruction. It also queues a VPP read of a completed
surface before the next field pair. The first field must reserve the
surface, and the earlier read must still finish before the second field
is submitted. New reads must see the incomplete pair. The previous
driver fails the earlier read in this sequence. On Xavier, both MPEG-2
field orders and all four H.264 PAFF fixtures reproduce the prior
qualified NV12 output and match the expected engine submission counts.
Logs and hashes are in `field-order-20261206/final` in the acceptance
evidence directory.

Use `tools/capture-mpeg2-decode --mpeg1` with the capture script's
required paths for the vendor MPEG-1 fixture. The direct probe uses
`tegra-mpeg2-setup --mpeg1 --decode DRM_NODE INPUT.m1v`. Check the
guarded command's codec selector, run the native frame and motion
controls, and compare the live setup records with
`tools/check-mpeg2-reference.py --mpeg1`. Use the software pixel gate
to qualify display order and decode fidelity. The stock FFmpeg VA
case remains in the software fallback gate.

For MPEG-4 Part 2, capture with the `--mpeg4` mode of
`tools/capture-mpeg2-decode`. Keep the layer header in the elementary
input passed to `tegra-mpeg4-setup`. Use
`tools/check-mpeg2-reference.py --mpeg4` to compare the setup and VOP
bytes with each fenced vendor record. The direct probe is
`tegra-mpeg4-setup --decode DRM_NODE INPUT.m4v`. Use its `--first`
option with the submit guard to check the first set of bindings.
Check actual output in display order, one decode and readback job per
picture, and B-VOP prediction across an open GOP. Retain separate
checks for input features outside the two progressive qualification
fixtures. Check both default profiles and the explicitly disabled
configuration with `tools/check-vaapi-vp9-config.py --codec mpeg4`. Run
`tools/check-vaapi-mpeg4` in dry and live modes. Require the
native VOP header reconstruction to preserve the macroblock bits
and the firmware setup to match the direct path. Check B-picture
output across a whole-second timestamp boundary.

For MPEG-4 geometry coverage, pass a size after `--mpeg4` to
`tools/capture-mpeg2-decode` and run `tools/check-vaapi-mpeg4` in
`dry` and `software` modes at 160×120, 322×242, 854×480 and
1920×1080. Require the visible extent and twelve output pictures
through both Simple and Advanced Simple, one successful VA decode
and VIC readback per picture, a peak pixel error of at most six
code values, and worst frame-plane mean error of at most 0.25
against native software. Keep the original exact 320×240 vendor
comparison as a regression.

For packetized progressive MPEG-4 Part 2, generate twelve
pictures at 6 fps with `testsrc2`, geometry 320×240 or 854×480,
`-c:v mpeg4 -threads:v 1 -g 6 -q:v 4 -ps 600`. Use
`-bf 0 -mpeg_quant 0 -profile:v 0` for Simple and
`-bf 2 -mpeg_quant 1 -profile:v 15` for Advanced Simple,
then repeat Advanced Simple with `-flags +qpel`. Extract the
elementary stream using `-c:v copy -bsf:v dump_extra=freq=keyframe
-f m4v`. Run the standard submit guard and live VA path. Use
`tegra-mpeg4-setup` to generate the independent firmware replay
and `tools/check-mpeg2-reference.py --mpeg4 --mpeg4-resync`
to check setup, coded bytes after the synthesized VOP header,
and packet macroblock addresses. Require exact equality against
the direct NVDEC readback and check native software pixels with
`tools/check-mpeg2-pixels.py --mpeg4`.


For video-packet header extensions, pass the same six progressive
elementary streams to `tools/make-mpeg4-hec-fixture.py` with
`--time-bits 3` for their 6 fps VOL and the matching
`--size 320x240` or `--size 854x480`. Decode both versions under
native FFmpeg with explicit `-f m4v`, `-xerror` and
`-err_detect explode`. Require identical software frame digests
and timestamps before running the VA decode. Require identical
NV12 output from both VA inputs and the archived direct NVDEC
reference, with one NVDEC and one VIC job per picture.

For interlaced MPEG-4 Advanced Simple, generate genuinely
time-separated fields with 48 Hz `testsrc2`,
`tinterlace=interleave_top` or `interleave_bottom`, and
`-c:v mpeg4 -flags +ildct+ilme -g 6 -q:v 3 -profile:v 15
-mpeg_quant 1`. Use alternate scan on bottom-first clips.
Test I/P with `-bf 0` at 320×240 and 720×486, and I/P/B
with `-bf 2` at 320×240 and 854×480. Repeat 320×240 top-first
I/P/B at 48000/1001 input to obtain 24000/1001 coded frames.
Generate twelve coded frames per clip and extract a VOL-bearing
elementary stream with `dump_extra=freq=keyframe`.

Run `tools/check-vaapi-mpeg4-interlace`. Require complete
direct and VA output, one NVDEC and VIC job per picture, exact
direct/VA agreement and correct display order. For the B clips,
run the vendor with `TEGRA_DRM_MPEG4_RECON=1`. Use
`tools/extract-mpeg4-field-reference.py` with the individually
captured planes and coded-order PTS. For the 854×480 bottom-first
sample, use PTS for the first eleven coded packets, after
checking the omitted packet against the coded-stream trace.
Require exact raw reconstruction agreement for those eleven
and check the omitted picture against native software.

Capture the 1280×720 Main12 and Profile 2 12-bit references with
`tools/capture-p012-decode` and the pinned P012-capable vendor build.
Verify native first commands under the submit guard, then compare
the direct and VA readbacks against the independent P012 bytes.
Run `tools/check-vaapi-p012` on the default build. Verify that the disabled build rejects
Main12 and that VP9 Profile 2 retains P010 in both builds.
When P012 is explicitly disabled, test application software retry for
12-bit Profile 2, since stock FFmpeg may still select VA for that
profile. Confirm
that sample bits below P010 precision survive and that the four
padding bits remain zero. Repeat the existing 8-bit and 10-bit
fixtures as a functional regression.

Generate the Main12 1080p regression fixtures with
`tools/generate-hevc-uhd-fixtures FFMPEG DIRECTORY --main12`. Run
`tools/check-vaapi-hevc-main12-boundary` for 1920×1080 coded and
visible, 1920×1088 coded and visible, and 1920×1088 coded with a
conformance crop to 1920×1080. Each fixture has two closed GOPs
and six B pictures. Require exact visible P012 output against
native software, 12 successful VA pictures, 12 NVDEC and 12 VIC
jobs, both sample bits below P010 precision on every plane in
every frame, and zero padding bits. The independently guarded
context check covers rejection above the advertised coded bounds.

Generate the 4K and 8K Main12 fixtures with
`tools/generate-hevc-uhd-fixtures FFMPEG DIRECTORY --main12-8k`.
Run `tools/check-vaapi-hevc-main12-8k` at 3840×2160 and 7680×4352
coded, including the latter with a conformance crop to 7680×4320.
The guarded pass verifies 12-bit 4:2:0 setup, pitch and both plane
mappings for each reference slot before allowing live work.
Each live fixture requires six NVDEC and six VIC jobs and exact P012
frame hashes and timestamps against software. The first software
frame must exercise both bits below P010 precision on every plane.
The installed-driver gate verifies the Main12 profile extent and
rejection at dimensions above the reported bounds.

Use `tools/check-vaapi-decode-fallback DRIVER_DIR FFMPEG FFPROBE OBSERVER OUTPUT`
to test unadvertised profiles without submitting engine work. The basic gate generates MPEG-1 and AV1 fixtures, verifies the loaded
module and codec selection, and compares
frame hashes and timestamps with explicit software decode. FFmpeg selects software
directly for MPEG-1 on the pinned build. For AV1, require the VA request to fail
before output and verify an explicit dav1d retry against libaom. This gate covers
the client's software decode behavior.

Generate the extended matrix with
`tools/make-vaapi-profile-fallback-fixtures` using a build with
x265, libvpx VP9 and libaom AV1. Pass the fixture directory and a
VA-enabled HEVC FFmpeg binary as the optional sixth and seventh
arguments to `tools/check-vaapi-decode-fallback`. Run on the
driver with P012 and the other decode options enabled. Require
HEVC 4:2:2 at 8/10/12 bits, HEVC 4:4:4 at 12 bits, and VP9
Profile 1/3 at the tested 4:2:2 and 4:4:4 depths to keep their
software pixel type, timestamps and frame hashes without an
engine submission. Verify the unavailable libva profiles with
`vaQueryConfigProfiles`, `vaGetConfigAttributes` and `vaCreateConfig`.
Verify explicit AV1 software retry against native libaom output.

For the HEVC Main 4:2:2 10 playback fixture, run the loopback
`tools/check-go-vod-vaapi.py --expect-software-decode` gate on
both HLS and progressive MP4. Require all requested HLS
segments and the 336-picture progressive file to decode with
stereo AAC. Each rendition must submit zero NVDEC jobs and
use both VIC scaling and NVENC encoding.

## HEVC decode through 8K

Generate Main and Main10 fixtures with `tools/generate-hevc-uhd-fixtures`.
Compare the guarded VA setup with a vendor trace using
`tools/check-hevc-scratch-trace.py` before enabling submissions.
Run `tools/check-vaapi-hevc` with `--hash-only` for 2560×1440,
cropped 3834×2150, and 3840×2160. Require 12 software-matching
frames per profile and size, including reordered B pictures.
Exercise both scratch layouts around the 2,228,224-sample
aligned-area boundary. Run a 4K stream from NVENC at each depth
and an independent 4K tiled stream with six slices per picture.
Count NVDEC and VIC jobs separately and compare visible pixel
hashes in display order.

Generate 8K fixtures with the `--8k` mode of the same generator.
Use the extended clips for vendor capture. Match the guarded
firmware offsets and pitches for Main and Main10, then compare
12 direct decode and readback pictures with software at
7680×4320 and 7674×4310. Use the exact-length clips from
`direct/` so decoder lookahead cannot introduce extra submissions.
Run `tools/check-vaapi-hevc-8k-transitions` to compare 18 pictures
per bit depth in display order across a 4K to 8K to 4K cycle.
Require three VA contexts and one NVDEC job and VIC readback
per output picture.
Pass the Main12 fixture directory in both fixture arguments and add
`--main12` to repeat the cycle with native P012 readback.

Use `tools/check-vaapi-vpp-8k` with the Main, Main10, Main12 and
VP9 geometry fixtures to check VPP input in NV12, P010 and P012.
Compare six direct tiled-decoder outputs per case against software
decode followed by a linear upload to VIC. Require matching frame
hashes, timestamps, and a single VIC job per result. Check the
visible source rectangle and coded extent in the VIC setup for
all jobs. Complete a 480p H.264 transcode from 8K video with one
NVDEC, two VIC, and one NVENC job per decoded output picture.

For the cacheable staging gate, run the same 8K hash-only decode
with the previous and candidate drivers. Enable `TEGRA_DRM_NVMAP`
on the observer to verify the IOVMM cacheable allocation succeeds.
Require identical frame hashes. Recheck cropped 8K, the 4K to 8K
to 4K cycle and the mixed NV12/P010 readback test on one display.
The size cycle should allocate once for 4K and once for 8K.

## HEVC weighted B-picture decode

Generate fixtures with `tools/generate-hevc-weighted-b-fixtures` for
Main, Main10, Main12, Main 4:4:4 and Main 4:4:4 10, plus Main10
with weighted P and B slices in the same stream. The bitstream
headers must show active luma and chroma weights in B slices.
Run `tools/check-vaapi-hevc-weighted-b` against the staged driver.
The guarded pass checks the two PPS weighting bits with engine
submissions blocked. The live pass requires 24 NVDEC jobs and
24 VIC readbacks per fixture, exact frame hashes and timestamps in
display order against native software, and no new media faults.

## HEVC reference-list modification

Generate a 24-picture Main fixture with libx265 using the parameters
below. Repeat with `wpp=1:slices=2` for the two-slice case.

```sh
ffmpeg -f lavfi -i testsrc2=size=320x256:rate=24 -frames:v 24 \
  -c:v libx265 -pix_fmt yuv420p -preset medium \
  -x265-params 'pools=2:frame-threads=1:ctu=32:wpp=0:weightp=0:weightb=0:temporal-mvp=0:ref=3:open-gop=0:keyint=24:min-keyint=24:scenecut=0:bframes=2:b-adapt=0:b-pyramid=0:repeat-headers=1' \
  -f hevc original.hevc
ffmpeg -v info -i original.hevc -c copy -bsf:v trace_headers -f null - > original.headers 2>&1
tools/reorder-hevc-fixture.py original.hevc original.headers reordered.hevc
```

Run `tools/check-vaapi-hevc-reference-lists` for each input pair.
Require explicit L0 entries in P and B slices and L1 entries in B
slices. In the two-slice case the first slice changes ordering
and the second uses the default lists. Verify the fixture changes
software-decoded pixels and that each stream still matches the
hardware path exactly across all 24 frames. Count NVDEC and VIC
jobs independently.

Download `RPLM_A_qualcomm_4.bit` and `RPLM_B_qualcomm_4.bit` from
the FATE conformance suite and run
`tools/check-vaapi-hevc-sps-reference-sets`. Each stream exercises
11 SPS short-term sets, including all selector indices, and
inline sets predicted from the SPS. The B fixture has three
slices per picture. Require 300 NVDEC jobs, 300 VIC readbacks
and 300 matching display-order frame checksums per stream.
Run the native reference with decoded-picture checksum validation
enabled. Repeat the ordinary inline, weighted-prediction and
single-SPS-set HEVC gates against the same staged build.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

## HEVC long-term reference pictures

Download `LTRPSPS_A_Qualcomm_1.bit` and `RPS_E_qualcomm_5.bit`
from the FATE conformance suite. Run
`tools/check-vaapi-hevc-sps-reference-sets` with `--long-term`
against the staged driver. Require 500 and 300 hardware frames,
respectively, with a decode job and VIC readback for every frame.
Compare display-order hashes and timing with native FFmpeg.
Compare pixel hashes separately with the vendor decoder.
The first stream selects at most one SPS entry per picture
from an eight-entry table. The second stream carries up to 15
slice-defined long-term entries. Run the same gate in its
default mode to verify the short-term RPLM cases.

Use `tools/make-hevc-sps-long-term-fixture.py` with the RPS_E
Annex B input and its FFmpeg `trace_headers` log to move the
inline references into the SPS. Use `--mixed-lists` to also
exercise mixed inline/SPS selection with explicit L0/L1 modifiers.
Verify that both versions match all 30 software frames and
timestamps from the original prefix. Run
`tools/check-vaapi-hevc-sps-reference-sets --multi-sps-long-term`
with the three fixtures named `inline-prefix.bit`,
`sps-multi.bit`, and `sps-mixed-lists.bit`. Check exact hardware
output with one NVDEC job and one VIC readback per picture.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

## HEVC deblocking and PCM

Run `tools/check-vaapi-hevc-sps-reference-sets --deblocking`
with `DBLK_{A,B,C}_SONY_3.bit`, `DBLK_{D,E,F,G}_VIXS_2.bit`
and a 24-picture `main10-signed.bit`. The Sony tests exercise
signed PPS and per-slice offsets, slice chroma QP offsets with
inferred deblocking defaults, and slice-level disable.
The revised VIXS streams exercise PCM and tile boundary filtering
with and without dependent slices. Require exact NV12 or P010
frame hashes and timing, one NVDEC submit and one VIC readback per
picture, and no media faults. Use the revised VIXS streams for
their Main profile declaration.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

Generate the Main10 signed-offset control with x265.

```sh
ffmpeg -f lavfi -i 'testsrc2=size=320x256:rate=24,format=yuv420p10le' \
  -frames:v 24 -c:v libx265 -profile:v main10 -preset medium \
  -x265-params 'pools=2:frame-threads=1:ctu=32:wpp=0:deblock=-4,3:weightp=0:weightb=0:ref=1:open-gop=0:keyint=12:min-keyint=12:scenecut=0:bframes=2:b-adapt=0:b-pyramid=0:repeat-headers=1' \
  -f hevc main10-signed.bit
```

## HEVC small coded pictures

Run `tools/generate-hevc-small-fixtures` with an FFmpeg build
that includes libx265. Add `DBLK_A_MAIN10_VIXS_3.bit` from FATE
to the fixture directory and run
`tools/check-vaapi-hevc-sps-reference-sets` with `--small`.
Require exact native software matches at the 136×104 coded minimum
for Main, Main10, Main12, Main 4:4:4 and Main 4:4:4 10. Also check
134×102 visible P010 output cropped from 136×104 coded dimensions
and the official 176×144 Main10 deblocking stream. Verify
one NVDEC and one VIC job per picture in the hardware runs.
Below-width and below-height software fallback must produce all
12 expected frames with no attempted engine job.

Run `tools/check-installed-va-driver` and verify the advertised
136×104 minimum for the five HEVC VLD pairs. Its guarded context
tests must accept the advertised endpoints and issue no engine jobs.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

## HEVC scaling lists

Run `tools/generate-hevc-scaling-fixtures` with FFmpeg and
libx265, add `SLIST_A_Sony_4.bit` from FATE, and run
`tools/check-vaapi-hevc-sps-reference-sets --scaling`.
SLIST_A tests SPS matrices and PPS replacements. The generated
Main10 stream switches among custom, disabled and default lists.
Use the generated Main12 and both Main 4:4:4 fixtures to cover
native high-bit-depth and full-chroma readback. Require exact
software frame hashes and presentation order, one NVDEC submit
and one VIC readback per picture, and a clear kernel window.
For firmware inspection, enable `TEGRA_DRM_BUFFERS=1` and
`TEGRA_DRM_HEVC_SETUP=1` on a short SLIST_A decode.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

## HEVC Range Extensions

Run `tools/check-vaapi-hevc-sps-reference-sets --rext` with
`QMATRIX_A_RExt_Sony_1.bit` from FATE. Require 20 NVDEC
jobs, 20 VIC readbacks and an exact native 1280×720 planar
4:4:4 frame and timing match with checksum verification
enabled in the software decoder. Compare setup words
`0xdc` and `0xe0` with the NVIDIA trace from the same
stream. Run the scaling-list test group on the same staged
module to verify the default and custom matrices in the
other advertised profiles.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

## HEVC Main 4:4:4 12

Generate the minimum and 1080p fixtures with
`tools/generate-hevc-44412-fixtures`. Copy the archived
`profile-fallback/fixtures/hevc-yuv444p12le.mkv` to Annex B with
FFmpeg's `hevc_mp4toannexb` bitstream filter as
`main44412-profile.bit`. Add `PERSIST_RPARAM_A_RExt_Sony_3.bit`
from FATE. Run `tools/check-vaapi-hevc-sps-reference-sets --main44412`.
Require all 38 frames to match native software in Y412 and
display order, with one NVDEC job per frame. The images exercise
136×104 coded geometry, inter pictures, Rice adaptation, and
1920×1080 visible pictures cropped from 1920×1088.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

Verify the decode-only `VAProfileHEVCMain444_12` entry and its
Y412 attribute with `tools/check-installed-va-driver`. Confirm
that a stock FFmpeg Y412 `hwupload,hwdownload` round trip
preserves every packed byte. Run `tools/check-vaapi-y412-prime`
with the `tests/va_prime_decode_readback.c` preload on both
generated geometries. Require one linear object, layer and
plane with Y412 format. Compare the visible bytes with native
software and re-read a retained descriptor after destruction
of the exporting surface. The harness also verifies alternate
layer flags and rejection of write access for snapshot exports.
Repeat with `--import` to decode into writable linear Y412
objects with padded pitch and a 4096-byte offset. Require exact
visible samples, untouched padding, the original DMA-BUF
identity on re-export, and clean rejection of invalid pitch,
extent, modifier and object index. The final image and retained
FD must remain readable after it leaves the VA context. The separate P412 VideoProc gate covers
conversion to NV12 and P012.

## P412 video processing

Build the SDK reference `tools/nvbuf-vic-444-conversion.c` and
run depth 12 to save `vendor.nv12`. Run depth 12 with the
`p012` argument to save `vendor-precise.p012`. Use
`tools/check-vaapi-p412-vpp` with those files and the 12-picture
Main 4:4:4 12 stream. Require the full output buffers to match
NVIDIA, including low P012 sample bits. The guarded trace must
select VIC input 93 and output 68 or 99. Require 12 matching
scaled frames from tiled decoder output, image upload, and
imported Y412 backing for each output format.

Generate a 14-second Main 4:4:4 12 fixture with stereo AAC using
`tools/make-go-vod-hevc444-fixtures --main44412`. Run the isolated
[`check-go-vod-vaapi.py`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/check-go-vod-vaapi.py) gate with `--expect-width 854`
against the staged driver. Require exact frame counts across HLS
seek and end-of-file requests and the complete progressive MP4,
with all three media engines. Repeat for `--kind mp4
--concurrent-progressive` and require overlapping hardware
submissions, identical frame hashes, and unchanged initial AVC
configuration.

## HEVC 4:4:4 through 4K

Generate the six 4K fixtures with `tools/generate-hevc-uhd-444-fixtures`.
Run `tools/check-vaapi-hevc-sps-reference-sets --uhd444` and
`tools/check-installed-va-driver` on the staged module. The
guard verifies all 17 luma and chroma bindings at the coded
extent. Require exact NVDEC output for eight I/P/B pictures
in each combination of 8-, 10- and 12-bit depth and 2160- or
2176-line visible height. Verify a 3840×2176 coded context
limit for each 4:4:4 decode profile and a P412 VIC conversion
of the cropped 4K fixture to 1080p P012.

## Encode inventory

| Family | Coverage required |
|---|---|
| H.264 | Baseline/Main/High for combinations exposed. Verify IDR cadence, forced IDR on the intended frame, SPS/PPS and signaled profile and level, P/B-frame and reference limits, rate-control modes, boundaries of accepted size and odd-size padding. Test full-range input and limited-range output samples. |
| HEVC | Main and Main10, including P010 luma step fixture with decoder-side precision checks. Test 4:4:4 and 12-bit cases individually and record rejection or qualified support. |
| VP8/VP9 and JPEG | Exercise each availability claim from the board inventory, with an explicit VP9 encode test and confirmed engine class for JPEG. For JPEG cover chroma and quality controls and verify frame-to-frame table behavior for MJPEG output where available. |
| AV1 and remaining formats | Verify capability response and application fallback on unsupported combinations. Do not infer encode support from working decode. |

Run `tools/check-vaapi-vp9-config.py --codec unsupported-encode`
under the submit guard. Check profile, entrypoint and render-target
rejections separately. Request HEVC encode from P012 without
permitting an automatic reduction to P010. Verify a 12-bit software
retry and compare all decoded samples with the original input when
using a lossless fixture.

Run `tools/check-vaapi-forced-idr` against the clean default build.
Force mid-GOP IDRs at display frames 7 and 19 with a scheduled GOP
length of 36. Verify actual IDR NALs at each requested boundary and
compare independent decode from each IDR against the corresponding
continuous output. Exercise AVC Baseline, Main and High and HEVC
Main and Main10 with the applicable I/P and B-picture settings. The
range cases check the H.264 elementary stream for full and limited
range and the BT.709 matrix, then compare all decoded samples with
the original four-frame test patterns.

Use `tools/check-nvenc-h264-baseline` for Constrained Baseline.
Compare the direct readback with software decode and confirm
stock VA I/P encoding at 320×240 and cropped 854×480. Check
profile 66, constraint set 1 and CAVLC in the emitted syntax.
For native H.264 Main B pictures, use `tegra-nvenc-idr` with
`INPUT --b RECONSTRUCTION` on the 320×240 NV12 fixture. Exercise
two eight-picture GOPs with display indices 0,3,1,2,6,4,5,7 submitted
within each GOP. Require 16 successful hardware pictures, eight
disposable B slices, and exact software-decoded pixels against
the display-order reconstruction. Decode the second GOP again
from its IDR and compare its eight pictures. Use
`tools/check-nvenc-h264-b-capture.py` with `--reset-me-at-idr`
to verify the picture setup and reference bindings.

With B-picture encoding enabled in the default build, run stock `h264_vaapi` on the same 16 pictures with `-profile:v main
-level:v 2.1 -rc_mode CQP -qp 25 -g 8 -refs 1 -b_depth 1`.
Use `-bf 1` and `-bf 2` and require six and eight B slices.
Pass `--poc-step 1 --reset-me-at-idr` to the trace checker.
Compare decoded frames to the source in display order and
rerun the `-bf 0` control.

Run `tools/check-nvenc-h264-uhd --b` with the same vendor
capture directory used for I/P. Add `--guard-only` for the
blocked run before live qualification. Require the coded-size
VIC upload and the visible-edge and padding samples to match
for cropped 3834×2150 Main. Test full 3840×2160 High as the
second case. For each path require four B slices in eight
hardware-encoded pictures and eight independently decoded
pictures. Compare direct hardware reconstructions to the software
output in display order.

For B-picture rate control, use the 320×240 Main fixture with
`-g 8 -refs 1 -bf 2 -b_depth 1` and a 1,500,000-bit VBV.
Use CBR at 750,000 bit/s with 300,000 bits initial occupancy
and VBR at 400,000 bit/s with 750,000 bit/s peak and 150,000
bits initial occupancy. Test 96 CBR pictures and 480 VBR pictures
at 24 fps. Pass the matching NVIDIA DRM capture as
`--rate-reference` to the B-picture checker. Require the
firmware setup and initial rate state to match, maintain state
between submissions, and verify NAL HRD, the timing messages,
the independently decoded frame count and an average within 15%
of target. For 4K60 High with B pictures, run
`tools/capture-nvenc-rate-control OBSERVER OUT h264 3840x2160 --b`
and feed its output directory to `tools/check-vaapi-h264-rate-control`.
The reference and test both use 24-picture GOPs. The gate checks
60 B pictures in 96 CBR pictures and 150 B pictures in 240 VBR
pictures. It checks the configured VBR initial fullness and the
computed minimum buffer level separately from NVIDIA's defaults.

For native HEVC Main and Main10 B pictures, use
`tools/check-nvenc-hevc-ip PROBE OBSERVER SOFTWARE_FFMPEG OUT --b`.
The gate blocks submission first. It then verifies both
320×240 CQP formats with two eight-picture GOPs, including
explicit negative and positive references, disposable B NAL
units, the moving input marker, byte-exact display-order
reconstruction, and independent playback from the second IDR.

For HEVC B pictures through the default VA-API build, run
`tools/check-vaapi-hevc-encode` with `--b1` and `--b2`.
Require both Main and Main10 to encode and decode 16 pictures
in display order, including six and eight disposable B slices.
Compare to the source pixels and verify both reference directions
in the emitted slices. Rerun the ordinary I/P and SDK lifetime
gate with the same driver build.

For reordered HEVC bitrate control, run
`tools/check-vaapi-hevc-rate-control` with `--b` and the
matching SDK capture root. Test Main and Main10 at 24 fps
with 480 pictures per case, 240 B pictures, and a 1,500,000-bit
VBV. Verify the captured rate setup, continuity of the fenced
state, SPS timing, IDR cadence, and software frame count.
Use 750,000 bit/s CBR and VBR at 397,500 bit/s with a
750,000 bit/s peak. Require the average to be within 15% of
the requested target.

Run the same rate gate with the 3840×2160 SDK reference and
60 fps. Use 96 pictures at 20 Mbit/s CBR and 240 pictures at
16 Mbit/s VBR with a 32 Mbit/s peak. Check 48 and 120
disposable B pictures, respectively. Compare the padded VIC
upload against the I/P control with hardware submission blocked.
Run the native gate at `3834x2150 10 --b` and compare every
visible reconstruction with software using per-picture digests.

For H.264 4K encode, check the full-size High and cropped Main
NVIDIA traces before running `tools/check-nvenc-h264-uhd`.
The optional `--guard-only` mode verifies that both direct and VA
paths form the measured VIC geometry with submissions blocked.
Use the corresponding `tegra-drm-observe` build to verify the
cropped fixture's visible luma and chroma edges and neutral padding.
In live mode, require exact hardware reconstructions against
software for eight direct pictures per profile and eight decoded
VA pictures with the negotiated profile, level and visible size.
Use the 3840×2160 option of `tools/capture-nvenc-rate-control`
and `tools/check-vaapi-h264-rate-control` to check 60 fps CBR
and VBR streams against the vendor pictures and rate controls.
For 4K AVC VBR, verify the independent Q8 minimum buffer level
in the `Bmin` field. The tested NVIDIA VBR reference sets that
field to zero. The remaining rate fields, initial occupancy,
buffering-period SEI and picture timing still undergo their
individual checks.

Run `tools/check-nvenc-h264-high --constrained-high` with the
required paths to compare direct High and Constrained High output
and reconstructions. Run `va-h264-packed-xavier DRM_NODE
--constrained-high OUTPUT.264` to check High VA encoding with
the application-provided constraint flags, and independently
decode the resulting IDR and P picture.

Use `tools/capture-h264-rate-control` for matched NVIDIA H.264 Main
CBR and VBR baselines. Vary the target, peak, VBV size and frame rate
independently. Run `tools/check-nvenc-h264-rate-control` with the
native probe, a native H.264 software decoder, the observer, and the
reference capture. Require 96 output pictures, IDRs at the requested
24-picture interval, matching firmware control fields and initial
state, and rate-control state reuse after each fence. Compare the
full software decode with the NVENC reconstruction byte for byte.
Require QP to vary and the four-GOP clip average to fall within
15 percent of its target at the tested operating points.

Run `tools/check-vaapi-h264-rate-control` on the same eight
captures through stock FFmpeg. Require successful CBR or VBR
negotiation, 96 NVENC and VIC jobs per clip, an independent software
decode of all pictures, the requested IDR cadence, and the same
average bitrate tolerance. Check the expected firmware rate fields,
initial VBV fullness and persistence of the process buffer across
unchanged GOPs. Require client-supplied NAL HRD, buffering-period
SEI and picture timing in the encoded stream. Run
`va-nvenc-xavier DRM_NODE --rate-reset` under the fenced RC observer
to check queued reconfiguration and explicit reset. The trace must
retain the preceding state after an unchanged request and reseed
with the updated fullness after each change or reset.

Capture the NVIDIA HEVC 4:2:0 Main and Main10 CBR and VBR sequences
with `tools/capture-nvenc-rate-control` using `hevc` and `hevc10`.
Run `tools/check-nvenc-hevc-rate-control` with both capture directories
under one root. Check 96 outputs and exactly 96 encoder submits per
sequence, with IDRs at 0, 24, 48 and 72. Require byte-exact agreement
between hardware reconstruction and software decode, varying QP and
a four-GOP clip average within 15 percent of the target. The report
also gives the NVIDIA encoder's average for the same clip and settings.
Run `tools/check-vaapi-hevc-rate-control` on the same inputs with
stock FFmpeg, and repeat with reference captures at 854×480 and
1920×1080. At both wider sizes test CBR at 24 and 30 fps and VBR at
two targets with a common peak. Require CBR and VBR negotiation,
96 successful NVENC submissions, software decode at the requested
visible resolution, and the same IDR cadence. Expect one VIC upload
per source picture. Count a preceding linear VIC copy for NV12
pictures needing CTB padding and for P010 needing only right-edge
padding. P010 bottom padding uses the CPU staging copy. Verify the
SPS timing in FFmpeg's `trace_headers` output for every rate. For a
fractional-rate check, run the 320×240 fixtures at `-framerate
30000/1001` and pass the stream's header trace and `30000/1001` to
`tools/check-hevc-sps-timing.py`. Compare the
firmware rate fields with the corresponding NVIDIA captures and
verify that every submission inherits the previous fenced state,
including across IDRs. Separately run `va-hevc-encode-xavier` with
`--rate-reset` for both bit depths under the fenced RC observer and
compare the coded reconstruction with software decode. Pass the trace
to `tools/check-hevc-rate-trace.py --reset` to verify changed settings,
unchanged settings, and explicit resets within a GOP. Use
`va-hevc-encode-xavier --fractional` in CQP for Main and Main10 and
verify 30000/1001 in the SPS plus byte-exact coded reconstructions.
For stream HRD signaling, compare NVIDIA VPS, SPS and SEI evidence
before treating it as a hardware parity requirement. The retained
4K60 Main and Main10 CBR/VBR SDK clips have no VUI or buffering and
picture timing SEI. The direct driver's SPS timing has a separate
check above. HEVC HRD delivery for a client that explicitly needs
it remains unqualified.

At 3840×2160, run `tools/check-nvenc-hevc-ip` for both bit depths.
Require independent software decode of both GOPs and the isolated
second GOP, with exact matches against hardware reconstruction.
Run `tools/check-vaapi-hevc-encode` at the same size to check
VA profile and level negotiation and the visible crop. Run the
matched bitrate captures and VA gate at 60 fps settings. The 4K
fixture loops 16 source pictures to reach 96 CBR and 240 VBR
submissions. The longer VBR run includes the initial settling
period when checking the average bitrate. This gate checks encoded output and timing, with a separate
measurement needed for sustained throughput.

Run `tools/check-nvenc-h264-lossless` for direct AVC High 4:4:4
Predictive. Verify one I and seven P pictures, profile 244, CAVLC,
QP zero and transform bypass at 320×240 and cropped 854×480. The
NV24 source, NVENC reconstruction and independent software decode
must match byte for byte. Add `--4k` for three-picture I/P streams at
3840×2160 and cropped 3838×2158. Check Level 5.1, the coded extent
and the SPS crop. Supply the driver directory and use the
`va_h264_lossless_xavier` client in place of the direct probe to
run the same gate through VA-API. The client negotiates
High 4:4:4 Predictive with 444P images and CQP, checks rejection of
nonzero QP, and reads every reconstruction after context teardown.
Stock FFmpeg 9.0.2 can decode these streams. Its `h264_vaapi` encoder
rejects non-4:2:0 input before VA submission.

Run `tools/capture-nvenc-hevc-444` with the instrumented SDK
`video_encode` binary that accepts NV24 and P410, the Xavier MMAPI
libraries, and an FFmpeg binary with the native HEVC decoder. Pass a new
SSD-backed directory and run separately at 320×240 and 854×480. The tool
runs matched NV12 and P010 controls, checks for kernel faults, independently
decodes eight frames per stream, and verifies NVENC completion records.
Use these SDK captures to establish mode support on the board. Run
`tools/check-nvenc-hevc-reconstruction` with `--444` to verify direct
NVENC at both bit depths and sizes. This checks one IDR and three
P-pictures, NVENC and VIC job counts, the displayed format and size,
and reconstruction against independent decode. Run
`tools/check-vaapi-hevc-encode` with `--444` and an FFmpeg build
that supports `hevc_vaapi`, `lavfi`, and `xv30le`. The gate covers
stock FFmpeg and the libva client at the same two sizes. The client
reads coded buffers and reconstructions after context teardown and
compares visible samples byte for byte with independent software
decode. These encode profiles accept 444P and Y410 images, respectively.

For both 4:4:4 profiles, run `va-hevc-encode-xavier DRM_NODE MODE OUTPUT_HEVC
OUTPUT_YUV --rate-reset` with `MODE` set to `444` and `444-10`. With
the fenced rate observer, apply `tools/check-hevc-rate-trace.py --reset`
and compare the reconstruction with native software decode. Also encode
96 frames at 320×240, 24 fps, and 1.8 Mbit/s through stock FFmpeg using
`yuv444p` and `xv30le` inputs. Check all output frames and require the
average rate within 15% of target. On the matched eight-picture 4 Mbit/s
traces, verify the CBR mode, previous fenced state inheritance and the
vendor rate fields, with the driver's established HEVC I/P QP seeds.

For VBR, capture the 4:4:4 SDK I/P runs at 320×240 and 24 fps with
`-rc vbr -br 1000000 -pbr 2000000 -vbs 4000000 -ifi 8 -idri 8 -nbf 0`.
For stock FFmpeg use `-rc_mode VBR -b:v 1000000 -maxrate:v 2000000
-bufsize:v 4000000 -rc_init_occupancy 400000 -g 8 -bf 0` and the same
two input formats. Check the eight-picture run using
`tools/check-hevc-rate-trace.py TRACE VENDOR_TRACE vbr-444-ip 8`.
Then encode 240 pictures with a 24-picture GOP. Require native software
decode of every picture and the average bitrate within 15% of target.

Run `tools/check-nvenc-hevc-reconstruction --444-b` to compare the
reordered reconstructions byte for byte with native software decode
at both resolutions and depths. Exercise stock FFmpeg with
`tools/check-vaapi-hevc-encode --444-b1` and `--444-b2`. Require the
expected I/P/B cadence, display order, short-term reference syntax,
engine counts, and fidelity on all three planes. For rate-controlled
B pictures, run CBR and VBR with the preceding 1 Mbit/s target and
4 Mbit VBV, a 1 Mbit/s CBR peak or 2 Mbit/s VBR peak, and
`-g 8 -b_depth 1` with `-bf 1` and `-bf 2`. Require 240 decoded
frames per run, with 90 or 120 B pictures respectively, fenced rate
state continuity and average bitrate within 15%.

Run `tools/check-vaapi-hevc-444-roundtrip` at 1920×1080 for both
4:4:4 depths and all three rate modes. Level 4 must signal 1920×1088
coded luma and crop eight lines. Run again with `--4k` for Level 5
at 3840×2160, which must signal 3840×2176 and crop sixteen lines.
Each eight-picture GOP must contain four B pictures, use the requested
firmware rate mode, and decode with one NVDEC job and one VIC readback
per picture. The complete visible-frame hashes must match software in
display order. Check the 3840×2176 context bounds under the submit guard.

Run `tools/capture-nvenc-vp9` with the instrumented SDK sample,
the matching Xavier userspace libraries, and the observer. Run
`tools/check-nvenc-vp9-capture.py` with the built
`tegra-vp9-forward-contexts` and the five IVF files. Confirm fenced
hardware completion, packet sizes, byte-exact tile extraction, and
keyframe reconstruction of the IVF payload at both sizes. Then run
`tools/check-nvenc-vp9-keyframe` using the capture directory and
`tegra-nvenc-vp9-keyframe`. Require setup and initial probability table
parity, one NVENC job, two VIC jobs, and an exact match between VIC
reconstruction and native FFmpeg decode. The gate also checks each
source component for fidelity. Pass `--ip` to require two
four-picture GOPs at each size, sequential timestamps, two keyframes,
and byte-exact reconstruction of all P-frames. Run
`tools/check-vaapi-vp9-encode` to qualify VP9 Profile 0 through
the libva client and stock FFmpeg. The gate verifies eight packets
and eight NVENC submissions per run, and compares the client's late
VA reconstruction byte for byte with independent decode. This
qualification covers NV12 at 320×240 and 854×480, 24 fps, base
quantizer 80, and one preceding reference.

Run `tools/capture-nvjpg-encode` with the instrumented observer and
SDK sample, then `tools/check-nvjpg-encode` with the direct probe and
the resulting capture directory. This verifies one class-`0xc0` job,
firmware setup and JPEG header parity, and software-decoded Y/U/V
fidelity at quality 50, 75, 90 and 100 for 320×240 and 854×480.
The quality-90 packets must also match the SDK CPU-input path byte
for byte. Run `tools/check-vaapi-jpeg-encode` with the VA client,
FFmpeg, and the reference capture directory. It compares the
driver-generated quality-90 JPEG to the SDK, checks full and
abbreviated headers on moving MJPEG inputs, and verifies decoded
pixels after a transition from explicit to reused Huffman tables.

For each encode test use a software decoder to confirm independent playback, frame count, GOP/keyframe placement, output dimensions/profile/level and retained precision. Check bitrate tolerance in the tested window and report the quantizer or mode used. Malformed driver status or empty packets fail qualification.

## Integrated behavior

- Configure a clean ARM64 build and stage the `Runtime` component
  with `DESTDIR` and the target prefix. Use a relative
  `CMAKE_INSTALL_LIBDIR` at configure time. Test default and
  libvpx RTC builds with `tools/check-installed-va-driver` on the
  installed directories. Require only the libva initialization
  symbol, 30 capability pairs, no hardware submits during the
  bounds check and 12 exact Main12 P012 pictures. Build the RTC
  module from a read-only pinned libvpx checkout with only
  `TEGRA_VPX_SOURCE_DIR` set. Confirm the module uses static RTC
  symbols and ships the dependency's license and patent notice.
  The installed RTC module must pass CBR and VBR in the stock
  FFmpeg process with its shared libvpx loaded. Verify the
  separate prebuilt-archive configuration as a build control.
- For the combined RTC and VP8 build, use `--rtc --vp8` in the
  installed-driver gate and require 31 capability pairs. Run the
  patched FFmpeg VP8 resize test and the Go-VOD progressive fixture
  on the staged module, then run the same Go-VOD fixture with the
  default module and software input decode. Compare all 336 frames
  across the two renditions. Run the 4K VP9 CBR and VBR gate with
  the same combined module.
- Run the Go-VOD HLS and progressive gate with the unmodified Jellyfin
  FFmpeg and ffprobe from the published ARM64 Go-VOD image. Record the
  image digest and package version. Install the VA driver in a
  directory searched by Jellyfin's bundled libva, such as
  `/usr/local/lib/dri`, and set `LIBVA_DRIVER_NAME_JELLYFIN=tegra_direct`.
  Run the scaler with both fast and high-quality hints on the same AVC
  fixture and compare visible output samples. For each worker that
  produces a requested HLS segment or progressive response, check
  that the recorded FFmpeg arguments use VA decode, `scale_vaapi` and
  `h264_vaapi`, and that its trace contains NVDEC, VIC and NVENC jobs.
  Keep the optional encoder-output hint disabled for this gate.
  Repeat inside the pinned image with read-only mounts for the driver,
  Go-VOD build, fixtures, and test runner. Expose `/dev/dri/renderD128`
  and `/dev/nvmap` to rootless Podman and use an isolated network with
  the fixture origin on loopback. Mount a disk-backed output directory.
  Run `check-go-vod-vaapi.py --require-hardware-workers --drm-trace-only`
  for both output formats, then repeat with
  `--kind mp4 --concurrent-progressive`. Require the two progressive
  workers to submit overlapping engine jobs and their decoded
  frame digests and timestamps to match. Repeat the playback gate with
  `--startup-entrypoint /app/entrypoint.sh`. The fixture serves the pinned
  daemon at the Nextcloud binary endpoint. Require a byte-identical
  download, a healthy Nextcloud check and hardware playback through
  the downloaded daemon. With that entrypoint and the same stock
  FFmpeg, run `--cancel-progressive 3`, `--interrupt-progressive-origin`
  and `--interrupt-hls-origin` separately. Keep the image, fixture and
  VA driver fixed when comparing Go-VOD revisions. Verify the
  no-fault retries and check the kernel log for media-engine errors.
  Repeat the HLS seek sweep and the two simultaneous progressive
  requests with the 8K Main10 fixture. Check for one input decoder
  thread per hardware worker, first-attempt HLS status and latency,
  host available memory, and swap activity. Report HTTP client or
  browser deadlines separately from the daemon's wait budget.
- Qualify the default Runtime stage baked into
  [the archived container recipe](https://github.com/danhansen/tegra-vaapi/blob/33e85e1/packaging/go-vod/Containerfile). Compare the installed driver
  and license hashes with the stage and the FFmpeg, ffprobe and
  entrypoint hashes with the pinned parent. Repeat the build with
  the same stage and timestamp and compare image IDs. Directly
  decode AVC in the image using the baked environment, with no VA
  library mounts, and compare the output hashes with software.
  Run the stock entrypoint HLS and progressive checks and repeat
  dual progressive playback using the 12-bit 4:4:4 HEVC fixture.
- Run the NV12 padding case in `tests/va_vpp_xavier.c`. Prefill the
  destination, then compare every visible border and inset sample for
  opaque black in limited and full range. Reject odd chroma offsets,
  transparent composition, and a surface exported between rendering
  and enqueueing. The ordinary VPP and rotation cases must still pass.
- Run the stock container with the default module on all three VP8
  fixtures from [`make-go-vod-vp8-resize-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-vp8-resize-fixture). Require complete
  HLS and MP4 playback through the resolution and aspect changes with
  `--expect-software-decode --require-hardware-workers`. Check for a
  fixed encoder canvas, square pixels, and an HLS master resolution
  that agrees with the landscape or portrait output.
- Run stock FFmpeg through software decode and hardware encode, hardware decode and software encode, hardware decode/scale/encode, and all-software fallback. Use SDR and HDR. Probe real instances of the negotiated format and preserve color and rotation semantics.
- For HDR10, generate the Main10 fixtures with `tools/generate-hevc-hdr-fixtures` and build the unmodified FFmpeg sources with `tools/build-go-vod-test-ffmpeg CROSS_WORKSPACE ZIMG_SOURCE`. Run `tools/check-vaapi-hdr-transcode` for all four decode/encode combinations. Require NVDEC and NVENC submissions on their selected axes, CPU tone mapping with P010 readback, independent BT.709 playback, and matching decoded sample digests between the VA and software input decoders for each output encoder.
- Repeat the four HDR10 combinations with the published Go-VOD image
  and its stock FFmpeg. With the stock entrypoint, compare the default
  CPU filter thread policy with `GO_VOD_CPU_TONEMAP_THREADS=4` on
  landscape and portrait fixtures and two simultaneous progressive
  requests. Confirm actual CPU tone mapping after an unavailable
  OpenCL path, the selected FFmpeg worker arguments, the HLS retry
  counts, and matching decoded pictures and timestamps. Record first
  media and EOF latency, hardware overlap, host available memory, and
  swap activity. Treat the thread cap as a per-worker setting.
- Run `tools/check-vaapi-color` on NV12. Exercise both range directions,
  both BT.601/BT.709 matrix directions, combined changes and a tiled
  AVC decode surface. Compare full samples for range-only operations
  and the interiors of color chips for matrix conversion against zscale.
  Verify that unknown source range and transfer changes are rejected
  before submission. Recheck the existing HDR10 CPU tone map.
- Run `tools/check-vaapi-rotation` on NV12, P010 and P012 patterns.
  Verify clockwise, counter-clockwise, half-turn, horizontal and vertical
  mirror and both rotated mirror directions byte for byte through stock
  FFmpeg. Require one VIC job for the transform on linear and tiled
  sources. Run `tests/va_vpp_xavier.c` for the exact cropped NV12 rotation.
  Reject an unsupported first render and begin a new picture
  without an intervening EndPicture. Reject a second render after
  an accepted source and require EndPicture to return an error.
  Confirm the trace contains only the expected successful VIC
  jobs and the same context accepts another valid picture.
- For a rotated Go-VOD request, pass `--transpose vaapi --drm-trace-only`
  and `--expect-width 480 --expect-height 854` on a 90-degree portrait
  fixture. Require explicit `transpose_vaapi` in the actual rendition
  workers and cleared output rotation metadata. Compare every SDR
  decoded frame with the `--transpose software` control. For the HDR10
  fixture add `--expect-hdr10-tonemap` and verify BT.709 output from CPU
  tone mapping followed by hardware transpose. Check for both
  `zscale` and `transpose_vaapi` in the chosen FFmpeg binary first.
  Compare the progressive frame hashes and timestamps with the
  qualified native-VIC reference.
- Use Go-VOD with generated fixtures for HLS and progressive MP4. Verify forward and backward seeks, independently decodable HLS segments, clean EOF and truncated or stalled pipeline handling. Check that incomplete output is not published as a successful rendition.
- Build the MPEG-4 playback fixtures with
  [`make-go-vod-mpeg4-packet-fixtures`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-mpeg4-packet-fixtures) using the 720p24 AVC/AAC
  origin. Confirm the basic and extended-header fixtures report
  `data_partitioned=0` in the guarded VA trace. Require both to
  complete HLS seeking and progressive playback on the hardware
  path, with equal rendered outputs. Confirm the partitioned
  fixture reports `data_partitioned=1` and rejects VA decode
  before a submit attempt. Run the same playback gate with
  `--expect-software-decode` for that file and require VIC scaling
  and NVENC in HLS and MP4 with zero NVDEC jobs.
- Run the Go-VOD gate with `--origin-fault truncate` and
  `--origin-fault stall` on the fast-start H.264/AAC fixture.
  Allow source probes to read the complete fixture. Cut the
  rendition workers off at the first media-data box and require
  empty HLS HTTP 408 and progressive HTTP 500 responses, with
  zero encode submissions. Verify that worker processes are gone
  after teardown. Add `--recover-origin` to restore the origin in
  the same daemon and repeat the original HLS segment and
  progressive requests using their original client IDs. Check
  48 frames with stereo AAC in the HLS segment and backward seek,
  and all 336 video frames with stereo AAC in the progressive
  retry. Record the HLS worker's selected fallback and require
  hardware decode, scale and encode on the recovered progressive
  request.
- Run the fast-start AVC/AAC fixture with
  `--kind mp4 --interrupt-progressive-origin`. Withhold the
  remaining source bytes after a playable prefix and close the
  origin connection once the client has received a complete
  progressive fragment. Require the already committed HTTP 200
  response to end with an incomplete HTTP body. Verify that the
  complete fragments decode, then restore the origin and retry
  with the same client ID. Compare all earlier fragments byte for
  byte, verify the timestamps through the final delivered picture
  and require the complete 336-picture hardware rendition on retry.
- Run the same fast-start fixture with `--kind hls --interrupt-hls-origin`.
  Serve a complete segment before interrupting the origin partway
  through a later segment. Verify the preceding segments decode,
  the incomplete segment returns empty HTTP 408, and the failed
  workers exit before the origin is restored. Retry the failed
  segment with the original client, seek backwards and request the
  last segment at clean EOF. Require independently decodable
  48-frame segments with stereo AAC and hardware processing after
  restoration.
- Run clean 8K Main10 HLS playback with the pre-lookahead,
  one-segment lookahead, and atomic-playlist Go-VOD builds against
  the same staged driver. Run the builds sequentially with
  `--kind hls --expect-width 854`. Exercise the interrupted-source
  gate on the atomic-playlist build as well.
  Record response times for late, backward, forward, and EOF requests.
  Require 48 decodable pictures with stereo AAC per segment, matching
  output bytes between builds, and hardware decode, scale, and encode
  without a startup watchdog fallback.
- Run `tools/check-vaapi-depth-conversion` with linear inputs and
  one-picture HEVC and VP9 fixtures at 320×240. Use P010 and P012
  step patterns with separate U and V values. Generate VP9 with
  `libvpx-vp9 -lossless 1`. Generate HEVC with `libx265 -preset ultrafast`
  and `-x265-params qp=1:sao=0:weightp=0:weightb=0:pools=1:frame-threads=1`.
  Require one VIC submission and exact NV12 samples against the
  appropriate input or software-decoded oracle. Verify both byte pitches
  and pixel selectors with the submit guard.
- Use `tools/check-vaapi-444-color` for the NV24 and P410 range
  and BT.601/BT.709 matrix conversions to NV12. Capture the six
  NVIDIA modes per depth with `tools/nvbuf-vic-444-conversion.c`.
  Tag the qualified four-picture 4:4:4 HEVC inputs as full-range
  BT.709 with `hevc_metadata=video_full_range_flag=1:colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1`.
  Require one VIC submission per output and agreement with
  zscale within one sample value inside the raw test patches.
  Check the P410 full-range endpoints and exact equality
  between tiled and linear input. Run the libva client with
  the clockwise transform and combined color request to
  verify both operations in one VIC job.
- Run the same SDR color checker with `--420` for P010 and P012
  input. Capture the NVIDIA controls with the vendor probe's
  trailing `420` argument. Include explicitly full-range BT.709
  Main10 and Main12 HEVC fixtures and compare the tiled and
  linear paths. Verify the full-range endpoints, agreement
  within one value of zscale and zero attempted submissions
  for transfer-function changes or an unknown input range.
- Generate the 336-picture AV1 Main and stereo AAC fixture with
  [`make-go-vod-av1-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-av1-fixture). Run the loopback HLS and
  progressive gates with `--expect-software-decode --drm-trace-only`.
  Require the frame probe to select software input decode and retain
  hardware scaling and encoding. Verify independently decodable
  48-frame HLS segments and a complete 336-frame progressive response.
  Require zero NVDEC jobs in either rendition and 672 VIC and 336
  NVENC jobs in the progressive worker.
- Use 8-bit and 12-bit VP9 fixtures with stereo AAC for the loopback
  HLS and progressive gates. Require NVDEC, VIC and NVENC through
  the SDR path at both depths. Use `--expect-software-decode` with the
  previous module as a software-decode control for the 12-bit fixture.
- To qualify VP8 playback with the resize fix, apply both
  `tools/patches/ffmpeg-vp8-resize.patch` and
  `tools/patches/ffmpeg-mjpeg-four-components.patch` to a separate
  FFmpeg 9.0.2 checkout. Run [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg) with
  `FFMPEG_SOURCE_DIR` pointing to that checkout and
  `FFMPEG_BUILD_DIR` pointing to a separate build directory. Use
  `FFMPEG_DRM_HEADERS` for the aarch64 DRM headers. Build the driver
  with `TEGRA_EXPERIMENTAL_VP8=ON` for this client.
- Generate the variable-size input with
  [`make-go-vod-vp8-resize-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-vp8-resize-fixture). Check identical scaled
  NV12 frames from tiled and linear decode with
  `tools/check-vaapi-vp8-scaling`. Run the Go-VOD HLS and MP4 gate
  at `--expect-width 854 --drm-trace-only` and repeat progressive
  with the default driver and `--expect-software-decode`. Require
  336 decoded progressive frames with stereo AAC, 336 NVDEC jobs
  in the hardware run and zero in the software-decode control,
  672 VIC and 336 NVENC jobs in each, and identical decoded
  progressive AVC frames.
- Capture NVIDIA VIC conversion from NV24 and P410 to NV12 with
  `tools/nvbuf-vic-444-conversion.c`, built against the matching
  Jetson SDK and run under the DRM observer. Use
  `tools/check-vaapi-444-to-nv12` with those reference frames and
  the qualified four-picture 320×240 HEVC 4:4:4 streams. Require
  exact NV12 bytes from the vendor pattern comparison, one VIC
  job per output and matching frames from tiled or linear input.
- Capture rotations and mirrors using the same NVIDIA probe
  with `90`, `180`, `270`, `flipx`, `flipy`, `transpose`, and
  `invtranspose`. Build `tests/va_vpp_444_xavier.c` against
  libva and libva-drm and run `tools/check-vaapi-444-transform`.
  Require one VIC job and byte-exact NVIDIA output for each of
  the 14 depth and transform combinations. Run `tegra-vic-probe`
  for the additional comparisons across linear, single-object
  tiled and separate-plane tiled 4:4:4 inputs.
- Generate 8-bit and 10-bit HEVC 4:4:4 input with
  [`make-go-vod-hevc444-fixtures`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-hevc444-fixtures). Run the Go-VOD loopback
  gate for each and require hardware decode, resize and encode.
  Each progressive trace must show 336 NVDEC, 672 VIC and 336
  NVENC jobs. On the separate signed-offset fixture, require
  Cb −5 and Cr +3 in the guarded setup bytes at 0x68 and exact
  native software pixels for all 12 frames.
- Apply `tools/patches/ffmpeg-scale-vaapi-rotation.patch` to a
  separate FFmpeg 9.0.2 build with VA-API and libdrm. Run
  `tools/check-ffmpeg-fused-vaapi-rotation` with the captured NV12
  vendor frames from the 4:4:4 transform test. Require one VIC job
  and exact reference pixels for each of the six rotation cases,
  correct sample aspect ratio for a quarter-turn, and an active
  transform for a same-size NV12 half-turn. The scale dimensions
  are evaluated before rotation.
- Run the Go-VOD portrait gate with `--transpose fused` against
  the 10-bit 4:4:4 fixture, then repeat progressive with
  `--transpose vaapi`. Require 336 NVDEC and NVENC jobs in both
  progressive runs, with 672 VIC jobs in the fused run and 1008
  with separate scaling and rotation. Compare frame timestamps,
  dimensions, audio and decoded pixels. For the software pixel
  reference decode the source with autorotation disabled, then
  use `transpose=cclock,scale=480:854:flags=bilinear,format=yuv420p`.
- For HEVC Main12, package the cropped 1920×1088 Main12 fixture with
  [`make-go-vod-main12-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-main12-fixture) and run `tools/check-go-vod-vaapi.py
  --drm-trace-only` against the resulting 1080p MP4. Require 48 frames in
  each requested HLS segment, 336 progressive frames and stereo AAC.
  Require 336 NVDEC, 672 VIC and 336 NVENC jobs for progressive playback.
  On the 12-picture source, compare
  `scale_vaapi=w=854:h=480:format=nv12,hwdownload,format=nv12` with
  VA decode against the same filter chain preceded by
  `format=p012le,hwupload` with native software decode. Require equal
  visible frame hashes in display order and one VIC job per output
  in both paths.
- To compare progressive startup on the 8K Main10 fixture, run
  `tools/check-go-vod-vaapi.py --kind mp4 --drm-trace-only` with
  default arguments, with `--progressive-fragment-ms 1000`, and
  with `--progressive-gop 48`. Require all 336 video frames, stereo AAC,
  matching initial AVC configuration, and the same engine counts.
  Compare timestamps, packet hashes and keyframe flags against the
  default for the muxer-only variant. Decode each initialization and
  first media fragment independently and compare its output prefix
  with the complete response.
- Test MPEG-2 Main and MPEG-4 Advanced Simple with 336 pictures and
  stereo AAC through HLS and progressive. Require NVDEC, VIC and NVENC.
  Use `--drm-trace-only` when verbose libva buffer dumps are unnecessary.
- Run `tools/check-go-vod-vaapi.py --blocked-va` on the synthetic SDR H.264/AAC fixture. Deny submissions for the daemon and all descendants, and confirm the rendition workers reached blocked H.264 NVDEC jobs. Check that repeated HLS segment requests yield no media. Reject any progressive HTTP 200 response when no video frames can be decoded, including a broken HTTP body with only audio samples. This option checks failure containment on the older pinned daemon. With the fallback candidate use `--va-fallback` to require the ordered four-mode probe, complete HLS and progressive responses, and zero successful hardware submits. Also run the ordinary hardware gate to confirm that the preferred mode still works. Use `--software` for the software control.
- Run repeat and concurrency cases with bounded memory, full cleanup and no persistent kernel allocations after all users release them. Compare the current nvmpi stack for per-rendition startup latency, throughput and copies. Record at least single-session and concurrent results.
- Use `tools/check-vaapi-concurrent-transcode.py --packet-timing` for
  first-media delivery. Start the nvmpi container before timing and
  start a fresh FFmpeg process per rendition for both backends.
  Timestamp receipt of the first and last complete one-sample MP4
  fragments. Record elapsed time from launch separately from the
  frame delivery rate between those fragments. Native-decode each
  result and compare the single and overlapping runs per backend.
- For the application boundary, use [`compare-go-vod-latency.py`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/compare-go-vod-latency.py)
  with a host daemon binary that matches the pinned nvmpi image.
  Record HLS startup, first independently decodable progressive
  fragment, its picture count, and full-progressive completion.
  Keep the selected decoder, filter, and encoder arguments for
  every timed client. Note protocol order and shared file caches.
- Use `tools/check-vaapi-cropped-p010-concurrency.py` with the
  packed Main10 CQP build. Compare cropped P010 scaling and
  Main10 output against standalone controls. Require matching
  decoded hashes, dimensions, bit depth and timestamps. In a
  traced pair, check that non-fence NVENC and VIC submissions
  from the respective workers interleave. Repeat without trace
  and inspect each run's kernel log.
- Use `tools/check-vaapi-concurrent-transcode.py` for two distinct
  336-frame 720p AVC clips. Compare isolated and concurrent 480p
  H.264 Main CBR outputs at the same target bitrate. Confirm exact
  per-client decoded digests, record process-launch and first-output
  timing separately from steady throughput, and repeat the dual
  run with DRM tracing to prove overlapping hardware submissions.
  Pass `--soak-rounds N` to repeat the concurrent test and retain
  the per-frame checksums, timings, and memory samples for each pair.
  Use `--packet-timing --stream-counts 1 2 4 --scale-rounds 3`
  for the first scaling sweep. Each worker must match its own
  isolated decoded checksums. Add more streams while the
  useful gain continues and report the latency tradeoff.
  The tool discards each soak pair's MP4 files after validating the
  pixels against the isolated references and recording both file hashes.
  Treat device-wide memory samples as observations of the test host.
  Check the allocation and release calls for an ordinary worker exit
  separately from kernel retention after unresolved work.
  For an 8K working-set comparison, run the single and dual
  stock-entrypoint gates through `tools/sample-media-cgroups`.
  Pass the same fresh `--cidfile` to both the sampler and Podman,
  and use a bounded workload command. Compare the test container's
  resident, anonymous, kernel and swap charges alongside the host
  totals. Report host swap-out events separately from cgroup swap
  charge deltas. Compare disjoint cgroups or one hierarchy level
  to avoid counting a container and its parent twice. Report
  visible NvMap sizes separately from resident charges. The
  descriptor scan covers buffers in readable test process tables
  and deduplicates them by inode.
  For idle HLS retention, run the stock-entrypoint 8K fixture
  with `--kind hls --hls-idle-seconds 8` under the same sampler.
  Require a stopped rendition process after segment buffering,
  zero hardware submits during the observed idle interval, and
  continued progress from that process after requesting the next
  segment. Compare the timestamped NvMap and cgroup samples
  within the idle interval. A stopped process can keep its
  decode pool and encoder allocations through the pause.
- Run `tools/check-vaapi-mixed-transcode FFMPEG DRM_OBSERVER AVC_INPUT HEVC_44412_INPUT NEW_OUTPUT`
  inside the published Go-VOD image with its stock Jellyfin FFmpeg
  and the installed default driver. Replay three pipelines serially
  and in eight simultaneous batches. Use AVC input to encode AVC
  and HEVC, and 12-bit 4:4:4 HEVC input to encode AVC. Require 96
  hardware encodes per worker, VIC and NVDEC jobs in each worker,
  and B pictures in each HEVC output. Independently decode every
  transport stream and require the frame hashes and timestamps
  to match its serial control. Each worker must submit NVENC
  jobs during the common submission window. Save the input
  hashes, traces, frame hashes and kernel log on disk.
  Repeat with `3 VP9_INPUT` appended to the command and a
  Profile 0 input with at least 96 visible pictures. The VP9
  CQP pipeline replaces the AVC-to-AVC pipeline in this mix.
  Apply the same engine-overlap and decoded-frame checks to
  its IVF output and compare observed resource acquisition
  and release counts per worker.
- Run `tools/check-go-vod-vaapi.py --concurrent-progressive --kind mp4`
  with two independent clients on one loopback daemon. Verify the
  initial AVC headers and decode each complete MP4, including audio.
  Require identical decoded video hashes and timestamps, overlapping
  hardware requests, and exactly 336 NVDEC, 672 VIC and 336 NVENC jobs
  per worker. Repeat on the 8K Main10 fixture with Go-VOD applying its
  progressive fragment bound directly. Record first-media times and
  host memory and swap samples during the requests.
  Use `tools/measure-vaapi-transcode-memory` with the same input and
  VA module to compare automatic and single-threaded input decode.
  Require identical encoded packet digests and timestamps. Record
  per-process anonymous RSS and deduplicate DMA-BUFs by inode when
  summing the NvMap backing sizes. Add `--repeats 2` to replay the
  complete clip in each worker and compare the working set through
  both plays. Require 672 identical encoded packets and timestamps
  across the two thread settings. Repeat the dual 8K gate to verify
  the application's input-thread policy and overall host memory.
- Run `tools/check-go-vod-vaapi.py --cancel-progressive 3 --kind mp4`
  on the 8K fixture. Close each HTTP connection after its first
  complete fragment while the FFmpeg worker is alive. Require the
  worker to exit through normal request cancellation before trying
  the same client again. Match each fragment's encoded AVC
  packets in decode order against the complete response.
  Verify a decoded frame for every received video packet
  and compare pixels at the same presentation timestamp.
  A B picture in a later fragment can fill a gap in display
  order. Verify the retried worker's engine counts separately.
  Sample available host memory before disconnect and after reaping.
- Verify every required combination with tool output and a results manifest. Any uncovered cases remain in the matrix until exercised or classified with evidence.

Classify each unavailable case by the lowest proven limiting layer. Distinguish silicon or firmware limitations, kernel exposure, VA-API representation, FFmpeg negotiation, incomplete driver translation and missing fixtures. A row that is absent from the driver's advertised capabilities proves only what this driver exposes.

For VP9 CQP at larger resolutions, use `tools/capture-nvenc-vp9`
with 1024×768, 1280×720, 1920×1080 and 3840×2160 fixtures,
then run `tools/check-nvenc-vp9-keyframe --ip` and
`tools/check-vaapi-vp9-encode` with those sizes. Verify the SDK
geometry and probability seed, guard the VIC upload, and compare
the hardware and software reconstructions. Require two four-picture
GOPs and exact visible dimensions in every stream. Exercise the VA encode
entry point via the libva client and stock FFmpeg. Rerun the
320×240 fixture with `--qindex=24`, `--qindex=146` and
`--qindex=255` to check firmware quantizer mapping and
the exact Q index signalled in each picture.

For VP9 bitrate control, configure the driver with matching
PIC libvpx RTC archives and run `tools/check-vaapi-vp9-rate-control`
with the paired SDK reference directory. Require independent
playback, eight-picture GOPs, matching programmed and signalled
Q indices, and average bitrate within 15% of the target.
Audit the build without libvpx separately to verify that it
offers CQP. Pass the 3840×2160 NV12 fixture as the final
argument for 240 pictures at 30 fps. Test 12 Mbit/s CBR and
6 Mbit/s VBR with a 12 Mbit/s peak. Repeat with
`--shared-display` before the positional arguments. Require
two interleaved NVENC context timelines on one DRM descriptor,
independent Q index and filter settings for each stream, and
byte-identical packets and decoded digests against the isolated
encodes. Record short-window bitrate observations separately
from the average bitrate gate.


Run `tools/check-vaapi-vp9-rate-switch` with the matching libva
test client and the 320×240 NV12 rate-control fixture. Switch
both CBR and VBR from a lower target to a higher target and back
on inter pictures, using one VA context per encode. Require
all 483 timestamps and the original eight-picture keyframe
cadence, exact software and hardware reconstruction digests, and
matching firmware and stream quantizers. Each 161-picture phase
must average within 15% of its requested bitrate.


Run `tools/check-vaapi-mixed-encode` with one shared FFmpeg VA
device and isolated controls. Encode H.264 High CBR and HEVC Main10
VBR with B pictures, and VP9 Profile 0 CQP. Require 48 frames
per stream, matching decoded presentation timestamps, coded packets
and available extradata from the isolated controls. Verify the
H.264 and HEVC firmware rate modes, constant VP9 Q index, and
interleaved submissions from all three programs on one DRM
descriptor. Track channel lifetimes by their open and close events
because the VP9 encoder reopens its channel at each keyframe.
Use a timestamped in-band header container for the HEVC lane.


Run `tools/check-vaapi-hevc-mp4` for Main CQP and Main10 VBR
with B pictures on the latter. Keep the encoder's in-band
parameter sets for stock FFmpeg's MP4 muxer. Verify 48
native-decoded frames and timestamps in each ordinary and
nonseekable fragmented MP4 against its MPEG-TS control. Require
an `hvc1` sample entry with an `hvcC` box whose VPS, SPS and PPS
match the TS control. In the fragmented output, the box must
arrive in the initial `moov` before media. Extract initialization
and the first complete media fragment and decode them on their
own. Require the decoded pixels and timestamps to match the
corresponding prefix of the full recording. Repeat with
`--444` for 8-bit and 10-bit 4:4:4, checking the decoded
pixel format as well as the profile and first fragment.


Run `tools/check-vaapi-hevc-vui` with the updated libva HEVC SDK
client. Check Main and Main10 across two IDR/P groups. Require
the first SPS to preserve Extended_SAR and the exact
`60000/2002` timing pair. Include the valid zero-SAR and
neutral-chroma Main10 input. The next IDR uses a table SAR
without VUI timing. Reject out-of-range SAR, zero timing ticks,
and a mid-GOP VUI change before submission. The same P picture
must succeed with inherited sequence data. For the CBR case,
the firmware must still use the configured 24 fps. Compare all
fenced reconstruction pixels with native software.


Run `tools/check-vaapi-hevc-prefix` with Main, Main10, Main 4:4:4,
and Main 4:4:4 10 SDK output. Exercise raw AUD and SEI, legacy
SEI, incomplete packed pairs, and an AUD that contradicts a
P picture. Verify exactly four completed encodes per rendition,
unchanged VCL bytes, matching reconstructions, and prefix order
before and after an IDR. Compare coded rows for 4:2:0 and visible
rows for the SDK's 4:4:4 output. Re-encode the HDR10 fixture with
stock FFmpeg and compare the emitted mastering-display and
content-light metadata to the input. Require unchanged VCL
and native software frame digests against the earlier driver.


Use `tools/check-vaapi-hevc-cu16` with the vendor fast-preset
captures at 320×240 and 854×480. Require native Main and
Main10 I/P VBR outputs with a 16×16 minimum CU, enabled
deblocking, and CU QP delta depth zero. Match the paired
firmware coding and tuning words against the vendor.
Compare coded-plane reconstruction with the native decoder,
including padded rows and columns at 854×480. Reject a
mode change on a P picture. Verify that the next IDR can
switch mode while earlier reconstructions remain readable.

For the CQP vendor reference, use the pinned SDK
`video_encode_sp` with `--econstqp -qpi 24 24 24 -ifi 4
-idri 4`, the appropriate `--sp -cf -bd` input settings, and
four 24 fps frames. Run the same gate with `--cqp` and the
constant-QP captures. Check Main and Main10 at both sizes and the two
4:4:4 profiles at 320×240. Require disabled CU QP deltas,
a two-slot DPB, one used negative reference in the SPS, and
SPS-indexed P slices with one active reference. Match QP
and firmware fields, then compare the hardware reconstruction
with the native decoder. For the IDR transition case, require
slice and firmware QPs of 20 and 28 and an intra period
change from four to eight pictures on the second IDR.

Run `tools/check-vaapi-hevc-lossless` with the 8-bit and
10-bit vendor lossless captures. Require source, hardware
reconstruction, and native software decode to match byte
for byte in both bit depths at 320×240 and 854×480.
Use a visible-sized VA context and request the coded CTU
packet budget. Include high-entropy frames that exceed the
ordinary lossy budget, and compare the expected signed
quantizer with the firmware setup and completion. Reject
a non-minimum lossless QP and a mid-GOP bypass change.
A separate IDR transition should preserve the earlier
lossless frames and produce valid ordinary CQP afterward.

For packed-header compatibility investigations, build
`tools/va-hevc-packed-capture.c` as a shared library with the
libva headers. Use a single-stream FFmpeg Main or Main10
encode under `tools/block-tegra-submits.py` with the capture
library in `LD_PRELOAD`. Set `TEGRA_DRM_BLOCK_SUBMIT=1` and
`TEGRA_HEVC_PACKED_CAPTURE` to a new disk file. Also preload
the DRM observer to verify zero submission attempts. The
capture stops the client during packed data buffer creation.
Require a nonzero exit with the expected capture diagnostic
and a complete Annex B VPS/SPS/PPS record. Inspect those
sets separately from the driver's emitted parameter sets.

For the CQP header-translation proof, set
`TEGRA_HEVC_PACKED_CAPTURE_CU16=1` during the guarded
stock FFmpeg capture. Use 854×480 Main and Main10 CQP sources
whose coded geometry and decode tools match the captured client
headers. Build the `tegra-hevc-cqp-slice` target and run
`tools/check-hevc-cqp-client-headers`, supplying the recorded
source frame rate. Trace the actual source, client and rewritten
bytes. Require an exact match of the escaped CABAC payloads at
the parsed alignment boundaries, unchanged effective QP and POC,
and the native decoded frame hashes and timestamps after
Matroska remux. A captured header with different coding tools or
dimensions must fail before the translation.

For live packed CQP qualification, build with
`-DTEGRA_EXPERIMENTAL_HEVC_PACKED_CQP=ON`. Exercise stock FFmpeg
Main and Main10 with I/P GOPs under the submit guard first. Require
the client parameter buffers to reach the submit boundary and
zero accepted submits. The fake DRM worker also queues valid
Main and Main10 IDR and P pictures with captured native VCL payloads.
Check missing headers, mismatched depth and visible size, mid-GOP
replacement rejection, and distinct header snapshots surviving
context teardown before the queued work runs.
For hardware qualification use an isolated board. Verify Matroska CodecPrivate against every in-band IDR
using `tools/check-hevc-mp4-config.py --matroska-ffprobe FFPROBE
--frames COUNT MEDIA [ANNEX_B_REFERENCE]`. Pass the independently
captured client parameter sets when available. Check effective QP,
picture order, and native-decoder output through EOF with fixed and
cropped geometries. Check fence completion and new
kernel logs as part of each lane. The host-only
`tegra-hevc-staging` test checks visible bytes, both padding
directions, and independent plane offsets before hardware testing.
The fake DRM worker test additionally queues Main10 encodes with
and without bottom padding. It checks that the padded case goes
straight to block-linear conversion with the extended pixels and
that the right-only case first uses a linear VIC copy.
Bottom-padded P010 staging also requires a device readback check
for the extended luma and interleaved chroma samples. Record
throughput for the CPU staging path.

Use `tools/capture-nvenc-hevc-presets` with the saved 320×240
NVENC reference inputs to capture vendor VBR output. Keep the
input, target, GOP and picture types fixed while comparing
ultrafast, fast, medium and slow for Main and Main10. Require
eight complete firmware submissions and eight native-decoded
pictures per run. Use `tools/summarize-hevc-presets.py` to
compare the emitted PPS and setup words for all eight pairs.
Treat a preset comparison as correlation across its changes.

Repeat with `--reconstruction` to capture the vendor's
reconstructed luma and chroma after completion. Match the
returned syncpoint and threshold, the plane relocations and
the captured DMA-BUF identity across chunks. Untile the visible
320×240 NV12 or P010 planes and require exact native-decoder
pixels for all eight I/P frames at each preset and depth.
Use `tools/make-hevc-no-deblock-control.py` on each fast-preset
stream and decode that control in software. Verify the VCL
NALs and SAO syntax stay the same and that the changed PPS
produces different first-IDR pixels.

The configuration-only `tools/query-mmapi-hevc-controls.c`
probe can be built with `cc -O2 -o PROBE SOURCE -ldl` and
run against the pinned vendor library in the Jetson image.
It opens the encoder and selects the H265 and NV12M plane
formats before reading controls. Require zero submit attempts.
For extended reads, check that the wrapper actually replaces
the initial value before treating a success status as a read.

## Kernel DMA-BUF retirement accounting

For the live AVC replay, `tools/check-live-vaapi-dmabuf-retirement`
runs the export-time procedure below. Run it as the regular user.
It authenticates with sudo before the workload and uses that access
only for the two inventory reads. Supply the expected packet count
per worker. The 336-picture fixture is replayed twice, so the count
is 672. This checks buffer retirement after successful worker exit.

On one boot, record the kernel inventory before launching the
worker, then again after it has exited. Use this snapshot format
and store the files with the worker evidence on disk.

```bash
snapshot_dmabufs() {
    local boot_id
    boot_id=$(cat /proc/sys/kernel/random/boot_id) &&
        printf 'boot_id %s\n' "$boot_id" &&
        sudo cat /sys/kernel/debug/dma_buf/bufinfo
}

snapshot_dmabufs > "$evidence/before.bufinfo" &&
    tools/measure-vaapi-transcode-memory "$driver" "$ffmpeg" "$clip" "$evidence/worker" \
        --record-nvmap-objects &&
    snapshot_dmabufs > "$evidence/after.bufinfo" &&
    tools/check-vaapi-dmabuf-retirement \
        "$evidence/worker/single/nvmap-objects.json" "$evidence/before.bufinfo" "$evidence/after.bufinfo"
```

The checker returns zero when every sampled DMA-BUF is absent
after exit, one with the remaining inodes and file reference counts
when it finds any, or two when it cannot validate the evidence.
Check both recorded workers when running the two thread settings.
If an inventory still contains worker objects, retain it and take
a later snapshot to distinguish delayed retirement from persistence.
Record the observed fence and kernel messages alongside those snapshots.
The measurement samples exported NvMap descriptors at 200 ms
intervals. The report covers those observed objects. Keep the
mapping and handle traces for native GEM allocations.

For export-time coverage, build the CMake `tegra-drm-observe`
target and start the same worker with the observer in
`TEGRA_DRM_NVMAP_EXPORTS_ONLY` mode. Initialize its append-only trace
with the boot ID and record a fresh pair of kernel inventories.

```bash
snapshot_dmabufs > "$evidence/exports-before.bufinfo" &&
    head -n 1 "$evidence/exports-before.bufinfo" > "$evidence/exports.trace" &&
    strace -qq -f -e signal=none -e trace=ioctl -e raw=ioctl -o "$evidence/ioctl.trace" \
        env LD_PRELOAD="$observer" TEGRA_DRM_NVMAP_EXPORTS_ONLY=1 \
        TEGRA_DRM_TRACE="$evidence/exports.trace" \
        tools/measure-vaapi-transcode-memory "$driver" "$ffmpeg" "$clip" "$evidence/traced-worker" &&
    snapshot_dmabufs > "$evidence/exports-after.bufinfo" &&
    tools/check-vaapi-dmabuf-retirement --export-trace --ioctl-trace "$evidence/ioctl.trace" \
        "$evidence/exports.trace" "$evidence/exports-before.bufinfo" "$evidence/exports-after.bufinfo"
```

The checker requires the successful export calls from both traces
to match per thread, in order, by device descriptor and syscall
return value.
A missing export identity or a discrepancy between the traces
makes the result incomplete. Preserve the successful traced workload
status along with both logs. Agreement on the records in two logs
cannot establish that a truncated workload finished.

For teardown while a VIC copy is active, build the current
`tegra-drm-observe` target and the `tests/va_prime_xavier.c`
probe against the installed libva headers. Run as the
regular user. On raptorbox, the staged release and probe
can be reused with `tools/check-live-vaapi-dmabuf-retirement --pending-copy`.
To choose the artifacts explicitly:

```bash
tools/check-live-vaapi-dmabuf-retirement --pending-copy \
    "$driver" "$prime_probe" "$observer" "$new_evidence_dir"
```

The probe uses ordinary VIC copies, destroys the VA IDs,
and checks the returned fence before and after destruction.
It then verifies the output pixels and closes the final
export. Require eight distinct destination inode and size
records, each matched to the observer, and at least one
copy pending after ID destruction. Require zero retained
observed DMA-BUFs after the worker exits. This mode skips
strace, whose overhead can allow the fence to retire before
VA ID destruction. The independent destination records
establish coverage of the eight VIC outputs. The remaining
allocation coverage comes from the export observer.
Keep timeout and hardware-fault recovery as separate cases.

For high-resolution memory retirement, run
[`check-8k-transcode-retention`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/check-8k-transcode-retention) on the qualified stock
image and 8K Main10 fixture. It runs one complete progressive
transcode in each of two separate temporary systemd user
slices and keeps both slices alive after the workers exit.
Require both streams to match byte for byte. Verify target
cgroup placement and record resident, anonymous, file and
kernel charges before and after exit, including at a settled
sample. Compare the first slice before and after the second
workload. This test can reveal retained charges or reuse
across slices. Individual DMA-BUF retirement still requires
the kernel inventory comparison above.

## Allocation failure and recovery

Compare the 720p AVC transcode inside the stock Go-VOD image
with NvMap available and with only the Tegra render node
exposed. Require the native GEM path to create and close its
own handles, with zero successful PRIME imports. Compare
the encoded results byte for byte. Repeat HLS seeks and
progressive playback with `--expect-native-gem` and
`--require-hardware-workers` on the native pass. Use an
observer build that records GEM creation and PRIME import
ioctls. These cases qualify availability of the alternate
allocation path at the tested size.

Repeat with a short valid 8K HEVC Main 10 stream and serialize
the runs with NvMap available, unavailable, and restored.
If native GEM returns ENOMEM, check that FFmpeg exits
without publishing output, the acquired resources are
released, and the final control matches the first. Record
any successful hardware submissions and the allocation
size that failed. Treat the outcome as specific to the
allocation conditions of the run.

For the same short clip with stereo AAC, run
`check-go-vod-vaapi.py --expect-software-fallback --kind mp4
--expect-progressive-frames 6` with only the render node
exposed. The checker requests VA-API without injecting a
failure. When the accelerated modes fail, it verifies
the four probe combinations in order, the final software
rendition with zero hardware submissions, and strict
decoding of all six frames and stereo AAC. The software
rendition may carry its AVC parameter sets in the MP4
initialization record.

Run `tests/va_vpp_xavier.c` as `va-vpp DRM_NODE --allocation-retry`
with the test DRM observer preloaded. The fixture uploads an NV12
source, denies both the NvMap allocation and native GEM creation
for a fresh destination, and checks the allocation error through
both surface synchronization and readback. Require no engine
submit while the fault is armed. Clear the fault and require one
successful VIC job and exact pixels from the same VA context and
destination. Use the raw ioctl accounting to confirm that the
failed allocation attempts and the successful retry release their
acquired resources.

Run `check-go-vod-vaapi.py --allocation-fallback` inside the pinned
stock image with the same observer and the AVC/AAC fixture.
Require both allocation paths to fail during each accelerated
probe, zero hardware submissions, independently decodable HLS
seek segments and all 336 progressive frames with stereo AAC.

Run `check-go-vod-vaapi.py --kind mp4 --interrupt-progressive-allocation`
on the same stock package and fixture. After the first complete
fragment reaches the client, have the test observer deny both
allocation paths. Require both refusals in the active MP4 worker's
trace after hardware work. Require a truncated response with a
decodable prefix, a clean retry without the fault, and an exact
comparison of the triggering fragment and the decoded prefix.

Run `check-go-vod-vaapi.py --kind hls --interrupt-hls-allocation`
with the same observer and fixture. After segment zero decodes,
wait for the healthy rendition worker to pause with segment five
still pending. Deny both allocation paths and request segment five
once. Require empty HTTP 408, both refusals in the paused worker's
trace after successful hardware work, and worker exit. The same
client must recover the failed segment, a backward seek, and the
final segment via fresh hardware workers. Compare the original
segment zero and init byte for byte with the backward seek. Compare
the recovered segment five's decoded video and audio hashes and
timestamps with the no-fault `--hls-idle-seconds 1` control.

## Userspace completion-error recovery

Run the host-only `tegra-vic-faults` CTest. Its fake DRM
transport reports an accepted submit whose wait times out,
an ambiguous submit failure, and an allocation failure
before submission. Require the first two cases to poison
all participating planes and retain their mappings through
session teardown. Require independent buffers in a fresh
VIC session to submit successfully. A pre-submit failure
must leave the original session and buffers reusable.

Run the host-only `tegra-nvenc-faults` CTest for AVC,
HEVC and VP9 ambiguous submits, fence timeouts, and
completed jobs with invalid status. Require that ambiguous work
keeps its mappings and poisons participating backings.
A completed job with invalid status must retire the
encoder session without poisoning backings for
unresolved DMA. Check that a replacement session
produces the mock IDR again. The VA worker test also
reuses a previously populated coded buffer and a
PRIME output. Require an empty coded result after
the timeout, rejection of a P picture using the failed
reference, and publication after a fresh IDR.

In the VP9 cases require both luma and chroma reference
backings to reflect the failed completion state. The
VA worker must report an empty coded result and reject
the failed output as LAST. Require a new keyframe
followed by an accepted inter frame on the same context.
The fake payload tests driver state and packet assembly.

Repeat VP9 recovery in a host build with libvpx RTC
for CBR and VBR. A healthy keyframe with identical
settings retains its controller. After an encoder
timeout the recovery keyframe uses a fresh controller,
and the next inter picture retains that new controller.

In the VA worker JPEG case reuse the same source and
previously populated coded buffer. A mock ambiguous submit,
fence timeout, and invalid completion must each yield
an encoding error with no coded payload. Require the
next encode to produce the same parsed baseline JPEG.
Check that the per-picture mappings retire and the copied
input remains usable in the mock transport.

For JPEG decode, submit an ordinary 4:2:0 MCU through the
VA worker with fake NVJPG. After a good picture, test
an ambiguous submit, a timeout, a missing status, a
short scan-byte count without terminal stuffing and
an explicit decoder error. Require a failed surface,
no downstream VIC submission, and unchanged cached
JPEG tables. An abbreviated JPEG on the same surface
must then succeed and program both last-good quantizers.

For H.264, exercise ambiguous submit, timeout, missing status,
statistics-only status, and explicit firmware errors with and
without complete macroblock counters. Keep the job mappings
and reject another submission in that decoder for every failed
picture. Poison participating references only when completion is
ambiguous. Run valid progressive, MBAFF and PAFF pictures on
hardware to cover full-picture and field-adjusted counts.

In the VA worker test, queue a P picture and its VIC consumer
behind a held bootstrap wait. Require VIC to wait on that
picture's exact NVDEC threshold and finish its mock wait before
the decoder checks status. A valid status publishes both surfaces
with one VIC submission. With statistics-only status or an explicit
firmware error, reject both outputs. The statistics-only case also
poisons the prior participating reference. This test requires
headers that expose the absolute Host1x wait command.

For HEVC, inject an explicit firmware picture error with
and without complete block counters in the host NVDEC
test. Require the failed output and per-picture reference
mappings to retire immediately while the prior picture
remains usable. When submit is ambiguous, wait times out,
or status contains only statistics or no writeback, require
mapping retention and reference poisoning. The old session
must reject both inter and IDR pictures. A fresh session
must decode an IDR and a dependent picture.

For VP9 segmentation, exercise map creation, reuse and
a temporal update in the host NVDEC test. Check the
submitted temporal control, the previously committed
input map and the distinct destination map. Report
a completed decode error, an unresolved wait, or a reached
fence with statistics-only status after the mock writes the
destination. A completed error retires the mappings and
permits a fresh keyframe. The other cases retain mappings,
poison the actual input reference and require decoder
replacement even for a keyframe. At the VA worker boundary
require the failed surface and participating reference to
report errors, and a keyframe on a new context to succeed.
Confirm the next map reuse reads the newly committed map.

Run `va-prime-xavier DRM_RENDER_NODE --poll-copy` against
the installed release. For eight ordinary VIC jobs, make
a zero-timeout `vaSyncSurface2` call, then wait on the
same surface and poll it again. Require at least one
`VA_STATUS_ERROR_TIMEDOUT`, successful completion of
all eight waits, and exact exported pixels. In a traced
replay require exactly one successful VIC copy per
round. This checks the public client timeout boundary
during normal asynchronous work.

Run `tools/check-vaapi-completion-error` with the test observer
and a normal driver build. Exercise a four-picture AVC control,
then repeat with the first successful VIC wait reported to the
caller as EIO. Check that the original kernel wait succeeds,
the caller exits with its expected I/O error, no NVENC job is
attempted, and all traced channel mappings close. A fresh worker
must reproduce and decode the four control pictures. This gate
checks handling of an error at the userspace completion boundary.

Run the packaged Go-VOD harness with `--kind mp4
--cancel-concurrent-progressive --require-hardware-workers`.
Disconnect one client after its first complete fragment while a
second progressive worker submits hardware jobs. Require the
cancelled worker to exit, the second worker to submit jobs after
that exit, and each of the peer and same-client retry to return
all 336 matching pictures with stereo AAC. Verify the cancelled
prefix's encoded packets and decoded frames against the retry.

## Standalone fault reproducers for hardening

After functional acceptance, isolate each credible mechanism from a
prior hardware fault. Reduce the case to the fewest allocations,
commands and fences that still reach the suspected condition. Keep
a matched control and vary one input at a time. Record the kernel
and firmware identity, device maps and permissions, submitted geometry,
last successful fence, kernel timestamp and cleanup outcome. A
failure to reproduce under matched conditions leaves the cause open.

For application-side triage, run
`tools/report-tegra-completions WORKER_DRM_TRACE` on a
single worker's observer log. Compare accepted engine
submissions with exact syncpoint thresholds observed
by the waits. Keep kernel messages alongside the report.
A successful threshold observation does not prove that
the engine produced valid pixels. An unobserved exact
threshold can also mean a poll was omitted or a later
threshold covered multiple jobs. Use `--timeline` to compare
job timestamps with `journalctl -k -o short-monotonic` from
the same boot. In traces with observer diagnostics, use the
raw submit return for timing. The observer can delay its
final ioctl record until after an extra wait.

- For the VP9 segmentation fault, replay the eight-picture
  [incident control](references.md#standalone-vp9-segment-map-incident-control).
  The retained prefix includes the first temporal map update and
  the next reuse. Require exact software output with no diagnostic
  waits. In a separate snapshot run, use
  `tools/check-vp9-segment-history.py` to verify the submitted
  controls, mapping permissions, matched wait, and committed
  map identities and bytes. The archived fault trace supports
  permission comparisons without resubmitting the original gather.
  Isolating the historic trigger still requires evidence that varies
  permissions, initial state and reuse independently.
- For the 3834×2150 H.264 fault, run
  `tegra-vic-probe --uhd-upload DRM_RENDER_NODE full` and
  `tegra-vic-probe --uhd-upload DRM_RENDER_NODE cropped`. Each
  must submit exactly one VIC job using the 3840×2160 coded
  geometry and match the CPU-verified pixels including the
  padding. Compare the configuration and relocation fields with
  the archived incident and corrected traces. The
  [standalone run](references.md#standalone-corrected-uhd-vic-upload)
  qualifies the corrected upload. Isolating the historical trigger
  needs evidence that varies geometry and allocation independently.
- Track low-contiguous-memory failures separately. Reproduce allocation
  failure with a deterministic allocator injection and, on an isolated
  board, with a bounded reservation. Exercise fallback, retry and cleanup
  after releasing the reservation. Record CMA and DMA-BUF accounting
  alongside any return code and kernel evidence.

Compare suspected submissions with the engine submit guard and
use qualified ordinary workloads for live controls. On a fault
during ordinary work, stop the replay and preserve the trace,
completion observations, kernel log and available inventories.
For the traced AVC workload, the live retirement runner records
`worker.status` and `retirement.status` independently. A failed
worker or a logged media fault still gets a same-boot DMA-BUF
comparison once the worker exits and the kernel snapshot is
available. Require agreement between the observer and the raw
ioctl trace before interpreting the identity count. The pending VIC
copy uses only the export observer and needs completed rounds
to correlate destination identities.
Run sustained concurrent workloads against the hardened driver
after the incident controls. Retain the same output and teardown
comparisons used in the [qualified soak](references.md#repeated-concurrent-transcodes-on-the-hardened-module).
Physical retirement after a genuine stall remains open until a
live before/after record establishes that result.

## Direct CPU mapping of engine-written NvMap surfaces

Qualify the prototype on a known single-object, pitch-linear surface.
Record the actual allocation policy; the cpu_read allocator has fallbacks.
Check the reported FourCC, visible dimensions, offsets and pitches against
the backing length, including the final visible byte of each plane.

- Write two distinct patterns with the engine into successive uses of the
  surface. Read and verify every visible byte each time. Warm the CPU cache
  by reading the first pattern before the engine produces the second.
- A read map must observe successful producer completion and a successful
  DMA-BUF START before exposing a pointer. A write map must also exclude
  outstanding readers. Hold the backing and its access reservation for the
  whole mapping interval, including through other local aliases. Decline
  direct mapping when the backing lifetime or ownership cannot be enforced.
- Match START and END direction. Honor explicit read/write flags and use
  read-write for a legacy map with unknown intent. Report an END failure to
  the caller and keep the affected backing unavailable for engine reuse.
  Cover START and END failures with host tests.
- Verify competing submissions, repeated mapping, image/surface destruction
  and reuse. A derived image retains the promised backing and same-surface
  GetImage/PutImage report surface busy while that image exists. Ineligible
  layouts must remain usable through the existing image transfer path.
- Time a real CPU consumer reading the pixels, including its synchronization.
  Report whether the run used cacheable backing and whether detiling or a
  copy occurred. Keep mapping latency separate from pixel-consumption time.

## Xavier performance work queue

NVENC and NVDEC session placement are qualified on both physical instances.
The private NV12 derived-image A/B answers the endpoint-copy question for
that case. The cacheable allocation preference is on main. The optional
direct-mapping implementation remains on the research branch for an
application that specifically requires it.

Both items from this queue are qualified on Xavier NX for private
8-bit NV12 HEVC Main inputs:

1. Upload and VPP producers prepare the encoder footprint without the
   former visible-frame padding pass. Check output bytes, the VIC job
   count and split-PRIME behavior against the serial implementation.
2. For consecutive eligible uploaded P pictures on the same session, the
   worker prepares one queued input into a separate tiled allocation while
   NVENC consumes the current input. Confirm that the next VIC submission
   falls inside the independently observed current encode interval. Check
   a cancelled worker and retry, a failed producer, failure of the
   following VIC preparation, and ordinary fallback under memory pressure.

Use `tools/benchmark-hevc-input-lookahead.py BASELINE_DRIVER_DIR
CANDIDATE_DRIVER_DIR NEW_OUTPUT_DIR` for the two-stream A/B. Supply
`--observer` with an encoder-fence-enabled observer build for a separate
traced control. First-output timing, the stream sweep, and the exact
scope of the production fast path are recorded in the
[lookahead results](references.md#one-picture-hevc-main-input-lookahead-on-xavier).

For the shared NVENC input slots, run
`tools/benchmark-nvenc-staging.py CONTROL_DRIVER_DIR CANDIDATE_DRIVER_DIR`
on Xavier. Repeat with `--streams 2` for independent sessions. The harness
compares encoded bytes after each pair and writes individual timings as JSON
lines. In a separate trace, count VIC submissions between NVENC submit return
and the worker observing the current encode fence. Run the NVENC fault tests
for stale source identity, slot reuse, allocation refusal and producer errors.
See the [cross-codec results](references.md#shared-nvenc-input-staging-on-xavier-nx).

For a matched performance comparison, report first pre-mux packet latency
and whole-process aggregate fps separately. Keep the same input, frame count,
codec settings and stream count within each pair, and alternate backend order.
A 0.5% difference warrants checking the paired distribution and the trace.
A small difference that changes sign can qualify as comparable when the
timing boundaries agree and the trace exposes no actionable extra work.
Record any reproducible copy, wait, allocation or sustained rate deficit
even if a short run hides it. The [Xavier qualification](references.md#profiling-the-remaining-xavier-nvmpi-leads)
includes an example and a separate comparison of fragmented delivery.

### Xavier NV12 readback release, 2026-12-09

Driver `3389731adef9` was packaged on the pinned stock ARM64 Go-VOD image.
The packaged and deployed module matched the board-tested SHA-256. The
native suite passed 29/29 and the mixed-worker test passed 20 further
consecutive runs. Writable NV12/P010 image snapshots passed the padded
and tight-width, source-reuse, destruction and re-upload checks.

The packaged six-worker mixed transcode test completed six rounds of
VP9 → VP9, AVC → HEVC (including B pictures), and 12-bit 4:4:4 HEVC → AVC,
with two workers per pair. Each of the 36 encodes produced 96 frames and
matched the serial encoded bytes and independently decoded frame hashes.
All workers passed GEM, channel mapping, channel and syncpoint release
checks. A separate eight-round readback test ran four simultaneous workers
per round. All 32 complete pixel hashes matched the preceding driver
(1,920 NV12 frames and 768 P010 frames).

In isolation, the daemon served by installed Memories passed five HLS
interval checks, progressive playback of 336 frames with stereo AAC, and
the hardware submission checks. After switching the live Compose service,
a synthetic file fetched through the configured Memories bridge yielded a
decodable 854×480 H.264 segment with 72 frames. The live FFmpeg worker was
observed requesting VA decode and H.264 VA encode. The host-local image is
`localhost/go-vod-tegra-vaapi:3389731adef9`. The deployment kept the original
Go-VOD image and a copy of the prior Compose recipe for rollback.

The Xavier run directory under `paired-media-profile/three-XCEGQw` is
`selected-readback-kWPCL3`. It contains the per-worker traces, pixel hashes,
package and live module digests, HTTP test results, and the deployment diff.
The [readback decision and follow-up cases](benchmarks/xavier-profile-followup.md#release-decision-and-cases-to-revisit)
describe the scope of the optimization.

### Fractional frame rate and HLS segment alignment

On the Xavier production image, a 1920×1080 H.264 source with reported
average rate 5015400/167303 (29.978 fps) exposed a Go-VOD playlist timing
mismatch. With a three-second segment target and fixed GOPs enabled,
Go-VOD truncated the average rate to 29 and passed `-g 87 -keyint_min 87`.
Its client-facing VOD playlist advertised 3.000 seconds per full segment.
A 13-second isolated replay on the same input measured:

| Encoder | Fixed 87-frame GOP, first segment | Time-based keys, first four segments |
|---|---:|---:|
| Software libx264 | 5.438767 s (163 frames) | 3.003 s each |
| Tegra H.264 VA-API | 5.805800 s (174 frames) | 3.003 s each |

VA-API produced a keyframe at 2.902900 s, before the first HLS cut was
eligible. The next keyframe at 5.805800 s started the second segment.
Software produced an earlier keyframe at 2.535867 s. Even setting its GOP
to 90 frames yielded a first segment of 5.538867 s. Use timestamp-based
keyframe requests for this precomputed VOD playlist. Live playback-path
checks verified three consecutive 90-frame segments with continuous PTS
after setting `memories.vod.use_gop_size=false`. Safari's internal player
error was unavailable. [FFmpeg HLS muxer](https://ffmpeg.org/ffmpeg-formats.html#hls-2)

### 480p portrait HLS bandwidth investigation

A 1920×1080 HEVC source with rotation metadata produced correctly timed
three-second segments, while the 480p VA-API stream required about 25.4 Mb/s
over its first 12 seconds. The first four sizes from an isolated replay
matched the live HTTP responses byte for byte in length. The production
command used `h264_vaapi -global_quality 25` without a bitrate limit.

| Mode on the same frames and rotation | First segment | First 12 s (Mb/s, audio and container included) |
|---|---:|---:|
| Production VA-API quality 25 | 10,662,834 bytes | 25.44 |
| VA-API CBR, 2.5 Mb/s video target, 5 Mb buffer | 901,531 bytes | 2.62 |
| Software libx264 CRF 25 | 1,786,292 bytes | about 5.3 |

Separate access-log retries included HTTP 500 and a Go-VOD health callback
timeout. The logs did not establish a single cause for those errors.
A per-rendition rate budget is a candidate for slow-link playback. Check
visual quality across representative content before selecting the budget.

### Portrait orientation with VA-API surfaces

A 1920×1080 HEVC input carrying a portrait display matrix was decoded,
scaled and H.264 encoded using the production Go-VOD image. Explicit
hardware rotation (`-noautorotate -display_rotation 0` and
`transpose_vaapi=1` after scaling) produced a 480×854 HLS stream.
With automatic rotation and the same hardware decode and scale, FFmpeg
exited successfully but produced 854×480 with no output rotation matrix.
Both first segments decoded. On this path keep the Memories streaming
transpose workaround enabled and leave forced software transpose disabled.
FFmpeg's automatic input-filter setup skips hardware pixel formats when
selecting rotation filters; the explicit VA-API transpose works.
[FFmpeg filter setup](https://github.com/FFmpeg/FFmpeg/blob/master/fftools/ffmpeg_filter.c)
