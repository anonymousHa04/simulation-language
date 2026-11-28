// POST /jobs request validation, task splitting and aggregation (SPEC 6.2 / 6.3).
import { DATASETS, aggregate, type Aggregate } from "./backtest_core.js";

export interface JobSpec { strategies: number; bars: number; dataset: string; chunk: number; shipData: boolean }

export const MAX_STRATEGIES = 1_000_000;
export const MAX_BARS = 5_000_000;

const isInt = (v: unknown): v is number => typeof v === "number" && Number.isSafeInteger(v);
// keys whose number literal had a fraction/exponent (4.0, 4e0): JSON.parse makes them ints, so reject via source text
const fracReviver = (seen: Set<string>) => (key: string, value: unknown, context?: { source?: string }): unknown => {
  if (typeof value === "number" && context?.source !== undefined && /[.eE]/.test(context.source)) seen.add(key);
  return value;
};

/** Returns the validated spec or an error message. */
export function parseJobSpec(raw: string): JobSpec | string {
  let v: unknown;
  const frac = new Set<string>();
  try { v = JSON.parse(raw, fracReviver(frac)); } catch { return "malformed JSON"; }
  if (typeof v !== "object" || v === null || Array.isArray(v)) return "body must be a JSON object";
  const o = v as Record<string, unknown>;
  const { strategies, bars, chunk } = o;
  if (frac.has("strategies") || frac.has("bars") || frac.has("chunk")) return "strategies, bars and chunk must be ints";
  const dataset = o.dataset ?? "default";
  const ship = o.ship_data ?? false;
  if (!isInt(strategies) || strategies < 1 || strategies > MAX_STRATEGIES) return "strategies must be an int in 1..1000000";
  if (!isInt(bars) || bars < 1 || bars > MAX_BARS) return "bars must be an int in 1..5000000";
  if (!isInt(chunk) || chunk < 1) return "chunk must be an int >= 1";
  if (typeof dataset !== "string" || !DATASETS.includes(dataset)) return "unknown dataset";
  if (typeof ship !== "boolean") return "ship_data must be a boolean";
  return { strategies, bars, dataset, chunk, shipData: ship };
}

export interface TaskRange { index: number; start: number; count: number }

export function splitTasks(S: number, chunk: number): TaskRange[] {
  const out: TaskRange[] = [];
  for (let start = 0, i = 0; start < S; start += chunk, i++) out.push({ index: i, start, count: Math.min(chunk, S - start) });
  return out;
}

/** Collects per-strategy results by strategy index; aggregates per SPEC 2.5 in index order. */
export class ResultTable {
  readonly ints: Int32Array;
  readonly flts: Float64Array;
  private readonly seen: Uint8Array;
  private filled = 0;
  constructor(readonly S: number) {
    this.ints = new Int32Array(3 * S);
    this.flts = new Float64Array(2 * S);
    this.seen = new Uint8Array(S);
  }
  set(s: number, trades: number, wins: number, losses: number, eq: number, dd: number): void {
    if (!(s >= 0 && s < this.S)) throw new Error("result for strategy out of range: " + s);
    if (this.seen[s] === 0) { this.seen[s] = 1; this.filled++; }
    this.ints[3 * s] = trades; this.ints[3 * s + 1] = wins; this.ints[3 * s + 2] = losses;
    this.flts[2 * s] = eq; this.flts[2 * s + 1] = dd;
  }
  /** Copies a contiguous chunk computed by the local pool. */
  setChunk(start: number, count: number, ints: Int32Array, flts: Float64Array): void {
    for (let k = 0; k < count; k++) {
      this.set(start + k, ints[3 * k], ints[3 * k + 1], ints[3 * k + 2], flts[2 * k], flts[2 * k + 1]);
    }
  }
  complete(): boolean { return this.filled === this.S; }
  aggregate(): Aggregate { return aggregate(this.S, this.ints, this.flts).agg; }
}

export interface JobReply extends Aggregate {
  tasks: number; elapsed_ns: number; worker_compute_ns_sum: number; retries: number;
}
