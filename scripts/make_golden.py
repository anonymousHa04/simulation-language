"""Generate golden expected outputs from the Python reference implementation.
usage: python3 scripts/make_golden.py v1 test|full [workload...]
       python3 scripts/make_golden.py v2 <dataset> <S> <B>
"""
import sys, os, json, subprocess
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "src", "python"))
import v1bench, backtest_core as bt

def v1(size, wls):
    os.makedirs(os.path.join(ROOT, "expected", "v1"), exist_ok=True)
    for wl in wls or [w for w in v1bench.SIZES if w != "noop"]:
        params = v1bench.SIZES[wl][1 if size == "test" else 0]
        r = getattr(v1bench, "w_" + wl)(**params)
        with open(os.path.join(ROOT, "expected", "v1", f"{wl}.{size}.json"), "w") as f:
            json.dump(r, f, sort_keys=True); f.write("\n")
        print(wl, size, r, flush=True)

def v2(ds, S, B):
    os.makedirs(os.path.join(ROOT, "expected", "v2"), exist_ok=True)
    o, h, l, c, v = bt.gen_dataset(ds, B)
    res = [bt.run_strategy(s, h, l, c, v) for s in range(S)]
    agg, per = bt.aggregate(res)
    agg["per_strategy"] = per
    with open(os.path.join(ROOT, "expected", "v2", f"{ds}_S{S}_B{B}.json"), "w") as f:
        json.dump(agg, f, indent=0, sort_keys=True); f.write("\n")
    print(ds, S, B, {k: agg[k] for k in agg if k != "per_strategy"},
          "trades/wins/losses totals:", sum(p["trades"] for p in per), sum(p["wins"] for p in per), sum(p["losses"] for p in per))

if __name__ == "__main__":
    if sys.argv[1] == "v1": v1(sys.argv[2], sys.argv[3:])
    else: v2(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
