#!/usr/bin/env bash
# Linux perf measurements (Phase 5). Requires perf and relaxed paranoia:
#
#   sudo apt install linux-tools-common linux-tools-generic
#   sudo sysctl kernel.perf_event_paranoid=1     # or run this script as root
#
# Also enable userspace frame pointers for usable call graphs:
#   configure with --preset relwithdebinfo (sets -fno-omit-frame-pointer)
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p bench_results

FILTER="${1:-BM_AddCross}"
# Benchmarks live under "/"-separated names; sanitize for file names.
SAFE_FILTER=$(echo "$FILTER" | tr '/<>:' '_')

# Optional affinity: CPU_LIST="0-3" ./scripts/bench_linux.sh BM_AddCross
# pins the benchmark to the given cores (records SMT behavior; see
# docs/linux-validation.md).
TASKSET_PREFIX=""
if [ -n "${CPU_LIST:-}" ]; then
    TASKSET_PREFIX="taskset -c $CPU_LIST"
fi

echo "==> perf stat: whole-run counters"
$TASKSET_PREFIX perf stat -d -d \
    ./build/relwithdebinfo/micro_benchmarks \
    --benchmark_filter="$FILTER" --benchmark_min_time=0.5s

echo "==> perf record: call graph sample"
$TASKSET_PREFIX perf record -g --freq=4000 \
    -o "bench_results/perf_${SAFE_FILTER}.data" \
    ./build/relwithdebinfo/micro_benchmarks \
    --benchmark_filter="$FILTER" --benchmark_min_time=0.5s

echo "==> perf report: top hotspots"
perf report -i "bench_results/perf_${SAFE_FILTER}.data" --stdio | head -60
