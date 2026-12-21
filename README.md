# Geezer

**A native Deezer player for GNOME.** Enjoy gapless playback on live albums,
pick a Flow mix to suit your mood or queue up a few favourites. Close the
window and keep listening with GNOME’s media controls.

*Geezer is an independent project, not affiliated with Deezer or GNOME.
It is a streaming-only client: audio is buffered in memory during playback and
is not saved to disk. Music downloads and offline playback are not supported.*

**[Install](#install)** · [User guide](docs/GUIDE.md)

![Geezer in light mode with saved albums, the current track and the next four songs in the queue](docs/screenshots/albums.png)

Choose [MP3 at 128 or 320 kbit/s, or lossless FLAC](docs/GUIDE.md#streaming-quality),
depending on your subscription and the track. Adjust the sound with the
[ten-band equaliser](docs/GUIDE.md#equaliser).

## Follow the lyrics

Turn on **Show lyrics** in **Preferences → Account → Privacy**, then press
`Ctrl+L`. Click a line to jump to that part of the song. Geezer sends track
details to [LRCLIB](docs/GUIDE.md#lyrics) only while the lyrics pane is open.

![Geezer in dark mode showing an album’s track list and synchronised lyrics with the current line in bold](docs/screenshots/lyrics.png)

*Screenshots feature fictional music and original cover art.*

## Connect your account

Open **Preferences → Account** and select **How do I find my ARL?**
Your ARL is a Deezer session credential. **Treat it like a password and never share it.**

You can [switch between independent accounts](docs/GUIDE.md#switching-accounts),
each with its own queue. Kids profiles and Family or Duo profiles that share a login aren’t supported.

## Install

Geezer is in **public beta**. Choose an [x86-64 package](docs/GUIDE.md#binary-packages)
from [GitHub Releases](https://github.com/coxackie/geezer/releases) or
[build from source](#build-from-source).

| Distribution | Installation options |
| --- | --- |
| Arch Linux | `.pkg.tar.zst` · AUR: [`geezer`](https://aur.archlinux.org/packages/geezer) |
| Fedora 45 | `.rpm` |
| Ubuntu 26.04 LTS | `.deb` |
| Linux with Flatpak | [`.flatpak` bundle](docs/GUIDE.md#flatpak) |

**Only Arch Linux has been tested manually.** Development packages for Fedora and
Ubuntu passed [automated checks](docs/VALIDATION.md#linux-package-trials) in containers.

### Build from source

Install the [build dependencies](docs/GUIDE.md#build-and-run), then run these
commands in the source folder to try Geezer without installing it:

```sh
make
./build/geezer
```

## Acknowledgements

Thanks to the people behind [dzr](https://github.com/yne/dzr) and
[Sonora](https://github.com/sonorahq/sonora). The simplicity of dzr’s terminal
player first inspired the idea of a lightweight Deezer client for GNOME.
Sonora helped shape Geezer’s interface.

---

[Release notes](CHANGELOG.md) · [Known issues](docs/VALIDATION.md#known-playback-issues) · [Roadmap](docs/ROADMAP.md) · [Contributing](CONTRIBUTING.md)

**Use of AI:** Geezer’s design, planning and implementation decisions are
human-led. AI tools are used extensively to write the code.

Copyright © 2026 Geezer contributors. [GNU General Public License v3.0 (GPLv3)](LICENSE), version 3 only.
