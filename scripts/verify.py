"""Correctness verifier. Compares an implementation's output against expected/ goldens.
usage: python3 scripts/verify.py v1 <lang> [test|full]     (default test)
       python3 scripts/verify.py v2 <lang> [quick|full]    (quick = edge suite at B=5000 with workers 0 and 3)
"""
import sys, os, json, subprocess, glob
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
V1 = ["noop","int_arith","float_arith","matmul","mem_seq","mem_random","sort_std","hashmap",
      "merge_sort","binary_search","hashing","lcs_dp","bfs","trading_seq"]

def run(lang, which, args):
    cmd = [os.path.join(ROOT, "src", lang, f"run_{which}.sh")] + args
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        return None, f"exit {p.returncode}: {p.stderr[-500:]}"
    lines = [l for l in p.stdout.strip().splitlines() if l.strip()]
    try:
        return json.loads(lines[-1]), None
    except Exception as e:
        return None, f"bad json: {e}: {p.stdout[-300:]}"

def v1(lang, size):
    bad = 0
    for wl in V1:
        out, err = run(lang, "v1", [wl] + (["--test"] if size == "test" else []) + ["--iters", "2"])
        if err: print(f"FAIL {wl}: {err}"); bad += 1; continue
        if wl == "noop": print(f"ok   {wl}"); continue
        exp = json.load(open(os.path.join(ROOT, "expected", "v1", f"{wl}.{size}.json")))
        got = out.get("result", {})
        diffs = {k: (got.get(k), v) for k, v in exp.items() if str(got.get(k)) != str(v)}
        if diffs: print(f"FAIL {wl}: got/expected {diffs}"); bad += 1
        else: print(f"ok   {wl}  {out['iters_ns']}")
    return bad

def v2(lang, mode):
    bad = 0
    if mode == "quick":
        cases = [(ds, 48, 5000) for ds in ["default","flat","uptrend","downtrend","losing","zero_volume","missing","extreme"]]
        workers = [0, 3]
    else:
        cases = [("default", 48, 150000), ("default", 480, 150000), ("long", 48, 2000000)]
        workers = [0, 4]
    for ds, S, B in cases:
        f = os.path.join(ROOT, "expected", "v2", f"{ds}_S{S}_B{B}.json")
        if not os.path.exists(f): print(f"SKIP {ds} S{S} B{B}: golden missing"); continue
        exp = json.load(open(f))
        for w in workers:
            out, err = run(lang, "v2", ["--strategies", str(S), "--bars", str(B), "--workers", str(w), "--dataset", ds, "--per-strategy"])
            tag = f"{ds} S{S} B{B} W{w}"
            if err: print(f"FAIL {tag}: {err}"); bad += 1; continue
            diffs = [k for k in ("total_trades","sum_equity","sum_equity_bits","strategies_hash") if str(out.get(k)) != str(exp[k])]
            per_bad = []
            for e, g in zip(exp["per_strategy"], out.get("per_strategy", [])):
                for k in e:
                    if str(g.get(k)) != str(e[k]): per_bad.append((e["s"], k, g.get(k), e[k]))
            if len(out.get("per_strategy", [])) != len(exp["per_strategy"]): per_bad.append("per_strategy length")
            if diffs or per_bad: print(f"FAIL {tag}: agg {diffs} per {per_bad[:5]}"); bad += 1
            else: print(f"ok   {tag}  compute_ms={out['compute_ns']/1e6:.1f}")
    return bad

if __name__ == "__main__":
    which, lang = sys.argv[1], sys.argv[2]
    mode = sys.argv[3] if len(sys.argv) > 3 else ("test" if which == "v1" else "quick")
    n = v1(lang, mode) if which == "v1" else v2(lang, mode)
    print("ALL PASS" if n == 0 else f"{n} FAILURES"); sys.exit(1 if n else 0)
