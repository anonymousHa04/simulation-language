"""V4 control plane `controlplane` (SPEC 6.2): asyncio (uvloop) + aiohttp.

usage: controlplane.py [--port 8306] --workers grpc://h:p,http://h:p,nats://h:p,uds:///path.sock
                       [--inflight K] [--task-timeout-ms 30000] [--worker-threads T]

POST /jobs splits the job into tasks of `chunk` strategies and dispatches them to the SimWorkers with
at most K tasks outstanding (default: the sum of worker threads). A worker entry may carry its thread
count as a query (grpc://127.0.0.1:50051?threads=4), else it gets --worker-threads (default 4).
A nats:// entry is the whole `workers` queue group. A failed task (transport error, worker error or
timeout) is retried up to 3 times, preferring a worker it has not failed on. Same scheduler as the
TypeScript control plane.
Protobuf requests are built as header bytes + the dataset's bar arrays encoded once per (dataset, bars)
(concatenated protobuf messages merge), so shipped data is not re-encoded per task.
"""
import asyncio
import struct
import sys
import time
from collections import deque
from urllib.parse import urlsplit, parse_qs

import aiohttp
import grpc
import nats
import orjson
import uvloop
from aiohttp import web

import jobs
from benchpb import bench_pb2 as pb

MAX_RETRIES = 3
DOWN_S = 0.5  # after a failure a worker is avoided for this long (if others are up)


class Shipped:
    """The bars of one (dataset, bars), encoded lazily once per wire format."""

    def __init__(self, name, bars):
        self.h, self.l, self.c, self.v = jobs.dataset(name, bars)
        self._pb = self._js = None

    def pb(self):
        if self._pb is None:
            self._pb = pb.JobRequest(high=self.h, low=self.l, close=self.c, volume=self.v).SerializeToString()
        return self._pb

    def json(self):
        if self._js is None:  # NaN (dataset "missing") -> null, which the workers accept
            self._js = orjson.dumps({"high": self.h, "low": self.l, "close": self.c, "volume": self.v})[1:-1]
        return self._js


def _tuples(results):
    return [(r.s, r.trades, r.wins, r.losses, r.final_equity, r.max_dd) for r in results]


class Worker:
    def __init__(self, spec, threads):
        self.spec, self.threads, self.inflight, self.down_until = spec, threads, 0, 0.0

    def pb_request(self, hdr, ship):
        b = pb.JobRequest(**hdr).SerializeToString()
        return b + ship.pb() if ship is not None else b


class GrpcWorker(Worker):
    def __init__(self, spec, threads, addr):
        super().__init__(spec, threads)
        ch = grpc.aio.insecure_channel(addr, options=[("grpc.max_send_message_length", -1),
                                                      ("grpc.max_receive_message_length", -1)])
        self.call = ch.unary_unary("/bench.SimWorker/Run", response_deserializer=pb.JobResponse.FromString)

    async def run(self, hdr, ship, timeout):
        r = await self.call(self.pb_request(hdr, ship), timeout=timeout)
        return _tuples(r.results), r.compute_ns


class HttpWorker(Worker):
    def __init__(self, spec, threads, base):
        super().__init__(spec, threads)
        self.url, self.session = base + "/run", None

    async def run(self, hdr, ship, timeout):
        if self.session is None:
            self.session = aiohttp.ClientSession(connector=aiohttp.TCPConnector(limit=0))
        body = orjson.dumps(hdr)
        if ship is not None:
            body = body[:-1] + b"," + ship.json() + b"}"
        async with self.session.post(self.url, data=body, headers={"Content-Type": "application/json"},
                                     timeout=aiohttp.ClientTimeout(total=timeout)) as resp:
            raw = await resp.read()
            if resp.status != 200:
                raise RuntimeError("worker http %d: %s" % (resp.status, raw[:200]))
        o = orjson.loads(raw)
        res = [(r["s"], r["trades"], r["wins"], r["losses"], float(r["final_equity"]), float(r["max_dd"]))
               for r in o["results"]]
        return res, int(o.get("compute_ns", 0))


class NatsWorker(Worker):
    def __init__(self, spec, threads, url):
        super().__init__(spec, threads)
        self.url, self.nc = url, None

    async def run(self, hdr, ship, timeout):
        if self.nc is None:
            self.nc = await nats.connect(self.url, max_reconnect_attempts=-1)
        m = await self.nc.request("sim.run", self.pb_request(hdr, ship), timeout=timeout)
        if m.headers and "Sim-Error" in m.headers:
            raise RuntimeError("worker: " + m.headers["Sim-Error"])
        r = pb.JobResponse.FromString(m.data)
        return _tuples(r.results), r.compute_ns


class UdsWorker(Worker):
    """One connection, requests pipelined; the worker answers in request order (SPEC 6.1 framing)."""

    def __init__(self, spec, threads, path):
        super().__init__(spec, threads)
        self.path, self.conn, self.lock = path, None, asyncio.Lock()

    async def _connect(self):
        rd, wr = await asyncio.open_unix_connection(self.path, limit=1 << 20)
        conn = {"wr": wr, "pending": deque()}
        conn["reader"] = asyncio.create_task(self._read(rd, conn))
        return conn

    async def _read(self, rd, conn):
        err = ConnectionError("uds connection closed")
        try:
            while True:
                n, typ = struct.unpack(">IB", await rd.readexactly(5))
                body = await rd.readexactly(n - 1)
                fut = conn["pending"].popleft()
                if not fut.done():
                    if typ == 1:
                        fut.set_result(body)
                    else:
                        fut.set_exception(RuntimeError("worker: " + body.decode(errors="replace")))
        except Exception as e:  # EOF or reset: fail every outstanding request on this connection
            err = e
        finally:
            self._drop(conn, err)

    def _drop(self, conn, err):
        if self.conn is conn:
            self.conn = None
        conn["wr"].close()
        while conn["pending"]:
            f = conn["pending"].popleft()
            if not f.done():
                f.set_exception(ConnectionError(str(err) or "uds error"))

    async def run(self, hdr, ship, timeout):
        body = self.pb_request(hdr, ship)
        fut = asyncio.get_running_loop().create_future()
        async with self.lock:
            if self.conn is None:
                self.conn = await self._connect()
            conn = self.conn
            conn["pending"].append(fut)
            conn["wr"].write(struct.pack(">IB", len(body) + 1, 1))
            conn["wr"].write(body)
        try:
            data = await asyncio.wait_for(fut, timeout)
        except TimeoutError:
            self._drop(conn, TimeoutError("uds timeout"))  # replies are ordered: the stream is unusable now
            raise
        r = pb.JobResponse.FromString(data)
        return _tuples(r.results), r.compute_ns


def make_worker(spec, def_threads):
    u = urlsplit(spec)
    threads = int(parse_qs(u.query).get("threads", [def_threads])[0])
    if u.scheme == "grpc":
        return GrpcWorker(spec, threads, u.netloc)
    if u.scheme == "http":
        return HttpWorker(spec, threads, "http://" + u.netloc)
    if u.scheme == "nats":
        return NatsWorker(spec, threads, "nats://" + u.netloc)
    if u.scheme == "uds":
        return UdsWorker(spec, threads, u.path)
    raise SystemExit("unknown worker scheme: " + spec)


def pick(workers, exclude, rr):
    now = time.monotonic()
    for p in range(3):  # pass 0: healthy and not failed by this task; 1: not failed by it; 2: any
        best, score = None, None
        for k in range(len(workers)):
            w = workers[(rr + k) % len(workers)]
            if (p < 2 and w in exclude) or (p < 1 and w.down_until > now):
                continue
            sc = w.inflight / w.threads
            if best is None or sc < score:
                best, score = w, sc
        if best is not None:
            return best


_ship = {}
_job_id = 0


async def run_job(spec, workers, cap, timeout):
    global _job_id
    t0 = time.perf_counter_ns()
    _job_id += 1
    name, B, S = spec["dataset"], spec["bars"], spec["strategies"]
    ship = None
    if spec["ship_data"]:
        ship = _ship.get((name, B))
        if ship is None:
            ship = _ship[(name, B)] = Shipped(name, B)
    ranges = jobs.split(S, spec["chunk"])
    queue = deque([start, count, 0, set()] for start, count in ranges)
    results, compute, retries, rr = [None] * S, 0, 0, 0
    running = {}
    try:
        while queue or running:
            while queue and len(running) < cap:
                t = queue.popleft()
                w = pick(workers, t[3], rr)
                rr += 1
                t[2] += 1
                w.inflight += 1
                hdr = {"job_id": _job_id, "strategy_start": t[0], "strategy_count": t[1], "bars": B,
                       "dataset": name, "ship_data": spec["ship_data"]}
                running[asyncio.ensure_future(asyncio.wait_for(w.run(hdr, ship, timeout), timeout))] = (t, w)
            done, _ = await asyncio.wait(running, return_when=asyncio.FIRST_COMPLETED)
            for f in done:
                t, w = running.pop(f)
                w.inflight -= 1
                try:
                    res, ns = f.result()
                except Exception as e:
                    w.down_until = time.monotonic() + DOWN_S
                    if t[2] > MAX_RETRIES:
                        raise RuntimeError("task %d+%d failed after %d attempts: %r" % (t[0], t[1], t[2], e))
                    retries += 1
                    t[3].add(w)
                    if len(t[3]) >= len(workers):
                        t[3].clear()
                    queue.appendleft(t)
                    continue
                if len(res) != t[1] or any(not t[0] <= r[0] < t[0] + t[1] for r in res):
                    raise RuntimeError("bad results for task %d+%d" % (t[0], t[1]))
                for r in res:
                    results[r[0]] = r
                compute += ns
    finally:
        for f in running:
            f.cancel()
        for _t, w in running.values():
            w.inflight -= 1
    if any(r is None for r in results):
        raise RuntimeError("incomplete results")
    return jobs.reply(results, len(ranges), time.perf_counter_ns() - t0, compute, retries)


def main():
    port, workers, cap, timeout_ms, def_threads = 8306, [], None, 30000, 4
    a = sys.argv[1:]
    for i in range(0, len(a), 2):
        if i + 1 >= len(a):
            raise SystemExit("missing value for " + a[i])
        k, v = a[i], a[i + 1]
        if k == "--port": port = int(v)
        elif k == "--workers": workers = [s.strip() for s in v.split(",") if s.strip()]
        elif k == "--inflight": cap = int(v)
        elif k == "--task-timeout-ms": timeout_ms = int(v)
        elif k == "--worker-threads": def_threads = int(v)
        else: raise SystemExit("unknown argument " + k)
    if not workers:
        raise SystemExit("--workers is required")

    async def serve():
        ws = [make_worker(s, def_threads) for s in workers]
        k = cap if cap else sum(w.threads for w in ws)

        async def post_jobs(request):
            spec, err = jobs.parse_job(await request.read())
            if err is not None:
                return web.json_response({"error": err}, status=400, dumps=lambda o: orjson.dumps(o).decode())
            try:
                out = await run_job(spec, ws, k, timeout_ms / 1000)
            except Exception as e:
                return web.json_response({"error": str(e)}, status=502, dumps=lambda o: orjson.dumps(o).decode())
            return web.Response(body=orjson.dumps(out), content_type="application/json")

        async def health(_request):
            return web.Response(body=b'{"status":"ok"}', content_type="application/json")

        app = web.Application(client_max_size=1 << 20)
        app.router.add_post("/jobs", post_jobs)
        app.router.add_get("/health", health)
        runner = web.AppRunner(app, access_log=None)
        await runner.setup()
        await web.TCPSite(runner, "127.0.0.1", port, backlog=4096).start()
        print("READY %d" % port, flush=True)
        await asyncio.Event().wait()

    try:
        uvloop.run(serve())
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
