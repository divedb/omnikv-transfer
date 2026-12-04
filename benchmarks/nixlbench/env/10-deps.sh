#!/usr/bin/env bash
# Build dependencies for the NIXLBench comparison on the benchmark host
# (Ubuntu 22.04). Only the apt packages touch the system; everything else is
# user-space under $DEPS.
#
#   DEPS    /home/gc/deps   third-party prefixes (ucx/, nixl/, venv/, logs/)
#   PYTHON  python3        interpreter used for the meson/ninja venv
set -euo pipefail

: "${DEPS:=/home/gc/deps}"
: "${VENV:=$DEPS/venv}"
: "${PYTHON:=python3}"

export DEBIAN_FRONTEND=noninteractive
apt-get update -y
# libgflags-dev: NIXLBench CLI (hard dependency, no meson wrap)
# libnuma-dev:   UCX configure (required unless --without-numa)
# patch:         fallback for applying the omnikv worker patch
apt-get install -y --no-install-recommends build-essential pkg-config libgflags-dev libnuma-dev patch

# meson + ninja for NIXL / NIXLBench, pybind11 for NIXL's Python bindings.
"$PYTHON" -m venv "$VENV"
"$VENV/bin/pip" install --quiet --upgrade pip
"$VENV/bin/pip" install --quiet meson ninja pybind11
"$VENV/bin/meson" --version
"$VENV/bin/ninja" --version
"$VENV/bin/python" -m pybind11 --pkgconfigdir
