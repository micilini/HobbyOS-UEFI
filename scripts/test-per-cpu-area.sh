#!/usr/bin/env bash
set -Eeuo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"
export PYTHONDONTWRITEBYTECODE=1
export HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks
export CONCURRENCY_VALIDATION_CONTRACT=functional-regression
export PER_CPU_PREEMPTION_CONTRACT=per-cpu-preemption
exec python3 -B scripts/per-cpu-area.py "$@"
