#!/usr/bin/env bash
# Build the single-file Linux executable: dist/deskcast-host
set -euo pipefail
cd "$(dirname "$0")/.."
PY="python3"
if [ -x ".venv/bin/python" ]; then PY=".venv/bin/python"; fi
"$PY" -m PyInstaller --noconfirm --clean --onefile \
  --name deskcast-host \
  --add-data "deskcast_host/web:deskcast_host/web" \
  --add-data "assets:assets" \
  deskcast_main.py
echo "Built: $(pwd)/dist/deskcast-host"
