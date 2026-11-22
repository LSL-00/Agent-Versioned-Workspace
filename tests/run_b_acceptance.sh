#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$ROOT_DIR/build/core"
STAMP="$(date -u +%Y%m%d-%H%M%S)"
OUT_DIR="${1:-$ROOT_DIR/results/b-acceptance-$STAMP}"
mkdir -p "$OUT_DIR"

echo "=== [1/4] Building Member B core (C++20 + SQLite 3.54.1) ==="
bash "$ROOT_DIR/src/core/build.sh" "$BUILD_DIR"

echo "=== [2/4] Running C++ unit & WorkspaceBackend contract suite ==="
"$BUILD_DIR/core_unit_tests" | tee "$OUT_DIR/unit_tests.txt"

echo "=== [3/4] Running external SIGKILL crash-recovery fault-injection suite ==="
python3 -B "$ROOT_DIR/tests/b_fault_recovery_truth.py" \
    --cli "$BUILD_DIR/proj62_core" \
    --output "$OUT_DIR/fault_recovery.json"

echo "=== [4/4] Running storage, performance & scaling benchmark ==="
python3 -B "$ROOT_DIR/tests/b_storage_and_perf_bench.py" \
    --root "$ROOT_DIR" \
    --build-dir "$BUILD_DIR" \
    --files 1000 --size 4096 --repeats 3 \
    --output "$OUT_DIR/benchmark.json"

echo "=== Member B acceptance complete: $OUT_DIR ==="
