# Changelog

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
