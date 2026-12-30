#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
python3 -B scripts/test-memory-page-counts.py
exec python3 -B scripts/per-cpu-allocator-host.py "$@"
