// V1 single-process baseline workloads (SPEC.md section 1), C++20.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backtest_core.hpp"
#include "common.hpp"

namespace bench {
extern std::atomic<uint64_t> g_alloc_count;
extern std::atomic<uint64_t> g_alloc_bytes;
}  // namespace bench

using bench::XorShift32;

// A workload result: ordered (key, raw JSON value) pairs.
using Result = std::vector<std::pair<std::string, std::string>>;

static std::string num(uint64_t v) { return std::to_string(v); }
static std::string num_i(int64_t v) { return std::to_string(v); }
static std::string quoted(const std::string& s) { return "\"" + s + "\""; }
static void put_double(Result& r, const std::string& name, double d, const char* f = "%.6f") {
    r.emplace_back(name, quoted(bench::fmt(f, d)));
    r.emplace_back(name + "_bits", quoted(bench::bits(d)));
}

struct Params {
    uint64_t a = 0, b = 0;
};

// ---------------------------------------------------------------- workloads

static Result w_noop(Params) { return {}; }

static Result w_int_arith(Params p) {
    const uint64_t N = p.a;
    uint32_t x = 1, acc = 0;
    for (uint64_t i = 0; i < N; ++i) {
        x = x * 1664525u + 1013904223u;
        acc = acc + (x % 1000003u);
        acc = acc ^ (x >> 11);
    }
    return {{"acc", num(acc)}};
}

static Result w_float_arith(Params p) {
    const uint64_t N = p.a;
    double s = 0.0, y = 1.0;
    for (uint64_t i = 0; i < N; ++i) {
        double d = static_cast<double>(i) + 1.0;
        s = s + std::sqrt(d) / (d + 0.5);
        y = (y * 0.999999) + (1.0 / d);
    }
    Result r;
    put_double(r, "s", s);
    put_double(r, "y", y);
    return r;
}

static Result w_matmul(Params p) {
    const size_t n = p.a;
    std::vector<double> A(n * n), B(n * n), C(n * n, 0.0);
    for (size_t i = 0; i < n; ++i)
        for (size_t j = 0; j < n; ++j) {
            A[i * n + j] = static_cast<double>((i * 7 + j * 3) % 101) / 101.0 - 0.5;
            B[i * n + j] = static_cast<double>((i * 5 + j * 11) % 103) / 103.0 - 0.5;
        }
    for (size_t i = 0; i < n; ++i) {
        double* Crow = &C[i * n];
        for (size_t k = 0; k < n; ++k) {
            const double a = A[i * n + k];
            const double* Brow = &B[k * n];
            for (size_t j = 0; j < n; ++j) Crow[j] = Crow[j] + a * Brow[j];
        }
    }
    double sum = 0.0;
    for (double v : C) sum = sum + v;
    Result r;
    put_double(r, "sum", sum);
    put_double(r, "c00", C[0]);
    return r;
}

static Result w_mem_seq(Params p) {
    const size_t M = p.a, passes = p.b;
    XorShift32 rng(2463534242u);
    std::vector<uint32_t> arr(M);
    for (size_t i = 0; i < M; ++i) arr[i] = rng.next();
    uint32_t acc = 0;
    for (size_t pass = 0; pass < passes; ++pass)
        for (size_t i = 0; i < M; ++i) acc = acc + arr[i];
    return {{"acc", num(acc)}};
}

static Result w_mem_random(Params p) {
    const uint32_t M = static_cast<uint32_t>(p.a);
    const uint64_t steps = p.b;
    XorShift32 rng(88675123u);
    std::vector<uint32_t> perm(M);
    for (uint32_t i = 0; i < M; ++i) perm[i] = i;
    for (uint32_t i = M - 1; i >= 1; --i) {
        uint32_t j = rng.next() % i;
        std::swap(perm[i], perm[j]);
    }
    uint32_t pp = 0, acc = 0;
    for (uint64_t s = 0; s < steps; ++s) {
        pp = perm[pp];
        acc = acc * 31u + pp;
    }
    return {{"acc", num(acc)}, {"p", num(pp)}};
}

static Result sorted_checksum(const std::vector<uint32_t>& data) {
    uint32_t acc = 0;
    for (size_t i = 0; i < data.size(); ++i) acc = acc + (data[i] ^ static_cast<uint32_t>(i));
    return {{"acc", num(acc)}, {"first", num(data.front())}, {"last", num(data.back())}};
}

static Result w_sort_std(Params p) {
    const size_t N = p.a;
    XorShift32 rng(42);
    std::vector<uint32_t> data(N);
    for (auto& v : data) v = rng.next();
    std::sort(data.begin(), data.end());
    return sorted_checksum(data);
}

static Result w_hashmap(Params p) {
    const uint32_t K = static_cast<uint32_t>(p.a);
    const uint32_t keyspace = static_cast<uint32_t>(p.b);
    XorShift32 rng(7);
    // Node-based std::unordered_map, default hasher and load factor, no reserve():
    // deliberately the plain stdlib experience.
    std::unordered_map<uint32_t, uint32_t> m;
    for (uint32_t i = 0; i < K; ++i) m[rng.next() % keyspace] = i;
    const size_t size1 = m.size();
    uint64_t hits = 0;
    uint32_t acc = 0;
    for (uint32_t i = 0; i < K; ++i) {
        auto it = m.find(rng.next() % keyspace);
        if (it != m.end()) {
            ++hits;
            acc = acc + it->second;
        }
    }
    uint64_t deleted = 0;
    for (uint32_t i = 0; i < K; ++i) deleted += m.erase(rng.next() % keyspace);
    return {{"size1", num(size1)}, {"hits", num(hits)}, {"acc", num(acc)},
            {"deleted", num(deleted)}, {"size2", num(m.size())}};
}

static Result w_merge_sort(Params p) {
    const size_t N = p.a;
    XorShift32 rng(99);
    std::vector<uint32_t> a(N), b(N);
    for (auto& v : a) v = rng.next();
    for (size_t width = 1; width < N; width *= 2) {
        for (size_t lo = 0; lo < N; lo += 2 * width) {
            const size_t mid = std::min(lo + width, N), hi = std::min(lo + 2 * width, N);
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (a[i] <= a[j]) b[k++] = a[i++];
                else b[k++] = a[j++];
            }
            while (i < mid) b[k++] = a[i++];
            while (j < hi) b[k++] = a[j++];
        }
        std::swap(a, b);
    }
    return sorted_checksum(a);
}

static Result w_binary_search(Params p) {
    const uint32_t N = static_cast<uint32_t>(p.a);
    const uint64_t Q = p.b;
    XorShift32 rng(12345);
    std::vector<uint32_t> A(N);
    A[0] = 0;
    for (uint32_t i = 1; i < N; ++i) A[i] = A[i - 1] + 1 + (rng.next() % 8u);
    const uint32_t maxv = A[N - 1];
    uint64_t found = 0;
    uint32_t acc = 0;
    for (uint64_t q = 0; q < Q; ++q) {
        const uint32_t t = rng.next() % (maxv + 1);
        uint32_t lo = 0, hi = N;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (A[mid] < t) lo = mid + 1;
            else hi = mid;
        }
        if (lo < N && A[lo] == t) ++found;
        acc = acc + lo;
    }
    return {{"found", num(found)}, {"acc", num(acc)}};
}

static Result w_hashing(Params p) {
    const size_t B = p.a;
    std::vector<uint8_t> buf(B);
    for (size_t j = 0; j < B; ++j) {
        uint32_t jj = static_cast<uint32_t>(j);
        buf[j] = static_cast<uint8_t>((jj * 31u + (jj >> 8)) & 0xFFu);
    }
    const uint32_t full = bench::fnv1a32(buf.data(), B);
    uint32_t x = 0;
    for (size_t off = 0; off < B; off += 64) x = x * 31u + bench::fnv1a32(buf.data() + off, 64);
    return {{"full", num(full)}, {"chunks_mix", num(x)}};
}

static Result w_lcs_dp(Params p) {
    const size_t L = p.a;
    XorShift32 rng(2024);
    std::vector<uint32_t> a(L), b(L);
    for (auto& v : a) v = rng.next() % 4u;
    for (auto& v : b) v = rng.next() % 4u;
    std::vector<int> prev(L + 1, 0), cur(L + 1, 0);
    for (size_t i = 1; i <= L; ++i) {
        const uint32_t ai = a[i - 1];
        for (size_t j = 1; j <= L; ++j) {
            if (ai == b[j - 1]) cur[j] = prev[j - 1] + 1;
            else cur[j] = std::max(prev[j], cur[j - 1]);
        }
        std::swap(prev, cur);
    }
    return {{"lcs", num_i(prev[L])}};
}

static Result w_bfs(Params p) {
    const uint32_t V = static_cast<uint32_t>(p.a);
    const size_t E = p.b;
    XorShift32 rng(31337);
    std::vector<uint32_t> us(E), vs(E), deg(V, 0);
    for (size_t e = 0; e < E; ++e) {
        uint32_t u = rng.next() % V;
        uint32_t v = rng.next() % V;
        us[e] = u;
        vs[e] = v;
        ++deg[u];
    }
    std::vector<uint32_t> off(V + 1, 0);
    for (uint32_t i = 0; i < V; ++i) off[i + 1] = off[i] + deg[i];
    std::vector<uint32_t> pos(off.begin(), off.begin() + V);
    std::vector<uint32_t> adj(E);
    for (size_t e = 0; e < E; ++e) adj[pos[us[e]]++] = vs[e];
    std::vector<int32_t> dist(V, -1);
    std::vector<uint32_t> queue(V);
    dist[0] = 0;
    size_t head = 0, tail = 1;
    queue[0] = 0;
    while (head < tail) {
        const uint32_t u = queue[head++];
        const int32_t du = dist[u] + 1;
        for (uint32_t k = off[u]; k < off[u + 1]; ++k) {
            const uint32_t v = adj[k];
            if (dist[v] < 0) {
                dist[v] = du;
                queue[tail++] = v;
            }
        }
    }
    uint64_t reached = 0;
    int64_t dsum = 0;
    int32_t maxd = 0;
    for (int32_t d : dist)
        if (d >= 0) {
            ++reached;
            dsum += d;
            if (d > maxd) maxd = d;
        }
    return {{"reached", num(reached)}, {"dsum", num_i(dsum)}, {"maxd", num_i(maxd)}};
}

static Result w_trading_seq(Params p) {
    const int S = static_cast<int>(p.a);
    bt::Dataset d(0);
    bt::gen_dataset("default", p.b, d);
    std::vector<bt::StratResult> res;
    res.reserve(static_cast<size_t>(S));
    for (int s = 0; s < S; ++s) res.push_back(bt::run_strategy(s, d));
    const bt::Aggregate a = bt::aggregate(res);
    Result r;
    r.emplace_back("total_trades", num_i(a.total_trades));
    put_double(r, "sum_equity", a.sum_equity);
    r.emplace_back("strategies_hash", num(a.strategies_hash));
    return r;
}

// ---------------------------------------------------------------- driver

struct Workload {
    const char* name;
    Result (*fn)(Params);
    Params full, test;
};

static const Workload WORKLOADS[] = {
    {"noop", w_noop, {}, {}},
    {"int_arith", w_int_arith, {50'000'000}, {100'000}},
    {"float_arith", w_float_arith, {20'000'000}, {100'000}},
    {"matmul", w_matmul, {384}, {32}},
    {"mem_seq", w_mem_seq, {16'777'216, 4}, {65'536, 4}},
    {"mem_random", w_mem_random, {16'777'216, 16'777'216}, {65'536, 65'536}},
    {"sort_std", w_sort_std, {4'000'000}, {10'000}},
    {"hashmap", w_hashmap, {2'000'000, 4'000'000}, {10'000, 20'000}},
    {"merge_sort", w_merge_sort, {1'000'000}, {10'000}},
    {"binary_search", w_binary_search, {4'000'000, 2'000'000}, {10'000, 5'000}},
    {"hashing", w_hashing, {16'777'216}, {65'536}},
    {"lcs_dp", w_lcs_dp, {4000}, {200}},
    {"bfs", w_bfs, {500'000, 3'000'000}, {2'000, 12'000}},
    {"trading_seq", w_trading_seq, {48, 150'000}, {48, 2'000}},
};

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: v1bench <workload> [--iters K] [--test]\n");
        return 1;
    }
    const std::string wl = argv[1];
    long iters = 1;
    bool test = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--test") == 0) test = true;
        else if (std::strcmp(argv[i], "--iters") == 0 && i + 1 < argc) iters = std::atol(argv[++i]);
        else {
            std::fprintf(stderr, "unknown argument %s\n", argv[i]);
            return 1;
        }
    }
    if (iters < 1) iters = 1;
    const Workload* w = nullptr;
    for (const auto& c : WORKLOADS)
        if (wl == c.name) w = &c;
    if (!w) {
        std::fprintf(stderr, "unknown workload %s\n", wl.c_str());
        return 1;
    }
    const Params params = test ? w->test : w->full;

    std::vector<int64_t> times;
    times.reserve(static_cast<size_t>(iters));
    Result result;
    bool have = false;
    uint64_t ac0 = 0, ab0 = 0, ac = 0, ab = 0;
    for (long it = 0; it < iters; ++it) {
        // Snapshot counters outside the timed region; bookkeeping allocations
        // (result strings, comparisons) are subtracted out below.
        ac0 = bench::g_alloc_count.load(std::memory_order_relaxed);
        ab0 = bench::g_alloc_bytes.load(std::memory_order_relaxed);
        const int64_t t0 = bench::now_ns();
        Result r = w->fn(params);
        const int64_t t1 = bench::now_ns();
        ac += bench::g_alloc_count.load(std::memory_order_relaxed) - ac0;
        ab += bench::g_alloc_bytes.load(std::memory_order_relaxed) - ab0;
        times.push_back(t1 - t0);
        if (have && r != result) {
            std::fprintf(stderr, "checksum mismatch between iterations\n");
            return 2;
        }
        result = std::move(r);
        have = true;
    }

    std::string out = "{\"lang\":\"cpp\",\"workload\":\"" + wl + "\",\"size\":\"";
    out += test ? "test" : "full";
    out += "\",\"iters_ns\":[";
    for (size_t i = 0; i < times.size(); ++i) {
        if (i) out += ',';
        out += std::to_string(times[i]);
    }
    out += "],\"result\":{";
    for (size_t i = 0; i < result.size(); ++i) {
        if (i) out += ',';
        out += "\"" + result[i].first + "\":" + result[i].second;
    }
    out += "},\"alloc_count\":" + std::to_string(ac) + ",\"alloc_bytes\":" + std::to_string(ab) +
           ",\"gc_count\":null,\"gc_pause_ns\":null}";
    std::puts(out.c_str());
    return 0;
}
