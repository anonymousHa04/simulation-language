// Persistent worker_threads compute pool, shared by httpserver POST /jobs (SPEC 6.3) and mockworker.
// Datasets are generated once per (dataset, bars) into SharedArrayBuffers and registered with every
// thread once. After that a task message carries only (key, start, count). Inline (shipped) arrays
// can also be passed per task; they are structured-cloned, i.e. copied, to the thread.
import { Worker } from "node:worker_threads";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import { allocDataset, genDataset } from "./backtest_core.js";

export interface Arrays { high: Float64Array; low: Float64Array; close: Float64Array; volume: Uint32Array }

export type PoolIn =
  | { kind: "ds"; key: string; arrays: Arrays }
  | { kind: "drop"; key: string }
  | { kind: "run"; id: number; key: string; inline: Arrays | null; start: number; count: number };

export type PoolOut =
  | { kind: "done"; id: number; ints: Int32Array; flts: Float64Array; computeNs: number }
  | { kind: "err"; id: number; message: string };

export interface ChunkResult { start: number; count: number; ints: Int32Array; flts: Float64Array; computeNs: number }

interface Pending {
  msg: Extract<PoolIn, { kind: "run" }>;
  resolve: (r: ChunkResult) => void;
  reject: (e: Error) => void;
}

export class ComputePool {
  private readonly threads: Worker[] = [];
  private readonly idle: Worker[] = [];
  private readonly queue: Pending[] = [];
  private readonly running = new Map<number, Pending>();
  private readonly busy = new Map<Worker, number>();
  private readonly datasets = new Map<string, Promise<Arrays>>();
  private nextId = 1;

  constructor(readonly size: number) {
    const script = join(dirname(fileURLToPath(import.meta.url)), "pool_worker.js");
    for (let i = 0; i < size; i++) {
      const w = new Worker(script);
      w.on("message", (m: PoolOut) => this.onMessage(w, m));
      w.on("error", (e: Error) => { process.stderr.write("pool thread error: " + e.message + "\n"); process.exit(1); });
      w.unref();
      this.threads.push(w);
      this.idle.push(w);
    }
  }

  /** Shared (SAB-backed) dataset for (name, bars), generated on first use and registered with all threads. */
  dataset(name: string, bars: number): Promise<Arrays> {
    const key = name + ":" + bars;
    let p = this.datasets.get(key);
    if (p === undefined) {
      const ds = allocDataset(bars, true);
      genDataset(name, bars, ds);
      const arrays: Arrays = { high: ds.high, low: ds.low, close: ds.close, volume: ds.volume };
      const msg: PoolIn = { kind: "ds", key, arrays };
      for (const w of this.threads) w.postMessage(msg);
      p = Promise.resolve(arrays);
      this.datasets.set(key, p);
    }
    return p;
  }

  /** Runs strategies [start, start+count) on the cached dataset `key` (name:bars) or on inline arrays. */
  run(name: string, bars: number, start: number, count: number, inline: Arrays | null): Promise<ChunkResult> {
    return new Promise<ChunkResult>((resolve, reject) => {
      const msg: PoolIn = { kind: "run", id: this.nextId++, key: name + ":" + bars, inline, start, count };
      this.queue.push({ msg, resolve, reject });
      this.pump();
    });
  }

  private pump(): void {
    while (this.idle.length > 0 && this.queue.length > 0) {
      const w = this.idle.pop()!;
      const p = this.queue.shift()!;
      this.running.set(p.msg.id, p);
      this.busy.set(w, p.msg.id);
      w.postMessage(p.msg);
    }
  }

  private onMessage(w: Worker, m: PoolOut): void {
    const p = this.running.get(m.id);
    this.running.delete(m.id);
    this.busy.delete(w);
    this.idle.push(w);
    if (p !== undefined) {
      if (m.kind === "done") {
        p.resolve({ start: p.msg.start, count: p.msg.count, ints: m.ints, flts: m.flts, computeNs: m.computeNs });
      } else {
        p.reject(new Error(m.message));
      }
    }
    this.pump();
  }
}
