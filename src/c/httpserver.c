/* V3 HTTP API server (SPEC.md section 5.1).
 *
 * usage: httpserver [--port 8101] [--threads T]
 *
 * Architecture: hand-rolled event-driven server.
 *   - The main thread owns the (blocking) listening socket and accepts connections,
 *     handing each one round-robin to one of T worker threads by registering the
 *     socket on that worker's kqueue (kevent registration is thread-safe).
 *   - Each worker runs its own kqueue loop over non-blocking sockets. HTTP/1.1
 *     requests are parsed with picohttpparser (zero-copy, incremental), bodies are
 *     framed by Content-Length, keep-alive and pipelining are supported.
 *   - JSON is parsed and generated with yyjson.
 *   - Backpressure: while a connection has unsent output, its read filter is disabled
 *     and no further pipelined requests are processed until the output drains.
 * Shared state: the dataset (read-only), the strategy store (mutex), positions
 * (mutex), and the order-id counter (C11 atomic).
 */
#include <arpa/inet.h>
#include <inttypes.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

#include <yyjson.h>

#include "backtest_core.h"
#include "common.h"
#include "netutil.h"
#include "vendor/picohttpparser/picohttpparser.h"

#define DATASET_BARS 10000
#define MAX_HEADERS 64
#define MAX_HEADER_BYTES (64 * 1024)
#define MAX_BODY_BYTES (1024 * 1024)
#define READ_CHUNK (64 * 1024)
#define EVENT_BATCH 256

/* ======================================================================== */
/* Shared application state                                                 */
/* ======================================================================== */

static Dataset g_ds;

typedef struct {
    int64_t id;
    char *name;
    int fast, slow;
    double threshold;
} Strategy;

static struct {
    pthread_mutex_t mu;
    Strategy *items;
    size_t len, cap;
    int64_t next_id;
} g_strategies = {.mu = PTHREAD_MUTEX_INITIALIZER, .next_id = 1};

/* symbol -> position (int64), separate chaining, guarded by one mutex */
typedef struct PosEntry {
    struct PosEntry *next;
    int64_t qty;
    size_t len;
    char sym[];
} PosEntry;

#define POS_BUCKETS 1024
static struct {
    pthread_mutex_t mu;
    PosEntry *buckets[POS_BUCKETS];
} g_positions = {.mu = PTHREAD_MUTEX_INITIALIZER};

static atomic_int_fast64_t g_next_order_id = 1;

static uint32_t hash_bytes(const char *s, size_t n) {
    return fnv1a32_update(FNV_OFFSET, (const uint8_t *)s, n);
}

/* Adds delta to the position of sym (creating it at 0) and returns the new value. */
static int64_t position_add(const char *sym, size_t len, int64_t delta) {
    uint32_t b = hash_bytes(sym, len) % POS_BUCKETS;
    pthread_mutex_lock(&g_positions.mu);
    PosEntry *e = g_positions.buckets[b];
    while (e && !(e->len == len && memcmp(e->sym, sym, len) == 0)) e = e->next;
    if (!e && delta != 0) {
        e = xmalloc(sizeof *e + len);
        memcpy(e->sym, sym, len);
        e->len = len;
        e->qty = 0;
        e->next = g_positions.buckets[b];
        g_positions.buckets[b] = e;
    }
    int64_t result = 0;
    if (e) {
        e->qty += delta;
        result = e->qty;
    }
    pthread_mutex_unlock(&g_positions.mu);
    return result;
}

static int64_t strategy_store(const char *name, size_t name_len, int fast, int slow, double th) {
    char *copy = xmalloc(name_len + 1);
    memcpy(copy, name, name_len);
    copy[name_len] = '\0';
    pthread_mutex_lock(&g_strategies.mu);
    if (g_strategies.len == g_strategies.cap) {
        g_strategies.cap = g_strategies.cap ? g_strategies.cap * 2 : 1024;
        g_strategies.items = xrealloc(g_strategies.items, g_strategies.cap * sizeof(Strategy));
    }
    int64_t id = g_strategies.next_id++;
    g_strategies.items[g_strategies.len++] = (Strategy){id, copy, fast, slow, th};
    pthread_mutex_unlock(&g_strategies.mu);
    return id;
}

/* ======================================================================== */
/* Output buffer                                                            */
/* ======================================================================== */

typedef struct {
    char *data;
    size_t len, cap;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra) cap *= 2;
    b->data = xrealloc(b->data, cap);
    b->cap = cap;
}

static void buf_append(Buf *b, const void *p, size_t n) {
    buf_reserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

/* ======================================================================== */
/* Responses                                                                */
/* ======================================================================== */

typedef struct {
    int status;
    char *body;      /* heap (yyjson writer / malloc) or NULL when using static_body */
    const char *static_body;
    size_t body_len;
} Response;

static const char *status_text(int code) {
    switch (code) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    default: return "Internal Server Error";
    }
}

static Response resp_static(int status, const char *body) {
    return (Response){status, NULL, body, strlen(body)};
}

static Response resp_error(int status, const char *msg) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "error", msg);
    size_t len = 0;
    char *body = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    return (Response){status, body, NULL, len};
}

static Response resp_doc(int status, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *body = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    if (!body) return resp_static(500, "{\"error\":\"serialization failed\"}");
    return (Response){status, body, NULL, len};
}

/* ======================================================================== */
/* Request validation helpers                                               */
/* ======================================================================== */

typedef enum { FIELD_OK = 0, FIELD_MISSING, FIELD_TYPE } FieldErr;

static FieldErr get_int(yyjson_val *obj, const char *key, int64_t *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v) return FIELD_MISSING;
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return FIELD_OK;
    }
    if (yyjson_is_uint(v)) {
        uint64_t u = yyjson_get_uint(v);
        *out = u > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)u;
        return FIELD_OK;
    }
    return FIELD_TYPE;
}

static FieldErr get_num(yyjson_val *obj, const char *key, double *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v) return FIELD_MISSING;
    if (!yyjson_is_num(v)) return FIELD_TYPE;
    *out = yyjson_get_num(v);
    return FIELD_OK;
}

static FieldErr get_str(yyjson_val *obj, const char *key, const char **out, size_t *len) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v) return FIELD_MISSING;
    if (!yyjson_is_str(v)) return FIELD_TYPE;
    *out = yyjson_get_str(v);
    *len = yyjson_get_len(v);
    return FIELD_OK;
}

static size_t utf8_codepoints(const char *s, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) count++;
    return count;
}

/* Field-validation error message, written into msg. Returns false on error. */
static bool check(FieldErr e, const char *field, char *msg, size_t cap) {
    if (e == FIELD_OK) return true;
    snprintf(msg, cap, "%s: %s", field, e == FIELD_MISSING ? "missing" : "wrong type");
    return false;
}

static yyjson_doc *parse_object(const char *body, size_t len, Response *err) {
    yyjson_doc *doc = yyjson_read(body, len, 0);
    if (!doc) {
        *err = resp_error(400, "malformed JSON");
        return NULL;
    }
    if (!yyjson_is_obj(yyjson_doc_get_root(doc))) {
        yyjson_doc_free(doc);
        *err = resp_error(400, "body must be a JSON object");
        return NULL;
    }
    return doc;
}

/* Validates the shared {fast, slow, threshold} triple. */
static bool parse_params(yyjson_val *root, int *fast, int *slow, double *th, char *msg, size_t cap) {
    int64_t f, s;
    double t;
    if (!check(get_int(root, "fast", &f), "fast", msg, cap)) return false;
    if (!check(get_int(root, "slow", &s), "slow", msg, cap)) return false;
    if (!check(get_num(root, "threshold", &t), "threshold", msg, cap)) return false;
    if (f < 2 || f > 500) return snprintf(msg, cap, "fast out of range"), false;
    if (s <= f || s > 1000) return snprintf(msg, cap, "slow out of range"), false;
    if (!(t >= 0.0 && t <= 0.1)) return snprintf(msg, cap, "threshold out of range"), false;
    *fast = (int)f;
    *slow = (int)s;
    *th = t;
    return true;
}

/* ======================================================================== */
/* Handlers                                                                 */
/* ======================================================================== */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* In-place-safe URL decoding (application/x-www-form-urlencoded). Returns decoded length. */
static size_t url_decode(const char *src, size_t n, char *dst) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '+') {
            dst[o++] = ' ';
        } else if (src[i] == '%' && i + 2 < n && hexval(src[i + 1]) >= 0 && hexval(src[i + 2]) >= 0) {
            dst[o++] = (char)(hexval(src[i + 1]) * 16 + hexval(src[i + 2]));
            i += 2;
        } else {
            dst[o++] = src[i];
        }
    }
    return o;
}

static bool parse_decimal(const char *s, size_t n, int64_t *out) {
    if (n == 0 || n > 9) return false;
    int64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

static Response handle_marketdata(const char *query, size_t qlen) {
    char symbol[256];
    size_t symbol_len = 0;
    bool have_symbol = false, have_n = false, n_ok = false;
    int64_t n = 0;

    const char *p = query, *end = query + qlen;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *pair_end = amp ? amp : end;
        const char *eq = memchr(p, '=', (size_t)(pair_end - p));
        const char *key = p, *val = eq ? eq + 1 : pair_end;
        size_t klen = (size_t)((eq ? eq : pair_end) - key), vlen = (size_t)(pair_end - val);
        if (klen == 6 && memcmp(key, "symbol", 6) == 0) {
            if (vlen < sizeof symbol) {
                symbol_len = url_decode(val, vlen, symbol);
                have_symbol = symbol_len > 0;
            } else {
                have_symbol = false;
            }
        } else if (klen == 1 && key[0] == 'n') {
            char tmp[32];
            have_n = true;
            n_ok = vlen < sizeof tmp && parse_decimal(tmp, url_decode(val, vlen, tmp), &n);
        }
        p = pair_end + 1;
    }
    if (!have_symbol) return resp_error(400, "symbol: missing or invalid");
    if (!have_n || !n_ok || n < 1 || n > DATASET_BARS) return resp_error(400, "n: missing or invalid (1..10000)");

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strncpy(doc, root, "symbol", symbol, symbol_len);
    yyjson_mut_obj_add_int(doc, root, "count", n);
    yyjson_mut_val *bars = yyjson_mut_obj_add_arr(doc, root, "bars");
    for (int64_t i = 0; i < n; i++) {
        yyjson_mut_val *bar = yyjson_mut_arr_add_obj(doc, bars);
        yyjson_mut_obj_add_int(doc, bar, "i", i);
        yyjson_mut_obj_add_real(doc, bar, "o", g_ds.open[i]);
        yyjson_mut_obj_add_real(doc, bar, "h", g_ds.high[i]);
        yyjson_mut_obj_add_real(doc, bar, "l", g_ds.low[i]);
        yyjson_mut_obj_add_real(doc, bar, "c", g_ds.close[i]);
        yyjson_mut_obj_add_uint(doc, bar, "v", g_ds.volume[i]);
    }
    return resp_doc(200, doc);
}

static Response handle_strategies(const char *body, size_t len) {
    Response err;
    yyjson_doc *in = parse_object(body, len, &err);
    if (!in) return err;
    yyjson_val *root = yyjson_doc_get_root(in);
    char msg[128];
    const char *name;
    size_t name_len;
    int fast, slow;
    double th;
    if (!check(get_str(root, "name", &name, &name_len), "name", msg, sizeof msg) ||
        !parse_params(root, &fast, &slow, &th, msg, sizeof msg)) {
        yyjson_doc_free(in);
        return resp_error(400, msg);
    }
    size_t chars = utf8_codepoints(name, name_len);
    if (chars < 1 || chars > 64) {
        yyjson_doc_free(in);
        return resp_error(400, "name: length must be 1..64");
    }
    int64_t id = strategy_store(name, name_len, fast, slow, th);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *out = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, out);
    yyjson_mut_obj_add_int(doc, out, "id", id);
    yyjson_mut_obj_add_strncpy(doc, out, "name", name, name_len);
    yyjson_mut_obj_add_str(doc, out, "status", "accepted");
    yyjson_doc_free(in);
    return resp_doc(201, doc);
}

static Response handle_backtest(const char *body, size_t len) {
    Response err;
    yyjson_doc *in = parse_object(body, len, &err);
    if (!in) return err;
    yyjson_val *root = yyjson_doc_get_root(in);
    char msg[128];
    int fast, slow;
    double th;
    int64_t bars;
    bool ok = parse_params(root, &fast, &slow, &th, msg, sizeof msg) &&
              check(get_int(root, "bars", &bars), "bars", msg, sizeof msg);
    yyjson_doc_free(in);
    if (!ok) return resp_error(400, msg);
    if (bars < 100 || bars > DATASET_BARS) return resp_error(400, "bars out of range");

    Dataset view = g_ds;
    view.bars = bars;
    StrategyResult r;
    run_strategy_params(fast, slow, th, &view, &r);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *out = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, out);
    yyjson_mut_obj_add_int(doc, out, "trades", r.trades);
    yyjson_mut_obj_add_int(doc, out, "wins", r.wins);
    yyjson_mut_obj_add_int(doc, out, "losses", r.losses);
    yyjson_mut_obj_add_real(doc, out, "final_equity", r.final_equity);
    yyjson_mut_obj_add_real(doc, out, "max_dd", r.max_dd);
    return resp_doc(200, doc);
}

static Response handle_orders(const char *body, size_t len) {
    Response err;
    yyjson_doc *in = parse_object(body, len, &err);
    if (!in) return err;
    yyjson_val *root = yyjson_doc_get_root(in);
    char msg[128];
    const char *sym, *side, *type;
    size_t sym_len, side_len, type_len;
    int64_t qty;
    double limit_price = 0.0;
    bool ok = check(get_str(root, "symbol", &sym, &sym_len), "symbol", msg, sizeof msg) &&
              check(get_str(root, "side", &side, &side_len), "side", msg, sizeof msg) &&
              check(get_int(root, "qty", &qty), "qty", msg, sizeof msg) &&
              check(get_str(root, "type", &type, &type_len), "type", msg, sizeof msg);
    bool buy = false, limit = false;
    if (ok) {
        if (!strcmp(side, "buy"))
            buy = true;
        else if (strcmp(side, "sell"))
            ok = false, snprintf(msg, sizeof msg, "side must be buy or sell");
    }
    if (ok) {
        if (!strcmp(type, "limit"))
            limit = true;
        else if (strcmp(type, "market"))
            ok = false, snprintf(msg, sizeof msg, "type must be market or limit");
    }
    if (ok && (qty < 1 || qty > 1000000)) ok = false, snprintf(msg, sizeof msg, "qty out of range");
    if (ok && sym_len == 0) ok = false, snprintf(msg, sizeof msg, "symbol must not be empty");
    if (ok && limit) ok = check(get_num(root, "limit_price", &limit_price), "limit_price", msg, sizeof msg);
    if (!ok) {
        yyjson_doc_free(in);
        return resp_error(400, msg);
    }

    const double mark = g_ds.close[DATASET_BARS - 1];
    const double fill = buy ? mark * (1.0 + BT_SLIP) : mark * (1.0 - BT_SLIP);
    const bool resting = limit && (buy ? limit_price < fill : limit_price > fill);
    const int64_t order_id = atomic_fetch_add_explicit(&g_next_order_id, 1, memory_order_relaxed);
    double fee = 0.0;
    int64_t position;
    if (resting) {
        position = position_add(sym, sym_len, 0);
    } else {
        fee = (double)qty * fill * BT_FEE;
        position = position_add(sym, sym_len, buy ? qty : -qty);
    }
    yyjson_doc_free(in);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *out = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, out);
    yyjson_mut_obj_add_int(doc, out, "order_id", order_id);
    yyjson_mut_obj_add_str(doc, out, "status", resting ? "resting" : "filled");
    if (resting) {
        yyjson_mut_obj_add_null(doc, out, "fill_price");
        yyjson_mut_obj_add_null(doc, out, "fee");
    } else {
        yyjson_mut_obj_add_real(doc, out, "fill_price", fill);
        yyjson_mut_obj_add_real(doc, out, "fee", fee);
    }
    yyjson_mut_obj_add_int(doc, out, "position", position);
    return resp_doc(200, doc);
}

/* ---- POST /jobs (SPEC 6.3): in-process, V2 mechanism (pthreads + atomic task counter) ---- */

static int g_threads = 1;

/* Datasets cached per (name, bars), generated on first use, never freed. */
#define DS_CACHE 16
static struct { char name[32]; int64_t bars; Dataset ds; } g_dscache[DS_CACHE];
static int g_dscache_n;
static pthread_mutex_t g_dscache_mu = PTHREAD_MUTEX_INITIALIZER;

static const Dataset *dataset_cached(const char *name, size_t nlen, int64_t bars) {
    if (nlen >= sizeof g_dscache[0].name) return NULL;
    const Dataset *res = NULL;
    pthread_mutex_lock(&g_dscache_mu);
    for (int i = 0; i < g_dscache_n && !res; i++)
        if (g_dscache[i].bars == bars && strlen(g_dscache[i].name) == nlen && !memcmp(g_dscache[i].name, name, nlen)) res = &g_dscache[i].ds;
    if (!res && g_dscache_n < DS_CACHE) {
        int i = g_dscache_n;
        memcpy(g_dscache[i].name, name, nlen);
        g_dscache[i].name[nlen] = 0;
        g_dscache[i].bars = bars;
        if (dataset_generate(&g_dscache[i].ds, g_dscache[i].name, bars) == 0) {
            g_dscache_n++;
            res = &g_dscache[i].ds;
        }
    }
    pthread_mutex_unlock(&g_dscache_mu);
    return res;
}

typedef struct {
    const Dataset *ds;
    int64_t strategies, chunk, tasks;
    StrategyResult *results;
    atomic_int_fast64_t next_task;
    atomic_int_fast64_t compute_ns;
} Job;

static void *job_worker(void *arg) {
    Job *j = arg;
    for (;;) {
        int64_t t = atomic_fetch_add_explicit(&j->next_task, 1, memory_order_relaxed);
        if (t >= j->tasks) return NULL;
        int64_t t0 = now_ns(), end = (t + 1) * j->chunk;
        if (end > j->strategies) end = j->strategies;
        for (int64_t s = t * j->chunk; s < end; s++) run_strategy(s, j->ds, &j->results[s]);
        atomic_fetch_add_explicit(&j->compute_ns, now_ns() - t0, memory_order_relaxed);
    }
}

static Response handle_jobs(const char *body, size_t len) {
    Response err;
    yyjson_doc *in = parse_object(body, len, &err);
    if (!in) return err;
    yyjson_val *root = yyjson_doc_get_root(in);
    char msg[128];
    int64_t strategies, bars, chunk;
    const char *dsname = "default";
    size_t dslen = 7;
    yyjson_val *ship = yyjson_obj_get(root, "ship_data"); /* optional; in-process has nothing to ship */
    bool ok = check(get_int(root, "strategies", &strategies), "strategies", msg, sizeof msg) &&
              check(get_int(root, "bars", &bars), "bars", msg, sizeof msg) &&
              check(get_int(root, "chunk", &chunk), "chunk", msg, sizeof msg);
    if (ok && yyjson_obj_get(root, "dataset")) ok = check(get_str(root, "dataset", &dsname, &dslen), "dataset", msg, sizeof msg);
    if (ok && ship && !yyjson_is_bool(ship)) ok = check(FIELD_TYPE, "ship_data", msg, sizeof msg);
    const Dataset *ds = NULL;
    if (ok && (strategies < 1 || strategies > 1000000)) ok = false, snprintf(msg, sizeof msg, "strategies out of range");
    if (ok && (bars < 100 || bars > 5000000)) ok = false, snprintf(msg, sizeof msg, "bars out of range");
    if (ok && chunk < 1) ok = false, snprintf(msg, sizeof msg, "chunk out of range");
    if (ok && !(ds = dataset_cached(dsname, dslen, bars))) ok = false, snprintf(msg, sizeof msg, "unknown dataset");
    yyjson_doc_free(in);
    if (!ok) return resp_error(400, msg);

    int64_t t0 = now_ns();
    Job j = {.ds = ds, .strategies = strategies, .chunk = chunk, .tasks = (strategies + chunk - 1) / chunk};
    j.results = xmalloc((size_t)strategies * sizeof(StrategyResult));
    atomic_init(&j.next_task, 0);
    atomic_init(&j.compute_ns, 0);
    int64_t nt = g_threads < j.tasks ? g_threads : j.tasks;
    pthread_t *th = xmalloc((size_t)nt * sizeof(pthread_t));
    int64_t started = 0;
    while (started < nt && pthread_create(&th[started], NULL, job_worker, &j) == 0) started++;
    if (started == 0) job_worker(&j); /* could not spawn: compute on this thread */
    for (int64_t i = 0; i < started; i++) pthread_join(th[i], NULL);
    xfree(th);
    Aggregate agg = aggregate(j.results, strategies);
    int64_t elapsed = now_ns() - t0;
    xfree(j.results);

    char eq[64], bits[24];
    snprintf(eq, sizeof eq, "%.6f", agg.sum_equity);
    snprintf(bits, sizeof bits, "%016" PRIx64, f64_bits(agg.sum_equity));
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *out = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, out);
    yyjson_mut_obj_add_int(doc, out, "total_trades", agg.total_trades);
    yyjson_mut_obj_add_strcpy(doc, out, "sum_equity", eq);
    yyjson_mut_obj_add_strcpy(doc, out, "sum_equity_bits", bits);
    yyjson_mut_obj_add_uint(doc, out, "strategies_hash", agg.strategies_hash);
    yyjson_mut_obj_add_int(doc, out, "tasks", j.tasks);
    yyjson_mut_obj_add_int(doc, out, "elapsed_ns", elapsed);
    yyjson_mut_obj_add_int(doc, out, "worker_compute_ns_sum", (int64_t)atomic_load(&j.compute_ns));
    yyjson_mut_obj_add_int(doc, out, "retries", 0);
    return resp_doc(200, doc);
}

static bool str_eq(const char *s, size_t n, const char *lit) {
    size_t m = strlen(lit);
    return n == m && memcmp(s, lit, m) == 0;
}

static Response route(const char *method, size_t mlen, const char *target, size_t tlen, const char *body,
                      size_t blen) {
    const char *q = memchr(target, '?', tlen);
    size_t plen = q ? (size_t)(q - target) : tlen;
    const char *query = q ? q + 1 : target + tlen;
    size_t qlen = q ? tlen - plen - 1 : 0;

    if (str_eq(method, mlen, "GET")) {
        if (str_eq(target, plen, "/health")) return resp_static(200, "{\"status\":\"ok\"}");
        if (str_eq(target, plen, "/marketdata")) return handle_marketdata(query, qlen);
    } else if (str_eq(method, mlen, "POST")) {
        if (str_eq(target, plen, "/strategies")) return handle_strategies(body, blen);
        if (str_eq(target, plen, "/backtest")) return handle_backtest(body, blen);
        if (str_eq(target, plen, "/orders")) return handle_orders(body, blen);
        if (str_eq(target, plen, "/jobs")) return handle_jobs(body, blen);
    }
    return resp_static(404, "{\"error\":\"not found\"}");
}

/* ======================================================================== */
/* Connections and the event loop                                           */
/* ======================================================================== */

typedef struct Conn {
    int fd;
    bool closed;
    bool reading;       /* EVFILT_READ enabled */
    bool writing;       /* EVFILT_WRITE enabled */
    bool close_after;   /* close once output drains */
    bool sent_continue; /* "100 Continue" sent for the current request */
    Buf in;
    size_t in_off; /* start of the first unprocessed request in `in` */
    Buf out;
    size_t out_off;
    struct Conn *next_free;
} Conn;

typedef struct {
    int kq;
    pthread_t thread;
    Conn *graveyard; /* conns closed during the current event batch, freed after it */
} Worker;

static void kq_set(int kq, int fd, int16_t filter, uint16_t flags, void *udata) {
    struct kevent ev;
    EV_SET(&ev, fd, filter, flags, 0, 0, udata);
    kevent(kq, &ev, 1, NULL, 0, NULL);
}

static void conn_close(Worker *w, Conn *c) {
    if (c->closed) return;
    c->closed = true;
    close(c->fd); /* also removes its kevents */
    c->next_free = w->graveyard;
    w->graveyard = c;
}

static void conn_free(Conn *c) {
    xfree(c->in.data);
    xfree(c->out.data);
    xfree(c);
}

static void append_response(Conn *c, const Response *r, bool keep_alive, int minor_version) {
    char head[256];
    const char *conn_hdr = !keep_alive ? "Connection: close\r\n"
                           : minor_version == 0 ? "Connection: keep-alive\r\n"
                                                : "";
    int hlen = snprintf(head, sizeof head,
                        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n%s\r\n",
                        r->status, status_text(r->status), r->body_len, conn_hdr);
    buf_reserve(&c->out, (size_t)hlen + r->body_len);
    buf_append(&c->out, head, (size_t)hlen);
    buf_append(&c->out, r->body ? r->body : r->static_body, r->body_len);
    free(r->body); /* allocated by yyjson's default (libc) allocator */
}

static void send_simple_and_close(Conn *c, int status, const char *msg) {
    Response r = resp_error(status, msg);
    append_response(c, &r, false, 1);
    c->close_after = true;
}

static bool header_has_token(const struct phr_header *h, const char *token) {
    size_t n = strlen(token);
    for (size_t i = 0; i + n <= h->value_len; i++)
        if (strncasecmp(h->value + i, token, n) == 0) return true;
    return false;
}

/* Parses and handles every complete request in the input buffer. */
static void process_input(Conn *c) {
    while (!c->close_after && c->in_off < c->in.len) {
        const char *method, *path;
        size_t mlen, plen, nh = MAX_HEADERS;
        int minor;
        struct phr_header hdrs[MAX_HEADERS];
        const char *start = c->in.data + c->in_off;
        size_t avail = c->in.len - c->in_off;
        int hl = phr_parse_request(start, avail, &method, &mlen, &path, &plen, &minor, hdrs, &nh, 0);
        if (hl == -2) {
            if (avail > MAX_HEADER_BYTES) send_simple_and_close(c, 431, "headers too large");
            break;
        }
        if (hl < 0) {
            send_simple_and_close(c, 400, "malformed request");
            break;
        }
        size_t content_length = 0;
        bool keep_alive = minor >= 1, expect_continue = false;
        for (size_t i = 0; i < nh; i++) {
            const struct phr_header *h = &hdrs[i];
            if (h->name_len == 14 && strncasecmp(h->name, "content-length", 14) == 0) {
                int64_t v;
                if (!parse_decimal(h->value, h->value_len, &v)) {
                    send_simple_and_close(c, h->value_len > 9 ? 413 : 400, "bad content-length");
                    return;
                }
                content_length = (size_t)v;
            } else if (h->name_len == 17 && strncasecmp(h->name, "transfer-encoding", 17) == 0) {
                send_simple_and_close(c, 400, "chunked bodies are not supported; send Content-Length");
                return;
            } else if (h->name_len == 10 && strncasecmp(h->name, "connection", 10) == 0) {
                if (header_has_token(h, "close")) keep_alive = false;
                if (header_has_token(h, "keep-alive")) keep_alive = true;
            } else if (h->name_len == 6 && strncasecmp(h->name, "expect", 6) == 0) {
                expect_continue = header_has_token(h, "100-continue");
            }
        }
        if (content_length > MAX_BODY_BYTES) {
            send_simple_and_close(c, 413, "body too large");
            return;
        }
        if (avail < (size_t)hl + content_length) {
            if (expect_continue && !c->sent_continue) {
                static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                buf_append(&c->out, cont, sizeof cont - 1);
                c->sent_continue = true;
            }
            break; /* wait for the rest of the body */
        }
        Response r = route(method, mlen, path, plen, start + hl, content_length);
        append_response(c, &r, keep_alive, minor);
        c->sent_continue = false;
        c->in_off += (size_t)hl + content_length;
        if (!keep_alive) c->close_after = true;
    }
    /* compact the input buffer */
    if (c->in_off == c->in.len) {
        c->in.len = c->in_off = 0;
    } else if (c->in_off > 0 && c->in_off >= c->in.len / 2) {
        memmove(c->in.data, c->in.data + c->in_off, c->in.len - c->in_off);
        c->in.len -= c->in_off;
        c->in_off = 0;
    }
}

/* Writes pending output. Returns false if the connection was closed. */
static bool flush_output(Worker *w, Conn *c) {
    while (c->out_off < c->out.len) {
        ssize_t n = write(c->fd, c->out.data + c->out_off, c->out.len - c->out_off);
        if (n > 0) {
            c->out_off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == EAGAIN) {
            if (!c->writing) {
                kq_set(w->kq, c->fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, c);
                c->writing = true;
            }
            if (c->reading) { /* backpressure: stop reading until output drains */
                kq_set(w->kq, c->fd, EVFILT_READ, EV_DISABLE, c);
                c->reading = false;
            }
            return true;
        } else {
            conn_close(w, c);
            return false;
        }
    }
    c->out.len = c->out_off = 0;
    if (c->writing) {
        kq_set(w->kq, c->fd, EVFILT_WRITE, EV_DISABLE, c);
        c->writing = false;
    }
    if (c->close_after) {
        conn_close(w, c);
        return false;
    }
    if (!c->reading) {
        kq_set(w->kq, c->fd, EVFILT_READ, EV_ENABLE, c);
        c->reading = true;
    }
    return true;
}

/* Handles every complete buffered request (pipelined responses are queued in
 * order), then writes as much output as the socket accepts. */
static void serve(Worker *w, Conn *c) {
    process_input(c);
    flush_output(w, c);
}

static void on_readable(Worker *w, Conn *c) {
    bool eof = false;
    for (;;) {
        buf_reserve(&c->in, READ_CHUNK);
        size_t space = c->in.cap - c->in.len;
        ssize_t n = read(c->fd, c->in.data + c->in.len, space);
        if (n > 0) {
            c->in.len += (size_t)n;
            if ((size_t)n < space) break; /* short read: socket drained */
            if (c->in.len - c->in_off > MAX_HEADER_BYTES + MAX_BODY_BYTES) break;
        } else if (n == 0) {
            eof = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN) {
            break;
        } else {
            conn_close(w, c);
            return;
        }
    }
    serve(w, c);
    if (eof && !c->closed) {
        /* peer half-closed: finish what is queued, then close */
        c->close_after = true;
        if (c->out.len == 0) conn_close(w, c);
    }
}

static void *worker_main(void *arg) {
    Worker *w = arg;
    struct kevent evs[EVENT_BATCH];
    for (;;) {
        int n = kevent(w->kq, NULL, 0, evs, EVENT_BATCH, NULL);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("kevent");
            exit(1);
        }
        for (int i = 0; i < n; i++) {
            Conn *c = evs[i].udata;
            if (c->closed) continue;
            if (evs[i].flags & EV_ERROR) {
                conn_close(w, c);
            } else if (evs[i].filter == EVFILT_READ) {
                on_readable(w, c);
            } else if (evs[i].filter == EVFILT_WRITE) {
                flush_output(w, c);
            }
        }
        while (w->graveyard) {
            Conn *c = w->graveyard;
            w->graveyard = c->next_free;
            conn_free(c);
        }
    }
    return NULL;
}

/* ======================================================================== */
/* main                                                                     */
/* ======================================================================== */

int main(int argc, char **argv) {
    int port = 8101;
    int threads = default_thread_count();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
            threads = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: httpserver [--port P] [--threads T]\n");
            return 1;
        }
    }
    if (port <= 0 || port > 65535 || threads < 1) {
        fprintf(stderr, "invalid --port or --threads\n");
        return 1;
    }
    g_threads = threads;
    signal(SIGPIPE, SIG_IGN);
    raise_fd_limit();

    if (dataset_generate(&g_ds, "default", DATASET_BARS) != 0) return 1;

    int lfd = listen_tcp(port, true);
    if (lfd < 0) return 1;

    Worker *workers = xcalloc((size_t)threads, sizeof(Worker));
    for (int i = 0; i < threads; i++) {
        workers[i].kq = kqueue();
        if (workers[i].kq < 0 || pthread_create(&workers[i].thread, NULL, worker_main, &workers[i]) != 0) {
            perror("worker");
            return 1;
        }
    }
    printf("READY %d\n", port);
    fflush(stdout);

    for (unsigned next = 0;; next = (next + 1) % (unsigned)threads) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE) {
                usleep(1000);
                continue;
            }
            perror("accept");
            continue;
        }
        set_nonblocking(fd);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        Conn *c = xcalloc(1, sizeof *c);
        c->fd = fd;
        c->reading = true;
        kq_set(workers[next].kq, fd, EVFILT_READ, EV_ADD | EV_ENABLE, c);
    }
}
