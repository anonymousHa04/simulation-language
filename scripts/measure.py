#!/usr/bin/env python3
"""Measurement helpers for the benchmark harness (stdlib only, macOS-oriented).

Library use:
    import measure
    rec = measure.run_once(["src/go/run_v1.sh", "noop"])            # one run, dict
    recs = measure.run_n(cmd, n=5, warmup=1)                        # list of dicts
    with measure.ProcSampler(server_pid, interval=0.1) as s:         # server process tree sampling
        ...drive load...
    print(s.result)   # {"peak_rss_bytes":..,"cpu_s":..,"samples":..,"max_procs":..,"wall_s":..}
    s = measure.sample_proc(pid, 0.1); ...; res = s.stop()           # same, without `with`

CLI:
    python3 scripts/measure.py [-n N] [--warmup W] [--cwd DIR] [--out FILE.jsonl] -- cmd args...
        -> one JSON record per run on stdout (and appended to --out if given)
    python3 scripts/measure.py --selftest

Per-run record:
    {"cmd":[..], "run":i, "exit":rc, "wall_s":<perf_counter>, "time_real_s":<from time -l>,
     "user_s":.., "sys_s":.., "cpu_s":user+sys, "max_rss_bytes":.., "peak_footprint_bytes":..,
     "user_s_ru"/"sys_s_ru"/"cpu_s_ru": µs-resolution CPU from wait4 (time -l rounds to 10 ms),
     "instructions":.., "cycles":.., "vol_ctx_switches":.., "invol_ctx_switches":.., "page_reclaims":..,
     "page_faults":.., "json":<last stdout line that parses as JSON, or null>,
     "stdout_tail":"..", "stderr_tail":".."}
On macOS `/usr/bin/time -l` reports "maximum resident set size" in BYTES (Linux reports KiB; we
convert when running on Linux). user/sys include all waited-for children (e.g. a run_*.sh wrapper
that execs the real binary, or Python multiprocessing workers). max RSS is the max of any single
process in the tree (getrusage semantics), not the sum.
"""
import json
import os
import platform
import re
import subprocess
import sys
import tempfile
import threading
import time

TIME_BIN = "/usr/bin/time"
IS_MAC = platform.system() == "Darwin"

_RUSAGE_KEYS = {
    "maximum resident set size": "max_rss_bytes",
    "peak memory footprint": "peak_footprint_bytes",
    "instructions retired": "instructions",
    "cycles elapsed": "cycles",
    "voluntary context switches": "vol_ctx_switches",
    "involuntary context switches": "invol_ctx_switches",
    "page reclaims": "page_reclaims",
    "page faults": "page_faults",
}


def parse_time_l(text):
    """Parse BSD `/usr/bin/time -l` (or GNU `time -v` partially) output into a dict."""
    out = {}
    m = re.search(r"([\d.]+)\s+real\s+([\d.]+)\s+user\s+([\d.]+)\s+sys", text)
    if m:
        out["time_real_s"] = float(m.group(1))
        out["user_s"] = float(m.group(2))
        out["sys_s"] = float(m.group(3))
    for line in text.splitlines():
        line = line.strip()
        m = re.match(r"^(\d+)\s+(.+)$", line)
        if m and m.group(2) in _RUSAGE_KEYS:
            out[_RUSAGE_KEYS[m.group(2)]] = int(m.group(1))
    # GNU time -v fallback (Linux)
    m = re.search(r"Maximum resident set size \(kbytes\): (\d+)", text)
    if m:
        out["max_rss_bytes"] = int(m.group(1)) * 1024
    m = re.search(r"User time \(seconds\): ([\d.]+)", text)
    if m:
        out["user_s"] = float(m.group(1))
    m = re.search(r"System time \(seconds\): ([\d.]+)", text)
    if m:
        out["sys_s"] = float(m.group(1))
    if "user_s" in out and "sys_s" in out:
        out["cpu_s"] = round(out["user_s"] + out["sys_s"], 6)
    return out


def last_json_line(stdout):
    for line in reversed(stdout.strip().splitlines()):
        line = line.strip()
        if not line:
            continue
        try:
            return json.loads(line)
        except ValueError:
            continue
    return None


def run_once(cmd, cwd=None, env=None, timeout=None, run_index=0, tail=2000):
    """Run cmd under /usr/bin/time -l. Returns a record dict (see module doc)."""
    fd, tpath = tempfile.mkstemp(prefix="measure_time_", suffix=".txt")
    os.close(fd)
    flag = "-l" if IS_MAC else "-v"
    full = [TIME_BIN, flag, "-o", tpath] + list(cmd)
    t0 = time.perf_counter()
    timed_out = False
    p = subprocess.Popen(full, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         start_new_session=bool(timeout))
    bufs = {}

    def _drain(name, f):
        bufs[name] = f.read()
        f.close()
    readers = [threading.Thread(target=_drain, args=("o", p.stdout)),
               threading.Thread(target=_drain, args=("e", p.stderr))]
    for t in readers:
        t.start()
    killer = None
    if timeout:
        def _kill():
            nonlocal timed_out
            timed_out = True
            try:
                os.killpg(p.pid, 9)  # whole group: /usr/bin/time does not forward signals
            except OSError:
                pass
        killer = threading.Timer(timeout, _kill)
        killer.start()
    # wait4 gives microsecond-resolution rusage of /usr/bin/time + the measured tree
    _, status, ru = os.wait4(p.pid, 0)
    wall = time.perf_counter() - t0
    if killer:
        killer.cancel()
    p.returncode = os.waitstatus_to_exitcode(status) if hasattr(os, "waitstatus_to_exitcode") else (
        os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status))
    for t in readers:
        t.join()
    rc, so, se = (None if timed_out else p.returncode), bufs.get("o", b""), bufs.get("e", b"")
    try:
        with open(tpath) as f:
            ttext = f.read()
    finally:
        os.unlink(tpath)
    so = so.decode("utf-8", "replace")
    se = se.decode("utf-8", "replace")
    rec = {"cmd": list(cmd), "run": run_index, "exit": rc, "timed_out": timed_out, "wall_s": round(wall, 6)}
    rec.update(parse_time_l(ttext))
    # µs-resolution CPU from wait4 (time -l prints only 10 ms resolution); includes /usr/bin/time's own ~1 ms
    rec["user_s_ru"] = round(ru.ru_utime, 6)
    rec["sys_s_ru"] = round(ru.ru_stime, 6)
    rec["cpu_s_ru"] = round(ru.ru_utime + ru.ru_stime, 6)
    rec["json"] = last_json_line(so)
    rec["stdout_tail"] = so[-tail:]
    rec["stderr_tail"] = se[-tail:]
    if "time_real_s" not in rec:
        rec["time_raw"] = ttext[-tail:]
    return rec


def run_n(cmd, n=5, warmup=0, cwd=None, env=None, timeout=None, on_record=None):
    """Run cmd warmup+n times; returns the n measured records (warmups are discarded)."""
    out = []
    for i in range(warmup + n):
        rec = run_once(cmd, cwd=cwd, env=env, timeout=timeout, run_index=i - warmup)
        if i < warmup:
            continue
        out.append(rec)
        if on_record:
            on_record(rec)
    return out


# ---------------------------------------------------------------------------
# process-tree sampling

def parse_cputime(s):
    """ps `time` column: [[dd-]hh:]mm:ss[.ff] -> seconds."""
    s = s.strip()
    days = 0
    if "-" in s:
        d, s = s.split("-", 1)
        days = int(d)
    parts = s.split(":")
    secs = 0.0
    for p in parts:
        secs = secs * 60 + float(p)
    return days * 86400 + secs


def proc_tree(pid):
    """pid plus all descendants (recursive pgrep -P)."""
    seen = [pid]
    frontier = [pid]
    while frontier:
        nxt = []
        for p in frontier:
            r = subprocess.run(["pgrep", "-P", str(p)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               universal_newlines=True)
            for line in r.stdout.split():
                c = int(line)
                if c not in seen:
                    seen.append(c)
                    nxt.append(c)
        frontier = nxt
    return seen


def ps_sample(pids):
    """{pid: (rss_bytes, pct_cpu, cpu_seconds)} for the live pids among `pids`."""
    if not pids:
        return {}
    r = subprocess.run(["ps", "-o", "pid=,rss=,%cpu=,time=", "-p", ",".join(str(p) for p in pids)],
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, universal_newlines=True)
    out = {}
    for line in r.stdout.splitlines():
        f = line.split()
        if len(f) < 4:
            continue
        try:
            out[int(f[0])] = (int(f[1]) * 1024, float(f[2]), parse_cputime(f[3]))
        except ValueError:
            continue
    return out


class ProcSampler:
    """Samples RSS and CPU time of a process tree in a background thread.

    result (after stop()):
      peak_rss_bytes   max over samples of the SUM of RSS across the tree (ps rss, KiB*1024)
      peak_rss_single  max RSS of any single process
      cpu_s            CPU seconds consumed during the interval: sum over processes of
                       (last cputime - first cputime seen); a process first seen mid-interval
                       contributes from 0 (it started during the interval). CPU of children that
                       exit between samples is lost (sample faster for short-lived children).
      mean_pct_cpu     mean of the per-sample summed %cpu (ps's decaying average; informational)
      cpu_util         cpu_s / wall_s (1.0 = one core fully busy)
      samples, max_procs, wall_s
    """

    def __init__(self, pid, interval=0.2, include_children=True):
        self.pid = pid
        self.interval = interval
        self.include_children = include_children
        self._stop = threading.Event()
        self._thread = None
        self.result = None
        self._first = {}
        self._last = {}
        self._peak = 0
        self._peak1 = 0
        self._n = 0
        self._pct = 0.0
        self._maxp = 0
        self._t0 = None

    def _tick(self, initial=False):
        pids = proc_tree(self.pid) if self.include_children else [self.pid]
        smp = ps_sample(pids)
        if not smp:
            return False
        tot = 0
        pct = 0.0
        for p, (rss, pc, cpu) in smp.items():
            tot += rss
            pct += pc
            self._peak1 = max(self._peak1, rss)
            if p not in self._first:
                self._first[p] = cpu if initial else 0.0
            self._last[p] = cpu
        self._peak = max(self._peak, tot)
        self._pct += pct
        self._maxp = max(self._maxp, len(smp))
        self._n += 1
        return True

    def _loop(self):
        while not self._stop.wait(self.interval):
            if not self._tick():
                break

    def start(self):
        self._t0 = time.perf_counter()
        self._tick(initial=True)
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()
        return self

    def stop(self):
        self._stop.set()
        if self._thread:
            self._thread.join()
        self._tick()
        wall = time.perf_counter() - self._t0
        cpu = sum(self._last[p] - self._first[p] for p in self._last)
        self.result = {
            "pid": self.pid, "peak_rss_bytes": self._peak, "peak_rss_single": self._peak1,
            "cpu_s": round(cpu, 3), "wall_s": round(wall, 3),
            "cpu_util": round(cpu / wall, 3) if wall > 0 else None,
            "mean_pct_cpu": round(self._pct / self._n, 1) if self._n else None,
            "samples": self._n, "max_procs": self._maxp,
        }
        return self.result

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.stop()
        return False


def sample_proc(pid, interval=0.2, include_children=True):
    """Start sampling pid's process tree; call .stop() to get the result dict."""
    return ProcSampler(pid, interval, include_children).start()


# ---------------------------------------------------------------------------

def selftest():
    ok = True

    def chk(name, cond, detail=""):
        nonlocal ok
        ok &= bool(cond)
        print("%s %s %s" % ("PASS" if cond else "FAIL", name, detail))

    # parse helpers
    chk("parse_cputime", parse_cputime("0:01.50") == 1.5 and parse_cputime("1:02:03.00") == 3723
        and parse_cputime("2-00:00:01") == 172801)
    sample = ("        1.25 real         0.50 user         0.25 sys\n"
              "             1179648  maximum resident set size\n"
              "                 868544  peak memory footprint\n")
    p = parse_time_l(sample)
    chk("parse_time_l", p.get("time_real_s") == 1.25 and p.get("cpu_s") == 0.75 and p.get("max_rss_bytes") == 1179648
        and p.get("peak_footprint_bytes") == 868544, str(p))
    # run_once: allocate ~200 MB, burn a little CPU, print noise + JSON as the last line
    code = ("import sys\nb=bytearray(200*1024*1024)\nfor i in range(0,len(b),4096): b[i]=1\n"
            "s=0\nfor i in range(3000000): s+=i\nprint('noise')\nprint('{\"ok\": 1, \"s\": %d}' % s)\n"
            "sys.stderr.write('err\\n')\n")
    rec = run_once([sys.executable, "-c", code])
    chk("run_once exit", rec["exit"] == 0, str(rec["exit"]))
    chk("run_once json", rec["json"] == {"ok": 1, "s": sum(range(3000000))}, str(rec["json"]))
    chk("run_once rss >= 200MB", rec.get("max_rss_bytes", 0) >= 200 * 1024 * 1024, str(rec.get("max_rss_bytes")))
    chk("run_once footprint", rec.get("peak_footprint_bytes", 0) > 0 or not IS_MAC, str(rec.get("peak_footprint_bytes")))
    chk("run_once cpu", rec.get("cpu_s", 0) > 0.05 and rec["wall_s"] >= rec.get("time_real_s", 0) - 0.02,
        "cpu=%s wall=%s real=%s" % (rec.get("cpu_s"), rec["wall_s"], rec.get("time_real_s")))
    chk("run_once stderr captured", "err" in rec["stderr_tail"])
    chk("run_once wait4 cpu", abs(rec["cpu_s_ru"] - rec.get("cpu_s", 0)) < 0.05, str(rec["cpu_s_ru"]))
    rec = run_once(["sleep", "5"], timeout=0.3)
    chk("run_once timeout", rec["timed_out"] and rec["exit"] is None and rec["wall_s"] < 2, str(rec["wall_s"]))
    rec = run_once(["sh", "-c", "exit 3"])
    chk("run_once exit code", rec["exit"] == 3, str(rec["exit"]))
    recs = run_n(["true"], n=3, warmup=1)
    chk("run_n", len(recs) == 3 and [r["run"] for r in recs] == [0, 1, 2])
    # sampler: parent that spawns a child; child burns CPU and holds ~100 MB
    child = ("import time\nb=bytearray(100*1024*1024)\nfor i in range(0,len(b),4096): b[i]=1\n"
             "t=time.time()\nwhile time.time()-t<1.2: pass\n")
    parent = "import subprocess,sys\nsubprocess.run([sys.executable,'-c',%r])\n" % child
    pr = subprocess.Popen([sys.executable, "-c", parent])
    time.sleep(0.05)
    with ProcSampler(pr.pid, interval=0.1) as s:
        pr.wait()
    r = s.result
    chk("sampler child rss", r["peak_rss_bytes"] >= 100 * 1024 * 1024, str(r))
    chk("sampler child cpu", r["cpu_s"] >= 0.6 and r["max_procs"] >= 2, str(r))
    print("selftest", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main(argv):
    if "--selftest" in argv:
        return selftest()
    n, warmup, cwd, out = 1, 0, None, None
    if "--" not in argv:
        print(__doc__)
        return 2
    i = argv.index("--")
    opts, cmd = argv[:i], argv[i + 1:]
    j = 0
    while j < len(opts):
        o = opts[j]
        if o == "-n":
            n = int(opts[j + 1]); j += 2
        elif o == "--warmup":
            warmup = int(opts[j + 1]); j += 2
        elif o == "--cwd":
            cwd = opts[j + 1]; j += 2
        elif o == "--out":
            out = opts[j + 1]; j += 2
        else:
            print("unknown option", o)
            return 2
    fh = open(out, "a") if out else None

    def emit(rec):
        line = json.dumps(rec)
        print(line, flush=True)
        if fh:
            fh.write(line + "\n")
            fh.flush()
    recs = run_n(cmd, n=n, warmup=warmup, cwd=cwd, on_record=emit)
    if fh:
        fh.close()
    return 0 if all(r["exit"] == 0 for r in recs) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
