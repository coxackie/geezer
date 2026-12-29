# Working on Geezer

## Start here

Before changing behaviour, read the [overview](README.md), [architecture and
ownership](docs/ARCHITECTURE.md), [validation evidence](docs/VALIDATION.md) and
[roadmap](docs/ROADMAP.md). For account changes follow the [switch and recovery
rules](docs/MULTI-ACCOUNT.md). Use [Testing](docs/TESTING.md) to select cases.

The architecture guide explains why the current design works. A roadmap
entry is not a request to implement it. The current user request takes
precedence over this file.

Keep local maintenance records in the ignored `.private/` directory, out of
commits and distributions. Never remove them during build cleanup. Historical
notes are not current instructions. When adding public documentation, check
`DIST_DOCS` in `Makefile` and the links in the extracted source archive.

## Product decisions to preserve

- One application process, C23, GTK4/libadwaita for the interface and GStreamer
  for playback. Project regression tests are C programs. Keep the current
  dependencies and minimum versions unless a change is explicitly justified.
- Use `io.github.coxackie.Geezer` for the application, desktop entry, D-Bus
  activation, AppStream and installed icons (append `-symbolic` for the symbolic
  icon). Preserve the approved orange sunset sleeve and vinyl record artwork
  and the independent MPRIS name `org.mpris.MediaPlayer2.geezer`.
- One player, one active listener. Use `$XDG_CONFIG_HOME/geezer/`, defaulting to
  `$HOME/.config/geezer/` only if `XDG_CONFIG_HOME` is unset, empty or relative.
  `global` holds shared preferences and `active-id`; each canonical decimal Deezer `USER_ID`
  names one file with ARL, quality, history and lyrics preferences, name and public `art-uri`.
  Preserve other settings and atomic private saves. Manual ARL entry only:
  no extra credential path, keyring, browser login or environment credentials.
- Open **Preferences** from the main menu or `Ctrl+,`, **Account** first.
  First use: inline blank masked ARL, help and **Save and Connect**. Once
  connected, one **Change account** button opens **Accounts**. Mark the active
  row, distinguish duplicate names by ID and keep **Change ARL** and **Remove
  from Geezer** in each row’s ⋮ menu. Never prefill an ARL. The header opens
  Account directly for one profile; for several, offer quick switching and
  **Manage accounts**.
- **+ Add account** while connected returns to the list without switching or
  overwriting duplicates. **Change ARL** requires the same verified ID. Try only
  the last selection at startup; allow retry or reconnect. Confirm local-only
  removal even offline. Never select a fallback account automatically.
- **Appearance → Style → Color style** applies **System** (default), **Light** or
  **Dark** live; store `color-style` in `[appearance]` as `system`, `light` or
  `dark`. **Accent color** shares the same global group (`accent-color`, default
  `system`). Use libadwaita’s native accent palette and semantic CSS variables.
  Override only `--accent-bg-color` at `:root` for a custom accent, never in
  High Contrast. The System swatch always follows the desktop.
  **Playback** holds queue continuation, normalisation and EQ.
- Streaming quality belongs in **Account → Streaming**. Keep the
  stored `[playback]` choice separate from the requested format. Disable only
  formats explicitly restricted by the verified account; unknown is not denied.
  If the stored choice is restricted, keep it selected and request `MP3_128`
  for new streams without rewriting it. Never retry a track at lower quality.
  A quality edit affects only new resolve/prepare jobs: do not reconnect,
  reset the queue or disturb the current track or its prepared successor.
- In `$XDG_STATE_HOME/geezer/`, `window` shares pane widths, Queue visibility
  and master volume; `<id>.json` holds only that listener’s playback snapshot.
  Verify the target before pausing and saving the outgoing queue. Restore only
  for the matching verified ID, never autoplay, and let explicit Open win over
  late restore. Never persist stream credentials or listening jobs in state.
- Fresh formats only. Do not migrate or delete old configuration, state or
  cache files. Don't recognise or explicitly reject retired fields, routes or
  signatures by name.
- Native gapless playback uses one persistent `playbin3` pipeline and at most
  one eligible prepared successor. Keep queue occurrences, track presentation
  and listening identity separate from early preparation. Reconcile output
  before editing the queue. A seek belongs to its playback occurrence, not
  the whole pipeline load. Preserve the [decoder and teardown constraints](docs/ARCHITECTURE.md#decoder-and-shutdown-constraints).
- Preserve the narrow mixed-case MP3 encoder-header compatibility correction
  in `stream.c`. It enables the decoder's recorded delay/padding handling;
  do not trim silence, crossfade, alter encoded audio or substitute a player
  process to hide a boundary defect.
- Opened albums keep provider track order, with no sort control. Show original
  track numbers, including per-disk restarts, and Play on hover/focus. Disk
  headings are noninteractive presentation; never insert them into playback,
  selection or provider indices. No redundant “Tracks” heading in albums.
- Song rows have no separators. Keep structural dividers and queue insertion
  feedback. Album rows omit repeated thumbnails/captions and show useful
  artist credits. Metadata links retain keyboard focus and hover feedback.
- Saved Albums and Artists default to “Recently added”: sort the account's
  `DATE_FAVORITE` newest first, unknown last, with provider order for ties.
  Mark partial sorts “Loaded items”; a buffered response is not proof of a
  complete library. Saved Artists' only other order is A–Z.
- Artist Discography offers exactly “Release date”, “A-Z” and “Most played” (default),
  using Deezer’s server order within each section. Keep this choice separate
  from ordinary catalogue sorting. Original date metadata supplies the album
  date and the local date sorting key.
- Saved-album date enrichment is one bounded anonymous batch per newly loaded
  page (up to 50 unique IDs), with a shared six-second deadline and fallback.
  No per-card lookups, whole-library scans or persistent token/date cache.
- `Ctrl+F` focuses global search; there is no Ctrl+Space or Ctrl+F1 override.
  Preserve GTK's native focused-control Space/Enter behaviour. Enter does not
  leave catalogue selection. Escape dismisses the local interaction first.
- Favourites update the account only through explicit user actions. A removed
  favourite stays in the current view until a deliberate refresh/revisit.
  **Account → Privacy → Send listening history to Deezer** is on by default
  per account. **Private Deezer profile** is remote, not a local preference.
  Opt-out drops pending reports immediately; a failed save must not re-enable
  reporting. Opt-in applies only after saving, from the next track without backfill.
- **Account → Privacy → Show lyrics** defaults off per listener. Only a saved
  opt-in enables the microphone and `Ctrl+L`. Look up lyrics only while open.
  Opt-out and account switches close the pane, cancel requests and clear lyrics.
  A failed save keeps Lyrics off for that listener during the session.
- **Appearance → Window → Quit on Close** is off by default: active playback can
  outlive the main window. When enabled, closing it uses the normal Quit path
  including session save. Quit and MPRIS Quit always exit. When background
  playback ends, drain queued preferences even with no reports pending.

## Ownership and asynchronous work

GTK widgets and controller presentation state belong to the main context.
Blocking service, stream and filesystem work belongs on existing workers.
Copy or reference data before crossing threads; document who frees it.
A cancelled task can still finish: account/request/queue generations must
reject stale results, and shutdown must not leave callbacks using raw freed
owners. Never replay writes or reports under another listener’s credentials
or let late saves recreate a removed profile or queue.

Admission counts include completed workers waiting for main-context delivery.
Coalesce only replaceable reads or state samples. Preserve explicit queue
batches, favourite writes, seek completions, errors and EOS events in order.
A transport handle is used exclusively by one job; cancelled or failed sessions
must not re-enter the idle reuse slot. Test slow cancellation as well as fast
success. See the controller's lane comments and regression fixtures.

Model positions are not durable identities. Keep stable queue occurrences and
source/provider indices when sorting, filtering, paginating and undoing edits.
Release hidden Queue presentation rows and avoid building an unattached
catalogue projection for Home, artist overview or Search All previews.

Artwork work is bounded through callback delivery; cached textures are shared
references. Use the shared compressed-image size limit. Store shared records
directly in `geezer/artwork/` under the XDG cache root. Disk cache and MPRIS
export have separate lifetimes and policies; the latter retains at most the
current and previous complete cover. Cache failure must not stop playback.

Use system cJSON >= 1.7.19 (`libcjson` in pkg-config). Route Geezer's parse
and compact-print calls through `src/json.c` and `src/json.h`: both use the
same mutex. Keep private tree operations and I/O outside it; plugins calling
cJSON directly do not take Geezer's lock. Never switch the process locale or
cJSON allocator hooks while workers are active. See `docs/ROADMAP.md` for the
checks required before removing the guard.

## Build, check and report

- In every code-change summary, report net production lines (added minus removed)
  for that change alone. Count nonblank physical lines containing code, including
  lines with trailing comments; exclude tests, test-only helpers, comment-only
  lines, documentation and generated files. Show hand-written UI markup and CSS
  separately from C when they change.
- For routine edits, rebuild and run the tests that exercise the changed behaviour
  and its affected callers. Docs-only edits need no runtime tests. `make check-dev`
  is an optional smoke check. For broad changes use `make check` or `make check-gui`
  as appropriate. For releases run `make check-release` instead, including its
  private input cases. Never enable virtual input on the desktop. See `docs/TESTING.md`.
- Use a new `BUILD=` directory when changing compiler/sanitizer flags; Make does
  not track flag changes as dependencies.
- Keep meaningful tests in C. Prefer controlled fake transport barriers and
  synthetic audio to sleeps or live-account fixtures. Confirm a new regression
  fails against the old code where practical.
- Require GTK >= 4.18 and libadwaita >= 1.7. Preserve strict warnings and
  the Makefile’s GTK 4.18 / libadwaita 1.7 API guards. Do not add fallbacks
  for older versions or use newer APIs just because the local runtime has them.
- Keep assertions meaningful. Record a failed full gate, investigate it and
  rerun only after a concrete correction. Do not exclude failures or keep
  retrying until one run happens to pass.
- Address/undefined-behaviour checks do not prove the absence of leaks.
  LeakSanitizer and desktop tests may be unavailable in a restricted runner;
  report the observed limitation and provide native follow-up commands.
- Never put credentials, real signed stream URLs, commercial audio or private
  account responses in tests, logs or deliverables. Do not perform account
  writes, host installation or publication without task authorization.

For release steps use `CONTRIBUTING.md` and `packaging/README.md`.
Keep temporary build paths and machine-specific settings out of the project.
Preserve a known-good baseline before risky playback changes. Summarize the
problem, what changed, actual tests and remaining uncertainty for the user.
