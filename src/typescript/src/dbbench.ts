// V3 database and queue benchmark `dbbench` (SPEC.md section 5.4).
// PostgreSQL via `pg` (node-postgres), Redis via `ioredis`, NATS via `nats` (nats.js v2).
//
// Extra options (not in the spec; for isolated correctness runs while other benchmarks share the services):
//   --ns <suffix>   appends "_<suffix>" to the table name, the redis key prefixes and the NATS subjects
//   --quick         divides every op count by 10 (verify still checks the scaled expectations)
import os from "node:os";
import pg from "pg";
import { Redis } from "ioredis";
import { connect, type NatsConnection, type Msg } from "nats";
import { allocDataset, genDataset } from "./backtest_core.js";

const { Client, Pool } = pg;

interface Opts { ns: string; quick: boolean }
function parseOpts(argv: string[]): Opts {
  const o: Opts = { ns: "", quick: false };
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--ns" && argv[i + 1] !== undefined) { o.ns = "_" + argv[i + 1].replace(/[^A-Za-z0-9_]/g, ""); i++; }
    else if (argv[i] === "--quick") o.quick = true;
    else { process.stderr.write("unknown argument " + argv[i] + "\n"); process.exit(1); }
  }
  return o;
}

interface Phase {
  ops: number; ns_total: number; ops_per_s: number;
  p50_us: number | null; p95_us: number | null; p99_us: number | null;
}

/** Nearest-rank percentile over per-op latencies in ns, reported in microseconds (3 decimals). */
function phase(ops: number, nsTotal: bigint, lat: Float64Array | null): Phase {
  const ns = Number(nsTotal);
  let p50: number | null = null, p95: number | null = null, p99: number | null = null;
  if (lat !== null && lat.length > 0) {
    const s = Float64Array.from(lat).sort();
    const pct = (p: number): number => {
      const idx = Math.min(s.length - 1, Math.max(0, Math.ceil(p * s.length) - 1));
      return Math.round(s[idx] / 1e3 * 1000) / 1000; // ns -> us, 3 decimals
    };
    p50 = pct(0.5); p95 = pct(0.95); p99 = pct(0.99);
  }
  return { ops, ns_total: ns, ops_per_s: Math.round(ops / (ns / 1e9) * 10) / 10, p50_us: p50, p95_us: p95, p99_us: p99 };
}

const now = (): bigint => process.hrtime.bigint();
const TS0 = 1700000000000000000n;

async function main(): Promise<void> {
  const opts = parseOpts(process.argv.slice(2));
  const div = opts.quick ? 10 : 1;
  const N_SINGLE = 10_000 / div;
  const N_BATCH_ROWS = 200_000 / div;
  const BATCH = 1000;
  const N_POINT = 10_000 / div;
  const N_RANGE = 2_000 / div;
  const CONC = 16;
  const CONC_OPS = 2_000 / div;
  const N_REDIS = 50_000 / div;
  const N_PIPE = 200_000 / div;
  const PIPE_BATCH = 100;
  const N_PUB = 500_000 / div;
  const N_RR = 10_000 / div;
  const TOTAL_ROWS = N_SINGLE + N_BATCH_ROWS; // 210,000 at full size
  const POINT_MOD = 200_000 / div;

  const table = "ticks" + opts.ns;
  const ds = allocDataset(10_000, false);
  genDataset("default", 10_000, ds);
  const close = ds.close;
  // Row r: sym, ts (BIGINT > 2^53, so it is passed and returned as decimal text), px, qty.
  const row = (r: number): [string, string, number, number] =>
    ["SYM" + (r % 50), (TS0 + BigInt(r) * 1000n).toString(), close[r % 10000], 100 + (r % 900)];

  const phases: Record<string, Phase> = {};
  const pgConf = { host: "127.0.0.1", port: 5432, database: "bench", user: os.userInfo().username };

  // ---------------- PostgreSQL ----------------
  const db = new Client(pgConf);
  await db.connect();
  await db.query(`DROP TABLE IF EXISTS ${table}`);
  await db.query(`CREATE TABLE ${table} (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)`);
  await db.query(`CREATE INDEX ${table}_sym_ts ON ${table} (sym, ts)`);
  const insSql = `INSERT INTO ${table} (sym, ts, px, qty) VALUES ($1, $2, $3, $4)`;

  // 1. pg_single_insert: prepared statement (named => parsed once per connection), autocommit
  {
    const lat = new Float64Array(N_SINGLE);
    const t0 = now();
    for (let r = 0; r < N_SINGLE; r++) {
      const a = now();
      await db.query({ name: "ins1", text: insSql, values: row(r) });
      lat[r] = Number(now() - a);
    }
    phases.pg_single_insert = phase(N_SINGLE, now() - t0, lat);
  }

  // 2. pg_batch_insert: one multi-row parameterized INSERT per 1000 rows
  {
    const ph: string[] = [];
    for (let k = 0; k < BATCH; k++) ph.push(`($${4 * k + 1}, $${4 * k + 2}, $${4 * k + 3}, $${4 * k + 4})`);
    const batchSql = `INSERT INTO ${table} (sym, ts, px, qty) VALUES ${ph.join(", ")}`;
    const values: (string | number)[] = new Array<string | number>(4 * BATCH);
    const t0 = now();
    for (let start = N_SINGLE; start < TOTAL_ROWS; start += BATCH) {
      for (let k = 0; k < BATCH; k++) {
        const [sym, ts, px, qty] = row(start + k);
        values[4 * k] = sym; values[4 * k + 1] = ts; values[4 * k + 2] = px; values[4 * k + 3] = qty;
      }
      await db.query({ name: "insb", text: batchSql, values });
    }
    phases.pg_batch_insert = phase(N_BATCH_ROWS, now() - t0, null);
  }

  // verification after phase 2 (count and sum come back as strings: bigint/numeric)
  const vr = await db.query<{ n: string; s: string }>(`SELECT count(*) AS n, sum(qty) AS s FROM ${table}`);
  const verify = { count: Number(vr.rows[0].n), sum_qty: Number(vr.rows[0].s) };
  let expSum = 0;
  for (let r = 0; r < TOTAL_ROWS; r++) expSum += 100 + (r % 900);
  const verifyOk = verify.count === TOTAL_ROWS && verify.sum_qty === expSum;

  // 3. pg_point_read
  const pointSql = `SELECT id, sym, ts, px, qty FROM ${table} WHERE id = $1`;
  {
    const lat = new Float64Array(N_POINT);
    let found = 0;
    const t0 = now();
    for (let k = 0; k < N_POINT; k++) {
      const id = 1 + ((k * 7919) % POINT_MOD);
      const a = now();
      const res = await db.query({ name: "pt", text: pointSql, values: [id] });
      lat[k] = Number(now() - a);
      found += res.rows.length;
    }
    phases.pg_point_read = phase(N_POINT, now() - t0, lat);
    if (found !== N_POINT) process.stderr.write(`warning: point reads found ${found}/${N_POINT}\n`);
  }

  // 4. pg_range_read
  {
    const sql = `SELECT id, sym, ts, px, qty FROM ${table} WHERE sym = $1 AND ts >= $2 ORDER BY ts LIMIT 100`;
    const lat = new Float64Array(N_RANGE);
    const t0 = now();
    for (let k = 0; k < N_RANGE; k++) {
      const ts = (TS0 + BigInt((k * 104729) % 200000) * 1000n).toString();
      const a = now();
      await db.query({ name: "rg", text: sql, values: ["SYM" + (k % 50), ts] });
      lat[k] = Number(now() - a);
    }
    phases.pg_range_read = phase(N_RANGE, now() - t0, lat);
  }
  await db.end();

  // 5. pg_concurrent: 16 logical clients on a pool of 16 connections (pre-connected, untimed)
  {
    const pool = new Pool({ ...pgConf, max: CONC });
    const warm = await Promise.all(Array.from({ length: CONC }, () => pool.connect()));
    for (const c of warm) c.release();
    const lat = new Float64Array(CONC * CONC_OPS);
    const t0 = now();
    await Promise.all(Array.from({ length: CONC }, async (_, c) => {
      for (let k = 0; k < CONC_OPS; k++) {
        const a = now();
        if (k % 2 === 0) {
          const id = 1 + (((c * CONC_OPS + k) * 7919) % POINT_MOD);
          await pool.query({ name: "pt", text: pointSql, values: [id] });
        } else {
          await pool.query({ name: "ins1", text: insSql, values: row(300000 + c * 2000 + k) });
        }
        lat[c * CONC_OPS + k] = Number(now() - a);
      }
    }));
    phases.pg_concurrent = phase(CONC * CONC_OPS, now() - t0, lat);
    await pool.end();
  }

  // ---------------- Redis ----------------
  {
    const redis = new Redis({ host: "127.0.0.1", port: 6379, lazyConnect: true, enableAutoPipelining: false });
    await redis.connect();
    const value = "v".repeat(100);
    const kp = "k" + opts.ns + ":";
    const lat = new Float64Array(2 * N_REDIS);
    const t0 = now();
    for (let i = 0; i < N_REDIS; i++) {
      const a = now();
      await redis.set(kp + i, value);
      lat[i] = Number(now() - a);
    }
    let bad = 0;
    for (let i = 0; i < N_REDIS; i++) {
      const a = now();
      const v = await redis.get(kp + i);
      lat[N_REDIS + i] = Number(now() - a);
      if (v !== value) bad++;
    }
    phases.redis_set_get = phase(2 * N_REDIS, now() - t0, lat);
    if (bad !== 0) process.stderr.write(`warning: ${bad} redis GETs returned the wrong value\n`);

    // 7. redis_pipeline: 200,000 SETs, 100 per pipeline (one round trip per batch)
    const pp = "p" + opts.ns + ":";
    const t1 = now();
    for (let start = 0; start < N_PIPE; start += PIPE_BATCH) {
      const p = redis.pipeline();
      for (let i = start; i < start + PIPE_BATCH; i++) p.set(pp + i, value);
      await p.exec();
    }
    phases.redis_pipeline = phase(N_PIPE, now() - t1, null);
    redis.disconnect();
  }

  // ---------------- NATS ----------------
  {
    const subj = "ticks" + opts.ns;
    const subConn: NatsConnection = await connect({ servers: "127.0.0.1:4222" });
    const pubConn: NatsConnection = await connect({ servers: "127.0.0.1:4222" });
    let received = 0;
    let resolveAll!: () => void;
    const all = new Promise<void>((r) => { resolveAll = r; });
    subConn.subscribe(subj, {
      callback: (err: Error | null) => {
        if (err) { process.stderr.write("nats sub error: " + err.message + "\n"); return; }
        if (++received === N_PUB) resolveAll();
      },
    });
    await subConn.flush(); // subscription is registered on the server before publishing starts
    const payload = new Uint8Array(128).fill(0x61);
    // Yield to the event loop every 1000 messages: in a single-threaded process the subscriber can
    // only drain its socket when the publisher yields. Without this, all 64 MB pile up on the server
    // and the subscriber is cut off as a slow consumer.
    const t0 = now();
    for (let i = 0; i < N_PUB; i++) {
      pubConn.publish(subj, payload);
      if ((i & 1023) === 1023) await new Promise<void>((r) => setImmediate(r));
    }
    await pubConn.flush();
    await all;
    phases.nats_pubsub = phase(N_PUB, now() - t0, null);

    // 9. nats_request_reply: responder on its own connection
    const rrSubj = "rr" + opts.ns;
    subConn.subscribe(rrSubj, { callback: (_e: Error | null, m: Msg) => { m.respond(m.data); } });
    await subConn.flush();
    const req = new Uint8Array(128).fill(0x62);
    const lat = new Float64Array(N_RR);
    const t1 = now();
    for (let i = 0; i < N_RR; i++) {
      const a = now();
      const m = await pubConn.request(rrSubj, req, { timeout: 5000 });
      lat[i] = Number(now() - a);
      if (m.data.length !== 128) throw new Error("bad reply");
    }
    phases.nats_request_reply = phase(N_RR, now() - t1, lat);
    await pubConn.drain();
    await subConn.drain();
  }

  const out = {
    lang: "typescript",
    phases,
    verify,
    verify_expected: { count: TOTAL_ROWS, sum_qty: expSum },
    verify_ok: verifyOk,
    scale: opts.quick ? "quick" : "full",
  };
  process.stdout.write(JSON.stringify(out) + "\n");
  if (!verifyOk) process.exit(3);
}

main().catch((e: unknown) => {
  process.stderr.write(String(e instanceof Error ? e.stack : e) + "\n");
  process.exit(1);
});
