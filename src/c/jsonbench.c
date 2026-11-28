/* V3 JSON benchmark (SPEC.md section 5.3) using yyjson.
 *
 * usage: jsonbench [--test] [--dir expected/json]
 *
 * parse     = yyjson_read + decode into typed C structs with full validation
 *             (presence + JSON type of every required field, enum values).
 * serialize = build a yyjson mutable document from the typed struct and write it.
 * Strings and arrays of the typed structs live in an arena that is rewound per
 * iteration; yyjson gets a counting allocator, so alloc_count/alloc_bytes cover
 * every heap allocation (yyjson documents, writer buffers, arena chunks).
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

#include "common.h"

/* ======================================================================== */
/* Counting allocator for yyjson                                            */
/* ======================================================================== */

static void *alc_malloc(void *ctx, size_t size) {
    (void)ctx;
    return xmalloc(size);
}
static void *alc_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)ctx;
    (void)old_size;
    return xrealloc(ptr, size);
}
static void alc_free(void *ctx, void *ptr) {
    (void)ctx;
    xfree(ptr);
}
static const yyjson_alc ALC = {alc_malloc, alc_realloc, alc_free, NULL};

/* ======================================================================== */
/* Arena: bump allocator over a list of chunks, rewound (not freed) per op   */
/* ======================================================================== */

typedef struct Chunk {
    struct Chunk *next;
    size_t cap, used;
    _Alignas(16) unsigned char data[];
} Chunk;

typedef struct {
    Chunk *head; /* first chunk */
    Chunk *cur;
} Arena;

#define ARENA_CHUNK (256 * 1024)

static void *arena_alloc(Arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    for (;;) {
        if (a->cur && a->cur->used + n <= a->cur->cap) {
            void *p = a->cur->data + a->cur->used;
            a->cur->used += n;
            return p;
        }
        if (a->cur && a->cur->next) { /* reuse a chunk kept from an earlier op */
            a->cur = a->cur->next;
            a->cur->used = 0;
            continue;
        }
        size_t cap = n > ARENA_CHUNK ? n : ARENA_CHUNK;
        Chunk *c = xmalloc(sizeof(Chunk) + cap);
        c->next = NULL;
        c->cap = cap;
        c->used = 0;
        if (a->cur)
            a->cur->next = c;
        else
            a->head = c;
        a->cur = c;
    }
}

static void arena_reset(Arena *a) {
    a->cur = a->head;
    if (a->cur) a->cur->used = 0;
}

static void arena_free(Arena *a) {
    for (Chunk *c = a->head; c;) {
        Chunk *n = c->next;
        xfree(c);
        c = n;
    }
    a->head = a->cur = NULL;
}

/* ======================================================================== */
/* Typed structures (expected/json/SCHEMA.md)                               */
/* ======================================================================== */

typedef struct {
    const char *ptr;
    size_t len;
} Str;

typedef enum { SIDE_BUY, SIDE_SELL } Side;

typedef struct {
    int64_t seq, ts;
    Str sym;
    double px;
    int64_t qty;
    Side side;
    Str venue;
} Tick;

typedef struct {
    double px;
    int64_t qty, orders;
} Level;

typedef struct {
    Str sym;
    int64_t ts, seq;
    Level *bids, *asks;
    size_t n_bids, n_asks;
} BookSnapshot;

typedef struct {
    int64_t t;
    double o, h, l, c;
    int64_t v;
} Bar;

typedef struct {
    Str symbol, interval;
    Bar *bars;
    size_t n_bars;
} BarSeries;

typedef struct {
    double px;
    int64_t qty, ts;
} Lot;

typedef struct {
    double delta, gamma, vega, theta;
} Greeks;

typedef struct {
    Str sym;
    int64_t qty;
    double avg_px;
    Lot *lots;
    size_t n_lots;
    Greeks greeks;
    Str *tags;
    size_t n_tags;
} Position;

typedef struct {
    Str id, currency;
    Position *positions;
    size_t n_positions;
    double max_notional;
    int64_t max_pos;
} Account;

typedef struct {
    Str portfolio_id;
    int64_t as_of;
    Account *accounts;
    size_t n_accounts;
    Str source;
    int64_t version;
    bool intraday, stale;
} Portfolio;

/* ======================================================================== */
/* Decoding with validation                                                 */
/* ======================================================================== */

/* Each getter returns false if the field is missing or has the wrong JSON type. */

static bool d_int(yyjson_val *obj, const char *key, int64_t *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return true;
    }
    if (yyjson_is_uint(v) && yyjson_get_uint(v) <= (uint64_t)INT64_MAX) {
        *out = (int64_t)yyjson_get_uint(v);
        return true;
    }
    return false;
}

static bool d_num(yyjson_val *obj, const char *key, double *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!yyjson_is_num(v)) return false;
    *out = yyjson_get_num(v);
    return true;
}

static bool d_bool(yyjson_val *obj, const char *key, bool *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!yyjson_is_bool(v)) return false;
    *out = yyjson_get_bool(v);
    return true;
}

/* Copies the string into the arena so the typed value outlives the yyjson doc. */
static bool d_str(Arena *a, yyjson_val *obj, const char *key, Str *out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) return false;
    size_t len = yyjson_get_len(v);
    char *p = arena_alloc(a, len + 1);
    memcpy(p, yyjson_get_str(v), len + 1);
    out->ptr = p;
    out->len = len;
    return true;
}

static yyjson_val *d_arr(yyjson_val *obj, const char *key) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_arr(v) ? v : NULL;
}

static yyjson_val *d_obj(yyjson_val *obj, const char *key) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_obj(v) ? v : NULL;
}

static bool decode_tick(Arena *a, yyjson_val *o, Tick *t) {
    if (!yyjson_is_obj(o)) return false;
    Str side;
    if (!(d_int(o, "seq", &t->seq) && d_int(o, "ts", &t->ts) && d_str(a, o, "sym", &t->sym) &&
          d_num(o, "px", &t->px) && d_int(o, "qty", &t->qty) && d_str(a, o, "side", &side) &&
          d_str(a, o, "venue", &t->venue)))
        return false;
    if (side.len == 3 && memcmp(side.ptr, "buy", 3) == 0)
        t->side = SIDE_BUY;
    else if (side.len == 4 && memcmp(side.ptr, "sell", 4) == 0)
        t->side = SIDE_SELL;
    else
        return false;
    return true;
}

static bool decode_levels(Arena *a, yyjson_val *arr, Level **out, size_t *n) {
    if (!arr) return false;
    *n = yyjson_arr_size(arr);
    Level *lv = arena_alloc(a, *n * sizeof(Level));
    size_t i, max;
    yyjson_val *e;
    yyjson_arr_foreach(arr, i, max, e) {
        if (!yyjson_is_obj(e) || !d_num(e, "px", &lv[i].px) || !d_int(e, "qty", &lv[i].qty) ||
            !d_int(e, "orders", &lv[i].orders))
            return false;
    }
    *out = lv;
    return true;
}

static bool decode_book(Arena *a, yyjson_val *o, BookSnapshot *b) {
    return yyjson_is_obj(o) && d_str(a, o, "sym", &b->sym) && d_int(o, "ts", &b->ts) && d_int(o, "seq", &b->seq) &&
           decode_levels(a, d_arr(o, "bids"), &b->bids, &b->n_bids) &&
           decode_levels(a, d_arr(o, "asks"), &b->asks, &b->n_asks);
}

static bool decode_bars(Arena *a, yyjson_val *o, BarSeries *s) {
    if (!yyjson_is_obj(o) || !d_str(a, o, "symbol", &s->symbol) || !d_str(a, o, "interval", &s->interval))
        return false;
    yyjson_val *arr = d_arr(o, "bars");
    if (!arr) return false;
    s->n_bars = yyjson_arr_size(arr);
    s->bars = arena_alloc(a, s->n_bars * sizeof(Bar));
    size_t i, max;
    yyjson_val *e;
    yyjson_arr_foreach(arr, i, max, e) {
        Bar *b = &s->bars[i];
        if (!yyjson_is_obj(e) || !d_int(e, "t", &b->t) || !d_num(e, "o", &b->o) || !d_num(e, "h", &b->h) ||
            !d_num(e, "l", &b->l) || !d_num(e, "c", &b->c) || !d_int(e, "v", &b->v))
            return false;
    }
    return true;
}

static bool decode_position(Arena *a, yyjson_val *o, Position *p) {
    if (!yyjson_is_obj(o) || !d_str(a, o, "sym", &p->sym) || !d_int(o, "qty", &p->qty) ||
        !d_num(o, "avg_px", &p->avg_px))
        return false;
    yyjson_val *lots = d_arr(o, "lots"), *greeks = d_obj(o, "greeks"), *tags = d_arr(o, "tags");
    if (!lots || !greeks || !tags) return false;

    p->n_lots = yyjson_arr_size(lots);
    p->lots = arena_alloc(a, p->n_lots * sizeof(Lot));
    size_t i, max;
    yyjson_val *e;
    yyjson_arr_foreach(lots, i, max, e) {
        Lot *l = &p->lots[i];
        if (!yyjson_is_obj(e) || !d_num(e, "px", &l->px) || !d_int(e, "qty", &l->qty) || !d_int(e, "ts", &l->ts))
            return false;
    }
    Greeks *g = &p->greeks;
    if (!d_num(greeks, "delta", &g->delta) || !d_num(greeks, "gamma", &g->gamma) ||
        !d_num(greeks, "vega", &g->vega) || !d_num(greeks, "theta", &g->theta))
        return false;

    p->n_tags = yyjson_arr_size(tags);
    p->tags = arena_alloc(a, p->n_tags * sizeof(Str));
    yyjson_arr_foreach(tags, i, max, e) {
        if (!yyjson_is_str(e)) return false;
        size_t len = yyjson_get_len(e);
        char *s = arena_alloc(a, len + 1);
        memcpy(s, yyjson_get_str(e), len + 1);
        p->tags[i] = (Str){s, len};
    }
    return true;
}

static bool decode_account(Arena *a, yyjson_val *o, Account *acc) {
    if (!yyjson_is_obj(o) || !d_str(a, o, "id", &acc->id) || !d_str(a, o, "currency", &acc->currency)) return false;
    yyjson_val *positions = d_arr(o, "positions"), *limits = d_obj(o, "limits");
    if (!positions || !limits || !d_num(limits, "max_notional", &acc->max_notional) ||
        !d_int(limits, "max_pos", &acc->max_pos))
        return false;
    acc->n_positions = yyjson_arr_size(positions);
    acc->positions = arena_alloc(a, acc->n_positions * sizeof(Position));
    size_t i, max;
    yyjson_val *e;
    yyjson_arr_foreach(positions, i, max, e) {
        if (!decode_position(a, e, &acc->positions[i])) return false;
    }
    return true;
}

static bool decode_portfolio(Arena *a, yyjson_val *o, Portfolio *pf) {
    if (!yyjson_is_obj(o) || !d_str(a, o, "portfolio_id", &pf->portfolio_id) || !d_int(o, "as_of", &pf->as_of))
        return false;
    yyjson_val *accounts = d_arr(o, "accounts"), *meta = d_obj(o, "meta");
    if (!accounts || !meta) return false;
    yyjson_val *flags = d_obj(meta, "flags");
    if (!flags || !d_str(a, meta, "source", &pf->source) || !d_int(meta, "version", &pf->version) ||
        !d_bool(flags, "intraday", &pf->intraday) || !d_bool(flags, "stale", &pf->stale))
        return false;
    pf->n_accounts = yyjson_arr_size(accounts);
    pf->accounts = arena_alloc(a, pf->n_accounts * sizeof(Account));
    size_t i, max;
    yyjson_val *e;
    yyjson_arr_foreach(accounts, i, max, e) {
        if (!decode_account(a, e, &pf->accounts[i])) return false;
    }
    return true;
}

/* ======================================================================== */
/* Encoding                                                                 */
/* ======================================================================== */

#define M_STR(doc, obj, key, s) yyjson_mut_obj_add_strn(doc, obj, key, (s).ptr, (s).len)

static yyjson_mut_val *encode_tick(yyjson_mut_doc *d, const Tick *t) {
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_int(d, o, "seq", t->seq);
    yyjson_mut_obj_add_int(d, o, "ts", t->ts);
    M_STR(d, o, "sym", t->sym);
    yyjson_mut_obj_add_real(d, o, "px", t->px);
    yyjson_mut_obj_add_int(d, o, "qty", t->qty);
    yyjson_mut_obj_add_str(d, o, "side", t->side == SIDE_BUY ? "buy" : "sell");
    M_STR(d, o, "venue", t->venue);
    return o;
}

static yyjson_mut_val *encode_levels(yyjson_mut_doc *d, const Level *lv, size_t n) {
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    for (size_t i = 0; i < n; i++) {
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(d, arr);
        yyjson_mut_obj_add_real(d, o, "px", lv[i].px);
        yyjson_mut_obj_add_int(d, o, "qty", lv[i].qty);
        yyjson_mut_obj_add_int(d, o, "orders", lv[i].orders);
    }
    return arr;
}

static yyjson_mut_val *encode_book(yyjson_mut_doc *d, const BookSnapshot *b) {
    yyjson_mut_val *o = yyjson_mut_obj(d);
    M_STR(d, o, "sym", b->sym);
    yyjson_mut_obj_add_int(d, o, "ts", b->ts);
    yyjson_mut_obj_add_int(d, o, "seq", b->seq);
    yyjson_mut_obj_add_val(d, o, "bids", encode_levels(d, b->bids, b->n_bids));
    yyjson_mut_obj_add_val(d, o, "asks", encode_levels(d, b->asks, b->n_asks));
    return o;
}

static yyjson_mut_val *encode_bars(yyjson_mut_doc *d, const BarSeries *s) {
    yyjson_mut_val *o = yyjson_mut_obj(d);
    M_STR(d, o, "symbol", s->symbol);
    M_STR(d, o, "interval", s->interval);
    yyjson_mut_val *arr = yyjson_mut_obj_add_arr(d, o, "bars");
    for (size_t i = 0; i < s->n_bars; i++) {
        const Bar *b = &s->bars[i];
        yyjson_mut_val *e = yyjson_mut_arr_add_obj(d, arr);
        yyjson_mut_obj_add_int(d, e, "t", b->t);
        yyjson_mut_obj_add_real(d, e, "o", b->o);
        yyjson_mut_obj_add_real(d, e, "h", b->h);
        yyjson_mut_obj_add_real(d, e, "l", b->l);
        yyjson_mut_obj_add_real(d, e, "c", b->c);
        yyjson_mut_obj_add_int(d, e, "v", b->v);
    }
    return o;
}

static yyjson_mut_val *encode_portfolio(yyjson_mut_doc *d, const Portfolio *pf) {
    yyjson_mut_val *o = yyjson_mut_obj(d);
    M_STR(d, o, "portfolio_id", pf->portfolio_id);
    yyjson_mut_obj_add_int(d, o, "as_of", pf->as_of);
    yyjson_mut_val *accounts = yyjson_mut_obj_add_arr(d, o, "accounts");
    for (size_t i = 0; i < pf->n_accounts; i++) {
        const Account *acc = &pf->accounts[i];
        yyjson_mut_val *ao = yyjson_mut_arr_add_obj(d, accounts);
        M_STR(d, ao, "id", acc->id);
        M_STR(d, ao, "currency", acc->currency);
        yyjson_mut_val *positions = yyjson_mut_obj_add_arr(d, ao, "positions");
        for (size_t j = 0; j < acc->n_positions; j++) {
            const Position *p = &acc->positions[j];
            yyjson_mut_val *po = yyjson_mut_arr_add_obj(d, positions);
            M_STR(d, po, "sym", p->sym);
            yyjson_mut_obj_add_int(d, po, "qty", p->qty);
            yyjson_mut_obj_add_real(d, po, "avg_px", p->avg_px);
            yyjson_mut_val *lots = yyjson_mut_obj_add_arr(d, po, "lots");
            for (size_t k = 0; k < p->n_lots; k++) {
                yyjson_mut_val *lo = yyjson_mut_arr_add_obj(d, lots);
                yyjson_mut_obj_add_real(d, lo, "px", p->lots[k].px);
                yyjson_mut_obj_add_int(d, lo, "qty", p->lots[k].qty);
                yyjson_mut_obj_add_int(d, lo, "ts", p->lots[k].ts);
            }
            yyjson_mut_val *g = yyjson_mut_obj_add_obj(d, po, "greeks");
            yyjson_mut_obj_add_real(d, g, "delta", p->greeks.delta);
            yyjson_mut_obj_add_real(d, g, "gamma", p->greeks.gamma);
            yyjson_mut_obj_add_real(d, g, "vega", p->greeks.vega);
            yyjson_mut_obj_add_real(d, g, "theta", p->greeks.theta);
            yyjson_mut_val *tags = yyjson_mut_obj_add_arr(d, po, "tags");
            for (size_t k = 0; k < p->n_tags; k++) yyjson_mut_arr_add_strn(d, tags, p->tags[k].ptr, p->tags[k].len);
        }
        yyjson_mut_val *limits = yyjson_mut_obj_add_obj(d, ao, "limits");
        yyjson_mut_obj_add_real(d, limits, "max_notional", acc->max_notional);
        yyjson_mut_obj_add_int(d, limits, "max_pos", acc->max_pos);
    }
    yyjson_mut_val *meta = yyjson_mut_obj_add_obj(d, o, "meta");
    M_STR(d, meta, "source", pf->source);
    yyjson_mut_obj_add_int(d, meta, "version", pf->version);
    yyjson_mut_val *flags = yyjson_mut_obj_add_obj(d, meta, "flags");
    yyjson_mut_obj_add_bool(d, flags, "intraday", pf->intraday);
    yyjson_mut_obj_add_bool(d, flags, "stale", pf->stale);
    return o;
}

/* ======================================================================== */
/* Checksums (SCHEMA.md)                                                    */
/* ======================================================================== */

static void checksum_tick(const Tick *t, char *out, size_t cap) {
    snprintf(out, cap, "%" PRId64 ":%" PRId64 ":%.6f:%.*s:%s", t->seq, t->qty, t->px, (int)t->sym.len, t->sym.ptr,
             t->side == SIDE_BUY ? "buy" : "sell");
}

static void checksum_book(const BookSnapshot *b, char *out, size_t cap) {
    double s = 0.0;
    int64_t o = 0;
    for (size_t i = 0; i < b->n_bids; i++) s = s + b->bids[i].px * (double)b->bids[i].qty, o += b->bids[i].orders;
    for (size_t i = 0; i < b->n_asks; i++) s = s + b->asks[i].px * (double)b->asks[i].qty, o += b->asks[i].orders;
    snprintf(out, cap, "%.6f:%" PRId64, s, o);
}

static void checksum_bars(const BarSeries *bs, char *out, size_t cap) {
    double s = 0.0;
    int64_t v = 0;
    for (size_t i = 0; i < bs->n_bars; i++) s = s + bs->bars[i].c, v += bs->bars[i].v;
    snprintf(out, cap, "%.6f:%" PRId64, s, v);
}

static void checksum_portfolio(const Portfolio *pf, char *out, size_t cap) {
    double s = 0.0, dl = 0.0;
    int64_t n = 0;
    for (size_t i = 0; i < pf->n_accounts; i++) {
        const Account *a = &pf->accounts[i];
        for (size_t j = 0; j < a->n_positions; j++) {
            const Position *p = &a->positions[j];
            for (size_t k = 0; k < p->n_lots; k++) s = s + p->lots[k].px * (double)p->lots[k].qty;
            n++;
            dl = dl + p->greeks.delta;
        }
    }
    snprintf(out, cap, "%.6f:%" PRId64 ":%.6f", s, n, dl);
}

/* ======================================================================== */
/* Document kinds (type-erased so one benchmark loop serves all four)       */
/* ======================================================================== */

typedef struct {
    const char *name;
    bool (*decode)(Arena *, yyjson_val *, void *);
    yyjson_mut_val *(*encode)(yyjson_mut_doc *, const void *);
    void (*checksum)(const void *, char *, size_t);
} DocKind;

/* Type-erased adapters (calling through a cast function pointer would be UB). */
#define ADAPT(T, dec, enc, ck)                                                                                \
    static bool dec##_any(Arena *a, yyjson_val *v, void *out) { return dec(a, v, (T *)out); }                 \
    static yyjson_mut_val *enc##_any(yyjson_mut_doc *d, const void *x) { return enc(d, (const T *)x); }       \
    static void ck##_any(const void *x, char *out, size_t cap) { ck((const T *)x, out, cap); }
ADAPT(Tick, decode_tick, encode_tick, checksum_tick)
ADAPT(BookSnapshot, decode_book, encode_book, checksum_book)
ADAPT(BarSeries, decode_bars, encode_bars, checksum_bars)
ADAPT(Portfolio, decode_portfolio, encode_portfolio, checksum_portfolio)

static const DocKind KINDS[] = {
    {"small", decode_tick_any, encode_tick_any, checksum_tick_any},
    {"medium", decode_book_any, encode_book_any, checksum_book_any},
    {"large", decode_bars_any, encode_bars_any, checksum_bars_any},
    {"nested", decode_portfolio_any, encode_portfolio_any, checksum_portfolio_any},
};

typedef union {
    Tick tick;
    BookSnapshot book;
    BarSeries bars;
    Portfolio portfolio;
} AnyDoc;

/* parse + validate one document into `out` (arena-backed). */
static bool parse_doc(const DocKind *k, const char *data, size_t len, Arena *a, void *out) {
    yyjson_doc *doc = yyjson_read_opts((char *)data, len, 0, &ALC, NULL); /* flag 0: input is not modified */
    if (!doc) return false;
    bool ok = k->decode(a, yyjson_doc_get_root(doc), out);
    yyjson_doc_free(doc);
    return ok;
}

/* serialize one typed document; returns the output length (0 on failure). */
static size_t serialize_doc(const DocKind *k, const void *value) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&ALC);
    yyjson_mut_doc_set_root(doc, k->encode(doc, value));
    size_t len = 0;
    char *json = yyjson_mut_write_opts(doc, 0, &ALC, &len, NULL);
    yyjson_mut_doc_free(doc);
    if (!json) return 0;
    ALC.free(ALC.ctx, json);
    return len;
}

#define MIN_NS 1000000000LL
#define MAX_ITERS 200000

typedef struct {
    size_t bytes;
    double parse_ns_op, ser_ns_op;
    char checksum[128];
} DocResult;

static bool keep_going(long iters, int64_t t0, bool test) {
    if (test) return iters < 3;
    return iters < MAX_ITERS && now_ns() - t0 < MIN_NS;
}

static void die(const char *msg, const char *what) {
    fprintf(stderr, "jsonbench: %s: %s\n", msg, what);
    exit(1);
}

static DocResult bench_doc(const DocKind *k, const char *data, size_t len, bool test) {
    DocResult r = {.bytes = len};
    AnyDoc value;
    Arena scratch = {0}, keep = {0};

    long iters = 0;
    int64_t t0 = now_ns();
    do {
        arena_reset(&scratch);
        if (!parse_doc(k, data, len, &scratch, &value)) die("parse/validate failed", k->name);
        iters++;
    } while (keep_going(iters, t0, test));
    r.parse_ns_op = (double)(now_ns() - t0) / (double)iters;

    /* the value that is serialized and checksummed (parsed once more, untimed) */
    if (!parse_doc(k, data, len, &keep, &value)) die("parse/validate failed", k->name);
    k->checksum(&value, r.checksum, sizeof r.checksum);

    iters = 0;
    t0 = now_ns();
    do {
        if (serialize_doc(k, &value) == 0) die("serialize failed", k->name);
        iters++;
    } while (keep_going(iters, t0, test));
    r.ser_ns_op = (double)(now_ns() - t0) / (double)iters;

    arena_free(&scratch);
    arena_free(&keep);
    return r;
}

typedef struct {
    int64_t lines, ns_total, count, rejected, sum_qty;
    double vwap;
} StreamResult;

static StreamResult bench_stream(const char *data, size_t len) {
    StreamResult r = {0};
    Arena a = {0};
    double num = 0.0;
    int64_t t0 = now_ns();
    const char *p = data, *end = data + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        if (le > p) {
            r.lines++;
            Tick t;
            arena_reset(&a);
            if (parse_doc(&KINDS[0], p, (size_t)(le - p), &a, &t)) {
                r.count++;
                r.sum_qty += t.qty;
                num = num + t.px * (double)t.qty;
            } else {
                r.rejected++;
            }
        }
        p = le + 1;
    }
    r.vwap = num / (double)r.sum_qty;
    r.ns_total = now_ns() - t0;
    arena_free(&a);
    return r;
}

static char *load_file(const char *dir, const char *name, size_t *len) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open", path);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1); /* input corpus: not counted */
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) die("cannot read", path);
    buf[n] = '\0';
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv) {
    bool test = false;
    const char *dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--test"))
            test = true;
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc)
            dir = argv[++i];
        else
            die("unknown argument", argv[i]);
    }
    char default_dir[4096];
    if (!dir) { /* default: <repo>/expected/json, located relative to this binary (src/c/bin/jsonbench) */
        snprintf(default_dir, sizeof default_dir, "%s", argv[0]);
        char *slash = strrchr(default_dir, '/');
        if (slash)
            *slash = '\0';
        else
            snprintf(default_dir, sizeof default_dir, ".");
        strncat(default_dir, "/../../../expected/json", sizeof default_dir - strlen(default_dir) - 1);
        dir = default_dir;
    }

    const size_t n_kinds = sizeof KINDS / sizeof KINDS[0];
    char *files[4];
    size_t lens[4];
    for (size_t i = 0; i < n_kinds; i++) {
        char name[64];
        snprintf(name, sizeof name, "%s.json", KINDS[i].name);
        files[i] = load_file(dir, name, &lens[i]);
    }
    size_t stream_len;
    char *stream = load_file(dir, "stream.ndjson", &stream_len);

    g_alloc_count = g_alloc_bytes = 0;
    DocResult res[4];
    for (size_t i = 0; i < n_kinds; i++) res[i] = bench_doc(&KINDS[i], files[i], lens[i], test);
    StreamResult sr = bench_stream(stream, stream_len);

    printf("{\"lang\":\"c\",\"docs\":{");
    for (size_t i = 0; i < n_kinds; i++) {
        const DocResult *d = &res[i];
        printf("%s\"%s\":{\"bytes\":%zu,\"parse_ns_op\":%.1f,\"ser_ns_op\":%.1f,\"parse_mb_s\":%.2f,"
               "\"ser_mb_s\":%.2f,\"checksum\":\"%s\"}",
               i ? "," : "", KINDS[i].name, d->bytes, d->parse_ns_op, d->ser_ns_op,
               (double)d->bytes * 1e3 / d->parse_ns_op, (double)d->bytes * 1e3 / d->ser_ns_op, d->checksum);
    }
    printf("},\"stream\":{\"lines\":%" PRId64 ",\"ns_total\":%" PRId64 ",\"msgs_per_s\":%.1f,\"count\":%" PRId64
           ",\"rejected\":%" PRId64 ",\"sum_qty\":%" PRId64 ",\"vwap\":\"%.6f\"}",
           sr.lines, sr.ns_total, (double)sr.lines * 1e9 / (double)sr.ns_total, sr.count, sr.rejected, sr.sum_qty,
           sr.vwap);
    printf(",\"alloc_count\":%" PRIu64 ",\"alloc_bytes\":%" PRIu64 ",\"gc_count\":null,\"gc_pause_ns\":null}\n",
           g_alloc_count, g_alloc_bytes);

    for (size_t i = 0; i < n_kinds; i++) free(files[i]);
    free(stream);
    return 0;
}
