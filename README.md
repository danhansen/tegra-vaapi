# Tegra VA-API driver

An independent libva driver for Tegra194 using the Tegra DRM interfaces to NVDEC, VIC and NVENC.

[Design](docs/design.md) · [Acceptance plan](docs/acceptance.md) · [References and trace evidence](docs/references.md)

## Local build and tests

Build with CMake, a C++17 compiler and Linux Tegra DRM UAPI headers. The VA module is enabled when libva's driver headers are available. Provide `-DLIBVA_INCLUDE_DIR=/path/to/include` if building against a staged libva SDK.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

On Tegra194, run `tegra-vic-probe` from the build directory to test direct processing. Run `tools/check-vaapi-vpp build NEW_DISK_OUTPUT_DIR` to test the module through stock FFmpeg. The check uses a scoped driver path and generated NV12 inputs. It does not install the driver. The separate `tests/va_vpp_xavier.c` client links against libva and libva-drm and verifies queued surface lifetimes.

The default build exposes AVC, HEVC, VP9 Profile 0/2, VC-1,
MPEG-2 Main, MPEG-4 Part 2 Simple/Advanced Simple and baseline JPEG
decode. VP9 Profile 2 and HEVC Main12 include P012 readback.
It also exposes AVC, HEVC, VP9 Profile 0 and baseline JPEG encode,
plus VIC video processing. AVC Main/High and HEVC Main, Main10,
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
