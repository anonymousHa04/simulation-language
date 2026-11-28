"""V3 WebSocket runner: per language start wsserver, run wsload at 100/1000/10000 clients (+ slow-consumer test),
sample server RSS/CPU. usage: python3 scripts/bench_v3_ws.py [--langs ...] [--reps 3] [--dur 20]
"""
import argparse, json, os, subprocess, sys, time, signal, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, append_jsonl
from bench_v3_http import tree_stats, Sampler, stop_server

PORTS = {"c": 8201, "cpp": 8202, "rust": 8203, "go": 8204, "typescript": 8205, "python": 8206}
# name, clients, interval_ms, slow_fraction
CASES = [("c100_i10", 100, 10, 0.0), ("c1000_i10", 1000, 10, 0.0), ("c10000_i10", 10000, 10, 0.0),
         ("c1000_i1", 1000, 1, 0.0), ("c1000_slow10pct", 1000, 10, 0.1)]


def start(lang, threads, interval):
    run = os.path.join(ROOT, "src", lang, "run_ws.sh")
    p = subprocess.Popen([run, "--port", str(PORTS[lang]), "--threads", str(threads), "--interval-ms", str(interval)],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, start_new_session=True)
    while True:
        l = p.stdout.readline()
        if not l: raise RuntimeError(lang + " ws exited")
        if l.startswith("READY"): return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--langs", default=",".join(PORTS))
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--dur", type=int, default=20)
    ap.add_argument("--threads", type=int, default=6)
    ap.add_argument("--cases", default=",".join(c[0] for c in CASES))
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    out = os.path.join(ROOT, "raw-results", "v3", f"ws_{a.tag}.jsonl")
    wsload = os.path.join(ROOT, "tools", "bin", "wsload")
    sel = set(a.cases.split(","))
    for lang in a.langs.split(","):
        for (name, n, iv, slow) in CASES:
            if name not in sel: continue
            for rep in range(a.reps):
                p = start(lang, a.threads, iv)
                time.sleep(0.5)
                idle, _, _ = tree_stats(p.pid)
                tf = tempfile.NamedTemporaryFile(suffix=".json", delete=False).name
                ramp = max(2, n // 1000)
                smp = Sampler(p.pid, 0.5); _, cpu0, _ = tree_stats(p.pid); smp.start(); t0 = time.time()
                r = subprocess.run([wsload, "--url", f"ws://127.0.0.1:{PORTS[lang]}/ws", "--clients", str(n),
                                    "--duration", f"{a.dur}s", "--ramp", f"{ramp}s", "--slow-fraction", str(slow),
                                    "--slow-delay-ms", "50", "--out", tf], capture_output=True, text=True, timeout=a.dur + ramp + 120)
                smp.stop = True; smp.join(); _, cpu1, _ = tree_stats(p.pid); el = time.time() - t0
                stop_server(p)
                try: res = json.load(open(tf))
                except Exception: res = {"error": r.stderr[-800:]}
                rec = {"lang": lang, "case": name, "rep": rep, "clients": n, "interval_ms": iv, "slow_fraction": slow,
                       "server_idle_rss": idle, "server_peak_rss": smp.peak,
                       "rss_per_conn_bytes": (smp.peak - idle) / max(1, res.get("clients_connected", n) or n),
                       "server_cpu_util": (cpu1 - cpu0) / el, "wsload": res}
                append_jsonl(out, rec)
                f = res.get("fast", {})
                print(f"{lang:10s} {name:16s} rep{rep} conn={res.get('clients_connected')} msg/s={res.get('msgs_per_s', 0):.0f} "
                      f"p50={f.get('p50_us')} p99={f.get('p99_us')}us gaps={f.get('gaps')} "
                      f"rss={smp.peak/1e6:.0f}MB cpu={rec['server_cpu_util']:.2f}", flush=True)
                os.unlink(tf)


if __name__ == "__main__":
    main()
