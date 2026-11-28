"""Generate the V3 JSON corpus and its golden checksums (SPEC §5.3, expected/json/SCHEMA.md)."""
import os, sys, json
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "src", "python"))
from common import XorShift32
OUT = os.path.join(ROOT, "expected", "json")
r = XorShift32(777)
SYMS = ["AAPL","MSFT","NVDA","AMZN","GOOG","META","TSLA","JPM","XOM","UNH"]

def px():   # 4-decimal price text -> parsed float
    return float("%.4f" % (10.0 + (r.next() % 5000000) / 10000.0))

def tick(seq):
    return {"seq": seq, "ts": 1700000000000000 + seq * 137, "sym": SYMS[r.next() % 10], "px": px(),
            "qty": 1 + r.next() % 5000, "side": "buy" if r.next() % 2 else "sell", "venue": "XNAS"}

def dumps(o): return json.dumps(o, separators=(",", ":"))

small = tick(1)
medium = {"sym": "AAPL", "ts": 1700000000000000, "seq": 42,
          "bids": [{"px": px(), "qty": 1 + r.next() % 10000, "orders": 1 + r.next() % 50} for _ in range(50)],
          "asks": [{"px": px(), "qty": 1 + r.next() % 10000, "orders": 1 + r.next() % 50} for _ in range(50)]}
large = {"symbol": "AAPL", "interval": "1m",
         "bars": [{"t": 1700000000000000 + i * 60000000, "o": px(), "h": px(), "l": px(), "c": px(), "v": 1000 + r.next() % 1000000} for i in range(10000)]}
def position(k):
    return {"sym": SYMS[k % 10], "qty": (r.next() % 20001) - 10000, "avg_px": px(),
            "lots": [{"px": px(), "qty": 1 + r.next() % 1000, "ts": 1700000000000000 + r.next() % 1000000000} for _ in range(4)],
            "greeks": {"delta": float("%.6f" % ((r.next() % 2000001) / 1000000.0 - 1.0)), "gamma": float("%.6f" % ((r.next() % 100000) / 1000000.0)),
                       "vega": float("%.4f" % ((r.next() % 1000000) / 10000.0)), "theta": float("%.4f" % (-(r.next() % 100000) / 10000.0))},
            "tags": ["core", "us-equity", "lot-fifo"]}
nested = {"portfolio_id": "PF-0001", "as_of": 1700000000000000,
          "accounts": [{"id": "ACC-%03d" % a, "currency": "USD", "positions": [position(a * 25 + p) for p in range(25)],
                        "limits": {"max_notional": float("%.2f" % (1e6 + (r.next() % 10000000))), "max_pos": 10000 + r.next() % 90000}} for a in range(20)],
          "meta": {"source": "risk-engine", "version": 3, "flags": {"intraday": True, "stale": False}}}

docs = {"small": small, "medium": medium, "large": large, "nested": nested}
for k, v in docs.items():
    with open(os.path.join(OUT, k + ".json"), "w") as f: f.write(dumps(v))

def ck_small(d): return "%d:%d:%.6f:%s:%s" % (d["seq"], d["qty"], d["px"], d["sym"], d["side"])
def ck_medium(d):
    s = 0.0; o = 0
    for lv in d["bids"] + d["asks"]:
        s = s + lv["px"] * float(lv["qty"]); o += lv["orders"]
    return "%.6f:%d" % (s, o)
def ck_large(d):
    s = 0.0; v = 0
    for b in d["bars"]:
        s = s + b["c"]; v += b["v"]
    return "%.6f:%d" % (s, v)
def ck_nested(d):
    s = 0.0; n = 0; dl = 0.0
    for a in d["accounts"]:
        for p in a["positions"]:
            n += 1; dl = dl + p["greeks"]["delta"]
            for lot in p["lots"]:
                s = s + lot["px"] * float(lot["qty"])
    return "%.6f:%d:%.6f" % (s, n, dl)
cks = {"small": ck_small(small), "medium": ck_medium(medium), "large": ck_large(large), "nested": ck_nested(nested)}

# stream: 200,000 lines; every 1000th line (seq % 1000 == 0) is INVALID (qty is a string) -> must be rejected
count = rej = sq = 0; num = 0.0
with open(os.path.join(OUT, "stream.ndjson"), "w") as f:
    for seq in range(1, 200001):
        t = tick(seq)
        if seq % 1000 == 0:
            t["qty"] = str(t["qty"]); rej += 1
        else:
            count += 1; sq += t["qty"]; num = num + t["px"] * float(t["qty"])
        f.write(dumps(t) + "\n")
cks["stream"] = {"lines": 200000, "count": count, "rejected": rej, "sum_qty": sq, "vwap": "%.6f" % (num / float(sq))}
with open(os.path.join(OUT, "checksums.json"), "w") as f: json.dump(cks, f, indent=1)
for k in docs: print(k, os.path.getsize(os.path.join(OUT, k + ".json")), cks[k])
print("stream", os.path.getsize(os.path.join(OUT, "stream.ndjson")), cks["stream"])
