#!/usr/bin/env bash
# Records everything needed to interpret or reproduce a benchmark run on this
# host: hardware, kernel/network settings, and the exact versions built by
# env/build-all.sh. Output is "key: value" text, with multi-line blobs indented.
#
#   system_info.sh <output file>
#
# TIMESTAMP_UTC overrides the recorded time (when re-collecting for a run that
# already happened on the same host and builds).
set -euo pipefail

OUT=${1:?usage: system_info.sh <output file>}
: "${DEPS:=/home/gc/deps}"
: "${NIXL_SRC:=/home/gc/nixl}"
: "${OMNIKV_SRC:=/home/gc/omnikv-transfer}"
: "${PYTHON:=/root/miniconda3/bin/python3}"
: "${TIMESTAMP_UTC:=$(date -u +%Y-%m-%dT%H:%M:%SZ)}"
# The NIXL tree is rsynced without .git, so its revision is recorded by hand.
: "${NIXL_COMMIT:=4c0260e4 (ai-dynamo/nixl, describe v1.5.0-301-g4c0260e4)}"
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

kv() { printf '%-34s %s\n' "$1:" "$2"; }
run() { local title=$1; shift; echo "    $title"; "$@" 2>&1 | sed 's/^/      /' || true; }

# Container CPU limits, cgroup v2 (cpu.max) or v1 (cpu/cpu.cfs_*).
cpu_quota() {
    if [ -r /sys/fs/cgroup/cpu.max ]; then
        cat /sys/fs/cgroup/cpu.max
    elif [ -r /sys/fs/cgroup/cpu/cpu.cfs_quota_us ]; then
        echo "$(cat /sys/fs/cgroup/cpu/cpu.cfs_quota_us) $(cat /sys/fs/cgroup/cpu/cpu.cfs_period_us)"
    else
        echo unknown
    fi
}
cpuset() {
    if [ -r /sys/fs/cgroup/cpuset.cpus.effective ]; then
        cat /sys/fs/cgroup/cpuset.cpus.effective
    elif [ -r /sys/fs/cgroup/cpuset/cpuset.cpus ]; then
        cat /sys/fs/cgroup/cpuset/cpuset.cpus
    else
        echo unknown
    fi
}

{
    kv "timestamp_utc" "$TIMESTAMP_UTC"
    kv "hostname" "$(hostname)"
    kv "os" "$(grep PRETTY_NAME /etc/os-release | cut -d= -f2- | tr -d '"')"
    kv "kernel" "$(uname -r)"
    kv "cpu" "$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //')"
    kv "cpu_visible" "$(nproc) logical CPUs"
    kv "cgroup_cpu_quota" "$(cpu_quota) [quota period, in us; the container's CPU budget]"
    kv "cgroup_cpuset" "$(cpuset)"
    run "lscpu (topology)" sh -c "lscpu | grep -E '^(Socket|Core|Thread|NUMA)'"
    kv "memory" "$(grep MemTotal /proc/meminfo | awk '{printf "%.0f GiB", $2/1024/1024}')"
    kv "transparent_hugepage" "$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unknown)"
    kv "tcp_congestion_control" "$(sysctl -n net.ipv4.tcp_congestion_control)"
    kv "tcp_wmem" "$(sysctl -n net.ipv4.tcp_wmem) [default min max, bytes]"
    kv "tcp_rmem" "$(sysctl -n net.ipv4.tcp_rmem) [default min max, bytes]"
    kv "tcp_wmem_max" "$(sysctl -n net.core.wmem_max 2>/dev/null || echo 'n/a (not exposed in this container)')"
    kv "tcp_rmem_max" "$(sysctl -n net.core.rmem_max 2>/dev/null || echo 'n/a (not exposed in this container)')"
    kv "loopback_mtu" "$(cat /sys/class/net/lo/mtu)"
    kv "nvidia_gpus_visible" "$(ls /dev/nvidia[0-9]* 2>/dev/null | wc -l) (/dev/nvidia*; present but unused: DRAM only)"
    echo
    kv "gcc" "$(gcc --version | head -1)"
    kv "g++" "$(g++ --version | head -1)"
    kv "cmake" "$(cmake --version | head -1)"
    kv "meson" "$("$DEPS/venv/bin/meson" --version 2>/dev/null || echo unknown)"
    kv "ninja" "$("$DEPS/venv/bin/ninja" --version 2>/dev/null || echo unknown)"
    kv "python" "$("$PYTHON" --version 2>&1) at $PYTHON"
    kv "numpy" "$("$PYTHON" -c 'import numpy; print(numpy.__version__)')"
    kv "matplotlib" "$("$PYTHON" -c 'import matplotlib; print(matplotlib.__version__)')"
    echo
    kv "ucx" "$("$DEPS/ucx/bin/ucx_info" -v 2>/dev/null | grep -m1 -i version | sed 's/^ *//')"
    kv "ucx_tarball_sha256" "$(cat "$DEPS"/ucx-*.tar.gz.sha256 2>/dev/null | awk '{print $1}' | head -1)"
    kv "ucx_transports_available" "$("$DEPS/ucx/bin/ucx_info" -d uct -c 2>/dev/null | grep -E '^#[[:space:]]+Transport:' | awk '{print $3}' | sort -u | tr '\n' ' ')"
    kv "nixl_commit" "$NIXL_COMMIT"
    kv "nixl_plugins_built" "$(ls "$DEPS"/nixl/lib/*/plugins/ 2>/dev/null | tr '\n' ' ')"
    kv "nixlbench_patch" "$(sha256sum "$HERE"/patches/*.patch 2>/dev/null | awk '{print $1"  "$2}' | sed "s#$HERE/##")"
    kv "omnikv_transfer_commit" "$(git -C "$OMNIKV_SRC" rev-parse HEAD 2>/dev/null || echo unknown)"
    kv "omnikv_transfer_describe" "$(git -C "$OMNIKV_SRC" describe --tags --always --dirty 2>/dev/null || echo unknown)"
    kv "omnikv_asio_vendored" "$(sed -n 's/^#define ASIO_VERSION \([0-9]*\).*/\1/p' "$OMNIKV_SRC/third_party/asio/asio/include/asio/version.hpp" 2>/dev/null | head -1)"
    kv "nixlbench_asio_wrap" "$(sed -n "s/^[[:space:]]*version: '\\([^']*\\)',/\\1/p" "$NIXL_SRC"/benchmark/nixlbench/subprojects/asio-*/meson.build 2>/dev/null | head -1)"
    echo
    echo "omnikv_transfer_uncommitted_changes:"
    git -C "$OMNIKV_SRC" status --short 2>/dev/null | sed 's/^/    /' || true
} > "$OUT"
echo "wrote $OUT"
