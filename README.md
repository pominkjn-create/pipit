<img src="data/org.pipit.Player.svg" width="88" alt="">

# Pipit

A small, native music player for YouTube on Linux. No account, no API key, no browser engine.
Uses about 30 to 45 MB of memory (PSS, which divides shared libraries between the apps using them).

![A playlist in Pipit](docs/playlist.png)
![The playlist maker](docs/maker.png)

## Install
**Ready-built (64-bit Intel/AMD).** Download `pipit-*-linux-x86_64.tar.gz` from
[Releases](../../releases/latest), then:

    sudo pacman -S --needed gtk3 json-glib curl sdl3 opus libjpeg-turbo wayland python   # Arch and derivatives
    tar xf pipit-*-linux-x86_64.tar.gz
    cd pipit-*-linux-x86_64
    ./install.sh

It is built on an up-to-date Arch-based system, so older distributions should build from source.

**From source.** Install the same libraries plus `base-devel wayland-protocols`, then run `./install.sh`
in this folder. Other distributions also need the libraries' development packages.

Either way it installs into `~/.local`, no root needed. If yt-dlp is not installed, it also downloads the
official release and checks its checksum. `./install.sh uninstall` removes Pipit and keeps your library.

Then open Pipit from the app menu, or run `pipit`, or `pipit some song` to search straight away.

## Features
- Search songs or videos; more results load as you scroll
- Radio: when the queue runs out, similar songs follow
- Playlist maker: pick an icon and colour, search, add and reorder songs
- Liked, Recent, Queue and your own playlists, stored as plain text in `~/.local/share/pipit`
- Media keys and desktop media controls (MPRIS)
- Shuffle, repeat, seeking, and automatic skipping of unavailable tracks

## Keys
Space play/pause, Left/Right seek 5 s, Ctrl+Left/Right previous/next, `/` or Ctrl+F search,
M mute, Delete remove from list, Ctrl+Q quit. Right-click a song or playlist for more.

## How it works
`net.c` talks to YouTube Music's web endpoint and asks yt-dlp for the audio address.
`player.c` streams the WebM/Opus audio in 256 KB pieces, decodes it with libopus and plays it with SDL.
`blur.c` requests frosted glass (KWin and other compositors with ext-background-effect-v1; solid elsewhere).
`main.c` is the GTK 3 interface; `mpris.c` handles media keys.

## If songs stop playing
YouTube changes often. Pipit updates its own copy of yt-dlp when a track fails; a system copy is
updated by your package manager. yt-dlp also recommends a JavaScript runtime: install `quickjs-ng` (small) or `deno`.

While finding a song's audio, yt-dlp runs for a few seconds and briefly uses about 80 MB of its own.

## Notes
Pipit is unofficial and not affiliated with YouTube or Google. YouTube's terms do not permit third-party
players, so use is at your own discretion. Pipit plays audio only and does not save it to disk.

## License
[MIT](LICENSE)
