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
commit time. The release tag must match `VERSION` exactly, without a `v` prefix.
Attach the exact `geezer-<version>.tar.gz` from `make dist`, not GitHub’s automatic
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
  `geezer-<version>/debian/` and run `dpkg-buildpackage -b -us -uc -j2` inside
  `geezer-<version>/`.

The Arch recipe builds only the application. CI runs `make check-dev` in a
separate build directory after packaging. Fedora and Ubuntu run the same
checks in their recipes. Keep generated files out of Git. Repeat the build
from the reviewed revision for publication.

## Flatpak (GitHub only)

**Release packages** passes the `native` artifact to the Flatpak workflow. It
verifies `SHA256SUMS` and builds from the exact source archive in that artifact.
The `release` artifact adds `geezer-<version>-x86_64.flatpak` (branch `stable`)
and its checksum. A manual run rehearses this without creating a release. Only
new version tags can [create a draft](../CONTRIBUTING.md#prepare-a-release).
If the Flatpak job fails, the original `native` artifact remains available.

For a Flatpak-only trial, use **Actions → Flatpak → Run workflow**. This builds
`make dist` from the selected revision on the `experimental` Flatpak branch.
Download `geezer-flatpak-x86_64` within seven days. Extract it into an empty
directory and follow the [Flatpak instructions](../docs/GUIDE.md#flatpak).

Both paths run tests in the GNOME 51 SDK, then install the bundle in a fresh
user installation without the SDK. Runtime checks cover the branch, version,
desktop files, MP3, FLAC, EQ, gapless transitions, replay and seeking. They use
synthetic media, not an audio device or Deezer account. Recheck [desktop
integration](../docs/TESTING.md#desktop-acceptance-after-installation) when
changing the runtime, sandbox permissions or desktop identity.
