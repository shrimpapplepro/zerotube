#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ZeroTube contributors
# SPDX-License-Identifier: MIT
"""ZeroTube's YouTube side: one long-lived process the app talks to over
stdin/stdout, one JSON object per line.

  app -> helper   {"id": 7, "cmd": "search", "q": "lofi"}
  helper -> app   {"id": 7, "ok": true, "items": [...]}      (the reply)
                  {"ev": "thumb", "vid": "...", "path": "..."} (events, no id)

Everything YouTube is done by yt-dlp, imported once so a request does not pay
the 3-5 s interpreter + import start-up of the yt-dlp command on the CM0.
Each request runs on its own thread, so a slow feed never holds up a search or
the thumbnails.

Playback goes through a loopback proxy (127.0.0.1, random port). googlevideo
throttles a stream to ~real time unless it is fetched in byte ranges of a few
MB, which FFmpeg's http reader does not do; the proxy turns FFmpeg's one long
GET (and its seeks) into 1 MB range requests on a kept-alive connection.
"""

import http.client
import http.server
import json
import os
import re
import secrets
import shutil
import socket
import socketserver
import sys
import threading
import time
import urllib.parse
import urllib.request

APP = "zerotube"
HOME = os.path.expanduser("~")
CONFIG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config"), APP)
COOKIES = os.path.join(CONFIG_DIR, "cookies.txt")
# Thumbnails are throwaway: keep them in RAM (tmpfs), not on the SD card.
RUNTIME = os.environ.get("XDG_RUNTIME_DIR") or "/tmp"
THUMBS = os.path.join(RUNTIME, APP, "thumbs")
DATA_DIR = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.join(HOME, ".local", "share"), APP)


def videos_dir():
    """The user's Videos folder (xdg-user-dirs), then a zerotube folder in it."""
    forced = os.environ.get("ZEROTUBE_DOWNLOADS")
    if forced:
        return forced
    base = os.path.join(HOME, "Videos")
    try:
        cfg = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config"), "user-dirs.dirs")
        with open(cfg, encoding="utf-8") as f:
            for line in f:
                m = re.match(r'\s*XDG_VIDEOS_DIR="(.*)"', line)
                if m:
                    path = m.group(1).replace("$HOME", HOME)
                    if path and path.rstrip("/") != HOME:
                        base = path
    except OSError:
        pass
    return os.path.join(base, APP)


DOWNLOADS = videos_dir()
DOWNLOAD_INDEX = os.path.join(DATA_DIR, "downloads.json")
KEPT_THUMBS = os.path.join(DATA_DIR, "thumbs")  # downloads' thumbnails (small, ~4 KB each)
SIGNIN_PORT = int(os.environ.get("ZEROTUBE_SIGNIN_PORT", "8791"))
CHUNK = 1 << 20  # googlevideo serves ranges this size at full speed

FEEDS = {
    "home": ":ytrec",
    "subs": ":ytsubs",
    "history": ":ythis",
    "watchlater": ":ytwatchlater",
    "liked": ":ytfav",
}

_out_lock = threading.Lock()


def send(obj):
    line = json.dumps(obj, ensure_ascii=False, separators=(",", ":"))
    with _out_lock:
        sys.stdout.write(line + "\n")
        sys.stdout.flush()


def log(*args):
    print("[helper]", *args, file=sys.stderr, flush=True)


try:
    import yt_dlp  # noqa: E402
    from yt_dlp.version import __version__ as YTDLP_VERSION
except Exception as exc:  # the engine is not installed yet
    yt_dlp = None
    YTDLP_VERSION = ""
    IMPORT_ERROR = str(exc)
else:
    IMPORT_ERROR = ""


def signed_in():
    try:
        with open(COOKIES, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return False
    return bool(re.search(r"youtube\.com\t.*\t(SAPISID|__Secure-3PAPISID)\t", text))


# Set when YouTube says the saved cookies are no longer valid (it rotates a
# session's cookies while a browser keeps using it, which kills an exported
# copy). Cleared when new cookies arrive.
_cookies_rejected = False


def is_rejection(text):
    return "no longer valid" in text or "Login details are needed" in text or "Sign in to confirm" in text


class Quiet:
    def debug(self, msg):
        pass

    def info(self, msg):
        pass

    def warning(self, msg):
        global _cookies_rejected
        if "cookies are no longer valid" in msg:
            _cookies_rejected = True
        log("warn:", msg[:300])

    def error(self, msg):
        log("error:", msg[:300])


def ydl(cookies=True, **extra):
    opts = {
        "quiet": True,
        "no_warnings": False,
        "logger": Quiet(),
        "skip_download": True,
        "noplaylist": True,
        "socket_timeout": 20,
        "extractor_retries": 1,
    }
    if cookies and signed_in():
        opts["cookiefile"] = COOKIES
    opts.update(extra)
    return yt_dlp.YoutubeDL(opts)


# ---- lists -----------------------------------------------------------------

def thumb_url(vid):
    # 120x90 (4:3, letterboxed): ~4 KB, plenty for a 64x36 tile on slow Wi-Fi.
    return "https://i.ytimg.com/vi/%s/default.jpg" % vid


def entry_item(e):
    vid = e.get("id")
    if not vid or len(vid) != 11 or e.get("ie_key") not in (None, "Youtube"):
        return None
    url = e.get("url") or ""
    if "/shorts/" in url:
        kind = "short"
    else:
        kind = "video"
    live = e.get("live_status") == "is_live"
    return {
        "id": vid,
        "title": e.get("title") or "",
        "channel": e.get("channel") or e.get("uploader") or "",
        "duration": int(e.get("duration") or 0),
        "views": int(e.get("view_count") or 0),
        "live": live,
        "kind": kind,
    }


def flat_list(url, limit):
    with ydl(extract_flat="in_playlist", playlistend=limit, noplaylist=False) as y:
        info = y.extract_info(url, download=False, process=True)
    items = []
    seen = set()
    for e in info.get("entries") or []:
        if not e:
            continue
        it = entry_item(e)
        if it and it["id"] not in seen:
            seen.add(it["id"])
            items.append(it)
    return items


def cmd_search(req):
    q = (req.get("q") or "").strip()
    if not q:
        return {"items": []}
    return {"items": flat_list("ytsearch%d:%s" % (int(req.get("limit") or 20), q), 40)}


def cmd_feed(req):
    name = req.get("feed") or "home"
    url = FEEDS.get(name)
    if not url:
        raise ValueError("unknown feed " + name)
    limit = int(req.get("limit") or 30)
    if name != "home" and not signed_in():
        return {"items": [], "needs_signin": True}
    if name == "home" and not signed_in():
        # Signed out, :ytrec is always empty: show what is popular nearby.
        items = popular_nearby(limit)
        return {"items": items, "popular": True, "needs_signin": not items}
    global _cookies_rejected
    try:
        items = flat_list(url, limit)
    except Exception as exc:
        if not (_cookies_rejected or is_rejection(str(exc))):
            raise
        _cookies_rejected = True
        items = None
    # An empty home feed is also what a signed-in account with watch history
    # off gets, so ask whether the sign-in still works before calling it expired.
    if name == "home" and not items and not _cookies_rejected and not sign_in_works():
        _cookies_rejected = True
    if items is None or (_cookies_rejected and not items):
        # The saved sign-in no longer works: say so, rather than yt-dlp's error.
        if name == "home":
            return {"items": popular_nearby(limit), "popular": True, "expired": True}
        return {"items": [], "expired": True}
    if name == "home" and not items:
        # Signed in with watch history off (or no history yet) is empty too.
        return {"items": popular_nearby(limit), "popular": True}
    return {"items": items}


# ---- popular near you (signed-out home) -------------------------------------
# Signed out, YouTube's home feed is empty ("Try searching to get started").
# Its own topic channels still follow the viewer's country, which YouTube reads
# from the IP address, so they stand in for a home feed. No location lookup.

POPULAR_CHANNELS = (
    "UCYfdidRxbB8Qhf0Nx7ioOYw",  # News
    "UCEgdi0XIXXZ-qJOFPf4JSKw",  # Sports
    "UC-9-kyTW8ZkZNDHQJ6FgpwQ",  # Music (often playlists only signed out)
)
WEB_CLIENT = {"clientName": "WEB", "clientVersion": "2.20261120.01.00", "hl": "en"}


def innertube_browse(browse_id):
    body = json.dumps({"context": {"client": WEB_CLIENT}, "browseId": browse_id}).encode()
    req = urllib.request.Request(
        "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false", data=body,
        headers={"Content-Type": "application/json", "User-Agent": "Mozilla/5.0"})
    with urllib.request.urlopen(req, timeout=20) as r:
        return json.load(r)


def parse_count(text):
    m = re.match(r"([\d.]+)\s*([KMB]?)", text.replace(",", ""))
    if not m:
        return 0
    try:
        return int(float(m.group(1)) * {"": 1, "K": 1e3, "M": 1e6, "B": 1e9}[m.group(2)])
    except ValueError:
        return 0


def parse_clock(text):
    parts = text.strip().split(":")
    if len(parts) < 2 or not all(p.isdigit() for p in parts):
        return 0
    total = 0
    for p in parts:
        total = total * 60 + int(p)
    return total


def renderer_item(r):
    vid = r.get("videoId") or ""
    if len(vid) != 11:
        return None
    views = text_of(r.get("viewCountText"))
    badges = json.dumps(r.get("badges") or [])
    return {
        "id": vid,
        "title": text_of(r.get("title")),
        "channel": text_of(r.get("ownerText") or r.get("longBylineText")),
        "duration": parse_clock(text_of(r.get("lengthText"))),
        "views": parse_count(views),
        "live": "watching" in views or "LIVE_NOW" in badges,
        "kind": "video",
    }


def lockup_item(l):
    vid = l.get("contentId") or ""
    if len(vid) != 11:
        return None
    meta = (l.get("metadata") or {}).get("lockupMetadataViewModel") or {}
    rows = ((meta.get("metadata") or {}).get("contentMetadataViewModel") or {}).get("metadataRows") or []
    texts = [[(p.get("text") or {}).get("content") or "" for p in r.get("metadataParts") or []] for r in rows]
    views, live, duration = 0, False, 0
    for row in texts[1:]:
        for t in row:
            if "watching" in t or "view" in t:
                views = parse_count(t)
                live = live or "watching" in t
    for badge in re.findall(r'"text": "([^"]*)"', json.dumps(l.get("contentImage") or {})):
        live = live or badge.upper() == "LIVE"
        duration = parse_clock(badge) or duration
    return {
        "id": vid,
        "title": (meta.get("title") or {}).get("content") or "",
        "channel": texts[0][0] if texts and texts[0] else "",
        "duration": duration,
        "views": views,
        "live": live,
        "kind": "video",
    }


def page_videos(obj, out):
    """Every video on a browse page, in page order."""
    if isinstance(obj, dict):
        r = obj.get("videoRenderer")
        if isinstance(r, dict):
            out.append(renderer_item(r))
        l = obj.get("lockupViewModel")
        if isinstance(l, dict) and l.get("contentType") == "LOCKUP_CONTENT_TYPE_VIDEO":
            out.append(lockup_item(l))
        for v in obj.values():
            page_videos(v, out)
    elif isinstance(obj, list):
        for v in obj:
            page_videos(v, out)
    return out


def popular_nearby(limit):
    columns = [None] * len(POPULAR_CHANNELS)
    errors = []

    def fetch(i):
        try:
            columns[i] = [it for it in page_videos(innertube_browse(POPULAR_CHANNELS[i]), []) if it]
        except Exception as exc:
            log("popular", POPULAR_CHANNELS[i], exc)
            errors.append(exc)

    threads = [threading.Thread(target=fetch, args=(i,)) for i in range(len(POPULAR_CHANNELS))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if len(errors) == len(POPULAR_CHANNELS):
        raise errors[0]  # offline: say so, rather than an empty feed
    columns = [c for c in columns if c]
    items, seen = [], set()
    # Interleave the channels so news and sport alternate instead of 20 news in a row.
    for row in range(max((len(c) for c in columns), default=0)):
        for col in columns:
            if row < len(col) and col[row]["id"] not in seen:
                seen.add(col[row]["id"])
                items.append(col[row])
    return items[:limit]


# ---- thumbnails ------------------------------------------------------------

_thumb_sem = threading.Semaphore(4)


def fetch_thumb(vid, url):
    path = os.path.join(THUMBS, vid + ".jpg")
    kept = os.path.join(KEPT_THUMBS, vid + ".jpg")
    if os.path.exists(kept):  # a download's: there offline too
        path = kept
    if os.path.exists(path):
        send({"ev": "thumb", "vid": vid, "path": path})
        return
    with _thumb_sem:
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
            with urllib.request.urlopen(req, timeout=15) as r:
                data = r.read()
            tmp = path + ".part"
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, path)
        except Exception as exc:
            log("thumb", vid, exc)
            return
    send({"ev": "thumb", "vid": vid, "path": path})


def cmd_thumbs(req):
    os.makedirs(THUMBS, exist_ok=True)
    for vid in req.get("ids") or []:
        if isinstance(vid, str) and re.fullmatch(r"[\w-]{11}", vid):
            threading.Thread(target=fetch_thumb, args=(vid, thumb_url(vid)), daemon=True).start()
    return {}


# ---- playback proxy --------------------------------------------------------

class Stream:
    def __init__(self, url, headers, size):
        self.url = url
        self.headers = {k: v for k, v in (headers or {}).items()}
        self.size = size or 0


_streams = {}
_streams_lock = threading.Lock()


def upstream_size(stream):
    if stream.size:
        return stream.size
    resp, conn = range_get(stream, 0, 0)
    cr = resp.getheader("Content-Range") or ""
    resp.read()
    conn.close()
    m = re.search(r"/(\d+)$", cr)
    stream.size = int(m.group(1)) if m else 0
    return stream.size


def range_get(stream, start, end, conn=None, redirects=5):
    url = stream.url
    for _ in range(redirects):
        u = urllib.parse.urlsplit(url)
        if conn is None or getattr(conn, "_zt_host", None) != u.netloc:
            if conn is not None:
                conn.close()
            conn = http.client.HTTPSConnection(u.netloc, timeout=20)
            conn._zt_host = u.netloc
        path = u.path + ("?" + u.query if u.query else "")
        hdrs = dict(stream.headers)
        hdrs["Range"] = "bytes=%d-%d" % (start, end)
        hdrs["Accept-Encoding"] = "identity"
        conn.request("GET", path, headers=hdrs)
        resp = conn.getresponse()
        if resp.status in (301, 302, 303, 307, 308):
            url = urllib.parse.urljoin(url, resp.getheader("Location"))
            resp.read()
            continue
        if resp.status not in (200, 206):
            body = resp.read(200)
            raise IOError("upstream %d %r" % (resp.status, body[:80]))
        return resp, conn
    raise IOError("too many redirects")


class ProxyHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.handle_get(head=True)

    def do_GET(self):
        self.handle_get(head=False)

    def handle_get(self, head):
        token = self.path.rsplit("/", 1)[-1]
        with _streams_lock:
            stream = _streams.get(token)
        if not stream:
            self.send_error(404)
            return
        try:
            size = upstream_size(stream)
        except Exception as exc:
            log("proxy size", exc)
            self.send_error(502)
            return
        start, end = 0, size - 1
        rng = self.headers.get("Range")
        partial = False
        if rng:
            m = re.match(r"bytes=(\d*)-(\d*)", rng)
            if m:
                if m.group(1):
                    start = int(m.group(1))
                    if m.group(2):
                        end = min(int(m.group(2)), size - 1)
                elif m.group(2):  # suffix range
                    start = max(0, size - int(m.group(2)))
                partial = True
        if start >= size:
            self.send_response(416)
            self.send_header("Content-Range", "bytes */%d" % size)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.send_response(206 if partial else 200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        if partial:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
        self.end_headers()
        if head:
            return
        conn = None
        pos = start
        try:
            while pos <= end:
                chunk_end = min(end, pos + CHUNK - 1)
                for attempt in range(3):
                    try:
                        resp, conn = range_get(stream, pos, chunk_end, conn)
                        while True:
                            data = resp.read(64 * 1024)
                            if not data:
                                break
                            self.wfile.write(data)
                            pos += len(data)
                        break
                    except (BrokenPipeError, ConnectionResetError):
                        raise
                    except Exception as exc:
                        log("proxy chunk", pos, exc)
                        if conn is not None:
                            conn.close()
                            conn = None
                        if attempt == 2:
                            raise
                        time.sleep(0.5)
                if pos <= chunk_end:  # short read: retry from where it stopped
                    continue
        except (BrokenPipeError, ConnectionResetError):
            pass  # FFmpeg seeked or closed
        except Exception as exc:
            log("proxy", exc)
            self.close_connection = True
        finally:
            if conn is not None:
                conn.close()


class ThreadingServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


_proxy = ThreadingServer(("127.0.0.1", 0), ProxyHandler)
threading.Thread(target=_proxy.serve_forever, daemon=True).start()
PROXY_BASE = "http://127.0.0.1:%d/s/" % _proxy.server_address[1]

# Small and cheap to decode: H.264 at the panel's size first, then anything.
FORMAT = (
    "bv*[vcodec^=avc1][height<=240]+ba[ext=m4a]/"
    "bv*[vcodec^=avc1][height<=360]+ba[ext=m4a]/"
    "bv*[height<=360]+ba/b[height<=360]/bv*+ba/b"
)


def register(fmt):
    if (fmt.get("protocol") or "").startswith("m3u8"):
        # Live (HLS): short segments, no throttling, and FFmpeg reads the
        # playlist itself. The proxy only helps one long file.
        return fmt["url"]
    token = secrets.token_urlsafe(9)
    size = fmt.get("filesize") or 0
    with _streams_lock:
        _streams[token] = Stream(fmt["url"], fmt.get("http_headers"), size)
    return PROXY_BASE + token


def resolve(vid, cookies):
    # No JS runtime on the first try, on purpose: with one, yt-dlp switches to
    # web clients whose stream URLs now need a PO token and answer 403, while
    # the client it uses without one streams fine (2026-11). The signed-in
    # retry may use quickjs/deno for the challenge.
    runtimes = {"deno": {"path": None}, "quickjs": {"path": None}} if cookies else {}
    with ydl(cookies=cookies, format=FORMAT, js_runtimes=runtimes) as y:
        return y.extract_info("https://www.youtube.com/watch?v=" + vid, download=False)


def check_vid(req):
    vid = req.get("vid") or ""
    if not re.fullmatch(r"[\w-]{11}", vid):
        raise ValueError("bad video id")
    return vid


def extract(vid):
    # Signed out first: today that path needs no JavaScript challenge solving,
    # which the CM0 would spend a minute on. Signed in (members-only,
    # age-gated) only when that fails.
    try:
        return resolve(vid, cookies=False)
    except Exception as first:
        if not signed_in():
            raise
        log("anonymous resolve failed, retrying signed in:", first)
        return resolve(vid, cookies=True)


def cmd_resolve(req):
    info = extract(check_vid(req))
    with _streams_lock:
        _streams.clear()  # one video at a time
    fmts = info.get("requested_formats") or [info]
    video = audio = ""
    for f in fmts:
        if not f.get("url"):
            continue
        if f.get("vcodec") not in (None, "none"):
            if not video:
                video = register(f)
            if f.get("acodec") not in (None, "none") and not audio:
                audio = ""  # muxed: the one URL carries both
        elif f.get("acodec") not in (None, "none") and not audio:
            audio = register(f)
    if not video and not audio:
        raise ValueError("no playable stream")
    if not video:
        video, audio = audio, ""
    return {
        "video": video,
        "audio": audio,
        "title": info.get("title") or "",
        "channel": info.get("channel") or info.get("uploader") or "",
        "duration": int(info.get("duration") or 0),
        "live": bool(info.get("is_live")),
    }


# ---- downloads ---------------------------------------------------------------
# Videos kept for watching offline: <Videos>/zerotube/<title> [<id>].mp4, so any
# file manager or player sees them. The panel shows 240p whatever the file, so
# the app steers people to small files. One download runs at a time (the CM0
# has one slow Wi-Fi link); progress reaches the app as {"ev": "dl", "item":
# {...}}, at most about once a second. What the files themselves do not say
# (channel, quality, a download a quit cut short) lives in DOWNLOAD_INDEX; a
# file the index does not know still shows, titled from its name.

QUALITIES = (144, 240, 360, 480, 720)
FILE_RE = re.compile(r"\[([\w-]{11})\]\.(mp4|mkv|webm|m4a)$")
_dl_cv = threading.Condition()
_dl_queue = []   # vids waiting their turn
_dl_items = {}   # vid -> item, while queued / downloading / failed
_dl_cancel = set()
_index_lock = threading.Lock()


def load_index():
    try:
        with open(DOWNLOAD_INDEX, encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_index(index):
    os.makedirs(DATA_DIR, exist_ok=True)
    tmp = DOWNLOAD_INDEX + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(index, f, ensure_ascii=False)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, DOWNLOAD_INDEX)


def index_set(vid, entry):
    with _index_lock:
        index = load_index()
        if entry is None:
            if index.pop(vid, None) is None:
                return
        else:
            index[vid] = entry
        save_index(index)


def downloaded_files():
    out = {}
    try:
        names = os.listdir(DOWNLOADS)
    except OSError:
        return out
    for name in names:
        m = FILE_RE.search(name)
        if m and not name.startswith("."):
            out[m.group(1)] = os.path.join(DOWNLOADS, name)
    return out


def remove_partials(vid):
    tag = "[%s]" % vid
    for folder in (DOWNLOADS, os.path.join(DOWNLOADS, ".partial")):
        try:
            names = os.listdir(folder)
        except OSError:
            continue
        for name in names:
            if tag in name and not FILE_RE.search(name):
                try:
                    os.remove(os.path.join(folder, name))
                except OSError:
                    pass
    try:
        os.rmdir(os.path.join(DOWNLOADS, ".partial"))  # only when empty
    except OSError:
        pass


def short_side(f):
    # "240p" is the short side, so a vertical Short's 240x426 counts as 240p.
    w, h = f.get("width") or 0, f.get("height") or 0
    return min(w, h) if w and h else h


def fmt_size(f, duration):
    size = f.get("filesize") or f.get("filesize_approx")
    if not size and f.get("tbr") and duration:
        size = f["tbr"] * 125 * duration  # kbit/s -> bytes
    return int(size or 0)


def has(f, kind):
    return f.get(kind) not in (None, "none")


def cmd_dl_formats(req):
    vid = check_vid(req)
    info = extract(vid)
    if info.get("is_live") or info.get("live_status") in ("is_live", "is_upcoming", "post_live"):
        raise ValueError("Live streams can't be downloaded")
    dur = info.get("duration") or 0
    fmts = [f for f in info.get("formats") or []
            if f.get("url") and not (f.get("protocol") or "").startswith(("m3u8", "http_dash"))]
    audio = [f for f in fmts if has(f, "acodec") and not has(f, "vcodec")]
    best_audio = max([f for f in audio if f.get("ext") == "m4a"] or audio,
                     key=lambda f: f.get("abr") or 0, default=None)
    audio_size = fmt_size(best_audio, dur) if best_audio else 0
    options = []
    for q in QUALITIES:
        video = [f for f in fmts if has(f, "vcodec") and short_side(f) == q]
        if not video:
            continue
        h264 = [f for f in video if (f.get("vcodec") or "").startswith("avc1")]
        pick = max(h264 or video, key=lambda f: f.get("tbr") or 0)
        size = fmt_size(pick, dur) + (0 if has(pick, "acodec") else audio_size)
        options.append({"height": q, "size": size})
    if not options:
        options.append({"height": 0, "size": 0})  # whatever YouTube has
    return {
        "options": options,
        "title": info.get("title") or "",
        "channel": info.get("channel") or info.get("uploader") or "",
        "duration": int(dur),
        "downloaded": vid in downloaded_files(),
    }


def emit_dl(item):
    send({"ev": "dl", "item": dict(item)})


def cmd_download(req):
    vid = check_vid(req)
    with _dl_cv:
        cur = _dl_items.get(vid)
        if cur and cur["state"] in ("queued", "downloading", "saving"):
            return {"item": dict(cur)}
        item = {
            "id": vid,
            "title": req.get("title") or "",
            "channel": req.get("channel") or "",
            "duration": int(req.get("duration") or 0),
            "height": int(req.get("height") or 0),
            "state": "queued",
            "pct": 0,
            "size": 0,
            "added": time.time(),
        }
        _dl_items[vid] = item
        _dl_cancel.discard(vid)
        _dl_queue.append(vid)
        _dl_cv.notify()
    entry = {k: item[k] for k in ("title", "channel", "duration", "height", "added")}
    entry["state"] = "partial"  # until it finishes: a quit mid-way shows as stopped
    index_set(vid, entry)
    log("download queued", vid, "%dp" % item["height"])
    emit_dl(item)
    return {"item": dict(item)}


class Cancelled(Exception):
    pass


def run_download(item, cookies):
    vid, height = item["id"], item["height"]
    os.makedirs(DOWNLOADS, exist_ok=True)
    seen = {}  # file being fetched -> (bytes done, bytes total)
    state = {"planned": 0, "last": 0.0}

    def progress(d):
        if vid in _dl_cancel:
            raise Cancelled()
        name = d.get("filename") or ""
        if d.get("status") == "finished":
            total = d.get("total_bytes") or d.get("downloaded_bytes") or 0
            seen[name] = (total, total)
        else:
            seen[name] = (d.get("downloaded_bytes") or 0,
                          d.get("total_bytes") or d.get("total_bytes_estimate") or 0)
        done = sum(a for a, _ in seen.values())
        total = max(state["planned"], sum(b for _, b in seen.values()))
        pct = min(99, done * 100 // total) if total else 0
        now = time.monotonic()
        if pct != item["pct"] and now - state["last"] >= 1:
            state["last"] = now
            item.update(pct=pct, size=total, done=done)
            emit_dl(item)

    def postprocess(d):
        if d.get("status") == "started" and item["state"] != "saving":
            item["state"] = "saving"
            emit_dl(item)

    if shutil.which("ffmpeg"):
        fmt = "bv*+ba/b"
    else:
        fmt = "b"  # no way to join separate video and audio: one file that has both
    sort = ["res:%d" % height, "vcodec:h264", "acodec:aac"] if height else ["vcodec:h264", "acodec:aac"]
    runtimes = {"deno": {"path": None}, "quickjs": {"path": None}} if cookies else {}
    with ydl(cookies=cookies, js_runtimes=runtimes, format=fmt, format_sort=sort,
             merge_output_format="mp4", skip_download=False, continuedl=True, noprogress=True,
             paths={"home": DOWNLOADS, "temp": os.path.join(DOWNLOADS, ".partial")},
             outtmpl={"default": "%(title).90B [%(id)s].%(ext)s"},
             http_chunk_size=4 << 20,  # ranged GETs dodge googlevideo's throttling
             retries=10, fragment_retries=10,
             progress_hooks=[progress], postprocessor_hooks=[postprocess]) as y:
        # Pick the formats first: their sizes are the progress total and the
        # free-space check (a hook only sees the one file it is fetching).
        info = y.extract_info("https://www.youtube.com/watch?v=" + vid, download=False)
        fs = info.get("requested_formats") or [info]
        state["planned"] = sum(fmt_size(f, info.get("duration") or 0) for f in fs) or 1
        free = shutil.disk_usage(DOWNLOADS).free
        if state["planned"] + (64 << 20) > free:
            raise RuntimeError("Not enough free space (%d MB needed, %d MB free)"
                               % (state["planned"] >> 20, free >> 20))
        item.update(size=state["planned"])
        emit_dl(item)
        info = y.process_ie_result(info, download=True)
        path = ((info.get("requested_downloads") or [{}])[0].get("filepath")
                or y.prepare_filename(info))
    if not path or not os.path.exists(path):
        raise RuntimeError("the download left no file")
    return path, info


def keep_thumb(vid):
    try:
        os.makedirs(KEPT_THUMBS, exist_ok=True)
        kept = os.path.join(KEPT_THUMBS, vid + ".jpg")
        cached = os.path.join(THUMBS, vid + ".jpg")
        if os.path.exists(cached):
            shutil.copyfile(cached, kept)
        else:
            req = urllib.request.Request(thumb_url(vid), headers={"User-Agent": "Mozilla/5.0"})
            with urllib.request.urlopen(req, timeout=15) as r:
                data = r.read()
            with open(kept, "wb") as f:
                f.write(data)
    except Exception as exc:
        log("keep thumb", vid, exc)


def download_worker():
    while True:
        with _dl_cv:
            while not _dl_queue:
                _dl_cv.wait()
            vid = _dl_queue.pop(0)
            item = _dl_items.get(vid)
            if not item:
                continue
            item["state"] = "downloading"
        emit_dl(item)
        log("download start", vid)
        try:
            try:
                path, info = run_download(item, cookies=False)
            except (Cancelled, RuntimeError):
                raise
            except Exception as first:
                if not signed_in() or vid in _dl_cancel:
                    raise
                log("anonymous download failed, retrying signed in:", first)
                path, info = run_download(item, cookies=True)
        except Exception as exc:
            cancelled = vid in _dl_cancel or isinstance(exc, Cancelled) or "Cancelled" in repr(exc)
            with _dl_cv:
                _dl_cancel.discard(vid)
                if cancelled:
                    _dl_items.pop(vid, None)
            if cancelled:
                remove_partials(vid)
                log("download cancelled", vid)
                continue  # dl_delete already told the app
            item.update(state="failed", error=short_error(exc))
            log("download failed", vid, repr(exc)[:300])
            emit_dl(item)
            continue
        with _dl_cv:
            cancelled = vid in _dl_cancel
            _dl_cancel.discard(vid)
            _dl_items.pop(vid, None)
        if cancelled:  # deleted while ffmpeg was joining the parts
            for p in (path,):
                try:
                    os.remove(p)
                except OSError:
                    pass
            remove_partials(vid)
            continue
        size = os.path.getsize(path)
        item.update(state="done", pct=100, size=size, path=path,
                    title=item["title"] or info.get("title") or "",
                    channel=item["channel"] or info.get("channel") or info.get("uploader") or "",
                    duration=item["duration"] or int(info.get("duration") or 0))
        index_set(vid, {k: item[k] for k in ("title", "channel", "duration", "height", "added")}
                  | {"state": "done"})
        remove_partials(vid)  # leftovers, and the .partial folder once empty
        keep_thumb(vid)
        log("download done", vid, path, "%d MB" % (size >> 20))
        emit_dl(item)


threading.Thread(target=download_worker, daemon=True).start()


def cmd_downloads(req):
    index = load_index()
    files = downloaded_files()
    with _dl_cv:
        active = [dict(_dl_items[v]) for v in list(_dl_items)]
    active_ids = {a["id"] for a in active}
    items = []
    for vid, path in files.items():
        if vid in active_ids:
            continue
        meta = index.get(vid) or {}
        try:
            st = os.stat(path)
        except OSError:
            continue
        items.append({
            "id": vid,
            "title": meta.get("title") or FILE_RE.sub("", os.path.basename(path)).strip(),
            "channel": meta.get("channel") or "",
            "duration": meta.get("duration") or 0,
            "height": meta.get("height") or 0,
            "state": "done",
            "path": path,
            "size": st.st_size,
            "added": meta.get("added") or st.st_mtime,
        })
    stale = False
    for vid, meta in index.items():
        if vid in active_ids or vid in files:
            continue
        if meta.get("state") == "partial":
            # The app quit mid-download: D picks it up where it stopped.
            items.append(dict(meta, id=vid, state="stopped", pct=0, size=0))
        else:
            stale = True  # deleted outside the app
    if stale:
        with _index_lock:
            index = load_index()
            for vid in [v for v, m in index.items() if m.get("state") == "done" and v not in files]:
                index.pop(vid)
            save_index(index)
    items.sort(key=lambda it: -(it.get("added") or 0))
    return {"items": active + items, "folder": DOWNLOADS}


def cmd_dl_delete(req):
    vid = check_vid(req)
    with _dl_cv:
        item = _dl_items.get(vid)
        if item and item["state"] in ("downloading", "saving"):
            _dl_cancel.add(vid)  # the worker stops and cleans up
        else:
            _dl_items.pop(vid, None)
            if vid in _dl_queue:
                _dl_queue.remove(vid)
    path = downloaded_files().get(vid)
    if path:
        os.remove(path)
    remove_partials(vid)
    index_set(vid, None)
    try:
        os.remove(os.path.join(KEPT_THUMBS, vid + ".jpg"))
    except OSError:
        pass
    log("download deleted", vid)
    return {"deleted": vid}


# ---- account ---------------------------------------------------------------

def find_key(obj, key):
    if isinstance(obj, dict):
        if key in obj:
            return obj[key]
        for v in obj.values():
            r = find_key(v, key)
            if r is not None:
                return r
    elif isinstance(obj, list):
        for v in obj:
            r = find_key(v, key)
            if r is not None:
                return r
    return None


def text_of(node):
    if not isinstance(node, dict):
        return ""
    if "simpleText" in node:
        return node["simpleText"]
    return "".join(r.get("text", "") for r in node.get("runs") or [])


def account_header():
    """YouTube's account menu header for the saved cookies ({} when they do
    not sign anyone in)."""
    with ydl() as y:
        ie = y.get_info_extractor("YoutubeTab")
        ytcfg = ie._download_ytcfg("web", None) or {}
        data = ie._extract_response(
            item_id="account", query={}, ep="account/account_menu", ytcfg=ytcfg,
            headers=ie.generate_api_headers(ytcfg=ytcfg), fatal=False)
    return find_key(data, "activeAccountHeaderRenderer") or {}


_sign_in_check = (None, True)  # (cookie file mtime, works)


def sign_in_works():
    """Whether YouTube still accepts the saved cookies; asked once per cookie
    file. A network error counts as yes: no claim of expiry on a bad link."""
    global _sign_in_check
    try:
        mtime = os.path.getmtime(COOKIES)
    except OSError:
        return False
    if _sign_in_check[0] == mtime:
        return _sign_in_check[1]
    try:
        works = bool(text_of(account_header().get("accountName")))
    except Exception as exc:
        log("sign-in check", exc)
        return True
    # yt-dlp writes the cookie file back after a request: key on the new mtime.
    try:
        mtime = os.path.getmtime(COOKIES)
    except OSError:
        pass
    _sign_in_check = (mtime, works)
    return works


def cmd_account(req):
    out = {"signed_in": signed_in(), "engine": YTDLP_VERSION}
    if not out["signed_in"]:
        return out
    try:
        head = account_header()
        out["name"] = text_of(head.get("accountName"))
        out["handle"] = text_of(head.get("channelHandle"))
        thumbs = (head.get("accountPhoto") or {}).get("thumbnails") or []
        if thumbs:
            url = thumbs[0]["url"]
            if url.startswith("//"):
                url = "https:" + url
            url = re.sub(r"=s\d+", "=s88", url)
            os.makedirs(THUMBS, exist_ok=True)
            path = os.path.join(THUMBS, "avatar.jpg")
            with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"}), timeout=15) as r:
                data = r.read()
            with open(path, "wb") as f:
                f.write(data)
            out["avatar"] = path
        if not out["name"] or _cookies_rejected:
            out["expired"] = True  # cookies there, but YouTube no longer accepts them
    except Exception as exc:
        log("account", exc)
        out["error"] = str(exc)[:200]
    return out


def cmd_signout(req):
    try:
        os.remove(COOKIES)
    except FileNotFoundError:
        pass
    return {"signed_in": False}


# ---- sign-in page ------------------------------------------------------------

# The sign-in page is also the tutorial: people read it on the computer they
# copy the cookies from. The visitor's own browser's steps open by default
# ({open_safari} etc., from the User-Agent; no JavaScript).
SIGNIN_PAGE = """<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ZeroTube sign-in</title><style>
body{font:16px/1.45 system-ui,sans-serif;background:#0f0f0f;color:#f1f1f1;margin:0;padding:20px;max-width:640px}
h1{font-size:22px;margin:0 0 6px}h2{font-size:17px;margin:26px 0 8px}b{color:#fff}
p,li{color:#c8c8c8}ol,ul{padding-left:22px}li{margin:5px 0}
.lead{color:#aaa;margin-top:0}.step{color:#ff4e45;margin-right:6px}
details{background:#181818;border:1px solid #2a2a2a;border-radius:10px;margin:8px 0;padding:4px 14px}
summary{cursor:pointer;font-weight:600;padding:8px 0;color:#f1f1f1}
kbd{background:#272727;border-radius:4px;padding:0 5px;font:13px ui-monospace,monospace;color:#f1f1f1}
textarea{width:100%;height:120px;box-sizing:border-box;background:#121212;color:#f1f1f1;border:1px solid #303030;border-radius:8px;font:12px ui-monospace,monospace;padding:8px}
button{background:#f1f1f1;color:#0f0f0f;border:0;border-radius:18px;padding:10px 20px;font-weight:600;margin-top:10px;font-size:15px}
.ok,.err{border-radius:10px;padding:10px 14px;font-weight:600}.ok{background:#0d2a17;color:#57d68d}.err{background:#2d1111;color:#ff7b72}
.note{color:#8a8a8a;font-size:14px}a{color:#3ea6ff}</style></head><body>
<h1>Sign in ZeroTube</h1>
<p class="lead">ZeroTube borrows the YouTube sign-in from a browser on this computer. Do it in a
<b>private window</b> and close that window afterwards: then nothing else uses the session, YouTube
never rotates it, and the sign-in keeps working for months.</p>
{note}
<h2><span class="step">1</span>Sign in, in a private window</h2>
<p>Keep this page open. Open a <b>private window</b>, go to <b>youtube.com</b> and sign in:</p>
<ul><li>Safari: <kbd>&#8679;&#8984;N</kbd></li>
<li>Chrome, Edge, Brave: <kbd>&#8679;&#8984;N</kbd> or <kbd>Ctrl+Shift+N</kbd></li>
<li>Firefox: <kbd>&#8679;&#8984;P</kbd> or <kbd>Ctrl+Shift+P</kbd></li></ul>

<h2><span class="step">2</span>Copy its cookies</h2>
<details{open_safari}><summary>Safari (Mac)</summary><ol>
<li>Once: <b>Safari &rsaquo; Settings &rsaquo; Advanced</b>, tick <b>Show features for web developers</b>.</li>
<li>In the private window: <b>Develop &rsaquo; Show Web Inspector</b> (<kbd>&#8997;&#8984;I</kbd>), then the <b>Network</b> tab.</li>
<li>Reload the page (<kbd>&#8984;R</kbd>).</li>
<li>Find the row whose <b>Type</b> is <b>document</b> and <b>Domain</b> is <b>www.youtube.com</b>
(on a video page it is called <b>watch</b>). Not the .css, .js, watchtime or videoplayback rows.</li>
<li>Right-click it &rsaquo; <b>Copy as cURL</b>.</li></ol>
<p class="note">Safari shows no Cookie line under Headers. The row's <b>Cookies</b> tab works too:
click a row in it, <kbd>&#8984;A</kbd>, <kbd>&#8984;C</kbd>.</p></details>
<details{open_chrome}><summary>Chrome, Edge, Brave</summary><ol>
<li>Install the <b>Get cookies.txt LOCALLY</b> extension. On the extensions page, open its
<b>Details</b> and turn on <b>Allow in Incognito</b> (Edge: <b>Allow in InPrivate</b>).</li>
<li>In the private window, click the extension &rsaquo; <b>Export</b>. It saves a .txt file.</li></ol>
<p class="note">No extension: <kbd>F12</kbd> &rsaquo; <b>Network</b>, reload, right-click the first
<b>www.youtube.com</b> row of type <b>document</b> &rsaquo; <b>Copy &rsaquo; Copy as cURL (bash)</b>.</p></details>
<details{open_firefox}><summary>Firefox</summary><ol>
<li>In the private window: <kbd>F12</kbd> (<kbd>&#8997;&#8984;I</kbd> on a Mac) &rsaquo; <b>Network</b>, and reload.</li>
<li>Right-click the first <b>www.youtube.com</b> row of type <b>html</b> &rsaquo;
<b>Copy Value &rsaquo; Copy as cURL</b>.</li></ol></details>

<h2><span class="step">3</span>Send them to the device</h2>
<form method="post" enctype="multipart/form-data">
<textarea name="text" placeholder="Paste here: the cURL command, the cookies, or a cookies.txt file's text"></textarea><br>
<p class="note">or choose the cookies.txt file: <input type="file" name="file" accept=".txt,text/plain"></p>
<button>Send to device</button></form>

<h2><span class="step">4</span>Close the private window</h2>
<p><b>Close</b> it (<kbd>&#8984;W</kbd> / <kbd>Ctrl+W</kbd>), but <b>don't sign out</b> in it: signing out
ends the session for ZeroTube too. If ZeroTube ever says <i>Sign-in expired</i>, do these steps again.</p>

<p class="note">Treat cookies like a password. They go only from this computer to your CardputerZero,
which keeps just the YouTube and Google ones; <b>Sign out</b> on its Account tab deletes them. This page
closes after one successful upload. More help:
<a href="https://github.com/shrimpapplepro/zerotube/blob/main/docs/sign-in.md">the sign-in guide</a>.</p>
</body></html>"""


def parse_multipart(body, ctype):
    m = re.search(r'boundary="?([^";]+)"?', ctype or "")
    if not m:
        return {}
    boundary = ("--" + m.group(1)).encode()
    fields = {}
    for part in body.split(boundary):
        head, _, data = part.partition(b"\r\n\r\n")
        nm = re.search(rb'name="([^"]+)"', head)
        if not nm:
            continue
        fields[nm.group(1).decode()] = data.rstrip(b"\r\n-")
    return fields


def header_to_netscape(text):
    """A request's Cookie header ("Cookie: a=1; b=2", or just "a=1; b=2", as
    Safari's Web Inspector shows it) as Netscape lines for .youtube.com. A
    header carries no expiry: give them a year; YouTube decides anyway."""
    text = text.strip()
    if text.lower().startswith("cookie:"):
        text = text[7:]
    expiry = str(int(time.time()) + 365 * 86400)
    lines = []
    for part in text.replace("\n", ";").split(";"):
        name, eq, value = part.strip().partition("=")
        if not eq or not name or any(c in name for c in " \t,"):
            continue
        prefix = "#HttpOnly_" if name in ("SID", "HSID", "SSID", "__Secure-1PSID", "__Secure-3PSID") else ""
        lines.append("\t".join([prefix + ".youtube.com", "TRUE", "/", "TRUE", expiry, name, value.strip()]))
    return "\n".join(lines)


def table_to_netscape(text):
    """Rows copied from a browser's cookie table (Safari Web Inspector's
    Cookies / Storage tabs): name, value, then optionally domain and path,
    tab-separated. A header row ("Name  Value ...") is skipped."""
    expiry = str(int(time.time()) + 365 * 86400)
    lines = []
    for row in text.splitlines():
        f = [c.strip() for c in row.split("\t")]
        if len(f) < 2 or not f[0] or " " in f[0] or f[0].lower() == "name":
            continue
        domain = f[2] if len(f) > 2 and "." in f[2] and " " not in f[2] else ".youtube.com"
        if not domain.startswith("."):
            domain = "." + domain
        path = f[3] if len(f) > 3 and f[3].startswith("/") else "/"
        lines.append("\t".join([domain, "TRUE", path, "TRUE", expiry, f[0], f[1]]))
    return "\n".join(lines)


def is_netscape(text):
    return any(len(l.split("\t")) == 7 for l in text.splitlines() if l and not l.startswith("# "))


def clean_cookies(text):
    """Keeps only the YouTube/Google lines of a Netscape cookie file. Also
    takes, converted: a Cookie header ("Cookie: a=1; b=2"), a copied curl
    command (its -H 'Cookie: ...' or -b '...'), or cookie-table rows."""
    text = text.strip()
    if text.startswith("curl ") or "\ncurl " in text:
        m = (re.search(r"""-H\s+(['"])[Cc]ookie:\s*(.*?)\1""", text, re.S)
             or re.search(r"""(?:-b|--cookie)\s+(['"])(.*?)\1""", text, re.S))
        text = header_to_netscape(m.group(2)) if m else ""
    elif "\t" in text and not is_netscape(text):
        text = table_to_netscape(text)
    elif "\t" not in text and "=" in text:
        text = header_to_netscape(text)
    lines = ["# Netscape HTTP Cookie File"]
    for line in text.splitlines():
        line = line.strip("\r")
        if line.startswith("#HttpOnly_"):
            probe = line[len("#HttpOnly_"):]
        elif line.startswith("#") or not line.strip():
            continue
        else:
            probe = line
        f = probe.split("\t")
        if len(f) != 7:
            continue
        if f[0].lstrip(".").endswith(("youtube.com", "google.com")):
            lines.append(line)
    return "\n".join(lines) + "\n"


_signin_lock = threading.Lock()
_signin_server = None


class SigninHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def page(self, note, status=200):
        # Open the steps for the visitor's browser (Edge and Brave say Chrome;
        # Chrome says Safari too).
        ua = self.headers.get("User-Agent") or ""
        browser = ("firefox" if "Firefox/" in ua else
                   "chrome" if ("Chrome/" in ua or "Edg/" in ua or "CriOS/" in ua) else
                   "safari" if "Safari/" in ua else "")
        body = SIGNIN_PAGE.replace("{note}", note)
        for name in ("safari", "chrome", "firefox"):
            body = body.replace("{open_%s}" % name, " open" if name == browser else "")
        body = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        log("signin page: GET from", self.client_address[0])
        self.page("")

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        log("signin page: POST from", self.client_address[0], "bytes", length)
        if length > 2 * 1024 * 1024:
            self.page('<p class="err">That file is too big for a cookie file.</p>', 413)
            return
        fields = parse_multipart(self.rfile.read(length), self.headers.get("Content-Type"))
        raw = (fields.get("file") or b"").strip() or (fields.get("text") or b"").strip()
        text = clean_cookies(raw.decode("utf-8", "replace"))
        if not re.search(r"youtube\.com\t.*\t(SAPISID|__Secure-3PAPISID)\t", text):
            log("signin page: rejected, no SAPISID (%d cookie lines kept)" % (text.count("\n") - 1))
            self.page('<p class="err">No signed-in YouTube cookies found (SAPISID). '
                      'Export them while signed in to youtube.com.</p>')
            return
        os.makedirs(CONFIG_DIR, exist_ok=True)
        tmp = COOKIES + ".part"
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(text)
        os.replace(tmp, COOKIES)
        global _cookies_rejected
        _cookies_rejected = False
        log("signin page: saved %d cookie lines" % (text.count("\n") - 1))
        self.page('<p class="ok">Signed in. You can close this page.</p>')
        send({"ev": "signed_in"})
        threading.Thread(target=stop_signin, daemon=True).start()


def lan_addresses():
    addrs = []
    try:
        import subprocess
        out = subprocess.run(["hostname", "-I"], capture_output=True, text=True, timeout=3).stdout
        addrs = [a for a in out.split() if ":" not in a]
    except Exception:
        pass
    if not addrs:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect(("192.0.2.1", 9))
            addrs = [s.getsockname()[0]]
            s.close()
        except OSError:
            pass
    # A home LAN address first; Tailscale (100.64/10) as the second choice.
    addrs.sort(key=lambda a: a.startswith("100."))
    return addrs


def cmd_signin_start(req):
    global _signin_server
    with _signin_lock:
        if _signin_server is None:
            srv = ThreadingServer(("0.0.0.0", SIGNIN_PORT), SigninHandler)
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            _signin_server = srv
    addrs = lan_addresses()
    return {"urls": ["http://%s:%d/" % (a, SIGNIN_PORT) for a in addrs]}


def stop_signin(req=None):
    global _signin_server
    log("signin page: stopping (%s)" % ("app asked" if req is not None else "after a good upload"))
    with _signin_lock:
        srv, _signin_server = _signin_server, None
    if srv:
        srv.shutdown()
        srv.server_close()
    return {}


# ---- engine ---------------------------------------------------------------

def cmd_hello(req):
    return {"engine": YTDLP_VERSION, "import_error": IMPORT_ERROR, "signed_in": signed_in()}


HANDLERS = {
    "hello": cmd_hello,
    "search": cmd_search,
    "feed": cmd_feed,
    "thumbs": cmd_thumbs,
    "resolve": cmd_resolve,
    "account": cmd_account,
    "signout": cmd_signout,
    "signin_start": cmd_signin_start,
    "signin_stop": stop_signin,
    "dl_formats": cmd_dl_formats,
    "download": cmd_download,
    "downloads": cmd_downloads,
    "dl_delete": cmd_dl_delete,
}

NEEDS_ENGINE = {"search", "feed", "resolve", "account", "dl_formats", "download"}


def short_error(exc):
    msg = str(exc)
    msg = re.sub(r"^ERROR:\s*", "", msg)
    msg = re.sub(r"\[[\w:]+\]\s*[\w-]{11}:\s*", "", msg)
    msg = msg.split("\n")[0]
    if "Sign in to confirm" in msg:
        return "YouTube wants a sign-in for this video"
    if "Private video" in msg:
        return "This video is private"
    if "members" in msg.lower():
        return "Members-only video"
    if re.search(r"Errno|timed out|getaddrinfo|Unable to download|Connection (refused|reset)|"
                 r"Network is unreachable|Temporary failure|urlopen error|RemoteDisconnected", msg):
        return "No connection to YouTube (check Wi-Fi)"
    return msg[:160]


def run(req):
    rid = req.get("id")
    cmd = req.get("cmd")
    handler = HANDLERS.get(cmd)
    try:
        if handler is None:
            raise ValueError("unknown command %r" % cmd)
        if cmd in NEEDS_ENGINE and yt_dlp is None:
            raise RuntimeError("YouTube engine not installed")
        result = handler(req) or {}
        result.update({"id": rid, "ok": True})
        send(result)
    except Exception as exc:
        log(cmd, "failed:", repr(exc)[:300])
        send({"id": rid, "ok": False, "error": short_error(exc)})


def main():
    send({"ev": "ready", "engine": YTDLP_VERSION, "import_error": IMPORT_ERROR, "signed_in": signed_in()})
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except ValueError:
            continue
        threading.Thread(target=run, args=(req,), daemon=True).start()


if __name__ == "__main__":
    main()
