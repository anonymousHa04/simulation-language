"""Minimal shared benchmarking helpers (stdlib only)."""
import json, os, re, subprocess, time, statistics

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LANGS = ["c", "cpp", "rust", "go", "typescript", "python"]

_TIME_RE = re.compile(r"^\s*(\d+)\s+(.+?)\s*$")


def timed_run(cmd, timeout=3600, env=None):
    """Run cmd under /usr/bin/time -l. Returns dict with wall/user/sys/maxrss/footprint + last JSON line."""
    t0 = time.time()
    p = subprocess.run(["/usr/bin/time", "-l"] + cmd, capture_output=True, text=True, timeout=timeout, env=env)
    wall = time.time() - t0
    rec = {"cmd": cmd, "rc": p.returncode, "wall_s_outer": wall}
    for line in p.stderr.splitlines():
        m = re.match(r"\s*([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys", line)
        if m:
            rec["real_s"], rec["user_s"], rec["sys_s"] = map(float, m.groups())
            continue
        m = _TIME_RE.match(line)
        if m:
            k = m.group(2)
            if k == "maximum resident set size": rec["max_rss_bytes"] = int(m.group(1))
            elif k == "peak memory footprint": rec["peak_footprint_bytes"] = int(m.group(1))
            elif k == "instructions retired": rec["instructions"] = int(m.group(1))
            elif k == "cycles elapsed": rec["cycles"] = int(m.group(1))
            elif k == "involuntary context switches": rec["ivcsw"] = int(m.group(1))
    if "real_s" in rec and rec["real_s"] > 0:
        rec["cpu_util"] = (rec["user_s"] + rec["sys_s"]) / rec["real_s"]
    out = [l for l in p.stdout.strip().splitlines() if l.strip().startswith("{")]
    rec["out"] = json.loads(out[-1]) if out else None
    if p.returncode != 0:
        rec["stderr_tail"] = p.stderr[-800:]
    return rec


def summarize(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return {}
    xs = sorted(xs)
    med = statistics.median(xs)
    d = {"n": len(xs), "median": med, "min": xs[0], "max": xs[-1],
         "mean": statistics.fmean(xs)}
    d["stdev"] = statistics.stdev(xs) if len(xs) > 1 else 0.0
    d["cv"] = d["stdev"] / d["mean"] if d["mean"] else 0.0
    # median absolute deviation (robust variability)
    d["mad"] = statistics.median([abs(x - med) for x in xs])
    q1, q3 = xs[len(xs) // 4], xs[(3 * len(xs)) // 4]
    iqr = q3 - q1
    d["outliers"] = sum(1 for x in xs if x < q1 - 1.5 * iqr or x > q3 + 1.5 * iqr)
    return d


def bootstrap_ci_ratio(a, b, iters=2000, seed=1):
    """95% bootstrap CI of median(a)/median(b)."""
    import random
    rnd = random.Random(seed)
    rs = []
    for _ in range(iters):
        ra = statistics.median([rnd.choice(a) for _ in a])
        rb = statistics.median([rnd.choice(b) for _ in b])
        rs.append(ra / rb)
    rs.sort()
    return rs[int(0.025 * iters)], rs[int(0.975 * iters)]


def append_jsonl(path, rec):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "a") as f:
        f.write(json.dumps(rec) + "\n")
