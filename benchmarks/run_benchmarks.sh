#!/usr/bin/env bash
# Reproducible CPU-to-CPU TCP benchmark: omnikv-transfer vs NIXL (pairwise,
# NIXLBench-style protocol; see p2p_pair.py). Run on the benchmark machine
# from the benchmarks/ directory.
#
# Usage: ./run_benchmarks.sh [results_dir] [impls...]
#   results_dir defaults to results/<UTC timestamp>
#   impls defaults to "omnikv nixl"
#
# Environment:
#   PYTHONPATH   must include the build dir containing omnikv_transfer*.so
#   NIXL         must be importable (pip install -e /path/to/nixl) for "nixl"

set -euo pipefail

RESULTS=${1:-results/$(date -u +%Y%m%dT%H%M%SZ)}
shift || true
IMPLS=${@:-"omnikv nixl"}

HOST=127.0.0.1
SIZES=${SIZES:-"8K,64K,512K,4M,32M,128M"}
ITERS=${ITERS:-10}

mkdir -p "$RESULTS"
echo "results dir: $RESULTS"

python3 system_metrics.py "$RESULTS/system_metrics.json"

status=0
for impl in $IMPLS; do
    echo
    echo "=== $impl: pairwise p2p (target + initiator) ==="
    python3 p2p_pair.py --role target --impl "$impl" --host "$HOST" \
        --sizes "$SIZES" --iters "$ITERS" &
    target_pid=$!
    python3 p2p_pair.py --role initiator --impl "$impl" --host "$HOST" \
        --sizes "$SIZES" --iters "$ITERS" \
        --out "$RESULTS/p2p_${impl}_raw.csv" \
        --summary "$RESULTS/p2p_${impl}_summary.csv" || status=1
    wait $target_pid || status=1
done

python3 plot_comparison.py --results "$RESULTS" || status=1

echo
echo "=== raw files ==="
ls -la "$RESULTS"
exit $status
