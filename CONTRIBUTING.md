# Contributing to Geezer

Start with the [overview](README.md) and [architecture](docs/ARCHITECTURE.md).
The [roadmap](docs/ROADMAP.md) distinguishes open work from deferred ideas.
[Testing](docs/TESTING.md) describes how to check a change; [validation](docs/VALIDATION.md)
records what actually ran. [AGENTS.md](AGENTS.md) summarises the working rules.

## Develop

Install the [build dependencies](docs/GUIDE.md#build-and-run), including system
cJSON 1.7.19 or newer (`libcjson` in pkg-config). From the project root, run
`make` and launch `./build/geezer` in a graphical session. For routine edits, run the
[focused tests](docs/TESTING.md#focused-checks) for the behaviour you changed.
Use `make check-dev` when you also want a broader headless smoke check.
Before release, run [`make check-release`](docs/TESTING.md#release-make-check-release)
with Mutter and `dbus-run-session` available.
Use a separate build directory when changing compiler flags:

```sh
make BUILD=build-debug CFLAGS='-O0 -g -std=c11 -Wall -Wextra -Wpedantic' -j"$(nproc)"
make BUILD=build-debug CFLAGS='-O0 -g -std=c11 -Wall -Wextra -Wpedantic' check
```

Keep tests in C and use synthetic media, fake transports and explicit
synchronization. A playback test should verify samples, ownership or event
order where that matters, not just wait and assume success. See
[TESTING.md](docs/TESTING.md) for sanitizer runs and desktop acceptance.

Fix the smallest coherent unit. Ownership, cancellation, threading and queue
occurrence identity matter more than reducing line count. Explain unusual
rules in ordinary language beside the code. Avoid restating every statement
or introducing generic abstractions for unrelated operations.

A change should describe the concrete problem, resulting behaviour and actual
checks. Preserve failure logs. A skipped display case is not a pass, and an
intermittent failure needs investigation rather than retries until green.

## Data and bug reports

Do not commit ARLs, configuration files, cookies, signed media URLs, downloaded
commercial audio, account responses or private listening histories. Existing
tests use synthetic fixtures. Include the Geezer, GTK/libadwaita and GStreamer
versions, exact steps and an appropriate redacted error when reporting a bug.
For a gapless issue, note album/track identities, requested quality, audio
output and whether it reproduces in other clients.

## Prepare a release

1. Update `VERSION` in `Makefile`, `GEEZER_VERSION` in `src/identity.h` and the
   AppStream release in `data/io.github.coxackie.Geezer.metainfo.xml`. Check package
   versions against the release. Reset `PKGREL` to `1` for each new `VERSION`.
2. Check the changelog, installation instructions, user guide and validation
   report against that candidate. Keep historical evidence labelled with the
   build it tested. Check project URLs in the recipes and the LRCLIB client
   identification in `src/lyrics.c` and its fixture in `tests/test_service.c`.
3. Build from a clean build directory and check the new binary’s `--version`
   output (`./build/geezer --version` with the default `BUILD`). Run `make check-release`
   and manual desktop checks. Record dependencies, failures, skips and coverage limits.
4. Stage `make install DESTDIR=/absolute/staging/path PREFIX=/usr` without
   touching the host installation. Check launcher, icons, service and licenses.
5. Inspect the source inputs before packaging. `make dist` includes the documents
   listed in `DIST_DOCS` in `Makefile` and walks `src/`, `tests/` and `data/`,
   including ignored files there. Keep local records in the ignored `.private/`
   directory, outside these inputs. Back them up separately; Git won't restore them.
6. Run `make package-inputs` from the reviewed release checkout. Verify the
   [source archive and recipes](packaging/README.md#source-archive) and confirm
   that local records, credentials and build products are absent. Regenerate
   after any input changes. Never replace a published checksum or bypass a
   failed check.
7. Under **Actions → Release packages → Run workflow**, select the candidate
   revision to rehearse the [package builds](packaging/README.md#building-packages)
   without creating a release. Download the `release` artifact within seven days,
   extract it and run `sha256sum -c SHA256SUMS`. Inspect the packages and versions.
8. After approval, push a new tag matching `VERSION` exactly (no `v` prefix).
   The workflow rebuilds from the tag, checks clean installs and creates a
   **draft release** with the source archive, three native x86-64 packages,
   the [Flatpak bundle](packaging/README.md#flatpak-github-only) and `SHA256SUMS`.
   If Flatpak fails, the run stays red but a native-only draft can still be
   created from the `native` artifact. Review the failure and decide whether to
   omit Flatpak before publishing. Check all assets and complete the release
   notes before publishing manually. AUR submission is separate.

A failed upload can leave a partial draft. Inspect it before retrying: the
workflow refuses to replace an existing draft or release. Package checks do
not replace `make check-release` or desktop testing.

For subsequent releases, use `vercmp` to check that the full Arch package
version sorts after the published version. Never repoint a published tag.
Changes to the application ID or repository location require maintainer approval.
