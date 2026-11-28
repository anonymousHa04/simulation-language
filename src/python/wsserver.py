"""V3 WebSocket server `wsserver` (SPEC.md section 5.2): the `websockets` library (asyncio + uvloop).

usage: wsserver.py [--port 8206] [--threads T] [--interval-ms 10]

Single process, single event loop. --threads is accepted and ignored: a broadcast hub needs every
client in one place, and splitting clients across processes would need a cross-process fan-out
(e.g. Redis/NATS), which is a different architecture. See NOTES.md.

* ws://127.0.0.1:P/ws: text frames, permessage-deflate disabled.
* GET /stats on the same port (websockets' process_request hook) returns
  {"clients", "published", "sent", "dropped"}.
* Every client has an asyncio.Queue(maxsize=1024). The publisher uses put_nowait, and when that
  queue is full the message is dropped for that client only. One sender task per client awaits
  ws.send(), so a slow socket only stalls its own sender.
"""
import asyncio
import resource
import sys
import time
import json
from http import HTTPStatus

from websockets.asyncio.server import serve
from websockets.datastructures import Headers
from websockets.http11 import Response

import backtest_core as bt

B = 10_000
QMAX = 1024

clients = set()  # of asyncio.Queue
stats = {"published": 0, "sent": 0, "dropped": 0}


def _http(status, body):
    data = json.dumps(body).encode()
    return Response(status.value, status.phrase,
                    Headers([("Content-Type", "application/json"), ("Content-Length", str(len(data)))]), data)


def process_request(connection, request):
    path = request.path.split("?", 1)[0]
    if path == "/stats":
        return _http(HTTPStatus.OK, {"clients": len(clients), "published": stats["published"],
                                     "sent": stats["sent"], "dropped": stats["dropped"]})
    if path != "/ws":
        return _http(HTTPStatus.NOT_FOUND, {"error": "not found"})
    return None  # proceed with the WebSocket handshake


async def _sender(ws, q):
    send = ws.send
    while True:
        msg = await q.get()
        await send(msg)
        stats["sent"] += 1


async def handler(ws):
    q = asyncio.Queue(maxsize=QMAX)
    clients.add(q)
    sender = asyncio.create_task(_sender(ws, q))
    try:
        # Incoming messages are read and ignored. Reading also lets close frames be processed.
        async for _ in ws:
            pass
    except Exception:
        pass
    finally:
        clients.discard(q)
        sender.cancel()


async def publisher(interval_ms):
    close = bt.gen_dataset("default", B)[3]
    loop = asyncio.get_running_loop()
    iv = interval_ms / 1000.0
    nxt = loop.time() + iv
    seq = 0
    while True:
        delay = nxt - loop.time()
        if delay > 0:
            await asyncio.sleep(delay)
        nxt += iv
        seq += 1
        ts = time.time_ns() // 1000
        msg = json.dumps({"seq": seq, "ts": ts, "sym": "AAPL", "px": close[seq % B], "qty": 100 + seq % 900},
                         separators=(",", ":"))
        stats["published"] += 1
        dropped = 0
        for q in clients:
            try:
                q.put_nowait(msg)
            except asyncio.QueueFull:
                dropped += 1
        if dropped:
            stats["dropped"] += dropped


async def amain(port, interval_ms):
    async with serve(handler, "127.0.0.1", port, process_request=process_request, compression=None,
                     max_queue=16, ping_interval=None, backlog=16384):
        asyncio.create_task(publisher(interval_ms))
        sys.stdout.write("READY %d\n" % port)
        sys.stdout.flush()
        await asyncio.Future()


def main():
    port, interval = 8206, 10
    a = sys.argv[1:]
    i = 0
    while i < len(a):
        if a[i] == "--port": port = int(a[i + 1])
        elif a[i] == "--threads": pass  # ignored (single event loop, see module docstring)
        elif a[i] == "--interval-ms": interval = int(a[i + 1])
        else: raise SystemExit("unknown arg " + a[i])
        i += 2
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    want = 65536 if hard == resource.RLIM_INFINITY else min(65536, hard)
    if soft < want:
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (want, hard))
        except (ValueError, OSError):
            pass
    try:
        import uvloop
        uvloop.run(amain(port, interval))
    except ImportError:
        asyncio.run(amain(port, interval))


if __name__ == "__main__":
    main()
