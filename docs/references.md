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
