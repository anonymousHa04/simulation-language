"""V3 JSON benchmark `jsonbench` (SPEC.md section 5.3, expected/json/SCHEMA.md).

usage: jsonbench.py [--test] [--impl stdlib|orjson|msgspec]

  stdlib  (lang "python"):         json.loads -> explicit validation into slotted dataclasses;
                                   dataclasses -> dicts (explicit to_obj) -> json.dumps
  orjson  (lang "python-orjson"):  orjson.loads -> the same validation/dataclasses;
                                   orjson.dumps(dataclass) (orjson serializes dataclasses natively)
  msgspec (lang "python-msgspec"): msgspec.json.Decoder(type=Struct) decodes AND validates in one
                                   C pass; msgspec.json.Encoder encodes the Structs
"""
import gc
import json
import os
import sys
import time
from dataclasses import dataclass
from typing import List, Literal

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORPUS = os.path.join(ROOT, "expected", "json")
DOCS = ["small", "medium", "large", "nested"]


# ------------------------------------------------------------------ explicit validation helpers
class Invalid(Exception):
    pass


def _obj(d, what):
    if type(d) is not dict:
        raise Invalid(what + ": expected object")
    return d


def _int(d, k):
    try:
        v = d[k]
    except KeyError:
        raise Invalid("missing " + k) from None
    if type(v) is not int:  # rejects bool (a subclass of int), floats, strings
        raise Invalid(k + ": expected int")
    return v


def _num(d, k):
    try:
        v = d[k]
    except KeyError:
        raise Invalid("missing " + k) from None
    t = type(v)
    if t is float:
        return v
    if t is int:
        return float(v)
    raise Invalid(k + ": expected number")


def _str(d, k):
    try:
        v = d[k]
    except KeyError:
        raise Invalid("missing " + k) from None
    if type(v) is not str:
        raise Invalid(k + ": expected string")
    return v


def _bool(d, k):
    try:
        v = d[k]
    except KeyError:
        raise Invalid("missing " + k) from None
    if type(v) is not bool:
        raise Invalid(k + ": expected bool")
    return v


def _list(d, k):
    try:
        v = d[k]
    except KeyError:
        raise Invalid("missing " + k) from None
    if type(v) is not list:
        raise Invalid(k + ": expected array")
    return v


# ------------------------------------------------------------------ dataclass model
@dataclass(slots=True)
class Tick:
    seq: int; ts: int; sym: str; px: float; qty: int; side: str; venue: str

    @staticmethod
    def parse(d):
        _obj(d, "Tick")
        side = _str(d, "side")
        if side != "buy" and side != "sell":
            raise Invalid("side: expected buy|sell")
        return Tick(_int(d, "seq"), _int(d, "ts"), _str(d, "sym"), _num(d, "px"), _int(d, "qty"),
                    side, _str(d, "venue"))

    def to_obj(self):
        return {"seq": self.seq, "ts": self.ts, "sym": self.sym, "px": self.px, "qty": self.qty,
                "side": self.side, "venue": self.venue}

    def checksum(self):
        return "%d:%d:%.6f:%s:%s" % (self.seq, self.qty, self.px, self.sym, self.side)


@dataclass(slots=True)
class Level:
    px: float; qty: int; orders: int

    def to_obj(self):
        return {"px": self.px, "qty": self.qty, "orders": self.orders}


def _level(d):
    _obj(d, "Level")
    return Level(_num(d, "px"), _int(d, "qty"), _int(d, "orders"))


@dataclass(slots=True)
class BookSnapshot:
    sym: str; ts: int; seq: int; bids: List[Level]; asks: List[Level]

    @staticmethod
    def parse(d):
        _obj(d, "BookSnapshot")
        return BookSnapshot(_str(d, "sym"), _int(d, "ts"), _int(d, "seq"),
                            [_level(x) for x in _list(d, "bids")], [_level(x) for x in _list(d, "asks")])

    def to_obj(self):
        return {"sym": self.sym, "ts": self.ts, "seq": self.seq,
                "bids": [x.to_obj() for x in self.bids], "asks": [x.to_obj() for x in self.asks]}

    def checksum(self):
        s = 0.0; o = 0
        for lv in self.bids:
            s = s + lv.px * float(lv.qty); o += lv.orders
        for lv in self.asks:
            s = s + lv.px * float(lv.qty); o += lv.orders
        return "%.6f:%d" % (s, o)


@dataclass(slots=True)
class Bar:
    t: int; o: float; h: float; l: float; c: float; v: int

    def to_obj(self):
        return {"t": self.t, "o": self.o, "h": self.h, "l": self.l, "c": self.c, "v": self.v}


def _bar(d):
    _obj(d, "Bar")
    return Bar(_int(d, "t"), _num(d, "o"), _num(d, "h"), _num(d, "l"), _num(d, "c"), _int(d, "v"))


@dataclass(slots=True)
class BarSeries:
    symbol: str; interval: str; bars: List[Bar]

    @staticmethod
    def parse(d):
        _obj(d, "BarSeries")
        return BarSeries(_str(d, "symbol"), _str(d, "interval"), [_bar(x) for x in _list(d, "bars")])

    def to_obj(self):
        return {"symbol": self.symbol, "interval": self.interval, "bars": [b.to_obj() for b in self.bars]}

    def checksum(self):
        s = 0.0; v = 0
        for b in self.bars:
            s = s + b.c; v += b.v
        return "%.6f:%d" % (s, v)


@dataclass(slots=True)
class Lot:
    px: float; qty: int; ts: int

    def to_obj(self):
        return {"px": self.px, "qty": self.qty, "ts": self.ts}


@dataclass(slots=True)
class Greeks:
    delta: float; gamma: float; vega: float; theta: float

    def to_obj(self):
        return {"delta": self.delta, "gamma": self.gamma, "vega": self.vega, "theta": self.theta}


@dataclass(slots=True)
class Position:
    sym: str; qty: int; avg_px: float; lots: List[Lot]; greeks: Greeks; tags: List[str]

    def to_obj(self):
        return {"sym": self.sym, "qty": self.qty, "avg_px": self.avg_px, "lots": [x.to_obj() for x in self.lots],
                "greeks": self.greeks.to_obj(), "tags": list(self.tags)}


@dataclass(slots=True)
class Limits:
    max_notional: float; max_pos: int

    def to_obj(self):
        return {"max_notional": self.max_notional, "max_pos": self.max_pos}


@dataclass(slots=True)
class Account:
    id: str; currency: str; positions: List[Position]; limits: Limits

    def to_obj(self):
        return {"id": self.id, "currency": self.currency, "positions": [p.to_obj() for p in self.positions],
                "limits": self.limits.to_obj()}


@dataclass(slots=True)
class Flags:
    intraday: bool; stale: bool

    def to_obj(self):
        return {"intraday": self.intraday, "stale": self.stale}


@dataclass(slots=True)
class Meta:
    source: str; version: int; flags: Flags

    def to_obj(self):
        return {"source": self.source, "version": self.version, "flags": self.flags.to_obj()}


def _lot(d):
    _obj(d, "Lot")
    return Lot(_num(d, "px"), _int(d, "qty"), _int(d, "ts"))


def _position(d):
    _obj(d, "Position")
    g = _obj(d.get("greeks"), "greeks")
    tags = _list(d, "tags")
    for t in tags:
        if type(t) is not str:
            raise Invalid("tags: expected string")
    return Position(_str(d, "sym"), _int(d, "qty"), _num(d, "avg_px"), [_lot(x) for x in _list(d, "lots")],
                    Greeks(_num(g, "delta"), _num(g, "gamma"), _num(g, "vega"), _num(g, "theta")), tags)


def _account(d):
    _obj(d, "Account")
    lim = _obj(d.get("limits"), "limits")
    return Account(_str(d, "id"), _str(d, "currency"), [_position(x) for x in _list(d, "positions")],
                   Limits(_num(lim, "max_notional"), _int(lim, "max_pos")))


@dataclass(slots=True)
class Portfolio:
    portfolio_id: str; as_of: int; accounts: List[Account]; meta: Meta

    @staticmethod
    def parse(d):
        _obj(d, "Portfolio")
        m = _obj(d.get("meta"), "meta")
        f = _obj(m.get("flags"), "flags")
        return Portfolio(_str(d, "portfolio_id"), _int(d, "as_of"), [_account(x) for x in _list(d, "accounts")],
                         Meta(_str(m, "source"), _int(m, "version"), Flags(_bool(f, "intraday"), _bool(f, "stale"))))

    def to_obj(self):
        return {"portfolio_id": self.portfolio_id, "as_of": self.as_of,
                "accounts": [a.to_obj() for a in self.accounts], "meta": self.meta.to_obj()}

    def checksum(self):
        s = 0.0; n = 0; dl = 0.0
        for a in self.accounts:
            for p in a.positions:
                n += 1; dl = dl + p.greeks.delta
                for lot in p.lots:
                    s = s + lot.px * float(lot.qty)
        return "%.6f:%d:%.6f" % (s, n, dl)


TYPES = {"small": Tick, "medium": BookSnapshot, "large": BarSeries, "nested": Portfolio}


def ck_generic(name, x):
    """Checksums over attribute access; works for both the dataclasses and the msgspec Structs."""
    return TYPES[name].checksum(x)


# ------------------------------------------------------------------ implementations
def impl_stdlib():
    loads = json.loads
    dumps = json.dumps

    def parser(name):
        P = TYPES[name].parse
        return lambda text: P(loads(text))

    def serializer(name):
        return lambda x: dumps(x.to_obj(), separators=(",", ":"))

    return parser, serializer, (lambda line: Tick.parse(loads(line))), (Invalid, ValueError)


def impl_orjson():
    import orjson
    loads = orjson.loads

    def parser(name):
        P = TYPES[name].parse
        return lambda text: P(loads(text))

    def serializer(name):
        return orjson.dumps  # dataclasses (slots too) are serialized natively, nested included

    return parser, serializer, (lambda line: Tick.parse(loads(line))), (Invalid, orjson.JSONDecodeError)


def impl_msgspec():
    import msgspec

    class MTick(msgspec.Struct):
        seq: int; ts: int; sym: str; px: float; qty: int; side: Literal["buy", "sell"]; venue: str

    class MLevel(msgspec.Struct):
        px: float; qty: int; orders: int

    class MBook(msgspec.Struct):
        sym: str; ts: int; seq: int; bids: List[MLevel]; asks: List[MLevel]

    class MBar(msgspec.Struct):
        t: int; o: float; h: float; l: float; c: float; v: int

    class MSeries(msgspec.Struct):
        symbol: str; interval: str; bars: List[MBar]

    class MLot(msgspec.Struct):
        px: float; qty: int; ts: int

    class MGreeks(msgspec.Struct):
        delta: float; gamma: float; vega: float; theta: float

    class MPosition(msgspec.Struct):
        sym: str; qty: int; avg_px: float; lots: List[MLot]; greeks: MGreeks; tags: List[str]

    class MLimits(msgspec.Struct):
        max_notional: float; max_pos: int

    class MAccount(msgspec.Struct):
        id: str; currency: str; positions: List[MPosition]; limits: MLimits

    class MFlags(msgspec.Struct):
        intraday: bool; stale: bool

    class MMeta(msgspec.Struct):
        source: str; version: int; flags: MFlags

    class MPortfolio(msgspec.Struct):
        portfolio_id: str; as_of: int; accounts: List[MAccount]; meta: MMeta

    MT = {"small": MTick, "medium": MBook, "large": MSeries, "nested": MPortfolio}
    enc = msgspec.json.Encoder()

    def parser(name):
        return msgspec.json.Decoder(MT[name]).decode

    def serializer(name):
        return enc.encode

    tick_dec = msgspec.json.Decoder(MTick).decode
    return parser, serializer, tick_dec, (msgspec.ValidationError, msgspec.DecodeError)


IMPLS = {"stdlib": ("python", impl_stdlib), "orjson": ("python-orjson", impl_orjson),
         "msgspec": ("python-msgspec", impl_msgspec)}


# ------------------------------------------------------------------ timing
def bench(fn, arg, test):
    if test:
        t0 = time.perf_counter_ns()
        for _ in range(3):
            r = fn(arg)
        return (time.perf_counter_ns() - t0) / 3, r
    n = 0
    r = None
    t0 = time.perf_counter_ns()
    deadline = t0 + 1_000_000_000
    batch = 1
    while True:
        for _ in range(batch):
            r = fn(arg)
        n += batch
        now = time.perf_counter_ns()
        if now >= deadline or n >= 200_000:
            return (now - t0) / n, r
        batch = min(batch * 2, 200_000 - n, 1024)


_gc_pause = [0, 0]  # total ns, start


def _gc_cb(phase, info):
    if phase == "start":
        _gc_pause[1] = time.perf_counter_ns()
    else:
        _gc_pause[0] += time.perf_counter_ns() - _gc_pause[1]


def main():
    args = sys.argv[1:]
    test = "--test" in args
    impl = args[args.index("--impl") + 1] if "--impl" in args else "stdlib"
    lang, make = IMPLS[impl]
    parser, serializer, tick_line, errors = make()

    gc.callbacks.append(_gc_cb)
    gc0 = sum(s["collections"] for s in gc.get_stats())
    docs = {}
    for name in DOCS:
        with open(os.path.join(CORPUS, name + ".json"), "rb") as f:
            raw = f.read()
        text = raw.decode() if impl == "stdlib" else raw
        parse = parser(name)
        ser = serializer(name)
        p_ns, obj = bench(parse, text, test)
        s_ns, out = bench(ser, obj, test)
        # round-trip sanity: re-parse our own output and compare the checksum
        ck = ck_generic(name, obj)
        if ck_generic(name, parse(out)) != ck:
            raise SystemExit("round-trip checksum mismatch for " + name)
        nb = len(raw)
        docs[name] = {"bytes": nb, "parse_ns_op": round(p_ns), "ser_ns_op": round(s_ns),
                      "parse_mb_s": nb / p_ns * 1e3, "ser_mb_s": len(out) / s_ns * 1e3, "checksum": ck}

    with open(os.path.join(CORPUS, "stream.ndjson"), "rb") as f:
        raw = f.read()
    data = raw.decode() if impl == "stdlib" else raw
    t0 = time.perf_counter_ns()
    lines = data.splitlines()
    count = rejected = sum_qty = 0
    num = 0.0
    for line in lines:
        if not line:
            continue
        try:
            t = tick_line(line)
        except errors:
            rejected += 1
            continue
        count += 1
        sum_qty += t.qty
        num = num + t.px * float(t.qty)
    ns = time.perf_counter_ns() - t0
    nl = count + rejected
    stream = {"lines": nl, "ns_total": ns, "msgs_per_s": nl / ns * 1e9, "count": count, "rejected": rejected,
              "sum_qty": sum_qty, "vwap": "%.6f" % (num / float(sum_qty))}
    gc1 = sum(s["collections"] for s in gc.get_stats())
    print(json.dumps({"lang": lang, "docs": docs, "stream": stream, "alloc_count": None, "alloc_bytes": None,
                      "gc_count": gc1 - gc0, "gc_pause_ns": _gc_pause[0]}))


if __name__ == "__main__":
    main()
