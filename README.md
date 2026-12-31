# M5 Imager

M5 Imager is an M5Stack-oriented fork of `raspberrypi/rpi-imager` for writing
operating-system images to M5Stack devices such as CM4Stack and CardputerZero.

This repository currently keeps the upstream Qt/C++ writing engine, removable
drive handling, checksum verification, OS customisation flow, and Compute
Module USB boot support from upstream. The first M5Stack-specific
layer is the default branding, telemetry policy, and OS repository structure.

## Preview

![M5 Imager screenshot](screenshot_m5stack.png)

## Upstream

The upstream project is `raspberrypi/rpi-imager` and remains available as the
`upstream` git remote:

```sh
git remote -v
git fetch upstream
```

The original upstream README is preserved in `README.upstream.md`. Keep
`license.txt` and upstream copyright notices intact when distributing builds.

## M5Stack Repository Manifest

The app reads an OS list JSON manifest. The default is configured through the
`M5STACK_IMAGER_DEFAULT_REPO_URL` CMake cache variable, with a fallback in
`src/config.h`:

```text
https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/os-list.json
```

The fallback in `src/config.h` still points at the checked-in example manifest
embedded as `qrc:/m5stack/os-list.json`; use that only for offline test builds.
To force a different manifest at build time, pass:

```sh
cmake -S src -B build \
  -DM5STACK_IMAGER_DEFAULT_REPO_URL=https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/os-list.json
```

You can also test a local or remote manifest at runtime:

```sh
rpi-imager --repo m5stack/os-list.cm4stack-cardputerzero.example.json
```

That example exposes CM4Stack and CardputerZero in the device picker. The
CardputerZero entry points at the latest Trixie arm64 image:

```text
https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/cardputerzero-trixie-arm64-latest.img.xz
```

`m5stack/oss/os-list.json` is the production manifest uploaded to
`https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/os-list.json`.
`m5stack/os-list-template.json` mirrors that production manifest for reference.

OSS upload assets live under `m5stack/oss/`:

- `os-list.json` is the manifest published to the bucket root.
- `icons/*.png` are published to the `icons/` prefix.
- `.env.example` documents the local OSS credentials format.
- `.env` is ignored by git and used only for local uploads.

Run `m5stack/oss/upload-oss.sh` to publish the manifest and icons. The script
does not upload OS image artifacts; image publishing is handled separately.

## Build

Use the upstream build flow:

```sh
cd src
cmake -S . -B ../build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build ../build
```

### Linux AppImage build

`create-appimage.sh` expects Qt 6.9 and liburing >= 2.2 headers: the Linux async
I/O code uses `io_uring_sqe_set_data64` and `io_uring_prep_cancel64`. Ubuntu
22.04 only ships liburing 2.1, so the x64 CI job builds liburing 2.5 from
source and installs it to `/usr/local` before running the script. Build the
same version locally when building on Ubuntu 22.04. The Debian 12 workflow
builds natively in a `debian:12` container and uses Debian 12's liburing 2.3.

The script intentionally does not bundle GLib/GIO/PCRE2. They must come from
the host because the app invokes `/usr/bin/gsettings` and `nmcli`; a bundled
GLib would be loaded by those host tools through `LD_LIBRARY_PATH`.

## GitHub Actions and Releases

The repository includes release workflows for all supported desktop platforms:

- `.github/workflows/windows-release.yml` builds an unsigned Windows x64
  installer and portable zip.
- `.github/workflows/macos-release.yml` builds a macOS arm64 DMG.
- `.github/workflows/linux-release.yml` builds Linux x64 and arm64 AppImages.
  The x64 build runs on Ubuntu 22.04 and is checked for the glibc/GLIBCXX
  limits below; arm64 is built on Ubuntu 24.04.
- `.github/workflows/linux-debian12-release.yml` builds an additional Linux x64
  AppImage natively inside a Debian 12 container.

### Linux runtime requirements

AppImages do not bundle glibc or libstdc++, so the build base sets the minimum
glibc/GLIBCXX versions:

- `linux-x64`: built on Ubuntu 22.04; requires glibc >= 2.35 and
  libstdc++ >= `GLIBCXX_3.4.29`. Supports Debian 12, Ubuntu 22.04 and newer.
  It also needs the host GLib (`libglib2.0-0`), X11/xcb and OpenGL libraries.
  x64 AppImage releases up to and including 3.0.0 were built on Ubuntu 24.04
  and require glibc 2.38/`GLIBCXX_3.4.31`; they cannot be repaired in place on
  Debian 12 or Ubuntu 22.04 and must be replaced by downloading a newer build.
- `linux-x64-debian12`: built natively on Debian 12; requires glibc >= 2.36 and
  libstdc++ >= `GLIBCXX_3.4.30`. Supports Debian 12 and newer. It will not
  start on Ubuntu 22.04 (glibc 2.35); use the regular `linux-x64` build there.
- `linux-arm64`: currently uses the official Qt 6.9.0 arm64 package, which is
  built on Ubuntu 24.04 and requires glibc >= 2.38 and `GLIBCXX_3.4.32`. It
  runs on Ubuntu 24.04+ / Debian 13+, but not on Debian 12 (glibc 2.36) or
  Ubuntu 22.04 (glibc 2.35). Supporting those older arm64 systems requires
  building Qt 6.9 from source on an older base.

The workflows run on `push`, `pull_request`, and manual `workflow_dispatch`.
Tagged builds also upload artifacts to the matching GitHub Release. The Linux
and Windows workflows produce:

- `M5-Imager-<version>-linux-x64.AppImage`
- `M5-Imager-<version>-linux-x64-debian12.AppImage`
- `M5-Imager-<version>-linux-arm64.AppImage`
- `M5-Imager-<version>-windows-x64-installer.exe`
- `M5-Imager-<version>-windows-x64-portable.zip`

To publish a GitHub Release, push a version tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

Builds are unsigned until M5Stack code signing credentials are wired into the
workflows, so Windows may show the normal SmartScreen warning and macOS may show
Gatekeeper warnings.

Packaging identifiers such as `com.raspberrypi.rpi-imager`, `rpi-imager`, and
`.rpi-imager-manifest` still need a dedicated M5Stack rename pass before public
release.

## Immediate TODO

- Keep the production M5Stack OS manifest at
  `https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/os-list.json`
  updated when image metadata changes.
- Fill in the CardputerZero image `extract_size`, `extract_sha256`, and
  `image_download_sha256` once the final image artifact is available.
- Decide whether M5Stack wants its own anonymous metrics endpoint; telemetry is
  disabled by default in this fork.
- Add Debian 12 / Ubuntu 22.04 arm64 support by building Qt 6.9 from source on
  an older base; the official Qt arm64 package requires glibc 2.38.
- Add M5Stack-specific first boot customisation only after the target image
  layout is fixed.
