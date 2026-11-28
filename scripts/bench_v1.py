"""V1 runner: every workload x language, R process repetitions, each with --iters K in-process.
Writes raw-results/v1/runs.jsonl (one record per process run), plus cold-start (hyperfine) and build/binary-size data.
usage: python3 scripts/bench_v1.py [--reps 10] [--langs c,cpp,...] [--workloads a,b] [--skip-build] [--skip-cold]
"""
import argparse, json, os, subprocess, time, shutil, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, timed_run, append_jsonl

WORKLOADS = ["int_arith", "float_arith", "matmul", "mem_seq", "mem_random", "sort_std", "hashmap",
             "merge_sort", "binary_search", "hashing", "lcs_dp", "bfs", "trading_seq"]
ALL = ["c", "cpp", "rust", "go", "typescript", "python", "python-numpy"]
# in-process iterations: enough to see JIT warm-up; CPython has no JIT warm-up worth the time cost
ITERS = {"python": 1, "python-numpy": 3}
NUMPY_WL = None  # discovered from python-numpy NOTES (unsupported workloads exit nonzero -> recorded and skipped)


def build_metrics(lang, out):
    """3 clean builds; record wall time. Binary size of outputs."""
    d = os.path.join(ROOT, "src", lang)
    if not os.path.exists(os.path.join(d, "build.sh")):
        return
    times = []
    for i in range(3):
        for sub in ("bin", "dist", "target"):
            p = os.path.join(d, sub)
            if lang == "rust" and sub == "target":
                subprocess.run(["cargo", "clean", "-q"], cwd=d)
            elif sub in ("bin", "dist") and os.path.isdir(p) and lang != "python":
                shutil.rmtree(p)
        if lang == "go":
            subprocess.run(["go", "clean", "-cache"], cwd=d)
        t0 = time.time()
        p = subprocess.run(["bash", "build.sh"], cwd=d, capture_output=True, text=True)
        times.append(time.time() - t0)
        log = p.stdout[-2000:]
    sizes = {}
    for sub in ("bin", "dist"):
        p = os.path.join(d, sub)
        if os.path.isdir(p):
            for f in os.listdir(p):
                fp = os.path.join(p, f)
                if os.path.isfile(fp):
                    sizes[f"{sub}/{f}"] = os.path.getsize(fp)
    append_jsonl(out, {"lang": lang, "clean_build_s": times, "sizes": sizes, "build_log_tail": log})


def coldstart_record(lang, jf):
    r = json.load(open(jf))["results"][0]
    w = r["summary"]["time_wall_clock"] if "summary" in r else r  # hyperfine 2.x nests stats; 1.x is flat
    return {"lang": lang, "noop_mean_s": w["mean"], "noop_median_s": w["median"], "noop_min_s": w["min"],
            "noop_max_s": w["max"], "noop_stddev_s": w["stddev"],
            "times": r.get("times") or [m["time_wall_clock"]["value"] for m in r.get("measurements", [])]}


def cold_start(lang, out):
    run = os.path.join(ROOT, "src", lang, "run_v1.sh")
    jf = os.path.join(ROOT, "raw-results", "v1", f"hyperfine_noop_{lang}.json")
    subprocess.run(["hyperfine", "-N", "--warmup", "5", "--runs", "30", "--export-json", jf, f"{run} noop"],
                   capture_output=True, text=True)
    # also the binary directly (no shell wrapper) for compiled langs
    try:
        append_jsonl(out, coldstart_record(lang, jf))
    except Exception as e:
        append_jsonl(out, {"lang": lang, "error": str(e)})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=10)
    ap.add_argument("--langs", default=",".join(ALL))
    ap.add_argument("--workloads", default=",".join(WORKLOADS))
    ap.add_argument("--iters", type=int, default=5)
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--skip-cold", action="store_true")
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    langs = a.langs.split(","); wls = a.workloads.split(",")
    rd = os.path.join(ROOT, "raw-results", "v1"); os.makedirs(rd, exist_ok=True)
    if not a.skip_build:
        for l in langs:
            if l != "python-numpy":
                print("build", l, flush=True); build_metrics(l, os.path.join(rd, "build.jsonl"))
    if not a.skip_cold:
        for l in langs:
            print("cold", l, flush=True); cold_start(l, os.path.join(rd, "coldstart.jsonl"))
    out = os.path.join(rd, f"runs_{a.tag}.jsonl")
    for wl in wls:
        for rep in range(a.reps):
            for l in langs:  # round-robin across languages within each repetition
                k = ITERS.get(l, a.iters)
                run = os.path.join(ROOT, "src", l, "run_v1.sh")
                rec = timed_run([run, wl, "--iters", str(k)])
                rec.update({"lang": l, "workload": wl, "rep": rep, "iters": k})
                append_jsonl(out, rec)
                o = rec.get("out") or {}
                it = o.get("iters_ns") or [None]
                print(f"{wl:14s} rep{rep} {l:13s} rc={rec['rc']} first={it[0] and it[0]/1e6:.1f}ms "
                      f"last={it[-1] and it[-1]/1e6:.1f}ms rss={rec.get('max_rss_bytes',0)/1e6:.0f}MB", flush=True) \
                    if it[0] is not None else print(f"{wl} rep{rep} {l} FAILED rc={rec['rc']}", flush=True)


if __name__ == "__main__":
    main()
