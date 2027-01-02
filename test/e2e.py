"""Plays real scenarios: the speaker's own code, a ported Tempus and a stand-in Subsonic server.
    python3 e2e.py build-address/speaker [scenario …]
Every scenario runs in real time in its own process; they run side by side.
"""
import json
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor

import numpy as np

import fake_tempus as ft
from fake_server import BASE, SLOPE, Server

BINARY = os.path.abspath(sys.argv[1])
VOL = 60


def free_port(kind=socket.SOCK_STREAM):
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Speaker:
    running = []

    def __init__(self, **options):
        self.port, self.ssdp = free_port(), free_port(socket.SOCK_DGRAM)
        self.dir = tempfile.mkdtemp()
        self.raw, self.log = self.dir + "/out.raw", open(self.dir + "/log", "w+")
        options.setdefault("volstart", VOL)
        self.p = subprocess.Popen([BINARY, str(self.port), str(self.ssdp), self.raw, *(f"{k}={v}" for k, v in options.items())],
                                  stdout=subprocess.DEVNULL, stderr=self.log, env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
        Speaker.running.append(self.p)
        for _ in range(100):
            if "READY" in self.text():
                break
            time.sleep(0.05)
        self.device = ft.Device(f"http://127.0.0.1:{self.port}/desc.xml")

    def text(self):
        return open(self.dir + "/log").read()

    def api(self, what, header=True, **form):
        rq = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/{what}", urllib.parse.urlencode(form).encode() if what != "status" else None,
                                    {"X-Speaker": "1"} if header else {})
        try:
            with urllib.request.urlopen(rq, timeout=5) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            return e.code, None

    def finish(self):
        assert self.p.poll() is None, "the speaker crashed:\n" + self.text()[-3000:]
        self.p.send_signal(signal.SIGKILL)
        self.p.wait()
        log = self.text()
        assert "ERROR: AddressSanitizer" not in log and "runtime error" not in log and "ThreadSanitizer" not in log, log[-3000:]
        assert "UNDERRUN" not in log, "the audio thread was late:\n" + log[-2000:]
        return Recording(self.raw)


class Recording:
    """What came out of the DAC, as one array per sample rate."""

    def __init__(self, path):
        data = np.fromfile(path, dtype="<i4")
        i, rate, self.parts = 0, 44100, []
        while i + 2 <= len(data):
            if data[i] == ord("R"):
                rate = int(data[i + 1])
                i += 2
                continue
            n = int(data[i + 1])
            block = data[i + 2:i + 2 + 2 * n]
            if len(block) < 2 * n:
                break
            if not self.parts or self.parts[-1][0] != rate:
                self.parts.append((rate, []))
            self.parts[-1][1].append(block)
            i += 2 + 2 * n
        self.parts = [(r, np.concatenate(b).reshape(-1, 2).astype(np.float64) / 2**31) for r, b in self.parts]
        self.parts = [p for p in self.parts if p[1].any()] or self.parts[:1]    # without the silence before the first track

    def one(self):
        assert len(self.parts) == 1, [p[0] for p in self.parts]
        return self.parts[0][1]

    @staticmethod
    def curve(x, rate=44100, size=2048):
        """[(second of the recording, second of the track)] wherever there is sound."""
        x, out = x[:, 0], []
        loud = np.abs(x).max() * 0.3
        window = np.hanning(size)
        for a in range(0, len(x) - size, size // 2):
            w = x[a:a + size]
            if np.abs(w[:256]).max() < loud or np.abs(w[-256:]).max() < loud:
                continue
            s = np.abs(np.fft.rfft(w * window))
            k = int(s.argmax())
            if not 0 < k < len(s) - 1:
                continue
            l, c, r = np.log(s[k - 1:k + 2] + 1e-12)
            f = (k + (l - r) / (2 * (l - 2 * c + r))) * rate / size
            out.append(((a + size / 2) / rate, (f - BASE) / SLOPE))
        return np.array(out)

    @staticmethod
    def silences(x, rate=44100):
        """Lengths of the silent stretches between the first and the last sound."""
        on = np.flatnonzero(np.abs(x[:, 0]) > np.abs(x[:, 0]).max() * 1e-3)
        gaps = np.diff(on)
        return sorted((gaps[gaps > rate // 200] / rate).tolist(), reverse=True)

    def assert_no_clicks(self, top=1000):
        """A tone below `top` Hz cannot move faster than this. A cut or a dropped sample can."""
        for rate, x in self.parts:
            peak = np.abs(x).max()
            step = np.abs(np.diff(x[:, 0])).max()
            assert step < peak * 2 * np.pi * top / rate * 1.15, f"click: a step of {step / peak:.2f} of the peak"


def wait(condition, seconds, what):
    end = time.time() + seconds
    while time.time() < end:
        if condition():
            return
        time.sleep(0.1)
    raise AssertionError(f"timeout: {what}")


def texts(t):
    """What happened, without the one jump of the bar that belongs to every change of track."""
    all_ = [x[1] for x in t.log]
    return [x for x, after in zip(all_, all_[1:] + [""]) if not ("jumped" in x and after.startswith("advanced"))]


def queue(nav, *ids):
    return [(nav.url(i), i, nav.tracks[i]["seconds"] if i in nav.tracks else 30) for i in ids]


def state(sp):
    return sp.device.avt("GetTransportInfo")["CurrentTransportState"]


def pos(sp):
    return ft.as_seconds(sp.device.avt("GetPositionInfo")["RelTime"])


# ---------------------------------------------------------------- scenarios

def discovery():
    sp = Speaker()
    found = ft.search(sp.ssdp)
    assert found == [f"http://127.0.0.1:{sp.port}/desc.xml"], found
    d = sp.device
    assert d.name == "Køkken" and d.model == "upnp-esp32" and d.udn.startswith("uuid:") and d.volume_max() == 100
    # Every argument in the service descriptions must point at a variable that exists.
    for url in d.scpd.values():
        root = ft.ET.fromstring(urllib.request.urlopen(url).read())
        names = {ft.leaves(ft.ET.tostring(v))["name"] for v in root.iter() if ft.local(v.tag) == "stateVariable"}
        for a in root.iter():
            if ft.local(a.tag) == "relatedStateVariable":
                assert a.text in names, a.text
    assert state(sp) == "NO_MEDIA_PRESENT"
    for service, action, code in ((ft.AVT, "Play", 701), (ft.AVT, "Bogus", 401), (ft.AVT, "Pause", 701), (ft.RC, "SetVolume", 402)):
        try:
            d.soap(service, action, InstanceID=0)
            raise AssertionError(action)
        except ft.UpnpError as e:
            assert e.code == code, (action, e.code)
    sp.finish()


def album_gapless(style="navidrome"):
    nav = Server({"a": {"seconds": 24}, "b": {"seconds": 21}, "c": {"seconds": 20}}, style)
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a", "b", "c"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 80, "end of the album")
    assert texts(t) == ["loaded a", "advanced to b", "advanced to c", "queue ended"], t.log
    assert t.state == "ENDED", t.state
    # The bar never had to be corrected, so RelTime is true at all times.
    assert [r["id"] for r in nav.requests] == ["a", "b", "c"], nav.requests
    for r in nav.requests:
        assert r["q"]["format"] == "mp3" and r["q"]["maxBitRate"] == "192" and r["q"]["t"] == "token", r
    rec = sp.finish()
    rec.assert_no_clicks()
    x = rec.one()
    assert all(g < 0.1 for g in rec.silences(x)), rec.silences(x)
    c = rec.curve(x)
    assert len(c) * 1024 / 44100 > 64, "music is missing"


def position_is_true():
    """RelTime against what the DAC really played at that moment."""
    nav = Server({"a": {"seconds": 25}})
    sp = Speaker()
    begin = time.time()
    sp.device.avt("SetAVTransportURI", CurrentURI=nav.url("a"), CurrentURIMetaData=ft.didl(nav.url("a"), "a", 25))
    sp.device.avt("Play", Speed=1)
    wait(lambda: state(sp) == "PLAYING", 5, "playing")
    assert time.time() - begin < 2.5, "slow start"
    marks = []
    while state(sp) == "PLAYING":
        a = time.time()
        marks.append((a, pos(sp)))
        time.sleep(0.25)
    assert state(sp) == "STOPPED" and pos(sp) == 25, pos(sp)
    ticks = [m for p, m in zip(marks, marks[1:]) if m[1] != p[1]]
    drift = [m[0] - m[1] for m in ticks]
    assert max(drift) - min(drift) < 0.7, drift
    sp.finish().assert_no_clicks()


def pause_resume():
    nav = Server({"a": {"seconds": 26}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: pos(sp) >= 6, 15, "6 seconds")
    t.pause()
    assert state(sp) == "PAUSED_PLAYBACK"
    time.sleep(0.3)
    p = pos(sp)
    time.sleep(3)
    assert pos(sp) == p
    t.resume()
    wait(lambda: "queue ended" in texts(t), 40, "end")
    assert t.log[-1][1] == "queue ended" and not any("stopped" in x or "jumped" in x for x in texts(t)), t.log
    rec = sp.finish()
    rec.assert_no_clicks()
    c = rec.curve(rec.one())
    gap = rec.silences(rec.one())[0]
    assert 2.9 < gap < 4, gap
    jump = np.diff(c[:, 1]).max()
    assert jump < 0.25, f"{jump} s of music lost over the pause"
    assert len(nav.requests) == 1


def seek(style="navidrome", speaker={}, **file):
    nav = Server({"a": {"seconds": 60, **file}}, style)
    sp = Speaker(**speaker)
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    assert t.seek(40)
    time.sleep(6)
    assert not any("jumped" in x for x in texts(t)), t.log
    assert 43 <= pos(sp) <= 47, pos(sp)
    assert t.seek(10)       # and back
    time.sleep(4)
    assert 12 <= pos(sp) <= 15, pos(sp)
    try:
        sp.device.avt("Seek", Unit="REL_TIME", Target="00:05:00")
        raise AssertionError("seek past the end was taken")
    except ft.UpnpError as e:
        assert e.code == 711
    now = pos(sp)
    rec = sp.finish()
    rec.assert_no_clicks(1300)
    c = rec.curve(rec.one(), rec.parts[0][0])
    # Straight after each jump the tone must be the one of that second.
    jumps = [i + 1 for i, d in enumerate(np.diff(c[:, 1])) if abs(d) > 2]
    assert len(jumps) == 2, jumps
    # The first reading after a jump can lie half on either side of it, so the second one counts.
    after = [c[j + 1, 1] for j in jumps]
    assert abs(after[0] - 40) < 0.3 and abs(after[1] - 10) < 0.3, after
    assert abs(c[-1, 1] - now) < 1.5, (c[-1], now)
    return nav


def seek_transcoded():
    nav = seek()
    assert [r["q"].get("timeOffset") for r in nav.requests] == [None, "40", "10"], nav.requests


def seek_cached_transcode():
    seek(cached=True)


def seek_plain_file():
    nav = seek(kind="raw", art=300_000)
    assert any(r["range"] for r in nav.requests)


def no_length(style="gonic", **file):
    """A podcast for which the phone knows no length. The speaker finds it in the file."""
    nav = Server({"a": {"seconds": 60, "kind": "raw", **file}}, style)
    sp = Speaker()
    t = ft.Tempus(sp.device, [(nav.url("a"), "a", 0)])
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    time.sleep(6)
    d = ft.as_seconds(sp.device.avt("GetPositionInfo")["TrackDuration"])
    assert 58 <= d <= 62 and t.duration == d or 50 <= d <= 70 and file.get("codec") == "vbr", (d, t.duration)
    assert t.seek(40)
    time.sleep(4)
    assert 41 <= pos(sp) <= 46, pos(sp)
    wait(lambda: "queue ended" in texts(t), 40, "the end")
    assert t.state == "ENDED", (t.state, t.log)
    rec = sp.finish()
    c = rec.curve(rec.one())
    jump = next(i + 1 for i, x in enumerate(np.diff(c[:, 1])) if abs(x) > 2)
    assert abs(c[jump + 1, 1] - 40) < (3 if file.get("codec") in ("vbr", "xing") else 0.5), c[jump + 1]


def no_length_cbr():
    no_length(art=300_000)


def no_length_xing():
    no_length(codec="xing")


def no_length_vbr():
    no_length(codec="vbr")


def no_length_converted():
    """Nobody can know the length here. It has to play to the end all the same."""
    nav = Server({"a": {"seconds": 20}}, "gonic")
    sp = Speaker()
    t = ft.Tempus(sp.device, [(nav.url("a"), "a", 0)])
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    assert sp.device.avt("GetPositionInfo")["TrackDuration"] == "00:00:00"
    wait(lambda: state(sp) == "STOPPED", 40, "the end")
    assert pos(sp) >= 19, pos(sp)
    sp.finish()


def no_length_second():
    """The same for a track that was handed over without a gap."""
    nav = Server({"a": {"seconds": 15, "kind": "raw"}, "b": {"seconds": 30, "kind": "raw"}}, "gonic")
    sp = Speaker()
    t = ft.Tempus(sp.device, [(nav.url("a"), "a", 15), (nav.url("b"), "b", 0)])
    t.start()
    wait(lambda: "advanced to b" in texts(t), 40, "b")
    time.sleep(3)
    assert 29 <= ft.as_seconds(sp.device.avt("GetPositionInfo")["TrackDuration"]) <= 31
    sp.finish()


FLAC = {"codec": "flac", "mime": "audio/x-flac"}


def flac_album():
    """Three files without a gap, and the first one sounds exactly as it is in the file."""
    nav = Server({"a": {"seconds": 24, **FLAC}, "b": {"seconds": 21, "art": 700_000, **FLAC}, "c": {"seconds": 20, **FLAC}}, "gonic")
    sp = Speaker(format="original", volstart=100)
    t = ft.Tempus(sp.device, queue(nav, "a", "b", "c"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    s = sp.api("status")[1]
    assert (s["codec"], s["bits"], s["sample_rate"]) == ("FLAC", 16, 44100), s
    wait(lambda: "queue ended" in texts(t), 80, "end of the album")
    assert texts(t) == ["loaded a", "advanced to b", "advanced to c", "queue ended"] and t.state == "ENDED", t.log
    assert [(r["id"], r["q"]["format"], r["q"].get("maxBitRate")) for r in nav.requests] == [(i, "raw", None) for i in "abc"], nav.requests
    assert sp.api("status")[1]["dropouts"] == 0
    rec = sp.finish()
    rec.assert_no_clicks()
    x = rec.one()
    assert all(g < 0.1 for g in rec.silences(x)), rec.silences(x)
    # Bit for bit, apart from the volume gliding up in the first 1152 samples.
    want = np.frombuffer(subprocess.run(["ffmpeg", "-v", "error", "-i", "-", "-f", "s16le", "-"], input=nav.choose(nav.tracks["a"], {"format": "raw"}, 0)[0],
                                        capture_output=True, check=True).stdout, "<i2").reshape(-1, 2)
    begin = np.flatnonzero(np.abs(x[:, 0]) > 0)[0]
    shift = next(k for k in range(-8, 9) if np.array_equal(np.round(x[begin + k + 5000:begin + k + 9000] * 32768), want[5000:9000]))
    got = np.round(x[begin + shift + 1152:begin + shift + len(want)] * 32768)
    assert np.array_equal(got, want[1152:]), "not bit-exact"


def flac_seek(**file):
    nav = seek("gonic", speaker={"format": "original"}, **{**FLAC, **file})
    assert all(r["q"]["format"] == "raw" and "timeOffset" not in r["q"] for r in nav.requests), nav.requests
    return nav


def flac_seek_plain():
    flac_seek()


def flac_seek_table():
    nav = flac_seek(art=900_000)
    assert len(nav.requests) <= 1 + 2 * 4, [r["range"] for r in nav.requests]


def flac_24_bit_48_khz():
    flac_seek(codec="flac24", rate=48000)


def flac_mono_22_khz():
    flac_seek(rate=22050, side="mono")


def flac_seek_exactly():
    """The bitrate of this file changes a lot, so a guess from its size would be far off."""
    nav = Server({"a": {"seconds": 90, "uneven": True, **FLAC}}, "gonic")
    sp = Speaker(format="original")
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    for s in (70, 20, 85, 1, 45, 44):
        assert t.seek(s)
        time.sleep(3)
        assert s + 1 <= pos(sp) <= s + 3, (s, pos(sp))
    rec = sp.finish()
    c = rec.curve(rec.one())
    jumps = [i + 1 for i, d in enumerate(np.diff(c[:, 1])) if abs(d) > 2]
    after = [c[j + 1, 1] for j in jumps]
    assert len(after) == 6 and all(abs(a - s) < 0.3 for a, s in zip(after, (70, 20, 85, 1, 45, 44))), after


def flac_start_in_the_middle():
    """The queue of yesterday: the very first thing is a seek. And the phone knows no length."""
    nav = Server({"a": {"seconds": 60, "art": 300_000, **FLAC}}, "gonic")
    sp = Speaker(format="original")
    t = ft.Tempus(sp.device, [(nav.url("a"), "a", 0)])
    t.start(0, 30.0)
    time.sleep(8)
    p = sp.device.avt("GetPositionInfo")
    assert 30 <= ft.as_seconds(p["RelTime"]) <= 38 and p["TrackDuration"] == "00:01:00", p
    sp.finish()


def flac_connection_lost():
    connection_lost("gonic", speaker={"format": "original"}, **FLAC)


def flac_slow_server():
    """Just fast enough, with a stall that the buffer has to cover."""
    nav = Server({"a": {"seconds": 40, "stall": (1_200_000, 4), **FLAC}}, "gonic")
    sp = Speaker(format="original")
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 70, "end")
    assert sp.api("status")[1]["dropouts"] == 0
    rec = sp.finish()
    rec.assert_no_clicks()
    assert all(g < 0.1 for g in rec.silences(rec.one()))


def flac_mixed_queue():
    """FLAC, MP3, hi-res FLAC that has to be converted, M4A and FLAC again."""
    nav = Server({"a": {"seconds": 15, **FLAC}, "b": {"seconds": 15, "kind": "raw"}, "c": {"seconds": 15, "rate": 96000, "bitrate": 2500, **FLAC},
                  "d": {"seconds": 15, "codec": "aac", "bitrate": 128, "mime": "audio/aac"}, "e": {"seconds": 15, **FLAC}}, "gonic")
    sp = Speaker(format="original")
    t = ft.Tempus(sp.device, queue(nav, *"abcde"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 110, "end")
    assert texts(t) == ["loaded a", *(f"advanced to {i}" for i in "bcde"), "queue ended"], t.log
    asked = [(r["id"], r["q"]["format"], r["q"].get("maxBitRate")) for r in nav.requests]
    assert asked == [("a", "raw", None), ("b", "raw", None), ("c", "raw", None), ("c", "mp3", "192"), ("d", "raw", None), ("d", "mp3", "192"),
                     ("d", "mp3", None), ("e", "raw", None)], asked
    rec = sp.finish()
    assert [r for r, _ in rec.parts] == [44100, 48000, 44100]


def flac_converted_seek():
    nav = seek("gonic", speaker={"format": "original"}, rate=96000, bitrate=2500, **FLAC)
    assert [(r["q"]["format"], r["q"].get("timeOffset")) for r in nav.requests] == [("raw", None), ("mp3", None), ("mp3", "40"), ("mp3", "10")], nav.requests


def flac_not_wanted():
    """Always MP3 is still the default, and a board without room for FLAC stays with it."""
    for options in ({}, {"format": "original", "ring": 200_000}):
        nav = Server({"a": {"seconds": 20, **FLAC}}, "gonic")
        sp = Speaker(**options)
        t = ft.Tempus(sp.device, queue(nav, "a"))
        t.start()
        wait(lambda: t.renderer_started, 15, "start")
        assert [r["q"]["format"] for r in nav.requests] == ["mp3"] and sp.api("status")[1]["codec"] == "MP3"
        sp.finish()


def flac_damaged():
    """Rubbish in the middle of the file: a short gap, and the position stays true."""
    nav = Server({"a": {"seconds": 40, "damage": True, **FLAC}}, "gonic")
    sp = Speaker(format="original")
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 60, "end")
    assert t.state == "ENDED" and not any("jumped" in x for x in texts(t)), t.log
    assert 39 <= pos(sp) <= 40, pos(sp)
    sp.finish()


def loudness():
    """Switched on and off in the middle of the music, at full volume: no click, no clipping, no change in the midrange."""
    nav = Server({"a": {"seconds": 14, **FLAC}}, "gonic")
    sp = Speaker(format="original", volstart=70)
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    for value in ("on", "off", "on"):
        time.sleep(2)
        assert sp.api("settings", loudness=value)[1]["loudness"] == value
    sp.api("volume", volume=100)
    time.sleep(2)
    assert sp.api("status")[1]["volume"] == 100
    rec = sp.finish()
    rec.assert_no_clicks()
    assert 0.1 < np.abs(rec.one()).max() < 10 ** (-9 / 20) * 1.1, np.abs(rec.one()).max()


def seek_while_paused():
    nav = Server({"a": {"seconds": 60}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    t.pause()
    sp.device.avt("Seek", Unit="REL_TIME", Target="00:00:30")
    time.sleep(1.5)
    assert state(sp) == "PAUSED_PLAYBACK" and pos(sp) == 30, (state(sp), pos(sp))
    t.resume()
    time.sleep(3)
    assert state(sp) == "PLAYING" and 32 <= pos(sp) <= 34, pos(sp)
    sp.finish().assert_no_clicks()


def start_in_the_middle():
    """Casting a track that already plays on the phone: load, Play, wait for PLAYING, Seek."""
    nav = Server({"a": {"seconds": 60}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start(seek_to=35)
    time.sleep(5)
    assert 38 <= pos(sp) <= 42, pos(sp)
    assert not any("ERROR" in x or "refused" in x for x in texts(t)), t.log
    sp.finish().assert_no_clicks(1300)


def fetch_errors():
    nav = Server({"404": {"seconds": 30, "status": 404}, "flac": {"seconds": 30, "type": "audio/flac"},
                     "junk": {"seconds": 30, "garbage": True}})
    sp = Speaker()
    dead = free_port()
    urls = {"404": nav.url("404"), "flac": nav.url("flac"), "missing": nav.url("nope"), "junk": nav.url("junk"),
            "refused": f"http://127.0.0.1:{dead}/rest/stream?id=1", "https": nav.url("404", scheme="https"),
            "name": "http://no-such-host.invalid/rest/stream?id=1", "nonsense": "file:///etc/passwd"}
    expect = {"404": "404", "flac": "audio/flac", "missing": "error message", "junk": "not MP3", "refused": "could not connect",
              "https": "local address", "name": "name could not be found", "nonsense": "not a valid URL"}
    for key, url in urls.items():
        t = ft.Tempus(sp.device, [(url, key, 30)])
        t.start()
        wait(lambda: t.error, 25, f"an error for {key}")
        assert "716" in t.error, (key, t.error)
        t.release()
        t.events.sock.close()
    # The reason stays readable on the web page until the next track.
    for key in urls:
        sp.device.avt("SetAVTransportURI", CurrentURI=urls[key], CurrentURIMetaData="")
        sp.device.avt("Play", Speed=1)
        wait(lambda: sp.api("status")[1]["error"], 25, f"reason for {key}")
        assert expect[key] in sp.api("status")[1]["error"], (key, sp.api("status")[1]["error"])
    rec = sp.finish()
    assert np.abs(rec.one()).max() == 0, "a failed track made a sound"


def connection_lost(style="navidrome", speaker={}, **file):
    nav = Server({"a": {"seconds": 40, "cut": (250_000, 2), **file}}, style)
    sp = Speaker(**speaker)
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 60, "end")
    assert texts(t) == ["loaded a", "queue ended"], t.log
    assert len(nav.requests) >= 2
    rec = sp.finish()
    rec.assert_no_clicks()
    c = rec.curve(rec.one())
    assert np.abs(np.diff(c[:, 1])).max() < 0.2, "music was lost or repeated"
    assert not rec.silences(rec.one()), rec.silences(rec.one())


def connection_lost_transcoded():
    connection_lost()


def connection_lost_plain_file():
    connection_lost(kind="raw")


def server_gone():
    nav = Server({"a": {"seconds": 40, "cut": (300_000, 99)}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    # It keeps reading 300 kB and then losing the line, so what is there is played, then an error.
    wait(lambda: t.error, 60, "an error")
    assert "716" in t.error, t.error
    sp.finish().assert_no_clicks()


def slow_server():
    """Slower than the music: it has to stop and refill, softly, without losing its place."""
    nav = Server({"a": {"seconds": 30, "bytes_per_s": 19_000}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 90, "end")
    assert not any("ERROR" in x or "somebody" in x for x in texts(t)), t.log
    rec = sp.finish()
    rec.assert_no_clicks()
    assert len(rec.silences(rec.one())) >= 1
    c = rec.curve(rec.one())
    assert np.diff(c[:, 1]).max() < 0.25 and np.diff(c[:, 1]).min() > -0.1


def stopped_on_the_speaker():
    nav = Server({"a": {"seconds": 40}, "b": {"seconds": 40}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a", "b"))
    t.start()
    wait(lambda: t.renderer_started and pos(sp) >= 8, 20, "8 seconds")
    sp.api("stop")
    wait(lambda: "somebody stopped the speaker" in texts(t), 8, "Tempus to notice")
    assert not any("advanced" in x for x in texts(t)), t.log
    sp.finish().assert_no_clicks()


def https_becomes_lan():
    nav = Server({"a": {"seconds": 12}, "b": {"seconds": 12}})
    sp = Speaker(server=f"http://127.0.0.1:{nav.port}")
    q = [(nav.url(i, scheme="https", host="music.example.com"), i, 12) for i in "ab"]
    t = ft.Tempus(sp.device, q)
    t.start()
    wait(lambda: "queue ended" in texts(t), 40, "end")
    # "not in the queue" would mean the rewritten address leaked into TrackURI.
    assert texts(t)[0] == "loaded a" and not any("not in the queue" in x or "ERROR" in x for x in texts(t)), t.log
    assert {r[3] for r in t.readings} <= {q[0][0], q[1][0]}
    sp.finish()


def redirect():
    nav = Server({"a": {"seconds": 8, "redirect": True}})
    sp = Speaker()
    sp.device.avt("SetAVTransportURI", CurrentURI=nav.url("a"), CurrentURIMetaData="")
    sp.device.avt("Play", Speed=1)
    wait(lambda: state(sp) == "PLAYING", 5, "playing")
    sp.finish()


def volume():
    nav = Server({"a": {"seconds": 60}})
    sp = Speaker(volmax=80, volstart=30)
    t = ft.Tempus(sp.device, queue(nav, "a"))
    wait(lambda: t.volume == 30, 3, "the first volume event")
    assert t.events.granted == "Second-300" and "SEQ: 0" in t.events.bodies[0][0]
    t.start()
    wait(lambda: state(sp) == "PLAYING", 5, "playing")
    time.sleep(1.5)
    for v in range(31, 61):         # a finger on the slider
        t.set_volume(v)
    time.sleep(1.5)
    assert t.volume == 60 and len(t.events.bodies) < 12, (t.volume, len(t.events.bodies))
    t.set_volume(100)
    wait(lambda: t.volume == 80, 3, "the cap to show in Tempus")
    time.sleep(1.5)
    sp.device.soap(ft.RC, "SetMute", InstanceID=0, Channel="Master", DesiredMute=1)
    time.sleep(0.5)
    rec = sp.finish()
    rec.assert_no_clicks()
    x = np.abs(rec.one()[:, 0])
    level = [20 * np.log10(b.max() * 2 + 1e-12) for b in np.array_split(x, max(1, len(x) // 22050))]
    gain = lambda v: -60 * ((100 - v) / 99) ** 1.2817
    for v in (30, 60, 80):
        assert any(abs(l - gain(v)) < 0.7 for l in level), (v, gain(v), [round(l, 1) for l in level])
    assert max(level) < gain(80) + 0.7, "louder than the cap"
    assert np.abs(x[-4000:]).max() == 0, "mute is not silent"


def mono():
    for mode, want in (("stereo", (1, 0)), ("mono", (0.5, 0.5))):
        nav = Server({"a": {"seconds": 6, "side": "left"}})
        sp = Speaker(channels=mode, volstart=100)
        sp.device.avt("SetAVTransportURI", CurrentURI=nav.url("a"), CurrentURIMetaData="")
        sp.device.avt("Play", Speed=1)
        time.sleep(3)
        got = np.abs(sp.finish().one()).max(axis=0) * 2
        assert np.allclose(got, want, atol=0.06), (mode, got)


def sample_rates():
    nav = Server({"a": {"seconds": 12}, "b": {"seconds": 12, "rate": 48000}, "m": {"seconds": 12, "side": "mono", "rate": 32000},
                     "low": {"seconds": 12, "side": "mono", "rate": 24000}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a", "b", "m", "low"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 75, "end")
    rec = sp.finish()
    assert [r for r, _ in rec.parts] == [44100, 48000, 32000, 48000], [r for r, _ in rec.parts]
    for rate, x in rec.parts:
        c = rec.curve(x, rate)
        slope = np.polyfit(c[:, 0], c[:, 1], 1)[0]
        assert abs(slope - 1) < 0.02, f"{rate} Hz plays at {slope:.3f} speed"
    rec.assert_no_clicks()


def skipping_fast():
    nav = Server({k: {"seconds": 30, "delay": 0.4} for k in "abcdef"})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, *"abcdef"))
    t.start()
    for i in range(1, 6):
        time.sleep(0.15)
        t.skip_to(i)
    time.sleep(7)
    assert t.index == 5 and t.state == "READY" and state(sp) == "PLAYING", (t.index, t.state, t.log)
    assert sp.device.avt("GetPositionInfo")["TrackURI"] == nav.url("f")
    assert not any("ERROR" in x or "not in the queue" in x for x in texts(t)), t.log
    sp.finish().assert_no_clicks()


def next_replaced():
    """The queue is changed after the next track was already fetched."""
    nav = Server({"a": {"seconds": 16}, "b": {"seconds": 15}, "c": {"seconds": 14}})
    sp = Speaker()
    d = sp.device
    d.avt("SetAVTransportURI", CurrentURI=nav.url("a"), CurrentURIMetaData=ft.didl(nav.url("a"), "a", 16))
    d.avt("Play", Speed=1)
    d.avt("SetNextAVTransportURI", NextURI=nav.url("b"), NextURIMetaData="")
    wait(lambda: any(r["id"] == "b" for r in nav.requests), 10, "b to be fetched ahead")
    time.sleep(1)
    d.avt("SetNextAVTransportURI", NextURI=nav.url("c"), NextURIMetaData=ft.didl(nav.url("c"), "c", 14))
    wait(lambda: d.avt("GetPositionInfo")["TrackURI"] != nav.url("a"), 25, "the hand-over")
    p = d.avt("GetPositionInfo")
    assert p["TrackURI"] == nav.url("c") and p["TrackDuration"] == "00:00:14", p
    wait(lambda: state(sp) == "STOPPED", 20, "end")
    assert pos(sp) == 14, pos(sp)
    rec = sp.finish()
    rec.assert_no_clicks()
    c = rec.curve(rec.one())
    assert abs(len(c) * 1024 / 44100 - 30) < 1.2, len(c) * 1024 / 44100


def next_removed():
    nav = Server({"a": {"seconds": 14}, "b": {"seconds": 14}})
    sp = Speaker()
    d = sp.device
    d.avt("SetAVTransportURI", CurrentURI=nav.url("a"), CurrentURIMetaData=ft.didl(nav.url("a"), "a", 14))
    d.avt("Play", Speed=1)
    d.avt("SetNextAVTransportURI", NextURI=nav.url("b"), NextURIMetaData="")
    time.sleep(3)
    d.avt("SetNextAVTransportURI", NextURI="", NextURIMetaData="")
    wait(lambda: state(sp) == "STOPPED", 20, "end")
    assert sp.device.avt("GetPositionInfo")["TrackURI"] == nav.url("a") and pos(sp) == 14
    sp.finish()


def next_unplayable():
    nav = Server({"a": {"seconds": 16}, "bad": {"seconds": 30, "status": 500}})
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a", "bad"))
    t.start()
    wait(lambda: t.error, 45, "the error")
    assert "stop at the end, going on with bad" in texts(t) and t.error == "716 could not play bad", t.log
    sp.finish().assert_no_clicks()


def very_short_tracks():
    ids = [f"s{i}" for i in range(6)]
    nav = Server({i: {"seconds": 2} for i in ids})
    sp = Speaker()
    d = sp.device
    d.avt("SetAVTransportURI", CurrentURI=nav.url(ids[0]), CurrentURIMetaData="")
    d.avt("Play", Speed=1)
    for i in ids[1:]:
        d.avt("SetNextAVTransportURI", NextURI=nav.url(i), NextURIMetaData="")
        wait(lambda: d.avt("GetPositionInfo")["TrackURI"] == nav.url(i), 6, i)
    wait(lambda: state(sp) == "STOPPED", 6, "end")
    rec = sp.finish()
    x = rec.one()
    assert 11.5 < len(rec.curve(x)) * 1024 / 44100 + 1 < 13.5
    assert all(g < 0.1 for g in rec.silences(x)), rec.silences(x)


def small_buffer():
    """A 64 kB buffer, as on a board without PSRAM: it wraps many times."""
    nav = Server({"a": {"seconds": 25}, "b": {"seconds": 20}})
    sp = Speaker(ring=65536)
    t = ft.Tempus(sp.device, queue(nav, "a", "b"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 60, "end")
    rec = sp.finish()
    rec.assert_no_clicks()
    c = rec.curve(rec.one())
    steps = np.diff(c[:, 1])
    assert (np.abs(steps) > 0.2).sum() == 1, "only the change of track may jump"


def web_page():
    nav = Server({"a": {"seconds": 30}})
    sp = Speaker()
    page = urllib.request.urlopen(f"http://127.0.0.1:{sp.port}/").read().decode()
    assert "<title>Speaker</title>" in page and "upnp-esp32 on GitHub" in page
    assert sp.api("settings", header=False, name="Hacked")[0] == 403, "another site could change the settings"
    assert sp.api("settings", server_url="https://x")[0] == 400
    code, s = sp.api("settings", name="Børneværelset", channels="mono", server_url=f"http://127.0.0.1:{nav.port}/", vol_max="50", vol_start="70")
    assert code == 200 and s["name"] == "Børneværelset" and s["hostname"] == "boernevaerelset" and s["channels"] == "mono"
    assert s["ask_server"] and sp.api("settings", server_url="")[1]["ask_server"] is False
    s = sp.api("settings", server_url=f"http://127.0.0.1:{nav.port}/")[1]
    assert s["vol_max"] == 50 and s["vol_start"] == 50 and s["volume"] == 50 and s["server_url"].endswith(str(nav.port)), s
    assert (s["address"], s["ip"], s["ssid"]) == ("auto", "192.168.0.31", "Home"), s
    for ip, more in (("192.168.0.10", {}), ("192.168.1.20", {}), ("192.168.0.1", {}), ("192.168.0.255", {}), ("kitchen", {}), ("192.168.0.20", {"mask": "255.0.255.0"})):
        code = sp.api("settings", address="fixed", ip=ip, **more)[0]
        assert code == 400 and sp.api("status")[1]["address"] == "auto", ip
    code, s = sp.api("settings", address="fixed", ip="192.168.0.20", mask="", router="", dns="1.1.1.1")
    assert code == 200 and [s[k] for k in ("address", "ip", "mask", "router", "dns")] == ["fixed", "192.168.0.20", "255.255.255.0", "192.168.0.1", "1.1.1.1"], s
    assert s["name"] == "Børneværelset" and "SAVED Børneværelset 192.168.0.20" in sp.text()
    assert sp.api("settings", channels="mono")[1]["address"] == "fixed" and sp.api("settings", address="auto")[1]["address"] == "auto"
    assert [sp.api("settings", max_bitrate=n)[1]["max_bitrate"] for n in (96, 128, 200, 256, 320)] == [128, 128, 192, 320, 320]
    assert ft.Device(f"http://127.0.0.1:{sp.port}/desc.xml").name == "Børneværelset" and "SAVED" in sp.text()
    url = nav.url("a", scheme="https", host="music.example.com")
    sp.device.avt("SetAVTransportURI", CurrentURI=url, CurrentURIMetaData=ft.didl(url, 'Tom & "Jerry" <3', 30))
    assert sp.api("status")[1]["title"] == 'Tom & "Jerry" <3'
    assert "token" not in json.dumps(sp.api("status")[1]), "the login is on the page"
    assert sp.api("tone")[0] == 200
    time.sleep(2.6)
    sp.device.avt("Play", Speed=1)
    wait(lambda: state(sp) == "PLAYING", 5, "playing")
    assert sp.api("tone")[0] == 409
    assert "token" not in sp.text(), "the login is in the log"
    sp.finish().assert_no_clicks()


def events_only_to_the_caller():
    sp = Speaker()
    url = sp.device.event[ft.RC]

    def subscribe(**h):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, method="SUBSCRIBE", headers=h), timeout=3) as r:
                return r.status, r.headers["SID"]
        except urllib.error.HTTPError as e:
            return e.code, None
    assert subscribe(CALLBACK="<http://192.0.2.1:80/>", NT="upnp:event")[0] == 412
    assert subscribe(CALLBACK="", NT="upnp:event")[0] == 412
    assert subscribe(SID="uuid:nobody")[0] == 412
    code, sid = subscribe(CALLBACK="<http://127.0.0.1:9/>", NT="upnp:event")
    assert code == 200 and subscribe(SID=sid, TIMEOUT="Second-300") == (200, sid)
    # The table is full of dead listeners, and a new one still gets in and hears the volume.
    for _ in range(12):
        subscribe(CALLBACK="<http://127.0.0.1:9/>", NT="upnp:event")
    t = ft.Tempus(sp.device, [])
    wait(lambda: t.volume == VOL, 8, "the volume")
    sp.finish()


def hammering():
    """Commands from two sides at random, to shake out races. Run it with SAN=thread too."""
    import random
    nav = Server({k: {"seconds": 9, "cut": (90_000, 1)} if k == "c" else {"seconds": 9} for k in "abc"})
    sp = Speaker()
    end = time.time() + 25

    def worker(seed):
        r = random.Random(seed)
        while time.time() < end:
            u = nav.url(r.choice("abc"))
            what = r.choice(["set", "next", "next", "Play", "Play", "Pause", "Stop", "seek", "vol", "info", "tone"])
            try:
                if what == "set":
                    sp.device.avt("SetAVTransportURI", CurrentURI=u, CurrentURIMetaData=ft.didl(u, "x", 9))
                    sp.device.avt("Play", Speed=1)
                elif what == "next":
                    sp.device.avt("SetNextAVTransportURI", NextURI=u, NextURIMetaData=ft.didl(u, "x", 9))
                elif what == "seek":
                    sp.device.avt("Seek", Unit="REL_TIME", Target=f"00:00:0{r.randrange(9)}")
                elif what == "vol":
                    sp.device.soap(ft.RC, "SetVolume", InstanceID=0, Channel="Master", DesiredVolume=r.randrange(101))
                elif what == "info":
                    sp.device.avt("GetPositionInfo")
                elif what == "tone":
                    sp.api("tone")
                else:
                    sp.device.avt(what, Speed=1)
            except ft.UpnpError as e:
                assert e.code in (701, 711, 716), e
            time.sleep(r.random() * r.choice([0.02, 0.3, 1.5]))
    with ThreadPoolExecutor(3) as pool:
        list(pool.map(worker, range(3)))
    # And after all that it still plays a track from start to end.
    sp.device.avt("Stop")
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 25, "a normal track afterwards")
    sp.finish()


def gonic_album():
    album_gapless("gonic")


def gonic_seek():
    seek("gonic")


def gonic_plain_mp3():
    """A 128 kbps MP3 podcast goes out as the file itself."""
    nav = seek("gonic", kind="raw", art=300_000)
    assert any(r["range"] for r in nav.requests)


def gonic_aac_podcast(mime="audio/aac", codec="aac"):
    """Asked for MP3 at 192, gonic sends a 96 kbps AAC as it is. The speaker has to insist."""
    nav = seek("gonic", codec=codec, bitrate=96, mime=mime)
    first, second = nav.requests[:2]
    assert first["q"]["maxBitRate"] == "192" and "maxBitRate" not in second["q"] and second["q"]["format"] == "mp3", nav.requests


def gonic_unnamed_types():
    """gonic's Docker image has no list of file types and calls these octet-stream."""
    for codec in ("aac", "ogg", "flac"):
        gonic_aac_podcast("application/octet-stream", codec)


def gonic_connection_lost():
    connection_lost("gonic")


def gonic_line_died_silently():
    """gonic keeps the track locked until it notices, so the next request has to wait its turn."""
    nav = Server({"a": {"seconds": 45, "cut": (700_000, 1), "hold": 17}}, "gonic")
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 90, "end")
    assert texts(t) == ["loaded a", "queue ended"], t.log
    rec = sp.finish()
    rec.assert_no_clicks(1300)
    c = rec.curve(rec.one())
    assert np.abs(np.diff(c[:, 1])).max() < 0.25, "music was lost or repeated"


def gonic_seek_far_into_a_podcast():
    """The first byte comes after 20 seconds. That is slow, not broken."""
    nav = Server({"a": {"seconds": 60, "seek_delay": 20}}, "gonic")
    sp = Speaker()
    t = ft.Tempus(sp.device, queue(nav, "a"))
    t.start()
    wait(lambda: t.renderer_started, 15, "start")
    t.seek(40)
    time.sleep(3)
    assert state(sp) == "TRANSITIONING"
    wait(lambda: state(sp) == "PLAYING", 25, "music")
    time.sleep(3)
    assert 42 <= pos(sp) <= 44 and not t.error, (pos(sp), t.log)
    assert len(nav.requests) == 2, nav.requests
    sp.finish()


def format_left_to_the_phone():
    """"As the phone asks" with a phone set to raw: MP3 and FLAC files play as they are."""
    nav = Server({"m": {"seconds": 12, "bitrate": 320}, "f": {"seconds": 12, "codec": "flac", "mime": "audio/flac"}}, "gonic")
    sp = Speaker(format="keep")
    t = ft.Tempus(sp.device, queue(nav, "m", "f"))
    t.start()
    wait(lambda: "queue ended" in texts(t), 40, "end")
    assert [(r["id"], r["q"]["format"]) for r in nav.requests] == [("m", "raw"), ("f", "raw")], nav.requests
    sp.finish().assert_no_clicks()


SCENARIOS = [discovery, album_gapless, position_is_true, pause_resume, seek_transcoded, seek_cached_transcode, seek_plain_file,
             flac_album, flac_seek_plain, flac_seek_table, flac_24_bit_48_khz, flac_mono_22_khz, flac_seek_exactly, flac_start_in_the_middle,
             flac_connection_lost, flac_slow_server, flac_mixed_queue, flac_converted_seek, flac_not_wanted, flac_damaged,
             loudness, no_length_cbr, no_length_xing, no_length_vbr, no_length_converted, no_length_second,
             seek_while_paused, start_in_the_middle, fetch_errors, connection_lost_transcoded, connection_lost_plain_file, server_gone,
             slow_server, stopped_on_the_speaker, https_becomes_lan, redirect, volume, mono, sample_rates, skipping_fast,
             next_replaced, next_removed, next_unplayable, very_short_tracks, small_buffer, web_page, events_only_to_the_caller, hammering, gonic_album, gonic_seek, gonic_plain_mp3, gonic_aac_podcast,
             gonic_unnamed_types, gonic_connection_lost, gonic_line_died_silently, gonic_seek_far_into_a_podcast, format_left_to_the_phone]


def run(f):
    begin = time.time()
    try:
        f()
        error = None
    except Exception:
        error = traceback.format_exc(limit=-3)
    print(f"{'ok  ' if error is None else 'FAIL'} {f.__name__} ({time.time() - begin:.0f} s)", flush=True)
    return error and f"--- {f.__name__}\n{error}"


if __name__ == "__main__":
    wanted = [f for f in SCENARIOS if not sys.argv[2:] or f.__name__ in sys.argv[2:]]
    with ThreadPoolExecutor(int(os.environ.get("JOBS", "6"))) as pool:
        errors = [e for e in pool.map(run, wanted) if e]
    for p in Speaker.running:       # what a failed scenario left behind
        if p.poll() is None:
            p.kill()
    print("\n".join(errors))
    print(f"{len(wanted) - len(errors)} of {len(wanted)} scenarios passed")
    os._exit(1 if errors else 0)
