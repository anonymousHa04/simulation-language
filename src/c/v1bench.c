/* V1 single-process baseline workloads (SPEC.md section 1).
 *
 * usage: v1bench <workload> [--iters K] [--test]
 *
 * Each workload writes its `result` object body (JSON members without braces)
 * into a caller-provided buffer; the driver compares it across iterations.
 */
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backtest_core.h"
#include "common.h"

#define RESULT_CAP 512

typedef struct {
    int64_t a, b; /* workload-specific parameters (see SIZES table) */
} Params;

typedef void (*WorkloadFn)(const Params *p, char *out, size_t cap);

/* Formats a double as the SPEC 0.2 pair: "name":"%.6f","name_bits":"%016x". */
static int fmt_f64(char *out, size_t cap, const char *name, double d) {
    return snprintf(out, cap, "\"%s\":\"%.6f\",\"%s_bits\":\"%016" PRIx64 "\"", name, d, name, f64_bits(d));
}

/* ---- workloads ---------------------------------------------------------- */

static void w_noop(const Params *p, char *out, size_t cap) {
    (void)p;
    snprintf(out, cap, "%s", "");
}

static void w_int_arith(const Params *p, char *out, size_t cap) {
    const int64_t N = p->a;
    uint32_t x = 1, acc = 0;
    for (int64_t i = 0; i < N; i++) {
        x = x * 1664525u + 1013904223u;
        acc = acc + (x % 1000003u);
        acc = acc ^ (x >> 11);
    }
    snprintf(out, cap, "\"acc\":%" PRIu32, acc);
}

static void w_float_arith(const Params *p, char *out, size_t cap) {
    const int64_t N = p->a;
    double s = 0.0, y = 1.0;
    for (int64_t i = 0; i < N; i++) {
        double d = (double)i + 1.0;
        s = s + sqrt(d) / (d + 0.5);
        y = (y * 0.999999) + (1.0 / d);
    }
    int n = fmt_f64(out, cap, "s", s);
    out[n++] = ',';
    fmt_f64(out + n, cap - (size_t)n, "y", y);
}

static void w_matmul(const Params *p, char *out, size_t cap) {
    const size_t n = (size_t)p->a;
    double *A = xmalloc(n * n * sizeof(double));
    double *B = xmalloc(n * n * sizeof(double));
    double *C = xcalloc(n * n, sizeof(double));
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++) {
            A[i * n + j] = (double)((i * 7 + j * 3) % 101) / 101.0 - 0.5;
            B[i * n + j] = (double)((i * 5 + j * 11) % 103) / 103.0 - 0.5;
        }
    for (size_t i = 0; i < n; i++) {
        double *Crow = C + i * n;
        for (size_t k = 0; k < n; k++) {
            const double a = A[i * n + k];
            const double *Brow = B + k * n;
            for (size_t j = 0; j < n; j++) Crow[j] = Crow[j] + a * Brow[j];
        }
    }
    double sum = 0.0;
    for (size_t idx = 0; idx < n * n; idx++) sum = sum + C[idx];
    int len = fmt_f64(out, cap, "sum", sum);
    out[len++] = ',';
    fmt_f64(out + len, cap - (size_t)len, "c00", C[0]);
    xfree(A);
    xfree(B);
    xfree(C);
}

static void w_mem_seq(const Params *p, char *out, size_t cap) {
    const size_t M = (size_t)p->a;
    const int64_t passes = p->b;
    XorShift32 r = rng_new(2463534242u);
    uint32_t *arr = xmalloc(M * sizeof(uint32_t));
    for (size_t i = 0; i < M; i++) arr[i] = rng_next(&r);
    uint32_t acc = 0;
    for (int64_t pass = 0; pass < passes; pass++)
        for (size_t i = 0; i < M; i++) acc += arr[i];
    snprintf(out, cap, "\"acc\":%" PRIu32, acc);
    xfree(arr);
}

static void w_mem_random(const Params *p, char *out, size_t cap) {
    const uint32_t M = (uint32_t)p->a;
    const int64_t steps = p->b;
    XorShift32 r = rng_new(88675123u);
    uint32_t *perm = xmalloc((size_t)M * sizeof(uint32_t));
    for (uint32_t i = 0; i < M; i++) perm[i] = i;
    for (uint32_t i = M - 1; i >= 1; i--) { /* Sattolo's algorithm: a single cycle */
        uint32_t j = rng_next(&r) % i;
        uint32_t t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
    }
    uint32_t pos = 0, acc = 0;
    for (int64_t s = 0; s < steps; s++) {
        pos = perm[pos];
        acc = acc * 31u + pos;
    }
    snprintf(out, cap, "\"acc\":%" PRIu32 ",\"p\":%" PRIu32, acc, pos);
    xfree(perm);
}

static void sorted_checksum(const uint32_t *data, size_t N, char *out, size_t cap) {
    uint32_t acc = 0;
    for (size_t i = 0; i < N; i++) acc += data[i] ^ (uint32_t)i;
    snprintf(out, cap, "\"acc\":%" PRIu32 ",\"first\":%" PRIu32 ",\"last\":%" PRIu32, acc, data[0], data[N - 1]);
}

static int cmp_u32(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;
    return (a > b) - (a < b);
}

static void w_sort_std(const Params *p, char *out, size_t cap) {
    const size_t N = (size_t)p->a;
    XorShift32 r = rng_new(42);
    uint32_t *data = xmalloc(N * sizeof(uint32_t));
    for (size_t i = 0; i < N; i++) data[i] = rng_next(&r);
    qsort(data, N, sizeof(uint32_t), cmp_u32);
    sorted_checksum(data, N, out, cap);
    xfree(data);
}

/* ---- hash map: open addressing, linear probing, backward-shift deletion -- */

#define HM_EMPTY UINT32_MAX /* sentinel key; workload keys are < keyspace <= UINT32_MAX */

typedef struct {
    uint32_t *keys;
    uint32_t *vals;
    uint32_t mask;  /* capacity - 1; capacity is a power of two */
    uint32_t shift; /* 32 - log2(capacity), for Fibonacci hashing */
    uint32_t len;
} HashMap;

static inline uint32_t hm_slot(const HashMap *m, uint32_t key) {
    return (key * 2654435769u) >> m->shift; /* Fibonacci (multiplicative) hashing */
}

static void hm_init(HashMap *m, uint32_t log2cap) {
    uint32_t capacity = 1u << log2cap;
    m->keys = xmalloc((size_t)capacity * sizeof(uint32_t));
    m->vals = xmalloc((size_t)capacity * sizeof(uint32_t));
    memset(m->keys, 0xFF, (size_t)capacity * sizeof(uint32_t));
    m->mask = capacity - 1;
    m->shift = 32 - log2cap;
    m->len = 0;
}

static void hm_free(HashMap *m) {
    xfree(m->keys);
    xfree(m->vals);
}

static void hm_insert_new(HashMap *m, uint32_t key, uint32_t val) {
    uint32_t i = hm_slot(m, key);
    while (m->keys[i] != HM_EMPTY) i = (i + 1) & m->mask;
    m->keys[i] = key;
    m->vals[i] = val;
    m->len++;
}

static void hm_grow(HashMap *m) {
    HashMap old = *m;
    hm_init(m, 32 - old.shift + 1);
    for (uint32_t i = 0; i <= old.mask; i++)
        if (old.keys[i] != HM_EMPTY) hm_insert_new(m, old.keys[i], old.vals[i]);
    hm_free(&old);
}

/* Insert or overwrite. Grows (doubles) when the load factor would exceed 1/2. */
static void hm_put(HashMap *m, uint32_t key, uint32_t val) {
    uint32_t i = hm_slot(m, key);
    for (;;) {
        uint32_t k = m->keys[i];
        if (k == key) {
            m->vals[i] = val;
            return;
        }
        if (k == HM_EMPTY) break;
        i = (i + 1) & m->mask;
    }
    if ((uint64_t)(m->len + 1) * 2 > (uint64_t)m->mask + 1) {
        hm_grow(m);
        hm_insert_new(m, key, val);
    } else {
        m->keys[i] = key;
        m->vals[i] = val;
        m->len++;
    }
}

static inline int hm_get(const HashMap *m, uint32_t key, uint32_t *val) {
    uint32_t i = hm_slot(m, key);
    for (;;) {
        uint32_t k = m->keys[i];
        if (k == key) {
            *val = m->vals[i];
            return 1;
        }
        if (k == HM_EMPTY) return 0;
        i = (i + 1) & m->mask;
    }
}

/* Removes key; returns 1 if it was present. Uses backward-shift deletion so no
 * tombstones accumulate: later entries of the probe run are moved back into the hole. */
static int hm_remove(HashMap *m, uint32_t key) {
    uint32_t i = hm_slot(m, key);
    for (;;) {
        uint32_t k = m->keys[i];
        if (k == HM_EMPTY) return 0;
        if (k == key) break;
        i = (i + 1) & m->mask;
    }
    uint32_t hole = i, j = i;
    for (;;) {
        j = (j + 1) & m->mask;
        uint32_t k = m->keys[j];
        if (k == HM_EMPTY) break;
        uint32_t home = hm_slot(m, k);
        /* Move j into the hole unless its home lies cyclically in (hole, j]. */
        if (((j - home) & m->mask) >= ((j - hole) & m->mask)) {
            m->keys[hole] = k;
            m->vals[hole] = m->vals[j];
            hole = j;
        }
    }
    m->keys[hole] = HM_EMPTY;
    m->len--;
    return 1;
}

static void w_hashmap(const Params *p, char *out, size_t cap) {
    const int64_t K = p->a;
    const uint32_t keyspace = (uint32_t)p->b;
    XorShift32 r = rng_new(7);
    HashMap m;
    hm_init(&m, 4);
    for (int64_t i = 0; i < K; i++) hm_put(&m, rng_next(&r) % keyspace, (uint32_t)i);
    uint32_t size1 = m.len;
    int64_t hits = 0;
    uint32_t acc = 0;
    for (int64_t i = 0; i < K; i++) {
        uint32_t v;
        if (hm_get(&m, rng_next(&r) % keyspace, &v)) {
            hits++;
            acc += v;
        }
    }
    int64_t deleted = 0;
    for (int64_t i = 0; i < K; i++) deleted += hm_remove(&m, rng_next(&r) % keyspace);
    snprintf(out, cap,
             "\"size1\":%" PRIu32 ",\"hits\":%" PRId64 ",\"acc\":%" PRIu32 ",\"deleted\":%" PRId64
             ",\"size2\":%" PRIu32,
             size1, hits, acc, deleted, m.len);
    hm_free(&m);
}

static void w_merge_sort(const Params *p, char *out, size_t cap) {
    const size_t N = (size_t)p->a;
    XorShift32 r = rng_new(99);
    uint32_t *a = xmalloc(N * sizeof(uint32_t));
    uint32_t *b = xmalloc(N * sizeof(uint32_t));
    for (size_t i = 0; i < N; i++) a[i] = rng_next(&r);
    for (size_t width = 1; width < N; width *= 2) {
        for (size_t lo = 0; lo < N; lo += 2 * width) {
            size_t mid = lo + width < N ? lo + width : N;
            size_t hi = lo + 2 * width < N ? lo + 2 * width : N;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (a[i] <= a[j])
                    b[k++] = a[i++];
                else
                    b[k++] = a[j++];
            }
            while (i < mid) b[k++] = a[i++];
            while (j < hi) b[k++] = a[j++];
        }
        uint32_t *t = a;
        a = b;
        b = t;
    }
    sorted_checksum(a, N, out, cap);
    xfree(a);
    xfree(b);
}

static void w_binary_search(const Params *p, char *out, size_t cap) {
    const size_t N = (size_t)p->a;
    const int64_t Q = p->b;
    XorShift32 r = rng_new(12345);
    uint32_t *A = xmalloc(N * sizeof(uint32_t));
    A[0] = 0;
    for (size_t i = 1; i < N; i++) A[i] = A[i - 1] + 1 + (rng_next(&r) % 8);
    const uint64_t maxv = A[N - 1];
    int64_t found = 0;
    uint32_t acc = 0;
    for (int64_t q = 0; q < Q; q++) {
        uint32_t t = (uint32_t)(rng_next(&r) % (maxv + 1));
        size_t lo = 0, hi = N;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (A[mid] < t)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < N && A[lo] == t) found++;
        acc += (uint32_t)lo;
    }
    snprintf(out, cap, "\"found\":%" PRId64 ",\"acc\":%" PRIu32, found, acc);
    xfree(A);
}

static void w_hashing(const Params *p, char *out, size_t cap) {
    const size_t B = (size_t)p->a;
    uint8_t *buf = xmalloc(B);
    for (size_t j = 0; j < B; j++) {
        uint32_t ju = (uint32_t)j;
        buf[j] = (uint8_t)((ju * 31u + (ju >> 8)) & 0xFFu);
    }
    uint32_t full = fnv1a32_update(FNV_OFFSET, buf, B);
    uint32_t x = 0;
    for (size_t off = 0; off < B; off += 64) x = x * 31u + fnv1a32_update(FNV_OFFSET, buf + off, 64);
    snprintf(out, cap, "\"full\":%" PRIu32 ",\"chunks_mix\":%" PRIu32, full, x);
    xfree(buf);
}

static void w_lcs_dp(const Params *p, char *out, size_t cap) {
    const size_t L = (size_t)p->a;
    XorShift32 r = rng_new(2024);
    uint8_t *a = xmalloc(L);
    uint8_t *b = xmalloc(L);
    for (size_t i = 0; i < L; i++) a[i] = (uint8_t)(rng_next(&r) % 4);
    for (size_t i = 0; i < L; i++) b[i] = (uint8_t)(rng_next(&r) % 4);
    int32_t *prev = xcalloc(L + 1, sizeof(int32_t));
    int32_t *cur = xcalloc(L + 1, sizeof(int32_t));
    for (size_t i = 1; i <= L; i++) {
        const uint8_t ai = a[i - 1];
        for (size_t j = 1; j <= L; j++) {
            if (ai == b[j - 1])
                cur[j] = prev[j - 1] + 1;
            else
                cur[j] = prev[j] > cur[j - 1] ? prev[j] : cur[j - 1];
        }
        int32_t *t = prev;
        prev = cur;
        cur = t;
    }
    snprintf(out, cap, "\"lcs\":%" PRId32, prev[L]);
    xfree(a);
    xfree(b);
    xfree(prev);
    xfree(cur);
}

static void w_bfs(const Params *p, char *out, size_t cap) {
    const uint32_t V = (uint32_t)p->a;
    const size_t E = (size_t)p->b;
    XorShift32 r = rng_new(31337);
    uint32_t *us = xmalloc(E * sizeof(uint32_t));
    uint32_t *vs = xmalloc(E * sizeof(uint32_t));
    uint32_t *off = xcalloc((size_t)V + 1, sizeof(uint32_t)); /* deg[u] accumulates in off[u+1] */
    for (size_t e = 0; e < E; e++) {
        uint32_t u = rng_next(&r) % V;
        uint32_t v = rng_next(&r) % V;
        us[e] = u;
        vs[e] = v;
        off[u + 1]++;
    }
    for (uint32_t i = 0; i < V; i++) off[i + 1] += off[i]; /* exclusive prefix sum */
    uint32_t *pos = xmalloc((size_t)V * sizeof(uint32_t));
    memcpy(pos, off, (size_t)V * sizeof(uint32_t));
    uint32_t *adj = xmalloc(E * sizeof(uint32_t));
    for (size_t e = 0; e < E; e++) adj[pos[us[e]]++] = vs[e];

    int32_t *dist = xmalloc((size_t)V * sizeof(int32_t));
    for (uint32_t i = 0; i < V; i++) dist[i] = -1;
    uint32_t *queue = xmalloc((size_t)V * sizeof(uint32_t));
    dist[0] = 0;
    queue[0] = 0;
    size_t head = 0, tail = 1;
    while (head < tail) {
        uint32_t u = queue[head++];
        int32_t du = dist[u] + 1;
        for (uint32_t k = off[u]; k < off[u + 1]; k++) {
            uint32_t v = adj[k];
            if (dist[v] < 0) {
                dist[v] = du;
                queue[tail++] = v;
            }
        }
    }
    int64_t reached = 0, dsum = 0;
    int32_t maxd = 0;
    for (uint32_t i = 0; i < V; i++) {
        int32_t d = dist[i];
        if (d >= 0) {
            reached++;
            dsum += d;
            if (d > maxd) maxd = d;
        }
    }
    snprintf(out, cap, "\"reached\":%" PRId64 ",\"dsum\":%" PRId64 ",\"maxd\":%" PRId32, reached, dsum, maxd);
    xfree(us);
    xfree(vs);
    xfree(off);
    xfree(pos);
    xfree(adj);
    xfree(dist);
    xfree(queue);
}

static void w_trading_seq(const Params *p, char *out, size_t cap) {
    const int64_t S = p->a, bars = p->b;
    Dataset ds;
    if (dataset_generate(&ds, "default", bars) != 0) {
        fprintf(stderr, "dataset generation failed\n");
        exit(1);
    }
    StrategyResult *res = xmalloc((size_t)S * sizeof(StrategyResult));
    for (int64_t s = 0; s < S; s++) run_strategy(s, &ds, &res[s]);
    Aggregate agg = aggregate(res, S);
    int n = snprintf(out, cap, "\"total_trades\":%" PRId64 ",", agg.total_trades);
    n += fmt_f64(out + n, cap - (size_t)n, "sum_equity", agg.sum_equity);
    snprintf(out + n, cap - (size_t)n, ",\"strategies_hash\":%" PRIu32, agg.strategies_hash);
    xfree(res);
    dataset_free(&ds);
}

/* ---- workload table (SPEC 1, FULL / TEST columns) ----------------------- */

typedef struct {
    const char *name;
    WorkloadFn fn;
    Params full, test;
} Workload;

static const Workload WORKLOADS[] = {
    {"noop", w_noop, {0, 0}, {0, 0}},
    {"int_arith", w_int_arith, {50000000, 0}, {100000, 0}},
    {"float_arith", w_float_arith, {20000000, 0}, {100000, 0}},
    {"matmul", w_matmul, {384, 0}, {32, 0}},
    {"mem_seq", w_mem_seq, {16777216, 4}, {65536, 4}},
    {"mem_random", w_mem_random, {16777216, 16777216}, {65536, 65536}},
    {"sort_std", w_sort_std, {4000000, 0}, {10000, 0}},
    {"hashmap", w_hashmap, {2000000, 4000000}, {10000, 20000}},
    {"merge_sort", w_merge_sort, {1000000, 0}, {10000, 0}},
    {"binary_search", w_binary_search, {4000000, 2000000}, {10000, 5000}},
    {"hashing", w_hashing, {16777216, 0}, {65536, 0}},
    {"lcs_dp", w_lcs_dp, {4000, 0}, {200, 0}},
    {"bfs", w_bfs, {500000, 3000000}, {2000, 12000}},
    {"trading_seq", w_trading_seq, {48, 150000}, {48, 2000}},
};

static void usage(void) {
    fprintf(stderr, "usage: v1bench <workload> [--iters K] [--test]\n");
    exit(1);
}

int main(int argc, char **argv) {
    if (argc < 2) usage();
    const char *name = argv[1];
    long iters = 1;
    int test = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--test")) {
            test = 1;
        } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            char *end;
            iters = strtol(argv[++i], &end, 10);
            if (*end || iters < 1) usage();
        } else {
            usage();
        }
    }

    const Workload *w = NULL;
    for (size_t i = 0; i < sizeof WORKLOADS / sizeof WORKLOADS[0]; i++)
        if (!strcmp(WORKLOADS[i].name, name)) w = &WORKLOADS[i];
    if (!w) {
        fprintf(stderr, "unknown workload %s\n", name);
        return 1;
    }
    const Params *params = test ? &w->test : &w->full;

    int64_t *times = malloc((size_t)iters * sizeof(int64_t)); /* harness bookkeeping: not counted */
    char result[RESULT_CAP], first[RESULT_CAP];
    if (!times) return 3;
    for (long it = 0; it < iters; it++) {
        int64_t t0 = now_ns();
        w->fn(params, result, sizeof result);
        int64_t t1 = now_ns();
        times[it] = t1 - t0;
        if (it == 0) {
            memcpy(first, result, sizeof first);
        } else if (strcmp(first, result) != 0) {
            fprintf(stderr, "checksum mismatch between iterations\n");
            return 2;
        }
    }

    printf("{\"lang\":\"c\",\"workload\":\"%s\",\"size\":\"%s\",\"iters_ns\":[", w->name, test ? "test" : "full");
    for (long it = 0; it < iters; it++) printf("%s%" PRId64, it ? "," : "", times[it]);
    printf("],\"result\":{%s},\"alloc_count\":%" PRIu64 ",\"alloc_bytes\":%" PRIu64
           ",\"gc_count\":null,\"gc_pause_ns\":null}\n",
           first, g_alloc_count, g_alloc_bytes);
    free(times);
    return 0;
}
