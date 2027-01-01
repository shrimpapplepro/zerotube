# ZeroTube: YouTube on the M5 CardputerZero

<img src="assets/images/zerotube.png" width="96" align="right" alt="ZeroTube icon">

A small YouTube player for the CardputerZero's 320x170 screen, in YouTube's own dark colours.
Three tabs (**For you**, **Subs**, **Account**), search, a list of videos with tiny
thumbnails, titles and channel names, and one key to start watching. No comments, no
shorts shelf, nothing else. Videos can be downloaded to watch offline.

ZeroTube is an unofficial personal app. It is not made by or affiliated with Google or YouTube.

## Keys

| Where | Key | Does |
| --- | --- | --- |
| Lists | `1` `2` `3`, or `Z`/`C` (←/→) | For you / Subs / Account |
| | `F`/`X` (↑/↓) | move |
| | `OK` | play the video now |
| | `S` | search (type, `OK` to search, `Esc` to cancel) |
| | `R` | reload the list |
| | `D` | download the highlighted video (pick a quality: arrows and `OK`, or `1`-`8`) |
| | `Esc` | leave search results / a list opened from Account |
| Player | `OK` or `Space` | pause / play (at the end: replay) |
| | `Z`/`C` (←/→) | back / forward 10 s; hold it to run through the video, faster and faster |
| | `F`/`X` (↑/↓) | volume |
| | `Esc` | back to the list |
| Account | `OK` | open History, Watch later, Liked videos; sign in or out |
| | `U` | update yt-dlp |
| Downloads | `OK` | play offline, up to 720p (a failed or stopped one: try again) |
| | `Ctrl`+`Del` twice | delete (or cancel a download in progress) |
| | `D` | resume a stopped or failed download |

## Downloads

Press `D` on any video, pick a quality, and it downloads in the background; **Account (`3`) >
Downloads** lists them with their progress, and plays them without any internet. Files are
plain MP4s in `~/Videos/zerotube/` (your xdg-user-dirs Videos folder), named
`<title> [<video id>].mp4`, so other players and file managers see them too.

Every size YouTube has is there, from 144p up to 2160p (4K). ZeroTube plays them up to **720p**,
but the screen shows no more than 240p, so 240p (the default) is the one to pick for watching on
the CardputerZero. 1080p and more are for watching somewhere else: copy them from
`Videos/zerotube` to a phone, a computer or a TV.

| Quality | On the CardputerZero | The file |
| --- | --- | --- |
| 144p - 720p | plays | H.264, plays everywhere |
| 1080p | for another device | H.264, plays everywhere |
| 1440p, 2160p | for another device | AV1 (VP9 where there is no AV1): newer phones, computers and TVs, or VLC |

On good Wi-Fi 1 GB takes 5 to 8 minutes, and joining picture and sound at the end takes 2 more;
until that is done the file needs its size twice on the card. Downloads run one at a time;
quitting the app stops one, and `D` on it later carries on where it stopped. When the Wi-Fi goes
away in the middle it keeps trying for ten minutes or more. When the connection is bad (a list
won't load, a video keeps buffering) ZeroTube points you to your downloads.

Hold `Esc` to leave the app, as everywhere on the CardputerZero.

## Signing in

For you, Subs and the Account lists need your YouTube account; search and playback do not.
Account > *Sign in* shows a QR code and an address such as `http://192.168.1.20:8791/`. You
sign in to youtube.com in a **private browser window** on your computer, copy its cookies
(Safari: Web Inspector > Network > right-click the page's request > *Copy as cURL*; Chrome:
the "Get cookies.txt LOCALLY" extension), paste them on that page, then close the private
window so YouTube never rotates that session and the sign-in lasts.

**Step-by-step guide for Safari, Chrome, Edge, Brave and Firefox, and what to do when the
sign-in expires: [docs/sign-in.md](docs/sign-in.md).**

The cookies are kept in `~/.config/zerotube/cookies.txt` (mode 0600, YouTube and Google lines
only). *Sign out* deletes the file.

## Updates

New versions come through the CardputerZero's Store. ZeroTube looks at the store's public file list
on GitHub once a day at most and says so in the bottom line when there is a newer one; it sends
nothing about you. Press `N` while it shows and it never does that again (`N` on the Account tab
turns it back on). That is this line in `~/.config/zerotube/zerotube.conf`:

```ini
[application]
update_check=no
```

yt-dlp is separate: `U` on the Account tab updates it.

## How it works

- **The app** (C++, LVGL 9.5, built on the CardputerZero Template) draws the UI
  and plays video with FFmpeg: H.264 240p is decoded in software straight to the panel's RGB565
  size, with AAC audio through PulseAudio as the clock. The player takes two
  inputs, because YouTube serves picture and sound as separate streams.
- **The helper** (`/usr/lib/zerotube/zerotube-helper.py`) is one long-lived Python process that
  imports [yt-dlp](https://github.com/yt-dlp/yt-dlp) once and answers JSON lines on
  stdin/stdout: search, feeds, account, resolving a video, thumbnails (into tmpfs, not the SD
  card), downloads, and the sign-in page.
- **Downloads** are yt-dlp with 10 MB ranged requests (the same throttling dodge as the proxy),
  joined into one MP4 by the system's `ffmpeg`. The sizes go by YouTube's own names, because a
  film in cinema shape is 1920x804 and still 1080p. H.264 + AAC up to 1080p, where YouTube's
  H.264 ends; AV1 above that, about half the size of VP9. HDR only if there is no SDR. Partial files
  wait in `~/Videos/zerotube/.partial`; what the files don't say (channel, quality, unfinished
  downloads) is in `~/.local/share/zerotube/downloads.json`, with the thumbnails beside it.
- **A loopback proxy** in the helper feeds FFmpeg. googlevideo throttles a stream fetched in
  one piece to about real time; the proxy turns FFmpeg's reads and seeks into 1 MB range
  requests, which arrive at full speed.
- **yt-dlp lives in a venv** at `~/.local/share/zerotube/venv`, installed with pip on first
  launch and updated with `U`, because YouTube breaks old yt-dlp releases within weeks and
  Debian's is always behind.
- Videos are resolved **without a JavaScript runtime** on purpose: with one, yt-dlp switches to
  web clients whose stream URLs now need a PO token and return 403 (seen 2026-11). Only if that
  fails and you are signed in does it retry with cookies and quickjs.

Measured on a CardputerZero (CM0) over Wi-Fi: helper up 2.8 s after launch, search 3 s, a video
resolved in 2.8 s, 240p decoding at 10x real time on three cores; helper RSS 63 MB.

## Build

Simulator (macOS, Homebrew `cmake ninja sdl2 freetype libpng jpeg-turbo fmt ffmpeg`):

```sh
cmake --preset darwin-arm64 && cmake --build --preset darwin-arm64-dbg
ZEROTUBE_PYTHON=/path/to/venv/with/yt-dlp/bin/python ./build/darwin-arm64/Debug/zerotube
```

`ZEROTUBE_SCRIPT="2500:ENTER;1500:s;200:c;...;300:shot;300:quit"` drives the simulator for
testing (keys, `shot` screenshots into `~/Pictures/Screenshots`).

Device package: build natively on an arm64 Debian trixie host, in a Docker image that has the
CardputerZero build dependencies plus the FFmpeg and PulseAudio dev packages.
`HOST=user@build-host IMAGE=<your image> tools/build-device.sh` syncs the source there, builds,
and copies `dist/ZeroTube_<version>_m5stack1_arm64.deb` back.

## License

MIT, see LICENSE and NOTICE. Fonts are under their own licenses (assets/fonts/LICENSE.txt).
