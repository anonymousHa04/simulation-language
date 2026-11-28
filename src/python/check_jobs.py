"""Correctness check for any POST /jobs endpoint (SPEC 6.2 / 6.3) against expected/v2 goldens.
usage: python3 check_jobs.py PORT [--heavy]     (--heavy adds S48/S480 at B=150000)
Checks: every S48 B5000 golden with ship_data false and true and several chunk sizes (1, 7, 48, 1000),
the reply fields, and 400s for invalid bodies. Exit 0 iff everything passes."""
import glob
import json
import os
import sys
import urllib.error
import urllib.request

port = int(sys.argv[1])
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
KEYS = ("total_trades", "sum_equity", "sum_equity_bits", "strategies_hash")


def post(body):
    req = urllib.request.Request("http://127.0.0.1:%d/jobs" % port, data=body.encode(), method="POST",
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=600) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"{}")


fails = 0


def check(label, ok):
    global fails
    fails += not ok
    if not ok:
        print("FAIL", label)


cases = []
for path in sorted(glob.glob(os.path.join(ROOT, "expected/v2/*.json"))):
    name, s, b = os.path.basename(path)[:-5].rsplit("_", 2)
    S, B = int(s[1:]), int(b[1:])
    if B == 5000:
        cases += [(name, S, B, c, ship, path) for c in (1, 7, 48, 1000) for ship in (False, True)]
    elif B == 150000 and "--heavy" in sys.argv:
        cases += [(name, S, B, 10, ship, path) for ship in (False, True)]
for name, S, B, C, ship, path in cases:
    exp = json.load(open(path))
    st, got = post(json.dumps({"strategies": S, "bars": B, "dataset": name, "chunk": C, "ship_data": ship}))
    label = "%s S%d B%d chunk%d ship=%s" % (name, S, B, C, ship)
    check(label + " status %s %s" % (st, got.get("error", "")), st == 200)
    if st == 200:
        check(label + " aggregate", all(got.get(k) == exp[k] for k in KEYS))
        check(label + " tasks", got.get("tasks") == -(-S // C))
        check(label + " fields", all(type(got.get(k)) is int and got[k] >= 0
                                     for k in ("elapsed_ns", "worker_compute_ns_sum", "retries")))

# dataset defaults to "default" and ship_data to false
st, got = post('{"strategies":48,"bars":5000,"chunk":5}')
exp = json.load(open(os.path.join(ROOT, "expected/v2/default_S48_B5000.json")))
check("defaults", st == 200 and all(got.get(k) == exp[k] for k in KEYS))

bad = ['', 'nope', '[]', '{"strategies":0,"bars":10,"chunk":1}', '{"strategies":4,"bars":0,"chunk":1}',
       '{"strategies":4,"bars":10,"chunk":0}', '{"strategies":4.0,"bars":10,"chunk":1}',
       '{"strategies":true,"bars":10,"chunk":1}', '{"strategies":4,"bars":10,"chunk":1,"dataset":"x"}',
       '{"strategies":4,"bars":10,"chunk":1,"ship_data":1}', '{"strategies":4,"bars":10}',
       '{"strategies":4,"bars":5000001,"chunk":1}']
for body in bad:
    st, got = post(body)
    check("400 for %r (got %s)" % (body, st), st == 400 and isinstance(got.get("error"), str))

n = len(cases) * 4 + 1 + len(bad)
print("%s: %d/%d checks passed" % ("PASS" if not fails else "FAIL", n - fails, n))
sys.exit(1 if fails else 0)
