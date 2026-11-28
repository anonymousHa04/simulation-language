#include "backtest_core.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

#include "common.h"

static const int FAST[6] = {5, 8, 12, 16, 20, 26};
static const int SLOW[8] = {30, 50, 80, 120, 160, 200, 250, 300};
static const double TH[4] = {0.0, 0.0005, 0.001, 0.002};

#define FEE 0.0005
#define SLIP 0.0002
#define CASH0 100000.0

/* ---- dataset generation (SPEC 2.1 / 2.2) ------------------------------- */

static void dataset_alloc(Dataset *ds, int64_t bars) {
    size_t n = (size_t)bars;
    ds->bars = bars;
    ds->open = xmalloc(n * sizeof(double));
    ds->high = xmalloc(n * sizeof(double));
    ds->low = xmalloc(n * sizeof(double));
    ds->close = xmalloc(n * sizeof(double));
    ds->volume = xmalloc(n * sizeof(uint32_t));
}

static void gen_default(Dataset *ds, int extreme) {
    XorShift32 r = rng_new(12345);
    double price = 100.0;
    for (int64_t i = 0; i < ds->bars; i++) {
        double u1 = rng_f64(&r);
        double u2 = rng_f64(&r);
        double u3 = rng_f64(&r);
        uint32_t vint = rng_next(&r);
        double vol;
        if (extreme)
            vol = 0.04;
        else
            vol = ((i / 5000) % 2 == 0) ? 0.01 : 0.02;
        double ret = (u1 - 0.5) * vol;
        if (extreme && i % 1000 == 999) ret = ret * 12.5;
        double o = price;
        double c = o * (1.0 + ret);
        double hi = (c > o ? c : o) * (1.0 + u2 * 0.005);
        double lo = (c < o ? c : o) * (1.0 - u3 * 0.005);
        ds->open[i] = o;
        ds->high[i] = hi;
        ds->low[i] = lo;
        ds->close[i] = c;
        ds->volume[i] = (vint % 1000000u) + 1000u;
        price = c;
    }
}

static void gen_trend(Dataset *ds, int up) {
    double prev = up ? 100.0 : 200.0;
    for (int64_t i = 0; i < ds->bars; i++) {
        double c = up ? 100.0 + 0.01 * (double)i : 200.0 - 0.01 * (double)i;
        double o = prev;
        ds->open[i] = o;
        ds->close[i] = c;
        ds->high[i] = up ? c + 0.05 : o + 0.05;
        ds->low[i] = up ? o - 0.05 : c - 0.05;
        ds->volume[i] = 1000;
        prev = c;
    }
}

static void gen_losing(Dataset *ds) {
    static const double LV[3] = {100.0, 101.0, 99.0};
    double prev = 100.0;
    for (int64_t i = 0; i < ds->bars; i++) {
        double c = LV[(i / 400) % 3];
        double o = prev;
        ds->open[i] = o;
        ds->close[i] = c;
        ds->high[i] = (c > o ? c : o) + 0.01;
        ds->low[i] = (c < o ? c : o) - 0.01;
        ds->volume[i] = 1000;
        prev = c;
    }
}

int dataset_generate(Dataset *ds, const char *name, int64_t bars) {
    memset(ds, 0, sizeof *ds);
    int known = !strcmp(name, "default") || !strcmp(name, "long") || !strcmp(name, "extreme") ||
                !strcmp(name, "zero_volume") || !strcmp(name, "missing") || !strcmp(name, "flat") ||
                !strcmp(name, "losing") || !strcmp(name, "uptrend") || !strcmp(name, "downtrend");
    if (!known || bars < 1) return -1;
    dataset_alloc(ds, bars);

    if (!strcmp(name, "default") || !strcmp(name, "long")) {
        gen_default(ds, 0);
    } else if (!strcmp(name, "extreme")) {
        gen_default(ds, 1);
    } else if (!strcmp(name, "zero_volume")) {
        gen_default(ds, 0);
        for (int64_t i = 0; i < bars; i++) ds->volume[i] = 0;
    } else if (!strcmp(name, "missing")) {
        gen_default(ds, 0);
        for (int64_t i = 0; i < bars; i++)
            if (i % 97 == 50) ds->close[i] = NAN;
    } else if (!strcmp(name, "flat")) {
        for (int64_t i = 0; i < bars; i++) {
            ds->open[i] = ds->high[i] = ds->low[i] = ds->close[i] = 100.0;
            ds->volume[i] = 1000;
        }
    } else if (!strcmp(name, "losing")) {
        gen_losing(ds);
    } else {
        gen_trend(ds, !strcmp(name, "uptrend"));
    }
    return 0;
}

void dataset_free(Dataset *ds) {
    xfree(ds->open);
    xfree(ds->high);
    xfree(ds->low);
    xfree(ds->close);
    xfree(ds->volume);
    memset(ds, 0, sizeof *ds);
}

/* ---- per-strategy simulation (SPEC 2.4) -------------------------------- */

typedef struct {
    double cash;
    int64_t qty;
    double entry_cost;
    int64_t trades, wins, losses;
} Book;

static inline void sell(Book *b, double px) {
    double fill = px * (1.0 - SLIP);
    double proceeds = (double)b->qty * fill;
    double fee = proceeds * FEE;
    b->cash = b->cash + proceeds - fee;
    double pnl = (proceeds - fee) - b->entry_cost;
    if (pnl > 0)
        b->wins++;
    else
        b->losses++;
    b->qty = 0;
    b->trades++;
}

void run_strategy(int64_t s, const Dataset *ds, StrategyResult *out) {
    run_strategy_params(FAST[s % 6], SLOW[(s / 6) % 8], TH[(s / 48) % 4], ds, out);
    out->s = s;
}

void run_strategy_params(int fast, int slow, double th, const Dataset *ds, StrategyResult *out) {
    const double af = 2.0 / ((double)fast + 1.0);
    const double as = 2.0 / ((double)slow + 1.0);

    const double *high = ds->high, *low = ds->low, *close = ds->close;
    const uint32_t *volume = ds->volume;
    const int64_t B = ds->bars;

    double ema_f = close[0], ema_s = close[0], rng_ema = high[0] - low[0];
    double last = close[0];
    double peak = CASH0, max_dd = 0.0;
    Book b = {CASH0, 0, 0.0, 0, 0, 0};

    for (int64_t i = 1; i < B; i++) {
        double c = close[i];
        if (isnan(c)) continue;
        ema_f = ema_f + af * (c - ema_f);
        ema_s = ema_s + as * (c - ema_s);
        rng_ema = rng_ema + as * ((high[i] - low[i]) - rng_ema);
        last = c;
        if (i >= slow) {
            double diff = (ema_f - ema_s) / ema_s;
            if (b.qty == 0) {
                if (diff > th && volume[i] > 0 && (rng_ema / c) < 0.02) {
                    double fill = c * (1.0 + SLIP);
                    int64_t q = (int64_t)floor((b.cash * 0.95) / (fill * (1.0 + FEE)));
                    if (q > 0) {
                        double cost = (double)q * fill;
                        double fee = cost * FEE;
                        b.cash = b.cash - cost - fee;
                        b.qty = q;
                        b.entry_cost = cost + fee;
                        b.trades++;
                    }
                }
            } else if (diff < -th) {
                sell(&b, c);
            }
        }
        double equity = b.cash + (double)b.qty * c;
        if (equity > peak) peak = equity;
        double dd = (peak - equity) / peak;
        if (dd > max_dd) max_dd = dd;
    }
    if (b.qty > 0) sell(&b, last); /* forced exit; does not touch peak/max_dd */

    out->s = 0;
    out->trades = b.trades;
    out->wins = b.wins;
    out->losses = b.losses;
    out->final_equity = b.cash;
    out->max_dd = max_dd;
}

/* ---- aggregate (SPEC 2.5) ---------------------------------------------- */

Aggregate aggregate(const StrategyResult *results, int64_t n) {
    Aggregate a = {0, 0.0, FNV_OFFSET};
    char part[160];
    for (int64_t i = 0; i < n; i++) {
        const StrategyResult *r = &results[i];
        a.total_trades += r->trades;
        a.sum_equity = a.sum_equity + r->final_equity;
        /* FNV-1a is a streaming hash, so hashing each part in turn equals hashing the concatenation. */
        int len = snprintf(part, sizeof part, "%" PRId64 ":%" PRId64 ":%" PRId64 ":%" PRId64 ":%.6f:%.9f;", r->s,
                           r->trades, r->wins, r->losses, r->final_equity, r->max_dd);
        if (len < 0 || (size_t)len >= sizeof part) len = (int)strlen(part);
        a.strategies_hash = fnv1a32_update(a.strategies_hash, (const uint8_t *)part, (size_t)len);
    }
    return a;
}

void print_per_strategy(FILE *f, const StrategyResult *results, int64_t n) {
    fputs("\"per_strategy\":[", f);
    for (int64_t i = 0; i < n; i++) {
        const StrategyResult *r = &results[i];
        fprintf(f,
                "%s{\"s\":%" PRId64 ",\"trades\":%" PRId64 ",\"wins\":%" PRId64 ",\"losses\":%" PRId64
                ",\"final_equity\":\"%.6f\",\"final_equity_bits\":\"%016" PRIx64 "\",\"max_dd\":\"%.9f\","
                "\"max_dd_bits\":\"%016" PRIx64 "\"}",
                i ? "," : "", r->s, r->trades, r->wins, r->losses, r->final_equity, f64_bits(r->final_equity),
                r->max_dd, f64_bits(r->max_dd));
    }
    fputc(']', f);
}
