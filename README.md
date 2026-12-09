# Tegra VA-API driver

An independent libva driver for NVIDIA Tegra194 (Jetson Xavier NX).
It submits decode to NVDEC, image processing to VIC, video encode to
NVENC, and baseline JPEG work to NVJPG through Tegra DRM and Host1x.
The stock VA-API path has been qualified on Xavier with the Jellyfin
FFmpeg binaries shipped by Go-VOD. [Design](docs/design.md) · [Acceptance](docs/acceptance.md) · [Trace evidence](docs/references.md)

## How it works

A libva display owns a worker that admits picture and processing jobs,
tracks referenced surface generations, and publishes results after
checking the engine fence and firmware status. Sessions keep codec
scratch and reference state. Owned GEM or NvMap backings and channel
mappings follow the lifetime of the work that uses them. The driver
keeps unresolved submissions pinned and blocks reuse of participating
backings when completion is ambiguous. [Object model and synchronization](docs/design.md)

| Area | Tegra VA-API | Compared nvmpi stack |
|---|---|---|
| FFmpeg integration | Uses the ordinary libva driver interface with a compatible VA-API client | Uses patched FFmpeg codec wrappers and NVIDIA Multimedia API userspace |
| Decode, scale and encode | Can keep surfaces on the device between NVDEC, VIC and NVENC | The qualified stack supports hardware decode and encode. Its measured Go-VOD configuration uses software conversion or scaling in some paths |
| Surface sharing | PRIME2 DMA-BUF import/export, with layout and modifier checks. A compatible client can retain native backing for selected decode paths | Exposes the surface and output formats supported by the wrapper and vendor stack |
| Resource ownership | Explicit per-job mapping, reference, completion and error handling in this driver | Buffer negotiation and engine submission run through the NVIDIA vendor stack |
| Deployment | The Go-VOD recipe adds the VA module to the pinned stock image and retains its FFmpeg binaries | The nvmpi image packages the patched binary, shim and its required NVIDIA userspace libraries |

Both paths use Xavier's media engines. A VA client that asks for CPU
readback still pays for detiling and transfer. The differences in
throughput depend on the input codec, output path, filtering and how
many streams are active. [Compared nvmpi source](https://github.com/danhansen/jetson-nvmpi/tree/9ebc1da259420a9a8e4adbf86574a63707bf1322) · [Go-VOD package evidence](docs/references.md#eec99b3-runtime-and-stock-package-replay)

## Codec coverage

| Operation | Default driver | Optional or in progress |
|---|---|---|
| Decode | AVC, HEVC Main through Main12 and tested 4:4:4 profiles, VP9 Profiles 0 and 2, VC-1, MPEG-2 Main, MPEG-4 Part 2, baseline JPEG | VP8 is opt-in. An opt-in MV-HEVC VA client matches both eyes across the full Apple test clip |
| Encode | AVC, HEVC, VP9 Profile 0 CQP, baseline JPEG | VP9 CBR/VBR requires a matching libvpx RTC build |
| Processing | VIC scale, crop, rotation, color conversion and tiled/linear transfer on qualified formats | Native layout use depends on the client, format and modifier |

See the acceptance matrix for exact profile, pixel format and resolution
limits, VP8 resize behavior, and paths that need further qualification.
[Codec matrix](docs/acceptance.md#xavier-nx-capability-audit)

### Platform scope

Xavier NX (Tegra194) is the board-verified implementation. The Orin
(Tegra234) port is open and deferred until an Orin board is available
to validate command submission, output correctness and engine capabilities.
Orin entries in the capacity catalog are published manufacturer ratings.

### Concurrent codec sessions

Xavier has two NVDEC engines and two NVENC engines. Decoder and encoder
sessions independently share their respective engine pairs. Each session keeps one
engine for its lifetime, including keyframes and encoder reconfiguration.
Sessions independently reserve the first available slot using a nonblocking
Linux open-file-description lock on their DRM node. Successive slots alternate
between the primary and secondary engines. Closing the session or process
releases its slot. Independent processes and containers can coordinate when
they open the same device inode. Other media stacks and separately created
device nodes have independent scheduling.

The driver falls back to the primary engine if locking is unavailable, all
64 placement slots are held, or the second channel is absent or incompatible.
A single session uses its primary when both engines in its pair are free. Slot assignments
reflect active sessions, so real workloads with different frame sizes or rates
can still produce unequal engine loads.

On Xavier NX, two stock FFmpeg containers encoding the same 1080p HEVC Main
input reached **69.82 aggregate fps** with automatic placement versus **57.97
fps** with the previous primary-only driver (medians of three paired runs,
144 pictures per worker). Short traced controls produced byte-identical HEVC
outputs. Two further six-worker AVC/HEVC/VP9 transcode runs each split three
sessions per encoder and preserved software-decoded output. With dual decoder
placement enabled, the same workload also split three sessions per decoder in
both rounds. Each decoder stayed on its assigned engine. AVC, HEVC Main12,
VP8, VP9, MPEG-2, MPEG-4 Part 2 and VC-1 fixtures decoded on NVDEC1 produced
byte-identical output to their archived NVDEC0 controls. JPEG uses NVJPG.

Within a session, VIC can tile the next private input while NVENC encodes
the current frame. AVC, HEVC Main/Main10 and VP9 share this staging logic.
The driver allocates a second input buffer on demand. Applications that
already supply a usable tiled AVC surface keep their direct handoff.
See the [cross-codec qualification](docs/references.md#shared-nvenc-input-staging-on-xavier-nx).

### Query processing capacity

The [Jetson capacity catalog](docs/benchmarks/jetson-media-capacity.md) provides JSON and CSV ratings by module, codec, direction and operating point.

Run `tegra-va-capabilities /dev/dri/renderD128 --processing-rates`
to list the supported default rates. Applications can check
`VAConfigAttribProcessingRate`, create a VA config and call
`vaQueryProcessingRate` with a null parameter pointer. The driver
normalizes published Xavier NX per-engine pixel rates to **16×16 luma
macroblock equivalents per second** for all reported codecs, including
HEVC. It uses the HP row for encode. A configuration currently uses
one codec engine, so doubling that rate would overstate its capacity.

The query returns a nominal hardware ceiling. For example, HEVC Main
encode returns 1,367,187 blocks/s (350 million pixels/s divided by 256,
rounded down). To estimate a stream's demand use
`ceil(width/16) × ceil(height/16) × fps`. Scaling, upload, readback,
memory bandwidth and scheduling can reduce achievable throughput.
The present query supports the default parameter set (null or zeroed)
on identified Xavier NX modules. Other module identities, undocumented
profiles and non-default parameterizations have no published driver
estimate. [libva processing-rate API](https://intel.github.io/libva/group__api__core.html) · [Xavier NX data sheet, Tables 7–8](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/8/9/0/890d3371f62c86c5cebab090387c784ef83b98a2.pdf#page=16)

### Opt-in MV-HEVC

Configure with `-DTEGRA_EXPERIMENTAL_MV_HEVC=ON` to enable
the versioned Tegra submission hook. A compatible client
discovers it using `vaGetLibFunc` and uses ordinary VA
surfaces, synchronization, and image readback for both
eyes. The optional FFmpeg 9.0.2 patches support ordinary view
selection on the original Apple Main10 MOV. Apply both patches to
FFmpeg 9.0.2 and build with VA-API and the driver checkout's `src`
directory on the compiler include path. Requests for only the base
view use FFmpeg's normal single-view decode path.
[Extension header](src/va_tegra_hevc_multiview.h) · [FFmpeg VA-API patch](tools/ffmpeg-vaapi-hevc-multiview.patch) · [FFmpeg MOV patch](tools/ffmpeg-mov-lhvc-box-order.patch) · [Xavier results](docs/references.md#original-apple-mov-through-ffmpeg)

## Performance on Xavier NX

The stock Go-VOD VA-API image loaded the Xavier driver at `138891c`.
The nvmpi image was `11.1.4-l4t36.5.2-r6`. On the same Xavier NX, each
trial launched a fresh FFmpeg inside an already running container. Both
backends used the same input for each pair. The decode delivered CPU frames,
including P010 for 4K Main10. The encoders looped the same eight raw NV12
frames. The transcodes used VIC scaling on VA-API and FFmpeg software
scaling on nvmpi. The separate fragmented-MP4 comparison also measured
nvmpi with decoder-side resize.

Each cell gives **first output packet in milliseconds / aggregate fps**.
The timer starts immediately before forking FFmpeg inside the container
and observes its first flushed pre-mux packet record. Throughput uses
all frames from the first process launch to the last process exit. The
table gives medians of three alternating paired trials. The two-stream
latency is the median of the two workers. Measurements include FFmpeg
startup, encoding or rawvideo packet preparation, and teardown for fps.

| Workload | 1 VA-API | 1 nvmpi | 2 VA-API | 2 nvmpi |
|---|---:|---:|---:|---:|
| Decode · 720p AVC | 195 / 186.3 | 431 / 81.7 | 188 / 288.1 | 406 / 149.7 |
| Decode · 4K HEVC Main10 | 526 / 30.6 | 1141 / 6.6 | 544 / 45.8 | 1174 / 12.8 |
| Encode · 480p AVC | 130 / 253.4 | 130 / 236.3 | 151 / 339.8 | 160 / 302.2 |
| Encode · 1080p HEVC Main | 176 / 55.8 | 195 / 52.3 | 177 / 95.4 | 352 / 79.6 |
| Transcode · 720p AVC → 480p AVC | 287 / 104.1 | 902 / 51.3 | 261 / 164.4 | 806 / 73.5 |
| Transcode · 4K Main10 → 480p AVC | 300 / 45.3 | 1145 / 6.7 | 337 / 74.3 | 1195 / 13.0 |

![First output packet by codec and stream count](docs/benchmarks/first-output.svg)

![Aggregate throughput by codec and stream count](docs/benchmarks/throughput.svg)

The harness generates and verifies the eight-frame NV12 input for each selected encoder workload before timing. Use `--raw480` or `--raw1080` to supply an existing input.

[Benchmark harness](tools/benchmark-xavier-media.py) · [Measurement details and earlier controls](docs/references.md#profiling-the-remaining-xavier-nvmpi-leads)

The [Xavier CPU profile](docs/benchmarks/xavier-perf-profile.md) covers all twelve configurations, including kernel counters, caller attribution and a traced 4K readback.
The [synchronized transcode sweep](docs/benchmarks/xavier-stream-sweep.md) compares both schedulers across eight codec pairs at every stream count from one to six.

### Stream-count sweep

This earlier sweep used 336 frames of 720p AVC transcoded to 854×480 AVC.
Its startup measurement included Podman and used the first positive FFmpeg
progress update.
The VA-API stream count doubles from 1 to 16, followed by integer
counts around the plateau. The selected knee is the **smallest tested
count within 5% of the highest median aggregate throughput**. The
measured knee is **7 streams** at **385.9 fps**.
The peak is **388.8 fps at 8 streams**.
Median first output moves from 1552 ms at 7 streams
to 1831 ms at 8. At 16 streams, aggregate
throughput falls to 341.8 fps.

Both backends use this knee as the comparison ceiling for this
workload. The nvmpi figures below are one run per tested count.

| Streams | VA-API first ms / aggregate fps | VA-API runs | nvmpi first ms / aggregate fps |
|---:|---:|---:|---:|
| 1 | 754 / 106.6 | 2 | 966 / 89.8 |
| 2 | 807 / 204.6 | 2 | 1094 / 161.2 |
| 4 | 1124 / 321.4 | 2 | — |
| 5 | 1460 / 355.1 | 1 | — |
| 6 | 1464 / 350.9 | 3 | — |
| 7 | 1552 / 385.9 | 2 | 2626 / 155.6 |
| 8 | 1831 / 388.8 | 3 | — |
| 9 | 2272 / 369.4 | 2 | — |
| 10 | 2572 / 351.5 | 1 | — |
| 12 | 2850 / 306.7 | 1 | — |
| 14 | 3437 / 295.4 | 1 | — |
| 16 | 3167 / 341.8 | 1 | — |

Six streams varied from 262 to 385 fps across three trials.
Use **7 streams** as the comparison ceiling for this workload.
A separate repeat with other services active put the knee at **6 streams**,
at 317.1 fps versus 330.9 fps at 8. Use six as the starting ceiling for
this workload on the shared host. This is a scheduling recommendation
for the measured transcode. The driver does not impose a stream cap.
[Shared-host repeat](docs/references.md#stream-count-confirmation-on-the-shared-host)

![VA-API throughput by stream count with the measured knee](docs/benchmarks/stream-sweep.svg)

### Go-VOD over HTTP

The archived loopback measurements use the same daemon binary and
a 336-frame source with stereo AAC. The HLS latency covers both
playlists, the init segment and the first media segment. The 4K
MP4-only run uses fresh daemons and has no HLS workers in flight.
[HTTP workload and raw trial data](docs/references.md#go-vod-hls-and-progressive-delivery-with-va-api-and-nvmpi)

| Source and output | Metric | VA-API | nvmpi |
|---|---|---:|---:|
| 720p AVC to 480p AVC | HLS start | 0.56–0.60 s | 1.70–2.15 s |
| 720p AVC to 480p AVC | Progressive request-to-EOF throughput | 104.9–120.0 fps | 77.1–77.7 fps |
| 4K HEVC Main10 to 480p AVC | First decodable MP4 fragment | 2.31–2.38 s | 7.45–9.70 s |
| 4K HEVC Main10 to 480p AVC | MP4-only request-to-EOF throughput | 57.6–60.8 fps | 7.3–7.7 fps |

The archived 4K Go-VOD paths use different fragment sizes. VA-API
scales through VIC. The nvmpi path returns P010 and uses software
conversion and scaling. These figures compare the two deployed
pipelines and do not isolate NVENC speed. The 720p warm-container
experiment also shows that nvmpi can deliver more frames per second
after the first fragment while VA-API completes the tested dual
runs sooner overall. [Warm first-fragment data](docs/references.md#first-complete-fragment-with-a-warm-nvmpi-container)

### Jellyfin benchmark tools

Jellybench is a separate client for the Jellyfin Hardware Survey.
It measures simultaneous FFmpeg transcodes. The survey and a
proposed server-side stress test are different from this project's
local, no-network harness. The comparison here uses Jellyfin FFmpeg
on the VA-API side and the patched binary required by nvmpi.
[Jellybench client](https://github.com/BotBlake/jellybench_py) · [Jellyfin stress-test discussion](https://github.com/jellyfin/jellyfin-meta/discussions/163)

## Local build and tests

Build with CMake, a C++17 compiler and Linux Tegra DRM UAPI headers. The VA module is enabled when libva's driver headers are available. Provide `-DLIBVA_INCLUDE_DIR=/path/to/include` if building against a staged libva SDK.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

On Tegra194, run `tegra-vic-probe` from the build directory to test direct processing. Run `tools/check-vaapi-vpp build NEW_DISK_OUTPUT_DIR` to test the module through stock FFmpeg. The check uses a scoped driver path and generated NV12 inputs. It does not install the driver. The separate `tests/va_vpp_xavier.c` client links against libva and libva-drm and verifies queued surface lifetimes.

AVC Main/High and HEVC Main, Main10,
Main 4:4:4 and Main 4:4:4 10 encode support up to two B pictures
between anchors. Set
`TEGRA_EXPERIMENTAL_H264_B=OFF` or `TEGRA_EXPERIMENTAL_HEVC_B=OFF`
at CMake configuration time to disable reordered encode for that codec.
VP8 decode is opt-in with `TEGRA_EXPERIMENTAL_VP8=ON`. Stock
FFmpeg needs a frontend fix to reopen its VA context at a VP8
resolution change. VP9 bitrate control requires the matching
libvpx RTC build. See the [acceptance plan](docs/acceptance.md#xavier-nx-capability-audit)
for the profile and operating limits and the qualified cases.

The module supports PRIME2 import and export for NV12, P010 and P012,
including separate linear plane objects and single-object Xavier
block-linear layouts. Read-only decoder export can share the actual
AVC or HEVC decoder buffer when the caller opts into a matching
native modifier. Ordinary FFmpeg `hwdownload` and unmodified
Go-VOD playback have separate hardware acceptance tests.

## Install the VA module

Use the target system's libva headers for the driver build. The
`Runtime` install component places `tegra_direct_drv_video.so` under
`${CMAKE_INSTALL_LIBDIR}/dri`. For an isolated install on Xavier:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib
cmake --build build --target tegra_direct_drv_video
cmake --install build --prefix "$PWD/build/install" --component Runtime
LIBVA_DRIVER_NAME=tegra_direct LIBVA_DRIVERS_PATH="$PWD/build/install/lib/dri" \
  vainfo --display drm --device /dev/dri/renderD128
```

Set `CMAKE_INSTALL_LIBDIR` at configure time for the target's directory
layout. Image builds can set `DESTDIR` when installing with a target
prefix such as `/usr`. The module exports its libva initialization
symbol and keeps its statically linked libvpx RTC symbols local.

### Cross-compile an ARM64 runtime stage

Use an AArch64 Linux toolchain and libva headers matching the target.
The Xavier release check uses GCC 13 in the pinned bunnybox cross-build
image. Run CMake from the normal checkout and put the build tree on
persistent storage.

```sh
tegra_build="$HOME/Projects/build-scratch/tegra-vaapi-arm64"
tegra_libva_headers=/path/to/target/libva/include
cmake -S . -B "$tegra_build" \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc-13 \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++-13 \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib \
  -DLIBVA_INCLUDE_DIR="$tegra_libva_headers" -DBUILD_TESTING=OFF
cmake --build "$tegra_build" --target tegra_direct_drv_video --parallel
DESTDIR="$tegra_build/stage" cmake --install "$tegra_build" --prefix /usr --component Runtime
```

For the combined variant, use a separate build directory and add
`-DTEGRA_VPX_SOURCE_DIR=/path/to/pinned/libvpx` and
`-DTEGRA_EXPERIMENTAL_VP8=ON` to the configure command. Keep the
libvpx checkout read-only. Transfer the `stage/usr` tree to the Xavier
and scope libva to its `lib/dri` directory for installed validation.

### Package the stock Go-VOD image

Build and install the default ARM64 Runtime stage above. From this
checkout, use that stage as a named build context for the image.
Set `revision` to the source commit used for the staged driver.

```sh
revision=$(git rev-parse HEAD)
podman build --format=docker --pull=missing --network none --layers=false \
  --timestamp "$(git show -s --format=%ct "$revision")" \
  --build-context "tegra_runtime=$tegra_build/stage" \
  --build-arg "TEGRA_VAAPI_REVISION=$revision" \
  -t "localhost/go-vod-tegra-vaapi:$(git rev-parse --short "$revision")" \
  packaging/go-vod
```

The recipe pins the upstream ARM64 Go-VOD parent and installs the
VA module and redistribution notices into its filesystem. Run on
Xavier with the render node and NvMap exposed to the container account.
The stock entrypoint needs a writable working directory and a
`NEXTCLOUD_HOST` URL. It fetches the Go-VOD daemon supplied by
Nextcloud Memories. The bundled Jellyfin FFmpeg selects the driver
through the image environment. Configure the Go-VOD daemon for VA-API
using the render node.

### Build with VP9 bitrate control

Set `-DTEGRA_VPX_SOURCE_DIR=/path/to/libvpx` to build the static VP9
rate controller alongside the driver. Use the libvpx v1.17.0 checkout
at commit `6df3ec34557879fff673706f4a1d9fbd0f3a6f0e`. CMake uses
the selected C and C++ compilers and builds the PIC archives in the
build directory. The source checkout can be read-only. The `Runtime`
install includes the module and the libvpx license and patent notice.
For existing matching PIC archives, set `TEGRA_VPX_BUILD_DIR` as well.
A build without libvpx exposes VP9 CQP only.

For the paired VP8 and VP9 configuration, also set
`-DTEGRA_EXPERIMENTAL_VP8=ON`. Apply the
[VP8 resize patch](tools/patches/ffmpeg-vp8-resize.patch) to the
FFmpeg 9.0.2 source before building the client that loads this
module. The installed-driver check accepts `--rtc --vp8` for this
configuration and verifies all 31 capability pairs.

Run `tools/check-h264-direct BUILD/tegra-nvdec-idr FIXTURE_DIR VENDOR_TRACE_DIR NEW_DISK_OUTPUT_DIR`
for the direct H.264 decode comparison. Use the pinned native software
decoder as the oracle, including for reordered frames.
