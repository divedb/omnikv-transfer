#!/usr/bin/env bash
# UCX from the official release tarball, installed under $DEPS/ucx.
#
# CPU-only build carrying the transports a loopback CPU-to-CPU run needs (TCP,
# shared memory). The base is NIXL's own CI configuration
# (contrib/configure-release-mt: multi-thread enabled, optimised); the GPU and
# RDMA stacks are left out because the benchmark host has no RDMA device and a
# CUDA toolkit version NIXL does not support.
#
# The tarball is taken from $DEPS if already present (rsync it there to avoid a
# slow download), otherwise downloaded and pinned by sha256 afterwards.
set -euo pipefail

: "${DEPS:=/home/gc/deps}"
: "${UCX_VERSION:=1.23.0}"
: "${JOBS:=12}"          # benchmark host CPU quota
: "${LOGS:=$DEPS/logs}"
mkdir -p "$DEPS" "$LOGS"
cd "$DEPS"

TARBALL="ucx-$UCX_VERSION.tar.gz"
URL="https://github.com/openucx/ucx/releases/download/v$UCX_VERSION/$TARBALL"
if [ ! -f "$TARBALL" ]; then
    curl -fL --retry 5 --retry-delay 3 -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi
sha256sum "$TARBALL" | tee "$TARBALL.sha256"

rm -rf "ucx-$UCX_VERSION"
tar xf "$TARBALL"
cd "ucx-$UCX_VERSION"

./contrib/configure-release-mt --prefix="$DEPS/ucx" \
    --enable-shared --disable-static --disable-doxygen-doc \
    --without-cuda --without-rocm --without-gdrcopy \
    --without-java --without-go --without-openmp > "$LOGS/ucx-configure.log" 2>&1
make -j"$JOBS" > "$LOGS/ucx-make.log" 2>&1
make install-strip > "$LOGS/ucx-install.log" 2>&1

"$DEPS/ucx/bin/ucx_info" -v
