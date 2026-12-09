# Reference material and evidence

## Official sources

| Source | Use |
|---|---|
| [Linux Tegra DRM overview](https://docs.kernel.org/gpu/tegra.html) and [Tegra DRM UAPI header](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/drm/tegra_drm.h) | Host1x channels, GEM, maps, gather and relocation records, syncpoints and fences. Use the header matching the running kernel for actual calls. |
| [Linux Tegra NVDEC implementation](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/tegra/nvdec.c) and [NVENC device-tree binding](https://github.com/torvalds/linux/blob/master/Documentation/devicetree/bindings/gpu/host1x/nvidia,tegra210-nvenc.yaml) | Driver and engine instantiation, firmware and SoC evidence. The device-tree binding alone does not establish an openable NVENC channel. |
| [Original NVIDIA submission](https://lwn.net/Articles/868869/) and [NVIDIA engine references](https://github.com/NVIDIA/open-gpu-doc/tree/master/classes/video) | Public engine programming definitions and provenance for the example driver. |
| [NVDEC firmware picture structures](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h), [NVENC firmware structures](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h) and [NVIDIA VIC types](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/vic_ceb6_types.h) | Method and parameter reference. The cited VIC header is for VIC 5.1 and the current encoder header spans multiple classes. Match structures to the actual Tegra194 firmware using the reference backend and captures before adopting any layout. |
| [NVIDIA MMAPI sample inventory](https://docs.nvidia.com/jetson/archives/r36.4/ApiReference/group__l4t__mm__test__group.html), [decoder](https://docs.nvidia.com/jetson/archives/r36.4/ApiReference/l4t_mm_00_video_decode.html) and [encoder](https://docs.nvidia.com/jetson/archives/r36.4.3/ApiReference/group__V4L2Enc.html) | Vendor behavior and working queues, settings and fixtures for comparison. Check the [Xavier-era R35 inventory](https://docs.nvidia.com/jetson/archives/r35.6.2/DeveloperGuide/SD/Multimedia/AcceleratedGstreamer.html) as well as what the board actually runs. |
| [Linux stateful decoder](https://docs.kernel.org/userspace-api/media/v4l/dev-decoder.html), [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) and [libva driver contract](https://intel.github.io/libva/index.html) | Reordering, buffer ownership, application-visible readiness and threading. |

## Other implementations

| Reference | What it contributes |
|---|---|
| [Tegra VA-API driver at 49a56d3](https://github.com/cyndis/vaapi-tegra-driver/tree/49a56d392a21ef3ff9ed848b6b98293572d14eba) | Concrete Host1x NVDEC and VIC sequences. The layer split is useful. Its append-only object registry, no-op destroy callbacks, shared per-engine reference and scratch state, and partial initialization require different ownership and synchronization in this implementation. |
| [Qualcomm VA-API driver](https://github.com/radxa-pkg/qcom-va-driver) and [VA/V4L2 support matrix](https://github.com/Halhadus/va-v4l2/blob/main/docs/support.md) | Capability and test structure, stateful header reconstruction and display-order limitations. The direct engine design can submit parsed VA picture metadata without reconstructing the full MMAPI input. |
| [Desktop NVIDIA VA-API driver](https://github.com/elFarto/nvidia-vaapi-driver) and [NVENC VA-API architecture](https://github.com/nitkanikita21/nvenc-vaapi-driver/blob/main/docs/ARCHITECTURE.md) | Source-level examples of VA picture translation, output buffer completion, synchronization and DMA-BUF ownership. Desktop CUDA and Video Codec SDK calls are platform-specific. |
| [Qualified Jetson nvmpi source](https://github.com/danhansen/jetson-nvmpi/tree/9ebc1da259420a9a8e4adbf86574a63707bf1322) | Known behavior on the board, reference fixtures and split between CPU, pitch-linear and decoder capture surfaces. |

## First Xavier capture

The trace is under `~/Containers/recognize-backend/state/vaapi-tegra-review/mmapi-20261205T172058Z/`. It used kernel `7.3.1-200.xavier2.fc45.aarch64` and Go-VOD Jetson r6 manifest `sha256:69e8600ccff3c4a0a60eb4296000b522db29f987f672a2913c8b263137051ee7` with generated 320×240 NV12 input.

- Encode generated a 10,829-byte H.264 stream. The V4L2 layer requested a 320×240 H.264 capture plane and an NM12 input plane. It negotiated a 512-byte plane stride and V4L2 MMAP buffers. It queued buffers, drained output, issued STREAMOFF on both planes, and released the queues.
- The lower syscall trace shows successful Tegra channel opens, PRIME imports, channel mappings and submissions via DRM ioctl number `0x54` with a 72-byte argument. Strace sometimes labels driver-private DRM ioctl numbers with the wrong driver family. Use the actual DRM node, request number and matching ABI structures.
- The first round-trip hardware decode of the small raw stream initialized and reached EOS, but produced no frames. Its checksum file contains only a header. Keep it as a diagnostic. The planned known-good fixture capture and software validation are separate.
- Strace observes the gather data pointer only. The next capture should record userspace gather words and relocations and associate them with channel IDs and syncpoints. Root-only tracefs was unavailable through noninteractive sudo on this host.

## Gather capture and independent verification

The second capture is under `~/Containers/recognize-backend/state/vaapi-tegra-review/drm-20261205T172616Z/`. The observer associates submissions with file descriptor and channel context. Context IDs are scoped to a DRM file and repeat across files.

- Each eight-frame H.264 run produced 8 NVENC jobs across classes 0x21 and 0x22 and 8 VIC jobs on 0x5d. Most encoder jobs requested two syncpoint increments, while one requested one. The public submit record is 64 bytes on this system. The vendor used a 72-byte request, with all eight extra bytes zero in these captures.
- The 12-frame HEVC decode matched software checksums exactly. The hardware process submitted 24 jobs across NVDEC classes 0xf0 and 0xf5 and 19 VIC jobs. The engine may queue more work than the number of frames FFmpeg writes.
- The FFmpeg forced-keyframe attempt at frame three produced an identical bitstream to the baseline. It did not exercise a distinct forced IDR through the vendor API. The direct MMAPI control must be called and verified independently.
- Gathers, relocation descriptors and returned syncpoint values are captured. Firmware configuration and status buffer contents remain to be captured and tied to those jobs. A capture of the gather alone cannot establish the firmware picture ABI.

## Verified direct submission and reference runs

- The independent transport probe opened NVDEC (0xf0, 0xf5), VIC (0x5d) and NVENC (0x21, 0x22) on the Xavier render node. All reported version 0x19 and capability flags 0x1. The 64-byte public ioctl accepted a two-word Host1x gather on each class, and each returned completion threshold was reached. The gather advanced the job's own syncpoint and performed no codec work. See `direct-submit-probe.log` in the second capture directory.
- Safe observer captures are in `~/Containers/recognize-backend/state/vaapi-tegra-review/safe-drm-20261205T173209Z/`. The full submit ioctl arguments and referenced gather/relocation arrays are logged. The read-validation checks reported no unreadable records in this run.
- The direct MMAPI utility verified H.264 Main baseline output at picture 0 and forced keyframes at pictures 0 and 3. Each decoded to eight frames. Its HEVC Main10 path produced eight 320×240 frames reported as yuv420p10le. These are vendor reference outputs for the eventual driver comparison.
- Configuration and status buffer contents, per-variant firmware identity and an independent codec job remain open. No VA driver capability is qualified by the transport probe.

For repeat runs, build the observer and reference utility with CMake. Set `NVMPI_REFERENCE_INCLUDE` to an include directory containing `nvmpi.h` from the pinned nvmpi revision. Run `tools/capture-reference BUILD/libtegra-drm-observe.so BUILD/mmapi-reference-encode HEVC_FIXTURE NEW_DISK_OUTPUT_DIR` on Xavier. The reference HEVC fixture used here has SHA-256 `3ec0aa675395a96627b683fc8bf5d70e2954aa4366594af054774cb61d59eda5`.

## Reproduced captures and firmware inventory

The complete capture script passed at `~/Containers/recognize-backend/state/vaapi-tegra-review/reproduced-20261205T173911Z/`. Its manifest contains the input, tool and reference fixture hashes. The three encoder workloads produced eight pictures each. The hardware and software HEVC checksum files matched. Each encode recorded 16 gathers, and the decode recorded 43. The trace has PRIME imports and channel mappings for following a relocation to a specific DMA-BUF. Main10 stream signaling and decoded pixel format are verified. The separate Main10 precision test remains open for the new driver.

The local Fedora package is `linux-firmware-20261019-1.fc45.noarch`. These are hashes of the installed firmware files after decompression. The loaded `tegra_drm` module declares the corresponding paths. The hashes identify installed inputs and do not establish which firmware picture-structure variant a job used.

| Installed firmware | SHA-256 |
|---|---|
| `nvidia/tegra194/nvdec.bin` | `925f5397e44f577c6d9f6f7f5c8784ed5f73a9d9d5ebbfc012b3e7526ae600af` |
| `nvidia/tegra194/nvenc.bin` | `51722f734e7178dc11901645b3f8bc69b6775cfd6ff4b5b947b80edcc8d1cff5` |
| `nvidia/tegra194/vic.bin` | `06d588f7fb7abc27c61add78299b2b858aeff3a6589bbb2e354e39aec5f323d4` |

In these vendor encoder jobs, gather methods 0x0710, 0x0718 and 0x071c match the published picture setup, status and coded output methods. The relocation records identify the buffers and offsets. The next capture needs a bounded read of the setup range before submitting and of the status range after observing the actual completion. Track the file, channel, GEM and DMA-BUF lifetimes through reuse. Prefer capturing existing host mappings for synthetic tests and record any missing range explicitly. [Published NVENC methods](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/clc5b7.h)

The updated active probe verifies Tegra194 SoC ID 25 and channel version 0x19 and stops after an uncertain submit or failed wait. It passed all five classes again. The output is saved as `direct-submit-reviewed.log` in the gather capture directory.

## Direct VIC and attributed firmware payloads

NVIDIA's libdrm example explicitly selects VIC 4.2 when the kernel reports channel version `0x19`. Use the VIC 4.2 alpha field and slot layouts. The older Tegra VA example's VIC 4.1 label is unsuitable as an ABI discriminator. [libdrm version dispatch](https://raw.githubusercontent.com/NetBSD/xsrc/trunk/external/mit/libdrm/dist/tests/tegra/vic.c) · [VIC 4.2 fields and methods](https://raw.githubusercontent.com/NetBSD/xsrc/trunk/external/mit/libdrm/dist/tests/tegra/vic42.h)

The first direct real-buffer jobs passed on the Xavier render node with `tegra-vic-probe`:

| Operation | Verified result |
| --- | --- |
| ARGB fill and rectangular overlay | All 2,048 visible pixels matched exact colors, and all 4,096 bytes beyond the image extent retained their sentinel |
| Pitch-linear NV12 copy | All visible luma and UV bytes matched the source with 256-byte input pitch and 512-byte output pitch |
| NV12 2× downscale | All 24 luma and 8 Cb/Cr interior markers matched at the expected output positions. The trailing guard stayed unchanged. |

The reviewed result is recorded in `drm-20261205T172616Z/direct-vic42-reviewed.log` under the disk-backed trace directory. CPU and engine access reserve native GEM backing without holding a thread-owned mutex for the duration of the operation. A submission or completion error poisons both participating backings, including after the session is destroyed. PRIME import aliases and concurrent access through a VA frontend remain separate acceptance rows.

The firmware snapshot run `payloads-20261205T174848Z` contains 92 setup snapshots and 52 status snapshots, with no unreadable payload. Attribution was subsequently strengthened by retaining each mapping's DMA-BUF export, checking outstanding overlapping statuses, and logging the raw submit return before the diagnostic completion wait. Both H.264 workloads and the HEVC Main10 workload passed the stricter per-job checks in `payloads-20261205T175205Z` and `payloads-20261205T175247Z`. Each encoder run returned exactly eight pictures, split across the two encoder classes with the low status word matching the picture index. Each setup begins with `0xc5b70006`, which the NVIDIA headers identify as the NVENC 7.0 structure family. [NVIDIA NVENC ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h)

The initial stricter whole-workload check failed. Each HEVC decode run produced 12 frame hashes identical to software, but each trace had one NVDEC1 gather whose prefix did not contain all expected named methods. The first run lacked an attributable setup snapshot for that job. The second lacked an attributable status snapshot. Both incomplete runs remain archived. The [whole-workload recapture](#complete-vendor-reference-recaptures) accounts for all decoder payloads in three later runs. The serialized status capture deliberately changes scheduling and is unsuitable for measuring vendor submission latency. Use the original observer pass for timing.

## First libva frontend and H.264 reference coverage

Stock Fedora FFmpeg 9.0.2 used libva 1.24 and the new driver on Xavier. The eight-frame upload/download round trip matched the input byte for byte. The ordinary `scale_vaapi` filter on eight frames passed all per-frame luma and chroma marker checks. The manifest, exact NV12 results and libva traces are in `~/Containers/recognize-backend/state/vaapi-tegra-review/va-check-20261205T180706Z/`. The trace shows the queued pipeline reaching `vaEndPicture` rather than bypassing VideoProc. Both the default scaling selector and FFmpeg's HQ hint use VIC's native filter in this implementation. The evidence establishes the marker results and does not compare quality settings on boundary samples.

A direct libva test passed capability bounds, a pair of dependent queued jobs on independent context IDs, optional zero-timeout polling, early destruction of context and surface IDs, and byte-for-byte readback after the remaining destination synchronized. See `frontend-1c2292f/va-client.log` under the same evidence directory. CPU staging and the direct GEM to VIC submission are qualified. DMA-BUF VA imports, color transformations, rotation, and codec entry points remain unqualified.

Known-good H.264 Constrained Baseline, Main and High streams were observed in `h264-decoder-20261205T180226Z/`. Each vendor hardware run delivered 12 frames whose checksum file matched software exactly. Each run recorded six jobs per decoder instance with setup and status snapshots, and 12 VIC jobs. In the Baseline initial job, method `0x400` carries control `0x2053`, method `0x200` selects application ID 3, method `0x404` refers to setup, and `0x424` refers to status. Methods and relocations are saved in the raw gather traces. The vendor uses block-linear reference surfaces and sector-layout relocations. Reproduce the programmed format and verify decoded output rather than assuming a captured picture configuration also works with a pitch-linear relocation.

The 2021 Tegra example's H.264 structure compiled to 764 bytes. Its DPB table starts at offset 192 with 16-byte records, luma pitch is at 140, and 4×4 and 8×8 scaling lists begin at 448 and 544. The matching prefix can be checked against the captured H.264 payloads. Recent NVIDIA public headers contain additional fields. Compare bytes and firmware version before selecting any later part of the structure. The driver uses an independent, bounded slice assembler and the verified Tegra194 prefix.

## Direct H.264 sequence and reference decoder correction

The new NVDEC backend submitted progressive H.264 jobs through Tegra DRM on Xavier and detiled them through the new VIC backend. The first Baseline, Main and High IDRs each reconstructed 3,600 macroblocks with no firmware errors and matched software byte for byte in Y, U and V. The full Baseline fixture matched software for all 12 displayed frames. These are direct-decoder results given typed metadata from the fixtures, before libva H.264 submission is connected.

All 36 frames in `h264-decoder-20261205T180226Z/final-check-c7db6ac/` match both pinned references after deinterleaving NV12 to planar Y/U/V for the archived frame digests. The earlier Main/High B-picture discrepancy came from the Fedora FFmpeg package's OpenH264 decoder. Its B-picture output differed from both pinned references. The direct gate `tools/check-h264-direct` now requires an explicit FFmpeg binary with its native H.264 decoder, verifies input and oracle hashes, and records binary identity. The new native software output matched all 36 pinned frame hashes. Two reruns under the current host load intermittently failed to allocate a Tegra GEM buffer during standalone Main decode. The kernel reported about 11 MiB free CMA before the second attempt. The original completed output and the separate VA-API qualification below preserve evidence of exact Main decode. The allocation failure remains open under memory-pressure acceptance.

The first direct Baseline IDR initially had exactly swapped chroma after VIC conversion. The before-and-after captures demonstrate that the directly created decoder backing is interpreted correctly as UV. Match the actual programmed format and oracle. The observed vendor VIC source format alone did not predict which interpretation our independently allocated and programmed surface needed.

| Controlled comparison | Result |
| --- | --- |
| Direct versus vendor first differing Main B setup | All 1,024 bytes matched |
| Main compressed bytes in the firmware buffer | All 12 independently assembled streams matched the vendor bytes, including the three-byte start code and both terminators |
| Main firmware slice table | Vendor uses the one valid position and leaves the next word zero. Matching that did not change the B-picture result |
| NVDEC PICTURE_INDEX | Vendor increments this on every submitted picture, independently of H.264 frame_num. Matching it did not change the B-picture result |
| B reference map permissions, previous display binding and delayed readback, unused slot aliasing | Each produced the same Main difference counts |
| Vendor versus direct COLOC slot one after the preceding P-picture | All 235,520 bytes matched. SHA-256 `6397e9732baf366dcf152067ab5d12028e82bb7453765a61539b1d5c29a7454d` |
| Vendor scratch backing size and sharing | At tested geometry COLOC 1,179,648 bytes for five slots, MBHIST 12,288, HISTORY 49,152, histogram 4,096. Both vendor engine classes share these four backing identities |

Raw evidence is under `~/Containers/recognize-backend/state/vaapi-tegra-review/h264-decoder-20261205T180226Z/`. The engine/register and firmware ABI references are [NVIDIA class C5B0](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b0.h), [NVIDIA NVDEC picture data](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h), and the independent [Tegra H.264 FFmpeg patch](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328563.html).

## Independent VA-API H.264 acceptance

`tools/check-vaapi-h264` passed all three progressive 1280×720 H.264 fixtures on Xavier using libva 1.24 and the upstream FFmpeg 9.0.2 native H.264 decoder. Each run had 12 successful VA `EndPicture` callbacks, 12 successful NVDEC submissions, and 12 frames exactly matching both pinned decoders in display order. The gate checks the DRM class using the open channel's file and context pair, including channels that reuse a closed context ID.

The manifests, FFmpeg build configuration, VA call traces, raw DRM submissions and frame outputs for module revision `2ea1f39` are saved in `~/Containers/recognize-backend/state/vaapi-tegra-review/va-h264-20261205T184351Z/`. The VPP run `va-check-20261205T184322Z` passed eight exact round trips, eight scaled frames and the VA object lifetime smoke test. This run used progressive 8-bit 4:2:0 at 1280×720. The next section records geometry and crop qualification.

## H.264 geometry and cropping on Xavier

The vendor firmware and relocation captures are in `~/Containers/recognize-backend/state/vaapi-tegra-review/h264-geometries-20261205T184611Z/`. All nine geometries agree with a tiled pitch aligned to 64 bytes and a chroma offset rounded to 128 KiB after the GOB-padded luma. MBHIST, HISTORY, and the page-rounded COLOC allocation agree with the Tegra formulas in the FFmpeg development patch. Mesa NVK agrees on COLOC and MBHIST and uses a different HISTORY formula. The vendor trace establishes GOB settings at coded heights 128 and 240. The direct driver passed fixed-width boundary tests at coded heights 128 and 144. [FFmpeg Tegra H.264 formulas](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328563.html) · [Mesa NVK H.264 scratch sizing](https://chromium.googlesource.com/external/gitlab.freedesktop.org/mesa/mesa/+/6c0d9c5a79f7bfc036f29fc4cc5af19836292889/src/nouveau/vulkan/rust/video/decode/h264.rs#53)

All four macroblock-aligned vendor fixtures matched native software decoding. Each of the five cropped fixtures differed. The vendor VIC trace shows the full coded source being scaled to the visible destination, such as source columns 0–863 mapped to destination columns 0–853 for 854×480. The direct driver preserves the coded reference and applies the source rectangle supplied by the VA client. Native FFmpeg's visible output is the oracle for cropped fixtures.

`tools/check-vaapi-h264-geometry` generated 12 four-frame inputs and passed both NVDEC-to-download and NVDEC-to-VIC-to-download for each. Each path matched the software output byte for byte and logged four successful submits on each engine. The gate reasserts the fixtures’ limited range and requires four VA processing parameter buffers in the VPP path, so FFmpeg cannot qualify through its same-size passthrough. The asymmetric SPS fixture crops eight pixels from the left and six from the top. FFmpeg's standalone download chain applies those offsets with an explicit software crop filter. The VA processing chain forwards the source rectangle directly. The same driver passed all 36 frames in the three-profile regression and the libva SDK's nonzero-origin NV12 crop check.

Evidence for driver revision `59c5585` is under the trace workspace in `va-geometry-final-20261205T193612Z/`, `va-h264-final-20261205T193612Z/`, and `va-check-20261205T193609Z/`. Tested decode includes progressive 8-bit 4:2:0 through 1920×1080 visible with 1920×1088 coded. Resolution changes within a stream, sustained and concurrent decode, larger pictures, and encode remain open.

## NVENC output and status evidence

`nvenc-status-evidence-20261205T193045Z/` contains hashed sources and per-picture measurements for 24 separately decoded vendor packets across H.264, H.264 with a forced IDR, and HEVC Main10. Each of the one-slice firmware bit counts equals the Annex B VCL NAL length, including its start code. The H.264 last-valid-byte field also equals the VCL byte count. The HEVC Main10 records have zero there despite valid packets. The vendor stream's AUD and codec parameter sets are outside the firmware-produced interval.

All 24 known-good vendor records have the raw word `0x2` at status offset four. This value needs interpretation for Tegra194 before it can gate output. These records cover zero bitstream start offsets and one slice per frame. [NVIDIA encoder status definitions](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h)

## Contiguous allocation and cropped Main/High

The unchanged standalone direct-decoder binary passed all three profiles in `direct-memory-recheck-20261205T193329Z/`. The host reported 16,724 KiB of free CMA before the run and 18,272 KiB after it. Prior failing runs reported `ENOMEM` from `DRM_IOCTL_TEGRA_GEM_CREATE` with lower free CMA, despite several GiB of host memory available. These observations identify the failed allocation step. They do not identify which other allocation held the pages or establish a fixed CMA threshold.

The driver now reports allocation errors distinctly and reuses same-session setup, slice, status and compressed-input GEM buffers after confirmed completion. Growth retires the old compressed buffer before allocation. A pre-submit failure leaves the existing DPB valid. An unresolved submission still forces session reset.

In `va-cropped-b-and-allocations-20261205T193612Z/`, upstream FFmpeg decoded and processed 854×480 Main and High with four configured references. Each fixture had one I-picture, six P-pictures, and seventeen B-pictures. All 24 frames per profile matched native software byte for byte through verified VA VideoProc. Each profile dropped from 127 to 35 GEM creation ioctls compared with driver revision `b5c9af9`. This count measures allocation churn, not throughput. Source fixture hashes and the generator build are recorded in `h264-cropped-b-frames-20261205T193454Z/`. Fault-injected recovery and sustained concurrent memory-pressure tests remain open.

## First direct NVENC encode

The synthetic vendor runs in `nvenc-setup-tables-20261205T195954Z/` captured the complete 8 KiB H.264 setup, including its slice, motion, mode-decision, and quantization tables. The first picture has 47 gather words, 11 relocations, and one completion increment. The vendor maps separate 128 KiB input luma and UV objects, with both chroma methods pointing to the same UV object, and uses separate reconstructed luma and UV objects. The bitstream GEM is 233,472 bytes with 230,400 declared usable. The vendor H.264 output and its packet sizes repeated. This capture has an incomplete HEVC VIC setup attribution. See the later [whole-workload recapture](#complete-vendor-reference-recaptures). [Public C5B7 methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b7.h)

The first independently generated CQP setup timed out after DRM accepted submission. The host1x watchdog saw the ready threshold unchanged. The vendor encoder subsequently completed eight frames. A digest-pinned replay of the synthetic IDR setup produced a valid 69-byte IDR directly through the public DRM submission interface. Changing only the encoder method to constant QP produced 57 bytes. That isolated support for CQP and the direct path before qualifying independently constructed setup tables. The two diagnostic traces are in `frontend-7b49701/` and `frontend-f07335b/`. The retained probe generates its own setup and headers.

`tools/check-nvenc-idr` passed three independent sessions with revision `ca31285`. Every session submitted one job on class 0x21, produced the same 78-byte Main-profile Annex B stream with a 57-byte NVENC IDR, and decoded exactly in native FFmpeg. All luma samples were 96, U samples 88, and V samples 160 at 320×240. See `nvenc-independent-acceptance-ca31285-20261205T201038Z/`. This proves the first direct H.264 constant-QP IDR and chroma order. Spatially varying input, NV12 upload and co-located scratch across pictures, VA-API coded buffers, packed headers, additional formats, and timeout resource retirement remain open.

## VIC upload and same-session NVENC

The existing vendor stack configures VIC's encoder input output as one GOB-height code and a 320-byte pitch, then binds the output as separate sector-layout luma and chroma surfaces. The direct encoder uses one GEM with disjoint luma and UV intervals and a 128 KiB chroma offset. Its VIC upload uses NV12 on both sides. The 320×240 round trip in `frontend-ccbff1c/vic-tile-check.log` matched every visible byte, including asymmetric chroma and row and column patterns crossing GOB boundaries.

The direct NVENC session now owns its channel, syncpoint, setup and output workspace. Each submission uses its own retained input mapping. The patterned run in `nvenc-patterned-ccbff1c-20261205T201643Z/` verified three VIC uploads and three NVENC submissions on one session. The three independently decoded access units matched the concatenated stream in order. All 230,400 luma samples matched the input. Peak errors were four levels for U and two for V, with plane mean errors at most 0.631 and 0.425 respectively. The input sequence alternates two spatial patterns and returns to the first pattern on the third IDR. The three-session flat regression in `nvenc-upload-flat-ccbff1c-20261205T201642Z/` still produced exact output in all planes.

The generated stream has one SPS, PPS and IDR per picture. The firmware picture index advances independently of the H.264 IDR picture ID and maps remain pinned until operation completion. Diagnostics using captured raw setup bytes were removed from the current probe after the independent setup passed. The result qualifies IDR sequencing and the tested input layout. Inter prediction, reconstruction export, and VA coded-buffer lifetime and error behavior require separate qualification.

The reviewed encoder revision `ebcea85` keeps the tiled backing private to the session across upload and encode and rejects duplicate consecutive IDR picture IDs. Packet copying follows retirement of the completed hardware job. The exact flat and patterned results repeated in `nvenc-upload-flat-ebcea85-20261205T201849Z/` and `nvenc-patterned-ebcea85-20261205T201850Z/` after these fixes. The VA module's VIC crop and progressive H.264 decode regression also passed in `va-check-20261205T201738Z/` and `va-h264-vic-output-regression-20261205T201741Z/`.

## VA H.264 encode and connected hardware pipeline

Revision `6b8ec29` passed the stock Fedora FFmpeg 9.0.2 `h264_vaapi` encode test on Xavier. The path accepts the qualified 320×240 Main level 2.1 CQP single-slice IDR configuration and generates its headers. FFmpeg supplies POC type 2, omits PPS deblocking-control signaling, and asks for IDR ID zero on each picture. The driver handles those settings, preserving valid requested IDs and repairing repeated consecutive IDs. The SPS trace confirms 4:3 SAR and a timing scale of 48 with a tick of one for 24 fps. Three NVENC and three VIC jobs were verified. Native software decoded all three outputs with exact luma and peak chroma errors of four U and two V levels. See `va-nvenc-accepted-6b8ec29-20261205T202927Z/`.

The SDK test in the same directory queued three jobs from a shared input, retired the context before waiting, checked an undersized coded buffer failed sync and map without returning a partial packet, and remapped successful packets to verify stable bytes. It also verified the input and reconstructed surfaces with sentinel-filled NV12 images. The VPP test and all 36 frames of the three-profile decode regression passed. Forced waiter/reuse contention and patterned reconstruction equivalence remain separate hardening cases.

`tools/check-vaapi-transcode` qualified the single-process FFmpeg path at `va-transcode-20261205T203031Z/`. A synthetic 640×480 H.264 input decoded through NVDEC, scaled to 320×240 through VIC, then passed through VIC upload and NVENC. The DRM trace contains three NVDEC, six VIC, and three NVENC submissions. Native software decoded all three outputs with exact luma, peak chroma errors of four U and five V levels, and plane mean errors below 0.7. The test binary is FFmpeg 9.0.2 configured with the native H.264 decoder and encoder-side VA API enabled. The input fixture was generated from the three-frame NV12 sequence using nearest-neighbor upscaling, libopenh264 at 5 Mbps, GOP 1, and 24 fps. The manifest records the binary, module, fixture and output hashes. This qualifies the connected Main constant-QP all-IDR path. Inter prediction, other encode modes and codecs, and Go-VOD HLS acceptance remain open.

## H.264 one-reference IP encoding

The vendor first P-picture uses the IDR's reconstructed luma and UV as reference slot zero, the prior COLOC allocation, and ping-pong ME predictor buffers. The first reference-list byte represents twice the programmed hardware slot. It does not represent the H.264 frame number. The direct implementation binds the previous reconstruction to slot zero and keeps its pixels and motion state separate from the next output. Progressive reference metadata and surface write epochs are validated at VA queue admission. A failed encode invalidates the prediction chain until a fresh IDR. Coded overflow leaves a verified reconstruction intact.

Revision `6e3b134` passed the direct IP gate in `nvenc-ip-final-20261205T204025Z/`. The fixture has 12 pictures and an IDR at pictures 0 and 8. Each P-picture reported between 165 and 174 inter macroblocks out of 300. Every hardware reconstructed NV12 byte matched native software decode. Decoding the second GOP independently produced the same last four pictures. Stock FFmpeg's one-reference VA encoding matched the same fixture pixel results, with peak errors of four Y, seven U, and six V levels. Its evidence is in `va-nvenc-ip-final-20261205T204025Z/`. The same module passed the all-IDR, SDK coded-buffer, VPP and three-profile decode regressions.

The connected IP transcode in `va-transcode-ip-20261205T204241Z/` recorded 12 NVDEC, 24 VIC and 12 NVENC jobs. The resulting 320×240 two-GOP H.264 stream decoded independently. Luma and chroma mean errors were below one level on each plane. This is the single-reference Main constant-QP path. B pictures, multiple references, rate control, other encoding codecs, and Go-VOD delivery remain separate acceptance work.

## Vendor NVENC geometry evidence

`nvenc-geometry-reference-20261205T204136Z/` contains the setup tables, mappings, and eight independently decoded vendor frames each at 320×240, 640×480, 854×480, 1280×720 and 1920×1080. The encoder rounds coded extent to whole macroblocks. The 854×480 and 1920×1080 examples program 864×480 and 1920×1088. All five use the same VIC GOB exponent 1, the NVENC block value 2, and a pitch rounded to 64 bytes.

| Visible extent | Y mapping bytes | UV mapping bytes | Declared output bytes | Declared history bytes | COLOC backing bytes | Each ME backing bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 320×240 | 131072 | 131072 | 230400 | 7680 | 20480 | 4096 |
| 640×480 | 393216 | 262144 | 921600 | 15360 | 77824 | 8192 |
| 854×480 | 524288 | 262144 | 1244160 | 20736 | 106496 | 8192 |
| 1280×720 | 1048576 | 524288 | 2764800 | 30720 | 237568 | 16384 |
| 1920×1080 | 2097152 | 1179648 | 6266880 | 46080 | 524288 | 36864 |

These records agree with plane allocations rounded to 128 KiB after rounding each plane's row count to 64, output capacity equal to three bytes per coded pixel, history equal to 384 bytes per macroblock column, and COLOC equal to 64 bytes per macroblock with an even number of rows and page rounding. The observed ME sizes conservatively fit a page-rounded allocation of four bytes per macroblock with width aligned to 16 macroblocks and even rows. The trace does not establish a minimum ME allocation. These are reference measurements. VA encode remains qualified at 320×240 until larger direct encodes pass geometry and coded-padding tests.

## Direct and VA H.264 encode geometry

The direct test in `nvenc-geometry-direct-1561da4-20261205T204655Z/` encoded eight pictures at each of 320×240, 640×480, 854×480, 1280×720 and 1920×1080, using a single L0 reference after the IDR. Native software reconstruction matched the hardware readback exactly at all five visible extents. The tiled buffers use the captured stride and allocation granularity. VIC writes the visible rectangle without rescaling it, and the encoder reads deterministic padding beyond it. Reconstruction published through VA describes the entire coded surface. The bitstream SPS describes the visible crop.

Stock FFmpeg passed the moving-pattern gate at 640×480, 854×480, 1280×720 and 1920×1080 in `va-nvenc-geometry-final-4ffb04f-20261205T205056Z/`. The trace verifies four NVENC jobs at each size and the native software decoder confirms a Main IDR followed by three P pictures, the requested H.264 level, the visible dimensions, and the right and bottom edge markers. Mean error was below one sample level for each tested plane. FFmpeg requests a coded 1920×1088 reconstruction for a visible 1920×1080 image. VA reports the coded limit and sizes the client coded buffer separately from the hardware packet, including capacity for generated headers. Level validation covers macroblocks per frame, macroblocks per second when timing is present, and decoded-picture-buffer limits. [H.264 Annex A](https://www.itu.int/rec/T-REC-H.264)

This qualifies Main 8-bit 4:2:0 CQP encode at the tested sizes with one reference. The 1080p gate uses one asynchronous slot. Sustained concurrency, variable bitrate and B pictures remain open.

## HEVC Main and Main10 decoder reference

The earlier default vendor output for the Main10 fixture was yuv420p, which FFmpeg then upconverted for the requested hashes. The follow-up capture in `hevc-depth-reference-20261205T205329Z/` requests `-output_format p010le` on the vendor decoder and confirms native P010 in the filter-graph input. The hardware and software frame digests now match for all 12 Main pictures at 8-bit and all 12 Main10 pictures at 10-bit, at 1280×720. Each run captured 12 HEVC setup, stream, scaling, tile and completion records without unavailable payloads.

Both first pictures use control `0x2057`, application ID 7, and the published HEVC scaling-list, tile-size and filter-buffer methods. The setup declares dimensions 1280×720 and stride fields of 1280 for both cases. Display output mode is zero for Main and one for native Main10. Use the paired relocations and allocation sizes before treating the Main10 firmware stride as a byte pitch. The matched public structure offsets are saved with source hashes under `nvdec-public-abi/`. This is a vendor oracle for implementing the independent codec path. [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [Tegra HEVC FFmpeg submission reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328564.html)

The reviewed geometry build `638361d` repeated all four moving-pattern cases in `va-nvenc-geometry-reviewed-638361d-20261205T205830Z/`. The SDK reads the complete 864×480 and 1920×1088 reconstructed surfaces and matches every byte to native software decode with crop application disabled. It also rejects a 120 fps request supplied through VA misc parameters without SPS timing. A fresh IDR can retire the preceding encoder workspace before new contiguous allocations. The ordinary SDK, stock encoder, VPP and 36-picture decode regressions passed on the same revision.

The independent FFmpeg build `ffmpeg-upstream-va-hevc-9.0.2` also matches all 24 captured HEVC frame digests at their original bit depth. Main VCL submissions match all 12 extracted fixture NAL units when normalized to four-byte start codes with no trailer. Main10 matches for the first 11. The last Main10 observation has a single 64-byte interval with 63 differing bytes, despite the complete hardware-decoded picture matching software. Use the verified input fixture for independent compressed input and keep that observer discrepancy open. The vendor Main HEVC reference binds a roughly 17.3 MiB filter region. The published Tegra HEVC FFmpeg example uses a smaller geometry-based filter allocation. Verify the Xavier filter subregion requirements before selecting an independent decoder allocation. [Tegra HEVC scratch and picture setup reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328564.html)

## Independent HEVC Main and Main10 IDR

The independent NVDEC HEVC submitter generates the Xavier firmware setup, binds the measured scratch and output extents, and uses the VCL bytes extracted by native FFmpeg. Its first attempted Main setup omitted the fixture's wavefront entropy synchronization flag and returned firmware status 5 without decoding blocks. Setting the PPS flag produced 14,400 intra 8×8 blocks with no firmware or slice errors. The independently built Main and Main10 paths then matched native FFmpeg on every decoded sample in `hevc-direct-27513b9-20261205T210546Z/`.

The Main10 direct path uses firmware output mode one, programs the stride in samples, and binds the P010 planes using byte extents. VIC detiles the 16-bit storage without reducing its 10-bit precision. The repeated-submission gate in `hevc-idr-reuse-f01d5b7-20261205T210813Z/` qualified the same filter and colocated allocations across two IDR submissions in each session. It retains distinct output GEM backings, proves both NVDEC submits and the VIC readback, and checks that valid P010 data contains low precision bits that would be lost by an 8-bit conversion. These checks use the pinned 1280×720, single-slice, layer-zero IDR fixtures. Inter pictures, additional HEVC geometries and VA-API negotiation are still separate acceptance work.

Reviewed revision `7ecf86a` repeated the exact Main and Main10 comparisons in `hevc-idr-reviewed-7ecf86a-20261205T211208Z/`. On each depth, two identical IDRs ran in one session with the same setup, status, filter and motion GEM mappings, while the retained output GEM handles differed. The check resolves channel mapping numbers to GEM handles because the kernel reuses mapping numbers after unmap. The typed surface layout distinguishes P010 and NV12 before VIC reads either backing. The ordinary VIC and all 36 H.264 VA regression frames passed on the rebuilt module in `va-check-20261205T211131Z/` and `va-h264-after-hevc-review-20261205T211208Z/`. Repeating distinct HEVC pictures and testing predictive references remain pending.

## HEVC inter pictures and stock VA-API decode

The independent HEVC sequence probe passed both pinned 12-picture streams in `hevc-sequence-faae6fe-20261205T211834Z/`. Both are 1280×720 with IDR, P and reordered B pictures. The probe derives short-term RPS entries, initial lists and the firmware skip value from the escaped fixture NALs. Decode-order POCs are `0,5,3,1,2,4,10,8,6,7,9,11`. NVDEC produced byte-identical visible output in display order at both NV12 and P010. Motion slots remain bound to reconstruction generations until those references leave the retained set.

The reviewed libva driver `04fba6c` and native FFmpeg passed the same streams in `va-hevc-reviewed-20261205T212814Z/`. Each run completed 12 VA pictures, 12 NVDEC submissions, and 12 VIC readbacks. Main's NV12 and Main10's native P010 image bytes match their software decoders. The SDK verifies exact P010 linear upload and readback and rejects an image-format mismatch. It also rejects a P010 reconstruction target passed into an 8-bit H.264 encode context. The same module passed the 36 H.264 decode pictures, H.264 IP encode, encoder lifetime tests, and NV12 VPP. Output checks and traces are under `va-h264-hevc-regression-20261205T212814Z/`, `va-nvenc-hevc-regression-20261205T212814Z/`, and `vpp-after-hevc-20261205T212814Z/`.

This HEVC VA capability covers the tested progressive 1280×720, layer-zero, single-slice explicit short-term RPS streams at 8 and 10 bits. It validates reference ordering, RPS categories, header bounds and context ownership before completion. Other dimensions, SPS-selected or long-term RPS, multiple slices, tiled coding, P010 VPP and the wider acceptance matrix remain open.

## HEVC geometry and Main10 readback allocation

The vendor geometry captures in `hevc-geometry-captures-20261205T212956Z/` and the previous 720p reference agree on five adjacent filter regions. For SPS-coded width `W` and height `H` rounded up to 64, the region sizes in bytes are `608*H`, `4864*H`, `76*H`, `(11*W+176)*H`, and `3*W*H`. The firmware setup uses cumulative offsets in 256-byte units. The independent driver reserves the five regions plus an aligned `4*H` tail. It uses 17 motion slots of `W*H/16` bytes each. Tiled plane offsets align to 128 KiB. The HEVC firmware stride is expressed in samples, including for P010.

`va-hevc-geometry-67355c6-20261205T213302Z/` contains 12 pictures at each combination of 320×240, 640×360, 854×480 and 1920×1080 with Main NV12 or Main10 P010. Every run completed 12 VA pictures, 12 NVDEC submissions and 12 VIC readbacks. All 96 visible pictures matched the native software decoder byte for byte. The independent path preserves the visible crop. The vendor output at several tested dimensions rescaled the coded padding, so native software served as the visible pixel oracle.

The original 720p Main passed on the same revision. Main10 regressed intermittently with `VA_STATUS_ERROR_ALLOCATION_FAILED` during image readback. `va-hevc-720p-repeat-20261205T213520Z/` reproduced it after two valid output frames. `hevc-main10-allocation-20261205T213544Z/syscalls.log` records `ENOMEM` from `DRM_IOCTL_TEGRA_GEM_CREATE` on the readback thread after several successful downloads, with 3,652,840 KiB of RAM available and 25,884 KiB of free CMA sampled before launch. This isolates the failing allocation. The source of the contiguous-memory pressure and the sustained readback acceptance gate remain open.

## Shared VIC staging for VA image downloads

Revision `248f328` reuses one GEM staging object for tiled downloads on a display. The staging lock covers VIC completion and the visible CPU copy, outside the VA registry lock. Linear downloads and encoder staging retain their existing paths. An unresolved VIC job keeps the affected staging buffer quarantined.

`va-hevc-readback-248f328-20261205T213829Z/` contains three complete 720p Main and Main10 runs and exact matches for both profiles at each geometry through 1080p. The shared-display gate `tools/check-vaapi-hevc-readback` ran independent 320×240 NV12 and 640×360 P010 decode and download threads, with 24 NVDEC jobs, 24 VIC jobs, and all 24 visible frames matching native software. The VPP and P010 upload regression passed in `va-check-20261205T213804Z/`.

Two runs of the baseline and two runs of the revised module alternated on the same 120-frame 720p Main10 stream. In both pairs the number of Tegra GEM creations dropped from 249 to 130, saving 119 creations after the first staging allocation. All four outputs matched the repeated native software decode in `repeat.sha256`. All four passed in those memory conditions. Each active VA display can retain its largest readback GEM until teardown.

A separate 1080p Main attempt returned an allocation error before any NVDEC or VIC submission. The concurrent kernel log reports failure to allocate 2,220,032 bytes, the page-rounded size of the 17-slot HEVC motion buffer. A retry completed both profiles bit for bit. The Xavier kernel has IOMMU groups for NVDEC and VIC and exposes the system DMA heap to root. Qualifying page-backed DMA-BUFs through PRIME and the engine DMA domains is still open. Upstream GEM accepts a DMA-BUF, and each host1x channel's mapped address range must still be verified. [Linux Tegra GEM allocation and PRIME import](https://codebrowser.dev/linux/linux/drivers/gpu/drm/tegra/gem.c.html)

## P010 video processing

Revision `3b501ba` passed the SDK gate in `va-check-20261205T214606Z/`. The gate crops pitch-linear P010 from (12,6) at 320×32 into 64×16, with different physical pitches on input and output. Every visible Y, U and V sample matches the upload. It also verifies the P010-only context, rejects an NV12 target and a mixed-format operation, and checks that a decode context cannot answer VideoProc capability queries. The same module passes the NV12 processing regression.

The stock FFmpeg test in `p010-vpp-reviewed-3b501ba-20261205T214644Z/` scaled 12 tiled 320×240 Main10 pictures to 160×120 P010. The traces record 12 NVDEC jobs, 12 VIC jobs and 12 VideoProc submissions. All measured quadrant centers retain the low two bits of the luma and chroma values, and every P010 word has zero in its six padding bits. The same revision passes mixed-depth shared-display downloads and exact 854×480 Main/Main10 decoding. Qualified operations preserve pixel format and color semantics. Tone mapping and explicit color conversion remain open.

The precision stream inputs and hashes are in `hevc-p010-vpp-fixture-20261205T214419Z/`. Generate and encode the input with a build of FFmpeg that provides libx265, then pass the stream to `tools/check-vaapi-p010-vpp` on the Xavier.

```sh
python3 tools/p010-vpp-steps.py generate steps.yuv
ffmpeg -nostdin -f rawvideo -pix_fmt yuv420p10le -s 320x240 -r 24 -i steps.yuv \
    -c:v libx265 -profile:v main10 \
    -x265-params 'qp=4:sao=0:deblock=0:pools=none:frame-threads=1:wpp=0:keyint=12:min-keyint=12:scenecut=0:ref=3:bframes=2' \
    -frames:v 12 steps.mkv
```

## HEVC encoder input and reconstruction geometry

The independent VIC probe in `frontend-ea7e5ab/vic-tile-p010.log` tiled and detiled a patterned 320×256 P010 picture using the encoder's GOB height code 1, 640-byte tiled pitch and 256 KiB chroma offset. The input and output linear pitches were 768 and 1,024 bytes. Every visible sample matched, including the two low precision bits and distinct U and V patterns. The trace records eight VIC jobs across the ARGB, NV12 and P010 checks. The SDK and NV12 VPP regressions also passed.

`nvenc-hevc-geometry-tools-20261205T214935Z/` contains eight vendor-encoded pictures for Main and Main10 at each of 320×240, 640×480, 854×480, 1280×720 and 1920×1080. Software decoded all 80 pictures with the expected profile, bit depth and visible dimensions. The original Main10 720p gather capture contained a zeroed prefix for one submission. Its independent recapture supplies the corresponding complete eight-picture result in `hevc10-720p-retry/`. The analyzer in `tools/summarize-hevc-nvenc.py` verified all 80 completed picture indexes, packet byte bounds, and CU coverage.

Both profiles use coded width and height rounded to 32, surface pitch in samples rounded to 64, and GOB height code 1. Let `P` be that pitch in bytes. The input luma and chroma footprints are `P` times their row counts rounded up to 64, then rounded to 128 KiB. All ten reconstructions have the same luma footprint as input. Main uses the same input and reconstruction layout. Main10 uses separate reconstruction pitch fields in samples and bytes, and its chroma allocation is `2 * P * align(coded_height, 64)` rounded to 128 KiB. Its contents still require independent qualification. For 1920×1080 Main10, the input planes are 4,194,304 and 2,228,224 bytes, while the reconstruction planes are 4,194,304 and 8,388,608 bytes.

All ten initial IDRs use application ID 3, control `0x12001903`, ten relocations, and one completion increment. The IDR has no output COLOC binding. The firmware setup's slice, ME, mode-decision and quantization tables begin at `0x400`, `0xe00`, `0xc00` and `0xd00`. Declared history bytes follow `align(192 * (coded_width / 16) * (coded_height / 16 + 1), 256)`. Declared bitstream capacity is three times the coded pixel count. The observed status backing is 1,052,672 bytes with the slice status starting at offset 128. All 80 reports have status word 2 and one slice. The HEVC byte count is the length in bits divided by eight, with both the start and last-valid-byte fields zero throughout the capture. The weighted 32×32, 16×16 and 8×8 CU counts cover the coded extent. [NVIDIA encoder setup and status ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h) · [NVIDIA encoder methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b7.h)

The parsed Main and Main10 reference headers use 32×32 CTBs and a conformance window for coded padding. The 320×240 stream signals 320×256 coded with bottom offset 8 in 4:2:0 crop units. The 854×480 stream signals 864×480 coded with right offset 5. Direct Main and Main10 encoder submissions and reconstructed-surface readback remain to be verified.

## Independent HEVC Main and Main10 IDR encode

Revision `ad280ae` directly encoded 14 HEVC IDRs on Xavier in `nvenc-hevc-qualified-ad280ae-20261205T220233Z/`. Each trace shows one VIC tile and one NVENC job. The independent module generates the 7.0 firmware setup and VPS/SPS/PPS and appends the hardware's IDR NAL intact. Before publishing the packet it validates the completed index, status, coded-area CU counts, declared packet capacity, and IDR header. A failed submit, wait or completion check retires that session's private workspace.

Native FFmpeg decoded Main and Main10 at 320×240, 640×480, 854×480, 1280×720 and 1920×1080. At QP 4 every measured quadrant center matched its input, including Main10 luma and chroma codes that differ only in their low two bits. At 320×240 both profiles also passed at QP 17 and 30. The gate verifies the requested slice QP from the emitted bitstream, profile and bit depth, output size, and per-engine submission counts. The H.264 VA regression in the same directory encoded 12 I/P pictures and matched the previous H.264 bitstream byte for byte.

This qualifies synthetic constant-QP single IDRs through the direct encoder. HEVC reference-picture encoding, reconstruction readback, VA-API coded buffers, and Go-VOD integration remain open.

## Direct HEVC reconstruction readback

The patterned raw snapshots in `hevc-reconstruction-c1a1a9e-20261205T220455Z/` establish the Xavier encoder's physical memory layout. Separate luma and chroma GEMs hold ordinary NV12 or P010 samples in the XBAR sector order with two GOBs per block. Main uses equal byte pitches. Main10 uses a chroma byte pitch twice the luma byte pitch. At 854×480 Main10 these pitches are 3,584 and 1,792 bytes, respectively. The raw plane comparisons preserve all low precision bits. The larger chroma pitch changes the distance between rows without changing the sample packing.

Revision `d048b17` programs VIC with distinct plane mappings and pitches. It retains and reserves both source backings and the destination through completion. A failed or ambiguous submission poisons all three mappings' storage. The encoder rejects subsequent writes if a readback poisoned either reconstruction plane. The visible readback supplies the right and bottom crop to VIC as a source rectangle.

`tools/check-nvenc-hevc-reconstruction` passed all six Main and Main10 combinations at 320×240, 854×480 and 1920×1080 in `hevc-reconstruction-qualified-20261205T220826Z/`. The traces show one NVENC job plus VIC upload and readback per picture. All six visible images match native software decode byte for byte. The same module passed P010 scaling, mixed-depth shared-display VA readback, and emitted an H.264 I/P stream identical to the prior result.

The vendor first P picture binds reference-slot-zero luma and chroma at methods `0x400` and `0x440`, with motion prediction input and output at `0x738` and `0x73c`. The archived `320x240` Main10 gather and setup also show a single prior POC and a one-entry L0 override. Direct inter prediction still needs a generation-owned reconstruction for each reference and independent validation of the second picture. The current direct snapshot is scoped to the most recently encoded IDR and has no VA surface identity.

## Direct HEVC single-reference I/P sequences

The direct encoder rotates two native reconstruction pairs and two ME predictor objects. It binds the previously completed output to P-picture slot zero and keeps the candidate reconstruction separate. A new IDR resets POC and the first P initializes its input predictor. The session commits its picture index and prediction state after validating the firmware completion, validating the VCL NAL, and assembling the returned access unit. It rejects further work after an ambiguous or invalid completion.

`tools/check-nvenc-hevc-ip` verified 68 Main and Main10 pictures across 320×240, 854×480, and 1920×1080. Each profile ran two six-picture GOPs at 320×240 and 1080p, and two five-picture GOPs at 854×480 so both pre-reset buffer parities were exercised. Native software decoded every stream and every isolated second GOP. The complete visible reconstructions match software byte for byte. The parsed P slices carry a single used short-term reference at POC minus one and the expected constant QP. All 56 P pictures report a nonzero inter CU count. The matching moving-marker samples distinguish each output picture from the other input frames. Every recorded P gather reads the prior picture's reconstruction bindings, and the predictor input matches the preceding P's predictor output where one exists.

The reviewed `5d786d9` module and the final gate results are archived in `hevc-ip-qualified-5d786d9-20261205T221750Z/` and `hevc-ip-main10-1080p-5d786d9-20261205T221835Z/`. The latter is the completed 1080p Main10 retry. All 14 IDR regression bitstreams in its `idr-regression/` directory match the previous direct IDR result byte for byte.

An earlier 1080p Main10 run failed a per-frame 6,220,800-byte VIC readback allocation after several good frames. A persistent readback allocation removed churn, but two runs still failed to allocate the 4,194,304-byte second reconstruction luma. The current path shares the encoder's private idle input GEM for readback and has no separate staging allocation. It passed the isolated 1080p Main10 retry after one earlier allocation failure. Repeat and concurrent memory-pressure acceptance remain open.

This qualifies direct fixed-QP I/P with one reference. The VA front end still needs picture-owned reconstruction storage and HEVC encode parameter translation. The current VA HEVC decoder also rejects streams with the encoder's declared SPS short-term RPS and several encoder tool flags. Native FFmpeg was the independent software decoder for the encode tests.

## HEVC reconstruction lifetime

`tools/check-nvenc-hevc-lifetime` verified that four independently retained pictures survive slot replacement, a new IDR and destruction of the encoder. The Main and Main10 test streams each contain six pictures. Each late VIC readback matches its original picture in the native software decode, and the aggregate trace confirms six NVENC and 16 VIC jobs per test.

Before the fourth picture the test attempts an IDR with an undersized input. VIC rejects it before submitting a job. The preceding reconstruction is still available to the next P-picture. The test's encoded stream and immediate reconstructions match an uninterrupted control byte for byte. Both checks are in `hevc-lifetime-control-f7609e4-20261205T222521Z/`, using the `ddefe58` binary. The ordinary Main and Main10 I/P gates at 854×480 passed in `hevc-lifetime-ddefe58-20261205T222447Z/`. VA-API configuration and picture parameter translation still need to connect to this ownership API.

## Stock FFmpeg VA HEVC encode

Revision `71d2632` exposes Main and Main10 through `VAEntrypointEncSlice` with CQP, one L0 reference and one slice. The VA worker retains the exact previous reconstruction for each P picture, publishes native picture generations to their VA surfaces, and reports the firmware's picture-average QP on the coded buffer. It repeats edge samples when a visible input surface needs padding to the firmware's 32-pixel coded alignment. The same session reuses that pitch-linear padding buffer after each synchronous upload. The earlier per-frame path failed a 1,290,240-byte staging allocation during the cropped Main10 test.

Stock FFmpeg completed all 48 test pictures in `va-nvenc-hevc-qualified-71d2632-20261205T223651Z/` and its `1080p/` subdirectory. The two profiles each encoded two four-picture GOPs at 320×240, 854×480, and 1920×1080. Each stream traced eight NVENC and eight VIC jobs and decoded through native FFmpeg. The headers signal level 3.1 at the two smaller sizes and level 4 at 1080p. Native output retains the 854-pixel visible crop. The Main10 320×240 fixture preserves all tested low-bit luma and chroma steps. At cropped 854×480 the sampled luma and chroma mean errors were 0.068 and 0.130 for Main, and 0.374 and 0.653 for Main10.

The VA SDK cases read all four Main and all four Main10 reconstruction surfaces after destroying the VA context and input surface. Each 320×256 coded reconstruction matches native software with cropping disabled, including the 16 padded rows. The test rejects level 1 on this geometry, sample rate exceeding level 2, and a high-tier request before any engine submission. The same module repeated the existing H.264 I/P stream byte for byte and passed NV12 VPP and mixed-depth HEVC decode readback.

This qualifies stock FFmpeg CQP I/P encoding and the tested VA lifetime paths. Packed headers, explicit VUI, B-pictures, multiple references, variable bitrate, and Go-VOD delivery remain open. The upstream FFmpeg no-packed-headers path does not pass HEVC VUI in its VA sequence buffer. [FFmpeg HEVC VA parameter mapping](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/vaapi_encode_h265.c) · [HEVC level tables](https://www.itu.int/rec/T-REC-H.265)

## Isolated Go-VOD HLS and progressive MP4

The test run is archived in `go-vod-vaapi-20261205T224111Z/`. It uses go-vod 0.7.3 extracted from pinned Jetson image manifest `sha256:69e8600ccff3c4a0a60eb4296000b522db29f987f672a2913c8b263137051ee7`, a native ARM64 FFmpeg 9.0.2 cross-build, and a loopback HTTP origin serving a synthetic 14-second 1280×720 H.264 Main and stereo AAC MP4. The video is `testsrc2` at 24 fps with IDRs every 48 frames, and the audio is a 500 Hz sine at 48 kHz. The manifest records asset hashes. [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg) builds against target libva 2.24.0 and libx264 commit `c24e06c2e184345ceb33eb20a15d1024d9fd3497`. FFmpeg's source archive is inherited from the native codec qualifications. [`check-go-vod-vaapi.py`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/check-go-vod-vaapi.py) uses isolated ports, cache and segment directories and stops the daemon and its worker processes on exit.

The unmodified VA arguments in `stock-480/` fail when FFmpeg selects the H.264 High decode profile before checking its encode entry points. The driver currently exposes H.264 Main encoding. The stock HLS request did not return playable media, and the progressive transcode returned HTTP 500. The software run in `software-final/` verified the same HTTP checks with zero NVDEC, VIC or NVENC submissions. This was a separate software configuration. Plain VA in this Go-VOD revision has no automatic software retry chain. [Go-VOD VA argument builder](https://github.com/danhansen/memories/blob/e7afbb40b59bf4cd2341871fdb2ddc94068cfd58/go-vod/ffmpeg/args.go) · [FFmpeg VA profile selection](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/vaapi_encode.c)

With explicit H.264 Main, CQP and one reference, the original HLS timing and 48-picture GOP delivered independent segments for requests 3, 0, 5, 1 and 6. Each decoded all 48 pictures and stereo AAC, including the end-of-file segment. `main-delay/engine-counts.json` records 651 NVDEC, 1,231 VIC and 611 NVENC submissions across the seek workers. `gop64/` independently verified two 64-picture GOPs with IDRs at pictures 0 and 64, 128 NVENC submissions and complete native decode.

The initial Main progressive run emitted media but an empty AVC decoder configuration because Go-VOD requested an empty initial moov before the first packet containing SPS and PPS. Replacing the progressive muxer flags with `frag_keyframe+delay_moov` gave the muxer a populated AVC configuration and native software decoded all 336 pictures and stereo AAC. The measured run in `main-progressive-timing/` received moov at 1.250 seconds, the first complete media data box at 1.269 seconds, and EOF at 5.515 seconds. Its trace records 336 NVDEC, 672 VIC and 336 NVENC submissions. This is an explicit harness adaptation. Application-level configuration or native High encode selection, automatic fallback, tampered or truncated media, stalled streams, rotation, HDR, and memory-pressure acceptance remain open. [FFmpeg fragmented MP4 muxer](https://github.com/FFmpeg/FFmpeg/blob/master/libavformat/movenc.c)

## H.264 High encoding and unmodified Go-VOD HLS

Matched 320×240 vendor Main and High traces in `nvenc-h264-high-reference-20261205T225113Z/` differ at only three words in each of their eight full 8 KiB firmware setup records. The profile IDC changes from 77 to 100 at `0x64`. The transform size flag changes at bit 7 of `0x6c`, and the intra 8×8 prediction mode mask changes at bits 9 through 17 of `0x304`. The quantization and other setup tables match byte for byte. The 854×480 High capture uses the same flags. The generated High SPS and PPS signal 8-bit 4:2:0 and the requested transform mode with default scaling lists.

`h264-high-qualified-2c3f4ac-20261205T225404Z/direct/` verifies eight hardware I/P pictures in each of four cases, covering 320×240 and 854×480 with the High transform flag both enabled and disabled. Every visible hardware reconstruction matches native FFmpeg byte for byte. The same revision produces the prior H.264 Main I/P stream byte for byte. These tests establish both transform configurations and PPS signaling. They do not count 8×8 selection inside the macroblock data.

Stock Go-VOD HLS in `h264-high-qualified-2c3f4ac-20261205T225404Z/govod-stock-hls/` passed with no encoder argument changes. Stock FFmpeg selected H.264 High and used the requested 48-picture GOP. All five independently decoded 480p segments had 48 video frames and stereo AAC, including forward and backward seeks and the EOF segment. The trace records 651 NVDEC, 1,223 VIC, and 605 NVENC submissions across the seek workers.

In `h264-high-progressive-6818c9b-20261205T225615Z/`, stock Go-VOD negotiates High and submits its default 120-picture GOP. Stock progressive still writes an invalid initial AVC configuration. Changing only the progressive muxer flags to `frag_keyframe+delay_moov` delivered all 336 video frames and stereo AAC with IDRs at 0, 120, and 240. Native FFmpeg decoded the complete response, with 336 NVDEC, 672 VIC, and 336 NVENC jobs. The measured response delivered the first complete media box at 2.964 seconds and reached EOF at 6.817 seconds.

The same driver independently encoded and decoded 256 High I/P pictures in two 128-picture GOPs at 320×240. The last P in each GOP is frame 127, with doubled type-0 POC 254 if used, within the programmed eight-bit fields. The first 854×480 attempt at that bound ran into a Tegra allocation failure. Go-VOD's 854×480 120-frame GOP passed in the separate progressive run. Sustained memory-pressure acceptance and stock progressive initialization remain open.

## Stock progressive MP4 with packed H.264 parameter sets

The H.264 VA entry point accepts packed sequence and picture modes for the qualified Main and High CQP paths. The driver validates the supplied Annex B SPS and PPS against the programmed geometry, level, GOP syntax, CABAC and transform mode. It retains validated parameter sets for queued jobs and preserves their VUI and NAL payloads. It generates the complementary parameter set for SPS-only or PPS-only input. The worker emits an explicitly supplied, unchanged PPS on a P picture, and admission rejects changes to the effective headers within the current prediction chain.

The corrected SDK probe in `h264-packed-final-0f043ab-20261205T230905Z/` used driver revision `95d156e`. It verified distinguishable SPS-only and PPS-only inputs, exact complementary headers, and PPS emission on a P picture. A changed PPS was rejected before hardware submission and the original PPS and reference still encoded the following P. The trace records three NVENC jobs and one rejected admission. All seven host unit tests and the Xavier NV12 and P010 VPP regression passed for the same driver revision.

The stock Go-VOD harness passed without encoder or muxer argument overrides. All five HLS requests including seeks and EOF independently decoded 48 H.264 High pictures and stereo AAC. The progressive MP4 delivered its initial moov at 0.242 seconds, first complete media box at 3.062 seconds, and EOF at 6.957 seconds. The initial AVC configuration's SPS and PPS match the first encoded video sample byte for byte, and native FFmpeg decoded all 336 pictures and stereo audio. The HLS trace records 673 NVDEC, 1,274 VIC and 632 NVENC jobs across seek workers. The MP4 trace records 336 NVDEC, 672 VIC and 336 NVENC jobs. The test used the pinned synthetic 720p origin and independent 480p rendition. [FFmpeg VA header construction](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode.c) · [libva H.264 packed header interface](https://github.com/intel/libva/blob/master/va/va_enc_h264.h)

The accepted packed-header subset covers SPS and PPS for the implemented H.264 coding mode. Packed slices, AUD and SEI, custom matrices, and HEVC packed headers remain open. The stock success covers the tested SDR H.264/AAC delivery path. Other input codecs, faulted streams, and sustained concurrent workload acceptance remain open.

## VP9 Profile 0 and Profile 2 decoder reference

The vendor capture in `vp9-capture-tools-20261205T231409Z/capture/` records 12 hardware-decoded pictures each for 1280×720 Profile 0 in NV12 and 10-bit Profile 2 in P010. Both complete visible outputs match native VP9 byte for byte. The bounded observer records picture setup, tile payload, probabilities, tile geometry, counters after the hardware fence, and engine status. Both traces include 12 complete NVDEC records. The test uses the pinned browser-fix FFmpeg and nvmpi binaries from the earlier Xavier decode matrix.

The independent key-frame parser in revision `c2e043a` matches the first vendor setup on depth, dimensions, loop filter, quantizer and transform mode. It finds an 18-byte uncompressed header in both key frames, followed by a 427-byte or 418-byte Boolean-coded header. The remaining 54,072 or 53,407 bytes match the submitted tile payload exactly. Each frame has four 5×12-superblock tiles, with the same widths and heights recorded in the hardware tile table. The parser rejects truncated headers, invalid Boolean markers, empty or oversized tile ranges, and packets with a superframe index. `validated-keyframes.json` preserves those comparisons and the probability and counter payload hashes. [VP9 bitstream and decoding specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf)

The capture matches the public sizes of 256-byte setup, 3,744-byte probability data and 13,264-byte counter data. The hardware command uses application 9 and control `0x2059`. Its observed 720p allocations are 245,760 bytes per colocated-MV backing, 8,192 bytes per segmentation backing, and 876,544 bytes for filter storage. The filter suboffsets are 2,736 and 2,964 in 256-byte units. The first tiled output uses 1,280 samples of pitch at either depth, with the chroma plane at 1,048,576 bytes in NV12 and 1,966,080 bytes in P010. [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [NVIDIA NVDEC methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b0.h)

The vendor passes a host-generated probability table and skips both VP9 headers before sending tiles. The public Tegra FFmpeg implementation uses host forward adaptation, four distinct probability contexts, and conditional backward adaptation after reading completed hardware counters. Generic VA picture/slice data does not include the entire hardware probability table. Direct NVDEC submission with independently generated probability data, inter-frame entropy and reference state, and VA negotiation remain open. [Published Tegra VP9 transport and probability conversion](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328562.html)

## Independent VP9 key-frame NVDEC with native probabilities

The first direct transport check in `vp9-direct-a655fdb-20261205T232319Z/` used validated captured tables as test inputs. The generated setup and direct DRM path decoded the known 1280×720 key frames at both depths. The later native implementation builds the probability buffer from the same packet it submits. It initializes the normative VP9 defaults, applies Boolean-coded transform, coefficient and skip updates, and writes the C5B0 layout including its split mode rows and coefficient padding. The libvpx defaults are imported reproducibly with checked source hashes and the upstream license. [VP9 specification, sections 6.3 and 9.2](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [libvpx default tables](https://github.com/webmproject/libvpx/tree/9b75f381cfc0482c7ccde92ca0fc83773706b0c5/vp9/common)

The new 320×240 reference clips are in `vp9-320-reference-20261205T232900Z/`. Each contains 12 frames of `testsrc2` at 24 fps, encoded at CRF 42 with libvpx-vp9, one tile column, no lag or alternate reference, and an 8-bit Profile 0 or 10-bit Profile 2 format. Vendor output matches native software byte for byte at both depths. These key frames use transform selection mode 4 and nonzero loop-filter levels 8 and 7. The captured filter scratch is 282,624 bytes and its above-filter region starts at byte 252,928. Those measurements supplement the earlier 1280×720 876,544-byte allocation.

`tools/check-nvdec-vp9-keyframe` passed all four combinations in `vp9-direct-1de60af-20261205T233148Z/`. Each generated 3,744-byte table matches its vendor reference before submission. Each key frame decoded twice on one NVDEC session and kept both outputs alive through independent VIC readback. Every visible byte agrees with the corresponding software key frame. The flipped Boolean padding bit was rejected before hardware at both resolutions and depths. The compile and host unit-test gate passed.

The direct key-frame qualification covers the measured allocation geometries, 4:2:0 Profile 0 and 10-bit Profile 2, and the tested transform modes. VP9 inter decoding still needs persistent reference slots, probability contexts and validated backward adaptation. Lossless, segmentation, 12-bit, and VA capability negotiation remain open.

### VP9 forward entropy across inter pictures

The probe `tegra-vp9-forward-contexts` parses an IVF sequence, applies
compressed-header updates against its committed context, and writes one
3,744-byte Xavier entropy table per picture. The four sequences in
`vp9-forward-20261205T233730Z/` generate all 48 captured tables byte for
byte, including motion vector and coefficient updates. The vendor traces
exercise simultaneous LAST and GOLDEN refresh, which makes those logical
slots refer to the same backing in the following picture. All 48
pictures are visible and use frame-parallel context 0. This evidence
does not cover count-driven backward adaptation, context switching,
hidden pictures, or segmentation.

### VP9 direct key and inter transport

The direct decoder reproduced all 48 visible pictures from the four
frame-parallel fixtures in `vp9-inter-xavier-20261205T234211Z/`.
Each 320×240 and 1280×720 sequence at 8 and 10 bits submits 12 NVDEC
and 12 VIC jobs. Every visible plane matches the native software
decode byte for byte. The tests also check the host-generated
probability tables against each vendor trace. Repeated key pictures
pass independently at both geometries and depths, with the first
decoded backing still held when decoding the second.

Reference slots refresh after the firmware status passes. The private
decoded backing can only be read back through VIC, so a caller cannot
mutate a picture still in the prediction chain. Motion buffers rotate
on completed pictures. An ambiguous submission keeps its allocations
pinned and poisons referenced backings. A confirmed fence with invalid
firmware status discards prediction state and permits a fresh key frame.
The last two failure paths have source review and still require
targeted fault injection.

The published Tegra setup passes the raw VP9 interpolation selector
and fills compound reference selectors whenever sign biases permit
compound prediction. The current fixtures use switchable interpolation
and equal sign biases. The vendor reference code and public structure
names disagree on the two chroma delta fields. The direct transport
rejects unequal AC and DC chroma deltas until a hardware fixture
distinguishes the assignments. [Published Tegra VP9 setup](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328562.html)

The same generator produced two 320×240 clips with frame-parallel
decoding disabled in `vp9-backward-reference-20261205T234221Z/`.
Their bitstream traces certify that flag on all 24 pictures, the
vendor NVDEC outputs match software, and the traces retain both
post-fence counts and the next submitted entropy table. These are the
reference inputs for implementing backward adaptation. VP9 still
requires that path, wider syntax and geometry coverage, and VA
configuration before it can be exposed through the driver.

### VP9 backward entropy adaptation

The direct decoder now reads the C5B0 counter buffer after its own
fence and merges observations into the pre-header context. The
checked EOB tally counts decisions, including the end-of-block
outcome. Inter-mode counters already contain branch pairs. The
coefficient update factor is 128 immediately after a key picture
and 112 otherwise, with saturation at 24. Non-coefficient trees
saturate at 20 with factor 128. The forward skip and transform
probabilities survive the key-picture adaptation. [Reference coefficient adaptation](https://raw.githubusercontent.com/webmproject/libvpx/main/vp9/common/vp9_entropy.c) · [VP9 merge and tree processes](https://raw.githubusercontent.com/torvalds/linux/master/drivers/media/v4l2-core/v4l2-vp9.c)

`vp9-backward-xavier-20261205T234832Z/` qualifies 48 backward-adaptive
pictures and reruns 48 frame-parallel pictures, at 320×240 and
1280×720, 8-bit Profile 0 and 10-bit Profile 2. Each nonparallel clip
requests and exercises 12 backward adaptations. Offline replay of
the vendor counters reproduces all 96 vendor probability tables.
Direct NVDEC produces the same 96 visible pictures as software, with
one NVDEC and one VIC submission each. The observer records engine
submissions without waiting on behalf of the decoder. The direct
payload observer cannot read native GEM probability and counter
buffers through its vendor DMA-BUF capture path, so the probability
comparison uses offline replay. The deliberately inconsistent EOB
fixture is rejected. This does not simulate a device-side fault.

The 854×480 vendor runs in
`vp9-wide-backward-reference-20261205T234652Z/crop/` decode all 12
pictures at both depths but disagree with software already on the
first key frame. Native FFmpeg and libvpx agree byte for byte, so
the vendor raw output cannot serve as the pixel oracle for this
geometry. Its records still show 896 and 864 samples per physical
row at 8 and 10 bits, respectively, and a 589,824-byte filter buffer
at both depths. This equals the page-aligned sum of the 505,856-byte
above-filter offset and 92 bytes per superblock-aligned column
sample. The same relationship fits the two previously qualified
geometries. Cropped direct hardware decode, other picture syntax,
and VA-API integration remain open.

### VP9 854-pixel coded width

Direct NVDEC and VIC now deliver all 12 backward-adaptive pictures
at both depths with the 854×480 coded dimensions, including the
partial rightmost superblock. Every visible luma and chroma sample
matches both native FFmpeg and libvpx. The new build repeats the
320×240 and 1280×720 adaptive gates with exact output at both depths.
The verifier requires at least 6,420 reported 8×8 blocks at
854×480, covering the rightmost partial block. These results are in
`vp9-crop-direct-20261205T235037Z/verified/`. Separate VP9 render
dimensions and render-size scaling remain untested.

Firmware pitches are expressed in samples. The 64-byte-aligned
physical pitches are 896 bytes for NV12 and 1,728 bytes for P010.
The corresponding UV offsets are 524,288 and 917,504 bytes. Both
follow the existing rule of aligning the pitch times the 128-row
padded luma height to 128 KiB. The filter scratch follows the measured
relation at all three geometries.

The older vendor path's 854×480 divergence affects visible samples
on both planes. Its nearby 864×480 control in
`vp9-width-control-20261205T235048Z/` matches software at both depths.
The direct-driver result establishes a working path for the measured
854-wide case. It does not locate the vendor failure.

### VP9 hidden pictures, packet indexes and repeated presentation

The packet path validates the entire superframe index, picture headers,
reference-slot transitions, tile bounds and Boolean syntax before the
first submission. The duplicate marker bytes must agree and member
lengths must cover the payload exactly. A final marker without its
matching opening marker is rejected since conforming bare VP9 frames
cannot end in that byte range. A disposable default entropy context
suffices to check bit consumption. The real submission remaps
probabilities using the live context after each completed member.
Runtime failure after a committed prefix clears the prediction chain.
Recovery needs an intra picture that initializes its effective entropy
context and establishes the reference slots used by subsequent pictures. An ambiguous fence leaves all affected
allocations pinned. [VP9 superframe specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf#page=166)

A hidden picture updates the slots, entropy and previous-coded-picture
motion state. A show-existing header takes a reference to its slot's
decoded generation for presentation, with no NVDEC job or changes to
coded-picture state. One packet can present multiple pictures. Each
retains its own backing even if a subsequent member refreshes its slot.
[libvpx decode state](https://github.com/webmproject/libvpx/blob/main/vp9/decoder/vp9_decoder.c#L445-L456)

`vp9-altref-20261205T235314Z/final-qualification/` records 52 coded
pictures and 48 presentations at each depth in the original 320×240
streams. The four hidden alternate-reference pictures per stream
exercise entropy contexts 0 and 1, alternate reference sign bias and
compound prediction selection. Adding two show-existing commands per
depth, both within a superframe and as a standalone packet, increases
the presentation count to 50 with the same 52 NVDEC jobs. The 50
presentations match both native FFmpeg and libvpx byte for byte. Offline
counter replay continues to match all 52 vendor tables at each depth.
The recovery gate inserts a superframe with a good first member and
a bad Boolean padding bit in the second. It sees exactly the original
12 NVDEC jobs and 12 pixel-identical presentations at each depth.

The reference capture in `vp9-segmented-reference-20261205T235955Z/`
records 24 segmented pictures. Both depths exercise a new segment
map, reuse of the previous map, and a temporal map update. The vendor
pixels diverge from native FFmpeg and libvpx, which agree exactly.
The setup and traces remain usable to investigate the segmentation
transport. Direct segmentation, intra-only frames and the VA-API
entry point remain open.

### Segmented VP9 setup replay and hardware fault

The segmented fixtures exercise an initial map update, five pictures
that reuse it, a temporal update, then five more reuses at each depth.
The reference uses two NVDEC channels. Correlating shared buffer
inodes shows that each channel retains its own read/write selector.
The first dependent picture reads the opposite backing from the key
picture's destination, and its visible output is the first mismatch
against software. This establishes an observed association rather
than the vendor bug's root cause. Native FFmpeg and libvpx match at
both depths. The single-channel candidate commits a map only when
the bitstream updates it and the picture succeeds.

The initial direct segmented key submission returned firmware status
3 with zero decoded blocks. The kernel logged VPR and EMEM faults and
disabled the NVIDIA SMMU global-fault IRQ. A fresh process running a
previously qualified nonsegmented clip then returned zero decoded
blocks. The first fault journal, failing DRM trace, and known-good
control output are retained under
`vp9-segmented-reference-20261205T235955Z/`. The initial trace
matched the vendor's 19 methods, relocations, shifts and layout flags.
Its segment-map input, probability and tile mappings were read-only
where the vendor used read-write. The coded-stream mapping was read-only
in both traces. The corrected candidate matches
the vendor permissions. The faulting device address was not resolved
to a backing, so the permissions have not been established as the
cause.

All 24 full 256-byte setup records and all 24 full entropy records
reproduce exactly with `tools/check-vp9-segment-setup.py` in
`verified-candidate/offline-gate/`. The eight host tests and ARM
cross-build pass. The 320×240 standalone key inputs in
`recovery-inputs/` and concatenated segmented, unsegmented and
segmented sequences in `reset-inputs/` are ready for isolated
hardware qualification after a known-good NVDEC control passes.

### VP9 intra-only syntax and entropy recovery

Hidden intra-only pictures use the intra tile syntax with an explicit
refresh mask. They decode using entropy context zero. Resets 0 and 1
preserve saved contexts, reset 2 applies to the original signalled
slot, and reset 3 or error-resilient mode resets all contexts. The
decoder distinguishes an unavailable context from one initialized to
defaults. After losing the prediction chain it rejects an intra-only
picture that still needs the lost context. The seeded unit test
distinguishes a reset of slot 2 from a reset of slot 0.

`vp9-intra-reference-20261206T001217Z/verified/` records ten
variants, with four reset modes and one error-resilient case at each
depth. The generated hidden picture updates slot 5, then two
show-existing commands present the old slot zero and the new slot
five. Native FFmpeg reproduces all three expected pictures from
each bundled input, including the padded show-existing header.
Native FFmpeg and libvpx reproduce the same pixels from normalized,
split packets. The libvpx wrapper did not produce all presentations
when tested directly on a bundled sample.

The offline gate generates two coded-picture setups for each
variant. It verifies the intra-only flag, previous-picture flags,
the absence of inter reference dimensions, and entropy equality
with the donor key pictures. The existing 24 segmented and 104
hidden-reference entropy replay records are unchanged. The host test
suite and ARM cross-build pass. Xavier hardware qualification for
intra-only and segmentation remains open.

### Experimental VP9 VA frontend

`frontend-vp9-va-20261206T002107Z/verified/` contains the enabled
and default AArch64 builds. The default build exposes no VP9
profiles. The experimental build negotiates Profile 0 with NV12
and Profile 2 with P010 and creates a VA context and surface for
each. An incomplete picture is rejected twice in the same context,
which verifies that admission state clears between attempts.
The DRM observer reports zero NVDEC and VIC submissions during
these queries. Both host builds pass nine tests, including the
VP9 VA checks for active aliases, filter-enum translation,
effective intra contexts, complete-frame offsets and rejection
of unsupported depth and fragmented data.

Stock FFmpeg VP9 decode through the VA frontend remains to be
verified with the retained hardware gates after the NVDEC recovery
control. The current VA path supports complete packet input at
the three measured coded geometries. It does not yet translate
VA submissions that omit the uncompressed header or require
padded VA surface extents.

### NVDEC completion and HEVC status hardening

H.264, HEVC and VP9 check the cleared C5B0 status record after
a successful syncpoint wait. If all 56 bytes remain zero, the
decoder leaves the job unresolved and poisons its participating
reference backings. The experimental VP9 path previously discarded
its pending workspace in this case. HEVC also checks the common
macroblock-error word before publishing its output or refreshing
its reference slots. The word was zero in all 24 retained clean
Main/Main10 vendor reports.

The test transport simulates submit returning EFAULT after possible
kernel acceptance, a wait timeout, and a successful wait with an
entirely untouched status. The H.264, HEVC and VP9 predictive cases
verify that references become inaccessible and job mappings are
retained until decoder teardown. HEVC rejects a report whose only
error is a nonzero macroblock-error word. VP9 rejects invalid block
counts even when firmware writes a statistic and verifies fresh-key
recovery after a completed, reported error.

`frontend-nvdec-status-20261206T003104Z/verified/` contains the
normal and sanitizer logs and AArch64 artifacts. All ten host tests
pass normally, with ASan and UBSan, and with a separate TSan build.
The sanitizer builds use the existing bunnybox cross-build container
for its native GCC runtimes. The 24 segmented VP9 offline comparisons
also pass. These runs submit no Xavier decode jobs and do not identify
the root cause of the earlier hardware fault.

### VA worker generation and dependency tests

Previously, a failed VIC download could poison a VP9 surface while
the public status query still reported it ready and successful. A
pending replacement could also report the preceding generation's
error. Status queries, synchronization and dependency checks now
use the same completed-surface result. The worker propagates a
failed dependency to its destination and keeps each input's own
result.

The real display worker runs against a fake DRM transport in
`tegra-va-worker-vp9`. While a key picture's fence is held, a
second picture queues against its pending reference. Both polls
time out immediately. Removing the key's public ID and dropping
the test's own pointer leaves the reference alive until its queued
consumer completes. A hidden picture publishes a usable backing.
A different live backing for the same logical slot fails before
submission, and a reference generation changed after admission
to the picture assembly is rejected at enqueue.

The test pauses VIC readback and then injects a timeout while a
dependent VP9 job is queued. The source and dependent destination
report the backing failure. The dependent submits no NVDEC job,
and a later inter picture using a healthy slot fails until a
fresh key picture. The test uses the worker and download paths
directly. It sets the CPU access flag in the fixture rather than
invoking the public `vaGetImage` callback.

`frontend-va-worker-20261206T003944Z/verified/` contains the
AArch64 module and logs. All eleven host tests pass normally,
with ASan/UBSan and separately with TSan. The new worker test
passes another 100 runs under each sanitizer build. The libva
configuration check opens the AArch64 module and submits no
NVDEC or VIC jobs. Hardware concurrency and recovery remain
separate acceptance checks.

### VP8 packet, entropy seed and setup evidence

The archived 1280×720 VP8 clip contains one key and eleven
inter pictures with one token partition per picture. Native
FFmpeg and libvpx decodes both match the retained Xavier vendor
output exactly. The vendor key's first partition is 4,508 bytes
and the candidate firmware payload is 49,574 bytes. The first
inter picture has 967 and 2,236 bytes respectively.

`vp8-offline-20261206T004947Z/verified/` records 123 coded
pictures and 120 presentations across seven streams. The
offline gate covers all four partition counts, ROI-driven
segmentation and three hidden alternate-reference pictures.
It checks the quantizer, visibility and refresh mask against
libvpx decoder controls, each encoded token length against
its packet bytes, and both software outputs byte for byte.
Malformed cases include an oversized token length, a truncated
length table, a missing final partition and a partial IVF
packet tag. All twelve host tests pass. The AArch64 parser
and setup probe build, and the 24 segmented VP9 offline setup
and probability records still match the vendor captures.

The initial VP8 probability seed is imported from pinned
libvpx tables and serialized with the public Tegra layout.
Its SHA-256 is
`d3d48e32ef906e45938497304b27e3640e27f2d964b02dfb620d682ac95e10f3`.
For reproducibility, build `tools/vp8-libvpx-oracle.c` with
libvpx development headers matching the runtime or the retained
v1.17.0 headers. Use `tools/generate-vp8-fixtures` followed by
`tools/check-vp8-offline.py`. No independent VP8 NVDEC command
was submitted and no local Xavier VP8 gather is yet available.

### Isolated direct VP8 transport

The candidate adds a synchronous direct VP8 submission path and
isolated `tegra-nvdec-vp8-sequence` probe. The fake DRM test
checks the original payload after the 10-byte or 3-byte prefix,
application and control methods, all picture-plane bindings and
the common probability/history allocation. It bounds fixture
reads and writes to the requested GEM sizes. Synthetic pictures
exercise hidden ALTREF refresh, copying into two aliased reference
slots, retained state on inter pictures, reseeding on a key and
failure with untouched status. A completed error leaves the
previous backing readable and requires a new key. An ambiguous
error pins the mappings and poisons the active reference backing.

`frontend-vp8-transport-20261206T010045Z/` contains the
AArch64 probe and verification logs. All thirteen host tests
pass normally and with ASan/UBSan. Offline parser output and
the probability seed still match the retained checks.

The direct probe has yet to run on hardware. The sector flag,
two-GOB geometry, 128 KiB UV offset, opaque firmware state
updates and exact macroblock count are candidate settings.
The public Tegra implementation and offline prior do not prove
those settings on this Xavier. VP8 remains outside VA capability
advertisement.

### Experimental prefix-free VP8 VA frontend

The VP8 VA frontend accepts stock FFmpeg's full Boolean control
partition and token data after FFmpeg removes the uncompressed
tag. It reconstructs the 19-bit control length from the VA
partition record, verifies each active token size and accepts the
compact derived probability and quantization buffers. The actual
coded submission reparses the bounded partition payload. The worker
uses the caller's explicit resident reference generations rather
than substituting its raw decoder's predicted slots.

The native and VA paths retain the writable mapping inside the
immutable VP8 backing. The host test selects an older client
backing that no longer occupies a raw prediction slot, injects
an ambiguous completion and releases the caller's reference.
The submitted mappings remain pinned and the retired backing
is poisoned. All fourteen host tests passed.

`frontend-vp8-va-20261206T010759Z/` retains the native test
logs, AArch64 builds and FFmpeg traces. Libva negotiated the
opt-in VP8 NV12 profile and left it hidden in the default build.
With the observer and inherited kernel filter active, stock
FFmpeg reached the VP8 gather for the archived 1280×720 key
picture and the generated eight-partition and segmented key
pictures. The traces show submission denial before forwarding.
An older observer is rejected before launching FFmpeg. This
qualifies stock VA buffer ingestion through gather assembly.
Decoded pixels, hidden and inter pictures through stock VA,
and actual Xavier firmware execution remain open.

### Native DRM GEM payload capture

In `native-gem-trace-20261206T011656Z/`, the AArch64 syscall trace
shows successful DMA-BUF mapping and CPU synchronization on the native VP8
GEM, with `process_vm_readv` returning `EFAULT`. The observer's bounded
pipe fallback recovered the 192-byte native setup, which matched the offline
packer byte for byte. It also recovered the expected VP8 stream and entropy
seed and the zero-initialized history range. For the native VP9 key picture,
the 256-byte setup, 3,744-byte probability table, and 1,792-byte tile table
matched the vendor capture byte for byte, and the captured stream matched the
replay input plus zero padding.

The final AArch64 guarded runs under `final/` reproduce those byte comparisons
and show denied submits and unavailable post-submit payloads. These runs
verify the pre-submit bytes through the native GEM mapping. Live firmware
execution and post-fence capture on the native path remain to be exercised.
All 15 host tests passed, and the observer capture test passed with ASan and
UBSan. The logs and the initial failing syscall trace are retained with the
guarded runs.

Reproduce the comparisons from the archived inputs with the checkout's
`tools/check-native-keyframe-capture.py`. Set `native` to the archive's
`final` directory, `vp8` to `vp8-offline-20261206T004947Z/verified`,
and `vp9` to the 320×240 VP9 reference run's `capture` directory.

```sh
tools/check-native-keyframe-capture.py \
    --vp8-trace "$native/vp8.drm.log" --vp8-ivf "$vp8/fixtures/vendor.ivf" \
    --vp8-setup "$vp8/final-vp8-gate/vendor.setup" --vp8-seed "$vp8/seed.bin" \
    --vp9-trace "$native/vp9.drm.log" --vp9-vendor "$vp9/vp9-8.drm.log" \
    --vp9-manifest "$vp9/validated-keyframes.json"
```

The retained result is `final/native-keyframe-comparisons.json`. The verifier
checks exact snapshot sizes and ties each payload to its gather method and
relocation. `final/native-keyframe-negative.log` records rejection of seven
mutations, including mismatched bindings, shortened padding, and a successful
ioctl result contradicting the blocked submission.

### Guarded segmented VP9 binding comparison

`vp9-segmented-guarded-20261206T013339Z/segmented-key-comparisons.json`
compares the corrected candidate's first segmented 320×240 picture at
both depths with the archived vendor submission. All 19 relocation
methods, offsets, flags, shifts and mapping permissions match. Setup,
probability, tile, and logical coded stream bytes match. The corrected
probability, tile, and segment-map input mappings differ from the failed
candidate by having read-write permission.

The backing sizes match except for the native 8,192-byte coded
stream backing versus the vendor's 1,576,960-byte backing. The native
allocation contains 3,941 or 3,966 coded bytes followed by at least a
full page of zero padding. The vendor used separate mapping IDs for
the luma and chroma planes of the same backing. The native candidate
uses one mapping ID with the same backing offsets and sector flags.
These observations do not establish the cause of the hardware fault.

The corrected native input and output segment-map bindings resolve to
distinct 4,096-byte backings, both zero before the first segmented
picture. The unsegmented controls start with the same zero state.
All four attempts ran under both the inherited kernel submit filter and
the observer block. The `both-maps/` traces record both segment bindings
with the final observer. The segment maps and other post-submit snapshots
are unavailable in those traces. Fenced vendor and native map captures
still require live NVDEC.

### FFmpeg software fallback on unadvertised input profiles

`va-decode-fallback-20261206T014003Z/` retains the generated inputs, pinned
FFmpeg 9.0.2 and driver hashes, libva and DRM logs, and per-frame hashes.
With the Tegra module loaded and VA-API requested, FFmpeg rejected the
tested MJPEG 4:2:0, 4:2:2 and 4:4:4, progressive and interlaced MPEG-2
Main, and MPEG-4 SP and ASP profiles during format setup. Each request
continued in software and matched all 12 reference frames and timestamps.
The MPEG-1 fixture selected software without a VA format setup attempt
and also matched all 12 reference frames.

The same explicit VA-API request selected FFmpeg's AV1 decoder, which
failed format setup, exited with ENOSYS, and emitted zero frames. An
explicit dav1d retry produced 12 frames identical to libaom. The diagnostics
recorded zero Tegra submit attempts in every case. These results qualify
the tested FFmpeg software paths. They leave Go-VOD retry behavior
and the corresponding hardware codec cases open.

### Go-VOD startup failure with VA-API submission blocked

`govod-va-blocked-20261206T014424Z/` retains the pinned inputs,
daemon logs, exact FFmpeg arguments, DRM evidence and HTTP outputs.
The three final isolated runs placed the submit filter on the daemon
before startup so ffprobe and all FFmpeg workers inherited it.
Each run rejected all three requests for the same HLS media segment
with HTTP 408 and no bytes. The worker traces confirm blocked H.264
NVDEC attempts.

All three final progressive requests returned HTTP 200, flushed
10,723 bytes and then ended with a truncated HTTP body. Each retained
body has zero decodable video frames and 27 AAC frames. Earlier runs
returned either empty HTTP 500 or a larger truncated HTTP 200 body.
The gate fails the HTTP 200 case and preserves the partial file.
The separate software run decoded each of the five HLS responses and
all 336 progressive video frames with stereo AAC and no engine jobs.

The pinned daemon makes no software retry in this plain VA-API path.
The progressive response can commit while FFmpeg has audio to mux and
video decode is failing. Startup acceptance needs to confirm that
actual video output is available before publishing a successful response.
A failure after publishing video still needs a visibly failed response,
and automatic fallback is a separate requirement.

### Post-reboot VP9 and VP8 qualification

`vp9-recovery-20261206T021722Z/` records the new boot ID, retained
binaries and inputs, engine traces, pixel outputs, and per-run
kernel logs. The previously passing 320×240 plain VP9 key decoded
exactly after reboot, with one NVDEC and one VIC job. The corrected
segmented 8-bit and 10-bit keys each then passed the same checks.
Neither generated a new kernel fault.

At each depth, all 12 pictures in the segmented sequence and all
36 pictures in the segmented/plain/segmented reset sequence match
the native software oracle byte for byte. The traces record one
NVDEC and one VIC job per direct picture. In
`segment-map-reuse.json`, both segment regions have fenced snapshots.
The read map stays byte-identical through each fence. The first
update and the temporal update write a nonzero map, and future
segmented pictures bind and read the last committed output. The
segmented key after the unsegmented sequence starts with a zeroed
read map. The stock FFmpeg VA test also matched all 12 presentations
per depth and verified 12 successful VA EndPicture and NVDEC jobs.
This qualifies the corrected submission on these fixtures. The
observed mapping-permission difference and reboot leave the
original fault cause unproven.

The direct VP8 gate in `vp8-suite/direct-*/` passed seven fixtures
at 320×240 and 1280×720, including the retained vendor clip, all
four token-partition counts, segmentation and alternate references.
There were 123 coded pictures and 120 presentations. Each visible
NV12 image matched the software reference and each hidden reference
added an NVDEC job without a readback. The one-picture stock VA
check also matched the 1280×720 software key exactly.
All seven fixtures subsequently passed the stock FFmpeg VA gate with
the expected NVDEC counts and the same 120 byte-identical presentations.
This includes the three hidden alternate-reference pictures, final
drain, and keyframe and inter-picture segmentation in the retained
fixtures. The AArch64 module still exposes VP8 and VP9 only on the
experimental build options.

The VP9 VA reset gate matched all 36 presentations at both depths.
The alternate-reference and show-existing gate matched all 50
presentations at each depth with exactly 52 NVDEC jobs. It used the
retained split-packet fixtures and verified the expected VA
EndPicture success count. The post-reboot kernel logs for these
isolated functional runs show no new faults.

### Go-VOD progressive video startup correction

Go-VOD branch `danhansen/va-progressive-startup`, commit `15888c7`,
waits for the first complete MP4 fragment containing video before
committing HTTP 200. The startup reader resolves the video track and
checks that its first declared sample has a nonzero size and falls
inside a complete media data box. The wait follows the request
context and has a 30-second startup deadline and a 32 MiB buffered
prefix limit. These limits apply before the response commits. A
later FFmpeg failure aborts the response after process cleanup.

`govod-va-startup-final-20261206T022116Z/` contains the final candidate
binary hash, loopback logs, FFmpeg arguments and DRM traces. The
guarded run reached blocked H.264 NVDEC jobs, returned empty HTTP 408
on repeated HLS requests, and returned empty HTTP 500 on progressive
MP4. The software control produced all five playable HLS responses
and all 336 progressive video frames. The accelerated progressive
control produced all 336 frames with 336 NVDEC, 672 VIC and 336 NVENC
jobs. Its first media box arrived at 2.676 seconds, and the initial AVC
configuration matched the first encoded sample. The Go tests and
focused progressive race tests passed on bunnybox.

This change is in the isolated Go-VOD worktree. The automatic plain
VA-API retry policy remains open.

### Go-VOD automatic VA-API startup fallback

Commit `7b36a1c` on Go-VOD branch `danhansen/va-progressive-startup`
probes the requested decoder and encoder in order. It tries VA on both
axes, software decode with VA encode, VA decode with software encode,
and software on both axes. It caches the selected mode by source revision
and rendition. Plain VA HLS and progressive runs have separate cache
entries. An HLS stream retains the selected mode across seeks once its
init segment is published. Progressive retries use request-local state
and occur before the first video fragment has committed the response.
A hardware attempt preserves some of the startup budget for the next
attempt and invalidates its cached generation after a startup failure.

`govod-va-fallback-final-20261206T023034Z/` retains the final candidate
and input hashes, unmodified FFmpeg arguments, HTTP outcomes and DRM
traces. With the daemon and children under the submit filter, both HLS
and progressive requested VA and probed all four modes in order. Six
hardware probe attempts were canceled. The software workers served
five independently decodable HLS segments and all 336 progressive
pictures with stereo AAC. No rendition submitted an engine job. The
healthy accelerated MP4 delivered the same number of pictures, with
336 NVDEC, 672 VIC, and 336 NVENC jobs and matching initial AVC
configuration. First complete media arrived after 3.059 seconds.

The Go suite and the core and FFmpeg race suites passed on bunnybox.
Argument tests check both mixed frame domains, and a real HTTP unit
test verifies retry after a successful probe followed by audio-only
startup. That request preserves an already-published HLS choice.
The trace establishes the actual hardware jobs in the healthy control.
The cached flag identifies the requested decoder, since FFmpeg can
fall back internally on some software-decodable formats. Successful
mixed-mode hardware output and broader HDR and codec cases still
require functional qualification.

### MPEG-2 vendor reference and progressive firmware replay

`mpeg2-reference-20261206T023319Z/final/` retains 320×240 Main
profile fixtures, the pinned vendor image and binary hashes, software
and vendor pixels, and traces. Each of the progressive default-matrix,
progressive custom-matrix and interlaced streams completed 12 NVDEC
jobs and 12 diagnostic waits. No NVDEC or SMMU fault was logged.
FFmpeg's MPEG-2 VA frontend supplies complete start-coded slices,
explicit forward and backward surface IDs, picture fields and
zigzag matrices. The public Tegra implementation provides a second
description of the input methods and setup fields. [FFmpeg MPEG-2 VA-API source](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_mpeg2.c) · [Public Tegra driver](https://github.com/cyndis/vaapi-tegra-driver)

The independent replay matches all 24 progressive 1,024-byte setup
snapshots, logical streams including their 16-byte end marker trailer,
and all 15 slice offsets per picture. The two streams cover I/P/B
coding and non-symmetric custom intra and non-intra weights signaled
in sequence headers. Each trace status reported 300 macroblocks,
zero bad blocks and no firmware error. The JSON comparisons and
their hashes are retained beside the captures.

The original progressive fixture's worst sample difference against
software is two. Its maximum per-frame mean absolute difference is
0.0191 for luma and 0.0266 for interleaved chroma. The interlaced
fixture is frame-coded and differs by up to 248 sample values. Its
vendor trace uses a 384-byte pitch, bottom offsets of 192 and 96, and
separate luma and chroma DMA-BUFs. The interlaced mismatch's cause
remains open. The present packer is offline and the driver offers
no MPEG-2 VA capability yet.

### Direct Xavier progressive MPEG-2 qualification

`mpeg2-transport-20261206T024648Z/` retains the ARM probe and observer,
host test results, native DRM traces, frame output and hashes. With
both submit guards active, the first progressive job matched the
vendor trace on 47 gather words and 11 relocation descriptors after
normalizing mapping addresses and the syncpoint ID. The setup, coded
bytes, and slice offsets match exactly. The guards withheld the
post-submit status and the probe emitted no pixels.

The isolated live picture then matched the vendor NV12 frame byte
for byte with one NVDEC and one VIC job. Each full 320×240 progressive
fixture had 12 NVDEC and 12 VIC jobs. Both default and custom matrices
produced all 12 vendor-identical frames in display order, including
the open-GOP B pictures that use anchors on either side of a later
I picture. The native trace replay matched all 24 setup records,
logical coded streams and slice tables. Against software, the worst
sample difference was two for both fixtures, with per-frame mean
errors below 0.027 on all planes. The per-run kernel logs recorded
no new entries.

The 17-test host suite and the focused MPEG-2 ASan/UBSan transport
test passed. The fake DRM test covers rejected slice rows, foreign
references, B pictures offered as anchors, explicit firmware failure,
and missing status. Missing status retains the pending mappings and
poisons the referenced backings. An explicit completed error requires
a fresh I picture before prediction resumes. The live probe is
`tegra-mpeg2-setup --decode DRM_NODE INPUT.m2v`, with `--first`
for the single-picture acceptance check. VA callback integration,
additional geometry, interlaced handling and MPEG-1 remain open.

### Stock FFmpeg progressive MPEG-2 VA-API qualification

`mpeg2-va-20261206T025306Z/` retains the experimental and default
modules, profile results, FFmpeg 9.0.2 logs and DRM traces. The
experimental module exposes MPEG-2 Main decode with NV12. The
default build rejects the profile. Empty pictures were rejected
without leaving the surface unusable for another BeginPicture.

The progressive guarded callback reached the same 1,024-byte setup,
10,579-byte coded stream and 60-byte slice table as the qualified
direct key. The interlaced frame fixture failed in VA RenderPicture
before a hardware submission. Stock FFmpeg subsequently decoded
the default and custom matrix progressive fixtures through live VA
at 320×240. Each retained video has twelve successful EndPicture
calls, twelve NVDEC jobs and twelve VIC readbacks. All 24 frames
match the vendor byte for byte in display order. No new kernel
messages appeared during the live run.

All 18 host tests passed, and the new MPEG-2 VA buffer test passed
under ASan and UBSan. The measured scope is progressive Main frame
pictures at the qualified resolution. Broader resolutions, field
and interlaced decoding, MPEG-1, and alternate client matrix and
fragment submission modes remain open.

### Progressive MPEG-2 SD and HD geometry

`mpeg2-geometry-20261206T025711Z/` retains the vendor and guarded
VA captures for 720×480, 854×480, 1280×720 and 1920×1080. The first
VA job at each size matches the vendor's methods, all 11 binding
permissions and extents, setup bytes, coded stream and slice table.
The vendor gives 864×480 and 1920×1088 to firmware for the cropped
cases. The UV offsets for the four sizes are 393,216, 524,288,
1,048,576 and 2,228,224 bytes respectively. Their slice-table
allocations are 8, 8, 16 and 32 KiB.

Stock FFmpeg produced 12 NVDEC jobs and 12 VIC readbacks at each
size. The output matched vendor pixels exactly at 720×480 and
1280×720. The 854×480 and 1920×1080 vendor readbacks differed, so
the geometry gate uses the visible-size software output as its
pixel oracle. The worst native difference was three sample values
across the four fixtures, with a maximum per-frame plane mean
under 0.011. The kernel logs contained no NVDEC or SMMU faults.

The direct 320×240 → 854×480 → 320×240 sequence exercised both
direction changes with 36 decoded and displayed frames. Its pixels
match the independently checked fixture outputs in order. A host
test rejects switching sizes with a P picture even when the caller
retains an older anchor of the requested size. Both original
320×240 matrix cases still match the vendor exactly through VA.
All 18 host tests passed. The MPEG-2 profile remains experimental
and the interlaced and field-picture paths remain open.

### Direct Xavier MPEG-1 qualification

`mpeg1-reference-20261206T030835Z/` contains the generated 320×240
I/P/B fixture, a retained 1280×720 I/P stream, and a constant-color
fixture with the MPEG-1 full-pel flags set in the picture headers.
Software decoding the constant-color fixture gives identical output
with and without those flags.

The new native gather matched the first vendor submission with
MPEG-1 control word 0x2050, the shared application ID, and 11
relocations. Both tested extents passed the guarded setup check.
Eleven of twelve vendor input records were reproduced exactly. One
vendor record contains the correct beginning of the elementary
slice and its sequence-end trailer, followed by additional bytes.
Its length and both direction codes differ from the independently
parsed header. This remains a capture discrepancy. Native input
uses the actual slice extent and parsed motion codes.

Each of the three final fixtures produced 12 NVDEC jobs, 12 VIC
readbacks and 12 software-verified frames. The moving 320×240
output matches the vendor bit for bit. The 1280×720 output differs
from software by at most six sample values, with worst per-frame
plane mean below 0.034. The full-pel output matches software
exactly, with all nine forward and seven backward full-pel flags
present in the corresponding firmware records. Native traces
match the offline replay for every tested picture. All 18 host
tests passed, and the two MPEG-2 VA regressions still match their
vendor output exactly.

The direct functionality is verified. Stock FFmpeg 9.0.2 lists
MPEG-2 VA acceleration and has no equivalent MPEG-1 VA entry point.
The driver therefore still exposes only the MPEG-2 profile through
VA. [FFmpeg MPEG-1 and MPEG-2 decoder registrations](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mpeg12dec.c)

### MPEG-4 Part 2 vendor capture and progressive setup

`mpeg4-reference-20261206T031712Z/` retains the vendor image and
binary hashes, input streams, decoded pixels, and traces for two
320×240 fixtures. Simple Profile uses I/P pictures and scalar
quantization. Advanced Simple uses I/P/B pictures and MPEG
quantization. Each decoded 12 pictures through NVDEC with successful
diagnostic fences and no NVDEC or SMMU faults. The worst differences
against independent software were three sample values in Simple and
two in Advanced Simple. The worst frame chroma mean differences
were 0.103 and 0.037 respectively.

For replay, the elementary stream must include the layer header.
Use `-bsf:v dump_extra=freq=keyframe` when extracting it from these
Matroska inputs. The offline parser reproduced all 24 full setup
snapshots and coded VOP inputs byte for byte, including MPEG-4
B-picture reference distances, quantization matrices and the
16-byte sequence-end trailer. `simple-comparison.json` and
`asp-comparison.json` record hashes per firmware job. The 19 host
tests passed. Native command submission and VA translation are
still separate work.

### Direct Xavier MPEG-4 Part 2 qualification

`mpeg4-transport-20261206T032725Z/` retains the ARM binaries and
guarded and live transport traces. The first native commands for
Simple and Advanced Simple each match the vendor's 53 gather
words and 13 relocation bindings after normalizing addresses and
syncpoint IDs. The guards withheld submission and post-submit
status. The captured setup and coded bytes matched exactly.

After enabling submission for isolated fixture runs, all 12
Simple and all 12 Advanced Simple pictures matched the vendor
NV12 output byte for byte in display order. Each fixture shows
12 NVDEC and 12 VIC jobs. The native setup and stream replay
checks also pass on every submitted frame. The temporal fixture
covers B pictures using both the preceding P and new I anchors
across an open GOP. The kernel logs had no new entries.

The MPEG-4 path retains its colocated, history and picture scratch
allocations across submissions. The host test confirms state
retention, the different MPEG-4 unused backward slot, and mapping
retention when no firmware status is written. All 19 host tests
passed. The MPEG-1 and both MPEG-2 VA regression fixtures retain
their previous output exactly. The native MPEG-4 gate covers
progressive 320×240 input and the tested matrix and motion modes.
VA-API translation and wider feature coverage remain open.

### Stock FFmpeg MPEG-4 Part 2 VA-API qualification

`mpeg4-va-20261206T033333Z/` retains the experimental and default
AArch64 modules, VA and DRM traces, pixel output, and hashes.
Both Simple and Advanced Simple profiles negotiated NV12 with
the option enabled. The default module rejected both profiles.
The stock FFmpeg guarded first VOPs matched the qualification
firmware setup and coded stream byte for byte.

Each live progressive 320×240 fixture yielded twelve successful
VA EndPicture callbacks, twelve NVDEC jobs and twelve VIC jobs.
All 24 frames match the vendor in display order. The synthetic
header check compares all 24 submitted setup regions exactly
with the direct replay. Within the reconstructed VOPs it finds
changes only in the five VOP time-increment bits. Macroblock
bits and coded padding are byte-equivalent after masking those
bits. The 6 fps Advanced Simple fixture crossed a whole-second
boundary with B pictures. All twelve output frames stayed within
two sample levels of native software and its maximum per-frame
plane mean was below 0.036. No new NVDEC or SMMU fault was seen.

All 20 host tests passed, and the focused VA buffer test passed
with ASan and UBSan. The current experimental frontend
is qualified for the tested progressive resolution and
resync-disabled Simple and Advanced Simple paths. Broader
resolutions and input features remain open.

### Native P012 through NVDEC, VIC and VA-API

`p012-reference-20261206T033817Z/` retains the two vendor captures,
native guarded traces, live outputs and ARM module hashes. The vendor
HEVC Main12 and VP9 Profile 2 captures match the independent
12-bit references in `codec-failure-audit/native12/`. The first
native guarded submissions match the vendor setup and picture
bindings, with chroma at 1,966,080 bytes in both native tiled
backings. Both vendor VIC traces use pixel format 99 on input
and output.

The direct probes decoded the first key and all twelve pictures of
each 1280×720 fixture. Stock FFmpeg VA subsequently produced all
12 frames per fixture with 12 NVDEC jobs, 12 VIC jobs and exact
P012 output. Of 16,588,800 samples per stream, 5,393,526 HEVC and
5,728,158 VP9 samples have nonzero bits below P010 precision. Those
bits match the independent references and the four padding bits
are zero. The HEVC and VP9 8-bit and 10-bit VA regressions also
match software exactly. The live gates show no NVDEC or SMMU fault.

The module with P012 disabled rejects the Main12 profile and
offers only P010 for VP9 Profile 2. The experimental module offers
P012 for Main12 and both P010 and P012 for VP9 Profile 2. All 20
host tests pass. The qualification is native 4:2:0 readback on
the tested fixtures. Separate range-extension tools, chroma
formats, and P012 processing and encode remain open.

### HEVC Main12 at the advertised coded-size endpoint

`hevc-main12-boundary-20261206/qualified/` records three 12-picture
streams using 12-bit 4:2:0 at 24 fps. They cover 1920×1080 coded and
visible, 1920×1088 coded and visible, and the same 1088-line coded
stream with its conformance-window crop set to 1080 visible lines.
The retained headers confirm six B pictures per stream. Each run
records 12 VA pictures, 12 NVDEC jobs and 12 VIC readbacks.
The guarded controls submit no hardware work and the successful
windows show no new media faults.

All 36 P012 frames match native software in visible sample values
and display order. Both significant bits below P010 precision occur
on all three planes in every frame, and the four padding bits stay
zero. The precision counts, compressed raw readbacks and hashes
of the uncompressed streams are stored with the logs. The Main12
profile reports its 1920×1088 upper bound in
`hevc444-1080-20261206/bounds/bounds.tsv`.

### Xavier H.264 Constrained Baseline CAVLC encode

`nvenc-h264-baseline-20261206T034957Z/` retains the vendor trace,
native firmware captures, encoded streams and raw reconstructions.
The capture uses the documented NVENC profile and entropy
controls. [NVIDIA MMAPI encoder controls](https://docs.nvidia.com/jetson/l4t-multimedia/classNvVideoEncoder.html)

The matched Main and Constrained Baseline vendor pictures change
only five firmware words at 0x64, 0x68, 0x1a8, 0x1408 and 0x140c.
The latter two are entropy-dependent quantization controls.
`native/baseline-controls.json` verifies the selected fields in
all 32 native records against the vendor captures. The native and
stock FFmpeg VA sequences each encode one IDR and seven P pictures
at both 320×240 and cropped 854×480. Every output signals profile
66, constraint set 1 and CAVLC. Both direct reconstructed sequences
match independent software decode byte for byte. The VA sequences
also decode all eight pictures at the expected dimensions.

All 20 host tests passed. The packed-header test exercises Baseline
with CAVLC and rejects a CABAC PPS or a missing constraint.
The sampled Main and High outputs match the previously qualified
binary byte for byte. The functional Baseline cases exercise
progressive 8-bit 4:2:0 and constant-QP I/P coding.

### Xavier H.264 Constrained High encode

`nvenc-h264-constrained-high-20261206T035554Z/` retains the
matched NVIDIA SDK High and Constrained High captures. All eight
8 KiB picture setup records match byte for byte. The resulting
elementary streams differ only at the SPS constraint byte, where
Constrained High sets bits 4 and 5. [NVIDIA encoder profile documentation](https://docs.nvidia.com/jetson/archives/r36.4.4/DeveloperGuide/SD/Multimedia/AcceleratedGstreamer.html)

The native High and Constrained High runs reproduce that same
SPS-only difference at 320×240 and cropped 854×480. Each of the
four mode and size combinations encodes eight I/P pictures, and
all reconstructed NV12 frames match the independent software
decoder. The VA client uses the ordinary High profile and supplies
a packed SPS with both constraint flags. Its two NVENC jobs emit
one CABAC IDR and one P picture with the supplied signaling, which
both decode independently. The Main packed-header regression and
all 20 host tests pass.

The stock FFmpeg 9.0.2 VA encoder offers the ordinary High profile.
The checked Constrained High VA path uses packed SPS input from
the VA client. [FFmpeg H.264 VA encoder profile table](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode_h264.c)

### H.264 High 4:4:4 Predictive decode on Xavier NX

The board evidence is in
`~/Containers/recognize-backend/state/vaapi-tegra-review/avc444-decode-reference-QC3ES1rE/`.
It includes bitstream headers, software output, DRM traces, picture plans,
direct firmware setup, kernel logs and input hashes. The experimental
direct probe is commit `083477a` on `research/h264-high444-decode`.

| Path | 4:2:0 control | 4:4:4 result |
|---|---|---|
| NVIDIA MMAPI through nvmpi | SDK High and independent x264 High produced frames and engine submissions | The SDK lossless clip, direct NVENC lossless clip and independent lossy x264 clip each failed in the parser before any NVDEC submit. |
| Direct NVDEC application 3 | The independent 320×240 High clip matched all three software planes byte for byte. Firmware completed 300 macroblocks. | The 320×240 lossy clip and the 320×240 and 854×480 lossless clips each returned firmware status 40 with zero completed macroblocks. The firmware marked all 300 or 1,620 macroblocks as erroneous. No kernel media fault was observed. |

The independent control pair used x264 with one IDR, QP 20, a flat
quantization matrix and CAVLC. The software oracle produced NV12 and
NV24 respectively. To reproduce the direct comparison, build
`tegra-nvdec-idr` from the research commit and run it with
`high-lossy-320x240 yuv420p.h264 yuv420p.yuv control.nv12 idr.plan`
and `high444-lossy-320x240 yuv444p.h264 yuv444p.yuv test.nv24 idr.plan`
from the evidence directory. Set `TEGRA_H264_SETUP_DIR` to a separate,
existing output directory per run to retain the packed firmware request.
The research probe requests the documented NV24 picture layout, 4:4:4
chroma and SPS lossless transform bypass when applicable. The public
structure is evidence for a candidate request layout. The tests have
yet to establish whether a different Tegra194 firmware revision or
configuration can decode the profile. The published AGX Xavier matrix
lists it, while the Xavier NX Linux guide documents NV12 output for
H.264. Keep 4:4:4 decode outside the verified VA profiles pending a
successful independent decode. [Public NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [AGX Xavier data sheet](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/3X/8/5/858a655a016a799373995f5ebd7a16754da946e8.pdf#page=17) · [Xavier NX Linux feature guide](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html)


### MPEG-2 interlaced frame pictures through VA-API

`mpeg2-interlaced-xL1KHzwF/` retains the fixtures, software and hardware
output, driver, guarded setup captures, engine counts and per-plane
error measurements. The original vendor interlaced capture had a peak
sample error of 248. Direct NVDEC with woven tiled output completed the
same 12 pictures, including I/P/B pictures and the final padded slice
row at 320×240. Direct and VA output matched exactly. The independent
software comparison had maximum luma and chroma errors of two code
values and worst per-frame mean errors of 0.0192 and 0.0264 or less.

Two more interlaced streams exercise actual temporal separation and both
field orders. Each was generated from 48 Hz `testsrc2` using FFmpeg
`tinterlace` with `interleave_top` at 720×480 and `interleave_bottom`
at 1920×1080. Encode twelve frames with `-c:v mpeg2video -pix_fmt yuv420p
-flags +ildct+ilme -g 6 -bf 2 -q:v 5`, and generate the software NV12
oracle with `-vf format=nv12 -c:v rawvideo -f rawvideo`. Both guards
reached the blocked gather. Both live runs recorded twelve successful
VA callbacks, NVDEC submits and VIC readbacks. The SD peak luma/chroma
errors were 2/2 and the HD peaks were 2/3. Progressive and custom-matrix
MPEG-2 outputs still matched the vendor exactly. The direct MPEG-1
and MPEG-4 SP/ASP control outputs also matched the retained hardware
references. The host suite passed all 20 tests.

This qualification covers interlaced frame pictures. Individual top and
bottom field pictures have a separate pairing and reference lifetime
requirement. The frontend rejects either field structure before submission.
[NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### Separately coded MPEG-2 field pictures on Xavier

`mpeg2-fields-gyjb7R7G/` retains both 320×256 fixtures with input hashes,
encoder parameters, independent software output, reference traces and
direct readback. Build the MPEG Software Simulation Group reference
encoder from `mobinsheng/mpeg2codec` revision `ec1d695` using
`make -C src/mpeg2enc CFLAGS="-O2 -std=gnu89 -fcommon"`. Run
`tools/make-mpeg2-field-fixtures` with that encoder and its `par/PAL.par`.
Debian mjpegtools 2.2.1's field mode crashed in `MacroBlock::FieldME()`
on its second field. The reference encoder produced both field orders,
24 actual field pictures and 12 software frames per stream.
[Reference MPEG-2 encoder source](https://github.com/mobinsheng/mpeg2codec/tree/ec1d695)

NVIDIA's field submission uses a 384-byte pitch, field offsets of 192 and
96 in 256-byte units for luma and chroma, and firmware layout value 1.
The second field has its own fenced submission and the second-field bit.
An initial I field is paired with a P field. The vendor produced all 12
output frames per stream, with 24 captured setups for the top-first
fixture and 23 for the bottom-first fixture.

The direct driver uses one woven TBL backing per pair, with a 320-byte
pitch and zero field offsets. Each stream produced 24 NVDEC and 12 VIC
jobs with 12 output frames in display order. Maximum luma/chroma errors
against software were 4/2 code values for both field orders. The worst
per-frame mean was below 0.042 for luma and 0.065 for chroma. VA frontend
pairing and shared surface publication remain separate acceptance work.
[NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### Separately coded MPEG-2 field pictures through VA-API

`mpeg2-field-va-WiVHrKLz/` retains the FFmpeg 9.0.2 traces, guarded
and live qualification and software comparisons. The top-first and
bottom-first fixtures each had 24 successful VA EndPicture callbacks,
24 NVDEC jobs and 12 VIC readbacks. The 24 complete output frames
matched the direct decoder byte for byte. The peak error against
software remained four code values for luma and two for chroma.
Progressive, custom-matrix and frame-interlaced VA gates also passed.

The initial live trace exposed an end-of-sequence case in elementary
streams: FFmpeg attached the four-byte sequence-end start code to the
last slice. The VA frontend trims that exact final suffix before the
firmware packer supplies its own end records. It retains one field per
context and blocks unrelated surface operations while the pair is open.
The worker tests verify that neither an abandoned first field nor a
failed second field can publish a partial surface.
[FFmpeg MPEG-2 VA frontend](https://www.ffmpeg.org/doxygen/trunk/vaapi__mpeg2_8c_source.html) · [libva MPEG-2 picture parameters](https://intel.github.io/libva/va_8h_source.html)


### H.264 MBAFF frame pictures through VA-API on Xavier

`h264-mbaff-CWM1DCQh/` retains both field orders at 320×240 and 854×480,
vendor traces, weighted and unweighted spatial and temporal B-prediction
controls, and the guarded and live acceptance results. Generate 12 frames
from 48 Hz `testsrc2` with `tinterlace=mode=interleave_top` or
`interleave_bottom`. Encode in libx264 with High profile, the slow preset,
one thread and these x264 parameters:

```text
tff=1:keyint=12:min-keyint=12:scenecut=0:ref=3:bframes=2:slices=2
```

Use `bff=1` in the bottom-first 854×480 clip. For the four 320×240
top-first controls append `direct=spatial` or `direct=temporal` and
`weightb=0` or `weightb=1`. Use FFmpeg's native H.264 decoder with
`-vf format=nv12 -fps_mode passthrough -f rawvideo` to create the
`fixture.software` files. The headers carry frame_mbs_only=0 and
mb_adaptive_frame_field_flag=1. The 320×240 case codes a 256-row
macroblock extent and crops it to 240 rows at presentation.
[FFmpeg libx264 options](https://ffmpeg.org/ffmpeg-codecs.html)

The first woven path matched both spatial controls. Temporal
B prediction caused large sample errors even with weighting disabled.
POC normalization, vendor PPS defaults and separated field storage
each left the original mismatch unchanged. Packing live firmware
DPB entries in slot order fixed early frames and still failed after
an earlier table entry was dropped. Persistent entry assignment
with holes retained fixed both field orders in the woven layout.
All six VA fixtures matched native software byte for byte, with 72
NVDEC and 72 VIC jobs in total. The vendor stack also completed its
decode jobs, but its exported pictures differed substantially from
software. The VA qualification uses the native decoder as the
pixel oracle. Separate single-field H.264 pictures remain outside
this gate. [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [FFmpeg H.264 VA glue](https://ffmpeg.org/doxygen/trunk/vaapi__h264_8c_source.html)


### H.264 PAFF field pictures through VA-API

`h264-paff-TX2B7xAA/` retains the JM source identity, streams, software
oracles, libva and firmware traces, and the complete qualification runs.
Build `linzhenan/JM` revision `fab245b` with `bash unixprep.sh` and
`make -C lencod CFLAGS="-O2 -std=gnu99 -fcommon -fno-strict-aliasing
-fsigned-char -ffloat-store"`. Use 320×256 `testsrc2` at 48 Hz with
`tinterlace=mode=interleave_top`. The encoder source is twelve planar
4:2:0 frames. Override `bin/encoder.cfg` with `SourceWidth=320`,
`SourceHeight=256`, `FrameRate=24`, `FramesToBeEncoded=12`,
`ProfileIDC=100`, `PicInterlace=1`, `MbInterlace=0`,
`NumberBFrames=2`, `HierarchicalCoding=0`, `NumberReferenceFrames=2`
and `SearchRange=16`. Set the input, bitstream and reconstruction
paths with `InputFile`, `OutputFile` and `ReconFile`.
[JM 19.0 source](https://github.com/linzhenan/JM/tree/fab245b) · [JM interlace parameters](https://iphome.hhi.de/suehring/tml/JM%20Reference%20Software%20Manual%20%28JVT-AE010%29.pdf#page=53)

The hardware qualification compared all 182 frames byte for byte
against native FFmpeg. VA and NVDEC counts include each separately
coded field. VIC counts equal the complete output frame counts.

| Stream | VA/NVDEC pictures | Exact output frames |
|---|---:|---:|
| JM top-first field fixture | 24 | 12 |
| CVPA1_TOSHIBA_B.264 | 138 | 90 |
| camp_mot_picaff0_full.26l | 45 | 30 |
| CAPAMA3_Sand_F.264 | 79 | 50 |

The direct driver also reproduced all twelve JM frames with its own
firmware submissions and a typed reference plan. The NVIDIA MMAPI
reference exported nonmatching pixels on the JM, Camp and mixed
clips, and its Toshiba run terminated after 21 captured setups.
The FFmpeg native software output supplies the pixel oracle.
[FFmpeg H.264 conformance assets](https://fate-suite.ffmpeg.org/h264-conformance/) · [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)

The ITU-T AVCCAPAMA-2 stream `cama1_vtc_c.avc` closes the
bottom-first field-pair check. Its first 720×480 frame contains a
bottom I field followed by a top P field. The next three pictures
are MBAFF. The VA trace on `932e7f5` confirms both field parities
and five successful EndPicture calls. Five NVDEC jobs and four VIC
readbacks produced four frames byte-identical to both native FFmpeg
and the reconstruction delivered in the ITU archive. The kernel log
records no new media fault. Tests and hashes are retained in
`paff-bottom-20261206/acceptance/`.
[ITU-T H.264.1 §6.6.20.14](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.264.1-201410-S%21%21PDF-E&lang=f&type=items#page=32) · [ITU-T conformance archive](https://www.itu.int/wftp3/av-arch/jvt-site/draft_conformance/AVCv1/cama1_vtc_c.zip)


### H.264 MVC base and dependent views on Xavier

`h264-mvc-A8zx5FZ5/` retains the vendor capture, independent JM
per-view reconstructions, typed firmware-reference plans, and direct
qualification. The existing `xavier-decode-matrix/make-stereo.sh`
describes fixture generation. AVC input SHA-256 is
`ad214286a1704e2ef2a12677e4472669829da63fa2fbd64e3575ae9272ec839a`.
The two views are an asymmetric original and its mirror. JM 19.0
revision `fab245b`, built with the same compiler settings as the PAFF
encoder, independently decoded both views with
`ldecod.exe -d decoder.cfg -p InputFile=mvc.h264
-p OutputFile=mvc-oracle.yuv -p DecodeAllLayers=1`. Repack each I420
sequence as NV12 and concatenate the base and dependent sequences
in that order for the direct gate.
[JM 19.0 source](https://github.com/linzhenan/JM/tree/fab245b)

The vendor submitted all 24 pictures, including dependent type 20
NAL units. Its reference table contained one alias of the current
base backing for each inter-view list. Both vendor map selections
previously produced the same interleaved output. The direct decoder
matched all 12 independent JM frames in each separately extracted
view, byte for byte, with 24 NVDEC and 24 VIC jobs. The pinned
FFmpeg 9.0.2 VA run decoded the 12 base-view frames exactly.
Dependent-view VA submission remains to be qualified. The pinned
FFmpeg H.264 decoder has no MVC view-selection option.
[NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [FFmpeg MVC software decoder proposal](https://www.mail-archive.com/ffmpeg-devel%40ffmpeg.org/msg190357.html)


### H.264 Stereo High dependent-view qualification through VA-API

`h264-mvc-A8zx5FZ5/va-qualified/` and
`h264-mvc-A8zx5FZ5/b-frames/va-qualified/` retain the I/P and
B-picture qualification. Generate the second fixture with the
same JM Stereo High configuration and the recorded SPS fix.
Use 12 frames of 1280×720 `testsrc2` at 24 fps and its mirror
as the two sources. Set `NumberBFrames=2`, `HierarchicalCoding=0`,
`FrameSkip=0`, `SearchRange=16` and `Transform8x8Mode=0`.
Decode both views independently with JM and retain them as the
grouped NV12 oracle for the test.

The client uses standard libva picture and slice buffers and a
single Stereo High decode context with distinct per-view
surfaces. All twelve frames of each requested view matched JM
byte for byte in display order on both streams. Both-view output
required 24 NVDEC and 24 VIC jobs per stream. Base-only required
12 NVDEC and 12 VIC jobs. Dependent-only required 24 NVDEC and
12 VIC jobs because prediction still uses the base view.
The B fixture exercises non-temporal base pictures that are
retained for their dependent views. Stock FFmpeg 9.0.2 still
uses the separately verified base-only path.
[libva Stereo High profile](https://intel.github.io/libva/group__api__core.html) · [GStreamer MVC VA buffers](https://github.com/GStreamer/gstreamer-vaapi/blob/master/gst-libs/gst/vaapi/gstvaapidecoder_h264.c)

### HEVC 4:2:2 format checks on Xavier

`hevc-422-L39aF8Vs/` retains matched x265 320×256 four-picture
fixtures, native software outputs, headers, vendor submits and
the parsed status summary. The generator uses 24 Hz `testsrc2`,
a single reference GOP with `keyint=4:bframes=0` and native
4:2:2 at 8, 10 and 12 bits. Compare lossless fixtures with
`lossless=1` and lossy fixtures with `qp=26`. Read the
firmware error word and decoded block counters for each submit.

| Fixture | Firmware result |
|---|---|
| 4:2:0 8-bit lossless and lossy, 4:4:4 8-bit lossless | Four pictures per fixture, with 1,280 intra and inter blocks combined per picture and error zero |
| 4:2:2 8-bit lossless and lossy | Four submissions each, all error 3 with zero decoded blocks |
| 4:2:2 10-bit lossless | Four submissions, two error 3 and two error 5, all with zero decoded blocks |
| 4:2:2 10-bit lossy | Four submissions, all error 3 with zero decoded blocks |
| 4:2:2 12-bit lossless | Vendor capture-plane configuration failed before NVDEC submission |

The 8- and 10-bit setups carry chroma_format_idc=2. The wrapper can
return raw frames even when the engine reports zero decoded blocks.
The firmware results reproduce with lossless and lossy input on this
stack. Keep the tested 4:2:2 profiles outside VA qualification.
[NVIDIA Video Codec SDK format support](https://developer.nvidia.com/video-codec-sdk) · [NVIDIA NVDEC picture and status ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)

### VC-1 Advanced vendor capture on Xavier

`vc1-reference-tD7Kylgp/small/complete/` retains a successful
OMX decode of the first twelve access units of the FATE
`SA00040.vc1` stream at 176×144. Use `ffprobe -f vc1
-show_packets -show_entries packet=pos,size -of json` to split
the access units from the source. The reference harness is the
archived `qualified-omx` probe with its component name changed
from `OMX.Nvidia.h265.decode` to `OMX.Nvidia.vc1.decode`. The
capture uses the R36.5.2 NVIDIA libraries and the observer's
`TEGRA_DRM_VC1_SETUP=1` setting for coded input and slice offsets.
The source and binary hashes are retained alongside the result.

The first job selects application 2 and control 0x2052. It contains
56 gather words and 14 relocations, with setup at 0x404,
compressed data at 0x408, offsets at 0x410 and completion status
at 0x424. Twelve records report 99 completed macroblocks each,
zero macroblock errors and zero firmware errors. The twelve
exported NV12 frames match native FFmpeg byte for byte. This
qualifies a vendor reference for direct VC-1 work. The separate
720×480 Advanced fixture exceeded the OMX harness's default
compressed buffer, and the WMV3 Main fixture remains available
for profile coverage.
[FFmpeg VC-1 conformance assets](https://fate-suite.ffmpeg.org/vc1/) · [NVIDIA VC-1 picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### Progressive VC-1 Advanced through VA-API on Xavier

`vc1-reference-tD7Kylgp/qualified/` retains the guarded and live
captures, software oracles, and FFmpeg configuration. The standalone
probe consumes the first twelve SA00040 access units and matches
both the independent software and OMX NV12 references byte for byte.
Its setup uses a four-byte input offset, two VC-1 end records,
application 2, control 0x2052, and an independently allocated
block-linear output. The first picture completed 99 macroblocks.

Stock FFmpeg 9.0.2 source was built with the VC-1 decoder, parser,
VC-1 VA hardware acceleration, and `extract_extradata` enabled.
Its VA client sends a standard bitplane buffer and removes the
frame start code from the slice bytes. The driver restores that
prefix before submitting the compressed bitplanes and picture
header. All four FATE fixtures reached the engine and drained
completely. Every readback matched software byte for byte.

| Fixture | Visible size | NVDEC jobs and exact output frames |
|---|---|---:|
| SA00040.vc1 | 176×144 | 15 |
| SA00050.vc1 | 320×240 | 30 |
| SA10091.vc1 | 720×480 | 30 |
| SA20021.vc1 | 704×480 | 60 |

The shared MPEG-2 transport also passed its progressive, matrix,
interlaced-frame and paired-field regressions. The VC-1 qualification
covers progressive Advanced I/P and skipped P pictures. B pictures,
range remapping, Main and Simple, and interlaced VC-1 remain separate
acceptance work.
[FFmpeg FATE VC-1 fixtures](https://fate-suite.ffmpeg.org/vc1/) · [FFmpeg VC-1 VA frontend](https://ffmpeg.org/doxygen/trunk/vaapi__vc1_8c_source.html) · [Published Tegra VC-1 decode reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328560.html)


### WMV3 Main Profile through VA-API on Xavier

`vc1-reference-tD7Kylgp/main-profile/` retains the VA, native
software and NVIDIA OMX results. Remux FATE fixtures
`SMM0015.rcv` and `SMM0005.rcv` using `ffmpeg -i INPUT -map 0:v:0
-c:v copy OUTPUT.mkv`. The SMM0005 RCV parser reports an EOF
demux error after all 24 declared packets. Verify the remux
contains all 24 packets, then decode it as Matroska for the
hardware and software tests.

SMM0015 has 25 I/P frames at 720×576. All match native software
byte for byte. SMM0005 has 24 I/P/B frames at 720×480. All match
NVIDIA OMX byte for byte, with 24 NVDEC jobs and 24 VIC readbacks.
Display-order B frames 9, 11, 13, 15, 17, 19 and 21 differ from
native FFmpeg on both hardware paths. Every other frame matches
software. The vendor setup matched the direct driver except for
its equivalent bitstream placement without a skipped padding word.
Reproduce the NVIDIA capture with the complete 37-byte RCV
sequence header as the OMX configuration packet, followed by
the compressed payloads as individual frame packets.
[FFmpeg FATE VC-1 fixtures](https://fate-suite.ffmpeg.org/vc1/) · [Tegra VC-1 framing reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328560.html)

The archived Simple Profile SP@ML stream has an older WMV3
sequence revision. NVIDIA OMX and the trial VA path complete
the initial I frame and report firmware error 8 on P frames.
The vendor exports frames after the errors, and they differ from
software. This early sequence has the RTM reserved bit cleared.
The later Simple Profile fixtures below use the finalized value.
[Archived WMV9 Simple Profile sample](https://samples.ffmpeg.org/V-codecs/WMV9/wmv-samples/)


### MV-HEVC base-view decoding through VA-API

`mv-hevc-D6U9290F/` retains the two native view references, the
vendor trace, guarded VA requests and live base-view output.
The 1280×720 Annex B fixture has twelve VCL NAL units in each
layer. NVIDIA submitted twelve pictures. Each declared coded
payload included VCL from both layers, yet the output contained
twelve pictures, all identical to the independent base-view
oracle. Native FFmpeg decoded both views and produced distinct
references.

The VA base-view request originally failed on the two extra
slice-header bits signaled in the PPS. The driver reads those
bits before slice type and forwards their length to the firmware.
The RPS skip span continues to start after slice type. Twelve
base-view pictures now match the native decoder byte for byte,
with twelve NVDEC jobs and twelve VIC readbacks. The guarded
dependent-view request fails before any submit. This result
qualifies base-view playback and narrows the remaining
dependent-view question to the firmware interface. The public
HEVC picture structure supplies temporal reference lists. The
NVIDIA Xavier forum also records the absence of an MV-HEVC
software implementation for this platform.
[NVIDIA Xavier MV-HEVC discussion](https://forums.developer.nvidia.com/t/hevc-multiview-coding-on-xavier-nx/180551) · [Public NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### Interlaced VC-1 Advanced through VA-API on Xavier

`vc1-field-Ov4KKPar/` retains the original FATE clips, access units,
software references, vendor capture, guarded and live driver traces,
and acceptance outputs. The R36.5.2 NVIDIA OMX trace shows separate
NVDEC jobs for the 0x0d frame and 0x0c second-field payloads. Both
initial jobs reported 1,350 macroblocks with zero errors. OMX
exported two images before its userspace process crashed. The
direct and VA runs use the native FFmpeg decoder as the pixel
oracle.

| Fixture | Size | NVDEC jobs | VIC jobs | Output frames matching software |
|---|---|---:|---:|---:|
| SA10143.vc1, direct | 720×480 | 60 | 30 | 30 |
| SA10143.vc1, VA | 720×480 | 60 | 30 | 30 |
| ilaced_twomv.vc1, VA | 1920×1080 | 19 | 13 | 13 |

All captured firmware statuses on the direct and VA runs had
zero macroblock, firmware and slice errors. The mixed fixture
switched between frame and field coding within one VA context.
A trial that decoded only the first twelve packets drained its
last reference ahead of a B picture present in packet thirteen.
The complete clip comparison accounts for output reordering.
The progressive Advanced gate also passed all 135 pictures.
[SA10143](https://fate-suite.ffmpeg.org/vc1/SA10143.vc1) · [ilaced_twomv](https://fate-suite.ffmpeg.org/vc1/ilaced_twomv.vc1) · [Published Tegra VC-1 decode reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328560.html)


### WMV3 Simple Profile through VA-API on Xavier

`vc1-simple-lALtA8bk/` retains three Microsoft WMV9 VCM fixtures
from the FFmpeg sample archive and the board captures. Their
WMV3 sequence starts with bytes `0f f1 8a 01`. Remuxing from AVI
to Matroska omits empty AVI video slots and leaves 178, 192 and
193 coded packets at the three quality settings. The Simple VA
profile uses the firmware's shared Simple/Main value and the
same start-code framing as Main. Each packet had one successful
NVDEC job and one VIC readback. All 563 output pictures matched
the native software decoder byte for byte.

The fixtures are 640×480 at approximately 24 fps. They exercise
Simple syntax beyond the published Simple Level ML size limit.
A current low-resolution conformance stream is still needed for
the normative level matrix. The early 352×288 SP@ML sample above
continues to record a vendor failure with its pre-standard
sequence value.
[Archived Simple Profile sequences](https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples/) · [SMPTE RP 228 conformance matrix](https://pub.smpte.org/pub/rp228/rp0228-2008.pdf#page=9) · [DVB VC-1 decoder levels](https://www.etsi.org/deliver/etsi_ts/102000_102099/102005/01.02.01_60/ts_102005v010201p.pdf#page=30)


### Advanced VC-1 range mapping through VA-API

`vc1-range-Vv7l3pP4/` retains the original clips, entry-point
variants, the NVIDIA OMX traces, and the direct driver's guarded
and live VA outputs. The source pictures are unchanged. The
oracle applies SMPTE 421M sections 6.2.15 and 6.2.16 to native
software NV12, whose decoder does not apply these Advanced marks.

The NVIDIA R36.5.2 path binds display luma at 0x428 and display
chroma at 0x42c. The prediction buffers remain in the usual
picture slots. With both maps enabled, the first twelve output
pictures at 176×144 and 720×480 matched the formula byte for
byte. The transform field stores the low byte of the pitch.
The full FrameStride carries the 768-byte pitch for the wide
fixture. The VA path verified that the progressive and woven
display planes need no separate bottom-field offsets.

On the chroma-only fixture, OMX returned buffers after NVDEC
reported zero decoded macroblocks, 99 macroblock errors and
firmware error 11. The initial direct trial also reported zero
decoded macroblocks and 99 errors. Enabling luma transform in
the firmware setup, then pairing the unchanged reference luma
with the mapped chroma in VIC, gave exact results and clean
firmware completion. Varying map values through 7 did not cause
the failure when the luma flag was present.

| VA case | Output pictures | NVDEC jobs |
|---|---:|---:|
| Luma only | 15 | 15 |
| Chroma only | 15 | 15 |
| Combined, both coefficients 7 | 15 | 15 |
| Combined, 720×480 progressive | 30 | 30 |
| Combined, 720×480 paired fields | 30 | 60 |
| Combined, 1920×1080 mixed frame and field coding | 13 | 19 |

[VC-1 range mapping formula and syntax](https://pub.smpte.org/doc/st421/20060224-pub/st0421-2006.pdf#page=45) · [NVDEC register ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b0.h) · [Public NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### WMV3 Main range reduction through VA-API

`wmv3-rangered-Pzki2zqe/` retains the fixtures, NVIDIA OMX
captures, independent prediction oracle and guarded VA test.
The decoder setup restores the sequence flag at byte 0x6e.
Reduced pictures program both transform coefficients to 7 and
bind two display planes. Pictures with the per-frame flag clear
retain their regular output path. The reference register bindings
continue to use the reconstructed pixels in their coding range.

| Fixture | Motion and range conditions | Exact output |
|---|---|---:|
| SMM0015 inactive | I/P, syntax enabled, all frame flags clear, native baseline comparison | 25 |
| SMM0015 active | I/P, alternating range groups, NVIDIA OMX comparison | 25 |
| SMM0005 active | I/P/B, B pictures follow the next display-order anchor, NVIDIA OMX comparison | 24 |
| SMM0015 analytical | One original I picture and seven all-skipped P pictures, both directions of range transition | 8 |

The analytical sequence starts from the native software
reconstruction of the unmodified I picture. The oracle converts
the raw anchor before prediction if the range changes and applies
display expansion independently. All eight VA outputs matched.
Native FFmpeg matched the first reduced I frame and diverged on
the seven subsequent skipped pictures. Its software motion path
scales the displayed reference when the current reduction flag
is set. The firmware passed the independent oracle while matching
NVIDIA on both real-motion sequences.

[VC-1 picture syntax and range-reduction rules](https://pub.smpte.org/doc/st421/20060224-pub/st0421-2006.pdf#page=140) · [Published Tegra VC-1 decode reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328560.html) · [FATE VC-1 fixtures](https://fate-suite.ffmpeg.org/vc1/)


### VC-1 BI pictures and fields through VA-API

`vc1-bi-hQ42B9c9/` retains the first hardware trials, vendor
Main reference, reproducible fixtures, and acceptance output.
The fixture generator reuses an existing intra payload while
changing the picture type and the syntax specific to BI.
The SA10143 variants replace its first B/B pair with B/BI,
BI/B, or BI/BI. Their neighboring interlaced anchors are
unchanged. Each fixture drains 30 identical NV12 pictures
through native FFmpeg and the VA driver. The Main clip retains
the normal decoder differences on the seven original B frames.
It matches the R36.5.2 NVIDIA OMX output byte for byte.

| Fixture | Reference | NVDEC jobs | Exact output pictures |
|---|---|---:|---:|
| SA00040 with progressive BI | native FFmpeg | 16 | 16 |
| SMM0005 with progressive BI | NVIDIA OMX | 24 | 24 |
| SA10143 with B/BI | native FFmpeg | 60 | 30 |
| SA10143 with BI/B | native FFmpeg | 60 | 30 |
| SA10143 with BI/BI | native FFmpeg | 60 | 30 |

The host test also decodes a BI after an I, rejects it as
a P-picture reference, then decodes successfully using the I.
[VC-1 specification](https://pub.smpte.org/doc/st421/20060224-pub/st0421-2006.pdf) · [FATE conformance sources](https://fate-suite.ffmpeg.org/vc1/)


### MPEG-4 Part 2 geometry from 160×120 to 1920×1080

`mpeg4-geometry/` retains the input streams, VA traces, native
software pixels, NVIDIA-path captures and comparison logs.
The 6 fps geometry matrix uses the same 12-picture I/P and
I/P/B patterns at 160×120, 176×144, 320×240, 322×242,
352×288, 640×360, 720×480, 854×480, 1280×720 and 1920×1080.
All 240 pictures reached NVDEC and VIC and retained the declared
visible extent. The lowest per-frame PSNR against native software
was 60.38 dB. The current driver advertises this even-dimension
range when the experimental MPEG-4 build option is enabled.

The separate 24 fps endpoint and crop gates use
`tools/capture-mpeg2-decode --mpeg4 SIZE`. The pinned NVMPi
path completed every fixture at 160×120, 322×242, 854×480 and
1920×1080, but its exported pixels diverged substantially from
native software, with average PSNR from 16.65 to 28.73 dB in this
sample. At 160×120 its recorded setup selected GOB_8 while the
direct path uses GOB_16. The traces do not establish the cause
of every vendor discrepancy. The VA path passes the separate
software-oracle check at those sizes with at most three
code values of pixel error and a worst frame-plane mean of
0.212. The direct reader and VA readback match byte for byte
at 160×120 Simple, 322×242 Advanced Simple and 1920×1080
Advanced Simple. The original 320×240 NVMPi comparison
remains byte-exact.
[NVIDIA Xavier NX decode features](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html)


### MPEG-4 Part 2 video packets and resynchronization through VA-API

`mpeg4-resync-4xdlWSSi/` retains the original elementary and
Matroska streams, direct and VA traces, and replay and pixel
comparisons. The six fixtures are progressive 4:2:0 Simple,
Advanced Simple and Advanced Simple with quarter-pixel motion,
at 320×240 and 854×480. All use FFmpeg's 600-byte packet target.
The replay checker found 6–18 additional video-packet markers
per VOP at 320×240 and 25–54 at 854×480, with strictly
increasing macroblock addresses. The fixtures use the basic
video-packet header without a header extension.

Stock FFmpeg supplies the remainder of the VOP in one VA
slice-data buffer. The native and VA paths each complete one
NVDEC job per picture. Firmware setup uses an enabled resync
flag and one submitted slice. All 72 VA setups matched the
independent direct replay. After the synthesized VOP header,
the macroblock and packet bytes matched exactly. All 72 VA
pictures matched direct NVDEC byte for byte. Against native
FFmpeg software the largest pixel error was three code values
and the largest mean for any frame plane was 0.033.
[Stock FFmpeg MPEG-4 VA callback](https://www.ffmpeg.org/doxygen/trunk/vaapi__mpeg4_8c_source.html) · [Published Tegra MPEG-4 submission reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328559.html)



### MPEG-4 video-packet header extensions through VA-API

`mpeg4-hec-20261207/final/` covers the same six Simple,
Advanced Simple and quarter-pixel Advanced Simple fixtures at
320×240 and 854×480. The generator adds 1,605 redundant
headers containing the original VOP timing, coding type, intra-DC
threshold and applicable motion codes. It preserves the macroblock
payload and restores byte alignment at every packet boundary.
It leaves single-packet pictures intact and rejects input headers
that already have an extension.
[FFmpeg packet-header parser](https://ffmpeg.org/doxygen/9.0/mpeg4videodec_8c_source.html)
· [FFmpeg basic packet-header writer](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mpeg4videoenc.c#L1222-L1230)

Native FFmpeg matches all 72 rewritten frames and timestamps to
the originals. The combined driver at `bce2f91` matches both
sets of VA output to the earlier direct NVDEC plane hashes in
display order. Each of the 144 board-decoded frames records one
NVDEC job and one VIC readback. The kernel window shows no media
faults. The 854×480 Advanced Simple elementary stream needed an
explicit `-f m4v` because automatic probing rejected the rewritten
file. With that format selected, strict software and hardware
decoding both passed. The persisted evidence includes commands and
hashes for all six pairs.

### Interlaced MPEG-4 Advanced Simple through VA-API

`mpeg4-interlace-KNqVP2Y0/` retains the true interlaced source
clips, raw NVIDIA reconstructions, guarded and live traces,
and the exact comparisons. The 320×240 and 854×480 I/P/B
fixtures cover both field orders, including alternate scan.
The 720×486 I/P clip covers visible cropping at uneven
macroblock height. The 24000/1001 I/P/B clip exercises timing
whose raw timestamp distances are 3003 and 1001 or 2002.

The vendor programs split-field reconstructions with separate
base offsets and uses XBAR sector order in the CPU capture.
Its exported linear output from the wrapper is corrupted.
Untiling the raw fenced planes, weaving the fields, and sorting
by presentation timestamp recovers the vendor reference. On
the fractional fixture the vendor uses frame distances of 3
and 1 or 2. Passing the raw timestamp distances to NVDEC
changed 414 samples. Normalizing to frame intervals eliminated
every difference against the raw vendor output.

All 96 pictures match between standalone direct NVDEC and VA.
The 36 I/P pictures pass the software pixel checks. Of the
60 I/P/B pictures, 59 match raw NVIDIA reconstruction exactly.
NVMPi never submits the last coded B picture of the 854×480
bottom-first stream, which is display index 10. The VA driver
returns all twelve. The extra picture differs from software
by at most two sample levels. The tested B-picture differences
against software on the other frames are also present in the
raw NVIDIA output. The progressive 320×240 vendor gate and
all host tests passed.
[FFmpeg's Tegra MPEG-4 setup reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328559.html) · [NVIDIA block-linear sector addressing](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/a/0/8/a0808d84bcb2524b5ee54ddea208b294887cd42e.pdf#page=245)


### Validation of unadvertised profiles and real playback fallback

`profile-fallback/` retains the generated source streams, guarded
libva traces, frame hashes, binary hashes, and isolated Go-VOD
playback outputs. The tested driver enables Main12, VP9 Profile 0/2
and the other optional decode profiles. Direct libva queries and
VLD configuration requests confirm that HEVC Main 422 10/12 and
Main 444 12, VP9 Profile 1/3 and AV1 Profile 0 remain unavailable.

| Source | FFmpeg behavior with VA-API requested |
|---|---|
| HEVC 4:2:2 at 8, 10 and 12 bits | Rejected the VA codec profile and returned 12 software frames per input |
| HEVC 4:4:4 at 12 bits | Rejected the VA codec profile and returned 12 software frames |
| VP9 Profile 1 at 8-bit 4:2:2 and 4:4:4 | Selected software directly and returned 12 frames per input |
| VP9 Profile 3 at 10 and 12-bit 4:2:2 and 4:4:4 | Selected software directly and returned 12 frames per input |
| AV1 Profile 0 | VA request returned ENOSYS and no frames. An explicit dav1d retry matched libaom on all 12 frames |

Every software output preserved the source pixel format and
matched the software-only comparison in frame hashes and
timestamps. None of these guarded requests reached an engine
submission. The HEVC 4:2:2 outcome complements the actual
Xavier firmware evidence retained in `hevc-422-L39aF8Vs/`.

The loopback Go-VOD test used a 1280×720 HEVC Main 4:2:2 10
source with 336 frames and stereo AAC. Its FFmpeg invocation
requested VA-API and automatically selected software decode.
HLS seek and EOF tests each returned 48 complete frames per
requested segment. The progressive rendition decoded all 336
frames and its initial AVC configuration matched the first
sample. Rendition traces counted 0 NVDEC, 1458 VIC and 729
NVENC jobs for HLS, and 0 NVDEC, 672 VIC and 336 NVENC jobs for
progressive MP4. These results use the pinned Go-VOD candidate
and an isolated loopback origin.
[NVIDIA NVDEC codec architecture matrix](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvdec-application-note/index.html)


### HEVC independent slices and sequence transitions

`hevc-transitions/` retains the initial failed upload, vendor
gathers, x265 inputs, the native FFmpeg showinfo build and the
two-slice acceptance output. NVIDIA's trace shows multiple
NAL units in one coded buffer and no slice-offset table binding.
The driver restores four-byte Annex B prefixes to the complete
VA slice buffers and validates their order and common RPS.

Main and Main10 each passed four 12-picture closed GOPs with
I/P/B reorder, multiple active references and two slices per
picture. Across the combined 96 frames, the stream stepped
from 320×240 limited SMPTE 170M to 854×480 full BT.709, then
to limited range at that same size, and returned to 320×240
full SMPTE 170M. Stock FFmpeg opened four VA contexts per
stream, one at initial setup and one at each transition. Each
picture had one completed NVDEC job and one VIC readback.
The pre-conversion frame checksums and metadata match separate
native software decodes of all eight GOPs.

In the initial combined software comparison, the downstream
software scaler inherited the first output's range and matrix,
changing sample values at the transitions. Reading showinfo
before downstream conversion and isolating each software GOP
keeps the reference in its signaled color space.
[NVIDIA sequence reconfiguration documentation](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html)


### HEVC open-GOP playback and CRA seeks

`hevc-open-gop/` retains the Main and Main10 fixtures, negative
seek trace, vendor gathers, guarded and live VA traces and
native software comparisons. Each fixture contains one IDR,
five CRA pictures and ten RASL pictures. The NVIDIA trace
shows the CRA flag pair as IDR 0 and RAP 1. It keeps unused
prior POC entries during continuous decode and has none when
starting at a CRA. In the stock seek trace FFmpeg supplies real
VA surface IDs as placeholders for unused pre-seek references.

| Mode | NVDEC jobs per bit depth | Output pictures matching software |
|---|---:|---:|
| Continuous | 72 | 72 |
| Accurate seek to 0.667 s | 60 | 56 |
| Accurate seek to 1.625 s | 48 | 33 |

Both seeks start at a CRA and omit its undecodable leading
pictures, then continue across later open GOPs. The Matroska
index starts the later seek from an earlier CRA than its
requested display time, so decode work includes preroll.
All 322 output pictures across the two bit depths and three
modes matched native software byte for byte and in PTS order.
The separately captured NVMPi seek reached firmware but its
wrapper emitted nonmonotonic timestamps and the muxer rejected
the output. The current VA path completes both accurate seeks.
[HEVC random access and leading picture terminology](https://www.rfc-editor.org/rfc/rfc7798.html)


### HEVC uniform and nonuniform tiles

`hevc-tiles/` retains the Kvazaar 2.3.2 tiled fixtures, NVIDIA
gathers, software references and VA traces. NVIDIA's firmware
table uses little-endian CTB width and height pairs in tile-row
order. The uniform 3×2 grid has columns 4/4/5 and rows 4/4.
The nonuniform 3×3 grid has columns 4/5/4 and rows 2/3/3.
Firmware fields carry the actual row and column counts.

Main and Main10 each matched native software byte for byte
on twelve frames per layout, both with a single slice covering
several tiles and with one independent slice per tile. The
36-picture nonuniform Main10 fixture has one IDR and a
four-bit POC-LSB field, which wraps twice. Full POC reaches 32
in its VA trace. The 108 total pictures each completed one VA
decode, NVDEC job and VIC readback. The acceptance gate compares
all firmware tile counts and table entries against the known
grid. Separate host checks exercise independent slices whose
raster start addresses decrease when changing tiles.

The tiled fixtures disable filtering across tile edges and
wavefront entropy synchronization. All 20 host tests and the
untiled multi-slice transition and CRA/seek regressions passed.
[Kvazaar tile and slice options](https://github.com/ultravideo/kvazaar/blob/v2.3.2/README.md) · [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)


### HEVC dependent slice segments with wavefront synchronization

`hevc-dependent/` retains the Main and Main10 Kvazaar inputs,
NVIDIA trace, direct VA traces and frame hashes. The dependent
fixtures use one independent header and seven dependent WPP
row segments per picture. NVIDIA's submissions carry all
eight NAL units in a single Annex B buffer and set the
dependency bit at 0x64 plus entropy sync at 0x6c. The software
controls use one independent slice and in-band wavefront entry
points. Neither fixture layout adds a separate slice table.

All 48 pictures in the four fixtures matched native software
byte for byte. The twelve traced Main dependent pictures also
match NVIDIA's wrapper output. NVDEC completed one picture
job per frame in every fixture. The parser inherits the prior
slice state for a dependent segment, preserves its own address,
and rejects a segment with no compatible parent. Host tests
verify inheritance, missing-parent rejection and mismatched NAL
rejection. The previous tiled and sequence-transition gates
also pass.
[Kvazaar wavefront and slice options](https://github.com/ultravideo/kvazaar/blob/v2.3.2/README.md) · [HEVC dependent header syntax](https://hevc.hhi.fraunhofer.de/HM-doc/_t_dec_c_a_v_l_c_8cpp_source.html)

### VP8 and VP9 keyframe resolution changes

`vpx-resize/` retains the libvpx IVF inputs, baseline and corrected
FFmpeg runs, journal windows, and the hardware/software comparisons.
Each stream changes from 320×240 to 1280×720 and back, with 12 pictures
per size. There were 36 NVDEC and 36 VIC jobs at each VP9 depth. All
108 VP9 pictures from stock FFmpeg matched the software plane checksums
and presentation timestamps. The generator reproduced every input
byte for byte on bunnybox with the same FFmpeg/libvpx installation.

Stock FFmpeg 9.0.2 completed 12 VP8 pictures and then reported
`VA_STATUS_ERROR_INVALID_PARAMETER`. The trace shows a 1280×720
keyframe submitted to the original 320×240 context. FFmpeg's VP8
`update_dimensions()` reads the macroblock allocation after
`vp8_decode_flush_impl(..., 1)` frees it. This skips format
renegotiation and leaves the original VA frames pool in use.
The locally patched FFmpeg records the resize before flushing and
creates a new VA context for each size. With the same Tegra VA-API
driver, all 36 pictures matched the unmodified software decoder
with 36 NVDEC and 36 VIC submits. Neither run logged a Tegra fault.
The verified client patch is in `tools/patches/ffmpeg-vp8-resize.patch`.

[FFmpeg 9.0 VP8 decoder](https://ffmpeg.org/doxygen/9.0/vp8_8c_source.html)

### VP8 bitstream versions 0 through 3

`vp8-versions-20261206/live-arm/` records the four 160×120
NV12 decode trials on the VP8-enabled build from `d594199`.
Each stream begins with a key picture and contains five inter
pictures. The parser verifies the version on every packet.
Stock FFmpeg delivered six exact native-software matches
per version, with six NVDEC and six VIC jobs per stream.
The kernel logs contain no new media faults.

On the same driver build, `resize-patched/` matches all 36
pictures, timestamps and dimensions through three VA contexts.
`resize-stock/` records the stock client keeping its original
context and returning invalid parameter on the first size
increase after 12 successful NVDEC jobs. The stock client has
working fixed-size playback for all four tested versions. The
resize limitation still warrants building VP8 opt-in.

### VP9 inter pictures with scaled references

`vpx-resize/inter-frame/` holds a 24-picture VP9 Profile 0 stream with
one initial keyframe. Inter pictures change size at zero-based
pictures 8 and 16, from 1280×720 to 854×480 and back. Build
`tools/generate-vp9-inter-resize.c` with a C compiler and the
libvpx 1.17.0 headers and library. The generator writes IVF to stdout
and asserts that all 23 subsequent packets remain inter pictures.

The NVIDIA backend submitted 24 NVDEC jobs and 24 VIC jobs. It
returned a constant 1280×720 output buffer. Cropping both planes to
each picture's coded extent gives exact software output for all 24
pictures. The capture records 1280-sample pitches and a 1 MiB
chroma offset throughout, including for 854×480 reconstructions.
The firmware reference records at 0x48, 0x50 and 0x58 use each
reference's coded dimensions. At picture 16 the first two references
are 854×480 and the third is 1280×720. Bit 2 at 0x68 is set only
at the two coded size changes.

Stock FFmpeg retains the old reference surface IDs when it destroys
its old VA context and creates one at 854×480. The baseline rejected
them in `vaRenderPicture` at picture 8. `vaEndPicture` then reported
invalid parameters because the picture was discarded. Eight NVDEC
jobs submitted and the kernel log stayed free of engine faults.

The native candidate reproduced each of the 24 firmware geometry
records and matched the software samples byte for byte. The VA
candidate let FFmpeg continue across all three contexts. It decoded
and presented 24 frames with exact software samples and presentation
timestamps, 24 NVDEC submits and 24 VIC submits. No engine faults
appeared in either run. See the `direct-candidate/` and `final-va/`
logs.

The retained `inter-frame/high-depth/` captures extend this sequence
to Profile 2 at 10 and 12 bits. NVIDIA and our driver both bound
chroma at byte 1,966,080 and used 1280-sample pitches across the
transitions. The setup checker matched all 48 high-depth geometry
records against the vendor submissions. Stock FFmpeg with our VA
driver presented all 48 high-depth pictures with exact software
samples and timestamps. The retained 8-bit rerun also matched.

[libvpx resize tests](https://github.com/webmproject/libvpx/blob/v1.17.0/test/resize_test.cc)

### VP9 temporal segment-map updates across size changes

`vpx-resize/inter-frame/segmented/` contains three libvpx ROI fixtures
with map updates on all 23 inter pictures, including coded size
changes at pictures 8 and 16. Native FFmpeg and libvpx produce
identical software bytes. The NVIDIA runs complete all 24 NVDEC jobs
at each depth. NVIDIA's visible pixels differ starting at picture 2
at all three depths. At that picture its captured input map is still
zero although the preceding picture wrote a nonzero map. At both
changes its input map contains nonzero bytes. The differing pixels
begin before the first change, so the resize alone does not explain
the vendor result.

Our VA runs match software for all 72 frames in both the ordinary
and map-traced runs. Each run submits 24 NVDEC and 24 VIC jobs.
The trace confirms the 8,192-byte input map is zero at both size
changes. The fence confirms the input did not change and a nonzero
update was written to the destination. Each following picture uses
the last completed destination until the next resize. No new Tegra
faults appeared. The host suite passes all 20 tests. The checked-in
generator reproduces all six fixtures byte for byte.

### VP9 fragmented VA slice input

`vpx-resize/inter-frame/fragments/` retains the patched FFmpeg
9.0.2 client, VA traces, guarded baseline rejection and verified
output. The prior module rejects the first fragmented picture with
`VA_STATUS_ERROR_INVALID_PARAMETER` in `vaRenderPicture` and submits
no work. The updated module accepts ordered BEGIN, MIDDLE and END
pairs for each picture. At 8, 10 and 12 bits, every 24-picture ROI
run completes with three VA contexts, 24 NVDEC submits and 24 VIC
submits. Picture timestamps, decoded samples and segment maps match
the corresponding full-buffer controls. The unmodified FFmpeg
client still passes the 8-bit resize regression.

[libva VP9 slice parameters](https://intel.github.io/libva/structVASliceParameterBufferVP9.html) · [VA slice fragment ordering](https://github.com/intel/libva/blob/master/va/va.h)

### VP9 fixed-resolution geometry through 4K

`vp9-geometry/` retains the NVIDIA traces, regenerated IVF inputs,
native setup replays and verified VA frame hashes. The 17 fixtures
run from 320×242 to 3840×2160, include uneven superblock partitions,
and cover one to eight columns and one to four rows. For this
4K qualification, the VA capability check reports even dimensions in the
320–3840 and 240–2160 ranges. Context creation rejects values just
outside these bounds and rejects odd dimensions. VP8 retains its
previous capability bounds.

Across all 102 NVIDIA submissions, the native setup replay matches
the captured picture and reference dimensions, strides, tile extents,
chroma relocations and scratch offsets. Some NVIDIA runs produce
different visible samples, and some of the high-depth runs complete
the expected hardware submissions without returning raw output.
The comparison uses the independent software decode as its pixel
oracle.

Stock FFmpeg and the Tegra VA module return six frames for each
fixture with exact software SHA-256 hashes and timestamps. Each
case has six NVDEC and six VIC submits with no engine fault in
the journal. That includes 12-bit 4K with eight columns and four
rows. The segmented inter-resize regression also passes.
All 20 host tests pass, and the generator reproduces all 17
archived IVF inputs byte for byte.

[NVIDIA Xavier NX video decode limits](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html)

### VP9 inter-frame transitions between 4K and 1080p

`vpx-uhd-resize/` retains 24-picture streams at 8, 10 and 12 bits
that switch from 3840×2160 to 1920×1080 and back. NVIDIA's 72
NVDEC configuration records show unchanged 3840-sample pitches
and scratch offsets, with the coded size changing per picture and
per reference. The independent firmware setup replay matches those
fields exactly. Both 8-bit VA paths match software on all 24
pictures. The ROI run also checks both segmentation resets and the
newly committed maps. The prior 12-bit 720p/480p ROI case passes.

Two 10-bit VA runs using 4K-sized backing for each 1080p picture
failed when Tegra DRM could not allocate 25,690,112 contiguous bytes.
Sizing each plane for the coded height while retaining the measured
pitch reduces the high-depth 1080p reconstruction to 13,893,632
bytes, about 46 percent less. The relocation trace confirms that
the 1080p chroma offset falls from 16,777,216 to 8,912,896 bytes.
Before the page-backed allocator was added, the 10- and 12-bit VA
runs failed at that smaller allocation with the stock FFmpeg
surface pool. No engine fault appears in
the journal. Using the direct decoder without that pool, both
high-depth streams submit 24 NVDEC and 24 VIC jobs and match every
software frame hash. These runs separate the codec and layout
qualification from full high-depth VA acceptance on this kernel.

[VP9 reference scaling](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf#page=72) · [Tegra proposal to use shmem with a DMA IOMMU](https://www.mail-archive.com/dri-devel%40lists.freedesktop.org/msg646991.html)

### Page-backed allocation after a contiguous GEM failure

`cma-allocator/` captures the R36 NvMap probe, module and observer
hashes, and complete stock FFmpeg runs. A 24.5 MiB IOVMM allocation
imports into Tegra DRM and maps into both NVDEC and VIC without
reducing the visible free CMA count in the probe. Tegra's usual GEM
path on the tested kernel uses `dma_alloc_wc()` for these buffers.

Both natural UHD runs reproduce the 13,893,632-byte contiguous
allocation failure. Each then imports page-backed buffers and
completes all 24 pictures, with 24 NVDEC submits and 24 VIC submits,
exact software hashes and presentation timestamps. Two additional
runs inject the first GEM failure to exercise page-backed buffers
from the beginning. Both show successful PRIME imports and
DMA-buf CPU synchronization, with the same images and timestamps.
The tagged allocations generate no NvMap tag warnings.

The same injected failure passes the existing HEVC transition gate
at 8 and 10 bits, with 48 matching pictures per depth. The VP9
encode gate also passes in both libva and stock FFmpeg at 320×240
and 854×480. All 20 host tests pass on the same source revision.

[Tegra GEM and DMA IOMMU allocation history](https://www.mail-archive.com/dri-devel%40lists.freedesktop.org/msg646991.html)

### VP9 growth beyond the first coded extent

The `vpx-uhd-resize/uhd-grow-*` fixtures start at 1920×1080,
grow to 3840×2160 at picture 8, then return to 1920×1080 at
picture 16. NVIDIA's wrapper emitted only the initial eight
pictures from the 8-bit control despite reading all 24 packets.
The eight available hardware geometry records match the native
setup replay. Native FFmpeg and libvpx agree on the full outputs.

The Tegra VA driver and stock FFmpeg match all 96 pictures
across the 8-, 10-, and 12-bit streams and the 8-bit segmented
stream. Each run submits 24 NVDEC and 24 VIC jobs. The first 4K
submission reads three 1080p references with 1920-sample pitches
and writes a 3840-sample reconstruction. Subsequent jobs bind
references from both sizes and both pitches. The return to 1080p
keeps the larger scratch capacity and allocates less reconstruction
memory. The fenced trace verifies both segment-map resets and the
larger map's persistence. Output hashes include presentation order
and match software. All 20 host tests pass.

### VP8 fixed-resolution decode from 48×16 through 4096×4096

`vp8-geometry/` retains the NVIDIA firmware captures, IVF inputs,
host test output, and matching native and VA samples. NVIDIA
submits six NVDEC jobs for each tested geometry. The geometry
replay matches its coded alignment, history extent, partition
sizes and pitches at all tested sizes. NVIDIA chooses different
tile heights by resolution. The direct module uses its already
qualified two-GOB layout and passes the independent pixel oracle
with that layout on the same hardware.

With stock FFmpeg, all 72 pictures across the 12 deterministic
fixtures match software byte for byte, with six NVDEC and six VIC
jobs per fixture. The matrix covers all four token partition
counts and includes 48×16, 4096×2160 and 4096×4096. At those
three boundaries, native FFmpeg and libvpx also match each other
and the ARM software reference. The VA queries and context
creation report and enforce even dimensions within the tested
bounds. No new engine faults appeared. A separate run with the
patched VP8 resize client matches all 36 existing transition
pictures. All 20 host tests pass. The fixture generator uses
libvpx's good deadline to reproduce the archived inputs.

[NVIDIA NVDEC VP8 extent limits](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvdec-video-decoder-api-prog-guide/index.html#video-decoder-capabilities)

### Native H.264 CBR and VBR

`h264-rate-control/qualified-capture/` contains eight NVIDIA H.264
Main NVENC captures. Each uses the same deterministic 320×240 moving
input and emits four 24-picture GOPs. The cases vary target rate,
peak rate, buffer size and frame rate independently. The control word
identifies macroblock-row CBR or VBR. Before the first submit, the
fenced process-buffer traces show initial NAL fullness of one fifth
of the configured VBV size for CBR and one tenth for VBR, in Q4 bits.
The same buffer is updated between pictures and persists through IDRs.

`h264-rate-control/direct-qualification/` records all eight matched
native runs. They use the same rate fields and seed, preserve
firmware state between jobs, and emit the four requested IDRs.
Native average rates range from 8.3 to 11.6 percent above target at
the tested settings, within the gate's 15 percent tolerance.
Independent software decoding matches all 768 reconstructed
pictures byte for byte. The 12-picture CQP regression and all 20
host tests also pass. These runs qualified the native path before the VA integration.

[Jetson Xavier NX encode controls](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html) · [NVENC control and persistent state definitions](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h)


### VA-API H.264 CBR, VBR and packed HRD

`h264-rate-control/va-qualified/` contains eight stock FFmpeg
CBR and VBR runs on Xavier. All 768 output pictures decode
independently. Every run uses the expected firmware mode and
rate-control fields, preserves all four requested IDRs and
matches the requested initial VBV fullness. The process buffer
continues across ordinary GOP boundaries. The retained packed
SPS and SEI carry NAL HRD, four buffering periods and timing
for all 96 pictures per run. Average rates were 8.0 to 12.2
percent above the requested targets in the four-GOP clips.

`va-extra/` also qualifies Constrained Baseline VBR, cropped
854×480 High CBR with 30000/1001 SPS timing and QP limits 22–35,
and Main CQP. In the High case, the firmware average QPs range
from 32 to 34. The separate `va-rate-reset/` libva test queues
four pictures before synchronizing the coded buffers. Unchanged
settings retain the preceding process state. Changed parameters
and an explicit reset independently reseed it using the new
fullness. The existing native and VA CQP regressions and all
20 host tests pass.

[libva rate-control and HRD parameters](https://github.com/intel/libva/blob/master/va/va.h)

## HEVC Main and Main10 bitrate qualification

`hevc-rate-control/wide-20261206T114851Z/` contains the NVIDIA
reference captures and matching public VA runs. At each of 854×480
and 1920×1080, Main and Main10 passed CBR at 24 and 30 fps and VBR
at two target rates. Software decoded all 1,536 pictures at the
requested dimensions. Average bitrates were 5.5–11.8 percent above
target at 854×480 and 3.6–10.1 percent above target at 1920×1080.
All matched firmware rate blocks and retained the previous fenced
state at every picture, including IDRs.

NVIDIA lists 3840×2160 at 60 fps for Xavier NX HEVC.
[NVIDIA Xavier NX encoder specifications](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html)

`hevc-rate-control/va-timing-20261206T115427Z/` repeats the matrix
with SPS timing enabled. All 3,072 decoded picture hashes match
the pre-timing output. Both profiles also emit the exact 30,000/1,001
ratio at 320×240, with 96 pictures decoded per fractional-rate run.
The 320×240 CQP regressions and all 20 host tests passed.


### HEVC Main 4:4:4 and Main 4:4:4 10 constant bitrate

The archived NVIDIA captures `nvenc-hevc-444-20261206T040250Z/`
use CBR for NV24 and P410 as well as the NV12 and P010 controls.
The firmware rate records agree across all four captures. The
4:4:4 streams omit VPS timing, SPS VUI, and HRD timing messages.

`hevc444-cbr-20261206/probe/` records stock FFmpeg through VA-API
at 320×240 and 24 fps. Both eight-picture encodes use the NVIDIA
4 Mbit/s rate settings with the driver's existing I/P QP seeds,
preserve the preceding fenced rate state, and decode all eight
pictures as the expected 4:4:4 format. At a 1.8 Mbit/s target the
96-picture runs average 1,812,986 bit/s at 8 bits and 1,763,376
bit/s at 10 bits, with every frame decoded by native FFmpeg.

The libva client queues four CBR pictures at each depth and reads
their reconstructions after context teardown. Software matches both
byte for byte. The trace verifies unchanged state, an updated
bitrate and fullness, and a separate explicit reset. The CQP
controls also match software reconstruction. The board logs contain
no new media faults, and all 22 host tests pass. The driver
advertises CQP, CBR and VBR for these two profiles.

`hevc444-vbr-20261206/` covers I/P VBR at 320×240 and 24 fps.
The SDK produced decodable 4:4:4 VBR samples at both bit depths.
The 8-bit input yielded eight decoded pictures. The SDK emitted
sixteen on the archived 10-bit input, so that stream is a
firmware-settings reference. The stock FFmpeg VA runs each produced
eight pictures with the expected chroma and depth. Both match the
SDK rate fields with the established I/P seed for the unused B QP
and the zero-centered Bavg seed. Rate state carries over between
all eight fenced submissions. Over 240 frames, the 8- and 10-bit
encodes average 1,058,636 and 1,042,624 bit/s against a 1 Mbit/s
target and 2 Mbit/s configured peak. All frames decoded in
software. The earlier 96-picture trials averaged 1,183,532 and
1,147,838 bit/s, respectively.

The SDK emitted eight 8-bit 4:4:4 CBR pictures, including four B
pictures, with `-nbf 2`. The initial 10-bit SDK run with an
explicit end-frame limit failed while queuing an input buffer. A
natural-EOF retry emitted a decodable 10-bit 4:4:4 stream with nine
pictures, including four B pictures. The SDK reported encode success
before Podman cleanup encountered a full filesystem. The vendor traces
and decoded counts are retained alongside the I/P VBR evidence.

`hevc444-b-20261206/` qualifies the VA-API reordering path. The native
probe reproduces all 64 reconstructed pictures byte for byte through
independent software decode at 320×240 and 854×480. The stock VA gate
decodes 128 CQP pictures with one or two B pictures between anchors.
Picture order, short-term references, chroma format and fidelity on
all three planes match the test criteria. The Main and Main10
two-B-picture controls and all 22 host tests also pass. The larger
raw artifacts in this run are gzip-compressed. The manifest hashes
refer to their uncompressed bytes.

The eight stock FFmpeg CBR and VBR trials each decode 240 pictures.
The one-B runs contain 90 B pictures and the two-B runs contain
120. The preceding fenced rate state carries across all submissions,
including IDRs. Against a 1 Mbit/s target, CBR averages 1,079,066 to
1,110,503 bit/s and VBR averages 1,060,463 to 1,077,299 bit/s. Both
two-B CBR runs match the NVIDIA rate fields. The board test windows
contain no new media faults.

### HEVC 4:4:4 at the 1080p encode ceiling

`hevc444-1080-20261206/qualified/` records stock FFmpeg VA encode
and decode of 8-bit and 10-bit 4:4:4 at 1920×1080 and 24 fps. CQP,
CBR and VBR each encode an eight-picture GOP with four B pictures.
The traces confirm the selected NVENC rate mode, eight NVENC jobs,
eight NVDEC jobs and eight VIC jobs on each side of the roundtrip.
The Level 4 headers signal a coded height of 1088 with eight lines
cropped. All 48 visible-frame hashes match native software decode in
display order. The blocked controls submit no work and the live
windows show no new media faults. The direct probe separately
reconstructs eight CQP pictures at each depth, including B pictures,
with exact pixels against the software decoder. The original raw
stream hashes and losslessly compressed reconstructions are in
`hevc444-1080-20261206/reconstruction/`.

The same driver passes context bound checks for all 29 advertised
profile and entrypoint pairs. Both 4:4:4 encode and decode profiles
report 1920×1088 as the upper context bound and reject larger
contexts. The encode limit is 1080 visible lines. The eight-frame
trials verify both geometry and rate-mode selection. The 240-frame
bitrate measurements above use 320×240.

### HEVC Main and Main10 at 3840×2160

`hevc-rate-control/uhd-20261206T120027Z/` contains matching NVIDIA
4K traces, full decoded frames, and the native and VA test artifacts.
At a coded extent of 3840×2176 both reference profiles declare
6,312,960 bytes of history and a 25,067,520-byte bitstream limit.
Main10 reconstruction uses a 16 MiB luma allocation and a
33,423,360-byte chroma allocation. All eight reference pictures
per profile completed and decoded at the visible 3840×2160 extent.

The direct test encoded two six-picture GOPs per profile and the
software decoder reproduced every reconstructed picture byte for
byte, including each isolated second GOP. The stock FFmpeg VA
test negotiated level 5.1 and independently decoded eight 4K
pictures per profile. The adapter retains the 1920×1080 cap for
its separate 4:4:4 profiles.

The 96-picture 4K Main CBR capture before reconstruction reuse
allocated 96 distinct luma and 96 distinct chroma objects. The
same input with the retirement cache uses five of each and produces
identical decoded frame hashes. Median NVENC submission-to-fence time
is 54.4 ms in both traces. The interval from that fence to the next
NVENC submission falls from 205.3 ms to 194.8 ms. The complete traced
VA pipeline moves from 3.9 to 4.0 fps while signaling 60 fps in the
bitstream.

`rate60-final/va/results.tsv` records the 60 fps qualification.
Both 96-picture CBR clips average 20.21–20.34 Mb/s against a
20 Mb/s target. Both 240-picture VBR clips average 17.92–17.93 Mb/s
against a 16 Mb/s target and 32 Mb/s peak. Their first GOPs
average 28.53–28.97 Mb/s, and the last eight GOPs average
16.52–16.64 Mb/s. Across the four clips, all 672 pictures decoded
at 3840×2160 with the expected frame rate and IDR cadence. Fenced
traces verify the corresponding NVIDIA picture controls and rate
state reuse. The longer vendor VBR trace includes two standalone
fence submits, which are excluded from the picture count.

The lifetime gate also confirmed that readbacks retained by the
client remain valid across reference reuse, a failed preparation,
and encoder teardown at both bit depths.

### VIC copy for HEVC input padding

`padding-20261206T122150Z/` compares 4K Main10 inputs at heights
2144 and 2160 with the same encoder configuration. Width and
surface pitch are the same. The CTB-aligned input reaches 8.9 fps
with tracing, and the input requiring bottom padding reaches
2.0 fps. Moving the visible copy to VIC raises the latter to
9.0 fps and produces an identical bitstream.

The four 4K rate-control runs in `rate-4k/` reproduce all 672
encoded pictures byte for byte. `throughput.tsv` compares the
same traced workloads. Main CBR rises from 4.0 to 12.6 fps and
Main10 CBR from 2.3 to 12.0 fps. The respective median gaps
between NVENC submissions fall from 194.8 to 23.0 ms and from
384.1 to 25.3 ms. NVENC execution still takes about 55 ms.

The eight 854×480 and eight 1920×1080 rate-control runs also
match the CPU-padding bitstreams byte for byte. The 320×240
and 854×480 VA constant-QP gates, retained reconstruction
checks, NV12 and P010 VPP regressions, and 20 host tests pass.

### HEVC decoding through 4K

`hevc-decode-4k-20261206T123053Z/` includes the vendor DRM traces,
the guarded setup comparisons and the software frame checksums.
The largest tested unpartitioned aligned area was the 2048×1080
fixture, which aligns to 2048×1088. At 1344×1664, the closest
larger aligned area representable within the qualified limits,
both implementations use the quarter-height filter layout.
The 2056×1080 and 1920×1160 cases show that the switch uses the
aligned area, since their unaligned areas remain below Level 4's
luma limit.

The 15 final cases yield 124 matched pictures. They include
1440p, cropped 4K, full 4K, B-picture reorder, two 4K NVENC
streams, and 4K streams with six tile slices per picture.
NVIDIA's tiled captures supplied the firmware setup, while its
MMAPI wrapper returned zero pictures for those two inputs. The
direct VA driver reproduced all sixteen tiled pictures against
software. The older 1080p, tiled, and 4:4:4 regressions and all
20 host tests pass. [NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)

### HEVC Main and Main10 decoding at 8K

`hevc-decode-8k-20261206T124547Z/` records the vendor captures and
VA acceptance tests. The six-packet NVIDIA trial reached EOS
before submitting a picture. The 24-packet clips supply 12
software-matching vendor output frames at 7680×4320 for each
profile and record a 141,512,704-byte filter backing. The same
offset formulas used at 4K match all guarded 8K motion and
filter offsets, including the 141,509,632-byte slice-edge
offset. The direct driver allocates 141,529,088 bytes, including
its existing aligned tail.

At 7680×4320 and cropped 7674×4310, all 48 direct NV12 and P010
readbacks match the software decoder byte for byte. The two
4K-to-8K-to-4K streams also match all 36 pictures in display order
and use three VA contexts per profile. NVIDIA specifies 7680×4320
at 30 fps for HEVC on Xavier NX.
[NVIDIA Xavier NX decoder specifications](https://docs.nvidia.com/jetson/archives/r35.7.0/DeveloperGuide/SO/JetsonXavierNxSeries.html#multimedia)

In the short 12-picture runs in `performance.tsv`, keeping the
decoded presentation frames on VA surfaces takes 0.224 seconds
for either profile, with twelve NVDEC jobs and zero VIC jobs.
The separate CPU readback and frame-hash checks take 5.19 seconds
for Main and 10.65 seconds for Main10. These measurements include
process startup. The 4K and NV12 VPP regressions and all 20 host
tests passed.

### Cacheable VIC readback

`hevc-decode-8k-20261206T124547Z/cached-readback/` records a
paired 8K test with identical Main and Main10 decoded pixels.
The observer records successful cacheable NvMap IOVMM allocations
with the `0xf010023` flags. With frame hashing enabled, the
twelve-picture Main and Main10 runs drop from 5.00 and 10.13
seconds to 2.87 and 5.62 seconds. A separate run with
`hwdownload` and a null output omits frame hashing and drops
from 4.750 and 9.969 seconds to 1.208 and 1.754 seconds.

The cropped 8K, mixed NV12/P010 shared display, 4K to 8K to 4K
and P010 precision regressions pass. The resolution cycle uses
two readback allocations per display and retains the larger
allocation when returning to 4K. All 20 host tests pass.
[FFmpeg Tegra documentation of NvMap ioctl flags](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328552.html)

### Progressive H.264 decoding at 4K

`h264-decode-4k-20261206T130346Z/` records the vendor and direct
VA traces for Constrained Baseline, Main, High 60 fps, and
cropped 3834×2150 High. Guarded setup matches NVIDIA for all
four cases. At 3840×2160 the vendor uses a 3840-byte pitch with
the GOB selector 12 and a chroma offset of 8,388,608 bytes.
The vendor has 6,266,880 allocated bytes for three COLOC slots.

All 64 output pictures match software byte for byte. Each of
Main, High 60 fps and cropped High exercises eight B slices.
The separate 4K High input transcode produces a 1080p60 High
stream using CQP 22 and Level 4.2, with 16 NVDEC, 32 VIC and
16 NVENC jobs and 16 frames decoded by software. The existing
geometry and crop, MBAFF, PAFF and MVC regressions and all
20 host tests pass.

### H.264 4K encode geometry and fault recovery

`h264-encode-4k-20261206T131121Z/` holds the 3840×2160 High
60 fps and cropped 3834×2150 Main reference captures. Eight
pictures per vendor stream decode in software. The vendor uses
3840×2160 for both VIC surfaces even on the cropped input.
The common encoder fields are a 3,840-byte luma and chroma
pitch, 32,400 macroblocks, 92,160 bytes of history and
24,883,200 bytes of packet capacity. The measured COLOC and
motion-predictor allocations are 2,088,960 and 131,072 bytes.

The initial full-size Constrained Baseline run produced eight
direct pictures with exact reconstruction readback and eight
decoded VA pictures. On the subsequent cropped Main run, the
VIC job at monotonic time 40981.589 used a 3834×2150 upload
geometry. The first memory-controller fault arrived at
40981.596, before the NVENC submit at 40981.821. The kernel
disabled the SMMU fault interrupt and the NVENC wait expired.
The fault is archived in `cqp-final/main-direct.kernel`.

The padded candidate uses 3840×2160 VIC upload geometry for
that cropped case. The direct and VA guard traces match the
vendor's geometry fields, with zero hardware submissions.
All 20 host tests passed before reboot. The subsequent live
checks are recorded below.

`guard-samples-zero-map/` adds an input-content check to both
cropped guards. The observer samples the first visible, last visible
and first padded rows of the luma and interleaved chroma planes.
All 23,040 sampled bytes per path match the raw source and limited-range
padding. Guarded captures use a zero-offset DMA-buf mapping so row
addresses remain relative to the complete object. The six geometry
checks and all 20 host tests also pass.

### Guarded capability and board-evidence audit

`capability-audit-20261206T133204Z/` retains the baseline and
corrected capability tables, CMake caches and guarded traces for
a default build and one with all five experimental flags enabled.
The stock libva probe verifies both context-size endpoints for
every advertised pair and checks rejection just above the
maximum dimensions. The original default build fails at the
VC-1 Advanced maximum of 3840×2176. The corrected metadata reports
1920×1088 for each VC-1 profile, and supplies JPEG VLD's 16×16
minimum context size. Both corrected builds pass every context
bound check with zero engine submits.

`family-witnesses.tsv` indexes one archived live trace per
family in NVIDIA's Xavier NX decode and encode table. The audit
recounts engine submits and checks representative pixel evidence,
including the archived JPEG IDCT tolerance and the exact
VP9 reconstruction. The complete acceptance plan tracks the
remaining cases separately.

### Baseline JPEG through the advertised NVJPG size limits

`nvjpg-boundary-20261206/qualified/` records guarded and live
stock FFmpeg tests at 16×16, 4094×2174 and 4096×4096. At each
size the full-range NV12 input encodes to baseline 4:2:0 JPEG
and decodes at the same visible size. The encoder and decoder
each submit one NVJPG job. The two larger quality-90 encodes
exceed 46 dB source PSNR on each plane.

The four additional 4096×4096 decode fixtures cover grayscale,
4:2:2 horizontal, 4:2:2 vertical and 4:4:4. Every plane in all
seven baseline decode cases differs from native software by
at most one sample value. The submit guards permit zero
hardware jobs and the live kernel windows record no media
faults. The manifest hashes refer to the uncompressed pixel
bytes.

For the fallback controls in `unsupported/`, ImageMagick
resizes the generator's PPM to 320×240 and uses
`-interlace Plane -quality 90` for progressive JPEG and
`-colorspace CMYK -interlace none -quality 90` for Adobe YCCK.
With VA requested and hardware submissions blocked, stock FFmpeg
selects software for progressive JPEG and matches explicit
software. Its YCCK VA request receives invalid parameter at
EndPicture before attempting an engine submit.

### FFmpeg software fallback for four-component JPEG

`ffmpeg-mjpeg-cmyk-20261206/qualified-full/` compares FFmpeg
9.0.2 builds from the same source and ARM configuration. The
configure flags are in the run manifest. The render-node client
build uses libva and libdrm and verifies `HAVE_VAAPI_DRM=1`
before compiling. In addition to the YCCK and progressive
fixtures, Pillow resizes the generator's PPM to 320×240 and
writes a quality-90 CMYK JPEG. The Adobe transform markers are
2 for YCCK and 0 for CMYK.

Stock FFmpeg offers VA-API for both four-component fixtures and
receives invalid parameter from Tegra before a hardware submission.
The companion patch excludes VA-API from format negotiation for those
frames. Both patched decodes match explicit software byte for byte.
Progressive JPEG takes the software path in both builds. Baseline
4:2:0 produces identical NVJPG output with one job per build.
A same-size baseline/CMYK/YCCK/baseline MJPEG sequence produces
all four frames with the patched client, including the two exact
software frames and two NVJPG submissions.
[FFmpeg MJPEG format negotiation](https://raw.githubusercontent.com/FFmpeg/FFmpeg/master/libavcodec/mjpegdec.c) · [FFmpeg VA-API JPEG adapter](https://raw.githubusercontent.com/FFmpeg/FFmpeg/master/libavcodec/vaapi_mjpeg.c)

### Host sanitizer refresh

`host-sanitizers-20261206T134155Z/` contains the ASan/UBSan
and TSan logs at revision `93c9f52`. Each instrumented build
passes all 20 host tests and 100 additional repetitions of the
VA worker test. The runs use the native compilers in the pinned
bunnybox build container without access to Xavier's engines.
`tools/check-host-sanitizers` reproduces both builds and checks.


After reboot, `live-cqp/` verified eight exact direct
reconstructions and eight software-decoded VA pictures per
profile across full-size Baseline, cropped Main, and full-size
High. None of these runs produced further media-controller
faults. The candidate holds the crop in H.264 signalling and
uses NVIDIA's full coded dimensions for the VIC upload. The
trace identifies the failing VIC submission, while its precise
firmware address calculation remains undetermined.

`qualification.tsv` also records the Main 4K60 rate controls.
The 96-picture CBR run averaged 20,366,970 bit/s against
20,000,000, and the 240-picture VBR run averaged 17,348,662
bit/s against 16,000,000. Both passed firmware state persistence,
HRD, IDR cadence and independent decode. NVIDIA's 4K AVC VBR
capture has zero in the minimum buffer field at VBV sizes from
10 through 32 Mbit. The independent implementation calculates
the Q8 floor from the configured buffer. The gate checks that
value explicitly at 4K VBR and requires exact agreement for the
other rate fields. The eight earlier 320×240 rate cases also
pass a replay through the updated checker.
[NVIDIA NVENC firmware rate-control ABI](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvenc_drv.h)

The existing VA H.264 geometry regression also passes through
1920×1080, and all 20 host tests pass. The post-reboot SMMU
global-fault interrupt counter is zero after qualification.

### H.264 B-picture reference capture

`h264-b-encode-20261206T135720Z/` retains a common 16-frame
320×240 NV12 input and Xavier MMAPI Main-profile outputs for
`-g 8 -bf 0`, `-bf 1` and `-bf 2`. All three streams
independently decode 16 pictures in software. Their slice headers
contain 0, 6 and 8 B pictures. Each B picture has `nal_ref_idc=0`.
The captures recorded no new kernel faults.

`tools/check-nvenc-h264-b-capture.py vendor.drm headers.log
--pictures 16 --b-pictures COUNT` correlates the firmware's
picture type, frame number and full POC with the emitted slice.
For `b1/` pass `--missing-gather 11`. The observer saw the
successful ioctl and the output bindings for that P picture, but
its gather snapshot had missing words and there is no status
snapshot. The checker infers the generation for later references
from its H.264 slice and output relocations. It checks 47
complete jobs, including all 14 B pictures.

The 0xc8 and 0xd0 reference lists index the luma and chroma
relocations in 0x400 and 0x440, respectively, with the slot in
the upper bits of each descriptor. The B fixture's first L0
entry precedes the picture in display order and the first L1
entry follows it. The future anchor can also appear in L0.
The first L1 generation supplies the B picture's COLOC read
at 0x728. The first L0 generation supplies the P picture's
COLOC read. Each writes new COLOC at 0x72c. Motion-estimation
scratch at 0x738 and 0x73c alternates across inter submissions,
including through non-reference B pictures.

The signed temporal distances at 0xd8 and 0xe0 are in frame
units. The matrix at 0xe8 matches Q8 temporal-direct scaling
with L1 rows and L0 columns. Equal-POC pairs leave the factor
unused and set the corresponding bit in the masks at 0x168.
These results cover progressive single-slice streams and one
active forward anchor in L1. The driver still needs to track
reconstruction and COLOC generations independently of the
submission counter before enabling B pictures.

The transport now uses the reference-block packer for IDR and P
pictures and records the retained reconstruction and its COLOC slot
as one generation. The host test also checks complete B-picture
reference blocks from the one-third and two-thirds positions in the
`-bf 2` capture. All 21 host tests pass. The live
`h264-b-packing-20261206/` direct and VA regressions each passed
12 I/P pictures across two GOPs with no new media faults. The
direct output and reconstruction match the previous I/P run
byte for byte. Decoded VA pixels also match the previous run.

The native transport can now construct reordered Main-profile CQP
jobs at 320×240. Each B job binds the two reconstructed anchors
and reads the future anchor's COLOC buffer. It writes to a separate
disposable COLOC buffer. The codec frame number advances only when
an anchor advances. The firmware index and ME scratch track coded
submissions. An ambiguous submission poisons and retains both
anchor mappings along with the input and reconstruction.

The `tegra-nvenc-h264-references` host test exercises IDR, P,
two disposable B pictures and the following P. It verifies the
reference and scratch relocations, frame number, POC, B-picture
flags, active list counts, temporal scaling and alias rejection.
The test passes in the full 21-test suite and when run under the
kernel's Tegra submit guard.

The direct probe's `INPUT --b RECONSTRUCTION` mode reads complete
eight-picture NV12 GOPs in coded order and writes reconstruction
in display order. The Xavier runs at
`h264-b-direct-20261206/live-gop1/` and `live-gop2/`
produced four and eight B pictures respectively at CQP 25.
The trace checker matched the reference bindings and temporal
controls on all submitted jobs. Pass `--reset-me-at-idr` for the
direct driver, which reinitializes motion scratch at each IDR.
NVIDIA's CBR trace rotates its scratch buffers across the IDR.

The native software decoder matched every hardware reconstruction
byte for byte in display order and reproduced the same second GOP
when decoding from its IDR. Both runs had clean kernel traces.
The 12-picture I/P regression produced the same bitstream and
reconstructions as the previous build.

With `TEGRA_EXPERIMENTAL_H264_B=ON`, libva advertises one
active anchor per prediction list for H.264 Main. Stock FFmpeg
9.0.2 exercised 320×240 Main CQP with `-g 8 -refs 1 -bf 1`
and `-bf 2`, using `-b_depth 1` in both cases. The VA worker
retains both scheduled anchor generations. It uses the client's
unit-step POC and firmware-generated slices with temporal direct
prediction. The retained runs at `h264-b-va-20261206/` contain
6 and 8 disposable B pictures, respectively. Both streams decoded
16 frames in software and the closest source frame matched each
decoded frame in display order. All 32 gathers passed the reference
and temporal-control checker. There were no media faults. The
I/P control decoded byte-identically to the earlier VA run.
[FFmpeg 9.0.2 H.264 VA-API encoder](https://raw.githubusercontent.com/FFmpeg/FFmpeg/n9.0.2/libavcodec/vaapi_encode_h264.c)

### H.264 B pictures at 4K

The experimental build exposes B pictures for Main and High.
`h264-b-geometry-20261206/` holds guarded and live runs for
cropped 3834×2150 Main and full 3840×2160 High. Both upload
paths match the vendor's VIC geometry. The guard also checks
the cropped luma and chroma boundaries and padding. For each
geometry the direct and VA paths submit eight hardware pictures,
including four disposable B pictures. Software independently
decodes each stream. All sixteen direct reconstructions match
the software output byte for byte in display order. The VA High
test uses 60 fps timing. The trace checker verifies all 32 NVENC
jobs, and none of the four live tests logs a new media fault.
Run `tools/check-nvenc-h264-uhd` with the `--b` option to
reproduce the run. All 21 host tests pass.

### Bitrate control for reordered H.264 GOPs

The pinned NVIDIA captures at
`h264-b-encode-20261206T135720Z/` and
`h264-b-rc-reference-20261206/` cover GOP lengths 8 and 12
with one and two B pictures between anchors. The configured
P count is integer `(GOP - 1) / ip_period`. The initial
Q4 counters at 0x38 and 0x3c split the non-IDR pictures
between P and B. The initial P complexity increases from
24 to 28 when B pictures are enabled. The firmware then
updates its state across each submitted picture.

With the experimental VA build, Main at 320×240 and two B
pictures between anchors at 24 fps passed the checks in
`h264-b-rate-20261206/`. The 96-picture CBR run averaged
789,970 bit/s against a target of 750,000. The 480-picture
VBR run averaged 414,851 bit/s against a target of 400,000.
A shorter 96-picture VBR run averaged 481,206 bit/s. Each
run emitted the expected B slices and decoded every picture
in software. Each IDR has a buffering-period SEI and each
picture a timing SEI. The independent firmware rate setup
and initial state match the NVIDIA references byte for byte.
The rate buffers persist through successive pictures and
IDRs. None of these runs logged a new media fault.
All 21 host tests and the eight existing VA H.264 I/P rate
cases also pass with this build.

At 3840×2160 and 60 fps the High-profile VA-API B-picture gate
passed in both rate modes. The vendor captures are in
`h264-b-rate-4k-20261206-vendor/` and the VA runs in
`h264-b-rate-4k-20261206-qualified/`. CBR averaged
20,669,440 bit/s against the 20,000,000 target over 96 pictures.
VBR averaged 17,612,212 bit/s against 16,000,000 over 240 pictures.
The trace checker confirmed both anchor bindings and picture
order for all submissions, including 60 CBR B pictures and 150
VBR B pictures. Every picture independently decoded in software.
Both runs preserved firmware history and carried NAL HRD and
picture-timing SEI. The VBR driver was configured for 3,200,000
bits initial fullness and a Q8 minimum buffer level of 98.
The captured NVIDIA VBR defaults put zero in both state fields.
CBR initial state and setup matched byte for byte. The VA VBR
setup matched the other vendor rate fields. No media fault
appeared in the kernel log.

### Xavier HEVC B-picture reference

`hevc-b-encode-20261206/` records six `hevc_nvmpi` runs at
320×240 in Main and Main10. Each output decodes sixteen
pictures and contains zero B slices when FFmpeg requests
`-bf 0`, `-bf 1` or `-bf 2`. The wrapper's
`nvmpi.h` describes its B-frame control as H.264-only.
NVIDIA documents a separate direct V4L2 encoder control that
also applies to Xavier HEVC.
[NVIDIA V4L2 encoder controls](https://docs.nvidia.com/jetson/archives/r36.4/ApiReference/group__V4L2Enc.html)

The retained NVIDIA SDK sample in
`state/xavier-encode-matrix/tools/video_encode` runs inside
the pinned image with the same observer, devices and setup
capture options. Use
`video_encode INPUT 320 240 H265 OUTPUT -p PROFILE -br 750000 -fps 24 1 -ifi 8 -idri 8 -nbf N`.
The inputs are planar YUV420 for Main and P010 for Main10.
Each SDK run independently decodes sixteen pictures. For both
profiles the one-B setting produces six B slices and the
two-B setting produces eight. No new media fault appears in
the kernel logs.

`verified-b-pictures.tsv` records 27 B submissions whose
firmware status, POC, explicit short-term RPS and reconstructed
anchor bindings match the emitted slices. In the Main10 two-B
run the observer missed the setup and status for picture
indices 12 and 13, which the software decoder still decoded.
Every verified B picture is a disposable TRAIL_N. Its RPS at
0x1c8 carries one used negative delta and one used positive
delta. The first negative and positive delta-minus-one
entries are at 0x1cc and 0x1ee, with the used masks at 0x1ec
and 0x20e. Both anchor planes are bound to prior reconstructions.
The HEVC B gathers use alternating ME buffers and omit the
H.264 COLOC methods.
[NVIDIA NVENC firmware ABI](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvenc_drv.h)

The further reference audit checked 52 SDK inter-picture
blocks. L0 and L1 use logical identifiers from a three-slot
anchor rotation. Gather relocations are compacted in ascending
logical slot order. The byte array at 0x2cc translates each
list entry to the compact relocation slot. Both axes of the
temporal matrix use that order. Row A, column B holds 256
times distance B divided by distance A, truncated toward
zero. Wait and status evidence establishes that a disposable
B picture does not replace either anchor.

The native driver now applies the same packing. CQP at 320×240
passed in Main and Main10 with picture order
0,3,1,2,6,4,5,7 within each of two GOPs. The evidence is in
`hevc-b-direct-20261206/qualified/`. Each run has eight
disposable B pictures, byte-exact software comparison for all
sixteen reconstructions in display order, and independent
playback from the second IDR. Both depths pass with the
kernel submit guard before live execution and report no new
media faults. All 22 host tests pass. The six I/P controls
through 1920×1080 match the previous bitstreams byte for byte.
The native gate here uses constant QP.

The VA-API path is available in builds with
`TEGRA_EXPERIMENTAL_HEVC_B=ON`. Stock FFmpeg 9.0.2 ran
320×240 Main and Main10 at CQP with one and two B pictures
between anchors and two eight-picture GOPs. The four runs
decoded 16 pictures each in software. Each decoded frame
matches its corresponding source frame most closely. All 28
B-picture traces in `hevc-b-va-20261206/verified-b-pictures.tsv`
verify the past and future reconstruction bindings and their
short-term RPS deltas. The VA job pins both scheduled
anchors and verifies their reconstructed generations in the
worker. Disposable output does not replace an anchor.

The repeatable `--b1` and `--b2` modes in
`tools/check-vaapi-hevc-encode` also pass for both profiles.
They check the guarded submission, decoded pixels, picture order,
short-term reference syntax and absence of kernel media faults.
The existing I/P tests, two SDK reconstruction readbacks after
context teardown, and all 22 host tests pass.

### Bitrate control for reordered HEVC GOPs

`hevc-b-rate-reference-20261206/` retains the SDK Main and
Main10 references at 320×240, 24 fps, with two B pictures
between anchors and an eight-picture GOP. Use the SDK command
above with `-nbf 2 -rc MODE -br TARGET -pbr 750000 -vbs 1500000`.
For CBR use 750,000 bit/s. For VBR use 397,500 bit/s, exactly
53% of the peak, which the VA misc rate-control field can
represent as an integer percentage.

The controller state at 0x38 and 0x3c starts with P and B
counts of 32 and 80 in Q4. The firmware setup at 0xa8
records two P pictures per nominal GOP. The initial complexity
entries remain 24, 0 and 19. The captured reordered CBR
quantizer seeds are P22, B31 and I21. VBR uses P28, B31 and
I25. The independent implementation retains the existing
zero-centered VBR Bavg initialization.

`hevc-b-rate-20261206/qualified/` contains four 480-picture
stock VA-API runs with matching setup and uninterrupted firmware
rate state. Each independently decodes 480 pictures and has
240 disposable B slices. CBR averages 751,125 bit/s in Main
and 757,975 bit/s in Main10. VBR averages 412,364 bit/s in
Main and 412,597 bit/s in Main10. The guarded tests submitted
no hardware work. The live runs show no new media faults.
All 22 host tests, four I/P CBR and VBR controls, the four
stock VA CQP B-picture controls, and both native CQP
reconstruction checks also passed after the rate change.

### HEVC B pictures at UHD

`hevc-b-4k-20261206/vendor/` holds the SDK Main and Main10
rate references. The retained SDK `video_encode_sp` tool
uses `--sp -l main5.1 -fps 60 1 -ifi 8 -idri 8 -nbf 2`,
with matching rate and VBV arguments. It uses the same
previously qualified 4K60 NV12 and P010 inputs. The first
guarded VA upload in `geometry-guard/` matches the working
I/P configuration byte for byte for each bit depth.

Stock VA-API at 3840×2160 and 60 fps passes in Main and Main10.
The 96-picture CBR runs contain 48 B pictures each and average
21,475,800 and 21,595,560 bit/s against a 20,000,000 target.
The 240-picture VBR runs contain 120 B pictures each and average
17,821,814 and 17,856,884 bit/s against a 16,000,000 target.
The firmware rate setup matches the corresponding vendor
captures. The verifier checks our zero-centered VBR Bavg seed
and state continuity across submissions. All outputs independently
decode with the correct dimensions, timing and IDR cadence.
The logs and digests are in `hevc-b-4k-20261206/va-rate/`.

The native 3834×2150 Main10 CQP test passes with eight B
pictures across two GOPs. All visible hardware reconstruction
digests match software, including independent playback from
the second IDR. This gate keeps per-picture digests of software
output at UHD to avoid a second full-resolution raw video file.
No new media faults appeared in the guarded or live runs.
All 22 host tests pass.

### VP9 encoder geometry through 4K

The NVIDIA SDK sample independently decoded all eight Profile 0
pictures at 1024×768, 1280×720, 1920×1080 and 3840×2160.
The references are in `nvenc-vp9-wide-reference-20261206/`.
Run `tools/capture-nvenc-vp9` with these sizes appended to
reproduce the captures. The SDK emitted one tile per picture at
every tested size and the kernel logs contain no new media faults.

The allocations in `geometry.tsv` match the two earlier
geometry captures and the four wider captures. For 64-aligned
coded width W and height H, the motion buffers at 0x52c and
0x530 match page-rounded `W * (H / 16 + 1)` bytes.
The ME buffers at 0x738 and 0x73c match page-rounded
`align(W / 16 + 1, 16) * (H / 16 + 1)` bytes.
Edge and mode-data allocations match page-rounded 320 and
5376 bytes per superblock. The coded extent, luma pitch and
history also follow the existing superblock-aligned layout.
These observations determine the independent workspace sizes.

The SDK rounds the declared edge-buffer length at 0x328 to
256 bytes. Additional captures at 2560×1440 and 3200×1800
in `nvenc-vp9-count-width-20261206/` identify the 14-bit
superblock-derived field at 0xa00. Those boundary cases and
the initial four wider cases match the independent setup with
submissions blocked, after accounting for the SDK's chosen
rate and quantizer fields. The probability seed and guarded
VIC geometry match the vendor.

`nvenc-vp9-wide-20261206/` records live direct NV12 CQP,
libva-client, and stock FFmpeg runs at all four wider sizes.
Every direct and libva-client reconstruction matches software
byte for byte in display order. Stock FFmpeg decodes every
picture in the two four-picture GOPs at each visible size.
The direct inter-picture scratch allocations match the SDK.
The VA coded bounds are 3840×2176. The existing 320×240
and 854×480 cases and all 22 host tests pass. No tested run
logged a media fault.

### VP9 quantizer and bitrate references

`vp9-rate-reference-20261206/` holds two 32-picture VP9
Profile 0 SDK captures from the same 320×240 NV12 input.
The CBR command sets `-rc cbr -br 500000 -pbr 500000`.
The VBR command sets `-rc vbr -br 300000 -pbr 500000`.
Both set `-vbs 1000000 -fps 24 1 --sp -ifi 8 -idri 8`.
Use the SDK, patched libraries and observer from
`tools/capture-nvenc-vp9`. Each stream independently decodes
32 pictures. CBR averages 494,376 bit/s and selects Q indices
80–118. VBR averages 306,732 bit/s and selects 90–161.
Both retain firmware command 0x1103 throughout. The SDK
passes the chosen Q index in the setup on each picture
instead of selecting the H.264 or HEVC hardware rate modes.

The independent driver takes the exact Q index in the table
at 0x2e8 and the index rounded down to a multiple of four in
the slice word at 0x400. The firmware returns the corresponding
quarter-scale QP. The driver signals the full Q index in the
bitstream. The filter field uses the captured flag at 0x2e6
when the level exceeds 32.

`vp9-qindex-20261206/` retains libva and stock FFmpeg
CQP runs at Q indices 24, 146 and 255. Each run decodes
eight pictures with the requested index. All libva
reconstructions match software exactly. A separate Q index
255 run checks filter level 63 in the firmware and headers.
The established Q index 80 cases and all 22 host tests pass.
Upstream libvpx v1.17.0 exposes both modes in its real-time
VP9 controller, with post-encode byte-count feedback through
`libvpxrc.a`.
[libvpx real-time VP9 controller](https://github.com/webmproject/libvpx/blob/v1.17.0/vp9/ratectrl_rtc.cc)

### VP9 software rate control

The worker owns one libvpx RTC controller per VP9 encode
session. It selects the Q index and filter level before the
native CQP submission, then receives the byte count of the
completed access unit. The controller state survives key
pictures and is recreated after explicit reset, configuration
change or failed encode. Stock FFmpeg's requested loop
filter sharpness is written to both firmware and the emitted
header.

Configure with `TEGRA_VPX_SOURCE_DIR` and
`TEGRA_VPX_BUILD_DIR` pointing to the matching source and
PIC static archives. The tested tag is libvpx v1.17.0,
commit `6df3ec34557879fff673706f4a1d9fbd0f3a6f0e`.
Build it with `--enable-pic --enable-static --disable-shared
--disable-vp8 --disable-vp9-decoder --disable-examples
--disable-tools --disable-docs --disable-unit-tests`.
The archive targets are `libvpx.a libvpxrc.a`. The host
build uses `--target=generic-gnu`, and the ARM cross-build
uses `--target=arm64-linux-gcc` with the pinned cross GCC
and G++ 13. Both archive builds are under
`~/Projects/build-scratch/tegra-vp9-libvpx-1.17.0` on bunnybox.

The 320×240 results in `vp9-rate-20261206/sharpness/`
decode all 480 pictures per case. CBR averages 509,834 bit/s
against 500,000 and VBR averages 301,270 bit/s against
300,000. Q indices vary from 18 to 172 in CBR and 35 to
186 in VBR. The quantizers signalled in the stream match
the fenced firmware submissions. The blocked and live
tests log no media faults. The capability audit exposes
CQP, CBR and VBR with the controller, and CQP for a build
without it. All 22 host tests pass in both configurations.

The 3840×2160 runs in `vp9-rate-20261206/4k/` pass at
30 fps over 240 pictures per mode. CBR averages 12,610,121
bit/s against 12,000,000 and VBR averages 5,298,632 bit/s
against 6,000,000. The firmware and emitted headers agree
on each Q index, filter level and sharpness. All pictures
decode independently at the requested extent and no new
media faults appear. These runs check average bitrate on the
test input. Short-window peak enforcement, dynamic control
changes and concurrent rate-controlled sessions have separate
acceptance requirements.

### Current Go-VOD regression and HDR10 integration

`govod-current-20261206/` records the current Xavier driver
with the pinned Go-VOD fallback candidate. The healthy run passed
all five independently playable 480p HLS responses, including
forward and backward seeks and EOF. Progressive MP4 decoded all
336 video pictures and stereo AAC. Its initial SPS and PPS match
the first encoded sample. The guarded fallback canceled six
hardware probe submissions, then delivered the same playable
HLS and progressive results with zero rendition engine submissions.

`hdr-integration-20261206/` uses generated Main10 input with BT.2020
primaries and PQ transfer. The unmodified FFmpeg 9.0.2 sources are
built with static zimg 3.0.6 at
`f819b14e8f39d1282400b0d9543e8ef73c1b2bbd`. Generate the
fixture with `tools/generate-hevc-hdr-fixtures` on bunnybox
and build the HDR binary with the optional zimg source argument
to [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg). Run autoreconf on
bunnybox if the zimg configure script is missing before entering
the cross-build container.

The four 12-picture FFmpeg tests in `matrix/` cover software
decode and encode, hardware on either axis, and hardware on both.
Hardware decode reads back P010 before the CPU zscale and Hable
filters. H.264 VA encode uploads the converted NV12 SDR result.
Software independently decodes every output. Hardware and software
input decode produce identical SDR picture digests for each output
encoder, with explicitly verified BT.709 tags. The fully
accelerated combination records 12 NVDEC, 24 VIC and 12 NVENC
jobs. The fully software combination records zero engine jobs.

The loopback HDR10 run in `govod/` passes the HLS seek and EOF
cases and decodes all 336 progressive pictures with stereo AAC.
Every rendition signals BT.709 SDR. The progressive trace records
336 NVDEC, 672 VIC and 336 NVENC jobs. The pinned candidate
falls back to CPU tone mapping when its OpenCL probe cannot run,
and retains hardware decode and encode. The run produced no new
media faults.

The rotated HDR10 run in `govod-portrait/` delivers a
480×854 portrait rendition with no residual display rotation
metadata. All five HLS seek and EOF cases and the 336-picture
progressive response pass with BT.709 tags. In the first
progressive picture, luma mean absolute error is 0.274 against
the intended counterclockwise software reference and 63.605
against the clockwise control. This checks the pixel orientation
as well as its dimensions. Hardware remains active on both
codec axes. The run produced no new media faults.

### Go-VOD source failure before the first playable fragment

`govod-source-faults-20261206/` records the pinned fallback
candidate against an isolated range-capable origin. A test user
agent limits fault injection to the actual rendition workers.
The probe and metadata requests can still read the intact
source. The faulted responses advertise the normal ranges
but stop at the first media-data box. One case closes the
connection, and the other holds it open until teardown.

The truncated case returns empty HLS HTTP 408 and progressive
HTTP 500 responses in 10.426 and 30.011 seconds, respectively.
The stalled case returns the same empty statuses in 10.400
and 30.012 seconds. Both rendition traces record zero NVDEC,
VIC and NVENC submissions. Neither run leaves fixture FFmpeg
processes alive after daemon teardown or logs a media fault.

Use the standard Go-VOD gate with `--origin-fault truncate`
or `--origin-fault stall` to reproduce the runs. This evidence
covers failure before the first playable fragment. Failure
after a progressive response has already committed HTTP 200
is covered in the [post-fragment gate](#origin-interruption-after-the-first-progressive-fragment).
The healthy control in `healthy/` passed all five HLS seek
and EOF cases and the full 336-picture progressive response.
The initial AVC parameter sets match the first encoded sample.

### PRIME GEM ownership and linear NV12 copy

`prime-ownership-20261206/` records `tegra-prime-nv12` on
Xavier. The probe exports the GEM with a close-on-exec DMA-BUF
descriptor and confirms that both the original descriptor and
a duplicate import to the same userspace backing. Attempting
a second CPU reservation through an alias reports busy.
The descriptor remains usable after the original GEM wrapper
has been released. Reimported source and destination buffers
complete a VIC job, and CPU readback matches every visible
NV12 byte. The blocked run records zero successful VIC jobs.
The live run records one and no media faults.

The registry keys DMA-BUF identity by device and inode within
a DRM file. Repeated live imports retain one GEM owner and
the same reservation state. If a fresh import overtakes the
final old wrapper's destructor, the registry transfers the
kernel-handle close responsibility under the same lock.
The descriptor pins storage separately from VA or GEM object
lifetime. The syscall trace records the real PRIME calls
and successful DMA-BUF CPU synchronization.
[Linux DRM memory management](https://docs.kernel.org/gpu/drm-mm.html)

This validates the GEM layer underneath VA surface descriptors.

### Linear VA PRIME2 surfaces

`prime-va-20261206/` records linear NV12 and P010 PRIME2
surface import and export through stock libva. The tests use
nonzero luma and chroma offsets and one object with a common
VIC-aligned pitch. One surface uses a composed descriptor and
the other uses separate Y and UV layers. Import validates
format, modifier, pitch, plane ranges, descriptor size and
physical object size. The probe rejects malformed offsets,
unsupported modifiers and overstated object sizes. It closes
the descriptors supplied to import before using the VA surfaces.

The guarded cases submit no hardware work. Each live case
performs one VIC copy and returns exactly the expected pixels
both through `vaGetImage` and by CPU mapping the exported
DMA-BUF after surface and display teardown. The HEVC client
also passes four pictures at each depth with `--prime`.
The encoded bitstreams and reconstructed pixels match the
native VA input case byte for byte. The H.264 I/P and P010
VPP regression gates pass. The older `steps.mkv` decode
rejection reproduces with the preceding driver and the new
driver. The accepted `steps-qp4.mkv` fixture passes with both.

The exposed PRIME2 path covers linear source and VideoProc
surfaces. Writes keep the original shared backing. Separately
allocated planes, block-linear descriptors, and exporting
tiled codec destinations still need independent qualification.

### Read-only PRIME2 export of video codec surfaces

`prime-codec-20261206/` retains the driver, libva tests, input and
output files, and guard, engine and kernel logs. The host suite passes
all 22 tests. AVC NV12 and HEVC Main10 P010 each export 12 presented
frames that match software decode byte for byte. The HEVC Main and
Main10 SDK tests each submit six encode jobs and verify that an
already exported DMA-BUF changes to match an independent tiled-only
control when the codec reuses the reconstruction surface. Re-export
preserves object identity, and a write export is rejected. The
existing one-object linear imports pass the NV12 and P010 VIC and
lifetime checks. No new media-controller fault appears in these runs.

The exported object is a linear view updated by VIC before the job
reports success. Tiled buffers remain private to the codec's reference
pictures. Codec-surface export is read-only and requires synchronized
access by the consumer. This qualification covers NV12 and P010 and
one object per surface. It leaves separately backed planes, native
modifier exports for other tests.

`prime-hwmap-20261206/explicit-drm/` qualifies the same 12 AVC and
12 HEVC Main10 pictures with unmodified FFmpeg 9.0.2 built with
libdrm. FFmpeg derives its VA device from the open DRM device, then
uses `hwmap=derive_device=drm:mode=read,format=drm_prime,hwdownload`.
An explicit `drm_prime` on the filter link is required for this
pipeline. With the format unspecified, FFmpeg negotiated a different
hardware pixel format and returned `ENOSYS` while mapping. Each
qualified run has 12 successful NVDEC and 12 VIC submissions with
identical software and mapped frame digests, including timestamps.
`prime-hwmap-20261206/recipe/` repeats the gate with the binary built
by [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg) and verifies exactly 12 successful
libva surface exports per codec. The guarded runs reach blocked decoder submissions and the live
kernel logs have no new media faults.

### Split linear PRIME2 planes

`prime-split-20261206/` holds the module, SDK probes, engine and
kernel logs, and outputs for NV12 and P010. The pinned host build
passes all 22 tests. Guard traces show independent VIC mappings
for the two input and two output objects, with no successful
submit. Luma starts at byte 4096 and chroma at byte 8192. The
live VIC tests at both depths use one copy job each and match
all visible bytes after upload, processing, download and VA
teardown. Both composed and separate layer exports preserve
pitch, offset and object identity.

HEVC Main and Main10 split-source encodes match native sources
for all four access units and reconstructions per depth. The
split input adds four VIC jobs per test to gather both planes into
one staging object. The single-object import, reconstruction export
reuse, and stock FFmpeg DRM mapping regressions also pass. The live
kernel logs contain no new media faults. This covers split linear
imports for image transfer, VPP and encode input. Imported codec
write targets and native block-linear PRIME2 modifiers remain open.

### Imported linear PRIME2 codec destinations

`prime-codec-target-20261206/final/` retains guarded and live
engine logs, per-run kernel logs and exact output. Single- and
two-object NV12 and P010 imports matched all 12 AVC and 12
HEVC Main10 decoded frames against native software at each layout.
Both imported layouts for baseline JPEG matched the qualified
NVJPG reference across two pictures. The single-object video
cases use one VIC detile per picture. The split cases add one VIC
copy to distribute the two planes. JPEG writes straight into the
single-object offsets and adds one copy for split objects.

The HEVC Main and Main10 SDK encoder produced four complete
pictures for each imported layout. The coded bitstreams and bytes
from the original reconstruction descriptors match native surfaces.
Submit guards passed and the live kernel logs report no new media
faults. All 22 host tests pass, including a split output case that
holds the final copy fence and a timeout case that leaves both
output GEMs poisoned and does not publish a decoded reference.

### Xavier block-linear PRIME2 imports and re-export

`prime-block-linear-20261206/` retains the ARM64 module, SDK probes,
engine traces, kernel logs and exact pixel evidence. Guarded VIC
uploads and readbacks show the sector bit on the block-linear
relocations. The NV12 and P010 tests read independent CPU-seeded
XBAR-layout bytes and verify the physical output bytes after
export. All six GOB block heights pass each bit depth, including
plane gaps and chroma edge padding. The kernel logs show no faults.

Twelve AVC NV12 frames, twelve HEVC Main10 P010 frames and two
JPEG NV12 pictures match their established decode oracles directly
from the exported tiled objects. The Main and Main10 SDK encoder
tests each match four native coded frames and reconstructions for
both imported tiled inputs and imported tiled outputs. All 22 host
tests pass. This path supports a single uncompressed object with a
shared plane pitch. Ordinary codec exports still use the qualified
linear projection. Separately backed tiled planes, compressed
modifiers and native no-copy export of driver-owned codec buffers
remain outside this qualification.
[NVIDIA TRM GOB addressing](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/a/0/8/a0808d84bcb2524b5ee54ddea208b294887cd42e.pdf#page=245)

### No-copy DRM export of opted-in AVC and HEVC decoder surfaces

`prime-native-decode-20261206/final/` records stock FFmpeg `hwmap`
with driver-allocated block-linear NV12 and P010 targets. At the
matching 16-GOB height, both 12-picture clips match software and
submit exactly 12 NVDEC jobs and zero VIC jobs. Requesting a
4-GOB height retains the same pixels and submits 24 VIC jobs
per clip for conversion. The test holds 7 AVC and 8 HEVC DMA-BUFs
open through 5 and 4 VA surface ID reuses respectively. All retained
exports still hash to their original pictures after teardown. The
guards block engine submissions and the live kernel logs contain no
media-controller faults. The original linear FFmpeg mapping gate and
all 22 host tests pass.

### Two concurrent Xavier transcodes and progressive Go-VOD responses

`concurrent-transcode-20261206/sweep/` compares the driver at
`8cea4cd` with the bundled FFmpeg and NV MPI from
`go-vod-jetson:11.1.4-l4t36.5.2-r6`. The inputs are distinct
336-frame 1280×720 AVC clips. Both command lines produce 854×480
H.264 Main at a 2 Mb/s CBR target with no B pictures. The VA path
uses `scale_vaapi`. The NV MPI path requests decoder-side scaling
and NV12 output. Every concurrent decoded frame digest matches its
backend's isolated result for the same input. Each test uses its
own worker and output, with the production services left running.

| Backend | Isolated A fps | Isolated B fps | Two streams, aggregate fps | Two streams, launch to first output |
|---|---:|---:|---:|---:|
| VA-API | 94.4 | 82.2 | 146.1 | 0.16–0.17 s |
| NV MPI | 101.6 | 65.6 | 107.6 | 1.69–1.74 s |

The untraced totals include process startup. NV MPI also includes
starting its rootless container. Measured after the first output in
the dual run, the two VA streams sustain 75.6 and 85.5 fps, and the
two NV MPI streams sustain 73.6 and 75.1 fps. With DRM tracing, VA
has 336 NVDEC, 672 VIC and 336 NVENC jobs per stream. NV MPI has
336 NVDEC and 680 or 681 observed VIC jobs per stream. The vendor
NVENC observer also sees auxiliary submissions, so its raw encode
counts are not used as frame counts. Both traced runs have extensive
overlap between the two workers. The VA runs completed through a
logged contiguous allocation failure, and the traced pair completed
with a minimum sampled `CmaFree` of zero. No media-engine fault was
reported. This is one comparison sweep on a live host. It leaves
sustained load and kernel allocation accounting open.

`concurrent-transcode-20261206/govod-dual/` records two distinct
clients requesting the same synthetic video from one loopback
Go-VOD daemon. Each complete response has 336 H.264 frames and
stereo AAC, with the initial decoder parameters matching the first
sample. The rendition workers each submit 336 NVDEC, 672 VIC and
336 NVENC jobs. The submitted work overlaps for 6.18 seconds, and
the first complete media bytes arrive in 3.41 and 3.46 seconds.
The kernel log reports no new media faults.

### Forced AVC and HEVC IDRs in the default build

`forced-idr-20261206/default-matrix/` records guarded and live stock
FFmpeg runs against the clean ARM64 build in `default-bin/`. B-picture
encoding is enabled by default for the qualified AVC Main/High and
HEVC Main/Main10 modes. All eight 24-frame cases emit IDRs at
presentation indices 0, 7 and 19, with independently decodable GOPs.
The decoded hashes from each GOP match the same frames from the
complete MP4. The H.264 range controls preserve the BT.709 matrix,
full or limited range signalling and exact sample values in their
four-frame inputs. All 22 host tests and the guarded capability
bounds check pass. `forced-idr-20261206/default-govod/` also passes
HLS seeks and EOF and a complete 336-frame progressive response
with the same default driver. The live kernel logs show no media
faults.

`forced-idr-20261206/headers/` retains `trace_headers` output from
four archived, 16-picture 4K60 Xavier SDK samples for HEVC Main and
Main10 in CBR and VBR. Each stream has one VPS, SPS and PPS. The VPS
and SPS omit timing information, and there are no SEI NAL units.
Those samples establish a vendor reference with rate control and no
explicit stream HRD model. The new driver's existing VUI timing and
rate-control checks cover a separate requirement.

### Default VP9 and 12-bit decode

`default-vp9-20261206/` records a default ARM64 build with VP9
Profile 0/2 and P012 enabled, plus a stock FFmpeg 9.0.2 binary
built from [`build-go-vod-test-ffmpeg`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/build-go-vod-test-ffmpeg). All 26 advertised
profile and entrypoint bounds pass under the submit guard. VP9
Profile 1/3, HEVC Main 4:2:2 10/12 and Main 4:4:4 12, and AV1
remain unavailable. All 22 host tests pass.

With VP9 enabled and P012 disabled, stock FFmpeg requested VA for
the 12-bit Profile 2 fixture and returned an error on its first
picture. The guarded attempt delivered zero frames and no engine
submissions. Enabling P012 also exposes the separately qualified
HEVC Main12 decode path. VP9 and HEVC then each match 12 software
frames at P012 precision. The VP9 8- and 10-bit repeated-reference
clips each deliver 50 byte-exact presentations from 52 NVDEC jobs.
All three VP9 depths pass a 24-picture inter-frame resize test with
three VA contexts and byte-identical samples and timestamps.

The loopback Go-VOD results use VP9 MP4 inputs with 336 pictures and
stereo AAC. The 8-bit HLS and progressive renditions use all three
hardware engines. The 12-bit rendition selects software decode for
conversion to 8-bit SDR and keeps VIC and NVENC. Both depths pass
HLS seeking and EOF and complete progressive playback with valid AVC
headers. No live test reports a new media-engine fault.

### Default MPEG-2 and MPEG-4 decode and VP8 frontend coverage

`default-legacy-20261206/` records the rebuilt default module and
stock FFmpeg with MPEG-2 and MPEG-4 decode enabled. All 29 advertised
profile and entrypoint bounds pass under the submit guard. All 22
host tests pass. MPEG-2 progressive default and custom quantizer
fixtures match the vendor output. Interlaced frame pictures and both
separate-field orders pass the native software pixel comparisons.
Each field fixture uses 24 NVDEC and 12 VIC jobs. MPEG-4 Simple and
Advanced Simple each match all 12 vendor pictures in display order.
The separate packetized quarter-pixel and interlaced B-VOP
regressions also match the archived hardware output exactly.

Both MPEG-2 Main and MPEG-4 Advanced Simple loopback Go-VOD fixtures
pass HLS seeking and EOF. Each full progressive rendition decodes
336 video frames and stereo AAC with 336 NVDEC, 672 VIC and 336
NVENC jobs. The live kernel logs contain no new media faults. The
libva buffer dumps for these completed runs are kept gzip-compressed.
The `govod-drm-only/` run independently repeats the MPEG-2 progressive
case with the same engine counts and retains 9.1 MiB of artifacts.

The VP8-enabled diagnostic module completes the first 12 pictures
with stock FFmpeg 9.0.2. On the first size change the frontend keeps
the original VA context and EndPicture returns invalid parameter.
With the existing frontend patch, three VA contexts deliver all 36
pictures through both size changes and match software byte for byte.
The default driver leaves VP8 opt-in. Stock FFmpeg takes its software
path and returns the same samples and timestamps with zero submits.
[FFmpeg VP8 dimension update](https://www.ffmpeg.org/doxygen/trunk/vp8_8c_source.html)


### MPEG-4 packet headers and partition fallback in Go-VOD

`govod-mpeg4-packets-20261207/` qualifies Go-VOD at `abdb7d0`
with the combined driver at `bce2f91` and stock FFmpeg 9.0.2.
The three MP4 sources are 336-frame Advanced Simple MPEG-4 at
1280×720 and 24 fps with the same stereo AAC. The extended
fixture adds 7,895 redundant video-packet headers. Native FFmpeg
matches its decoded output and timestamps to the basic fixture.
The fixture recipe checks the 14-second video timeline and the
copied AAC packets against the origin.

Guarded libva traces show data partitioning off for both
packet-header variants and on for the partitioned fixture.
The data-partitioned source returns an invalid-parameter error
during VA picture setup before any submit attempt. In Go-VOD,
the frame probe selects software decode with hardware encoding
for both HLS and progressive MP4. Each verifies five playable
48-frame HLS segments across seek and EOF, and a complete
336-frame progressive rendition with stereo AAC.

| Source | HLS NVDEC / VIC / NVENC | Progressive NVDEC / VIC / NVENC |
|---|---:|---:|
| Basic and extended headers, per source | 576 / 1152 / 576 | 336 / 672 / 336 |
| Data-partitioned | 0 / 1824 / 912 | 0 / 672 / 336 |

The six rendered media files for the extended fixture match the
basic control byte for byte. No new kernel messages appear in any
playback window. The results qualify the software decode path for
partitioned MPEG-4 on this client and hardware configuration.

### Decode fallback and encode capability boundaries on the default build

`codec-boundary-20261206/` repeats both fallback matrices using the
29-entry default module. MPEG-1 chooses software with VA requested.
The four unsupported HEVC chroma/depth cases and the six VP9
Profile 1/3 cases each reproduce all 12 native software pictures
and presentation timestamps. The guarded VA AV1 request returns
ENOSYS before output, and explicit dav1d retry matches libaom. None
of these cases attempts a Tegra engine submission.

The guarded libva encode probe rejects HEVC Main12 and Main
4:4:4 12, VP9 Profile 2, VP8, MPEG-2, MPEG-4 and AV1 encode. It
also rejects P012 for HEVC Main10 and P010 for VP9 Profile 0 at
configuration time. The stock VA path returns an error with P012
input and produces no bitstream or submit. At the same input depth,
the pinned Jetson FFmpeg NV MPI wrapper offers P010 as its deepest
HEVC input and refuses the request with automatic conversion disabled.
The software x265 Main12 retry decodes back to all four original P012
frames byte for byte, including significant bits below P010 precision.
These results establish the rejection and fallback boundaries of the
tested interfaces. [NVIDIA Xavier V4L2 encode formats](https://docs.nvidia.com/jetson/archives/r35.4.1/ApiReference/group__V4L2Enc.html)

### HEVC CQP timing and B-picture readback ordering

`hevc-cqp-timing-20261206/live/` records the live baseline and fix
with the SDK client submitting `VAEncMiscParameterFrameRate` at
30000/1001 under CQP. The baseline omits the SPS VUI. Corrected
Main and Main10 each signal `vui_time_scale=30000` and
`vui_num_units_in_tick=1001`. All four coded reconstructions at
each bit depth match native software with conformance cropping
disabled. The full stock forced-IDR matrix passes on the corrected
module and the runs record no new media faults.

A fake-DRM worker regression queues a valid HEVC B-picture after
encoding both anchors. While the past anchor is busy with readback,
the coded buffer stays pending and the worker issues no new engine
submits. After release the B-picture completes. The old scheduling
predicate completes the queued request before readback releases,
which makes the regression fail. All 22 host tests pass with the fix.

### VIC depth conversion from linear and decoder surfaces

`vic-depth-20261206/qualified-final/` tests P010 and P012 to NV12
through stock FFmpeg. Both linear inputs, both lossless VP9
inputs and both HEVC inputs match the expected luma and UV order
byte for byte against the independent raw or decoded reference.
Each conversion uses one VIC submission. Guarded setup confirms
that the high-depth input and NV12 output carry separate pitches.
The output selector preserves the physical UV order when paired
with the high-depth input selectors. The same-format split-plane
NV12 and P010 regression and all 22 host tests pass.

The isolated VP9 12-bit SDR loopback run passes HLS seeks and EOF
and returns all 336 progressive frames with stereo AAC. Progressive
uses 336 NVDEC, 672 VIC and 336 NVENC jobs. The four HDR10-to-BT.709
controls still pass through explicit software tone mapping. No live
case generates a new media-engine fault.

The two progressive-only controls use the same clip, binaries and
DRM-only trace settings, with the previous and new VA modules.
First media arrives at 2.45 seconds with software decode and 2.98
seconds with hardware decode. The requests finish at 4.72 and 6.07
seconds, respectively. The hardware path provides engine offload.
The single pair leaves throughput under other loads unmeasured.

### VP8 resize playback with the patched FFmpeg client

`govod-vp8-resize-20261206/` records a separate ARM FFmpeg 9.0.2
build with the VP8 resize and four-component JPEG patches applied.
The VP8-enabled driver and that client pass the 36-frame direct
resize test through both geometry changes. The Go-VOD fixture has
336 frames at 24 fps with stereo AAC. It switches between 1280×720
and 640×360 at 13 keyframes.

The initial hardware and software-decoded progressive renditions
both played through. Their pixels differed. The separate VP8
readbacks matched native software before scaling. At 854×480 the
VIC outputs differed only in chroma, with peaks of 161 and 149
sample values for the two source sizes. The tiled NV12 path used
the zero chroma position while the linear path used centered
chroma.

The corrected VIC path uses the centered NV12 chroma grid for
both source layouts. `siting-before/` and `siting-after/` retain the
regression witness. All 24 scaled frames match for each source
size with the corrected driver. The paired-client Go-VOD run in
`fixed/` passes late, backward, forward and EOF HLS requests.
Each progressive AVC rendition returns 336 byte-identical decoded
frames. Both have 672 VIC and 336 NVENC jobs. The VP8-enabled
configuration uses 336 NVDEC jobs, and the default configuration
uses software decode. All 22 host tests, the six 10- and 12-bit
VIC conversion checks, and the companion JPEG fallback test pass.
No new media faults appear in these live test windows.

### HEVC 4:4:4 playback through VIC NV12 conversion

`vic-444-nv12-20261206/` records two NVIDIA conversion references.
GStreamer on Xavier decodes 8-bit HEVC to NV24 and converts it to
NV12 on VIC. Its 10-bit decode probe stops while negotiating the NV10
capture format. The lower-level NVIDIA surface API accepts both
NV24 and P410 and completes each conversion with one VIC job.
The guarded VA hardware settings use input selectors 62 and 76 and
output selector 68. The VA output matches each full vendor reference
frame byte for byte. On the four-picture HEVC fixtures, tiled hardware
decode and software decode with linear upload produce identical
scaled NV12 output at both depths, with one VIC job per frame.

The initial Go-VOD frame probe of the x265 input received invalid
parameter before decode submission. The PPS declares Cb and Cr
offsets of +6. NVIDIA's captured setup for the same 8-bit stream
stores both at offset 0x68. The driver now carries those signed
picture-level offsets. The first 12 native frames at each depth
match software exactly. A separate fixture with Cb −5 and Cr +3
matches software on all 12 frames and shows the expected signed
bytes in its guarded setup.
[NVIDIA HEVC decoder picture ABI](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h) · [NVIDIA VIC transform API](https://docs.nvidia.com/jetson/archives/r35.6.0/ApiReference/group__ds__bbb.html)

The two 720p SDR Go-VOD fixtures pass HLS seeks and EOF and all 336
progressive frames with stereo AAC. Both progressive traces show
336 NVDEC, 672 VIC and 336 NVENC jobs. Neither live test window
records a new media fault. All 22 host tests pass.

### Fused 4:4:4 orientation and NV12 conversion

`vic-444-rotate-20261206/` contains the NVIDIA VIC references and
guarded and live libva tests. NV24 and P410 each pass quarter-turn
and half-turn rotations, horizontal and vertical mirrors, and
both diagonal transforms. Each operation also downsizes 320×240
to 160×120 or 120×160 and produces NV12 in one VIC job. All
14 libva outputs match the corresponding measured NVIDIA output
byte for byte. The comparison maps the 90° and 270° vendor
enumerators by observed image orientation.

The direct VIC probe verifies the same seven transforms for
both depths with nonuniform source samples, a crop and different
source and destination pitches. Linear input, a single tiled GEM
and separate tiled Y and UV GEMs give identical visible output.
The 4:2:0 copy and scale controls, tiled NV12 and P010 readbacks,
and all 22 host tests pass.
[NVIDIA VIC transform API](https://docs.nvidia.com/jetson/archives/r35.6.0/ApiReference/group__ds__bbb.html)

The 10-bit 4:4:4 Go-VOD portrait fixture retains its encoded
video and audio and adds 90° display rotation metadata. At
480×854, the hardware run passes HLS seeks and returns all
336 progressive frames with stereo AAC and rotation applied
to the pixels. The progressive trace records 336 NVDEC,
1008 VIC and 336 NVENC jobs. FFmpeg requests scaling with
NV12 conversion and transpose as separate operations in this
path. The software transpose control uses 672 VIC jobs and
returns identical decoded frames. Unrotated 4:4:4 conversion
also passes again at both depths.

### Main12 playback with VIC downscale and NV12 output

`hevc-main12-govod-20261206/` records the 1080p Main12 SDR clip
with stereo AAC and its isolated Go-VOD loopback renditions. The
fixture builder repeats the qualified 1088-line coded clip with a
1080-line conformance crop. Explicit half-second input durations
give all seven two-second intervals 48 pictures. The checked-in
builder recreates the exact tested MP4.

At 480p, all five requested HLS segments return 48 decodable AVC
frames with stereo AAC, including backward and forward seeks and
the final segment. Progressive MP4 returns all 336 frames with
matching initial AVC SPS/PPS and stereo AAC. That rendition traces
336 NVDEC, 672 VIC and 336 NVENC jobs. Its FFmpeg arguments select
VA decode and NV12 scaling. The kernel window records no new media
fault.

The scaled 854×480 NV12 outputs match byte for byte and in display
order when VIC receives tiled P012 from NVDEC or linear P012 from
native software decode and upload. Both versions use exactly 12
VIC jobs for the 12-picture source. Only the tiled version has
12 NVDEC jobs. Frame digests and traces are in `scale/`.

### P012 DMA-BUF sharing

`prime-p012-20261206/layouts/` records guarded and live P012 imports,
VIC copies and re-exports. Single-object, split-plane and Xavier
block-linear storage all match software-generated 12-bit samples,
including bits below P010 precision. The linear cases use independent
plane offsets or pitches. The tiled controls check the physical DMA-BUF
bytes with a CPU swizzle after VA teardown.

The VP9 and HEVC cases in `codec/` stream the P012 bytes into SHA-256.
For each codec, stock FFmpeg maps 12 linear exports and a test client
reads 12 pictures from each caller-imported single, split and tiled
layout. Each stream matches its software oracle. The HEVC native
allocation case maps all 12 frames directly with zero VIC jobs and
checks retained DMA-BUFs after VA surface IDs are reused. The guarded
runs prevent submission and the live kernel logs show no media faults.
The normal NV12/P010 mapping and all six VIC depth reduction cases
pass along with all 22 host tests.

### Native VIC rotation and mirroring

`vic-rotation-20261206/final/` retains guarded geometry and live
stock FFmpeg output for all seven transform directions at 8, 10
and 12 bits. All 21 cases match software sample coordinates for
both luma and chroma and use one VIC submission apiece. The guarded
config verifies the pre-transpose canvas, plane pitches and flip
bits. Both HEVC and VP9 P012 rotate directly from the tiled decoder
output with one NVDEC and one VIC job. A two-object P012 import and
output also transform in one VIC job and match the single-object
result byte for byte.

The current libva SDK test verifies a 90-degree rotation of a
cropped NV12 image and its queued surface dependency, with exact
Y and UV coordinates. The same fixture checks ordinary NV12 and
P010 crops. The six depth conversions and MPEG-2 separate-field
readbacks pass after the tiled conversion refactor. All 22 host
tests pass. Live runs record no new media faults.
[libdrm VIC4.2 output fields](https://raw.githubusercontent.com/NetBSD/xsrc/trunk/external/mit/libdrm/dist/tests/tegra/vic42.h) · [NVIDIA output transform geometry](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/a/0/8/a0808d84bcb2524b5ee54ddea208b294887cd42e.pdf#page=170)

### Native VIC rotation in Go-VOD portrait playback

`govod-native-rotation-20261206/` uses the pinned Go-VOD candidate
at `7b36a1c` and the existing Memories `useTranspose` request option.
The SDR input is the synthetic 720p AVC fixture remuxed with 90-degree
rotation metadata. All five requested HLS segments and the complete
336-frame MP4 have 480×854 display-oriented pixels and cleared rotation
metadata. The rendition commands explicitly use `transpose_vaapi`.
The forced software-transpose MP4 matches all decoded SDR frame hashes
and timestamps. The HDR portrait control still uses CPU tone mapping
and then native rotation after upload. Its complete progressive output
reports BT.709 color and decodes all 336 video frames and stereo AAC.

Two simultaneous progressive clients on one daemon also match the
isolated SDR result byte for byte in software decode. Each uses 336
NVDEC, 1008 VIC and 336 NVENC jobs, with 6.86 seconds of overlap in
hardware submissions. The runs show no new media faults. Large
completed DRM traces are retained as integrity-checked gzip files.

### VIC SDR color and range conversion

`vic-sdr-color-20261206/complete-color/` verifies stock FFmpeg VA
processing of NV12 full and limited range and BT.601/BT.709 matrix
changes in both directions, including combined changes and a tiled
AVC source. Every case uses one VIC conversion job. Range-only samples
and the interiors of the matrix test chips match the zscale oracle
byte for byte in all seven cases. Explicit transfer conversion and a
range change with unknown input range are rejected without attempting
an engine submission. The guarded traces contain the configured
matrix enable and coefficient shift.

HDR10 CPU tone mapping still passes the four decode and encode
combinations and produces matching BT.709 output. All 22 host tests,
the depth conversion matrix and the native rotation regression pass.
The isolated live tests show no new media faults.
[libdrm VIC4.2 matrix layout](https://raw.githubusercontent.com/NetBSD/xsrc/trunk/external/mit/libdrm/dist/tests/tegra/vic42.h) · [NVIDIA matrix and range conversion](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/a/0/8/a0808d84bcb2524b5ee54ddea208b294887cd42e.pdf#page=167)


### VIC SDR color and range conversion from 4:4:4

`vic-444-color-20261206/qualified-combined/` covers full-to-limited
and limited-to-full range, both BT.601/BT.709 matrix directions,
and combined changes at each of two input bit depths. Every
conversion to NV12 completes in one VIC job. All 12 cases match
zscale within one code value inside the test patches. The
guarded configurations show the matrix enable and coefficient
shift, with Cb before Cr for the 4:4:4 path. The P410 endpoint
test checks that 0 and 1023 map to 16 and 235.

The separate vendor captures complete on VIC for all 12 cases.
Their interior samples differ from zscale on this pattern. The
pixel acceptance uses the independent zscale conversion, and the
vendor captures provide evidence of hardware support.

The explicitly tagged HEVC sources give byte-identical VIC output
after hardware decode into tiled input or software decode and
linear upload. The libva rotation controls also combine clockwise
rotation, scaling, range conversion and matrix conversion in
one VIC job at each depth, with interior samples within one
value of the rotated software reference. All seven NV12 color
regressions and all 22 host tests pass. The live test windows
record no new media faults.


### VIC SDR color and range conversion from P010 and P012

`vic-high-depth-color-20261206/qualified-final/` exercises six
range and BT.601/BT.709 matrix combinations at each depth. Each
NV12 output uses one VIC job, with zscale agreement within one
code value in the test patches. Both full-range black and white
endpoints map to limited-range codes 16 and 235. A near-white
P012 input differs from the zscale quantization by one code
value.

The full-range BT.709 Main10 and Main12 fixtures produce
byte-identical VIC output from tiled NVDEC frames and
software-decoded linear uploads. Both depths reject explicit
transfer conversion and range conversion with unknown input
range before submitting to VIC. NVIDIA completes the same 12
conversions in its transform API. In this pattern it produces
interior chroma differences of up to 38 code values from the
driver's zscale-verified output. The NV12 and 4:4:4 SDR color
regressions and all 22 host tests pass. The live windows show
no new media faults.
[NVIDIA high-depth surface formats](https://docs.nvidia.com/jetson/archives/r35.6.0/ApiReference/group__ds__aaa.html)


### Fused scaling and rotation in the FFmpeg client

`govod-fused-rotation-20261206/` captures the optional companion
build with `rotation` on `scale_vaapi`. FFmpeg evaluates its scale
dimensions and aspect-ratio policy before the quarter-turn. The
driver sees geometry, output format and rotation in one VideoProc
request. All six raw 8-bit and 10-bit 4:4:4 tests match NVIDIA's
NV12 reference exactly with one VIC job each. The non-square input
gets 120×160 output with its sample aspect ratio inverted to 1:2.
The same-size NV12 half-turn also reaches VIC and reverses the
luma markers. The separate-filter control matches the previous
portrait fixture's progressive output byte for byte.
[FFmpeg VA-API transpose filter](https://raw.githubusercontent.com/FFmpeg/FFmpeg/master/libavfilter/vf_transpose_vaapi.c)

The opt-in Go-VOD runner changes the adjacent scale and transpose
filters in its observed FFmpeg invocation. On the 10-bit 4:4:4
portrait clip, the resulting 480×854 HLS and progressive responses
pass seeks, frame-count and stereo-AAC checks. Both progressive
runs have 336 NVDEC and 336 NVENC jobs. VIC submissions fall
from 1008 to 672. The paired loopback requests finish in 6.78 s
and 6.13 s, respectively.

All 336 decoded timestamps and durations agree. Luma is identical
between the two VIC paths. Chroma is resampled at different points
in the fused and separate pipelines. Against the software
rotate-then-bilinear-scale reference, average PSNR is 35.18 dB
for fused and 32.73 dB for separate on this clip. The test windows
record no new media faults.


### Staged ARM64 installs and driver symbol isolation

`cmake-install-20261206/` records a clean host build and two fresh
ARM64 builds. CMake stages the default module under `/usr/lib/dri`
and the RTC module under an alternate `/opt/tegra/lib64/dri` prefix.
For each, the runtime component installs a single shared object.
The module exports one libva initialization symbol. The loader
logs identify the staged paths, and the dynamic tables have no
build-tree search path or shared libvpx dependency. Both expose
29 capability pairs and decode all 12 Main12 frames with exact
P012 pixels. All 22 host tests pass.
[libva driver loading and ABI lookup](https://raw.githubusercontent.com/intel/libva/master/va/va.c) · [CMake installation directories](https://cmake.org/cmake/help/latest/module/GNUInstallDirs.html)

With the installed RTC module, the stock FFmpeg process loads
the system `libvpx.so.12` and successfully encodes 480 pictures
each in VP9 CBR and VBR. The averages are 509,834 bit/s against
500,000 and 301,270 bit/s against 300,000. Fenced firmware and
stream quantizers agree. The module's own RTC symbols remain
local to its shared object.

Go-VOD also loads the staged RTC module for the fused portrait
test. Its 336 decoded progressive frames match the previously
qualified output byte for byte, with 336 NVDEC, 672 VIC and 336
NVENC jobs. The live test windows show no new media faults.


### HEVC weighted B-picture decode

`hevc-weighted-b-20261206/` records the reference capture, fixtures
and staged-driver results. In `vendor/`, all 24 Main10 setup
records from NVIDIA's V4L2 decoder set bit 2 and clear bit 1 of
the word at `0x6c`. The previous driver returned invalid
parameter at EndPicture before attempting a submission on the
same Main10 test fixture used with the candidate.
[NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h) · [x265 weighted B prediction](https://x265.readthedocs.io/en/master/cli.html#cmdoption-weightb)

In `qualified/`, guarded setup captures verify the B flag in
all six cases and both flags in the combined Main10 case.
All 144 hardware-decoded pictures match native FFmpeg pixel
hashes and timestamps in display order, with 24 NVDEC jobs and
24 VIC readbacks per fixture. The live runs record no new media
faults. The unweighted control matches 12 Main12 P012 frames.
All 22 host tests pass.


### Complete vendor reference recaptures

`vendor-whole-capture-20261206/` retains three complete passes of
`TEGRA_DRM_BUFFERS=1 TEGRA_DRM_NVENC_SETUP=1 tools/capture-reference`
with the original pinned MMAPI image and fixture. Each pass captures
92 jobs across H.264 baseline, H.264 forced IDR, HEVC Main10 encode
and HEVC decode. The capture includes 24 encoder jobs, 28 decoder
jobs split evenly across the two NVDEC engines, and 40 VIC jobs.
All three passes match all 12 HEVC output checksums against the
native software decoder and satisfy the frame count, pixel format
and keyframe checks for all three encodes. The kernel window
contains no new media faults.

The checker requires one setup per job, one fenced status per
codec job, and a successful submit for both codec and VIC jobs.
It identifies the affected trace, engine and job if attribution
fails. Moving a valid NVENC setup from one job to another retains
the totals for that engine but fails the new check for both jobs.

The preceding `compatible/` attempt captured all 24 submitted
NVDEC jobs but missed one H.264 baseline VIC setup. VIC job 204
returned success and its captured gather had a run of zero words
over the setup method, even though the relocation was present.
The fragment is preserved. The cause of sporadic zero words in
the observer's view remains unresolved. The decimal dimension
parser keeps the rebuilt observer loadable with the pinned
container's glibc and still passes all six submit-blocked H.264
geometry checks, including the cropped source and padding samples.


### Per-slice HEVC reference lists

The archived `hevc-reference-lists-20261206/` fixtures start from
24 x265 pictures with explicit short-term sets and add list
modification to P-slice L0 and both B-slice lists. They preserve the
coded slice payload and recompute header alignment. Software frame
hashes change as expected. The previous driver decodes two pictures
before rejecting the first modified picture at EndPicture.

The staged candidate matches native FFmpeg on all 96 pictures across
four streams, with 24 NVDEC jobs and 24 VIC readbacks per stream.
The second pair has two independent slices per picture. Its first
slice can change the list while its second keeps the default order.
Per-slice header traces show 22 L0 and 15 L1 modifications in that
stream and the corresponding default flags in the second slices.
All 22 host tests passed and no new media faults were recorded.
[HEVC list construction](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.265-202601-I%21%21PDF-E&lang=e&type=items#page=143) · [NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h)

### SPS-selected and predicted inline HEVC reference sets

`hevc-sps-reference-sets-20261206/` contains the two official RPLM
fixtures, their header traces and the staged-driver results.
Both streams carry 11 SPS short-term sets. RPLM_A uses SPS
selectors in 287 slices and predicted inline syntax in three.
RPLM_B uses SPS selectors in 861 slices and predicted inline
syntax in nine. The separate vendor RPLM_A capture matches the
first 40 native frame hashes. Its observed SPS-selected hardware
setup uses 13 skipped bits, comprising eight POC bits, the SPS
selection flag, and the four-bit set index.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/) · [NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h)

All 600 VA pictures match native software frame hashes and
timestamps in display order, with 300 NVDEC jobs and 300 VIC
readbacks per stream. The native decoder's checksum verification
reports no errors. The 32 native 4:4:4 single-set and 144 weighted
prediction regression pictures match their software or validated
direct-decode references. All 22 host tests pass, including the
new SPS-selector and predicted-inline boundary checks. The live
acceptance logs record no new media faults.


### HEVC long-term reference pictures

`hevc-long-term-reference-20261206/` retains the official
LTRPSPS_A and RPS_E bitstreams, headers and decoder traces.
NVIDIA's R36 decoder emitted 500 and 300 frames, respectively.
The vendor traces show nonzero long-term masks on 355 and 245
pictures and as many as 15 retained long-term slots in RPS_E.
The initial lists put active long-term references after
short-term entries, while inactive long-term slots remain in
the mask.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/) · [NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h)

All 800 VA output pictures match native FFmpeg in pixel hashes
and timestamps and match the vendor pixel hashes. Each picture
recorded one NVDEC job and one VIC readback. The 600 pictures
in the short-term RPLM regression also match software. All
22 host tests pass, including the long-term POC wrap test.
The recorded kernel windows contain no new media faults.

That staged driver covered slice-defined long-term references and at
most one selected SPS long-term entry per picture. The later
[ordering gate](#hevc-sps-long-term-ordering-through-va-api) covers
multiple SPS-selected entries.


### HEVC deblocking and PCM conformance

`hevc-deblock-20261206/` retains the official Sony and revised
VIXS streams, the synthetic Main10 input, the NVIDIA captures,
and the staged-driver runs. In the 30 DBLK_A vendor setup
records, signed beta and tC bytes span −12 to +12 in steps of two.
DBLK_C programs the PPS override flag and alternates the
slice filter enable state. DBLK_B enables the slice chroma QP
syntax bit in all 30 vendor setups. The DBLK_D vendor trace
records PCM enabled with eight-bit samples and blocks from 8×8
through 32×32. That short vendor run provided setup evidence and
returned zero display frames.
[H.265.1 deblocking tests](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.265.1-201810-I%21%21PDF-E&lang=f&type=items#page=18)

The staged decoder matches native software on all 146 frames
across the three Sony streams, four revised VIXS streams and the
Main10 test. The 90 Sony frames also match the separate NVIDIA
reference hashes. All 600 short-term reference regression frames
match native software. All 22 host tests pass, and the recorded
kernel windows contain no new media faults. The official 176×144 Main10 fixture was below the minimum for this
initial qualification. It now passes the [small-picture gate](#hevc-small-coded-picture-boundary).
The signed-offset Main10 control at 320×256 programs beta +6 and
tC −8 in the captured setup.


### HEVC small coded picture boundary

`hevc-small-geometry-20261206/` contains the vendor captures,
fixture hashes and staged-driver results. The R36 vendor path
delivers all 12 frames at 136×104. It rejects 128×144 and
176×96 at sequence initialization with an invalid-resolution error
and zero engine jobs. The probes test the width and height
independently on the driver's eight-pixel coded grid. NVIDIA's
public Video Codec SDK table lists 144×144 for its documented
platforms. The lower, asymmetric bound here comes from
Xavier tests.
[NVIDIA NVDEC capabilities](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#video-decoder-capabilities)

The staged module exposes and accepts 136×104 for each of the five
HEVC VLD profiles. At the new bound, all 60 hardware frames match
native software, as do 12 cropped 134×102 Main10 frames and the
eight official 176×144 Main10 deblocking frames. Each frame records
one NVDEC and one VIC job. Both below-bound probes fall back to
software and match all 24 software frames with zero attempted engine
jobs. The official Main10 frames also match the vendor P010
hashes. The host suite passes all 22 tests and the installed-driver
gate still passes all 29 capability pairs and the exact high-end
Main12 readback.


### HEVC scaling-list conformance

`hevc-scaling-lists-20261206/` contains the official SLIST_A
input, vendor capture, synthetic matrices, and staged-driver
results. The first capture comparison showed that all four VA
matrix sizes require transposition. The next ten submitted
scaling-table payloads match the vendor byte order and values,
apart from two inferred DC locations where VA supplies 16 and
the vendor table contains zero. The first 12 output pictures
match NVIDIA's output exactly.
[FFmpeg conformance fixtures](https://fate-suite.ffmpeg.org/hevc-conformance/)

The staged module matches native FFmpeg on all 149 test pictures.
These include 65 SLIST_A pictures with SPS and PPS matrices,
48 Main10 pictures switching among custom, disabled, default
and custom lists, and 36 custom-list Main12 and Main 4:4:4
pictures. In the 48-picture trace the SPS enable bit follows
the four GOPs exactly. FFmpeg reinitializes its VA decoder at
the SPS changes. The small-picture regression matches all 80
hardware frames and both guarded software fallbacks. All 22
host tests pass and the kernel windows contain no media faults.

QMATRIX_A also uses Range Extensions transform-skip rotation
and residual DPCM. It now passes the
[Range Extensions conformance gate](#hevc-range-extensions-conformance).


### HEVC Range Extensions conformance

`hevc-range-extensions-20261206/` records the R36 NVIDIA
capture and the direct VA decode of QMATRIX_A. All 20 vendor
and direct setup pairs contain `0x19b` at `0xdc` and
`0x15` at `0xe0`. These encode transform-skip rotation
and context, both residual DPCM modes, high-precision
offsets, persistent Rice adaptation, a 32×32 transform-skip
limit and cross-component prediction.
[Tegra NVDEC Range Extensions setup layout](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328553.html)

All 20 native 4:4:4 output pictures match software pixels and
timing. Each picture has one NVDEC submit and one VIC
readback. All 149 scaling-list regression frames and 22
host tests pass. The live test windows record no media
faults. NVIDIA's capture provides the setup reference, and
native FFmpeg provides the full-chroma pixel reference.


### Direct Main 4:4:4 12 reconstruction on Xavier

`hevc-main44412-20261207/` retains the two vendor attempts, the
independent probe and the native planar reference images.
On the existing 320×240 Main 4:4:4 12 stream, both the pinned
R36 MMAPI path and NVIDIA's GStreamer decoder return zero frames
without submitting a decode job. GStreamer accepts the HEVC input
caps and reports an unsupported pixel format at capture setup.
Native FFmpeg decodes all 12 pictures.
[Xavier NX hardware datasheet, table 2-7](https://openzeka.com/en/wp-content/uploads/2025/02/Jetson-Xavier-NX-Series-Data-Sheet_DS10184001v1.8.pdf#page=16)

The isolated `xavier-main44412-probe` branch at `3934e1f`
bypasses the vendor capture setup and writes the fenced NVDEC
surface. Generate the paired 320×256 IDRs with
`tools/generate-hevc-raw444-fixtures` and run
`tools/check-nvdec-hevc-raw444` with the branch's
`tegra-nvdec-hevc-idr` executable. Guarded setup captures verify
the coded depth, both pitches and all 17 luma/chroma bindings.
The live 10-bit control and 12-bit candidate each submit exactly
one NVDEC job, with no VIC operations or kernel media faults.
Independent XBAR detiling matches all 245,760 visible samples
per picture at native precision. The 12-bit fixture exercises
the low two bits in each plane.

This establishes native hardware reconstruction for a 12-bit
4:4:4 IDR. The later [Y412 gate](#va-api-hevc-main-444-12-through-y412)
qualifies the VA surface format, readback and inter-picture decode.


### VA-API HEVC Main 4:4:4 12 through Y412

`hevc-main44412-va-20261207/` records the staged module,
native software comparisons and capability audit. All 38
hardware-decoded frames match Y412/XV36 software output and
presentation order. These cover I/P/B at 320×240 and at the
136×104 coded minimum, the two official PERSIST_RPARAM_A
pictures, and a 1920×1080 crop from 1920×1088 coding. Each
picture records one NVDEC submit and no VIC job. An independent
Y412 upload/download round trip preserves every packed byte.
[FFmpeg Y412 mapping](https://github.com/FFmpeg/FFmpeg/blob/master/libavutil/hwcontext_vaapi.c)

The 1080p fixture took 18.66 seconds for 12 frames with the
initial uncached mappings and 1.04 seconds with cacheable
reconstruction. The NvMap trace confirms 12 successful
cacheable IOVMM allocations. The final module passes all
30 capability pairs, the 149-frame scaling-list regression,
the 12-frame Main12 readback, and all 22 host tests. The
profile exposes VLD only. Video processing remains outside this acceptance. The later
[Y412 PRIME2 gate](#y412-prime2-export-and-lifetime)
qualifies read-only export.


### Y412 PRIME2 export and lifetime

`y412-prime-20261207/` records the packed DMA-BUF gate. All 24
exported frames match software at 136×104 and at the visible
1920×1080 crop of a 1920×1088 VA surface. The test reads the
visible rows using the exported pitch and retains a separate
FD for the full buffer. That buffer has the same full-surface
digest after destruction of the exporting VA surface. Both
streams validate composed and separate-layer requests and
reject a write-only export request. The export and ordinary
Y412 download require no VIC jobs.
[Linux DRM Y412 layout](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)

A software-decoded Y412 image upload and subsequent DMA-BUF
export match all 12 software frames with zero engine jobs.
A decoded NV12 control matches the existing PRIME2 output on
12 frames. All 22 host tests pass and the recorded test
windows contain no media faults.


### Y412 PRIME2 import and aliasing

`y412-import-20261207/` records decoder and image writes into
linear external Y412 storage. The fixture sets a 4096-byte
offset and 64 bytes of padding per row. All 24 hardware-decoded
frames match native software at 136×104 and at the visible
1920×1080 crop of a 1920×1088 VA surface. The offset guard and
row padding retain their sentinel bytes. Read-only and writable
re-export return the original DMA-BUF identity and layout,
and a retained descriptor still reads after VA surface destruction.

The import gate rejects undersized pitches, out-of-bounds
offsets, unsupported modifiers and invalid object indices.
CPU image upload into imported storage matches all 12 packed
frames with zero engine jobs. The original independent snapshot
export, all 30 advertised capability pairs, P012 readback
and all 22 host tests pass. The live decode windows record no
media faults.


### P412 video processing through VIC

`vic-p412-20261207/` holds the NVIDIA NvBufSurface reference
and the direct VA results. NVIDIA submits P412 as VIC4.2
format 93 and programs NV12 output as format 68 and P012 output
as format 99. The direct guarded setup selects the same formats.
Both full output buffers match NVIDIA, including P012 reference
markers Y=1537, Cb=771 and Cr=2821.
[NVIDIA NvBufSurface formats](https://docs.nvidia.com/jetson/archives/r35.4.1/ApiReference/group__ds__aaa.html)

For each target, all 12 scaled pictures match across tiled
NVDEC output, private uploads and imported Y412 backing.
The tested decode paths record 12 NVDEC jobs, and each path
records 12 VIC jobs. The 8- and 10-bit 4:4:4 conversion gate
also matches NVIDIA. All 22 host tests pass, and the live test
windows contain no new media faults.

Six large raw outputs from the completed 4K HEVC rate-control
run were moved to Bunnybox after SHA-256 verification at both
ends. The local run retains its traces and bitstreams and
records the restore command in `native/ARCHIVED-RAW.txt`.


### Go-VOD Main 4:4:4 12 playback

`go-vod-44412-20261207/` records a pinned daemon and FFmpeg
running against the staged P412 VIC driver over loopback.
Go-VOD selected hardware decode and encode for an x265
1280×720 Main 4:4:4 12 stream with 336 pictures and stereo AAC.
All five HLS seeks returned the expected 48 pictures. The
complete 854×480 progressive MP4 preserved the initial AVC
SPS/PPS, decoded all 336 pictures and carried stereo AAC.
The progressive trace records 336 NVDEC, 672 VIC and 336
NVENC jobs. Its first media arrives at 2.96 seconds and the
response completes at 6.58 seconds in this run.

Two concurrent progressive responses each pass the same
checks with identical per-engine job counts. Hardware
submissions overlap for 5.71 seconds. All decoded frame hashes
and timestamps match the single-client response. The recorded
kernel windows contain no new media faults.


### HEVC 4:4:4 4K decode and readback

`hevc-uhd-444-20261207/` records all three full-chroma
profiles at 3840×2176 coded. Guarded jobs program 3840 luma
and 7680 chroma samples per row and bind all 17 pairs of
planes within their allocated object. All 48 live pictures
match software in display order, including I/P/B pictures and
the 2160-line crop at each depth. Native P412 and uploaded
Y412 sources give identical results when VIC scales the cropped
4K fixture to 1920×1080 P012.
[Xavier NX hardware datasheet, decoder table](https://openzeka.com/en/wp-content/uploads/2025/02/Jetson-Xavier-NX-Series-Data-Sheet_DS10184001v1.8.pdf#page=16)

The staged module exposes 3840×2176 for all three 4:4:4
decode pairs. Its guarded bounds test rejects larger contexts.
All 30 capability pairs, the Main12 4:2:0 readback and all
22 host tests pass. The live test windows record no new
media faults.

### HEVC Main12 4:2:0 decode through 8K

The Xavier NX datasheet lists Main12 4:2:0 at 4320p and gives
full-chroma Main 4:4:4 12 a separate 2160p limit.
[Xavier NX hardware datasheet, decoder table](https://openzeka.com/en/wp-content/uploads/2025/02/Jetson-Xavier-NX-Series-Data-Sheet_DS10184001v1.8.pdf#page=16)

`hevc-main12-8k-20261207/qualified/` records six exact P012
pictures each at 3840×2160, 7680×4352 and the 7680×4320
conformance crop. Each clip passes a guarded setup check and
then completes six NVDEC and six VIC jobs. The two 8K guards
program a 2,866,931-byte first access unit, above the previous
software limit. The new host limit is 16 MiB less one padding
page. The test establishes the measured stream size and does
not measure the firmware's maximum accepted access unit.

`transitions/` records 18 matching I/P/B pictures across three
VA contexts in a single 4K to 8K to 4K stream. The 8K runs
record one failed 141,529,088-byte DRM allocation for NVDEC
filter scratch per process. The page-backed NvMap fallback
allowed those runs to finish with exact output. The test
windows contain no new media engine faults.

`installed/` records all 30 advertised profile and entrypoint
pairs, Main12 bounds and 12 exact 1080p P012 pictures. All 22
host tests pass for the staged driver.

The 8-bit Main and 10-bit Main10 transition regressions also pass
18 exact pictures per depth with the same staged driver.

### VP9 8K decode qualification baseline

`tools/generate-vp9-geometry-fixtures DIRECTORY --8k` adds 7680×4320
fixtures for Profile 0 and both Profile 2 depths. The input
manifest and guarded baseline runs are under
`vp9-decode-8k-20261207/`. All three fixtures were hash-checked
after copying from the build host. FFprobe confirms the intended
profile, geometry and bit depth in each file. The installed
4K-limited VA driver rejects all three during hardware setup
with no engine submissions.
[Xavier NX hardware datasheet, decoder table](https://openzeka.com/en/wp-content/uploads/2025/02/Jetson-Xavier-NX-Series-Data-Sheet_DS10184001v1.8.pdf#page=16)

The vendor trace shows 7680×4320 coded dimensions and 7680-sample
luma and chroma pitches, sixteen tile columns, and the expected
BSD and above-filter offsets at all three depths. The vendor
wrapper returns no visible frames despite completed NVDEC jobs.
At 8 and 12 bits it reports frame-buffer allocation failure.
The blocked candidate matches the vendor geometry, stream length,
tile extents and plane offsets for each first picture. Its plane
mappings cover the full padded reconstruction.

`qualified/` records six exact visible frame hashes and timestamps
for each depth against software. Each run completes six NVDEC and
six VIC jobs. The initial contiguous DRM surface allocation fails
and the page-backed fallback recovers in each run. No engine
faults are recorded. The installed driver passes all 30 capability
pairs including the 320×240 to 7680×4320 VP9 decode bounds and the
unchanged VP9 encoder rate mask. All 22 host tests pass.

The separate high-detail clip in `detail/` begins with a
6,159,786-byte packet. The original 8K candidate rejects it at
VA slice buffer creation with no engine jobs. The larger software
budget admits the frame at both the VA and decoder layers.
`detail-qualified/` records all six exact frames and six jobs per
engine. A replay of the fixture generator produced the same SHA-256.
The 16 MiB allocation budget includes the 4 KiB read padding.

The final module repeats the three 8K cases in `final-qualified/`
and the three 4K depth regressions in `regression-4k/`. Each
matches six software frame hashes and timestamps. All 22 host
tests and the installed-driver bounds and P012 readback checks pass.

### 4K HEVC 4:4:4 encode

`hevc444-2160-20261207/` records three NVIDIA SDK pictures per
depth with complete NVENC status and software decode. At coded
3840×2176, source, reference and reconstruction pitch fields are
3840 luma and 7680 chroma samples. The trace verifier confirms the
6,312,960-byte history and 25,067,520-byte bitstream bounds.
[Jetson Xavier NX encoder table](https://openzeka.com/en/wp-content/uploads/2025/02/Jetson-Xavier-NX-Series-Data-Sheet_DS10184001v1.8.pdf#page=16)

The VA round-trip matrix at 3840×2160 and 24 fps passes CQP, CBR
and VBR at both depths. All 48 pictures, including 24 B pictures,
match software frame hashes in display order. The six streams
signal Level 5, coded 3840×2176, and a sixteen-line conformance
crop. Each run confirms the chosen firmware rate mode and the
NVENC, NVDEC and VIC job counts. The page-backed allocation path
recovers when contiguous DRM allocations fail. The kernel
windows show no media engine faults.

The staged driver passes all 30 profile and entrypoint checks,
including the new 3840×2176 limits at both 4:4:4 encode depths,
and all 22 host tests.
The six 1080p regression cases also reproduce all 48 software
frame hashes and the expected rate modes and job counts.

### NvMap heap selection and native GEM fallback

The Xavier kernel sets `CONFIG_CMA_SIZE_MBYTES=256` and reserves one
256 MiB CMA region at boot. `CmaFree` reports pages immediately free
in the region. A large contiguous allocation also depends on their
placement and whether the other pages in the range can be migrated.
The 8K HEVC filter workspace alone can request 141,529,088 bytes
in one object. The engine can address a page-backed allocation
through the IOMMU.
[Linux CMA implementation](https://github.com/torvalds/linux/blob/master/kernel/dma/contiguous.c)

`va-allocation-latency-20261207/vendor-allocation/` records successful
NvMap allocation calls from NVIDIA's MMAPI workloads on Fedora. HEVC
decode requested IOVMM for 181 calls and the generic carveout for 18.
Baseline H.264 encode requested IOVMM for 62 calls and the generic
carveout for 10. Main10 encode used those masks for 57 and 10 calls,
respectively. The requested heap is observable at the ioctl boundary.
The earlier V4L2 and syscall traces show encoder MMAP queues with
DMA-Buf exports, decoder USERPTR input and DMA-Buf capture, and
NvMap allocation and export on both paths. Here the NVIDIA userspace
plugin imports the buffers into Tegra DRM and submits through Host1x.
[Linux V4L2 DMA-Buf importing](https://docs.kernel.org/userspace-api/media/v4l/dmabuf.html)
[NvMap UAPI heap constants](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328552.html)

The generic requests all select cacheable mappings. Their tags
identify the video encoder, video decoder, and video conversion
components. The trace alone does not identify each buffer's role.
The live `nvmap-source/live-heap-query.txt` probe reports no
registered carveout heaps. Both a generic request and an explicit
IOVMM request return IOVMM backing with the contiguous flag clear.
The packaged NVIDIA OOT source explains the result. When no generic
carveout exists, the kernel routes generic requests to IOVMM page
allocation. The trace counts therefore describe userspace's
requested heap masks, while the live probe establishes how this
Xavier kernel resolves both requests.
[NVIDIA NvBufSurface allocation tags](https://docs.nvidia.com/jetson/archives/r35.1/ApiReference/group__ds__aaa.html)

The alternating startup tests compare fresh processes and exact
first-frame hashes. Trying NvMap first from 8 MiB up eliminated
the failed GEM allocation in each of the three trials per workload
where the original driver hit ENOMEM. Median 8K VP9 cold decode and
readback went from 3.76 s to 2.48 s. The 4K HEVC 4:4:4 median went
from 2.90 s to 2.10 s. The 8K HEVC median was 2.68 s and 2.74 s.

Trying NvMap first for every size eliminates the threshold and
reuses GEM when NvMap cannot allocate or import. Relative to the
8 MiB candidate, median first-frame times were 0.21 s and 0.22 s
for small AVC, 1.79 s and 1.85 s for tiny JPEG, and 2.38 s and
2.32 s for 8K VP9. Each pair emits the same frame hash. These are
wall times that include FFmpeg startup, hardware processing, and
readback. The ioctl timings and memory snapshots are stored next
to each run.

Four alternating pairs of two concurrent 336-frame AVC transcodes
produced identical software-decoded frames across both policies.
Median aggregate throughput was 234.5 fps with the original
allocation order and 251.1 fps with NvMap first. The runs used
ordinary 720p inputs with VA-API decode, 854×480 scaling and AVC
encoding. The page-backed candidate also passes the complete
8K VP9 and HEVC Main12 checks and the 4K HEVC 4:4:4 encode matrix.
The final build preserves the original GEM error on fallback
failure and passes 22 host tests and all 30 installed capability
checks.

### 8K VA-API scaling and Go-VOD playback

`vpp-8k-20261207/baseline.log` records the former VPP rejection
at `vaRenderPicture` for 8K Main12 scaled to 854×480. The source
now uses the format's storage bounds while the target uses the
4096×4096 VPP bounds.

`qualified/` records 30 exact VIC results from HEVC Main, Main10,
Main12 and VP9 Profile 2. The six-frame comparisons cover NV12,
P010 and P012 output through both tiled decode and software
decode with a linear upload. The direct jobs use one VIC
submission per decoded frame. At the Main12 coded extent of
7680×4352, the scaler samples only the visible 7680×4320
rectangle. A complete 854×480 H.264 transcode decodes back to six
frames and uses six NVDEC, twelve VIC and six NVENC submissions.

`govod-fixture/` repeats the six-picture 8K Main10 fixture from
`hevc-decode-8k-20261206T124547Z/fixtures/` 56 times with
0.25-second durations in a concat playlist. FFmpeg copies the
video into a 14-second fast-start MP4 and encodes a 440 Hz tone as
48 kHz stereo AAC. Each two-second interval has 48 pictures.

The `govod/` loopback uses hardware decode, scaling and encode.
Five HLS requests include forward, backward and EOF seeks and each
returns 48 decodable pictures with stereo AAC. Progressive playback
delivers all 336 pictures and stereo AAC, with 336 NVDEC, 672 VIC
and 336 NVENC jobs. The first media arrives at 9.31 seconds and the
response completes at 20.51 seconds in the traced run. Initial AVC
SPS/PPS match the first video sample. No media faults appear in the
recorded kernel window.

The installed module passes all 30 capability checks, the small
NV12 scale and round-trip regression, and all 22 host tests.
FFmpeg rejects a 5000×1080 VPP output under the submit guard,
before any engine work.

### Progressive MP4 fragment latency with 8K input

`vpp-8k-20261207/progressive-startup/` uses the same 14-second 8K
Main10 fixture, Go-VOD binary, FFmpeg build and VA module in three
isolated progressive requests. The stock encoder puts keyframes
120 pictures apart, or five seconds at the input frame rate. With
keyframe fragmentation, the first media cannot flush until the
following keyframe.
[FFmpeg MP4 fragmentation rules](https://ffmpeg.org/ffmpeg-formats.html#Fragmentation)

| Progressive test | First media | Response complete | Media fragments | Independently decoded first-fragment frames |
| --- | ---: | ---: | ---: | ---: |
| Default | 9.749 s | 20.408 s | 3 | 120 |
| One-second muxer limit | 4.049 s | 19.807 s | 15 | 25 |
| 48-frame GOP | 5.131 s | 18.864 s | 7 | 48 |

The one-second limit preserves every AVC packet hash, timestamp,
and keyframe flag. Three of its 14 fragments containing video start
at a keyframe. The 48-frame GOP starts all seven fragments with a
keyframe and adds 32,788 bytes to the complete response. Each initial
fragment decodes to the same prefix as the full response. Every
variant returns all 336 video frames and stereo AAC, with 336 NVDEC,
672 VIC and 336 NVENC jobs. The test harness applies the two overrides
only to progressive MP4 renditions.

A repeat of the one-second limit on the final harness produces
the same AVC packet hashes and timestamps and first media at 4.137 s.

### 4K lossless AVC High 4:4:4 encode

`avc444-lossless-4k-20261207/` records three 3840×2160 lossless
pictures from the NVIDIA SDK. The native software decode matches
the NV24 input byte for byte. The vendor trace has 3840-sample luma
and 7680-sample chroma pitches, with a 24,883,200-byte bitstream
capacity. These match the driver's geometry and capacity formulas.
[NVIDIA Xavier lossless AVC example](https://forums.developer.nvidia.com/t/lossless-h264-hevc/191399)

Both the direct encoder and the public VA-API client produce three
exact lossless I/P pictures at 3840×2160 and 3838×2158. The
reconstructions remain readable after VA context teardown and match
the independently decoded frames and original pixels. The SPS
signals the coded extent, Level 5.1 and the conformance crop.
The PPS uses CAVLC and the verified slice quantizer is zero. All
runs have one NVENC and two VIC jobs per frame and no media engine
faults. Raw 4K inputs and reconstructions are retained with lossless
compression.

The 320×240 and 854×480 VA regressions each reproduce eight
original frames. All 30 installed capability checks, including the
High 4:4:4 Predictive 4K extent and CQP-only mode, and all 22 host
tests pass.

### Source-only CMake build for VP9 rate control

`vp9-rtc-install-20261207/` records clean Ninja host and GNU Make
ARM64 builds from libvpx v1.17.0 at
`6df3ec34557879fff673706f4a1d9fbd0f3a6f0e`.
Setting only `TEGRA_VPX_SOURCE_DIR` builds both PIC archives in
the CMake build tree. The ARM64 build uses a read-only source mount
and stages the driver and libvpx notices with the Runtime component.
The host build passes all 22 tests. The CQP-only control passes all
22 tests, and the separate prebuilt-archive configuration links.
[CMake external build support](https://cmake.org/cmake/help/latest/module/ExternalProject.html)
[libvpx real-time VP9 controller](https://github.com/webmproject/libvpx/blob/v1.17.0/vp9/ratectrl_rtc.cc)

The installed module exports one libva initialization symbol and
keeps the statically linked RTC symbols local. All 30 installed
capability pairs and the 12-picture Main12 readback pass, with the
VP9 rate mask exposing CQP, CBR and VBR. The stock FFmpeg process
uses its system shared libvpx while loading the staged module.
The CBR and VBR gates decode 480 frames each at 320×240 and
240 frames each at 3840×2160. The measured 4K rates are
12,610,121 bit/s against 12,000,000 for CBR and 5,298,632 bit/s
against 6,000,000 for VBR, within the 15% acceptance tolerance.
Programmed and signalled quantizers and loop filter settings match.

### Deferred allocation for driver-owned block-linear surfaces

`prime-lazy-native-20261207/` compares the same guarded 4K
Main10 decode invocation with both drivers. Each reaches a
Tegra submit ioctl denied by the guard. The original path makes
13 NvMap allocation calls. Deferring native surface backing
reduces that to 10. A matching decode surface can publish the
decoder's existing backing on completion.

The allocated-surface tests check blank download, initial
export, VPP using untouched surfaces, and upload for NV12,
P010 and P012. They verify that the exported blank snapshot
survives upload and VA teardown. The imported block-linear
tests still match exactly at all three depths.

The 12-frame AVC tests retain seven DMA-BUFs through five VA
surface reuses in each modifier mode. The identical layout
requires zero VIC jobs, and the mismatched layout uses 24 VIC
jobs. Both match native software pixels. At 7680×4352 Main12,
six native P012 exports match software SHA-256 with six NVDEC
jobs and zero VIC jobs. The clip does not reuse VA surface IDs,
and the six retained descriptors still match after teardown.
No new kernel messages appear in the 8K live test window.

The ordinary linear PRIME2 path also matches 12 AVC NV12 and 12
HEVC P012 software frames. All 30 installed capability checks
and all 22 host tests pass.

### Concurrent 8K progressive Go-VOD transcodes

`govod-dual-8k-20261207/` runs two cold progressive clients against
one Go-VOD daemon and the 14-second 8K Main10 source. With the
default five-second keyframe fragment, both clients returned HTTP
500 before receiving media. The traced workers completed 120 and
116 NVENC jobs before stopping, with no media engine fault in the
kernel log. The fallback implementation reserves up to 12 seconds
of the overall 30-second startup deadline for another attempt, so
the first hardware path can time out before closing its first
fragment. Minimum host available memory was 1,061 MiB and the
sampled interval included 877 MiB of swap-outs.

The one-second muxer override delivered first media at 5.644 s
and 6.009 s, completed both responses, and overlapped hardware work
for 21.44 s. Both produced 336 matching video frames with stereo
AAC. Host available memory started at 4,126 MiB, reached 1,050 MiB,
and the interval included 530 MiB of swap-outs.

A separate Go-VOD worktree on bunnybox,
`danhansen/progressive-fragment-duration`, records two fixes.
`3586220` applies the one-second cap to progressive transcodes in
the application. `21a1abe` gives the frame probe 20 seconds for
sources with an axis above 4096 pixels instead of 12 seconds.
The latter follows a source-built attempt that exhausted its
per-mode probe deadlines before launching any progressive worker.
The overall progressive startup budget is still 30 seconds.
All Go package tests pass.

The committed build applying both fixes completed two cold 8K
requests with first media at 7.293 s and 7.618 s. Its frame hashes
and timestamps match the separately validated muxer-override run.
The traces show 24.46 seconds of overlapping hardware submissions
and 336 NVDEC, 672 VIC and 336 NVENC jobs per stream. The kernel
window contains no media engine faults. Host available memory
started at 4,652 MiB, reached 1,046 MiB and the interval included
349 MiB of swap-outs. These are host-wide observations from runs
with different initial memory states.

The same binary passes the 720p-source regression. All five
480p HLS seeks return 48 frames each with stereo AAC. Progressive
MP4 returns all 336 frames with first media at 1.152 s. The worker
arguments confirm the cap is applied to progressive MP4.

### FFmpeg working set for an 8K transcode

`va-working-set-8k-20261207/measure/` compares the same 336-frame
8K Main10 to 480p AVC transcode with automatic versus one input
decoder thread. The samples read anonymous RSS from the FFmpeg
process and deduplicate its NvMap DMA-BUFs by inode. The two
columns are reported separately.

| Input decode | Peak live NvMap backing | Peak anonymous RSS | Full-size surfaces at the NvMap peak |
| --- | ---: | ---: | ---: |
| Automatic threads | 1,329.3 MiB | 515.3 MiB | 12 |
| One thread | 851.1 MiB | 148.6 MiB | 7 |

The difference in NvMap is five 100,270,080-byte surfaces. The
filter and motion workspaces are the same size in both results.
All 336 encoded packet hashes and timestamps match.

Go-VOD commit `c31ecbd` on
`danhansen/progressive-fragment-duration` sets the input decoder
thread count to one for VA-API sources with an axis above 4096
pixels. Both cold 8K workers apply the limit before the input
argument. All Go package tests pass. The board run produces
the same decoded frames and timestamps as the preceding dual
test, with first media at 4.899 s and 4.879 s. Hardware work
overlaps for 23.57 s across both complete 336-frame renditions
and stereo AAC tracks.

Minimum available host memory is 1,907 MiB and gross swap-outs
are 15.9 MiB for this run. The preceding run with automatic
decode threads reached 1,046 MiB and recorded 349 MiB of gross
swap-outs. These device-wide measurements include concurrent
services and different starting memory states. The per-process
measurement isolates the reduced video and anonymous working sets.

### Combined VP8 and VP9 RTC ARM64 module

`combined-codec-build-20261207/` stages one ARM64 module built from
driver revision `cbaadc0` with `TEGRA_EXPERIMENTAL_VP8=ON` and
`TEGRA_VPX_SOURCE_DIR` pointing to the pinned libvpx v1.17.0 source.
The installed checks report 31 capability pairs, one public driver
symbol, a VP9 rate mask of 0x16, and twelve exact Main12 readbacks.
The standard build control reports 30 pairs and rate mask 0x10.

The paired FFmpeg 9.0.2 client with the VP8 resize patch matches all
36 software frames and timestamps through both dimension changes.
Go-VOD returns 336 video frames with stereo AAC, with 336 NVDEC,
672 VIC and 336 NVENC jobs. The software input decode control
has zero NVDEC jobs and matches all decoded output hashes and
timestamps. Both requests serve a valid initial AVC configuration.

Stock FFmpeg passes 4K30 VP9 CBR and VBR on that same staged module.
Each stream yields 240 software-decoded pictures. CBR averages
12.61 Mbit/s against 12 Mbit/s and VBR averages 5.30 Mbit/s against
6 Mbit/s. Stream and firmware quantizers and filter values agree.
The recorded media engine windows have no faults.

The run directory also holds checksum manifests for older synthetic
playback media and RTC traces archived at
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-archive-20261207/combined-codec/`.
The corresponding remote checksum checks succeeded before local
duplicates were removed.

### Adversarial ownership review and encode publication

The GPT-6.2 Astra medium review at driver revision `6817641`
identified six correctness issues in publication, object ownership
and CPU handoff. The first correction validates coded capacity
before projecting any imported reconstruction or publishing the
new surface state. An undersized coded destination reports the
same insufficient-capacity result on both objects and requires
a fresh IDR for the encode session.

`encode-publication-20261207/` records the new host regression
failing on the original worker and all 22 host tests passing with
the fix. The fake transport verifies no projection job for the
rejected output, consistent error reporting, no coded payload,
and recovery with a fresh IDR. On Xavier, the normal Go-VOD AVC
run decodes all 336 frames and stereo AAC. Both HEVC 4:4:4 depths
pass the six 1080p CQP, CBR and VBR round trips. The ordinary
progressive worker trace balances ten channel opens and closes
and all 3,936 map and unmap calls before exit.

The remaining review items are shared GEM handle ownership for
multiple displays over duplicated descriptors, exactly-once
PRIME handle retirement, persistence of backing failure state
across re-import, checking CPU cache handoff before submission,
and clearing active VPP state on validation failure. The normal
teardown trace verifies DRM channel operations. Direct inspection
of retained kernel DMA-BUFs requires privileged accounting.

### Shared DRM-file GEM ownership

The backing registry now follows the DRM open file description
for VA displays. Importing from duplicated descriptors shares
one owner and one backing reservation. Re-import waits for
the retiring owner to close its handle and remove its entry.
[Linux DRM GEM handle ownership](https://www.kernel.org/doc/html/v6.10/gpu/drm-uapi.html#drm-ioctl-gem-close)
[Linux open-file comparison](https://raw.githubusercontent.com/torvalds/linux/v6.10/fs/fcntl.c)

`prime-file-ownership-20261207/` verifies that the second VA
display can copy and read back the imported NV12, P010 and
P012 pixels after the first display is closed. This passes
for duplicate descriptors and separate opens. The P012 syscall
traces show seven successful PRIME imports and seven GEM closes
for the shared file, versus eight of each for separate files.
The NV12 compatibility test makes the query unavailable and
verifies both display contexts reopen the node and complete.

Stock FFmpeg's linear export path still matches all twelve AVC
NV12 and all twelve HEVC P012 reference frames. All 30 installed
capability checks and all 22 host tests pass. The remaining
review items are preserving backing failure state across
re-import, checking CPU cache handoff before submission, and
clearing active VPP state on validation failure.

### Checked DMA-BUF CPU handoff

`checked-cpu-handoff-20261207/` verifies explicit CPU-map
completion in the VIC configuration path and VA image
transfers. A failed handoff reaches the caller and marks the
backing unusable. A shared channel-range check covers poison
reported by a CPU-map destructor before hardware reuses the
mapping.

The host fake sync test checks an ordinary begin and end, an
end that returns EIO, and a separate destructor-only end.
Explicit completion issues one end and reports its error.
Both end-failure paths poison the backing, and channel range
construction rejects a poisoned mapping. All 22 host tests pass.

On Xavier, split-buffer and driver-owned tiled image operations
match their exact NV12, P010 and P012 reference pixels. The
small 12-picture Y412 import and export test matches packed
bytes and preserves the exported DMA-BUF through VA surface
teardown. The installed module passes all 30 capability checks
and the 12-picture Main12 readback.

### Discard rejected VPP pictures

`vpp-rejection-20261207/` records the original module rejecting
a new BeginPicture after the preceding render failed. The fixed
module clears the active picture on a render error. It accepts
another BeginPicture immediately, discards an earlier accepted
source when a second render fails, and declines EndPicture for
the discarded operation. A subsequent valid render on the same
context completes normally.

The Xavier trace contains six VIC jobs for the six successful
operations and no new kernel messages. The exact NV12 and P010
transfers, crop, rotation and queued dependency checks pass.
All 22 host tests and all 30 installed capability checks pass.

### DMA-BUF failure state across re-import

`prime-failure-state-20261207/` records a host-only test in which
two DRM files import the same buffer. An alias respects the
first wrapper's active CPU reservation and sees the same failure
after a mocked cache handoff error. Both wrapper GEM handles
close. Re-import using the still-open DMA-BUF fails before
either DRM file makes another PRIME import request. A distinct
DMA-BUF still imports successfully. All 22 host tests pass.

The registry relies on DMA-BUF identity. The target Linux kernel
assigns a unique inode number when it exports a DMA-BUF. Retired
failure records hold no DMA-BUF FD or GEM allocation. Capacity is
256 retired failures, after which new identities fail closed.
The ELF NODELETE flag keeps the registry through a driver reload.
The Xavier loader check retains the image across dlclose.
[Linux DMA-BUF identity implementation](https://raw.githubusercontent.com/torvalds/linux/master/drivers/dma-buf/dma-buf.c)
[GNU linker NODELETE option](https://sourceware.org/binutils/docs/ld/Options.html)

Normal NV12, P010 and P012 imports on duplicate and independent
DRM descriptions still pass the two-display test. Stock FFmpeg
exports match all twelve AVC and all twelve HEVC reference
frames. All 30 installed capability checks and the Main12 P012
readback pass. This addresses the final item from the ownership
review. Board-level retirement after an unresolved job remains
a separate acceptance requirement.

### 8K progressive client cancellation and replay

`progressive-cancel-20261207/` captures ordinary HTTP client
disconnects during valid 8K Main10 to 480p progressive playback.
The client first receives the AVC initialization and a complete
media fragment, then closes the connection while the isolated
FFmpeg worker is alive. The test waits for Go-VOD to reap the
worker before requesting playback again with the same client ID.

Three consecutive cancelled workers exit in 0.201–0.202 s each.
Each completes 26 NVENC jobs before cancellation. The 25-picture
initial fragments match the beginning of the final complete
response by pixels and timestamps. The final response returns
all 336 video frames with stereo AAC and matches the previous
uncancelled dual-stream reference. Its worker records 336 NVDEC,
672 VIC and 336 NVENC jobs. Available host memory recovers by
898–910 MiB after each worker exits, and the kernel window has
no new media errors. These observations cover application
cancellation and reaping. Direct kernel DMA-BUF accounting for
unresolved firmware work remains separate.

The combined ARM64 module rebuilt at revision `c2b6490` passes
31 installed capability checks, twelve exact Main12 P012 frames,
and all 36 VP8 resize pictures with the patched client. It also
passes the same-client 8K cancellation and complete retry with
the final harness.

The run holds verified checksum manifests for older synthetic
VP9 media and traces archived at
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-archive-20261207/progressive-cancel/`.

### Codec family checks on the hardened module

`decode-matrix-20261207/` and `encode-smoke-hardened-20261207/`
exercise the same installed ARM64 module at revision `c2b6490` with
VP8 and libvpx RTC enabled. The image and client hashes are in the
manifests. The board ran kernel `7.3.1-200.xavier2.fc45.aarch64`
and libva 2.24.1. The journal recorded no media faults in the
observed windows.

| Decode family | Result on the installed module |
|---|---|
| AVC | 12 NV12 pictures through DRM PRIME2 with exact native software pixels. |
| HEVC | 12 Main12 P012 pictures through DRM PRIME2. Six exact Main12 pictures each at 3840×2160, 7680×4352, and 7680×4320 cropped from 7680×4352. |
| VP9 | Six exact 7680×4320 pictures per depth at 8, 10 and 12 bits. |
| VP8 | 36 exact pictures across both size changes with the patched FFmpeg client. |
| MPEG-2 | 24 progressive pictures matched the vendor in display order. Twelve interlaced pictures passed the bounded software pixel comparison. |
| MPEG-4 Part 2 | Twelve Simple and twelve Advanced Simple pictures verified against software in display order. |
| VC-1 | 135 Advanced pictures across four fixtures. Hardware NV12 streamed through SHA-256 and matched existing native software output, with 135 NVDEC and 135 VIC jobs. |
| JPEG | Six still fixtures matched direct NVJPG output. Table reuse and four stock FFmpeg MJPEG pictures passed, with the MJPEG comparison within one sample value of software. |

The short encode check used stock Fedora FFmpeg 9.0.2 with a
320×240, 24 fps synthetic input and twelve pictures per case.
AVC High and HEVC Main used CQP with QP 24 and two configured
B pictures. Native decode confirmed one I, four P and seven B
pictures per stream. VP9 Profile 0 used CQP at Q index 80, CBR at 500 kbit/s,
and VBR at 500 kbit/s with a 750 kbit/s ceiling. MJPEG used
quality value 4. Each case recorded twelve engine submissions and
twelve pictures decoded in software. This short run verifies that
each encoder produces readable output on the hardened module.
The separate rate-control, geometry, and bitstream checks establish
the corresponding feature limits.

The decode evidence also contains the pre- and post-compression
hashes for the archived synthetic 3840×2160 NV12 encode input.
Use `zstd -d 3840x2160.nv12.zst` in
`nvenc-vp9-wide-reference-20261206/` when the raw input is needed.

### Worker lifetime sanitizer checks

`host-sanitizers-hardened-20261207/` contains the initial abort
and the passing reruns from the pinned native bunnybox build
image. The VP9 test sometimes checked that a retired surface's
weak pointer had expired before the worker dropped the last
job reference. A completed picture wakes waiters before that
job cleanup. The test now waits for the next submission while
keeping its original check that the prior job holds the surface
alive until completion. The driver runtime is unchanged.

Both ASan/UBSan and TSan pass the full 22-test suite and 250
additional worker-test repetitions per build. The archived
test patch, source revision, headers, and image identity record
the exact instrumented test inputs.

### Repeated concurrent transcodes on the hardened module

`hardened-transcode-soak-20261207/` records the exact command,
driver, FFmpeg, two 720p fixtures, kernel and installed firmware.
It uses the same combined module at `c2b6490` as the codec
family checks. After the isolated, concurrent and traced controls,
36 further concurrent pairs completed in 226.5 seconds. All
24,192 decoded pictures and timestamps match the two isolated
references, and all 72 workers exited successfully. The pair
throughput ranged from 121.6 to 261.4 fps with a median of 207.8
fps on the live host. The two uncompressed DRM traces were
archived as verified `drm.log.zst` files.

The traced pair confirms overlapping hardware work, with 336
NVDEC, 672 VIC and 336 NVENC jobs per worker. Both workers
balance channel, syncpoint and mapping operations. A separate
normal-exit replay matches all 336 reference frame hashes and
balances 699 NvMap handle acquisitions and releases, 699 GEM
imports and closes, and 3,708 DRM maps and unmaps.

The run encountered zero sampled free CMA and no logged
media-controller faults. The host recorded no additional
swap-outs across the baseline and soak. Available host memory
ended 606 MiB below the starting snapshot. This device-wide change
is unattributed. Kernel DMA-BUF retention accounting is still
required to distinguish live allocations from unreleased kernel
references and to qualify retirement after unresolved work.

### 4K VP9 rate control and AV1 fallback on the hardened build

`vp9-4k-hardened-20261207/` repeats the 4K30 rate-control gate
on the combined module at `c2b6490`. Each mode decodes all
240 frames in software. The gate verifies eight-picture GOPs
and matching quantizer and loop filter settings in the firmware
setup and the VP9 headers. CBR achieved 12,610,121 bit/s against
12,000,000 and VBR achieved 5,298,632 bit/s against 6,000,000.
The encoded hashes and all decoded frame hashes in both modes
match the earlier combined build.

The refreshed profile gate exercises nine unadvertised HEVC
and VP9 format fixtures. All produce twelve exact software frames
with VA-API requested and no engine submission attempted. The
AV1 hardware request returns ENOSYS without submitting. Its
explicit dav1d retry matches all twelve libaom frames.

For the application check, Go-VOD at `c31ecbd` probes the
336-picture 720p AV1 Main fixture generated by
[`make-go-vod-av1-fixture`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/make-go-vod-av1-fixture). It chooses software AV1 decode
and retains VIC scaling and H.264 hardware encoding for both
rendition types. Five HLS requests exercise late, backward,
forward and end-of-file access. Each returns 48 decodable
pictures with stereo AAC. Progressive playback returns all
336 pictures and stereo AAC. The rendition workers recorded
zero NVDEC jobs for both types, 672 VIC and 336 NVENC jobs
for progressive MP4, and 1824 VIC and 912 NVENC jobs across
HLS. The kernel windows contain no media faults.

The raw DRM traces were compressed and byte-verified. The
new 4K IVF outputs and their checksums are archived at
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-archive-20261207/vp9-4k-hardened/`.
The archive's checksum verification is recorded locally alongside
both frame digest files and the firmware setup traces.

The later host memory snapshot rose to 4,427,376 KiB available,
above the 4,222,636 KiB pre-soak sample. This resolves the
observation of a persistent device-wide drop at that later
sample. Retention of individual buffers after unresolved work
still needs kernel accounting. The installed NvMap source
derives the IOVMM heap's free-space query from the global
available-memory estimate and free CMA pages, so the query
cannot identify retained objects.

### Allocator failure and fallback cleanup

`gem-allocation-regression-20261207/` records the host tests
for the production allocation sequence using memory-backed fake
descriptors. Each failed NvMap stage reaches native GEM after
closing its allocator and any exported descriptor. Any imported
GEM handle closes before fallback if the DMA-BUF mmap fails.
The successful allocation paths also balance handle acquisitions
and closes. The cacheable readback allocation retries with
write-combined backing after an injected failure.

Three separate native GEM failures cover creation, mmap offset
lookup, and mmap itself. ENOSPC, EIO, and EINVAL reach the caller,
respectively. Both mmap failures release the already created GEM
handle. The regression uses fake transport and does not query or
submit to an engine. All 23 host tests and 100 additional worker
repetitions pass under ASan/UBSan and separately under TSan.

### Repeated 8K processing and 4K HEVC 4:4:4 readback

`hardened-8k-working-set-replay-20261207/` runs two copies of
the 336-picture 8K Main10 input consecutively within each
FFmpeg worker. The hardened module `c2b6490` produces the same
672 encoded packet hashes and timestamps with one input thread
and with automatic threading. The sampled anonymous RSS peaks
are 241 and 602 MiB, respectively.

With one input thread, the visible NvMap peak is 851 MiB in
each of the four elapsed-time quartiles and the medians range
from 755 to 757 MiB. The automatic run reaches 1,425 MiB in
the final quartile. The difference from its earlier peak is
one additional 100,270,080-byte buffer, the size of an 8K P010
surface at the coded height. These measurements count exported
NvMap descriptors visible in each process. The kernel window
has no new media faults. Host-wide swap-outs rise by about
10 MiB across both runs.

`hevc-uhd-444-hardened-20261207/` repeats the three HEVC
4:4:4 depth variants on the same installed module at
3840×2176 coded, with both full-height and 2160-line cropped
output. All 48 decoded frames match native software and the
previous qualification. The guarded setup validates coded
dimensions, pitches, and all seventeen luma and chroma
relocation pairs. The 12-bit XV36 readback passes with no VIC
submissions, and the kernel windows have no new media faults.

### Xavier kernel retirement and sampled DMA-BUF identity

`dmabuf-inode-audit-20261207/kernel-source/` identifies the
running `7.3.1-200.xavier2.fc45` source RPM and records the
retirement source hashes. The nine audited files match the
bunnybox Xavier checkout. The source package patch series
has no modifications to the audited paths.

The Tegra channel-submit handler gives Host1x a job with
references to the DRM mappings. The CDMA queue takes its own
job reference. It unpins memory and drops the queue reference
for completed or canceled jobs. The release callback then
drops the Tegra mapping references. The modern submit path
sets a 10-second watchdog and uses cancellation on timeout.
The legacy submit path separately enables syncpoint recovery.
The DRM ioctl layer copies results to userspace after the
handler returns. This ordering explains why the userspace
driver treats a submit error as potentially ambiguous and
retains the affected buffers through teardown.
[Linux Tegra submit](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/tegra/submit.c) · [Linux Host1x CDMA](https://github.com/torvalds/linux/blob/master/drivers/gpu/host1x/cdma.c)

The inventory test saves DMA-BUF inode numbers and sizes from
the live worker. Two normal 720p replay workers each produced
672 matching encoded packets. The automatic and single-thread
runs sampled 493 and 369 distinct NvMap inodes, respectively.
Fixture checks verify that the comparison reports a retained
zero-padded inode and rejects truncated, preexisting-object,
and cross-boot evidence. The board's debugfs inventory requires
privileged access and noninteractive sudo reported that a password
is required. Live kernel retirement after unresolved work remains
unverified.

### Continuous NvMap export identity

`dmabuf-export-audit-20261207/` tests the export-only observer
against a separate syscall trace on the hardened driver. For
two ordinary 720p replays, all 2,748 successful NvMap export
ioctls have distinct recorded DMA-BUF inodes and byte extents.
All 1,913 inodes seen by FD sampling also occur in the export
trace with matching sizes. The remaining 835 exports were
never present in an FD sample. The 672 encoded packet hashes
and timestamps from each worker match the earlier runs.

The independent ioctl trace balances all 2,748 NvMap and GEM
handle acquisitions and releases and all 15,692 engine maps
and unmaps. The archived syscall trace is compressed and
byte-verified. The host observer test also confirms that this
mode preserves the submit guard.

The inventory checker detects an otherwise unsampled export
when a synthetic after snapshot retains it, and rejects an
export trace with a successful return and missing identity.
The live test window has no media faults. The observed IDs
are available for matching against a privileged kernel
snapshot. Retirement after unresolved work is still open.


`dmabuf-retirement-crosscheck-20261207/` replays the archived
trace against the revised checker. All 2,748 successful export
calls agree by thread and descriptor. With synthetic kernel
inventories the checker distinguishes zero retained objects from
one retained short-lived export. Removing an observer event,
changing its descriptor, ending an ioctl trace mid-export, or
using an export with unreadable identity fails the evidence check.
A complete split/resumed export is accepted. The documented
command also stops when the traced workload fails. This validates
the checker using saved traces and synthetic inventories. Live
kernel retirement after unresolved work still requires a kernel
snapshot.

### Same-client recovery after a failed origin response

`hardened-origin-recovery-20261207/` tests Go-VOD at
`c31ecbd` with the installed hardened Tegra module at `c2b6490`.
The range-capable loopback origin lets metadata and frame probes
read the intact 720p AVC/AAC fixture. Actual rendition requests
stop at the first media-data box. The truncation case closes the
connection. The stall case holds it open.

Both cases return empty HTTP 408 responses for HLS and empty
HTTP 500 responses for progressive MP4. The pre-restoration
rendition traces count zero NVDEC, VIC and NVENC jobs. The
harness then restores the origin in the same daemon and sends the
original requests with the same client IDs. The failed HLS
segment and the backward seek each decode 48 frames with stereo
AAC. The progressive response decodes all 336 frames with
stereo AAC and matching initial AVC parameter sets. It records
336 NVDEC, 672 VIC and 336 NVENC submissions in both cases.

HLS keeps the software mode selected during the failed startup
for these runs, including on the subsequent backward seek.
Playback remains functional through that fallback. The two
failure scenarios produce identical decoded pixel hashes and
timestamps for each recovered response. Teardown leaves no
fixture FFmpeg workers alive, and the kernel records no new
messages in either test window. The [post-fragment gate](#origin-interruption-after-the-first-progressive-fragment)
exercises loss of the origin after media publication.

Initial diagnostic output is archived with checksum verification
on `bunnybox.lan` under
`Projects/build-scratch/tegra-vaapi-archive-20261207/origin-recovery-diagnostics/`.
The older local 4K VP9 output copies were removed after checking
that their bytes match the earlier verified bunnybox archive
under the archive's `vp9-4k-hardened/` directory.

### Origin interruption after the first progressive fragment

`hardened-post-fragment-origin-20261207/` repeats the loopback
720p AVC/AAC request using the hardened driver at `c2b6490`. The
origin advertises the intact length and serves roughly six seconds
of packets. It closes the restricted response after the client
receives the first complete output fragment. Source probes still
read the complete fixture.

The Go-VOD baseline at `c31ecbd` ends the HTTP 200 body cleanly
after 144 decoded pictures. FFmpeg reports a demux I/O error but
exits successfully. Go-VOD commit `3350b56` on
`danhansen/progressive-origin-error` adds FFmpeg's strict error
handling to VA-API progressive transcodes. The same error then
exits with status 251 and Go-VOD aborts the HTTP body. The host
Go unit suite passes. The archive includes the immutable ARM64
build identity and both sets of observed response evidence.

All 144 delivered frames decode and retain their timestamps.
The five completed fragments before the terminal drain match
the successful retry byte for byte. The interrupted worker
submits 144 NVDEC, 288 VIC and 144 NVENC jobs. With the same
daemon and client ID, the retry delivers all 336 frames and
stereo AAC and submits 336 NVDEC, 672 VIC and 336 NVENC jobs.
Its decoded video hashes match the previous healthy rendition.
The kernel journal window has no new messages and all fixture
workers are gone after teardown.

Initial diagnostics and earlier healthy origin-recovery videos
are preserved with verified checksums on bunnybox under
`Projects/build-scratch/tegra-vaapi-archive-20261207/`. Identical
local soak videos were hard-linked to preserve their paths while
freeing disk space for the new acceptance artifacts.

### HLS interruption after a completed segment

`hardened-hls-tail-20261207/` exercises an origin failure
within the third two-second segment on the hardened driver at
`c2b6490`. The baseline Go-VOD candidate `3350b56` delivers
the first requested 48-picture segment, then incorrectly serves
the interrupted 29-picture segment with HTTP 200. With strict
FFmpeg error propagation in `31c89a1`, the demuxer reports EIO
but the muxer still lists the shortened segment before FFmpeg
exits. Both shortened baseline outputs were checked independently.

Go-VOD branch `danhansen/hls-origin-error` adds confirmation
before publication for HLS VA-API transcodes. The suspected
tail remains pending until the following segment appears or
FFmpeg exits successfully. This adds one segment of lookahead
to normal publication. The Astra 6.2 medium review identified
startup timeout, premature pruning, and abandoned init-file
cases. Follow-ups `3902a92` and `1599dd4` keep a pending
segment owned by its worker, remove unpublished init files
after teardown, and allow one existing watchdog window to
confirm the first observed segment. The Go suite and race
checks for the stream and FFmpeg packages pass.

On the board, the final `1599dd4` build delivers the first two
48-picture segments, rejects the interrupted third segment
with an empty HTTP 408, and reaps both failed workers before
the origin is restored. The same client then gets a full
hardware-transcoded retry, backward seek, and final segment
at clean EOF. The completed first segment is byte-identical
after recovery. All recovered segments decode with stereo AAC
and the kernel log has no new entries.

The code changes live in Go-VOD. The Tegra driver checkout
carries the test harness and acceptance evidence. Older
synthetic output and local duplicate candidate binaries were
archived or removed after checksum verification of the bunnybox
copies. The candidate's branch, binary hashes, and archive
manifests are retained with the run.

### Clean 8K HLS with tail confirmation

`hardened-8k-hls-lookahead-20261207/` compares Go-VOD at
`3350b56` and `1599dd4` on the same hardened driver
`c2b6490`, FFmpeg, and 7680×4320 Main10 source. Both runs
deliver all five requested segments on the first attempt. All
five independently decodable 854×480 segment MP4 files are
byte-identical across the builds, with 48 frames and stereo AAC
each. Logs show hardware decode and encode, with no startup
watchdog fallback. The kernel windows have no new messages.

| HLS request | Before confirmation | With confirmation |
|---|---:|---:|
| First request, segment 3 | 5.975 s | 8.923 s |
| Backward to segment 0 | 3.200 s | 5.828 s |
| Forward to segment 5 | 5.502 s | 7.753 s |
| Backward to segment 1 | 5.531 s | 8.282 s |
| Last segment at EOF | 5.280 s | 5.256 s |

These are the recorded client response times from one sequential
sweep per build on the live host. The lookahead adds 2.25–2.95
seconds on the first four requests in this sweep. The final
segment is confirmed by clean exit and has nearly the same
response time. The observed engine counts are 511 NVDEC,
980 VIC and 485 NVENC before confirmation, and 683 NVDEC,
1,336 VIC and 664 NVENC with confirmation. The counts include
work ahead of the requested segment.

The input, application, driver, and observer hashes are recorded
in the run manifest. Older completed synthetic media and DRM
traces were archived after checksum verification at
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-archive-20261207/hls-lookahead-space/`
to make room for the two 8K runs.

### Atomic playlist publication on VA-API HLS

`hls-atomic-playlist-20261207/` records Go-VOD branch
`danhansen/hls-atomic-playlist` through commit `abdb7d0` on
the hardened `c2b6490` driver. The pinned FFmpeg HLS muxer
replaces file-protocol media playlists by atomic rename. Its
ordinary snapshots list closed media files, while its trailer
writes an end marker alongside the terminal segment even on
error. Go-VOD immediately publishes ordinary segments from a
private, bounded playlist and confirms the terminal segment
using FFmpeg's exit status.

The watcher scans the bounded manifest, catches up across missed
snapshots using the files numbered by this worker, and rereads
after reaping the child. It verifies that named init and media
files are regular and nonempty before publishing. Unit tests
cover atomic replacement, delayed observation, cancellation, a
missing terminal file, and a terminal snapshot visible only after
the final read. The Go tests and race checks pass. An Astra 6.2
medium review identified the need to reread after exit, bound
manifest processing, exercise production cancellation, and verify
the terminal path before staging it. The candidate addresses
those findings.

The final interruption run serves the two complete segments,
rejects the shortened third segment with empty HTTP 408, and
reaps the failed worker before restoring the origin. The original
client recovers the failed segment, seeks backwards and receives
the final segment at clean EOF on the hardware path. The earlier
served segment is byte-identical to its recovered copy.

| 8K HLS request | Original | One-segment lookahead | Atomic playlist |
|---|---:|---:|---:|
| First request, segment 3 | 5.975 s | 8.923 s | 6.048 s |
| Backward to segment 0 | 3.200 s | 5.828 s | 3.416 s |
| Forward to segment 5 | 5.502 s | 7.753 s | 5.717 s |
| Backward to segment 1 | 5.531 s | 8.282 s | 5.970 s |
| Last segment at EOF | 5.280 s | 5.256 s | 5.647 s |

Each timing column is one sequential sweep on the live host. All
five qualified 854×480 segment MP4 files match the earlier builds
byte for byte and decode to 48 frames with stereo AAC. The atomic
run records 506 NVDEC, 973 VIC and 481 NVENC jobs. The kernel logs
have no new entries. Byte-identical segment copies are hard-linked
in the evidence directory, and replaced local candidate binaries
are retained with checksums on bunnybox.

### Hardened HDR10 integration and reproducible release stages

`hdr-hardened-20261207/` repeats the twelve-picture HDR10
matrix on the combined hardened module at `c2b6490`. All
four hardware and software decode/encode combinations produce
BT.709 SDR with output digests identical to the previous
qualification. Hardware input readback, CPU tone mapping,
and hardware upload and encode remain verified on the path
with hardware on both axes.

The rotated loopback check uses Go-VOD `abdb7d0` and the
FFmpeg 9.0.2 client containing both zscale and transpose_vaapi.
The earlier HDR-only client lacks transpose_vaapi, so Go-VOD
correctly chose software encode with that binary on both driver
revisions. With the appropriate client, all five HLS segments
and the complete progressive response are portrait 480×854
BT.709 with stereo AAC. CPU tone mapping is followed by
native VIC transpose. The progressive trace records 336 NVDEC,
1,008 VIC and 336 NVENC jobs. All 336 decoded picture hashes
and timestamps match the earlier native-VIC rendition exactly.
The kernel window has no media faults. Larger captured DRM
traces were compressed and byte-verified.

`release-driver-9bc1602/` records clean source builds of the
default and combined modules from revision `9bc1602` on bunnybox.
The manifest pins the cross-build image, libva headers, libvpx
commit and installed artifacts. Both fresh ARM64 modules match
the corresponding hardened modules byte for byte. Installed
checks through libva find 30 capability pairs in the default
build and 31 in the combined build. The VP9 rate-control masks
are 0x10 and 0x16. Both pass twelve exact P012 pictures, the
bounds checks, and the one-symbol export check. The combined
stage includes the libvpx license and patent notice.

### PRIME reimport and retirement in two live VA displays

`prime-alias-race-20261207/ordered/` uses stock libva on the
clean combined release module from revision `9bc1602`. The
test retains one seeded linear DMA-BUF and alternates reimport
before release, reimport after release, and concurrent starts
on separate API threads. It closes the first display during
the final import. All 120 iterations per case match the seeded
pixels, and a final VIC operation on the surviving display
copies those pixels exactly.

The six cases cover NV12, P010, and P012 using duplicate DRM
descriptors and independent opens. Every case balances PRIME
imports and GEM closes, NvMap creation and release, and DRM maps
and unmaps. Independent opens use 246 PRIME imports in each case.
The shared DRM file uses 205–206, confirming that both VA displays
can share one GEM handle when their lifetimes overlap. The six
original sequential controls also pass with exact pixels. The
observed kernel windows contain no new media faults.

### VP9 CBR and VBR on one VA display

`vp9-shared-display-20261207/` qualifies two VP9 rate-controlled
streams in one stock FFmpeg process using the clean combined
module. FFmpeg uploads the input once to one VA device and
splits the hardware frames between two encoder contexts. The
trace associates each output with its own context by matching
the emitted Q indices to its fenced firmware setup. The two
contexts share a DRM descriptor and their submission timelines
interleave.

Both 320×240 streams deliver 480 decoded frames and match
separate-process outputs byte for byte. Both 3840×2160 streams
deliver 240 decoded frames. Their NVENC submission timelines
overlap for 26.809 seconds. The 4K CBR output averages
12,610,121 bit/s against 12,000,000, and VBR averages
5,298,632 bit/s against 6,000,000. Each IVF and decoded frame
digest matches the corresponding isolated reference. Every
selected NVENC job passes the observer completion check, and
the kernel reports no media faults.

On this 4K fixture, the highest one-second packet rates are
14.205 Mbit/s for CBR and 6.079 Mbit/s for VBR. The 12 Mbit/s
CBR setting is a target with buffering rather than an
instantaneous ceiling. The evidence characterizes this clip
and configuration. Short-window enforcement and rate changes
within a live context still have separate acceptance scope.

The first 4K encode also matched the archived IVF hashes, but
the Xavier ran out of disk space while producing the header
trace. The full rerun passed after verified duplicates were
reclaimed. The durable 4K IVF copies remain in the prior
verified `vp9-4k-hardened/` bunnybox archive. The shared
run retains the decoded digests, VBR and CBR header records,
and byte-verified compressed hardware traces.

### VP9 bitrate changes within a live context

`vp9-rate-switch-20261207/` tests one 320×240 context per
mode on the clean combined module. The libva client changes
the bitrate at pictures 161 and 322, both inter pictures.
Only those changes and the initial picture carry a rate-control
parameter buffer. The driver retains the setting for later
pictures and preserves the preceding reconstruction across
the update. Each run keeps the original eight-picture GOP
cadence and all 483 timestamps.

| Mode | Requested phase rates | Measured phase rates |
|---|---|---|
| CBR | 300 → 600 → 300 kbit/s | 319.7 → 629.8 → 317.3 kbit/s |
| VBR | 320 → 640 → 320 kbit/s | 361.5 → 548.7 → 358.1 kbit/s |

All six phases are within 15% of target. The high VBR phase
is 14.3% below target on this fixture. All programmed and
signalled quantizers agree, and each hardware reconstruction
matches the software decode exactly. The kernel windows have
no media faults. The test streams reconstructed raw video
through a FIFO into frame hashes and keeps the IVF and
byte-verified compressed firmware traces.

The CQP compatibility control rebuilt the unmodified
`ba67a4a` client against the same headers and libva libraries.
Its eight CQP packets and post-context-destruction reconstructions
match the extended client byte for byte.

### Threaded VP8 resize and the patched-client deployment boundary

`vp8-threaded-resize-20261207/` runs the patched FFmpeg 9.0.2
client against the clean combined driver. Decoder thread requests
of 1, 2, 4, and automatic all pass the two size changes and match
all 36 stock software frames. Libva observes 1, 2, 4, and 7
participating picture-submission threads, respectively. Every case
creates three VA contexts and submits exactly 36 NVDEC and 36
VIC jobs.

Stock FFmpeg on the default module chooses software and returns
all 36 exact frames with zero NVDEC submissions. Forcing the
opt-in module with that unpatched client completes 12 NVDEC jobs,
then reaches the first resize with the original VA context and
receives invalid parameter. FFmpeg upstream still checks the
dimension-reset flag after flushing the state that records the
prior allocation. The companion patch saves that flag before
flushing. [FFmpeg VP8 source](https://raw.githubusercontent.com/FFmpeg/FFmpeg/master/libavcodec/vp8.c)

The current Go-VOD candidate `abdb7d0` passes the 336-frame
fixture with switching dimensions in HLS and progressive playback.
On the combined module with the patched client it uses hardware
decode, scale and encode. On the default module it uses software
decode and retains hardware scale and encode. All five requested
HLS segments and the progressive MP4 are byte-identical between
the two paths. The kernel windows contain no media faults. VP8
remains an opt-in profile for the patched-client deployment.

Four older byte-identical P010 diagnostic outputs were hard-linked
after checksum verification, preserving their original paths and
making room for the playback evidence.

### VC-1 profile, field, and range checks on the hardened release

`vc1-profiles-hardened-20261207/` exercises the installed
default module from the clean `9bc1602` release builds with the
pinned native FFmpeg VC-1 VA client. All 1,120 displayed pictures
match their qualified software, NVIDIA OMX, or analytical
references. The separate gates verify hardware job counts and
guarded submission. The kernel windows contain no media faults.

| Gate | Verified display pictures |
|---|---:|
| WMV3 Simple across three quality fixtures | 563 |
| VC-1 Advanced progressive | 135 |
| VC-1 Advanced interlaced and mixed frame/field | 43 |
| WMV3 Main I/P and I/P/B | 49 |
| Advanced luma, chroma and combined range maps | 118 |
| Advanced and Main BI, including mixed field pairs | 130 |
| WMV3 Main inactive, active and analytical range reduction | 82 |

The Simple and interlaced cases use the new streaming checksum
mode, which checks the full NV12 extent along with the digest.
The Advanced progressive case also reruns the original raw
output mode. Main SMM0005 again matches NVIDIA OMX on all
24 pictures. Its seven previously documented B-picture
differences from software are unchanged. The Simple samples
still exercise syntax above the published Simple ML extent,
as described in the earlier qualification.

Large hardware traces were compressed and byte-verified.
Raw results matching earlier artifacts were hard-linked
after comparison so both evidence paths remain available.

### H.264 fields and multiview on the hardened release

`h264-fields-mvc-hardened-20261207/` reruns the guarded
and live H.264 tests using the clean default module at
`9bc1602`. All five gates pass. The stored picture digests
match the earlier qualification artifacts as well as the
independent native FFmpeg, JM, and ITU references.

| Gate | Result |
|---|---|
| MBAFF, both field orders and weighted/unweighted B prediction | 72 exact output frames across six fixtures |
| PAFF, JM and three conformance streams | 182 exact output frames from 286 NVDEC jobs |
| Bottom-first I/P field pair followed by MBAFF | Four frames match native software and the ITU reconstruction |
| Stereo High MVC, I/P and B-picture fixtures | Both-view, base-only, and dependent-only cases pass on both fixtures, with 96 exact view readbacks across the six runs |

The Stereo High tests use the repository's libva client for
explicit view selection. The dependent-only case uses the
base view for prediction and returns only the requested view.
No media faults appear in the kernel windows. Large DRM traces
were compressed with byte verification. Matching raw outputs
were hard-linked to the earlier references and retain their
original evidence paths.

### HEVC conformance on the hardened release

`hevc-conformance-hardened-20261207/` reruns eight existing
HEVC gates on the clean default module at `9bc1602`. All
1,955 pictures match native software in output order. The
runs verify hardware jobs and report no media faults.

| Group | Exact frames |
|---|---:|
| Weighted P/B prediction and full-chroma weights | 144 |
| Reference-list changes, one and two slices | 96 |
| Short-term RPLM sets | 600 |
| Long-term SPS and inline reference controls | 800 |
| Deblocking and PCM | 146 |
| Scaling lists | 149 |
| Range Extensions | 20 |

### Multiple SPS-selected HEVC long-term references

`hevc-multi-sps-lt-20261207/` holds a new fixture based on the
first 30 coded pictures of FATE's RPS_E. The generator moves
the pre-existing inline POC and use-flag pairs into a 31-entry
SPS table and rewrites the corresponding selectors. It keeps
the reference order and the coded slice payload. FFmpeg's
checksum-verified software decode matches all 30 pictures and
timestamps across the original and rewritten prefixes.
Fifteen pictures select multiple SPS entries, with up to 15
selected entries in one picture.
[H.265 long-term reference syntax](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.265-202601-I%21%21PDF-E&lang=s&type=items#page=114)

The original hardened driver decoded the 30-picture inline
prefix exactly. It submitted eight pictures on the equivalent
SPS variant, then rejected the first multi-entry picture as
invalid parameter before submission. The live kernel window
contained no media faults. The saved fixture supplies the
independent comparison for the later
[ordering gate](#hevc-sps-long-term-ordering-through-va-api).

### HEVC SPS long-term ordering through VA-API

The driver resolves inline references first and uses the effective
VA lists to constrain the order of active SPS-selected references.
The same assignment checks the signaled POC cycles, including
positions absent from the effective lists. A host test uses reversed
VA DPB order, two distinct MSB cycles, and one inline reference. It
also checks that a contradictory effective order is rejected.

The fixture generator's `--mixed-lists` variant mixes SPS and inline
entries, reverses some SPS selectors, and writes explicit L0 and L1
modifiers to preserve the original effective references. Both
rewrites match the unchanged inline prefix over all 30 software
frames and timestamps with checksum verification enabled.

The `candidate/` results under `hevc-multi-sps-lt-20261207/`
record the inline, SPS-only, and mixed-list fixtures on both the
default and combined VP8/VP9 RTC packages. Each run matches the
software output on all 90 frames, with one NVDEC job and one VIC
readback per frame. The installed-module checks report 30
profile/entrypoint pairs for the default package and 31 for the
combined package, with 12 exact P012 frames on each.

The revised default driver also matches all 1,955 frames from the
earlier HEVC conformance sweep, including the separate two-slice
list-modification fixture. Main12 readback matches six frames each
at 3840×2160, 7680×4352, and cropped 7680×4320. The full 23-test
host suite passed under ASan/UBSan and TSan, followed by 100 worker
test iterations under each sanitizer. An independent Astra 6.2
medium review prompted the joint cycle and effective-order check.

### Concurrent transcode comparison after the HEVC update

`committed-hevc-concurrent-20261207/` repeats the two 720p AVC
fixtures at combined-driver revision `bce2f91`, using the same
854×480 H.264 Main settings and NV MPI image as the prior comparison.
For each backend both isolated streams, the ordinary and traced
pairs, and three more untraced pairs passed. All 4,032 decoded
pictures per backend match its isolated frame digests and
timestamps. The isolated digests also match the earlier runs.
The timed sweeps ran sequentially on the live host.

| Backend | Ordinary pair, aggregate fps | First output | Three repeat pairs, aggregate fps |
|---|---:|---:|---:|
| VA-API | 240.5 | 0.12 s each | 251.6–274.6 |
| NV MPI | 159.0 | 1.34–1.35 s | 164.4–189.8 |

The NV MPI times include starting both rootless containers.
After first output in the ordinary pair, the individual streams
ran at 125.4 and 125.8 fps on VA-API and 118.9 and 116.1 fps on
NV MPI. The traced pair verifies overlapping engine work for both.
Each VA worker submitted 336 NVDEC, 672 VIC and 336 NVENC jobs.
Each NV MPI worker submitted 336 NVDEC and 679 observed VIC jobs.
Its raw NVENC count includes auxiliary submissions.

The kernel logs show no media faults. The lowest sampled free CMA
was 10,980 KiB. The running kernel exposes no DMA-BUF sysfs
inventory, and the debugfs inventory requires privileged access.
This run verifies normal transcodes and does not establish kernel
retirement after unresolved work.

### Mixed AVC, HEVC and VP9 encoding on one VA device

`mixed-encode-channel-lifetime-20261207/` qualifies the combined
driver at `bce2f91`. One FFmpeg process uses one named VA device
to encode a 320×240 H.264 High CBR stream, a 352×256 HEVC Main10
VBR stream, and a 384×272 VP9 Profile 0 CQP stream. Each returns
48 pictures at 24 fps. Demuxed packet hashes, timestamps, available
extradata and native software frame digests match each isolated
encode. H.264 and HEVC each contain 28 B pictures. All three have
keyframes at 0, 12, 24 and 36, and VP9 uses Q index 80 throughout.

The trace verifies the H.264 and HEVC firmware rate-control words
and 48 successful encode submissions per codec on the same DRM
descriptor. H.264 and HEVC each use one channel lifetime. VP9 uses
four and closes them all. All three programs submit during a common
0.803-second window. This measures interleaved submissions. The
kernel logs show no media errors.

The initial HEVC-to-Matroska attempt in `mixed-shared-encode-20261207/`
failed before any encode submission. FFmpeg requested global
headers, which the HEVC driver does not supply, and exited with a
segmentation fault after the Matroska muxer rejected the missing
headers. The working test uses MPEG-TS, with parameter sets in
the encoded stream. Stream-copy remuxes from the completed TS
into Matroska and MP4 both contain HEVC extradata and preserve all
48 decoded pictures and timestamps. The following check qualifies
direct MP4 through muxer-generated configuration. Encoder-provided
global headers and direct Matroska remain open.

### Direct HEVC MP4 and packed-header compatibility

`hevc-global-header-audit-20261207/verified/` qualifies Main CQP
and Main10 VBR with two B pictures using the combined driver at
`bce2f91` and stock FFmpeg 9.0.2. Ordinary MP4 and fragmented MP4
over a nonseekable output both decode all 48 frames per profile
with the same presentation timestamps and frame hashes as their
MPEG-TS controls. The gate verifies the profile, bit depth and
48 NVENC jobs for each run. The actual `hvcC` box in each
`hvc1` sample entry contains the TS encoder's VPS, SPS and PPS
byte for byte. Fragmented output places the configuration before
the first media fragment. An early parameter-set removal
experiment wrote a file with missing configuration and failed
native playback despite successful encode. Stock MP4 succeeds
when its muxer receives the intact first packet.
[FFmpeg MOV/MP4 first-packet handling](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavformat/movenc.c#L6546-L6564)

The guarded capture records the headers FFmpeg would supply when
packed sequence support is advertised. It exits before any
firmware submission. The Main and Main10 captures are 776 and
792 bits, respectively. Both client SPSes specify 12 POC bits
and zero SPS short-term reference sets. The native Main10 SPS has
eight POC bits and one SPS reference set. Both client PPSes omit
CU QP delta syntax and deblocking control. The native PPS enables
CU QP deltas at depth zero and explicitly disables deblocking.
The review verified that these differences affect the CABAC
payload or reconstruction. The packed capability remains open
until the hardware mode and parameter sets agree.
[FFmpeg VA packed sequence path](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode_h265.c#L132-L153)
· [FFmpeg HEVC SPS/PPS defaults](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/hw_base_encode_h265.c)

### Vendor HEVC preset comparison for packed-header work

`hevc-vendor-header-modes-20261207/` compares four NVIDIA
presets at one VBR target for Main and Main10. Each 320×240,
24 fps run has eight completed NVENC jobs and eight valid
software-decoded pictures. The selected firmware and NAL
fields match within a preset across the two bit depths except
for the depth field itself. Kernel windows show no media errors.

| Preset | Minimum CU | PPS deblocking | CU QP delta depth | Setup word at 0x6c |
|---|---:|---|---:|---|
| Ultrafast | 16 | Enabled | 0 | `0x04c00000` |
| Fast | 16 | Enabled | 0 | `0x05d00300` |
| Medium | 8 | Disabled | 0 | `0x05d00300` |
| Slow | 8 | Disabled | 0 | `0x05d00300` |

Fast and medium use the same setup word at `0x6c` and
disagree on the emitted deblocking flag. Bit 7 at `0x64`,
bit 8 at `0x404`, and eight other setup words change in
every picture at both depths. The preset comparison therefore
leaves the independent reconstruction control unresolved.
The following check confirms the visible reconstruction against
the emitted syntax using fenced reference-surface readback. All presets retain
CU QP deltas at depth zero, which differs from the captured
stock FFmpeg PPS with CU QP deltas disabled.

The configuration-only probe negotiates the vendor H265
FourCC and NV12M, then exercises Linux loop-filter, offset,
profile, bitrate, QP and brightness control reads. The generic
HEVC FourCC was rejected during setup in the first attempt.
For the accepted setup, legacy reads return EINVAL and
extended reads return success without changing the sentinel
in any of the seven queries. No jobs are submitted. This
measures those read entry points in the pinned vendor wrapper.
Vendor-private and write-only controls remain unverified.
[NVIDIA Xavier-era encoder control reference](https://docs.nvidia.com/jetson/archives/r35.5.0/ApiReference/group__V4L2Enc.html)

### Fenced vendor HEVC reconstruction at all four presets

`hevc-vendor-reconstruction-20261207/` repeats the same Main
and Main10 preset matrix with an opt-in encoder reconstruction
capture. Each of the 64 pictures has both visible planes
captured after its returned syncpoint and threshold completed.
The checker validates relocations, DMA-BUF identity, offsets,
I/P status and bit depth. It converts the captured two-GOB
XBAR layout to NV12 or P010. All 64 hardware reconstructions
match the native software decoder byte for byte. A repeated
sweep reproduces the bitstreams and reconstruction hashes.
The comparison covers visible samples. Padded rows and other
codec configurations need their own evidence.

The software-only fast-preset controls disable deblocking in
the PPS. Every VCL NAL remains byte-identical, and the slice
SAO flags stay on. The first IDR has 4,657 changed samples in
Main and 12,038 in Main10. All eight pictures differ at each
depth. This confirms that the enabled deblocking signaled by
fast has an observable effect on the samples that matched the
hardware reconstruction. Fast and medium still differ in
several firmware words, so the independent encoder control
for deblocking remains unverified.

### HEVC sequence VUI through libva

`hevc-va-vui-20261207/verified/` qualifies Main CQP, Main10 CBR,
and Main10 CQP with neutral chroma and unspecified Extended_SAR.
The earlier stage rejected the valid VUI case before any NVENC
submission. Each revised run rejects the malformed SAR and tick
values plus a metadata change on a P picture. It then encodes
two IDR/P groups, including a P picture that inherits the last
VA sequence. All 12 reconstructed pictures match software byte
for byte, with exactly four NVENC jobs in each run.

The first SPS records Extended_SAR and the exact 60000/2002
timing values. The neutral Main10 case records SAR 0:5 and sets
the neutral-chroma flag. The second SPS in each run switches
to aspect-ratio IDC 14 and omits timing. The Main10 CBR setup
keeps the requested 24 fps on all four pictures. All 23 native
CTest cases pass.

The certified stock FFmpeg MP4 and mixed-encode pipelines were
rerun with the revised driver. Their previous sequence headers,
decoded frame records and mixed-codec packet hashes match.
FFmpeg 9.0.2 initializes the libva VUI-present field to zero,
so clients supplying explicit VA sequence metadata exercise the
new behaviour.
[FFmpeg HEVC VA sequence initialization](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode_h265.c#L312-L361)

### HEVC packed AUD and HDR10 prefix SEI

`hevc-va-prefix-20261207/qualified/` compares plain, raw-prefix
and legacy SEI output on Main, Main10, Main 4:4:4 and Main 4:4:4
10. All 48 SDK pictures match their native-decoded hardware
reconstructions. Each prefix variant retains the plain encoded
slice bytes. The AUDs and content-light SEIs appear on the
requested IDR and P pictures. Incomplete parameter/data pairs
and contradictory AUDs are rejected before an encode submission.
The tests compare the coded rows in NV12/P010 and the visible
rows in planar 4:4:4, matching the SDK client output.

Stock FFmpeg 9.0.2 negotiates miscellaneous headers and supplies
raw prefix SEI. Re-encoding the 640×480 HDR10 fixture preserves
its mastering display coordinates, white point, luminance limits
and content-light levels. All 12 decoded frames and the VCL
NALs match the encode through the previous driver. The AUD test
uses the direct libva client. Stock FFmpeg's standalone AUD
insertion uses its sequence or slice packed-header path.
[FFmpeg HEVC extra-header writer](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode_h265.c#L186-L230)

All 24 native CTest cases pass. A separate release build also
passes the prefix parser checks. The explicit VUI and ordinary
and fragmented MP4 board gates pass with the new module. Encoder-provided packed
VPS/SPS/PPS remains open.

### 16×16 minimum HEVC CU and deblocking through VA-API

`hevc-va-cu16-20261207/verified/` qualifies 4:2:0 Main and Main10
I/P VBR at 320×240 and 854×480. The separate 854×480 vendor
fast-preset captures confirm the same coding and tuning words
as the smaller references. Each driver case uses those words
and emits a 16×16 minimum CU with a 32×32 maximum CU.
The PPS enables deblocking at zero offsets and retains CU QP
deltas at depth zero. All 16 decoded pictures match hardware
reconstructions over the coded planes, including the padding
at 854×480.

The additional Main10 run rejects the inter-picture mode
change before hardware submission. It then switches at the
next IDR to the original 8×8 minimum CU configuration. All
four reconstructed pictures remain readable after context
teardown and match software. Disabling deblocking only in a
software control for the 854×480 Main10 run changes 850
samples in the first IDR and changes samples in all four
pictures. The control keeps the coded slices and SAO syntax.

All 24 native CTest cases pass. Stock HEVC MP4 frame records
and the mixed-encode packets reproduce the previous results.
This qualifies the paired vendor mode. Independent filter
programming and stock packed VPS/SPS/PPS still require
matching the rest of the client's coding syntax.

### No-delta HEVC CQP with a single SPS reference

`hevc-lossless-vendor-20261207/` records the NVIDIA SDK
constant-QP setting separately from its lossless option.
The ordinary QP24 captures cover Main and Main10 at
320×240 and 854×480, plus both 4:4:4 depths at 320×240.
The matched driver mode enables deblocking, uses a 16×16
minimum CU, and disables CU QP deltas. The SPS signals two
DPB slots and one used negative reference. The P slices
select it without overriding the default L0 count.

The six CQP cases match the relevant vendor firmware words
and the software-decoded reconstruction across all 24
pictures. An extra Main10 run uses QPs 20 and 28 and changes
the intra period from four to eight at the second IDR. The
mid-GOP period change is rejected before submission. All four
reconstructions remain readable and match software. The
VBR matrix and existing IDR mode switch pass, and the stock
MP4 control reproduces the prior parameter sets and frame
records. All 24 native CTest cases pass.

The SDK's separate 10-bit 4:4:4 lossless run matches every
input sample across four pictures. The 8-bit run signals
transform/quantization bypass and returns valid pictures,
but 71,676 samples differ from the input across the four
frames. CPU round-trip checks confirm that both source formats
repack exactly. The driver CQP mode qualified here uses
ordinary quantization. The following gate qualifies driver
lossless encoding separately. Packed VPS/SPS/PPS from
stock clients remains open.
[NVIDIA Xavier-era lossless control](https://docs.nvidia.com/jetson/archives/r35.1/ApiReference/group__V4L2Enc.html)

### Lossless HEVC 4:4:4 encoding through VA-API

`hevc-va-lossless-20261207/qualified-wide/` qualifies 8-bit
and 10-bit 4:4:4 at 320×240 and 854×480. All 16 decoded
pictures match both the source samples and the hardware
reconstructions exactly. The highest 10-bit VCL payloads
were 457,256 bytes at 320×240 and 2,366,551 bytes at 854×480.
Both exceed the ordinary capacity of three bytes per
coded pixel. The lossless allocation uses six bytes per
coded pixel and the visible-sized VA context accepts
that budget using the padded dimensions.

The firmware and slice headers carry QP 0 or −12 as
appropriate. The SDK rejects a non-minimum QP and a
mid-GOP transform-bypass change before submission. The
separate 10-bit IDR switch run preserves its first two
lossless pictures, then emits two lossy CQP pictures.
All four hardware reconstructions match software.

The earlier vendor 8-bit v4l2 wrapper repeats its source
differences on planar and semiplanar input and logs
NvMap read/write errors in both cases. The direct VA
path passes both 8-bit sizes. The 10-bit SDK reference
and both direct sizes preserve the source exactly.
The 24 native tests pass and the no-delta CQP and
stock MP4 gates pass again with the lossless build.
[NVIDIA Xavier-era lossless control](https://docs.nvidia.com/jetson/archives/r35.1/ApiReference/group__V4L2Enc.html)

### Stock HEVC CQP header translation and offline Matroska

`hevc-cqp-client-headers-20261207/` captures actual
Main and Main10 CQP VPS/SPS/PPS from FFmpeg 9.0.2 under the
submit guard. The diagnostic query supplies the supported
16×16 minimum CU. The capture records zero kernel submit
attempts. Both packed header sets describe the same
864×480 coded geometry and active decode tools as the
854×480 driver and vendor I/P fixtures. The client uses
12-bit POC, inline references and an initial QP of 24.
The native stream uses 8-bit POC, one SPS reference and
an initial QP of 26.
[Stock FFmpeg capability mapping](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode_h265.c#L823-L877)

The C++ translator rewrites those slice-header fields and
retains 105,304 escaped CABAC bytes across the four clips.
The gate independently parses the new alignment boundary
to compare each complete suffix. The remuxed Matroska files
match all 16 decoded frames and their timestamps at 24 fps.
The vendor elementary streams omit timing and infer 25 fps
without an explicit input rate. The final comparison assigns
the recorded 24 fps cadence. The client headers also add
square-pixel SAR and different presentation metadata.
The earlier capture with incompatible geometry is rejected.

This proof uses software remux after translation. Live VA
packed VPS/SPS/PPS negotiation still needs a driver-side
parameter-set validator and integration of the translator.
The 24 native CTest cases pass.

### Direct packed HEVC CQP to Matroska

`hevc-cqp-packed-live-20261207/` records the opt-in build with the
stock FFmpeg client. The submit guard admitted the Main and Main10
VA parameter buffers and blocked hardware submission in both runs.
The direct Main 320×240 hardware run completed eight NVENC jobs
with no new kernel messages. The Matroska output decoded to eight
320×240 pictures at 24 Hz. Its headers report 12-bit POC fields, an
initial QP of 24, and zero slice QP deltas.

The cropped Main10 hardware run produced one packet and then
reported an encoding error at synchronization. The first VIC job's
pitch and chroma offsets match the linear P010 padding copy. The
kernel reported an IOMMU context fault and VIC errors after that
job began and before the first NVENC job began. This identifies the
first failing stage. The exact faulting memory access remains
undetermined. Hardware runs stopped at that point.

The revised staging path uses the CPU for the visible copy and
edge extension when P010 needs bottom padding, then follows the
existing block-linear conversion. `staging-final.log` records 25
passing native tests and hashes for both ARM64 builds. Hardware
qualification of the revised staging path and direct packed
Main10 is pending. Live tests used an isolated staged module.

`host-qualification-5c77084/` records the full 26-test native
suite and 100 additional VA worker runs per sanitizer build.
ASan with UBSan and the separate TSan build both passed. The
worker exercises CPU staging for bottom-padded Main10 and the
VIC linear copy for right-only padding. It inspects visible and
extended luma and chroma bytes at the fake VIC upload boundary.
The source revision, build image, libva header hashes and logs
are saved with the evidence. These runs use a simulated DRM
transport and leave on-device qualification open.

`hevc-cqp-packed-live-20261207/container-verification/` checks
the demuxed Matroska configuration against the original
length-prefixed packet bytes. The archived direct Main output
has eight packets, with byte-identical VPS, SPS and PPS in
both IDRs and the track configuration. Four offline Main and
Main10 remuxes also match their independently captured stock
FFmpeg parameter sets. The checker rejects the incomplete
Main10 recording, the wrong reference, and synthetic out-of-order
parameter sets. The original MP4 check passes on four archived
plain and fragmented Main and Main10 files.

### First complete fragment with a warm nvmpi container

`warm-first-fragment-final-20261207/` uses the two prior 336-frame
720p H.264 clips and the same 854×480 H.264 Main configurations on
a fresh Xavier boot. The tool starts the nvmpi container before
timing. Each timed rendition starts a fresh FFmpeg process and
validates one video sample per MP4 fragment. Startup ends when the
first complete fragment reaches the host. Frame delivery rate uses
the interval from the first fragment to the last. These measurements
include muxing and pipe delivery. The nvmpi path also includes
`podman exec` startup and forwarding.

| Metric | VA-API | nvmpi |
|---|---:|---:|
| Single-stream first fragment | 98–195 ms | 1,032–1,290 ms |
| Two-stream first fragment | 106–153 ms | 1,020–1,301 ms |
| Two-stream aggregate fps, launch through worker exit | 192.9–229.3 | 165.8–197.6 |
| Two-stream fps per worker, first to last fragment | 100.9–121.2 | 125.2–170.5 |

The untraced sweep has one isolated run per clip and three overlapping
pairs per backend. All transcodes passed native decode. Each backend's
concurrent decoded hashes match its own isolated runs. The kernel logs
record no new media faults. This measures local fragment delivery for
this H.264 workload. HTTP playback has separate acceptance.

### Go-VOD HLS and progressive delivery with VA-API and nvmpi

`govod-http-latency-reviewed-20261207/` compares identical Go-VOD
daemon binaries with their respective FFmpeg builds. Both daemons
are ready before requests start. Each serves the same synthetic
720p H.264 and stereo AAC fixture over loopback at 854×480. For
each trial, a new HLS client requests its playlists, initial
segment and initialization data before a separate client requests
the progressive rendition. The later requests can benefit from
the same file's probe and keyframe caches.

| Metric | VA-API trial 1 / 2 | nvmpi trial 1 / 2 |
|---|---:|---:|
| HLS playlists, init and first segment | 0.60 / 0.56 s | 2.15 / 1.70 s |
| First complete progressive fragment | 1.23 / 1.59 s | 1.75 / 1.51 s |
| Pictures decoded from that fragment | 120 / 120 | 50 / 50 |
| Progressive EOF | 2.80 / 3.20 s | 4.32 / 4.36 s |
| Progressive pictures per request-to-EOF second | 120.0 / 104.9 | 77.7 / 77.1 |

The output checks decode 48 pictures from each HLS segment and 336
pictures from each full progressive response, both with stereo AAC.
They separately decode the bytes available at first-fragment receipt.
The logged commands select VA hardware decode and encode with
`scale_vaapi`, and nvmpi hardware decode and encode with a software
`scale` filter. The two paths use different progressive fragment
sizes. No media faults appear in either kernel log.

`hevc-cqp-packed-live-20261207/reviewed-submit-guard-final-20261207/`
records the revised packed-CQP module on the rebooted Xavier.
The Main and Main10 cases each reach the first job with one
blocked attempt and zero successful kernel submissions.

`govod-http-hevc-4k-reviewed-20261207/` repeats the loopback test
with a synthetic 3840×2160 HEVC Main10 fixture. It has 336 pictures
at 24 fps, limited-range BT.709 matrix signaling and stereo AAC.
The target remains 854×480 H.264. The source recipe, FFmpeg version,
media hash and stream metadata are in the companion fixture record.

| Metric | VA-API trial 1 / 2 | nvmpi trial 1 / 2 |
|---|---:|---:|
| HLS playlists, init and first segment | 1.15 / 1.02 s | 15.11 / 13.32 s |
| First complete progressive fragment | 2.33 / 2.55 s | 8.35 / 8.41 s |
| Pictures decoded from that fragment | 120 / 120 | 50 / 50 |
| Progressive EOF | 5.35 / 5.68 s | 45.70 / 52.08 s |
| Progressive pictures per request-to-EOF second | 62.8 / 59.2 | 7.4 / 6.5 |

Each nvmpi HLS trial returned one HTTP 408, then completed on
retry with the original client. The startup figures include the
whole wait. Both configurations decoded every tested response.
The recorded VA-API workers use `scale_vaapi` to output NV12.
The nvmpi workers request P010 from the hardware decoder and
use software conversion and scaling before hardware H.264 encoding.
The progressive request follows HLS and may overlap work on
that earlier request. The measurements compare the full Go-VOD
pipelines. No media faults appear in the kernel logs.

`govod-http-hevc-4k-mp4-only-20261207/` repeats the progressive
portion with `--kind mp4`, fresh daemon instances and no HLS
workers in either log. Both runs per backend deliver all 336
pictures with stereo AAC. The first-media prefixes decode
independently. No media faults appear in the kernel logs.

| Metric | VA-API trial 1 / 2 | nvmpi trial 1 / 2 |
|---|---:|---:|
| First decodable progressive fragment | 2.38 / 2.31 s | 9.70 / 7.45 s |
| Progressive EOF | 5.52 / 5.83 s | 46.27 / 43.47 s |
| Progressive pictures per request-to-EOF second | 60.8 / 57.6 | 7.3 / 7.7 |

Removing the HLS requests leaves the measured 4K-input throughput
gap. This control compares the deployed pipeline choices, including
their different scaling and progressive fragment sizes.

### Revised cropped Main10 hardware qualification

`hevc-cqp-packed-live-20261207/reviewed-live-20261207/` records
the reviewed packed CQP and default ARM64 modules after reboot.
Stock FFmpeg encoded both 854×480 and 854×478 Main10 directly
to Matroska. Both files independently decode to eight pictures
at 24 fps with the expected visible dimensions. Both IDRs in
each file match the demuxed CodecPrivate VPS/SPS/PPS byte for
byte. The slices use 12-bit POC and effective QP24. The cropped
run retains the two AUDs from its packed IDR headers.

Each encode submits eight NVENC jobs. The height-aligned case
submits 16 VIC jobs for linear copy and tiling. The bottom-padded
case submits eight VIC jobs for tiling after CPU staging. A
separate SDK run on the default module encodes four cropped
Main10 pictures and reads all coded 864×480 P010 reconstruction
rows. Its 4,976,640 bytes match software decode byte for byte,
including the reconstructed border outside the display crop.
That run uses four NVENC, four VIC upload and four VIC readback
jobs. None of the runs logged a media-controller fault.

Two 96-picture untraced passes per geometry measure 134 and
230 fps at 854×480 versus 52 and 62 fps at 854×478, including
FFmpeg startup and synthetic input generation. The difference
shows a throughput cost for the tested CPU-staged geometry on
this host. These short trials do not isolate the cost or
establish sustained or concurrent encode throughput.

A separate baseline P010 scale test after this encode qualification
logged VIC and IOMMU faults. FFmpeg exited successfully and wrote
eight output frame records. The kernel log is authoritative about
the hardware error. This happened on the unchanged, previously
qualified module before the cacheable upload candidate entered VPP
testing. It leaves the scope of the pitch-linear P010 VIC issue
open beyond HEVC encoder staging. Media testing stopped at the
fault. The production Go-VOD health check still passed.

### CPU cost of P010 staging with cacheable source memory

`cpu-copy-final-20261207/` measures the 854×478 to 864×480
staging copy on Xavier using `tegra-measure-p010-staging` under
the media-submit guard. It uploads a tightly packed image to a
1792-byte-pitch source, then runs the driver padding copy with
a write-combined destination. Both timers include DMA-BUF CPU
access synchronization. Each of four paired trials per policy
averages 64 frames and verifies every visible and padded output
byte using a different input pattern per trial. The trace
confirms two write-combined and one cacheable NvMap allocation
and no media-engine submissions.

| Source mapping | Median upload per frame | Median padding copy per frame |
|---|---:|---:|
| Write-combined | 1.21 ms | 19.35 ms |
| Cacheable | 0.34 ms | 1.55 ms |

This accounts for a substantial part of the observed CPU staging
cost. The benchmark measures immediate CPU upload followed by CPU
copy. VPP validation and end-to-end performance for the cacheable
upload branch remain open.

### Separate visible and backing heights for high-depth VIC planes

The baseline P010 scaling fault establishes a second affected
operation on a linear source. The available kernel log gives no
plane identity. The NVIDIA surface API describes pitch-linear
allocation with a height rounded to four rows. The posted FFmpeg
Tegra backend likewise rounds backing height separately from
visible geometry. These references support a padded backing
experiment. They leave the cause of the recorded VIC fault open.
[NVIDIA surface alignment](https://developer.nvidia.com/docs/drive/drive-os/7.2.5/public/drive-os-linux-sdk-api-ref-ea/group__nvrm__surface__api__fusa.html) · [FFmpeg Tegra surface allocation](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328555.html)

The candidate allocates four-row groups independently for the
luma and interleaved chroma planes of driver-owned linear P010
and P012 surfaces. It programs the storage rows and byte offsets
in the VIC plane descriptors. VA image transfers, export dimensions,
and VPP scaling and crop rectangles still use the visible extent.
PRIME2 exports report the padded chroma offset. PRIME2 imports
use the explicit caller-provided layout and do not infer padded
plane rows from a gap between planes. Native block-linear
surfaces continue to describe their own tiled backing.

The fake DRM test verifies the padded sizes and chroma offsets
through the display worker, plus independent visible and
storage dimensions for an untransposed P010 scale and a
transposed P012 destination. The candidate requires on-device
validation of output samples and the kernel log, including
export, re-import, and readback. The board was still on the
boot that recorded the baseline scaling fault. No live VIC
submissions were made for this candidate.

`vic-plane-rows-final-20261207/` records all 26 native tests passing
and the checksums of both ARM64 candidate builds.

`vic-plane-rows-prime-20261207/` exercises the actual libva
allocation path using `va-prime-xavier --linear-padding` for
P010 and P012. Both exports report a visible 318×242 image and
a chroma offset after 248 backing rows. The test destroys the
original VA surface before checking visible bytes directly
through the exported DMA-BUF. It reimports the descriptor,
closes the exported fd, and reads back an independently cleared
VA image. Every visible luma and chroma sample matches. The
old module reaches the expected offset assertion at both
depths. All four guarded runs record zero media submissions.
This verifies the public plane offsets and CPU lifetime. Live
VIC behavior of newly allocated and re-imported surfaces
remains open.

`vic-prime-staging-20261207/` extends the VPP candidate to
imported pitch-linear P010 and P012 images that need padded
backing. PRIME2 object size can include other allocations.
The worker stages into driver-owned storage and copies only
visible bytes per row. The original input and output backings
are checked for aliases before substitution. Copyback starts only
after a successful VIC fence. [libva PRIME2 descriptor](https://github.com/intel/libva/blob/master/va/va_drmcommon.h#L130-L140)

The fake worker verifies single-object P010 scaling with a
preserved row gap and object tail. It rejects a shared original
backing before submit. A simulated VIC timeout with split P012
surfaces and distinct pitches and offsets leaves all four
caller buffers byte-identical and usable for CPU access. All
26 native tests and both ARM64 builds pass. The staged VPP
changes still need a fresh-boot hardware check. Codec input
gathering and reconstruction projection have separate paths.

`vic-prime-codec-20261207/` extends the staging rule to two
codec paths. Cropped split high-depth input is gathered by CPU
before HEVC staging and upload. Cropped imported high-depth
reconstruction uses a padded private VIC destination and copies
only the visible rows back after the fence. Import provenance
persists when a read-only re-export changes the sharing state.

The fake Main10 worker verifies visible and extended luma and
chroma at the first VIC upload, plus two reconstruction projections
into the same imported buffer across the re-export state change.
It verifies that the original backing and private tiled
reconstruction survive and that caller padding remains intact.
All 26 native tests and both ARM64 builds pass. Live validation
still requires a fresh boot.

### Fresh-boot high-depth scaling and PRIME2 hardware acceptance

`vic-fresh-boot-20261207/` records the normal module from the
imported codec staging candidate on a fresh Xavier boot. Four
P010 pictures pass each 320×240 to 160×120 and 322×242 to
160×122 scale with four VIC jobs per lane. The second geometry
also passes P012 scaling. The readbacks preserve the expected
luma and chroma plateaus and the low precision bits. A separate
P010 test at the earlier affected visible geometry yields four
output pictures and five VIC jobs with no new kernel messages.

The live PRIME2 test uploads and reimports P010 and P012 and
runs one VIC copy per depth to a split-plane caller-owned target.
Every visible sample matches and every caller-owned byte outside
the visible plane regions retains its nonzero sentinel. The
cropped split Main10 SDK case encodes four 854×478 pictures and
compares all 4,898,544 visible reconstruction bytes against
native software decode. It uses four NVENC jobs and eight VIC
jobs. These runs log no media-engine faults.

The separate `p010-cache-throughput/` comparison on the same
boot uses the previously qualified packed driver and the
cacheable-upload candidate. Three untraced 96-picture runs per
policy at 854×478 reach median throughputs of 42.6 and 228.6 fps.
This compares the allocation policy in the cropped encode
path, with synthetic input and no media file output. The
combination of cacheable uploads and the new plane-storage
driver changes remains a separate integration check.

### Cacheable uploads with padded high-depth planes

`cached-padded-live-20261207/` qualifies the cacheable private
P010 upload policy together with padded driver-owned planes and
imported-plane staging. All 26 native tests and both ARM64 builds
pass. On Xavier, P010 VPP frame hashes match the padded-only
driver, and the trace records successful cacheable allocations.
P010 and P012 PRIME2 VPP preserve every visible pixel and the
outside-plane canaries. Stock cropped Main10 Matroska matches the
earlier qualified decoded frames and carries matching parameter
sets in both IDRs. A separate split-input and split-reconstruction
Main10 SDK run matches native software decode for all four
visible reconstructions. The kernel logs show no media faults.

Four alternating, untraced 96-picture runs per build measure
a median 45.4 fps for padded-only and 226.7 fps for padded
plus cacheable upload. Both use the same 854×478 synthetic
P010 input and stock Main10 CQP I/P path. The test includes
process startup and audio-free encode to the null muxer.

### Concurrent cropped P010 scaling and Main10 encoding

`cropped-p010-concurrency-final-20261207/` uses the combined
packed CQP driver from `63bb230`. Separate FFmpeg processes
encode 854×478 Main10 and scale 854×478 P010 to 320×180 P010.
The standalone controls, traced pair and six further pairs
all produce matching decoded frame hashes and timestamps at
24 Hz. The paired runs account for 336 matching pictures per
worker. The gate checks the actual Main10 profile and ten-bit
pixel format, plus the expected byte size of each output frame.

In the traced pair, 24 encode-worker NVENC and 48 scale-worker
VIC submissions fall within a 218 ms common interval.
The repeated runs confirm overlapping process lifetimes.
No media faults are logged. The lowest sampled free CMA is
11,944 KiB and available memory stays above 4,164,404 KiB.
This is a bounded concurrent playback and encoding check.
Kernel-backed DMA-BUF retirement remains a separate gate.

### Codec family replay on the combined normal module

`release-cacheable-20261207/` records the normal ARM64 driver
from `63bb230`, with VP8 and libvpx RTC enabled. The installed
check verifies the sole public libva init symbol, ELF loading
constraints, all 31 profile and entrypoint pairs, and all
advertised context bounds with engine submissions blocked.
The live Main12 case decodes 12 exact P012 pictures.

| Decode case | Pictures | Pixel comparison |
|---|---:|---|
| AVC | 12 | Native decoder |
| HEVC Main12 | 12 | Native decoder |
| VP8 | 12 | Stock fixed-resolution software decode |
| VP9 | 6 | Native decoder |
| MPEG-2 | 12 | Archived qualified NV12 reference |
| MPEG-4 Part 2 | 12 | Archived qualified NV12 reference |
| VC-1 Advanced | 15 | Archived qualified NV12 digest |
| JPEG | 1 | Archived qualified NV12 reference |

The encoder smoke checks each produce 12 hardware pictures
for AVC High CQP, HEVC Main CQP, VP9 Profile 0 CQP, CBR and
VBR, and baseline MJPEG. All six software-decoded frame
records match the earlier hardened-driver smoke run. No media
faults appear in the kernel logs. These are representative
short runs on the combined module. The extended profile and
geometry results retain their recorded driver versions.

### Integrated Go-VOD and ARM64 runtime staging

`release-cacheable-20261207/loopback-progressive/` runs the
normal `63bb230` module through the pinned Go-VOD binary with
the 4K Main10 fixture. The 854×480 progressive response decodes
all 336 pictures with stereo AAC. Its initial AVC configuration
matches its first encoded sample. The trace records 336 NVDEC,
672 VIC and 336 NVENC submissions. The first complete media
fragment arrives in 3.890 seconds and the traced response ends
in 9.420 seconds. No media faults are logged. These timings
include the DRM observer.

`release-cacheable-20261207/runtime-stage.log` records the
CMake Runtime installs from the two qualified ARM64 build
trees. The staged libraries match the tested modules byte for
byte. Both archives contain the driver, libvpx license, and
patent notice. The normal archive keeps the native-header
configuration. The packed archive enables experimental
Main/Main10 packed CQP. The archives and original build trees
are retained under
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-p010-cacheable-qualified-20261207/`.

### Live DMA-BUF retirement after normal worker exit

`dmabuf-retirement-live-20261207T191845Z/` records privileged
kernel inventories before and after the AVC transcode replay on
the combined normal `63bb230` module. Both inventories use the
same boot ID. The automatic and single-threaded workers each
produce 672 matching packets. The export observer agrees with
the independent syscall trace, and all 2,748 exported worker
DMA-BUFs are absent after exit. The kernel log records no
media faults. This verifies normal-exit retirement for that
workload. Retirement after unresolved media work is a separate
case.

### Userspace error after a completed hardware fence

`dmabuf-completion-error-20261207/verified/` uses the normal
`63bb230` module and an observer that forwards the real VIC
wait unchanged. The kernel reports success. The observer logs
that result and returns one EIO to the caller. The trace
matches the wait descriptor, syncpoint and threshold to the
single successful VIC submission. FFmpeg exits with its expected
I/O error. The driver attempts no NVENC submission and emits
no packet. The recorded mappings and channels close.

A fresh worker reproduces the four control packets byte for
byte, and all four decode in software. The kernel journal
contains no media faults. This test exercises the driver's
completion-error path after a real, completed job. Kernel
retirement while DMA remains outstanding is a separate case.

### VIC completion fence and DMA-BUF handoff

`vic-sync-file-20261207/` qualifies the optional DRM output
syncobj on the running Xavier. A normal 64×32 ARGB VIC fill
uses an initially empty syncobj. The test waits using the
existing Host1x syncpoint path, exports the completed job's
syncobj as a signaled sync_file, attaches it to the destination
DMA-BUF as a write fence, and exports the DMA-BUF's read
dependency. Both exported descriptors report successful
completion. The visible ARGB readback is exact. The trace
records one VIC job and there are no media faults.

The default submission path continues to wait synchronously.
This probe establishes completed-fence interoperability. The
pending-fence ordering of an asynchronous PRIME handoff and
integration with implicit client synchronization require
separate qualification.

### Cross-driver cache synchronization and VIC fence export

`vic-sync-file-20261207/` verifies that the Xavier kernel can export
a completed VIC job as a DRM sync-file, import it as a DMA-BUF write
dependency, and export a signaled read dependency. The probe checks
the visible ARGB pixels. This covers completed jobs. Pending PRIME
handoff and engine status reporting require separate qualification.

`directional-sync-20261207/` records the build, module digests,
kernel journals, submit traces and reconstructed frame checksums for
directional DMA-BUF CPU access. All 26 native tests passed, including
the matching START and END flags for each access mode. The eight
Main10 frames at each of 854×478 and 854×480 matched the saved output
in `hevc-cqp-packed-live-20261207/reviewed-live-20261207/`. The traces
showed eight and sixteen VIC jobs, respectively, and eight NVENC jobs
per run. The imported split P010 and P012 cases matched all visible
bytes and preserved caller padding, with one VIC job each. The
kernel journals show no media fault during these checks.

### Pending VIC fences on native GEM and imported NvMap

`vic-pending-sync-file-20261207/both-allocators/` records a
traced run on Xavier. Each 1024×1024 ARGB fill submitted one
ordinary VIC job on the observed DRM file. After the submit
ioctl succeeded, the output DMA-BUF's original read dependency
was ready. Attaching the VIC sync-file as a write dependency
made the re-exported read dependency pending before the
normal wait. Both descriptors subsequently reported successful
completion and the visible output matched every pixel.
This passed on the first attempt for each allocator. The
kernel journal shows no media fault during the runs.

The probe qualifies the userspace readiness interface during
real hardware completion. Further acceptance covers hardware
consumption, failed-job status, and backing retirement after
an unresolved submit.

### Current cache policy soak and image-buffer lifetime

`directional-sync-soak-20261207/` records revision `cb66bba`.
Two concurrent FFmpeg sessions ran a pair of 336-frame
720p AVC clips through NVDEC, 480p VIC scaling and NVENC
AVC Main CBR. The 12 soak pairs delivered all 8,064 frames
and matched the standalone checksums. The traced control
recorded 336 NVDEC, 672 VIC and 336 NVENC jobs for each
overlapping session. Aggregate throughput across the untraced
soak pairs ranged from 238.8 to 255.9 fps, with a median of
245.4 fps. Free CMA reached 11,224 KiB and no media fault
was logged. `directional-sync-sanitizers-20261207/` records
all 26 host tests and 100 further worker repetitions passing
under each of ASan/UBSan and TSan on the same revision.

`image-buffer-ownership-20261207/` records a libva lifetime
regression. The old module lets a client remove an image's
buffer while the image is still live. The fixed module
rejects that call, retains normal map and transfer behavior,
and invalidates both IDs when the image is destroyed. P010
and P012 pass with submissions blocked. Both cases also
pass with one live VIC job, preserving visible bytes and
caller padding.

### Xavier kernel candidate for Host1x dependency waits

The installed Fedora source RPM and the isolated build's starting
Tegra submit file have the same SHA-256
`fed2d79c1647e68e366587b078df105f6ff2071a22197dd319b36f43f4eeb6a7`.
That source predates the upstream correction to Tegra input-fence
wait results and the two postfence fixes, CVE-2026-139552 and
CVE-2026-139551.

The six-patch NVIDIA series is staged on bunnybox in the
`xavier-tegra-syncobj` branch at `68d3b503659ea94894dff3b7485d0d187e6dd800`.
It includes the upstream same-Host1x hardware wait and preserves
the older three-argument helper used by Xavier nvgpu. The new
helper supplies the Host1x instance to the Tegra submit path.
The isolated build compiled the ARM64 submission, fence and
KUnit objects and linked both Tegra DRM and Host1x composite
objects. The symbol manifest confirms both helper signatures
are represented by distinct symbols. Both Host1x metadata
KUnit cases passed in a minimal ARM64 QEMU kernel. This covers
metadata extraction and rejection of invalid or foreign fences.
Tegra hardware execution needs a board running the candidate.
The build output, upstream patch hashes and QEMU serial log
are recorded in `xavier-kernel-tegra-syncobj-20261207/`.

[Upstream input-fence correction](https://repo.or.cz/drm/drm.git/commit/27836c46a3db5a7869a9f7e181136f0c4d8bc0d1)
· [Upstream hardware waits](https://repo.or.cz/drm/drm.git/commit/589e63c53a9a57cd3c14cff2ea42ad606c1e2a24)
· [CVE-2026-139552](https://www.cve.org/CVERecord/?id=CVE-2026-139552)
· [CVE-2026-139551](https://www.cve.org/CVERecord/?id=CVE-2026-139551)

### Synchronous VA-API stream scaling on the installed kernel

`image-ownership-stream-scaling-20261207/`,
`image-ownership-stream-scaling-six-20261207/`, and
`image-ownership-stream-scaling-eight-20261207/` record
three rounds per count through the staged `3152315` driver.
Each session transcodes one of two 336-frame AVC clips to
854×480 AVC Main CBR. The harness times the first complete
MP4 media fragment and measures output through process exit.

Median aggregate rates for the 1/2/4 sweep were 122.0,
242.9, and 460.3 fps. In the matched 4/6 sweep, throughput
rose from 461.2 to 555.1 fps. In the 6/8 sweep, it fell from
536.2 to 515.4 fps, while the observed 95th-percentile
first-fragment time rose from 249 to 392 ms. Thus six was
the throughput knee among the tested counts for these fixtures.
All 31,248 measured frames matched their isolated outputs.
The harness recorded no media faults. These runs establish
the synchronous baseline for this workload and leave the
hardware-wait comparison open.

### Direct Host1x wait on the installed Xavier kernel

`vic-direct-syncpoint-20261207/` records the ordinary
two-channel VIC probe on the installed external Tegra module.
The traced run recorded 16 accepted fills and showed the
consumer's command list begin with the producer's actual
absolute syncpoint ID and threshold, followed by the ordinary
fill gather. Tracing was slow enough that its eight consumer
submissions all saw the producer complete by the first poll.

Without tracing, all six runs observed the producer still
pending after the consumer's submit returned, on the first
attempt. The producer had reached its threshold by consumer
retirement. The 1024×1024 and 64×32 outputs matched every
expected ARGB pixel, and the kernel logs recorded no media
faults. The fills use distinct buffers, so the result
establishes early enqueue on two channels. Production
handoff still requires genuine dependent pixel verification,
codec status propagation, and lifetime checks under load.

### Shared NV12 handoff with a direct Host1x wait

`vic-shared-syncpoint-20261207/` records two VIC copies on
separate DRM opens and one shared PRIME DMA-BUF on the
installed Xavier kernel. The producer copied a deterministic
1920×1080 NV12 pattern into a sentinel-filled intermediate.
The consumer copied from that intermediate to its own GEM
through an absolute wait on the producer's returned
syncpoint threshold. The parent kept its channel and
allocation alive while both jobs completed.

In six untraced invocations the consumer submit returned
with that threshold still pending, on the first attempt.
The consumer checked the producer threshold again at
retirement. The intermediate and the consumer destination
matched all 3,110,400 visible bytes per surface in every run.
The traced run verified all eight copy pairs and recorded the
wait as the consumer's first command. By the time the traced
polls ran, the producer had completed. The disjoint-fill
probe also passed after the shared command helper was
introduced. The kernel logs recorded no media faults.

This is a VIC-to-VIC data handoff. It does not isolate the
absolute wait from VIC channel scheduling or establish
cross-engine throughput or resource retirement after an
unresolved submission.

### NVDEC to VIC using a direct Host1x wait

`nvdec-vic-direct-syncpoint-20261207/` records the standard
12-picture 1280×720 AVC Baseline fixture and its independent
native H.264 oracle. The direct fixture enables early detile
with `TEGRA_H264_EARLY_VIC=1`. NVDEC keeps the tiled backing
private while submitting a same-device VIC detile to a
private linear staging buffer. The fixture checks the NVDEC
status before reading those bytes.

Both the normal path and the early-detile path produced the
same NV12 SHA-256 as the software oracle. The first untraced
run observed VIC accepted with a pending NVDEC threshold
for 11 of 12 pictures. The traced run recorded 12 NVDEC jobs,
12 VIC jobs and 12 absolute waits. All 72 early-path pictures
in six further untraced pairs observed pending producer work.
There were zero pixel differences or logged media faults.
Native CTest passed all 26 cases in a fresh build.

The six alternated, whole-process runs had median times of
382.4 ms with the normal wait and 394.5 ms with early VIC.
This short fixture showed no speedup and includes process
and fixture overhead. The experiment leaves the VA worker's
default scheduling unchanged. It does not qualify frame
pipelining, sustained multi-stream throughput or delayed
resource retirement after errors.

### Repeated VA decode and encode teardown in one process

`vaapi-session-churn-20261207/idle/` records one warmup and
12 measured rounds on the staged `3152315` module. One
libavutil VA device stays live throughout. Each round
creates both codec contexts and their VA pools, sends a
12-picture AVC Baseline fixture from hardware decode
directly to the VA encoder, flushes both codecs, and releases
their contexts. The 12 encoded packets had the same digest
every round. The open-FD sample count stayed at nine,
including the descriptor for enumeration.

Each measured round balanced 54 NvMap allocations and
frees, 54 GEM handle acquisitions and closes, 142 channel
maps and unmaps, two engine channels, and two syncpoints.
The complete process trace, including VA display shutdown,
balanced 704 NvMap handles, 704 GEM handles, 1,848 channel
mappings, 30 channels, and 27 syncpoints. No media fault
was logged. An offline checker control that removed one
successful unmap reported the expected imbalance.

An earlier trace recorded a channel and syncpoint release
after the API-return marker. The final test leaves a 100 ms
idle interval before its boundary marker and accounts for
any completions in that interval. Its net ioctl counts
qualify ordinary fixed-workload teardown in a live process.
Backing-object identity and cleanup after unresolved work
require separate evidence.

### Identity-checked VA session teardown

`vaapi-session-churn-identities-20261207/` repeats the
12-round same-display AVC transcode. The live observer records
GEM handle creation, PRIME imports, GEM close, channel map
and unmap, channel open and close, and syncpoint allocation and
free. The checker pairs identities on the fixture's single
DRM file, distinguishes numeric ID reuse by generation, and
verifies that each map refers to a live GEM and channel.
Every measured session began and ended with the exact
warmup identities. After display teardown no tracked
identities remained. The independent raw ioctl trace
agreed with the successful event counts for every thread
and request. The encoded output digest stayed constant and
the kernel logged no media faults.

Offline controls rejected both a replacement of a retained
syncpoint under the same numeric ID and an observer trace
missing a balanced channel open and close pair. This run
checks the normal userspace-visible lifetimes. In-kernel
references after unresolved work and physical DMA-BUF
reclamation need separate evidence.

### VA ID destruction during a pending VIC copy

`vaapi-cancel-pending-copy-20261207/final/` records eight
1920×1080 NV12 identity copies across separate VA display
lifetimes on the installed Xavier kernel. Each observer
poll used the actual threshold returned by a successful VIC
submit and sampled it with a zero timeout. The threshold
was still pending both before and after destroying the
parameter buffer, context and both surface IDs in all eight
rounds. The caller retained one destination DMA-BUF FD and
verified all 3,110,400 visible bytes per round after display
termination. The trace shows eight ordinary VIC jobs and
the kernel journals record no media faults. The ordinary
NV12 PRIME2 control also passed with the observer unarmed.

The driver was allowed to finish submitted work. The test
checks normal teardown while the engine is active and the
lifetime of the retained export. It does not establish
retirement after timeout or identify underlying allocations
still present after the final FD closes.

### One-pass VIC retile for aligned AVC transcodes

`h264-vic-retile-20261207/final/` compares both routes using
12 decoded 1280×720 AVC Baseline frames. The fused pass reads
the NVDEC block-linear layout and writes the NVENC block-linear
layout with one VIC job. Its complete allocation, including
normal 16/128 padding, matched the staged detile-and-tile
control byte for byte. An independent detile matched all
visible samples in the decoded reference.

`h264-vic-retile-20261207/integrated/` compares the candidate
and the existing `3152315` staged driver through stock libva
and the FFmpeg API. Packet digests match at progressive
320×240, 1280×720 and 3840×2160. The same-size aligned
cases use one VIC job per frame with the candidate, down
from two. The 1920×1080 fixture has a cropped coded extent
and uses two VIC jobs on both drivers. NVDEC and NVENC
submission counts match in all four comparisons. All 26
host tests passed and the live logs show no media faults.

Four alternated untraced 720p pairs ran from process launch
through two complete 336-frame sessions and teardown. The
median was 6.702 s with staging and 5.863 s with the fused
retile, equivalent to 100.3 and 114.6 frames per second
over the complete process. Every encoded packet digest
matched. This measures same-size AVC on the tested board
and leaves scaled transcode performance as a separate case.

### Single-pass retile for cropped 480p and 1080p AVC

`h264-cropped-retile-20261207/` compares the revised staged
driver to `a8b269a` with the same libva and FFmpeg API fixture.
The 854×480 and 1920×1080 decode surfaces have right and
bottom macroblock padding respectively. VIC crops the
visible rectangle while converting directly into the
encoder's tiled workspace. Both fixtures use one VIC job
per frame and match their prior encoded packet digests.
The separate 3834×2150 cropped UHD control keeps two VIC
jobs per frame because the encoder requires explicit coded
padding. It also matches the prior encoded digest. NVDEC
and NVENC job counts match in all cases, the kernel logs
record no media faults, and all 26 host tests pass.

### Latest staged Go-VOD regression and B-picture disconnects

`govod-cropped-retile-regression-20261207/` records the
`028f5bc` driver paired with a pinned Go-VOD daemon and FFmpeg.
The combined module passes boundary checks for 31 exposed
profile and entrypoint pairs under the submission guard.

In `run/`, five 480p HLS requests covered late, backward,
forward and end-of-file playback. Each produced 48 AVC
frames and stereo AAC. Progressive playback gave all
336 frames and stereo AAC with matching initial AVC
parameter sets. First media arrived at 1.098 seconds. The
scaled progressive path completed 336 NVDEC, 672 VIC and
336 NVENC jobs.

The first disconnect run found that its first MP4 fragment
included the reference at presentation timestamp 25 before
a B picture at timestamp 24 carried by a later fragment.
The archived frame at timestamp 25 matched the retry
exactly. The corrected verifier compares encoded packet
prefixes in decode order and compares the complete decoded
frame set at matching presentation times. Both archived
series pass that verifier. In the live rerun, each worker
exited about 51 ms after disconnect. All three prefixes
matched 24 encoded packets and 24 decoded frames, and the
same-client retry delivered 336 frames with stereo AAC.
Its worker again recorded 336 NVDEC, 672 VIC and 336 NVENC
jobs. No media fault was logged during these runs.

### Fused tiled scaling to encoder-shaped NV12

`h264-vic-tiled-scale-20261207/final/` records twelve
progressive 1280×720 AVC frames scaled to 854×480 on Xavier.
One VIC pass wrote the NVENC-shaped block-linear allocation.
The reference used VIC to scale to linear NV12, followed
by the existing VIC encoder upload. All bytes of both
allocations matched, including padding. An independently
detiled readback matched every visible Y and UV byte of
the staged scale. The same-size control and the original
decoded software comparison both passed. The invalid-mode
control submitted zero jobs. All 26 native tests passed,
and the live windows show no media faults.

The result qualifies the VIC conversion for this geometry.
Go-VOD's scaled path still needs explicit output-layout
negotiation and a test of NVENC consuming the scaled tiled
buffer before a throughput comparison.

### WAIT_SYNCPT in the stock VA AVC-to-VIC path

`vaapi-worker-syncpoint-20261207/` records a staged
module using a normal FFmpeg VA decode, 854×480 scale
and encode. It verified two naturally queued VIC
absolute waits across 12 decoded AVC frames. The trace
matches both waits to the accepted NVDEC syncpoint IDs
and thresholds. The emitted AVC matched the synchronous
driver byte for byte. All 26 native tests passed.

The latency harness pinned FFmpeg and its worker to one
Xavier CPU. Three alternated pairs per load condition
used 336 frames each, comparing each video packet's
payload through an aggregate digest. On the idle test
core, packet-gap p95/p99 were 9.33/10.80 ms for control
and 9.25/10.56 ms for candidate. With a CPU contender on
that core, they were 14.30/14.96 ms for control and
13.92/14.86 ms for candidate. Loaded per-pair p99
changes were mixed. The run supports functional use,
while the tail difference is small at this queue depth.
The experiment did not load all CPUs or count early
submits during the untraced timing runs.

### Explicit encoder usage hints for scaled AVC

`vaapi-encoder-vpp-hint-20261207/` records the same
FFmpeg VA hardware decode, 854×480 scale and AVC encode
with and without a test adapter supplying
`VPP_WRITE | ENCODER`. The 12-frame unhinted run used
12 NVDEC, 24 VIC and 12 NVENC jobs. The hinted run
used 12 jobs on each engine and emitted byte-identical
encoded AVC. A simultaneous explicit linear modifier
kept 24 VIC jobs and the same packets. The live kernel
journals record no media faults, and all 26 native
tests passed.

Read/write PRIME exports succeeded and matched the
unhinted scaled pixels. The writable control used one
VA surface and the same exported DMA-BUF inode over
four measured frames. In each frame the expected first
luma byte was present before the write, and the next
readback differed only by the one-byte modification.
This verifies new VPP contents and client writes through
the same exported object.

Three 336-frame 720p-to-480p timing pairs used the same
driver and client, changing only whether the pool received
the usage hint. With FFmpeg and a competing task pinned
to one core, packet-gap p95/p99 were 14.30/16.01 ms without
the hint and 12.99/13.80 ms with it. Median duration from
launch to the last packet was 3.967 versus 3.558 seconds.
Median first packet was later at 236 versus 201 ms.
The test adapter is separate from production Go-VOD.

### Go-VOD using the FFmpeg encoder-output option

`ffmpeg-vpp-encoder-hint-20261207/` records the clean
full-client build with `scale_vaapi=...:encoder_output=1`.
The patched client exposes the option with a false
default. The short VA trace records the combined usage
attribute value `0x0a` on the NV12 output pool.

The loopback Go-VOD runs use the same patched FFmpeg,
daemon, driver and AVC/AAC source. The unhinted
progressive worker uses 336 NVDEC, 672 VIC and 336 NVENC
jobs. The hinted worker uses 336 jobs on each engine.
Both responses decode all 336 frames and stereo AAC
and match byte for byte. Their first media times were
1.227 and 1.212 seconds, with complete responses at
6.030 and 5.439 seconds in this pair.

The hinted HLS run passes late, backward, forward and
EOF playback, and all five checked 48-frame segments
with stereo AAC match the archived controls byte for
byte. The live kernel logs record no media faults.
Hardware traces archived to bunnybox have local
`drm-archive.location` and `drm-archive.sha256` records.

### Stock Jellyfin FFmpeg in the published Go-VOD image

`go-vod-upstream-package-20261207/` records the ARM64
`radialapps/go-vod` image with manifest digest
`sha256:e1505529be550baf07b36993437d4d7a089e30dfb868371a850107b5596bacda`
and its unmodified `jellyfin-ffmpeg8 8.1.3-1-trixie` package.
The package defaults to the VA fast-scaling hint. Twenty-four
NV12 frames produced with fast and HQ matched the earlier HQ
control. The container tests used driver commit `2c09ce4` and
Go-VOD commit `c31ecbd` on Xavier NX with kernel
`7.3.1-200.xavier2.fc45.aarch64`.

The standard HLS and MP4 run required hardware jobs from every
worker. The concurrent MP4 run submitted overlapping jobs for
5.47 seconds. Each worker submitted 336 NVDEC, 672 VIC and
336 NVENC jobs. Both responses decoded all 336 frames with
matching pixels and timestamps and included stereo AAC.

The image's original startup script downloaded a byte-identical
Go-VOD binary from the isolated Nextcloud fixture. The daemon
passed its Nextcloud-backed health check and the HLS and MP4
playback gates. The startup run records 687 NVDEC, 1303 VIC and
648 NVENC jobs across HLS workers and 336, 672 and 336 for MP4.
The test used a permissive SELinux host and a loopback origin.

### Recovering playback in the stock Go-VOD image

The `container-*-truncated` and `container-*-cancel` runs in
`go-vod-upstream-package-20261207/` keep the published image,
stock Jellyfin FFmpeg, VA module, and AVC/AAC source fixed.
Only the Go-VOD binary downloaded by the image's startup script
changes between baseline `c31ecbd` and candidate `abdb7d0`.

The baseline serves the shortened 29-frame HLS segment with
HTTP 200 and closes the shortened 144-frame MP4 response as
a successful body. With `abdb7d0`, the affected HLS segment
returns an empty HTTP 408 and its worker exits. The original
client receives full 48-frame segments for the retry, backward
seek and clean EOF. The first completed segment is byte-identical
after recovery.

The candidate aborts the committed HTTP 200 progressive body
after 144 decodable frames. Five earlier fragments and all
144 timestamps match the original client's successful hardware
retry, which contains 336 frames and stereo AAC. The retry
uses 336 NVDEC, 672 VIC and 336 NVENC jobs.

With either daemon, each of three cancelled MP4 workers exits
within 0.051 seconds as sampled by the test. All 24 delivered
packets and decoded frames per cancellation match the full
retry. The kernel logs show no media-engine faults during
these cases.

### 8K playback in the published Go-VOD image

The stock Jellyfin FFmpeg runs in
`go-vod-upstream-package-20261207/container-8k-*` use the
336-frame 7680×4320 Main10 source and a 480p AVC rendition.
With Go-VOD `abdb7d0`, two cold progressive requests use one
input decoder thread each. First media arrives at 4.632 s and
4.652 s. Both responses finish by 21.185 s with matching frames
and timestamps and stereo AAC. Hardware submissions overlap for
18.54 s, with 336 NVDEC, 672 VIC and 336 NVENC jobs per stream.
Available host memory is 3,524 MiB at start and reaches
2,115 MiB, with 99.5 MiB of gross swap-outs during the sample.
The kernel journal records no media-engine faults.

The first HLS late seek returns HTTP 408 at 11.903 s, including
frame probing, and succeeds 0.479 s into the retry. The worker
continues to make hardware progress through the request timeout.
Go-VOD's `danhansen/hls-large-source-wait` branch records commit
`74382ad`, which doubles the media-segment HTTP wait only when
VA-API is requested for an input above 4096 pixels on either
axis. Direct mode, init waits and the stalled-worker watchdog
keep their existing limits. A fake-clock unit test in `09e2a7d`
delivers a segment after the ordinary deadline, with the Go
race checks passing.

The candidate sweep serves all five HLS segments on the first
attempt, with the late seek at 7.947 s. Each segment is byte-identical
to the baseline response. This board run remains within the old
wait budget, so it demonstrates compatible output and the unit
test verifies delayed publication. The longer server deadline
does not change the independent hls.js fragment deadline.

### Stock Jellyfin codec replay and HEVC VUI

`stock-codec-replay-20261207/` records the ordinary
`jellyfin-ffmpeg8 8.1.3-1-trixie` build from the published ARM64
Go-VOD image, with a fresh combined VP8 and VP9 RTC driver.
The input and module hashes, individual commands, engine traces,
and oracle comparisons are stored with the run.

The AVC, HEVC Main12, fixed-resolution VP8 and VP9 samples
match stock software pixels exactly. The MPEG-2, MPEG-4 Part 2,
VC-1 and baseline JPEG samples match the archived qualified
reference pixels. All eight cases have NVDEC or NVJPG job
evidence. The AVC run outputs 12 pictures after 18 decode
submissions because the input and decoder can read ahead.
The short AVC High, VP9 CQP/CBR/VBR and MJPEG encodes each
submit 12 hardware jobs and match the prior decoded frame
digests.

The older client supplies HEVC VUI restrictions that the
original driver rejects before NVENC submission. The native
SPS now preserves the one supported tuple from that client.
The driver still rejects tighter motion-vector limits and
non-IDR parameter changes. Main I/P, Main with B pictures,
and Main10 with B pictures each produce 12 stock-client hardware
encodes and independently decoded pictures. All three emitted SPS
records preserve the requested aspect, timing and restriction
values. The separate libva probe checks exact reconstructed
pictures, including both accepted and rejected SPS changes.
[H.265 VUI semantics](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.265-201304-S%21%21PDF-E&lang=e&type=items#page=308)

### VIC padding and VP8 aspect changes with stock Jellyfin

`vic-padding-20261207/final/` records native opaque-black NV12
padding into a private VA surface. The output target covers the
canvas and VIC slot zero covers only the even-aligned inset. The
Xavier probe prefilled the canvas and then checked every visible
luma and chroma sample. Both full-range and limited-range black
match exactly. Odd offsets, transparent composition and export
after `vaRenderPicture` are rejected. The existing transfer, crop
and rotated-picture checks pass, as do all 26 native tests.

The stock Jellyfin package fails when its software-decode and
VA-encode pipeline tries to auto-insert a software scaler after
a source resize. Disabling its output autoscaler fixes the tested
same-aspect change, but a change in aspect still produces an
incompatible encoder surface. A fixed square-pixel canvas with
even-aligned hardware padding keeps the rendition dimensions
stable.

Go-VOD `c431b50` on `danhansen/vaapi-vp8-fixed-canvas` uses that
canvas and reports its displayed dimensions in the master
playlist. The final three runs under
`go-vod-upstream-package-20261207/container-vp8-final-*` exercise
the original image entrypoint, a same-aspect change, a mixed-aspect
landscape change and a mixed-aspect portrait change. Every HLS
worker uses VIC and NVENC and no NVDEC. Each progressive output
contains 336 square-pixel AVC frames and stereo AAC. The HLS
master and coded frames agree on 854×480 for both landscape
fixtures and 480×854 for portrait. The landscape and portrait
mixed-aspect progressive runs each submit 840 VIC and 336 NVENC
jobs. The same-aspect run submits 1008 VIC and 336 NVENC jobs.
There are no media-engine faults in the journal windows.

This deployment uses the default VA module and a software VP8
decoder. Hardware VP8 resize still uses the opt-in driver and a
VP8-resize-aware FFmpeg frontend.

### AVC and HEVC lifetime replay on the current display worker

`current-driver-retirement-20261207/` checks the `d519530`
module. The AVC-only run records 24 measured rounds with
identical packet hashes and a stable open-FD count. Its raw
trace balances 1,052 NvMap allocations and GEM acquisitions,
2,952 channel mappings, 54 channels, and 51 syncpoints
through display exit.

The strict mixed run reuses a single VA display across one
warmup and 12 measured rounds. Each round completes one
12-frame AVC session and one 24-frame weighted-B HEVC Main10
session. It releases both codec contexts and their pools and
checks the output packet hashes separately. Both hashes and
the count of 10 open descriptors stay constant after warmup.
A separate control rejects an AVC fixture supplied as HEVC.

Each measured mixed round balances 116 NvMap allocations and
GEM acquisitions, 319 mappings, four channels and four
syncpoints. The same retained object generations are present
at every idle boundary. No tracked identities remain after
display teardown. The raw trace accounts for 1,510 NvMap
allocations and GEM acquisitions, 4,149 mappings, 56 channels
and 53 syncpoints through final closure. All observed
successful resource events agree with strace by thread and
request. The kernel windows show no media faults. These are
userspace ownership checks. A fresh kernel-wide DMA-BUF
inventory requires privileged access.

The same driver revision passed the pinned Bunnybox
AddressSanitizer/UndefinedBehaviorSanitizer and ThreadSanitizer
runs. Each configuration passed all 26 host tests and 100
repetitions of the VP9 worker test. Full logs are available under
`current-driver-retirement-20261207/sanitizers/` and in
`bunnybox.lan:Projects/build-scratch/tegra-sanitizers-d519530/`.

### Recovery after both allocation paths fail

`vpp-allocation-retry-20261207/` injects `ENOMEM` at the NvMap
allocation and native GEM creation calls for one VPP destination.
Surface synchronization and readback both return an allocation
error. No job is submitted while the test fault is armed. The same
VA context, source and destination subsequently produce an exact
NV12 image with one VIC submission. The raw trace balances five
NvMap handles, four GEM handles, four mappings, four channels and
one syncpoint through exit.

In `go-vod-upstream-package-20261207/container-allocation-fallback/`
the stock Jellyfin FFmpeg receives 12 test-local allocation failures
across the three accelerated frame-probe combinations per rendition.
Go-VOD selects software decode and encode for HLS and progressive
MP4. All HLS seeks produce 48 decodable video frames with stereo
AAC per segment, and the progressive response produces all 336
video frames with stereo AAC. The engine trace contains no
submissions during the fallback test.

The existing blocked-submission test still passes. The separate
`container-allocation-recovered/` run restores hardware scaling and
encode in every worker, with 336 NVDEC, 672 VIC and 336 NVENC
submissions in the progressive worker. No media faults appear in
the journal windows. The allocation failures are synthetic and
confined to the fixture processes.

### Fresh ARM64 Runtime stages at 3a2b0e4

`runtime-release-3a2b0e4/` contains verified compressed
CMake Runtime stages, module and archive SHA-256 manifests,
the Git revision, toolchain image identifier and build logs.
The builds use the pinned GCC 13 toolchain. The combined
stage builds libvpx from the read-only source rather than
using an existing archive. It contains the libvpx license
and patent notice.

The unpacked default module matches the previous qualified
runtime byte for byte. Both installed checks verify one public
libva init symbol and the advertised bounds with submissions
blocked. The default build exposes 30 pairs and VP9 rate mask
0x10. The combined build exposes 31 pairs and rate mask 0x16.
Each module independently decodes 12 exact Main12 P012 frames.

The combined stage decodes all 36 VP8 pictures exactly across
both size changes with the patched client and four decoder
threads. Concurrent VP9 CBR and VBR on a shared VA display
each deliver 480 decoded pictures at 509,834 and 301,270
bit/s against 500,000 and 300,000 targets. The final diagnostic
run records 11.32 seconds of overlapping submissions.

Two earlier observer runs generated the same IVF files byte
for byte, while each had a pre-submit capture that disagreed
with the encoded Q index. The completed run independently
captures the read-only setup after the hardware fence. All
960 setups match the VP9 stream quantizers and loop-filter
fields, and the firmware completion QP matches the stream's
quarter-scale Q index. The run counts differences between the
pre-submit and post-fence snapshots. No driver code changed
between these three runs.

### Partial NVDEC acquisition failures

The host fault suite denies syncpoint allocation and the third
channel map in separate AVC decoder constructions. It verifies
no submission and an empty ledger for GEM handles, mappings,
channels and syncpoints after each failure, then successfully
decodes and releases a picture using the same DRM file.
The targeted AddressSanitizer and UndefinedBehaviorSanitizer
run passes in
`bunnybox.lan:Projects/build-scratch/tegra-vaapi-acquisition-gate-20261207/verified.log`.

### Matched Host1x waits at multiple stream counts

`wait-syncpt-sweep-20261207/` holds the current Runtime
module and a control with only the early NVDEC-to-VIC
selector disabled. Both run in the same pinned ARM64 Go-VOD
image with its stock Jellyfin FFmpeg. The archived control
diff, image digest, input and module hashes and commands
identify both arms. Comparisons use one MP4 media fragment
per encoded packet, checking every packet payload.

The stock 720p MP4 comparison outputs identical payloads
at one, two and four streams with idle or loaded CPUs and
at two and four streams with a paced reader. Independent
readers deliver 116–120 out of 120 packets while the paced
reader remains active. The separate trace covers 2,900
candidate VIC jobs and observes no absolute waits in this
workload. Its timings are therefore a comparison of the two
driver builds rather than a measure of Wait Syncpoint gains.
Per-core counters show all six cores busy throughout each
loaded telemetry trial. The lowest host available memory in
the original sweep is 2,745 MiB. Per-worker RSS peaks and
device-wide memory samples are recorded separately.

The same stock package issues two matched hardware waits
when replaying the archived 12-frame AVC Annex-B fixture.
With the repeated fixture, the traced one-, two- and
four-stream sweeps match 40 candidate VIC waits to earlier
accepted NVDEC syncpoint IDs and thresholds across 885
decoder jobs. The control has zero such waits. All outputs
match. For the untraced repeats, aggregate rates are medians
of three trials and p99 values pool packet delivery gaps:

| AVC Annex-B, CPU loaded | Control fps | Candidate fps | Control p99 | Candidate p99 |
|---|---:|---:|---:|---:|
| One stream | 69.9 | 62.3 | 25.0 ms | 29.0 ms |
| Two streams | 102.1 | 97.2 | 42.5 ms | 67.3 ms |
| Four streams | 166.2 | 165.4 | 115.4 ms | 79.0 ms |

For ordinary AVC MP4 at four, six and eight idle streams,
the control medians are 400.9, 464.4 and 488.2 fps. The
candidate medians are 417.4, 455.9 and 511.6 fps. The
median uses two repeats per count, and the packet-gap
tails rise as stream count increases. No media faults
appear in the recorded kernel windows. A paced playback
reader demonstrates independent delivery under backpressure.
Progress with a deliberately pending GPU dependency and
kernel-backed retention during unresolved DMA remain
separate checks.

### Independent engine progress with a pending VIC wait

`vic-pending-independent-20261207/` records a private
CPU-releasable Host1x syncpoint on the Xavier kernel.
The probe first observes a private threshold change from
pending to signaled. A separate guardian then owns the
release of the next threshold, opening the test gate on
request or at its configured 150 ms deadline. The VIC
producer waits on the gate and the dependent VIC job uses
the threshold returned by the accepted producer submit.
The raw ioctl and observer traces match both waits and
both CPU increments.

In three untraced repeats, an independent third VIC
channel accepts its fill while the gate remains pending.
The fill completion is observed after the guardian releases
the gate at its deadline. The observed times for that
independent fill are approximately 150–165 ms. All three
VIC outputs match their solid-color references.

In three other repeats, NVJPG submits and completes an
independent JPEG decode while the same VIC dependency stays
pending. The decode takes approximately 4–8 ms without
tracing. The guardian releases explicitly afterward, and
both VIC fills and the decoded JPEG match their references.
The separate traced runs preserve the same ordering. The
kernel journal contains no media-engine faults.

### First-fragment HEVC playback in stock Jellyfin

`hevc-stock-container-20261207/` checks the staged default
driver from the 3a2b0e4 Runtime archive with the published
ARM64 image and its unmodified Jellyfin FFmpeg. Main CQP
I/P and Main10 VBR with B pictures each encode 48 frames
to MPEG-TS, ordinary MP4 and fragmented MP4 over a pipe.
All six outputs use 48 NVENC submissions each. The native
decoder records matching visible frames and timestamps at
24 fps across the three muxers for each profile. Both MP4
outputs per profile have an `hvc1` sample entry with the
MPEG-TS VPS, SPS and PPS in `hvcC`.

For both profiles, the initialization and first media
fragment alone decode 12 pictures matching the corresponding
prefix of the full file. The existing Fedora 9.0.2 acceptance
command also passes the new independent-fragment check.
No media-engine faults appear in the kernel windows.

### Stock Jellyfin HEVC 4:4:4 encode and playback

`hevc444-stock-container-20261207/` uses the default
ARM64 Runtime archive and unmodified Jellyfin FFmpeg
8.1.3-1-trixie. Main 4:4:4 CQP and Main 4:4:4 10 VBR
with B pictures each complete 48 hardware encodes in
TS, MP4, and pipe-based fragmented MP4. The native
decoder reports the expected 4:4:4 depths. The MP4
outputs contain identical parameter sets, decoded
pictures, and timestamps relative to the TS control.
Each initialization and first fragment independently
decodes its first 12 pictures. The same checks pass
with Fedora's FFmpeg through the `--444` test variant.

`go-vod-upstream-package-20261207/container-44412-*`
qualifies the default driver's 12-bit 4:4:4 input
through the published image's Go-VOD startup path.
All five HLS seeks return 48 decodable AVC pictures
with stereo AAC. The single and dual progressive
runs each return all 336 pictures per request with
stereo AAC. All three complete MP4 files are
byte-identical. Each progressive worker uses 336
NVDEC, 672 VIC and 336 NVENC submissions, and the
simultaneous workers overlap for 5.26 s. The kernel
journals contain no media-engine faults.

### Stock Jellyfin HDR10 fallback and CPU filter threading

`hdr10-stock-tuning-20261207/four-axes/` repeats the HDR10
decode and encode matrix in the published Go-VOD ARM64 image
using its unmodified Jellyfin FFmpeg 8.1.3-1-trixie and the
default driver from the 3a2b0e4 Runtime archive. All four
outputs independently decode 12 limited-range BT.709
pictures. The software/software, software/VA, VA/software
and VA/VA engine counts (NVDEC/VIC/NVENC) are 0/0/0,
0/12/12, 12/12/0 and 12/24/12. For each encoder, the two
input decoders produce matching visible-frame digests.

`go-vod-upstream-package-20261207/container-hdr10*` uses
the stock entrypoint to exercise HDR10 HLS seeks and
progressive AVC/AAC playback with the Go-VOD CPU tone map.
Go-VOD falls back after the VA/OpenCL probe process exits
with SIGSEGV. NVDEC and NVENC still process every
progressive picture. The portrait run uses VIC transpose
and verifies that the output carries no rotation metadata.
Both orientations decode 336 pictures in the progressive
file and 48 in each of the five independently playable HLS
segments. The visual and audio output files are byte-identical
with the default filter thread policy and with
`GO_VOD_CPU_TONEMAP_THREADS=4`. The cap is an opt-in Go-VOD
setting from 7fd6235 applied to each CPU tone map worker.

| Progressive case | Default first media (s) | Four threads first media (s) | Default EOF (s) | Four threads EOF (s) |
| --- | ---: | ---: | ---: | ---: |
| Landscape | 4.935 | 5.046 | 29.118 | 26.616 |
| Portrait | 6.096 | 4.950 | 34.523 | 26.415 |
| Two landscape streams | 5.630–5.674 | 5.334–5.380 | 29.871–29.963 | 29.001–29.171 |

The portrait default run retries three first-attempt 408
responses. With four threads all five return on the first
attempt. The simultaneous runs share the same Go-VOD
binary and overlap in hardware for 26.90 s with the
default and 26.10 s with the cap. Each worker submits
336 NVDEC, 672 VIC and 336 NVENC jobs. Host minimum
available memory was 3,443 MiB versus 3,692 MiB, with
40 versus zero pages swapped out across the two sampled
windows. This is one sequential pair and measures the
whole host. It establishes no isolated worker memory
savings. The captured kernel window has no media-engine
fault or OOM kill matching the acceptance diagnostics.

`hdr10-stock-tuning-20261207/` also records a direct
96-frame benchmark with the same CPU filter graph. The
default runs take 8.968 and 7.158 seconds. Four threads
take 5.421 seconds and produce an identical bitstream.
Fusing the two zscale operations without setting the cap
takes 7.259 seconds and also produces an identical
bitstream. The application keeps the existing filter graph.

### Repeated mixed AVC and HEVC hardware transcodes

`mixed-stock-ts-final-20261208-KRvOuy/` uses Jellyfin FFmpeg
8.1.3-1-trixie from the published Go-VOD image and the default
3a2b0e4 Runtime module on kernel 7.3.1-200.xavier2.fc45.aarch64.
It compares three serial controls to eight concurrent batches
of AVC to AVC Main, AVC to HEVC Main VBR with B pictures, and
12-bit 4:4:4 HEVC to AVC Main. All three paths scale to
854×480 NV12 and write MPEG transport streams.

All 24 concurrent workers independently decode 96 pictures.
Their frame hashes and timestamps match their respective
serial controls. Each HEVC output contains 60 B, 32 P and
four I pictures. Every worker submits 96 NVENC jobs and
processes video through NVDEC and VIC. The three workers in
each batch have a common NVENC submission window of
1.449–1.880 seconds, with 70–94 successful submissions per
worker inside that window. These times come from observed
submit ioctl returns.

Across all 27 workers, successful DRM acquisition and release
counts balance per worker for GEM handles, channel mappings,
channels and syncpoints. The aggregate counts are 6,377,
29,595, 162 and 81 pairs, respectively. No known media fault
or OOM signature appears in the recorded kernel window.
These traces cover normal worker completion and userspace
release calls. Physical buffer retirement has its own gate.

### VP8 resolution changes in FFmpeg, Jellyfin and Intel iHD

`vp8-upstream-audit-20261208-ihogD8/` keeps the published
Go-VOD image's Jellyfin FFmpeg 8.1.3-1-trixie control, the
Xavier results and an independent Intel control. On the
VP8-enabled Xavier module, the stock Jellyfin client decodes
12 fixed 320×240 frames accurately. With a 320×240 to
1280×720 transition it submits the larger frame to the
original context, receives VA_STATUS_ERROR_INVALID_PARAMETER,
and stops after the same 12 frames. Software decode returns
all 36 reference frames. The libva API describes the context
dimensions as the coded picture width and height.
[VA context API](https://intel.github.io/libva/group__api__core.html)

Stock Fedora FFmpeg 9.0.2 on the Alder Lake Iris Xe with
Intel iHD 26.3.5 also uses one VA context through the
transition. It reports success and emits all 36 frames.
Every frame in the 1280×720 segment differs from the software
reference. When the same segment is opened at 1280×720,
all 12 match. Both 320×240 segments also match. This confirms
that accepting the call can hide incorrect output.

The prior patch moved the macroblock-allocation check before
the flush. That handles the existing 12-frame segments, but
fails when a stream changes dimensions on frame two with
two, four or automatic decode threads. A new worker can have
the established format and dimensions before it has its own
macroblock allocation. The revised patch marks the successful
dimension update itself as the trigger to renegotiate.
The pinned upstream and Jellyfin snapshots both retain the
post-flush allocation check. The revision applies cleanly
to both snapshots.
[Original FFmpeg change](https://github.com/FFmpeg/FFmpeg/commit/eb6bb8f32fdc9be89cce65869dce9dd950e91be2)
[Earlier Intel report](https://github.com/intel/media-driver/issues/317)
[Resolution-change discussion](https://ffmpeg.org/pipermail/ffmpeg-devel/2019-June/245078.html)

The revised FFmpeg 9.0.2 build on Xavier passes both
transitions with one and 12 pictures per size. All eight
runs (one, two, four and automatic decode threads for each
fixture) create three VA contexts and match the software
pixels and timestamps. A fixed-size four-thread run uses one
context and matches the 12-frame control. The Intel control
used the stock binary. The published Go-VOD path continues to
use software VP8 decode with the default VA module.

### Installed driver in the stock Go-VOD image

`stock-go-vod-image-20261208-iv3ZO0/` records the new
[the archived container recipe](https://github.com/danhansen/tegra-vaapi/blob/33e85e1/packaging/go-vod/Containerfile) and the exact ARM64 Runtime
inputs. Restaging with the libvpx notices preserves both
qualified modules byte for byte. The default stage includes
the vendored license for the VP9 probability tables. The
combined stage retains its matching license and patent notice.

Two independent builds in `final/` use the same parent
manifest, Runtime stage, metadata and timestamp. Both produce
local image ID `7a92d2b54c0d40ac900c1089bf707e9ce7579ea1e42fbf270cbbfc13d4c3928e`.
The child retains the parent's three layers and adds one.
FFmpeg, ffprobe and the entrypoint match the parent's hashes.
The packaged module matches SHA-256
`603d5596b6acfd901852be13b98febf889023e7de99d3dba32feb8c74b0e0b96`,
and its dependencies resolve in the image.

A direct FFmpeg run selects the baked module using the image
environment and reads back 48 AVC frames that match the software
control. The Go-VOD fixture serves the pinned test daemon to the
stock entrypoint. AVC HLS and progressive MP4 pass with stereo
AAC, including all 336 progressive frames. The two simultaneous
12-bit 4:4:4 HEVC inputs each return 336 matching progressive
AVC frames with stereo AAC. Each worker submits 336 NVDEC,
672 VIC and 336 NVENC jobs, with 6.53 seconds of overlap.
These tests use the packaged driver with the render node and
NvMap exposed. The test kernel window contains no matched
media fault or OOM signature.

### NVJPG terminal stuffing and concurrent JPEG/video playback

`jpeg-video-stock-20261208-I3V7Mb/` reproduces a decode
completion error while stock Jellyfin FFmpeg processes a valid
baseline MJPEG sequence. It reaches the encoder as a failed
dependency through VIC. Software decode with the same MJPEG
input followed by VA encode completes 24 output pictures.
Changing the hardware-scaling destination height from 360 to
368 leaves the problem intact.

In `report-360.drm`, NVJPG decode jobs 324, 354 and 511
complete with both error words zero. Each compressed scan
ends in `FF 00` immediately before EOI, and the status byte
count is exactly one smaller than the submitted scan size.
The other captured decode jobs report the full scan size.
The seven captured encode completion records have valid
byte and MCU row counts. The decoder now accepts the observed
one-byte difference for that terminal escape sequence and
retains the other completion checks.

The rebuilt driver directly decodes the first 24 images
within one code value of the stock software IDCT in every
plane. That comparison includes frames 6, 7 and 11 with
terminal stuffing. The complete 144-image fixture has 36
such frames. All four concurrent batches decode and encode
144 JPEG pictures with NVJPG, scale with VIC, and independently
decode their output to exactly the serial frame hashes.
Each AVC worker uses NVDEC, VIC and NVENC and matches its
isolated 144-frame control. The common submission windows
span 2.155–2.337 seconds, with 30–34 NVJPG and 144 NVENC
submissions observed in each. No media fault or OOM
signature appears in the recorded kernel window.

For the four alternating trials, median video worker elapsed
time changes from 2.228 to 2.296 seconds. Within-trial p99
NVENC submission gaps are 18.5–23.4 ms alone and 29.4–37.8 ms
alongside JPEG processing. These are ioctl submission
intervals and FFmpeg worker runtimes. The test has no
browser or transport latency measurement.

### Cacheable NVJPG plane readback

`jpeg-copy-profile-20261208-xyy8TI/` isolates the gaps seen
during the JPEG/video overlap test. In the 24-picture syscall
trace, a representative frame spends about 15 ms between
the luma read sync calls and 87 ms between the chroma read
sync calls. The surrounding buffer and completion calls
return within a millisecond. The CPU is reading the decoder's
native planes and writing the semiplanar VA target in these
intervals.

The driver now uses its cacheable NvMap readback policy for
the native JPEG planes. A separate traced run shows 18 of
44 successful NvMap allocations switching from write-combined
flag 0x1 to cacheable flag 0x3. The other flag bits and
IOVMM heap policy match the control. Explicit DMA-BUF read and write sync
calls bracket the CPU copy.

| Workload | Write-combined elapsed time | Cacheable elapsed time |
| --- | ---: | ---: |
| 72-frame 854×480 baseline MJPEG, median of three pairs | 7.248 s | 0.903 s |
| 4094×2174 baseline JPEG | 2.417 s | 0.511 s |
| 4096×4096 baseline JPEG | 4.614 s | 0.941 s |

Every paired output agrees byte for byte in the stock FFmpeg
framehash check, including grayscale, both 4:2:2 orientations,
4:4:4, 16×16 and both large fixtures. The candidate reproduces
the same ARM64 module after the final source edit.

All four JPEG/video batches still match their isolated
controls. The common NVENC submission windows contain
122–127 NVJPG jobs and all 144 NVENC jobs. This compares with
30–34 NVJPG jobs in the earlier run. On the faster build, the
median AVC worker elapses in 2.415 s alone and 2.391 s during
JPEG work. The short trials characterize the tested streams.
The recorded kernel windows contain no matching media
fault or OOM signature.

### Clean 426a321 ARM64 Runtime and stock package replay

`runtime-release-426a321/` contains two clean CMake Runtime
archives from the exact 426a321 Git snapshot. It records
source and dependency hashes, the Bunnybox toolchain image,
and the staged and archived SHA-256 sums. The default module
matches the cacheable JPEG qualification binary byte for
byte. The default and combined stages each expose one public
libva entry symbol and pass their installed capability and
boundary checks. They expose 30 and 31 profile/entrypoint
pairs with VP9 rate masks 0x10 and 0x16, respectively.
Each decodes 12 Main12 P012 pictures that match software.

The packaged default module passes stock Jellyfin decode
replay for AVC, HEVC Main12, VP9, MPEG-2, MPEG-4 Part 2, VC-1
and JPEG. The optional stage also passes the fixed-size VP8
witness. All eight decoded digests match the archived
references with NVDEC or NVJPG submission evidence.
Seven encode runs match their archived software-decoded
frame digests and submit 12 hardware encodes each. The
default image covers AVC High, HEVC Main and Main10 with B
pictures, VP9 CQP and MJPEG. The combined stage supplies
VP9 CBR and VBR.

ASan/UBSan and TSan each pass all 26 host tests and 100
repetitions of the VP9 worker test from the same source
archive. The replay and playback kernel windows contain
no matching media fault or OOM signature.

The local image `localhost/go-vod-tegra-vaapi:426a321-stock`
passes the stock Go-VOD startup and two simultaneous 8K
Main10 progressive transcodes using the driver in the image.
Each output contains 336 AVC frames and stereo AAC and is
byte-identical to the earlier 8K replay. Each worker submits
336 NVDEC, 672 VIC and 336 NVENC jobs. The workers overlap
in hardware for 21.54 s. First media arrives at 5.970 and
5.985 s and EOF at 24.334 and 24.379 s. Host-wide available
memory reaches a sampled minimum of 2,014 MiB and swap-out
rises by 106,335 pages, about 415 MiB at this host's page
size. The earlier replay observed 25,476 pages of swap-out.
These measurements cover all host processes and do not
attribute the change to an individual transcode or driver.

### Host swap attribution during 8K playback

`dual-8k-cgroup-20261208-aEo0QW/` repeats the dual 8K
release-image test with cgroup v2 sampling. The Go-VOD
test scope reaches 1,932 MiB of charged resident memory,
including 1,503 MiB reported as kernel memory at that
sample. Its sampled swap charge stays at zero while the
host records 51,215 swap-out pages, about 200 MiB. The
Nextcloud database gains 58.2 MiB of net swap charge and a
tmux scope gains 47.1 MiB. Other services account for
additional positive and negative changes.

`8k-working-set-20261208-7sKFam/` compares one and two
requests on the same packaged driver and source. All three
MP4 files are byte-identical to one another and to the
previous release replay. Each worker processes 336 pictures
through NVDEC, VIC and NVENC. The two requests' hardware
submissions overlap for 17.90 seconds.

| Sampled quantity | One stream | Two streams |
| --- | ---: | ---: |
| Peak charged resident memory in Go-VOD scope | 496 MiB | 1,514 MiB |
| Peak visible NvMap DMA-BUF logical sizes | 854 MiB | 1,708 MiB |
| Peak sampled swap charge in Go-VOD scope | 0 MiB | 0 MiB |
| Minimum host available memory | 3,129 MiB | 2,202 MiB |
| Gross host swap-out | 0 MiB | 96.5 MiB |

The database gains 56.3 MiB in net swap charge in the dual
run. Cgroup swap-charge deltas measure retained charges.
The host swap counters measure page activity across the
host. These runs explain where swap accumulated during
the observed replays. The earlier uninstrumented 415 MiB
interval has no cgroup attribution. The visible NvMap
sizes measure exported DMA-BUFs found in the test process
FD tables. Charge ownership and sampling times can differ,
so report them separately from cgroup memory.

`tools/sample-media-cgroups` preserves timestamped host
counters and cgroup snapshots alongside the bounded
workload command. Use one hierarchy level or disjoint
cgroups when comparing charges. The final full-ID lookup
was also smoke-tested with a short-lived Podman container.

### Working set of a paused 8K HLS worker

`8k-hls-idle-20261208-UtVcvm/` and
`8k-hls-idle-final-20261208-6VdoMu/` use the packaged
426a321 driver and the qualified Go-VOD daemon. The client
requests segment zero, waits for the normal HLS buffering
goal to stop the worker and then waits eight seconds without
requesting more media. The final test checks the stopped
process against its start time throughout the interval and
requires new NVENC submissions from the same worker after
requesting segment five.

There are zero successful NVDEC, VIC and NVENC submissions
during either idle window. The cgroup sampler sees a constant
755.5 MiB of visible NvMap DMA-BUFs in the first idle window
and 850.3 MiB across 41 live buffers in the second. Final-run
resident cgroup charges range from 1,080 to 1,081 MiB, and
sampled swap charge stays zero. The first run has lower
charged resident memory, 428–430 MiB. Visible DMA-BUF sizes
and resident charges remain separate measurements.

The follow-on requests return decodable 48-picture segments
with stereo AAC in 2.460 and 2.588 seconds. The early and
follow-on MP4s match between runs. In the final run the same
worker submits 69 NVDEC, 138 VIC and 69 NVENC jobs after the
request. The test kernel window shows no matching media
fault or OOM signature.

Go-VOD's HLS pause retains the FFmpeg process and its decoder
pool. Any admission policy that budgets memory across HLS
and progressive workers has to count a paused HLS worker
until its resources are released.

### Normal 8K worker exit and NvMap page-pool accounting

`8k-exit-charges-20261208-CWJ9v1/` repeats the full
8K progressive transcode twice inside one dedicated
systemd user slice. A sleeping keeper preserves the slice
after each worker exits. Its baseline kernel charge is
0.19 MiB. The settled kernel charge is 640.4 MiB after the
first successful transcode and 644.4 MiB after the second.
Only the keeper remains in the slice at these snapshots.
The separate resident file charge grows by about 24.3 MiB
per run.

`8k-cross-slice-retirement-20261208T010420Z/` uses
[`check-8k-transcode-retention`](https://github.com/danhansen/go-vod-jetson/blob/de62af2/tests/vaapi/check-8k-transcode-retention) to run the same workload
in two distinct slices and keep both alive. Each worker
exposes a peak 854.1 MiB of NvMap DMA-BUFs through its
process FD tables. Their complete MP4 output is byte-identical
to each other and the previous 8K release replay.

| Settled kernel charge | First slice | Second slice |
| --- | ---: | ---: |
| Before playback | 0.19 MiB | 0.18 MiB |
| After first worker exits | 200.06 MiB | 0.11 MiB |
| After second worker exits | 133.30 MiB | 400.54 MiB |

The loaded NvMap module reports page pooling enabled and
a limit of 245,109 pages (about 958 MiB with 4 KiB pages).
In the archived R36 code, `nvmap_alloc.c` can return released
IOVMM pages to the pool. `nvmap_pp.c` reuses its available
pages and registers a global shrinker. `nvmap_priv.h` enables
memory-cgroup charging for NvMap page allocation. This makes
pooled backing pages a plausible source of residual kernel
charges. Some of the first slice's charge drops during the
second workload while the keeper is still alive. The
experiments measure charges and their changes, with no
visibility into ownership of individual pooled pages.

This kernel exposes no unprivileged whole-system DMA-BUF
inventory. The read-only debugfs inventory and NvMap pool
counters require elevated access. A matched before/after
kernel inventory remains the gate for individual retirement.
No kernel tuning or module parameter changes were used here.

### Stock Go-VOD 2D delivery from MV-HEVC

`mvhevc-go-vod-20261208-nd6ipI/` uses the packaged
426a321 driver and unchanged Jellyfin FFmpeg from the
stock Go-VOD parent. The fixture generator remuxes the
synthetic 12-picture two-view input repeatedly into one
14-second HEVC track with stereo AAC. Annex B inspection
confirms 336 VCL units in each of layers zero and one.
Running the generator again reproduces the MP4 byte for byte.

A default hardware decode with stock FFmpeg matches the
archived base view across the first 12 pictures. Explicit
stock software view selections match their respective
independent base and dependent view digests. In the
limited hardware decode the client reads ahead, so the
12-picture output includes 18 NVDEC and 13 VIC submissions.

Through the stock Go-VOD entrypoint all five HLS seeks
return on the first attempt. Each segment independently
decodes 48 AVC pictures with stereo AAC. The progressive
MP4 returns 336 AVC pictures and stereo AAC with 336
NVDEC, 672 VIC and 336 NVENC submissions. The first
complete media arrives in 1.928 s and the response ends in
6.920 s. No known media fault or OOM signature appears in
the recorded kernel window.

The fixture qualifies 2D delivery of the hardware-decoded
base view from a two-layer MP4. Apple spatial video adds
metadata to an MV-HEVC track in a QuickTime movie. Camera
metadata and dependent-view hardware decoding have their
own requirements.
[Apple spatial video format](https://developer.apple.com/documentation/ImageIO/Creating-spatial-photos-and-videos-with-spatial-metadata)

### Apple spatial MOV playback and fractional HLS GOP sizing

`apple-spatial-video-20261208-uPL3yJ/` contains the unchanged
`Media/spatial_lighthouse_flowers_waves_short.mov` from Apple's
public compositor sample archive. The MOV signals 1280×1280
Main10 HEVC at 30000/1001 fps, stereo AAC and a timecode track.
Stock FFprobe reports a left primary eye, a camera baseline,
disparity adjustment and rectilinear projection metadata.
[Apple compositor sample](https://developer.apple.com/documentation/avfoundation/processing-spatial-video-with-a-custom-video-compositor)

Stock Jellyfin FFmpeg with the 426a321 driver decodes all
122 presented base-view pictures. The P010 hashes and timestamps
are identical to stock software decode of that view. NVDEC
processes 124 input pictures before presentation filtering.
The dependent-view software selection returns no frames with
the packaged FFmpeg or the pinned native 9.0.2 build. Both
report that PPS ID 1 is out of range for that selection.

The original Go-VOD daemon serves all 122 pictures and stereo
AAC over progressive MP4. In HLS with fixed GOP enabled it
truncates 30000/1001 to 29 fps, passes a 58-picture GOP to
FFmpeg and advertises a third segment that cannot be fetched.
The same FFmpeg package and driver pass with Go-VOD commit
2467b5d. The daemon preserves the fractional probe rate and
rounds the GOP size after multiplying by the segment duration.
The probe schema refresh leaves sibling cache files intact
when the source etag is unchanged.

The committed binary generates 60, 60 and two AVC pictures in
the three HLS segments. Both the segment-zero-first run and
the cold EOF-seek run produce the complete continuous
122-picture presentation timeline. The cold request starts
FFmpeg at two seconds with segment number one and a 60-picture
GOP and returns segment two on the first attempt. The
progressive output is byte-identical to the original daemon's
response. The 24 fps synthetic MV-HEVC fixture still passes
all five HLS requests and full progressive playback.
Go unit and race tests pass. These gates cover the tested
fractional-rate clip and its seek restart. Fixed-GOP
segmentation on variable-rate and long sources requires
separate acceptance. No matching media fault or OOM
signature appears in the recorded kernel windows.

### VFR HLS segment alignment after a cold seek

`vfr-hls-20261208-EK1eOj/` generates a reproducible
1280×720 AVC/AAC fixture with 267 pictures and a deliberate
gap after the six-second seek point. Go-VOD 2467b5d with
timestamp keyframes and the unchanged Jellyfin FFmpeg passes
all seven segments sequentially. Together they match every
source video presentation timestamp.

A fresh client requesting segment four begins encoding at
187/30 s, the first picture at or after six seconds. The
returned segment contains 20 pictures from 8.267 to 10.200 s.
The same segment from the continuous run contains the
15 expected pictures from 8.000 to 9.867 s. The cold
segment omits the first two expected pictures and includes
seven pictures from the following interval. The
`--verify-hls-timestamps` negative control rejects it even
when the test is configured to accept 20 frames.

FFmpeg evaluates the keyframe expression's `t` relative to
the first frame passed to the encoder. The HLS muxer has
its own timestamp origin for periodic cuts. Replaying the
cold command with absolute forced keyframes at 6, 8, 10 and
12 seconds still misses the first expected split. The
muxer skips the eight-second keyframe and first splits at
ten seconds. Combining absolute keyframes with a shorter
1.6-second HLS threshold recovers the exact presentation
timestamps for all four segments in this fixture. This
threshold is a diagnostic setting for the observed restart.
A general fix needs both keyframe and muxer schedules to
honor the source timeline after a seek.
[FFmpeg 8.1 encoder timestamp reference](https://ffmpeg.org/doxygen/8.1/ffmpeg__enc_8c_source.html)
[FFmpeg 8.1 HLS muxer cut condition](https://ffmpeg.org/doxygen/8.1/hlsenc_8c_source.html)

The cold-seek boundary remains open in Go-VOD. The tests
use the unchanged packaged driver and record no matching
media-engine fault or OOM signature.

### Explicit segment timing origin in FFmpeg HLS

`hls-grid-origin-20261208-oHfus5/` contains matched
ARM64 FFmpeg 9.0.2 builds with and without the prototype in
`tools/patches/ffmpeg-hls-time-origin.patch`. The option
`-hls_time_origin` sets the split clock independently of the
first incoming timestamp. The caller passes the intended
start of the first segment in that run. For a seek to
sequence three on a two-second grid, the origin is six
seconds. The encoder separately receives absolute keyframes
at 6, 8, 10 and 12 seconds. The target segment length stays
two seconds.

The unpatched 9.0.2 control already restores the expected
cuts when the VFR fixture's audio supplies the early
timestamp anchor. This version normalizes stream time bases
in the HLS origin calculation. The published Jellyfin
8.1.3 control from the prior test skipped the eight-second
keyframe even when it existed. With audio removed, unpatched
9.0.2 uses the later video origin and still first cuts at
ten seconds. Both tests produce byte-identical output in the
prototype when the option is omitted.
[FFmpeg mixed-time-base fix](https://www.mail-archive.com/ffmpeg-devel%40ffmpeg.org/msg188482.html)
[FFmpeg 9.0 HLS timestamp handling](https://ffmpeg.org/doxygen/9.0/hlsenc_8c_source.html)

With explicit origin enabled, all 267 timestamps match the
source in playback from zero. The cold runs with and without
AAC each produce the expected 141 timestamps across segments
three through six. Segment four starts at 8.000 s and
contains the intended 15 pictures in both runs. The test
records NVDEC, VIC and NVENC jobs in every variant. Stock
Jellyfin independently decodes all 15 prototype segments.
No matching media-engine fault or OOM signature appears in
the recorded kernel window.

This prototype verifies the muxer behavior separately from
Go-VOD. A caller still needs matching absolute keyframes.
Empty intervals, playlist appends and discontinuities
remain outside the demonstrated case. The published
Go-VOD image continues to use its unmodified FFmpeg.

### Opt-in Go-VOD source-grid integration

`hls-source-grid-20261208-sqnDAS/` tests Go-VOD commit
`26dd426` with both FFmpeg prototype patches on 9.0.2.
The keyframe patch adds `pts_t` and `prev_forced_pts_t`
to the expression evaluator. It expresses the source grid
without building a list that grows with clip duration.
Go-VOD uses the origin option for the muxer and forces a
keyframe on the first frame of each elapsed-time interval.
Both are scoped to timestamp-keyframe HLS when
`GO_VOD_HLS_SOURCE_TIME=true`. The arm64 FFmpeg prototype
resolves its shared libva dependencies from the existing
Jellyfin image.

The opt-in path combines `-copyts` with `-start_at_zero`
and retains the demuxer time base at the encoder. The source
fixture is also remuxed with a timestamp offset, producing a
format start of 3.178 seconds and a video start of 3.200
seconds. Tests compare presentation timestamps in elapsed
playback time after subtracting that source origin.
[FFmpeg timestamp normalization options](https://ffmpeg.org/ffmpeg.html#Advanced-options)

The final committed binary passes these tests:

| Run | Exact timeline result |
| --- | --- |
| Shifted VFR from zero | All 267 pictures across seven intervals |
| Shifted VFR, cold seek to segment four | All 135 pictures across requested intervals four through six |
| Original VFR, cold seek to segment four | All 135 pictures across requested intervals four through six |
| Stock FFmpeg, feature disabled | Unchanged 267-picture continuous replay |
| Stock FFmpeg, feature enabled with fixed GOP | Original Apple sample's 60, 60 and two pictures |

The two cold workers start at six seconds, where the first
video frame is delayed, and publish segment four on the
source grid. The logs confirm `-hls_time_origin 6.000000`
and the demuxer encoder time base. The stock and fixed-GOP
controls omit the prototype arguments. Every requested
segment independently decodes with stereo AAC. Go unit and
race tests pass. The captured kernel window has no matching
media fault or OOM signature.

The integration remains opt-in and local. The stock image
still runs its published FFmpeg by default. Full segment
intervals with no video pictures remain outside the
demonstrated case.

### Native GEM with NvMap unavailable in stock Go-VOD

`native-gem-stock-20261208-x6p50P/` tests the default
426a321 driver in the stock-package image. The control
exposes both the render node and NvMap. The fallback
exposes only the render node. Under normal policy the
driver imports NvMap backing into GEM handles for hardware
submission. In the fallback it creates backing through
native Tegra GEM.

The direct 96-picture 720p AVC to 480p AVC test produces
byte-identical transport streams. The NvMap run imports
226 GEM handles and closes all 226. The native run creates
and closes 226 handles with zero PRIME imports. Both submit
102 NVDEC, 193 VIC and 96 NVENC jobs.

The stock Go-VOD entrypoint passes five HLS seek requests
and the 336-picture progressive MP4 in both configurations.
All six MP4 outputs match byte for byte. In the fallback
run each of the six rendition workers creates native GEM
handles with zero successful PRIME imports. The complete
progressive worker creates and closes 706 handles. Some
HLS workers stop during seek restarts, so the HLS assertion
covers the allocation path without relying on explicit
close counts at the process boundary.

The first full playback run used an older observer that
did not record GEM creation. It still produced matching
media and was repeated with the compatible observer for
the backing check. The recorded kernel windows show no
matching media fault or OOM signature. This is a 720p
fallback qualification. NvMap remains the preferred path.

### 8K allocation refusal and retry with NvMap restored

`8k-native-gem-20261208-PHWyRJ/` uses stock Jellyfin FFmpeg
and driver 426a321 on Xavier. The six-picture 7680×4320
HEVC Main 10 fixture is scaled to 854×480 and encoded
as AVC. With only the render node exposed, native
`DRM_IOCTL_TEGRA_GEM_CREATE` returns ENOMEM on a
141,529,088-byte NVDEC workspace. FFmpeg exits with no
output and no hardware submissions. The observer records
matching create and close counts for five GEM handles,
five channels, five mappings and two syncpoints. The
before and after NvMap controls each submit six NVDEC,
twelve VIC and six NVENC jobs and produce byte-identical
transport streams. The captured kernel window records the
allocation refusal and no matching media fault or OOM kill.
This establishes clean refusal and recovery under the
observed conditions. It does not establish a size ceiling
for native GEM.

The isolated Go-VOD entrypoint also received a VA-API
progressive MP4 request for the six-picture fixture with
stereo AAC and NvMap unavailable. After attempting the
accelerated modes it selected software decode and encode.
The response completed in 22.42 seconds with all six
854×480 AVC pictures and stereo AAC. The rendition
submitted no hardware jobs. The hardware-mode checker
reported failure because the first avc1 video sample
did not repeat the SPS and PPS from the initialization
record. The first sample contains SEI and IDR NAL units,
and a separate strict FFmpeg decode of both streams
succeeded. The MP4, worker traces and decoded frame
hashes are preserved in the evidence directory. This
case qualifies software playback for the tested clip.

The replay in `govod-checked/` passes the dedicated
`--expect-software-fallback` check without injected errors.
It verifies all four probe combinations in order, zero
hardware submissions from the final worker, and strict
decode of the complete MP4. The first media arrived in
27.23 seconds on this run. Replaying archived submission
and allocation injections through the updated verifier
produces identical fallback records. Both injected modes
and the natural mode reject evidence missing the final
progressive rendition.

### Export accounting for VIC teardown while work is pending

`pending-copy-retirement-20261208-aG2kaL/` combines the
existing pending-copy probe with lightweight NvMap export
recording. On the 426a321 release, all eight VIC thresholds
were pending when the probe removed the VA IDs. All
eight exported output images matched after display
termination. The observer recorded 32 distinct exported
DMA-BUFs and the captured kernel window shows no matching
media fault.

In a separate run with the earlier staged module, the
observer and independent syscall trace agreed on all 32
exports, but all eight copies finished before the first
teardown poll. Observer-only runs with both modules observed
eight pending copies. The before/after inventory comparison
accepts a clean synthetic inventory and rejects a retained
export, a truncated inventory, and an identity present
before launch. Physical retirement on this path is still
unverified. The kernel inventory requires authenticated
sudo on Xavier.

### VP9 in concurrent AVC and HEVC hardware transcodes

`mixed-vp9-stock-20261208-7Z2N9X/` runs the stock Jellyfin
FFmpeg package with the baked 426a321 release driver. The
three 854×480 output pipelines are Profile 0 VP9 to VP9
CQP, AVC to HEVC Main VBR with B pictures, and HEVC Main
4:4:4 12 to AVC Main CQP. Three concurrent batches compare
against one serial control per pipeline.

Every worker submits 96 hardware encode jobs and shows
NVDEC and VIC activity. All nine concurrent outputs decode
to 96 pictures with hashes and timestamps matching their
respective serial controls. Each complete output also
matches the corresponding serial file byte for byte.
All three workers submit NVENC jobs in a common
1.463–1.570-second window in each batch.

Acquisition and release counts match per worker. Across
the twelve workers the observed totals are 3,454 GEM
handles, 11,829 channel mappings, 84 channels and 48
syncpoints. No recorded kernel media fault or OOM signature
matches the check. The logs verify userspace release calls
for these completed workers. The separate kernel inventory
check covers physical DMA-BUF retirement.

The same harness passes one release batch using the
original argument form and AVC/HEVC pipeline mix.

### Destination identity coverage for pending VIC teardown

An adversarial review found that a nonempty but incomplete
observer trace could previously qualify the pending-copy
inventory. The probe now records the inode and size from
its own exported destination descriptor. It emits the
record after checking all output pixels and closing the FD.
The checker requires all eight destination identities to
be distinct and present with the same size in the observer.

`pending-copy-destination-20261208-u7joWy/` records the
updated probe on the release module. All eight copies were
pending after the VA IDs were removed. All eight destination
identities match among 32 observed exports. The checker
passes the complete log with synthetic clean inventories.
It reports retention for a deliberately retained object
and rejects a missing export, duplicate destination, missing
round or an execution with no pending copies. The captured
kernel window contains no matching media fault. A live
before/after inventory with authenticated sudo is still
needed to verify physical retirement.

### Stock FFmpeg cold seeks across a full video gap

`hls-stock-absolute-20261208-AKaff4/` tests the published
Jellyfin FFmpeg package with the baked 426a321 driver.
Absolute forced keyframes, `-start_at_zero` and the demuxer
encoder time base recover the exact original and offset
VFR timelines when HLS cuts on every forced keyframe.
Three cold runs each match 141 pictures. The offset
continuous run matches all 267. The default encoder time
base shifts timestamps and moves pictures between segments.
With no source frames from 8 to 10 seconds, the HLS muxer
puts the first 10-second picture in segment four and starts
segment five one picture late.

The stock segment muxer with explicit split times and
`-write_empty_segments 1` keeps segment four empty and
preserves all 360 picture timestamps on the full-gap
fixture played from zero. Its unadjusted cold-seek splits
are delayed. The muxer adds the first reference packet
timestamp to each configured split and subtracts
`segment_time_delta`.
[FFmpeg 8.1 segment muxer source](https://ffmpeg.org/doxygen/8.1/segment_8c_source.html#l920)

Setting that delta to the observed first output picture PTS
qualifies exact cold cuts with absolute split times. A
6.255333-second delta recovers the four intervals of the
offset source with AAC. With the video-only full-gap
source, a 6-second delta preserves the empty segment
and all 180 cold-seek pictures. Both tests also pass with
one initialization file and separate media files from
`-segment_header_filename`, using `default_base_moof`.
The checker verifies exact picture timestamps and a
keyframe start for each nonempty segment.

These are direct FFmpeg results. The first timestamp was
supplied from the test evidence. Go-VOD still needs a
reliable way to determine it before encoding, publish the
separate media files and represent empty intervals in the
client playlist. Its existing seek path remains open.

### Automatic first video timestamp with the stock package

`hls-stock-first-pts-20261208-rgNofx/` qualifies Go-VOD
commit `9ec9599` on the local source-grid branch. The probe
uses an accurate seek, one software decoder thread, and
the input stream time base. It reads one pre-encoder video
PTS from stock FFmpeg and rounds to the microsecond unit
used by the segment muxer. The parser rejects FFmpeg's
missing timestamp sentinel, an invalid time base and
overflow. Go unit and race tests pass.

| Source and seek | First elapsed video PTS |
| --- | ---: |
| Offset source from zero | 0.022000 s |
| Offset source at six seconds | 6.255333 s |
| Original VFR source at six seconds | 6.233333 s |
| Video-only source, seek into the eight-second gap | 10.000000 s |

The committed ARM64 test binary verifies all four cases
with stock Jellyfin FFmpeg on Xavier, once from a local
file and once through an authenticated loopback HTTP
source. The paired direct probes observe matching first
frame PTS with software decode and hardware transcoding
on these fixtures. The Go probe is currently exercised
by tests. Integration must pick the video reference
stream and run the bounded timestamp probe outside the
stream mutex. Playlist gap handling remains open.

### Stock segment muxer through Go-VOD

`hls-stock-worker-20261208-3y50MK/` qualifies the opt-in
worker committed as `eecdc18` in the local Go-VOD source-grid
branch. It uses the stock Jellyfin package and the baked
426a321 driver. The asynchronous timestamp probe is scoped
to the current stream run. The worker uses an absolute
keyframe and cut schedule and the first decoded timestamp.
It waits for a successor or successful exit before
publishing the newest fragment because the private
playlist can announce it before the writer closes it.
[FFmpeg 8.1 segment publication](https://ffmpeg.org/doxygen/8.1/segment_8c_source.html#l408)

The offset VFR fixture returns exactly the expected
135 pictures across the three requested cold intervals
and 267 pictures across all seven continuous intervals.
Both runs produce byte-identical initialization files.
The video-only gap fixture returns an empty HTTP 204 for
segment four, then serves all 120 expected pictures in
segments five and six. All requested nonempty fragments
strictly decode, including AAC when present. Engine counts
confirm active NVDEC, VIC and NVENC on every rendition.
The default stock HLS worker also passes the unchanged
267-picture fixture. Unit and race tests pass, including
a transient zero-length fragment and a failed terminal
write. The recorded kernel window contains no matching
media fault or OOM signature.

The public playlist still lists the empty interval as a
normal media URI. Playback handling of that interval and
trailing audio-only intervals remain open. The opt-in
worker falls back to the existing HLS muxer when its
bounded split schedule cannot represent the request.

### Public stock HLS playlist gaps and trailing audio

`hls-stock-public-20261208-uNyKcF/` qualifies the opt-in
Go-VOD path committed as `fca0658` with the stock Jellyfin
package and the 426a321 driver. The first transcoded HLS
consumer starts a bounded, single-decoder timeline scan.
The manager shares the result between the worker and
playlist. If preflight cannot establish a compatible
timeline, both use the existing HLS path. The selected
tracks' elapsed duration is stored separately from the
existing video-only duration.

On the video-only gap fixture, the public playlist applies
`EXT-X-GAP` to segment four and a direct request returns
HTTP 204. Segments five and six strictly decode, with
all 120 expected video timestamps. [HTTP Live Streaming gap tag](https://datatracker.ietf.org/doc/html/draft-pantos-hls-rfc8216bis#section-4.4.4.7)

On the eight-second video with fourteen seconds of AAC,
the playlist advertises four media segments. The final
segment spans eight seconds including audio after the
video ends. All 240 video pictures and all 657 nonnegative
AAC packet timestamps match the source timeline. The
decoded media carries audio to exactly 14 seconds.
The offset cold seek, ordinary default playback and
fixed-GOP control also pass with hardware decode,
processing and encode. Go unit and race tests pass.

The opt-in timeline scan is limited to five seconds and
one active scan. Video with an interior gap and an audio
track uses the existing HLS path. These checks exercise
the playlist and media HTTP responses on Xavier.

### Public VA surface polling during ordinary VIC copies

`va-surface-poll-20261208-dtvpqh/` runs the new
`--poll-copy` mode in the existing PRIME client on the
installed 426a321 release. All eight zero-timeout
polls return `VA_STATUS_ERROR_TIMEDOUT`, both with and
without the observer. Every blocking wait and subsequent
zero-timeout poll succeeds for the same destination.
Each exported 1920×1080 NV12 image matches all visible
pixels. The traced run has eight successful VIC jobs
and the recorded kernel window is empty.

The unchanged `--cancel-copy` behavior also passes with
the rebuilt client. All eight destination identities
match the export observer and all eight copies are
pending after VA ID removal. The physical retirement
inventory still needs local sudo authentication. The
`--pending-copy` shorthand selects the previously
qualified release, probe and observer on raptorbox.

### Cropped UHD VIC incident trace comparison

The offline `vic-upload-trace-comparison.txt` in
`h264-encode-4k-20261206T131121Z/` joins the first VIC
job's plane geometry and relocation records with its
active channel mappings. The faulted job advertised
3834×2150 with a 3,840-byte pitch. Its declared
linear input ended at 12,384,000 bytes in a
12,386,304-byte backing. The recorded source mappings
permitted reads, destination mappings permitted writes,
and both destination relocations used the tiled sector
layout. The declared linear extents fit the mapping.

The corrected guard and live jobs use 3840×2160,
with 2160 luma and 1080 chroma rows. The NVIDIA reference
uses the same coded geometry, with a larger gap before
chroma and distinct output backings for the two planes.
The corrected direct trace uses one tiled output backing.
The archived guard checks confirm the expected visible
input and neutral padding at the sampled rows.

The matching VIC syncpoint wait returned success in
both the faulted and corrected runs. The earlier memory
controller log establishes that the faulted operation
raised hardware errors despite that successful wait.
The traces associate the fault with the VIC stage before
NVENC and exclude a nominal linear-plane extent
overflow. They do not establish the actual DMA access
extent or isolate which coupled layout change resolved
the incident. No hardware work was submitted for this
trace comparison.

### Kernel retirement after pending VIC teardown

`pending-copy-retirement-live-20261208T051128Z/` records
the privileged before/after kernel inventory on Xavier
with the 426a321 release. The user ran the staged PRIME
probe and observer. All eight VIC copies were pending
when their VA IDs were removed. The probe retained each
output export through teardown, verified every visible
pixel and closed the FD. All eight destination inode
and size pairs match among 32 distinct observed exports.

The worker exited successfully. The captured kernel
journal is empty, and the before and after inventories
on the same boot both report zero objects and zero bytes.
The saved input hashes verify, and replaying the checker
against the recorded inventories reports zero of 32
exported worker DMA-BUFs retained. This qualifies physical
retirement after ordinary active teardown and drain.
Hardware timeout recovery remains a separate condition.

### Host-only VIC submission failure and recovery

`vic-host-recovery-20261208-4Q0gGb/` records the revised
`tegra-vic-faults` CTest on Bunnybox. The fake DRM transport
uses shared memfd backing and never opens a hardware
device. It exercises an accepted copy with a timed-out
wait, an ambiguous submit failure and an allocation
failure before submission.

The timeout covers four separate luma and chroma
backings. Every participating backing rejects CPU mapping.
The failed session retains its mappings and refuses another
job. A separate VIC session can submit independent
buffers through the fake transport. A retained poisoned
buffer is still rejected by a replacement session after
the original session is destroyed. The pre-submit
allocation failure allows the same session and buffers
to retry successfully. All 27 host tests pass with
AddressSanitizer and UndefinedBehaviorSanitizer, including
leak detection. This covers the userspace transport
contract. Physical recovery from a real engine stall
remains unverified.

### Go-VOD recovery after HLS publication stalls

`hls-progress-recovery-20261208-lcnziN/` verifies the
local Go-VOD change at `7d84a3f`. When a segment request
times out on a worker that has already confirmed media
on its current run, the daemon checks whether encoded
frames or muxed time have advanced. A worker with no
progress for the request interval is stopped. Retries
wait for reaping and removal of its unpublished media
files before starting a replacement.

The synthetic worker tests cover a repeated heartbeat
with no frame progress, an immediate retry for a
different segment than the unannounced partial file,
and an advancing frame count during a slow segment.
The first request returns an empty 408 and the retry
gets complete media from a fresh worker. The slow
worker survives the request deadline and serves the
next segment from the same process. These tests use
ordinary shell processes and no media hardware.
Go unit and race suites pass.

The same ARM64 binary passes two isolated controls on
Xavier with the stock Jellyfin package and the 426a321
driver. The cold VFR seek returns all 135 requested
pictures on the source grid. An 8K worker stays
paused for 22 seconds, then resumes in the same
process and supplies the next requested segment.
The kernel window contains no matching media fault
or OOM signature. A process that the kernel cannot
reap after a device hang remains outside this test.

### Progressive MP4 read and process-exit deadlines

`progressive-pipe-deadline-20261208-9sjwDK/` records
Go-VOD commit `1359549`. The worker pipe has a startup
deadline and a 30-second idle read deadline after media
is published. The read deadline starts after HTTP writes,
so client backpressure is outside that interval. The
final wait after stdout EOF is also bounded. If a
pre-commit attempt fails, the daemon waits for reaping
within the original startup budget before trying
another mode.

The host tests cover no startup output, a silent worker
after a complete video prefix, stdout closing before
exit, both pipes closing before exit, and regular bytes
arriving over a longer total interval. They verify that
the committed timeout aborts the body and permits a
fresh request, and that the failed startup worker is
reaped before retry. Go unit and race suites pass.

On the final ARM64 binary with stock Jellyfin FFmpeg,
the 720p input interruption aborted an HTTP 200 body
after 144 decodable pictures. The same client retried
and received all 336 pictures, with five matching
initial fragments and all 144 earlier timestamps
unchanged. The independent 8K control returned all
336 pictures with stereo AAC and recorded 336 NVDEC,
672 VIC and 336 NVENC jobs. The captured kernel window
has no matching media fault or OOM signature. The
initial interruption test used the 267-picture VFR
fixture and was repeated with the pinned 336-picture
source required by its oracle.

This qualifies the HTTP and process boundaries with
controlled faults and normal hardware work. Recovery
when the kernel cannot reap a worker remains unverified.

### Offline Tegra completion trace report

`fence-completion-report-20261208-qIk3Ju/` records
`tools/report-tegra-completions` on archived worker traces.
For the historical cropped AVC failure it reports one
VIC wait reaching its threshold and one NVENC job with
an unsuccessful diagnostic wait and an unreached direct
wait. The corrected live run has successful direct waits
for all 16 VIC and eight NVENC jobs. The userspace
injection fixture reports both the successful kernel wait
and the injected failure seen by the driver. The fresh
worker reaches all four VIC and all four NVENC thresholds.

The supported attribution is exact per render descriptor,
syncpoint and threshold. The verifier also exercises a
synthetic ID reuse during an outstanding wait. It reports
that observation as ambiguous and does not credit the new
job. No new hardware workload runs in this comparison.

### Host-only NVENC failure and IDR recovery

`nvenc-host-recovery-20261208-pJK1I6/` records direct
H.264 and HEVC tests using the fake DRM transport.
Each encoder exercises an ambiguous submit, a
completion timeout and a reached threshold with an
invalid completion record. The unresolved cases poison
participating backings and retain mappings. The
invalid-record cases retire the encoder without poisoning
backings for unresolved DMA. A fresh encoder reproduces
the valid mock IDR packet in every case.

The VA worker reuses a previously populated HEVC coded
buffer and imported output. A mock encoder timeout
returns an encoding error with a zero-length coded
segment and no payload pointer. It leaves the previous
projection in the imported backing, but the failed
surface cannot be used as a prediction reference.
The next IDR replaces the encoder in the same VA
context and publishes a new reconstruction and coded
packet. All 28 host tests pass under AddressSanitizer
and UndefinedBehaviorSanitizer. These tests exercise
userspace cleanup and recovery without a render device.

### Host-only VP9 encoder keyframe recovery

`vp9-host-recovery-20261208-3hWoPd/` extends the host
NVENC and VA worker tests to VP9 Profile 0. The direct
transport cases simulate an ambiguous submit, a timeout,
and a reached threshold with an invalid status record.
The first two poison both retained reference planes.
The third retires the prediction chain without poisoning
the completed reference. A subsequent inter picture
is refused before submission. A new keyframe recreates
the workspace and allows the next inter picture.

The VA worker verifies an encoding error with an empty
coded segment after a timeout. It rejects the failed
surface as LAST and publishes a new keyframe and inter
picture on the same VA context. All 28 host tests
pass under AddressSanitizer and UndefinedBehaviorSanitizer.
The test uses an opaque mock tile to exercise packet
assembly. The [Xavier mixed transcode qualification](references.md#vp9-in-concurrent-avc-and-hevc-hardware-transcodes)
covers decodable output under ordinary hardware work.

### Host-only NVJPG encode failure and retry

`nvjpg-host-recovery-20261208-EfyX9a/` adds JPEG to
the host recovery coverage for all four encoder families.
The fake DRM backend verifies the NVJPG encode application
and returns a scan for one 16×16 4:2:0 MCU. The VA worker
first produces a parsed baseline JPEG with the expected
geometry and sampling.

The same coded buffer is reused for an ambiguous submit,
a timed-out wait and a successful wait with an invalid
completion record. Each failure returns an encoding error,
clears the payload pointer and length, and releases all
the mock job's channel mappings. The source backing
remains usable because NVJPG reads private copies. An
ordinary retry on the same VA context reproduces the
baseline JPEG after each failure. All 28 host tests pass
under AddressSanitizer and UndefinedBehaviorSanitizer.
Real NVJPG output has separate hardware qualification.
The fake mappings establish userspace cleanup only.

### Reproduced ARM64 Runtime and stock Go-VOD package

`runtime-rebuild-ed82ed9-20261208-Sr5lcZ/` contains two
clean ARM64 Runtime archives built from the exact
`ed82ed9` Git snapshot. The pinned Bunnybox toolchain,
dependency hashes, CMake commands and archives are
recorded. Both installed Runtime trees, including their
licenses, match the qualified 426a321 builds byte for
byte. The driver module SHA-256 starts with `2a028d31`
for the default build and `09918f0e` for the combined build.
The installed builds pass 30 and 31 profile/entrypoint
boundary checks respectively. Each produces 12 exact
Main12 P012 frames.

The new local image `localhost/go-vod-tegra-vaapi:ed82ed9-stock`
includes the rebuilt default driver and retains the
pinned upstream Jellyfin FFmpeg and ffprobe binaries
byte for byte. The stock entrypoint downloads and
health-checks the isolated Go-VOD daemon at `1359549`.
The image passes five HLS seek requests and the full
336-frame progressive MP4 with stereo AAC on kernel
7.3.1-200.xavier2.fc45.aarch64. The progressive worker
submits 336 NVDEC, 672 VIC and 336 NVENC jobs.
The recorded kernel window contains no matching
media fault or OOM signature.

Runtime equality ties the prior hardware codec
qualification to these archives. The package replay
exercises those binaries through the container's
normal entrypoint. The image remains local.

### Host-only NVJPG decode publication and table recovery

`nvjpg-decode-recovery-20261208-P5GKil/` checks JPEG
decode through the host VA worker. An ordinary 16×16
4:2:0 scan seeds distinct luma and chroma tables.
The fake transport exercises an ambiguous submit,
a timeout, an absent completion record, a short
scan-byte count without terminal stuffing, and an
explicit decoder error. Each case returns a decode
error, publishes no backing, releases the mock job
mappings and rejects a dependent VIC copy before
submission. The failed picture's quantizers never
replace the cached tables.

An abbreviated JPEG then succeeds on the same
destination and decode context. The observer in the
fake DRM implementation reads the expected luma and
chroma quantizers from the actual retry setup. The
worker publishes the expected neutral NV12 pixels.
The full 28-test host suite passes under ASan/UBSan
and the VA worker passes 40 ThreadSanitizer runs.
The live [terminal-stuffing case](references.md#nvjpg-terminal-stuffing-and-concurrent-jpegvideo-playback)
covers the separate case where the firmware legally
omits the final stuffing byte from its count.

### Host-only VP9 segment-map failure and recovery

`vp9-map-recovery-20261208-nl3NAc/` archives a passive
completion report for the original segmented VP9 fault.
The wait reached the submitted threshold. The decoder
still reported firmware error 3 with zero decoded
blocks. This separates the historical fault from a
wait timeout. The original kernel errors and observed
setup differences leave the cause open.

In the host-only regression, a segmented keyframe
provides the map consumed by a subsequent reuse.
The test verifies temporal-update controls in the next
submitted setup and marks its separate output map
before reporting either a completed decode error or
an unresolved wait. The completed error releases the
job's mock mappings and rejects the next inter picture.
The timeout retains its mappings and rejects another
job until the decoder is replaced. After a clean
keyframe, the next reuse consumes only the freshly
written map. All 28 ASan/UBSan tests and 40 repetitions
of the NVDEC failure test under ThreadSanitizer pass.
No new hardware job runs in these regressions.

### VP9 bitrate controller recovery after a failed picture

`vp9-rate-recovery-20261208-WRAycM/` records all 28
host tests passing under ASan/UBSan in both the default
build and the combined VP8/libvpx RTC build. The
recorded compiler definitions verify which build links
the RTC implementation. The VA worker checks CQP in
both and also checks CBR and VBR in the combined
configuration.

For each bitrate mode a healthy keyframe with identical
settings retains the existing controller. The mock
times out on the following inter picture. The recovery
keyframe installs a fresh controller and reproduces
the initial mock packet. The next inter frame uses the
new controller. These checks qualify userspace reset
and packet publication. The [live VP9 bitrate change results](references.md#vp9-bitrate-changes-within-a-live-context)
cover hardware rate-control output.

### Allocation refusal after progressive publication

`go-vod-allocation-recovery-20261208-jiUTKF/` runs the
rebuilt stock Go-VOD image with the default Tegra
Runtime and the Go-VOD daemon at `1359549`. In the
startup control the observer returns ENOMEM on both
allocation paths. HLS and progressive fall back to
software with zero hardware jobs. The checked HLS
segments decode, and the full MP4 has 336 AVC pictures
and stereo AAC.

The midstream test arms the same refusal after the
client receives its first complete media fragment.
The interrupted worker records 41 NVDEC, 55 VIC and
25 NVENC submissions before the refusals. It aborts
the HTTP body after 25 decodable pictures. A fresh
request from the same client submits all 336 hardware
encodes with no injected refusal. The pre-fault
fragment matches byte for byte, and all 25 retained
video frame hashes and timestamps match the replay.

An initial comparator assumed at most one flushed
fragment after the fault. FFmpeg emitted two. The
final comparator records the exact fragment boundary
that arms the fault and checks all decoded prefix
frames separately. The network-interruption control
still recovers all 336 pictures after aborting at
144 decodable pictures. The DRM observer regression
passes under ASan/UBSan. The kernel window shows no
matching media fault or OOM signature. The observer
simulates allocator refusal in these tests.

### Allocation refusal after HLS publication

`go-vod-hls-allocation-20261208-YZAeiF/` uses the same
stock package, daemon and observer as the progressive
gate. The no-fault control proves the original paused
worker can resume and deliver segment five. The fault
run first delivers segment zero, then arms both
allocation refusals with segment five still pending.
The same worker had accepted 257 NVDEC, 491 VIC and
244 NVENC jobs before the first refusal. Segment five
returned empty HTTP 408 in 61 ms in this run, and
the worker exited.

The original client then retrieved segments five, zero
and six with fresh hardware workers. Segment zero and
its initialization bytes matched the earlier response
exactly. Segment five's 48 video frames and decoded
stereo AAC matched the no-fault control in hashes and
timestamps. The regenerated MP4 wrapper differs after
the seek. The evidence includes both command lines,
request records, engine traces, and the A/V comparison
command. The HLS origin truncation and progressive
allocation interruption controls also passed with the
updated harness. No media-engine fault or OOM appears
in the HLS kernel window. The fault is a test observer's
allocation refusal.

### HEVC retirement after a confirmed picture error

`hevc-decode-retirement-20261208-AKnzFv/` reproduces
the retained output and per-picture reference mappings
after a confirmed mock HEVC error in the old decoder.
The updated decoder releases those mappings after a
reached fence and an explicit picture error, including
an error with no block counters. The status workspace
remains session-owned. The prior decoded reference
stays usable, and both inter and IDR submissions require
a new session.

The same regression retains the job mappings and
poisons participating reference backings when submit
is ambiguous, the wait expires, or status is absent
or contains only statistics. A fresh decoder accepts
an IDR and its next predictive picture in all six cases.
All 28 host tests pass under ASan/UBSan, including
30 repeated runs of the NVDEC fault test.

The cross-built ARM64 module runs with stock Jellyfin
FFmpeg in the isolated package. Each of the Main,
Main10 and Main12 weighted-B fixtures records 24
NVDEC submissions and 24 VIC submissions. All 72
decoded frame hashes and timestamps match software.
The board replay uses valid inputs and establishes
ordinary decode behavior. The error cases run on the
fake transport.

### eec99b3 Runtime and stock package replay

`runtime-release-eec99b3-20261208-GC8oPQ/` builds the exact
committed source with the pinned Bunnybox toolchain and
dependencies. It contains the source and both ARM64 Runtime
archives, CMake commands, dependency and fixture hashes,
and board logs. The default and combined modules hash to
`49e52b71…` and `bc5afbe9…`. The default is identical to
the module used in the targeted HEVC retirement validation.
Both Runtime variants pass their installed checks with 30
and 31 profile/entrypoint pairs, respectively. Each produces
12 exact Main12 P012 frames.

The local Go-VOD image `localhost/go-vod-tegra-vaapi:eec99b3-stock`
uses the default module. Its FFmpeg and ffprobe hashes
match the pinned upstream image. Eight hardware decode
digests and seven encode cases match the archived 426a321
references. The combined module supplies fixed-size VP8
decode and VP9 CBR and VBR. The stock entrypoint starts the
pinned daemon, passes health, and delivers five HLS seeks
and all 336 progressive pictures with stereo AAC. The
progressive file is byte-identical to the prior release's.

Three batches run VP9-to-VP9, AVC-to-HEVC, and HEVC Main
4:4:4 12-to-AVC concurrently. The three NVENC streams
overlap for 1.403–1.517 seconds per batch. All nine concurrent
files match their isolated controls byte for byte. Each
worker submits 96 encodes. The 12 worker traces balance
3,459 GEM handles, 11,845 mappings, 84 channels and 48
syncpoints. These are observed userspace release calls.
The kernel windows show no matching media fault or OOM
signature. Physical retirement after an engine stall is a
separate open hardware condition.

### Standalone corrected UHD VIC upload

`vic-uhd-upload-20261208-J3Wb7g/` runs the new probe
with a full 3840×2160 image and with a 3834×2150 image
neutral-padded to 3840×2160. Both use a 3,840-byte pitch.
Each process submits one VIC job. The CPU reads the
tiled output in two-GOB XBAR order, checking every
coded luma and chroma byte and an untouched trailing
guard. The default probe also passes its existing
copy, scaling, tiled readback and rotation checks.

Both live controls match all 2,960 firmware configuration
bytes and all six relocation arguments in the corrected
integrated cropped trace. Linear and tiled chroma offsets
are 8,294,400 and 8,388,608 bytes respectively. The
historical faulted trace advertised 3834×2150 at both
ends and used linear chroma offset 8,256,000. The
controls produce no kernel messages in the recorded
windows. This run verifies the corrected VIC upload
with synthesized padding. The integrated test covers
the encoder staging copy. The precise historical fault
trigger and the hardware's read extent remain open.

### Standalone VP9 segment-map incident control

`vp9-segment-incident-20261208-6oYnSO/` replays the first
eight packets of the incident fixtures through the current
direct decoder on Xavier. The prefix retains the keyframe,
five reuses, the first temporal update and its consumer.
Each 8-bit and 10-bit run reports eight successful NVDEC
and VIC waits without observer-inserted waits. All visible
pixels match the archived native software output. A separate
snapshot run at each depth gives the same output.

`tools/check-vp9-segment-history.py` links each full 4,096-byte
snapshot to the corresponding gather, mapped backing and
reached threshold. Both depths reuse the keyframe's map for
five pictures. The temporal update writes a separate backing
with new bytes, and picture seven consumes that backing
unchanged. The input bytes match across every recorded fence.
The verifier rejects a modified input, a mismatched threshold,
and an input mapping made read-only in copies of the trace.

Across the faulted, NVIDIA and current first submissions,
the 19 relocation method positions, flags, offsets, and shifts
match. The faulted trace uses read-only mappings for the
probability table, segment input and tile data. NVIDIA and the
current direct decoder use read-write for all three. The
partial historical evidence does not resolve the faulting
address to a backing or isolate the permissions as the cause.
The corrected runs show no matching kernel fault.

### VP9 incomplete firmware status retains submitted buffers

`vp9-incomplete-status-20261208-zsyOL1/` reproduces an
early userspace retirement with the previous decoder.
The mock returns a successful wait and a status record
containing a statistic but no picture count or firmware
error. The old decoder frees its job mappings and leaves
the submitted reference readable through the VA worker.

The updated decoder retains the job and scratch mappings
and poisons the participating reference. A key queued on
the old VA context returns a decode error without another
NVDEC submission. It succeeds on a new context. The
temporal-map test holds the updated map through a
statistics-only failure and confirms that the subsequent
decode chain consumes only its fresh map. A reported
firmware error without picture counters still retires the
job and allows keyframe recovery on the original decoder.

All 28 host tests pass with ASan/UBSan. The NVDEC and VA
worker regressions each pass 30 repetitions. On Xavier
the direct decoder matches eight segmented frames at each
of 8 and 10 bits. The stock FFmpeg VA replay matches the
same 16 frames and six 12-bit P012 frames. Valid live
streams cover the success path. The ambiguous firmware
status and buffer retention checks use the mock transport.

### H.264 incomplete firmware status poisons participating references

`h264-incomplete-status-20261208-VRAu6R/` reproduces the
old decoder's behavior after a reached fence and a status
record with only statistics. It retained the submitted job
but left the reference in that job usable. The fixed path
retains the job and poisons that reference. A decoder with a
failed picture rejects another submission. An explicit
firmware error, including an error without macroblock
counters, preserves the prior reference's own result.

All 28 host tests pass under ASan/UBSan. The NVDEC and VA
worker checks each pass 30 repetitions. The board replay
matches the prior progressive encode bytes for 12 and 144
output pictures. Six MBAFF fixtures produce 72 exact frames.
The four PAFF fixtures produce 182 exact frames, and the
bottom-first control adds four exact frames. The trace
windows contain no matching media faults or OOM. The two
progressive runs use synchronous completion. They do not
qualify failure handling while an early dependent VIC job
is active.

### H.264 status gates early VIC publication

`h264-vic-early-status-20261208-XgtGuU/` confirms the
absolute wait ABI is enabled in the sanitizer build. The
VA worker queues a predictive H.264 picture and its VIC
consumer behind the held initial decode. The fake DRM
transport checks the actual WAIT_SYNCPT plus gather
command and its NVDEC syncpoint and threshold. VIC's
mock wait completes before the producer's own CPU wait.

Successful decode publishes both surfaces after exactly
one VIC submission. A status containing only statistics
and an explicit firmware error each suppress both
outputs, even though VIC has completed. The prior
reference becomes unusable only in the statistics-only
case. All 28 ASan/UBSan tests pass, including 30
repetitions each of the NVDEC and VA worker tests.
The test covers publication and ordering in userspace.
A genuine stalled engine and physical buffer retirement
remain separate hardware conditions.

### MV-HEVC firmware layout and Apple software oracle

`mvhevc-abi-audit-20261208-AZaI6F/` archives the public
NVIDIA header at `9fdf5c406` and the AArch64 offset probe.
The HEVC record places the four-byte multiview v2 word at
`0xfc`, between the v1 filter controls and the v3 slice
controls. This agrees with the neighboring fields in the
Xavier setup. All 12 archived NVIDIA jobs on the two-layer
fixture had zero at that offset and nonzero neighboring
filter and slice-edge offsets. That capture exercises
base-view decode. Xavier NX's hardware datasheet lists
HEVC multiview, and the header documents the v2 word.
Acceptance of an enabled v2 record by the specific
installed Xavier firmware remains unverified.
[NVIDIA Xavier NX datasheet, Table 7](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/8/9/0/890d3371f62c86c5cebab090387c784ef83b98a2.pdf#page=16) · [Pinned NVDEC header](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/9fdf5c4062007929d9f4e6cbad9c9771fe61b880/classes/video/nvdec_drv.h)

FFmpeg's SDK 13.1 CUDA NVDEC backend derives the inter-layer
sets from the VPS and tracks references by identity across
layers that may share POCs. That backend provides a reference
for ordering and surface lifetimes. Stock libva's HEVC
profile and picture structures lack the corresponding layer
and inter-layer-reference interface. A direct transport
qualification and a standard VA client extension are distinct
requirements.
[FFmpeg multiview NVDEC commit](https://github.com/FFmpeg/FFmpeg/commit/a51bb69b0978b1360304aef49354f6283504b52e) · [libva profiles](https://raw.githubusercontent.com/intel/libva/master/va/va.h) · [libva HEVC parameters](https://raw.githubusercontent.com/intel/libva/master/va/va_dec_hevc.h)

The Apple sample's layer-one SPS and PPS live in `lhvC`.
The stock MOV decoder path used in the earlier study did
not pass them to the selected dependent view.
`prepare-mvhevc-software-fixture.py` adds those units to
`hvcC` in a separate, same-size test copy. The compressed
media bytes and all top-level atom positions are unchanged.
Stock Jellyfin FFmpeg then decodes 122 frames per eye. All
base-eye hashes and timestamps match the unmodified sample
oracle. All 122 dependent-eye hashes differ from the base
eye at the matching timestamps. Repeated preparation
reproduces the test copy byte for byte. The source MOV is
preserved.
[Apple HEVC Stereo Video Profile](https://developer.apple.com/av-foundation/HEVC-Stereo-Video-Profile.pdf)

### MV-HEVC layer and slice reference oracle

`mvhevc-rps-oracle-20261208-kWn6z2/` builds the CPU-only
FFmpeg 9.0.2 reference decoder with `ffmpeg-mvhevc-rps.patch`.
It traces layer IDs, view IDs, POCs, VPS flags and picture
reference sets after construction. It also traces each final
L0/L1 list after slice ordering and list modification. The
checker follows layer and slot identities across decode
generations and rejects missing or corrupt reference entries.
The media stayed on Xavier.

The instrumented decoder matches the previous software
references for all 122 presented frames per Apple eye and
all 12 frames per synthetic eye. The Apple trace sees 124
coded pairs. All 124 dependent pictures have an inter-layer
set, and 32 select a base-layer picture in a final slice
list. All 12 synthetic dependent pictures use a base-layer
list entry. These counts distinguish the inter-layer set
from actual per-slice ordering.

The extracted Apple access unit contains one base IDR
(NAL type 20) and one dependent CRA P slice (type 21).
Their POCs are both zero. The dependent L0 contains only
the matching base picture. Decoding this single access unit
reproduces both first-eye digests from the full MOV. The
published v2 field layout gives candidate words `0x4081`
and `0xc183` for this pair. Those words and the logical
reference identity do not establish the firmware's physical
slot bindings. The guarded base request reaches a blocked
submit. The guarded dependent request returns invalid
parameter before reaching a submit. No multiview firmware
job was submitted.

### Explicit enhancement-layer HEVC slice preparation

`mvhevc-slice-prepare-20261208-dX6e2s/` runs the shared
slice parser on both untouched VCL NALs of the Apple first
access unit. The enhancement CRA is layer one, PPS one,
and POC zero. The VPS supplies its inter-layer prediction
flag. The parser finds one active L0 entry and no temporal
references. The RBSP span covering the POC and temporal RPS
is 14 bits. It counts no layer flags within that span.
This measures the bitstream syntax. The installed firmware's
skip semantics for a dependent layer remain unverified.

The host regression tests both inferred and explicit
layer references, enhancement IDR without a POC LSB,
and a slice-list modification that needs both the temporal
and inter-layer candidates. A dependent IRAP without its
base-layer reference fails validation. The existing VA
callers still use base-layer syntax. All 28 ASan/UBSan
tests pass, with 30 repetitions each of the slice, NVDEC
and VA worker tests. Ordinary stock FFmpeg VA-API verifies
24 exact frames each for Main, Main10 and Main12 on Xavier.
The MV-HEVC inspection is CPU-only.

### Initial MV-HEVC pair through the mock NVDEC transport

`mvhevc-mock-submission-20261208-ZBP6my/` tests the first
base-IDR and dependent-CRA pair on the existing HEVC
submission path with fake DRM. The two setup records use
the v2 words `0x4081` and `0xc183`. The dependent job
binds both base planes to the earlier output's backing
with read-only channel permissions and writes to a separate
backing. The mock checks the temporal reference count and
the inter-layer long-term mask in the candidate packet.
The mask and the physical slot packing are hardware
hypotheses.

Both NALs are validated before the first submit. The
regression rejects a wrong layer and a well-formed second
enhancement slice that changes its active L0 count. The
mock pair returns two distinct outputs after both completions.
An explicit dependent-picture error releases per-job
mappings. A dependent timeout retains them through
teardown. The workspace is reserved for one multiview
attempt and cannot switch back to single-layer decode.

All 28 ASan/UBSan tests pass. The selected HEVC slice,
NVDEC transport and VA worker tests each pass 30
repetitions. On Xavier the rebuilt driver matches software
for 24 ordinary frames each in Main, Main10 and Main12.
The multiview path has only the mock caller, so there is
still no dependent-view firmware or pixel witness.

### Apple MV-HEVC packets through the mock transport

`mvhevc-apple-mock-20261208-HHfErg/` captures the actual
single-access-unit Apple fixture under the kernel submit
guard. The base path prepares a stock C5B0 setup, VCL
payload, scaling lists and tile table. The dependent VA
path prepares picture and IQ records but fails before a
DRM submission.

The fixture extractor checks both VA picture records and
all 1,008 bytes of their scaling payloads. The matrices
match the guarded firmware capture after the raster-to-column
conversion. The extractor uses the VA slice length to
preserve a trailing zero that Annex B scanning alone
would include in the next prefix. It compares the entire
native base stream capture, including padding. Running it
twice produces identical fixtures. Changing one dependent-eye
matrix coefficient makes the check fail.

The ARM64 fake transport receives the actual base and
dependent VCL NALs. The base picture's full 4,096-byte
setup matches the guarded stock bytes outside the v2 word.
Both packets use the captured matrices and tile records.
The dependent job binds a read-only base reference and
a separate writable destination whose luma and chroma
ranges fit the backing. The local run also uses the kernel
submit guard. All 28 ASan/UBSan host tests pass, with
30 repetitions of the three selected tests. Media stayed
on Xavier. Acceptance of the dependent setup by the real
firmware and a dependent-eye pixel match remain open.

### Live first Apple MV-HEVC pair on Xavier

`mvhevc-live-probe-20261208-NWttLp/` validates the real
one-access-unit Apple fixture on kernel
7.3.1-200.xavier2.fc45.aarch64. The archive identifies the
installed NVDEC firmware file, test binary, input bytes,
CPU references and plain and diagnostic DRM traces.
The single-layer IDR matches all 4,915,200 P010 bytes.
The guarded multiview base has the same config, stream,
scaling and tile payloads except for the v2 word
at 0xfc in the config.

The live multiview run checks the completed base through
VIC before submitting the dependent CRA. Both eyes
match all 4,915,200 bytes of their distinct software
references. NVDEC reports 25,600 intra blocks for the
base and 2,512 intra plus 23,088 inter blocks for the
dependent. The replay without observer diagnostic waits
matches both eyes and records two successful NVDEC waits
and two successful VIC waits. Neither kernel window
contains a matching media-engine fault.

The mock checks that abandoning the verified-base stage
issues only one NVDEC submission. The 28 ASan/UBSan
tests pass, with 30 repetitions of each selected test.
The live evidence qualifies the initial base and dependent
pair on this firmware. Multi-picture prediction, public VA
client negotiation, and retirement after a real engine stall
have their own acceptance requirements.

### First Apple MV-HEVC temporal access unit

`mvhevc-temporal-20261208-Voi9dh/` retains the second
Apple sample in coded order, POC 4, and verifies both
P010 references against the full software sequence.
The transport keeps the other layer's DPB slots and
maps only the references accessible to the current job.
The mock rejects a same-POC reference from the wrong
layer before submitting the pair. Its dependent job
binds enhancement POC 0 and base POC 4, with a separate
output slot. All 28 sanitizer tests pass, with 30
repetitions of each selected test.

Xavier decodes both eyes at POC 0 and the base P picture
at POC 4. All three readbacks match their CPU references
byte for byte. The dependent B picture reaches its
completion threshold and reports firmware error 5,
zero decoded blocks and 590 cycles. The kernel log
shows no media-engine fault, and a fresh initial pair
later matches both eyes on the same boot.

The rejected packet has v2 word `0xc183`, a temporal
reference count of one, inter-layer mask `0x2000`,
temporary L0 and L1 beginning with slots `1, 2`, and
22 RPS bits. The software oracle selects base POC 4
in L0 and enhancement POC 0 in L1 after slice-list
modification. The trace pins the failure to the
dependent temporal picture. Its firmware cause and
multi-picture dependent-eye output remain unverified.

### MV-HEVC mixed reference count on Xavier

`mvhevc-refcount-20261208-zkTjIl/` varies the dependent
B picture's byte 0x70 from one to two. Its two candidates
are temporal enhancement POC 0 and inter-layer base POC 4.
The failing picture's captured 4,096-byte setup differs at
that one byte. Two leading captures match exactly. The
first base capture differs in five length and picture flag
bytes despite the source change being conditional on the
dependent B picture. Both runs match the leading pixels.

The corrected driver counts the inter-layer candidate
when the picture also uses temporal references. Both
Apple access units now match the CPU references at POC
0 and POC 4 for both eyes. The exact source replay uses
the driver's ordinary waits and records four successful
NVDEC waits and four VIC waits. The 28 sanitizer tests
pass. Longer sequences and VA client support remain open.

### Matched Xavier media benchmark for the README

`readme-media-progress-20261208-hMqJcd/` records decode
and transcode on the archived 720p AVC and 4K HEVC
Main10 fixtures. `readme-vaapi-knee-20261208-fhjLuh/`
records the encode measurements using the same eight
raw NV12 frames, looped, for both paths. The 480p case
encodes AVC Main and the 1080p case encodes HEVC Main,
both at a nominal 2 Mb/s CBR, with a 48-picture GOP
and no B pictures. The archive keeps exact commands,
fixture hashes, trial JSON and FFmpeg progress records.

Both backends use warm local containers on kernel
7.3.1-200.xavier2.fc45.aarch64. The VA image is the
eec99b3 stock image, and the nvmpi image is the
11.1.4-l4t36.5.2-r6 build. The first output metric is
the time from starting the worker to a nonzero frame
count on FFmpeg's 50 ms progress channel. It is a
first-output observation at the FFmpeg boundary.
Aggregate throughput uses the elapsed interval from
the first worker launch to the last worker exit. The
table and charts use medians of two successful runs.

Decode includes CPU readback and rawvideo output
preparation. Encode includes common raw input reads
and any required hardware upload. In transcode VA-API
uses VIC scaling, while this nvmpi configuration uses
FFmpeg software scaling. Both run the null muxer.
Encode and transcode use explicit hardware encoders.
The harness checks frame counts and exit status.
Pixel equivalence and playback validity have separate
acceptance gates. The scripts access local fixtures and
do not submit benchmark results to a survey server.

The 336-frame AVC transcode sweep doubles VA-API from
one through 16 streams, then fills the neighboring
integer counts and repeats the plateau bracket. The
first-output and throughput data use the same definitions
as the short matrix. Seven streams is the smallest tested
count within 5% of peak median throughput. It delivers
385.9 fps with first output at 1,552 ms. Eight reaches
388.8 fps with first output at 1,831 ms. Six has three
runs spanning 262 to 385 fps. Sixteen drops to 341.8 fps.
At seven streams, one nvmpi comparison reaches 155.6 fps
and reports first output at 2,626 ms. Both backends have
the same 336-frame source and 480p target in that
comparison. The knee concerns this tested workload.

### Stream-count confirmation on the shared host

`stream-ceiling-20261208-npQ1O3/` repeats the same 336-frame
720p AVC to 480p AVC workload, VA-API runtime, and 1,800 MiB
available-memory guard. It runs three passes with counts ordered
5/6/7/8/9, 7/9/6/5/8, and 8/5/9/7/6. Each pass includes the
exact command and per-worker progress. Nextcloud and the other
services stayed active. A spot check recorded CPU pressure and
active database work. An unrelated file search from this session
also overlapped part of the first pass. Host load varied across
trials, so this repeat measures the shared host under variable load.

| Streams | Median aggregate fps | Range in fps | Median first output in ms |
|---:|---:|---:|---:|
| 5 | 311.2 | 308.7–317.2 | 1368 |
| 6 | 317.1 | 205.3–343.3 | 1752 |
| 7 | 287.8 | 281.6–301.8 | 1752 |
| 8 | 330.9 | 118.7–347.6 | 2025 |
| 9 | 292.2 | 135.5–351.5 | 2857 |

Six is the smallest tested count within 5% of the peak median in
this repeat. It reports first output 273 ms earlier than eight.
The 7-stream comparison ceiling comes from the initial sweep.
For this transcode on the shared host, six is the initial operating
ceiling. The spread at six and eight warrants remeasuring if the
workload or host configuration changes.

All 105 workers completed their expected 336 frames. The kernel
logged waits for busy media memory contexts. It logged no media fault,
timeout, or out-of-memory kill during the repeat.

### Full Apple MV-HEVC clip on Xavier

`mvhevc-full-clip-20261208-TCKP5b/` uses the Apple sample
with both eyes' parameter sets restored in the test MOV.
It extracts the VCL units from the length-prefixed
packets and retains their coded order and presentation
timestamps. The NVDEC transport keeps the other eye's
live references and motion slots across submissions.
It retains a nominally non-reference base picture
temporarily when the paired enhancement picture needs
it. The sequence covers CRA and RASL access units.

All 248 P010 pictures match CPU SHA-256 checksums on
Xavier. This includes 124 coded pictures per eye. The
122 presented pictures in each edited MOV timeline
also match both timestamp and checksum. NVDEC and VIC
each complete 248 jobs using the driver's own waits.
The verifier streams raw pixels and acknowledges each
checksum before the next submit. A synthetic bad hash
is rejected without an acknowledgement.

Both concurrent workers repeat all 248 exact outputs.
Their NVDEC submission windows overlap for 6.101 s,
with 247 submissions from each worker in the overlap.
No matching media-engine fault appears in the kernel
windows. All 28 sanitizer tests pass. This qualifies
the direct transport on the tested Apple P010 clip.
A public VA multiview interface and recovery after a
genuine engine stall remain open.

### Queued VA multiview publication

`va-mvhevc-worker-20261208-45jALs/` verifies the internal
two-destination HEVC job. Both surfaces remain pending
even after the base fence completes while the dependent
wait is held. A completed dependent error prevents both
surfaces from publishing. A successful first pair feeds
a second pair that was queued before either first-pair
surface became resident. The worker resolves the
scheduled generations and produces both next surfaces.
The mock also rejects duplicate output targets and a
single-layer submission on the selected stereo context.

All 28 ASan/UBSan tests pass, with 30 repetitions of
the selected slice, NVDEC and VA worker tests. The ARM64
module also decodes ordinary Main, Main10 and Main12
through stock VA-API on Xavier. All 72 frames match
software. The two-destination worker is tested with
fake DRM. A public submission hook remains open.

### Opt-in libva multiview on Xavier

`va-mvhevc-extension-20261208-eB2hRj/` records both ARM64
variants and the opt-in libva client. The client resolves
`vaTegraSubmitHevcMultiviewV1` through `vaGetLibFunc`,
submits both eyes to the paired VA worker, and reads back
ordinary VA P010 surfaces using `vaSyncSurface` and
`vaGetImage`. It releases surfaces after their last
temporal use.

All 248 pictures match the per-eye software checksums
and the direct transport manifest. NVDEC and VIC each
reach 248 waits without observer diagnostic waits. The
default module exports only its standard init symbol.
The client against that build reports the extension
unavailable before submission. Both the default and
extension-enabled builds pass the ordinary stock VA
Main, Main10 and Main12 tests, with 72 exact frames per
build. All 28 sanitizer tests pass. Stock FFmpeg
recognition of the private stereo hook remains open.

The raw NV12 README benchmark inputs were archived as
lossless `.nv12.zst` files. The decompressed hashes
were verified against the retained raw input manifest.

### Retirement evidence after a failed workload

`retirement-failed-runner-20261208-hUDfLM/` exercises the
traced AVC retirement runner with synthetic worker and kernel
results. A worker exit 74 retains that exit status and records
retirement status 0. A simulated kernel timeout with worker
status 0 makes the runner exit 2 while the retirement check
still succeeds. A worker exit 75 with a retained inode reports
retirement status 1 and identifies the retained buffer. The
existing live exports and inventory files still verify 0/2,748
exports retained for AVC and 0/32 for the pending VIC case.

A healthy VIC timing comparison on Xavier used the same driver
and probe with and without syscall tracing. Under strace, zero
of eight jobs remained pending when the VA IDs were removed.
With only the export observer, eight of eight were still
pending and every exported image matched. The pending-copy
runner uses the observer alone. The failed-workload checks use
synthetic inputs and do not qualify physical retirement after
a real stall.

### Six-worker mixed-codec playback on the current default module

`mixed-six-streams-20261208-1sTQqL/` uses the default
driver built from the same source as the opt-in multiview build
and the pinned stock FFmpeg package from the eec99b3 replay.
It runs two copies each of VP9-to-VP9, AVC-to-HEVC with
B pictures, and HEVC Main 4:4:4 12-to-AVC. The package,
driver, fixtures, command, kernel identity and progress evidence
are recorded in the run directory. The DRM logs are stored as
lossless Zstandard archives with a manifest of the uncompressed
hashes.

All twelve concurrent outputs produced 96 frames per worker
and matched their serial controls byte for byte, including the
decoded frame hashes. Each traced worker submitted NVDEC, VIC
and NVENC work. All six workers submitted NVENC jobs during
a common 2.246-second window in the first batch and a 2.799-second
window in the second. Each worker submitted at least 72 encodes
during its common window. Across the three serial controls
and twelve concurrent workers, the observer counted balanced
acquisitions and releases for 4,314 GEM handles, 14,782 channel
mappings, 105 channels and 60 syncpoints. Removing one unmap
from a saved trace caused the check to fail as expected.

Available RAM stayed above 3,590 MiB and the recorded kernel
window shows no media fault or OOM event. These are short
correctness batches on the shared Xavier at the recommended
six-stream ceiling. The overlap and resource counts come from
userspace traces. Physical retirement after a real engine stall
remains a separate hardware check.

### FFmpeg view selection through the opt-in Tegra hook

`ffmpeg-va-multiview-20261208-L8HZ46/` records a pinned FFmpeg
9.0.2 build with `tools/ffmpeg-vaapi-hevc-multiview.patch`.
It reuses the HEVC parser, per-layer decoded picture buffers,
VA picture records, and normal CLI view selection. Each eye
supplies one coded slice with its own temporal references.
FFmpeg resolves the two-eye driver entrypoint at VA initialization.
Once both layer records are ready, it submits the pair as one VA work item.
The client converts the slices to Annex B and keeps both
surfaces in the normal AVFrame pools. Ordinary single-view
requests use the existing VA picture and slice buffers.

One FFmpeg process selected both views from the prepared
Apple MOV. All 122 presented P010 frames per eye matched the
software time base, timestamps and SHA-256 hashes. The driver
completed 248 NVDEC jobs, including pictures omitted by the
MOV edit, and 244 VIC readbacks. The dependent-only run made
248 NVDEC submissions and matched all 122 dependent frames.
The default module decoded 124 base pictures in the base-only
run and matched all 122 presented base frames. A dependent
request with the default module reported the missing hook
before any NVDEC submit. Ordinary Main, Main10 and Main12
each matched 24 software frames with the patched FFmpeg on the
default module. The recorded kernel windows contain no media
fault or OOM signature. DRM traces are archived with hashes
for the decompressed contents.

The source archive digest, build command and ARM64 binary
are recorded with the results. The checked-in patch applies
without fuzz to the same source and produces byte-identical
`vaapi_hevc.c`. The test uses the prepared MOV with enhancement
parameter sets added to `hvcC`. The follow-up below tests
the original MOV and both configuration box orders.

### Original Apple MOV through FFmpeg

`ffmpeg-direct-apple-mov-20261208-CLCZal/` retains the
prior build's failing run on the original MOV. The sample
description puts `lhvC` before `hvcC`. FFmpeg 9.0.2
discards the early layered record, then reports the missing
dependent PPS on the first access unit. This run submits no
NVDEC jobs.

`tools/ffmpeg-mov-lhvc-box-order.patch` retains the layered
record until the sample description has been parsed. It
appends the additional NAL arrays to the base extradata after
checking the record version, sample length size and array
count. The FFmpeg software decoder and the opt-in VA decoder
share this MOV change. The test also swaps the two boxes in
a local control copy while preserving the media bytes and
offsets.

The software control on the untouched MOV and both hardware
runs match the archived hashes and presentation timestamps for
122 frames per eye. Each hardware run completes 248 NVDEC
jobs and 244 VIC readbacks. On the default driver, the original
MOV's base-only run matches 122 software frames and completes
124 NVDEC jobs. The ordinary Main10 control matches 24
frames. The kernel window reports no media fault or OOM
signature. The original MOV retains its archived SHA-256.
[Apple HEVC Stereo Video Interoperability Profile](https://developer.apple.com/av-foundation/HEVC-Stereo-Video-Profile.pdf#page=9)

### ea4074f Runtime and packaged playback

`runtime-release-ea4074f-20261208-qyZcYW/` records a clean
cross-build of the exact committed source with the pinned
toolchain and dependencies. The default and combined Runtime
module SHA-256 prefixes are `4ea3528e` and `bce4cfd1`. Both
stages export the single libva initializer and pass installed
checks with respectively 30 and 31 capability pairs and 12
exact Main12 P012 frames. The combined build also enables
experimental VP8 and static libvpx rate control.

The local `localhost/go-vod-tegra-vaapi:ea4074f-stock` image
contains the default module. Its FFmpeg and ffprobe match the
pinned parent image byte for byte. The stock codec replay
matches eight saved decode digests and seven native reconstruction
frame digests together with their expected engine job counts.
The initial packaged Main12 run reached all 12 NVDEC and 12
VIC waits before the 25-second harness timeout interrupted
the output stream. The preserved result is incomplete. The
60-second bounded replay completes with the expected digest
and byte count.

The isolated Go-VOD entrypoint loads the pinned daemon and
passes health. HLS serves all five requested seek intervals.
Progressive playback decodes 336 pictures with stereo AAC
and produces an MP4 identical to the eec99b3 output. The MP4
records 336 NVDEC, 672 VIC and 336 NVENC jobs.

The baked-in module also passes a six-worker mixed-codec batch.
The six concurrent outputs match the isolated controls byte
for byte with 96 encoded frames per worker. The common NVENC
submission window is 2.196 seconds. Across the three serial
controls and six concurrent workers, the traces balance 2,591
GEM handles, 8,875 channel mappings, 63 channels and 36
syncpoints. The completed kernel windows contain no media fault
or OOM signature.

The evidence directory records the image ID, build commands,
binary hashes, and test artifacts. Its archive manifest records
the uncompressed hashes of earlier large traces that were
losslessly compressed on Xavier to make room for the replay.

### Concurrent progressive cancellation in the packaged image

`go-vod-concurrent-cancel-20261208-XrYokK/` runs on the
`ea4074f-stock` image with the same pinned daemon and stock
FFmpeg binaries as the playback replay. The test disconnects
one client after a complete MP4 fragment and waits for its
FFmpeg worker to exit. It identifies the peer in the same PID
namespace and checks its DRM submission timestamps against
the disconnect and worker exit.

The cancelled worker exits after 55 and 64 ms in the two
timestamped runs. In each, the peer submits three jobs before
disconnect and at least 1,334 after the cancelled worker has
exited. The peer and same-client retry each deliver all 336
matching pictures and stereo AAC and complete 336 NVDEC,
672 VIC and 336 NVENC submissions. Both 24-picture cancelled
prefixes match their retries at the packet and decoded frame
levels. The original single-client cancellation regression
also passes. No media fault or OOM signature appears in any
of the kernel windows. This checks worker reaping and peer
isolation during a normal disconnect. It does not measure
physical DMA-BUF retirement after a stalled engine.

### Final adversarial review and CPU synchronization repair

The final GPT-6.2 Astra medium review audited `3f31e24` and
the corresponding source, design, and recorded Xavier results.
It confirmed evidence for the vendor traces and source survey,
the independently implemented VA object and execution model,
the advertised codec families, stock playback, six-stream
concurrency, and optional multiview. It withheld unconditional
sign-off because of an error propagation defect and the missing
physical retirement evidence after an actual media engine stall.

The H.264 decoder could consume a plausible status and commit
its reference state even if ending CPU access to the status
DMA-BUF failed. The H.264 encoder could likewise advance state
while the status and packet maps were still open. Sibling
completion paths had the same unchecked map teardown. The
repair checks CPU synchronization before returning status,
committing coded output, or returning the affected 4:4:4
readback and staging data. The destructor still releases
mappings without throwing during exception unwinding. The host
regression makes the DMA-BUF sync END return EIO after reading
a valid-looking NVDEC record. It requires an exception and a
poisoned backing before the caller can consume the result.

`final-sanitizers-3f31e24-20261208-6zigbN/` archives the
reviewed commit's host baseline. Both that build and the repaired
build pass all 28 host tests under ASan/UBSan and separately
under TSan. Three selected tests each pass 25 repetitions per
sanitizer build. The logs record links to the sanitizer runtimes.
`completion-sync-repair-20261208-3SMeGw/` archives the exact
patch, build commands, module hashes, and results.

With the repaired ARM64 stages, all 15 stock codec cases match
their archived results and engine counts. Using the repaired
default module in a temporary mount, the stock Go-VOD
qualification replay serves all five HLS seeks and returns the
same progressive MP4 with 336 pictures and stereo AAC. All six
mixed transcodes match their controls. The repaired opt-in
module plays the original Apple MOV and matches all 244
presented frames, with 248 completed NVDEC jobs and 244 VIC
readbacks. No media fault or OOM signature appears in these
recorded kernel windows.

The documented operational limits remain in force. An ambiguous
VIC completion closes admission on that display session. The
PRIME poison registry fails closed to new identities once 256
retired poisoned identities accumulate. A native driver-owned
PRIME export represents a single picture generation. The
historical VIC and VP9 fault triggers remain unresolved. Physical
DMA-BUF retirement after a genuine engine stall still needs a
same-boot kernel inventory correlated to that worker's exports.

### Same-boot timelines for the archived media faults

`incident-clock-correlation-20261208-NnJQFX/` reads the
original journals in monotonic time and joins their windows
to three archived DRM observer traces. It records the boot
IDs, journal bounds, source hashes and matched events. The
P010 scaling failure has a retained kernel window and command
without a per-job observer trace.

| Incident | First recorded event relative to submit | Later userspace observation |
|---|---|---|
| Cropped AVC encoder input upload | Memory controller reports a VIC read fault 6.713 ms after VIC submit began | VIC wait returns success 224.388 ms after the fault. The first NVENC submit follows 225.447 ms after the fault and its wait does not reach the threshold. |
| P010 encoder padding copy | SMMU reports a translation fault 5.575 ms after the first VIC submit began | VIC wait returns success 0.032 ms after the fault is logged. The first NVENC submit begins 12.930 ms after the fault and reaches its threshold. |
| P010 VPP scaling | The first journal event is an SMMU translation fault | The same address repeats nine times in the kernel window. There is no preserved per-job trace for this run. |
| Segmented VP9 key picture | Memory controller reports an NVDEC write fault 0.460 ms after the raw submit returned | The reported wait nevertheless reaches the threshold about 210 ms after the fault. The firmware reports error 3 and zero decoded blocks. |

The two P010 reports have the same SMMU fault status
(`0x402`), syndrome and context bank, with different IOVAs.
Their translation-fault bit is set. The memory controller
records the same subsequent read and write address pair in
all four incidents, including the unrelated NVDEC job. Those
fields come from the memory controller's error registers.
They cannot identify either P010 fault's SMMU IOVA or the
original mapped surface. The historical snapshots lack a
mapping from either reported IOVA to a specific live backing,
so these results leave the individual memory access and
its cause open.
[Arm SMMU architecture specification](https://documentation-service.arm.com/static/5f900cc0f86e16515cdc08d4?token=#page=198) · [Linux Tegra memory-controller fault reporting](https://github.com/torvalds/linux/blob/master/drivers/memory/tegra/mc.c)

The historical captures establish that a reached syncpoint
threshold can coexist with an engine fault. They also distinguish
the timed-out NVENC wait that followed the AVC upload failure
from the originating VIC transaction. They contain no
before-and-after DMA-BUF inventory, so they do not establish
physical retirement after the incident.

### VIC completion and retirement on the installed Host1x

`vic-fence-error-audit-20261208-kmx4bn/` records the installed
`36.5-3.fc45` module package, its source pin
`068f5522ef784bc77bc8cf09ea8dafb2d1fa0670`, and the exact
completion paths from that pin.

- Tegra DRM publishes the returned Host1x threshold and
  creates the optional output syncobj fence from that same
  threshold. The fence's interrupt path signals it without
  consulting VIC firmware status. Its separate 30-second
  timer may report `ETIMEDOUT`. Switching to sync-file status
  would not detect the archived VIC failures whose waits
  reached the threshold.
- The DRM job's channel timeout is ten seconds. CDMA checks
  the threshold again and returns early if it has already
  been reached. The unresolved timeout path freezes command
  DMA and processes affected jobs. The cancellation branch
  marks jobs cancelled, then queue retirement unpins the job.
  The DRM release callback drops its mapping and memory-context
  references. This is the source-level retirement sequence.
  The archived faults lack a correlated kernel DMA-BUF inventory
  that verifies the physical outcome.
- The kernel source defines `tegra:job_submit`,
  `tegra:job_postfence` and `tegra:job_timestamps`. The first
  two associate a kernel job ID with the userspace syncpoint
  and threshold. On Tegra194 VIC the optional profiling record
  supplies start and end timestamps. It carries no error status
  and the release callback emits it only when the start field
  was written. Collection on this host requires access to
  protected tracefs.

A healthy replay with the reviewed synchronization-repair
module kept all eight VIC jobs pending after VA ID teardown.
Each exported image matched and the observer recorded all
32 export identities. The live retirement runner now defaults
to that module. The replay ran without the protected DMA-BUF
inventory, so it validates pending completion and pixel output.
For the outstanding gate, correlate an actual failed worker's
kernel job and fault with its same-boot exported buffer
identities before and after retirement.

### Six-stream soak after the CPU synchronization repair

`repaired-six-stream-soak-20261208-oB7jWE/` records 16 batches
of six workers using the repaired default module mounted in the
stock-image harness. All 9,216 concurrent frames and all encoded
files matched the serial controls. Across the 96 concurrent workers
and three controls, all 99 trace archives verified. The workers
balanced 28,481 GEM handles, 97,573 mappings, 693 channels and
396 syncpoints. Host sampling covered 192 seconds. The lowest
available RAM was 3,731.9 MiB. No media fault or OOM was logged.
The `--compact` option compresses verified traces and hard-links
byte-identical encoded outputs to their serial controls.

The local image `localhost/go-vod-tegra-vaapi:a3cb0b9-stock`
contains the same default module used in the soak. Its image ID is
`sha256:7a57d836f7c451c2c6ade160ee13e9b8f44fc3bbd71524c5982e21d244210561`.
FFmpeg and ffprobe match the pinned parent binaries. Using the
packaged module, the isolated Go-VOD entrypoint passed health and
all five HLS seeks. The progressive MP4 matched the previous
qualified file byte for byte and decoded to 336 pictures with
stereo AAC. The trace recorded 336 NVDEC, 672 VIC and 336 NVENC
jobs for that MP4. The kernel window contained no media fault or
OOM signature. The package manifests, invocation and playback
logs are in the same evidence directory as the soak results.

### Media clocks during matched decode and encode

`engine-clock-comparison-MPaF5Z/` repeats the slower README cases
with the local a3cb0b9 stock-FFmpeg VA image and the pinned nvmpi
image. Each stream count has two trials per backend in alternating
order. The host sampler reads clock frequency and runtime power state
at roughly 50 ms intervals. Only active-device observations within
the common worker time window count. The installed Tegra drivers
implement devfreq current frequency using the Linux clock framework's
`clk_get_rate`. All 3,411 active engine observations matched the
configured maximum and the highest exposed operating frequency.
NVDEC ran at 793.6 MHz, NVENC at 729.6 MHz and VIC at 601.6 MHz
in those observations. Runtime-active status includes idle intervals
before autosuspend. Job attribution requires separate submission traces.

| Workload | One stream VA / nvmpi, aggregate fps | Two streams VA / nvmpi, aggregate fps |
|---|---:|---:|
| 1080p HEVC Main encode | 25.9 / 28.5 | 42.3 / 48.4 |
| 480p AVC encode | 73.5 / 89.4 | 129.5 / 146.3 |
| 4K HEVC Main10 decode and readback | 4.5 / 5.5 | 9.1 / 11.6 |

These are short end-to-end measurements on a shared Xavier.
They include launch time. The decode case includes CPU readback
and rawvideo output. The rates, trial intervals, power states and
frequency limits are retained with the run.

### Xavier NX processing-rate query

`va-rate-o48tfr/` records the ARM64 module, probe and query results.
The stock libva host client and Jellyfin libva container client
returned identical default rates on 16 profile/entrypoint pairs. The
existing bounds check passed for all 30 default pairs. A masked
module identity in the container suppressed model-specific reporting.
The public API checks also cover a zero-initialized query, unsupported
quality settings, video processing, and a destroyed config ID. This
qualification exercises the reported hardware estimates and API
behavior on Xavier NX.

### Private 4:4:4 uploads and cropped UHD AVC decoder handoff

`encoder-padding-444-20261208/` records the local ARM64 build and
paired Xavier runs. AVC lossless 4:4:4 and HEVC Main 4:4:4 8/10-bit
at 320×240 and 854×480 produced identical coded and reconstructed
hashes across all six comparisons. Both AVC reconstructions also
matched their input bytes. Three successive NV24 and P410 image
uploads at 854×478 each returned the original visible bytes.

Two eight-picture 3834×2150 AVC transcodes each returned packet
digest `9aac9d0a…`. Both builds submitted 16 NVDEC, 32 VIC and
16 NVENC jobs in total. Matching the channel relocations to GEM
backing inodes shows the candidate detiled directly into the next
upload's input on all 16 pictures. The baseline used distinct
backings every time. The 2,960-byte VIC upload configuration matches
the corrected padded standalone control, and its linear UV offset
remains 8,294,400 bytes. The kernel log window has no media fault.

### Host waits in the HEVC Main upload and encode path

`hevc-handoff-20261208/` contains the interval table, parser and
input hashes for four existing `hevc-residual-DAxpH6/watched-final/`
traces. Two concurrent workers encoded 1920×1080 HEVC Main CBR I/P.
Each worker submitted 72 pictures. Dropping its first and last eight
leaves 112 pictures per input mode. Times below are medians in
milliseconds, measured from the userspace observer. The repeat mode
reused eight uploaded frames. The disk mode uploaded each new frame.

| Interval | Repeat | Disk |
|---|---:|---:|
| Linear padding submit returned to VIC wait returned | 0.955 | 1.131 |
| Linear padding wait returned to tiling submit began | 3.148 | 3.830 |
| Tiling submit returned to VIC wait returned | 0.963 | 1.018 |
| Tiling wait returned to NVENC submit began | 0.603 | 0.614 |
| Previous NVENC wait returned to next NVENC submit began | 9.562 | 10.848 |

The last two intervals have different endpoints. Queueing NVENC
on the final VIC threshold can remove one worker wakeup and overlap
encoder setup with tiling. The preceding linear padding, its CPU
edge extension and previous packet retirement still occur. These
intervals include observer overhead and do not predict untraced
throughput gains.

The encoder's final tiled input is private. No CPU pixel read is
needed between that tiling operation and NVENC. VIC currently owns
the exclusive destination reservation and its channel mappings until
it observes its threshold. A hardware wait requires passing ownership
of that same backing to NVENC and keeping the producer syncpoint alive
through consumer retirement, including ambiguous submissions. A
preparation slot for the *next* picture additionally needs a separate
tiled input while NVENC reads the current one. Source epochs, retained
VA references, failed dependencies and cancellation must follow the
queued input. Encoder packet/status checks still precede publication
of the reconstructed reference and prediction-state updates.

### Private NV12 producer-prepared HEVC padding

`root-nv12-padding-bckWvH/` compares the native candidate against an
identically compiled main at 8457bdc. Private eligible NV12 uploads
populate the coded footprint once. VIC-produced surfaces extend just the
uninitialized edges before tiling. The original P010 eligibility is retained.

Two concurrent 144-frame HEVC Main CBR I/P encodes improved from median
77.85 to 88.50 aggregate fps for 1920×1080 uploads. For VPP to 1280×720,
the medians were 107.16 and 112.07 fps; one of three pairs favored the
baseline. Every candidate bitstream matched its corresponding control.
Separate traced 48-frame runs per worker eliminated 96 VIC jobs across
the pair in both workloads. Median steady encoder completion-to-next-submit
gaps were 6.14 and 7.92 ms for baseline and candidate uploads, and 8.17
and 8.50 ms after VPP. Those single traced trials retain material feed
gaps despite the aggregate throughput improvement.

All 29 default tests passed, including byte-wise cropped upload and edge
oracles for NV12 and P010. The 8-bit split PRIME, cropped 10-bit split
PRIME and JPEG table-reuse hardware controls matched the baseline.

### HEVC lookahead input availability after private NV12 padding

`hevc-lookahead-KnT7UV/` correlates successful return from the public
vaEndPicture call with the already qualified direct HEVC Main CBR
upload path. Two independent FFmpeg processes encoded 96 pictures each
on separate NVENC instances. Both encoded outputs matched byte for byte.
The process-local recorder and DRM observer use CLOCK_MONOTONIC.
Each process recorded exactly one VA context and 96 successful admissions,
matching 96 encode jobs in order for the I/P workload.

For pictures 5 through 95 in each stream, the next picture had already
returned successfully from vaEndPicture before the current NVENC submit
returned in all 182 cases. The median interval from submit return to the
worker observing the reached threshold was 13.0 ms on each engine.
This establishes queue availability for a one-picture preparation
experiment. The interval includes host wakeup latency. It does not
measure firmware service time or guarantee that VIC preparation can
overlap its full duration. The worker must still check the next job's
source generation and readiness before using its backing.

### One-picture HEVC Main input lookahead on Xavier

The worker can select the immediately following queued P picture in the
same progressive NV12 session before submitting the current P picture.
Eligibility requires matching dimensions, coding configuration, and a
private, linear source with initialized HEVC edge samples. It excludes
reordered streams and CPU-busy, failed, shared or tiled source surfaces.
The job queue retains that input while VIC tiles it. Preparation runs
after the current NVENC submit and before its usual completion wait.
It does not submit the following encode or commit its prediction state.
At consumption the worker still checks the actual references, backing
identity and per-job preparation result. The secondary tile is allocated
on demand. Failure to obtain spare memory leaves normal tiling available.
Reconstruction download invalidates any lookahead using its staging slot.

`hevc-lookahead-KnT7UV/release/` compares against the already optimized
NV12 padding build on Xavier NX. Both independent FFmpeg processes used
1920×1080 NV12 at 24 Hz, HEVC Main CBR at 2 Mb/s, GOP 48, and I/P pictures.
Three paired 192-picture trials per worker increased median aggregate
throughput from 72.56 to 80.03 fps. Each pair favored lookahead. Every
encoded stream matched its corresponding control byte for byte, which
also fixes its actual bitrate and reconstruction. Median worker CPU time
was 11.24 vs 11.57 ms per picture. This optimization targets elapsed time.
A 72-picture scaled VPP control also matched byte for byte.

The separate two-worker trace counted 144 VIC uploads in each build.
In 81/134 measured transitions the candidate submitted the next VIC job
between the current encoder submit return and its independently observed
fence completion. The baseline count was 0/134. Median observed feed gaps
were 3.81 and 3.37 ms respectively. An earlier prototype run on the same
host recorded 1/134 vs 127/134 and 3.97 vs 0.62 ms. Queue availability
and host wakeup timing vary. These intervals establish overlapping
submission, without resolving the firmware execution time of each job.

On the final binary a client cancelled HEVC playback after at least 24
frames. FFmpeg exited in 0.36 seconds and a fresh 96-picture encode
matched the independent control. Host tests cover NVENC timeout/invalid
status during successful lookahead, VIC failure during a successful
encode, spare allocation refusal, and consuming a prepared slot without
a duplicate upload. All 29 tests passed; the encoder fault suite also
passed 25 repetitions. The hardware qualification window had no media
fault or OOM signature.

The separate 144-frame null-output sweep measured 46.61→49.00 fps with
one stream and 88.94→95.27 fps with two. Median first reported output
moved from 904→892 ms and 992→926 ms respectively. Among candidate counts
1 through 8 and 16, six was the smallest within 5% of the peak median.
Six streams reached 122.77 fps with first output at 1.45 s; eight reached
124.06 fps at 2.05 s. Sixteen fell to 114.22 fps. Five and seven were
slower than their even neighbors in these short shared-host trials.
These figures describe this HEVC workload and source generator only.

### Single-stream nvmpi comparisons after HEVC lookahead

On Xavier NX at efb0582, three paired trials per workload alternated
backend order. Each trial launched a fresh FFmpeg process in a warm
container. Entries are medians. FPS includes process startup and exit.
The first-output metric is the first nonzero FFmpeg progress report,
sampled at a requested 50 ms interval.

| Workload | VA first report (ms) | nvmpi first report (ms) | VA fps | nvmpi fps |
|---|---:|---:|---:|---:|
| Encode 480p AVC from NV12, 120 frames | 656 | 628 | 108.22 | 111.89 |
| Decode 4K HEVC Main10 to CPU P010, 48 frames | 1221 | 1612 | 5.72 | 6.27 |
| Transcode 720p AVC to 480p AVC, 120 frames | 730 | 946 | 70.21 | 59.23 |

Each metric favored the same backend in all three paired trials for
its workload. The 4K result includes readback and rawvideo output
preparation. Isolating device-resident decode from download would
help attribute the difference. The AVC encode comparison used the
same source and rate target. Output quality equivalence was not measured.

The on-board evidence directory
`~/Containers/recognize-backend/state/vaapi-tegra-review/nvmpi-witness-QdJ6rg/`
contains the harness, module checksum, per-trial commands and results.

### Shared NVENC input staging on Xavier NX

Commit `f90e9e8` generalizes one-picture lookahead to disposable input
preparation for AVC, HEVC Main/Main10 and VP9. The worker can fill one spare
tiled slot while the encoder owns the other. Only the immediately following
job on the same session is eligible. It must have a ready private linear
source in a compatible layout. The codec validates its references, rate
control and reconstruction when it consumes the job. Already prepared AVC
surfaces use their existing handoff. Shared, reordered and special padding
paths retain their established ordering. No configuration switch is needed.

The on-board evidence is in
`~/Containers/recognize-backend/state/vaapi-tegra-review/main10-readback-isolation/`.
The earlier control is `e4c800c`. Both modules used the same ARM64 toolchain
and compiler flags. The untraced runs used ordinary FFmpeg hardware uploads.
Separate 48-frame runs compared bitstreams and counted encodes whose
submission-to-observed-completion window included a VIC submission return.
Control and candidate counts were 0 and 46 for 480p AVC, 0 and 45 for 1080p
AVC, 0 and 46 for 720p VP9, 24 and 23 for 1080p HEVC Main, and 0 and 23 for
1080p Main10. Host timestamps measure submission overlap. They include
worker wakeup time.

The independent decode control kept the same 48-frame 4K Main10 input and
varied only FFmpeg's output path. Two runs per variant gave 1.24–1.32 s for
device-resident wrapped frames, 5.44–5.53 s for downloaded P010 wrapped
frames and 8.62–8.73 s for downloaded P010 rawvideo. These are process
elapsed times including startup, teardown and the null muxer. The experiment
isolates the cost of requesting CPU-visible output and packaging it. It
does not time NVDEC alone or isolate the cause of the nvmpi readback lead.

Median process throughput from three paired trials per cell, in fps.
One worker encoded 240 frames. Two concurrent workers each encoded 120
frames, timed from launch to both exits. Every candidate bitstream matched
the corresponding control byte for byte.

| Workload | 1 stream control | 1 stream shared | 2 streams control | 2 streams shared |
|---|---:|---:|---:|---:|
| AVC 854x480 | 65.93 | 111.74 | 104.67 | 109.79 |
| AVC 1920x1080 | 50.54 | 59.71 | 65.65 | 65.21 |
| VP9 1280x720 | 80.86 | 88.39 | 66.44 | 69.32 |
| HEVC Main 1920x1080 | 48.00 | 49.22 | 69.46 | 70.22 |
| HEVC Main10 1920x1080 | 43.07 | 44.01 | 57.20 | 57.37 |

The shared host showed substantial run-to-run variation. In particular,
an earlier 480p AVC comparison measured 123.71 to 137.30 fps. Treat the
direction across repetitions and the hardware trace as stronger evidence
than any one percentage gain. In a separate repeat of the original
120-frame container test, the final VA driver reached 106.24 fps versus
113.32 fps for nvmpi. First nonzero progress reports arrived at medians
of 686 and 648 ms respectively. This test used different FFmpeg clients
from the native control/candidate comparison.

### Profiling the remaining Xavier nvmpi leads

The baseline was the shared-staging driver at `47c68e2`. Both stacks ran
on the Xavier NX with the same fixtures. The 480p AVC time-stamped FFmpeg
trace reached its first mux submission 71 ms after the first demux record
on VA and 113 ms on nvmpi. In a separate untraced 600-frame run, median
throughput including Podman launch was 242.7 and 210.8 fps respectively.
The earlier 120-frame measurement used periodic FFmpeg progress reports.
Short-process overhead and sampling obscured the first-packet comparison.

The 4K Main10 trace showed a genuine sustained CPU-output deficit.
On the baseline driver across 49 transfers, median times were 132.1 ms to
allocate and initialize VAImage pixels, 4.6 ms to obtain detiled linear
pixels, and 6.5 ms for the mapped transfer. The latter included 4.6 ms of
row copies. FFmpeg destroys and creates an image of the same size for
each transfer. Commit `a60b084` lets the display retain one allocation
for the next equal-size image and value-initializes the new image. The
4K P010 output hash matched the previous driver. With the same commit,
the coded-buffer capacity stays in the VA object metadata and a successful
encode transfers its finished packet into the VA buffer. The existing
capacity check still gates reconstruction and packet publication.
The live test confirmed overflow propagation and stable repeat maps.

Use `tools/measure-ffmpeg-packets.c` to build an executable for the benchmark
images and pass it to `tools/benchmark-xavier-media.py --packet-timer`.
One timestamp brackets the fork/exec of FFmpeg inside the warm container,
another marks receipt of the first flushed FFmpeg pre-mux packet record,
and the last follows process exit. The timer counts all records. It includes
dynamic loading and FFmpeg setup. The harness also records host launch
and exit times to expose Podman overhead separately. With a rawvideo input
and one software-only wrapped frame, process-to-packet medians were 99.1 ms
for the stock Jellyfin FFmpeg and 26.6 ms for the Jetson FFmpeg in five runs.
These are whole software pipelines; the difference cannot be attributed
entirely to the dynamic loader.

The first five 1080p HEVC VA uploads exposed another cost. Copying to a
fresh cacheable NvMap allocation took 16–18 ms. Reused mappings took about
0.6 ms. A separate five-round CPU microbenchmark allocated 3,342,336-byte
surfaces on the board. Median fresh cacheable allocation/map plus DMA start
was 0.54 ms and the first copy took 15.74 ms with 816 minor faults. With
`MAP_POPULATE`, those steps took 1.67 and 0.50 ms and the copy incurred
zero minor faults. The DMA start/end brackets were identical. Write-combined
populated memory still took 3.26 ms for the copy. A paired encoder experiment
also favored retaining cacheable upload memory.

Raw commands, timestamps, traces, microbenchmark source and output are in
`~/Containers/recognize-backend/state/vaapi-tegra-review/paired-media-profile/`.

#### Page size and first touch

The running Xavier kernel uses 4 KiB base pages. Its anonymous THP policy
was `madvise` with a 2 MiB PMD size. Seven rotating trials used fresh
2 MiB-aligned mappings and the same 3,342,336-byte copy. Mapping advice,
optional prefaulting and the first copy were timed together. DMA access
was explicitly synchronized. Times below are medians in milliseconds.

| Backing | Base pages | Huge-page hint | Prefault | Huge-page hint and prefault |
|---|---:|---:|---:|---:|
| Anonymous CPU memory | 16.86 | 6.85 | 3.00 | 1.72 |
| Cacheable NvMap DMA-BUF | 15.58 | 15.57 | 1.17 | 1.12 |

For anonymous memory, `smaps` reported 2,048 KiB in anonymous huge pages
and minor faults dropped from 816 to 305. The NvMap mapping reported
`THPeligible: 0` and 816 base-page faults with either hint. Prefaulting
can service those faults during one syscall instead of repeatedly returning
to the faulting user instruction. With the driver's `MAP_POPULATE` path,
the *copy* incurred zero minor faults after the mapping was created. This
experiment measured initial CPU access. It did not change the kernel's base
page size or the IOMMU mappings used by NVDEC, VIC or NVENC.
See the [Linux THP documentation](https://docs.kernel.org/admin-guide/mm/transhuge.html).

The reproducible test is `tools/benchmark-nvmap-read.c --first-touch` (compile
using the command at the top of that source). No global THP or kernel
configuration change is required. Raw measurements are in `thp-anon.tsv`
and `thp-nvmap.tsv` under the profiling directory above.

#### Direct scaling and overlap on mixed AVC displays

The historical fragmented-MP4 comparison uses decoder-side resize in
nvmpi. Its 48-output-frame trace had work on both physical NVDEC and NVENC
instances. Read-ahead and drain produced more submissions than output
frames. The serial VA trace had 54 NVDEC, 97 VIC and 48 NVENC submissions.
Remembering actual AVC use of a private VA surface allows VIC to scale
directly to the encoder layout on subsequent writes. The matched trace at
`f87a4be` recorded 54 NVDEC, **54 VIC** and 48 NVENC submissions, with
identical fragment bytes.

A mixed AVC display can also issue work on an encoder thread while its
media worker decodes or scales a different frame. Dequeue order stays FIFO.
The scheduler checks the encode input, reconstruction, references and the
other job's participants. An intersecting surface or external sharing keeps
execution serialized. Each standalone codec continues to use one worker.
CPU transfers, codec status checks and reconstruction publication retain
their completion requirements.

On the two original 336-frame clips, three alternating runs compared direct
handoff alone, overlap, and nvmpi. Median **single-stream launch-to-exit
fps** were 133.4 / 216.6 / 134.5 on clip A and 133.2 / 213.0 / 138.9 on
clip B. The dual-stream medians were 266.3 / 394.3 / 206.8 fps. All VA
fragment bytes matched the prior driver on each clip. This historical
harness runs the VA client on the host and includes Podman forwarding for
nvmpi. Its first-to-last fragment interval excludes the initial buffering;
single-stream nvmpi achieved 259–261 fps on that narrower measurement,
versus 233–241 fps for the concurrent VA prototype. The separate in-process
benchmark captures FFmpeg packet timing on both sides.

The native test suite passed 29/29. The mixed-display regression held one
decode at its fence and exercised independent progress, a shared source,
a dependent source, and propagation of a failed decode. It passed 30
consecutive repetitions and another 10 under ThreadSanitizer.

#### What the timing boundary changes

On a continuous 1,344-frame 720p input, the mixed-worker driver and direct-handoff
control produced identical MP4 bytes. Three fragment-delivery trials on Xavier
measured 229.8 aggregate fps for the mixed worker, 134.4 for handoff alone and
197.3 for nvmpi. Over the middle 1,000 fragments observed by the host reader,
the medians were 236.0, 138.3 and 243.4 fps respectively. A second five-round
comparison measured 244.1 versus 234.1 middle-interval fps for the selected
driver and nvmpi. The ordering of this narrower metric varied on the shared
host. A looped-input attempt stopped in the nvmpi decoder during a seek and
was excluded. The successful long tests read one continuous file.

A separate five-round check timed FFmpeg's own pre-mux output inside the
process launcher and wrote fragmented MP4 to the null device. Keeping the
timing pipe local removes Podman forwarding from the first-packet and
middle-rate measurements. The middle window used packets 32 through 304
on the short clips and 100 through 1100 on the continuous clip.

| Input | First packet, VA / nvmpi ms | Whole process, VA / nvmpi fps | Middle window, VA / nvmpi fps |
|---|---:|---:|---:|
| Original clip A | 148 / 661 | 148.8 / 102.8 | 167.1 / 133.6 |
| Original clip B | 165 / 626 | 158.9 / 97.5 | 172.9 / 126.1 |
| Continuous clip | 112 / 766 | 255.5 / 146.5 | 261.5 / 181.8 |

These observations have different endpoints from first-to-last delivery at
the host. They do not establish an intrinsic NVENC service time. A separate
candidate reduced DRM PRIME imports from 133 to 89 in the traced transcode
by reusing a private, unretained AVC reconstruction. It reproduced the
bitstreams and passed the retention tests, but its timing gains varied by
clip. The candidate is on `perf/private-avc-reconstruction-reuse` at
`15d3b13`. The selected driver keeps the mixed-worker and direct-scaling
changes.

In the seven-pair AVC encode experiment a cacheable encoder staging slot
had mixed results across stream counts. The production driver keeps its
existing slot cache policy. For CPU-visible surfaces, the repeat page-size
control also illustrates why global THP policy was left alone. The huge-page
hint sometimes yielded no anonymous huge pages at all. In that run the
anonymous first write took 17.16 ms without the hint and 17.74 ms with it.
Prefaulting with base pages took 3.19 ms. The cacheable NvMap result with
prefaulting was 1.17 ms in both experiments.

#### Final packet-timed acceptance

The [paired measurements](benchmarks/media-summary.json) and
[throughput chart](benchmarks/throughput.svg) report the selected `138891c` driver in the stock VA-API container. All
six workload outputs matched the prior VA driver by SHA-256. All 72 timed
backend trials in `confirmed-matrix/trials.json` completed the requested
frame counts (three paired trials at each workload and stream count).
VA had higher median aggregate fps in all 12 configurations. Its median
first packet was earlier in 11. In the remaining one-stream 480p AVC
encode, VA took 129.885 ms and nvmpi 129.837 ms, a 0.037% difference.
VA reached 253.4 fps to nvmpi's 236.3 fps. The individual trials varied
more widely. In two earlier comparison sets of five and twelve trials,
the latency ordering changed; pooled medians were 124.05 and 123.91 ms.
The observations support practical parity for this workload on the tested
Xavier. They do not give a sub-percent confidence bound for all host loads.

At seven simultaneous 336-frame 720p-to-480p transcodes, three rotating
comparisons measured 422.4 aggregate fps and 246 ms to first packet for
the selected driver, versus 163.5 fps and 1,353 ms for nvmpi. The earlier
prefault-only VA driver reached 416.1 fps and 223 ms in the same run.
Thus the mixed worker's largest gains were below saturation. In a live
two-client cancellation check, the cancelled FFmpeg exited 138 ms after
SIGTERM. The peer completed all 336 frames with its control hash, and a
fresh retry of the cancelled clip also matched its control.

For a per-packet trace, invoke `measure-ffmpeg-packets --timestamps` before
the FFmpeg command. `STAMP` records use the same monotonic clock as the
final `PACKETS` summary. The durable copy of this investigation is at
`bunnybox.lan:Projects/build-scratch/nvenc-shared-Lq389N/xavier-evidence/`.
Older intermediate objects and test binaries from the pre-qualification
builds were checksum-verified and moved to that workspace's
`archived-objects/` and `previous-native-objects/` directories.

#### Final redundancy audit

The audit compared isolated ARM64 builds against `4b74c12` on Xavier NX.
Ten codec files now share the fixed-size parameter reader, including three
encoders that also share the misc-record reader. The consolidation removed
95 net driver lines and kept the duplicate-record and exact-size checks.

When vaCreateBuffer receives initial data, it now copies those bytes directly
into owned storage. With null data, ordinary VA buffers still read back as
zero, and coded buffers still allocate their payload on publication. The
Xavier control in `tools/benchmark-va-buffer-create.c` checked both contents
contracts and measured creation plus destruction across six alternating pairs.

| Supplied payload | Previous µs | Direct copy µs |
|---|---:|---:|
| 1 KiB | 0.746 | 0.730 |
| 16 KiB | 2.017 | 1.391 |
| 256 KiB | 32.730 | 21.781 |
| 3 MiB | 481.487 | 346.636 |

The direct copy won all six pairs at each of the three larger sizes. In the
combined six-pair, 336-frame check, median AVC decode throughput was
217.7 versus 216.1 fps and transcode throughput was 212.4 versus 215.6 fps
(control versus candidate). Each workload favored each build in three of
six throughput pairs. The measurable benefit is buffer-operation latency;
the end-to-end runs did not establish a consistent pipeline speedup.
All 29 native tests passed and the six media workload hashes matched.
Builds, logs and paired evidence are under
`bunnybox.lan:Projects/build-scratch/va-buffer-audit-VAAvJc/`.

#### Broader source audit

The comparison baseline was `da3cff9`. The audit covered codec command
construction, GEM allocation and channel ownership, VA profile and queue
dispatch, parser state, build registrations, and repeated qualification-tool
logic. The production changes were chosen for simpler maintenance.

- Six implementations share the Host1x register-write and relocated-address
  helpers in `src/media_methods.hpp`: AVC and VP9 encode, VP8 decode, JPEG
  encode and decode, and VIC. Each caller still selects its register, buffer
  range and relocation flags. The complete matched ARM64 driver before and
  after this extraction had SHA-256
  `5458fe91530adfb2bfd15f41598b3e0a2e78ca685823d4ea072c5434250b94df`.
- The internal VP9 parser had no reader for its two stored render dimensions.
  It still consumes both syntax fields and uses the coded dimensions for
  decode. The parser test now also supplies a distinct render size. The VP8
  entropy-refresh field, in contrast, has a consumer in `vp8-inspect`.
- CMake now shares the regular tool/test declarations, the common VA source
  list and the feature-definition loop. Targets with special dependencies
  retain those dependencies. The generated target and CTest name inventories
  matched. The default native build passed all 29 tests. The multiview-enabled
  driver and probe also built with tests disabled.

The wider transport candidate `perf/shared-media-transport` at `f82fe4e`
also shares submission descriptor construction and replaces ten buffer
wrappers with `ChannelMapping`. It preserves allocating versus importing a
backing, per-engine permissions, the optional VIC wait, and the output
sync object. The six standard workload hashes matched the control, as did
additional JPEG and VP9 encode/decode checks. AVC decode startup was slower
in two initial timing sets. A 12-pair same-container repeat yielded median
first-packet times of 208.23 ms (control) and 210.89 ms (candidate), with
throughput wins split six to six. The evidence did not establish an end-to-end
gain or reliably neutral latency for the wider change.

One remaining tools-level opportunity is the common four-signature media
fault expression in 64 qualification tools. A further retention check also
matches OOM. A shared pattern file could address signature drift; the callers'
exit handling, diagnostic output and extra conditions would still need to be
preserved. Standalone probes and feature-gated paths were not classified as
dead from an absence of internal callers.

Raw results and build logs are on bunnybox in
`~/Projects/build-scratch/va-buffer-audit-VAAvJc/broader/`.

#### Release inlining, branch layout and constant JPEG tables

Four GCC 13 ARM64 Release builds of the shared-transport research branch
used the same `-O3 -DNDEBUG -std=gnu++23` flags. The baseline was `f82fe4e`.
The hints build marked the 11 failed-submit and 11 fence-timeout arms with
standard `[[unlikely]]`. The inline build made the gather submission
definition visible in the header. The combined build applied both changes.

The hint-only driver and baseline matched by SHA-256. The combined and
inline-only drivers also matched. In AVC decode the submit result already
uses `tbnz w0, #31` to branch to the error handler. The fence wait uses
`tbz w0, #0` to branch on failure. Both normal paths fall through.
Header visibility eliminated all 11 direct calls to the descriptor builder.
Eight alternating pairs of 10-million-iteration CPU-only measurements gave
6.886 ns per descriptor out of line and 6.603 ns inlined. This excludes
the kernel submission and the engine work.

One warm container ran eight balanced trials per configuration for each
192-frame workload. All output hashes matched within each workload. Since
the hints produced identical modules, the table pools the 16 measurements
per distinct binary and workload.

| Workload | First packet, out of line / inline (ms) | Aggregate fps, out of line / inline |
|---|---:|---:|
| 720p AVC decode | 190.90 / 196.49 | 202.07 / 197.08 |
| 720p AVC to 480p AVC | 206.78 / 207.24 | 124.11 / 124.46 |

The timings give no consistent end-to-end advantage for inlining here.
The experiments and benchmark sources are on `perf/transport-layout-combined`;
`perf/transport-layout-inline` and `perf/transport-layout-hints` isolate
the changes. Production retains its C++17 minimum.

The separate NVJPG change on main precomputes the four standard Huffman
tables in a constexpr firmware setup template. Each call copies the
template and writes the runtime geometry, pitch and quantizers. A C++17
constexpr object enforces constant initialization. Explicitly copying the
array let GCC use read-only data and reduced the setup function from 760 to
600 bytes versus baseline. At module level read-only data grew by 4096
bytes and the text section by 3936 bytes. In eight paired trials the
setup operation fell from 1792.87 to 650.01 ns and won all eight pairs.
Median hardware encode throughput for 192 frames of 320x240 MJPEG rose
from 158.58 to 164.96 fps, with six of eight pairs favoring the change.
All encoded bytes matched. A separate comparison matched every byte of
the 4096-byte setup over two input formats, five widths and all 100 quality
settings. Both the selected JPEG build and combined transport experiment
passed the 29 native tests.

`tools/benchmark-jpeg-setup.cpp` reproduces the setup timing. Commands,
module identities, native results, disassemblies and raw board measurements
are in `bunnybox.lan:Projects/build-scratch/transport-layout-rbFUlH/`.
