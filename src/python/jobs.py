"""POST /jobs pieces shared by httpserver.py (SPEC 6.3, in-process pool) and controlplane.py (SPEC 6.2):
request validation, task splitting, the pool task function and the SPEC 2.5 reply."""
import time

import orjson

import backtest_core as bt

DATASETS = ("default", "flat", "uptrend", "downtrend", "zero_volume", "missing", "extreme", "losing", "long")
MAX_STRATEGIES = 1_000_000
MAX_BARS = 5_000_000


def _int(v):
    return type(v) is int  # rejects bool and 12.0


def parse_job(raw):
    """-> (spec dict, None) or (None, error message). Same limits as the TypeScript jobs.ts."""
    try:
        o = orjson.loads(raw)
    except orjson.JSONDecodeError:
        return None, "malformed JSON"
    if type(o) is not dict:
        return None, "body must be a JSON object"
    S, B, C = o.get("strategies"), o.get("bars"), o.get("chunk")
    name, ship = o.get("dataset", "default"), o.get("ship_data", False)
    if not _int(S) or not 1 <= S <= MAX_STRATEGIES:
        return None, "strategies must be an int in 1..1000000"
    if not _int(B) or not 1 <= B <= MAX_BARS:
        return None, "bars must be an int in 1..5000000"
    if not _int(C) or C < 1:
        return None, "chunk must be an int >= 1"
    if name not in DATASETS:
        return None, "unknown dataset"
    if type(ship) is not bool:
        return None, "ship_data must be a boolean"
    return {"strategies": S, "bars": B, "dataset": name, "chunk": C, "ship_data": ship}, None


def split(S, chunk):
    return [(start, min(chunk, S - start)) for start in range(0, S, chunk)]


_cache = {}


def dataset(name, bars):
    """(high, low, close, volume) lists, generated once per (name, bars) in this process."""
    d = _cache.get((name, bars))
    if d is None:
        d = _cache[(name, bars)] = bt.gen_dataset(name, bars)[1:]
    return d


def run_task(name, bars, start, count, data=None):
    """Pool task: strategies [start, start+count) sequentially. data = shipped (h, l, c, v), else the
    per-process cached dataset (data by reference). -> (list of result tuples, compute_ns)."""
    h, l, c, v = data if data is not None else dataset(name, bars)
    t0 = time.perf_counter_ns()
    res = [bt.run_strategy(s, h, l, c, v) for s in range(start, start + count)]
    return res, time.perf_counter_ns() - t0


def reply(results, tasks, elapsed_ns, compute_sum, retries=0):
    """results: result tuples (s, trades, wins, losses, eq, dd) in any order, exactly one per s."""
    results.sort(key=lambda r: r[0])
    agg, _per = bt.aggregate(results)
    agg.update(tasks=tasks, elapsed_ns=elapsed_ns, worker_compute_ns_sum=compute_sum, retries=retries)
    return agg
