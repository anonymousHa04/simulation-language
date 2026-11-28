#!/usr/bin/env python3
"""Contract test for the SPEC §5.1 HTTP API (httpserver). Stdlib only.

usage: python3 scripts/contract_http.py <port> [--host 127.0.0.1] [--quiet]

Prints PASS/FAIL (and WARN for spec-ambiguous behaviour that does not fail the run) per check,
then a summary line. Exit code 0 = all hard checks passed, 1 = at least one FAIL, 2 = cannot connect.

All requests are issued over ONE persistent HTTP/1.1 connection (keep-alive is required by §5);
the concurrency check opens a few extra connections.
"""
import http.client
import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ref_kernel  # noqa: E402

PASSES = 0
FAILS = 0
WARNS = 0
QUIET = False


def report(kind, name, detail=""):
    global PASSES, FAILS, WARNS
    if kind == "PASS":
        PASSES += 1
        if QUIET:
            return
    elif kind == "FAIL":
        FAILS += 1
    else:
        WARNS += 1
    line = "%s %s" % (kind, name)
    if detail:
        line += "  " + detail
    print(line, flush=True)


def check(name, cond, detail=""):
    report("PASS" if cond else "FAIL", name, detail)
    return cond


def short(b, n=200):
    s = b if isinstance(b, str) else b.decode("utf-8", "replace")
    return s if len(s) <= n else s[:n] + "...(%d bytes)" % len(s)


class Conn:
    def __init__(self, host, port):
        self.host, self.port = host, port
        self.c = None
        self.connects = 0
        self.closed_after_2xx = []
        self.closed_after_other = []

    def _open(self):
        self.c = http.client.HTTPConnection(self.host, self.port, timeout=30)
        self.c.connect()
        self.connects += 1

    def req(self, method, path, body=None, raw=None):
        """body: object -> JSON-encoded; raw: bytes sent verbatim. Returns (status, headers, bytes, json|None)."""
        if raw is None and body is not None:
            raw = json.dumps(body).encode()
        headers = {}
        if raw is not None:
            headers["Content-Type"] = "application/json"
        for attempt in (0, 1):
            if self.c is None:
                self._open()
            try:
                self.c.request(method, path, body=raw, headers=headers)
                r = self.c.getresponse()
                data = r.read()
                break
            except (http.client.HTTPException, ConnectionError, OSError):
                self.c.close()
                self.c = None
                if attempt == 1:
                    raise
        if r.will_close:
            (self.closed_after_2xx if 200 <= r.status < 300 else self.closed_after_other).append(
                "%s %s -> %d" % (method, path, r.status))
            self.c.close()
            self.c = None
        js = None
        try:
            js = json.loads(data)
        except ValueError:
            pass
        return r.status, r, data, js


def is_int(x):
    return isinstance(x, int) and not isinstance(x, bool)


def is_num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def num_eq(x, ref):
    return is_num(x) and float(x) == ref


# ---------------------------------------------------------------------------

def t_health(cn):
    st, r, data, js = cn.req("GET", "/health")
    check("health", st == 200 and js == {"status": "ok"}, "status=%d body=%s" % (st, short(data)))
    ct = r.getheader("Content-Type", "")
    if "application/json" not in ct:
        report("WARN", "health content-type", repr(ct))


def t_marketdata(cn):
    o, h, l, c, v = ref_kernel.dataset()
    for n, sym in ((1, "AAPL"), (100, "MSFT"), (5000, "AAPL"), (10000, "X-1")):
        st, r, data, js = cn.req("GET", "/marketdata?symbol=%s&n=%d" % (sym, n))
        name = "marketdata n=%d" % n
        if not check(name + " status", st == 200, "status=%d body=%s" % (st, short(data))):
            continue
        if not check(name + " json", isinstance(js, dict), short(data)):
            continue
        check(name + " symbol", js.get("symbol") == sym, repr(js.get("symbol")))
        check(name + " count", is_int(js.get("count")) and js.get("count") == n, repr(js.get("count")))
        bars = js.get("bars")
        if not check(name + " bars length", isinstance(bars, list) and len(bars) == n,
                     "len=%s" % (len(bars) if isinstance(bars, list) else type(bars).__name__)):
            continue
        bad = None
        for i, b in enumerate(bars):
            if not isinstance(b, dict):
                bad = "bar %d not an object" % i
                break
            if not (is_int(b.get("i")) and b["i"] == i):
                bad = "bar %d: i=%r" % (i, b.get("i"))
                break
            for k, arr in (("o", o), ("h", h), ("l", l), ("c", c)):
                if not num_eq(b.get(k), arr[i]):
                    bad = "bar %d: %s=%r expected %r (exact double)" % (i, k, b.get(k), arr[i])
                    break
            if bad:
                break
            if not (is_int(b.get("v")) and b["v"] == v[i]):
                bad = "bar %d: v=%r expected %d" % (i, b.get("v"), v[i])
                break
        check(name + " values exact", bad is None, bad or "%d bars, %d bytes" % (n, len(data)))
        if n == 1:
            ct = r.getheader("Content-Type", "")
            if "application/json" not in ct:
                report("WARN", "marketdata content-type", repr(ct))
    for q in ("symbol=AAPL", "symbol=AAPL&n=0", "symbol=AAPL&n=10001", "symbol=AAPL&n=abc",
              "symbol=AAPL&n=-1", "symbol=AAPL&n=1.5", "symbol=AAPL&n=", "symbol=AAPL&n=99999999999999999999"):
        st, r, data, js = cn.req("GET", "/marketdata?" + q)
        check("marketdata invalid [%s] -> 400" % q, st == 400, "status=%d body=%s" % (st, short(data, 80)))
    st, r, data, js = cn.req("GET", "/marketdata?n=10")
    if st != 400:
        report("WARN", "marketdata missing symbol", "status=%d (spec ambiguous: '%s'; 400 recommended)"
               % (st, "missing or invalid -> 400"))


def expect_400(cn, name, path, body=None, raw=None):
    st, r, data, js = cn.req("POST", path, body=body, raw=raw)
    ok = check(name + " -> 400", st == 400, "status=%d body=%s" % (st, short(data, 120)))
    if ok and not (isinstance(js, dict) and isinstance(js.get("error"), str)):
        report("FAIL", name + " error body", 'expected {"error":"..."}, got %s' % short(data, 120))
    return st


def t_strategies(cn):
    ids = []
    valid = [
        {"name": "ema-5-30", "fast": 5, "slow": 30, "threshold": 0.0},
        {"name": "x", "fast": 2, "slow": 3, "threshold": 0},
        {"name": "n" * 64, "fast": 500, "slow": 1000, "threshold": 0.1},
        {"name": "unicodé ✓", "fast": 12, "slow": 80, "threshold": 0.001},
        {"name": "ema-20-200", "fast": 20, "slow": 200, "threshold": 0.0005, "extra": "ignored?"},
    ]
    for i, b in enumerate(valid):
        st, r, data, js = cn.req("POST", "/strategies", body=b)
        name = "strategies valid #%d" % i
        if i == 4 and st == 400:
            report("WARN", name + " (unknown extra field)", "rejected with 400; spec silent, accepting is recommended")
            continue
        ok = check(name + " -> 201", st == 201, "status=%d body=%s" % (st, short(data, 120)))
        if ok:
            good = (isinstance(js, dict) and is_int(js.get("id")) and js.get("name") == b["name"]
                    and js.get("status") == "accepted")
            check(name + " body", good, short(data, 160))
            if good:
                ids.append(js["id"])
    check("strategies ids strictly increasing", len(ids) >= 2 and all(a < b for a, b in zip(ids, ids[1:])), str(ids))
    base = {"name": "s", "fast": 5, "slow": 30, "threshold": 0.001}

    def mod(**kw):
        d = dict(base)
        for k, val in kw.items():
            if val is DEL:
                d.pop(k, None)
            else:
                d[k] = val
        return d
    cases = [
        ("missing name", mod(name=DEL)), ("missing fast", mod(fast=DEL)), ("missing slow", mod(slow=DEL)),
        ("missing threshold", mod(threshold=DEL)),
        ('fast "5"', mod(fast="5")), ("fast 5.5", mod(fast=5.5)), ("fast true", mod(fast=True)),
        ("fast null", mod(fast=None)), ("fast 1", mod(fast=1)), ("fast 501", mod(fast=501, slow=600)),
        ("slow == fast", mod(slow=5)), ("slow < fast", mod(fast=30, slow=5)), ("slow 1001", mod(slow=1001)),
        ('slow "30"', mod(slow="30")),
        ("threshold -0.001", mod(threshold=-0.001)), ("threshold 0.1000001", mod(threshold=0.1000001)),
        ("threshold 1", mod(threshold=1)), ('threshold "0.01"', mod(threshold="0.01")),
        ("name empty", mod(name="")), ("name 65 chars", mod(name="n" * 65)), ("name 123", mod(name=123)),
        ("name null", mod(name=None)),
    ]
    for label, b in cases:
        expect_400(cn, "strategies invalid [%s]" % label, "/strategies", body=b)
    for label, raw in (("malformed JSON", b'{"name":"s","fast":5,'), ("empty body", b""),
                       ("array body", b"[1,2]"), ("not json", b"hello"),
                       ("trailing garbage", b'{"name":"s","fast":5,"slow":30,"threshold":0.001} x')):
        expect_400(cn, "strategies invalid [%s]" % label, "/strategies", raw=raw)
    # ids keep increasing after rejected requests
    st, r, data, js = cn.req("POST", "/strategies", body=base)
    if check("strategies valid after invalid -> 201", st == 201, "status=%d" % st) and ids:
        check("strategies id increasing after invalid", is_int(js.get("id")) and js["id"] > ids[-1],
              "%s after %s" % (js.get("id"), ids[-1]))


class _Del:
    pass


DEL = _Del()


def t_backtest(cn):
    params = [(5, 30, 0.0, 10000), (12, 80, 0.001, 5000), (26, 300, 0.002, 10000), (2, 3, 0.0, 10000),
              (8, 50, 0.0005, 100), (20, 200, 0.0, 150), (2, 1000, 0.1, 10000), (16, 120, 0.0, 7777),
              (3, 500, 0.05, 10000), (10, 11, 0.0001, 2500), (5, 30, 0, 10000)]
    total_trades = 0
    for f, s, th, bars in params:
        ref = ref_kernel.backtest_endpoint(f, s, th, bars)
        st, r, data, js = cn.req("POST", "/backtest", body={"fast": f, "slow": s, "threshold": th, "bars": bars})
        name = "backtest fast=%d slow=%d th=%r bars=%d" % (f, s, th, bars)
        if not check(name + " -> 200", st == 200, "status=%d body=%s" % (st, short(data, 120))):
            continue
        if not isinstance(js, dict):
            check(name + " json", False, short(data))
            continue
        diffs = []
        for k in ("trades", "wins", "losses"):
            if not (is_int(js.get(k)) and js[k] == ref[k]):
                diffs.append("%s=%r want %r" % (k, js.get(k), ref[k]))
        for k in ("final_equity", "max_dd"):
            if not num_eq(js.get(k), ref[k]):
                diffs.append("%s=%r want %r" % (k, js.get(k), ref[k]))
        total_trades += ref["trades"]
        check(name + " exact", not diffs, "; ".join(diffs) if diffs else "trades=%d final_equity=%r max_dd=%r"
              % (ref["trades"], ref["final_equity"], ref["max_dd"]))
    if total_trades == 0:
        report("FAIL", "backtest reference sanity", "no trades in any case (test bug)")
    base = {"fast": 5, "slow": 30, "threshold": 0.0, "bars": 1000}

    def mod(**kw):
        d = dict(base)
        for k, val in kw.items():
            if val is DEL:
                d.pop(k, None)
            else:
                d[k] = val
        return d
    for label, b in (("bars 99", mod(bars=99)), ("bars 10001", mod(bars=10001)), ("missing bars", mod(bars=DEL)),
                     ('bars "1000"', mod(bars="1000")), ("bars 1000.5", mod(bars=1000.5)),
                     ("slow <= fast", mod(slow=5)), ("fast 1", mod(fast=1)), ("slow 1001", mod(slow=1001)),
                     ("threshold 0.2", mod(threshold=0.2)), ("missing fast", mod(fast=DEL)),
                     ('threshold "0"', mod(threshold="0"))):
        expect_400(cn, "backtest invalid [%s]" % label, "/backtest", body=b)
    expect_400(cn, "backtest invalid [malformed JSON]", "/backtest", raw=b'{"fast":5,"slow":30,')


def t_orders(cn, host, port):
    tag = "%x%x" % (os.getpid(), time.time_ns() & 0xFFFFFFFFFF)
    sym = "CT" + tag
    sym2 = "CU" + tag
    ids = []
    buy_fill, _ = ref_kernel.order_fill("buy", 1)
    sell_fill, _ = ref_kernel.order_fill("sell", 1)

    def order(label, body, exp_status, exp_pos, exp_fill_side=None, qty=None):
        st, r, data, js = cn.req("POST", "/orders", body=body)
        name = "orders %s" % label
        if not check(name + " -> 200", st == 200, "status=%d body=%s" % (st, short(data, 160))):
            return
        if not isinstance(js, dict):
            check(name + " json", False, short(data))
            return
        diffs = []
        if not is_int(js.get("order_id")):
            diffs.append("order_id=%r" % js.get("order_id"))
        else:
            ids.append(js["order_id"])
        if js.get("status") != exp_status:
            diffs.append("status=%r want %r" % (js.get("status"), exp_status))
        if exp_status == "filled":
            fill, fee = ref_kernel.order_fill(exp_fill_side, qty)
            if not num_eq(js.get("fill_price"), fill):
                diffs.append("fill_price=%r want %r" % (js.get("fill_price"), fill))
            if not num_eq(js.get("fee"), fee):
                diffs.append("fee=%r want %r" % (js.get("fee"), fee))
        else:
            for k in ("fill_price", "fee"):
                if k not in js or js[k] is not None:
                    diffs.append("%s=%r want null" % (k, js.get(k, "<missing>")))
        if not (is_int(js.get("position")) and js["position"] == exp_pos):
            diffs.append("position=%r want %r" % (js.get("position"), exp_pos))
        check(name, not diffs, "; ".join(diffs) if diffs else short(data, 160))

    order("market buy 100", {"symbol": sym, "side": "buy", "qty": 100, "type": "market"}, "filled", 100, "buy", 100)
    order("market buy 250", {"symbol": sym, "side": "buy", "qty": 250, "type": "market"}, "filled", 350, "buy", 250)
    order("market sell 30", {"symbol": sym, "side": "sell", "qty": 30, "type": "market"}, "filled", 320, "sell", 30)
    order("limit buy below fill -> resting",
          {"symbol": sym, "side": "buy", "qty": 10, "type": "limit", "limit_price": buy_fill - 1.0}, "resting", 320)
    order("limit buy == fill -> filled",
          {"symbol": sym, "side": "buy", "qty": 10, "type": "limit", "limit_price": buy_fill}, "filled", 330, "buy", 10)
    order("limit buy above fill -> filled",
          {"symbol": sym, "side": "buy", "qty": 7, "type": "limit", "limit_price": buy_fill + 5}, "filled", 337, "buy", 7)
    order("limit sell above fill -> resting",
          {"symbol": sym, "side": "sell", "qty": 5, "type": "limit", "limit_price": sell_fill + 1.0}, "resting", 337)
    order("limit sell == fill -> filled",
          {"symbol": sym, "side": "sell", "qty": 5, "type": "limit", "limit_price": sell_fill}, "filled", 332, "sell", 5)
    order("limit sell below fill (int price 1) -> filled",
          {"symbol": sym, "side": "sell", "qty": 2, "type": "limit", "limit_price": 1}, "filled", 330, "sell", 2)
    order("market sell on fresh symbol -> negative position",
          {"symbol": sym2, "side": "sell", "qty": 1000000, "type": "market"}, "filled", -1000000, "sell", 1000000)
    order("max qty buy", {"symbol": sym2, "side": "buy", "qty": 1000000, "type": "market"}, "filled", 0, "buy", 1000000)

    base = {"symbol": sym, "side": "buy", "qty": 10, "type": "market"}

    def mod(**kw):
        d = dict(base)
        for k, val in kw.items():
            if val is DEL:
                d.pop(k, None)
            else:
                d[k] = val
        return d
    for label, b in (("missing symbol", mod(symbol=DEL)), ("symbol 5", mod(symbol=5)),
                     ('side "hold"', mod(side="hold")), ("missing side", mod(side=DEL)),
                     ("qty 0", mod(qty=0)), ("qty 1000001", mod(qty=1000001)), ('qty "10"', mod(qty="10")),
                     ("qty 1.5", mod(qty=1.5)), ("qty -5", mod(qty=-5)), ("missing qty", mod(qty=DEL)),
                     ('type "stop"', mod(type="stop")), ("missing type", mod(type=DEL)),
                     ("limit without limit_price", mod(type="limit")),
                     ('limit_price "abc"', mod(type="limit", limit_price="abc")),
                     ("limit_price null", mod(type="limit", limit_price=None))):
        expect_400(cn, "orders invalid [%s]" % label, "/orders", body=b)
    expect_400(cn, "orders invalid [malformed JSON]", "/orders", raw=b'{"symbol":')
    order("position unchanged after invalid orders",
          {"symbol": sym, "side": "buy", "qty": 1, "type": "market"}, "filled", 331, "buy", 1)
    check("orders order_id strictly increasing", len(ids) >= 2 and all(a < b for a, b in zip(ids, ids[1:])),
          "%d ids" % len(ids))

    # Concurrency: 8 threads x 25 buys of qty 1 on a fresh symbol, separate keep-alive connections.
    sym3 = "CV" + tag
    nthreads, per = 8, 25
    got_ids, errors = [], []
    lock = threading.Lock()

    def worker():
        c = Conn(host, port)
        try:
            for _ in range(per):
                st, r, data, js = c.req("POST", "/orders",
                                        body={"symbol": sym3, "side": "buy", "qty": 1, "type": "market"})
                with lock:
                    if st == 200 and isinstance(js, dict):
                        got_ids.append(js.get("order_id"))
                    else:
                        errors.append(st)
        except Exception as e:  # noqa: BLE001
            with lock:
                errors.append(repr(e))
    ths = [threading.Thread(target=worker) for _ in range(nthreads)]
    for t in ths:
        t.start()
    for t in ths:
        t.join()
    check("orders concurrent: all 200", not errors, str(errors[:5]))
    check("orders concurrent: unique order_ids", len(set(got_ids)) == len(got_ids) == nthreads * per,
          "%d unique of %d" % (len(set(got_ids)), len(got_ids)))
    order("orders concurrent: final position", {"symbol": sym3, "side": "buy", "qty": 1, "type": "market"},
          "filled", nthreads * per + 1, "buy", 1)


def t_notfound(cn):
    for m, p in (("GET", "/nope"), ("POST", "/nope"), ("GET", "/health/extra"), ("GET", "/"),
                 ("DELETE", "/strategies/1")):
        st, r, data, js = cn.req(m, p, raw=b"{}" if m == "POST" else None)
        check("unknown %s %s -> 404" % (m, p), st == 404, "status=%d" % st)
    for m, p in (("GET", "/orders"), ("GET", "/backtest"), ("POST", "/health")):
        st, r, data, js = cn.req(m, p, raw=b"{}" if m == "POST" else None)
        if st == 404:
            report("PASS", "wrong method %s %s -> 404" % (m, p))
        elif st == 405:
            report("WARN", "wrong method %s %s" % (m, p), "405 (spec says anything else -> 404)")
        else:
            report("FAIL", "wrong method %s %s" % (m, p), "status=%d" % st)


def main():
    global QUIET
    args = sys.argv[1:]
    host = "127.0.0.1"
    if "--host" in args:
        i = args.index("--host")
        host = args[i + 1]
        del args[i:i + 2]
    if "--quiet" in args:
        QUIET = True
        args.remove("--quiet")
    if len(args) != 1:
        print(__doc__)
        return 2
    port = int(args[0])
    t0 = time.time()
    ref_kernel.dataset()
    cn = Conn(host, port)
    try:
        cn._open()
    except OSError as e:
        print("FAIL connect %s:%d: %s" % (host, port, e))
        return 2
    cn.connects = 0
    t_health(cn)
    t_marketdata(cn)
    t_strategies(cn)
    t_backtest(cn)
    t_orders(cn, host, port)
    t_notfound(cn)
    check("keep-alive (no server close after 2xx)", not cn.closed_after_2xx, str(cn.closed_after_2xx[:5]))
    if cn.closed_after_other:
        report("WARN", "connection closed after non-2xx", "%d times, e.g. %s"
               % (len(cn.closed_after_other), cn.closed_after_other[0]))
    print("%s: %d passed, %d failed, %d warnings (%.1fs, %d reconnects)"
          % ("PASS" if FAILS == 0 else "FAIL", PASSES, FAILS, WARNS, time.time() - t0, cn.connects))
    return 0 if FAILS == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
