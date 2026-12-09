# ARM64 distribution packages

The package installs `tegra_direct_drv_video.so` in the **target libva's**
driver directory. Targets are Fedora 44 and 45 (`aarch64`), Debian 13
(`trixie`) and Ubuntu 24.04 LTS (`noble`) (`arm64`). These packages use
the default driver configuration, including VP9 CQP. The optional
private libvpx RTC build is separate. A supported Xavier kernel and access
to its render node and NvMap are required for hardware playback.

## Release

A release tag is the version source. For example, after pushing the intended
commit to your GitHub repository, release version 0.1.0 with:

```sh
git tag -a v0.1.0 -m 'Release 0.1.0'
git push origin v0.1.0
```

Main-branch pushes and pull requests run the build matrix. A pushed
`vMAJOR.MINOR.PATCH` tag also attaches the four installable packages to a
GitHub Release. The repository's **Actions → General** settings must allow
the workflow to write release contents. An ordinary build uses version
0.0.0 and does not publish.

### Enable signed repositories once

1. Under **Settings → Pages**, choose **GitHub Actions** as the source.
2. Create a dedicated OpenPGP RSA signing key or signing subkey for this
   repository. Keep an offline backup. Configure an Actions secret named
   `PACKAGE_SIGNING_KEY` with its ASCII-armored secret export, usable
   noninteractively. Put the **full primary fingerprint** in the repository
   variable `PACKAGE_SIGNING_FINGERPRINT`. Publish that fingerprint separately
   for installers. Protect release tags and restrict who can change workflows.
3. For a custom Pages domain or site path, set the repository variable
   `PACKAGE_REPO_URL` to its HTTPS base URL, without a trailing slash.
   The default is `https://OWNER.github.io/REPO`.

A configured tag build signs the RPMs, generates signed DNF and APT
metadata, preserves previous packages on the `gh-pages` branch, and deploys
that tree with GitHub Pages. Allow the workflow to update that branch.
Each target release has its own index. Without the fingerprint variable,
the workflow publishes the four downloadable packages only. Configure signing
before tagging a version intended for the repositories. Bump the version
for a changed package.

## Install from Pages

Set `site` to the Pages URL. Download the public key and compare its full
fingerprint to the independently published fingerprint before installing it:

```sh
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
your image build context and pass your Pages base URL as
`--build-arg REPO_URL=https://OWNER.github.io/REPO`.

**Fedora** (change the base tag to 44 for that release):

```dockerfile
FROM fedora:45
ARG REPO_URL
COPY --chmod=0644 tegra-vaapi.asc /etc/pki/rpm-gpg/tegra-vaapi.asc
RUN printf '[tegra-vaapi]\nname=Tegra VA-API\nbaseurl=%s/rpm/fedora-$releasever/\nenabled=1\ngpgcheck=1\nrepo_gpgcheck=1\ngpgkey=file:///etc/pki/rpm-gpg/tegra-vaapi.asc\n' "$REPO_URL" >/etc/yum.repos.d/tegra-vaapi.repo \
    && dnf -y install tegra-vaapi-driver && dnf clean all
ENV LIBVA_DRIVER_NAME=tegra_direct
```

**Debian or Ubuntu** (use `FROM ubuntu:24.04` for Noble):

```dockerfile
FROM debian:trixie-slim
ARG REPO_URL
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

Use a disk-backed output directory. For example, on bunnybox with Docker
Buildx:

```sh
docker buildx build --platform linux/arm64 \
  --build-arg DISTRO_IMAGE=registry.fedoraproject.org/fedora:45 \
  --build-arg PACKAGE_VERSION=0.1.0 \
  -f packaging/linux/Containerfile \
  --output "type=local,dest=$HOME/Projects/build-scratch/tegra-packages/fedora-45" .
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
