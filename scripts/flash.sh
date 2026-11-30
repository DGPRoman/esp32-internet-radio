#!/usr/bin/env bash
# Flash an IDF project's build output. Usage: scripts/flash.sh <project-dir>
# Pauses the serial bridge while esptool owns the port.
set -euo pipefail
root=$(dirname "$(realpath "$0")")/..
build=$(realpath "$1")/build
touch "$root/logs/.pause"; trap 'rm -f "$root/logs/.pause"' EXIT
sleep 0.5
cd "$build"
sg dialout -c "/usr/bin/python3 $HOME/.platformio/packages/tool-esptoolpy/esptool.py --chip esp32 -p /dev/ttyACM0 -b 921600 --before default_reset --after hard_reset write_flash @flash_args"
