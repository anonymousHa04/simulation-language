// V3 database/queue benchmark `dbbench` (SPEC.md §5.4).
// PostgreSQL: libpqxx 8 (over libpq), server-side prepared statements, autocommit (nontransaction).
// Redis: hiredis (synchronous; redisAppendCommand/redisGetReply for pipelining).
// NATS: nats.c (cnats); subscriber callbacks run on the library's per-subscription thread.
//
// usage: dbbench [--pg CONNINFO] [--redis HOST:PORT] [--nats URL] [--tag T] [--only pg,redis,nats]
//   --tag T namespaces the table (ticks_T), redis keys (T:...) and NATS subjects (....T), as in
//   src/python/dbbench.py, so concurrent test runs don't collide.
#include <hiredis/hiredis.h>
#include <nats/nats.h>

#include <pqxx/pqxx>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "backtest_core.hpp"
#include "common.hpp"

using bench::now_ns;

static bt::Dataset g_data(0);
static std::vector<std::string> SYMS;

struct Row {
    const std::string* sym;
    int64_t ts;
    double px;
    int32_t qty;
};
static Row row(int64_t r) {
    return {&SYMS[static_cast<size_t>(r % 50)], 1700000000000000LL + r * 1000, g_data.close[static_cast<size_t>(r % 10000)],
            static_cast<int32_t>(100 + r % 900)};
}
static int64_t point_id(int64_t k) { return 1 + (k * 7919) % 200000; }

// ------------------------------------------------------------------ JSON output helpers
static std::string jd(double d) {
    char b[64];
    auto r = std::to_chars(b, b + sizeof b, d);
    return std::string(b, r.ptr);
}
static std::string jopt(std::optional<double> d) { return d ? jd(*d) : "null"; }

static std::optional<double> pct_us(std::vector<int64_t>& sorted, double p) {
    if (sorted.empty()) return std::nullopt;
    const size_t k = static_cast<size_t>(std::nearbyint(p / 100.0 * static_cast<double>(sorted.size() - 1)));
    return static_cast<double>(sorted[k]) / 1000.0;
}

struct Phase {
    std::string name;
    std::string body;
};
static std::vector<Phase> g_phases;

// extra: already-formatted ,"k":v pairs
static void phase(const std::string& name, int64_t ops, int64_t total_ns, std::vector<int64_t>* lat,
                  const std::string& extra = "") {
    std::string b = "{\"ops\":" + std::to_string(ops) + ",\"ns_total\":" + std::to_string(total_ns) +
                    ",\"ops_per_s\":" + jd(total_ns ? static_cast<double>(ops) / (static_cast<double>(total_ns) / 1e9) : 0.0);
    if (lat) {
        std::sort(lat->begin(), lat->end());
        b += ",\"p50_us\":" + jopt(pct_us(*lat, 50)) + ",\"p95_us\":" + jopt(pct_us(*lat, 95)) +
             ",\"p99_us\":" + jopt(pct_us(*lat, 99));
    } else {
        b += ",\"p50_us\":null,\"p95_us\":null,\"p99_us\":null";
    }
    b += extra + "}";
    g_phases.push_back({name, std::move(b)});
}
static std::string batch_extra(std::vector<int64_t>& blat) {
    std::sort(blat.begin(), blat.end());
    return ",\"batches\":" + std::to_string(blat.size()) + ",\"batch_p50_us\":" + jopt(pct_us(blat, 50)) +
           ",\"batch_p99_us\":" + jopt(pct_us(blat, 99));
}

// ------------------------------------------------------------------ PostgreSQL
static void prepare_all(pqxx::connection& c, const std::string& table) {
    c.prepare("ins", "INSERT INTO " + table + " (sym, ts, px, qty) VALUES ($1, $2, $3, $4)");
    c.prepare("point", "SELECT id, sym, ts, px, qty FROM " + table + " WHERE id = $1");
    c.prepare("range", "SELECT id, sym, ts, px, qty FROM " + table + " WHERE sym = $1 AND ts >= $2 ORDER BY ts LIMIT 100");
}

// Fixed pool of connections; a connection is checked out per operation (idiomatic pool usage).
class PgPool {
public:
    PgPool(const std::string& conninfo, const std::string& table, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            conns_.push_back(std::make_unique<pqxx::connection>(conninfo));
            prepare_all(*conns_.back(), table);
            free_.push_back(conns_.back().get());
        }
    }
    pqxx::connection* acquire() {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return !free_.empty(); });
        auto* c = free_.back();
        free_.pop_back();
        return c;
    }
    void release(pqxx::connection* c) {
        {
            std::lock_guard lk(mu_);
            free_.push_back(c);
        }
        cv_.notify_one();
    }

private:
    std::vector<std::unique_ptr<pqxx::connection>> conns_;
    std::vector<pqxx::connection*> free_;
    std::mutex mu_;
    std::condition_variable cv_;
};

static std::string postgres(const std::string& conninfo, const std::string& table) {
    pqxx::connection conn(conninfo);
    {
        pqxx::nontransaction tx(conn);
        tx.exec("DROP TABLE IF EXISTS " + table);
        tx.exec("DROP TABLE IF EXISTS " + table + "_copy");
        tx.exec("CREATE TABLE " + table +
                " (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, "
                "px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)");
        tx.exec("CREATE INDEX " + table + "_sym_ts ON " + table + " (sym, ts)");
    }
    prepare_all(conn, table);

    // 1. single inserts: prepared, autocommit (nontransaction = no BEGIN/COMMIT)
    {
        pqxx::nontransaction tx(conn);
        std::vector<int64_t> lat;
        lat.reserve(10000);
        const int64_t t0 = now_ns();
        for (int64_t r = 0; r < 10000; ++r) {
            const Row w = row(r);
            const int64_t a = now_ns();
            tx.exec(pqxx::prepped{"ins"}, pqxx::params{*w.sym, w.ts, w.px, w.qty});
            lat.push_back(now_ns() - a);
        }
        phase("pg_single_insert", 10000, now_ns() - t0, &lat);
    }

    // 2. batch inserts: one prepared multi-row INSERT of 1,000 rows (4,000 params) per batch
    {
        constexpr int BATCH = 1000;
        std::string sql = "INSERT INTO " + table + " (sym, ts, px, qty) VALUES ";
        for (int i = 0; i < BATCH; ++i) {
            if (i) sql += ',';
            const int p = i * 4;
            sql += "($" + std::to_string(p + 1) + ",$" + std::to_string(p + 2) + ",$" + std::to_string(p + 3) + ",$" +
                   std::to_string(p + 4) + ")";
        }
        conn.prepare("batch", sql);
        pqxx::nontransaction tx(conn);
        std::vector<int64_t> blat;
        const int64_t t0 = now_ns();
        for (int64_t start = 10000; start < 210000; start += BATCH) {
            pqxx::params p;
            p.reserve(BATCH * 4);
            for (int64_t r = start; r < start + BATCH; ++r) {
                const Row w = row(r);
                p.append(*w.sym);
                p.append(w.ts);
                p.append(w.px);
                p.append(w.qty);
            }
            const int64_t a = now_ns();
            tx.exec(pqxx::prepped{"batch"}, p);
            blat.push_back(now_ns() - a);
        }
        const int64_t total = now_ns() - t0;
        phase("pg_batch_insert", 200000, total, nullptr, batch_extra(blat));
    }

    // verification
    int64_t count = 0, sum_qty = 0, expected = 0;
    for (int64_t r = 0; r < 210000; ++r) expected += 100 + r % 900;
    {
        pqxx::nontransaction tx(conn);
        auto res = tx.exec("SELECT count(*), sum(qty) FROM " + table);
        count = res[0][0].as<int64_t>();
        sum_qty = res[0][1].as<int64_t>();
    }
    const bool ok = count == 210000 && sum_qty == expected;
    std::string verify = "{\"count\":" + std::to_string(count) + ",\"sum_qty\":" + std::to_string(sum_qty) +
                         ",\"ok\":" + (ok ? "true" : "false") + ",\"expected_sum_qty\":" + std::to_string(expected) + "}";

    // extra: COPY (text format via pqxx::stream_to) of rows 10,000..209,999 into a side table
    {
        {
            pqxx::nontransaction tx(conn);
            tx.exec("CREATE TABLE " + table + "_copy (LIKE " + table + " INCLUDING DEFAULTS)");
        }
        const int64_t t0 = now_ns();
        {
            pqxx::work tx(conn);  // COPY needs a transaction in libpqxx
            auto s = pqxx::stream_to::table(tx, {table + "_copy"}, {"sym", "ts", "px", "qty"});
            for (int64_t r = 10000; r < 210000; ++r) {
                const Row w = row(r);
                s.write_values(*w.sym, w.ts, w.px, w.qty);
            }
            s.complete();
            tx.commit();
        }
        phase("pg_copy", 200000, now_ns() - t0, nullptr);
        pqxx::nontransaction tx(conn);
        tx.exec("DROP TABLE " + table + "_copy");
    }

    // 3. point reads
    {
        pqxx::nontransaction tx(conn);
        std::vector<int64_t> lat;
        lat.reserve(10000);
        int64_t found = 0;
        const int64_t t0 = now_ns();
        for (int64_t k = 0; k < 10000; ++k) {
            const int64_t a = now_ns();
            auto res = tx.exec(pqxx::prepped{"point"}, pqxx::params{point_id(k)});
            if (!res.empty()) ++found;
            lat.push_back(now_ns() - a);
        }
        phase("pg_point_read", 10000, now_ns() - t0, &lat, ",\"found\":" + std::to_string(found));
    }

    // 4. range reads
    {
        pqxx::nontransaction tx(conn);
        std::vector<int64_t> lat;
        lat.reserve(2000);
        int64_t rows = 0;
        const int64_t t0 = now_ns();
        for (int64_t k = 0; k < 2000; ++k) {
            const int64_t a = now_ns();
            auto res = tx.exec(pqxx::prepped{"range"},
                               pqxx::params{SYMS[static_cast<size_t>(k % 50)], 1700000000000000LL + (k * 104729 % 200000) * 1000});
            rows += static_cast<int64_t>(res.size());
            lat.push_back(now_ns() - a);
        }
        phase("pg_range_read", 2000, now_ns() - t0, &lat, ",\"rows\":" + std::to_string(rows));
    }

    // 5. concurrent: 16 threads sharing a pool of 16 connections, 2,000 ops each
    {
        PgPool pool(conninfo, table, 16);
        std::vector<std::vector<int64_t>> lats(16);
        std::vector<std::thread> ts;
        std::atomic<bool> failed{false};
        const int64_t t0 = now_ns();
        for (int c = 0; c < 16; ++c) {
            ts.emplace_back([&, c] {
                auto& lat = lats[static_cast<size_t>(c)];
                lat.reserve(2000);
                try {
                    for (int64_t k = 0; k < 2000; ++k) {
                        const int64_t a = now_ns();
                        pqxx::connection* cn = pool.acquire();
                        {
                            pqxx::nontransaction tx(*cn);
                            if (k % 2 == 0) {
                                tx.exec(pqxx::prepped{"point"}, pqxx::params{point_id(c * 2000 + k)});
                            } else {
                                const Row w = row(300000 + c * 2000 + k);
                                tx.exec(pqxx::prepped{"ins"}, pqxx::params{*w.sym, w.ts, w.px, w.qty});
                            }
                        }
                        pool.release(cn);
                        lat.push_back(now_ns() - a);
                    }
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "pg_concurrent client %d: %s\n", c, e.what());
                    failed = true;
                }
            });
        }
        for (auto& t : ts) t.join();
        const int64_t total = now_ns() - t0;
        if (failed) std::exit(1);
        std::vector<int64_t> all;
        for (auto& l : lats) all.insert(all.end(), l.begin(), l.end());
        phase("pg_concurrent", 32000, total, &all, ",\"clients\":16");
    }
    return verify;
}

// ------------------------------------------------------------------ Redis
static redisReply* rcmd(redisContext* c, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    auto* r = static_cast<redisReply*>(redisvCommand(c, fmt, ap));
    va_end(ap);
    if (!r) {
        std::fprintf(stderr, "redis error: %s\n", c->errstr);
        std::exit(1);
    }
    return r;
}

static void redis_phases(const std::string& host, int port, const std::string& prefix) {
    redisContext* c = redisConnect(host.c_str(), port);
    if (!c || c->err) {
        std::fprintf(stderr, "redis connect failed: %s\n", c ? c->errstr : "alloc");
        std::exit(1);
    }
    const std::string value(100, 'v');
    std::vector<int64_t> lat;
    lat.reserve(100000);
    int64_t hits = 0;
    char key[64];
    const int64_t t0 = now_ns();
    for (int i = 0; i < 50000; ++i) {
        std::snprintf(key, sizeof key, "%sk:%d", prefix.c_str(), i);
        const int64_t a = now_ns();
        freeReplyObject(rcmd(c, "SET %s %b", key, value.data(), value.size()));
        lat.push_back(now_ns() - a);
    }
    for (int i = 0; i < 50000; ++i) {
        std::snprintf(key, sizeof key, "%sk:%d", prefix.c_str(), i);
        const int64_t a = now_ns();
        redisReply* r = rcmd(c, "GET %s", key);
        if (r->type == REDIS_REPLY_STRING) ++hits;
        freeReplyObject(r);
        lat.push_back(now_ns() - a);
    }
    phase("redis_set_get", 100000, now_ns() - t0, &lat, ",\"get_hits\":" + std::to_string(hits));

    std::vector<int64_t> blat;
    const int64_t t1 = now_ns();
    for (int start = 0; start < 200000; start += 100) {
        const int64_t a = now_ns();
        for (int i = start; i < start + 100; ++i) {
            std::snprintf(key, sizeof key, "%sp:%d", prefix.c_str(), i);
            redisAppendCommand(c, "SET %s %b", key, value.data(), value.size());
        }
        for (int i = 0; i < 100; ++i) {
            void* r = nullptr;
            if (redisGetReply(c, &r) != REDIS_OK) {
                std::fprintf(stderr, "redis pipeline error: %s\n", c->errstr);
                std::exit(1);
            }
            freeReplyObject(r);
        }
        blat.push_back(now_ns() - a);
    }
    const int64_t total = now_ns() - t1;
    phase("redis_pipeline", 200000, total, nullptr, batch_extra(blat));
    redisFree(c);
}

// ------------------------------------------------------------------ NATS
static void nats_check(natsStatus s, const char* what) {
    if (s != NATS_OK) {
        std::fprintf(stderr, "nats %s: %s\n", what, natsStatus_GetText(s));
        std::exit(1);
    }
}

struct SubState {
    std::atomic<int64_t> received{0};
    int64_t target = 0;
    std::mutex mu;
    std::condition_variable cv;
};
static void on_tick(natsConnection*, natsSubscription*, natsMsg* msg, void* closure) {
    auto* st = static_cast<SubState*>(closure);
    natsMsg_Destroy(msg);
    if (st->received.fetch_add(1, std::memory_order_relaxed) + 1 == st->target) {
        std::lock_guard lk(st->mu);
        st->cv.notify_all();
    }
}
static void on_request(natsConnection* nc, natsSubscription*, natsMsg* msg, void*) {
    natsConnection_Publish(nc, natsMsg_GetReply(msg), natsMsg_GetData(msg), natsMsg_GetDataLength(msg));
    natsMsg_Destroy(msg);
}

static void nats_phases(const std::string& url, const std::string& suffix) {
    constexpr int64_t N = 500000;
    const std::string subject = "ticks" + suffix;
    natsConnection *sub_nc = nullptr, *pub_nc = nullptr, *resp_nc = nullptr;
    nats_check(natsConnection_ConnectTo(&sub_nc, url.c_str()), "connect");
    SubState st;
    st.target = N;
    natsSubscription* sub = nullptr;
    nats_check(natsConnection_Subscribe(&sub, sub_nc, subject.c_str(), on_tick, &st), "subscribe");
    nats_check(natsSubscription_SetPendingLimits(sub, -1, -1), "pending limits");  // never a slow consumer
    nats_check(natsConnection_Flush(sub_nc), "flush");

    natsOptions* opts = nullptr;
    nats_check(natsOptions_Create(&opts), "options");
    natsOptions_SetURL(opts, url.c_str());
    natsOptions_SetIOBufSize(opts, 1 << 20);
    nats_check(natsConnection_Connect(&pub_nc, opts), "connect pub");
    const std::string payload(128, 'x');
    const int64_t t0 = now_ns();
    for (int64_t i = 0; i < N; ++i)
        nats_check(natsConnection_Publish(pub_nc, subject.c_str(), payload.data(), static_cast<int>(payload.size())),
                   "publish");
    nats_check(natsConnection_Flush(pub_nc), "flush pub");
    {
        std::unique_lock lk(st.mu);
        st.cv.wait_for(lk, std::chrono::seconds(120), [&] { return st.received.load() >= N; });
    }
    const int64_t total = now_ns() - t0;
    phase("nats_pubsub", N, total, nullptr, ",\"received\":" + std::to_string(st.received.load()));
    natsSubscription_Unsubscribe(sub);
    natsSubscription_Destroy(sub);
    natsConnection_Destroy(sub_nc);

    const std::string rsubj = "rr" + suffix;
    nats_check(natsConnection_ConnectTo(&resp_nc, url.c_str()), "connect resp");
    natsSubscription* rsub = nullptr;
    nats_check(natsConnection_Subscribe(&rsub, resp_nc, rsubj.c_str(), on_request, nullptr), "subscribe rr");
    nats_check(natsConnection_Flush(resp_nc), "flush resp");
    std::vector<int64_t> lat;
    lat.reserve(10000);
    const int64_t t1 = now_ns();
    for (int i = 0; i < 10000; ++i) {
        natsMsg* reply = nullptr;
        const int64_t a = now_ns();
        nats_check(natsConnection_Request(&reply, pub_nc, rsubj.c_str(), payload.data(), static_cast<int>(payload.size()), 5000),
                   "request");
        lat.push_back(now_ns() - a);
        natsMsg_Destroy(reply);
    }
    phase("nats_request_reply", 10000, now_ns() - t1, &lat);
    natsSubscription_Unsubscribe(rsub);
    natsSubscription_Destroy(rsub);
    natsConnection_Destroy(resp_nc);
    natsConnection_Destroy(pub_nc);
    natsOptions_Destroy(opts);
    nats_Close();
}

int main(int argc, char** argv) {
    const char* user = std::getenv("USER");
    std::string pg = std::string("host=127.0.0.1 port=5432 dbname=bench user=") + (user ? user : "postgres");
    std::string redis = "127.0.0.1:6379", nats = "nats://127.0.0.1:4222", tag, only = "pg,redis,nats";
    for (int i = 1; i < argc; ++i) {
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", argv[i]);
                std::exit(1);
            }
            return argv[++i];
        };
        const std::string a = argv[i];
        if (a == "--pg") pg = val();
        else if (a == "--redis") redis = val();
        else if (a == "--nats") nats = val();
        else if (a == "--tag") tag = val();
        else if (a == "--only") only = val();
        else {
            std::fprintf(stderr, "usage: dbbench [--pg CONNINFO] [--redis HOST:PORT] [--nats URL] [--tag T] [--only pg,redis,nats]\n");
            return 1;
        }
    }
    // accept redis://host:port[/db] as well as host:port
    if (redis.rfind("redis://", 0) == 0) redis = redis.substr(8);
    if (auto sl = redis.find('/'); sl != std::string::npos) redis = redis.substr(0, sl);
    const auto colon = redis.rfind(':');
    const std::string rhost = colon == std::string::npos ? redis : redis.substr(0, colon);
    const int rport = colon == std::string::npos ? 6379 : std::atoi(redis.c_str() + colon + 1);

    bt::gen_dataset("default", 10000, g_data);
    for (int i = 0; i < 50; ++i) SYMS.push_back("SYM" + std::to_string(i));

    std::string verify = "null";
    try {
        if (only.find("pg") != std::string::npos) verify = postgres(pg, tag.empty() ? "ticks" : "ticks_" + tag);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "postgres: %s\n", e.what());
        return 1;
    }
    if (only.find("redis") != std::string::npos) redis_phases(rhost, rport, tag.empty() ? "" : tag + ":");
    if (only.find("nats") != std::string::npos) nats_phases(nats, tag.empty() ? "" : "." + tag);

    std::string out = "{\"lang\":\"cpp\",\"phases\":{";
    for (size_t i = 0; i < g_phases.size(); ++i) {
        if (i) out += ',';
        out += "\"" + g_phases[i].name + "\":" + g_phases[i].body;
    }
    out += "},\"verify\":" + verify + "}";
    std::puts(out.c_str());
    return 0;
}
