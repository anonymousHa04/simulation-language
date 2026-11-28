"""V2 program `backtest` (SPEC.md sections 2 and 3). Pure CPython + multiprocessing.

usage: backtest.py --strategies S --bars B --workers W [--dataset default] [--per-strategy]
                   [--start-method spawn|fork|forkserver] [--share shm|copy|pickle]
                   [--mode processes|threads] [--lang LABEL]

--mode threads: W threading.Thread workers sharing the plain lists (GIL experiment; see NOTES).

--workers 0   sequential in the main process, no multiprocessing machinery at all.
--workers W   multiprocessing.Pool(W); strategies handed out one at a time via
              imap_unordered(chunksize=1) (dynamic distribution).

Dataset sharing (--share, see NOTES.md):
  shm     (default) parent copies high/low/close (float64) and volume (int64) into ONE
          multiprocessing.shared_memory block; workers attach and wrap it zero-copy with
          memoryview.cast('d') / .cast('q'). The kernel indexes the memoryviews directly.
  copy    same shared block, but each worker converts its views to Python lists once
          during initialization (one O(B) copy per worker, counted in spawn_ns).
  pickle  no shared memory: the lists are passed as Pool initializer args, i.e. pickled
          by the parent and unpickled by every worker (counted in spawn_ns).
"""
import time

_T_MAIN = time.perf_counter_ns()  # "process main entry" (before the heavier imports)

import sys
import json
import multiprocessing as mp
from array import array
from multiprocessing import shared_memory

import backtest_core as bt

# ---------------------------------------------------------------- worker side
_W = None  # (high, low, close, volume) as seen by this worker
_SHM = None  # keep the SharedMemory object alive while the views exist
_BARRIER = None


def _init_shm(barrier, name, B, to_list):
    global _W, _SHM, _BARRIER
    _BARRIER = barrier
    shm = shared_memory.SharedMemory(name=name, track=False)
    _SHM = shm
    buf = shm.buf
    nd = 8 * B
    high = buf[0:nd].cast("d")
    low = buf[nd:2 * nd].cast("d")
    close = buf[2 * nd:3 * nd].cast("d")
    volume = buf[3 * nd:4 * nd].cast("q")
    if to_list:
        high, low, close, volume = high.tolist(), low.tolist(), close.tolist(), volume.tolist()
    _W = (high, low, close, volume)


def _init_pickle(barrier, high, low, close, volume):
    global _W, _BARRIER
    _BARRIER = barrier
    _W = (high, low, close, volume)


def _ready(_):
    # Every worker must run exactly one of these: the barrier only opens once all W
    # workers are alive, initialized and blocked here. (Synchronization primitives can
    # only be handed to workers at process creation, hence via the initializer.)
    _BARRIER.wait()
    return 0


def _work(s):
    h, l, c, v = _W
    return bt.run_strategy(s, h, l, c, v)


# ---------------------------------------------------------------- threads mode
def run_threads(S, W, h, l, c, v):
    """W threads over the SAME plain lists, pulling strategy indices from a shared counter
    under a lock (dynamic distribution). Under the GIL build this serializes; under the
    free-threaded build (PYTHON_GIL=0) it runs in parallel."""
    import threading
    results = [None] * S
    lock = threading.Lock()
    nxt = [0]
    ready = threading.Barrier(W + 1)
    go = threading.Event()
    run = bt.run_strategy

    def worker():
        ready.wait()
        go.wait()
        while True:
            with lock:
                s = nxt[0]
                nxt[0] = s + 1
            if s >= S:
                return
            results[s] = run(s, h, l, c, v)

    t0 = time.perf_counter_ns()
    threads = [threading.Thread(target=worker) for _ in range(W)]
    for t in threads:
        t.start()
    ready.wait()
    spawn_ns = time.perf_counter_ns() - t0
    t0 = time.perf_counter_ns()
    go.set()
    for t in threads:
        t.join()
    compute_ns = time.perf_counter_ns() - t0
    return results, spawn_ns, compute_ns


# ---------------------------------------------------------------- parent side
def parse(argv):
    a = {"strategies": 48, "bars": None, "workers": 0, "dataset": "default",
         "per_strategy": False, "start_method": "spawn", "share": "shm",
         "mode": "processes", "lang": "python"}
    i = 0
    while i < len(argv):
        k = argv[i]
        if k == "--per-strategy":
            a["per_strategy"] = True; i += 1; continue
        if i + 1 >= len(argv):
            raise SystemExit("missing value for " + k)
        val = argv[i + 1]
        if k == "--strategies": a["strategies"] = int(val)
        elif k == "--bars": a["bars"] = int(val)
        elif k == "--workers": a["workers"] = int(val)
        elif k == "--dataset": a["dataset"] = val
        elif k == "--start-method": a["start_method"] = val
        elif k == "--share": a["share"] = val
        elif k == "--mode": a["mode"] = val
        elif k == "--lang": a["lang"] = val
        else: raise SystemExit("unknown arg " + k)
        i += 2
    if a["bars"] is None:
        a["bars"] = 150_000 if a["dataset"] == "default" else (
            2_000_000 if a["dataset"] == "long" else 5000)
    if a["share"] not in ("shm", "copy", "pickle"):
        raise SystemExit("--share must be shm|copy|pickle")
    if a["mode"] not in ("processes", "threads"):
        raise SystemExit("--mode must be processes|threads")
    return a


def main():
    a = parse(sys.argv[1:])
    S, B, W, ds = a["strategies"], a["bars"], a["workers"], a["dataset"]

    t0 = time.perf_counter_ns()
    o, h, l, c, v = bt.gen_dataset(ds, B)
    gen_ns = time.perf_counter_ns() - t0

    pool = None
    shm = None
    if W == 0:
        spawn_ns = 0
        t0 = time.perf_counter_ns()
        results = [bt.run_strategy(s, h, l, c, v) for s in range(S)]
        compute_ns = time.perf_counter_ns() - t0
    elif a["mode"] == "threads":
        results, spawn_ns, compute_ns = run_threads(S, W, h, l, c, v)
    else:
        ctx = mp.get_context(a["start_method"])
        t0 = time.perf_counter_ns()
        # Setting up the sharing is part of getting the workers ready -> spawn_ns.
        barrier = ctx.Barrier(W)
        if a["share"] == "pickle":
            init, initargs = _init_pickle, (barrier, h, l, c, v)
        else:
            nd = 8 * B
            shm = shared_memory.SharedMemory(create=True, size=max(1, 4 * nd))
            buf = shm.buf
            buf[0:nd].cast("d")[:] = memoryview_of("d", h)
            buf[nd:2 * nd].cast("d")[:] = memoryview_of("d", l)
            buf[2 * nd:3 * nd].cast("d")[:] = memoryview_of("d", c)
            buf[3 * nd:4 * nd].cast("q")[:] = memoryview_of("q", v)
            init, initargs = _init_shm, (barrier, shm.name, B, a["share"] == "copy")
        pool = ctx.Pool(W, initializer=init, initargs=initargs)
        pool.map(_ready, range(W), chunksize=1)
        spawn_ns = time.perf_counter_ns() - t0

        t0 = time.perf_counter_ns()
        results = list(pool.imap_unordered(_work, range(S), chunksize=1))
        compute_ns = time.perf_counter_ns() - t0

    results.sort(key=lambda r: r[0])
    agg, per = bt.aggregate(results)
    out = {"lang": a["lang"], "strategies": S, "bars": B, "workers": W, "dataset": ds,
           "gen_ns": gen_ns, "spawn_ns": spawn_ns, "compute_ns": compute_ns, "total_ns": 0}
    out.update(agg)
    if W and a["mode"] == "threads":
        out["mode"] = "threads"
        gil = getattr(sys, "_is_gil_enabled", lambda: True)()
        out["gil_enabled"] = gil
    elif W:
        out["start_method"] = a["start_method"]
        out["share"] = a["share"]
    if a["per_strategy"]:
        out["per_strategy"] = per
    out["total_ns"] = time.perf_counter_ns() - _T_MAIN
    sys.stdout.write(json.dumps(out) + "\n")
    sys.stdout.flush()

    # Teardown happens after printing (outside total_ns, but inside process wall time).
    if pool is not None:
        pool.close()
        pool.join()
    if shm is not None:
        shm.close()
        shm.unlink()


def memoryview_of(typecode, seq):
    return memoryview(array(typecode, seq))


if __name__ == "__main__":
    main()
