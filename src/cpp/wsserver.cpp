// V3 WebSocket server (SPEC.md §5.2): Boost.Beast websocket + HTTP (/stats) on one port, Boost.Asio.
//
// Threading: T single-threaded io_contexts (one per --threads) own the connections (round-robin);
// one dedicated publisher thread with an absolute-deadline clock creates a tick every interval,
// serializes it ONCE into an immutable shared buffer, and offers it to every client's bounded
// queue (cap 1024). The offer is a short critical section on that client's own mutex; a full
// queue drops the message for that client only. Each client's writes run on its own io_context,
// so a slow socket only stalls its own queue: never the publisher or other clients.
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "backtest_core.hpp"
#include "net_common.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

static constexpr size_t QUEUE_CAP = 1024;
using Msg = std::shared_ptr<const std::string>;

static std::atomic<int64_t> g_clients{0}, g_published{0}, g_sent{0}, g_dropped{0};

class WsSession;
static std::mutex g_reg_mu;
static std::unordered_set<std::shared_ptr<WsSession>> g_reg;

class WsSession : public std::enable_shared_from_this<WsSession> {
public:
    explicit WsSession(beast::tcp_stream&& s) : ws_(std::move(s)) {}

    void start(http::request<http::string_body> req) {
        ws_.set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
        ws_.text(true);
        ws_.auto_fragment(false);
        // permessage-deflate is off by default in Beast (no compression)
        ws_.async_accept(req, [self = shared_from_this()](beast::error_code ec) {
            if (ec) return;
            {
                std::lock_guard lk(g_reg_mu);
                g_reg.insert(self);
            }
            g_clients.fetch_add(1, std::memory_order_relaxed);
            self->registered_ = true;
            self->read();
        });
    }

    // Called from the publisher thread. Never blocks on I/O.
    void offer(const Msg& m) {
        bool kick = false;
        {
            std::lock_guard lk(mu_);
            if (closed_) return;
            if (q_.size() >= QUEUE_CAP) {
                g_dropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            q_.push_back(m);
            if (!writing_) {
                writing_ = true;
                kick = true;
            }
        }
        if (kick) asio::post(ws_.get_executor(), [self = shared_from_this()] { self->write_front(); });
    }

private:
    // Client messages are read and discarded; this also services ping/close control frames.
    void read() {
        ws_.async_read(rbuf_, [self = shared_from_this()](beast::error_code ec, size_t) {
            if (ec) return self->close();
            self->rbuf_.consume(self->rbuf_.size());
            self->read();
        });
    }

    // Runs on this session's io_context; at most one async_write is outstanding.
    void write_front() {
        Msg m;
        {
            std::lock_guard lk(mu_);
            if (closed_ || q_.empty()) {
                writing_ = false;
                return;
            }
            m = q_.front();  // stays in the queue (counts toward the cap) until written
        }
        ws_.async_write(asio::buffer(*m), [self = shared_from_this(), m](beast::error_code ec, size_t) {
            if (ec) return self->close();
            g_sent.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard lk(self->mu_);
                self->q_.pop_front();
            }
            self->write_front();
        });
    }

    void close() {
        {
            std::lock_guard lk(mu_);
            if (closed_) return;
            closed_ = true;
            q_.clear();
        }
        if (registered_) {
            g_clients.fetch_sub(1, std::memory_order_relaxed);
            std::lock_guard lk(g_reg_mu);
            g_reg.erase(shared_from_this());
        }
        beast::error_code ig;
        beast::get_lowest_layer(ws_).socket().close(ig);
    }

    websocket::stream<beast::tcp_stream> ws_;
    beast::flat_buffer rbuf_;
    std::mutex mu_;
    std::deque<Msg> q_;
    bool writing_ = false;
    bool closed_ = false;
    bool registered_ = false;  // touched only on the session's own io_context
};

// Plain HTTP on the same port: /ws upgrades, GET /stats answers, everything else is 404.
static asio::awaitable<void> http_session(tcp::socket sock) {
    beast::tcp_stream stream(std::move(sock));
    beast::flat_buffer buf;
    constexpr auto tok = asio::as_tuple(asio::use_awaitable);
    for (;;) {
        http::request<http::string_body> req;
        auto [ec, n] = co_await http::async_read(stream, buf, req, tok);
        if (ec) co_return;
        const std::string_view target = req.target();
        const std::string_view path = target.substr(0, target.find('?'));
        if (path == "/ws" && websocket::is_upgrade(req)) {
            // bytes already buffered beyond the request (none expected) would be lost; clients wait for 101
            std::make_shared<WsSession>(std::move(stream))->start(std::move(req));
            co_return;
        }
        http::response<http::string_body> res;
        res.version(req.version());
        res.keep_alive(req.keep_alive());
        res.set(http::field::content_type, "application/json");
        if (path == "/stats" && req.method() == http::verb::get) {
            char b[160];
            std::snprintf(b, sizeof b, R"({"clients":%lld,"published":%lld,"sent":%lld,"dropped":%lld})",
                          (long long)g_clients.load(), (long long)g_published.load(), (long long)g_sent.load(),
                          (long long)g_dropped.load());
            res.result(http::status::ok);
            res.body() = b;
        } else {
            res.result(http::status::not_found);
            res.body() = R"({"error":"not found"})";
        }
        res.prepare_payload();
        auto [wec, wn] = co_await http::async_write(stream, res, tok);
        if (wec || !res.keep_alive()) break;
    }
    beast::error_code ig;
    stream.socket().shutdown(tcp::socket::shutdown_send, ig);
}

static void append_int(std::string& s, int64_t v) {
    char b[24];
    auto r = std::to_chars(b, b + sizeof b, v);
    s.append(b, r.ptr);
}

static void publisher(const bt::Dataset& d, long interval_ms) {
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::milliseconds(interval_ms);
    auto next = clock::now() + period;
    std::vector<std::shared_ptr<WsSession>> snap;
    for (int64_t seq = 1;; ++seq) {
        std::this_thread::sleep_until(next);
        next += period;
        const auto now = clock::now();
        if (now > next + 100 * period) next = now + period;  // resync after a long stall (e.g. SIGSTOP)
        const int64_t ts = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        auto msg = std::make_shared<std::string>();
        msg->reserve(112);
        *msg += "{\"seq\":";
        append_int(*msg, seq);
        *msg += ",\"ts\":";
        append_int(*msg, ts);
        *msg += ",\"sym\":\"AAPL\",\"px\":";
        char b[32];
        auto r = std::to_chars(b, b + sizeof b, d.close[static_cast<size_t>(seq % 10000)]);  // shortest round-trip
        msg->append(b, r.ptr);
        *msg += ",\"qty\":";
        append_int(*msg, 100 + seq % 900);
        *msg += '}';
        const Msg m = std::move(msg);
        g_published.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lk(g_reg_mu);
            snap.assign(g_reg.begin(), g_reg.end());
        }
        for (const auto& c : snap) c->offer(m);
        snap.clear();
    }
}

int main(int argc, char** argv) {
    const auto args = net::parse_args(argc, argv, 8202, true);
    bt::Dataset data(0);
    bt::gen_dataset("default", 10000, data);

    net::LoopPool pool(args.threads);
    std::unique_ptr<net::Acceptor> acc;
    try {
        acc = std::make_unique<net::Acceptor>(pool, args.port, [](tcp::socket s) {
            auto ex = s.get_executor();
            asio::co_spawn(ex, http_session(std::move(s)), asio::detached);
        });
    } catch (const std::exception& e) {
        std::fprintf(stderr, "listen failed: %s\n", e.what());
        return 1;
    }
    std::thread pub([&] { publisher(data, args.interval_ms); });
    pub.detach();
    std::printf("READY %u\n", static_cast<unsigned>(args.port));
    std::fflush(stdout);
    pool.run();
    return 0;
}
