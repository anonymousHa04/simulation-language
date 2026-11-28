// Wire helpers for the SimWorker contract (proto/bench.proto): protobuf via ts-proto static codegen,
// plus the http-json mapping (snake_case field names, as in the proto).
import { BinaryWriter } from "@bufbuild/protobuf/wire";
import { JobRequest, JobResponse, type StrategyResult } from "./gen/bench.js";
import type { Arrays } from "./pool.js";

export interface RunHeader { jobId: number; start: number; count: number; bars: number; dataset: string; shipData: boolean }

/** Protobuf JobRequest with every scalar field set and no arrays. */
export function encodeHeaderPb(h: RunHeader): Uint8Array {
  return JobRequest.encode({
    jobId: h.jobId, strategyStart: h.start, strategyCount: h.count, bars: h.bars, dataset: h.dataset,
    shipData: h.shipData, high: [], low: [], close: [], volume: [],
  }).finish();
}

/**
 * Encodes fields 7..10 (packed high/low/close/volume) once per dataset. Packed doubles are length-delimited
 * raw little-endian float64s, so the Float64Array bytes are copied verbatim. Concatenating two encoded
 * messages is a valid protobuf message (fields merge), so a task request is header + this cached blob.
 */
export function encodeArraysPb(a: Arrays): Uint8Array {
  const w = new BinaryWriter();
  const raw = (x: Float64Array): Uint8Array => new Uint8Array(x.buffer, x.byteOffset, x.byteLength);
  w.uint32(58).bytes(raw(a.high));
  w.uint32(66).bytes(raw(a.low));
  w.uint32(74).bytes(raw(a.close));
  w.uint32(82).fork();
  for (let i = 0; i < a.volume.length; i++) w.uint32(a.volume[i]);
  w.join();
  return w.finish();
}

export function headerJson(h: RunHeader): string {
  return `{"job_id":${h.jobId},"strategy_start":${h.start},"strategy_count":${h.count},"bars":${h.bars},` +
    `"dataset":${JSON.stringify(h.dataset)},"ship_data":${h.shipData}`;
}

/** `"high":[...],"low":[...],"close":[...],"volume":[...]`, built once per dataset. */
export function arraysJson(a: Arrays): string {
  const f = (x: ArrayLike<number>): string => {
    const parts = new Array<string>(x.length);
    // shortest round-trip text; NaN (dataset "missing") has no JSON form and is sent as null
    for (let i = 0; i < x.length; i++) { const v = x[i]; parts[i] = v === v ? String(v) : "null"; }
    return "[" + parts.join(",") + "]";
  };
  return `"high":${f(a.high)},"low":${f(a.low)},"close":${f(a.close)},"volume":${f(a.volume)}`;
}

export function requestJson(h: RunHeader, arrays: string | null): string {
  return headerJson(h) + (arrays === null ? "" : "," + arrays) + "}";
}

// ---------- JSON decoding (tolerant: uint64 may be a number or a decimal string; snake or camel case) ----------
type Obj = Record<string, unknown>;
const num = (v: unknown, what: string): number => {
  if (typeof v === "number") return v;
  if (typeof v === "string" && v.length > 0 && Number.isFinite(Number(v))) return Number(v);
  if (v === undefined || v === null) return 0; // proto3 JSON omits default values
  throw new Error("bad " + what);
};
const pick = (o: Obj, snake: string, camel: string): unknown => (o[snake] !== undefined ? o[snake] : o[camel]);

export function decodeResponseJson(text: string): JobResponse {
  const o = JSON.parse(text) as unknown;
  if (typeof o !== "object" || o === null) throw new Error("bad JobResponse JSON");
  const r = o as Obj;
  const resultsRaw = r.results ?? [];
  if (!Array.isArray(resultsRaw)) throw new Error("bad results");
  const results: StrategyResult[] = resultsRaw.map((x: unknown) => {
    const e = x as Obj;
    return {
      s: num(e.s, "s"), trades: num(e.trades, "trades"), wins: num(e.wins, "wins"), losses: num(e.losses, "losses"),
      finalEquity: num(pick(e, "final_equity", "finalEquity"), "final_equity"),
      maxDd: num(pick(e, "max_dd", "maxDd"), "max_dd"),
    };
  });
  return {
    jobId: num(pick(r, "job_id", "jobId"), "job_id"), results,
    computeNs: num(pick(r, "compute_ns", "computeNs"), "compute_ns"),
    decodeNs: num(pick(r, "decode_ns", "decodeNs"), "decode_ns"),
  };
}

export interface JsonJobRequest extends RunHeader { arrays: Arrays | null }

export function decodeRequestJson(text: string): JsonJobRequest {
  const o = JSON.parse(text) as Obj;
  const arr = (k: string): number[] => {
    const v = o[k];
    if (v === undefined) return [];
    if (!Array.isArray(v)) throw new Error("bad " + k);
    return v as number[];
  };
  const shipData = pick(o, "ship_data", "shipData") === true;
  const high = arr("high");
  return {
    jobId: num(pick(o, "job_id", "jobId"), "job_id"),
    start: num(pick(o, "strategy_start", "strategyStart"), "strategy_start"),
    count: num(pick(o, "strategy_count", "strategyCount"), "strategy_count"),
    bars: num(o.bars, "bars"),
    dataset: typeof o.dataset === "string" && o.dataset !== "" ? o.dataset : "default",
    shipData,
    arrays: shipData && high.length > 0
      ? {
        high: Float64Array.from(high), low: Float64Array.from(arr("low")),
        close: Float64Array.from(arr("close"), (v: number | null) => (v === null ? NaN : v)),
        volume: Uint32Array.from(arr("volume")),
      }
      : null,
  };
}

export function responseJson(r: JobResponse): string {
  const parts = r.results.map((e) =>
    `{"s":${e.s},"trades":${e.trades},"wins":${e.wins},"losses":${e.losses},"final_equity":${e.finalEquity},"max_dd":${e.maxDd}}`);
  return `{"job_id":${r.jobId},"results":[${parts.join(",")}],"compute_ns":${r.computeNs},"decode_ns":${r.decodeNs}}`;
}

export { JobRequest, JobResponse };

// ---------- uds framing: u32 big-endian length, then 1 type byte (1=Run, 2=Echo), then protobuf ----------
// The length counts the bytes that follow it (type byte + protobuf). SPEC 6.1 leaves this open; see NOTES.md.
export const UDS_RUN = 1;
export const UDS_ECHO = 2;
/** Error reply (worker extension, as in the Rust simworker): payload is a UTF-8 message. */
export const UDS_ERROR = 255;
export const UDS_LEN_INCLUDES_TYPE = true;

export function udsFrame(type: number, payload: Uint8Array): Buffer {
  const head = Buffer.allocUnsafe(5);
  head.writeUInt32BE(payload.length + (UDS_LEN_INCLUDES_TYPE ? 1 : 0), 0);
  head[4] = type;
  return Buffer.concat([head, payload]);
}

/** Incremental frame parser for a byte stream. */
export class UdsParser {
  private buf: Buffer = Buffer.alloc(0);
  constructor(private readonly onFrame: (type: number, payload: Buffer) => void) {}
  push(chunk: Buffer): void {
    this.buf = this.buf.length === 0 ? chunk : Buffer.concat([this.buf, chunk]);
    for (;;) {
      if (this.buf.length < 5) return;
      const len = this.buf.readUInt32BE(0);
      const payloadLen = UDS_LEN_INCLUDES_TYPE ? len - 1 : len;
      const total = 5 + payloadLen;
      if (this.buf.length < total) return;
      const type = this.buf[4];
      const payload = this.buf.subarray(5, total);
      this.buf = this.buf.subarray(total);
      this.onFrame(type, payload);
    }
  }
}
