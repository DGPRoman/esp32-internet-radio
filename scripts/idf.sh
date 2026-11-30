#!/usr/bin/env bash
# Run idf.py inside the pinned ESP-IDF container. Usage: scripts/idf.sh <project-dir> <idf.py args...>
set -euo pipefail
dir=$(realpath "$1"); shift
exec docker run --rm -v "$dir":/project -w /project -u "$(id -u):$(id -g)" -e HOME=/tmp \
  espressif/idf:v5.5.5 idf.py "$@"
