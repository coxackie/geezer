# Changelog

## 0.1.2 — Public beta

- Search categories and **Related Artists** default to **Relevance**. **All Top
  Tracks** defaults to **Popularity**. Choose **A-Z** in any of these views, or
  **Release date** for track and album searches and **All Top Tracks**.
- Changing Shuffle or Repeat during startup now preserves your saved queue and
  position. Geezer no longer treats a failed session read as an empty queue.
- Seeking just as a track ends no longer moves the next track or the next play
  of the same track. Clearing **Up Next** cancels an automatic Flow refill
  without cancelling an explicit Play or Next request.
- Geezer checks the listener before sending account requests and verifies the
  requested track before playback. If a playlist edit cannot be confirmed,
  refresh the list to check the result rather than repeating the edit.
- Browsing large playlists and searching within them now handle incomplete or
  repeated pages more reliably. Loading more rows keeps suggestions and playlist
  menus open.
- **Related Artists** now uses the same public Deezer API as **Similar artists**.
  The two views keep their own browsing limits and navigation.
- Building from source now requires a C23 compiler and `<stdckdint.h>` for
  checked arithmetic. See [Build and run](docs/GUIDE.md#build-and-run).

## 0.1.1 — Public beta

- Install the [x86-64 Flatpak bundle](docs/GUIDE.md#flatpak) from GitHub Releases.
  It keeps accounts, preferences and playback state separate from native installations.
- The first time Geezer stays in the background after you close its window,
  a desktop notification lets you reopen the player or quit.
- Arch Linux package builds no longer compile the test suite. GitHub Actions
  runs the smoke tests separately.

### Upgrading from 0.1.0

**Quit Geezer with `Ctrl+Q` before upgrading.** Closing the window can leave
playback running. The desktop ID is now `io.github.coxackie.Geezer`. You may
need to pin Geezer again and recheck notification preferences.

Geezer now honours `XDG_CONFIG_HOME` for accounts and preferences. The default
remains `~/.config/geezer/`. If you set a different absolute configuration
directory, Geezer reads only `$XDG_CONFIG_HOME/geezer/` and leaves the old files
untouched. Native playback state and artwork locations are unchanged.

## 0.1.0 — First public beta

- Browse your Deezer library, search the catalogue and explore Flow mixes.
- Queue tracks and listen with gapless playback, a ten-band equaliser and
  optional synchronised lyrics. Control playback from GNOME with the window closed.
- Switch between independent accounts, each with its own queue, streaming
  quality and lyrics preference.

See [installation options](docs/GUIDE.md#binary-packages) and
[known playback issues](docs/VALIDATION.md#known-playback-issues).
