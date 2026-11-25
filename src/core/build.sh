#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${1:-$ROOT_DIR/build/core}"
mkdir -p "$BUILD_DIR"

CC="${CC:-cc}"
CXX="${CXX:-c++}"
SQLITE_SRC="$ROOT_DIR/third_party/sqlite/sqlite3.c"
SQLITE_HDR="$ROOT_DIR/third_party/sqlite/sqlite3.h"
SQLITE_OBJ="$BUILD_DIR/sqlite3.o"
STAMP_FILE="$BUILD_DIR/sqlite3.stamp"
STAMP_VAL="$CC|$("$CC" --version | head -n 1)|$(stat -f '%m' "$SQLITE_SRC" 2>/dev/null || stat -c '%Y' "$SQLITE_SRC")|$(stat -f '%m' "$SQLITE_HDR" 2>/dev/null || stat -c '%Y' "$SQLITE_HDR")"

if [[ ! -f "$SQLITE_OBJ" || ! -f "$STAMP_FILE" || "$(cat "$STAMP_FILE")" != "$STAMP_VAL" ]]; then
    echo "[build] Compiling SQLite 3.54.1 amalgamation -> $SQLITE_OBJ"
    "$CC" -O2 -w -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -c "$SQLITE_SRC" -o "$SQLITE_OBJ"
    printf '%s' "$STAMP_VAL" > "$STAMP_FILE"
fi

CORE_SRCS=(
    "$ROOT_DIR/src/core/sha256.cpp"
    "$ROOT_DIR/src/core/diff_engine.cpp"
    "$ROOT_DIR/src/core/sqlite_workspace.cpp"
)

echo "[build] Building proj62_core CLI"
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror \
    "$ROOT_DIR/src/core/core_cli.cpp" "${CORE_SRCS[@]}" "$SQLITE_OBJ" \
    -lpthread -o "$BUILD_DIR/proj62_core"

if [[ -f "$ROOT_DIR/tests/core_unit_tests.cpp" ]]; then
    echo "[build] Building core_unit_tests"
    "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror \
        "$ROOT_DIR/tests/core_unit_tests.cpp" "${CORE_SRCS[@]}" "$SQLITE_OBJ" \
        -lpthread -o "$BUILD_DIR/core_unit_tests"
fi

echo "[build] Done: $BUILD_DIR"
