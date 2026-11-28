// Shared Boost.Asio scaffolding for httpserver and wsserver:
// T io_contexts, each driven by exactly one thread ("one event loop per core", no locks inside
// a connection), plus one acceptor that hands new sockets to the loops round-robin.
#pragma once
#include <boost/asio.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace net {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

struct ServerArgs {
    unsigned short port = 0;
    unsigned threads = 0;
    long interval_ms = 10;  // wsserver only
};

inline ServerArgs parse_args(int argc, char** argv, unsigned short default_port, bool allow_interval) {
    ServerArgs a;
    a.port = default_port;
    a.threads = std::max(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", argv[i]);
                std::exit(1);
            }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--port")) a.port = static_cast<unsigned short>(std::atoi(val()));
        else if (!std::strcmp(argv[i], "--threads")) a.threads = static_cast<unsigned>(std::max(1, std::atoi(val())));
        else if (allow_interval && !std::strcmp(argv[i], "--interval-ms")) a.interval_ms = std::max(1L, std::atol(val()));
        else {
            std::fprintf(stderr, "usage: %s [--port P] [--threads T]%s\n", argv[0],
                         allow_interval ? " [--interval-ms I]" : "");
            std::exit(1);
        }
    }
    return a;
}

class LoopPool {
public:
    explicit LoopPool(unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            loops_.push_back(std::make_unique<asio::io_context>(1));  // concurrency hint 1: single-threaded
            guards_.emplace_back(asio::make_work_guard(*loops_.back()));
        }
    }
    asio::io_context& next() { return *loops_[rr_++ % loops_.size()]; }
    asio::io_context& at(size_t i) { return *loops_[i]; }
    size_t size() const { return loops_.size(); }
    // Runs loop 0 on the calling thread and the rest on new threads.
    void run() {
        std::vector<std::thread> ts;
        for (size_t i = 1; i < loops_.size(); ++i) ts.emplace_back([this, i] { loops_[i]->run(); });
        loops_[0]->run();
        for (auto& t : ts) t.join();
    }

private:
    std::vector<std::unique_ptr<asio::io_context>> loops_;
    std::vector<asio::executor_work_guard<asio::io_context::executor_type>> guards_;
    size_t rr_ = 0;  // only touched by the acceptor (loop 0)
};

// Binds 127.0.0.1:port on loop 0 and accepts forever; each accepted socket is bound to the next
// loop (round-robin) and handed to on_accept, which runs on the acceptor thread.
class Acceptor {
public:
    Acceptor(LoopPool& pool, unsigned short port, std::function<void(tcp::socket)> on_accept)
        : pool_(pool), acc_(pool.at(0)), on_accept_(std::move(on_accept)) {
        tcp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
        acc_.open(ep.protocol());
        acc_.set_option(asio::socket_base::reuse_address(true));
        acc_.bind(ep);
        acc_.listen(asio::socket_base::max_listen_connections);
        accept();
    }

private:
    void accept() {
        acc_.async_accept(pool_.next(), [this](boost::system::error_code ec, tcp::socket s) {
            if (!ec) {
                boost::system::error_code ig;
                s.set_option(tcp::no_delay(true), ig);
                on_accept_(std::move(s));
            }
            accept();
        });
    }
    LoopPool& pool_;
    tcp::acceptor acc_;
    std::function<void(tcp::socket)> on_accept_;
};

}  // namespace net
