/* V2 parallel backtest (SPEC.md section 3).
 *
 * usage: backtest --strategies S --bars B --workers W [--dataset default] [--per-strategy]
 *
 * W = 0: sequential in the main thread, no threads/atomics/locks involved.
 * W >= 1: W pthreads pull strategy indices one at a time from a shared C11
 * atomic counter. The dataset is generated once and shared read-only; each
 * strategy writes only its own slot of the results array, so no locking is
 * needed for results.
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backtest_core.h"
#include "common.h"

typedef struct {
    const Dataset *ds;
    StrategyResult *results;
    int64_t strategies;
    atomic_int_fast64_t next; /* next strategy index to hand out */

    /* start gate: workers report ready, then wait for the main thread to release them */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
    bool go;
} Pool;

static void *worker_main(void *arg) {
    Pool *pool = arg;

    pthread_mutex_lock(&pool->mu);
    pool->ready++;
    pthread_cond_broadcast(&pool->cv);
    while (!pool->go) pthread_cond_wait(&pool->cv, &pool->mu);
    pthread_mutex_unlock(&pool->mu);

    for (;;) {
        int64_t s = atomic_fetch_add_explicit(&pool->next, 1, memory_order_relaxed);
        if (s >= pool->strategies) break;
        run_strategy(s, pool->ds, &pool->results[s]);
    }
    return NULL;
}

static void die(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    fprintf(stderr,
            "usage: backtest --strategies S --bars B --workers W [--dataset default] [--per-strategy]\n");
    exit(1);
}

static int64_t parse_int(const char *s, const char *flag) {
    char *end;
    long long v = strtoll(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v < 0) {
        fprintf(stderr, "invalid value for %s: %s\n", flag, s);
        exit(1);
    }
    return (int64_t)v;
}

int main(int argc, char **argv) {
    const int64_t t_main = now_ns();

    int64_t strategies = 48, bars = -1, workers = 0;
    const char *dataset = "default";
    bool per_strategy = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--per-strategy")) {
            per_strategy = true;
        } else if (i + 1 < argc && !strcmp(a, "--strategies")) {
            strategies = parse_int(argv[++i], a);
        } else if (i + 1 < argc && !strcmp(a, "--bars")) {
            bars = parse_int(argv[++i], a);
        } else if (i + 1 < argc && !strcmp(a, "--workers")) {
            workers = parse_int(argv[++i], a);
        } else if (i + 1 < argc && !strcmp(a, "--dataset")) {
            dataset = argv[++i];
        } else {
            die("unknown or incomplete argument");
        }
    }
    if (bars < 0) { /* SPEC 2.2: edge datasets default to 5000 bars */
        if (!strcmp(dataset, "default"))
            bars = 150000;
        else if (!strcmp(dataset, "long"))
            bars = 2000000;
        else
            bars = 5000;
    }
    if (strategies < 1) die("--strategies must be >= 1");

    Dataset ds;
    const int64_t t_gen0 = now_ns();
    if (dataset_generate(&ds, dataset, bars) != 0) die("unknown dataset or invalid bar count");
    const int64_t gen_ns = now_ns() - t_gen0;

    StrategyResult *results = xmalloc((size_t)strategies * sizeof(StrategyResult));
    int64_t spawn_ns = 0, compute_ns = 0;

    if (workers == 0) {
        const int64_t t0 = now_ns();
        for (int64_t s = 0; s < strategies; s++) run_strategy(s, &ds, &results[s]);
        compute_ns = now_ns() - t0;
    } else {
        Pool pool = {.ds = &ds, .results = results, .strategies = strategies, .ready = 0, .go = false};
        atomic_init(&pool.next, 0);
        pthread_mutex_init(&pool.mu, NULL);
        pthread_cond_init(&pool.cv, NULL);
        pthread_t *threads = xmalloc((size_t)workers * sizeof(pthread_t));

        const int64_t t_spawn0 = now_ns();
        for (int64_t w = 0; w < workers; w++) {
            if (pthread_create(&threads[w], NULL, worker_main, &pool) != 0) {
                fprintf(stderr, "pthread_create failed\n");
                return 1;
            }
        }
        pthread_mutex_lock(&pool.mu);
        while (pool.ready < workers) pthread_cond_wait(&pool.cv, &pool.mu);
        const int64_t t_release = now_ns();
        spawn_ns = t_release - t_spawn0;
        pool.go = true;
        pthread_cond_broadcast(&pool.cv);
        pthread_mutex_unlock(&pool.mu);

        for (int64_t w = 0; w < workers; w++) pthread_join(threads[w], NULL);
        compute_ns = now_ns() - t_release;

        xfree(threads);
        pthread_cond_destroy(&pool.cv);
        pthread_mutex_destroy(&pool.mu);
    }

    const Aggregate agg = aggregate(results, strategies);
    const int64_t total_ns = now_ns() - t_main;

    printf("{\"lang\":\"c\",\"strategies\":%" PRId64 ",\"bars\":%" PRId64 ",\"workers\":%" PRId64
           ",\"dataset\":\"%s\",\"gen_ns\":%" PRId64 ",\"spawn_ns\":%" PRId64 ",\"compute_ns\":%" PRId64
           ",\"total_ns\":%" PRId64 ",\"total_trades\":%" PRId64 ",\"sum_equity\":\"%.6f\","
           "\"sum_equity_bits\":\"%016" PRIx64 "\",\"strategies_hash\":%" PRIu32,
           strategies, bars, workers, dataset, gen_ns, spawn_ns, compute_ns, total_ns, agg.total_trades,
           agg.sum_equity, f64_bits(agg.sum_equity), agg.strategies_hash);
    if (per_strategy) {
        fputc(',', stdout);
        print_per_strategy(stdout, results, strategies);
    }
    fputs("}\n", stdout);

    xfree(results);
    dataset_free(&ds);
    return 0;
}
