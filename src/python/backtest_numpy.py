"""V2 `backtest`, vectorized NumPy variant ("python-numpy").

DIFFERENT ALGORITHMIC LAYOUT than the reference: instead of one scalar loop per strategy,
it loops over the bars ONCE and advances all S strategies together; every per-strategy state
variable is a float64/int64 NumPy array of length S. Every arithmetic step is the same IEEE
elementwise operation, in the same order, as SPEC.md 2.4, so results are bit-identical.

Notes on exactness:
* qty is held as a float64 array holding floor(...) (an integer-valued double). The reference
  does int(floor(x)) then float(q); for |q| < 2**53 that round trip is exact, so
  q * fill and qty * c are the same products.
* peak = maximum(peak, equity) equals "if equity > peak: peak = equity" (no NaNs reach here:
  NaN closes are skipped for the whole bar, which is shared across strategies).
* Entries and exits are rare, so the masked update code only runs when a mask is non-empty.

--workers is accepted for CLI compatibility; only 0 is supported (spawn_ns = 0).
"""
import time

_T_MAIN = time.perf_counter_ns()

import sys
import json
import numpy as np

import backtest_core as bt
from backtest import parse


def run_vectorized(S, high, low, close, volume):
    FEE, SLIP, CASH0 = bt.FEE, bt.SLIP, bt.CASH0
    P = [bt.params(s) for s in range(S)]
    fast = np.array([p[0] for p in P], dtype=np.float64)
    slow_i = np.array([p[1] for p in P], dtype=np.int64)
    th = np.array([p[2] for p in P], dtype=np.float64)
    neg_th = -th
    af = 2.0 / (fast + 1.0)
    as_ = 2.0 / (slow_i.astype(np.float64) + 1.0)
    B = len(close)

    c0 = close[0]
    ema_f = np.full(S, c0)
    ema_s = np.full(S, c0)
    rng_ema = np.full(S, high[0] - low[0])
    cash = np.full(S, CASH0)
    qty = np.zeros(S)               # integer-valued doubles
    entry_cost = np.zeros(S)
    peak = np.full(S, CASH0)
    max_dd = np.zeros(S)
    trades = np.zeros(S, dtype=np.int64)
    wins = np.zeros(S, dtype=np.int64)
    losses = np.zeros(S, dtype=np.int64)
    last = c0

    # scratch buffers (avoid per-bar allocation)
    t1 = np.empty(S); diff = np.empty(S); equity = np.empty(S); dd = np.empty(S)
    m1 = np.empty(S, dtype=bool); m2 = np.empty(S, dtype=bool)
    flat = np.empty(S, dtype=bool)
    sub, mul, add, div = np.subtract, np.multiply, np.add, np.divide
    greater, less, logical_and = np.greater, np.less, np.logical_and
    maximum = np.maximum
    max_slow = int(slow_i.max()) if S else 0
    min_slow = int(slow_i.min()) if S else B
    one_slip_p = 1.0 + SLIP
    one_slip_m = 1.0 - SLIP
    one_fee = 1.0 + FEE

    for i in range(1, B):
        c = close[i]
        if c != c:
            continue
        # ema_f = ema_f + af * (c - ema_f)
        sub(c, ema_f, out=t1); mul(af, t1, out=t1); add(ema_f, t1, out=ema_f)
        sub(c, ema_s, out=t1); mul(as_, t1, out=t1); add(ema_s, t1, out=ema_s)
        r = high[i] - low[i]
        sub(r, rng_ema, out=t1); mul(as_, t1, out=t1); add(rng_ema, t1, out=rng_ema)
        last = c
        if i >= min_slow:
            sub(ema_f, ema_s, out=diff); div(diff, ema_s, out=diff)
            np.equal(qty, 0.0, out=flat)
            if i < max_slow:
                active = slow_i <= i
            else:
                active = None
            # ---- entries: qty == 0 and diff > th and volume > 0 and rng_ema / c < 0.02
            if volume[i] > 0:
                greater(diff, th, out=m1); logical_and(m1, flat, out=m1)
                if active is not None:
                    logical_and(m1, active, out=m1)
                if m1.any():
                    div(rng_ema, c, out=t1); less(t1, 0.02, out=m2)
                    logical_and(m1, m2, out=m1)
                    if m1.any():
                        fill = c * one_slip_p
                        q = np.floor((cash * 0.95) / (fill * one_fee))
                        m = m1 & (q > 0.0)
                        if m.any():
                            cost = q * fill
                            fee = cost * FEE
                            cash = np.where(m, (cash - cost) - fee, cash)
                            qty = np.where(m, q, qty)
                            entry_cost = np.where(m, cost + fee, entry_cost)
                            trades += m
            # ---- exits: qty != 0 (at bar start) and diff < -th
            less(diff, neg_th, out=m2)
            np.logical_not(flat, out=flat)  # flat now means "in position at bar start"
            logical_and(m2, flat, out=m2)
            if active is not None:
                logical_and(m2, active, out=m2)
            if m2.any():
                m = m2.copy()
                cash, qty, entry_cost = _sell(m, c * one_slip_m, cash, qty, entry_cost,
                                              trades, wins, losses, FEE)
        # equity = cash + qty * c
        mul(qty, c, out=equity); add(cash, equity, out=equity)
        maximum(peak, equity, out=peak)
        sub(peak, equity, out=dd); div(dd, peak, out=dd)
        maximum(max_dd, dd, out=max_dd)

    m = qty > 0.0
    if m.any():
        cash, qty, entry_cost = _sell(m, last * one_slip_m, cash, qty, entry_cost,
                                      trades, wins, losses, FEE)
    return [(s, int(trades[s]), int(wins[s]), int(losses[s]), float(cash[s]), float(max_dd[s]))
            for s in range(S)]


def _sell(m, fill, cash, qty, entry_cost, trades, wins, losses, FEE):
    proceeds = qty * fill
    fee = proceeds * FEE
    new_cash = (cash + proceeds) - fee
    pnl = (proceeds - fee) - entry_cost
    win = pnl > 0.0
    wins += m & win
    losses += m & ~win
    trades += m
    cash = np.where(m, new_cash, cash)
    qty = np.where(m, 0.0, qty)
    return cash, qty, entry_cost


def main():
    a = parse(sys.argv[1:])
    S, B, W, ds = a["strategies"], a["bars"], a["workers"], a["dataset"]
    if W != 0:
        sys.stderr.write("backtest_numpy: --workers ignored (vectorized, single process)\n")

    t0 = time.perf_counter_ns()
    o, h, l, c, v = bt.gen_dataset(ds, B)
    # The bar loop is scalar per bar, so plain Python lists are the fastest per-bar source
    # (indexing a NumPy array per element is slower and returns np.float64 scalars).
    gen_ns = time.perf_counter_ns() - t0

    t0 = time.perf_counter_ns()
    results = run_vectorized(S, h, l, c, v)
    compute_ns = time.perf_counter_ns() - t0

    agg, per = bt.aggregate(results)
    out = {"lang": "python-numpy", "strategies": S, "bars": B, "workers": 0, "dataset": ds,
           "gen_ns": gen_ns, "spawn_ns": 0, "compute_ns": compute_ns, "total_ns": 0}
    out.update(agg)
    if a["per_strategy"]:
        out["per_strategy"] = per
    out["total_ns"] = time.perf_counter_ns() - _T_MAIN
    print(json.dumps(out))


if __name__ == "__main__":
    main()
