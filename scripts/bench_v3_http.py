"""V3 HTTP benchmark runner. For each language: start server, measure startup->READY, run oha scenarios
(warm-up then R measured repetitions), sample server process-tree RSS/CPU, stop.
usage: python3 scripts/bench_v3_http.py [--langs ...] [--reps 5] [--dur 5] [--threads 6]
"""
import argparse, json, os, subprocess, sys, threading, time, signal
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, append_jsonl

PORTS = {"c": 8101, "cpp": 8102, "rust": 8103, "go": 8104, "typescript": 8105, "python": 8106}
BT = '{"fast":12,"slow":80,"threshold":0.0005,"bars":2000}'
ST = '{"name":"ema_12_80","fast":12,"slow":80,"threshold":0.0005}'
OR = '{"symbol":"AAPL","side":"buy","qty":100,"type":"market"}'
# name, path, method, body, concurrency, extra-oha-args
SCENARIOS = [
    ("health", "/health", "GET", None, 64, []),
    ("md_small", "/marketdata?symbol=AAPL&n=1", "GET", None, 64, []),
    ("md_medium", "/marketdata?symbol=AAPL&n=100", "GET", None, 64, []),
    ("md_large", "/marketdata?symbol=AAPL&n=5000", "GET", None, 64, []),
    ("strategies", "/strategies", "POST", ST, 64, []),
    ("backtest", "/backtest", "POST", BT, 64, []),
    ("orders", "/orders", "POST", OR, 64, []),
    ("conc_1", "/marketdata?symbol=AAPL&n=100", "GET", None, 1, []),
    ("conc_16", "/marketdata?symbol=AAPL&n=100", "GET", None, 16, []),
    ("conc_256", "/marketdata?symbol=AAPL&n=100", "GET", None, 256, []),
    ("conc_1024", "/marketdata?symbol=AAPL&n=100", "GET", None, 1024, []),
    ("fixed_rate_10k", "/marketdata?symbol=AAPL&n=100", "GET", None, 64, ["-q", "10000", "--latency-correction"]),
    # A fixed burst of fresh connections: macOS has ~16k ephemeral ports held 30 s in TIME_WAIT, so a timed
    # no-keep-alive flood exhausts the client's ports whatever the server does.
    ("burst_noka", "/health", "GET", None, 128, ["--disable-keepalive", "-n", "10000"]),
]


def tree_pids(pid):
    pids = [pid]
    try:
        out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True).stdout.split()
        for c in out:
            pids += tree_pids(int(c))
    except Exception:
        pass
    return pids


def tree_stats(pid):
    pids = tree_pids(pid)
    out = subprocess.run(["ps", "-o", "rss=,time=", "-p", ",".join(map(str, pids))], capture_output=True, text=True).stdout
    rss = 0; cpu = 0.0
    for line in out.strip().splitlines():
        parts = line.split()
        if len(parts) < 2: continue
        rss += int(parts[0]) * 1024
        t = parts[1]  # [[dd-]hh:]mm:ss.ss
        segs = t.replace("-", ":").split(":")
        secs = 0.0
        for s in segs: secs = secs * 60 + float(s)
        cpu += secs
    return rss, cpu, len(pids)


class Sampler(threading.Thread):
    def __init__(self, pid, interval=0.2):
        super().__init__(daemon=True); self.pid = pid; self.iv = interval; self.stop = False; self.peak = 0
    def run(self):
        while not self.stop:
            r, _, _ = tree_stats(self.pid); self.peak = max(self.peak, r); time.sleep(self.iv)


def start_server(lang, threads):
    run = os.path.join(ROOT, "src", lang, "run_http.sh")
    t0 = time.time()
    p = subprocess.Popen([run, "--port", str(PORTS[lang]), "--threads", str(threads)], stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True, start_new_session=True)
    while True:
        line = p.stdout.readline()
        if not line:
            raise RuntimeError(f"{lang} server exited before READY")
        if line.startswith("READY"):
            return p, time.time() - t0


def stop_server(p):
    try: os.killpg(p.pid, signal.SIGTERM)
    except Exception: pass
    try: p.wait(5)
    except Exception:
        try: os.killpg(p.pid, signal.SIGKILL)
        except OSError: pass  # macOS gives EPERM when the group has only exited/zombie members left
        p.wait()
    time.sleep(1.0)


def oha(url, method, body, c, dur, extra):
    if "--disable-keepalive" in extra: time.sleep(31)  # let the previous burst's TIME_WAIT ports (2*MSL = 30 s) expire
    cmd = ["oha"] + ([] if "-n" in extra else ["-z", f"{dur}s"]) + ["-c", str(c), "--no-tui", "--output-format", "json", "-m", method] + extra
    if body is not None: cmd += ["-d", body, "-T", "application/json"]
    p = subprocess.run(cmd + [url], capture_output=True, text=True, timeout=dur + 120)
    try: return json.loads(p.stdout)
    except Exception: return {"error": p.stderr[-500:] or p.stdout[-500:]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--langs", default=",".join(PORTS))
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--dur", type=int, default=5)
    ap.add_argument("--threads", type=int, default=6)
    ap.add_argument("--scenarios", default=",".join(s[0] for s in SCENARIOS))
    ap.add_argument("--sustained", type=int, default=60)
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    out = os.path.join(ROOT, "raw-results", "v3", f"http_{a.tag}.jsonl")
    sel = set(a.scenarios.split(","))
    for lang in a.langs.split(","):
        # startup time: 10 cold starts
        ups = []
        for _ in range(10):
            p, up = start_server(lang, a.threads); ups.append(up)
            idle_rss, _, nproc = tree_stats(p.pid); stop_server(p)
        append_jsonl(out, {"lang": lang, "kind": "startup", "ready_s": ups, "idle_rss_bytes": idle_rss, "nproc": nproc})
        print(lang, "startup median ms", sorted(ups)[5] * 1000, "idle rss MB", idle_rss / 1e6, flush=True)
        p, _ = start_server(lang, a.threads)
        base = f"http://127.0.0.1:{PORTS[lang]}"
        try:
            for (name, path, method, body, c, extra) in SCENARIOS:
                if name not in sel: continue
                oha(base + path, method, body, c, 2, extra)  # warm-up (JIT, pools, connection setup)
                for rep in range(a.reps):
                    smp = Sampler(p.pid); r0, cpu0, _ = tree_stats(p.pid); smp.start()
                    res = oha(base + path, method, body, c, a.dur, extra)
                    smp.stop = True; smp.join(); r1, cpu1, _ = tree_stats(p.pid)
                    s = res.get("summary", {}); lp = res.get("latencyPercentiles", {})
                    rec = {"lang": lang, "kind": "scenario", "scenario": name, "rep": rep, "c": c, "dur": a.dur,
                           "rps": s.get("requestsPerSec"), "success_rate": s.get("successRate"),
                           "p50_ms": (lp.get("p50") or 0) * 1000, "p95_ms": (lp.get("p95") or 0) * 1000,
                           "p99_ms": (lp.get("p99") or 0) * 1000, "p999_ms": (lp.get("p99.9") or 0) * 1000,
                           "status": res.get("statusCodeDistribution"), "errors": res.get("errorDistribution"),
                           "server_cpu_s": cpu1 - cpu0, "server_cpu_util": (cpu1 - cpu0) / a.dur,
                           "server_peak_rss": smp.peak, "server_rss_before": r0, "server_rss_after": r1,
                           "bytes_per_s": s.get("sizePerSec")}
                    append_jsonl(out, rec)
                    print(f"{lang:10s} {name:15s} rep{rep} rps={rec['rps'] or 0:10.0f} p50={rec['p50_ms']:.3f} "
                          f"p99={rec['p99_ms']:.3f}ms cpu={rec['server_cpu_util']:.2f} rss={smp.peak/1e6:.0f}MB "
                          f"ok={rec['success_rate']} st={rec['status']}", flush=True)
            if a.sustained and "sustained" in sel | {"sustained"}:
                smp = Sampler(p.pid, 1.0); r0, cpu0, _ = tree_stats(p.pid); smp.start()
                res = oha(base + "/marketdata?symbol=AAPL&n=100", "GET", None, 64, a.sustained, [])
                smp.stop = True; smp.join(); r1, cpu1, _ = tree_stats(p.pid)
                s = res.get("summary", {}); lp = res.get("latencyPercentiles", {})
                append_jsonl(out, {"lang": lang, "kind": "scenario", "scenario": "sustained", "rep": 0, "c": 64,
                                   "dur": a.sustained, "rps": s.get("requestsPerSec"), "success_rate": s.get("successRate"),
                                   "p50_ms": (lp.get("p50") or 0) * 1000, "p99_ms": (lp.get("p99") or 0) * 1000,
                                   "p999_ms": (lp.get("p99.9") or 0) * 1000, "server_peak_rss": smp.peak,
                                   "server_rss_before": r0, "server_rss_after": r1,
                                   "server_cpu_util": (cpu1 - cpu0) / a.sustained, "errors": res.get("errorDistribution")})
                print(lang, "sustained rps", s.get("requestsPerSec"), "rss", r0 / 1e6, "->", r1 / 1e6, flush=True)
        finally:
            stop_server(p)


if __name__ == "__main__":
    main()
