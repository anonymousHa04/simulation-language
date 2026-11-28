// V3 HTTP API `httpserver` (SPEC.md section 5.1). node:http, no framework.
// --threads T: T == 1 -> a single process. T > 1 -> node:cluster with T worker processes sharing the
// listening port; the primary prints READY once every worker is listening.
// Mutable state (strategy map, order ids, positions) lives per process; see NOTES.md.
import http from "node:http";
import cluster from "node:cluster";
import os from "node:os";
import { allocDataset, genDataset, runKernelInto, FEE, SLIP, type Dataset } from "./backtest_core.js";
import { ComputePool } from "./pool.js";
import { parseJobSpec, splitTasks, ResultTable, type JobReply } from "./jobs.js";

const DEFAULT_PORT = 8105;
const BARS = 10_000;
const MAX_BODY = 1 << 20;

interface Opts { port: number; threads: number; pool: number }

function parseOpts(argv: string[]): Opts {
  const o: Opts = { port: DEFAULT_PORT, threads: os.availableParallelism(), pool: 4 };
  for (let i = 0; i < argv.length; i++) {
    const v = Number.parseInt(argv[i + 1] ?? "", 10);
    if (argv[i] === "--port" && v > 0) { o.port = v; i++; }
    else if (argv[i] === "--threads" && v > 0) { o.threads = v; i++; }
    else if (argv[i] === "--pool" && v > 0) { o.pool = v; i++; }
    else { process.stderr.write("unknown/invalid argument " + argv[i] + "\n"); process.exit(1); }
  }
  return o;
}

// ---------- per-process state ----------
interface Strategy { id: number; name: string; fast: number; slow: number; threshold: number }

class State {
  readonly ds: Dataset;
  readonly mark: number;
  readonly strategies = new Map<number, Strategy>();
  readonly positions = new Map<string, number>();
  private stratSeq = 0;
  private orderSeq = 0;
  // ids are interleaved across cluster workers: id = k*T + idx (k = 1, 2, ...), so they are unique across
  // the whole server and strictly increasing within each process.
  constructor(private readonly stride: number, private readonly idx: number) {
    this.ds = allocDataset(BARS, false);
    genDataset("default", BARS, this.ds);
    this.mark = this.ds.close[BARS - 1];
  }
  nextStrategyId(): number { return ++this.stratSeq * this.stride + this.idx; }
  nextOrderId(): number { return ++this.orderSeq * this.stride + this.idx; }
}

// ---------- validation helpers ----------
type Obj = Record<string, unknown>;
const isObj = (v: unknown): v is Obj => typeof v === "object" && v !== null && !Array.isArray(v);
const isNum = (v: unknown): v is number => typeof v === "number" && Number.isFinite(v);

/**
 * A parsed request body. `nonIntLiteral` holds the keys whose JSON number literal had a fraction or an
 * exponent (5.0, 5e0). JSON.parse turns 5.0 into the integer 5, so the literal text comes from the
 * reviver's `context.source` (JSON.parse source text access, shipped in V8/Node 22+). That lets
 * "int" fields reject 5.0 the same way the Go/Rust/C servers do.
 */
interface Body { o: Obj; nonIntLiteral: Set<string> }

function isIntField(b: Body, k: string): boolean {
  const v = b.o[k];
  return typeof v === "number" && Number.isSafeInteger(v) && !b.nonIntLiteral.has(k);
}
class BadRequest extends Error {}

function parseBody(raw: string): Body {
  const nonIntLiteral = new Set<string>();
  const reviver = (key: string, value: unknown, context?: { source?: string }): unknown => {
    if (typeof value === "number" && context?.source !== undefined && /[.eE]/.test(context.source)) {
      nonIntLiteral.add(key);
    }
    return value;
  };
  let v: unknown;
  try { v = JSON.parse(raw, reviver); } catch { throw new BadRequest("malformed JSON"); }
  if (!isObj(v)) throw new BadRequest("body must be a JSON object");
  return { o: v, nonIntLiteral };
}

interface StratParams { fast: number; slow: number; threshold: number }

function validateParams(b: Body): StratParams {
  const { fast, slow, threshold } = b.o;
  if (!isIntField(b, "fast") || !isNum(fast) || fast < 2 || fast > 500) throw new BadRequest("fast must be an int in 2..500");
  if (!isIntField(b, "slow") || !isNum(slow) || slow <= fast || slow > 1000) throw new BadRequest("slow must be an int with fast < slow <= 1000");
  if (!isNum(threshold) || threshold < 0 || threshold > 0.1) throw new BadRequest("threshold must be a number in 0..0.1");
  return { fast, slow, threshold };
}

// ---------- handlers ----------
type Reply = { status: number; body: string };
const json = (status: number, v: unknown): Reply => ({ status, body: JSON.stringify(v) });
const NOT_FOUND: Reply = json(404, { error: "not found" });

function marketdata(st: State, query: URLSearchParams): Reply {
  const symbol = query.get("symbol");
  const nRaw = query.get("n");
  if (symbol === null || symbol.length === 0) return json(400, { error: "symbol is required" });
  if (nRaw === null || !/^[0-9]+$/.test(nRaw)) return json(400, { error: "n must be an integer" });
  const n = Number(nRaw);
  if (n < 1 || n > BARS) return json(400, { error: "n must be in 1..10000" });
  const { open, high, low, close, volume } = st.ds;
  // Built by hand to avoid allocating N objects; String(double) is the same shortest round-trip text
  // JSON.stringify would emit.
  const parts: string[] = new Array<string>(n);
  for (let i = 0; i < n; i++) {
    parts[i] = `{"i":${i},"o":${open[i]},"h":${high[i]},"l":${low[i]},"c":${close[i]},"v":${volume[i]}}`;
  }
  return { status: 200, body: `{"symbol":${JSON.stringify(symbol)},"count":${n},"bars":[${parts.join(",")}]}` };
}

function postStrategy(st: State, raw: string): Reply {
  const b = parseBody(raw);
  const name = b.o.name;
  // length in Unicode code points
  if (typeof name !== "string" || name.length < 1 || [...name].length > 64) throw new BadRequest("name must be a string of 1..64 chars");
  const p = validateParams(b);
  const id = st.nextStrategyId();
  st.strategies.set(id, { id, name, ...p });
  return json(201, { id, name, status: "accepted" });
}

const iout = new Int32Array(3);
const fout = new Float64Array(2);

function postBacktest(st: State, raw: string): Reply {
  const b = parseBody(raw);
  const p = validateParams(b);
  const bars = b.o.bars;
  if (!isIntField(b, "bars") || !isNum(bars) || bars < 100 || bars > BARS) throw new BadRequest("bars must be an int in 100..10000");
  const { high, low, close, volume } = st.ds;
  runKernelInto(
    p.fast, p.slow, p.threshold,
    high.subarray(0, bars), low.subarray(0, bars), close.subarray(0, bars), volume.subarray(0, bars),
    iout, 0, fout, 0,
  );
  return json(200, { trades: iout[0], wins: iout[1], losses: iout[2], final_equity: fout[0], max_dd: fout[1] });
}

function postOrder(st: State, raw: string): Reply {
  const b = parseBody(raw);
  const { symbol, side, qty, type } = b.o;
  const lp = b.o.limit_price;
  if (typeof symbol !== "string" || symbol.length === 0) throw new BadRequest("symbol must be a non-empty string");
  if (side !== "buy" && side !== "sell") throw new BadRequest("side must be buy or sell");
  if (!isIntField(b, "qty") || !isNum(qty) || qty < 1 || qty > 1_000_000) throw new BadRequest("qty must be an int in 1..1000000");
  if (type !== "market" && type !== "limit") throw new BadRequest("type must be market or limit");
  // limit_price is required (a number) for limit orders; for market orders it is ignored if present.
  if (type === "limit" && !isNum(lp)) throw new BadRequest("limit_price (number) is required for limit orders");
  const fill = side === "buy" ? st.mark * (1.0 + SLIP) : st.mark * (1.0 - SLIP);
  const orderId = st.nextOrderId();
  let resting = false;
  if (type === "limit") {
    const limit = lp as number;
    resting = side === "buy" ? limit < fill : limit > fill;
  }
  const pos0 = st.positions.get(symbol) ?? 0;
  if (resting) {
    return json(200, { order_id: orderId, status: "resting", fill_price: null, fee: null, position: pos0 });
  }
  const fee = qty * fill * FEE;
  // Single-threaded event loop: this read-modify-write cannot interleave with another request in this
  // process, so it is the per-process equivalent of "under a lock".
  const pos = side === "buy" ? pos0 + qty : pos0 - qty;
  st.positions.set(symbol, pos);
  return json(200, { order_id: orderId, status: "filled", fill_price: fill, fee, position: pos });
}

function route(st: State, method: string, path: string, query: URLSearchParams, body: string): Reply {
  try {
    if (method === "GET") {
      if (path === "/health") return json(200, { status: "ok" });
      if (path === "/marketdata") return marketdata(st, query);
      return NOT_FOUND;
    }
    if (method === "POST") {
      if (path === "/strategies") return postStrategy(st, body);
      if (path === "/backtest") return postBacktest(st, body);
      if (path === "/orders") return postOrder(st, body);
    }
    return NOT_FOUND;
  } catch (e) {
    if (e instanceof BadRequest) return json(400, { error: e.message });
    return json(500, { error: "internal error" });
  }
}

// ---------- POST /jobs (SPEC 6.3, Architecture A): in-process on the persistent worker_threads pool ----------
async function postJobs(pool: ComputePool, raw: string): Promise<Reply> {
  const t0 = process.hrtime.bigint();
  const spec = parseJobSpec(raw);
  if (typeof spec === "string") return json(400, { error: spec });
  // ship_data is accepted but irrelevant in-process: the pool always reads the shared dataset.
  await pool.dataset(spec.dataset, spec.bars);
  const tasks = splitTasks(spec.strategies, spec.chunk);
  const table = new ResultTable(spec.strategies);
  let computeSum = 0;
  await Promise.all(tasks.map(async (t) => {
    const r = await pool.run(spec.dataset, spec.bars, t.start, t.count, null);
    table.setChunk(r.start, r.count, r.ints, r.flts);
    computeSum += r.computeNs;
  }));
  const agg = table.aggregate();
  const reply: JobReply = {
    ...agg, tasks: tasks.length, elapsed_ns: Number(process.hrtime.bigint() - t0),
    worker_compute_ns_sum: computeSum, retries: 0,
  };
  return json(200, reply);
}

function send(res: http.ServerResponse, r: Reply): void {
  res.writeHead(r.status, {
    "Content-Type": "application/json",
    "Content-Length": Buffer.byteLength(r.body),
  });
  res.end(r.body);
}

function serve(port: number, st: State, pool: ComputePool, onListening: () => void): void {
  const server = http.createServer({ keepAliveTimeout: 65_000 }, (req, res) => {
    const url = req.url ?? "/";
    const q = url.indexOf("?");
    const path = q < 0 ? url : url.slice(0, q);
    const query = new URLSearchParams(q < 0 ? "" : url.slice(q + 1));
    const method = req.method ?? "GET";
    if (method !== "POST") {
      req.resume();
      send(res, route(st, method, path, query, ""));
      return;
    }
    const chunks: Buffer[] = [];
    let size = 0;
    let tooBig = false;
    req.on("data", (c: Buffer) => {
      size += c.length;
      if (size > MAX_BODY) tooBig = true;
      else chunks.push(c);
    });
    req.on("end", () => {
      if (tooBig) { send(res, json(400, { error: "body too large" })); return; }
      const body = chunks.length === 1 ? chunks[0].toString("utf8") : Buffer.concat(chunks).toString("utf8");
      if (path === "/jobs") {
        postJobs(pool, body).then((r) => send(res, r), (e: unknown) => send(res, json(500, { error: String(e) })));
        return;
      }
      send(res, route(st, method, path, query, body));
    });
  });
  server.headersTimeout = 70_000;
  server.listen(port, "127.0.0.1", onListening);
}

function main(): void {
  const opts = parseOpts(process.argv.slice(2));
  if (opts.threads <= 1) {
    serve(opts.port, new State(1, 0), new ComputePool(opts.pool), () => process.stdout.write(`READY ${opts.port}\n`));
    return;
  }
  if (cluster.isPrimary) {
    let listening = 0;
    for (let i = 0; i < opts.threads; i++) {
      const w = cluster.fork({ TLB_WORKER_IDX: String(i) });
      w.on("listening", () => {
        if (++listening === opts.threads) process.stdout.write(`READY ${opts.port}\n`);
      });
    }
    cluster.on("exit", (w, code, signal) => {
      process.stderr.write(`worker ${w.process.pid} exited (${signal ?? code}); shutting down\n`);
      process.exit(1);
    });
    const stop = (): void => {
      for (const w of Object.values(cluster.workers ?? {})) w?.process.kill("SIGTERM");
      process.exit(0);
    };
    process.on("SIGTERM", stop);
    process.on("SIGINT", stop);
  } else {
    const idx = Number(process.env.TLB_WORKER_IDX ?? "0");
    serve(opts.port, new State(opts.threads, idx), new ComputePool(opts.pool), () => {});
  }
}

main();
