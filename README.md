# Tegra VA-API driver

Use Xavier’s dedicated video engines from [FFmpeg](https://github.com/FFmpeg/FFmpeg) and other Linux applications
that speak VA-API. This headless [libva](https://github.com/intel/libva) driver targets **Jetson Xavier (Tegra194)**
and has been tested on **Xavier NX**. It submits work through Tegra DRM and Host1x. Applications can
use ordinary VA-API decode, processing and encode interfaces without adding
a Jetson-specific codec wrapper.

The main benefit is the handoff between stages. NVDEC can decode into a VA
surface, VIC can crop or scale it, and NVENC can encode the result without
a round trip through CPU memory. Independent frames can progress on different
engines at the same time. Independent sessions can also share Xavier’s two
decoders and two encoders. Applications that need CPU pixels can explicitly
download frames in formats such as NV12 and P010.

## Supported operations

| Operation | Board-tested capabilities |
|---|---|
| Decode | H.264/AVC, HEVC Main through Main12 and tested 4:4:4 profiles, VP9 profiles 0 and 2, MPEG-2 Main, MPEG-4 Part 2, VC-1 and baseline JPEG |
| Encode | H.264/AVC, HEVC, VP9 profile 0 with constant quantization, and baseline JPEG |
| Process and share | VIC scaling, cropping, rotation and color conversion; PRIME2 DMA-BUF import/export with format, stride and modifier checks |

Support varies by profile, bit depth, resolution and surface layout.
VP8 decode and the MV-HEVC extension require opt-in builds. VP9 CBR/VBR
requires a matching libvpx RTC build.

**Board compatibility.** AGX Xavier shares the Tegra194 SoC and is expected
to work with a kernel exposing compatible Tegra DRM media channels. Only
Xavier NX has been tested. The driver reports board-specific processing
rates only on Xavier NX.

Orin (Tegra234) is a potential port. The driver currently checks for the
Xavier DRM channel version (`0x19`) before using the media engines. Orin
needs its channel interfaces and command formats checked on hardware.
Orin Nano also lacks a hardware video encoder. [Full capability matrix](docs/acceptance.md#xavier-nx-capability-audit)
· [Surface and synchronization design](docs/design.md)

## Install and check

The [package guide](packaging/linux/README.md) covers Fedora 44/45 RPMs,
Debian 13 and Ubuntu 24.04 DEBs, repository setup, and installation in
ARM64 containers. Once a signed release repository is configured, install
`tegra-vaapi-driver` with `dnf install` or `apt install`.

On Xavier, the host kernel must provide compatible Tegra DRM media channels.
Give the application access to the render node and NvMap. Select the driver
and check which profiles and entry points your build exposes:

```sh
export LIBVA_DRIVER_NAME=tegra_direct
vainfo --display drm --device /dev/dri/renderD128
```

For example, this command decodes a supported input, scales it to fit
inside 1280×720, and encodes H.264 while keeping the video on VA surfaces:

```sh
ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 \
  -hwaccel_output_format vaapi -i input.mp4 \
  -vf 'scale_vaapi=w=1280:h=720:force_original_aspect_ratio=decrease:force_divisible_by=2:format=nv12' \
  -c:v h264_vaapi -b:v 3M -an output.mp4
```

## Performance on Xavier NX

**4K HEVC Main10 → 480p AVC reached 54.7 fps with one stream and 101.3 fps
with two.** Median time to the first encoded packet was 288 ms in both
cases. At three streams the same workload delivered 120.7 aggregate fps
and its first packet in 330 ms. These figures are from the focused repeat
on the generalized scheduler (`4d8953a`), with ten trials at one and two
streams and eight at three. [Focused measurements](docs/benchmarks/xavier-stream-sweep.md#focused-4k-main10--avc-repeat)

### What scales with stream count?

The plots show a separate sweep of eight transcode pairs. Every output is
854×480. Each point is the median of two short runs on the same board;
each stream used its own FFmpeg process. Workers started together.
Aggregate throughput includes startup and drain. First-packet latency is
measured from each worker’s start. The small sample makes the overall
curve more useful than small differences between adjacent points.

![Aggregate transcode fps versus one through six concurrent streams, for five 720p input pairs and three 4K HEVC Main10 pairs](docs/benchmarks/transcode-fps.svg)

![Milliseconds to the first encoded packet at one through six concurrent streams for the same eight pairs](docs/benchmarks/transcode-latency.svg)

For 720p VP9 → HEVC, moving from three streams to six increased throughput
from **277 to 337 fps**, with first packet latency rising from **185 to
247 ms**. For 4K HEVC Main10 → HEVC the same change delivered **112 to
114 fps** while latency rose from **311 to 554 ms**. The useful concurrency
limit depends on the codec pair and the latency the application can accept.
[All values and methodology](docs/benchmarks/xavier-stream-sweep.md) · [Trial CSV](docs/benchmarks/xavier-stream-sweep.csv)

### Decode to CPU memory and encode from CPU memory

| Workload | Streams | Aggregate fps | First output packet |
|---|---:|---:|---:|
| 720p AVC decode → CPU NV12 | 2 | 346.9 | 193 ms |
| 720p AVC decode → CPU NV12 | 3 | 349.5 | 306 ms |
| 4K HEVC Main10 decode → CPU P010 | 2 | 29.2 | 697 ms |
| 4K HEVC Main10 decode → CPU P010 | 3 | 33.3 | 813 ms |
| CPU NV12 → 1080p HEVC Main | 1 | 47.9 | 222 ms |
| CPU NV12 → 1080p HEVC Main | 2 | 102.8 | 195 ms |

The decode rows include detiling, CPU download and rawvideo packet creation
on the qualified NV12 readback revision (`3389731`, four trials per count).
The encode rows loop eight raw frames from a file on the generalized
scheduler (six trials per count). These are end-to-end application rates;
CPU readback and upload can substantially change the result. [Decode trials](docs/benchmarks/xavier-release-readback.csv)
· [Encoder input study](docs/benchmarks/xavier-profile-followup.md#1080p-hevc-encoder-input)

### How does it compare with nvmpi?

nvmpi gives FFmpeg access to Jetson’s video engines through NVIDIA’s
Multimedia API. The comparison uses the project’s Xavier-tested fork.
[Upstream jetson-nvmpi](https://github.com/gjrtimmer/jetson-nvmpi) ·
[Xavier-tested fork](https://github.com/danhansen/jetson-nvmpi)

An earlier head-to-head test alternated the two backends for three paired
trials. With two streams converting 4K HEVC Main10 to 480p AVC, VA-API
delivered **74.3 fps** and nvmpi **13.0 fps**. The first encoded packet
arrived after **337 ms** and **1195 ms**, respectively. For a single 480p
AVC encode, both produced the first packet in **130 ms**, with throughput
of **253.4 fps** on VA-API and **236.3 fps** on nvmpi. The figures below
compare both backends from that same test.

![VA-API and nvmpi aggregate throughput in frames per second for decode, encode and transcode at one and two streams. Higher is better.](docs/benchmarks/throughput.svg)

![VA-API and nvmpi time to first output packet in milliseconds for the same workloads. Lower is better.](docs/benchmarks/first-output.svg)

[Paired measurements](docs/benchmarks/media-summary.json)

## Build from source

Install CMake, a C++17 compiler, Linux/DRM development headers and the
target distribution’s libva development package. To build the module for
the installed libva and test it directly from the checkout:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
LIBVA_DRIVER_NAME=tegra_direct LIBVA_DRIVERS_PATH="$PWD/build" \
  vainfo --display drm --device /dev/dri/renderD128
```

For a system install, configure with `-DCMAKE_INSTALL_PREFIX=/usr` and set
`CMAKE_INSTALL_LIBDIR` to the parent of the target libva driver directory
(`pkg-config --variable=driverdir libva`). Install with
`cmake --install build --component Runtime`. The [container build recipe](packaging/linux/README.md#local-or-cross-build)
also supports cross-compiling ARM64 packages on an x86 host.

Original code is [MIT licensed](LICENSE). The imported VP8 and VP9 probability
tables retain the [libvpx license](third_party/libvpx/LICENSE).
