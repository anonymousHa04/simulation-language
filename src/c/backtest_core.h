/* Backtest kernel (SPEC.md section 2), shared by v1bench trading_seq and backtest. */
#ifndef BACKTEST_CORE_H
#define BACKTEST_CORE_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    int64_t bars;
    double *open, *high, *low, *close;
    uint32_t *volume;
} Dataset;

typedef struct {
    int64_t s;
    int64_t trades, wins, losses;
    double final_equity;
    double max_dd;
} StrategyResult;

typedef struct {
    int64_t total_trades;
    double sum_equity;
    uint32_t strategies_hash;
} Aggregate;

/* Returns 0 on success, -1 if the dataset name is unknown. */
int dataset_generate(Dataset *ds, const char *name, int64_t bars);
void dataset_free(Dataset *ds);

void run_strategy(int64_t s, const Dataset *ds, StrategyResult *out);

/* The §2.4 kernel with explicit parameters (used by the V3 /backtest endpoint).
 * Runs over all ds->bars bars; pass a Dataset view with a smaller `bars` to use a prefix.
 * out->s is set to 0. */
void run_strategy_params(int fast, int slow, double th, const Dataset *ds, StrategyResult *out);

#define BT_FEE 0.0005
#define BT_SLIP 0.0002

/* results[] must be indexed by strategy (results[i].s == i). */
Aggregate aggregate(const StrategyResult *results, int64_t n);

/* Writes `"per_strategy":[...]` (without a leading comma). */
void print_per_strategy(FILE *f, const StrategyResult *results, int64_t n);

#endif /* BACKTEST_CORE_H */
