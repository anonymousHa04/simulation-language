"""V3 HTTP API `httpserver` (SPEC.md section 5.1): FastAPI + uvicorn (uvloop, httptools), orjson, Pydantic v2.

usage: httpserver.py [--port 8106] [--threads T] [--pool N]

--pool N (V4, SPEC 6.3): POST /jobs runs its tasks on a persistent ProcessPoolExecutor(N) (spawn)
created and warmed at startup. Only with --threads 1 (daemonic server processes cannot have
children). N = 0 (default): /jobs runs its tasks inline, sequentially, in the event loop.

--threads T: T uvicorn server processes sharing ONE listening socket (what `uvicorn --workers T`
does). The launcher is a small custom supervisor instead of uvicorn's built-in one for two reasons:
each worker needs its index (for interleaved ids), and the parent must know when every worker is
serving before it prints READY. T == 1 serves in the main process.
State (strategies, order ids, positions) is PER PROCESS; ids are id = k*T + idx (k = 1, 2, ...),
so they are unique server-wide and increasing per process. See NOTES.md.
"""
import asyncio
import os
import sys
import signal
import socket
import time
from typing import Annotated, Literal, Optional

import orjson
from fastapi import FastAPI, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import Response
from pydantic import BaseModel, ConfigDict, Field, ValidationError, model_validator
from starlette.exceptions import HTTPException as StarletteHTTPException

import backtest_core as bt
import jobs

BARS = 10_000
DEFAULT_PORT = 8106

# ------------------------------------------------------------------ per-process state
_o, _h, _l, _c, _v = bt.gen_dataset("default", BARS)
MARK = _c[BARS - 1]
STRIDE = int(os.environ.get("TLB_HTTP_STRIDE", "1"))
IDX = int(os.environ.get("TLB_HTTP_IDX", "0"))
_strategies = {}
_positions = {}
_strat_seq = 0
_order_seq = 0
_pool = None  # V4 /jobs process pool (main process only, --pool N)


def _json(status, obj):
    return Response(orjson.dumps(obj), status_code=status, media_type="application/json")


# ------------------------------------------------------------------ models (strict: no coercion)
StrictInt = Annotated[int, Field(strict=True)]
Number = Annotated[float, Field(strict=True, allow_inf_nan=False)]  # strict float accepts JSON ints


class _Params(BaseModel):
    model_config = ConfigDict(strict=True, extra="ignore")
    fast: Annotated[int, Field(strict=True, ge=2, le=500)]
    slow: Annotated[int, Field(strict=True, le=1000)]
    threshold: Annotated[float, Field(strict=True, ge=0.0, le=0.1, allow_inf_nan=False)]

    @model_validator(mode="after")
    def _slow_gt_fast(self):
        if not self.fast < self.slow:
            raise ValueError("slow must be > fast")
        return self


class StrategyIn(_Params):
    name: Annotated[str, Field(strict=True, min_length=1, max_length=64)]


class BacktestIn(_Params):
    bars: Annotated[int, Field(strict=True, ge=100, le=BARS)]


class OrderIn(BaseModel):
    model_config = ConfigDict(strict=True, extra="ignore")
    symbol: Annotated[str, Field(strict=True, min_length=1)]
    side: Literal["buy", "sell"]
    qty: Annotated[int, Field(strict=True, ge=1, le=1_000_000)]
    type: Literal["market", "limit"]
    limit_price: Optional[Annotated[float, Field(strict=True, allow_inf_nan=False)]] = None

    @model_validator(mode="after")
    def _limit(self):
        if self.type == "limit" and self.limit_price is None:
            raise ValueError("limit_price is required for limit orders")
        if self.type == "market" and self.limit_price is not None:
            raise ValueError("limit_price is only allowed for limit orders")
        return self


def _errmsg(exc):
    errs = exc.errors(include_url=False)
    return "; ".join("%s: %s" % (".".join(str(x) for x in e.get("loc", ())) or "body", e.get("msg", ""))
                     for e in errs[:3]) or "invalid request"


async def _parse(request, model):
    """Body -> validated model via pydantic-core's own JSON parser (strict; ignores Content-Type,
    so clients that do not send `application/json` still work). Returns (model, None) or (None, 400)."""
    try:
        return model.model_validate_json(await request.body()), None
    except ValidationError as e:
        return None, _json(400, {"error": _errmsg(e)})


# ------------------------------------------------------------------ app
app = FastAPI(openapi_url=None, docs_url=None, redoc_url=None)


@app.exception_handler(RequestValidationError)
async def _bad_request(_req, exc):
    return _json(400, {"error": "invalid request"})


@app.exception_handler(StarletteHTTPException)
async def _http_exc(_req, exc):
    # 404 for unknown paths AND for wrong methods on known paths (SPEC: "anything else -> 404")
    if exc.status_code in (404, 405):
        return _json(404, {"error": "not found"})
    return _json(exc.status_code, {"error": str(exc.detail)})


@app.get("/health")
async def health():
    return _json(200, {"status": "ok"})


@app.get("/marketdata")
async def marketdata(request: Request):
    q = request.query_params
    symbol = q.get("symbol")
    n_raw = q.get("n")
    if not symbol:
        return _json(400, {"error": "symbol is required"})
    if n_raw is None or not n_raw.isascii() or not n_raw.isdigit():
        return _json(400, {"error": "n must be an integer"})
    n = int(n_raw)
    if n < 1 or n > BARS:
        return _json(400, {"error": "n must be in 1..10000"})
    # rows built per request from the columnar dataset (not cached); orjson emits shortest round-trip floats
    bars = [{"i": i, "o": o, "h": h, "l": l, "c": c, "v": v}
            for i, o, h, l, c, v in zip(range(n), _o, _h, _l, _c, _v)]
    return _json(200, {"symbol": symbol, "count": n, "bars": bars})


@app.post("/strategies")
async def post_strategy(request: Request):
    body, err = await _parse(request, StrategyIn)
    if err is not None:
        return err
    global _strat_seq
    # async handler on a single event loop with no await between read and write: atomic per process
    _strat_seq += 1
    sid = _strat_seq * STRIDE + IDX
    _strategies[sid] = body
    return _json(201, {"id": sid, "name": body.name, "status": "accepted"})


@app.post("/backtest")
async def post_backtest(request: Request):
    body, err = await _parse(request, BacktestIn)
    if err is not None:
        return err
    # CPU-bound pure-Python kernel run inline: it blocks this worker's event loop for its duration
    # (the realistic behaviour being measured). See NOTES.md for the run_in_executor alternative.
    n = body.bars
    trades, wins, losses, eq, dd = bt.run_params(body.fast, body.slow, body.threshold,
                                                 _h[:n], _l[:n], _c[:n], _v[:n])
    return _json(200, {"trades": trades, "wins": wins, "losses": losses, "final_equity": eq, "max_dd": dd})


@app.post("/orders")
async def post_order(request: Request):
    body, err = await _parse(request, OrderIn)
    if err is not None:
        return err
    global _order_seq
    fill = MARK * (1.0 + bt.SLIP) if body.side == "buy" else MARK * (1.0 - bt.SLIP)
    _order_seq += 1
    oid = _order_seq * STRIDE + IDX
    resting = False
    if body.type == "limit":
        lp = body.limit_price
        resting = lp < fill if body.side == "buy" else lp > fill
    pos = _positions.get(body.symbol, 0)
    if resting:
        return _json(200, {"order_id": oid, "status": "resting", "fill_price": None, "fee": None, "position": pos})
    fee = float(body.qty) * fill * bt.FEE
    pos = pos + body.qty if body.side == "buy" else pos - body.qty
    _positions[body.symbol] = pos  # single event loop, no await in between: the per-process "lock"
    return _json(200, {"order_id": oid, "status": "filled", "fill_price": fill, "fee": fee, "position": pos})


@app.post("/jobs")
async def post_jobs(request: Request):
    t0 = time.perf_counter_ns()
    spec, err = jobs.parse_job(await request.body())
    if err is not None:
        return _json(400, {"error": err})
    name, B = spec["dataset"], spec["bars"]
    # ship_data=true: the bars travel (pickled) with every task, as data by value
    data = jobs.dataset(name, B) if spec["ship_data"] else None
    tasks = jobs.split(spec["strategies"], spec["chunk"])
    if _pool is None:
        outs = [jobs.run_task(name, B, a, n, data) for a, n in tasks]  # blocks the loop (no pool)
    else:
        loop = asyncio.get_running_loop()
        outs = await asyncio.gather(*(loop.run_in_executor(_pool, jobs.run_task, name, B, a, n, data)
                                      for a, n in tasks))
    results = [r for res, _ in outs for r in res]
    return _json(200, jobs.reply(results, len(tasks), time.perf_counter_ns() - t0, sum(ns for _, ns in outs)))


def _warm(_i):
    time.sleep(0.05)  # holds the task so each of the N warm-up tasks gets its own process


# ------------------------------------------------------------------ launcher
def _config(**kw):
    import uvicorn
    return uvicorn.Config(app, loop="uvloop", http="httptools", ws="none", lifespan="off",
                          access_log=False, log_level="warning", server_header=False,
                          date_header=False, backlog=4096, **kw)


def _serve(sock, ready=None):
    import uvicorn

    class Server(uvicorn.Server):
        async def startup(self, sockets=None):
            await super().startup(sockets=sockets)
            if ready is not None:
                ready()

    Server(_config()).run(sockets=[sock])


def _child(sock, idx, q):
    # Spawned child: TLB_HTTP_IDX/STRIDE were in the environment it inherited, so the module-level
    # IDX/STRIDE (evaluated when spawn re-imports this file as __mp_main__) are already right.
    _serve(sock, ready=lambda: q.put(idx))


def main():
    port, threads, pool = DEFAULT_PORT, os.cpu_count() or 1, 0
    a = sys.argv[1:]
    i = 0
    while i < len(a):
        if a[i] == "--port": port = int(a[i + 1]); i += 2
        elif a[i] == "--threads": threads = max(1, int(a[i + 1])); i += 2
        elif a[i] == "--pool": pool = max(0, int(a[i + 1])); i += 2
        else: raise SystemExit("unknown arg " + a[i])

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", port))
    sock.listen(4096)
    sock.set_inheritable(True)

    def ready_msg():
        sys.stdout.write("READY %d\n" % port); sys.stdout.flush()

    if pool and threads != 1:
        raise SystemExit("--pool needs --threads 1")
    if threads == 1:
        if pool:
            import multiprocessing as mp
            from concurrent.futures import ProcessPoolExecutor
            global _pool
            _pool = ProcessPoolExecutor(pool, mp_context=mp.get_context("spawn"))
            list(_pool.map(_warm, range(pool)))
            # uvicorn re-raises the captured signal after its graceful shutdown; with a Python-level
            # handler that becomes SystemExit, so the finally below still stops the pool workers
            signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
            signal.signal(signal.SIGINT, lambda *_: sys.exit(0))
        try:
            _serve(sock, ready=ready_msg)
        finally:
            if _pool is not None:
                _pool.shutdown(cancel_futures=True)
        return

    import multiprocessing as mp
    ctx = mp.get_context("spawn")
    q = ctx.Queue()
    procs = []
    os.environ["TLB_HTTP_STRIDE"] = str(threads)
    for k in range(threads):
        os.environ["TLB_HTTP_IDX"] = str(k)
        p = ctx.Process(target=_child, args=(sock, k, q), daemon=True)
        p.start()
        procs.append(p)

    def stop(*_):
        for p in procs:
            if p.is_alive():
                p.terminate()
        for p in procs:
            p.join(2)
        os._exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    for _ in range(threads):
        q.get()
    ready_msg()
    for p in procs:
        p.join()
    stop()


if __name__ == "__main__":
    main()
