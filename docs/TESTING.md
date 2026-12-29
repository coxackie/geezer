# Testing Geezer

## Local development: test the change

Rebuild the relevant test executable and run the case or suite that covers
what changed. For example, for a Preferences dialog edit, run this in a
usable graphical session:

```sh
make build/test_gui && GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/preferences
```

If the edit also changes how a preference is stored, also run
`make build/test_config && ./build/test_config`. A prose-only edit needs no runtime tests.

`make check-dev` builds and launches `geezer --version`, runs the configuration,
catalogue and navigation suites, and plays a synthetic track through the
`/player/transport` test (play, pause, seek, stop and replay). It builds only
the test executables it needs. No display, account or audio device is required.
This smoke check is optional. Run release checks separately from package builds.

## Release: `make check-release`

```sh
make
make check-release
```

The release target runs all sixteen C executables with fake service transports,
temporary directories and synthetic media. No Deezer account or commercial audio
is needed. GUI checks require `dbus-run-session` and Mutter with headless Wayland,
a virtual monitor and virtual input support. These tools are not build or app
requirements. No existing desktop session is needed.

After the first fifteen executables, the target runs the GUI suite once on a
private display with `GEEZER_REQUIRE_DISPLAY=1`. It then runs each input case
on a **fresh** compositor and session bus. The ordinary pass reports these as
**SKIP**, including the accent case deferred with `-s` so its keyboard-enabled
version covers both paths in one run. Check that each deferred path passes
later and record any other skips. When adding or renaming an input fixture,
update `INPUT_CASES` in the Makefile; GLib can accept a filter matching no tests.

For development, `make check` still runs all sixteen executables but allows
GUI skips without a display. `make check-gui` runs only the GUI executable
and requires a usable display and session bus. Neither enables virtual input.
Do not run both again as release gates.

### Focused private display

To isolate the GUI suite or an individual case, run this from the project root:

```sh
(
  unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET GEEZER_TEST_PRIVATE_MUTTER
  XDG_RUNTIME_DIR=$(mktemp -d) || exit 1
  export XDG_RUNTIME_DIR
  trap 'rm -rf -- "$XDG_RUNTIME_DIR"' EXIT
  GIO_USE_VFS=local GSETTINGS_BACKEND=memory dbus-run-session --config-file=tests/gui-session.conf -- \
    mutter --wayland --headless --no-x11 --virtual-monitor 1920x1080 --wayland-display geezer-check -- \
    env WAYLAND_DISPLAY=geezer-check GDK_BACKEND=wayland GTK_A11Y=test make check-gui
)
```

The private bus does not activate host desktop services. To test page Find,
build `build/test_gui` and replace `make check-gui` in the private-display
command with `GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/local-find`.
For the minimum window, use `--virtual-monitor 1024x600` and
`GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/window-compact`. This checks
680×520 with 100%, 125% and 150% text, using process-local GTK settings.
Keep the larger monitor for `/gui/window-resize` and the full suite.
For virtual input, select **one** exact path from `INPUT_CASES` per invocation,
for example `GEEZER_REQUIRE_DISPLAY=1 GEEZER_TEST_PRIVATE_MUTTER=1 ./build/test_gui -p /gui/local-find/sidebar-keyboard`.
Use `-p /gui/lyrics` for per-account opt-in, failed saves, button and shortcut
visibility, cancellation, the LRCLIB link in Privacy, Retry, paused seek, line
following, manual scroll and Queue switching with synthetic responses. The `follow` case
checks the on-screen position of wrapped and final lines after opening late,
advancing, seeking with the slider and reopening. `-p /gui/playback-session`
checks that a saved opt-in restores the controls but does not open Lyrics.
`./build/test_service -p /service/recording-identity -p /service/lyrics`
exercises recording identity, direct lookup, search after a falsely instrumental
match, album-tagged results, version and duration checks, transport errors
and enhanced LRC parsing offline.
For manual acceptance check actual line timing across a gapless handoff, an
instrumental intro, repeated skips, narrow layouts, and switching listeners.
Use `-p /gui/queue` for Queue Find, including typing, Escape and activating a
filtered duplicate during synthetic playback.
For the inline equaliser, use `-p /gui/preferences/equaliser`. Its private
`scroll-input` case checks wheel and smooth scrolling over a band. The private
`/gui/player-title/copy-link` case checks right-click, `Shift+F10` and the copied
URL, and verifies that plain `F10` opens the main menu. `/gui/queue/find-keyboard`
checks that `Shift+F10` targets the focused occurrence even when another copy
is selected. `/gui/search/suggestion-actions` and `/gui/search/suggestion-play` check
menus, queue and playlist actions and returning to Play after dismissing a menu.
Run those virtual-input tests on a fresh private compositor, separately from
ordinary GUI cases. With Mutter 51.2, running `/gui/playlist-edit/track-menus`
immediately before `/gui/search/suggestion-actions` in one invocation timed out
before the search interaction. Do not enable virtual-input
fixtures on a desktop session. Use `-p /gui/home -p /gui/track-credits` for the
gated late-album update and credits cancellation, empty and error states.

### Interpreting a failed gate

A native GStreamer failure can stop the ordinary gate before later suites are
admitted. Preserve that failed gate and its output. Unadmitted executables can
be run separately to assess their coverage, but those results do not turn the
original gate green. Do not remove a failure or repeatedly retry until green.
Keep `/player/native-stopped-replay` and `/player/native-replacement-seek` in
both `make check` and `make check-release` with their original deadlines: a missing replay
end event or seek completion is a playback failure, even when the cause is in
GStreamer. Keep `/player/native-gapless-pair` as the separate natural-handoff
check. The [playback findings](VALIDATION.md#known-playback-issues)
explain why a passing focused run does not clear the known race.

## Focused checks

Build the relevant executable first, e.g. `make build/test_player`. Use `-l` to
check the registered paths and `-p` to select a case or group. The GUI paths
below use the [private display](#focused-private-display) unless noted.

| If changing… | Start with | What must remain true |
| --- | --- | --- |
| Native playback | `test_player`: `/player/native-gapless-pair`, `/player/native-pending-identity`, `/player/native-delayed-seek`; `test_controller`: `/controller/gapless` | Output crosses once. Neither an early successor nor a late seek can move the wrong track’s clock. |
| Decoder handling and teardown | `test_player`: `/player/encrypted-mp3-info-padding`, `/player/native-stopped-replay`, `/player/native-replacement-seek`, `/player/dispose-paused-pipeline` | Check timing and sample counts, replay, seek completion and release of the native pipeline, not just its wrapper. |
| Account, save or exit order | `test_gui`: `/gui/background-notice`, `/gui/preferences/background-stop`, `/gui/window-quit`, `/gui/playback-session`; [account cases](#multi-account-acceptance) | A queued privacy edit reaches disk without a test hold. Restore only the verified listener and never autoplay. |
| Worker admission | `test_controller`: `/controller/reads`, `/controller/listening`; `test_listening` | Hold workers and their delivery separately. Check cancellation, reentrant shutdown and exactly one completion per tracked batch. |
| Service requests and writes | `test_service`: `/service/request-allocation-failures`, `/service/playlist`, `/service/playlist/create`; `test_controller`: `/controller/playlist` | No partial dispatch, guessed ownership or repeated write after a lost reply. |
| Save Queue as Playlist | `test_gui`: `/gui/playlist-create`; `test_controller`: `/controller/playlist`; `test_service`: `/service/playlist/create` | Freeze the original IDs and disclose repeats. Reject a stale login. Distinguish an unsent request, a lost reply and an unverified playlist from verified success. |
| Browsing and Find | `test_gui`: `/gui/local-find/long-sort`, `/gui/artist-panes/card-lifetime`, `/gui/catalogue-row-ownership`, `/gui/playlist-album-link` | A late duplicate stays selected. Escape restores the ordinary prefix; hidden views release their rows. |
| Deezer links | `test_gui`: `/gui/search/links`, `/gui/player-title/link`, `/gui/startup-link`, `/gui/startup-artist-link`; `test_controller`: `/controller/open-rejection` | Search browses without suggesting or playing. Artist links preserve the queue. Only playable links can override restore or pass MPRIS `OpenUri`. |
| Artwork and Home | `test_artwork`; `test_gui`: `/gui/widget-artwork`, `/gui/home/albums`, `/gui/mpris-artwork-session` | An equivalent bind can retry a failed cover. Late artist data updates the existing menu. Desktop exports outlive the window. |

For example:

```sh
./build/test_json
./build/test_config
./build/test_session
./build/test_controller -p /controller/account
./build/test_controller -p /controller/session
GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/playback-session  # session restore and both close behaviours
./build/test_controller -p /controller/reads/collection-replacement-bound
./build/test_controller -p /controller/saved-profile -p /controller/find-search -p /controller/playlist/manage-search-find
./build/test_controller -p /controller/continuation  # natural EOS, artist choice and explicit queue priority
# In a graphical session: follow an album link, go Back and reopen it.
GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/playlist-album-link
```

`test_stream` has a standalone runner rather than GLib’s named-case list.
Check the output, not just the exit status: a filter that matched zero cases
is not a pass.

A regression should establish the important behaviour: ownership release,
bounded admission, stale-result rejection, event ordering or decoded sample
identity. Prefer condition-variable barriers to timing guesses. When possible,
run the new regression against the old implementation as a negative control.
Do not add tests whose only assertion repeats the implementation.

### Appearance

`make` checks GTK >= 4.18 and libadwaita >= 1.7. The Makefile limits the
available GDK/GTK and libadwaita APIs to those versions even on newer systems.
Use a fresh `BUILD=` directory when changing these flags. Also test on the
minimum runtime: compiler guards do not check CSS or rendering.

```sh
make build/test_config build/test_gui
./build/test_config
GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/preferences/accent-color
ADW_DEBUG_HIGH_CONTRAST=1 GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/preferences/accent-color
GEEZER_REQUIRE_DISPLAY=1 ./build/test_gui -p /gui/preferences
```

The accent fixture uses a subprocess with memory-only GSettings and the
libadwaita portal disabled. With the GNOME desktop schemas installed, the
unforced run also changes the simulated desktop accent and toggles High
Contrast. Use `GEEZER_TEST_PRIVATE_MUTTER=1` **only on the private display
above** to exercise keyboard selection in the accent dropdown.

### Missing artist or date on Home cards

Fully quit Geezer (`Ctrl+Q`), then run `G_MESSAGES_DEBUG=geezer-home ./build/geezer`
from the checkout and refresh Home. `rows_with_album_object` counts nested albums
in the original history; it can be zero even when the cards are complete.
`cards` counts history cards **before** optional enrichment. Check that a card
opens immediately even on a slow connection. On a second visit leave Home open
and check that artist and date appear without losing keyboard focus. Enabling
the diagnostic adds no requests and logs only counts, never IDs, names, dates or URLs.

### System cJSON

Check the build dependency with `pkg-config --atleast-version=1.7.19 libcjson`.
For changes to `src/json.c` or the cJSON dependency, run `./build/test_json`
and the `./build/test_service`, `./build/test_listening` and `./build/test_session`
suites. `test_json` checks inside cJSON allocations that all conversion paths
hold the same mutex and release it on return, including on allocation failure.
Do not assume the system library’s `cJSON_GetErrorPtr()` is thread-local.
`/session/numeric-locale` needs `el_GR.UTF-8` to test decimal commas.
Never change the process locale or
install/reset allocator hooks while workers are running.
Passing the guarded tests does not establish that unguarded calls are safe;
see the [guard removal criteria](ROADMAP.md#when-to-remove-the-system-cjson-guard).


## Memory instrumentation

On a native development system with a compatible GCC or Clang runtime:

```sh
san_cflags='-O1 -g -std=c23 -Wall -Wextra -Wpedantic -fno-omit-frame-pointer -fsanitize=address,undefined'
san_ldflags='-fsanitize=address,undefined'
make BUILD=build-sanitize CFLAGS="$san_cflags" LDFLAGS="$san_ldflags" test-binaries
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
make BUILD=build-sanitize CFLAGS="$san_cflags" LDFLAGS="$san_ldflags" check
```

Use a separate build directory: Make does not automatically rebuild objects
when only flags change. AddressSanitizer checks invalid accesses;
UndefinedBehaviorSanitizer checks supported undefined operations;
LeakSanitizer checks unreleased allocations when the environment supports it.
They answer different questions. Inspect a report before adding any suppression,
particularly for third-party global caches. Do not broadly suppress Geezer.

Check the runner with a clean control and an intentional leak before relying
on leak detection. If unavailable, report it separately from ASan/UBSan.
For GTK, compare a minimal application on the same stack and use weak references
for specific owners. Subtracting toolkit leak totals does not identify a Geezer
leak. For retained memory, compare repeated visits after warm-up, not peak RSS;
record the renderer, animation setting, process CPU time and settled heap or
proportional set size (PSS) separately.

GCC `-fanalyzer` can supplement manual review. It does not understand every
GLib ownership contract or callback path. Record the scope and limitations
of a run rather than treating “no diagnostics” as proof.

## Desktop acceptance after installation

1. Start Geezer from the installed launcher, verify the orange icon, correct
   window association and `geezer --version`. Open About and the shortcuts list.
2. Browse Home, saved Albums/Artists, search categories and an artist overview.
   Repeatedly navigate Back/Forward and sort eligible lists. Scroll near the
   bottom of lists, grids, buffered Find results, Similar artists and expanded
   Featured in. Find a release beyond the first page of an artist’s Discography,
   a late Similar artist and a guest release. Check that only an expanded Featured
   in contributes to Music Find. Switch tabs during loading and verify that late
   results do not appear on the new tab. Return to Music and check that the
   ordinary cards reappear, not the filtered results. After Find, visit another
   page and go Back; verify the previous browsing position and scroll for more.
   Find a late song in **Tracks** and in an opened playlist. Check that matches
   arrive without scrolling or clicking. Refine the text while loading, try Stop
   and Resume, and check that a failed page keeps earlier matches until Retry.
   Escape should restore browsing and the scroll position. Select tracks before
   and during Find and check that both selections survive Escape. Pick a late
   result, press Escape and confirm it stays in view. Scroll and change sort;
   the pick should not duplicate or move to another occurrence. Play the second
   occurrence of a repeated track and verify that the Now Playing title reveals
   that occurrence. Remove a favourite from a paged list and check that scrolling
   keeps it visible until Refresh.
   Before scrolling, find a late saved album or artist and a late item in each
   dedicated Search Deezer category. The global query must not change. Sort,
   select a late duplicate track, press Escape and verify activation. For a
   failed page, check that Escape and scrolling expose earlier successful pages
   before Retry. Confirm partial libraries are labelled and Find does not expand
   Search All, replace a mix or load every album’s release date.
3. Open a single-disk album: no sort control, repeated thumbnails, “Tracks”
   heading or row separators. Hover/focus a number to reveal Play. Open a
   multi-disk album and check disk labels, track-number restarts and playback.
   Before scrolling, find a guest or track beyond row 50. Check that only the
   matching disks appear and Escape restores the original rows. Repeat with
   **All Top Tracks**; sort by title and verify duplicate tracks still play the
   intended occurrence. Neither view should need another list request until
   refresh, a new visit or playback. Check Back restores the ordinary row depth.
4. Verify the original release date on saved cards, opened albums and discography.
   Check regional order and separators, with four year digits even when the
   system’s short date normally uses only two.
   Slow or failed optional date lookup must leave usable album data.
5. Select multiple rows, queue them, reorder upcoming entries, Undo, toggle
   shuffle/repeat and change the current source. Repeated songs remain distinct.
6. Resize both dividers, hide/show Queue, narrow and widen the window, and use
   the keyboard. Escape should dismiss the active interaction before selection.
   Check `F10`, `Shift+F10` and the Menu key. With Orca, cycle Repeat through
   Off, Track and Queue. In High Contrast distinguish linked from unlinked
   artists. Try 125% and 150% text with Lyrics and stream quality visible.
   In a short window, reach the album actions and Search by keyboard without
   losing the track list.
7. Play a familiar continuous album at the requested quality through the real
   output device. Check ordinary boundaries, seek, pause/resume, skip and source
   replacement separately. Record the precise transition and runtime versions.
8. Close the window during playback, inspect desktop MPRIS controls/cover art,
   try multimedia keys and reopen from the launcher. Check there is one process
   and one dock icon. Verify Geezer appears in GNOME Notifications settings.
   With fresh window state, check that the first background close sends a
   notice. Click it to reopen. Close again and check that it does not repeat,
   including after a restart. With separate fresh state, try the notice’s
   **Quit** button and verify session restore. Check background errors separately;
   registration and automated action checks do not prove desktop delivery.
   Quit and confirm the process exits after bounded cleanup.
9. If authorized to use an account, check a reversible favourite action and
   listening-history reporting. Do not automate account mutations merely to
   satisfy this checklist.

For a longer memory observation, repeat browsing/Queue/window cycles and inspect
retained objects or an instrumented report. Compare identical builds and
scenarios. Avoid inferring a leak from RSS alone or claiming a CPU/memory
improvement without comparable measurements.

### Multi-account acceptance

`./build/test_gui -p /gui/account-switch-sync` checks the running listener
against a fresh configuration read after a file sync failure before the rename
and a directory sync failure afterward. Use `-p /gui/account-config-sync` to
check profile changes versus preference saves. Neither needs a display or live account.

For failed profile removal, run `./build/test_gui -p /gui/account-removal`
(active and inactive listeners) and `./build/test_session -p /session/removal-rollback`
(byte-for-byte recovery and retry). Neither requires a display.

For synthetic [multi-account](MULTI-ACCOUNT.md) coverage on a private display,
run `./build/test_gui -p /gui/multi-account -p /gui/failed-history-switch -p /gui/offline-accounts -p /gui/playback-session`.
For the manual checks below, use fresh, isolated local data and two authorised accounts, A and B.
Never capture ARLs, profile files or private responses in test evidence.

1. Open Preferences. Check that **Account** comes first with a blank masked
   ARL, help and **Save and Connect**. Connect A. With one profile the header
   should open Account directly.
2. Play as A. Open **Change account → Accounts → + Add account** and add B.
   Expect the list again, A still ticked and playing. Check duplicate names by
   ID where available. Try adding A again: no overwrite. In B’s **⋮ → Change
   ARL**, check for a blank field, rejection of A’s ARL and acceptance of B’s.
3. Check the header popover and **Manage accounts**. Switch to B, build a
   distinct queue, then switch back to A via Accounts and revisit B. Check each
   listener’s queue, position, quality, history and **Show lyrics** preferences.
   Switching should close Lyrics without autoplay, stale library rows or MPRIS covers.
   Volume and pane layout should stay shared.
4. Quit and relaunch. Only the last selection should be tried, without autoplay.
   On an unmetered connection, compare Play immediately with Play after a few
   seconds. Both should resume at the bookmark. Also try closing without playing
   (the process should exit) and resuming after five minutes (fresh stream).
   With that profile unavailable, check retry or reconnect, not automatic
   fallback. A failed attempt to switch to B while A plays must leave A playing.
5. Offline, cancel then confirm **⋮ → Remove from Geezer**. Check that only
   the chosen local profile and queue disappear. Removing the active profile
   should stop playback and leave no automatic selection, even after relaunch.

Use controlled C fixtures for save failures, delayed Open/restore races, stale
reports or artwork, and late saves after removal. Check that older config, state
and cache files remain untouched. Do not induce failures on real account data.

### Premium trial checklist

**Before a planned upgrade:** on the Free account, note the build, output
device and available choices under **Preferences → Account → Streaming**.
Pick one continuous album and two familiar seamless transitions. Play them at
MP3 128 with EQ and normalisation off. Keep the album edition, output device
and volume fixed for the comparison. Check the subscription’s renewal and
cancellation terms first. A second account is only needed for the separate
[account-switching checks](#multi-account-acceptance).

Synthetic tests covered FLAC boundaries and MP3 320 encoder padding. They do not
establish live Premium behaviour. With permission, follow the
[streaming quality checks](ROADMAP.md#streaming-quality):

1. **Recognition.** After upgrading, fully quit and relaunch Geezer to verify
   the same account again. Compare enabled and disabled formats with Free.
   Unknown permissions are not a denial. Do not infer a plan name from formats.
2. **Quality.** Select MP3 128, MP3 320 and FLAC in turn, **starting the album
   afresh each time**. A quality edit must not interrupt playback or replace an
   already prepared successor. Now Playing should show only a reported format.
   A track-specific failure must not trigger a lower-quality retry.
3. **Gapless playback.** Let both transitions play naturally at each quality.
   Note any gap, click, repeated audio or missing music. Then test seeking,
   skipping and pause/resume separately so they cannot mask a boundary issue.
4. **Audio processing.** With confirmed FLAC, compare EQ off, a preset and
   Custom with a lowered preamp. Test normalisation separately: album levels
   should stay unchanged; in a mixed queue, loud tracks with usable gain data
   may be attenuated, never boosted. Note confirmed sample rates and any
   glitches at rate changes. The device rate alone does not prove the source rate.
5. **Premium features.** Compare the same content on Free and Premium. Note which
   differences are repeatable in Geezer and which appear only in Deezer’s own
   client. Treat possible features as research, not release requirements.
6. **If Premium expires.** Before expiry, leave a higher quality selected and
   note the queue and playback position. After the account returns to Free,
   relaunch and check restoration without autoplay. If the saved format is
   explicitly restricted, it should stay selected while new streams request
   MP3 128. Verify the bookmark resumes and the saved choice survives a restart.

For each run record the account tier, album edition, track pair, selected quality,
requested format if known, confirmed format and audible result. Mark unconfirmed
values **unknown**: an MP3 decoder alone does not confirm 320 kbit/s. Never
include an ARL, signed stream URL, private response or audio sample.

## Decoder comparisons

For a new decoder comparison use synthetic sources, a clocked
sink and a plain `playbin3` control. Check each buffer’s running time and
duration against the sample position as well as the total frame count. Compare
exact PCM only for lossless paths. A passing software probe cannot establish
speaker output, live-service behaviour or compatibility with every codec.
