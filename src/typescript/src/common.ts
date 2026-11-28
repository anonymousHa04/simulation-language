// Shared helpers (SPEC.md section 0): xorshift32 RNG, double formatting, FNV-1a.

export class XorShift32 {
  state: number;
  constructor(seed: number) {
    this.state = seed >>> 0;
  }
  next(): number {
    let x = this.state;
    x ^= x << 13;
    x ^= x >>> 17;
    x ^= x << 5;
    x = x >>> 0;
    this.state = x;
    return x;
  }
  f64(): number {
    return (this.next() >>> 8) / 16777216.0;
  }
}

const bitsView = new DataView(new ArrayBuffer(8));

/** Lowercase 16-digit hex of the IEEE-754 bit pattern ("%016x" of the u64). */
export function bits(d: number): string {
  bitsView.setFloat64(0, d);
  return bitsView.getBigUint64(0).toString(16).padStart(16, "0");
}

/**
 * printf("%.<f>f") semantics: correctly rounded, ties-to-even on the exact binary value
 * (matches C/Python). Number.prototype.toFixed is exact but breaks ties upward, so exact
 * ties (e.g. 0.0078125 at 6 digits) are detected via the exact expansion toFixed(100)
 * and corrected. Sign is handled explicitly so -0.0 prints as "-0.000000" like printf.
 */
export function fmtFixed(x: number, f: number): string {
  if (Number.isNaN(x)) return "nan";
  if (!Number.isFinite(x)) return x > 0 ? "inf" : "-inf";
  const neg = x < 0 || Object.is(x, -0);
  const a = Math.abs(x);
  let s: string;
  if (a >= 1e21) {
    // Not reachable for this benchmark's values; BigInt gives the exact integer part.
    s = BigInt(a).toString() + (f > 0 ? "." + "0".repeat(f) : "");
  } else {
    s = a.toFixed(f);
    const exact = a.toFixed(100);
    const dot = exact.indexOf(".");
    const tail = exact.slice(dot + 1 + f);
    if (tail.charCodeAt(0) === 53 /* '5' */ && /^50*$/.test(tail)) {
      // Exact tie: toFixed rounded up; round half to even instead.
      const trunc = exact.slice(0, f > 0 ? dot + 1 + f : dot);
      const lastDigit = trunc.charCodeAt(trunc.length - 1) - 48;
      if (lastDigit % 2 === 0) s = trunc;
    }
  }
  return neg ? "-" + s : s;
}

export function fnv1a32(data: Uint8Array): number {
  let h = 2166136261;
  for (let i = 0; i < data.length; i++) {
    h = Math.imul(h ^ data[i], 16777619) >>> 0;
  }
  return h;
}
