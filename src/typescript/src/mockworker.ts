// `mockworker`: a TypeScript implementation of the SimWorker contract (SPEC 6.1, proto/bench.proto).
// It exists to test the control plane before the Rust/Go/C++ simworkers are available, and it can also
// serve as a "TypeScript worker". CLI (same as simworker):
//   mockworker --transport grpc|http-json|nats|uds [--listen 127.0.0.1:P] [--nats nats://127.0.0.1:4222]
//              [--socket /path.sock] [--threads T]
// --threads T: size of the worker_threads pool, which is the number of jobs computed concurrently.
// Each job runs its strategies sequentially on one thread. Further jobs wait in the pool queue.
import http from "node:http";
import net from "node:net";
import fs from "node:fs";
import * as grpc from "@grpc/grpc-js";
import { connect, type Msg } from "nats";
import { ComputePool, type Arrays } from "./pool.js";
import { SimWorkerService, type SimWorkerServer, type JobRequest as JobRequestT, type JobResponse as JobResponseT, EchoMsg } from "./gen/bench.js";
import { JobRequest, JobResponse, decodeRequestJson, responseJson, UdsParser, udsFrame, UDS_RUN, UDS_ECHO, UDS_ERROR } from "./wire.js";

interface Opts { transport: string; listen: string; nats: string; socket: string; threads: number }

function parseOpts(argv: string[]): Opts {
  const o: Opts = { transport: "grpc", listen: "127.0.0.1:50051", nats: "nats://127.0.0.1:4222", socket: "/tmp/simworker.sock", threads: 4 };
  for (let i = 0; i < argv.length; i++) {
    const v = argv[i + 1];
    if (v === undefined) { process.stderr.write("missing value for " + argv[i] + "\n"); process.exit(1); }
    switch (argv[i]) {
      case "--transport": o.transport = v; break;
      case "--listen": o.listen = v; break;
      case "--nats": o.nats = v; break;
      case "--socket": o.socket = v; break;
      case "--threads": o.threads = Number.parseInt(v, 10); break;
      case "--shm": process.stderr.write("--shm is not supported by mockworker\n"); process.exit(1); break;
      default: process.stderr.write("unknown argument " + argv[i] + "\n"); process.exit(1);
    }
    i++;
  }
  if (!(o.threads >= 1)) { process.stderr.write("--threads must be >= 1\n"); process.exit(1); }
  return o;
}

interface Req { jobId: number; start: number; count: number; bars: number; dataset: string; inline: Arrays | null }

function fromPb(r: JobRequestT): Req {
  const inline: Arrays | null = r.shipData && r.close.length > 0
    ? { high: Float64Array.from(r.high), low: Float64Array.from(r.low), close: Float64Array.from(r.close), volume: Uint32Array.from(r.volume) }
    : null;
  return { jobId: r.jobId, start: r.strategyStart, count: r.strategyCount, bars: r.bars, dataset: r.dataset || "default", inline };
}

async function execute(pool: ComputePool, req: Req, decodeNs: number): Promise<JobResponseT> {
  const t0 = process.hrtime.bigint();
  if (req.inline === null) await pool.dataset(req.dataset, req.bars); // generate + cache on first use
  const dsNs = Number(process.hrtime.bigint() - t0);
  const r = await pool.run(req.dataset, req.bars, req.start, req.count, req.inline);
  const results = [];
  for (let k = 0; k < r.count; k++) {
    results.push({
      s: r.start + k, trades: r.ints[3 * k], wins: r.ints[3 * k + 1], losses: r.ints[3 * k + 2],
      finalEquity: r.flts[2 * k], maxDd: r.flts[2 * k + 1],
    });
  }
  return { jobId: req.jobId, results, computeNs: r.computeNs, decodeNs: decodeNs + dsNs };
}

const ready = (): void => { process.stdout.write("READY\n"); };

async function main(): Promise<void> {
  const o = parseOpts(process.argv.slice(2));
  const pool = new ComputePool(o.threads);

  if (o.transport === "grpc") {
    const server = new grpc.Server({ "grpc.max_receive_message_length": -1, "grpc.max_send_message_length": -1 });
    const impl: SimWorkerServer = {
      run: (call, cb) => {
        const t0 = process.hrtime.bigint();
        const req = fromPb(call.request); // grpc-js already decoded the protobuf; materialize typed arrays here
        execute(pool, req, Number(process.hrtime.bigint() - t0)).then((r) => cb(null, r), (e: Error) => cb({ code: grpc.status.INTERNAL, details: e.message }));
      },
      echo: (call, cb) => { cb(null, call.request); },
    };
    server.addService(SimWorkerService, impl);
    await new Promise<void>((res, rej) => server.bindAsync(o.listen, grpc.ServerCredentials.createInsecure(), (e) => (e ? rej(e) : res())));
    ready();
  } else if (o.transport === "http-json") {
    const [host, portS] = o.listen.split(":");
    const server = http.createServer({ keepAliveTimeout: 65_000 }, (req, res) => {
      const chunks: Buffer[] = [];
      req.on("data", (c: Buffer) => chunks.push(c));
      req.on("end", () => {
        const body = Buffer.concat(chunks);
        if (req.method === "POST" && req.url === "/echo") {
          res.writeHead(200, { "Content-Type": "application/octet-stream", "Content-Length": body.length });
          res.end(body);
          return;
        }
        if (req.method !== "POST" || req.url !== "/run") { res.writeHead(404); res.end(); return; }
        const t0 = process.hrtime.bigint();
        let jr;
        try { jr = decodeRequestJson(body.toString("utf8")); } catch (e) { res.writeHead(400); res.end(String(e)); return; }
        const r: Req = { jobId: jr.jobId, start: jr.start, count: jr.count, bars: jr.bars, dataset: jr.dataset, inline: jr.arrays };
        execute(pool, r, Number(process.hrtime.bigint() - t0)).then((out) => {
          const text = responseJson(out);
          res.writeHead(200, { "Content-Type": "application/json", "Content-Length": Buffer.byteLength(text) });
          res.end(text);
        }, (e: Error) => { res.writeHead(500); res.end(e.message); });
      });
    });
    server.listen(Number(portS), host, ready);
  } else if (o.transport === "nats") {
    const nc = await connect({ servers: o.nats.replace(/^nats:\/\//, "") });
    nc.subscribe("sim.run", {
      queue: "workers",
      callback: (_e: Error | null, m: Msg) => {
        const t0 = process.hrtime.bigint();
        const req = fromPb(JobRequest.decode(m.data));
        execute(pool, req, Number(process.hrtime.bigint() - t0))
          .then((r) => m.respond(JobResponse.encode(r).finish()), () => m.respond(new Uint8Array(0)));
      },
    });
    nc.subscribe("sim.echo", { queue: "workers", callback: (_e: Error | null, m: Msg) => { m.respond(m.data); } });
    await nc.flush();
    ready();
  } else if (o.transport === "uds") {
    try { fs.unlinkSync(o.socket); } catch { /* not present */ }
    const server = net.createServer((sock) => {
      // Jobs on one connection run concurrently but are answered in request order (like the Rust
      // simworker); a failed job gets a type-255 frame carrying the error message.
      let tail: Promise<void> = Promise.resolve();
      const reply = (p: Promise<Buffer>): void => {
        tail = tail.then(() => p).then(
          (frame) => { if (!sock.destroyed) sock.write(frame); },
          (e: unknown) => { if (!sock.destroyed) sock.write(udsFrame(UDS_ERROR, Buffer.from(String(e)))); });
      };
      const parser = new UdsParser((type, payload) => {
        if (type === UDS_ECHO) {
          reply(Promise.resolve(udsFrame(UDS_ECHO, EchoMsg.encode(EchoMsg.decode(payload)).finish())));
          return;
        }
        if (type !== UDS_RUN) { reply(Promise.reject(new Error("unknown frame type " + type))); return; }
        const t0 = process.hrtime.bigint();
        reply(Promise.resolve().then(() => execute(pool, fromPb(JobRequest.decode(payload)), Number(process.hrtime.bigint() - t0)))
          .then((r) => udsFrame(UDS_RUN, JobResponse.encode(r).finish())));
      });
      sock.on("data", (c: Buffer) => parser.push(c));
      sock.on("error", () => sock.destroy());
    });
    server.listen(o.socket, ready);
  } else {
    process.stderr.write("unknown transport " + o.transport + "\n");
    process.exit(1);
  }
  const stop = (): void => process.exit(0);
  process.on("SIGTERM", stop);
  process.on("SIGINT", stop);
}

main().catch((e: unknown) => { process.stderr.write(String(e instanceof Error ? e.stack : e) + "\n"); process.exit(1); });
