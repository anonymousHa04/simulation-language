"""Backtest kernel (SPEC.md section 2). Pure Python."""
import math
from common import XorShift32, bits, fnv1a32

FAST = [5, 8, 12, 16, 20, 26]
SLOW = [30, 50, 80, 120, 160, 200, 250, 300]
TH = [0.0, 0.0005, 0.001, 0.002]
FEE = 0.0005
SLIP = 0.0002
CASH0 = 100000.0


def gen_default(B, vol_lo=0.01, vol_hi=0.02, extreme=False):
    r = XorShift32(12345)
    o_ = [0.0] * B; h_ = [0.0] * B; l_ = [0.0] * B; c_ = [0.0] * B; v_ = [0] * B
    price = 100.0
    for i in range(B):
        u1 = r.f64(); u2 = r.f64(); u3 = r.f64(); vint = r.next()
        if extreme:
            vol = 0.04
        else:
            vol = vol_lo if ((i // 5000) % 2 == 0) else vol_hi
        ret = (u1 - 0.5) * vol
        if extreme and i % 1000 == 999:
            ret = ret * 12.5
        o = price
        c = o * (1.0 + ret)
        h = max(o, c) * (1.0 + u2 * 0.005)
        l = min(o, c) * (1.0 - u3 * 0.005)
        o_[i] = o; h_[i] = h; l_[i] = l; c_[i] = c; v_[i] = (vint % 1000000) + 1000
        price = c
    return o_, h_, l_, c_, v_


def gen_dataset(name, B):
    if name == "default":
        return gen_default(B)
    if name == "long":
        return gen_default(B)
    if name == "extreme":
        return gen_default(B, extreme=True)
    if name == "zero_volume":
        o, h, l, c, v = gen_default(B)
        return o, h, l, c, [0] * B
    if name == "missing":
        o, h, l, c, v = gen_default(B)
        for i in range(B):
            if i % 97 == 50:
                c[i] = float("nan")
        return o, h, l, c, v
    if name == "flat":
        return [100.0] * B, [100.0] * B, [100.0] * B, [100.0] * B, [1000] * B
    if name == "losing":
        LV = [100.0, 101.0, 99.0]
        o_ = [0.0] * B; h_ = [0.0] * B; l_ = [0.0] * B; c_ = [0.0] * B
        prev = 100.0
        for i in range(B):
            c = LV[(i // 400) % 3]; o = prev
            o_[i] = o; c_[i] = c; h_[i] = max(o, c) + 0.01; l_[i] = min(o, c) - 0.01
            prev = c
        return o_, h_, l_, c_, [1000] * B
    if name in ("uptrend", "downtrend"):
        up = name == "uptrend"
        o_ = [0.0] * B; h_ = [0.0] * B; l_ = [0.0] * B; c_ = [0.0] * B
        prev = 100.0 if up else 200.0
        for i in range(B):
            c = (100.0 + 0.01 * float(i)) if up else (200.0 - 0.01 * float(i))
            o = prev
            if up:
                h = c + 0.05; l = o - 0.05
            else:
                h = o + 0.05; l = c - 0.05
            o_[i] = o; h_[i] = h; l_[i] = l; c_[i] = c
            prev = c
        return o_, h_, l_, c_, [1000] * B
    raise SystemExit("unknown dataset " + name)


def params(s):
    return FAST[s % 6], SLOW[(s // 6) % 8], TH[(s // 48) % 4]


def run_strategy(s, high, low, close, volume):
    fast, slow, th = params(s)
    return (s,) + run_params(fast, slow, th, high, low, close, volume)


def run_params(fast, slow, th, high, low, close, volume):
    """SPEC 2.4 for explicit parameters. Returns (trades, wins, losses, final_equity, max_dd)."""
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
    return (trades, wins, losses, cash, max_dd)


def aggregate(results):
    """results: list of tuples indexed by s (sorted)."""
    total_trades = 0
    sum_eq = 0.0
    parts = []
    per = []
    for (s, trades, wins, losses, eq, dd) in results:
        total_trades += trades
        sum_eq = sum_eq + eq
        parts.append("%d:%d:%d:%d:%.6f:%.9f;" % (s, trades, wins, losses, eq, dd))
        per.append({"s": s, "trades": trades, "wins": wins, "losses": losses,
                    "final_equity": "%.6f" % eq, "final_equity_bits": bits(eq),
                    "max_dd": "%.9f" % dd, "max_dd_bits": bits(dd)})
    h = fnv1a32("".join(parts).encode("ascii"))
    agg = {"total_trades": total_trades, "sum_equity": "%.6f" % sum_eq,
           "sum_equity_bits": bits(sum_eq), "strategies_hash": h}
    return agg, per
