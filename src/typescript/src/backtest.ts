// V2 program `backtest` (SPEC.md section 3).
// One file serves as both the main-thread entry and the worker_threads entry (isMainThread).
const T_MAIN: bigint = process.hrtime.bigint();

import { Worker, isMainThread, parentPort, workerData } from "node:worker_threads";
import { fileURLToPath } from "node:url";
import {
  allocDataset, genDataset, runAllSequential, runStrategyInto, aggregate, DATASETS,
  type Dataset,
} from "./backtest_core.js";

/** Everything a worker needs; all buffers are SharedArrayBuffers (no copies on transfer). */
interface WorkerInit {
  S: number;
  high: Float64Array;
  low: Float64Array;
  close: Float64Array;
  volume: Uint32Array;
  counter: Int32Array; // [0] = next strategy index (Atomics.add)
  ints: Int32Array; // 3 per strategy: trades, wins, losses
  flts: Float64Array; // 2 per strategy: final_equity, max_dd
}

type ToWorker = { kind: "go" };
type FromWorker = { kind: "ready" } | { kind: "done"; count: number };

function workerMain(): void {
  const port = parentPort;
  if (port === null) throw new Error("worker without parentPort");
  const init = workerData as WorkerInit;
  port.on("message", (msg: ToWorker) => {
    if (msg.kind !== "go") return;
    const { S, high, low, close, volume, counter, ints, flts } = init;
    let count = 0;
    for (;;) {
      const s = Atomics.add(counter, 0, 1);
      if (s >= S) break;
      runStrategyInto(s, high, low, close, volume, ints, 3 * s, flts, 2 * s);
      count++;
    }
    const done: FromWorker = { kind: "done", count };
    port.postMessage(done);
    port.close();
  });
  const ready: FromWorker = { kind: "ready" };
  port.postMessage(ready);
}

interface Args {
  S: number;
  B: number | null;
  W: number;
  dataset: string;
  perStrategy: boolean;
}

function die(msg: string): never {
  process.stderr.write(msg + "\n");
  process.exit(1);
}

function parseArgs(argv: string[]): Args {
  const a: Args = { S: 48, B: null, W: 0, dataset: "default", perStrategy: false };
  const num = (i: number, name: string): number => {
    const v = Number.parseInt(argv[i + 1] ?? "", 10);
    if (!Number.isFinite(v) || v < 0) die("bad value for " + name);
    return v;
  };
  for (let i = 0; i < argv.length; i++) {
    switch (argv[i]) {
      case "--strategies": a.S = num(i, "--strategies"); i++; break;
      case "--bars": a.B = num(i, "--bars"); i++; break;
      case "--workers": a.W = num(i, "--workers"); i++; break;
      case "--dataset": a.dataset = argv[i + 1] ?? die("missing --dataset value"); i++; break;
      case "--per-strategy": a.perStrategy = true; break;
      default: die("unknown argument " + argv[i]);
    }
  }
  if (!DATASETS.includes(a.dataset)) die("unknown dataset " + a.dataset);
  return a;
}

function defaultBars(dataset: string): number {
  if (dataset === "long") return 2_000_000;
  if (dataset === "default") return 150_000;
  return 5000;
}

async function runParallel(
  S: number, W: number, ds: Dataset, ints: Int32Array, flts: Float64Array,
): Promise<{ spawnNs: bigint; computeNs: bigint }> {
  const counter = new Int32Array(new SharedArrayBuffer(4));
  const init: WorkerInit = {
    S, high: ds.high, low: ds.low, close: ds.close, volume: ds.volume, counter, ints, flts,
  };
  const script = fileURLToPath(import.meta.url);

  const tSpawn0 = process.hrtime.bigint();
  const workers: Worker[] = [];
  const readyPromises: Promise<void>[] = [];
  const donePromises: Promise<void>[] = [];
  for (let w = 0; w < W; w++) {
    const worker = new Worker(script, { workerData: init });
    workers.push(worker);
    let resolveReady!: () => void;
    let resolveDone!: () => void;
    readyPromises.push(new Promise<void>((r) => { resolveReady = r; }));
    donePromises.push(new Promise<void>((r) => { resolveDone = r; }));
    worker.on("message", (m: FromWorker) => {
      if (m.kind === "ready") resolveReady();
      else if (m.kind === "done") resolveDone();
    });
    worker.on("error", (e: Error) => die("worker error: " + (e.stack ?? String(e))));
    worker.on("exit", (code: number) => { if (code !== 0) die("worker exited with " + code); });
  }
  await Promise.all(readyPromises);
  const tSpawn1 = process.hrtime.bigint();

  const go: ToWorker = { kind: "go" };
  for (const w of workers) w.postMessage(go);
  await Promise.all(donePromises);
  const tDone = process.hrtime.bigint();
  return { spawnNs: tSpawn1 - tSpawn0, computeNs: tDone - tSpawn1 };
}

async function main(): Promise<void> {
  const args = parseArgs(process.argv.slice(2));
  const S = args.S;
  const B = args.B ?? defaultBars(args.dataset);
  const W = args.W;
  if (B < 1) die("--bars must be >= 1");

  const tGen0 = process.hrtime.bigint();
  const ds = allocDataset(B, W > 0); // SharedArrayBuffer-backed only when workers share it
  genDataset(args.dataset, B, ds);
  const genNs = process.hrtime.bigint() - tGen0;

  const ints = W > 0 ? new Int32Array(new SharedArrayBuffer(12 * S)) : new Int32Array(3 * S);
  const flts = W > 0 ? new Float64Array(new SharedArrayBuffer(16 * S)) : new Float64Array(2 * S);

  let spawnNs = 0n;
  let computeNs: bigint;
  if (W === 0) {
    const t0 = process.hrtime.bigint();
    runAllSequential(S, ds, ints, flts);
    computeNs = process.hrtime.bigint() - t0;
  } else {
    ({ spawnNs, computeNs } = await runParallel(S, W, ds, ints, flts));
  }

  const { agg, per } = aggregate(S, ints, flts);
  const out: Record<string, unknown> = {
    lang: "typescript",
    strategies: S,
    bars: B,
    workers: W,
    dataset: args.dataset,
    gen_ns: Number(genNs),
    spawn_ns: Number(spawnNs),
    compute_ns: Number(computeNs),
    total_ns: 0,
    ...agg,
  };
  if (args.perStrategy) out.per_strategy = per;
  out.total_ns = Number(process.hrtime.bigint() - T_MAIN);
  process.stdout.write(JSON.stringify(out) + "\n");
}

if (isMainThread) {
  main().catch((e: unknown) => die(String(e instanceof Error ? e.stack : e)));
} else {
  workerMain();
}
