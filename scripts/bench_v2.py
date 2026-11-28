"""V2 runner: backtest across languages x worker counts x configs, R reps, round-robin over languages.
usage: python3 scripts/bench_v2.py [--reps 10] [--config spec|heavy] [--langs ...] [--workers 0,1,2,...]
"""
import argparse, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, timed_run, append_jsonl

CONFIGS = {"spec": (48, 150000), "heavy": (480, 150000)}
ALL = ["c", "cpp", "rust", "go", "typescript", "python", "python-threads", "python-ft", "python-numpy"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=10)
    ap.add_argument("--config", default="spec")
    ap.add_argument("--langs", default=",".join(ALL))
    ap.add_argument("--workers", default="0,1,2,3,4,6,8,10,12,16")
    ap.add_argument("--extra", default="", help="extra args e.g. '--start-method fork'")
    ap.add_argument("--label", default="")
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    S, B = CONFIGS[a.config]
    out = os.path.join(ROOT, "raw-results", "v2", f"runs_{a.tag}.jsonl")
    for w in [int(x) for x in a.workers.split(",")]:
        for rep in range(a.reps):
            for l in a.langs.split(","):
                if l == "python-numpy" and w > 0:
                    continue
                run = os.path.join(ROOT, "src", l, "run_v2.sh")
                cmd = [run, "--strategies", str(S), "--bars", str(B), "--workers", str(w)] + (a.extra.split() if a.extra else [])
                rec = timed_run(cmd)
                rec.update({"lang": l + (a.label or ""), "config": a.config, "S": S, "B": B, "workers": w, "rep": rep})
                append_jsonl(out, rec)
                o = rec.get("out") or {}
                ok = o.get("strategies_hash")
                print(f"{a.config} W{w:2d} rep{rep} {l:13s} rc={rec['rc']} compute={o.get('compute_ns',0)/1e6:9.1f}ms "
                      f"total={o.get('total_ns',0)/1e6:9.1f}ms rss={rec.get('max_rss_bytes',0)/1e6:6.0f}MB "
                      f"cpu={rec.get('cpu_util',0):.2f} hash={ok}", flush=True)


if __name__ == "__main__":
    main()
