# Geezer roadmap

The [architecture](ARCHITECTURE.md) describes current behaviour. The priorities
below are checks and open questions, not promises of new features.

## Release acceptance

Run [`make check-release`](TESTING.md#release-make-check-release) on each release
candidate. Record the revision, runtime versions, failures, skips and limits in
[Validation](VALIDATION.md). Live account checks require permission.

- **Accounts and resume:** verify [two-listener isolation and recovery](TESTING.md#multi-account-acceptance),
  offline removal, expired credentials and restoring a bookmark without autoplay.
- **Playback:** listen across codec, sample-rate and output changes, slow networks
  and queue edits near transitions. Check EQ, normalisation with missing gain,
  continuation after skips and playback with the window closed.
- **Service:** check Track Mix across regions and substitute recordings. Use
  authorised disposable playlists for visibility, ownership, deletion and follow checks.
- **Browsing and lyrics:** check [Find](ARCHITECTURE.md#browsing-and-find) beyond
  the first page, scrolling and retry on slow connections, and Back during loading.
  Check lyric highlighting after late seeks, wrapped lines and manual scrolling.
  Opt-out and account switches should cancel lookups and close the pane.
- **GNOME:** follow the [desktop checklist](TESTING.md#desktop-acceptance-after-installation)
  on current GNOME and the minimum supported GTK and libadwaita versions. Include
  MPRIS, error notifications, Orca, keyboard navigation, narrow layouts, large
  text, High Contrast and disabled animations.
- **Memory and size:** repeat browse, play, switch, close and reopen cycles with
  [leak instrumentation](TESTING.md#memory-instrumentation). Separate leaks from
  allocator retention. Compare like-for-like builds; aim for a stripped binary below 1 MB.
- **Distribution:** verify the guide and changelog. Build the [Arch package](../packaging/README.md)
  in a clean chroot and repeat the [Fedora and Ubuntu trials](VALIDATION.md#linux-package-trials)
  on the release candidate. Verify the [Flatpak bundle](../packaging/README.md#flatpak-github-only)
  in the release rehearsal. Check installation, desktop launch and live playback on
  each [target distribution](GUIDE.md#binary-packages). Review the applicable service
  terms and rights to distribute code, artwork and examples before publication.

## Streaming quality

The [Premium listening trial](VALIDATION.md#premium-listening-trial) was not a
controlled comparison. Use the [trial checklist](TESTING.md#premium-trial-checklist)
to compare Free and Premium on the same edition and output. Test normalisation,
preamp and rate changes independently. After a subscription change, verify that
new requests respect the updated permissions without losing the saved quality,
queue or bookmark. Show a plan name only if Deezer supplies it reliably.

## Known playback limitations

Keep all three [playback regressions](TESTING.md#interpreting-a-failed-gate) in
the release checks. A passing rerun does not resolve an [intermittent failure](VALIDATION.md#known-playback-issues).

- **Shutdown during replay or replacement:** when a fix for
  [GStreamer #4310](https://gitlab.freedesktop.org/gstreamer/gstreamer/-/work_items/4310)
  ships, verify both shutdown orderings with a standalone `playbin3` control,
  then run `/player/native-stopped-replay` and `/player/native-replacement-seek`.
- **Natural handoff:** investigate separately if `/player/native-gapless-pair`
  fails again or a listener reports a stall between tracks.

## Maintenance

- **Lyrics:** review [LRCLIB ISRC support](https://github.com/tranxuanthang/lrclib/pull/56)
  quarterly and before releases. Verify deployment and matching across editions
  before adopting it. Keep metadata matching when no ISRC is available. Measure
  wrong matches as well as additional matches before changing ranking. Keep
  line highlighting rather than adding a dependency for word timing.
- **Large collections:** measure retained cards and artwork backlog during fast
  scrolling before adding recycling or queue limits. Distinguish pending requests
  from decoded pixels. Preserve focus, scroll position and cancellation callbacks.

### When to remove the system cJSON guard

Keep the shared parse/compact-print mutex in `src/json.c`. When raising the minimum
cJSON version, check the [upstream parse-error discussion](https://github.com/DaveGamble/cJSON/issues/732)
and the **packaged implementation and build flags**. Independent parses must not
write shared error state on success or failure; avoiding `cJSON_GetErrorPtr()` is
not enough. Also verify concurrent number parsing and printing under the supported
numeric locales. Test the minimum package’s direct API with two workers and rerun
the service, listening and session suites before dropping the lock.

## Deferred ideas

- **Save Queue as Playlist:** decide how to handle duplicates, filtered tracks,
  visibility, confirmation and partial writes. Queue edits alone must never change Deezer.
- **Accounts and desktop:** shared-login profiles need testable identity, permissions
  and recovery. Revisit background controls only for a concrete gap in MPRIS.
- **Library and Home:** consider pins, remembering views, playlist editing and
  opt-in local history separately. Prefer a user's official data export when
  researching portability. Do not turn browsing into implicit feedback.
- **Audio:** assess headphone correction in a standalone processor first.
  Offline audio needs permission and expiry rules; cross-device handoff needs
  explicit ownership and conflict handling. Neither is part of local resume.
