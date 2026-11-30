#!/bin/sh
# Upload the built firmware over Wi-Fi.
#   scripts/ota.sh [host]          default host: radio.local
# The key is read from .ota-key (gitignored); put the same key on the device once
# with `scripts/send.sh "otakey $(cat .ota-key)"`.
set -eu
cd "$(dirname "$0")/.."
host=${1:-radio.local}
bin=build/esp32-internet-radio.bin
[ -f .ota-key ] || { echo "no .ota-key; create one: head -c 24 /dev/urandom | base64 | tr -d '/+=' > .ota-key" >&2; exit 1; }
[ -f "$bin" ] || { echo "build first: scripts/idf.sh . build" >&2; exit 1; }
echo "uploading $bin ($(wc -c < "$bin") bytes) to $host"
curl --fail-with-body -sS --max-time 180 -H "X-OTA-Key: $(cat .ota-key)" \
     --data-binary "@$bin" -H "Content-Type: application/octet-stream" "http://$host/ota"
