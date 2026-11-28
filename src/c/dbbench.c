/* V3 database and queue benchmark (SPEC.md section 5.4).
 *
 * usage: dbbench [--pg CONNINFO] [--redis HOST:PORT] [--nats URL] [--table ticks] [--subject ticks]
 *
 * PostgreSQL via libpq (prepared statements, text-format parameters),
 * Redis via hiredis (synchronous context), NATS via nats.c (cnats).
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <hiredis/hiredis.h>
#include <libpq-fe.h>
#include <nats/nats.h>

#include "backtest_core.h"
#include "common.h"

#define TS_BASE 1700000000000000LL
#define N_SINGLE 10000
#define N_BATCH_ROWS 200000
#define BATCH 1000
#define N_POINT 10000
#define N_RANGE 2000
#define CONC_CLIENTS 16
#define CONC_OPS 2000
#define REDIS_N 50000
#define REDIS_PIPE_N 200000
#define REDIS_PIPE_BATCH 100
#define NATS_N 500000
#define NATS_PAYLOAD 128
#define NATS_RR_N 10000

static const double *g_close;

static void die(const char *fmt, const char *detail) {
    fprintf(stderr, "dbbench: ");
    fprintf(stderr, fmt, detail ? detail : "");
    fputc('\n', stderr);
    exit(1);
}

/* ---- rows --------------------------------------------------------------- */

typedef struct {
    char sym[16], ts[24], px[32], qty[16]; /* text-format parameters */
} RowText;

static void make_row(int64_t r, RowText *x) {
    snprintf(x->sym, sizeof x->sym, "SYM%" PRId64, r % 50);
    snprintf(x->ts, sizeof x->ts, "%" PRId64, TS_BASE + r * 1000);
    snprintf(x->px, sizeof x->px, "%.17g", g_close[r % 10000]); /* round-trips exactly */
    snprintf(x->qty, sizeof x->qty, "%" PRId64, 100 + r % 900);
}

/* ---- phases and latency statistics ---------------------------------------- */

typedef struct {
    const char *name;
    int64_t ops, ns_total;
    int64_t *lat; /* per-op latency in ns, or NULL */
    size_t n_lat;
} Phase;

#define MAX_PHASES 16
static Phase g_phases[MAX_PHASES];
static size_t g_n_phases;

static void add_phase(const char *name, int64_t ops, int64_t ns, int64_t *lat, size_t n_lat) {
    g_phases[g_n_phases++] = (Phase){name, ops, ns, lat, n_lat};
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* nearest-rank percentile, in microseconds */
static double pct_us(const int64_t *sorted, size_t n, double p) {
    size_t rank = (size_t)(p * (double)n + 0.999999999);
    size_t idx = rank > 0 ? rank - 1 : 0;
    if (idx >= n) idx = n - 1;
    return (double)sorted[idx] / 1e3;
}

static void print_phase(const Phase *p, bool first) {
    printf("%s\"%s\":{\"ops\":%" PRId64 ",\"ns_total\":%" PRId64 ",\"ops_per_s\":%.1f,", first ? "" : ",", p->name,
           p->ops, p->ns_total, (double)p->ops * 1e9 / (double)p->ns_total);
    if (p->lat && p->n_lat) {
        qsort(p->lat, p->n_lat, sizeof(int64_t), cmp_i64);
        printf("\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f}", pct_us(p->lat, p->n_lat, 0.50),
               pct_us(p->lat, p->n_lat, 0.95), pct_us(p->lat, p->n_lat, 0.99));
    } else {
        printf("\"p50_us\":null,\"p95_us\":null,\"p99_us\":null}");
    }
}

/* ======================================================================== */
/* PostgreSQL                                                               */
/* ======================================================================== */

static PGconn *pg_connect(const char *conninfo) {
    PGconn *c = PQconnectdb(conninfo);
    if (PQstatus(c) != CONNECTION_OK) die("pg connect: %s", PQerrorMessage(c));
    return c;
}

static void pg_exec(PGconn *c, const char *sql) {
    PGresult *r = PQexec(c, sql);
    if (PQresultStatus(r) != PGRES_COMMAND_OK && PQresultStatus(r) != PGRES_TUPLES_OK)
        die("pg exec: %s", PQerrorMessage(c));
    PQclear(r);
}

static void pg_prepare(PGconn *c, const char *name, const char *sql, int nparams) {
    PGresult *r = PQprepare(c, name, sql, nparams, NULL);
    if (PQresultStatus(r) != PGRES_COMMAND_OK) die("pg prepare: %s", PQerrorMessage(c));
    PQclear(r);
}

typedef struct {
    char insert[256], point[256], range[256];
} Sql;

static void prepare_all(PGconn *c, const Sql *q) {
    pg_prepare(c, "ins", q->insert, 4);
    pg_prepare(c, "point", q->point, 1);
    pg_prepare(c, "range", q->range, 2);
}

static void pg_insert_row(PGconn *c, int64_t r) {
    RowText x;
    make_row(r, &x);
    const char *params[4] = {x.sym, x.ts, x.px, x.qty};
    PGresult *res = PQexecPrepared(c, "ins", 4, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_COMMAND_OK) die("pg insert: %s", PQerrorMessage(c));
    PQclear(res);
}

/* Decodes every column of every returned row (as a real client would); returns the row count. */
static int consume_rows(PGconn *c, PGresult *res) {
    if (PQresultStatus(res) != PGRES_TUPLES_OK) die("pg select: %s", PQerrorMessage(c));
    int n = PQntuples(res);
    volatile int64_t sink = 0;
    for (int i = 0; i < n; i++) {
        int64_t id = strtoll(PQgetvalue(res, i, 0), NULL, 10);
        const char *sym = PQgetvalue(res, i, 1);
        int64_t ts = strtoll(PQgetvalue(res, i, 2), NULL, 10);
        double px = strtod(PQgetvalue(res, i, 3), NULL);
        int64_t qty = strtoll(PQgetvalue(res, i, 4), NULL, 10);
        sink += id + ts + qty + (int64_t)px + sym[0];
    }
    (void)sink;
    PQclear(res);
    return n;
}

static int pg_point_read(PGconn *c, int64_t id) {
    char ids[24];
    snprintf(ids, sizeof ids, "%" PRId64, id);
    const char *params[1] = {ids};
    return consume_rows(c, PQexecPrepared(c, "point", 1, params, NULL, NULL, 0));
}

typedef struct {
    const char *conninfo;
    const Sql *sql;
    int client;
    int64_t *lat;
    pthread_mutex_t *mu;
    pthread_cond_t *cv;
    int *ready;
    bool *go;
} ConcArgs;

static void *conc_worker(void *arg) {
    ConcArgs *a = arg;
    PGconn *c = pg_connect(a->conninfo);
    prepare_all(c, a->sql);

    pthread_mutex_lock(a->mu);
    (*a->ready)++;
    pthread_cond_broadcast(a->cv);
    while (!*a->go) pthread_cond_wait(a->cv, a->mu);
    pthread_mutex_unlock(a->mu);

    for (int k = 0; k < CONC_OPS; k++) {
        int64_t s = now_ns();
        if (k % 2 == 0) {
            if (pg_point_read(c, 1 + ((int64_t)(a->client * CONC_OPS + k) * 7919) % 200000) != 1)
                die("pg concurrent point read: missing row%s", "");
        } else {
            pg_insert_row(c, 300000 + (int64_t)a->client * CONC_OPS + k);
        }
        a->lat[k] = now_ns() - s;
    }
    PQfinish(c);
    return NULL;
}

static void run_pg(const char *conninfo, const char *table, int64_t *v_count, int64_t *v_sum) {
    PGconn *c = pg_connect(conninfo);
    Sql q;
    char sql[512];
    snprintf(sql, sizeof sql, "DROP TABLE IF EXISTS %s", table);
    pg_exec(c, sql);
    snprintf(sql, sizeof sql,
             "CREATE TABLE %s (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, "
             "px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)",
             table);
    pg_exec(c, sql);
    snprintf(sql, sizeof sql, "CREATE INDEX %s_sym_ts ON %s (sym, ts)", table, table);
    pg_exec(c, sql);
    snprintf(q.insert, sizeof q.insert, "INSERT INTO %s (sym, ts, px, qty) VALUES ($1, $2, $3, $4)", table);
    snprintf(q.point, sizeof q.point, "SELECT id, sym, ts, px, qty FROM %s WHERE id = $1", table);
    snprintf(q.range, sizeof q.range,
             "SELECT id, sym, ts, px, qty FROM %s WHERE sym = $1 AND ts >= $2 ORDER BY ts LIMIT 100", table);
    prepare_all(c, &q);

    /* 1. pg_single_insert: autocommit, one prepared INSERT per row */
    {
        int64_t *lat = xmalloc(N_SINGLE * sizeof(int64_t));
        int64_t t0 = now_ns();
        for (int64_t r = 0; r < N_SINGLE; r++) {
            int64_t s = now_ns();
            pg_insert_row(c, r);
            lat[r] = now_ns() - s;
        }
        add_phase("pg_single_insert", N_SINGLE, now_ns() - t0, lat, N_SINGLE);
    }

    /* 2. pg_batch_insert: 200 multi-row prepared INSERTs of 1000 rows (4000 parameters) */
    {
        size_t cap = 64 + (size_t)BATCH * 32;
        char *bsql = xmalloc(cap);
        size_t len = (size_t)snprintf(bsql, cap, "INSERT INTO %s (sym, ts, px, qty) VALUES ", table);
        for (int i = 0; i < BATCH; i++)
            len += (size_t)snprintf(bsql + len, cap - len, "%s($%d,$%d,$%d,$%d)", i ? "," : "", 4 * i + 1,
                                    4 * i + 2, 4 * i + 3, 4 * i + 4);
        pg_prepare(c, "batch", bsql, 4 * BATCH);
        xfree(bsql);
        RowText *rows = xmalloc(BATCH * sizeof(RowText));
        const char **params = xmalloc(4 * BATCH * sizeof(char *));
        int64_t t0 = now_ns();
        for (int b = 0; b < N_BATCH_ROWS / BATCH; b++) {
            for (int i = 0; i < BATCH; i++) {
                RowText *x = &rows[i];
                make_row(N_SINGLE + (int64_t)b * BATCH + i, x);
                params[4 * i] = x->sym;
                params[4 * i + 1] = x->ts;
                params[4 * i + 2] = x->px;
                params[4 * i + 3] = x->qty;
            }
            PGresult *res = PQexecPrepared(c, "batch", 4 * BATCH, params, NULL, NULL, 0);
            if (PQresultStatus(res) != PGRES_COMMAND_OK) die("pg batch insert: %s", PQerrorMessage(c));
            PQclear(res);
        }
        add_phase("pg_batch_insert", N_BATCH_ROWS, now_ns() - t0, NULL, 0);
        xfree(rows);
        xfree(params);
    }

    /* verification after phase 2 */
    {
        snprintf(sql, sizeof sql, "SELECT count(*), sum(qty) FROM %s", table);
        PGresult *res = PQexec(c, sql);
        if (PQresultStatus(res) != PGRES_TUPLES_OK) die("pg verify: %s", PQerrorMessage(c));
        *v_count = strtoll(PQgetvalue(res, 0, 0), NULL, 10);
        *v_sum = strtoll(PQgetvalue(res, 0, 1), NULL, 10);
        PQclear(res);
    }

    /* 3. pg_point_read */
    {
        int64_t *lat = xmalloc(N_POINT * sizeof(int64_t));
        int64_t t0 = now_ns();
        for (int64_t k = 0; k < N_POINT; k++) {
            int64_t s = now_ns();
            if (pg_point_read(c, 1 + (k * 7919) % 200000) != 1) die("pg point read: missing row%s", "");
            lat[k] = now_ns() - s;
        }
        add_phase("pg_point_read", N_POINT, now_ns() - t0, lat, N_POINT);
    }

    /* 4. pg_range_read */
    {
        int64_t *lat = xmalloc(N_RANGE * sizeof(int64_t));
        int64_t total = 0;
        int64_t t0 = now_ns();
        for (int64_t k = 0; k < N_RANGE; k++) {
            char sym[16], ts[24];
            snprintf(sym, sizeof sym, "SYM%" PRId64, k % 50);
            snprintf(ts, sizeof ts, "%" PRId64, TS_BASE + ((k * 104729) % 200000) * 1000);
            const char *params[2] = {sym, ts};
            int64_t s = now_ns();
            total += consume_rows(c, PQexecPrepared(c, "range", 2, params, NULL, NULL, 0));
            lat[k] = now_ns() - s;
        }
        add_phase("pg_range_read", N_RANGE, now_ns() - t0, lat, N_RANGE);
        if (total == 0) die("pg range reads returned no rows%s", "");
    }

    /* 5. pg_concurrent: 16 pthreads, each with its own connection, 2000 ops each */
    {
        int64_t *lat = xmalloc(CONC_CLIENTS * CONC_OPS * sizeof(int64_t));
        pthread_t th[CONC_CLIENTS];
        ConcArgs args[CONC_CLIENTS];
        pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
        int ready = 0;
        bool go = false;
        for (int i = 0; i < CONC_CLIENTS; i++) {
            args[i] = (ConcArgs){conninfo, &q, i, lat + (size_t)i * CONC_OPS, &mu, &cv, &ready, &go};
            if (pthread_create(&th[i], NULL, conc_worker, &args[i]) != 0) die("pthread_create%s", "");
        }
        pthread_mutex_lock(&mu);
        while (ready < CONC_CLIENTS) pthread_cond_wait(&cv, &mu); /* connections open and prepared */
        go = true;
        int64_t t0 = now_ns();
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
        for (int i = 0; i < CONC_CLIENTS; i++) pthread_join(th[i], NULL);
        add_phase("pg_concurrent", CONC_CLIENTS * CONC_OPS, now_ns() - t0, lat, CONC_CLIENTS * CONC_OPS);
    }

    /* extra: pg_copy (COPY FROM STDIN, text format) of rows 10000..209999 into <table>_copy */
    {
        snprintf(sql, sizeof sql, "DROP TABLE IF EXISTS %s_copy", table);
        pg_exec(c, sql);
        snprintf(sql, sizeof sql,
                 "CREATE TABLE %s_copy (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, "
                 "px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)",
                 table);
        pg_exec(c, sql);
        snprintf(sql, sizeof sql, "COPY %s_copy (sym, ts, px, qty) FROM STDIN", table);
        enum { COPY_BUF = 256 * 1024 };
        char *buf = xmalloc(COPY_BUF);
        int64_t t0 = now_ns();
        PGresult *res = PQexec(c, sql);
        if (PQresultStatus(res) != PGRES_COPY_IN) die("pg copy: %s", PQerrorMessage(c));
        PQclear(res);
        size_t len = 0;
        for (int64_t r = N_SINGLE; r < N_SINGLE + N_BATCH_ROWS; r++) {
            RowText x;
            make_row(r, &x);
            len += (size_t)snprintf(buf + len, COPY_BUF - len, "%s\t%s\t%s\t%s\n", x.sym, x.ts, x.px, x.qty);
            if (len > COPY_BUF - 256) {
                if (PQputCopyData(c, buf, (int)len) != 1) die("pg copy data: %s", PQerrorMessage(c));
                len = 0;
            }
        }
        if (len && PQputCopyData(c, buf, (int)len) != 1) die("pg copy data: %s", PQerrorMessage(c));
        if (PQputCopyEnd(c, NULL) != 1) die("pg copy end: %s", PQerrorMessage(c));
        res = PQgetResult(c);
        if (PQresultStatus(res) != PGRES_COMMAND_OK) die("pg copy: %s", PQerrorMessage(c));
        int64_t copied = strtoll(PQcmdTuples(res), NULL, 10);
        PQclear(res);
        add_phase("pg_copy", N_BATCH_ROWS, now_ns() - t0, NULL, 0);
        if (copied != N_BATCH_ROWS) die("pg copy inserted a wrong row count%s", "");
        xfree(buf);
        snprintf(sql, sizeof sql, "DROP TABLE %s_copy", table);
        pg_exec(c, sql);
    }
    PQfinish(c);
}

/* ======================================================================== */
/* Redis                                                                    */
/* ======================================================================== */

static void expect_reply(redisContext *c, redisReply *r, int type, const char *what) {
    if (!r) die("redis %s: connection error", what);
    if (r->type != type) die("redis %s: unexpected reply type", what);
    (void)c;
}

static void run_redis(const char *addr) {
    char host[256];
    int port = 6379;
    snprintf(host, sizeof host, "%s", addr);
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = '\0';
        port = atoi(colon + 1);
    }
    redisContext *c = redisConnect(host, port);
    if (!c || c->err) die("redis connect: %s", c ? c->errstr : "alloc");
    char val[100];
    memset(val, 'v', sizeof val);
    char key[32];

    /* 6. redis_set_get */
    {
        int64_t *lat = xmalloc(2 * REDIS_N * sizeof(int64_t));
        int64_t t0 = now_ns();
        for (int i = 0; i < REDIS_N; i++) {
            snprintf(key, sizeof key, "k:%d", i);
            int64_t s = now_ns();
            redisReply *r = redisCommand(c, "SET %s %b", key, val, sizeof val);
            lat[i] = now_ns() - s;
            expect_reply(c, r, REDIS_REPLY_STATUS, "set");
            freeReplyObject(r);
        }
        for (int i = 0; i < REDIS_N; i++) {
            snprintf(key, sizeof key, "k:%d", i);
            int64_t s = now_ns();
            redisReply *r = redisCommand(c, "GET %s", key);
            lat[REDIS_N + i] = now_ns() - s;
            expect_reply(c, r, REDIS_REPLY_STRING, "get");
            if (r->len != sizeof val) die("redis get: wrong value length%s", "");
            freeReplyObject(r);
        }
        add_phase("redis_set_get", 2 * REDIS_N, now_ns() - t0, lat, 2 * REDIS_N);
    }

    /* 7. redis_pipeline: 2000 batches of 100 pipelined SETs */
    {
        int64_t t0 = now_ns();
        for (int b = 0; b < REDIS_PIPE_N / REDIS_PIPE_BATCH; b++) {
            for (int i = 0; i < REDIS_PIPE_BATCH; i++) {
                snprintf(key, sizeof key, "k:%d", b * REDIS_PIPE_BATCH + i);
                if (redisAppendCommand(c, "SET %s %b", key, val, sizeof val) != REDIS_OK)
                    die("redis append: %s", c->errstr);
            }
            for (int i = 0; i < REDIS_PIPE_BATCH; i++) {
                void *reply;
                if (redisGetReply(c, &reply) != REDIS_OK) die("redis pipeline: %s", c->errstr);
                expect_reply(c, reply, REDIS_REPLY_STATUS, "pipeline set");
                freeReplyObject(reply);
            }
        }
        add_phase("redis_pipeline", REDIS_PIPE_N, now_ns() - t0, NULL, 0);
    }
    redisFree(c);
}

/* ======================================================================== */
/* NATS                                                                     */
/* ======================================================================== */

typedef struct {
    atomic_int_fast64_t got;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} SubState;

static void on_tick(natsConnection *nc, natsSubscription *sub, natsMsg *msg, void *closure) {
    (void)nc;
    (void)sub;
    SubState *st = closure;
    natsMsg_Destroy(msg);
    if (atomic_fetch_add_explicit(&st->got, 1, memory_order_relaxed) + 1 == NATS_N) {
        pthread_mutex_lock(&st->mu);
        pthread_cond_broadcast(&st->cv);
        pthread_mutex_unlock(&st->mu);
    }
}

static void on_request(natsConnection *nc, natsSubscription *sub, natsMsg *msg, void *closure) {
    (void)sub;
    (void)closure;
    const char *reply = natsMsg_GetReply(msg);
    if (reply) natsConnection_Publish(nc, reply, natsMsg_GetData(msg), natsMsg_GetDataLength(msg));
    natsMsg_Destroy(msg);
}

static void nats_check(natsStatus s, const char *what) {
    if (s != NATS_OK) {
        fprintf(stderr, "dbbench: nats %s: %s\n", what, natsStatus_GetText(s));
        exit(1);
    }
}

static void run_nats(const char *url, const char *subject) {
    natsConnection *sub_conn = NULL, *pub_conn = NULL;
    nats_check(natsConnection_ConnectTo(&sub_conn, url), "connect");
    nats_check(natsConnection_ConnectTo(&pub_conn, url), "connect");
    char payload[NATS_PAYLOAD];
    memset(payload, 'x', sizeof payload);

    /* 8. nats_pubsub */
    {
        SubState st = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
        atomic_init(&st.got, 0);
        natsSubscription *sub = NULL;
        nats_check(natsConnection_Subscribe(&sub, sub_conn, subject, on_tick, &st), "subscribe");
        nats_check(natsSubscription_SetPendingLimits(sub, -1, -1), "pending limits");
        nats_check(natsConnection_Flush(sub_conn), "flush");
        int64_t t0 = now_ns();
        for (int i = 0; i < NATS_N; i++) nats_check(natsConnection_Publish(pub_conn, subject, payload, NATS_PAYLOAD), "publish");
        nats_check(natsConnection_Flush(pub_conn), "flush");
        pthread_mutex_lock(&st.mu);
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 60;
        while (atomic_load(&st.got) < NATS_N)
            if (pthread_cond_timedwait(&st.cv, &st.mu, &deadline) != 0) break;
        pthread_mutex_unlock(&st.mu);
        int64_t ns = now_ns() - t0;
        if (atomic_load(&st.got) < NATS_N) die("nats pubsub: timed out before all messages arrived%s", "");
        add_phase("nats_pubsub", NATS_N, ns, NULL, 0);
        natsSubscription_Unsubscribe(sub);
        natsSubscription_Destroy(sub);
    }

    /* 9. nats_request_reply: responder on the subscriber connection */
    {
        char rr_subject[256];
        snprintf(rr_subject, sizeof rr_subject, "%s.rr", subject);
        natsSubscription *resp = NULL;
        nats_check(natsConnection_Subscribe(&resp, sub_conn, rr_subject, on_request, NULL), "responder");
        nats_check(natsConnection_Flush(sub_conn), "flush");
        int64_t *lat = xmalloc(NATS_RR_N * sizeof(int64_t));
        int64_t t0 = now_ns();
        for (int i = 0; i < NATS_RR_N; i++) {
            natsMsg *reply = NULL;
            int64_t s = now_ns();
            nats_check(natsConnection_Request(&reply, pub_conn, rr_subject, payload, NATS_PAYLOAD, 5000), "request");
            lat[i] = now_ns() - s;
            if (natsMsg_GetDataLength(reply) != NATS_PAYLOAD) die("nats reply: wrong size%s", "");
            natsMsg_Destroy(reply);
        }
        add_phase("nats_request_reply", NATS_RR_N, now_ns() - t0, lat, NATS_RR_N);
        natsSubscription_Unsubscribe(resp);
        natsSubscription_Destroy(resp);
    }
    natsConnection_Destroy(pub_conn);
    natsConnection_Destroy(sub_conn);
    nats_Close();
}

/* ======================================================================== */

int main(int argc, char **argv) {
    const char *pg = "host=127.0.0.1 port=5432 dbname=bench";
    const char *redis = "127.0.0.1:6379";
    const char *nats_url = "nats://127.0.0.1:4222";
    const char *table = "ticks", *subject = "ticks";
    for (int i = 1; i < argc; i++) {
        if (i + 1 >= argc) die("missing value for %s", argv[i]);
        if (!strcmp(argv[i], "--pg"))
            pg = argv[++i];
        else if (!strcmp(argv[i], "--redis"))
            redis = argv[++i];
        else if (!strcmp(argv[i], "--nats"))
            nats_url = argv[++i];
        else if (!strcmp(argv[i], "--table"))
            table = argv[++i];
        else if (!strcmp(argv[i], "--subject"))
            subject = argv[++i];
        else
            die("unknown argument %s", argv[i]);
    }
    for (const char *p = table; *p; p++) /* the table name is interpolated into SQL */
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) die("invalid --table %s", table);

    Dataset ds;
    if (dataset_generate(&ds, "default", 10000) != 0) return 1;
    g_close = ds.close;

    int64_t v_count = 0, v_sum = 0, exp_sum = 0;
    for (int64_t r = 0; r < N_SINGLE + N_BATCH_ROWS; r++) exp_sum += 100 + r % 900;

    run_pg(pg, table, &v_count, &v_sum);
    run_redis(redis);
    run_nats(nats_url, subject);

    bool ok = v_count == N_SINGLE + N_BATCH_ROWS && v_sum == exp_sum;
    printf("{\"lang\":\"c\",\"phases\":{");
    for (size_t i = 0; i < g_n_phases; i++) print_phase(&g_phases[i], i == 0);
    printf("},\"verify\":{\"count\":%" PRId64 ",\"sum_qty\":%" PRId64 ",\"expected_count\":%d,"
           "\"expected_sum_qty\":%" PRId64 ",\"ok\":%s}}\n",
           v_count, v_sum, N_SINGLE + N_BATCH_ROWS, exp_sum, ok ? "true" : "false");
    for (size_t i = 0; i < g_n_phases; i++) xfree(g_phases[i].lat);
    dataset_free(&ds);
    return ok ? 0 : 1;
}
