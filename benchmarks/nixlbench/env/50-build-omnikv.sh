#!/usr/bin/env bash
# omnikv-transfer itself on the benchmark host: Release build and the unit
# tests (including the TCP backend tests), so the tree that NIXLBench's omnikv
# worker compiles against is known to build and pass here.
#
# The NIXLBench worker needs only the headers (include/ + the vendored ASIO),
# so this step is a health check of the library, not a build prerequisite.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${OMNIKV_SRC:=$(cd "$HERE/../../.." && pwd)}"   # this repository
: "${JOBS:=12}"
: "${BUILD_DIR:=$OMNIKV_SRC/build-release}"
: "${LOGS:=$OMNIKV_SRC/benchmarks/results/.build-logs}"
mkdir -p "$LOGS"

cmake -S "$OMNIKV_SRC" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    > "$LOGS/omnikv-configure.log" 2>&1
cmake --build "$BUILD_DIR" -j"$JOBS" > "$LOGS/omnikv-build.log" 2>&1
ctest --test-dir "$BUILD_DIR" --output-on-failure > "$LOGS/omnikv-ctest.log" 2>&1
tail -n 4 "$LOGS/omnikv-ctest.log"
find "$BUILD_DIR" -maxdepth 1 -name "omnikv_transfer*.so" -o -maxdepth 1 -name "libomnikv*"
