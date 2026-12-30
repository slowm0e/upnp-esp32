# Tempus speaker

Turns an ESP32-S3 board and a PCM5102A DAC into a network speaker for [Tempus](https://github.com/eddyizm/tempus)
with any Subsonic server, music and podcasts alike. The phone tells the speaker what to play, and the
speaker fetches it from the server itself.

It is a small UPnP renderer in plain C: no UPnP library, no AirPlay, no Bluetooth. It plays **MP3 only**
and asks the server to convert everything else.

> **Status:** the logic is tested on a computer against a port of Tempus's own UPnP code. It has not
> been run on a board yet, and other UPnP apps have not been tried. Do the first tests below before connecting speakers you care about.

## Parts and wiring

ESP32-S3 DevKitC-1 (N8R2) and the yellow PCM5102 board with RCA sockets, 48 × 48 mm.

| DAC | ESP32-S3 | |
|---|---|---|
| VCC | 5V | the board needs 5 V, 3.3 V is not enough |
| GND, both | GND | |
| LRCK | GPIO 14 | |
| DATA | GPIO 13 | |
| BCK | GPIO 12 | |

The five ESP32 pins sit side by side at the USB end of the board: 12, 13, 14, 5V, GND.

Leave the FMT jumper on **I2S**. This DAC board has no mute pin, so the firmware sends silence from the
moment it starts and fades every start, stop and pause.

**Power.** On the common clone of the DevKitC-1 the 5V pin gives no voltage from USB until the two pads
marked **IN-OUT** are bridged.

- With a separate 5 V supply: leave IN-OUT open, and feed the 5V pin and the DAC's VCC from it.
- With USB only: bridge IN-OUT, and never connect another 5 V supply at the same time.

With a mains module (such as a Mean Well IRM-05-5): fuse the live wire where it enters the box, use a
closed plastic box, and **unplug it before connecting USB or touching anything inside**.

## Install

1. Open the flasher page (`https://<you>.github.io/upnp-esp32/`) in Chrome or Edge on a computer.
2. Connect the board with a USB-C data cable, press **Install**, and enter the Wi-Fi password when asked.
3. Open the speaker's page, `http://esp-speaker.local/`, and give it a name.

Later updates go over Wi-Fi: upload `tempus-speaker-update.bin` on the speaker's page. If a new version
does not get online, the next restart goes back to the old one.

## First tests

Use headphones or a cheap speaker on the DAC, not the good ones.

1. Press **Test tone** on the speaker's page. It is quiet: 20 dB below music at the same volume.
2. Play a track from Tempus. Try pause, seek, skip and the volume.
3. Let two tracks play into each other, and stop in the middle of one.
4. While music plays, read the bottom of the page. **Decoder** should stay well below 100 %.
5. Switch the Wi-Fi off for ten seconds. The music should carry on.

Then turn the active speakers' sensitivity down, start at volume 30, and switch them on last and off first.

## Settings

On the speaker's page. They are kept in the board's flash.

| Setting | Default | |
|---|---|---|
| Name | ESP Speaker | shown in Tempus; also makes the address, `Køkken` → `koekken.local` |
| Music server address | empty | on your own network, such as `http://192.168.1.10:4747`. **Required when Tempus uses https**, which this speaker cannot do |
| Channels | stereo | stereo, mono, left or right |
| Volume after power-on | 30 | |
| Highest volume allowed | 100 | |
| MP3 quality | 192 kbps | |
| Format | always MP3 | or as the phone asks. Anything that is not MP3 is still converted |

The defaults and the pins can be changed at build time in `idf.py menuconfig` → *Tempus speaker*. A DAC with
an XSMT pin can use `TS_PIN_MUTE`.

There is no password on the page: anyone on your network can change the settings and the volume.
The music, and the login token in its address, travel over plain http on your network.

## Build

GitHub builds every push and publishes the flasher page. Once, in the repository's settings, set
**Pages → Source** to **GitHub Actions**. On a free account the repository has to be public for that.

With ESP-IDF 5.5 installed: `idf.py build flash monitor`.

## How it is put together

| | |
|---|---|
| `components/core/` | Everything that decides something. Plain C and POSIX, runs on a computer too |
| `player.c` | Fetches, buffers, decodes, plays, and counts samples to know the position |
| `soap.c`, `gena.c`, `desc.c`, `discovery.c` | UPnP: actions, events, descriptions, being found |
| `stream_url.c` | Turns the URL from Tempus into the one to fetch |
| `main/` | The ESP32: I2S, Wi-Fi, web server, updates, setup over USB |
| `test/` | Stand-ins for Tempus and for two kinds of server, and the scenarios. `make -C test` |

Things worth knowing before changing something:

- **`RelTime` must be true.** Tempus decides from it whether a track ended or somebody pressed stop.
  After the end it stays at the end.
- **`TrackURI` is always the URL Tempus sent**, never the rewritten one.
- **A failed fetch is reported as error 716 on `GetPositionInfo`.** Tempus then tries the server's IP
  address, or shows a clear message.
- **Tempus shows a volume control only after the first volume event**, so `gena.c` is not optional.
- **Servers ignore `timeOffset` for an MP3 they send unconverted.** The player notices this from the
  length and seeks by byte range instead. In a file with a variable bitrate that is approximate.
- **A server may answer a request for MP3 with something else.** gonic sends every file below
  `maxBitRate` as it is, so a small AAC podcast arrives as AAC. The player then asks again without
  `maxBitRate`, which leaves the server no choice but to convert.
- The model name must not be one that Tempus treats specially, such as `Kodi`.

## Licences

`components/minimp3/minimp3.h` is by lieff, CC0. The flasher page uses
[ESP Web Tools](https://github.com/esphome/esp-web-tools), Apache 2.0.
