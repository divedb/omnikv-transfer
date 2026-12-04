#!/usr/bin/env bash
# NIXLBench: the stock sources of the NIXL tree (benchmark/nixlbench) plus the
# omnikv worker, linked against the CPU-only NIXL in $DEPS/nixl.
#
# Stock files are only touched through ../patches/*.patch (tiny hooks into
# main.cpp, utils and the meson files); the worker itself lives in
# ../omnikv_worker/ and is copied in, so both stay reviewable in this repo.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${NIXL_SRC:=/home/gc/nixl}"
: "${OMNIKV_SRC:=$(cd "$HERE/../../.." && pwd)}"   # this repository
: "${DEPS:=/home/gc/deps}"
: "${VENV:=$DEPS/venv}"
: "${JOBS:=12}"
: "${BUILD_DIR:=$NIXL_SRC/benchmark/nixlbench/build-cpu}"
: "${LOGS:=$DEPS/logs}"
BENCH_SRC="$NIXL_SRC/benchmark/nixlbench"
PATCH_DIR="$HERE/../patches"
WORKER_DIR="$HERE/../omnikv_worker"
export PATH="$VENV/bin:$PATH"
export CUDA_HOME=/nonexistent   # CPU-only build, see 30-build-nixl.sh
export PKG_CONFIG_PATH="$DEPS/ucx/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
mkdir -p "$LOGS"

# 1. Patch the stock tree. Idempotent: a patch whose reverse applies cleanly is
#    already in place.
for patch in "$PATCH_DIR"/*.patch; do
    name=$(basename "$patch")
    if git -C "$BENCH_SRC" apply --reverse --check "$patch" 2>/dev/null; then
        echo "nixlbench: $name already applied"
    else
        git -C "$BENCH_SRC" apply --check "$patch"
        git -C "$BENCH_SRC" apply "$patch"
        echo "nixlbench: applied $name"
    fi
done
mkdir -p "$BENCH_SRC/src/worker/omnikv"
cp "$WORKER_DIR/omnikv_worker.h" "$WORKER_DIR/omnikv_worker.cpp" "$WORKER_DIR/meson.build" \
    "$BENCH_SRC/src/worker/omnikv/"

# 2. Configure once, then incremental builds (NIXLBENCH_FRESH=1 reconfigures).
if [ "${NIXLBENCH_FRESH:-0}" = "1" ] || [ ! -f "$BUILD_DIR/build.ninja" ]; then
    rm -rf "$BUILD_DIR"
    # -Dwerror=false: keep a stock compiler warning on an older host toolchain
    # from failing the reference benchmark.
    meson setup "$BUILD_DIR" "$BENCH_SRC" --prefix="$DEPS/nixlbench" --buildtype=release \
        -Dwerror=false -Dnixl_path="$DEPS/nixl" -Ducx_path="$DEPS/ucx" \
        -Domnikv_transfer_path="$OMNIKV_SRC" -Dbuild_tests=false \
        > "$LOGS/nixlbench-setup.log" 2>&1
fi
ninja -C "$BUILD_DIR" -j"$JOBS" > "$LOGS/nixlbench-build.log" 2>&1

# gflags exits non-zero after printing --help, hence the || true.
"$BUILD_DIR/nixlbench" --help 2>&1 | grep -A1 "worker_type" || true
ls -la "$BUILD_DIR/nixlbench"
