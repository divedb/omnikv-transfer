#!/usr/bin/env bash
# NIXL core library + UCX plugin, installed under $DEPS/nixl.
#
# CPU-only on purpose: this NIXL revision refuses to build against a CUDA
# toolkit older than 13 (and the host has 12.4), so CUDA_HOME is pointed at an
# empty directory to disable VRAM support. Only the UCX plugin is built, since
# that is the NIXL side of the TCP comparison.
#
# NIXL's meson subprojects (abseil, asio, liburing, tomlplusplus, taskflow,
# prometheus-cpp) are expected to be present in $NIXL_SRC/subprojects; rsync
# them from a machine that has them rather than re-downloading.
set -euo pipefail

: "${NIXL_SRC:=/home/gc/nixl}"
: "${DEPS:=/home/gc/deps}"
: "${VENV:=$DEPS/venv}"
: "${JOBS:=12}"
: "${BUILD_DIR:=$NIXL_SRC/build-cpu}"
: "${LOGS:=$DEPS/logs}"
mkdir -p "$LOGS"

export PATH="$VENV/bin:$PATH"
export CUDA_HOME=/nonexistent   # hide any CUDA 12.x toolkit
export PKG_CONFIG_PATH="$DEPS/ucx/lib/pkgconfig:$("$VENV/bin/python" -m pybind11 --pkgconfigdir)"

cd "$NIXL_SRC"
rm -rf "$BUILD_DIR"
# -Dwerror=false: NIXL is the reference, not the code under test; warnings must
# not fail the build on an older host compiler.
meson setup "$BUILD_DIR" --prefix="$DEPS/nixl" --buildtype=release -Dwerror=false \
    -Ducx_path="$DEPS/ucx" -Denable_plugins=UCX \
    -Dbuild_tests=false -Dbuild_examples=false > "$LOGS/nixl-setup.log" 2>&1
ninja -C "$BUILD_DIR" -j"$JOBS" > "$LOGS/nixl-build.log" 2>&1
meson install -C "$BUILD_DIR" --no-rebuild > "$LOGS/nixl-install.log" 2>&1

find "$DEPS/nixl" -name "libnixl*" -o -name "libplugin_UCX*" -o -name "libserdes*" | sort
