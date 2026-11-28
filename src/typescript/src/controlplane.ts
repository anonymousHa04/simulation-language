// V4 control plane `controlplane` (SPEC 6.2). node:http server; POST /jobs splits the job into tasks of
// `chunk` strategies and dispatches them to remote SimWorkers, with at most --inflight tasks outstanding.
// A task that fails (transport error or timeout) is retried, up to 3 times, on a different worker.
//
//   controlplane [--port 8305] --workers grpc://h:p,http://h:p,nats://h:p,uds:///path.sock
//                [--inflight K] [--task-timeout-ms 30000] [--worker-threads T]
// A worker entry may carry its thread count as a query: grpc://127.0.0.1:50051?threads=4. Otherwise it
// gets --worker-threads (default 4). The default --inflight is the sum over workers.
import http from "node:http";
import net from "node:net";
import * as grpc from "@grpc/grpc-js";
import { Pool as UndiciPool } from "undici";
import { connect, type NatsConnection } from "nats";
import { allocDataset, genDataset } from "./backtest_core.js";
import type { Arrays } from "./pool.js";
import { parseJobSpec, splitTasks, ResultTable, type JobReply, type JobSpec, type TaskRange } from "./jobs.js";
import {
  JobResponse, encodeHeaderPb, encodeArraysPb, arraysJson, requestJson, decodeResponseJson,
  udsFrame, UdsParser, UDS_RUN, type RunHeader,
} from "./wire.js";
import type { JobResponse as JobResponseT } from "./gen/bench.js";

const MAX_RETRIES = 3;
const DOWN_MS = 500; // after a connection-level failure a worker is avoided for this long (if others are up)

interface Opts { port: number; workers: string[]; inflight: number | null; timeoutMs: number; workerThreads: number }

function die(msg: string): never { process.stderr.write(msg + "\n"); process.exit(1); }

function parseOpts(argv: string[]): Opts {
  const o: Opts = { port: 8305, workers: [], inflight: null, timeoutMs: 30_000, workerThreads: 4 };
  for (let i = 0; i < argv.length; i++) {
    const v = argv[i + 1] ?? die("missing value for " + argv[i]);
    switch (argv[i]) {
      case "--port": o.port = Number.parseInt(v, 10); break;
      case "--workers": o.workers = v.split(",").map((s) => s.trim()).filter((s) => s.length > 0); break;
      case "--inflight": o.inflight = Number.parseInt(v, 10); break;
      case "--task-timeout-ms": o.timeoutMs = Number.parseInt(v, 10); break;
      case "--worker-threads": o.workerThreads = Number.parseInt(v, 10); break;
      default: die("unknown argument " + argv[i]);
    }
    i++;
  }
  if (o.workers.length === 0) die("--workers is required");
  return o;
}

// ---------------- shipped data (generated in the control plane, encoded once per dataset) ----------------
class ShipData {
  private pb: Uint8Array | null = null;
  private js: string | null = null;
  constructor(readonly arrays: Arrays) {}
  protobuf(): Uint8Array { return (this.pb ??= encodeArraysPb(this.arrays)); }
  json(): string { return (this.js ??= arraysJson(this.arrays)); }
}
const shipCache = new Map<string, ShipData>();
function shipData(name: string, bars: number): ShipData {
  const key = name + ":" + bars;
  let d = shipCache.get(key);
  if (d === undefined) {
    const ds = allocDataset(bars, false);
    genDataset(name, bars, ds);
    d = new ShipData({ high: ds.high, low: ds.low, close: ds.close, volume: ds.volume });
    shipCache.set(key, d);
  }
  return d;
}

// ---------------- transports ----------------
interface TaskCall { header: RunHeader; ship: ShipData | null; timeoutMs: number }

abstract class Transport {
  inflight = 0;
  downUntil = 0;
  constructor(readonly url: string, readonly threads: number) {}
  abstract run(t: TaskCall): Promise<JobResponseT>;
  pbRequest(t: TaskCall): Buffer {
    const head = encodeHeaderPb(t.header);
    return t.ship === null ? Buffer.from(head) : Buffer.concat([head, t.ship.protobuf()]);
  }
}

class GrpcTransport extends Transport {
  private readonly client: grpc.Client;
  constructor(url: string, threads: number, addr: string) {
    super(url, threads);
    this.client = new grpc.Client(addr, grpc.credentials.createInsecure(), {
      "grpc.max_receive_message_length": -1, "grpc.max_send_message_length": -1,
    });
  }
  run(t: TaskCall): Promise<JobResponseT> {
    const buf = this.pbRequest(t); // pre-encoded bytes; identity serializer below
    return new Promise((resolve, reject) => {
      this.client.makeUnaryRequest<Buffer, JobResponseT>(
        "/bench.SimWorker/Run", (b: Buffer) => b, (b: Buffer) => JobResponse.decode(b), buf,
        { deadline: Date.now() + t.timeoutMs },
        (err: grpc.ServiceError | null, res?: JobResponseT) => (err || res === undefined ? reject(err ?? new Error("empty")) : resolve(res)),
      );
    });
  }
}

class HttpJsonTransport extends Transport {
  private readonly pool: UndiciPool;
  constructor(url: string, threads: number, origin: string) {
    super(url, threads);
    this.pool = new UndiciPool(origin, { connections: Math.max(threads * 2, 4), keepAliveTimeout: 60_000, pipelining: 1 });
  }
  async run(t: TaskCall): Promise<JobResponseT> {
    const body = requestJson(t.header, t.ship === null ? null : t.ship.json());
    const res = await this.pool.request({
      path: "/run", method: "POST", body, headers: { "content-type": "application/json" },
      signal: AbortSignal.timeout(t.timeoutMs),
    });
    const text = await res.body.text();
    if (res.statusCode !== 200) throw new Error(`http ${res.statusCode}: ${text.slice(0, 200)}`);
    return decodeResponseJson(text);
  }
}

class NatsTransport extends Transport {
  private nc: NatsConnection | null = null;
  constructor(url: string, threads: number, private readonly server: string) { super(url, threads); }
  async init(): Promise<void> { this.nc = await connect({ servers: this.server, maxReconnectAttempts: -1 }); }
  async run(t: TaskCall): Promise<JobResponseT> {
    if (this.nc === null) throw new Error("nats not connected");
    const buf = this.pbRequest(t);
    if (buf.length > this.nc.info!.max_payload) {
      throw new Error(`request of ${buf.length} bytes exceeds the NATS server max_payload ${this.nc.info!.max_payload}`);
    }
    const m = await this.nc.request("sim.run", buf, { timeout: t.timeoutMs });
    if (m.data.length === 0) throw new Error("worker returned an empty reply");
    return JobResponse.decode(m.data);
  }
}

/** One outstanding request per connection; idle connections are reused. */
class UdsTransport extends Transport {
  private readonly idle: UdsConn[] = [];
  constructor(url: string, threads: number, private readonly path: string) { super(url, threads); }
  async run(t: TaskCall): Promise<JobResponseT> {
    const conn = this.idle.pop() ?? (await UdsConn.open(this.path));
    try {
      const payload = await conn.call(udsFrame(UDS_RUN, this.pbRequest(t)), t.timeoutMs);
      this.idle.push(conn);
      return JobResponse.decode(payload);
    } catch (e) {
      conn.close();
      throw e;
    }
  }
}

class UdsConn {
  private waiter: { resolve: (b: Buffer) => void; reject: (e: Error) => void } | null = null;
  private constructor(private readonly sock: net.Socket) {
    const parser = new UdsParser((type, payload) => {
      const w = this.waiter; this.waiter = null;
      if (type === UDS_RUN) w?.resolve(Buffer.from(payload));
      else w?.reject(new Error("worker: " + Buffer.from(payload).toString())); // 255 = worker error frame
    });
    sock.on("data", (c: Buffer) => parser.push(c));
    const fail = (e: Error): void => { const w = this.waiter; this.waiter = null; w?.reject(e); };
    sock.on("error", fail);
    sock.on("close", () => fail(new Error("uds connection closed")));
  }
  static open(path: string): Promise<UdsConn> {
    return new Promise((resolve, reject) => {
      const s = net.createConnection(path);
      s.once("connect", () => { s.removeListener("error", reject); resolve(new UdsConn(s)); });
      s.once("error", reject);
    });
  }
  call(frame: Buffer, timeoutMs: number): Promise<Buffer> {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => { this.waiter = null; reject(new Error("uds timeout")); }, timeoutMs);
      this.waiter = {
        resolve: (b) => { clearTimeout(timer); resolve(b); },
        reject: (e) => { clearTimeout(timer); reject(e); },
      };
      this.sock.write(frame);
    });
  }
  close(): void { this.sock.destroy(); }
}

async function makeTransport(spec: string, defThreads: number): Promise<Transport> {
  const u = new URL(spec);
  const threads = Number.parseInt(u.searchParams.get("threads") ?? "", 10) || defThreads;
  switch (u.protocol) {
    case "grpc:": return new GrpcTransport(spec, threads, u.host);
    case "http:": return new HttpJsonTransport(spec, threads, `http://${u.host}`);
    case "nats:": { const t = new NatsTransport(spec, threads, u.host); await t.init(); return t; }
    case "uds:": return new UdsTransport(spec, threads, u.pathname);
    default: return die("unsupported worker scheme " + u.protocol);
  }
}

// ---------------- scheduler ----------------
let nextJobId = 1;

interface PendingTask { range: TaskRange; attempts: number; failedOn: Set<Transport> }

function pickWorker(ws: Transport[], exclude: Set<Transport>, rr: number): Transport {
  const now = Date.now();
  let best: Transport | null = null;
  let bestScore = Infinity;
  for (let pass = 0; pass < 3 && best === null; pass++) {
    for (let k = 0; k < ws.length; k++) {
      const w = ws[(rr + k) % ws.length];
      if (pass < 2 && exclude.has(w)) continue; // pass 0/1: prefer a worker this task has not failed on
      if (pass < 1 && w.downUntil > now) continue; // pass 0: prefer workers not recently failing
      const score = w.inflight / w.threads;
      if (score < bestScore) { best = w; bestScore = score; }
    }
  }
  return best!;
}

async function runJob(spec: JobSpec, workers: Transport[], inflightCap: number, timeoutMs: number): Promise<JobReply> {
  const t0 = process.hrtime.bigint();
  const jobId = nextJobId++;
  const ship = spec.shipData ? shipData(spec.dataset, spec.bars) : null;
  const ranges = splitTasks(spec.strategies, spec.chunk);
  const queue: PendingTask[] = ranges.map((range) => ({ range, attempts: 0, failedOn: new Set<Transport>() }));
  const table = new ResultTable(spec.strategies);
  let computeSum = 0;
  let retries = 0;
  let outstanding = 0;
  let rr = 0;

  await new Promise<void>((resolve, reject) => {
    let failed = false;
    const pump = (): void => {
      if (failed) return;
      if (queue.length === 0 && outstanding === 0) { resolve(); return; }
      while (outstanding < inflightCap && queue.length > 0) {
        const task = queue.shift()!;
        const w = pickWorker(workers, task.failedOn, rr++);
        task.attempts++;
        outstanding++;
        w.inflight++;
        const header: RunHeader = {
          jobId, start: task.range.start, count: task.range.count, bars: spec.bars, dataset: spec.dataset, shipData: spec.shipData,
        };
        w.run({ header, ship, timeoutMs }).then((res) => {
          w.inflight--; outstanding--;
          try {
            if (res.results.length !== task.range.count) throw new Error(`expected ${task.range.count} results, got ${res.results.length}`);
            for (const r of res.results) {
              if (r.s < task.range.start || r.s >= task.range.start + task.range.count) throw new Error("result s out of task range");
              table.set(r.s, r.trades, r.wins, r.losses, r.finalEquity, r.maxDd);
            }
          } catch (e) {
            failed = true; reject(e instanceof Error ? e : new Error(String(e))); return;
          }
          computeSum += res.computeNs;
          pump();
        }, (err: unknown) => {
          w.inflight--; outstanding--;
          w.downUntil = Date.now() + DOWN_MS;
          if (task.attempts > MAX_RETRIES) {
            failed = true;
            reject(new Error(`task ${task.range.start}+${task.range.count} failed after ${task.attempts} attempts: ${String(err)}`));
            return;
          }
          retries++;
          task.failedOn.add(w);
          if (task.failedOn.size >= workers.length) task.failedOn.clear();
          queue.unshift(task);
          pump();
        });
      }
    };
    pump();
  });
  if (!table.complete()) throw new Error("incomplete results");
  const agg = table.aggregate();
  return {
    ...agg, tasks: ranges.length, elapsed_ns: Number(process.hrtime.bigint() - t0),
    worker_compute_ns_sum: computeSum, retries,
  };
}

// ---------------- HTTP front end ----------------
async function main(): Promise<void> {
  const o = parseOpts(process.argv.slice(2));
  const workers = await Promise.all(o.workers.map((w) => makeTransport(w, o.workerThreads)));
  const inflightCap = o.inflight ?? workers.reduce((a, w) => a + w.threads, 0);

  const send = (res: http.ServerResponse, status: number, v: unknown): void => {
    const body = JSON.stringify(v);
    res.writeHead(status, { "Content-Type": "application/json", "Content-Length": Buffer.byteLength(body) });
    res.end(body);
  };
  const server = http.createServer({ keepAliveTimeout: 65_000 }, (req, res) => {
    const chunks: Buffer[] = [];
    req.on("data", (c: Buffer) => chunks.push(c));
    req.on("end", () => {
      const path = (req.url ?? "/").split("?")[0];
      if (req.method === "GET" && path === "/health") { send(res, 200, { status: "ok" }); return; }
      if (req.method !== "POST" || path !== "/jobs") { send(res, 404, { error: "not found" }); return; }
      const spec = parseJobSpec(Buffer.concat(chunks).toString("utf8"));
      if (typeof spec === "string") { send(res, 400, { error: spec }); return; }
      runJob(spec, workers, inflightCap, o.timeoutMs).then(
        (r) => send(res, 200, r),
        (e: unknown) => send(res, 502, { error: e instanceof Error ? e.message : String(e) }),
      );
    });
  });
  server.listen(o.port, "127.0.0.1", () => process.stdout.write(`READY ${o.port}\n`));
  const stop = (): void => process.exit(0);
  process.on("SIGTERM", stop);
  process.on("SIGINT", stop);
}

main().catch((e: unknown) => die(String(e instanceof Error ? e.stack : e)));
