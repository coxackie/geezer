# Geezer user guide

[Quick start](../README.md) · [Binary packages](#binary-packages) · [Build and run](#build-and-run)

- **Accounts:** [Connect](#connect-your-account) · [Switch listeners](#switching-accounts) · [Privacy](#privacy)
- **Listening:** [Queue](#everyday-use) · [Lyrics](#lyrics) · [Track menus](#track-menus) · [Playlists](#playlist-editing)
- **Library:** [Browse](#features) · [Find on this page](#find-on-this-page) · [Resume playback](#resume-playback-and-local-files)
- **Preferences:** [Appearance](#preferences) · [Streaming quality](#streaming-quality) · [Playback](#playback) · [Equaliser](#equaliser)

## Features

- **Your Deezer library:** find your favourite songs under **Tracks**, alongside
  **Albums**, **Artists** and **Playlists**, with account-synced hearts and manual library refresh.
- **Catalogue search:** live suggestions, mixed results and dedicated track,
  artist, album and playlist categories, with pagination where supported.
- **Artist pages:** **Music** opens with Top Tracks and an inline Discography.
  Choose **Similar artists** to browse artist cards, or **Bio** to read a
  biography in your preferred language when Deezer provides one. These views
  load on first use; Back restores the pane you left. Right-click an artist card
  or open its ⋮ menu and choose **Play Artist Radio**. On the artist page,
  choose **Start Artist Radio** from the header menu.
  Discography groups Albums, EPs, Singles, Live Albums, Compilations
  and Other releases. Expand **Featured in** for guest appearances. Discography,
  expanded **Featured in** and **Similar artists** load more as you scroll near
  the bottom. Deezer sorts each discography section, including later pages,
  by the order you choose: **Most played** (default), **Release
  date** or **A-Z**. “Most played” requests Deezer’s rank; Geezer does not
  count plays, and the ranking formula is unverified.
  Album and playlist pages include artwork, metadata and collection actions.
  Album cards and headers show release dates in your system’s regional format,
  always with a four-digit year.
- **Clear album lists:** original track order and track numbers, additional
  artist credits, labelled disk sections and no repeated cover thumbnails,
  redundant “Tracks” heading or song separators.
- **Home and discovery:** **Jump Back In** shows up to eight distinct albums
  from your last 100 tracks in Deezer’s listening history. A whole album takes
  one slot. When history omits the album artist or release date, Geezer looks
  up just those visible albums in one anonymous catalogue batch. You can open
  or play an album while its details load. **View listening history** opens
  Recents with the individual songs in Deezer’s order, including repeats.
  Under **Your Flow**, choose **Play Flow** for your usual mix, pick a mood or
  open **Genres** for a genre mix. Choices depend on what Deezer offers your
  account. **Play Flow** works even if the choices don’t load.
  **Made for You** shows up to eight personalised mixes when Deezer offers
  them. Open, play or queue them like playlists. Unlike Flow, each mix has
  a fixed track list and doesn’t refill itself. **Discover** opens the
  separate Genres and Radios catalogues.
- **Queue control:** Play All, Play Next, Add to Queue, ordered multi-selection,
  drag reordering, removal, Clear Up Next and one-step Undo. Shuffle affects
  upcoming tracks; repeat supports Off, Track and Queue.
- **Native playback:** play/pause, previous/next, volume, seeking and elapsed /
  remaining time. GStreamer prepares one eligible successor for gapless
  handoff. MP3 128 kbit/s, MP3 320 kbit/s and FLAC can be requested, subject to
  account and track availability.
- **Desktop integration:** MPRIS playback controls, metadata and local cover
  artwork; single-instance activation; playback can continue with the window
  closed.
- **Adaptive browsing:** resizable navigation and Queue panes, compact-window
  layouts, Back/Forward history, selection and sorting where useful. Saved
  **Tracks**, opened albums and playlists, Flow, Genres and Radios keep Deezer’s
  order. Saved Albums and Artists default to **Recently added**, newest first by
  the time you saved each item.
  Albums can also be sorted by title, artist or release date (newest first);
  Artists also offers **A–Z**. **Loaded items** means the order covers only
  the items available to sort, not necessarily your whole library.
- **Sorting results:** the individual search categories and **Related Artists**
  default to **Relevance**. **All Top Tracks** defaults to **Popularity**. Both
  preserve the order Deezer returns. Choose **A-Z** to sort by title or artist
  name. Track and album searches and **All Top Tracks** also offer **Release
  date**, newest first, with unknown dates last.
- **Artwork reuse:** bounded decoded-image and persistent compressed-image
  caches, with background fetching and decoding.
- **Optional listening history:** Geezer can report Deezer playback in the
  background using measured audio time.

## Binary packages

Choose a native **x86-64** package below, use the [Flatpak bundle](#flatpak)
when available or [build from source](#build-and-run).

| Distribution | Package | Install command |
| --- | --- | --- |
| Arch Linux | `.pkg.tar.zst` | `sudo pacman -U` |
| Fedora 45 | `.rpm` | `sudo dnf install` |
| Ubuntu 26.04 LTS | `.deb` (amd64) | `sudo apt install` |

1. Check [GitHub Releases](https://github.com/coxackie/geezer/releases) for the
   matching package and `SHA256SUMS`. Download both from the same release.
2. In the download folder, run `sha256sum --check --ignore-missing SHA256SUMS`.
   Confirm that your package is listed as `OK` before installing it.
3. Quit Geezer with `Ctrl+Q`. Use your distribution’s install command from
   the table, followed by a space and the exact filename prefixed with `./`.
   Open **Geezer** from the app grid or run `geezer`.

On Arch Linux, see also the [`geezer` package on the AUR](https://aur.archlinux.org/packages/geezer).

**Only Arch Linux has been tested manually.** [Automated checks](VALIDATION.md#linux-package-trials)
on Fedora and Ubuntu development packages covered installation and synthetic audio,
not desktop integration or live Deezer playback.

### Flatpak

On x86-64 Linux with Flatpak installed, download the `.flatpak` file and
`SHA256SUMS` from the same [GitHub release](https://github.com/coxackie/geezer/releases).
Verify the checksum as above and quit any running copy of Geezer with `Ctrl+Q`.
In the download folder, substitute the exact filename for `geezer-VERSION-x86_64.flatpak`:

```sh
flatpak install --user ./geezer-VERSION-x86_64.flatpak
flatpak run io.github.coxackie.Geezer
```

Flatpak can fetch the GNOME runtime from Flathub. Geezer itself comes from
GitHub: to update, download, verify and install the new bundle the same way.
If the launcher or icon is missing after installing Flatpak for the first time,
log out and back in.

The Flatpak keeps accounts, preferences and playback state separate from a
native installation. Connect your account again in the app. Both installations
use the same desktop and media controls, so quit one before starting the other.

## Build and run

Build requirements: a C toolchain supporting `-std=c23` and `<stdckdint.h>`,
Make, pkg-config, `glib-compile-resources`,
GTK **4.18+**, libadwaita **1.7+**, GStreamer **1.24+**, GLib/GIO, libcurl,
OpenSSL libcrypto, libpng, libjpeg, libxml2 and system **cJSON 1.7.19+**
(pkg-config module `libcjson`). GStreamer also needs suitable codec and
audio-output plugins at runtime.

Quit any running copy with `Ctrl+Q`. From the source folder, run:

```sh
make
./build/geezer
```

Geezer needs a graphical Wayland or X11 session. A user D-Bus session provides
application activation and desktop media controls.

## Connect your account

Geezer is designed for **independent Deezer accounts**. Shared-login Family
and Duo profiles and Kids profiles are not supported. Do not rely on Geezer
to enforce parental controls.

Open **Preferences → Account** or choose **Connect Account**. For your first
account, paste your own ARL into the blank, masked field on the page and choose
**Save and Connect**. Sign-in is manual: Geezer never reads your browser
profile or prefills the field with a saved ARL. There’s no second key to set up.

Need the token? Select **How do I find my ARL?** below the field, or follow
these steps in Chrome, Chromium, Brave or Edge on Linux:

1. Sign in to your own account at `https://www.deezer.com` and leave that tab open.
2. In that tab, press `Ctrl+Shift+I` to open Developer Tools. Select **Application**
   (under **»** if hidden), then expand **Storage → Cookies** and select the Deezer site.
3. Filter for `arl`. Select the row named exactly `arl` and copy only its **Value**.
   If it is missing, check that you are signed in in this browser profile and reload the tab.
4. Paste the value into Geezer’s **ARL token** field and select **Save and Connect**.
   Do not include `arl=`, quotes, a URL or any other cookies.

An ARL is a session credential: treat it like a password. Never share it in chat,
logs, screenshots or bug reports. No extension, console command or cookie export
is needed. See [Chrome’s cookie viewer guide](https://developer.chrome.com/docs/devtools/application/cookies)
for the browser controls.

### Switching accounts

Geezer supports [multiple accounts](MULTI-ACCOUNT.md) with one player
and one active listener.

- **Change account** opens **Accounts**. A tick marks the active listener and
  IDs distinguish identical names. **+ Add account** verifies a new account
  and returns to the list without switching away from the current listener.
- Adding an existing account won’t overwrite it. Use its **⋮ → Change ARL**
  instead. The new ARL must belong to that same Deezer account.
- With one profile, the header account button opens **Preferences → Account**.
  With several, it opens a popover for quick switching and **Manage accounts**.
- Geezer checks the chosen account before pausing and saving the current queue.
  Neither switching nor restarting starts playback. On launch, Geezer tries
  only the last selection. If it fails, choose that row in **Accounts** to
  retry, use **Change ARL** to reconnect, or select a different account.
- **⋮ → Remove from Geezer** asks for confirmation and works offline. It removes
  only that local profile and queue, not the Deezer account. Removing the active
  account stops playback without selecting another listener.

Geezer stores accounts and preferences in `$XDG_CONFIG_HOME/geezer/`. If
`XDG_CONFIG_HOME` is unset, empty or relative, Geezer uses `$HOME/.config/geezer/`
instead. The selected base directory must be absolute.

`global` holds shared preferences and the selected account ID (`active-id`).
Each `<id>` file, named for the verified decimal Deezer user ID, holds the ARL,
streaming quality, listening history and lyrics preferences, display name and
public avatar URI (`art-uri`). Saves are atomic and private (`0600`). Geezer
never reads credentials from environment variables. Keep these files out of
source control and bug reports.

## Preferences

Open **Preferences** from the main menu or press `Ctrl+,`
(Control and comma). **Account** opens first and groups streaming quality and
privacy with your Deezer identity. **Appearance** and **Playback** are shared
across accounts.
Hover over or Tab to a setting for extra help. Privacy explanations and reasons
a setting is unavailable stay visible.

**Appearance → Style → Color style** applies immediately. Choose **System**
(the default) to use the desktop’s light or dark style, or **Light**
or **Dark** for Geezer alone. **Accent color** follows the system by default.
Choose a swatch to change Geezer’s accent without changing the desktop.
The **System** swatch always shows the desktop accent. High Contrast temporarily
uses the system styling without changing your saved accent.

**Appearance → Window → Quit on Close** is off by default. Closing the window
keeps an active session running, even if you paused the music. The first time
this happens, Geezer sends a desktop notification. Click it to reopen the window
or select **Quit** to exit. Turn on **Quit on Close** to make closing the window
do the same as **Quit** (`Ctrl+Q`), including saving playback for the next launch.
The choice takes effect without restarting.

### Privacy

**Account → Privacy → Send listening history to Deezer** defaults to on for
each account.
Turn it off to stop sending track starts and listening durations immediately.
Geezer discards queued reports but cannot retract a request already sent.
Turn it back on to report from the next track, without filling in missed
listens. If the change cannot be saved, reporting stays off for this session.
Deezer still receives streaming requests. Explicit favourite and playlist edits
still update your account. You can still read Recents and resume your queue.

**Account → Privacy → Private Deezer profile** hides your music feed and library
from other Deezer users. Turning it off makes your profile public again. This is
an account setting, independent of listening reports. Geezer reads it from Deezer
when you open Preferences and verifies changes there; it is not saved in local
config. If visibility cannot be verified, reopen Preferences to check again.

**Account → Privacy → Show lyrics** is off by default for each account.
Select [LRCLIB](https://lrclib.net/) in the description to visit the provider’s
website without enabling lyrics. Turn on the switch to make the microphone button
and `Ctrl+L` available. No lookup starts until you open Lyrics. Turning it off
closes the pane, cancels pending lookups and clears the lyrics. If saving fails,
Lyrics stays off for this session.

### Streaming quality

**Account → Streaming → Streaming quality** offers **MP3 128 kbit/s** (the default),
**MP3 320 kbit/s** and **FLAC**, saved as `MP3_128`, `MP3_320` and `FLAC`.
Changing quality affects only tracks Geezer has not started preparing. It
does not reconnect your account, interrupt the current track, replace a
prepared next track or clear the queue. Now Playing shows **MP3 128**, **MP3 320**
or **FLAC** only when Deezer reports the current stream’s format.

Geezer disables a format only when your verified account explicitly rules it
out. If your saved choice is restricted, it stays selected and Geezer requests
MP3 128 kbit/s for new streams until the restriction lifts or you choose
another format. Unknown account permissions leave the choice available, but do
not guarantee that a track will play. If the requested format is unavailable
for an individual track, Geezer reports the error rather than trying a lower
quality.

### Playback

**Playback → Audio → Normalise track volume** is off by default. Turn it on to reduce loud
songs in **Tracks**, playlists, Flow and other mixes towards −15 LUFS. It never
boosts quiet tracks. Tracks played from an album keep their original relative
levels, even if you browse elsewhere. Tracks without usable Deezer
loudness metadata are unchanged. The switch works independently of the equaliser
and the main volume control.

**Playback → Queue → Continue playing after the queue ends** is off by default. Turn it
on to hear Deezer Artist Radio after the last queued Deezer track finishes.
Geezer uses the album artist when known, the lead artist for a single track,
or the most frequent artist among the last five tracks you actually heard in a
mixed queue. It adds up to ten playable recommendations at a time. The lookup
starts when the queue ends, so there can be a short pause. Recommendations come from Deezer’s
public artist radio; tracks play through your account at your chosen quality. If
Geezer can’t load the recommendations, it stops and tells you. No listening-history
reports are required. This setting does not affect Repeat or Flow.

To finish the current track without continuing, choose **Queue → Clear Up Next**.
Turning the preference off also removes upcoming recommendations without stopping
the current track or removing tracks you queued yourself. Restoring a session
never starts radio; only the current recommendation, not the rest of its batch,
can be saved with your queue.

### Equaliser

Turn on **Playback → Audio → Equaliser** to show the ten bands below the switch.
The labels below the sliders show their frequencies; the centre marks are 0 dB.
Hover over, drag or focus a slider to see its gain. Arrow keys adjust it;
scrolling never edits a band.

The **solid line** shows the combined response of the bands and **Preamp**.
Lowering the preamp moves this line down and reveals a **dashed line** showing
the bands alone. At 0 dB preamp, only the solid line appears. The bands overlap,
so the curve need not pass through each slider. Both lines use the equaliser’s
sample rate (44.1 kHz until known) and exclude track normalisation and playback
volume.
Choose **Warm**, **Bright** or **Vocal clarity** for a mild change, or **Deep
Warm** for a stronger treble cut. Turn the switch off to hear the original
without losing your settings. **Preamp** lowers the signal before the bands to
leave headroom for boosts. It ranges from −12 to 0 dB in 0.1 dB steps and does
not change playback volume. All built-in presets use 0 dB preamp.

Changing a band or the preamp starts **Custom** from the current sound. Each
band adjusts in 0.1 dB steps from −9 to +9 dB. Switching back to Custom restores
both its bands and its preamp. In the **⋮** menu on the **Preset** row, **Reset equaliser**
clears Custom, selects Flat and returns the preamp to 0 dB without changing the enable switch. Geezer remembers the switch,
preamp, selected preset and separate Custom curve, even when the equaliser is off.

Use **Preset → ⋮ → Save as** to name the current ten bands and preamp
(for example, **Bose 700**). Up to 16 named presets are shared across
accounts. Choose one from **Preset** to restore its sound; changing a band or its
preamp switches to **Custom** without overwriting it. Saving under the same name
asks before replacing it. **Delete preset** removes only the selected user preset and
keeps its sound as Custom. Reset never deletes presets. These controls do not
change track normalisation or playback volume.

## Everyday use

Open a card through its artwork or title; its separate Play control starts the
collection. Activate an album or playlist track to collect that listing and
start at the chosen occurrence. **Add to Queue** preserves the current session;
**Play Next** inserts after the current track. Holding an item or choosing
**Select** enters multi-selection for an ordered queue batch.

A speaker beside a track title marks what’s playing in its source album,
playlist or **Tracks** view; pausing changes it to a pause icon. The marker follows playback
without scrolling or changing your selection. Click the title in the bottom
player bar to reveal that track. Flow and radio mark a track only in the batch
it was played from. If the source row can no longer be identified, the title
shows the current item in Queue instead. The Queue icon
in the player bar or `Ctrl+J` toggles the same right-hand pane.

Use **Find in Queue** or start typing with Queue focused to filter **Current**
and **Up Next** by title, artist or album. This only changes what you see,
not playback or browser Find. Press `Escape` to see the full queue again.
Dragging, Move Up, Move Down, Clear Up Next and Save Queue as Playlist are
disabled while filtering.

### Lyrics

With **Show lyrics** enabled in [Account preferences](#privacy),
use the microphone beside Queue or `Ctrl+L` to open Lyrics and look up the
current track. It does not record audio. If the track duration isn’t available
yet, leave Lyrics open. Geezer starts the lookup once it knows the duration.
The bold line follows playback; click or activate a line to seek. Scroll to
read ahead, then choose **Back to current line** to resume following. `Ctrl+J`
switches back to Queue. Reopening Lyrics returns to the current line.

[**LRCLIB**](https://lrclib.net/docs) receives the artist, full title, album
and duration. If the direct lookup finds no usable timed lyrics, Geezer makes
one targeted search on LRCLIB. It checks all four fields before displaying a
result. Some clean and explicit editions have identical metadata, so Geezer
cannot always tell them apart.

Geezer can ask Deezer’s public API for missing details about the recording
that’s actually playing. Both services see your IP address when contacted.
Neither lookup sends account credentials.

Lookups run only while Lyrics is open, independently of listening history.
Only the current sheet is held in memory. Lyrics stays closed on startup and
when you switch accounts, even if both listeners have enabled it.

### Track menus

In **Search Deezer**, right-click a track suggestion, press `Shift+F10` on it
or open its **⋮** menu. Choose **Play Next**, **Add to Queue**, **Add to Playlist**,
**Start Track Mix**, **Show Credits** or **Copy Deezer Link** without leaving your page.

**Start Track Mix** asks Deezer for songs inspired by the chosen track. It also
works in the browser, Queue and Now Playing. The new queue starts with that
track. If the mix can’t be fetched or doesn’t start with the requested track,
Geezer keeps playing your current queue. Unlike Flow, this is a single batch;
**Continue playing after the queue ends** still applies.

**Show Credits** asks Deezer for the selected track’s contributors only when
opened. It also works in the browser, Queue and Now Playing. You can select
and copy the names. Roles vary by recording; missing credits don’t imply
that nobody performed a role.

Right-click a track, album, artist or playlist, or open its **⋮** menu, and
choose **Copy Deezer Link**. This also works on Queue entries and on the title
or cover in Now Playing. With the item focused, use `Shift+F10` or the Menu key.
The link points to the catalogue, not the audio stream. Copying a playlist link
does not change who can access it.

Paste a direct Deezer link into **Search Deezer** and press `Enter` to view
that track, album, artist or playlist without changing playback or the queue.
Geezer skips suggestions for recognised links. Use the full `deezer.com` or
`www.deezer.com` HTTPS address, not a shortened share link.

Artist and album captions are navigation links. Album rows omit repeated album
metadata and show additional artist credits where available. Their numbers
are the original track numbers, including restarts on later disks. Tracks Deezer
marks unavailable stay visible but dimmed. Playing or queuing the album skips
them; tracks with unknown availability are still tried.

A filled heart means a confirmed favourite on your account. Removing a favourite
track, album or artist keeps the row visible until a deliberate refresh or
revisit, so the same control can reverse a mistake. Queue Undo applies to queue changes.

**Browsing.** Scroll near the bottom of a list or grid to load the next page.
If a page is too short to scroll, Geezer loads more to fill the window. If a
request fails, the existing items stay visible and **Retry** lets you try again.
If an edit changes the order of a paged library, use **Refresh** to update
it before continuing.

### Find on this page

Click a Library destination
and start typing, even while it loads; there’s no need to focus a row. You
can also use the magnifier beside the artist tabs, album or playlist actions,
or page heading. Find matches word prefixes in loaded titles, artist credits and
other card text. On an artist’s **Music** pane it searches Top Tracks (including
those behind **See more**) and all Discography releases already received, even
before you scroll to their cards. Scroll down to see more matching cards.

Open an **album** or choose **All Top Tracks** to search every track returned
for that page immediately, even beyond the first 50 rows. Neither typing nor
scrolling requests the track list again.

In **Tracks**, **Albums**, **Artists**, an **opened playlist** and an
artist’s **Music** or **Similar artists** tab, Geezer automatically requests
missing pages after a short typing pause when Deezer supports paging. Matches
appear as each page arrives. **Stop** keeps the results so far, **Resume**
continues from there and **Retry** retries a failed page.

**Your Find text stays on this device.** In a single **Search Deezer** category
(Tracks, Artists, Albums or Playlists), Geezer continues the original Deezer
search and filters the results locally. **All** only searches its previews.
Genre and radio directories search the list already returned; Find never
requests a new mix.

To include guest appearances, expand **Featured in** before typing. Music
searches the main Discography first, then fetches any missing guest pages.
**Similar artists** searches up to 250 artists. **Bio** is for reading and has
no local Find.

Find includes names and available details even for cards not yet shown.
**Partial library** means Deezer did not provide a reliable way to continue.
In **Playlists**, Find searches within **All**, **Personal** or **Added**.
Open a playlist to search its tracks. Scroll to see more matches without
advancing the original page.

Playing a match uses its original position, even if a track appears twice.
The selection count includes hidden picks. Escape closes Find and restores
browsing, keeping any tracks you selected. Queue is separate, and `Ctrl+F`
still focuses **Search Deezer**.

### Playlist editing

In a Deezer track’s menu, open the
**Add to Playlist** submenu and select one of your playlists. This also works from
Queue. To remove a track, open the playlist marked **Your playlist** and use
**Remove from This Playlist** in the track’s menu. This changes the playlist on
Deezer, not the playback queue or your favourite tracks. Geezer verifies the owner’s
account ID before each edit; a matching name or a listing in **Playlists**
is not proof of ownership.

To create a playlist on Deezer, choose **+ New playlist** beside the filters
in **Playlists**, or choose **Add to Playlist → New playlist** on a track to
start it with that track. Enter a name, optionally add a description, and
choose **Public** (default), **Private**, or **Public collaborative**. If Geezer
cannot confirm creation, check **Playlists** before trying again.

Choose **Queue → ⋮ → Save Queue as Playlist…** to save **Current** and
**Up Next** in queue order. If there’s no current track, the whole queue is
included. The dialog defaults to **Private** and shows how many tracks will
be saved and how many repeats will be skipped. Only the first copy of each
track is included. Playback and queue edits can continue without changing
what you’re about to save.

Geezer can verify up to 1,000 distinct tracks at once. It won’t cut a longer
queue short. If the playlist was created but its contents couldn’t be
verified, open it in **Playlists** to check the tracks and their order.

In **Playlists**, left-click an owned playlist’s cover or title to open it
and see **Delete Playlist…**, or choose the same action from its card’s `⋯`
menu. Both ask you to confirm the playlist by name.

In **Playlists** and search results, eligible cards for another user’s regular
or chart playlist have a heart: filled to unfollow, outline to follow. Opening
the playlist does not change its status. In **More collection actions**, choose
**Follow Playlist** or **Unfollow Playlist**. A followed playlist also has an
**Unfollow Playlist** button in its header. In **Playlists**, you can also
right-click a followed playlist’s thumbnail and choose **Unfollow Playlist**.
Unfollowing removes it from your library without deleting it or changing playback.

A verified entry in your playlist library can show that you follow a playlist;
only a complete list can show that you don’t. Before sending either change,
Geezer rechecks the account, playlist owner and type, and library membership.
If those checks don’t support the action you chose, no change is sent.

**Playlists**, **Add to Playlist** and the playlist header use one in-memory
list from the signed-in profile’s Playlists tab. **Playlists** shows both
created and favourited playlists. **All** is the default view; **Personal** shows
playlists created by you, and **Added** shows playlists in your library created by
others. A playlist with an unverified creator appears only in All. The view buttons
do not change the sort order or the editable destinations in **Add to Playlist**.
The first use loads the list. Opening or reselecting **Playlists** refreshes
it. A failed refresh keeps the cards but marks follow status unavailable. After a
management request Geezer discards the old list and reads it again, even if
Deezer’s reply was lost. No write is retried and no playlist list is saved to disk.

**Recently added** sorts by when you created a Personal playlist or followed an
Added one, newest first. Unknown dates come last. Choose **A–Z** to sort by
playlist title. **Personal** also offers **Recently updated**; leaving that view
switches this choice back to **Recently added**. Geezer sorts the complete
snapshot before showing the first page. If only part of the library is available,
**Loaded items** indicates that sorting covers just the playlists fetched so far.

Listing existing destinations in the submenu needs a verifiable list of at most 1,000 entries. Larger libraries
can still be browsed. Add requests an append without checking for an existing copy.
Remove requires a complete list of at most 1,000 tracks in one response,
with the chosen track ID present exactly once. Geezer does not guess which copy
to remove. If Deezer’s reply is lost, the edit may already have happened:
refresh the playlist before trying again. Geezer never retries the write on its own.

### Resume playback and local files

If playback continues after you close the window, relaunch Geezer to show it
again. **Quit** or `Ctrl+Q` always ends the application. Desktop media controls
use MPRIS.

Geezer saves playback state in `$XDG_STATE_HOME/geezer/` (normally
`~/.local/state/geezer/`):

- `window` shares master volume, preferred Library and Queue pane widths,
  whether Queue was open and whether Geezer sent the background notification.
  A narrow window can temporarily shrink or hide a pane without losing its
  preferred width.
- `<id>.json` stores one listener’s queue, current occurrence and position,
  Shuffle, Repeat and Flow, including the mood or genre for the next batch.
  It contains track IDs and display metadata, including
  optional cover IDs, not credentials or audio. To forget just one queue, fully
  quit Geezer and remove that listener’s snapshot.

Only the matching verified account can restore a queue. For faster resume,
Geezer requests and buffers the current track at the saved position unless the
system marks the connection as metered. It stays paused: no audio or listening
report until you press Play. After five minutes unused, Geezer discards the
stream but keeps your position. This is local clean-exit state, not crash
recovery or cross-device sync.

Use **Open Deezer Link…** or launch Geezer with a track, album or playlist link
to start playback. This takes precedence over a pending queue restore. An artist
link opens the artist page without changing playback or interrupting a restore.

`Ctrl+F` focuses global Deezer search. `F10` opens the main menu and
`Ctrl+?` opens Keyboard Shortcuts.
Space and Enter activate the focused control. Escape dismisses the active search,
popup, dialog or resize interaction before leaving catalogue selection.

Artwork is shared across accounts in `$XDG_CACHE_HOME/geezer/artwork/` (normally
`~/.cache/geezer/artwork/`). Removing a profile does not erase cached thumbnails.
The compressed cache has a 128 MiB / 4,096-record budget;
the decoded cache holds at most 64 textures / 16 MiB. These are cache limits,
not a bound on the entire application’s memory. Geezer streams music and does
not save tracks for offline playback.

## Third-party notices

Geezer uses the system cJSON library. Its license is supplied by the cJSON package.
