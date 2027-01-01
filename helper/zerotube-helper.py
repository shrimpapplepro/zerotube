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

import contextlib
import functools
import http.client
import http.server
import json
import math
import os
import re
import secrets
import select
import shutil
import socket
import socketserver
import ssl
import sys
import tempfile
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
    line = json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n"
    # A title can hold half an emoji (a lone surrogate), which UTF-8 has no form
    # for: show "?" there rather than lose the whole list.
    data = line.encode("utf-8", "replace")
    with _out_lock:
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()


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


SIGNED_IN = re.compile(r"youtube\.com\t.*\t(SAPISID|__Secure-3PAPISID)\t")
_cookie_lock = threading.Lock()
_cookie_gen = 0  # counts sign-ins and sign-outs


def read_text(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def signed_in():
    return bool(SIGNED_IN.search(read_text(COOKIES)))


# yt-dlp writes its cookie file back when it closes, in place: empty first, then
# line by line. With several requests running, one could read the file half
# written (and then save that: signed out for good), bring a just deleted
# sign-in back, or put old cookies over new ones. So every request works on its
# own copy in RAM, and what YouTube changed in it is merged into the real file
# in one step.

def lend_cookies():
    """(path of a private copy or None, its text, the sign-in it belongs to)"""
    with _cookie_lock:
        text = read_text(COOKIES)
        gen = _cookie_gen
    if not SIGNED_IN.search(text):
        return None, "", gen
    folder = os.path.join(RUNTIME, APP)
    os.makedirs(folder, exist_ok=True)
    fd, path = tempfile.mkstemp(prefix="cookies-", dir=folder)  # mode 0600
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
    return path, text, gen


def cookie_lines(text):
    out = {}
    for line in text.splitlines():
        f = line.split("\t")
        if len(f) == 7:
            out[(f[0], f[2], f[5])] = line  # domain, path, name
    return out


def return_cookies(path, lent, gen):
    text = read_text(path)
    try:
        os.remove(path)
    except OSError:
        pass
    before, after = cookie_lines(lent), cookie_lines(text)
    with _cookie_lock:
        if gen != _cookie_gen:
            return  # signed out, or in again, while the request ran
        now = cookie_lines(read_text(COOKIES))
        new = {k: v for k, v in now.items() if k in after or k not in before}
        new.update({k: v for k, v in after.items() if before.get(k) != v})
        if new == now:
            return
        body = "# Netscape HTTP Cookie File\n" + "\n".join(new.values()) + "\n"
        if SIGNED_IN.search(body):  # never trade a sign-in for none
            save_cookies(body)


def save_cookies(text):
    os.makedirs(CONFIG_DIR, exist_ok=True)
    tmp = COOKIES + ".part"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, COOKIES)


def clear_lent_cookies():
    """Copies a helper that was killed left behind."""
    folder = os.path.join(RUNTIME, APP)
    try:
        for name in os.listdir(folder):
            if name.startswith("cookies-"):
                os.remove(os.path.join(folder, name))
    except OSError:
        pass


# Set when YouTube says the saved cookies are no longer valid (it rotates a
# session's cookies while a browser keeps using it, which kills an exported
# copy). Cleared when new cookies arrive.
_cookies_rejected = False


def is_rejection(text):
    return "no longer valid" in text or "Login details are needed" in text or "Sign in to confirm" in text


class Quiet:
    def __init__(self, gen):
        self.gen = gen

    def debug(self, msg):
        pass

    def info(self, msg):
        pass

    def warning(self, msg):
        global _cookies_rejected
        if "cookies are no longer valid" in msg and self.gen == _cookie_gen:
            _cookies_rejected = True
        log("warn:", msg[:300])

    def error(self, msg):
        log("error:", msg[:300])


@contextlib.contextmanager
def ydl(cookies=True, **extra):
    jar, lent, gen = lend_cookies() if cookies else (None, "", _cookie_gen)
    opts = {
        "quiet": True,
        "no_warnings": False,
        "logger": Quiet(gen),
        "skip_download": True,
        "noplaylist": True,
        "socket_timeout": 20,
        "extractor_retries": 1,
    }
    if jar:
        opts["cookiefile"] = jar
    opts.update(extra)
    try:
        with yt_dlp.YoutubeDL(opts) as y:
            yield y
    finally:
        if jar:
            return_cookies(jar, lent, gen)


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
            send({"ev": "thumb_failed", "vid": vid})  # so the app can ask again later
            return
    send({"ev": "thumb", "vid": vid, "path": path})


def cmd_thumbs(req):
    os.makedirs(THUMBS, exist_ok=True)
    for vid in dict.fromkeys(req.get("ids") or []):
        if isinstance(vid, str) and re.fullmatch(r"[\w-]{11}", vid):
            threading.Thread(target=fetch_thumb, args=(vid, thumb_url(vid)), daemon=True).start()
    return {}


# ---- playback proxy --------------------------------------------------------

IDLE = 30     # s; a connection older than this may be gone (YouTube closes idle ones)
SILENCE = 10  # s without a single byte: it is gone, open another


class Stream:
    """One file of the video being watched: the picture, or the sound."""

    def __init__(self, vid, fmt):
        self.vid = vid
        self.format_id = fmt.get("format_id")
        self.size = fmt.get("filesize") or 0
        self.renewed = None
        self.take(fmt)

    def take(self, fmt):
        self.origin = self.url = fmt["url"]
        self.headers = dict(fmt.get("http_headers") or {})
        self.opens = time.monotonic() + wait_for(fmt)


def wait_for(fmt):
    """Seconds until YouTube honours this link. When a video would start with an
    ad, that is as long as the ad runs (or until it could be skipped), and 403
    before that. yt-dlp works it out and waits in its own downloads."""
    return min(90, max(0, (fmt.get("available_at") or 0) - time.time()))


_streams = {}
_streams_lock = threading.Lock()
_renew_lock = threading.Lock()


class PlayerGone(Exception):
    """FFmpeg closed its side: a seek, the end, or its own time-out."""


class Refused(IOError):
    """YouTube answers, but does not give the file."""

    def __init__(self, status, body):
        super().__init__("upstream %d %r" % (status, body[:80]))
        self.status = status


@functools.cache
def tls():
    """One for every connection: loading the CA certificates anew takes the CM0
    90 ms each time, and every seek opens two."""
    ctx = ssl.create_default_context()
    ctx.set_alpn_protocols(["http/1.1"])
    return ctx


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
    try:
        if conn is not None and time.monotonic() - conn._zt_asked > IDLE:
            conn.close()
            conn = None
        for _ in range(redirects):
            u = urllib.parse.urlsplit(url)
            if conn is None or conn._zt_host != u.netloc:
                if conn is not None:
                    conn.close()
                conn = http.client.HTTPSConnection(u.netloc, timeout=SILENCE, context=tls())
                conn._zt_host = u.netloc
            path = u.path + ("?" + u.query if u.query else "")
            hdrs = dict(stream.headers)
            hdrs["Range"] = "bytes=%d-%d" % (start, end)
            hdrs["Accept-Encoding"] = "identity"
            conn._zt_asked = time.monotonic()
            conn.request("GET", path, headers=hdrs)
            resp = conn.getresponse()
            if resp.status in (301, 302, 303, 307, 308):
                url = urllib.parse.urljoin(url, resp.getheader("Location"))
                resp.read()
                continue
            # 200 is the whole file: only right from the start of it.
            if resp.status != 206 and not (resp.status == 200 and start == 0):
                raise Refused(resp.status, resp.read(200))
            stream.url = url  # the next piece goes straight where this one was sent
            return resp, conn
        raise IOError("too many redirects")
    except Exception:
        if conn is not None:
            conn.close()
        stream.url = stream.origin
        raise


def renew(stream, refused):
    """A new link for the same file, when YouTube turns the old one away: links
    last about six hours and only work from the network they were made for (so
    not after a move from home Wi-Fi to a phone's hotspot), and now and then a
    new one is refused too. False when that is not going to help."""
    with _renew_lock:
        if stream.origin != refused:
            return True  # the other stream's thread just did it for both
        if stream.renewed is not None and time.monotonic() - stream.renewed < 60:
            return False
        log("stream link refused, asking for a new one:", stream.vid)
        fresh = {f.get("format_id"): f for f in playable(extract(stream.vid))}
        with _streams_lock:
            both = [st for st in _streams.values() if st.vid == stream.vid]
        for st in both + [stream]:
            st.renewed = time.monotonic()
            fmt = fresh.get(st.format_id)
            if fmt and (fmt.get("filesize") or st.size) == st.size:
                st.take(fmt)
        return stream.origin != refused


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
        self.answered = False

        def answer():
            self.answered = True
            self.send_response(206 if partial else 200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(end - start + 1))
            if partial:
                self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
            self.end_headers()

        try:
            if head:
                answer()
            else:
                self.copy(stream, start, end, answer)
        except PlayerGone:
            self.close_connection = True
        except Exception as exc:
            log("proxy", str(exc) or repr(exc))
            # Close, always: an answer that stays open but silent leaves FFmpeg
            # waiting out its 30 s time-out instead of asking again.
            self.close_connection = True
            if not self.answered:
                self.send_error(502)

    def copy(self, stream, pos, end, answer):
        """Bytes pos..end of the file to the player, piece by piece. Whatever goes
        wrong on YouTube's side (a connection closed during a pause, Wi-Fi that
        drops and comes back) is tried again for as long as the player waits."""
        conn = None
        failed = 0  # tries in a row that brought nothing
        try:
            while pos <= end:
                before, link = pos, stream.origin
                piece_end = min(end, pos + CHUNK - 1)
                while (left := stream.opens - time.monotonic()) > 0:
                    if self.player_left(min(left, 1)):
                        raise PlayerGone()
                try:
                    resp, conn = range_get(stream, pos, piece_end, conn)
                    if not self.answered:
                        answer()  # not before: a video YouTube refuses fails at once
                    while pos <= end:
                        data = resp.read(16 * 1024)[:end - pos + 1]
                        if not data:
                            break
                        t = time.monotonic()
                        self.to_player(data)
                        pos += len(data)
                        if time.monotonic() - t > IDLE:
                            break  # it was paused: do not trust this connection any more
                    if pos == before:
                        raise IOError("no data")
                    if pos <= piece_end:
                        conn.close()
                        conn = None
                    failed = 0
                except PlayerGone:
                    raise
                except Exception as exc:
                    if conn is not None:
                        conn.close()
                        conn = None
                    if isinstance(exc, Refused) and exc.status in (401, 403, 404, 410):
                        if not renew(stream, link):
                            raise
                    failed = 0 if pos > before else failed + 1
                    if failed > 1:  # the first new try is free: mostly it is all that was needed
                        log("proxy: byte %d, try %d: %s" % (pos, failed, str(exc) or repr(exc)))
                    if failed and self.player_left(0 if failed == 1 else 1 if failed < 5 else 2):
                        raise PlayerGone()
        finally:
            if conn is not None:
                conn.close()

    def to_player(self, data):
        try:
            self.wfile.write(data)
        except OSError as exc:
            raise PlayerGone() from exc

    def player_left(self, wait):
        """Waits, but not for a player that has hung up."""
        ready, _, _ = select.select([self.connection], [], [], wait)
        if not ready:
            return False
        try:
            if self.connection.recv(1, socket.MSG_PEEK) == b"":
                return True
        except OSError:
            return True
        time.sleep(wait)
        return False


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


def register(vid, fmt, streams):
    if (fmt.get("protocol") or "").startswith("m3u8"):
        # Live (HLS): short segments, no throttling, and FFmpeg reads the
        # playlist itself. The proxy only helps one long file.
        return fmt["url"]
    token = secrets.token_urlsafe(9)
    streams[token] = Stream(vid, fmt)
    return PROXY_BASE + token


def playable(info):
    return [f for f in info.get("requested_formats") or [info] if f.get("url")]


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


_resolve_seq = 0


def cmd_resolve(req):
    global _resolve_seq
    vid = check_vid(req)
    with _streams_lock:
        _resolve_seq += 1
        seq = _resolve_seq
    info = extract(vid)
    streams = {}
    video = audio = ""
    wait = max((wait_for(f) for f in playable(info)), default=0)
    for f in playable(info):
        if f.get("vcodec") not in (None, "none"):  # with sound in it too, or only the picture
            if not video:
                video = register(vid, f, streams)
        elif f.get("acodec") not in (None, "none") and not audio:
            audio = register(vid, f, streams)
    if not video and not audio:
        raise ValueError("no playable stream")
    with _streams_lock:
        if seq != _resolve_seq:  # a slower, older one must not end the video that is playing
            raise RuntimeError("Another video was opened")
        _streams.clear()  # one video at a time
        _streams.update(streams)
    if not video:
        video, audio = audio, ""
    return {
        "video": video,
        "audio": audio,
        "title": info.get("title") or "",
        "channel": info.get("channel") or info.get("uploader") or "",
        "duration": int(info.get("duration") or 0),
        "live": bool(info.get("is_live")),
        "wait": math.ceil(wait),
    }


# ---- downloads ---------------------------------------------------------------
# Videos kept for watching offline: <Videos>/zerotube/<title> [<id>].mp4, so any
# file manager or player sees them. The panel shows 240p whatever the file, so
# the app steers people to small files; the big ones are for other screens. One
# download runs at a time (the CM0 has one slow Wi-Fi link); progress reaches the
# app as {"ev": "dl", "item": {...}}, at most about once a second. What the files
# themselves do not say (channel, quality, a download a quit cut short) lives in
# DOWNLOAD_INDEX; a file the index does not know still shows, titled from its name.

QUALITIES = (144, 240, 360, 480, 720, 1080, 1440, 2160)
FILE_RE = re.compile(r"\[([\w-]{11})\]\.(mp4|mkv|webm|m4a)$")
_dl_cv = threading.Condition()
_dl_queue = []   # vids waiting their turn
_dl_items = {}   # vid -> item, while queued / downloading / failed
_dl_cancel = []  # items deleted while they were being downloaded
_index_lock = threading.Lock()


def load_index():
    try:
        with open(DOWNLOAD_INDEX, encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_index(index):
    tmp = DOWNLOAD_INDEX + ".tmp"
    try:
        os.makedirs(DATA_DIR, exist_ok=True)
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(index, f)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, DOWNLOAD_INDEX)
    except OSError as exc:  # no space left, say: the videos themselves matter more
        log("download index", exc)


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


def fetched(vid, fs):
    """Bytes of these files that a stopped download left behind."""
    marks = ["[%s].f%s." % (vid, f.get("format_id")) for f in fs]
    size = 0
    try:
        with os.scandir(os.path.join(DOWNLOADS, ".partial")) as entries:
            for e in entries:
                if any(m in e.name for m in marks):
                    size += e.stat().st_size
    except OSError:
        pass
    return size


def quality(f):
    """YouTube's own name for the size, as a number: 1080 for "1080p60". The
    height alone does not tell: a film in cinema shape is 1920x804 and a Short
    1080x1920, and both are 1080p. Videos in 360 degrees say "1080s"."""
    m = re.search(r"\b(\d{3,4})[ps]", f.get("format_note") or "")
    if m:
        return int(m.group(1))
    w, h = f.get("width") or 0, f.get("height") or 0
    return min(w, h) if w and h else h


def direct(fmts):
    """Those that come as one file, not as a playlist of pieces."""
    return [f for f in fmts or []
            if f.get("url") and not (f.get("protocol") or "").startswith(("m3u8", "http_dash"))]


def video_at(fmts, q):
    """The picture to download at this quality, or None. H.264 plays everywhere,
    but YouTube has it up to 1080p only; above that AV1, which is about half the
    size of VP9. HDR only when there is nothing else: most screens show it pale.
    Sizes YouTube made up from a smaller video do not count."""
    def rank(f):
        codec = f.get("vcodec") or ""
        return (codec.startswith("avc1"), f.get("dynamic_range") in (None, "SDR"), codec.startswith("av01"),
                f.get("tbr") or 0)
    return max((f for f in fmts if has(f, "vcodec") and quality(f) == q
                and "upscaled" not in (f.get("format_note") or "")), key=rank, default=None)


def fmt_size(f, duration):
    size = f.get("filesize") or f.get("filesize_approx")
    if not size and f.get("tbr") and duration:
        size = f["tbr"] * 125 * duration  # kbit/s -> bytes
    return int(size or 0)


def amount(size, rounded):
    """Bytes as "648 MB" or "2.8 GB", rounded up or down."""
    if size < 1 << 30:
        return "%d MB" % rounded(size / (1 << 20))
    return "%.1f GB" % (rounded(size * 10 / (1 << 30)) / 10)


def has(f, kind):
    return f.get(kind) not in (None, "none")


def cmd_dl_formats(req):
    vid = check_vid(req)
    info = extract(vid)
    if info.get("is_live") or info.get("live_status") in ("is_live", "is_upcoming", "post_live"):
        raise ValueError("Live streams can't be downloaded")
    dur = info.get("duration") or 0
    fmts = direct(info.get("formats"))
    audio = [f for f in fmts if has(f, "acodec") and not has(f, "vcodec")]
    best_audio = max([f for f in audio if f.get("ext") == "m4a"] or audio,
                     key=lambda f: f.get("abr") or 0, default=None)
    audio_size = fmt_size(best_audio, dur) if best_audio else 0
    options = []
    for q in QUALITIES:
        video = video_at(fmts, q)
        if video:
            size = fmt_size(video, dur) + (0 if has(video, "acodec") else audio_size)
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
    if not cancelled(item):  # the app has already taken it off the list
        send({"ev": "dl", "item": dict(item)})


def cancelled(item):
    return any(c is item for c in list(_dl_cancel))


def cmd_download(req):
    vid = check_vid(req)
    with _dl_cv:
        cur = _dl_items.get(vid)
        if cur and cur["state"] in ("queued", "downloading", "saving") and not cancelled(cur):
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
        if cancelled(item):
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
        back = item.pop("offline", False)
        if back or (pct != item["pct"] and now - state["last"] >= 1):
            state["last"] = now
            item.update(pct=pct, size=total, done=done)
            emit_dl(item)

    def postprocess(d):
        if d.get("status") == "started" and item["state"] != "saving":
            item["state"] = "saving"
            emit_dl(item)

    def choose(ctx):
        """The quality that was asked for, by YouTube's name for it, which yt-dlp's
        own rules can't express; if it is gone, the nearest smaller one (`sort`)."""
        video = video_at(direct(ctx["formats"]), height) if height else None
        rule = "bv*+ba/b"
        if video:
            rule = "{0}+ba[ext=m4a]/{0}+ba/{0}/".format(video["format_id"]) + rule
        return y.build_format_selector(rule)(ctx)

    def before_retry(n):
        """A big file takes long enough to lose the Wi-Fi once or twice on the way:
        give it time to come back, and say so, instead of ten tries in a second."""
        if not item.get("offline"):
            item["offline"] = True
            emit_dl(item)
        end = time.monotonic() + min(20, 2 ** n)
        while time.monotonic() < end:
            if cancelled(item):
                raise Cancelled()
            time.sleep(0.5)

    if shutil.which("ffmpeg"):
        fmt = choose
    else:
        fmt = "b"  # no way to join separate video and audio: one file that has both
    sort = ["res:%d" % height, "vcodec:h264", "acodec:aac"] if height else ["vcodec:h264", "acodec:aac"]
    runtimes = {"deno": {"path": None}, "quickjs": {"path": None}} if cookies else {}
    with ydl(cookies=cookies, js_runtimes=runtimes, format=fmt, format_sort=sort,
             merge_output_format="mp4", skip_download=False, continuedl=True, noprogress=True,
             paths={"home": DOWNLOADS, "temp": os.path.join(DOWNLOADS, ".partial")},
             outtmpl={"default": "%(title).90B [%(id)s].%(ext)s"},
             http_chunk_size=10 << 20,  # ranged GETs dodge googlevideo's throttling (yt-dlp's own size for YouTube)
             # yt-dlp moves the index to the front of the joined file, for web
             # servers: that writes it all a second time.
             postprocessor_args={"merger+ffmpeg_o": ["-movflags", "-faststart"]},
             retries=40, fragment_retries=10,
             retry_sleep_functions={"http": before_retry},
             progress_hooks=[progress], postprocessor_hooks=[postprocess]) as y:
        # Pick the formats first: their sizes are the progress total and the
        # free-space check (a hook only sees the one file it is fetching).
        info = y.extract_info("https://www.youtube.com/watch?v=" + vid, download=False)
        fs = info.get("requested_formats") or [info]
        state["planned"] = sum(fmt_size(f, info.get("duration") or 0) for f in fs) or 1
        # ffmpeg joins picture and sound into a new file before the two are
        # deleted, which takes the space twice for a moment.
        need = state["planned"] * (2 if len(fs) > 1 else 1) - fetched(vid, fs) + (64 << 20)
        free = shutil.disk_usage(DOWNLOADS).free
        if need > free:
            # Short: it has to fit in one row of the list.
            raise RuntimeError("Needs %s free space, has %s" % (amount(need, math.ceil), amount(free, math.floor)))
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
            shutil.copyfile(cached, kept + ".part")
        else:
            req = urllib.request.Request(thumb_url(vid), headers={"User-Agent": "Mozilla/5.0"})
            with urllib.request.urlopen(req, timeout=15) as r:
                data = r.read()
            with open(kept + ".part", "wb") as f:
                f.write(data)
        os.replace(kept + ".part", kept)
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
            download_one(vid, item)
        except Exception as exc:
            with _dl_cv:
                stopped = cancelled(item)
                if stopped and _dl_items.get(vid) is item:
                    _dl_items.pop(vid)
            if stopped:
                remove_partials(vid)
                log("download cancelled", vid)
            else:
                item.pop("offline", None)
                item.update(state="failed", error=short_error(exc))
                log("download failed", vid, repr(exc)[:300])
                emit_dl(item)
        with _dl_cv:
            _dl_cancel[:] = [c for c in _dl_cancel if c is not item]


def download_one(vid, item):
    try:
        path, info = run_download(item, cookies=False)
    except (Cancelled, RuntimeError):
        raise
    except Exception as first:
        if not signed_in() or cancelled(item):
            raise
        log("anonymous download failed, retrying signed in:", first)
        path, info = run_download(item, cookies=True)
    with _dl_cv:
        if cancelled(item):  # deleted while ffmpeg was joining the parts
            os.remove(path)
            raise Cancelled()
        _dl_items.pop(vid, None)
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
            files = downloaded_files()  # again: one may have finished just now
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
            _dl_cancel.append(item)  # the worker stops and cleans up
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


_sign_in_ok = (None, 0.0)  # (which sign-in, when it was last seen to work)


def sign_in_works():
    """Whether YouTube still accepts the saved cookies; a yes holds for ten
    minutes. A network error counts as yes: no claim of expiry on a bad link."""
    global _sign_in_ok
    gen = _cookie_gen
    if _sign_in_ok[0] == gen and time.monotonic() - _sign_in_ok[1] < 600:
        return True
    try:
        works = bool(text_of(account_header().get("accountName")))
    except Exception as exc:
        log("sign-in check", exc)
        return True
    if works:
        _sign_in_ok = (gen, time.monotonic())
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
            with open(path + ".part", "wb") as f:
                f.write(data)
            os.replace(path + ".part", path)
            out["avatar"] = path
        if not out["name"] or _cookies_rejected:
            out["expired"] = True  # cookies there, but YouTube no longer accepts them
    except Exception as exc:
        log("account", exc)
        out["error"] = short_error(exc)
    return out


def cmd_signout(req):
    global _cookie_gen
    with _cookie_lock:
        _cookie_gen += 1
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
        if not 0 <= length <= 2 * 1024 * 1024:
            self.page('<p class="err">That file is too big for a cookie file.</p>', 413)
            return
        fields = parse_multipart(self.rfile.read(length), self.headers.get("Content-Type"))
        raw = (fields.get("file") or b"").strip() or (fields.get("text") or b"").strip()
        text = clean_cookies(raw.decode("utf-8", "replace"))
        if not SIGNED_IN.search(text):
            log("signin page: rejected, no SAPISID (%d cookie lines kept)" % (text.count("\n") - 1))
            self.page('<p class="err">No signed-in YouTube cookies found (SAPISID). '
                      'Export them while signed in to youtube.com.</p>')
            return
        global _cookies_rejected, _cookie_gen
        with _cookie_lock:
            save_cookies(text)
            _cookie_gen += 1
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
    addrs = lan_addresses()
    if not addrs:
        raise RuntimeError("No network: connect to Wi-Fi first")
    with _signin_lock:
        if _signin_server is None:
            try:
                srv = ThreadingServer(("0.0.0.0", SIGNIN_PORT), SigninHandler)
            except OSError as exc:
                log("signin page:", exc)
                raise RuntimeError("Port %d is taken by another program" % SIGNIN_PORT)
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            _signin_server = srv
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
    clear_lent_cookies()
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
    clear_lent_cookies()


if __name__ == "__main__":
    main()
