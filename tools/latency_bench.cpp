// Latency harness (Phase 5).
//
// Measures per-operation latency of the matching engine with
// std::chrono::steady_clock and reports throughput plus latency percentiles
// (min, p50, p90, p99, p99.9, max, mean). Timed region covers exactly the
// engine call; workload upkeep/refill happens outside the timed region.
//
// Usage:
//   latency_bench --book=reference|optimized --mode=add_cross
//                 --depth=100 --threads=1 --ops=1000000
//                 [--json=out.json] [--csv=out.csv]
//
// Modes: add_cross add_resting market_sweep cancel mixed
//
// Note: steady_clock has ~20-30 ns call overhead on macOS; treat absolute
// numbers as lower-precision and prefer relative comparisons (see
// docs/benchmark-methodology.md). Use Linux perf for precise cycles.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"
#include "exchange/sharded_engine.h"

#include "workload.h"

namespace exchange::bench {
namespace {

using Clock = std::chrono::steady_clock;
using WorkMode = WorkloadMode;

struct Config {
    std::string book{"reference"};
    std::string engine{"global"}; // "global" | "sharded"
    std::string mode{"add_cross"};
    std::size_t depth{100};
    unsigned threads{1};
    std::uint64_t ops{1'000'000};
    std::string json_out;
    std::string csv_out;
};

struct Result {
    std::string book;
    std::string mode;
    std::size_t depth{0};
    unsigned threads{1};
    std::uint64_t ops{0};
    double throughput_ops_per_sec{0};
    std::vector<std::uint64_t> latencies_ns;
};

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' ||
                          s.back() == '\r' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

std::string cpu_model() {
    std::string out;
    const char* cmd = nullptr;
#if defined(__APPLE__)
    cmd = "sysctl -n machdep.cpu.brand_string 2>/dev/null";
#elif defined(__linux__)
    cmd = "grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2";
#endif
    if (cmd != nullptr) {
        FILE* pipe = popen(cmd, "r");
        if (pipe != nullptr) {
            char buffer[256]{};
            if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
                out = trim(buffer);
            }
            pclose(pipe);
        }
    }
    if (out.empty()) out = "unknown";
    return out;
}

const char* compiler() {
#if defined(__clang__)
    return "clang " __clang_version__;
#elif defined(__GNUC__)
    return "gcc " __VERSION__;
#else
    return "unknown";
#endif
}

const char* os_name() {
#if defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown";
#endif
}

// ---------------------------------------------------------------------------
// Percentiles
// ---------------------------------------------------------------------------
struct Percentiles {
    std::uint64_t min{0}, max{0}, mean{0};
    std::uint64_t p50{0}, p90{0}, p99{0}, p999{0};
};

Percentiles compute_percentiles(std::vector<std::uint64_t> latencies) {
    Percentiles out;
    if (latencies.empty()) return out;
    std::sort(latencies.begin(), latencies.end());

    const std::size_t n = latencies.size();
    const auto pct = [&](double p) -> std::uint64_t {
        std::size_t index = static_cast<std::size_t>(p * static_cast<double>(n));
        if (index >= n) index = n - 1;
        return latencies[index];
    };

    std::uint64_t sum = 0;
    for (std::uint64_t value : latencies) {
        sum += value;
    }
    out.min = latencies.front();
    out.max = latencies.back();
    out.mean = sum / n;
    out.p50 = pct(0.50);
    out.p90 = pct(0.90);
    out.p99 = pct(0.99);
    out.p999 = pct(0.999);
    return out;
}

// ---------------------------------------------------------------------------
// Runner (templated on the engine; book comes from Engine::BookType)
// ---------------------------------------------------------------------------
template <typename Engine>
Result run_workload(const Config& cfg, WorkMode mode) {
    using Book = typename Engine::BookType;
    constexpr std::uint64_t kWarmup = 100'000;

    Engine engine;
    std::vector<std::thread> threads;
    std::vector<std::vector<std::uint64_t>> per_thread_latencies(cfg.threads);

    std::atomic<std::int64_t> loop_start_ns{
        std::numeric_limits<std::int64_t>::max()};
    std::atomic<std::int64_t> loop_end_ns{0};

    const auto update_min = [](std::atomic<std::int64_t>& atom,
                               std::int64_t value) {
        std::int64_t current = atom.load(std::memory_order_relaxed);
        while (value < current &&
               !atom.compare_exchange_weak(current, value,
                                           std::memory_order_relaxed)) {
        }
    };
    const auto update_max = [](std::atomic<std::int64_t>& atom,
                               std::int64_t value) {
        std::int64_t current = atom.load(std::memory_order_relaxed);
        while (value > current &&
               !atom.compare_exchange_weak(current, value,
                                           std::memory_order_relaxed)) {
        }
    };

    for (unsigned t = 0; t < cfg.threads; ++t) {
        threads.emplace_back([&, t] {
            const std::string symbol = "SYM" + std::to_string(t);
            Workload<Book> workload(mode, cfg.depth,
                                    0xBEEF + static_cast<std::uint64_t>(t));
            workload.build(engine, symbol);

            // Warmup (untimed): warms allocators, caches, branch predictors.
            for (std::uint64_t i = 0; i < kWarmup; ++i) {
                if (workload.upkeep_due()) workload.upkeep(engine, symbol);
                workload.step(engine, symbol);
            }

            auto& latencies = per_thread_latencies[t];
            latencies.reserve(cfg.ops);

            const auto thread_start = Clock::now();
            update_min(loop_start_ns,
                       std::chrono::duration_cast<std::chrono::nanoseconds>(
                           thread_start.time_since_epoch())
                           .count());
            for (std::uint64_t i = 0; i < cfg.ops; ++i) {
                if (workload.upkeep_due()) {
                    workload.upkeep(engine, symbol); // untimed
                }
                const auto before = Clock::now();
                workload.step(engine, symbol);
                const auto after = Clock::now();
                latencies.push_back(
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            after - before)
                            .count()));
            }
            const auto thread_end = Clock::now();
            update_max(loop_end_ns,
                       std::chrono::duration_cast<std::chrono::nanoseconds>(
                           thread_end.time_since_epoch())
                           .count());
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    Result result;
    result.book = cfg.engine == "sharded" ? "sharded/" + cfg.book : cfg.book;
    result.mode = cfg.mode;
    result.depth = cfg.depth;
    result.threads = cfg.threads;
    result.ops = cfg.ops * cfg.threads;

    const double wall_seconds =
        static_cast<double>(loop_end_ns.load() - loop_start_ns.load()) / 1e9;
    result.throughput_ops_per_sec =
        static_cast<double>(result.ops) / wall_seconds;

    result.latencies_ns.reserve(result.ops);
    for (const auto& latencies : per_thread_latencies) {
        result.latencies_ns.insert(result.latencies_ns.end(),
                                   latencies.begin(), latencies.end());
    }
    return result;
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------
void emit_json(const Result& result, const Percentiles& percentiles,
               std::FILE* out) {
    std::fprintf(out,
                 "{\n"
                 "  \"hardware\": {\"cpu\": \"%s\", \"os\": \"%s\"},\n"
                 "  \"compiler\": \"%s\",\n"
                 "  \"book\": \"%s\",\n"
                 "  \"mode\": \"%s\",\n"
                 "  \"depth\": %zu,\n"
                 "  \"threads\": %u,\n"
                 "  \"ops\": %" PRIu64 ",\n"
                 "  \"throughput_ops_per_sec\": %.1f,\n"
                 "  \"latency_ns\": {\n"
                 "    \"min\": %" PRIu64 ",\n"
                 "    \"p50\": %" PRIu64 ",\n"
                 "    \"p90\": %" PRIu64 ",\n"
                 "    \"p99\": %" PRIu64 ",\n"
                 "    \"p999\": %" PRIu64 ",\n"
                 "    \"max\": %" PRIu64 ",\n"
                 "    \"mean\": %" PRIu64 "\n"
                 "  }\n"
                 "}\n",
                 cpu_model().c_str(), os_name(), compiler(),
                 result.book.c_str(), result.mode.c_str(), result.depth,
                 result.threads, result.ops, result.throughput_ops_per_sec,
                 percentiles.min, percentiles.p50, percentiles.p90,
                 percentiles.p99, percentiles.p999, percentiles.max,
                 percentiles.mean);
}

void emit_csv_line(const Result& result, const Percentiles& percentiles,
                   std::FILE* out) {
    std::fprintf(out,
                 "%s,%s,%zu,%u,%" PRIu64 ",%.1f,%" PRIu64 ",%" PRIu64
                 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                 "\n",
                 result.book.c_str(), result.mode.c_str(), result.depth,
                 result.threads, result.ops, result.throughput_ops_per_sec,
                 percentiles.min, percentiles.p50, percentiles.p90,
                 percentiles.p99, percentiles.p999, percentiles.max,
                 percentiles.mean);
}

const char* kCsvHeader =
    "book,mode,depth,threads,ops,throughput_ops_per_sec,"
    "lat_min_ns,lat_p50_ns,lat_p90_ns,lat_p99_ns,lat_p999_ns,lat_max_ns,"
    "lat_mean_ns\n";

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------
void usage() {
    std::printf(
        "usage: latency_bench --book=reference|optimized\n"
        "                     [--engine=global|sharded]\n"
        "                     --mode=add_cross|add_resting|market_sweep|"
        "cancel|mixed\n"
        "                     [--depth=100] [--threads=1] [--ops=1000000]\n"
        "                     [--json=FILE] [--csv=FILE]\n");
}

bool parse_config(int argc, char** argv, Config& config) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const char* eq = std::strchr(arg, '=');
        if (eq == nullptr) return false;
        const std::string key(arg, static_cast<std::size_t>(eq - arg));
        const std::string value(eq + 1);
        if (key == "--book") {
            config.book = value;
        } else if (key == "--engine") {
            config.engine = value;
        } else if (key == "--mode") {
            config.mode = value;
        } else if (key == "--depth") {
            config.depth = static_cast<std::size_t>(std::strtoull(
                value.c_str(), nullptr, 10));
        } else if (key == "--threads") {
            config.threads = static_cast<unsigned>(
                std::strtoul(value.c_str(), nullptr, 10));
        } else if (key == "--ops") {
            config.ops = std::strtoull(value.c_str(), nullptr, 10);
        } else if (key == "--json") {
            config.json_out = value;
        } else if (key == "--csv") {
            config.csv_out = value;
        } else {
            return false;
        }
    }
    if (config.book != "reference" && config.book != "optimized") return false;
    if (config.engine != "global" && config.engine != "sharded") return false;
    if (config.mode != "add_cross" && config.mode != "add_resting" &&
        config.mode != "market_sweep" && config.mode != "cancel" &&
        config.mode != "mixed") {
        return false;
    }
    if (config.ops == 0 || config.threads == 0 || config.depth == 0) {
        return false;
    }
    return true;
}

WorkMode parse_mode(const std::string& mode) {
    if (mode == "add_cross") return WorkMode::AddCross;
    if (mode == "add_resting") return WorkMode::AddResting;
    if (mode == "market_sweep") return WorkMode::MarketSweep;
    if (mode == "cancel") return WorkMode::Cancel;
    return WorkMode::Mixed;
}

} // namespace
} // namespace exchange::bench

int main(int argc, char** argv) {
    using namespace exchange::bench;

    Config config;
    if (!parse_config(argc, argv, config)) {
        usage();
        return 2;
    }

    const WorkMode mode = parse_mode(config.mode);

    Result result;
    if (config.book == "reference" && config.engine == "global") {
        result = run_workload<exchange::MatchingEngine<exchange::OrderBook>>(
            config, mode);
    } else if (config.book == "optimized" && config.engine == "global") {
        result =
            run_workload<exchange::MatchingEngine<exchange::FastOrderBook>>(
                config, mode);
    } else if (config.book == "reference" && config.engine == "sharded") {
        result =
            run_workload<exchange::ShardedMatchingEngine<exchange::OrderBook>>(
                config, mode);
    } else {
        result = run_workload<
            exchange::ShardedMatchingEngine<exchange::FastOrderBook>>(config,
                                                                      mode);
    }

    const Percentiles percentiles =
        compute_percentiles(std::move(result.latencies_ns));

    std::printf("book        : %s\n", result.book.c_str());
    std::printf("mode        : %s\n", result.mode.c_str());
    std::printf("depth       : %zu\n", result.depth);
    std::printf("threads     : %u\n", result.threads);
    std::printf("ops         : %" PRIu64 "\n", result.ops);
    std::printf("throughput  : %.1f ops/s\n", result.throughput_ops_per_sec);
    std::printf("latency     : min=%" PRIu64 " p50=%" PRIu64 " p90=%" PRIu64
                " p99=%" PRIu64 " p99.9=%" PRIu64 " max=%" PRIu64
                " mean=%" PRIu64 " ns\n",
                percentiles.min, percentiles.p50, percentiles.p90,
                percentiles.p99, percentiles.p999, percentiles.max,
                percentiles.mean);
    std::printf("cpu         : %s\n", cpu_model().c_str());
    std::printf("compiler    : %s\n", compiler());

    if (!config.json_out.empty()) {
        if (std::FILE* out = std::fopen(config.json_out.c_str(), "w")) {
            emit_json(result, percentiles, out);
            std::fclose(out);
            std::printf("json written: %s\n", config.json_out.c_str());
        } else {
            std::printf("error: cannot write %s\n", config.json_out.c_str());
            return 1;
        }
    }

    if (!config.csv_out.empty()) {
        // Header detection must survive an existing-but-empty file (a
        // crash between `rm` and the first write) — L9 in
        // docs/audit-report.md.
        bool write_header = true;
        {
            std::ifstream existing(config.csv_out);
            if (existing) {
                std::string first_line;
                if (std::getline(existing, first_line) &&
                    first_line.rfind("book,mode,", 0) == 0) {
                    write_header = false;
                }
            }
        }
        if (std::FILE* out =
                std::fopen(config.csv_out.c_str(), write_header ? "w" : "a")) {
            if (write_header) {
                std::fputs(kCsvHeader, out);
            }
            emit_csv_line(result, percentiles, out);
            std::fclose(out);
            std::printf("csv written : %s\n", config.csv_out.c_str());
        } else {
            std::printf("error: cannot write %s\n", config.csv_out.c_str());
            return 1;
        }
    }

    return 0;
}
