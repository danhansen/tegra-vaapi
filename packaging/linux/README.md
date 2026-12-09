# ARM64 distribution packages

The package installs `tegra_direct_drv_video.so` in the **target libva's**
driver directory. Targets are Fedora 44 and 45 (`aarch64`), Debian 13
(`trixie`) and Ubuntu 24.04 LTS (`noble`) (`arm64`). These packages use
the default driver configuration, including VP9 CQP. The optional
private libvpx RTC build is separate. A supported Xavier kernel and access
to its render node and NvMap are required for hardware playback.

## Install the driver

Download the repository key and verify that its primary fingerprint is
`3F494DF517AC3E7DCE28F7777F144B381A58E91F`.

```sh
site=https://danhansen.github.io/tegra-vaapi
curl -fsSLo tegra-vaapi.asc "$site/key.asc"
gpg --show-keys --with-fingerprint tegra-vaapi.asc
```

**Fedora 44 or 45**:

```sh
sudo rpm --import tegra-vaapi.asc
curl -fsSL "$site/tegra-vaapi.repo" | sudo tee /etc/yum.repos.d/tegra-vaapi.repo >/dev/null
sudo dnf install tegra-vaapi-driver
```

**Debian 13 or Ubuntu 24.04**:

```sh
. /etc/os-release
sudo install -d -m 0755 /etc/apt/keyrings
gpg --dearmor --output tegra-vaapi.gpg tegra-vaapi.asc
sudo install -m 0644 tegra-vaapi.gpg /etc/apt/keyrings/tegra-vaapi.gpg
curl -fsSL "$site/$VERSION_CODENAME.sources" | sudo tee /etc/apt/sources.list.d/tegra-vaapi.sources >/dev/null
sudo apt-get update
sudo apt-get install tegra-vaapi-driver
```

On a Xavier board, run `LIBVA_DRIVER_NAME=tegra_direct vainfo --display drm --device /dev/dri/renderD128`.

## Install in a container

Use the same signed repository as a host. Keep the verified public key in
your image build context.

**Fedora** (change the base tag to 44 for that release):

```dockerfile
FROM fedora:45
ARG REPO_URL=https://danhansen.github.io/tegra-vaapi
COPY --chmod=0644 tegra-vaapi.asc /etc/pki/rpm-gpg/tegra-vaapi.asc
RUN printf '[tegra-vaapi]\nname=Tegra VA-API\nbaseurl=%s/rpm/fedora-$releasever/\nenabled=1\ngpgcheck=1\nrepo_gpgcheck=1\ngpgkey=file:///etc/pki/rpm-gpg/tegra-vaapi.asc\n' "$REPO_URL" >/etc/yum.repos.d/tegra-vaapi.repo \
    && dnf -y install tegra-vaapi-driver && dnf clean all
ENV LIBVA_DRIVER_NAME=tegra_direct
```

**Debian or Ubuntu** (use `FROM ubuntu:24.04` for Noble):

```dockerfile
FROM debian:trixie-slim
ARG REPO_URL=https://danhansen.github.io/tegra-vaapi
COPY --chmod=0644 tegra-vaapi.gpg /etc/apt/keyrings/tegra-vaapi.gpg
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates \
    && . /etc/os-release \
    && printf 'deb [arch=arm64 signed-by=/etc/apt/keyrings/tegra-vaapi.gpg] %s/apt/%s/ ./\n' "$REPO_URL" "$VERSION_CODENAME" >/etc/apt/sources.list.d/tegra-vaapi.list \
    && apt-get update && apt-get install -y --no-install-recommends tegra-vaapi-driver \
    && rm -rf /var/lib/apt/lists/*
ENV LIBVA_DRIVER_NAME=tegra_direct
```

Build the consumer image for `linux/arm64`. Compilation and package
installation require no devices. At runtime on Xavier, pass
`--device /dev/dri/renderD128 --device /dev/nvmap`; rootless Podman may also
need `--group-add keep-groups` for the host account's device permissions.
Applications bundling a private libva can use a separate driver search
directory. For such images, verify the library actually loads the packaged
module with `vainfo` or a hardware transcode.

## Local or cross build

Use a disk-backed output directory. With Docker Buildx:

```sh
docker buildx build --platform linux/arm64 \
  --build-arg DISTRO_IMAGE=registry.fedoraproject.org/fedora:45 \
  --build-arg PACKAGE_VERSION=0.1.0 \
  -f packaging/linux/Containerfile \
  --output "type=local,dest=$PWD/out/fedora-45" .
```

Replace the image with `registry.fedoraproject.org/fedora:44`,
`debian:trixie-slim`, or `ubuntu:24.04` for the other targets.
With Podman use `podman build --layers` and pass
`--build-arg BUILDPLATFORM=linux/amd64` on x86 or `linux/arm64` on ARM.
BuildKit supplies this argument automatically.

The compiler runs on the build host's architecture. Clang and LLD target
AArch64 against the selected distribution's headers, startup objects and
C++ libraries. The target stage provides the package manager and CPack's
RPM/DEB backend. An x86 builder needs ARM64 binfmt/QEMU for target setup,
packaging and installation checks. Compilation itself runs natively on x86.
GitHub uses native ARM64 runners for release artifacts and independently
exercises the x86 cross-build path. Hosted runners can validate packages;
media-engine qualification requires Xavier hardware.
