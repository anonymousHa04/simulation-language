// V4 compute worker (SPEC 6.1).
// usage: simworker --transport grpc|http-json|nats|uds
//                  (--listen 127.0.0.1:P | --socket PATH [--shm PATH] | --nats URL) [--threads T]
//
// --threads T = maximum concurrent jobs; each job runs its strategies sequentially in one thread.
//   grpc: the sync gRPC server's threads take a counting_semaphore(T) slot per Run.
//   http-json / uds / nats: jobs run on an asio::thread_pool(T); I/O runs on separate threads.
// Echo is not a job and never waits for a slot. Replies on one UDS connection go out in request order,
// and a failed job gets a type-255 frame with the message (as in the Rust simworker). NATS errors are
// replied with an empty body and a `Sim-Error` header.
// Data: ship_data=true uses the request's arrays in place (protobuf repeated fields, no copy);
// otherwise --shm (uds only) is mmapped once at startup, else the dataset is generated once per
// (dataset, bars) and cached.
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <glaze/glaze.hpp>
#include <grpcpp/grpcpp.h>
#include <nats/nats.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>

#include "gen/bench.grpc.pb.h"
#include "net_common.hpp"
#include "v4_common.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;
using ustream = asio::local::stream_protocol;

[[noreturn]] static void die(const std::string& m) {
    std::fprintf(stderr, "simworker: %s\n", m.c_str());
    std::exit(1);
}
static void ready(const std::string& what) {
    std::printf("READY %s\n", what.c_str());
    std::fflush(stdout);
}

// ------------------------------------------------------------------ engine
static v4::DatasetCache g_cache;
static std::optional<v4::Bars> g_shm;

static void map_shm(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) die("shm open " + path + ": " + std::strerror(errno));
    struct stat st{};
    fstat(fd, &st);
    if (st.st_size < 8) die("shm file too small");
    void* p = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) die("mmap failed");
    const char* base = static_cast<const char*>(p);
    uint64_t n;
    std::memcpy(&n, base, 8);  // little-endian host
    if (8 + 28 * n != static_cast<uint64_t>(st.st_size)) die("shm file size does not match its bar count");
    const char* a = base + 8;  // offset 8: the f64 arrays are 8-byte aligned (mmap is page aligned)
    g_shm = v4::Bars{reinterpret_cast<const double*>(a), reinterpret_cast<const double*>(a + 8 * n),
                     reinterpret_cast<const double*>(a + 16 * n), reinterpret_cast<const uint32_t*>(a + 24 * n),
                     static_cast<size_t>(n)};
}

// A decoded request: header plus a view of its inline arrays (the owner keeps them alive).
struct Req {
    uint64_t job_id = 0;
    uint32_t start = 0, count = 0, bars = 0;
    std::string dataset;
    bool ship = false;
    v4::Bars inline_bars;
    size_t nh = 0, nl = 0, nc = 0, nv = 0;  // inline lengths (must all be equal)
};

static Req from_pb(const bench::JobRequest& r) {
    return {r.job_id(), r.strategy_start(), r.strategy_count(), r.bars(), r.dataset(), r.ship_data(),
            {r.high().data(), r.low().data(), r.close().data(), r.volume().data(), static_cast<size_t>(r.close_size())},
            static_cast<size_t>(r.high_size()), static_cast<size_t>(r.low_size()),
            static_cast<size_t>(r.close_size()), static_cast<size_t>(r.volume_size())};
}

struct Out {
    std::vector<bt::StratResult> res;
    uint64_t compute_ns = 0, decode_ns = 0;
};

// t_decode = when the transport started decoding; decode_ns covers decode + materialization.
static Out execute(const Req& q, int64_t t_decode) {
    v4::Bars b;
    if (q.ship) {
        const size_t n = q.nc;
        if (n == 0 || q.nh != n || q.nl != n || q.nv != n || (q.bars != 0 && q.bars != n))
            throw std::runtime_error("inline data length mismatch");
        b = q.inline_bars;
    } else {
        if (q.bars == 0) throw std::runtime_error("bars must be > 0");
        if (g_shm) {
            if (g_shm->n < q.bars) throw std::runtime_error("shm has fewer bars than the job needs");
            b = *g_shm;
            b.n = q.bars;
        } else {
            const bt::Dataset* d = g_cache.get(q.dataset.empty() ? "default" : q.dataset, q.bars);
            if (!d) throw std::runtime_error("unknown dataset " + q.dataset);
            b = v4::view(*d);
        }
    }
    if (q.count == 0) throw std::runtime_error("strategy_count must be > 0");
    Out o;
    const int64_t t0 = bench::now_ns();
    o.decode_ns = static_cast<uint64_t>(t0 - t_decode);
    o.res.resize(q.count);
    v4::run_range(b, static_cast<int>(q.start), static_cast<int>(q.count), o.res.data());
    o.compute_ns = static_cast<uint64_t>(bench::now_ns() - t0);
    return o;
}

static void fill_pb(bench::JobResponse& r, uint64_t job_id, const Out& o) {
    r.set_job_id(job_id);
    r.set_compute_ns(o.compute_ns);
    r.set_decode_ns(o.decode_ns);
    r.mutable_results()->Reserve(static_cast<int>(o.res.size()));
    for (const auto& x : o.res) {
        auto* p = r.add_results();
        p->set_s(static_cast<uint32_t>(x.s));
        p->set_trades(static_cast<uint32_t>(x.trades));
        p->set_wins(static_cast<uint32_t>(x.wins));
        p->set_losses(static_cast<uint32_t>(x.losses));
        p->set_final_equity(x.final_equity);
        p->set_max_dd(x.max_dd);
    }
}

static std::string to_pb(uint64_t job_id, const Out& o) {
    bench::JobResponse r;
    fill_pb(r, job_id, o);
    return r.SerializeAsString();
}

// Parses a protobuf JobRequest and executes it. Returns the encoded JobResponse.
static std::string run_pb(const std::string& body) {
    const int64_t t = bench::now_ns();
    bench::JobRequest r;
    if (!r.ParseFromString(body)) throw std::runtime_error("bad JobRequest");
    return to_pb(r.job_id(), execute(from_pb(r), t));
}

static std::unique_ptr<asio::thread_pool> g_jobs;  // http-json / uds / nats

// Runs f() on the job pool and resumes the caller on its own executor with the result.
template <class F>
static asio::awaitable<std::string> on_pool(F f) {
    co_return co_await asio::co_spawn(g_jobs->get_executor(), [f = std::move(f)]() -> asio::awaitable<std::string> {
        co_return f();
    }, asio::use_awaitable);
}

// ------------------------------------------------------------------ grpc
class GrpcService final : public bench::SimWorker::Service {
public:
    explicit GrpcService(int t) : sem_(t) {}
    grpc::Status Run(grpc::ServerContext*, const bench::JobRequest* req, bench::JobResponse* resp) override {
        const int64_t t = bench::now_ns();  // protobuf decode already happened in gRPC; counted as 0
        sem_.acquire();
        try {
            Out o = execute(from_pb(*req), t);
            sem_.release();
            fill_pb(*resp, req->job_id(), o);
            return grpc::Status::OK;
        } catch (const std::exception& e) {
            sem_.release();
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, e.what());
        }
    }
    grpc::Status Echo(grpc::ServerContext*, const bench::EchoMsg* req, bench::EchoMsg* resp) override {
        resp->set_payload(req->payload());
        return grpc::Status::OK;
    }

private:
    std::counting_semaphore<> sem_;
};

static void serve_grpc(const std::string& listen, int threads) {
    GrpcService svc(threads);
    grpc::ServerBuilder b;
    b.AddListeningPort(listen, grpc::InsecureServerCredentials());
    b.SetMaxReceiveMessageSize(-1);
    b.SetMaxSendMessageSize(-1);
    b.RegisterService(&svc);
    auto server = b.BuildAndStart();
    if (!server) die("grpc bind " + listen);
    ready(listen);
    server->Wait();
}

// ------------------------------------------------------------------ http-json
struct ResultJ {
    uint32_t s, trades, wins, losses;
    double final_equity, max_dd;
};
struct ResponseJ {
    uint64_t job_id;
    std::vector<ResultJ> results;
    uint64_t compute_ns, decode_ns;
};
// JSON has no NaN (dataset "missing"): bar values may be null, read as NaN.
struct RequestJ {
    uint64_t job_id = 0;
    uint32_t strategy_start = 0, strategy_count = 0, bars = 0;
    std::string dataset;
    bool ship_data = false;
    std::vector<std::optional<double>> high, low, close;
    std::vector<uint32_t> volume;
};
static constexpr glz::opts JSON_IN{.null_terminated = false, .error_on_unknown_keys = false};

static std::string run_json(const std::string& body) {
    const int64_t t = bench::now_ns();
    RequestJ j;
    if (auto ec = glz::read<JSON_IN>(j, body); ec) throw std::runtime_error("bad JobRequest JSON");
    std::vector<double> h(j.high.size()), l(j.low.size()), c(j.close.size());
    constexpr double nan = std::numeric_limits<double>::quiet_NaN();
    for (size_t i = 0; i < h.size(); ++i) h[i] = j.high[i].value_or(nan);
    for (size_t i = 0; i < l.size(); ++i) l[i] = j.low[i].value_or(nan);
    for (size_t i = 0; i < c.size(); ++i) c[i] = j.close[i].value_or(nan);
    Req q{j.job_id, j.strategy_start, j.strategy_count, j.bars, j.dataset, j.ship_data,
          {h.data(), l.data(), c.data(), j.volume.data(), c.size()}, h.size(), l.size(), c.size(), j.volume.size()};
    Out o = execute(q, t);
    ResponseJ r{j.job_id, {}, o.compute_ns, o.decode_ns};
    r.results.reserve(o.res.size());
    for (const auto& x : o.res)
        r.results.push_back({static_cast<uint32_t>(x.s), static_cast<uint32_t>(x.trades), static_cast<uint32_t>(x.wins),
                             static_cast<uint32_t>(x.losses), x.final_equity, x.max_dd});
    std::string out;
    (void)glz::write_json(r, out);
    return out;
}

static asio::awaitable<void> http_session(tcp::socket sock) {
    beast::tcp_stream stream(std::move(sock));
    beast::flat_buffer buf;
    constexpr auto tok = asio::as_tuple(asio::use_awaitable);
    for (;;) {
        http::request_parser<http::string_body> parser;
        parser.body_limit(std::numeric_limits<uint64_t>::max());
        auto [ec, n] = co_await http::async_read(stream, buf, parser, tok);
        if (ec) break;
        auto req = parser.release();
        http::response<http::string_body> res{http::status::ok, req.version()};
        if (req.method() == http::verb::post && req.target() == "/run") {
            res.set(http::field::content_type, "application/json");
            try {
                res.body() = co_await on_pool([body = std::move(req.body())] { return run_json(body); });
            } catch (const std::exception& e) {
                res.result(http::status::bad_request);
                std::string msg;
                (void)glz::write_json(std::map<std::string, std::string>{{"error", e.what()}}, msg);
                res.body() = msg;
            }
        } else if (req.method() == http::verb::post && req.target() == "/echo") {
            res.set(http::field::content_type, "application/octet-stream");
            res.body() = std::move(req.body());
        } else {
            res.result(http::status::not_found);
            res.body() = R"({"error":"not found"})";
        }
        res.keep_alive(req.keep_alive());
        res.prepare_payload();
        auto [wec, wn] = co_await http::async_write(stream, res, tok);
        if (wec || !res.keep_alive()) break;
    }
    beast::error_code ig;
    stream.socket().shutdown(tcp::socket::shutdown_send, ig);
}

static void serve_http(const std::string& listen) {
    const size_t colon = listen.rfind(':');
    if (colon == std::string::npos) die("--listen must be HOST:PORT");
    net::LoopPool loops(std::max(1u, std::thread::hardware_concurrency() / 2));
    // net::Acceptor binds 127.0.0.1, the only host the benchmark uses
    net::Acceptor acc(loops, static_cast<unsigned short>(std::stoi(listen.substr(colon + 1))), [](tcp::socket s) {
        auto ex = s.get_executor();
        asio::co_spawn(ex, http_session(std::move(s)), asio::detached);
    });
    ready(listen);
    loops.run();
}

// ------------------------------------------------------------------ uds
// frame: u32 BE length (type byte + body), u8 type (1 = Run, 2 = Echo, 255 = error), body
struct Slot {
    bool done = false;
    uint8_t type = 0;
    std::string body;
};

static asio::awaitable<void> uds_session(ustream::socket sock) {
    auto ex = co_await asio::this_coro::executor;
    auto wake = std::make_shared<asio::steady_timer>(ex, asio::steady_timer::time_point::max());
    auto q = std::make_shared<std::deque<std::shared_ptr<Slot>>>();
    auto closed = std::make_shared<bool>(false);
    auto s = std::make_shared<ustream::socket>(std::move(sock));
    constexpr auto tok = asio::as_tuple(asio::use_awaitable);

    // writer: answers strictly in request order. All state lives on this connection's one-thread loop.
    asio::co_spawn(ex, [=]() -> asio::awaitable<void> {
        constexpr auto tok = asio::as_tuple(asio::use_awaitable);
        for (;;) {
            while (!q->empty() && q->front()->done) {
                auto sl = q->front();
                q->pop_front();
                unsigned char hdr[5];
                const uint32_t len = static_cast<uint32_t>(sl->body.size() + 1);
                hdr[0] = len >> 24; hdr[1] = len >> 16; hdr[2] = len >> 8; hdr[3] = len; hdr[4] = sl->type;
                std::array<asio::const_buffer, 2> bufs{asio::buffer(hdr), asio::buffer(sl->body)};
                auto [ec, n] = co_await asio::async_write(*s, bufs, tok);
                if (ec) { *closed = true; co_return; }
            }
            if (*closed && q->empty()) co_return;
            co_await wake->async_wait(tok);
            wake->expires_at(asio::steady_timer::time_point::max());
        }
    }, asio::detached);

    for (;;) {
        unsigned char hdr[5];
        auto [ec, n] = co_await asio::async_read(*s, asio::buffer(hdr), tok);
        if (ec) break;
        const uint32_t len = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | hdr[3];
        if (len < 1 || len > (1u << 30)) break;
        auto body = std::make_shared<std::string>(len - 1, '\0');
        auto [ec2, n2] = co_await asio::async_read(*s, asio::buffer(*body), tok);
        if (ec2) break;
        auto sl = std::make_shared<Slot>();
        q->push_back(sl);
        if (hdr[4] == 2) {
            *sl = {true, 2, std::move(*body)};
            wake->cancel();
        } else if (hdr[4] != 1) {
            *sl = {true, 255, "unknown frame type " + std::to_string(hdr[4])};
            wake->cancel();
        } else {
            asio::co_spawn(g_jobs->get_executor(), [body]() -> asio::awaitable<std::string> { co_return run_pb(*body); },
                           asio::bind_executor(ex, [sl, wake](std::exception_ptr e, std::string out) {
                               sl->done = true;
                               sl->type = 1;
                               sl->body = std::move(out);
                               if (e) {
                                   sl->type = 255;
                                   try { std::rethrow_exception(e); } catch (const std::exception& x) { sl->body = x.what(); }
                               }
                               wake->cancel();
                           }));
        }
    }
    *closed = true;
    wake->cancel();
}

static void serve_uds(const std::string& path) {
    ::unlink(path.c_str());
    net::LoopPool loops(std::max(1u, std::thread::hardware_concurrency() / 2));
    ustream::acceptor acc(loops.at(0), ustream::endpoint(path));
    std::function<void()> accept = [&] {
        acc.async_accept(loops.next(), [&](boost::system::error_code ec, ustream::socket s) {
            if (!ec) {
                auto ex = s.get_executor();
                asio::co_spawn(ex, uds_session(std::move(s)), asio::detached);
            }
            accept();
        });
    };
    accept();
    ready(path);
    loops.run();
}

// ------------------------------------------------------------------ nats
static void nats_check(natsStatus s, const char* what) {
    if (s != NATS_OK) die(std::string(what) + ": " + natsStatus_GetText(s));
}

static void on_run(natsConnection* nc, natsSubscription*, natsMsg* m, void*) {
    std::string reply = natsMsg_GetReply(m) ? natsMsg_GetReply(m) : "";
    std::string body(natsMsg_GetData(m), static_cast<size_t>(natsMsg_GetDataLength(m)));
    natsMsg_Destroy(m);
    if (reply.empty()) return;
    asio::post(*g_jobs, [nc, reply = std::move(reply), body = std::move(body)] {
        try {
            const std::string out = run_pb(body);
            natsConnection_Publish(nc, reply.c_str(), out.data(), static_cast<int>(out.size()));
        } catch (const std::exception& e) {
            natsMsg* em = nullptr;
            if (natsMsg_Create(&em, reply.c_str(), nullptr, nullptr, 0) == NATS_OK) {
                natsMsgHeader_Set(em, "Sim-Error", e.what());
                natsConnection_PublishMsg(nc, em);
                natsMsg_Destroy(em);
            }
        }
    });
}

static void on_echo(natsConnection* nc, natsSubscription*, natsMsg* m, void*) {
    if (const char* r = natsMsg_GetReply(m)) natsConnection_Publish(nc, r, natsMsg_GetData(m), natsMsg_GetDataLength(m));
    natsMsg_Destroy(m);
}

static void serve_nats(const std::string& url) {
    natsConnection* nc = nullptr;
    natsSubscription *run = nullptr, *echo = nullptr;
    nats_check(natsConnection_ConnectTo(&nc, url.c_str()), "nats connect");
    nats_check(natsConnection_QueueSubscribe(&run, nc, "sim.run", "workers", on_run, nullptr), "subscribe sim.run");
    nats_check(natsConnection_QueueSubscribe(&echo, nc, "sim.echo", "workers", on_echo, nullptr), "subscribe sim.echo");
    natsSubscription_SetPendingLimits(run, -1, -1);
    natsSubscription_SetPendingLimits(echo, -1, -1);
    nats_check(natsConnection_Flush(nc), "nats flush");
    ready(url);
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));  // callbacks run on nats.c threads
}

// ------------------------------------------------------------------ main
int main(int argc, char** argv) {
    std::map<std::string, std::string> o;
    for (int i = 1; i < argc; i += 2) {
        const std::string k = argv[i];
        if (k != "--transport" && k != "--listen" && k != "--socket" && k != "--shm" && k != "--nats" && k != "--threads")
            die("unknown argument " + k);
        if (i + 1 >= argc) die("missing value for " + k);
        o[k] = argv[i + 1];
    }
    auto get = [&](const char* k, const char* d) { return o.count(k) ? o[k] : std::string(d); };
    const int threads = std::max(1, std::stoi(get("--threads", std::to_string(std::thread::hardware_concurrency()).c_str())));
    const std::string t = get("--transport", "");
    if (o.count("--shm")) {
        if (t != "uds") die("--shm is only supported with --transport uds");
        map_shm(o["--shm"]);
    }
    g_jobs = std::make_unique<asio::thread_pool>(threads);
    if (t == "grpc") serve_grpc(get("--listen", "127.0.0.1:50051"), threads);
    else if (t == "http-json") serve_http(get("--listen", "127.0.0.1:8080"));
    else if (t == "nats") serve_nats(get("--nats", "nats://127.0.0.1:4222"));
    else if (t == "uds") {
        if (!o.count("--socket")) die("--socket is required");
        serve_uds(o["--socket"]);
    } else die("--transport grpc|http-json|nats|uds is required");
    return 0;
}
