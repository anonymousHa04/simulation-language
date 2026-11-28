"""V4 runner (SPEC §6.5). Writes raw-results/v4/v4_<tag>.jsonl, one record per measurement, one short stdout line each.
Cases (--cases, default all):
  boundary   §6.5.1 tools/bin/boundary echo 64 B / 4 KB / 1 MB per worker x transport (+ in-process "local" baseline)
  shipdata   §6.5.2 S=48,B=150000 job, ship_data true vs false per worker x transport, plus uds+--shm (mmap)
  e2e        §6.5.3 heavy job (S=480,B=150000,chunk 10) and small job under oha (S=4,B=2000,chunk 1, c=16, 10 s)
             through A = each language's httpserver POST /jobs, B = controlplane (go|typescript|python) + 2 workers
  coldstart  §6.5.4 worker exec -> READY, 10 runs (grpc transport)
  recovery   §6.5.5 heavy job via each controlplane with 2 Rust workers; kill -9 worker 2 at 300 ms, restart it
  research   §6.4 src/python/research_bench.py, S=48 B=150000 (methods e/f need Rust workers / the Python controlplane)
Launch conventions (missing -> the case is recorded BLOCKED, never a crash):
  worker:       src/<lang>/run_simworker.sh, else src/<lang>/bin/simworker   (flags per SPEC §6.1)
  controlplane: src/<lang>/run_controlplane.sh, else src/<lang>/bin/controlplane (--port, --workers, --inflight 8; 2 workers with
                --threads 4 each, which is the controlplanes' default --worker-threads)
usage: python3 scripts/bench_v4.py [--cases ..] [--workers rust,cpp,go] [--cps go,typescript,python] [--reps 5] [--quick]
--quick is a smoke test only (tiny sizes, 1 rep); its data must not be reported.
"""
import argparse, json, os, signal, subprocess, sys, threading, time, urllib.request
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, LANGS, append_jsonl, timed_run
from bench_v3_http import PORTS as HTTP_PORTS, oha, stop_server, tree_stats

BOUNDARY = os.path.join(ROOT, "tools", "bin", "boundary")
WORKERS = ["rust", "cpp", "go"]
CPS = {"go": 8304, "typescript": 8305, "python": 8306}
TRANSPORTS = ["grpc", "http-json", "nats", "uds"]
NATS = "nats://127.0.0.1:4222"
OUT = None


def rec(**kw):
    append_jsonl(OUT, kw)
    return kw


def blocked(case, key, reason):
    rec(case=case, key=key, status="BLOCKED", reason=reason)
    print(f"{case:9s} {key:36s} BLOCKED: {reason}", flush=True)


def exe(lang, what):
    for p in (os.path.join(ROOT, "src", lang, f"run_{what}.sh"), os.path.join(ROOT, "src", lang, "bin", what)):
        if os.access(p, os.X_OK):
            return p
    return None


def start(cmd, timeout=60):
    """Start cmd in its own process group; wait for a stdout line starting with READY. Returns (proc, secs)."""
    t0 = time.time()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, start_new_session=True)
    timer = threading.Timer(timeout, lambda: p.poll() is None and os.killpg(p.pid, signal.SIGKILL))
    timer.start()
    try:
        for line in p.stdout:
            if line.startswith("READY"):
                return p, time.time() - t0
        raise RuntimeError(f"exited rc={p.wait()} before READY: {' '.join(cmd)[:120]}")
    finally:
        timer.cancel()


def worker(lang, transport, k, threads, shm=None):
    """-> (cmd, controlplane URL, boundary --addr), or None if the worker is not built."""
    w = exe(lang, "simworker")
    if not w:
        return None
    port = 9400 + 20 * WORKERS.index(lang) + 10 * (transport == "http-json") + k
    sock = f"/tmp/tlb_{lang}_{k}.sock"  # short path: macOS sun_path is limited to 104 bytes
    if transport in ("grpc", "http-json"):
        a, url, addr = ["--listen", f"127.0.0.1:{port}"], ("grpc" if transport == "grpc" else "http") + f"://127.0.0.1:{port}", f"127.0.0.1:{port}"
    elif transport == "nats":
        a, url, addr = ["--nats", NATS], NATS, NATS
    else:
        a, url, addr = ["--socket", sock] + (["--shm", shm] if shm else []), "uds://" + sock, sock
    return [w, "--transport", transport, "--threads", str(threads)] + a, url, addr


def boundary(args, timeout=900):
    p = subprocess.run([BOUNDARY] + args, capture_output=True, text=True, timeout=timeout)
    try:
        return json.loads(p.stdout.strip().splitlines()[-1])
    except Exception:
        return {"error": (p.stderr or p.stdout)[-400:] or f"rc={p.returncode}"}


def post(url, body, timeout=900):
    t0 = time.time()
    try:
        r = urllib.request.urlopen(urllib.request.Request(url, json.dumps(body).encode(), {"Content-Type": "application/json"}), timeout=timeout)
        return json.loads(r.read()), time.time() - t0
    except Exception as e:
        return {"error": str(e)[:300]}, time.time() - t0


def golden(S, B):
    f = os.path.join(ROOT, "expected", "v2", f"default_S{S}_B{B}.json")
    if os.path.exists(f):
        return json.load(open(f))
    o = boundary(["--transport", "local", "--mode", "job", "--strategies", str(S), "--bars", str(B), "--chunk", "1", "--reps", "1"])
    return o["runs"][0]  # in-process Go reference (no golden file for this size)


def correct(o, g):
    return o.get("strategies_hash") == g["strategies_hash"] and str(o.get("sum_equity_bits")) == str(g["sum_equity_bits"])


# ---------------------------------------------------------------------------
def case_boundary(a):
    ea = ["--mode", "echo", "--sizes", "64,4096,1048576"] + (["--n", "50", "--warmup", "5", "--dur", "300ms"] if a.quick else ["--n", "5000", "--dur", "5s"])
    for rep in range(a.reps):
        o = boundary(["--transport", "local"] + ea)
        rec(case="boundary", worker="go-inproc", transport="local", rep=rep, out=o)
        print(f"boundary  local rep{rep} {'ok' if 'sizes' in o else o.get('error')}", flush=True)
    for wl in a.workers:
        for t in TRANSPORTS:
            w = worker(wl, t, 0, 8)
            if not w:
                blocked("boundary", f"{wl}/{t}", f"no simworker for {wl}"); continue
            for rep in range(a.reps):
                try:
                    p, _ = start(w[0])
                except Exception as e:
                    blocked("boundary", f"{wl}/{t}", str(e)); break
                try:
                    o = boundary(["--transport", t, "--addr", w[2]] + ea)
                finally:
                    stop_server(p)
                rec(case="boundary", worker=wl, transport=t, rep=rep, out=o)
                sz = o.get("sizes") or {}
                print(f"boundary  {wl}/{t} rep{rep} " + (" ".join(
                    f"{k}B:p50={v['single']['p50_us']:.0f}us,{v['throughput']['msgs_per_s']:.0f}/s" if "single" in v else f"{k}B:{v.get('error', '')[:60]}"
                    for k, v in sz.items()) or o.get("error", "")[:120]), flush=True)


def case_shipdata(a):
    S, B, chunk = (48, 5000, 12) if a.quick else (48, 150000, 12)
    g, reps = golden(S, B), str(a.reps)
    shm = f"/tmp/tlb_shm_{B}.bin"
    boundary(["--write-shm", shm, "--bars", str(B)])
    for wl in a.workers:
        variants = [(t, ship, None) for t in TRANSPORTS for ship in (True, False)] + ([("uds", False, shm)] if "uds" in TRANSPORTS else [])
        for t, ship, sh in variants:
            key = f"{wl}/{t}/{'value' if ship else 'shm' if sh else 'ref'}"
            w = worker(wl, t, 0, 8, sh)
            if not w:
                blocked("shipdata", key, f"no simworker for {wl}"); continue
            try:
                p, _ = start(w[0])
            except Exception as e:
                blocked("shipdata", key, str(e)); continue
            try:
                o = boundary(["--transport", t, "--addr", w[2], "--mode", "job", "--strategies", str(S), "--bars", str(B),
                              "--chunk", str(chunk), "--inflight", "4", "--reps", reps] + (["--ship-data"] if ship else []))
            finally:
                stop_server(p)
            ok = bool(o.get("runs")) and all(correct(r, g) for r in o["runs"])
            rec(case="shipdata", worker=wl, transport=t, ship_data=ship, shm=bool(sh), S=S, B=B, chunk=chunk, correct=ok, out=o)
            ms = sorted(r["elapsed_ns"] / 1e6 for r in o.get("runs", []))
            print(f"shipdata  {key:24s} {'ok' if ok else 'FAIL'} " + (f"median={ms[len(ms) // 2]:.1f}ms n={len(ms)}" if ms else o.get("error", "")[:120]), flush=True)
    os.unlink(shm)


def architectures(a):
    """-> [(name, kind A|B, httpserver-or-controlplane lang, worker lang, transport)]."""
    out = [(f"A/{l}", "A", l, None, None) for l in a.langs]
    for cp in a.cps:
        for wl in a.workers:
            out.append((f"B/{cp}-cp/{wl}/grpc", "B", cp, wl, "grpc"))
        if "rust" in a.workers:
            out += [(f"B/{cp}-cp/rust/{t}", "B", cp, "rust", t) for t in TRANSPORTS if t != "grpc" and cp == "go"]
    return [x for x in out if x[4] is None or x[4] in TRANSPORTS]


def bring_up(kind, lang, wl, t):
    """Start an architecture. Returns (procs, base_url) or raises with the BLOCKED reason."""
    procs = []
    try:
        if kind == "A":
            run = os.path.join(ROOT, "src", lang, "run_http.sh")
            if not os.path.exists(run):
                raise RuntimeError(f"no src/{lang}/run_http.sh")
            procs.append(start([run, "--port", str(HTTP_PORTS[lang]), "--threads", "8"])[0])
            return procs, f"http://127.0.0.1:{HTTP_PORTS[lang]}"
        cpx = exe(lang, "controlplane")
        if not cpx:
            raise RuntimeError(f"no controlplane for {lang}")
        urls = []
        for k in range(2):
            w = worker(wl, t, k, 4)
            if not w:
                raise RuntimeError(f"no simworker for {wl}")
            procs.append(start(w[0])[0]); urls.append(w[1])
        if t == "nats":
            urls = urls[:1]  # both workers share the queue group behind one URL
        procs.append(start([cpx, "--port", str(CPS[lang]), "--workers", ",".join(urls), "--inflight", "8"])[0])
        return procs, f"http://127.0.0.1:{CPS[lang]}"
    except Exception:
        for p in procs: stop_server(p)
        raise


def case_e2e(a):
    heavy = {"strategies": 48, "bars": 5000, "dataset": "default", "chunk": 4, "ship_data": False} if a.quick else \
        {"strategies": 480, "bars": 150000, "dataset": "default", "chunk": 10, "ship_data": False}
    small = {"strategies": 4, "bars": 2000, "dataset": "default", "chunk": 1, "ship_data": False}
    gh, gs = golden(heavy["strategies"], heavy["bars"]), golden(4, 2000)
    dur = 1 if a.quick else 10
    for name, kind, lang, wl, t in architectures(a):
        try:
            procs, base = bring_up(kind, lang, wl, t)
        except Exception as e:
            blocked("e2e", name, str(e)); continue
        try:
            o, _ = post(base + "/jobs", small)  # warm-up + small-job correctness
            if "error" in o or not correct(o, gs):
                rec(case="e2e", arch=name, status="FAIL", reason=f"small job wrong or failed: {json.dumps(o)[:200]}")
                print(f"e2e       {name:36s} FAIL small job: {json.dumps(o)[:100]}", flush=True); continue
            for rep in range(a.reps):
                o, secs = post(base + "/jobs", heavy)
                ok = "error" not in o and correct(o, gh)
                r0, _, _ = tree_stats(procs[-1].pid)
                rec(case="e2e_heavy", arch=name, rep=rep, wall_s=secs, correct=ok, cp_rss_bytes=r0, job=heavy, out=o)
                print(f"e2e_heavy {name:36s} rep{rep} {'ok' if ok else 'FAIL'} {secs * 1000:.0f}ms retries={o.get('retries')}", flush=True)
            oha(base + "/jobs", "POST", json.dumps(small), 16, 1, [])  # warm-up
            for rep in range(a.reps):
                res = oha(base + "/jobs", "POST", json.dumps(small), 16, dur, [])
                s, lp = res.get("summary", {}), res.get("latencyPercentiles", {})
                rec(case="e2e_small", arch=name, rep=rep, c=16, dur=dur, rps=s.get("requestsPerSec"), success_rate=s.get("successRate"),
                    p50_ms=(lp.get("p50") or 0) * 1000, p99_ms=(lp.get("p99") or 0) * 1000, status=res.get("statusCodeDistribution"),
                    errors=res.get("errorDistribution") or res.get("error"))
                print(f"e2e_small {name:36s} rep{rep} rps={s.get('requestsPerSec') or 0:.0f} p99={(lp.get('p99') or 0) * 1000:.2f}ms "
                      f"ok={s.get('successRate')}", flush=True)
        finally:
            for p in procs: stop_server(p)


def case_coldstart(a):
    for wl in a.workers:
        w = worker(wl, "grpc", 0, 8)
        if not w:
            blocked("coldstart", wl, f"no simworker for {wl}"); continue
        ups = []
        try:
            for _ in range(2 if a.quick else 10):
                p, up = start(w[0]); ups.append(up); stop_server(p)
        except Exception as e:
            blocked("coldstart", wl, str(e)); continue
        rec(case="coldstart", worker=wl, transport="grpc", ready_s=ups)
        print(f"coldstart {wl:10s} median={sorted(ups)[len(ups) // 2] * 1000:.1f}ms n={len(ups)}", flush=True)


def case_recovery(a, case="recovery", strategies=480):
    heavy = {"strategies": 48, "bars": 5000, "dataset": "default", "chunk": 4, "ship_data": False} if a.quick else \
        {"strategies": strategies, "bars": 150000, "dataset": "default", "chunk": 10, "ship_data": False}
    g = golden(heavy["strategies"], heavy["bars"])
    for cp in a.cps:
        name = f"{cp}-cp/rust/grpc"
        try:
            procs, base = bring_up("B", cp, "rust", "grpc")
        except Exception as e:
            blocked(case, name, str(e)); continue
        try:
            post(base + "/jobs", heavy)  # warm-up
            for rep in range(a.reps):
                for kill in (False, True):
                    box = {}
                    th = threading.Thread(target=lambda: box.update(zip(("o", "secs"), post(base + "/jobs", heavy))))
                    th.start()
                    restart_s = None
                    if kill:
                        time.sleep(0.3)
                        os.killpg(procs[1].pid, signal.SIGKILL); procs[1].wait()
                        procs[1], restart_s = start(worker("rust", "grpc", 1, 4)[0])  # supervisor restart: exec -> READY
                    th.join()
                    o = box["o"]; ok = "error" not in o and correct(o, g)
                    rec(case=case, arch=name, rep=rep, killed=kill, wall_s=box["secs"], restart_s=restart_s,
                        retries=o.get("retries"), correct=ok, out=o)
                    print(f"{case}  {name:24s} rep{rep} kill={kill} {'ok' if ok else 'FAIL'} {box['secs'] * 1000:.0f}ms "
                          f"retries={o.get('retries')} restart={restart_s and round(restart_s * 1000)}ms", flush=True)
        finally:
            for p in procs: stop_server(p)


def case_research(a):
    """(a)-(d) in-process; (e) one Rust grpc worker; (f) Python controlplane + 2 Rust grpc workers (dropped if missing)."""
    script = os.path.join(ROOT, "src", "python", "research_bench.py")
    py = os.path.join(ROOT, "src", "python", ".venv", "bin", "python")
    if not os.path.exists(script):
        blocked("research", "python", "no src/python/research_bench.py"); return
    methods, procs = "abcdef", []
    try:
        procs, cp = bring_up("B", "python", "rust", "grpc")
    except Exception as e:
        blocked("research", "f (python cp + rust workers)", str(e)); methods = "abcde"
        w = worker("rust", "grpc", 0, 4)
        if w:
            procs = [start(w[0])[0]]
        else:
            methods = "abcd"; blocked("research", "e (rust grpc worker)", "no simworker for rust")
    args = ["--strategies", "48", "--bars", "5000" if a.quick else "150000", "--methods", methods,
            "--worker", f"127.0.0.1:{9400 + WORKERS.index('rust') * 20}", "--controlplane", f"http://127.0.0.1:{CPS['python']}"]
    try:
        for rep in range(a.reps):
            r = timed_run([py, script] + args, timeout=3600)
            rec(case="research", rep=rep, args=args, **{k: r.get(k) for k in ("rc", "real_s", "max_rss_bytes", "out", "stderr_tail")})
            print(f"research  python rep{rep} rc={r['rc']} methods={methods} {r.get('real_s')}s", flush=True)
    finally:
        for p in procs: stop_server(p)


CASES = {"boundary": case_boundary, "shipdata": case_shipdata, "e2e": case_e2e, "coldstart": case_coldstart,
         "recovery": case_recovery, "research": case_research,
         # The spec job (~35 ms here) ends before the 300 ms kill; this one (80x) is still running when the worker dies.
         "recovery_long": lambda a: case_recovery(a, "recovery_long", 38400)}


def main():
    global TRANSPORTS
    global OUT
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", default=",".join(CASES))
    ap.add_argument("--workers", default=",".join(WORKERS))
    ap.add_argument("--cps", default=",".join(CPS))
    ap.add_argument("--langs", default=",".join(LANGS), help="architecture A (httpserver /jobs) languages")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--transports", default=",".join(TRANSPORTS), help="subset, e.g. to re-measure one transport")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    a.workers, a.cps, a.langs = a.workers.split(","), a.cps.split(","), [l for l in a.langs.split(",") if l]
    TRANSPORTS = [t for t in TRANSPORTS if t in a.transports.split(",")]
    if a.quick:
        a.reps = 1
    OUT = os.path.join(ROOT, "raw-results", "v4", f"v4_{a.tag}.jsonl")
    if not os.access(BOUNDARY, os.X_OK):
        sys.exit("tools/bin/boundary missing: run tools/build.sh")
    rec(case="meta", quick=a.quick, reps=a.reps, workers=a.workers, cps=a.cps, langs=a.langs, started=time.strftime("%FT%T"))
    for c in a.cases.split(","):
        CASES[c](a)


if __name__ == "__main__":
    main()
