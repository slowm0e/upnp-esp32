"""A stand-in for the /rest/stream of a Subsonic server, in the style of gonic or of Navidrome.

Both convert a file or send it as it is, and a renderer has to cope with either:

- a stream that is being converted is chunked, has no length and no ranges, and starts at timeOffset
- a plain file has a length and ranges, and timeOffset is ignored
- errors come as 200 with an XML body

They differ in when they convert, and gonic has two habits of its own. All of this follows
ServeStream in gonic's handlers_raw.go and its transcoder_caching.go (63b9ac1, 2026-12-26), and
ResolveRequest in Navidrome's core/stream (2026-12-29):

- gonic sends every file at or below maxBitRate as it is, whatever its format: ask for MP3, get AAC
- gonic converts a track once at a time: a second request for it waits until the first is done,
  unless it has a timeOffset. A finished conversion is kept and then behaves like a plain file

The music is a rising tone, 300 Hz + 20 Hz per second, so a recording shows which second of the
track is playing.
"""
import re
import subprocess
import tempfile
import threading
import time
import urllib.parse
from functools import lru_cache
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BASE, SLOPE = 300.0, 20.0
CODECS = {"mp3": ["-f", "mp3"], "aac": ["-c:a", "aac", "-f", "adts"], "ogg": ["-c:a", "libopus", "-ar", "48000", "-f", "ogg"],
          "flac": ["-c:a", "flac", "-sample_fmt", "s16", "-f", "flac"], "flac24": ["-c:a", "flac", "-sample_fmt", "s32", "-f", "flac"],
          # MP3 with a variable bitrate: with a complete Xing header, and without any header
          "xing": ["-q:a", "5", "-f", "mp3"], "vbr": ["-q:a", "5", "-write_xing", "0", "-f", "mp3"]}


@lru_cache(maxsize=None)
def audio(seconds, offset=0, bitrate=192, rate=44100, side="both", art=0, codec="mp3", uneven=False):
    f = f"sin(2*PI*({BASE}*(t+{offset})+{SLOPE / 2}*(t+{offset})*(t+{offset})))*0.5"
    if uneven:      # noise on top in the second half, which takes FLAC many times the space
        f += f"+0.05*gt(t+{offset}\\,{seconds // 2})*(random(0)-0.5)"
    exprs = {"both": f"{f}|{f}", "left": f"{f}|0", "mono": f}[side]
    out = tempfile.NamedTemporaryFile(suffix=".mp3")
    data = subprocess.run(
        ["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"aevalsrc={exprs}:s={rate}:d={seconds - offset}",
         *([] if codec in ("xing", "vbr") else ["-b:a", f"{bitrate}k"]), *CODECS[codec], "-y" if codec == "xing" else "-v",
         out.name if codec == "xing" else "error", *([] if codec == "xing" else ["-"])], capture_output=True, check=True).stdout
    if codec == "xing":     # ffmpeg can only complete the header in a real file
        data = open(out.name, "rb").read()
    if codec.startswith("flac"):
        return flac_file(data, rate, art)
    if art:     # an ID3 tag with a big cover, full of bytes that look like MP3 frames
        size = art
        tag = b"ID3\x03\x00\x00" + bytes([size >> 21 & 127, size >> 14 & 127, size >> 7 & 127, size & 127])
        data = tag + (b"\xff\xfb\x90\x64" * (size // 4 + 1))[:size] + data
    return data


def flac_frames(data, start):
    """(position, sample number) of every frame, for ffmpeg's files with frames of one size."""
    block = data[10] << 8 | data[11]

    def crc8(b):
        c = 0
        for x in b:
            c ^= x
            for _ in range(8):
                c = (c << 1 ^ 7) & 255 if c & 128 else c << 1
        return c
    at, n = start, 0
    while at >= 0:
        number = data[at + 4:at + 11]
        length = 1 if number[0] < 128 else 2 if number[0] < 0xE0 else 3
        value = number[0] if length == 1 else (number[0] & 31) << 6 | number[1] & 63 if length == 2 else \
            (number[0] & 15) << 12 | (number[1] & 63) << 6 | number[2] & 63
        extra = {6: 1, 7: 2}.get(data[at + 2] >> 4, 0) + {12: 1, 13: 2, 14: 2}.get(data[at + 2] & 15, 0)
        end = at + 4 + length + extra
        if value == n and crc8(data[at:end]) == data[end]:
            yield at, n * block
            n += 1
        at = data.find(b"\xff\xf8", at + 2)


def flac_file(data, rate, art):
    """ffmpeg cannot go back in a pipe, so the number of samples is filled in here. With `art` the file
    gets a seek table and a big cover full of bytes that look like frames, as from a CD ripper."""
    data, at = bytearray(data), 4
    while True:
        last, size = data[at] & 128, int.from_bytes(data[at + 1:at + 4], "big")
        if last:
            break
        at += 4 + size
    music = at + 4 + size
    frames = list(flac_frames(data, music))
    final = data[frames[-1][0] + 2] >> 4
    block = data[10] << 8 | data[11]
    head = frames[-1][0] + 4 + len(chr(len(frames) - 1).encode())
    n = frames[-1][1] + (data[head] + 1 if final == 6 else int.from_bytes(data[head:head + 2], "big") + 1 if final == 7 else block)
    data[21] = data[21] & 0xF0 | n >> 32
    data[22:26] = (n & 0xFFFFFFFF).to_bytes(4, "big")
    if not art:
        return bytes(data)
    points, due = b"", 0
    for pos, sample in frames:
        if sample >= due:
            points += sample.to_bytes(8, "big") + (pos - music).to_bytes(8, "big") + block.to_bytes(2, "big")
            due += 10 * rate
    points += b"\xff" * 18
    cover = (b"\xff\xf8\xc9\x18\x00\xc2" * (art // 6 + 1))[:art]
    out = bytes(data[:42]) + b"\x03" + len(points).to_bytes(3, "big") + points + b"\x06" + len(cover).to_bytes(3, "big") + cover
    return out + b"\x81" + (400).to_bytes(3, "big") + bytes(400) + bytes(data[music:])


class Server:
    """tracks: id -> dict(seconds, and the options used in `stream`).

    The file on the server is an MP3 or FLAC above the limit unless kind is "raw" (a 128 kbps MP3).
    `codec` and `bitrate` describe any other file.
    """

    def __init__(self, tracks, style="navidrome"):
        self.tracks, self.requests, self.lock, self.style = tracks, [], threading.Lock(), style
        self.converting, self.converted = {}, set()
        for t in tracks.values():       # encode now, so that a busy computer does not look like a slow server
            if not t.keys() & {"status", "type", "garbage"}:
                self.choose(t, {"format": "mp3", "maxBitRate": "192"}, 0)
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_GET(self):
                try:
                    outer.stream(self)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def log_message(self, *a):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def choose(self, t, q, offset):
        """(bytes, whether they are being converted, content type) for the file t and the query q."""
        raw = t.get("kind") == "raw"
        codec, bitrate = t.get("codec", "mp3"), t.get("bitrate", 128 if raw else 900)
        limit, wanted = int(q.get("maxBitRate") or 0), q.get("format", "")
        if self.style == "gonic":
            plain = wanted == "raw" or limit >= bitrate or (not wanted and not limit)
        else:
            plain = wanted == "raw" or (not wanted and not limit) or (wanted == codec and (not limit or limit >= bitrate))
        side, rate, art = t.get("side", "both"), t.get("rate", 44100), t.get("art", 0)
        if plain:
            return audio(t["seconds"], 0, min(bitrate, 320), rate, side, art, codec, t.get("uneven", False)), False, t.get("mime", "audio/mpeg")
        return audio(t["seconds"], offset, limit or (128 if self.style == "gonic" else 192), rate, side, 0), True, "audio/mpeg"

    def url(self, track_id, scheme="http", host=None, fmt="raw"):
        """As MusicUtil.getStreamUri builds it, with the phone set to raw on Wi-Fi."""
        host = host or f"127.0.0.1:{self.port}"
        return f"{scheme}://{host}/rest/stream?u=me&s=salt&t=token&v=1.15.0&c=Tempus&maxBitRate=0&format={fmt}&id={track_id}"

    def stream(self, h):
        u = urllib.parse.urlparse(h.path)
        q = dict(urllib.parse.parse_qsl(u.query))
        tid = q.get("id", "")
        with self.lock:
            self.requests.append({"id": tid, "q": q, "path": u.path, "range": h.headers.get("Range"), "at": time.time()})
            nth = sum(r["id"] == tid for r in self.requests)
        t = self.tracks.get(tid)
        if t is None:
            body = b'<subsonic-response status="failed"><error code="70" message="not found"/></subsonic-response>'
            return self.plain(h, 200, "application/xml", body)
        if "status" in t:
            return self.plain(h, t["status"], "text/plain", b"no")
        if t.get("type"):
            return self.plain(h, 200, t["type"], b"fLaC" * 1000)
        if t.get("redirect") and u.path.startswith("/rest"):
            h.send_response(302)
            h.send_header("Location", "/moved" + h.path)
            h.send_header("Content-Length", "0")
            h.end_headers()
            return None
        if t.get("delay"):
            time.sleep(t["delay"])

        offset = int(q.get("timeOffset", 0))
        data, converting, ctype = self.choose(t, q, offset)
        key = (tid, q.get("maxBitRate"))
        kept = converting and self.style == "gonic" and not offset
        if converting and offset and t.get("seek_delay"):
            time.sleep(t["seek_delay"])     # ffmpeg reads its way to the place first
        gate = None
        if kept:
            with self.lock:
                gate = self.converting.setdefault(key, threading.Lock())
            gate.acquire()
        try:
            return self.send(h, t, data, converting and key not in self.converted and not t.get("cached"), ctype, nth, key if kept else None)
        finally:
            if gate:
                if t.get("hold") and nth == 1:      # a line that died silently: the server notices late
                    time.sleep(t["hold"])
                gate.release()

    def send(self, h, t, data, chunked, ctype, nth, key):
        if t.get("garbage"):
            data = b"\x00\x11\x22\x33" * 200000
        if t.get("damage"):
            half = len(data) // 2
            data = data[:half] + b"\xff\xf8\xc9" * 1000 + data[half + 3000:]
        start = 0
        m = re.match(r"bytes=(\d+)-", h.headers.get("Range") or "")
        if m and not chunked:
            start = int(m[1])
            if start >= len(data):
                return self.plain(h, 416, "text/plain", b"")
        body = data[start:]
        h.send_response(206 if start else 200)
        h.send_header("Content-Type", ctype)
        if start:
            h.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
        if chunked:
            h.send_header("Transfer-Encoding", "chunked")
            h.send_header("Accept-Ranges", "none")
        else:
            h.send_header("Content-Length", str(len(body)))
            h.send_header("Accept-Ranges", "bytes")
        h.end_headers()

        cut = t.get("cut")              # (bytes, how many requests break)
        limit = cut[0] if cut and nth <= cut[1] else None
        rate, sent = t.get("bytes_per_s"), 0
        begin = time.time()
        for i in range(0, len(body), 4096):
            part = body[i:i + 4096]
            if limit is not None and sent + len(part) > limit:
                h.close_connection = True
                h.connection.shutdown(2)
                return None
            if t.get("stall") and nth == 1 and sent >= t["stall"][0]:
                time.sleep(t["stall"][1])
                t["stall"] = (1 << 60, 0)
            h.wfile.write(b"%x\r\n%s\r\n" % (len(part), part) if chunked else part)
            sent += len(part)
            if rate:
                time.sleep(max(0, sent / rate - (time.time() - begin)))
        if chunked:
            h.wfile.write(b"0\r\n\r\n")
            if key:
                self.converted.add(key)
        return None

    @staticmethod
    def plain(h, status, ctype, body):
        h.send_response(status)
        h.send_header("Content-Type", ctype)
        h.send_header("Content-Length", str(len(body)))
        h.end_headers()
        h.wfile.write(body)
