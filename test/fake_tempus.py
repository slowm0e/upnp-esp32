"""Tempus's UPnP client, ported from its Kotlin source: UpnpControlPoint.kt, UpnpPlayer.kt and
UpnpEvents.kt at commit 6f81217 (2026-12-22). The names and the constants are the same, so the two
can be compared line by line. Left out: Kodi, radio stations, queue editing, Android itself.
"""
import html
import re
import socket
import threading
import time
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET

AVT = "urn:schemas-upnp-org:service:AVTransport:1"
RC = "urn:schemas-upnp-org:service:RenderingControl:1"
POLL, REBASE, END_WINDOW, MAX_POLLS_BEFORE_START, STARTED_READINGS, MAX_POLLS_AWAITING_HANDOVER = 2.0, 2.0, 10.0, 5, 2, 3
HANDOVER_WAIT, SEEK_WAIT = 10.0, 5.0


class UpnpError(Exception):
    def __init__(self, code, text):
        super().__init__(f"UPnP error {code}: {text}")
        self.code = code


def local(tag):
    return tag.rsplit("}", 1)[-1]


def leaves(xml):
    return {local(e.tag): e.text or "" for e in ET.fromstring(xml).iter() if len(e) == 0}


def search(port, host="127.0.0.1", window=3.0):
    """The real one multicasts. This sends the same packets straight to the speaker."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for target in ("urn:schemas-upnp-org:device:MediaRenderer:1", AVT):
        s.sendto((f"M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: {target}\r\n\r\n").encode(), (host, port))
    found, end = [], time.time() + window
    while time.time() < end:
        s.settimeout(max(0.001, end - time.time()))
        try:
            reply = s.recv(8192).decode()
        except TimeoutError:
            break
        for line in reply.splitlines():
            if line.upper().startswith("LOCATION:") and line[9:].strip() not in found:
                found.append(line[9:].strip())
    return found


class Device:
    def __init__(self, location):
        root = ET.fromstring(urllib.request.urlopen(location, timeout=3).read())
        dev = next(e for e in root.iter() if local(e.tag) == "device")
        own = {local(e.tag): (e.text or "").strip() for e in dev}
        self.udn, self.name, self.model = own["UDN"], own["friendlyName"], own["modelName"]
        self.control, self.event, self.scpd = {}, {}, {}
        for sv in (e for e in dev.iter() if local(e.tag) == "service"):
            f = {local(e.tag): e.text.strip() for e in sv}
            for d, key in ((self.control, "controlURL"), (self.event, "eventSubURL"), (self.scpd, "SCPDURL")):
                d[f["serviceType"]] = urllib.parse.urljoin(location, f[key])

    def volume_max(self):
        root = ET.fromstring(urllib.request.urlopen(self.scpd[RC], timeout=3).read())
        for v in (e for e in root.iter() if local(e.tag) == "stateVariable"):
            f = {local(e.tag): e.text for e in v.iter()}
            if f["name"] == "Volume":
                return int(f["maximum"])
        return None

    def soap(self, service, action, **args):
        body = "".join(f"<{k}>{html.escape(str(v), quote=True)}</{k}>" for k, v in args.items())
        env = ('<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"'
               ' s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
               f'<s:Body><u:{action} xmlns:u="{service}">{body}</u:{action}></s:Body></s:Envelope>')
        rq = urllib.request.Request(self.control[service], env.encode(), {
            "Content-Type": "text/xml; charset=utf-8", "SOAPAction": f'"{service}#{action}"'})
        try:
            return leaves(urllib.request.urlopen(rq, timeout=60).read())
        except urllib.error.HTTPError as e:
            f = leaves(e.read())
            raise UpnpError(int(f.get("errorCode", e.code)), f.get("errorDescription", "")) from None

    def avt(self, action, **args):
        return self.soap(AVT, action, InstanceID=0, **args)


def didl(url, title, seconds):
    e = html.escape
    clock = f"{seconds // 3600}:{seconds % 3600 // 60:02}:{seconds % 60:02}"
    return ('<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org/dc/elements/1.1/"'
            ' xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/"><item id="1" parentID="0" restricted="1">'
            f'<dc:title>{e(title)}</dc:title><upnp:artist>Artist</upnp:artist><upnp:album>Album</upnp:album>'
            '<upnp:class>object.item.audioItem.musicTrack</upnp:class>'
            '<res protocolInfo="http-get:*:*:DLNA.ORG_OP=01;DLNA.ORG_FLAGS=01700000000000000000000000000000"'
            f' duration="{clock}">{e(url)}</res></item></DIDL-Lite>')


def as_seconds(clock):
    m = re.fullmatch(r"(\d+):(\d\d):(\d\d)(\.\d+)?", (clock or "").strip())
    return int(m[1]) * 3600 + int(m[2]) * 60 + int(m[3]) if m and int(m[2]) < 60 and int(m[3]) < 60 else None


class Events:
    """UpnpEvents.kt: a listener that takes the Master volume out of LastChange."""

    def __init__(self, device, on_volume):
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.bodies, self.on_volume = [], on_volume
        threading.Thread(target=self.run, daemon=True).start()
        self.url = device.event[RC]
        rq = urllib.request.Request(self.url, method="SUBSCRIBE", headers={
            "CALLBACK": f"<http://127.0.0.1:{self.sock.getsockname()[1]}/>", "NT": "upnp:event", "TIMEOUT": "Second-300"})
        with urllib.request.urlopen(rq, timeout=5) as r:
            self.sid, self.granted = r.headers["SID"], r.headers["TIMEOUT"]

    def run(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            data = b""
            while b"\r\n\r\n" not in data:
                data += c.recv(4096)
            head, body = data.split(b"\r\n\r\n", 1)
            n = int(re.search(rb"(?i)content-length: *(\d+)", head)[1])
            while len(body) < n:
                body += c.recv(4096)
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
            c.close()
            self.bodies.append((head.decode(), body.decode()))
            change = leaves(body)["LastChange"]
            for attrs in re.findall(r"<(?:\w+:)?Volume\b([^>]*)>", change):
                if re.search(r'\bchannel\s*=\s*"Master"', attrs, re.I):
                    self.on_volume(int(re.search(r'\bval\s*=\s*"(\d+)"', attrs)[1]))
                    break


class Tempus:
    """UpnpPlayer.kt. `log` collects what the listener of the app would notice."""

    def __init__(self, device, queue):
        self.device, self.playlist = device, queue      # [(url, title, seconds)]
        self.index = 0
        self.play_when_ready = False
        self.state = "IDLE"
        self.position, self.position_at = 0.0, 0.0
        self.high_water = 0.0
        self.duration = None
        self.renderer_url = self.next_sent_for = self.handed_over_url = None
        self.handed_over_at = self.seek_sent_at = 0.0
        self.renderer_started, self.started_readings, self.polls_before_start = False, 0, 0
        self.stopped_at_end_polls = 0
        self.pending_seek = None
        self.error = None
        self.polling = False
        self.volume = None
        self.readings, self.log = [], []
        self.lock = threading.RLock()                   # the single worker thread
        self.t0 = time.time()
        self.events = Events(device, self.heard)
        self.released = False
        threading.Thread(target=self.poll_loop, daemon=True).start()

    def note(self, text):
        self.log.append((round(time.time() - self.t0, 1), text))

    def heard(self, v):
        self.volume = v

    # ---- commands
    def start(self, index=0, seek_to=0.0):
        with self.lock:
            self.index, self.play_when_ready = index, True
            self.load_current(seek_to)

    def pause(self):
        with self.lock:
            allowed = self.device.avt("GetCurrentTransportActions").get("Actions", "")
            if not allowed or "Pause" in allowed.split(","):
                self.device.avt("Pause")
            else:
                self.device.avt("Stop")
            self.set_position(self.position_now())
            self.play_when_ready = False

    def resume(self):
        with self.lock:
            self.play()
            self.play_when_ready = True
            self.state = "READY" if self.renderer_started else "BUFFERING"
            self.renderer_started, self.polls_before_start, self.started_readings = False, 0, 0
            if self.pending_seek is not None:
                s, self.pending_seek = self.pending_seek, None
                self.seek_once_started(s)
            self.position_at = time.time()
            self.send_next()
            self.polling = True

    def seek(self, seconds):
        with self.lock:
            taken = (self.seek_once_started(seconds) if self.play_when_ready and not self.renderer_started
                     else self.seek_when_playing(seconds))
            if taken:
                self.set_position(seconds)
                self.high_water = seconds
            return taken

    def skip_to(self, index):
        with self.lock:
            self.index = index
            self.set_position(0)
            self.load_current(0)

    def set_volume(self, v):
        self.device.soap(RC, "SetVolume", InstanceID=0, Channel="Master", DesiredVolume=v)

    def release(self):
        self.released, self.polling = True, False

    # ---- UpnpControlPoint.play: 501 and 701 are asked once more
    def play(self):
        for attempt in (1, 2):
            try:
                self.device.avt("Play", Speed=1)
                return
            except UpnpError as e:
                if e.code not in (501, 701) or attempt == 2:
                    raise
                self.note(f"play refused with {e.code}")
                time.sleep(1)

    # ---- the rest follows the Kotlin
    def current(self):
        return self.playlist[self.index]

    def next_index(self):
        return self.index + 1 if self.index + 1 < len(self.playlist) else None

    def set_position(self, s):
        self.position, self.position_at = s, time.time()

    def bar_ceiling(self):
        return self.duration - 0.001 if self.duration else 1e12

    def position_now(self):
        running = self.state == "READY" and self.play_when_ready
        return min(self.position + (time.time() - self.position_at if running else 0), self.bar_ceiling())

    def load_current(self, seek_to):
        url, title, seconds = self.current()
        self.error = self.pending_seek = self.next_sent_for = None
        self.stopped_at_end_polls = 0
        self.renderer_started, self.polls_before_start, self.started_readings = False, 0, 0
        self.high_water = 0.0
        self.duration = seconds
        self.state = "BUFFERING"
        restart = url == self.renderer_url
        try:
            if restart:
                self.seek_when_playing(seek_to)
            else:
                self.device.avt("SetAVTransportURI", CurrentURI=url, CurrentURIMetaData=didl(url, title, seconds))
                self.renderer_url = self.handed_over_url = url
                self.handed_over_at = time.time()
            if self.play_when_ready:
                self.play()
        except UpnpError as e:
            self.fail(str(e))
            return
        self.note(f"loaded {title}")
        if not restart and seek_to > 0:
            self.seek_when_playing(seek_to, after_play=True)
        self.position_at = time.time()
        self.send_next()
        if not self.play_when_ready:
            self.state = "READY"
        self.polling = self.play_when_ready

    def seek_when_playing(self, s, after_play=False):
        if not self.play_when_ready:
            self.pending_seek = s
            return True
        return self.seek_once_started(s) if after_play else self.seek_or_keep(s)

    def seek_once_started(self, s):
        end = time.time() + SEEK_WAIT
        while time.time() < end and self.device.avt("GetTransportInfo")["CurrentTransportState"] != "PLAYING":
            time.sleep(0.2)
        return self.seek_or_keep(s)

    def seek_or_keep(self, s):
        self.seek_sent_at = time.time()
        s = int(s)
        try:
            self.device.avt("Seek", Unit="REL_TIME", Target=f"{s // 3600:02}:{s % 3600 // 60:02}:{s % 60:02}")
            return True
        except UpnpError as e:
            self.note(f"seek refused with {e.code}")
            return False

    def send_next(self):
        if not self.play_when_ready or self.next_index() is None:
            return
        url, title, seconds = self.playlist[self.next_index()]
        if url == self.current()[0]:
            return
        try:
            self.device.avt("SetNextAVTransportURI", NextURI=url, NextURIMetaData=didl(url, title, seconds))
            self.next_sent_for = url
        except UpnpError:
            self.next_sent_for = None
            self.note("next refused, queue will gap")

    def fail(self, reason):
        self.error, self.play_when_ready, self.polling = reason, False, False
        self.device.avt("Stop")
        self.renderer_url = None
        self.note(f"ERROR {reason}")

    def poll_loop(self):
        while not self.released:
            if self.polling:
                with self.lock:
                    if self.polling:
                        try:
                            self.read_remote_state()
                        except OSError:         # the scenario is over and the speaker is gone
                            return
            time.sleep(POLL)

    def read_remote_state(self):
        try:
            sent = time.time()
            position = self.device.avt("GetPositionInfo")
            arrived = time.time()
            transport = self.device.avt("GetTransportInfo")
        except UpnpError as e:
            if e.code == 716 and self.play_when_ready:
                self.fail(f"716 could not play {self.current()[1]}")
            return
        state, uri = transport["CurrentTransportState"], position["TrackURI"]
        self.readings.append((round(sent - self.t0, 2), state, as_seconds(position["RelTime"]), uri))
        if self.handed_over_url:
            if uri and uri != self.handed_over_url and time.time() - self.handed_over_at <= HANDOVER_WAIT:
                return
            self.handed_over_url = None
        bar = self.position_now()
        played = self.high_water = max(bar, self.high_water)
        length = self.current()[2] or self.duration or 0
        end = min(length, self.duration) if self.duration else length
        d = as_seconds(position["TrackDuration"])
        if d:
            self.duration = d
        self.take_reading(as_seconds(position["RelTime"]), sent, arrived)
        if state not in ("STOPPED", "NO_MEDIA_PRESENT"):
            if uri:
                self.renderer_url = uri
            if self.follow_renderer(uri, played, length, end):
                return
        if state in ("PLAYING", "PAUSED_PLAYBACK"):
            if self.state != "READY":
                self.position_at = time.time()
            self.stopped_at_end_polls = 0
            if not self.renderer_started:
                self.started_readings += 1
                if self.started_readings >= STARTED_READINGS:
                    self.renderer_started = True
            if self.renderer_started:
                self.state = "READY"
        elif state == "TRANSITIONING":
            if self.state == "READY" and self.play_when_ready:
                self.set_position(self.position_now())
            self.state = "BUFFERING"
        else:
            self.on_remote_stopped(played, length, end, bar)

    def take_reading(self, reading, sent, arrived):
        if reading is None or reading >= (self.duration or 1e12):
            return
        if sent - self.seek_sent_at < POLL and abs(reading - self.position_now()) >= REBASE:
            return
        if self.state != "READY" or not self.play_when_ready:
            self.set_position(reading)
            return
        here = self.position_now()
        if abs(reading - here) < REBASE:
            self.set_position(here)
            return
        self.note(f"bar jumped from {here:.1f} to {reading}")
        self.position, self.position_at = reading, (sent + arrived) / 2

    @staticmethod
    def counts(played, length):
        return length > 0 and (played >= length - POLL or played >= length / 2)

    def follow_renderer(self, uri, played, length, end):
        if not uri or uri == self.current()[0]:
            return False
        urls = [e[0] for e in self.playlist]
        nxt = self.next_index()
        actual = nxt if nxt is not None and urls[nxt] == uri else urls.index(uri) if uri in urls else -1
        if actual >= 0:
            self.note(f"advanced to {self.playlist[actual][1]}" + ("" if self.counts(played, length) else " (not counted as played)"))
            self.index = actual
            self.duration = self.current()[2]
            self.renderer_started, self.polls_before_start, self.started_readings = False, 0, 0
            self.stopped_at_end_polls, self.high_water = 0, 0.0
            self.set_position(0)
            self.send_next()
            return True
        if not self.play_when_ready:
            return False
        self.note("renderer is on a track that is not in the queue, loading ours again")
        self.load_current(0)
        return True

    def on_remote_stopped(self, played, length, end, bar):
        self.started_readings = 0
        if not self.play_when_ready:
            self.renderer_url, self.state = None, "IDLE"
            return
        if not self.renderer_started:
            self.polls_before_start += 1
            if self.polls_before_start > MAX_POLLS_BEFORE_START:
                self.fail("stopped before it started")
            return
        self.renderer_url = None
        if end > 0 and played < end - END_WINDOW:
            self.set_position(bar)
            self.play_when_ready, self.polling, self.state = False, False, "IDLE"
            self.note("somebody stopped the speaker")
            return
        if self.next_sent_for and self.next_sent_for != self.current()[0] and self.stopped_at_end_polls < MAX_POLLS_AWAITING_HANDOVER:
            self.stopped_at_end_polls += 1
            return
        self.stopped_at_end_polls = 0
        if self.next_index() is not None:
            self.index = self.next_index()
            self.set_position(0)
            self.note(f"stop at the end, going on with {self.current()[1]}")
            self.load_current(0)
        else:
            self.play_when_ready = self.polling = False
            self.state = "ENDED" if self.counts(played, length) else "IDLE"
            self.note("queue ended")
