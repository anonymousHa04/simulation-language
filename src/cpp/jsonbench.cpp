// V3 JSON benchmark (SPEC.md §5.3).
// Primary build: glaze (compile-time reflection over the typed structs in json_types.hpp).
// -DJSON_NLOHMANN build: nlohmann/json DOM + hand-written strict from_json/to_json ("cpp-nlohmann").
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "common.hpp"
#include "json_types.hpp"

namespace bench {
extern std::atomic<uint64_t> g_alloc_count;
extern std::atomic<uint64_t> g_alloc_bytes;
}  // namespace bench

#ifndef JSON_NLOHMANN
// ============================================================ glaze codec
#include <glaze/glaze.hpp>

static constexpr const char* LANG = "cpp";
// Unknown keys are ignored (SCHEMA.md); every struct member is required; any type mismatch
// (e.g. "qty":"3537" or 1.5 for an int) is a parse error; trailing garbage is rejected.
struct strict_opts : glz::opts {
    bool validate_skipped = true;              // unknown fields must still be well-formed JSON
    bool validate_trailing_whitespace = true;  // reject trailing garbage after the document
};
static constexpr strict_opts READ_OPTS = [] {
    strict_opts o{};
    o.null_terminated = false;  // NDJSON lines are string_views into one buffer
    o.error_on_unknown_keys = false;
    o.error_on_missing_keys = true;
    return o;
}();

template <class T>
static bool decode(T& out, std::string_view text) {
    auto ec = glz::read<READ_OPTS>(out, text);
    return !ec && jt::valid(out);
}
template <class T>
static void encode(const T& v, std::string& out) {
    (void)glz::write_json(v, out);
}

#else
// ============================================================ nlohmann codec
#include <nlohmann/json.hpp>

static constexpr const char* LANG = "cpp-nlohmann";
using nlohmann::json;

struct bad_doc {};
static const json& field(const json& j, const char* k) {
    auto it = j.find(k);
    if (it == j.end()) throw bad_doc{};
    return *it;
}
static int64_t get_int(const json& j, const char* k) {
    const json& v = field(j, k);
    if (v.is_number_integer()) return v.get<int64_t>();
    throw bad_doc{};
}
static double get_dbl(const json& j, const char* k) {
    const json& v = field(j, k);
    if (!v.is_number()) throw bad_doc{};
    return v.get<double>();
}
static std::string get_str(const json& j, const char* k) {
    const json& v = field(j, k);
    if (!v.is_string()) throw bad_doc{};
    return v.get<std::string>();
}
static bool get_bool(const json& j, const char* k) {
    const json& v = field(j, k);
    if (!v.is_boolean()) throw bad_doc{};
    return v.get<bool>();
}
static const json& get_obj(const json& j, const char* k) {
    const json& v = field(j, k);
    if (!v.is_object()) throw bad_doc{};
    return v;
}
template <class T, class F>
static std::vector<T> get_arr(const json& j, const char* k, F&& f) {
    const json& v = field(j, k);
    if (!v.is_array()) throw bad_doc{};
    std::vector<T> out;
    out.reserve(v.size());
    for (const auto& e : v) {
        if (!e.is_object()) throw bad_doc{};
        out.push_back(f(e));
    }
    return out;
}

namespace jt {
static void from(const json& j, Tick& t) {
    if (!j.is_object()) throw bad_doc{};
    t.seq = get_int(j, "seq"); t.ts = get_int(j, "ts"); t.sym = get_str(j, "sym");
    t.px = get_dbl(j, "px"); t.qty = get_int(j, "qty"); t.side = get_str(j, "side");
    t.venue = get_str(j, "venue");
}
static Level level(const json& j) { return {get_dbl(j, "px"), get_int(j, "qty"), get_int(j, "orders")}; }
static void from(const json& j, BookSnapshot& d) {
    if (!j.is_object()) throw bad_doc{};
    d.sym = get_str(j, "sym"); d.ts = get_int(j, "ts"); d.seq = get_int(j, "seq");
    d.bids = get_arr<Level>(j, "bids", level); d.asks = get_arr<Level>(j, "asks", level);
}
static void from(const json& j, BarSeries& d) {
    if (!j.is_object()) throw bad_doc{};
    d.symbol = get_str(j, "symbol"); d.interval = get_str(j, "interval");
    d.bars = get_arr<Bar>(j, "bars", [](const json& b) {
        return Bar{get_int(b, "t"), get_dbl(b, "o"), get_dbl(b, "h"), get_dbl(b, "l"), get_dbl(b, "c"), get_int(b, "v")};
    });
}
static Position position(const json& p) {
    Position r;
    r.sym = get_str(p, "sym"); r.qty = get_int(p, "qty"); r.avg_px = get_dbl(p, "avg_px");
    r.lots = get_arr<Lot>(p, "lots", [](const json& l) { return Lot{get_dbl(l, "px"), get_int(l, "qty"), get_int(l, "ts")}; });
    const json& g = get_obj(p, "greeks");
    r.greeks = {get_dbl(g, "delta"), get_dbl(g, "gamma"), get_dbl(g, "vega"), get_dbl(g, "theta")};
    const json& tags = field(p, "tags");
    if (!tags.is_array()) throw bad_doc{};
    for (const auto& t : tags) {
        if (!t.is_string()) throw bad_doc{};
        r.tags.push_back(t.get<std::string>());
    }
    return r;
}
static void from(const json& j, Portfolio& d) {
    if (!j.is_object()) throw bad_doc{};
    d.portfolio_id = get_str(j, "portfolio_id"); d.as_of = get_int(j, "as_of");
    d.accounts = get_arr<Account>(j, "accounts", [](const json& a) {
        Account r;
        r.id = get_str(a, "id"); r.currency = get_str(a, "currency");
        r.positions = get_arr<Position>(a, "positions", position);
        const json& l = get_obj(a, "limits");
        r.limits = {get_dbl(l, "max_notional"), get_int(l, "max_pos")};
        return r;
    });
    const json& m = get_obj(j, "meta");
    d.meta.source = get_str(m, "source"); d.meta.version = get_int(m, "version");
    const json& f = get_obj(m, "flags");
    d.meta.flags = {get_bool(f, "intraday"), get_bool(f, "stale")};
}

static json to(const Tick& t) {
    return {{"seq", t.seq}, {"ts", t.ts}, {"sym", t.sym}, {"px", t.px}, {"qty", t.qty}, {"side", t.side}, {"venue", t.venue}};
}
static json to(const BookSnapshot& d) {
    auto lv = [](const std::vector<Level>& v) {
        json a = json::array();
        for (const auto& l : v) a.push_back({{"px", l.px}, {"qty", l.qty}, {"orders", l.orders}});
        return a;
    };
    return {{"sym", d.sym}, {"ts", d.ts}, {"seq", d.seq}, {"bids", lv(d.bids)}, {"asks", lv(d.asks)}};
}
static json to(const BarSeries& d) {
    json bars = json::array();
    for (const auto& b : d.bars) bars.push_back({{"t", b.t}, {"o", b.o}, {"h", b.h}, {"l", b.l}, {"c", b.c}, {"v", b.v}});
    return {{"symbol", d.symbol}, {"interval", d.interval}, {"bars", std::move(bars)}};
}
static json to(const Portfolio& d) {
    json accts = json::array();
    for (const auto& a : d.accounts) {
        json pos = json::array();
        for (const auto& p : a.positions) {
            json lots = json::array();
            for (const auto& l : p.lots) lots.push_back({{"px", l.px}, {"qty", l.qty}, {"ts", l.ts}});
            pos.push_back({{"sym", p.sym}, {"qty", p.qty}, {"avg_px", p.avg_px}, {"lots", std::move(lots)},
                           {"greeks", {{"delta", p.greeks.delta}, {"gamma", p.greeks.gamma}, {"vega", p.greeks.vega}, {"theta", p.greeks.theta}}},
                           {"tags", p.tags}});
        }
        accts.push_back({{"id", a.id}, {"currency", a.currency}, {"positions", std::move(pos)},
                         {"limits", {{"max_notional", a.limits.max_notional}, {"max_pos", a.limits.max_pos}}}});
    }
    return {{"portfolio_id", d.portfolio_id}, {"as_of", d.as_of}, {"accounts", std::move(accts)},
            {"meta", {{"source", d.meta.source}, {"version", d.meta.version},
                      {"flags", {{"intraday", d.meta.flags.intraday}, {"stale", d.meta.flags.stale}}}}}};
}
}  // namespace jt

template <class T>
static bool decode(T& out, std::string_view text) {
    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) return false;
    try {
        jt::from(j, out);
    } catch (const bad_doc&) {
        return false;
    }
    return jt::valid(out);
}
template <class T>
static void encode(const T& v, std::string& out) {
    out = jt::to(v).dump();
}
#endif

// ============================================================ harness

static std::string ROOT_DIR;
static bool TEST = false;

static std::string load(const std::string& name) {
    std::ifstream f(ROOT_DIR + "/expected/json/" + name, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", name.c_str());
        std::exit(1);
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Runs fn repeatedly: at least 1 s or 200,000 iterations, whichever comes first (--test: 3).
template <class F>
static double ns_per_op(F&& fn) {
    const uint64_t max_iters = TEST ? 3 : 200000;
    const int64_t budget = 1'000'000'000;
    const int64_t t0 = bench::now_ns();
    uint64_t n = 0;
    int64_t el = 0;
    while (n < max_iters) {
        // check the clock every 16 iterations so tiny documents are not dominated by now_ns()
        const uint64_t batch = std::min<uint64_t>(16, max_iters - n);
        for (uint64_t k = 0; k < batch; ++k) fn();
        n += batch;
        el = bench::now_ns() - t0;
        if (el >= budget) break;
    }
    return static_cast<double>(el) / static_cast<double>(n);
}

static std::string jnum(double d) {
    char b[64];
    std::snprintf(b, sizeof b, "%.3f", d);
    return b;
}

template <class T>
static std::string bench_doc(const char* name) {
    const std::string text = load(std::string(name) + ".json");
    T doc;
    if (!decode(doc, text)) {
        std::fprintf(stderr, "%s: validation failed\n", name);
        std::exit(1);
    }
    const std::string ck = jt::checksum(doc);
    {  // sanity: our serialization must parse back to the same checksum
        std::string out;
        encode(doc, out);
        T back;
        if (!decode(back, out) || jt::checksum(back) != ck) {
            std::fprintf(stderr, "%s: serialization round-trip mismatch\n", name);
            std::exit(1);
        }
    }
    bool ok = true;
    const double parse_ns = ns_per_op([&] {
        T d;  // fresh structure every iteration (allocation is part of decoding)
        ok &= decode(d, text);
    });
    if (!ok) std::exit(1);
    size_t out_bytes = 0;
    const double ser_ns = ns_per_op([&] {
        std::string out;  // fresh output buffer every iteration
        encode(doc, out);
        out_bytes = out.size();
    });
    (void)out_bytes;
    const double bytes = static_cast<double>(text.size());
    return std::string("\"") + name + "\":{\"bytes\":" + std::to_string(text.size()) +
           ",\"parse_ns_op\":" + jnum(parse_ns) + ",\"ser_ns_op\":" + jnum(ser_ns) +
           ",\"parse_mb_s\":" + jnum(bytes * 1e3 / parse_ns) + ",\"ser_mb_s\":" + jnum(bytes * 1e3 / ser_ns) +
           ",\"checksum\":\"" + ck + "\"}";
}

static std::string bench_stream() {
    const std::string text = load("stream.ndjson");
    const int64_t t0 = bench::now_ns();
    long long lines = 0, count = 0, rejected = 0, sum_qty = 0;
    double num = 0.0;
    size_t pos = 0;
    const std::string_view all(text);
    while (pos < all.size()) {
        size_t nl = all.find('\n', pos);
        if (nl == std::string_view::npos) nl = all.size();
        const std::string_view line = all.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.empty()) continue;
        ++lines;
        jt::Tick t;
        if (!decode(t, line)) {
            ++rejected;
            continue;
        }
        ++count;
        sum_qty += t.qty;
        num = num + t.px * static_cast<double>(t.qty);
    }
    const int64_t ns = bench::now_ns() - t0;
    const double vwap = num / static_cast<double>(sum_qty);
    char vb[64];
    std::snprintf(vb, sizeof vb, "%.6f", vwap);
    return "\"stream\":{\"lines\":" + std::to_string(lines) + ",\"ns_total\":" + std::to_string(ns) +
           ",\"msgs_per_s\":" + jnum(static_cast<double>(lines) * 1e9 / static_cast<double>(ns)) +
           ",\"count\":" + std::to_string(count) + ",\"rejected\":" + std::to_string(rejected) +
           ",\"sum_qty\":" + std::to_string(sum_qty) + ",\"vwap\":\"" + vb + "\"}";
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--test")) TEST = true;
        else if (!std::strcmp(argv[i], "--root") && i + 1 < argc) ROOT_DIR = argv[++i];
        else {
            std::fprintf(stderr, "usage: jsonbench [--test] [--root DIR]\n");
            return 1;
        }
    }
    if (ROOT_DIR.empty()) {
        // binary lives in <ROOT>/src/cpp/bin/
        std::string exe = argv[0];
        auto cut = [](std::string& s) { auto p = s.rfind('/'); s = p == std::string::npos ? "." : s.substr(0, p); };
        cut(exe);  // bin
        ROOT_DIR = exe + "/../../..";
    }
    const uint64_t ac0 = bench::g_alloc_count.load(), ab0 = bench::g_alloc_bytes.load();
    std::string out = std::string("{\"lang\":\"") + LANG + "\",\"docs\":{";
    out += bench_doc<jt::Tick>("small") + ",";
    out += bench_doc<jt::BookSnapshot>("medium") + ",";
    out += bench_doc<jt::BarSeries>("large") + ",";
    out += bench_doc<jt::Portfolio>("nested") + "},";
    out += bench_stream();
    const uint64_t ac = bench::g_alloc_count.load() - ac0, ab = bench::g_alloc_bytes.load() - ab0;
    out += ",\"alloc_count\":" + std::to_string(ac) + ",\"alloc_bytes\":" + std::to_string(ab) +
           ",\"gc_count\":null,\"gc_pause_ns\":null}";
    std::puts(out.c_str());
    return 0;
}
