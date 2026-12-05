#!/usr/bin/env bash
# One nixlbench initiator + target pair at a single block size, for either data
# plane, with hooks for Linux observability tools:
#
#     nixl    --worker_type=nixl   --backend=UCX   (NIXL agent, UCX plugin, UCX_TLS=tcp)
#     omnikv  --worker_type=omnikv                 (omnikv-transfer, TCP backend)
#
#   run_focused.sh <out_dir> <nixl|omnikv> <block_size> <num_iter> <warmup_iter>
#
# Same binary, arguments and CPU pinning as run_sweep.sh, so the numbers line up
# with the recorded sweep. What it adds:
#
#   - one size with any iteration count: long runs to sample, or very short
#     ones under strace / tcpdump (nixlbench divides the iterations above 1 MiB
#     by large_blk_iter_ftr, so num_iter must stay divisible by 16 there)
#   - command prefixes per role, for tracing or for an LD_PRELOAD experiment
#     that must stay outside the repository's code:
#       INITIATOR_PREFIX / TARGET_PREFIX   inside taskset, around nixlbench only
#       INITIATOR_WRAP    / TARGET_WRAP    outermost, around taskset as well
#       INITIATOR_ENV     / TARGET_ENV     extra KEY=VAL pairs for one role
#   - optional observers, pinned to OBSERVER_CPUS (away from the benchmark):
#       per-thread /proc counters every OBSERVE_INTERVAL (CPU time, context
#       switches, page faults, runqueue wait), the connections' `ss -tinpms`
#       every SS_INTERVAL, and before/after snapshots of the TCP counters,
#       /proc/interrupts, /proc/softirqs and the cgroup CPU stats
#
# Knobs (environment): INITIATOR_CPUS 8-10  TARGET_CPUS 4-6  OBSERVER_CPUS 20
#   ASIO_PORT 12345 (the omnikv data plane listens on port +1)  RUN_TIMEOUT 600
#   TOTAL_BUFFER_SIZE 268435456  BATCH 1  PIPELINE_DEPTH 1  LARGE_BLK_ITER_FTR 16
#   UCX_TLS tcp,cuda_copy  OBSERVE_INTERVAL 0.2  SS_INTERVAL 1  (0 disables)

set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: run_focused.sh <out_dir> <nixl|omnikv> <block_size> <num_iter> <warmup_iter>}
ENGINE=${2:?}; SIZE=${3:?}; NUM_ITER=${4:?}; WARMUP_ITER=${5:?}
case $ENGINE in
    nixl) WORKER_ARGS=(--worker_type=nixl --backend=UCX) ;;
    omnikv) WORKER_ARGS=(--worker_type=omnikv) ;;
    *) echo "unknown engine: $ENGINE (nixl or omnikv)" >&2; exit 2 ;;
esac

: "${NIXLBENCH:=/home/gc/nixl/benchmark/nixlbench/build-cpu/nixlbench}"
: "${NIXL_LIBDIR:=/home/gc/deps/nixl/lib/x86_64-linux-gnu}"
: "${UCX_LIBDIR:=/home/gc/deps/ucx/lib}"
: "${ASIO_PORT:=12345}"
: "${INITIATOR_CPUS:=8-10}"
: "${TARGET_CPUS:=4-6}"
: "${OBSERVER_CPUS:=20}"
: "${TOTAL_BUFFER_SIZE:=268435456}"
: "${BATCH:=1}"
: "${PIPELINE_DEPTH:=1}"
: "${LARGE_BLK_ITER_FTR:=16}"
: "${UCX_TLS:=tcp,cuda_copy}"
: "${RUN_TIMEOUT:=600}"
: "${INITIATOR_PREFIX:=}"; : "${TARGET_PREFIX:=}"
: "${INITIATOR_WRAP:=}"; : "${TARGET_WRAP:=}"
: "${INITIATOR_ENV:=}"; : "${TARGET_ENV:=}"
: "${OBSERVE_INTERVAL:=0.2}"
: "${SS_INTERVAL:=1}"

if [ "$SIZE" -gt $((1 << 20)) ] && [ $((NUM_ITER % LARGE_BLK_ITER_FTR)) -ne 0 ]; then
    echo "num_iter must be divisible by $LARGE_BLK_ITER_FTR above 1 MiB" >&2
    exit 2
fi

mkdir -p "$OUT"
ARGS=(
    --runtime_type=ASIO --asio_address=127.0.0.1 --asio_port="$ASIO_PORT"
    --initiator_seg_type=DRAM --target_seg_type=DRAM
    --scheme=pairwise --mode=SG --op_type=WRITE
    --start_block_size="$SIZE" --max_block_size="$SIZE"
    --total_buffer_size="$TOTAL_BUFFER_SIZE"
    --start_batch_size="$BATCH" --max_batch_size="$BATCH" --batch_repeat=1
    --num_iter="$NUM_ITER" --warmup_iter="$WARMUP_ITER"
    --large_blk_iter_ftr="$LARGE_BLK_ITER_FTR"
    --num_threads=1 --pipeline_depth="$PIPELINE_DEPTH"
    "${WORKER_ARGS[@]}"
)
# Identical environment for both engines; the UCX_* variables reach the UCX
# plugin only.
role_env=(
    "UCX_TLS=$UCX_TLS"
    "LD_LIBRARY_PATH=$NIXL_LIBDIR:$UCX_LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    "NIXLBENCH_RAW_SAMPLES=$OUT/samples.csv"
)

# Kernel counters around the pair. Only what this container may read.
snapshot() {
    local file
    for file in /proc/net/snmp /proc/net/netstat /proc/interrupts /proc/softirqs \
                /sys/fs/cgroup/cpu.stat /sys/fs/cgroup/cpu.max \
                /sys/fs/cgroup/cpuset.cpus.effective \
                /sys/fs/cgroup/cpu/cpu.stat /sys/fs/cgroup/cpu/cpu.cfs_quota_us \
                /sys/fs/cgroup/cpu/cpu.cfs_period_us /sys/fs/cgroup/cpuset/cpuset.cpus; do
        if [ -r "$file" ]; then
            echo "### $file"; cat "$file"; echo
        fi
    done
}

# launch <var> <role> <cpus> <wrap> <prefix> [KEY=VAL...]
# Starts the role in the background and leaves its pid (of the outermost
# process) in the named variable. Called directly, not in a substitution, so
# the pair stays a child of this shell and `wait` can reap it.
launch() {
    local var=$1 role=$2 cpus=$3 wrap=$4 prefix=$5; shift 5
    local wrap_args=() prefix_args=()
    [ -n "$wrap" ] && wrap_args=($wrap)
    [ -n "$prefix" ] && prefix_args=($prefix)
    {
        echo "# role=$role cpus=$cpus wrap=[$wrap] prefix=[$prefix] env=[$*]"
        echo "${wrap_args[*]} taskset -c $cpus env $* ${role_env[*]} ${prefix_args[*]} timeout -k 5 $RUN_TIMEOUT $NIXLBENCH ${ARGS[*]}"
    } >> "$OUT/command.txt"
    "${wrap_args[@]}" taskset -c "$cpus" env "$@" "${role_env[@]}" "${prefix_args[@]}" \
        timeout -k 5 "$RUN_TIMEOUT" "$NIXLBENCH" "${ARGS[@]}" > "$OUT/$role.log" 2>&1 &
    printf -v "$var" '%s' "$!"
}

snapshot > "$OUT/before.counters"

# The first process to bind the ASIO port is rank 0, the initiator.
initiator_root= target_root=
launch initiator_root initiator "$INITIATOR_CPUS" "$INITIATOR_WRAP" "$INITIATOR_PREFIX" $INITIATOR_ENV
sleep 1
launch target_root target "$TARGET_CPUS" "$TARGET_WRAP" "$TARGET_PREFIX" $TARGET_ENV

observer_pid= vmstat_pid=
if [ "$OBSERVE_INTERVAL" != "0" ] || [ "$SS_INTERVAL" != "0" ]; then
    vmstat -t 1 > "$OUT/vmstat.txt" 2>&1 & vmstat_pid=$!
    taskset -c "$OBSERVER_CPUS" env OBSERVE_INTERVAL="$OBSERVE_INTERVAL" SS_INTERVAL="$SS_INTERVAL" \
        RUN_TIMEOUT="$RUN_TIMEOUT" bash "$HERE/observe.sh" "$OUT" "$initiator_root" "$target_root" \
        > "$OUT/observer.log" 2>&1 & observer_pid=$!
fi

initiator_status=0 target_status=0
wait "$initiator_root" || initiator_status=$?
wait "$target_root" || target_status=$?
snapshot > "$OUT/after.counters"
[ -n "$vmstat_pid" ] && kill "$vmstat_pid" 2>/dev/null
[ -n "$observer_pid" ] && wait "$observer_pid"
date -u +%Y-%m-%dT%H:%M:%SZ > "$OUT/finished"

status=0
[ "$initiator_status" -ne 0 ] && { echo "initiator exited with $initiator_status" >&2; status=1; }
[ "$target_status" -ne 0 ] && { echo "target exited with $target_status" >&2; status=1; }
if [ "$status" -eq 0 ]; then
    # NIXLBench's result row: block, batch, B/W, Avg Lat, Avg/P99 Prep, Avg/P99 Post, Avg/P99 Tx
    row=$(grep -E '^[0-9]+ +[0-9]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +[0-9.]+ +$' \
        "$OUT/initiator.log" | tail -n 1 | tr -s ' ')
    echo "  $ENGINE $(numfmt --to=iec "$SIZE"): block batch bw_gbs lat_us prep p99prep post p99post tx p99tx =$row"
else
    echo "  $ENGINE $(numfmt --to=iec "$SIZE"): FAILED (status $status)"
fi
exit $status
