# zakomi-dlp — a friendly terminal front-end for yt-dlp, organised for Jellyfin

**[العربية](README.ar.md)** · **[All commands & shortcuts](docs/USAGE.md)**

`zakomi-dlp` (command: **`zd`**) asks you a few simple questions (what, which quality, where), then
lets [**yt-dlp**](https://github.com/yt-dlp/yt-dlp) download in the background and files everything
the way [Jellyfin](https://jellyfin.org) expects: a folder per movie / show / channel / playlist,
`.nfo` metadata, posters, EN/AR subtitles and optional Markdown transcripts.

Runs on **Linux**, **Android** (Termux) and **Windows** (WSL).

<p align="center"><img src="docs/menu.svg" alt="zakomi-dlp menu" width="560"></p>

> zakomi-dlp is **not** a downloader by itself and is **not affiliated with yt-dlp**, YouTube or Jellyfin.
> All downloading, site support and media processing are done by yt-dlp and FFmpeg.
> See [Credits](#credits) and [Legal](#legal).

## Features
- **Interactive menu** — paste one or more links; "same settings for all links?" for whole batches.
- **Choose the extra files** — educational / entertainment presets, or a Custom checklist: EN/AR subtitles,
  thumbnail, `.nfo`, description, timestamped transcript `.md`. Saved per playlist/channel.
- **Jellyfin layout** — Movies, Shows (`S01E001`), YouTube / TikTok / Videos, Music, custom paths;
  each playlist in its own folder, numbered in playlist order.
- **Background queue** — downloads keep going after you close the terminal or SSH, resume partial
  files, survive reboots (with systemd). A failed job is retried later (3 tries) and the queue keeps going.
  There is **no** schedule: only what you queued is downloaded.
- **Light on a small server** — lightest job first; lowest CPU and disk priority, so Jellyfin stays smooth.
- **Saved playlists / channels** — `zd update` fetches only new videos (yt-dlp download archive).
- **Follow a channel "from now on"** — only new uploads; stops at the first older video instead of
  scanning the whole channel.
- **H.264 first, never above 1080p60**, so files play directly on TVs/phones and old GPUs can transcode them.
- One C file, no libraries besides the C library.

## Install

### Linux (Debian / Ubuntu)
```bash
sudo apt install build-essential ffmpeg git
sudo curl -L https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp -o /usr/local/bin/yt-dlp
sudo chmod a+rx /usr/local/bin/yt-dlp
curl -fsSL https://deno.land/install.sh | sh        # JavaScript runtime yt-dlp needs for YouTube

git clone https://github.com/studyzakomi-oss/zakomi-dlp && cd zakomi-dlp
make && sudo make install        # /usr/local/bin/zd (+ zakomi-dlp) and /etc/zd.conf
make install-user                # background worker as a systemd user service (no root)
sudo loginctl enable-linger "$USER"   # optional: worker runs even when you are logged out
zd init
```

### Android (Termux)
Install [Termux](https://termux.dev) from F-Droid or GitHub (not the old Play Store version), then:
```bash
pkg update && pkg install clang make git ffmpeg python nodejs
pip install -U "yt-dlp[default]"
termux-setup-storage                     # allow access to the phone's storage

git clone https://github.com/studyzakomi-oss/zakomi-dlp && cd zakomi-dlp
make && make install                     # no sudo on Termux
mkdir -p ~/.config/zd && echo "MEDIA_ROOT=$HOME/storage/shared/Media" > ~/.config/zd/zd.conf
zd init
```
No systemd on Android: the worker runs as a background process (log: `zd log`). Run
`termux-wake-lock` before long downloads so Android does not put Termux to sleep.
zd uses Node.js automatically when Deno is not installed.

### Windows (10 / 11) — via WSL
In PowerShell (as administrator): `wsl --install`, restart, open **Ubuntu** from the Start menu,
then follow the **Linux** steps above. To save into a Windows folder, set for example
`MEDIA_ROOT=/mnt/d/Media` in `/etc/zd.conf`. If systemd is not enabled in your WSL, zd runs the
worker as a background process automatically (as on Android).

## Usage
Type **`zd`** for the menu, or see **[docs/USAGE.md](docs/USAGE.md)** for every command, option and file.

| Command | What it does |
|---|---|
| `zd` | interactive menu |
| `zd <url> [options]` | same questions for one link |
| `zd <name> update` / `zd update` | queue only new videos of one / all saved playlists & channels |
| `zd status` / `zd log` / `zd stop` / `zd start` | queue & progress / follow the log (q to close) / stop / start the worker |
| `zd kill` | close log windows and stop the download now |
| `zd retry` / `zd cancel <n>` | re-queue failed jobs / remove a queued job |
| `zd follow <links or file>` | follow channels from their newest video on |

Settings: `/etc/zd.conf`, `~/.config/zd/zd.conf` or `$ZD_MEDIA_ROOT`. Default folder: `~/Media`.

## Credits
zakomi-dlp stands on the shoulders of these projects — please support them:
- **[yt-dlp](https://github.com/yt-dlp/yt-dlp)** — does all the downloading and site support.
  zakomi-dlp only builds yt-dlp command lines and runs the `yt-dlp` program; it contains no yt-dlp code.
  yt-dlp is released under [The Unlicense](https://github.com/yt-dlp/yt-dlp/blob/master/LICENSE).
  The idea of a friendly front-end is inspired by yt-dlp and the community around it — thank you.
- **[FFmpeg](https://ffmpeg.org)** (LGPL/GPL) — merging, conversion, thumbnails, subtitles; run as a program.
- **[Deno](https://deno.com)** (MIT) / **[Node.js](https://nodejs.org)** (MIT) — JavaScript runtime used by yt-dlp for YouTube.
- **[Jellyfin](https://jellyfin.org)** (GPL) — zakomi-dlp follows its naming and NFO conventions;
  it does not include or call Jellyfin.

## Legal
- zakomi-dlp is licensed under the [MIT License](LICENSE).
- It does not bypass DRM or any copy protection.
- **You are responsible for what you download.** Only download content you own, that is freely
  licensed, or that you otherwise have permission to download, and respect the terms of service of
  the sites you use and the copyright laws of your country.
- YouTube, TikTok, Jellyfin and other names are trademarks of their owners; zakomi-dlp is not affiliated with them.
