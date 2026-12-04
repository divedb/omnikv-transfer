#!/usr/bin/env bash
# Saves UCX's protocol selection trace for the NIXL side of the comparison:
# one short NIXLBench pair (the initiator only; nothing is measured) run with
# UCX_PROTO_INFO=1, so the log shows which transport carries each ucp_put.
#
#   ucx_proto_trace.sh <output log>
set -euo pipefail

OUT=${1:?usage: ucx_proto_trace.sh <output log>}
: "${NIXLBENCH:=/home/gc/nixl/benchmark/nixlbench/build-cpu/nixlbench}"
: "${NIXL_LIBDIR:=/home/gc/deps/nixl/lib/x86_64-linux-gnu}"
: "${UCX_LIBDIR:=/home/gc/deps/ucx/lib}"
: "${UCX_TLS:=tcp,cuda_copy}"
: "${INITIATOR_CPUS:=8-10}"
: "${TARGET_CPUS:=4-6}"

# One short pair over the size range; a port of its own so it never collides
# with a sweep in progress.
args=(--runtime_type=ASIO --asio_address=127.0.0.1 --asio_port=12399
      --initiator_seg_type=DRAM --target_seg_type=DRAM --scheme=pairwise --mode=SG
      --op_type=WRITE --start_block_size=4096 --max_block_size=134217728
      --total_buffer_size=268435456 --num_iter=16 --warmup_iter=16 --num_threads=1
      --worker_type=nixl --backend=UCX)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

taskset -c "$INITIATOR_CPUS" env "UCX_TLS=$UCX_TLS" UCX_PROTO_INFO=1 \
    "LD_LIBRARY_PATH=$NIXL_LIBDIR:$UCX_LIBDIR" timeout 300 \
    "$NIXLBENCH" "${args[@]}" > "$tmp/initiator.log" 2>&1 &
initiator=$!
sleep 1
taskset -c "$TARGET_CPUS" env "UCX_TLS=$UCX_TLS" \
    "LD_LIBRARY_PATH=$NIXL_LIBDIR:$UCX_LIBDIR" timeout 300 \
    "$NIXLBENCH" "${args[@]}" > "$tmp/target.log" 2>&1 &
target=$!
status=0
wait "$initiator" || status=$?
wait "$target" || status=$?

{
    echo "# UCX_PROTO_INFO=1, UCX_TLS=$UCX_TLS, nixlbench --worker_type=nixl --backend=UCX"
    echo "# protocol selections for the initiator's remote writes:"
    grep -A4 "remote memory write by ucp_put" "$tmp/initiator.log" \
        | sed -E 's/^\[[0-9.]+\] \[[^]]*\] +//' | sort -u
    echo "# full initiator log follows"
    cat "$tmp/initiator.log"
} > "$OUT"
echo "wrote $OUT (pair exit status $status)"
