// V2 program (SPEC.md section 3): parallel backtest over S strategies, C++20 std::thread.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include "backtest_core.hpp"
#include "common.hpp"

int main(int argc, char** argv) {
    const int64_t t_main = bench::now_ns();
    long S = 48, W = 0;
    long long B = -1;
    std::string dataset = "default";
    bool per_strategy = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", a);
                std::exit(1);
            }
            return argv[++i];
        };
        if (!std::strcmp(a, "--strategies")) S = std::atol(val());
        else if (!std::strcmp(a, "--bars")) B = std::atoll(val());
        else if (!std::strcmp(a, "--workers")) W = std::atol(val());
        else if (!std::strcmp(a, "--dataset")) dataset = val();
        else if (!std::strcmp(a, "--per-strategy")) per_strategy = true;
        else {
            std::fprintf(stderr,
                         "usage: backtest --strategies S --bars B --workers W "
                         "[--dataset default] [--per-strategy]\n");
            return 1;
        }
    }
    if (B < 0) B = dataset == "long" ? 2'000'000 : (dataset == "default" ? 150'000 : 5000);
    if (S < 1 || B < 1 || W < 0) {
        std::fprintf(stderr, "invalid arguments\n");
        return 1;
    }

    // ---- dataset (generated once, shared read-only)
    const int64_t g0 = bench::now_ns();
    bt::Dataset data(0);
    if (!bt::gen_dataset(dataset, static_cast<size_t>(B), data)) {
        std::fprintf(stderr, "unknown dataset %s\n", dataset.c_str());
        return 1;
    }
    const int64_t gen_ns = bench::now_ns() - g0;

    std::vector<bt::StratResult> results(static_cast<size_t>(S));
    int64_t spawn_ns = 0, compute_ns = 0;

    if (W == 0) {
        const int64_t c0 = bench::now_ns();
        for (long s = 0; s < S; ++s) results[s] = bt::run_strategy(static_cast<int>(s), data);
        compute_ns = bench::now_ns() - c0;
    } else {
        std::atomic<long> next{0};
        std::latch ready(W);  // every worker has started
        std::latch go(1);     // main releases work
        std::vector<std::thread> threads;
        threads.reserve(static_cast<size_t>(W));
        const bt::Dataset& d = data;
        const int64_t s0 = bench::now_ns();
        for (long w = 0; w < W; ++w) {
            threads.emplace_back([&] {
                ready.count_down();
                go.wait();
                for (;;) {
                    const long s = next.fetch_add(1, std::memory_order_relaxed);
                    if (s >= S) break;
                    results[s] = bt::run_strategy(static_cast<int>(s), d);  // distinct slot per s
                }
            });
        }
        ready.wait();
        const int64_t c0 = bench::now_ns();
        spawn_ns = c0 - s0;
        go.count_down();
        for (auto& t : threads) t.join();  // join() synchronizes-with: results visible
        compute_ns = bench::now_ns() - c0;
    }

    const bt::Aggregate agg = bt::aggregate(results);

    std::string per;
    if (per_strategy) {
        per = ",\"per_strategy\":[";
        char buf[512];
        for (size_t i = 0; i < results.size(); ++i) {
            const auto& r = results[i];
            std::snprintf(buf, sizeof buf,
                          "%s{\"s\":%d,\"trades\":%lld,\"wins\":%lld,\"losses\":%lld,"
                          "\"final_equity\":\"%.6f\",\"final_equity_bits\":\"%s\","
                          "\"max_dd\":\"%.9f\",\"max_dd_bits\":\"%s\"}",
                          i ? "," : "", r.s, static_cast<long long>(r.trades),
                          static_cast<long long>(r.wins), static_cast<long long>(r.losses),
                          r.final_equity, bench::bits(r.final_equity).c_str(), r.max_dd,
                          bench::bits(r.max_dd).c_str());
            per += buf;
        }
        per += "]";
    }

    const int64_t total_ns = bench::now_ns() - t_main;
    std::printf(
        "{\"lang\":\"cpp\",\"strategies\":%ld,\"bars\":%lld,\"workers\":%ld,\"dataset\":\"%s\","
        "\"gen_ns\":%lld,\"spawn_ns\":%lld,\"compute_ns\":%lld,\"total_ns\":%lld,"
        "\"total_trades\":%lld,\"sum_equity\":\"%.6f\",\"sum_equity_bits\":\"%s\","
        "\"strategies_hash\":%u%s}\n",
        S, B, W, dataset.c_str(), static_cast<long long>(gen_ns),
        static_cast<long long>(spawn_ns), static_cast<long long>(compute_ns),
        static_cast<long long>(total_ns), static_cast<long long>(agg.total_trades),
        agg.sum_equity, bench::bits(agg.sum_equity).c_str(), agg.strategies_hash, per.c_str());
    return 0;
}
