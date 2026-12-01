# esp32-internet-radio

Internet radio on a LilyGO T-Display with a PCM5102 I2S DAC.

> **Status: plays on the bench.** 6 stations stream without underruns; encoder,
> buttons, the display UI and Wi-Fi setup from a phone work.
> Not yet run for hours; updates go over USB.

## Hardware

| | |
|---|---|
| Board | LilyGO T-Display (FCC ID 2ASYE-T-DISPLAY) |
| Chip | ESP32-D0WDQ6 rev v3.0, dual core 240 MHz, **no PSRAM** |
| Flash | 16 MB |
| Display | ST7789 135×240 on GPIO 19/18/5/16/23, backlight 4 |
| Buttons | GPIO 0, GPIO 35 |
| DAC | PCM5102 module (WCMCU-5102): BCK=26, LRCK=25, DIN=22 |
| Encoder | A=GPIO17, B=GPIO33, push=GPIO21 (active low), powered from GPIO2; 1 detent = 2 edges |
| USB bridge | CH9102 `1a86:55d4` → `/dev/ttyACM0` |

## Stack

ESP-IDF v5.5.5, built in the `espressif/idf:v5.5.5` container so the toolchain is
pinned and nothing is installed on the host.

- **Decoding:** Espressif `esp_audio_codec` (MP3, AAC/HE-AAC, FLAC, OGG…), the
  optimised decoders ESP-ADF uses, without ADF's weight.
- **Encoder:** PCNT hardware quadrature counter with glitch filter — counts
  steps in silicon, so no lost or phantom steps when the CPU is busy decoding.
- **Cores:** audio decode + I2S on core 1, Wi-Fi/HTTP/UI on core 0.

## Controls

Encoder: turn = browse stations (tunes 0.7 s after the knob stops), click =
pause / play (acted on 0.35 s later, to tell it from a double click), double
click = open the clock (below), long press = open / close setup (stations and
Wi-Fi; a click also closes it). Left/right buttons (GPIO0/35) = previous/next
station. Volume is the amplifier's physical knob; the digital
volume stays at 100%.

Screen (landscape, rotated 180°): station number and state with Wi-Fi bars,
station name, track title wrapped to 3 lines, stream format.

## Clock and weather

Double-clicking the knob opens a clock screen: big time, date, and the
current weather (temperature, condition, today's high / low, wind). Turning
the knob there sets the screen brightness; any click leaves and the radio resumes. Like setup, it stops playback, so the time
(SNTP) and weather (Open-Meteo over plain http, refreshed every 10 minutes)
are fetched by a small task that exists only while the clock is open and
costs no RAM while the radio plays. The time zone, including daylight saving,
comes from the weather reply and is remembered. The place is set on the
**Location** tab of the setup pages: "Use my location" (browsers only give the
exact position to https pages, so this falls back to the place of the phone's
internet address), a city search, or typed coordinates. Console: `clock`,
`loc [lat lon [name]]`.

## Colors

The **Colors** tab of the setup pages sets a color for each of the 12 screen
elements (background, station number and name, track title, status, details,
Wi-Fi bars, clock digits / colon, temperature, condition), with a live preview,
a few presets and a reset, plus the screen brightness (applied at once). They are stored in NVS (`/api/colors`) and the
screen redraws when you press Apply.

## Setup from a phone

A long press opens the setup pages; playback stops while they are open (the
web server needs the stream's memory) and resumes when setup closes.

- **Connected to Wi-Fi:** the pages run on the home network; the screen shows
  the radio's address (e.g. `192.168.1.57`) to open from a phone on the same
  network. The **Stations** tab lists the radio's stations with ↑ ↓ ✕, a form
  to add your own (name + `http://` stream URL, up to 40 stations), and a
  catalog of 122 checked MP3 stations with search and genre filters: ▶ listens
  on the phone, "+ Add to radio" adds one. The **Wi-Fi** tab is
  the same form as below.
- **Not connected:** the setup access point described below.

The page and the catalog are static files in `web/`, embedded in the firmware
(flash, not RAM); the page edits the list through a small JSON API
(`/api/stations`, `/api/add`, `/api/edit`, `/api/loc`). Stations live in their own small NVS partition (`stations`, 64 KB) and are read
one at a time, so the list costs no RAM while playing. The first boot seeds 6
default stations.

## Wi-Fi

The radio remembers up to 5 networks (most recently used first) and joins the
strongest one in range. A network is saved only after it connects. When none of
them works for ~30-60 s, or on a long press, it opens the setup access point
`Radio-Setup`; the screen shows its password (new 8 digits each time) and
`192.168.4.1`. Phones open the form as a sign-in page (the Stations tab is
there too): networks in range, a
field for a hidden one, the password, and the saved list with "forget". While no
phone is connected the radio keeps looking for saved networks and closes the
setup by itself. The web server and DNS run only while setup is open, so they
cost no memory while streaming.

## Console

Over the UART (through the bridge): `wifi [list|scan|setup|close|forget <ssid>|<ssid> <pass>]`, `play [n|url]`, `stop`, `list`,
`vol [0-100]` (testing only), `stat [period]`, `tone [hz] [ms]`, `i2spins <bck> <ws> <dout>`,
`lcd <swap> <mx> <my> <gx> <gy>`, `log <tag> <level>`, `tasks`, `reboot`. While playing, a `STAT` line every 10 s shows
buffer fill, input kbps, decoder CPU, underruns, decode errors and heap.

## Development loop

```bash
scripts/idf.sh tools/gpio-probe build      # build any IDF project in the container
scripts/idf.sh . build                     # the radio firmware
scripts/flash.sh .                         # flash it (pauses the bridge)
/usr/bin/python3 tools/serial_bridge.py &  # keep the port open, log everything
tail -f logs/serial.log                    # watch the device
scripts/send.sh '!reset'                   # reset the board / send console commands
```

The serial port needs the `dialout` group. `/usr/bin/python3` is used because
it has pyserial.
