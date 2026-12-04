# zakomi-dlp — commands, options & shortcuts

**[العربية](USAGE.ar.md)** · [Back to README](../README.md)

The command is **`zd`** (also installed as `zakomi-dlp`).

## The menu (`zd`)
| Key | Action |
|---|---|
| `1` | Download — paste one or more links, answer the questions |
| `2` | Update saved playlists / channels (one or `a` = all) |
| `3` | Show saved playlists / channels |
| `4` | Show folders (media root, categories) |
| `5` | Download status (current job, queue, failed) |
| `6` | Follow the download log (`Ctrl-C` stops watching, the download continues) |
| `7` | Retry failed downloads |
| `8` | Cancel a queued download |
| `9` | Add a channel — paste channel links; followed from their newest video on (same as `zd follow`) |
| `q` | Quit |
| *(paste a link)* | starts a download directly from the menu |

In every question: **Enter** = the default shown, a **number** picks an option, **y / n** answer Yes/No questions.

## Commands
| Command | What it does |
|---|---|
| `zd` | interactive menu |
| `zd <url> [options]` | download one link; options skip the matching questions |
| `zd <name> update` | queue only **new** videos of a saved playlist/channel (part of the name is enough) |
| `zd update` | queue an update of **all** saved playlists/channels |
| `zd status` | worker state, current job + progress line, queued jobs, failed jobs |
| `zd log` | follow the worker log — type **q** + Enter (or Ctrl-C) to close it; the download continues |
| `zd stop` | stop the worker; the current job stays queued and resumes later |
| `zd start` | start the worker again (continues the queue) |
| `zd kill` | close every open `zd log` window **and** stop the download now (job kept; `zd start` resumes) |
| `zd retry` | put failed jobs back in the queue and start the worker |
| `zd cancel <n>` | remove queued job number *n* (numbers from `zd status`) |
| `zd cancel f<n>` | delete failed job number *n* |
| `zd follow <links or file>` | follow YouTube channels **from their newest video on**: the first run downloads only the newest video of each channel, later `zd update` only newer ones (`-e`/`-E`, `-q` allowed; a file = one link per line) |
| `zd list` | saved playlists/channels (with "from <date>" for followed channels) |
| `zd config` | media root, settings file in use, category folders |
| `zd init` | create the category folders |
| `zd md <folder>` | (re)build transcript `.md` files from the subtitles in a folder |
| `zd selfupdate` | update yt-dlp (`yt-dlp -U`) |
| `zd worker` | run the queue in the foreground (normally started automatically) |
| `zd --version` / `zd help` | version / short help |

## Options (for `zd <url>`)
| Option | Meaning |
|---|---|
| `-v` | video (MP4) |
| `-a` | audio (MP3) |
| `-t` | text only — transcript `.md`, no media |
| `-q 1080` / `-q 720` / `-q 480` | maximum video height (default: best H.264). zd **never downloads above 1080p or 60 fps** |
| `-e` | **educational**: video + thumbnail + `.nfo` + EN/AR subtitles + transcript `.md` (`-f` = same) |
| `-E` | **entertainment**: like `-e` but no `.md` |
| `-r` | raw: the media file only |
| `-x en,ar,thumb,nfo,desc,md` | choose the extra files yourself: EN / AR subtitles, thumbnail (poster), `.nfo`, description file, transcript `.md` (the `.md` needs subtitles, so they are added) |
| `-c <category>` | `movies`, `shows`, `youtube`, `tiktok`, `videos`, `music`, `text` |
| `-n "name"` | folder / movie / series name |
| `-y` | accept every default, no questions |

Examples:
```bash
zd "https://youtu.be/VIDEO"                         # ask everything
zd "https://youtu.be/VIDEO" -v -q 720 -E -c youtube -y   # no questions
zd "https://www.youtube.com/playlist?list=..." -e -c shows -n "Linux Course"
zd "https://youtu.be/VIDEO" -a -c music -n "Artist"     # MP3
zd "https://youtu.be/VIDEO" -t                       # transcript only
zd linux update                                      # new videos of the saved "Linux ..." playlist
zd follow channels.txt                               # follow every channel in the file (newest video first)
zd follow -E -q 720 https://youtube.com/@channel     # one channel, entertainment, 720p
zd "https://youtu.be/VIDEO" -x en,thumb,desc          # only English subtitles + poster + description
```

## Questions you will see
1. **What do you want?** video / audio / text
2. **Quality** (video)
3. **Which files do you want with it?** educational (suggested), entertainment (suggested), **Custom** (a checklist: type numbers to switch files on/off), or nothing. The choice is saved with a playlist/channel, so `zd update` uses it again.
4. **Where to save it?** Movies, Shows, YouTube, TikTok, Videos, Music, or a custom path
5. **Names** — movie name + year, series name + season (+ episode), or folder name
6. Channel links: **whole channel, or only new videos from now on?** (+ Shorts? live streams?)
7. Several links: **Add another link?** then **Use the same settings for all links?**
8. **Summary → Start?** — confirmed items go to the background queue

## Files and settings
| Path | What |
|---|---|
| `/etc/zd.conf`, `~/.config/zd/zd.conf` | settings: `MEDIA_ROOT`, `DIR_MOVIES`, `DIR_SHOWS`, `DIR_YOUTUBE`, `DIR_TIKTOK`, `DIR_VIDEOS`, `DIR_MUSIC`, `DIR_TEXT` |
| `~/.config/zd/cookies.txt` | optional browser cookies (Netscape format) for sign-in / "not a bot" checks — keep private (`chmod 600`) |
| `MEDIA_ROOT/.zd/<name>.conf` | a saved playlist/channel (link + choices; `since=` for followed channels) |
| `MEDIA_ROOT/.zd/<name>.archive` | what was already downloaded (so updates fetch only new videos) |
| `MEDIA_ROOT/.zd/queue/*.job` | queued jobs (`size=` = estimated bytes); `failed/` = failed 3 times |
| `MEDIA_ROOT/.zd/queue/worker.log` | worker log when running without systemd (Android, WSL without systemd) |

## Environment variables
| Variable | Use |
|---|---|
| `ZD_MEDIA_ROOT` | override the download folder |
| `ZD_EXTRA` | extra yt-dlp options, e.g. `ZD_EXTRA="--cookies-from-browser firefox"` |
| `ZD_NO_SYSTEMD=1` | run the worker as a plain background process even if systemd exists |
| `NO_COLOR=1` | no colours |

## How the background worker behaves
- One job at a time; only one worker runs (lock file).
- **Lightest job first**: the job downloading now, then the smallest estimated size first (text-only jobs
  are tiny; the size is estimated from the duration, no extra request to YouTube). Playlists, channels and
  updates (size unknown) come after them, oldest first; jobs waiting for a retry come last.
- **Light on the server**: the worker, yt-dlp, deno and ffmpeg run at the lowest CPU priority (`nice 19`)
  and the lowest disk priority, so Jellyfin and the rest always go first. MP4 files are no longer rewritten
  a second time to embed the thumbnail (the `-poster.jpg` next to the video is what Jellyfin uses).
- Waits for the network after boot; resumes partial downloads.
- A failed job goes to the back of the queue and is retried later (3 tries), then to `failed/`.
- After YouTube's "confirm you're not a bot" check it pauses 30 minutes, then continues.
- It only runs what you queued — there is no automatic schedule.
