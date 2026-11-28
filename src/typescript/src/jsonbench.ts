// V3 JSON benchmark `jsonbench` (SPEC.md section 5.3, expected/json/SCHEMA.md).
// Decoding: JSON.parse followed by hand-written validating type guards. The guard narrows the
// parsed `unknown` value to the typed interface; no copy is made. Encoding: JSON.stringify.
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { PerformanceObserver } from "node:perf_hooks";
import { setImmediate as setImmediateP } from "node:timers/promises";
import { fmtFixed } from "./common.js";

// ---------- typed structures ----------
interface Tick { seq: number; ts: number; sym: string; px: number; qty: number; side: "buy" | "sell"; venue: string }
interface Level { px: number; qty: number; orders: number }
interface BookSnapshot { sym: string; ts: number; seq: number; bids: Level[]; asks: Level[] }
interface Bar { t: number; o: number; h: number; l: number; c: number; v: number }
interface BarSeries { symbol: string; interval: string; bars: Bar[] }
interface Lot { px: number; qty: number; ts: number }
interface Greeks { delta: number; gamma: number; vega: number; theta: number }
interface Position { sym: string; qty: number; avg_px: number; lots: Lot[]; greeks: Greeks; tags: string[] }
interface Limits { max_notional: number; max_pos: number }
interface Account { id: string; currency: string; positions: Position[]; limits: Limits }
interface Flags { intraday: boolean; stale: boolean }
interface Meta { source: string; version: number; flags: Flags }
interface Portfolio { portfolio_id: string; as_of: number; accounts: Account[]; meta: Meta }

// ---------- validation (type guards) ----------
type Obj = Record<string, unknown>;
const isObj = (v: unknown): v is Obj => typeof v === "object" && v !== null && !Array.isArray(v);
const isInt = (v: unknown): v is number => typeof v === "number" && Number.isSafeInteger(v);
// "double": any JSON number (a double such as 45.0 may be written as an integer literal).
const isNum = (v: unknown): v is number => typeof v === "number" && Number.isFinite(v);
const isStr = (v: unknown): v is string => typeof v === "string";
const isBool = (v: unknown): v is boolean => typeof v === "boolean";
function isArrOf<T>(v: unknown, g: (x: unknown) => x is T): v is T[] {
  if (!Array.isArray(v)) return false;
  for (let i = 0; i < v.length; i++) if (!g(v[i])) return false;
  return true;
}

function isTick(v: unknown): v is Tick {
  return isObj(v) && isInt(v.seq) && isInt(v.ts) && isStr(v.sym) && isNum(v.px) && isInt(v.qty) &&
    (v.side === "buy" || v.side === "sell") && isStr(v.venue);
}
function isLevel(v: unknown): v is Level {
  return isObj(v) && isNum(v.px) && isInt(v.qty) && isInt(v.orders);
}
function isBook(v: unknown): v is BookSnapshot {
  return isObj(v) && isStr(v.sym) && isInt(v.ts) && isInt(v.seq) && isArrOf(v.bids, isLevel) && isArrOf(v.asks, isLevel);
}
function isBar(v: unknown): v is Bar {
  return isObj(v) && isInt(v.t) && isNum(v.o) && isNum(v.h) && isNum(v.l) && isNum(v.c) && isInt(v.v);
}
function isBarSeries(v: unknown): v is BarSeries {
  return isObj(v) && isStr(v.symbol) && isStr(v.interval) && isArrOf(v.bars, isBar);
}
function isLot(v: unknown): v is Lot {
  return isObj(v) && isNum(v.px) && isInt(v.qty) && isInt(v.ts);
}
function isGreeks(v: unknown): v is Greeks {
  return isObj(v) && isNum(v.delta) && isNum(v.gamma) && isNum(v.vega) && isNum(v.theta);
}
function isPosition(v: unknown): v is Position {
  return isObj(v) && isStr(v.sym) && isInt(v.qty) && isNum(v.avg_px) && isArrOf(v.lots, isLot) &&
    isGreeks(v.greeks) && isArrOf(v.tags, isStr);
}
function isLimits(v: unknown): v is Limits {
  return isObj(v) && isNum(v.max_notional) && isInt(v.max_pos);
}
function isAccount(v: unknown): v is Account {
  return isObj(v) && isStr(v.id) && isStr(v.currency) && isArrOf(v.positions, isPosition) && isLimits(v.limits);
}
function isMeta(v: unknown): v is Meta {
  return isObj(v) && isStr(v.source) && isInt(v.version) && isObj(v.flags) && isBool(v.flags.intraday) &&
    isBool(v.flags.stale);
}
function isPortfolio(v: unknown): v is Portfolio {
  return isObj(v) && isStr(v.portfolio_id) && isInt(v.as_of) && isArrOf(v.accounts, isAccount) && isMeta(v.meta);
}

// ---------- checksums ----------
const ckSmall = (d: Tick): string => `${d.seq}:${d.qty}:${fmtFixed(d.px, 6)}:${d.sym}:${d.side}`;
function ckMedium(d: BookSnapshot): string {
  let s = 0.0;
  let o = 0;
  for (const lv of d.bids) { s = s + lv.px * lv.qty; o += lv.orders; }
  for (const lv of d.asks) { s = s + lv.px * lv.qty; o += lv.orders; }
  return `${fmtFixed(s, 6)}:${o}`;
}
function ckLarge(d: BarSeries): string {
  let s = 0.0;
  let v = 0;
  for (const b of d.bars) { s = s + b.c; v += b.v; }
  return `${fmtFixed(s, 6)}:${v}`;
}
function ckNested(d: Portfolio): string {
  let s = 0.0;
  let n = 0;
  let dl = 0.0;
  for (const a of d.accounts) {
    for (const p of a.positions) {
      n++;
      dl = dl + p.greeks.delta;
      for (const lot of p.lots) s = s + lot.px * lot.qty;
    }
  }
  return `${fmtFixed(s, 6)}:${n}:${fmtFixed(dl, 6)}`;
}

interface DocSpec<T> { name: string; guard: (v: unknown) => v is T; checksum: (d: T) => string }

const MIN_NS = 1_000_000_000n;
const MAX_ITERS = 200_000;

function decode<T>(text: string, guard: (v: unknown) => v is T, name: string): T {
  const v: unknown = JSON.parse(text);
  if (!guard(v)) throw new Error("validation failed: " + name);
  return v;
}

interface DocResult {
  bytes: number; parse_ns_op: number; ser_ns_op: number; parse_mb_s: number; ser_mb_s: number; checksum: string;
}

let sink = 0; // defeats dead-code elimination of the timed loops

function benchDoc<T>(dir: string, spec: DocSpec<T>, test: boolean): DocResult {
  const text = readFileSync(join(dir, spec.name + ".json"), "utf8"); // not timed
  const bytes = Buffer.byteLength(text, "utf8");
  const doc = decode(text, spec.guard, spec.name);
  const checksum = spec.checksum(doc);

  // parse + validate
  let n = 0;
  let t0 = process.hrtime.bigint();
  let el = 0n;
  for (;;) {
    const d = decode(text, spec.guard, spec.name);
    sink ^= typeof d === "object" ? 1 : 0;
    n++;
    if (test) { if (n >= 3) { el = process.hrtime.bigint() - t0; break; } continue; }
    if (n >= MAX_ITERS) { el = process.hrtime.bigint() - t0; break; }
    if ((n & 15) === 0 || n < 16) {
      el = process.hrtime.bigint() - t0;
      if (el >= MIN_NS) break;
    }
  }
  const parseNs = Number(el) / n;

  // serialize the typed structure
  let m = 0;
  let outBytes = 0;
  t0 = process.hrtime.bigint();
  for (;;) {
    const s = JSON.stringify(doc);
    outBytes = s.length; // output is ASCII, so length == UTF-8 bytes
    sink ^= s.length;
    m++;
    if (test) { if (m >= 3) { el = process.hrtime.bigint() - t0; break; } continue; }
    if (m >= MAX_ITERS) { el = process.hrtime.bigint() - t0; break; }
    if ((m & 15) === 0 || m < 16) {
      el = process.hrtime.bigint() - t0;
      if (el >= MIN_NS) break;
    }
  }
  const serNs = Number(el) / m;
  // Round-trip sanity: the serialized text must decode to the same checksum.
  if (spec.checksum(decode(JSON.stringify(doc), spec.guard, spec.name)) !== checksum) {
    throw new Error("serialize round-trip mismatch: " + spec.name);
  }
  return {
    bytes,
    parse_ns_op: Math.round(parseNs),
    ser_ns_op: Math.round(serNs),
    parse_mb_s: Number((bytes / 1e6 / (parseNs / 1e9)).toFixed(3)),
    ser_mb_s: Number((outBytes / 1e6 / (serNs / 1e9)).toFixed(3)),
    checksum,
  };
}

interface StreamResult {
  lines: number; ns_total: number; msgs_per_s: number; count: number; rejected: number; sum_qty: number; vwap: string;
}

function benchStream(dir: string): StreamResult {
  const text = readFileSync(join(dir, "stream.ndjson"), "utf8"); // loading is not timed
  const t0 = process.hrtime.bigint();
  let lines = 0;
  let count = 0;
  let rejected = 0;
  let sumQty = 0;
  let num = 0.0;
  let start = 0;
  const len = text.length;
  while (start < len) {
    let nl = text.indexOf("\n", start);
    if (nl < 0) nl = len;
    if (nl > start) {
      lines++;
      let v: unknown;
      try { v = JSON.parse(text.slice(start, nl)); } catch { v = undefined; }
      if (isTick(v)) {
        count++;
        sumQty += v.qty;
        num = num + v.px * v.qty;
      } else {
        rejected++;
      }
    }
    start = nl + 1;
  }
  const ns = Number(process.hrtime.bigint() - t0);
  return {
    lines, ns_total: ns, msgs_per_s: Math.round(lines / (ns / 1e9)), count, rejected, sum_qty: sumQty,
    vwap: fmtFixed(num / sumQty, 6),
  };
}

async function main(): Promise<void> {
  const args = process.argv.slice(2);
  const test = args.includes("--test");
  let dir = join(dirname(fileURLToPath(import.meta.url)), "..", "..", "..", "expected", "json");
  const di = args.indexOf("--dir");
  if (di >= 0 && args[di + 1] !== undefined) dir = args[di + 1];

  let gcCount = 0;
  let gcMs = 0;
  const obs = new PerformanceObserver((list) => {
    for (const e of list.getEntries()) { gcCount++; gcMs += e.duration; }
  });
  obs.observe({ entryTypes: ["gc"] });

  const docs: Record<string, DocResult> = {
    small: benchDoc(dir, { name: "small", guard: isTick, checksum: ckSmall }, test),
    medium: benchDoc(dir, { name: "medium", guard: isBook, checksum: ckMedium }, test),
    large: benchDoc(dir, { name: "large", guard: isBarSeries, checksum: ckLarge }, test),
    nested: benchDoc(dir, { name: "nested", guard: isPortfolio, checksum: ckNested }, test),
  };
  const stream = benchStream(dir);

  await setImmediateP();
  await setImmediateP();
  for (const e of obs.takeRecords()) { gcCount++; gcMs += e.duration; }
  obs.disconnect();

  const out = {
    lang: "typescript",
    docs,
    stream,
    alloc_count: null,
    alloc_bytes: null,
    gc_count: gcCount,
    gc_pause_ns: Math.round(gcMs * 1e6),
    _sink: sink & 1,
  };
  process.stdout.write(JSON.stringify(out) + "\n");
}

main().catch((e: unknown) => {
  process.stderr.write(String(e instanceof Error ? e.stack : e) + "\n");
  process.exit(1);
});
