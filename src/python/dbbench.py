"""V3 database/queue benchmark `dbbench` (SPEC.md section 5.4).

PostgreSQL: psycopg 3 (sync, binary wheel / libpq). pg_concurrent uses psycopg_pool.ConnectionPool(16)
with 16 OS threads (libpq releases the GIL while waiting on the socket).
Redis: redis-py (sync, RESP over one TCP connection; pipeline(transaction=False) for batching).
NATS: nats-py (asyncio; that is the only API it has).

usage: dbbench.py [--pg CONNINFO] [--redis URL] [--nats URL] [--tag T] [--only pg,redis,nats]
  --tag T: namespaces the table (ticks_T), redis keys (T:...) and the NATS subjects (...T), so concurrent
           test runs don't collide. With no tag the SPEC names are used.
"""
import asyncio
import getpass
import json
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import backtest_core as bt

ns = time.perf_counter_ns
CLOSE = bt.gen_dataset("default", 10_000)[3]
SYMS = ["SYM%d" % i for i in range(50)]


def row(r):
    return (SYMS[r % 50], 1700000000000000 + r * 1000, CLOSE[r % 10000], 100 + r % 900)


def pct_us(sorted_lat, p):
    if not sorted_lat:
        return None
    k = int(round(p / 100.0 * (len(sorted_lat) - 1)))
    return sorted_lat[k] / 1000.0


def phase(ops, total_ns, lat=None, **extra):
    d = {"ops": ops, "ns_total": total_ns, "ops_per_s": ops / (total_ns / 1e9) if total_ns else 0.0}
    if lat is None:
        d.update(p50_us=None, p95_us=None, p99_us=None)
    else:
        lat.sort()
        d.update(p50_us=pct_us(lat, 50), p95_us=pct_us(lat, 95), p99_us=pct_us(lat, 99))
    d.update(extra)
    return d


def point_id(k):
    return 1 + (k * 7919) % 200000


# ------------------------------------------------------------------ PostgreSQL
def postgres(conninfo, table, phases):
    import psycopg
    from psycopg_pool import ConnectionPool

    conn = psycopg.connect(conninfo, autocommit=True)
    conn.execute(f"DROP TABLE IF EXISTS {table}")
    conn.execute(f"DROP TABLE IF EXISTS {table}_copy")
    conn.execute(f"CREATE TABLE {table} (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, "
                 f"px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)")
    conn.execute(f"CREATE INDEX {table}_sym_ts ON {table} (sym, ts)")
    ins = f"INSERT INTO {table} (sym, ts, px, qty) VALUES (%s, %s, %s, %s)"
    point = f"SELECT id, sym, ts, px, qty FROM {table} WHERE id = %s"
    rng = f"SELECT id, sym, ts, px, qty FROM {table} WHERE sym = %s AND ts >= %s ORDER BY ts LIMIT 100"

    # 1. single inserts (server-side prepared statement, autocommit)
    cur = conn.cursor()
    lat = []
    t0 = ns()
    for r in range(10_000):
        a = ns()
        cur.execute(ins, row(r), prepare=True)
        lat.append(ns() - a)
    phases["pg_single_insert"] = phase(10_000, ns() - t0, lat)

    # 2. batch inserts: one multi-row parameterized INSERT of 1,000 rows per batch
    BATCH = 1000
    batch_sql = f"INSERT INTO {table} (sym, ts, px, qty) VALUES " + ",".join(["(%s, %s, %s, %s)"] * BATCH)
    blat = []
    t0 = ns()
    for start in range(10_000, 210_000, BATCH):
        params = [x for r in range(start, start + BATCH) for x in row(r)]
        a = ns()
        cur.execute(batch_sql, params, prepare=True)
        blat.append(ns() - a)
    total = ns() - t0
    blat.sort()
    phases["pg_batch_insert"] = phase(200_000, total, None, batches=len(blat),
                                      batch_p50_us=pct_us(blat, 50), batch_p99_us=pct_us(blat, 99))

    count, sum_qty = conn.execute(f"SELECT count(*), sum(qty) FROM {table}").fetchone()
    expected = sum(100 + r % 900 for r in range(210_000))
    verify = {"count": count, "sum_qty": int(sum_qty), "ok": count == 210_000 and int(sum_qty) == expected,
              "expected_sum_qty": expected}

    # extra: COPY (binary protocol not needed; text COPY via write_row) into a side table
    conn.execute(f"CREATE TABLE {table}_copy (LIKE {table} INCLUDING DEFAULTS)")
    t0 = ns()
    with cur.copy(f"COPY {table}_copy (sym, ts, px, qty) FROM STDIN") as cp:
        for r in range(10_000, 210_000):
            cp.write_row(row(r))
    phases["pg_copy"] = phase(200_000, ns() - t0)
    conn.execute(f"DROP TABLE {table}_copy")

    # 3. point reads
    lat = []; found = 0
    t0 = ns()
    for k in range(10_000):
        a = ns()
        if cur.execute(point, (point_id(k),), prepare=True).fetchone() is not None:
            found += 1
        lat.append(ns() - a)
    phases["pg_point_read"] = phase(10_000, ns() - t0, lat, found=found)

    # 4. range reads
    lat = []; rows = 0
    t0 = ns()
    for k in range(2_000):
        a = ns()
        rows += len(cur.execute(rng, (SYMS[k % 50], 1700000000000000 + (k * 104729 % 200000) * 1000),
                                prepare=True).fetchall())
        lat.append(ns() - a)
    phases["pg_range_read"] = phase(2_000, ns() - t0, lat, rows=rows)
    conn.close()

    # 5. concurrent: 16 threads, pool of 16 connections, 2,000 ops each; a connection is checked
    #    out per op (idiomatic pool usage)
    pool = ConnectionPool(conninfo, min_size=16, max_size=16, kwargs={"autocommit": True}, open=True)
    pool.wait()

    def client(c):
        out = []
        for k in range(2_000):
            a = ns()
            with pool.connection() as cn:
                if k % 2 == 0:
                    cn.execute(point, (point_id(c * 2000 + k),), prepare=True).fetchone()
                else:
                    cn.execute(ins, row(300_000 + c * 2000 + k), prepare=True)
            out.append(ns() - a)
        return out

    t0 = ns()
    with ThreadPoolExecutor(16) as ex:
        lats = list(ex.map(client, range(16)))
    total = ns() - t0
    pool.close()
    phases["pg_concurrent"] = phase(32_000, total, [x for l in lats for x in l], clients=16)
    return verify


# ------------------------------------------------------------------ Redis
def redis_phases(url, prefix, phases):
    import redis
    r = redis.Redis.from_url(url)
    value = b"v" * 100
    lat = []
    t0 = ns()
    for i in range(50_000):
        a = ns(); r.set(f"{prefix}k:{i}", value); lat.append(ns() - a)
    hits = 0
    for i in range(50_000):
        a = ns()
        if r.get(f"{prefix}k:{i}") is not None:
            hits += 1
        lat.append(ns() - a)
    phases["redis_set_get"] = phase(100_000, ns() - t0, lat, get_hits=hits)

    blat = []
    t0 = ns()
    for start in range(0, 200_000, 100):
        a = ns()
        p = r.pipeline(transaction=False)
        for i in range(start, start + 100):
            p.set(f"{prefix}p:{i}", value)
        p.execute()
        blat.append(ns() - a)
    total = ns() - t0
    blat.sort()
    phases["redis_pipeline"] = phase(200_000, total, None, batches=len(blat),
                                     batch_p50_us=pct_us(blat, 50), batch_p99_us=pct_us(blat, 99))
    r.close()


# ------------------------------------------------------------------ NATS
async def nats_phases(url, suffix, phases):
    import nats
    N = 500_000
    subject = "ticks" + suffix
    sub_nc = await nats.connect(url)
    received = 0
    done = asyncio.get_running_loop().create_future()

    async def on_msg(_msg):
        nonlocal received
        received += 1
        if received == N and not done.done():
            done.set_result(None)

    # never drop as a "slow consumer"
    await sub_nc.subscribe(subject, cb=on_msg, pending_msgs_limit=N + 1, pending_bytes_limit=1 << 30)
    await sub_nc.flush()
    pub_nc = await nats.connect(url, pending_size=64 * 1024 * 1024)
    payload = b"x" * 128
    t0 = ns()
    for _ in range(N):
        await pub_nc.publish(subject, payload)
    await pub_nc.flush()
    try:
        await asyncio.wait_for(done, 120)
    except asyncio.TimeoutError:
        pass
    phases["nats_pubsub"] = phase(N, ns() - t0, None, received=received)
    await sub_nc.close()

    rsubj = "rr" + suffix
    resp_nc = await nats.connect(url)

    async def responder(msg):
        await msg.respond(msg.data)

    await resp_nc.subscribe(rsubj, cb=responder)
    await resp_nc.flush()
    lat = []
    body = b"x" * 128
    t0 = ns()
    for _ in range(10_000):
        a = ns()
        await pub_nc.request(rsubj, body, timeout=5)
        lat.append(ns() - a)
    phases["nats_request_reply"] = phase(10_000, ns() - t0, lat)
    await resp_nc.close()
    await pub_nc.close()


def main():
    a = sys.argv[1:]

    def opt(k, d):
        return a[a.index(k) + 1] if k in a else d

    pg = opt("--pg", f"host=127.0.0.1 port=5432 dbname=bench user={getpass.getuser()}")
    redis_url = opt("--redis", "redis://127.0.0.1:6379/0")
    nats_url = opt("--nats", "nats://127.0.0.1:4222")
    tag = opt("--tag", "")
    only = opt("--only", "pg,redis,nats")
    table = "ticks_" + tag if tag else "ticks"
    phases = {}
    verify = None
    if "pg" in only:
        verify = postgres(pg, table, phases)
    if "redis" in only:
        redis_phases(redis_url, tag + ":" if tag else "", phases)
    if "nats" in only:
        try:
            import uvloop
            uvloop.run(nats_phases(nats_url, "." + tag if tag else "", phases))
        except ImportError:
            asyncio.run(nats_phases(nats_url, "." + tag if tag else "", phases))
    print(json.dumps({"lang": "python", "phases": phases, "verify": verify}))


if __name__ == "__main__":
    main()
