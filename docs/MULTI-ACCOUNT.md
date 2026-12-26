# Multi-account design

One process, one player and one active listener. Profiles identify independent
Deezer accounts. They are not simultaneous players, a library transfer tool or
a selector for Family or Duo profiles sharing a login. Kids profiles are not
supported. A successful sign-in alone does not establish support for a plan.
Use fresh formats only: never migrate or delete old configuration, state or
cache files.

## Identity, storage and ownership

Key a profile by Deezer's verified `results.USER.USER_ID` from `deezer.getUserData`
(`geezer_service_account_id()`): 1–32 decimal digits, no leading zero. The ARL
is a replaceable secret; the display name and avatar are labels, not identity.
Verify a new credential before saving it.

| File | Contents |
| --- | --- |
| `$XDG_CONFIG_HOME/geezer/global` | `active-id` (last selection), colour style and accent, Quit on Close, queue continuation, EQ including preamp and named presets, and volume normalisation. |
| `$XDG_CONFIG_HOME/geezer/<id>` | ARL, preferred streaming quality, listening history and lyrics preferences, display name and public avatar `art-uri`. |
| `$XDG_STATE_HOME/geezer/window` | Shared pane widths, Queue visibility, master volume and whether the background notice was sent. |
| `$XDG_STATE_HOME/geezer/<id>.json` | That listener’s committed queue, current occurrence, position, shuffle, repeat and Flow. No credentials, stream URLs or pending jobs. |

`XDG_CONFIG_HOME` defaults to `~/.config` and `XDG_STATE_HOME` to `~/.local/state`.
Ignore empty or relative values. Use only the selected configuration directory,
even if it is empty or inaccessible. Discover profiles by canonical ID filename,
not a separate registry. Keep writes atomic and private (`0600`).
Shared artwork records live directly in `$XDG_CACHE_HOME/geezer/artwork/`;
removing a profile does not erase shared thumbnails. Keep MPRIS exports separate.

Recheck format restrictions with Deezer. Listening-history reporting defaults
on per account; opting out drops pending reports, and opting back in applies
only after saving, from the next track. **Show lyrics** defaults off. Only a
saved `[privacy] show-lyrics=true` enables the button and `Ctrl+L`. Opt-out
and account changes close Lyrics, cancel reads and discard the sheet. A failed
save keeps that feature off for the listener, even after switching away and
back, until a successful opt-in or the end of the session. These in-memory
failure flags are not a promise about the next launch. **Private Deezer
profile** stays remote.
Switching alone must not change a library, favourites, playlists or visibility.

## Account controls

**Account** opens first in **Preferences**. First use shows a blank, masked ARL
field inline with **How do I find my ARL?** and **Save and Connect**. Never
prefill an ARL. Once connected, keep identity, quality and privacy here, with
one **Change account** button opening the **Accounts** subpage.

Tick the active row and distinguish identical names by ID. Select a row to
switch. With one profile the header opens **Preferences → Account** directly;
with several it opens a quick-switch popover with **Manage accounts**. Use the
same switch operation in both places.

- **+ Add account** while connected verifies and saves a new profile, then
  returns to the list without switching or interrupting playback. For a duplicate
  ID, keep the existing profile and direct the user to **Change ARL**.
- **⋮ → Change ARL** on a row replaces its credential only if the verified ID
  matches that row. A mismatch leaves the profile unchanged.
- **⋮ → Remove from Geezer** requires confirmation and works offline. Retire
  pending saves before removing only that ID’s local profile and queue. Removing
  the active listener stops playback and clears `active-id`. Never delete data
  on Deezer or select a fallback account.

### Sign-in decision: keep manual ARL entry

Switching between valid saved profiles needs no new paste. Manual entry puts a
reusable secret on the clipboard; keep it out of messages, logs and screenshots.
Do not read browser profiles, embed a WebKitGTK login or claim Deezer’s desktop
callback. Opening the default browser alone cannot authorise Geezer, and a
public API token cannot replace the ARL. Revisit only if users struggle to
connect safely or Deezer supports an external handoff for playback.

## Startup and switching

On launch try only `active-id`. If verification fails, allow retry, reconnect
or an explicit account choice. Never try a different listener automatically.

1. Verify B and match its ID before disturbing A. If verification fails, leave
   A playing.
2. Pause A if playing, reconcile the current occurrence and position and save
   A’s committed queue to A’s file. On save failure keep A’s queue and resume
   only if A was playing.
3. Retire A’s prepared playback, reads, pending preferences, writes and reports.
   Clear A’s Now Playing and MPRIS presentation. Use account ID and generation
   to reject stale results. Never replay A’s writes or reports as B; a request
   already sent cannot be recalled.
4. Apply B’s preferences, including reporting, and restore only B’s queue for
   the verified ID. No snapshot means an empty queue. Never autoplay on switch
   or startup. Explicit Open wins over a late restore. Update `active-id` only
   for a successful selection.

### Commit and failure boundaries

- **Switch:** replacing `global` commits the selection. Failure before replacement
  leaves the previous selection in place. A later directory sync failure means
  the new selection is visible but may not survive a crash. Follow the visible
  selection and log the durability warning. The same rule applies after publishing
  or removing a profile.
- **Preferences:** the save must also sync the directory successfully. A failed
  save after replacement can leave a new value on disk even though the live edit
  failed. Rolling back a preview does not roll back the filesystem. Preserve the
  session’s privacy overrides above; do not retry a write automatically.
- **Removal:** clear the selection first for the active listener. Stage the queue
  by renaming it in its own directory, so a malformed snapshot can be removed
  without decoding or copying it. Discard it only after profile removal succeeds.
  On failure, attempt to restore the queue without overwriting a newer file, and
  restore the selection if needed. If Quit overlaps an active removal, retain
  the latest snapshot until the outcome is known. Never recreate a removed
  queue or overwrite a competing save on rollback. Recovery itself can fail.
  These steps are not a single crash-atomic transaction across configuration
  and state directories.

See [manual acceptance and failure checks](TESTING.md#multi-account-acceptance).
