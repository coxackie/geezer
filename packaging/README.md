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
