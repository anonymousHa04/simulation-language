// Backtest kernel (SPEC.md section 2), shared by v1bench trading_seq and backtest.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#include "common.hpp"

namespace bt {

inline constexpr int FAST[6] = {5, 8, 12, 16, 20, 26};
inline constexpr int SLOW[8] = {30, 50, 80, 120, 160, 200, 250, 300};
inline constexpr double TH[4] = {0.0, 0.0005, 0.001, 0.002};
inline constexpr double FEE = 0.0005;
inline constexpr double SLIP = 0.0002;
inline constexpr double CASH0 = 100000.0;

struct Dataset {
    std::vector<double> open, high, low, close;
    std::vector<uint32_t> volume;
    explicit Dataset(size_t B) : open(B), high(B), low(B), close(B), volume(B) {}
    size_t size() const { return close.size(); }
};

inline Dataset gen_default(size_t B, bool extreme = false) {
    Dataset d(B);
    bench::XorShift32 r(12345);
    double price = 100.0;
    for (size_t i = 0; i < B; ++i) {
        double u1 = r.f64();
        double u2 = r.f64();
        double u3 = r.f64();
        uint32_t vint = r.next();
        double vol = extreme ? 0.04 : (((i / 5000) % 2 == 0) ? 0.01 : 0.02);
        double ret = (u1 - 0.5) * vol;
        if (extreme && i % 1000 == 999) ret = ret * 12.5;
        double o = price;
        double c = o * (1.0 + ret);
        double h = std::max(o, c) * (1.0 + u2 * 0.005);
        double l = std::min(o, c) * (1.0 - u3 * 0.005);
        d.open[i] = o;
        d.high[i] = h;
        d.low[i] = l;
        d.close[i] = c;
        d.volume[i] = (vint % 1000000u) + 1000u;
        price = c;
    }
    return d;
}

// Returns false for an unknown dataset name.
inline bool gen_dataset(const std::string& name, size_t B, Dataset& out) {
    if (name == "default" || name == "long") {
        out = gen_default(B);
    } else if (name == "extreme") {
        out = gen_default(B, true);
    } else if (name == "zero_volume") {
        out = gen_default(B);
        std::fill(out.volume.begin(), out.volume.end(), 0u);
    } else if (name == "missing") {
        out = gen_default(B);
        const double nan = std::numeric_limits<double>::quiet_NaN();
        for (size_t i = 0; i < B; ++i)
            if (i % 97 == 50) out.close[i] = nan;
    } else if (name == "flat") {
        Dataset d(B);
        std::fill(d.open.begin(), d.open.end(), 100.0);
        std::fill(d.high.begin(), d.high.end(), 100.0);
        std::fill(d.low.begin(), d.low.end(), 100.0);
        std::fill(d.close.begin(), d.close.end(), 100.0);
        std::fill(d.volume.begin(), d.volume.end(), 1000u);
        out = std::move(d);
    } else if (name == "losing") {
        static constexpr double LV[3] = {100.0, 101.0, 99.0};
        Dataset d(B);
        double prev = 100.0;
        for (size_t i = 0; i < B; ++i) {
            double c = LV[(i / 400) % 3];
            double o = prev;
            d.open[i] = o;
            d.close[i] = c;
            d.high[i] = std::max(o, c) + 0.01;
            d.low[i] = std::min(o, c) - 0.01;
            d.volume[i] = 1000u;
            prev = c;
        }
        out = std::move(d);
    } else if (name == "uptrend" || name == "downtrend") {
        const bool up = name == "uptrend";
        Dataset d(B);
        double prev = up ? 100.0 : 200.0;
        for (size_t i = 0; i < B; ++i) {
            double c = up ? (100.0 + 0.01 * static_cast<double>(i))
                          : (200.0 - 0.01 * static_cast<double>(i));
            double o = prev;
            double h, l;
            if (up) {
                h = c + 0.05;
                l = o - 0.05;
            } else {
                h = o + 0.05;
                l = c - 0.05;
            }
            d.open[i] = o;
            d.high[i] = h;
            d.low[i] = l;
            d.close[i] = c;
            d.volume[i] = 1000u;
            prev = c;
        }
        out = std::move(d);
    } else {
        return false;
    }
    return true;
}

struct StratResult {
    int s = 0;
    int64_t trades = 0, wins = 0, losses = 0;
    double final_equity = 0.0, max_dd = 0.0;
};

// §2.4 with explicit parameters over the first B bars of raw arrays (V4: shipped / mmapped bars).
inline StratResult run_params_raw(int s, int fast, int slow, double th, const double* high, const double* low,
                                  const double* close, const uint32_t* volume, size_t B) {
    const double af = 2.0 / (static_cast<double>(fast) + 1.0);
    const double as = 2.0 / (static_cast<double>(slow) + 1.0);

    double ema_f = close[0], ema_s = close[0], rng_ema = high[0] - low[0];
    double cash = CASH0, entry_cost = 0.0, last = close[0];
    int64_t qty = 0;
    double peak = CASH0, max_dd = 0.0;
    int64_t trades = 0, wins = 0, losses = 0;

    auto sell = [&](double px) {
        double fill = px * (1.0 - SLIP);
        double proceeds = static_cast<double>(qty) * fill;
        double fee = proceeds * FEE;
        cash = cash + proceeds - fee;
        double pnl = (proceeds - fee) - entry_cost;
        if (pnl > 0) ++wins; else ++losses;
        qty = 0;
        ++trades;
    };

    for (size_t i = 1; i < B; ++i) {
        const double c = close[i];
        if (std::isnan(c)) continue;
        ema_f = ema_f + af * (c - ema_f);
        ema_s = ema_s + as * (c - ema_s);
        rng_ema = rng_ema + as * ((high[i] - low[i]) - rng_ema);
        last = c;
        if (i >= static_cast<size_t>(slow)) {
            const double diff = (ema_f - ema_s) / ema_s;
            if (qty == 0) {
                if (diff > th && volume[i] > 0 && (rng_ema / c) < 0.02) {
                    double fill = c * (1.0 + SLIP);
                    int64_t q = static_cast<int64_t>(
                        std::floor((cash * 0.95) / (fill * (1.0 + FEE))));
                    if (q > 0) {
                        double cost = static_cast<double>(q) * fill;
                        double fee = cost * FEE;
                        cash = cash - cost - fee;
                        qty = q;
                        entry_cost = cost + fee;
                        ++trades;
                    }
                }
            } else if (diff < -th) {
                sell(c);
            }
        }
        const double equity = cash + static_cast<double>(qty) * c;
        if (equity > peak) peak = equity;
        const double dd = (peak - equity) / peak;
        if (dd > max_dd) max_dd = dd;
    }
    if (qty > 0) sell(last);
    return StratResult{s, trades, wins, losses, cash, max_dd};
}

// §2.4 with explicit parameters over the first B bars of d (B <= d.size()).
inline StratResult run_params(int s, int fast, int slow, double th, const Dataset& d, size_t B) {
    return run_params_raw(s, fast, slow, th, d.high.data(), d.low.data(), d.close.data(), d.volume.data(), B);
}

inline StratResult run_strategy_raw(int s, const double* high, const double* low, const double* close,
                                    const uint32_t* volume, size_t B) {
    return run_params_raw(s, FAST[s % 6], SLOW[(s / 6) % 8], TH[(s / 48) % 4], high, low, close, volume, B);
}

inline StratResult run_strategy(int s, const Dataset& d) {
    return run_params(s, FAST[s % 6], SLOW[(s / 6) % 8], TH[(s / 48) % 4], d, d.size());
}

struct Aggregate {
    int64_t total_trades = 0;
    double sum_equity = 0.0;
    uint32_t strategies_hash = 0;
};

// results must be indexed by strategy s (results[s].s == s).
inline Aggregate aggregate(const std::vector<StratResult>& results) {
    Aggregate a;
    std::string parts;
    parts.reserve(results.size() * 48);
    char buf[160];
    for (const auto& r : results) {
        a.total_trades += r.trades;
        a.sum_equity = a.sum_equity + r.final_equity;
        int n = std::snprintf(buf, sizeof buf, "%d:%lld:%lld:%lld:%.6f:%.9f;", r.s,
                              static_cast<long long>(r.trades), static_cast<long long>(r.wins),
                              static_cast<long long>(r.losses), r.final_equity, r.max_dd);
        parts.append(buf, static_cast<size_t>(n));
    }
    a.strategies_hash = bench::fnv1a32(parts);
    return a;
}

}  // namespace bt
