"""Parameterised copy of the SPEC §2.4 kernel (src/python/backtest_core.run_strategy takes a strategy
index; the V3 /backtest endpoint takes fast/slow/threshold directly). Also the §5.1 /orders math.
Pure Python, stdlib only; reuses backtest_core's dataset generator and constants (unmodified)."""
import math
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src", "python"))
from backtest_core import gen_dataset, FEE, SLIP, CASH0  # noqa: E402

NBARS = 10000
_DS = None


def dataset():
    """The §5.1 server dataset: default generator, B=10000. Returns (o, h, l, c, v)."""
    global _DS
    if _DS is None:
        _DS = gen_dataset("default", NBARS)
    return _DS


def run_params(fast, slow, th, high, low, close, volume):
    """§2.4 with explicit parameters. Returns dict(trades, wins, losses, final_equity, max_dd)."""
    af = 2.0 / (float(fast) + 1.0)
    as_ = 2.0 / (float(slow) + 1.0)
    B = len(close)
    ema_f = close[0]; ema_s = close[0]; rng_ema = high[0] - low[0]
    cash = CASH0; qty = 0; entry_cost = 0.0; last = close[0]
    peak = CASH0; max_dd = 0.0; trades = 0; wins = 0; losses = 0
    floor = math.floor
    for i in range(1, B):
        c = close[i]
        if c != c:
            continue
        ema_f = ema_f + af * (c - ema_f)
        ema_s = ema_s + as_ * (c - ema_s)
        rng_ema = rng_ema + as_ * ((high[i] - low[i]) - rng_ema)
        last = c
        if i >= slow:
            diff = (ema_f - ema_s) / ema_s
            if qty == 0:
                if diff > th and volume[i] > 0 and (rng_ema / c) < 0.02:
                    fill = c * (1.0 + SLIP)
                    q = floor((cash * 0.95) / (fill * (1.0 + FEE)))
                    if q > 0:
                        cost = float(q) * fill
                        fee = cost * FEE
                        cash = cash - cost - fee
                        qty = q; entry_cost = cost + fee; trades += 1
            elif diff < -th:
                fill = c * (1.0 - SLIP)
                proceeds = float(qty) * fill
                fee = proceeds * FEE
                cash = cash + proceeds - fee
                pnl = (proceeds - fee) - entry_cost
                if pnl > 0:
                    wins += 1
                else:
                    losses += 1
                qty = 0; trades += 1
        equity = cash + float(qty) * c
        if equity > peak:
            peak = equity
        dd = (peak - equity) / peak
        if dd > max_dd:
            max_dd = dd
    if qty > 0:
        fill = last * (1.0 - SLIP)
        proceeds = float(qty) * fill
        fee = proceeds * FEE
        cash = cash + proceeds - fee
        pnl = (proceeds - fee) - entry_cost
        if pnl > 0:
            wins += 1
        else:
            losses += 1
        qty = 0; trades += 1
    return {"trades": trades, "wins": wins, "losses": losses, "final_equity": cash, "max_dd": max_dd}


def backtest_endpoint(fast, slow, th, bars):
    """What POST /backtest must return: §2.4 on the first `bars` bars of the B=10000 dataset."""
    o, h, l, c, v = dataset()
    return run_params(fast, slow, th, h[:bars], l[:bars], c[:bars], v[:bars])


def order_fill(side, qty):
    """§5.1 /orders: (fill_price, fee) for a filled order."""
    mark = dataset()[3][NBARS - 1]
    fill = mark * (1.0 + SLIP) if side == "buy" else mark * (1.0 - SLIP)
    fee = float(qty) * fill * FEE
    return fill, fee


if __name__ == "__main__":
    import json
    # Self-check: strategy index 0 params on B=5000 via run_params must equal backtest_core.run_strategy.
    from backtest_core import run_strategy, params
    o, h, l, c, v = gen_dataset("default", 5000)
    for s in (0, 7, 50, 100, 191):
        f, sl, th = params(s)
        a = run_params(f, sl, th, h, l, c, v)
        b = run_strategy(s, h, l, c, v)
        assert (a["trades"], a["wins"], a["losses"], a["final_equity"], a["max_dd"]) == b[1:], (s, a, b)
    print(json.dumps(backtest_endpoint(5, 30, 0.0, 10000)))
    print("ref_kernel self-check ok")
