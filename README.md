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

The module currently exposes VideoProc with native, pitch-linear NV12 surfaces. Codec entry points, external surface imports and the broader acceptance matrix are under development.

The standalone direct H.264 probe exercises the Tegra194 decoder and VIC on the 1280×720 reference fixtures. Run `tools/check-h264-direct BUILD/tegra-nvdec-idr FIXTURE_DIR VENDOR_TRACE_DIR NEW_DISK_OUTPUT_DIR` for the reproducible profile matrix. The complete Baseline sequence is bit-exact. Main and High still have B-picture differences, which the test reports as failures.
