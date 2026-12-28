# Linux Validation Runbook

> **Status:** Linux **aarch64** validation has been executed (Ubuntu 24.04
> VM, 4 vCPU, gcc 13.3): all suites pass — see
> [linux-validation-results.md](linux-validation-results.md). The
> **x86-64 bare-metal** run is still pending; use
> `./scripts/linux-validate.sh` on the target box. This runbook explains
> what that script does and how to interpret the output.

The macOS (Apple M2) numbers in `docs/performance-analysis.md` are the
development baseline. This runbook produces the publication-quality Linux
x86-64 results the project's benchmark claims should ultimately rest on.
**Absolute latencies are never compared across platforms**; the Linux run
is a separate baseline recorded with its full environment.

## 0. Prerequisites (one-time)

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build \
    linux-tools-common linux-tools-generic python3
sudo sysctl kernel.perf_event_paranoid=1   # or run perf as root
git clone <this repository> && cd StockTrading
```

## 1. Record the environment

```bash
uname -a; cat /etc/os-release | head -2
lscpu | grep -E "Model name|Socket|Core|Thread|MHz"
free -h
gcc --version | head -1; clang++ --version | head -1 || true
cmake --version | head -1; ninja --version
uptime   # record load average; ideally < 1 before benchmarking
```

Record: CPU model, physical cores, SMT state, memory, kernel, compiler,
build flags (below), and load. Pin benchmarks to a core subset when the
machine has siblings/other users:

```bash
# affinity experiment (record whether SMT siblings were included)
taskset -c 0-3 ./build/release-native/latency_bench \
    --engine=sharded --book=reference --mode=add_cross \
    --depth=100 --threads=4 --ops=1000000
taskset -c 0,2,4,6 ./build/release-native/latency_bench \
    --engine=sharded --book=reference --mode=add_cross \
    --depth=100 --threads=4 --ops=1000000   # no SMT siblings
```

## 2. Correctness suites (all must pass)

```bash
cmake --preset debug      && cmake --build --preset debug      -j && ctest --preset debug
cmake --preset release    && cmake --build --preset release    -j && ctest --preset release
cmake --preset asan       && cmake --build --preset asan       -j && ctest --preset asan
cmake --preset tsan       && cmake --build --preset tsan       -j && ctest --preset tsan
cmake --preset relwithdebinfo && cmake --build --preset relwithdebinfo -j
```

`ctest --preset tsan` exercises the multi-threaded conservation property
tests over all four engine/book combinations plus the market-data socket
tests — the concurrency evidence.

## 3. Reproducible benchmark pipeline

```bash
cmake --preset release-native && cmake --build --preset release-native -j
./scripts/run_benchmarks.sh     # needs ninja on PATH
```

Wait — the pipeline configures its own `release` preset. For `-march=native`
numbers, build `release-native` and run the binaries directly:

```bash
./build/release-native/micro_benchmarks \
    --benchmark_format=json --benchmark_out=bench_results/micro_linux.json
```

## 4. perf: whole-run counters and hotspots

```bash
./scripts/bench_linux.sh BM_AddCross
./scripts/bench_linux.sh BM_ContentionAddCross
```

`perf stat -d -d` reports cycles, instructions, IPC, L1/LLC cache misses,
branch misses; `perf report` shows the top call-graph hotspots. Optionally
flame graphs:

```bash
git clone https://github.com/brendangregg/FlameGraph
perf script -i bench_results/perf_BM_AddCross.data | \
    FlameGraph/stackcollapse-perf.pl | FlameGraph/flamegraph.pl > add_cross.svg
```

## 5. Record the results

Fill in the template below, save as
`bench_results/linux-validation.md`, and update
`docs/performance-analysis.md` with the Linux table (keeping the macOS
table as a separate baseline).

```markdown
# Linux validation results
- date, host, CPU model, cores/SMT, RAM, kernel, compiler, flags
- load average during runs; affinity used
- suites: debug/release/asan/tsan -> pass/fail
- throughput table (ops/s): engine x threads x workload
- latency percentiles: p50/p99/p99.9 per workload
- perf stat: IPC, cache misses, branch misses per benchmark
- hotspots: top 5 functions with percentages
- deviations from the macOS baseline and hypotheses
```

## 6. Interpretation checklist

- Sharded vs global at 1/2/4/8/16 threads: does the 3.1x @ 4-thread
  scaling hold on x86? Where does SMT change the picture?
- Same-symbol contention: confirm the hot-symbol collapse.
- Cache/branch counters: confirm the arena book's advantage shows as
  fewer LLC misses on cancel/market workloads.
- If results differ materially from macOS: hypothesize (core topology,
  allocator, kernel) and record — do not silently replace numbers.

## 7. Troubleshooting

- **TSan: "unexpected memory mapping"** on newer kernels (mmap ASLR
  entropy too high for TSan; seen on Ubuntu 24.04 with kernel 6.8):
  `sudo sysctl -w vm.mmap_rnd_bits=28` then rerun. Without this the TSan
  *configure probe* fails inside Google Benchmark ("Failed to determine
  the source files for the regular expression backend").
- **perf: "Access to performance monitoring and operations is limited"**:
  `sudo sysctl -w kernel.perf_event_paranoid=1` (or run as root).
- **Benchmarks killed (OOM)**: the micro-benchmark suite includes
  depth-10,000 workloads with a mixed order flow; run the validation on
  a machine/VM with at least **2 GB RAM**. (A 1 GB VM was OOM-killed.)
- **ASan timeouts on very small/loaded machines**: the integration tests
  have generous wall-clock deadlines (30-120 s) as safety nets; a 1-vCPU
  ASan run still needs several minutes for the concurrency property
  tests (they are intentionally heavy). Use 4 vCPUs when available.
- The one-command run is `./scripts/linux-validate.sh` (add
  `--skip-benchmarks` for a quick correctness-only pass).
