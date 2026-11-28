"""Turn raw-results/ into results/: summary.csv, benchmark-metadata.json, charts/*.png and tables/<phase>/<name>.md.

usage: python3 scripts/analyze.py [--tag final]

Every table cell is "median ±half-IQR" over the runs (n, p25/p75, min/max, stdev are in summary.csv),
unless the caption says otherwise. A missing language/case shows "–"; BLOCKED/FAIL reasons are in <phase>/blocked.
Placeholders for analysis/notes/*.md ({{table:<phase>/<name>}}) - this is the complete set:
  v1/runtime_warm     workload x lang, warm in-process iteration (ms)
  v1/runtime_cold     workload x lang, first in-process iteration (ms)
  v1/relative_to_c    workload x lang, warm median / C warm median
  v1/memory           workload x lang, peak RSS (MB)
  v1/process_start    lang: noop process cold start (ms)
  v1/build            lang: clean build time (s), output size (MB)
  v1/blocked
  v2/scaling_spec     workers x lang, compute ms, S=48 B=150000
  v2/scaling_heavy    workers x lang, compute ms, S=480 B=150000
  v2/speedup_heavy    workers x lang, speedup vs the same language's W=0
  v2/best_heavy       lang: best worker count, compute, total, RSS, CPU utilisation
  v2/correctness      lang x config: runs matching the golden hash
  v2/blocked
  v3/http_rps         scenario x lang, requests/s
  v3/http_latency     scenario x lang, p50 / p99 (ms)
  v3/http_resources   scenario x lang, server CPU (cores) / peak RSS (MB)
  v3/http_startup     lang: exec -> READY (ms), idle RSS
  v3/ws_throughput    case x lang, msgs/s delivered
  v3/ws_latency       case x lang, fast-client p50 / p99 (us)
  v3/ws_clients       case x lang, clients connected
  v3/ws_resources     case x lang, RSS per connection (KB) / server CPU / dropped
  v3/json_parse       doc x lang, parse MB/s
  v3/json_serialize   doc x lang, serialize MB/s
  v3/json_stream      lang: NDJSON msgs/s, allocations, GC, RSS
  v3/db_throughput    phase x lang, ops/s
  v3/db_latency       phase x lang, p50 / p99 (us)
  v3/blocked
  v4/boundary_latency     transport/size x worker, single in-flight echo p50 / p99 (us)
  v4/boundary_throughput  transport/size x worker, echo msgs/s at 64 in flight
  v4/shipdata             transport/mode x worker, S=48 B=150000 job wall (ms)
  v4/e2e_heavy            architecture: S=480 B=150000 chunk 10 job wall (s)
  v4/e2e_small            architecture: S=4 B=2000 job under oha c=16: rps, p50, p99
  v4/coldstart            worker: exec -> READY (ms)
  v4/recovery             architecture: baseline vs kill -9 at 300 ms, retries, restart (spec size)
  v4/recovery_long        same at S=38400, so the kill lands mid-job
  v4/research             Python research workflow: ms per method a-f
  v4/blocked
"""
import argparse, csv, glob, json, os, platform, statistics, subprocess, sys, time
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, LANGS

RAW, RES = os.path.join(ROOT, "raw-results"), os.path.join(ROOT, "results")
S = defaultdict(list)          # (phase, table, case, col) -> samples
UNIT = {}                      # table -> unit
BLOCK = defaultdict(list)      # phase -> [(key, status, reason)]
ORDER = LANGS + ["python-numpy", "python-threads", "python-ft", "python-orjson", "python-msgspec", "cpp-nlohmann", "go-goccy"]
COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]  # dataviz default, fixed order


def jl(path):
    out = []
    for f in sorted(glob.glob(path)):
        for line in open(f):
            line = line.strip()
            if line:
                try: out.append(json.loads(line))
                except ValueError: pass
    return out


def add(phase, table, case, col, v, unit=None):
    if v is not None:
        S[(phase, table, str(case), col)].append(float(v))
        if unit: UNIT[table] = unit


def stats(xs):
    xs = sorted(xs)
    q = statistics.quantiles(xs, n=4, method="inclusive") if len(xs) > 1 else [xs[0]] * 3
    return {"n": len(xs), "median": statistics.median(xs), "p25": q[0], "p75": q[2], "min": xs[0], "max": xs[-1],
            "mean": statistics.fmean(xs), "stdev": statistics.stdev(xs) if len(xs) > 1 else 0.0}


def med(phase, table, case, col):
    xs = S.get((phase, table, str(case), col))
    return statistics.median(xs) if xs else None


def fmt(v):
    if v is None: return "–"
    a = abs(v)
    return f"{v:,.0f}" if a >= 100 else f"{v:.1f}" if a >= 10 else f"{v:.2f}" if a >= 0.1 else f"{v:.3g}"


def cell(phase, table, case, col):
    xs = S.get((phase, table, str(case), col))
    if not xs: return "–"
    s = stats(xs)
    return fmt(s["median"]) + (f" ±{fmt((s['p75'] - s['p25']) / 2)}" if s["n"] > 1 else "")


def keys(phase, table, i):
    seen = []
    for k in S:
        if k[0] == phase and k[1] == table and k[i] not in seen: seen.append(k[i])
    return seen


def sort_cols(cols):
    return sorted(cols, key=lambda c: (ORDER.index(c) if c in ORDER else len(ORDER), c))


def md(header, rows):
    return "\n".join(["| " + " | ".join(header) + " |", "|" + "---|" * len(header)] + ["| " + " | ".join(map(str, r)) + " |" for r in rows])


TABLES = {}


def write(phase, name, caption, body):
    TABLES[f"{phase}/{name}"] = f"_{caption}_\n\n{body}\n"


def pivot(phase, table, caption, cases=None, cell_fn=None, first="case"):
    cs = cases or keys(phase, table, 2)
    cols = sort_cols(keys(phase, table, 3))
    if not cs:
        return write(phase, table, caption, "_(no data)_")
    f = cell_fn or (lambda c, l: cell(phase, table, c, l))
    write(phase, table, caption + (f" Unit: {UNIT[table]}." if table in UNIT else ""),
          md([first] + cols, [[c] + [f(c, l) for l in cols] for c in cs]))


def pair(phase, a, b):
    """cell 'median(a) / median(b)' for latency pairs (p50 / p99)."""
    return lambda c, l: "–" if med(phase, a, c, l) is None else f"{fmt(med(phase, a, c, l))} / {fmt(med(phase, b, c, l))}"


def block(phase, key, status, reason):
    BLOCK[phase].append((key, status, (reason or "")[:200].replace("|", "/").replace("\n", " ")))


# ---------------------------------------------------------------------------
def v1(tag):
    for r in jl(f"{RAW}/v1/runs_{tag}.jsonl"):
        o, l, wl = r.get("out") or {}, r["lang"], r["workload"]
        it = o.get("iters_ns") or []
        if l == "python-numpy" and r.get("rc") == 3:  # exit 3 = "workload not applicable" (v1bench_numpy.py)
            continue  # python-numpy implements only vectorizable workloads; the rest are N/A ("–"), not failures
        if r.get("rc") != 0 or not it:
            block("v1", f"{wl}/{l}", "FAIL", r.get("stderr_tail") or f"rc={r.get('rc')}"); continue
        gf = os.path.join(ROOT, "expected", "v1", f"{wl}.full.json")
        if os.path.exists(gf) and l != "python-numpy":
            g = json.load(open(gf)); g = g.get("result", g)
            if {k: str(v) for k, v in (o.get("result") or {}).items()} != {k: str(v) for k, v in g.items()}:
                block("v1", f"{wl}/{l}", "FAIL", "result differs from golden")
        add("v1", "runtime_cold", wl, l, it[0] / 1e6, "ms")
        add("v1", "runtime_warm", wl, l, statistics.median(it[1:] or it) / 1e6, "ms")
        add("v1", "memory", wl, l, (r.get("max_rss_bytes") or 0) / 1e6 or None, "MB")
    for wl in keys("v1", "runtime_warm", 2):
        c = med("v1", "runtime_warm", wl, "c")
        for l in keys("v1", "runtime_warm", 3):
            for x in S.get(("v1", "runtime_warm", wl, l), []):
                if c: add("v1", "relative_to_c", wl, l, x / c, "x (lower is faster)")
    pivot("v1", "runtime_warm", "Median over process runs of each run's median warm iteration (iterations 2..K; K=1 languages use their single iteration).", first="workload")
    pivot("v1", "runtime_cold", "First in-process iteration (allocation + data generation + compute) per process run.", first="workload")
    pivot("v1", "relative_to_c", "Each run's warm time divided by C's median warm time.", first="workload")
    pivot("v1", "memory", "Peak RSS of the whole process (/usr/bin/time -l).", first="workload")
    rows = []
    for r in jl(f"{RAW}/v1/coldstart.jsonl"):
        if "times" in r:
            s = stats([t * 1e3 for t in r["times"]]); add("v1", "process_start", "noop", r["lang"], s["median"], "ms")
            rows.append([r["lang"], fmt(s["median"]), fmt(s["stdev"]), fmt(s["min"]), fmt(s["max"]), s["n"]])
        else: block("v1", f"coldstart/{r['lang']}", "FAIL", r.get("error"))
    write("v1", "process_start", "`run_v1.sh noop` exec to exit, hyperfine -N, 5 warm-up runs (ms).",
          md(["lang", "median", "stdev", "min", "max", "n"], rows) if rows else "_(no data)_")
    rows = []
    for r in jl(f"{RAW}/v1/build.jsonl"):
        b = r.get("clean_build_s") or []
        if b:
            s = stats(b); rows.append([r["lang"], fmt(s["median"]), fmt(s["min"]), fmt(s["max"]), s["n"], fmt(sum(r.get("sizes", {}).values()) / 1e6)])
    write("v1", "build", "Clean release build wall time (s) and total size of bin/ or dist/ outputs (MB).",
          md(["lang", "median s", "min", "max", "n", "outputs MB"], rows) if rows else "_(no data)_")


def v2(tag):
    gold = {}
    for r in jl(f"{RAW}/v2/runs_{tag}.jsonl"):
        o, l, cfg, w = r.get("out") or {}, r["lang"], r["config"], r["workers"]
        if r.get("rc") != 0 or not o:
            block("v2", f"{cfg}/W{w}/{l}", "FAIL", r.get("stderr_tail") or f"rc={r.get('rc')}"); continue
        k = (r["S"], r["B"])
        if k not in gold:
            f = os.path.join(ROOT, "expected", "v2", f"default_S{k[0]}_B{k[1]}.json")
            gold[k] = json.load(open(f)) if os.path.exists(f) else None
        g = gold[k]
        ok = bool(g) and o.get("strategies_hash") == g["strategies_hash"] and o.get("sum_equity_bits") == g["sum_equity_bits"]
        add("v2", "correct", cfg, l, 1.0 if ok else 0.0)
        if not ok: block("v2", f"{cfg}/W{w}/{l}", "FAIL", "aggregate differs from golden"); continue
        add("v2", f"scaling_{cfg}", w, l, o["compute_ns"] / 1e6, "ms")
        add("v2", f"total_{cfg}", w, l, o["total_ns"] / 1e6, "ms")
        add("v2", f"rss_{cfg}", w, l, (r.get("max_rss_bytes") or 0) / 1e6)
        add("v2", f"cpu_{cfg}", w, l, r.get("cpu_util"))
    for cfg in ("spec", "heavy"):
        ws = sorted(keys("v2", f"scaling_{cfg}", 2), key=int)
        pivot("v2", f"scaling_{cfg}", f"V2 compute_ns (release work -> all results) for config {cfg}; W=0 is sequential.", ws, first="workers")
    for w in keys("v2", "scaling_heavy", 2):
        for l in keys("v2", "scaling_heavy", 3):
            base = med("v2", "scaling_heavy", "0", l)
            for x in S.get(("v2", "scaling_heavy", w, l), []):
                if base: add("v2", "speedup_heavy", w, l, base / x, "x vs W=0")
    pivot("v2", "speedup_heavy", "Median W=0 compute divided by each run's compute (heavy config).",
          sorted(keys("v2", "speedup_heavy", 2), key=int), first="workers")
    rows = []
    for l in sort_cols(keys("v2", "scaling_heavy", 3)):
        ws = [w for w in keys("v2", "scaling_heavy", 2) if med("v2", "scaling_heavy", w, l) is not None]
        b = min(ws, key=lambda w: med("v2", "scaling_heavy", w, l))
        rows.append([l, b, cell("v2", "scaling_heavy", b, l), cell("v2", "total_heavy", b, l), cell("v2", "rss_heavy", b, l), cell("v2", "cpu_heavy", b, l)])
    write("v2", "best_heavy", "Heavy config at each language's fastest worker count.",
          md(["lang", "best W", "compute ms", "total ms", "peak RSS MB", "CPU util (cores)"], rows) if rows else "_(no data)_")
    pivot("v2", "correct", "Runs whose strategies_hash and sum_equity_bits equal the golden.",
          cell_fn=lambda c, l: (lambda xs: f"{int(sum(xs))}/{len(xs)}" if xs else "–")(S.get(("v2", "correct", c, l))), first="config")
    TABLES["v2/correctness"] = TABLES.pop("v2/correct")


def v3(tag):
    for r in jl(f"{RAW}/v3/http_{tag}.jsonl"):
        l = r["lang"]
        if r.get("kind") == "startup":
            for x in r.get("ready_s", []): add("v3", "startup", "ready_ms", l, x * 1e3)
            add("v3", "startup", "idle_rss_mb", l, r.get("idle_rss_bytes", 0) / 1e6); add("v3", "startup", "processes", l, r.get("nproc"))
            continue
        sc = r["scenario"]
        if not r.get("rps") or (r.get("success_rate") or 0) < 0.999:
            block("v3", f"http/{sc}/{l}/rep{r.get('rep')}", "FAIL", f"success={r.get('success_rate')} errors={r.get('errors')}")
        add("v3", "http_rps", sc, l, r.get("rps"), "requests/s")
        add("v3", "http_p50", sc, l, r.get("p50_ms")); add("v3", "http_p99", sc, l, r.get("p99_ms"))
        add("v3", "http_cpu", sc, l, r.get("server_cpu_util")); add("v3", "http_rss", sc, l, (r.get("server_peak_rss") or 0) / 1e6)
    pivot("v3", "http_rps", "oha, keep-alive, per-scenario concurrency (see bench_v3_http.py); median ±half-IQR over reps.")
    write_pair = lambda t, a, b, cap: (pivot("v3", a, cap, cell_fn=pair("v3", a, b)), TABLES.__setitem__(f"v3/{t}", TABLES.pop(f"v3/{a}")))
    write_pair("http_latency", "http_p50", "http_p99", "Median over reps of oha p50 / p99 (ms).")
    write_pair("http_resources", "http_cpu", "http_rss", "Server process tree: CPU cores used / peak RSS MB (median over reps).")
    pivot("v3", "startup", "Server exec -> READY (10 cold starts), idle RSS after start, process count.", first="metric")
    TABLES["v3/http_startup"] = TABLES.pop("v3/startup")
    for r in jl(f"{RAW}/v3/ws_{tag}.jsonl"):
        w, l, c = r.get("wsload") or {}, r["lang"], r["case"]
        if "error" in w or not w.get("msgs_per_s"):
            block("v3", f"ws/{c}/{l}/rep{r.get('rep')}", "FAIL", str(w.get("error"))); continue
        f = w.get("fast") or {}
        add("v3", "ws_throughput", c, l, w.get("msgs_per_s"), "msgs/s received by all clients")
        add("v3", "ws_p50", c, l, f.get("p50_us")); add("v3", "ws_p99", c, l, f.get("p99_us"))
        add("v3", "ws_rss", c, l, (r.get("rss_per_conn_bytes") or 0) / 1e3); add("v3", "ws_cpu", c, l, r.get("server_cpu_util"))
        add("v3", "ws_drop", c, l, (w.get("server_stats_delta") or {}).get("dropped"))
        add("v3", "ws_clients", c, l, w.get("clients_connected"), "clients")
    pivot("v3", "ws_throughput", "wsload window throughput.")
    pivot("v3", "ws_clients", "Clients actually connected (of the case's target); compare throughput/latency only at equal counts.")
    write_pair("ws_latency", "ws_p50", "ws_p99", "Fast clients, tick ts -> receive (us): p50 / p99, median over reps.")
    pivot("v3", "ws_rss", "RSS per connection KB / server CPU cores / messages dropped (median over reps).",
          cell_fn=lambda c, l: "–" if med("v3", "ws_rss", c, l) is None else
          f"{fmt(med('v3', 'ws_rss', c, l))} / {fmt(med('v3', 'ws_cpu', c, l))} / {fmt(med('v3', 'ws_drop', c, l))}")
    TABLES["v3/ws_resources"] = TABLES.pop("v3/ws_rss")
    for r in jl(f"{RAW}/v3/json_{tag}.jsonl"):
        l = r["lang"]
        if r.get("status") != "ok":
            block("v3", f"json/{l}", r.get("status", "FAIL"), r.get("reason") or f"rc={r.get('rc')} mismatch={r.get('mismatch')}"); continue
        o = r["out"]
        for d, v in o.get("docs", {}).items():
            add("v3", "json_parse", d, l, v.get("parse_mb_s"), "MB/s"); add("v3", "json_serialize", d, l, v.get("ser_mb_s"), "MB/s")
        add("v3", "json_stream", "stream msgs/s", l, (o.get("stream") or {}).get("msgs_per_s"))
        add("v3", "json_stream", "alloc_count (M)", l, o.get("alloc_count") and o["alloc_count"] / 1e6)
        add("v3", "json_stream", "alloc_bytes (MB)", l, o.get("alloc_bytes") and o["alloc_bytes"] / 1e6)
        add("v3", "json_stream", "gc_count", l, o.get("gc_count"))
        add("v3", "json_stream", "gc_pause (ms)", l, o.get("gc_pause_ns") and o["gc_pause_ns"] / 1e6)
        add("v3", "json_stream", "peak RSS (MB)", l, (r.get("max_rss_bytes") or 0) / 1e6)
    docs = ["small", "medium", "large", "nested"]
    pivot("v3", "json_parse", "Typed decode + validation throughput.", [d for d in docs if keys("v3", "json_parse", 2)], first="doc")
    pivot("v3", "json_serialize", "Encode of the typed structure.", [d for d in docs if keys("v3", "json_serialize", 2)], first="doc")
    pivot("v3", "json_stream", "NDJSON stream rate, plus allocation/GC totals of the whole jsonbench run (null = not measurable).", first="metric")
    for r in jl(f"{RAW}/v3/db_{tag}.jsonl"):
        l = r["lang"]
        if r.get("status") != "ok":
            block("v3", f"db/{l}", r.get("status", "FAIL"), r.get("reason") or f"rc={r.get('rc')} verify={(r.get('out') or {}).get('verify')}"); continue
        for ph, v in (r["out"].get("phases") or {}).items():
            add("v3", "db_throughput", ph, l, v.get("ops_per_s"), "ops/s")
            add("v3", "db_p50", ph, l, v.get("p50_us")); add("v3", "db_p99", ph, l, v.get("p99_us"))
    pivot("v3", "db_throughput", "SPEC §5.4 phases.", first="phase")
    pivot("v3", "db_p50", "Per-op latency p50 / p99 (us), median over runs; – = no per-op timing.", cell_fn=pair("v3", "db_p50", "db_p99"), first="phase")
    TABLES["v3/db_latency"] = TABLES.pop("v3/db_p50")


def v4(tag):
    recs = jl(f"{RAW}/v4/v4_{tag}.jsonl")
    meta = [r for r in recs if r.get("case") == "meta"]
    for r in recs:
        c = r.get("case")
        if r.get("status") in ("BLOCKED", "FAIL"):
            block("v4", f"{c}/{r.get('key') or r.get('arch')}", r["status"], r.get("reason")); continue
        if c == "boundary":
            for sz, v in sorted(((r.get("out") or {}).get("sizes") or {}).items(), key=lambda kv: int(kv[0])):
                n = int(sz)
                case = f"{r['transport']} " + (f"{n >> 20}MB" if n >= 1 << 20 else f"{n >> 10}KB" if n >= 1024 else f"{n}B")
                if "error" in v:
                    block("v4", f"boundary/{r['worker']}/{case}", "BLOCKED" if v["error"].startswith("BLOCKED") else "FAIL", v["error"]); continue
                add("v4", "b_p50", case, r["worker"], v["single"]["p50_us"]); add("v4", "b_p99", case, r["worker"], v["single"]["p99_us"])
                add("v4", "boundary_throughput", case, r["worker"], v["throughput"]["msgs_per_s"], "msgs/s at 64 in flight")
            if "error" in (r.get("out") or {}): block("v4", f"boundary/{r['worker']}/{r['transport']}", "FAIL", r["out"]["error"])
        elif c == "shipdata":
            mode = "by value" if r["ship_data"] else "shm (mmap)" if r["shm"] else "by reference"
            if not r.get("correct"):
                err = (r.get("out") or {}).get("error") or "wrong result"
                block("v4", f"shipdata/{r['worker']}/{r['transport']}/{mode}", "BLOCKED" if "BLOCKED" in err else "FAIL", err); continue
            for x in r["out"]["runs"]:
                add("v4", "shipdata", f"{r['transport']} {mode}", r["worker"], x["elapsed_ns"] / 1e6, "ms (client wall, 4 tasks of 12, 4 in flight)")
        elif c == "e2e_heavy":
            if not r.get("correct"): block("v4", f"e2e_heavy/{r['arch']}/rep{r['rep']}", "FAIL", json.dumps(r.get("out"))[:200]); continue
            add("v4", "e2e_heavy", r["arch"], "wall_s", r["wall_s"]); add("v4", "e2e_heavy", r["arch"], "cp_rss_mb", r.get("cp_rss_bytes", 0) / 1e6)
            add("v4", "e2e_heavy", r["arch"], "retries", (r.get("out") or {}).get("retries"))
        elif c == "e2e_small":
            if (r.get("success_rate") or 0) < 0.999: block("v4", f"e2e_small/{r['arch']}/rep{r['rep']}", "FAIL", f"success={r.get('success_rate')} {r.get('errors')}")
            for k in ("rps", "p50_ms", "p99_ms", "success_rate"): add("v4", "e2e_small", r["arch"], k, r.get(k))
        elif c == "coldstart":
            for x in r["ready_s"]: add("v4", "coldstart", r["worker"], "ready_ms", x * 1e3)
        elif c in ("recovery", "recovery_long"):
            k = "killed" if r["killed"] else "baseline"
            if not r.get("correct"): block("v4", f"{c}/{r['arch']}/{k}/rep{r['rep']}", "FAIL", json.dumps(r.get("out"))[:200]); continue
            add("v4", c, r["arch"], f"{k}_s", r["wall_s"])
            if r["killed"]: add("v4", c, r["arch"], "retries", r.get("retries")); add("v4", c, r["arch"], "restart_ms", (r.get("restart_s") or 0) * 1e3)
        elif c == "research":
            if r.get("rc") != 0: block("v4", f"research/rep{r['rep']}", "FAIL", r.get("stderr_tail")); continue
            o = r.get("out") or {}
            names = {"a": "a pure Python", "b": "b numpy", "c": "c Rust FFI (PyO3)", "d": "d C++ FFI (ctypes)",
                     "e": "e remote Rust worker (gRPC)", "f": "f Python controlplane + Rust workers"}
            add("v4", "research", "dataset generation (Python)", "ms", o.get("gen_ns", 0) / 1e6)
            for m, v in (o.get("methods") or {}).items():
                add("v4", "research", names.get(m, m), "ms", (v.get("run_ns") or 0) / 1e6 or None)
    pivot("v4", "b_p50", "Echo round trip, one request in flight, client wall time p50 / p99 (us); median over process reps. go-inproc = in-process copy (no boundary).",
          cell_fn=pair("v4", "b_p50", "b_p99"), first="transport payload")
    TABLES["v4/boundary_latency"] = TABLES.pop("v4/b_p50")
    pivot("v4", "boundary_throughput", "Echo closed loop, 64 requests in flight, 5 s.", first="transport payload")
    pivot("v4", "shipdata", "S=48, B=150,000 job straight to one worker (tools/boundary --mode job).", first="transport / data")
    pivot("v4", "e2e_heavy", "POST /jobs S=480 B=150000 chunk 10: wall s, control-plane RSS MB after the job, retries. A = in-process httpserver, B = controlplane + 2 workers x 4 threads.", first="architecture")
    pivot("v4", "e2e_small", "POST /jobs S=4 B=2000 chunk 1 under oha c=16 (rps, ms, success rate).", first="architecture")
    pivot("v4", "coldstart", "Worker exec -> READY on grpc, measured from Python Popen (includes fork/exec).", first="worker")
    pivot("v4", "recovery", "Spec heavy job (S=480) with 2 Rust workers; kill -9 of worker 2 at 300 ms then restart (exec -> READY). "
          "The job finishes in ~35 ms on this machine, so the kill lands after it: retries 0 is expected; only restart_ms is meaningful.", first="architecture")
    pivot("v4", "recovery_long", "Same, S=38400 (80x) so the job is still running when worker 2 is killed at 300 ms. "
          "Results checked against the in-process Go reference.", first="architecture")
    pivot("v4", "research", "src/python/research_bench.py, S=48 B=150000: run time per method (ms); results are checked against the golden by the script (exit 1 on mismatch).", first="field")
    return meta


# ---------------------------------------------------------------------------
def chart(name, phase, table, title, ylabel, cases=None, log=False, cols=None):
    try:
        import matplotlib; matplotlib.use("Agg"); import matplotlib.pyplot as plt
    except ImportError:
        BLOCK["charts"].append((name, "BLOCKED", "matplotlib not installed for this python3")); return
    cs = cases or keys(phase, table, 2)
    cols = [c for c in sort_cols(cols or keys(phase, table, 3))]
    if not cs or not cols: return
    fig, ax = plt.subplots(figsize=(max(6, 0.9 * len(cs) * max(1, len(cols)) / 3), 4.2), dpi=130)
    wd = 0.8 / len(cols)
    for j, l in enumerate(cols):
        ys = [med(phase, table, c, l) or 0 for c in cs]
        ax.bar([i + (j - (len(cols) - 1) / 2) * wd for i in range(len(cs))], ys, wd * 0.9, label=l,
               color=COLORS[j % len(COLORS)] if j < len(COLORS) else "#999999")
    ax.set_xticks(range(len(cs))); ax.set_xticklabels(cs, rotation=30, ha="right", fontsize=8)
    if log: ax.set_yscale("log")
    ax.set_ylabel(ylabel); ax.set_title(title, fontsize=10)
    ax.grid(axis="y", color="#e5e5e5", lw=0.6); ax.set_axisbelow(True)
    for s in ("top", "right"): ax.spines[s].set_visible(False)
    ax.legend(fontsize=7, ncol=min(len(cols), 6), frameon=False)
    fig.tight_layout(); fig.savefig(os.path.join(RES, "charts", name + ".png")); plt.close(fig)


def sh(cmd):
    try: return subprocess.run(cmd, capture_output=True, text=True, timeout=10).stdout.strip()
    except Exception: return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    for d in ("charts", "tables"): os.makedirs(os.path.join(RES, d), exist_ok=True)
    v1(a.tag); v2(a.tag); v3(a.tag); meta = v4(a.tag)
    for ph in ("v1", "v2", "v3", "v4"):
        rows = [list(b) for b in BLOCK.get(ph, [])]
        write(ph, "blocked", "Cases that did not produce a valid measurement.", md(["case", "status", "reason"], rows) if rows else "None.")
    chart("v1_relative_to_c", "v1", "relative_to_c", "V1 warm runtime relative to C (lower is faster)", "x C", log=True)
    for cfg in ("spec", "heavy"):
        chart(f"v2_scaling_{cfg}", "v2", f"scaling_{cfg}", f"V2 compute time by worker count ({cfg})", "ms", sorted(keys("v2", f"scaling_{cfg}", 2), key=int), log=True)
    chart("v3_http_rps", "v3", "http_rps", "V3 HTTP requests/s by scenario", "requests/s", log=True)
    chart("v3_db_throughput", "v3", "db_throughput", "V3 DB/queue ops/s by phase", "ops/s", log=True)
    chart("v4_boundary_p50", "v4", "b_p50", "V4 echo p50 latency, 1 in flight", "us", log=True)
    chart("v4_shipdata", "v4", "shipdata", "V4 S=48 B=150k job: data by value vs reference", "ms")
    chart("v4_e2e_heavy", "v4", "e2e_heavy", "V4 heavy job wall time by architecture", "s", cols=["wall_s"])
    for k, body in TABLES.items():
        p = os.path.join(RES, "tables", k + ".md"); os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, "w").write(body)
    with open(os.path.join(RES, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f); w.writerow(["phase", "table", "case", "column", "unit", "n", "median", "p25", "p75", "min", "max", "mean", "stdev"])
        for (ph, t, c, col), xs in sorted(S.items()):
            s = stats(xs); w.writerow([ph, t, c, col, UNIT.get(t, ""), s["n"]] + [f"{s[k]:.6g}" for k in ("median", "p25", "p75", "min", "max", "mean", "stdev")])
    env = os.path.join(ROOT, "environment")
    rd = lambda p: open(p).read() if os.path.exists(p) else None
    md_meta = {"generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "tag": a.tag, "analyzer_python": platform.python_version(),
               "system_info": rd(os.path.join(env, "system-info.txt")), "versions": rd(os.path.join(env, "versions.txt")),
               "sysinfo_at_run_start": rd(os.path.join(RAW, "logs", "sysinfo_at_start.txt")),
               "run_status": rd(os.path.join(RAW, "logs", "status.txt")), "git_head": sh(["git", "-C", ROOT, "rev-parse", "HEAD"]),
               "raw_files": sorted(os.path.relpath(p, ROOT) for p in glob.glob(f"{RAW}/**/*.json*", recursive=True)),
               "v4_runs": meta, "smoke_data_present": any(m.get("quick") for m in meta),
               "blocked": {k: [list(x) for x in v] for k, v in BLOCK.items()}, "tables": sorted(TABLES)}
    json.dump(md_meta, open(os.path.join(RES, "benchmark-metadata.json"), "w"), indent=1)
    nb = sum(len(v) for v in BLOCK.values())
    print(f"analyze: {len(S)} series, {len(TABLES)} tables, {nb} blocked/failed entries -> results/")


if __name__ == "__main__":
    main()
