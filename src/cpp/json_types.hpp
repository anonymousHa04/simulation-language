// Typed structures for the V3 JSON corpus (expected/json/SCHEMA.md) and their checksums.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace jt {

struct Tick {
    int64_t seq{};
    int64_t ts{};
    std::string sym;
    double px{};
    int64_t qty{};
    std::string side;
    std::string venue;
};

struct Level {
    double px{};
    int64_t qty{};
    int64_t orders{};
};
struct BookSnapshot {
    std::string sym;
    int64_t ts{};
    int64_t seq{};
    std::vector<Level> bids;
    std::vector<Level> asks;
};

struct Bar {
    int64_t t{};
    double o{}, h{}, l{}, c{};
    int64_t v{};
};
struct BarSeries {
    std::string symbol;
    std::string interval;
    std::vector<Bar> bars;
};

struct Lot {
    double px{};
    int64_t qty{};
    int64_t ts{};
};
struct Greeks {
    double delta{}, gamma{}, vega{}, theta{};
};
struct Position {
    std::string sym;
    int64_t qty{};
    double avg_px{};
    std::vector<Lot> lots;
    Greeks greeks;
    std::vector<std::string> tags;
};
struct Limits {
    double max_notional{};
    int64_t max_pos{};
};
struct Account {
    std::string id;
    std::string currency;
    std::vector<Position> positions;
    Limits limits;
};
struct Flags {
    bool intraday{};
    bool stale{};
};
struct Meta {
    std::string source;
    int64_t version{};
    Flags flags;
};
struct Portfolio {
    std::string portfolio_id;
    int64_t as_of{};
    std::vector<Account> accounts;
    Meta meta;
};

// Semantic validation beyond presence/type (which the decoder enforces).
inline bool valid(const Tick& t) { return t.side == "buy" || t.side == "sell"; }
inline bool valid(const BookSnapshot&) { return true; }
inline bool valid(const BarSeries&) { return true; }
inline bool valid(const Portfolio&) { return true; }

inline std::string checksum(const Tick& d) {
    char b[256];
    std::snprintf(b, sizeof b, "%lld:%lld:%.6f:%s:%s", (long long)d.seq, (long long)d.qty, d.px,
                  d.sym.c_str(), d.side.c_str());
    return b;
}
inline std::string checksum(const BookSnapshot& d) {
    double s = 0.0;
    long long o = 0;
    for (const auto* side : {&d.bids, &d.asks})
        for (const auto& lv : *side) {
            s = s + lv.px * static_cast<double>(lv.qty);
            o += lv.orders;
        }
    char b[128];
    std::snprintf(b, sizeof b, "%.6f:%lld", s, o);
    return b;
}
inline std::string checksum(const BarSeries& d) {
    double s = 0.0;
    long long v = 0;
    for (const auto& bar : d.bars) {
        s = s + bar.c;
        v += bar.v;
    }
    char b[128];
    std::snprintf(b, sizeof b, "%.6f:%lld", s, v);
    return b;
}
inline std::string checksum(const Portfolio& d) {
    double s = 0.0, dl = 0.0;
    long long n = 0;
    for (const auto& a : d.accounts)
        for (const auto& p : a.positions) {
            ++n;
            dl = dl + p.greeks.delta;
            for (const auto& lot : p.lots) s = s + lot.px * static_cast<double>(lot.qty);
        }
    char b[160];
    std::snprintf(b, sizeof b, "%.6f:%lld:%.6f", s, n, dl);
    return b;
}

}  // namespace jt
