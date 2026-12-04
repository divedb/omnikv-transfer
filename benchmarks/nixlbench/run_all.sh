#!/usr/bin/env bash
# Full benchmark campaign on the benchmark host, in order:
#   1. record the environment (system_info.sh)
#   2. capture which UCX transport carries the NIXL transfers (UCX_PROTO_INFO)
#   3. correctness pass: every size, with --check_consistency, both engines
#   4. the measured sweep: interleaved trials of both engines (run_sweep.sh)
#   5. collect CSVs and render the plots
#
#   run_all.sh [results_dir] [trials]
#
# With no arguments the results go to
# benchmarks/results/<UTC timestamp>_nixlbench_tcp/. Everything the run
# produced stays in that directory.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${OMNIKV_SRC:=$(cd "$HERE/../.." && pwd)}"
: "${RESULTS:=${1:-$OMNIKV_SRC/benchmarks/results/$(date -u +%Y%m%dT%H%M%SZ)_nixlbench_tcp}}"
: "${TRIALS:=${2:-7}}"
: "${PYTHON:=/root/miniconda3/bin/python3}"
mkdir -p "$RESULTS"
echo "results: $RESULTS"

# The same knobs as run_sweep.sh; exported so both the consistency pass and the
# measured sweep see them.
export START_BLOCK_SIZE="${START_BLOCK_SIZE:-4096}" \
       MAX_BLOCK_SIZE="${MAX_BLOCK_SIZE:-134217728}" \
       TOTAL_BUFFER_SIZE="${TOTAL_BUFFER_SIZE:-268435456}" \
       INITIATOR_CPUS="${INITIATOR_CPUS:-8-10}" TARGET_CPUS="${TARGET_CPUS:-4-6}"

"$HERE/system_info.sh" "$RESULTS/environment.txt"

# Evidence that the NIXL side runs on TCP: UCX prints the protocol it selects
# per operation when UCX_PROTO_INFO=1.
echo "[run_all] ucx protocol trace"
"$HERE/ucx_proto_trace.sh" "$RESULTS/ucx_proto_info.log"

echo "[run_all] correctness pass (--check_consistency, every size)"
CHECK_CONSISTENCY=1 NUM_ITER=64 WARMUP_ITER=16 \
    "$HERE/run_sweep.sh" "$RESULTS/consistency" 1 nixl omnikv

echo "[run_all] measured sweep: $TRIALS trials per engine"
"$HERE/run_sweep.sh" "$RESULTS" "$TRIALS" nixl omnikv

echo "[run_all] collect + plot"
"$PYTHON" "$HERE/collect_results.py" "$RESULTS"
"$PYTHON" "$HERE/plot_nixlbench.py" "$RESULTS"
cat "$RESULTS/summary.md"
