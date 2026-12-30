#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
export HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks
export DEVICE_MAPPING_CACHE_CONTRACT=device-mapping-cache
export PYTHONDONTWRITEBYTECODE=1
exec python3 -B scripts/device-mapping-cache.py "$@"
