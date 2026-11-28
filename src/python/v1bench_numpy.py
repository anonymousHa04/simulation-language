"""V1 workloads, NumPy variants ("python-numpy"). Same CLI and JSON as v1bench.py.

Only workloads where NumPy is the idiomatic tool are implemented. Data generation still uses
the sequential xorshift32 stream (inherently serial, pure Python), and is timed as the spec
requires. Workloads not listed here exit with status 3 ("not applicable"):
  int_arith, float_arith (serial recurrences), mem_random (dependent pointer chase),
  hashmap (dict semantics), merge_sort (spec mandates the hand-written algorithm),
  hashing (FNV-1a is a serial dependency chain per byte: not vectorizable),
  lcs_dp (serial DP dependency), bfs (frontier BFS; would need scipy.sparse.csgraph).

matmul uses BLAS (A @ B -> Accelerate on macOS arm64) and np.sum (pairwise summation): its
result is NOT bit-identical to the golden; it matches within ~1e-12 relative (spec: 1e-9).
"""
import time


import sys
import json
import gc
from array import array
import numpy as np

from common import XorShift32, bits, M32
import backtest_core as bt
from v1bench import SIZES
from backtest_numpy import run_vectorized


def w_noop():
    return {}


def w_matmul(n):
    i = np.arange(n, dtype=np.int64)[:, None]
    j = np.arange(n, dtype=np.int64)[None, :]
    A = ((i * 7 + j * 3) % 101) / 101.0 - 0.5
    B = ((i * 5 + j * 11) % 103) / 103.0 - 0.5
    C = A @ B
    s = float(C.sum())
    c00 = float(C[0, 0])
    return {"sum": "%.6f" % s, "sum_bits": bits(s), "c00": "%.6f" % c00, "c00_bits": bits(c00)}


def _gen_u32(seed, N):
    nx = XorShift32(seed).next
    return np.frombuffer(array("I", [nx() for _ in range(N)]), dtype=np.uint32)


def w_mem_seq(M, passes):
    arr = _gen_u32(2463534242, M)
    acc = 0
    for _ in range(passes):
        # uint64 accumulation cannot overflow for M < 2**32; wrap to u32 afterwards
        acc = (acc + int(arr.sum(dtype=np.uint64))) & M32
    return {"acc": acc}


def w_sort_std(N):
    data = np.sort(_gen_u32(42, N))
    idx = np.arange(N, dtype=np.uint32)
    acc = int((data ^ idx).sum(dtype=np.uint64)) & M32
    return {"acc": acc, "first": int(data[0]), "last": int(data[-1])}


def w_binary_search(N, Q):
    nx = XorShift32(12345).next
    steps = np.array([0] + [1 + (nx() % 8) for _ in range(N - 1)], dtype=np.int64)
    A = np.cumsum(steps)
    maxv = int(A[-1])
    t = np.array([nx() % (maxv + 1) for _ in range(Q)], dtype=np.int64)
    lo = np.searchsorted(A, t, side="left")  # lower_bound
    hit = lo < N
    found = int(np.count_nonzero(A[np.minimum(lo, N - 1)][hit] == t[hit]))
    acc = int(lo.sum(dtype=np.uint64)) & M32
    return {"found": found, "acc": acc}


def w_trading_seq(S, bars):
    o, h, l, c, v = bt.gen_dataset("default", bars)
    agg, _ = bt.aggregate(run_vectorized(S, h, l, c, v))
    return agg


def main():
    args = sys.argv[1:]
    if not args:
        raise SystemExit("usage: v1bench_numpy <workload> [--iters K] [--test]")
    wl = args[0]
    iters = int(args[args.index("--iters") + 1]) if "--iters" in args else 1
    test = "--test" in args
    fn = globals().get("w_" + wl)
    if wl not in SIZES:
        raise SystemExit("unknown workload " + wl)
    if fn is None:
        sys.stderr.write("python-numpy: workload %s not applicable (see v1bench_numpy.py)\n" % wl)
        sys.exit(3)
    params = SIZES[wl][1 if test else 0]
    times = []
    result = None
    gc0 = sum(s["collections"] for s in gc.get_stats())
    for _ in range(iters):
        t0 = time.perf_counter_ns()
        r = fn(**params)
        t1 = time.perf_counter_ns()
        times.append(t1 - t0)
        if result is not None and r != result:
            sys.stderr.write("checksum mismatch between iterations\n")
            sys.exit(2)
        result = r
    gc1 = sum(s["collections"] for s in gc.get_stats())
    out = {"lang": "python-numpy", "workload": wl, "size": "test" if test else "full",
           "iters_ns": times, "result": result, "alloc_count": None, "alloc_bytes": None,
           "gc_count": gc1 - gc0, "gc_pause_ns": None}
    print(json.dumps(out))


if __name__ == "__main__":
    main()
