# Validation and known issues

The results below come from development builds. **Validation of the 0.1.0 public
beta is still pending.** See [Testing](TESTING.md) for how to repeat the checks
and the [roadmap](ROADMAP.md#release-acceptance) for the release criteria.

## Known playback issues

Two intermittent failures have been seen in synthetic tests. They have
separate symptoms and may have different causes.

- **Stopping and replaying or replacing a track.** Playback can stall during
  shutdown, leaving a replay without an end event or a replacement without a
  seek completion. On GStreamer 1.28.9, a standalone `playbin3` test with two
  synthetic WAVs and a clocked `fakesink` reproduced a missed wakeup without
  Geezer. If the next stream was already waiting, shutdown returned. If it
  started waiting after the shutdown signal, the eight-second watchdog fired.
  See [GStreamer #4310](https://gitlab.freedesktop.org/gstreamer/gstreamer/-/work_items/4310).
  A released fix has not been verified.
- **Natural gapless transition.** One run of `/player/native-gapless-pair`
  delivered only the first 48,000 of 96,000 expected frames, with no transition
  or end event. This happened **before** Stop. The shutdown race does not
  explain it; the cause is unknown.

Later passes, including focused tests on GStreamer 1.28.10, do not establish
that either problem is fixed. Please [report](../CONTRIBUTING.md#data-and-bug-reports)
whether a stall happened between tracks or after stopping, seeking or replacing one.

## Focused engineering review — 18 December 2026

On a development build with GStreamer 1.28.10, GTK 4.24.2 and libadwaita 1.10.0,
each of these synthetic regressions failed before the corresponding fix and
passed afterwards:

| Case | Behaviour checked |
| --- | --- |
| `/gui/preferences/background-stop` | A queued listening-history opt-out is saved when background playback stops with no report pending. |
| `/player/native-delayed-seek` | A late seek completion stays with its original track. |
| `/gui/widget-artwork` | A failed artwork request can be retried on an equivalent binding. |
| `/gui/home/albums` | An existing menu gains **Open Artist** when the artist becomes known. |

**217 distinct tests passed**: 46 player, 46 selected controller, 26 private-display
GUI, 30 artwork, 23 configuration, 19 session, 16 listening, 10 MPRIS and one JSON.
The natural pair delivered exactly 96,000 frames, one transition and one end event.
Nine of the same cases also passed under ASan/UBSan with leak detection disabled.
These were focused checks, not `make check-release` or a leak assessment.

## Linux package trials

**Arch Linux is the only distribution tested manually.** On 18 December 2026,
we built an RPM for Fedora 45 and a DEB for Ubuntu 26.04.1 LTS in rootless
x86-64 containers. Both used the same development source archive (SHA-256
`43008075c7dcbd74e2329dfaea7929f097c7f4a3623127a9fbb5265d6a1f8eeb`).

Both builds passed all 47 `make check-dev` cases offline. Each package installed
in a fresh container without optional dependencies. We checked the desktop entry,
icons, D-Bus service, shared libraries and `geezer --version`. GStreamer decoded
synthetic MP3 and FLAC through the equaliser without using an audio device.

The RPM was unsigned. Ubuntu’s minimal image excluded the README by default;
allowing that file on reinstall verified the complete package. These trials did
not test a desktop session, live Deezer playback or the final beta binaries.

## Desktop checks

Manual checks on Arch Linux with GNOME Shell 51.2 (Wayland) confirmed media
keys, Shell controls and covers, background playback, single-instance reopening,
keyboard menus and High Contrast link underlines. Desktop error notification
delivery and Orca announcements were not verified. Build-time API guards do not
replace running on GTK 4.18 and libadwaita 1.7.

## Premium listening trial

A listener could select MP3 128, MP3 320 and FLAC and saw the corresponding
formats in Now Playing. Transitions on a continuous live album sounded seamless
at all three settings. No audible problems were reported with FLAC and EQ enabled.

This was a listening impression, not a sample-accurate measurement or a matched
Free comparison. The exact edition, track pairs, build, output and processing
settings were not recorded. Normalisation and sample-rate changes still need
separate [checks](TESTING.md#premium-trial-checklist).
