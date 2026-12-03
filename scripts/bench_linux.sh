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

echo "==> perf stat: whole-run counters"
perf stat -d -d \
    ./build/relwithdebinfo/micro_benchmarks \
    --benchmark_filter="$FILTER" --benchmark_min_time=0.5s

echo "==> perf record: call graph sample"
perf record -g --freq=4000 -o bench_results/perf_$FILTER.data \
    ./build/relwithdebinfo/micro_benchmarks \
    --benchmark_filter="$FILTER" --benchmark_min_time=0.5s

echo "==> perf report: top hotspots"
perf report -i bench_results/perf_$FILTER.data --stdio | head -60
