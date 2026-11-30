# esp32-internet-radio

Internet radio on a LilyGO T-Display with a PCM5102 I2S DAC.

> **Status: plays on the bench.** 6 stations stream without underruns; encoder,
> buttons, the display UI, battery level and OTA updates work. Not yet run for
> hours, no web UI.

## Hardware

| | |
|---|---|
| Board | LilyGO T-Display (FCC ID 2ASYE-T-DISPLAY) |
| Chip | ESP32-D0WDQ6 rev v3.0, dual core 240 MHz, **no PSRAM** |
| Flash | 16 MB |
| Display | ST7789 135×240 on GPIO 19/18/5/16/23, backlight 4 |
| Buttons | GPIO 0, GPIO 35 |
| DAC | PCM5102 module (WCMCU-5102): BCK=26, LRCK=25, DIN=22 |
| Battery | GPIO34 via the on-board 1:2 divider, enabled by GPIO14 |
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
pause / play, long press = print stats. Left/right buttons (GPIO0/35) =
previous/next station. Volume is the amplifier's physical knob; the digital
volume stays at 100%.

Screen (landscape, rotated 180°): station number and state with Wi-Fi bars,
station name, track title wrapped to 3 lines, stream format. Battery: percent and
icon, or `USB` when the rail is above any LiPo voltage (USB/charger).

## Console

Over the UART (through the bridge): `wifi <ssid> <pass>`, `play [n|url]`, `stop`,
`vol [0-100]` (testing only), `list`, `stat [period]`, `tone [hz] [ms]`, `i2spins <bck> <ws> <dout>`,
`lcd <swap> <mx> <my> <gx> <gy>`, `bat`, `otakey [key]`, `log <tag> <level>`, `tasks`, `reboot`. While playing, a `STAT` line every 10 s shows
buffer fill, input kbps, decoder CPU, underruns, decode errors and heap.

## Updates over Wi-Fi

The radio answers on `http://radio.local/` (mDNS) with its version and running
partition. `POST /ota` takes a raw app image and needs the header `X-OTA-Key`;
with no key stored OTA is off. Images from another project are refused, and the
bootloader rolls back unless the new firmware stays up on Wi-Fi for 30 s.

```bash
head -c 24 /dev/urandom | base64 | tr -d '/+=' > .ota-key   # once; gitignored
scripts/send.sh "otakey $(cat .ota-key)"                     # once, over USB
scripts/idf.sh . build && scripts/ota.sh                      # every update
```

The bridge redacts `otakey` and `wifi` arguments from `logs/serial.log`. A
bootloader change (sdkconfig) still needs `scripts/flash.sh` over USB.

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
