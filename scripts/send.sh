#!/usr/bin/env bash
# Send one line to the device through the running serial bridge.
exec > "$(dirname "$0")/../logs/cmd.fifo"; echo "$*"
