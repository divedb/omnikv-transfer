#!/usr/bin/env bash
# NIXLBench pairwise CPU-to-CPU TCP benchmark on one host, for both data planes:
#
#     nixl    --worker_type=nixl   --backend=UCX   (NIXL agent, UCX plugin, UCX_TLS=tcp)
#     omnikv  --worker_type=omnikv                 (omnikv-transfer, TCP backend)
#
# Both run the *same* nixlbench binary and command line apart from the worker
# selection, so the benchmark loop, timers and reporting are the same code.
# Engines are interleaved across trials (and their order is rotated every
# trial) so drift on the host hits both evenly.
#
#   run_sweep.sh <results_dir> [trials] [engines...]       engines: nixl omnikv
#
# Per trial and engine, <results_dir>/trialNN/<engine>/ keeps the initiator and
# target stdout/stderr, the per-iteration samples nixlbench dumps
# (samples.csv) and the exact command line (command.txt).
#
# Knobs (environment):
#   START_BLOCK_SIZE 4096      MAX_BLOCK_SIZE 134217728    (powers of two sweep)
#   TOTAL_BUFFER_SIZE 268435456 per process; must cover MAX_BLOCK_SIZE * batch
#   NUM_ITER 1000              WARMUP_ITER 100             nixlbench defaults
#   LARGE_BLK_ITER_FTR 16      iteration divisor above 1 MiB (nixlbench default)
#   BATCH 1  PIPELINE_DEPTH 1  CHECK_CONSISTENCY 0
#   INITIATOR_CPUS 8-10  TARGET_CPUS 4-6   taskset CPU sets of the two processes
#   ASIO_PORT 12345            control socket; the omnikv data plane uses +1
#   RUN_TIMEOUT 600            seconds before a stuck pair is killed
set -euo pipefail

RESULTS=${1:?usage: run_sweep.sh <results_dir> [trials] [nixl omnikv]}
TRIALS=${2:-3}
shift 2 || true
ENGINES=${*:-nixl omnikv}

: "${NIXLBENCH:=/home/gc/nixl/benchmark/nixlbench/build-cpu/nixlbench}"
: "${NIXL_LIBDIR:=/home/gc/deps/nixl/lib/x86_64-linux-gnu}"
: "${UCX_LIBDIR:=/home/gc/deps/ucx/lib}"
: "${ASIO_PORT:=12345}"
: "${INITIATOR_CPUS:=8-10}"
: "${TARGET_CPUS:=4-6}"
: "${START_BLOCK_SIZE:=4096}"
: "${MAX_BLOCK_SIZE:=134217728}"
: "${TOTAL_BUFFER_SIZE:=268435456}"
: "${NUM_ITER:=1000}"
: "${WARMUP_ITER:=100}"
: "${LARGE_BLK_ITER_FTR:=16}"
: "${BATCH:=1}"
: "${PIPELINE_DEPTH:=1}"
: "${CHECK_CONSISTENCY:=0}"
: "${RUN_TIMEOUT:=600}"
# TCP only, on both sides of the comparison: omnikv-transfer's only transport
# is TCP, and UCX is restricted to its tcp transport. "cuda_copy" names a
# transport this CPU-only UCX does not have; it is listed because NIXL refuses
# a UCX_TLS without a CUDA entry on any host that has an NVIDIA GPU
# (src/plugins/ucx/config.cpp, validateTlsCudaSupport), GPU memory or not.
: "${UCX_TLS:=tcp,cuda_copy}"

# The command line every process gets; only WORKER_ARGS differs per engine.
COMMON_ARGS=(
    --runtime_type=ASIO --asio_address=127.0.0.1 --asio_port="$ASIO_PORT"
    --initiator_seg_type=DRAM --target_seg_type=DRAM
    --scheme=pairwise --mode=SG --op_type=WRITE
    --start_block_size="$START_BLOCK_SIZE" --max_block_size="$MAX_BLOCK_SIZE"
    --total_buffer_size="$TOTAL_BUFFER_SIZE"
    --start_batch_size="$BATCH" --max_batch_size="$BATCH" --batch_repeat=1
    --num_iter="$NUM_ITER" --warmup_iter="$WARMUP_ITER"
    --large_blk_iter_ftr="$LARGE_BLK_ITER_FTR"
    --num_threads=1 --pipeline_depth="$PIPELINE_DEPTH"
)
[ "$CHECK_CONSISTENCY" = "1" ] && COMMON_ARGS+=(--check_consistency)

worker_args() {
    case $1 in
        nixl) echo "--worker_type=nixl --backend=UCX" ;;
        omnikv) echo "--worker_type=omnikv" ;;
        *) echo "unknown engine: $1" >&2; return 1 ;;
    esac
}

# One initiator + one target pair. The first process to bind the ASIO port is
# rank 0, i.e. the initiator, so it is started first.
run_pair() {
    local engine=$1 dir=$2
    mkdir -p "$dir"
    local args=("${COMMON_ARGS[@]}" $(worker_args "$engine"))

    # Identical environment for both engines; the UCX_* variables are read by
    # the UCX plugin only.
    local env=(
        env "UCX_TLS=$UCX_TLS"
        "LD_LIBRARY_PATH=$NIXL_LIBDIR:$UCX_LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        "NIXLBENCH_RAW_SAMPLES=$dir/samples.csv"
    )
    {
        echo "# engine=$engine initiator_cpus=$INITIATOR_CPUS target_cpus=$TARGET_CPUS"
        echo "# env: ${env[*]}"
        echo "initiator: taskset -c $INITIATOR_CPUS $NIXLBENCH ${args[*]}"
        echo "target:    taskset -c $TARGET_CPUS   $NIXLBENCH ${args[*]}"
    } > "$dir/command.txt"

    local start=$SECONDS
    taskset -c "$INITIATOR_CPUS" "${env[@]}" timeout -k 5 "$RUN_TIMEOUT" \
        "$NIXLBENCH" "${args[@]}" > "$dir/initiator.log" 2>&1 &
    local initiator_pid=$!
    sleep 1 # let the initiator bind the control port first
    taskset -c "$TARGET_CPUS" "${env[@]}" timeout -k 5 "$RUN_TIMEOUT" \
        "$NIXLBENCH" "${args[@]}" > "$dir/target.log" 2>&1 &
    local target_pid=$!

    local status=0 initiator_status=0 target_status=0
    wait "$initiator_pid" || initiator_status=$?
    wait "$target_pid" || target_status=$?
    if [ "$initiator_status" -ne 0 ]; then
        echo "  $engine: initiator exited with $initiator_status" >&2
        kill "$target_pid" 2>/dev/null || true
        status=1
    fi
    if [ "$target_status" -ne 0 ]; then
        echo "  $engine: target exited with $target_status" >&2
        status=1
    fi
    echo "  $engine: $((SECONDS - start)) s, $(tail -n 1 "$dir/initiator.log" | cut -c1-100)" \
        "(status $status)"
    return $status
}

overall=0
for ((trial = 1; trial <= TRIALS; trial++)); do
    for engine in $ENGINES; do
        dir="$RESULTS/$(printf 'trial%02d' "$trial")/$engine"
        if run_pair "$engine" "$dir"; then
            # Mark success next to the logs; a failed pair is never parsed later.
            date -u +%Y-%m-%dT%H:%M:%SZ > "$dir/ok"
        else
            overall=1
        fi
    done
    # Rotate the engine order every trial: A B, B A, A B, ...
    set -- $ENGINES
    ENGINES="${@:2} $1"
done

# The configuration this directory was produced with.
{
    for name in START_BLOCK_SIZE MAX_BLOCK_SIZE TOTAL_BUFFER_SIZE NUM_ITER WARMUP_ITER \
                LARGE_BLK_ITER_FTR BATCH PIPELINE_DEPTH CHECK_CONSISTENCY UCX_TLS \
                INITIATOR_CPUS TARGET_CPUS ASIO_PORT NIXLBENCH TRIALS; do
        echo "$name=${!name}"
    done
    echo "COMMON_ARGS=${COMMON_ARGS[*]}"
} > "$RESULTS/sweep_config.txt"
exit $overall
