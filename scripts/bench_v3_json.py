"""V3 JSON runner (SPEC §5.3): every src/<dir>/run_json*.sh, R process runs each, round-robin.
Writes raw-results/v3/json_<tag>.jsonl (one record per process run, checksums checked against
expected/json/checksums.json). Variant name = dir + suffix, e.g. go, go-goccy, cpp-nlohmann, python-orjson.
A language with no run_json.sh is recorded as BLOCKED (missing), not skipped silently.
usage: python3 scripts/bench_v3_json.py [--reps 5] [--langs go,cpp-nlohmann,...] [--test] [--tag final]
"""
import argparse, glob, json, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, LANGS, timed_run, append_jsonl

GOLD = json.load(open(os.path.join(ROOT, "expected", "json", "checksums.json")))


def variants():
    v = {}
    for f in sorted(glob.glob(os.path.join(ROOT, "src", "*", "run_json*.sh"))):
        d, b = f.split(os.sep)[-2], os.path.basename(f)[len("run_json"):-3]
        v[d + b.replace("_", "-")] = f
    return v


def check(o):
    """List of mismatches vs the golden checksums (empty = correct)."""
    bad = [k for k in ("small", "medium", "large", "nested") if (o.get("docs", {}).get(k) or {}).get("checksum") != GOLD[k]]
    st = o.get("stream") or {}
    bad += ["stream." + k for k, g in GOLD["stream"].items() if str(st.get(k)) != str(g)]
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--langs", default="")
    ap.add_argument("--test", action="store_true", help="pass --test (3 iterations; smoke only)")
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    out = os.path.join(ROOT, "raw-results", "v3", f"json_{a.tag}.jsonl")
    vs = variants()
    want = a.langs.split(",") if a.langs else sorted(set(LANGS) | set(vs))
    for name in [n for n in want if n not in vs]:
        append_jsonl(out, {"lang": name, "status": "BLOCKED", "reason": f"no src/{name}/run_json.sh"})
        print(f"json {name:16s} BLOCKED (no run_json.sh)", flush=True)
    todo = [n for n in want if n in vs]
    for rep in range(a.reps):
        for name in todo:
            rec = timed_run([vs[name]] + (["--test"] if a.test else []), timeout=1800)
            o = rec.get("out") or {}
            bad = check(o) if o else ["no output"]
            rec.update({"lang": name, "rep": rep, "test": a.test, "status": "ok" if rec["rc"] == 0 and not bad else "FAIL",
                        "mismatch": bad})
            append_jsonl(out, rec)
            d = o.get("docs", {})
            print(f"json {name:16s} rep{rep} {rec['status']} rc={rec['rc']} large parse="
                  f"{(d.get('large') or {}).get('parse_mb_s')}MB/s ser={(d.get('large') or {}).get('ser_mb_s')}MB/s "
                  f"stream={(o.get('stream') or {}).get('msgs_per_s')}/s rss={rec.get('max_rss_bytes', 0) / 1e6:.0f}MB"
                  + (f" mismatch={bad}" if bad else ""), flush=True)


if __name__ == "__main__":
    main()
