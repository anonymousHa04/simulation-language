"""Self-check: tlb_rust.run_strategies vs the §2 goldens (expected/v2). Run: ../../.venv/bin/python check.py"""
import json, os, sys
import numpy as np
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "../..")]
import tlb_rust
from backtest_core import gen_dataset, aggregate

ROOT = os.path.join(HERE, "../../../..")
bad = 0
for name, B, S in [(d, 5000, 48) for d in ("default", "flat", "uptrend", "downtrend", "losing",
                   "zero_volume", "missing", "extreme")] + [("default", 150000, 48), ("default", 150000, 480)]:
    d = gen_dataset(name, B)
    h, l, c = (np.asarray(x, dtype=np.float64) for x in d[1:4])
    v = np.asarray(d[4], dtype=np.uint32)
    res = tlb_rust.run_strategies(h, l, c, v, 0, S // 2) + tlb_rust.run_strategies(h, l, c, v, S // 2, S - S // 2)
    agg, per = aggregate(res)
    g = json.load(open(os.path.join(ROOT, "expected/v2/%s_S%d_B%d.json" % (name, S, B))))
    ok = all(agg[k] == g[k] for k in agg) and per == g["per_strategy"]
    bad += not ok
    print("%-12s S=%d B=%d %s" % (name, S, B, "ok" if ok else "MISMATCH"))
for args in [(h[:10], l, c, v), (h, l, c, v.astype(np.int64)), (h[::2], l[::2], c[::2], v[::2])]:
    try:
        tlb_rust.run_strategies(*args, 0, 1); bad += 1; print("error path: no exception")
    except (ValueError, BufferError, TypeError):
        pass
print("ALL OK" if not bad else "FAILED")
sys.exit(bad != 0)
