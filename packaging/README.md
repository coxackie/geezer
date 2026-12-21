# Packaging Geezer

To install Geezer, see [binary packages and the AUR](../docs/GUIDE.md#binary-packages)
or [build from source](../README.md#build-from-source). The instructions below
are for maintainers building the release packages.

## Source archive

Run `make dist` from a clean checkout. It writes `build/geezer-<version>.tar.gz`
and prints its SHA-256 checksum. Set `DIST_DIR` to choose another output directory.
The archive includes source, tests, licences and public documentation. Local Arch
recipes are not required or distributed.

Before packaging, inspect the archive, extract it into an empty directory and
run `make dist` there. The checksums must match. Build packages from that same
archive, verify their contents and run the [release checks](../CONTRIBUTING.md#prepare-a-release)
separately. A package build is not a playback test.

## Building packages

In a clean, full checkout run `make package-inputs`. This runs `make dist` and
renders the public recipes under `build/packaging/`. `VERSION` and `PKGREL` come
from the Makefile. The changelog date uses `SOURCE_DATE_EPOCH` or the latest
commit time. The release tag must match `VERSION` exactly, e.g. `0.1.0`.
Attach the exact `geezer-0.1.0.tar.gz` from `make dist`, not GitHub’s automatic
source download.

Give each isolated builder a fresh copy of the archive and generated directory.
From that copy of `build/`, run `sha256sum -c packaging/source.sha256` first.
Use stock distribution compiler flags, never `-march=native` for release binaries.
Install the recipe’s build dependencies in the disposable builder only.

- **Arch Linux:** place the archive beside `packaging/arch/PKGBUILD`. Run
  `makepkg -C` there as an unprivileged user in a clean chroot. Before a separate
  AUR submission, verify the published download without a local archive and
  generate `.SRCINFO` with `makepkg --printsrcinfo`.
- **Fedora 45:** run `rpmbuild -bb --define "_sourcedir $PWD" packaging/fedora/geezer.spec`.
- **Ubuntu 26.04 LTS:** extract the archive, copy `packaging/debian/` to
  `geezer-0.1.0/debian/` and run `dpkg-buildpackage -b -us -uc -j2` inside
  `geezer-0.1.0/`.

The Arch recipe builds only the application. CI runs `make check-dev` in a
separate build directory after packaging. Fedora and Ubuntu run the same
checks in their recipes. Keep generated files out of Git. Repeat the build
from the reviewed revision for publication.

## Experimental Flatpak (GitHub only)

Run **Actions → Experimental Flatpak → Run workflow** on the desired revision.
This is independent of native packaging and never creates a tag or release.
The workflow builds the `make dist` archive with the GNOME 51 SDK, then installs
and tests the x86-64 bundle in a fresh user installation without the SDK.
The audio checks use synthetic media, not a real output or Deezer account.

Download `geezer-flatpak-x86_64` within seven days. Extract the ZIP into an
empty directory and quit native Geezer with `Ctrl+Q` before testing. From that
directory, with Flatpak installed:

```sh
sha256sum -c SHA256SUMS
flatpak install --user ./geezer-experimental-*.flatpak
flatpak run io.github.coxackie.Geezer
```

The bundle points to Flathub for the runtime, not for Geezer updates. It uses
separate accounts and settings, but shares the native player's MPRIS name.
Check real playback, media controls, cover art, closing and reopening the window,
and session restore before considering the bundle for a release.
