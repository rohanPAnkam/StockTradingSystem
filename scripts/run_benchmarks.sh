#!/usr/bin/env bash
# Reproducible benchmark pipeline (Phase 5).
#
# Builds the release configuration, runs the Google Benchmark suite and the
# latency harness across the full workload matrix, then produces an analysis
# report with scripts/analyze_benchmarks.py.
#
# Outputs land in bench_results/ (git-ignored).
set -euo pipefail
cd "$(dirname "$0")/.."

# Locate ninja: system install or the workspace-local binary in .tools/.
if command -v ninja >/dev/null 2>&1; then
    NINJA=ninja
elif [ -x .tools/ninja ]; then
    NINJA="$(pwd)/.tools/ninja"
else
    echo "ninja not found" >&2
    echo "install it (apt/brew install ninja) or drop a binary in .tools/" >&2
    exit 1
fi

export PATH="$(dirname "$NINJA"):$PATH"

echo "==> Configuring release build"
cmake --preset release >/dev/null

echo "==> Building release"
cmake --build --preset release -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

mkdir -p bench_results

echo "==> Google Benchmark suite (steady-state workloads, reference vs optimized)"
./build/release/micro_benchmarks \
    --benchmark_format=json \
    --benchmark_min_time=0.5s \
    --benchmark_out=bench_results/micro_benchmarks.json

echo "==> Latency harness matrix (per-op latency + percentiles)"
LATENCY_CSV=bench_results/latency.csv
rm -f "$LATENCY_CSV"

for book in reference optimized; do
    for mode in add_cross add_resting market_sweep cancel mixed; do
        for depth in 10 100 1000 10000; do
            ./build/release/latency_bench \
                --book="$book" --mode="$mode" --depth="$depth" \
                --threads=1 --ops=1000000 \
                --csv="$LATENCY_CSV" >/dev/null
        done
    done
done

echo "==> Contention scaling (global vs per-symbol sharded engines;"
echo "    1-thread baselines come from the matrix above)"
for engine in global sharded; do
    for book in reference optimized; do
        for threads in 1 2 4 8 16; do
            ./build/release/latency_bench \
                --engine="$engine" --book="$book" --mode=add_cross \
                --depth=100 --threads="$threads" --ops=200000 \
                --csv="$LATENCY_CSV" >/dev/null
        done
    done
done

echo "==> Canonical latency JSON (used in documentation; also appended to the"
echo "    CSV so report.md quotes the canonical run, not the noisy matrix row)"
./build/release/latency_bench \
    --book=optimized --mode=add_cross --depth=100 \
    --threads=1 --ops=2000000 \
    --json=bench_results/latency_add_cross_optimized.json \
    --csv="$LATENCY_CSV"

echo "==> Analyzing results"
python3 scripts/analyze_benchmarks.py \
    --csv "$LATENCY_CSV" \
    --json bench_results/micro_benchmarks.json \
    --out bench_results/report.md

echo "Done. See bench_results/report.md"
