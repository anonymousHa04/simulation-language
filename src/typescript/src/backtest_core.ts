// Backtest kernel (SPEC.md section 2), shared by v1bench trading_seq and the V2 backtest program.
import { XorShift32, bits, fmtFixed, fnv1a32 } from "./common.js";

const FAST: readonly number[] = [5, 8, 12, 16, 20, 26];
const SLOW: readonly number[] = [30, 50, 80, 120, 160, 200, 250, 300];
const TH: readonly number[] = [0.0, 0.0005, 0.001, 0.002];
export const FEE = 0.0005;
export const SLIP = 0.0002;
const CASH0 = 100000.0;

export interface Dataset {
  open: Float64Array;
  high: Float64Array;
  low: Float64Array;
  close: Float64Array;
  volume: Uint32Array;
}

export interface StratResult {
  s: number;
  trades: number;
  wins: number;
  losses: number;
  finalEquity: number;
  maxDd: number;
}

export const DATASETS: readonly string[] = [
  "default", "long", "extreme", "zero_volume", "missing", "flat", "losing", "uptrend", "downtrend",
];

/** Allocates the five arrays, optionally backed by SharedArrayBuffers (for worker_threads). */
export function allocDataset(B: number, shared: boolean): Dataset {
  const f = (): Float64Array =>
    shared ? new Float64Array(new SharedArrayBuffer(B * 8)) : new Float64Array(B);
  const volume = shared ? new Uint32Array(new SharedArrayBuffer(B * 4)) : new Uint32Array(B);
  return { open: f(), high: f(), low: f(), close: f(), volume };
}

function genDefault(ds: Dataset, B: number, extreme: boolean): void {
  const r = new XorShift32(12345);
  const { open, high, low, close, volume } = ds;
  let price = 100.0;
  for (let i = 0; i < B; i++) {
    const u1 = r.f64();
    const u2 = r.f64();
    const u3 = r.f64();
    const vint = r.next();
    let vol: number;
    if (extreme) vol = 0.04;
    else vol = Math.trunc(i / 5000) % 2 === 0 ? 0.01 : 0.02;
    let ret = (u1 - 0.5) * vol;
    if (extreme && i % 1000 === 999) ret = ret * 12.5;
    const o = price;
    const c = o * (1.0 + ret);
    const h = (o > c ? o : c) * (1.0 + u2 * 0.005);
    const l = (o < c ? o : c) * (1.0 - u3 * 0.005);
    open[i] = o;
    high[i] = h;
    low[i] = l;
    close[i] = c;
    volume[i] = (vint % 1000000) + 1000;
    price = c;
  }
}

/** Fills `ds` (length B) with the named dataset of SPEC 2.1/2.2. Throws on unknown name. */
export function genDataset(name: string, B: number, ds: Dataset): void {
  const { open, high, low, close, volume } = ds;
  switch (name) {
    case "default":
    case "long":
      genDefault(ds, B, false);
      return;
    case "extreme":
      genDefault(ds, B, true);
      return;
    case "zero_volume":
      genDefault(ds, B, false);
      volume.fill(0);
      return;
    case "missing":
      genDefault(ds, B, false);
      for (let i = 0; i < B; i++) if (i % 97 === 50) close[i] = NaN;
      return;
    case "flat":
      open.fill(100.0);
      high.fill(100.0);
      low.fill(100.0);
      close.fill(100.0);
      volume.fill(1000);
      return;
    case "losing": {
      const LV = [100.0, 101.0, 99.0];
      let prev = 100.0;
      for (let i = 0; i < B; i++) {
        const c = LV[Math.trunc(i / 400) % 3];
        const o = prev;
        open[i] = o;
        close[i] = c;
        high[i] = (o > c ? o : c) + 0.01;
        low[i] = (o < c ? o : c) - 0.01;
        volume[i] = 1000;
        prev = c;
      }
      return;
    }
    case "uptrend":
    case "downtrend": {
      const up = name === "uptrend";
      let prev = up ? 100.0 : 200.0;
      for (let i = 0; i < B; i++) {
        const c = up ? 100.0 + 0.01 * i : 200.0 - 0.01 * i;
        const o = prev;
        open[i] = o;
        close[i] = c;
        if (up) {
          high[i] = c + 0.05;
          low[i] = o - 0.05;
        } else {
          high[i] = o + 0.05;
          low[i] = c - 0.05;
        }
        volume[i] = 1000;
        prev = c;
      }
      return;
    }
    default:
      throw new Error("unknown dataset " + name);
  }
}

/**
 * Runs strategy s. Writes trades/wins/losses into iout[0..2] and final_equity/max_dd into
 * fout[0..1] (output arrays avoid allocating a result object in the hot path and let workers
 * write straight into shared result buffers).
 */
export function runStrategyInto(
  s: number,
  high: Float64Array,
  low: Float64Array,
  close: Float64Array,
  volume: Uint32Array,
  iout: Int32Array,
  ioff: number,
  fout: Float64Array,
  foff: number,
): void {
  runKernelInto(
    FAST[s % 6], SLOW[Math.trunc(s / 6) % 8], TH[Math.trunc(s / 48) % 4],
    high, low, close, volume, iout, ioff, fout, foff,
  );
}

/** SPEC 2.4 with explicit parameters (used directly by the HTTP /backtest endpoint). */
export function runKernelInto(
  fast: number,
  slow: number,
  th: number,
  high: Float64Array,
  low: Float64Array,
  close: Float64Array,
  volume: Uint32Array,
  iout: Int32Array,
  ioff: number,
  fout: Float64Array,
  foff: number,
): void {
  const af = 2.0 / (fast + 1.0);
  const as = 2.0 / (slow + 1.0);
  const B = close.length;
  let emaF = close[0];
  let emaS = close[0];
  let rngEma = high[0] - low[0];
  let cash = CASH0;
  let qty = 0; // integral share count, exact in a double (< 2^53)
  let entryCost = 0.0;
  let last = close[0];
  let peak = CASH0;
  let maxDd = 0.0;
  let trades = 0;
  let wins = 0;
  let losses = 0;
  for (let i = 1; i < B; i++) {
    const c = close[i];
    if (c !== c) continue; // NaN: missing bar
    emaF = emaF + af * (c - emaF);
    emaS = emaS + as * (c - emaS);
    rngEma = rngEma + as * ((high[i] - low[i]) - rngEma);
    last = c;
    if (i >= slow) {
      const diff = (emaF - emaS) / emaS;
      if (qty === 0) {
        if (diff > th && volume[i] > 0 && rngEma / c < 0.02) {
          const fill = c * (1.0 + SLIP);
          const q = Math.floor((cash * 0.95) / (fill * (1.0 + FEE)));
          if (q > 0) {
            const cost = q * fill;
            const fee = cost * FEE;
            cash = cash - cost - fee;
            qty = q;
            entryCost = cost + fee;
            trades++;
          }
        }
      } else if (diff < -th) {
        const fill = c * (1.0 - SLIP);
        const proceeds = qty * fill;
        const fee = proceeds * FEE;
        cash = cash + proceeds - fee;
        const pnl = (proceeds - fee) - entryCost;
        if (pnl > 0) wins++;
        else losses++;
        qty = 0;
        trades++;
      }
    }
    const equity = cash + qty * c;
    if (equity > peak) peak = equity;
    const dd = (peak - equity) / peak;
    if (dd > maxDd) maxDd = dd;
  }
  if (qty > 0) {
    const fill = last * (1.0 - SLIP);
    const proceeds = qty * fill;
    const fee = proceeds * FEE;
    cash = cash + proceeds - fee;
    const pnl = (proceeds - fee) - entryCost;
    if (pnl > 0) wins++;
    else losses++;
    qty = 0;
    trades++;
  }
  iout[ioff] = trades;
  iout[ioff + 1] = wins;
  iout[ioff + 2] = losses;
  fout[foff] = cash;
  fout[foff + 1] = maxDd;
}

export interface Aggregate {
  total_trades: number;
  sum_equity: string;
  sum_equity_bits: string;
  strategies_hash: number;
}

export interface PerStrategyJson {
  s: number;
  trades: number;
  wins: number;
  losses: number;
  final_equity: string;
  final_equity_bits: string;
  max_dd: string;
  max_dd_bits: string;
}

/** SPEC 2.5. `ints` holds 3 ints per strategy, `flts` 2 doubles per strategy, indexed by s. */
export function aggregate(
  S: number,
  ints: Int32Array,
  flts: Float64Array,
): { agg: Aggregate; per: PerStrategyJson[] } {
  let totalTrades = 0;
  let sumEq = 0.0;
  let text = "";
  const per: PerStrategyJson[] = [];
  for (let s = 0; s < S; s++) {
    const trades = ints[3 * s];
    const wins = ints[3 * s + 1];
    const losses = ints[3 * s + 2];
    const eq = flts[2 * s];
    const dd = flts[2 * s + 1];
    totalTrades += trades;
    sumEq = sumEq + eq;
    const eqS = fmtFixed(eq, 6);
    const ddS = fmtFixed(dd, 9);
    text += `${s}:${trades}:${wins}:${losses}:${eqS}:${ddS};`;
    per.push({
      s, trades, wins, losses,
      final_equity: eqS, final_equity_bits: bits(eq),
      max_dd: ddS, max_dd_bits: bits(dd),
    });
  }
  const h = fnv1a32(Buffer.from(text, "ascii"));
  return {
    agg: {
      total_trades: totalTrades,
      sum_equity: fmtFixed(sumEq, 6),
      sum_equity_bits: bits(sumEq),
      strategies_hash: h,
    },
    per,
  };
}

/** Sequential run of strategies 0..S-1 in the calling thread. */
export function runAllSequential(S: number, ds: Dataset, ints: Int32Array, flts: Float64Array): void {
  for (let s = 0; s < S; s++) {
    runStrategyInto(s, ds.high, ds.low, ds.close, ds.volume, ints, 3 * s, flts, 2 * s);
  }
}
