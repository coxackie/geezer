# Architecture and ownership

Geezer is one native C process. GTK owns the interface on the main context;
background work fetches service data and artwork, and the playback engine
owns GStreamer operations. No external player, web view or helper daemon is
needed. `main.c` initializes libcurl before workers can run and starts the
application. Process-wide curl state remains valid while cancelled workers
unwind at exit.

Use this guide for current behaviour and the reasons behind it. See the
[account transaction](MULTI-ACCOUNT.md) for storage and switching, the
[focused checks](TESTING.md#focused-checks) for regression coverage and the
[roadmap](ROADMAP.md) for open questions. Dated investigations describe the
builds they tested, not instructions for a new implementation.

[Modules](#module-map) · [Lifetime](#account-boundaries) · [Workers](#asynchronous-requests) · [Playback](#playback-and-queue-identity) · [Resume](#local-playback-resume) · [Find](#browsing-and-find) · [Memory](#memory-and-filesystem-boundaries)

## Module map

| Files in `src/` | Responsibility and ownership |
| --- | --- |
| `application.c/.h` | Application and window lifetime, browsing, queue, navigation and player presentation. The playback session can outlive its window. |
| `preferences.c/.h` | Preferences, the account header and switcher, appearance and serialised preference saves. One main-context owner per application session. |
| `equaliser_ui.c/.h`, `equaliser_response.c/.h` | Builder-owned EQ editor, created on the first Playback visit, and the response model for GStreamer’s two shelves and eight peaks. The player owns the live settings. |
| `controller.c/.h`, `controller-private.h` | Account and browse state, task admission, queue occurrences, edits, playback context, favourites and asynchronous coordination. Main-context owner of presentation state. |
| `service.c/.h`, `service-private.h` | Blocking Deezer requests and validated parsing. A service handle belongs to one worker at a time; returned models have explicit destructors. Private hooks support fake transports. |
| `json.c/.h` | Parse and compact-print wrappers for system cJSON (>= 1.7.19). Both calls use one shared mutex. |
| `model.c/.h` | Owned track, listing and entity values, their copy/free functions and strict metadata representation. |
| `catalogue.c/.h` | Sorting an index view while preserving provider indices and data ownership. |
| `navigation.c/.h` | Bounded Back/Forward state, query validation and view restoration. |
| `player.c/.h` | Audio engine, GStreamer pipeline, native successor handoff and main-context player events. |
| `stream.c/.h` | Seekable bounded HTTP-range reader, cancellation, stripe decryption and narrow MP3 encoder-header compatibility. |
| `crypto.c/.h` | Existing stream-format key/decryption helpers and validation. Secrets are cleared at their owning lifetime boundaries. |
| `listening.c/.h` | Ordered, bounded background listening reports derived from actual playback time. |
| `mpris.c/.h` | User D-Bus media controls, metadata, properties and player callbacks. |
| `artwork.c/.h` | Two-slot worker scheduling, validated thumbnail decoding and shared decoded-texture cache. GTK textures are finished on the main context. |
| `artwork_fetch.c/.h` | Bounded public-image HTTPS fetch and conservative HTTP reuse policy. |
| `artwork_store.c/.h` | Compressed disk cache, record validation, quota accounting and worker-only cleanup. |
| `artwork_export.c/.h` | Atomic local cover publication for desktop controls, with generation invalidation and current/previous retention. |
| `artwork_limits.h` | One compressed-image size contract shared by fetch, decode, cache and export. |
| `caption.c/.h`, `control_hint.c/.h` | Artist/album links, artist credits and visual hints that leave focus, input and accessibility with the original control. |
| `lyrics.c/.h`, `lyrics_ui.c/.h` | LRCLIB lookup and timed line parser; opt-in playback-following pane sharing the Queue sidebar. |
| `pane_handle.c/.h`, `pane_sizing.c/.h` | Accessible resize interaction and allocation policy, with weak widget ownership. |
| `session.c/.h` | Shared window state and per-listener queue snapshots. Private, atomic JSON storage; no GTK, credentials or media resolution. |
| `config.c/.h`, `identity.h` | Shared preferences, profile discovery and private configuration storage; application/version/icon identifiers. |
| `accounts.c/.h` | Account verification and local commit sequence. One admitted operation owns its candidate and snapshots until main-context delivery. |

`data/window.ui`, `data/preferences.ui` and `data/style.css` hold presentation resources. The favourite
heart icons are embedded with these resources. The application SVGs, desktop
entry, AppStream metadata and D-Bus activation file are installed externally.

## Account boundaries

One verified listener owns the queue, even if several profiles exist. Profile
labels are safe to display but cannot establish identity. Discovery returns
labels, not credentials. See the [storage and privacy rules](MULTI-ACCOUNT.md#identity-storage-and-ownership)
for which settings follow the listener and which stay with the application.

`GeezerPreferences` owns the discovered profiles and pending edits, not the
window. Closing Preferences releases its builder; closing the window also
detaches the borrowed header widgets. Neither cancels a save. A reopened
dialog reads the verified listener and overlays pending values until the
worker's main-context completion. Serialise read-modify-write saves: a second
edit can still be waiting for the first completion to start its worker. Account
changes cannot start while edits are pending.

At startup verify only the last selection. For a switch, verify the target ID
before pausing and saving the outgoing queue. `geezer_controller_can_switch()`
is a readiness check, not a lock. `geezer_controller_hold_session()` excludes
edits and competing exit snapshots while the worker saves the outgoing queue
and selection or removes the active account. `geezer_controller_activate_account()` expects
an already verified and saved selection. Renewing the same ID preserves playback;
changing listeners clears the old queue and account views. Reject stale results,
never replay writes or reports as another listener, and retire pending saves
before removing a profile and its queue.

### Closing a window is not quitting

Closing normally detaches widgets and leaves active playback and MPRIS alive.
Reopening builds a window around the same controller. A paused speculative
preload alone does not hold the application. Quit, MPRIS Quit and **Quit on
Close** use `request_quit()`. When playback ends without a window, pending
preferences need that same path **even if there are no listening reports**:
otherwise an opt-out queued behind another edit can be lost at exit.

After the window closes, an idle callback checks that playback is still active
before sending the one-time background notice. Reopening or quitting cancels
the callback or withdraws the notice. GNotification does not report dismissal,
so the shared window state records dispatch, not confirmed delivery.

Quit flushes the EQ debounce, takes the playback snapshot before stopping,
and lets the main context deliver outstanding saves and reports. The final
session write shares the five-second deadline; it does not get a second grace
period. At shutdown detach callbacks while their owners are valid, then destroy
any remaining window. Hiding it alone can leave the application, window and
open dialog holding one another alive.

## Asynchronous requests

Controller jobs capture their inputs and identity before leaving the main
context. Results return to that context, where generation checks reject stale
account, browsing or queue work. Cancellation is a request to stop; it does not
prove that an already running transport has returned. Signals are synchronous:
a handler can change accounts or quit before the emitter returns. Recheck the
owner and generation before continuing, including before admitting a new job.
`current_job()` checks the destination; `finish_job()` releases the slot only
after delivery and disposal of the completed payload.

Geezer's JSON guard covers only the cJSON parse or compact-print call. In
1.7.19 even a successful parse writes shared error state. Workers can still
build, inspect and free their own trees and perform network or file I/O
outside the lock. The mutex does not coordinate plugins that call cJSON
directly. Keep the process locale and cJSON allocation hooks unchanged while
workers are active. For request construction, transfer each child to its parent
only on success, free unattached children on failure and never send a partial
body. The allocation-failure fixture checks both ownership and dispatch.

Replaceable account, page, suggestion, playback-resolution and collection reads
use admission lanes. Account, page, suggestion and collection lanes hold at
most two admitted jobs each, including results waiting for delivery, plus the
latest unstarted replacement. Playback resolution/preparation shares one
admitted slot plus its pending replacement. Home album enrichment and on-demand
track credits each have one slot and one pending replacement, independent of
page navigation and playback. Page, suggestion and credits lanes may keep
one eligible idle service handle each. Handles are reused
exclusively; cancellation, failure or account changes prevent reuse. Each
account-bound job carries the expected listener ID. Verify it before dependent
requests, not just when delivering results. Discovery and anonymous catalogue
reads do not authorise account operations.

Explicit queue batches keep their FIFO order. Each accepted tracked batch gets
one completion, even if cancelled before admission; otherwise a caller can wait
forever or act twice.
Within one edit the worker groups up to 50 consecutive canonical track paths
per `song.getListData` request. Request each ID once per group, match results
by ID, and materialise a separate track for every selected occurrence in caller
order. Missing, duplicate or unexpected reply IDs fail the entire edit. Other
collections keep their place and are fetched separately. These batches are
not interchangeable with a replaceable Play All request. Favourite writes
and listening reports also have their own ordered handling. The limits above
are not a global worker or process-memory limit.

### Account writes

Do not infer permission from a visible card. An edit needs the verified
listener and the relevant playlist owner, type and membership checks. Positive
membership can be established by a verified entry; absence needs a complete
snapshot. A track removal needs exactly one matching ID in a complete response
of at most 1,000 tracks. Refuse ambiguous duplicates rather than guessing which
one to remove. Unfollowing another listener’s playlist is not deleting it.

**Save Queue as Playlist** reconciles playback before freezing the current
and upcoming source IDs in queue order. Check ownership on every occurrence,
keep the first of each ID and bind the snapshot to this login, not the queue
revision. Committed recommendations and Flow tracks count; future refills and
repeat cycles do not. The shared writer sends one `playlist.create`. An ID
confirms creation, not contents: check the owner, totals and ordered raw IDs
in one complete `deezer.pagePlaylist` response. The 1,000-track bound is our
verification capacity, not a known Deezer limit. Never append or delete to
repair an uncertain result.

A lost response does not prove a write failed. Send side effects once on a
fresh connection. After dispatch, even an unconfirmed edit can invalidate
playlist offsets. Refresh the read, never replay the mutation. Do not let an
old read restore stale actions. Keep a removed favourite in the current view
until refresh or revisit: changing membership is not a licence to shift the
offsets underneath a selection.

## Playback and queue identity

A song can appear twice, repeat in place, or play via a substitute recording.
Choose the identity that answers the question:

| Question | Use |
| --- | --- |
| Which catalogue entry was selected? | Original path and ID, provider position and duplicate occurrence. For generated batches also check the visit. |
| Which queue entry should an action affect? | Stable serial, not the current row number, title or track ID. Shuffle, filtering and Undo can move it. |
| Which recording is playing? | Resolved track metadata and reported format. Keep catalogue actions tied to the original selection. |
| Which playback does a seek or listen belong to? | Listening generation. Repeat-one keeps the serial but starts a new listen; gapless successors can share a player load generation. |

Browsing alone never replaces playback.

When collecting a playlist or the **Tracks** library for playback, validate each page
against the requested offset and the first reported total. An empty promised
page, inconsistent counts or a repeated full page without a matching `start`
rejects the entire collection. Preserve duplicate tracks, including across
page boundaries. Accept an oversized response only if the first page is
explicitly complete. Without a total or continuation marker, a short page
ends the read.

### Native handoff and recovery

One persistent `playbin3` can read B while A still has audio to play. A second
player, crossfade or silence detector would change the requested transition.

1. **Prepare.** Reserve at most one eligible successor, normally in the last
   30 seconds. Sources hold references to their own media tickets. Native
   `about-to-finish` can submit B, but neither resolution nor submission makes
   B current. Never hold the player mutex across the reentrant URI assignment.
2. **Observe.** At the output probe, a new stream group and segment identify
   the candidate. Its first decoded buffer promotes it and records the token
   and both listening snapshots. A probe upstream of the output queue runs too
   early. Public getters retain A until owner-context adoption.
3. **Publish.** `geezer_player_sync_transition()` lets the controller verify
   the reservation, parent listen and queue serial before advancing. Reconcile
   before editing the queue or saving. A slider, lyrics or MPRIS seek must
   still target the published occurrence after reconciliation. Reject late
   completions from A on B. A same-entry repeat announces a position reset to
   MPRIS without counting a user seek. Only ordinary state samples coalesce;
   seek completions, errors and end-of-stream (EOS) remain distinct events.

Replacing a submitted URI does not reliably withdraw it. Pause, seek or a
conflicting queue edit may require reloading A, prerolling paused and restoring
its position. Keep its listen; do not count internal recovery as another seek.
This can interrupt audio. If B is not ready at EOS, ordinary selection and
loading remain available. Test unchanged progression separately from recovery.

Listening time uses decoded coverage and advancing playback position bounded
by monotonic elapsed time, not downloads, seeks or the song’s stated duration.
It does not measure sound at the speakers. `listening.c` admits one report at
a time, up to 64 active and queued together. Reports are neither persisted nor
replayed on a different account.

### Decoder and shutdown constraints

- **MP3:** `normalize_mp3_info()` checks the first buffered CBR `Info` frame,
  counts, length, neighbouring header, delay, padding and checksum. Only the
  supported mixed-case `Lame3.100` tag becomes `LAME3.100` with a corrected
  checksum. The parser can then honour the file’s own delay and padding. Do not
  expand this to a tag scan, alter encoded audio or trim a fixed sample count.
- **FLAC:** a reused `flacdec` on GStreamer 1.28.9 could receive a late zero
  timestamp after several decoded blocks. The sample count was right but the
  clock ran fast. `element_setup()` sets the decoder’s native `tolerance` to
  one second for FLAC only. This is not a delay. Check buffer timing as well
  as sample identity across boundaries and flushing seeks.
- **Disposal:** wait for in-flight URI publication before resetting the graph.
  Join the engine before flushing the bus and dropping pipeline references.
  With automatic flushing off, final messages can otherwise retain the pipeline
  after the C wrapper is gone. This cleanup is distinct from the unresolved
  [native teardown race](ROADMAP.md#known-playback-limitations).

### Lyrics

Lyrics follows the published occurrence only. Try LRCLIB’s direct lookup
first. If it finds no usable timed lyrics, make one LRCLIB search
by artist, full title and album. Do not search after a transport failure or
rate limit. Both paths require matching title (including version), artist and
album tokens in order and a duration within two seconds. A trailing
`[album, YYYY]` may repeat the matching album in the title. Never use an ambiguous
token owner or a replacement stream’s original catalogue title. One anonymous
Deezer read can supply missing details for the verified recording ID. Neither
lookup uses an authenticated session.

Only a verified listener with `[privacy] show-lyrics=true` can open Lyrics.
The window owns one current sheet and admits one worker through completion.
Hiding the pane cancels the read; a replacement waits for delivery and samples
the latest visible recording. The LRCLIB link is in **Account → Privacy** so
listeners can inspect the provider before opting in. Opt-out, listener changes
and window teardown close the pane and clear the sheet. The preference persists,
not the open state. Use the playback clock and measured row positions, including
wrapped and final lines. Matching is not proof of the right edition or timing:
Geezer accepts the first usable timed result. It does not rank alternatives.

### Mixes and queue continuation

A Flow queue owns its refill path: `/flow` for the ordinary mix or `/flow/<id>`
for a choice supplied by Deezer. Next at the end and natural EOS use that path,
not the source of the last track, which may have been appended from elsewhere.
Clear Up Next cancels Flow; Undo and the listener’s session restore the choice.

**Start Track Mix** uses the selected catalogue ID, not a fallback recording.
`/mix/<id>` requests one signed-in `song.getSearchTrackMix` batch with `sng_id`
and `start_with_input_track: true`, without offset or count. Require the seed
first, not explicitly unavailable, and at most 100 rows. A failed collection
leaves playback alone. The queue keeps its source and order across resume;
its source label is not a browse link because a second request can return a
different mix. Only ordinary queue continuation applies, never Flow refill.

Optional queue continuation is a controller decision on natural EOS, not a
GStreamer transition or a timer. If a track ends while Start Track Mix is
pending, a failed mix leaves that natural end eligible for continuation.
Interrupting a refill already in progress does not grant a second attempt.
Once explicit work, Repeat and Flow have had priority, one cancellable
collection job verifies the account and fetches the same
anonymous `/artist/{id}/radio` batch as **Start Artist Radio**. Public rows supply
queue metadata only; each stream still uses normal signed-in resolution. Recent track IDs
and the artist vote are account-bound and in memory only, independent of listening
reports. The seed stays fixed across automatic batches. Generated rows have their
own queue serials; on refill, past recommendations can be discarded without
touching explicit rows. A failed manual addition cannot displace an existing
batch. The resume snapshot omits generated rows other than the current occurrence.

### Equaliser and streaming quality

The optional `audioamplify` preamp and `equalizer-10bands` sit in that order after
the playback queue, upstream of the final listening probe. The controller restores
the switch, preset selection and separate Custom bands and preamp from private config.
Built-ins use zero preamp; named presets supply their own.
User presets are an immutable array shared by the player, config and pending save;
only saving, replacing or deleting a preset copies the library. The config records
its selection by name rather than by dropdown position.
The editor previews changes immediately; the preference writer coalesces drag
updates and flushes the last edit on dialog close or Quit. Band edits share one
pending engine command. The preamp combines EQ headroom with optional track
attenuation from the resolved recording; album-source occurrences carry no
attenuation. The preamp reads the output stream group before processing each
buffer, not when the successor is prepared. Neither control rebuilds the pipeline
or changes the master volume.

The preview uses the negotiated rate from the output probe’s CAPS events
(`audioconvert` does not resample), assuming 44.1 kHz until known. The editor
checks for rate changes on ordinary player notifications. Only the UI evaluates
the filter response, without sampling audio or scheduling preference writes.
The solid curve includes the EQ preamp because that is the resulting response;
the dashed reference isolates the bands. Neither predicts track loudness.

The controller keeps the saved quality separate from restrictions reported by
current account verification. Each remote resolve or prepare job captures one
format at creation, even if it must wait for a worker slot: the saved choice,
or `MP3_128` if that choice is explicitly restricted. A quality edit therefore
needs neither an account reset nor a replacement job for the current stream or
prepared successor. A track-level format error does not change the account
restrictions or trigger a retry at another quality. Show only the format
reported for the current stream. If it is missing, hide the label: neither the
request nor the decoder identifies an MP3 bitrate or a subscription plan.

### Local playback resume

A clean exit snapshots committed queue occurrences after reconciling native
handoff and before stopping the player. The file stores playback order and
insertion serials separately so duplicates, Previous and disabling Shuffle
survive a restart. The optional public album-cover ID identifies the same
artwork cache entry across tracks; no artwork URLs or image bytes are saved.
The snapshot contains no media tickets, keys, ARLs or listening jobs.

Unless the connection is metered, a resumable occurrence starts one speculative
resolve in the playback lane. The same player prerolls paused and seeks to the
bookmark. Until Play, the saved metadata and clock remain authoritative, with
no application hold, listening report or successor preparation. Play adopts the
request or paused stream. A speculative failure or five-minute timeout keeps the
bookmark for an ordinary resolve on Play; neither retries in the background.

`session.c` reads and atomically replaces two kinds of private JSON files in
`$XDG_STATE_HOME/geezer/` (default `~/.local/state/geezer/`):

- `window` is independent of sign-in. It stores preferred pane widths in sp
  (zero means automatic), Queue visibility, master volume and whether the
  background notice was sent.
- `<id>.json` requires a matching `account_id` even for an empty queue. Every
  occurrence requires a Deezer track ID. The controller checks the verified
  listener again before restoring; restore neither starts audio nor sets volume.
  Only a missing file starts an empty session, not a failed read. Shuffle and
  Repeat edits during verification override just those modes, not the saved
  queue or bookmark. A changed shuffle order affects only future rows.

Keep filesystem work on workers and pass detached snapshots, not live controller
structs. An explicit playback Open, account change or newer layout edit must win
over a late read of the corresponding state. Artist links and links submitted
through Search are navigation only. At startup a deferred artist link takes the
place of Home, not the restored queue. Extend the typed fields in `session.h`.
Optional artwork follows the other metadata strings: absent or null is fine, a string
must be a valid cover ID to be retained, and a wrong JSON type rejects the
snapshot. V1 ignores unknown members, rejects unsupported versions, and bounds
input to 32 MiB and 100,000 queue occurrences. Failure leaves playback usable.

## Catalogue presentation

Ordinary lists and grids reference reusable owned rows. Sort operations change
indices; normal continuation appends without rebuilding the existing prefix.
Home, artist overview and Search All build visible previews directly and do
not retain an additional hidden catalogue projection. Queue Find matches the
current and upcoming tracks before building rows, using the same text matcher
as browser Find but independent input. Queue actions and selection still use
occurrence serials. Hiding Queue releases its presentation rows and clears the
filter without changing the controller's queue. Switching between Queue and
Lyrics fades in the new page while fading out a static image of the previous
one. The image excludes the shared backdrop and is discarded on completion,
sidebar closure or listener change.

### Browsing and Find

Keep metadata, visible rows and decoded images separate. In two historical
synthetic measurements, 1,000 release entries took about 0.48 MiB of heap;
1,000 rendered cards added about 124 MiB **without covers**. Deferring image
loads alone does not solve the widget cost. Build menus on first use and
retain ordinary browsing depth separately from Find’s read-ahead. Find text
stays local; fetching missing pages can still require network access.

Lists, grids and artist sections share one viewport check. GTK adjustment and map
signals schedule a single after-paint callback. GTK can bind hundreds of items
outside the visible list or grid. After layout, Geezer requests mapped covers
first, then roughly one screen on either side in display order. More distant
pictures release their requests and textures even while still bound. Small
previews load directly; artist sections use their own card bounds.

The same callback fills a short page or advances within half a viewport of the
bottom, after navigation and scroll restoration settle. Only the mapped page
can advance. Window teardown disconnects the
signals and cancels pending work. The controller still owns ordinary continuation:
local prefixes, album date enrichment or a remote read, up to 10,000 items.
Failed continuations wait for Retry; edits that invalidate offsets require an
explicit Refresh. Scrolling in Find shows more buffered matches. Discography,
expanded Featured in, Similar artists, **Tracks**, opened playlists, paginated
saved libraries and individual search categories fetch missing metadata during
Find. The unverified, browse-only playlist fallback retains Load More when
filtering or when no grid is available to scroll.

### Library and playlist rows

**Playlists** and the track submenu share one provider-ordered snapshot. Only
its browse page owns a sorted, filtered index: pagination exposes matching
cards in batches of 50, while actions still identify rows by provider index and
path. The browse-only fallback reveals one bounded response in local batches
for this visit. It sorts loaded entries and never grants write access or proves
membership. Refresh, edits and account changes invalidate it.

Library Find scans the retained saved entries or the selected playlist group
in sort order. A byte per source position marks which matches to display, 50
more at a time. Only these rows and selections needed for restoration or queue
ordering enter the model. The controller intersects playlist visibility with
its current group before allowing a card action. The picker, ordinary page
budget and navigation history do not advance.

**Tracks** and opened playlists append ordered track metadata to the current
listing. The unordered set of favourite IDs cannot identify occurrences.
Find remembers one match byte per provider position for the current query, so
new pages need only match their own entries. The ordinary browsing prefix stays
separate: scrolling after Escape consumes retained metadata before requesting
another page. Escape restores the prefix plus any explicit picks outside it,
in display order. Further batches fill the gaps without duplicating those rows.
A title click can still extend the prefix to reveal Now Playing. Edits cancel
Find reads rather than append at shifted offsets.

On append-only listings, Find numbers duplicate paths in provider order and
merges each newly sorted page into the existing order. Only a growing index
keeps a path-count table. Changing the text discards the hits, not the sort
keys or occurrence numbers. Changing the sort rebuilds its keys. Escape,
listing replacement and window teardown discard the temporary index. A saved
album read that can still supply dates must finish before reusing its results.

Opened albums, **All Top Tracks**, genre directories and the radio directory
use a single response per visit. The controller keeps the returned entries in
provider order up to the 10,000-item browse limit.
GTK searches that metadata immediately and displays 50 rows at a time. Album
order is fixed; Top Tracks sorts the full response before slicing. Navigation
stores the ordinary display depth, not the temporary Find results. Playback still
collects a fresh list and verifies the selected occurrence. The artist overview
keeps its separate ten-track preview.

The browse playback marker matches the current queue item's source path,
original track ID, provider position and duplicate occurrence. A Flow or radio
row additionally needs the generation of the displayed batch that was used to
start playback; this identity is not persisted. Bound list items update when
the occurrence, playback state or listing changes, never to follow the playback
clock. Only an explicit title activation reveals a row or opens Queue.

### Artist sections and read-ahead

Artist Discography reads Deezer’s official main-credit album connections. The
server sorts each release section by `RANK` (Most played, the default),
`RELEASE_DATE` or `ALPHA`; the UI appends cards without re-sorting. The final
unfiltered connection supplies only releases outside the named categories.
Each page uses anonymous catalogue access, not an account cookie. The opaque
continuation identifies the artist, order, section and provider cursor. Limits
of 50 raw results per continuation and 10,000 per view include filtered rows.
The Music pane creates main-credit cards in batches of 12. Ordinary scrolling
requests another page only after drawing all retained entries. Find matches
retained metadata and keeps a `GtkBitset` of matching source indices, not
another set of rows. It pages through those matches locally, including results
from a read already in flight. Changing the query replaces the cards; clearing
it restores the ordinary prefix and scroll position. History reloads only to
that browsing depth, not to the end of Find’s read-ahead. A provider page can
return more entries than the requested prefix.

Main Discography and offset-based collections share the controller's page
lane. Find waits for a 350 ms typing pause before the first batch and for
any ordinary page in flight. It requests up to five pages in sequence, never
passing the text to the controller. Later batches start when the main context
is idle, without repeating the typing delay. Each
successful page advances the artist cursor or retained offset and updates Find,
even without matches. Delivery checks the current account, generation, path and
cursor or offset. Refining the query reuses the read. Failure, exhaustion or the
service limit stops automatic paging. Stop, clearing or leaving Find and closing
the window cancel only Find-owned reads. Resume and Retry start at the last
successful page boundary.

Dedicated search categories reuse the original global query and category.
An identical consecutive page still advertising more stops the scan with a
notice. Individual duplicate tracks retain their occurrence numbers. Accepted
playlist pages extend the same followability index as ordinary browsing;
duplicate paths cannot grant a path-only action. Search All, Home, Recents
and generated mixes never expand through Find.

Changing the order restarts only the releases, not the artist header or top
tracks. Navigation cancels continuation; Back/Forward restores the selected
order using fresh cursors. A failed page retains the loaded prefix for Retry.
Only covers near the scroll viewport are requested, including Similar artists cards.
The **Featured in** disclosure has its own anonymous paged `artist.albums`
connection (`roles:[FEATURED]`, `mode:ALL`, `onlyCanonical:true`). Membership
comes from that connection; the album’s main contributor supplies the caption.
Main credits win overlaps by release ID; distinct editions keep their own cards.
Opening the disclosure loads the first guest page. Music has one scrollbar:
main credits advance first, then the expanded guest section uses its own cursor.
Collapsing it releases the cards, cancels its Find continuation and keeps this
visit’s metadata. Similar artists uses the same threshold only on its own tab.

Both optional grids reuse the Find scheduling and five-page budget but keep their
own read lanes. Music finishes missing main credits before continuing an expanded
Featured in. Discography and both optional grids use the same matching and
card-building loop (12 releases or 25 artists at a time). If late
main credits displace guest entries, rebuild the shifted indices. Escape restores
the ordinary card prefix, not the number of entries fetched. Stop leaves ordinary
loads alone; failures wait for explicit Retry.

Music is the default artist pane. The **Similar artists** tab and the separate
**Related Artists** listing share the anonymous REST `/artist/{id}/related`
reader, not their browsing state. The tab loads 25 artists at a time (up to
250 per visit). The listing uses ordinary 50-row pages, Find and its own sort
order. Bio uses a bounded anonymous Pipe query for `artist.bio.full` in the
preferred language.
System libxml2 converts the editorial HTML to plain text without fetching linked
resources. Switching tabs drops the outgoing cards and match indices but keeps
ordinary browsing depths and the current artist’s metadata. Ordinary reads can
finish while hidden without building cards. Navigation cancels pending reads
and discards that metadata. History remembers the pane, browsing depth and
scroll offset, not cards, text or artwork.

### Album order and saved collections

Opened albums retain provider order and have no sort choice. Native list
headers display disk boundaries over contiguous slices; headings never become
songs. Track numbers come from track metadata, with the original provider
position used only when the number is absent. Album headings omit the redundant
“Tracks” label; multi-disk labels remain.

Saved Albums and Artists use the profile tab for membership and `DATE_FAVORITE`
for Recently added. The ordinary request is 50 rows. If the first response
establishes the end or returns extra rows with consistent paging metadata,
Geezer sorts up to 1,000 retained rows by save time and pages that buffer
locally. Artist A–Z also sorts the buffer before taking the visible prefix.
Never infer a remote offset from this sorted buffer. **Loaded items** marks
incomplete sort coverage, even when the buffer has no reliable end marker.

For genuine offset pages, Find appends in provider order. `length` is the
ordinary published prefix; `saved_total` includes any read-ahead, and
`saved_more` and `saved_retry` refer to the next remote offset. Scrolling
consumes retained rows before retrying or requesting more. A page overlapping
any retained entry is rejected rather than deduplicated into a guessed offset.

### Home, Recents and optional metadata

Before requesting listening history for Home or Recents, the worker checks
that its verified account matches the listener captured by the job. Reuse
requires the same listener. A missing or mismatched listener prevents the request:
Home shows its unavailable-history notice and Recents reports an error.
Playing a displayed Recents row uses its snapshot; collection-level Play and
Append request fresh history and require the same check.

Once Home is visible, an optional `page.get` read uses the page lane and its
returned authenticated handle. Navigation or account changes invalidate late
results. The active listener’s cache holds up to 32 distinct Flow choices
(titles and paths only) and eight **Made for You** cards from Deezer’s
`smarttracklist` items. Both arrive without rebuilding Jump Back In. Missing
mixes hide the section; discovery failure leaves ordinary Flow available.
Mix cards and headers prefer Deezer’s 340×340 template with the title embedded,
then a plain template, then a single cover hash. The signed template URL is
used only for downloading the image. Both caches key on the query-free path;
these templates are not track covers and are never exported to MPRIS.

`/smart/<id>` is a finite, read-only mix, not a numeric library playlist or
Flow refill source. Opening, playing or queueing one requests its header and
songs together via `deezer.pageSmartTracklist`. Selecting a track in the open
mix uses the displayed snapshot, preserving order and duplicate occurrences.
The source path can be saved with the listener’s queue.

**Show Credits** captures the menu’s catalogue track ID, not a playback
substitute or a row index. Only an explicit request calls `song.getData`.
Validate the returned song ID before displaying `SNG_CONTRIBUTORS` roles and
names as selectable plain text (up to 128 names). These names have no IDs;
do not infer artist links. The dialog distinguishes missing data from a failed
read. Dismissal, account changes and window teardown cancel the request;
the controller checks request identity even after a slow cancellation.

Ordinary album title, artist and release-date sorts use the published rows.
Find sorts the whole buffer using only dates already available. One anonymous
catalogue batch supplies release dates for up to 50 unique IDs per new browse
page. Home uses the same lookup only for the first eight distinct history albums
that make up Jump Back In: if a card lacks its album artist or date, the batch
fills missing fields by album ID after publishing the history cards. The worker
receives detached metadata for incomplete cards only. On the main context,
check the visit and update captions, Find and any existing menu in place. An
album menu opened before enrichment must gain **Open Artist** when the artist
path arrives. Preserve card identity, focus, artwork and order. Recents remains
a track-only history read. The anonymous token and batch requests share
a six-second deadline and carry no account cookie. A failed lookup leaves the
original cards usable. Album cards and headers format dates using the system’s
regional short-date format (`LC_TIME`) with a four-digit year. Sorting still
uses the validated ISO date, never the localized label.

### Appearance and artwork

Use `AdwStyleManager` for the colour scheme. A custom accent sets only
`--accent-bg-color` on the application root. Native semantic CSS variables
adapt foregrounds to light and dark styles. System removes the override; its
swatch reads the desktop accent, never the customised widget. High Contrast
suspends custom accents and hides decorative backdrops without erasing choices.

A picture or avatar owns its URI and cancellation token. Equivalent CDN images
reuse the request or texture. A callback needs a live weak target and the same
token: only the current failure can clear the URI for a later bind to retry.
Clearing, replacing or destroying the widget cancels the request. MPRIS export
is independent of widgets. Deezer serves a playlist mosaic as one image: the
four ordered cover IDs form one cache key, not four requests. Mosaics are not
album covers for playback snapshots or MPRIS export.

Reuse foreground textures. One window-sized backdrop keeps the cover aligned
across both bars (13%), the catalogue (7%) and the docked side panes (13% at
the edges, 7% at mid-height). A floating side panel stays opaque. Release the
old texture after the crossfade, immediately with Cairo or disabled animations.
On software rendering, crossfading large surfaces cost more than the blur in
controlled tests. Measure the actual renderer, not just the desktop session.

## Memory and filesystem boundaries

- Decoded artwork cache: at most 64 entries / 16 MiB of texture pixels.
- Artwork admission: at most two jobs through main-context delivery. Waiting
  misses hold task metadata, not pixels, but have no absolute count limit.
  A pending RAM hit can keep a shared texture alive after cache eviction.
- Compressed artwork: one shared 1 MiB input bound; decoded dimensions and
  pixel counts are checked separately before allocation.
- Shared compressed cache: records directly in `$XDG_CACHE_HOME/geezer/artwork/`,
  128 MiB / 4,096 records, cleaned toward 96 MiB / 3,072 records, with 30-day
  unused retention and HTTP freshness.
- MPRIS image export: separate `geezer/mpris/` under the same cache root,
  limited to the current and previous complete managed cover.
  Generation invalidation rejects obsolete publication; filesystem work stays
  on an artwork worker. A new queue occurrence with the same cover checks the
  exported file or retries a failed fetch/write once. Position ticks do neither.

These bounds describe specific owners. GTK, GStreamer, network libraries,
current models, queue data and in-flight buffers contribute additional memory.
RSS is not equivalent to live allocations, and reduced retention does not imply
a measured whole-process saving or a smaller ELF file.

Use fresh formats only; leave older config, state and cache files untouched.
Store and export operations validate managed paths and records, publish complete
files atomically and tolerate unavailable storage. Disk records contain compressed
images; a warm disk hit still needs decoding. A RAM texture is not evidence that
a valid local image file exists for MPRIS.

## Maintenance hotspots

`application.c` and `controller.c` remain the largest orchestration modules.
Their responsibilities and ownership are documented beside the state and
callbacks. Split a coherent responsibility only when a concrete change makes the
boundary clearer. Before changing a lifetime, identify who owns the data, what
can synchronously re-enter the owner, and which late result must be rejected.
Use [focused tests](TESTING.md#focused-checks) to exercise those orderings.
