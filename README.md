# upnp-esp32

Turns an ESP32-S3 board and a PCM5102A DAC into a UPnP AV speaker. An app on the phone tells the speaker
what to play, and the speaker fetches it by itself: music, podcasts, audiobooks.

It is a small UPnP renderer in plain C: no UPnP library, no AirPlay, no Bluetooth. It plays **MP3**, and
**FLAC** up to 24 bit and 48 kHz. A Subsonic server is asked to convert everything else to MP3.

| App | Tried on a real board |
|---|---|
| [Tempus](https://github.com/eddyizm/tempus), with a [gonic](https://github.com/sentriz/gonic) server | MP3, FLAC, podcasts, seek, volume |
| [BubbleUPnP](https://bubblesoftapps.com/bubbleupnp/), with files on the phone | FLAC, seek, going on to the next track |

Other UPnP AV apps may work, but nothing is promised. If one does not, or if it does, an issue is welcome,
and so is a pull request.

> Do the first tests below before connecting speakers you care about.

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

1. Open the [flasher page](https://slowm0e.github.io/upnp-esp32/) in Chrome or Edge on a computer.
2. Connect the board with a USB-C data cable, in the socket **furthest from pins 12, 13 and 14**, press **Install**, and enter the Wi-Fi password when asked.
3. Open the speaker's page, `http://esp-speaker.local/`, and give it a name.

Later updates go over Wi-Fi: upload `upnp-esp32-s3.bin` on the speaker's page. If a new version
does not get online, the next restart goes back to the old one.

## First tests

Use headphones or a cheap speaker on the DAC, not the good ones.

1. Press **Test tone** on the speaker's page. It is quiet: 20 dB below music at the same volume.
2. Play something from the app. Try pause, seek, skip and the volume.
3. Let two tracks play into each other, and stop in the middle of one.
4. While music plays, look at **System** on the page. **CPU (Decoder, DSP)** was 18 % for FLAC in CD quality, and
   **Dropouts** should stay at 0.
5. Switch the Wi-Fi off for ten seconds. The music should carry on.

Then turn the active speakers' sensitivity down, start at volume 30, and switch them on last and off first.

## Settings

On the speaker's page. They are kept in the board's flash.

| Setting | Default | |
|---|---|---|
| UPnP AV name | ESP Speaker | shown in the apps; also makes the address, `Køkken` → `koekken.local` |
| DSP | stereo | stereo, or mono for a single speaker |
| Loudness | off | bass +6 dB (shelf at 100 Hz) and treble +3 dB (shelf at 8 kHz), with stereo and mono. The volume then stops at −9 dB, about 78 on the scale, so the bass cannot clip |
| Volume after power-on | 30 | |
| Highest volume allowed | 100 | |
| Format | original | **Original** plays MP3 and FLAC files as they are. FLAC takes good Wi-Fi, about 1 Mbit/s: where that is missing, choose **MP3**. **Phone** is what the app asks for. This is for Subsonic servers; from others the speaker takes what it gets |
| MP3 quality | 192 | 128, 192 or 320 kbps, for audio the server converts |
| Subsonic server | empty | its address on your own network, such as `http://192.168.1.10:4747`. The page shows this only when the app uses an **https** address, which the speaker cannot open |
| IP address | automatic | or a fixed one. If the router does not answer on a fixed address, the speaker takes one from the router instead, so a typing error cannot lock you out |

The defaults and the pins can be changed at build time in `idf.py menuconfig` → *UPnP speaker*. A DAC with
an XSMT pin can use `SPEAKER_PIN_MUTE`.

There is no password on the page: anyone on your network can change the settings and the volume.
The music, and the login token in its address, travel over plain http on your network.

## Build

GitHub builds every push and publishes the flasher page. Once, in the repository's settings, set
**Pages → Source** to **GitHub Actions**. On a free account the repository has to be public for that.

With ESP-IDF 5.5 installed: `idf.py build flash monitor`.

The version number is in `version.txt`. The speaker's page and the flasher page both show it.

## How it is put together

| | |
|---|---|
| `components/core/` | Everything that decides something. Plain C and POSIX, runs on a computer too |
| `flac.c` | The FLAC decoder, one frame at a time |
| `fetch.c` | Gets a track from the server, in the right format and from the right place |
| `decode.c` | Turns it into samples, from one track to the next without a gap |
| `loudness.c` | The bass and treble filters |
| `player.c` | Play, pause, stop and volume, the output, and counting samples to know the position |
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
- **A FLAC frame carries its own sample number.** A seek guesses a place in the file, reads which frame is
  there, and closes in on the right one. What is left is decoded and dropped, so it is exact.
- **Without a length from the phone** (podcasts) the speaker works it out from the file, or Tempus shows no
  time bar.
- The model name must not be one that Tempus treats specially, such as `Kodi`.

## Licences

`components/minimp3/minimp3.h` is by lieff, CC0. The flasher page uses
[ESP Web Tools](https://github.com/esphome/esp-web-tools), Apache 2.0.
