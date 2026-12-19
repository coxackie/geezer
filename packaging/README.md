# Packaging Geezer

The [0.1.0 beta packages](../docs/GUIDE.md#binary-packages) for Arch Linux,
Fedora 45 and Ubuntu 26.04 LTS and the `geezer` AUR listing are planned, not
published. For now, [build from source](../README.md#build-from-source).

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

All three recipes run `make check-dev` during a normal build. Keep generated
files out of Git. Repeat the build from the reviewed revision for publication.
