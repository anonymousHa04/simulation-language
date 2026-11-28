// V3 WebSocket server `wsserver` (SPEC.md section 5.2). Single process: node:http + the `ws` package.
// Backpressure: each client has a bounded outbound queue of 1024 messages, tracked as the number of
// messages handed to ws.send() whose write callback has not fired yet (that is, still buffered in
// user space by ws/net and not yet written to the kernel). If it is at the bound, the tick is dropped
// for that client only. The publisher never blocks: ws.send() only appends to the socket's buffer.
import http from "node:http";
import { performance } from "node:perf_hooks";
import { WebSocketServer, WebSocket } from "ws";
import { allocDataset, genDataset } from "./backtest_core.js";

const DEFAULT_PORT = 8205;
const QUEUE_CAP = 1024;
const BARS = 10_000;

interface Opts { port: number; intervalMs: number; threads: number }

function parseOpts(argv: string[]): Opts {
  const o: Opts = { port: DEFAULT_PORT, intervalMs: 10, threads: 1 };
  for (let i = 0; i < argv.length; i++) {
    const v = Number(argv[i + 1] ?? "");
    if (argv[i] === "--port" && Number.isInteger(v) && v > 0) { o.port = v; i++; }
    else if (argv[i] === "--interval-ms" && v > 0) { o.intervalMs = v; i++; }
    else if (argv[i] === "--threads" && Number.isInteger(v) && v > 0) { o.threads = v; i++; } // accepted, ignored: single event loop
    else { process.stderr.write("unknown/invalid argument " + argv[i] + "\n"); process.exit(1); }
  }
  return o;
}

interface Client { ws: WebSocket; inflight: number }

function main(): void {
  const opts = parseOpts(process.argv.slice(2));
  const ds = allocDataset(BARS, false);
  genDataset("default", BARS, ds);
  const close = ds.close;

  // Wall-clock unix epoch in microseconds (an integer below 2^53). performance.timeOrigin (the wall
  // clock at process start, with sub-ms precision) + performance.now() (monotonic, with sub-us
  // resolution) gives a high-resolution wall clock. Date.now() only has ms resolution.
  const nowEpochUs = (): number => Math.floor((performance.timeOrigin + performance.now()) * 1000);

  const clients = new Set<Client>();
  let published = 0;
  let sent = 0;
  let dropped = 0;

  const server = http.createServer((req, res) => {
    const path = (req.url ?? "/").split("?")[0];
    if (req.method === "GET" && path === "/stats") {
      const body = JSON.stringify({ clients: clients.size, published, sent, dropped });
      res.writeHead(200, { "Content-Type": "application/json", "Content-Length": Buffer.byteLength(body) });
      res.end(body);
      return;
    }
    const body = '{"error":"not found"}';
    res.writeHead(404, { "Content-Type": "application/json", "Content-Length": Buffer.byteLength(body) });
    res.end(body);
  });

  const wss = new WebSocketServer({ server, path: "/ws", perMessageDeflate: false, clientTracking: false });
  wss.on("connection", (ws: WebSocket) => {
    const c: Client = { ws, inflight: 0 };
    clients.add(c);
    ws.on("message", () => { /* clients only receive; anything they send is ignored */ });
    ws.on("close", () => { clients.delete(c); });
    ws.on("error", () => { clients.delete(c); ws.terminate(); });
  });

  let seq = 0;
  const tick = (): void => {
    seq++;
    published++;
    const px = close[seq % BARS];
    const qty = 100 + (seq % 900);
    const ts = nowEpochUs(); // taken right before serialization, once per tick
    // String(double) is the shortest round-trip text, identical to JSON.stringify for finite doubles.
    const msg = `{"seq":${seq},"ts":${ts},"sym":"AAPL","px":${px},"qty":${qty}}`;
    for (const c of clients) {
      if (c.ws.readyState !== WebSocket.OPEN) continue;
      if (c.inflight >= QUEUE_CAP) { dropped++; continue; }
      c.inflight++;
      // `sent` counts messages actually written to the client's socket (callback without error).
      c.ws.send(msg, { binary: false, compress: false }, (err?: Error) => {
        c.inflight--;
        if (err === undefined || err === null) sent++;
      });
    }
  };

  // Drift-free schedule: tick k is due at start + k*I. setInterval re-arms relative to the end of the
  // previous callback and loses ~1 ms per period (about 89 ticks/s instead of 100 at I=10), so each
  // tick re-arms a setTimeout for the next absolute deadline instead. If the loop falls behind
  // (deadline already passed), the missed ticks are published immediately, one per deadline.
  const intervalNs = BigInt(Math.round(opts.intervalMs * 1e6));
  let nextDue = 0n;
  const schedule = (): void => {
    const delayMs = Number(nextDue - process.hrtime.bigint()) / 1e6;
    setTimeout(() => {
      while (process.hrtime.bigint() >= nextDue) {
        tick();
        nextDue += intervalNs;
      }
      schedule();
    }, delayMs > 0 ? delayMs : 0);
  };

  server.listen(opts.port, "127.0.0.1", () => {
    nextDue = process.hrtime.bigint() + intervalNs;
    schedule();
    process.stdout.write(`READY ${opts.port}\n`);
  });

  const stop = (): void => { process.exit(0); };
  process.on("SIGTERM", stop);
  process.on("SIGINT", stop);
}

main();
