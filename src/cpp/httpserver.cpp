// V3 HTTP API (SPEC.md §5.1): Boost.Beast (HTTP/1.1, keep-alive) on Boost.Asio C++20 coroutines,
// glaze for JSON. T single-threaded io_contexts, one per --threads.
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <glaze/glaze.hpp>

#include <atomic>
#include <charconv>
#include <cstdio>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include "backtest_core.hpp"
#include "net_common.hpp"
#include "v4_common.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

// ------------------------------------------------------------------ JSON types
// Request "wire" structs. Integer fields are captured as raw JSON text and then checked to be
// plain integer literals (5 ok; 5.0, 5e0, "5", true -> 400), matching tools/httpref. glaze itself
// would accept 5e0 for an int64. Strings and numbers are type-checked by glaze directly.
using Raw = glz::raw_json_view;
struct StrategyWire {
    std::string name;
    Raw fast, slow;
    double threshold{};
};
struct BacktestWire {
    Raw fast, slow;
    double threshold{};
    Raw bars;
};
struct OrderWire {
    std::string symbol;
    std::string side;
    Raw qty;
    std::string type;
    std::optional<Raw> limit_price;  // only decoded (as a number) when type == "limit"
};
struct JobsWire {
    Raw strategies, bars, chunk;
    std::optional<std::string> dataset;
    std::optional<bool> ship_data;
};
struct Strategy {
    std::string name;
    int64_t fast, slow;
    double threshold;
};

static bool strict_int(const Raw& r, int64_t& out) {
    std::string_view s = r.str;
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
    if (s.empty()) return false;
    size_t i = s[0] == '-' ? 1 : 0;
    if (i == s.size()) return false;
    for (size_t k = i; k < s.size(); ++k)
        if (s[k] < '0' || s[k] > '9') return false;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && p == s.data() + s.size();
}
struct StrategyResp {
    int64_t id;
    std::string_view name;
    std::string_view status;
};
struct BacktestResp {
    int64_t trades, wins, losses;
    double final_equity, max_dd;
};
struct OrderResp {
    int64_t order_id;
    std::string_view status;
    std::optional<double> fill_price;
    std::optional<double> fee;
    int64_t position;
};
struct ErrorResp {
    std::string_view error;
};
struct BarOut {
    int64_t i;
    double o, h, l, c;
    int64_t v;
};
struct MarketResp {
    std::string_view symbol;
    int64_t count;
    std::span<const BarOut> bars;
};

struct strict_opts : glz::opts {
    bool validate_skipped = true;
    bool validate_trailing_whitespace = true;
};
static constexpr strict_opts READ_OPTS = [] {
    strict_opts o{};
    o.null_terminated = false;
    o.error_on_unknown_keys = false;  // unknown fields ignored
    o.error_on_missing_keys = true;   // every non-optional member required
    return o;
}();
static constexpr glz::opts WRITE_OPTS{.skip_null_members = false};  // emit "fill_price":null

template <class T>
static std::string to_json(const T& v) {
    std::string out;
    (void)glz::write<WRITE_OPTS>(v, out);
    return out;
}

// ------------------------------------------------------------------ shared state
static bt::Dataset g_data(0);
static std::vector<BarOut> g_bars;  // pre-built view of the dataset for /marketdata

static std::atomic<int64_t> g_strategy_id{0};
static std::mutex g_strategies_mu;
static std::unordered_map<int64_t, Strategy> g_strategies;

static std::atomic<int64_t> g_order_id{0};
static std::mutex g_positions_mu;
static std::unordered_map<std::string, int64_t> g_positions;

// ------------------------------------------------------------------ handlers
struct Reply {
    http::status status;
    std::string body;
};
static Reply bad(std::string_view msg) { return {http::status::bad_request, to_json(ErrorResp{msg})}; }

static size_t utf8_len(std::string_view s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

static const char* check_params(int64_t fast, int64_t slow, double th) {
    if (fast < 2 || fast > 500) return "fast must be an integer in 2..500";
    if (slow <= fast || slow > 1000) return "slow must be an integer with fast < slow <= 1000";
    if (!(th >= 0.0 && th <= 0.1)) return "threshold must be a number in 0..0.1";
    return nullptr;
}

static Reply post_strategies(std::string_view body) {
    StrategyWire w;
    if (glz::read<READ_OPTS>(w, body)) return bad("invalid JSON or field types");
    Strategy r{std::move(w.name), 0, 0, w.threshold};
    if (!strict_int(w.fast, r.fast)) return bad("fast must be an integer");
    if (!strict_int(w.slow, r.slow)) return bad("slow must be an integer");
    const size_t n = utf8_len(r.name);
    if (n < 1 || n > 64) return bad("name must be a string of 1..64 characters");
    if (const char* e = check_params(r.fast, r.slow, r.threshold)) return bad(e);
    const int64_t id = g_strategy_id.fetch_add(1, std::memory_order_relaxed) + 1;
    std::string resp = to_json(StrategyResp{id, r.name, "accepted"});
    {
        std::lock_guard lk(g_strategies_mu);
        g_strategies.emplace(id, std::move(r));
    }
    return {http::status::created, std::move(resp)};
}

static Reply post_backtest(std::string_view body) {
    BacktestWire w;
    if (glz::read<READ_OPTS>(w, body)) return bad("invalid JSON or field types");
    struct { int64_t fast, slow; double threshold; int64_t bars; } r{0, 0, w.threshold, 0};
    if (!strict_int(w.fast, r.fast)) return bad("fast must be an integer");
    if (!strict_int(w.slow, r.slow)) return bad("slow must be an integer");
    if (!strict_int(w.bars, r.bars)) return bad("bars must be an integer");
    if (const char* e = check_params(r.fast, r.slow, r.threshold)) return bad(e);
    if (r.bars < 100 || r.bars > 10000) return bad("bars must be an integer in 100..10000");
    const auto res = bt::run_params(0, static_cast<int>(r.fast), static_cast<int>(r.slow), r.threshold, g_data,
                                    static_cast<size_t>(r.bars));
    return {http::status::ok, to_json(BacktestResp{res.trades, res.wins, res.losses, res.final_equity, res.max_dd})};
}

static Reply post_orders(std::string_view body) {
    OrderWire r;
    if (glz::read<READ_OPTS>(r, body)) return bad("invalid JSON or field types");
    if (r.symbol.empty()) return bad("symbol must be a non-empty string");
    int64_t qty = 0;
    if (!strict_int(r.qty, qty)) return bad("qty must be an integer");
    const bool buy = r.side == "buy";
    if (!buy && r.side != "sell") return bad("side must be buy or sell");
    if (qty < 1 || qty > 1000000) return bad("qty must be an integer in 1..1000000");
    const bool limit = r.type == "limit";
    if (!limit && r.type != "market") return bad("type must be market or limit");
    double lp = 0.0;  // for market orders a present limit_price is ignored (as in tools/httpref)
    if (limit) {
        if (!r.limit_price) return bad("limit_price is required for limit orders");
        std::string_view t = r.limit_price->str;
        if (t.empty() || !(t[0] == '-' || (t[0] >= '0' && t[0] <= '9')) || glz::read_json(lp, t))
            return bad("limit_price must be a number");
    }
    const double mark = g_data.close[9999];
    const double fill = buy ? mark * (1.0 + bt::SLIP) : mark * (1.0 - bt::SLIP);
    bool filled = true;
    if (limit) {
        if ((buy && lp < fill) || (!buy && lp > fill)) filled = false;
    }
    const int64_t oid = g_order_id.fetch_add(1, std::memory_order_relaxed) + 1;
    int64_t pos;
    {
        std::lock_guard lk(g_positions_mu);
        int64_t& p = g_positions[r.symbol];
        if (filled) p += buy ? qty : -qty;
        pos = p;
    }
    OrderResp resp{oid, filled ? "filled" : "resting", std::nullopt, std::nullopt, pos};
    if (filled) {
        resp.fill_price = fill;
        resp.fee = static_cast<double>(qty) * fill * bt::FEE;
    }
    return {http::status::ok, to_json(resp)};
}

static std::string pct_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') out += ' ';
        else if (c == '%' && i + 2 < s.size()) {
            int v = 0;
            auto [p, ec] = std::from_chars(s.data() + i + 1, s.data() + i + 3, v, 16);
            if (ec == std::errc{} && p == s.data() + i + 3) {
                out += static_cast<char>(v);
                i += 2;
            } else {
                out += c;
            }
        } else {
            out += c;
        }
    }
    return out;
}

static Reply get_marketdata(std::string_view query) {
    std::optional<std::string> symbol;
    std::optional<std::string_view> n_text;
    while (!query.empty()) {
        size_t amp = query.find('&');
        std::string_view kv = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
        size_t eq = kv.find('=');
        std::string_view k = kv.substr(0, eq);
        std::string_view v = eq == std::string_view::npos ? std::string_view{} : kv.substr(eq + 1);
        if (k == "symbol" && !symbol) symbol = pct_decode(v);
        else if (k == "n" && !n_text) n_text = v;
    }
    if (!symbol || symbol->empty()) return bad("symbol is required");
    if (!n_text) return bad("n is required");
    int64_t n = 0;
    auto [p, ec] = std::from_chars(n_text->data(), n_text->data() + n_text->size(), n);
    if (ec != std::errc{} || p != n_text->data() + n_text->size() || n < 1 || n > 10000)
        return bad("n must be an integer in 1..10000");
    return {http::status::ok,
            to_json(MarketResp{*symbol, n, std::span<const BarOut>(g_bars.data(), static_cast<size_t>(n))})};
}

static Reply route(const http::request<http::string_body>& req) {
    std::string_view target = req.target();
    size_t q = target.find('?');
    std::string_view path = target.substr(0, q);
    std::string_view query = q == std::string_view::npos ? std::string_view{} : target.substr(q + 1);
    const auto m = req.method();
    if (m == http::verb::get) {
        if (path == "/health") return {http::status::ok, R"({"status":"ok"})"};
        if (path == "/marketdata") return get_marketdata(query);
    } else if (m == http::verb::post) {
        if (path == "/strategies") return post_strategies(req.body());
        if (path == "/backtest") return post_backtest(req.body());
        if (path == "/orders") return post_orders(req.body());
    }
    return {http::status::not_found, R"({"error":"not found"})"};
}

// ------------------------------------------------------------------ POST /jobs (SPEC 6.3)
// Tasks of `chunk` strategies run on a persistent compute pool (--pool N threads); the connection's
// coroutine waits on a timer that the last task cancels. ship_data is accepted but irrelevant
// in-process: tasks read the cached dataset.
static std::unique_ptr<asio::thread_pool> g_compute;
static v4::DatasetCache g_cache;

struct JobState {
    explicit JobState(asio::any_io_executor ex, size_t S) : done(ex), res(S) {}
    asio::steady_timer done;
    std::vector<bt::StratResult> res;
    std::atomic<size_t> left{0};
    std::atomic<uint64_t> compute_ns{0};
    std::atomic<bool> failed{false};
};

static asio::awaitable<Reply> post_jobs(std::string_view body) {
    const int64_t t0 = bench::now_ns();
    JobsWire w{};
    if (auto ec = glz::read<READ_OPTS>(w, body); ec) co_return bad("invalid JSON or field types");
    int64_t S, B, C;
    if (!strict_int(w.strategies, S) || S < 1 || S > 1000000) co_return bad("strategies must be an int in 1..1000000");
    if (!strict_int(w.bars, B) || B < 1 || B > 5000000) co_return bad("bars must be an int in 1..5000000");
    if (!strict_int(w.chunk, C) || C < 1) co_return bad("chunk must be an int >= 1");
    const std::string name = w.dataset.value_or("default");
    static const std::set<std::string> kNames{"default", "flat", "uptrend", "downtrend", "zero_volume",
                                              "missing", "extreme", "losing", "long"};
    if (!kNames.count(name)) co_return bad("unknown dataset");

    auto ex = co_await asio::this_coro::executor;
    auto st = std::make_shared<JobState>(ex, static_cast<size_t>(S));
    st->done.expires_at(asio::steady_timer::time_point::max());
    const size_t tasks = static_cast<size_t>((S + C - 1) / C);
    st->left = tasks;
    for (int64_t a = 0; a < S; a += C) {
        const int n = static_cast<int>(std::min(C, S - a));
        asio::post(*g_compute, [st, name, B, a, n] {
            const bt::Dataset* d = g_cache.get(name, static_cast<size_t>(B));
            if (!d) st->failed = true;
            else {
                const int64_t c0 = bench::now_ns();
                v4::run_range(v4::view(*d), static_cast<int>(a), n, st->res.data() + a);
                st->compute_ns += static_cast<uint64_t>(bench::now_ns() - c0);
            }
            // the cancel runs on the (single-threaded) connection loop, after the coroutine is waiting
            if (st->left.fetch_sub(1) == 1) asio::post(st->done.get_executor(), [st] { st->done.cancel(); });
        });
    }
    co_await st->done.async_wait(asio::as_tuple(asio::use_awaitable));
    if (st->failed) co_return Reply{http::status::internal_server_error, R"({"error":"dataset generation failed"})"};
    const bt::Aggregate a = bt::aggregate(st->res);
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  R"({"total_trades":%lld,"sum_equity":"%.6f","sum_equity_bits":"%s","strategies_hash":%u,)"
                  R"("tasks":%zu,"elapsed_ns":%lld,"worker_compute_ns_sum":%llu,"retries":0})",
                  static_cast<long long>(a.total_trades), a.sum_equity, bench::bits(a.sum_equity).c_str(),
                  a.strategies_hash, tasks, static_cast<long long>(bench::now_ns() - t0),
                  static_cast<unsigned long long>(st->compute_ns.load()));
    co_return Reply{http::status::ok, buf};
}

// ------------------------------------------------------------------ connection
static asio::awaitable<void> session(tcp::socket sock) {
    beast::tcp_stream stream(std::move(sock));
    beast::flat_buffer buf;
    constexpr auto tok = asio::as_tuple(asio::use_awaitable);
    for (;;) {
        http::request_parser<http::string_body> parser;
        parser.body_limit(1 << 20);
        auto [ec, n] = co_await http::async_read(stream, buf, parser, tok);
        if (ec) break;
        auto& req = parser.get();
        Reply r = req.method() == http::verb::post && req.target() == "/jobs" ? co_await post_jobs(req.body())
                                                                             : route(req);
        http::response<http::string_body> res{r.status, req.version()};
        res.set(http::field::content_type, "application/json");
        res.keep_alive(req.keep_alive());
        res.body() = std::move(r.body);
        res.prepare_payload();
        auto [wec, wn] = co_await http::async_write(stream, res, tok);
        if (wec || !res.keep_alive()) break;
    }
    beast::error_code ig;
    stream.socket().shutdown(tcp::socket::shutdown_send, ig);
}

int main(int argc, char** argv) {
    // --pool N (V4 /jobs compute threads, default hardware_concurrency) is taken out before the V3 args
    unsigned pool_n = std::max(1u, std::thread::hardware_concurrency());
    std::vector<char*> av;
    for (int i = 0; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--pool") && i + 1 < argc) pool_n = static_cast<unsigned>(std::max(1, std::atoi(argv[++i])));
        else av.push_back(argv[i]);
    }
    const auto args = net::parse_args(static_cast<int>(av.size()), av.data(), 8102, false);
    g_compute = std::make_unique<asio::thread_pool>(pool_n);
    bt::gen_dataset("default", 10000, g_data);
    g_bars.resize(10000);
    for (size_t i = 0; i < 10000; ++i)
        g_bars[i] = {static_cast<int64_t>(i), g_data.open[i], g_data.high[i], g_data.low[i], g_data.close[i],
                     static_cast<int64_t>(g_data.volume[i])};

    net::LoopPool pool(args.threads);
    std::unique_ptr<net::Acceptor> acc;
    try {
        acc = std::make_unique<net::Acceptor>(pool, args.port, [](tcp::socket s) {
            auto ex = s.get_executor();
            asio::co_spawn(ex, session(std::move(s)), asio::detached);
        });
    } catch (const std::exception& e) {
        std::fprintf(stderr, "listen failed: %s\n", e.what());
        return 1;
    }
    std::printf("READY %u\n", static_cast<unsigned>(args.port));
    std::fflush(stdout);
    pool.run();
    return 0;
}
