/* V3 WebSocket tick broadcaster (SPEC.md section 5.2) using libwebsockets.
 *
 * usage: wsserver [--port 8201] [--threads T] [--interval-ms 10]
 *
 * Threads:
 *   - one lws service thread (main) owns every socket. The Homebrew lws build
 *     has LWS_MAX_SMP=1, so lws supports one service thread; --threads is accepted
 *     and ignored (see NOTES.md).
 *   - one publisher thread creates and serializes a tick every interval and fans it
 *     out to the per-client queues, then wakes the service thread with
 *     lws_cancel_service() (the only lws call that is safe from another thread).
 * Backpressure: each client has a bounded FIFO of at most 1024 refcounted messages.
 * When it is full the tick is dropped for that client only (counted in `dropped`).
 * The publisher never touches sockets, so a slow client can't block it or other clients.
 */
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libwebsockets.h>
#include <yyjson.h>

#include "backtest_core.h"
#include "common.h"
#include "netutil.h"

#define DATASET_BARS 10000
#define QUEUE_LIMIT 1024
#define MSG_MAX 192
#define WRITES_PER_CALLBACK 64

/* ---- messages ----------------------------------------------------------- */

typedef struct {
    atomic_int refs;
    size_t len;
    char json[MSG_MAX];
} Msg;

static void msg_unref(Msg *m) {
    if (atomic_fetch_sub_explicit(&m->refs, 1, memory_order_acq_rel) == 1) xfree(m);
}

/* ---- clients ------------------------------------------------------------ */

/* Per-session data for both roles of the single protocol (WS client or HTTP /stats). */
typedef struct Client {
    struct lws *wsi;
    struct Client *prev, *next;
    bool is_ws;
    /* FIFO ring buffer of messages; grows by doubling up to QUEUE_LIMIT */
    Msg **ring;
    uint32_t head, count, cap;
    /* HTTP /stats response body */
    char body[256];
    size_t body_len;
} Client;

static struct {
    pthread_mutex_t mu; /* guards the client list and every client's ring */
    Client *head;
} g_clients = {.mu = PTHREAD_MUTEX_INITIALIZER};

static atomic_int_fast64_t g_n_clients, g_published, g_sent, g_dropped;
static struct lws_context *g_ctx;
static volatile sig_atomic_t g_stop;
static Dataset g_ds;
static int g_interval_ms = 10;

/* Caller holds g_clients.mu. Returns false if the queue is full. */
static bool ring_push(Client *c, Msg *m) {
    if (c->count == QUEUE_LIMIT) return false;
    if (c->count == c->cap) {
        uint32_t ncap = c->cap ? c->cap * 2 : 16;
        Msg **nr = xmalloc(ncap * sizeof(Msg *));
        for (uint32_t i = 0; i < c->count; i++) nr[i] = c->ring[(c->head + i) % c->cap];
        xfree(c->ring);
        c->ring = nr;
        c->cap = ncap;
        c->head = 0;
    }
    c->ring[(c->head + c->count) % c->cap] = m;
    c->count++;
    return true;
}

/* Caller holds g_clients.mu. */
static Msg *ring_pop(Client *c) {
    if (c->count == 0) return NULL;
    Msg *m = c->ring[c->head];
    c->head = (c->head + 1) % c->cap;
    c->count--;
    return m;
}

/* ---- publisher thread --------------------------------------------------- */

static int64_t wall_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static Msg *make_tick(int64_t seq) {
    Msg *m = xmalloc(sizeof *m);
    atomic_init(&m->refs, 1);
    char pool[2048];
    yyjson_alc alc;
    yyjson_alc_pool_init(&alc, pool, sizeof pool);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, o);
    yyjson_mut_obj_add_int(doc, o, "seq", seq);
    yyjson_mut_obj_add_int(doc, o, "ts", wall_us()); /* taken right before serialization */
    yyjson_mut_obj_add_str(doc, o, "sym", "AAPL");
    yyjson_mut_obj_add_real(doc, o, "px", g_ds.close[seq % DATASET_BARS]);
    yyjson_mut_obj_add_int(doc, o, "qty", 100 + seq % 900);
    m->len = yyjson_mut_write_buf(m->json, sizeof m->json, doc, 0, NULL);
    return m;
}

static void *publisher_main(void *arg) {
    (void)arg;
    const int64_t interval = (int64_t)g_interval_ms * 1000000;
    int64_t next = now_ns() + interval;
    for (int64_t seq = 1; !g_stop; seq++) {
        for (int64_t wait; (wait = next - now_ns()) > 0;) {
            struct timespec ts = {(time_t)(wait / 1000000000), (long)(wait % 1000000000)};
            nanosleep(&ts, NULL);
        }
        next += interval;

        Msg *m = make_tick(seq);
        int64_t dropped = 0;
        pthread_mutex_lock(&g_clients.mu);
        for (Client *c = g_clients.head; c; c = c->next) {
            if (ring_push(c, m))
                atomic_fetch_add_explicit(&m->refs, 1, memory_order_relaxed);
            else
                dropped++;
        }
        pthread_mutex_unlock(&g_clients.mu);
        msg_unref(m);
        if (dropped) atomic_fetch_add_explicit(&g_dropped, dropped, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_published, 1, memory_order_relaxed);
        lws_cancel_service(g_ctx); /* -> LWS_CALLBACK_EVENT_WAIT_CANCELLED on the service thread */
    }
    return NULL;
}

/* ---- lws callback ------------------------------------------------------- */

static void client_detach(Client *c) {
    pthread_mutex_lock(&g_clients.mu);
    if (c->prev)
        c->prev->next = c->next;
    else
        g_clients.head = c->next;
    if (c->next) c->next->prev = c->prev;
    Msg *m;
    while ((m = ring_pop(c))) msg_unref(m);
    pthread_mutex_unlock(&g_clients.mu);
    xfree(c->ring);
    c->ring = NULL;
    atomic_fetch_sub_explicit(&g_n_clients, 1, memory_order_relaxed);
}

static int write_ws(Client *c) {
    unsigned char buf[LWS_PRE + MSG_MAX];
    for (int i = 0; i < WRITES_PER_CALLBACK; i++) {
        pthread_mutex_lock(&g_clients.mu);
        Msg *m = ring_pop(c);
        bool more = c->count > 0;
        pthread_mutex_unlock(&g_clients.mu);
        if (!m) return 0;
        memcpy(buf + LWS_PRE, m->json, m->len);
        size_t len = m->len;
        msg_unref(m);
        if (lws_write(c->wsi, buf + LWS_PRE, len, LWS_WRITE_TEXT) < (int)len) return -1;
        atomic_fetch_add_explicit(&g_sent, 1, memory_order_relaxed);
        if (!more) return 0;
        if (lws_send_pipe_choked(c->wsi)) break;
    }
    lws_callback_on_writable(c->wsi);
    return 0;
}

static int callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len) {
    Client *c = user;
    (void)len;
    switch (reason) {
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
        char uri[64];
        if (lws_hdr_copy(wsi, uri, sizeof uri, WSI_TOKEN_GET_URI) < 0 || strcmp(uri, "/ws") != 0) return 1;
        return 0;
    }
    case LWS_CALLBACK_ESTABLISHED:
        memset(c, 0, sizeof *c);
        c->wsi = wsi;
        c->is_ws = true;
        pthread_mutex_lock(&g_clients.mu);
        c->next = g_clients.head;
        if (c->next) c->next->prev = c;
        g_clients.head = c;
        pthread_mutex_unlock(&g_clients.mu);
        atomic_fetch_add_explicit(&g_n_clients, 1, memory_order_relaxed);
        return 0;

    case LWS_CALLBACK_CLOSED:
        if (c && c->is_ws) client_detach(c);
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE:
        return write_ws(c);

    case LWS_CALLBACK_RECEIVE:
        return 0; /* clients only receive; anything they send is ignored */

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        pthread_mutex_lock(&g_clients.mu);
        for (Client *k = g_clients.head; k; k = k->next)
            if (k->count) lws_callback_on_writable(k->wsi);
        pthread_mutex_unlock(&g_clients.mu);
        return 0;

    case LWS_CALLBACK_HTTP: {
        const char *path = in;
        if (strcmp(path, "/stats") != 0) {
            if (lws_return_http_status(wsi, HTTP_STATUS_NOT_FOUND, NULL)) return -1;
            return lws_http_transaction_completed(wsi) ? -1 : 0;
        }
        c->is_ws = false;
        int n = snprintf(c->body, sizeof c->body,
                         "{\"clients\":%" PRIdFAST64 ",\"published\":%" PRIdFAST64 ",\"sent\":%" PRIdFAST64
                         ",\"dropped\":%" PRIdFAST64 "}",
                         atomic_load(&g_n_clients), atomic_load(&g_published), atomic_load(&g_sent),
                         atomic_load(&g_dropped));
        c->body_len = (size_t)n;
        unsigned char hdr[LWS_PRE + 512], *start = hdr + LWS_PRE, *p = start, *end = hdr + sizeof hdr - 1;
        if (lws_add_http_common_headers(wsi, HTTP_STATUS_OK, "application/json", c->body_len, &p, end) ||
            lws_finalize_write_http_header(wsi, start, &p, end))
            return 1;
        lws_callback_on_writable(wsi);
        return 0;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE: {
        unsigned char buf[LWS_PRE + sizeof c->body];
        memcpy(buf + LWS_PRE, c->body, c->body_len);
        if (lws_write(wsi, buf + LWS_PRE, c->body_len, LWS_WRITE_HTTP_FINAL) != (int)c->body_len) return 1;
        return lws_http_transaction_completed(wsi) ? -1 : 0;
    }
    default:
        return lws_callback_http_dummy(wsi, reason, user, in, len);
    }
}

static const struct lws_protocols PROTOCOLS[] = {
    {"ticks", callback, sizeof(Client), 0, 0, NULL, 0},
    LWS_PROTOCOL_LIST_TERM,
};

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_ctx) lws_cancel_service(g_ctx);
}

int main(int argc, char **argv) {
    int port = 8201;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
            (void)atoi(argv[++i]); /* single lws service thread; see header comment */
        else if (!strcmp(argv[i], "--interval-ms") && i + 1 < argc)
            g_interval_ms = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: wsserver [--port P] [--threads T] [--interval-ms I]\n");
            return 1;
        }
    }
    if (port <= 0 || port > 65535 || g_interval_ms < 1) {
        fprintf(stderr, "invalid arguments\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    raise_fd_limit();
    lws_set_log_level(LLL_ERR, NULL);

    if (dataset_generate(&g_ds, "default", DATASET_BARS) != 0) return 1;

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof info);
    info.port = port;
    info.iface = "127.0.0.1";
    info.protocols = PROTOCOLS;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;
    g_ctx = lws_create_context(&info);
    if (!g_ctx) {
        fprintf(stderr, "lws_create_context failed\n");
        return 1;
    }

    pthread_t publisher;
    if (pthread_create(&publisher, NULL, publisher_main, NULL) != 0) return 1;
    printf("READY %d\n", port);
    fflush(stdout);

    while (!g_stop)
        if (lws_service(g_ctx, 0) < 0) break;

    g_stop = 1;
    pthread_join(publisher, NULL);
    lws_context_destroy(g_ctx);
    dataset_free(&g_ds);
    return 0;
}
