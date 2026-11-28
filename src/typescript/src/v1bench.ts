// V1 single-process baseline workloads (SPEC.md section 1).
import { PerformanceObserver } from "node:perf_hooks";
import { setImmediate as setImmediateP } from "node:timers/promises";
import { XorShift32, bits, fmtFixed, fnv1a32 } from "./common.js";
import { allocDataset, genDataset, runAllSequential, aggregate } from "./backtest_core.js";

type Result = Record<string, number | string>;
type Params = Record<string, number>;

function wNoop(): Result {
  return {};
}

function wIntArith(p: Params): Result {
  const N = p.N;
  let x = 1;
  let acc = 0;
  for (let i = 0; i < N; i++) {
    x = (Math.imul(x, 1664525) + 1013904223) >>> 0;
    acc = (acc + (x % 1000003)) >>> 0;
    acc = (acc ^ (x >>> 11)) >>> 0;
  }
  return { acc };
}

function wFloatArith(p: Params): Result {
  const N = p.N;
  let s = 0.0;
  let y = 1.0;
  for (let i = 0; i < N; i++) {
    const d = i + 1.0;
    s = s + Math.sqrt(d) / (d + 0.5);
    y = y * 0.999999 + 1.0 / d;
  }
  return { s: fmtFixed(s, 6), s_bits: bits(s), y: fmtFixed(y, 6), y_bits: bits(y) };
}

function wMatmul(p: Params): Result {
  const n = p.n;
  const A = new Float64Array(n * n);
  const B = new Float64Array(n * n);
  const C = new Float64Array(n * n);
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < n; j++) {
      A[i * n + j] = ((i * 7 + j * 3) % 101) / 101.0 - 0.5;
      B[i * n + j] = ((i * 5 + j * 11) % 103) / 103.0 - 0.5;
    }
  }
  for (let i = 0; i < n; i++) {
    const row = i * n;
    for (let k = 0; k < n; k++) {
      const a = A[row + k];
      const kb = k * n;
      for (let j = 0; j < n; j++) {
        C[row + j] = C[row + j] + a * B[kb + j];
      }
    }
  }
  let sum = 0.0;
  for (let idx = 0; idx < n * n; idx++) sum = sum + C[idx];
  return { sum: fmtFixed(sum, 6), sum_bits: bits(sum), c00: fmtFixed(C[0], 6), c00_bits: bits(C[0]) };
}

function wMemSeq(p: Params): Result {
  const M = p.M;
  const passes = p.passes;
  const r = new XorShift32(2463534242);
  const arr = new Uint32Array(M);
  for (let i = 0; i < M; i++) arr[i] = r.next();
  let acc = 0;
  for (let ps = 0; ps < passes; ps++) {
    for (let i = 0; i < M; i++) acc = (acc + arr[i]) >>> 0;
  }
  return { acc };
}

function wMemRandom(p: Params): Result {
  const M = p.M;
  const steps = p.steps;
  const r = new XorShift32(88675123);
  const perm = new Uint32Array(M);
  for (let i = 0; i < M; i++) perm[i] = i;
  for (let i = M - 1; i >= 1; i--) {
    const j = r.next() % i;
    const t = perm[i];
    perm[i] = perm[j];
    perm[j] = t;
  }
  let pp = 0;
  let acc = 0;
  for (let s = 0; s < steps; s++) {
    pp = perm[pp];
    acc = (Math.imul(acc, 31) + pp) >>> 0;
  }
  return { acc, p: pp };
}

function sortedChecksum(data: Uint32Array): Result {
  let acc = 0;
  for (let i = 0; i < data.length; i++) acc = (acc + ((data[i] ^ i) >>> 0)) >>> 0;
  return { acc, first: data[0], last: data[data.length - 1] };
}

function wSortStd(p: Params): Result {
  const N = p.N;
  const r = new XorShift32(42);
  const data = new Uint32Array(N);
  for (let i = 0; i < N; i++) data[i] = r.next();
  data.sort(); // TypedArray sort: numeric ascending
  return sortedChecksum(data);
}

function wHashmap(p: Params): Result {
  const K = p.K;
  const keyspace = p.keyspace;
  const r = new XorShift32(7);
  const m = new Map<number, number>();
  for (let i = 0; i < K; i++) m.set(r.next() % keyspace, i);
  const size1 = m.size;
  let hits = 0;
  let acc = 0;
  for (let i = 0; i < K; i++) {
    const k = r.next() % keyspace;
    const v = m.get(k);
    if (v !== undefined) {
      hits++;
      acc = (acc + v) >>> 0;
    }
  }
  let deleted = 0;
  for (let i = 0; i < K; i++) {
    if (m.delete(r.next() % keyspace)) deleted++;
  }
  return { size1, hits, acc, deleted, size2: m.size };
}

function wMergeSort(p: Params): Result {
  const N = p.N;
  const r = new XorShift32(99);
  let a = new Uint32Array(N);
  let b = new Uint32Array(N);
  for (let i = 0; i < N; i++) a[i] = r.next();
  let width = 1;
  while (width < N) {
    for (let lo = 0; lo < N; lo += 2 * width) {
      const mid = Math.min(lo + width, N);
      const hi = Math.min(lo + 2 * width, N);
      let i = lo;
      let j = mid;
      let k = lo;
      while (i < mid && j < hi) {
        const ai = a[i];
        const aj = a[j];
        if (ai <= aj) {
          b[k] = ai;
          i++;
        } else {
          b[k] = aj;
          j++;
        }
        k++;
      }
      while (i < mid) b[k++] = a[i++];
      while (j < hi) b[k++] = a[j++];
    }
    const t = a;
    a = b;
    b = t;
    width *= 2;
  }
  return sortedChecksum(a);
}

function wBinarySearch(p: Params): Result {
  const N = p.N;
  const Q = p.Q;
  const r = new XorShift32(12345);
  const A = new Uint32Array(N);
  A[0] = 0;
  for (let i = 1; i < N; i++) A[i] = A[i - 1] + 1 + (r.next() % 8);
  const maxv = A[N - 1];
  let found = 0;
  let acc = 0;
  for (let q = 0; q < Q; q++) {
    const t = r.next() % (maxv + 1);
    let lo = 0;
    let hi = N;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (A[mid] < t) lo = mid + 1;
      else hi = mid;
    }
    if (lo < N && A[lo] === t) found++;
    acc = (acc + lo) >>> 0;
  }
  return { found, acc };
}

function wHashing(p: Params): Result {
  const B = p.B;
  const buf = new Uint8Array(B);
  for (let j = 0; j < B; j++) buf[j] = (Math.imul(j, 31) + (j >>> 8)) & 0xff;
  const full = fnv1a32(buf);
  let x = 0;
  for (let off = 0; off < B; off += 64) {
    let h = 2166136261;
    const end = off + 64;
    for (let q = off; q < end; q++) h = Math.imul(h ^ buf[q], 16777619) >>> 0;
    x = (Math.imul(x, 31) + h) >>> 0;
  }
  return { full, chunks_mix: x };
}

function wLcsDp(p: Params): Result {
  const L = p.L;
  const r = new XorShift32(2024);
  const a = new Int32Array(L);
  const b = new Int32Array(L);
  for (let i = 0; i < L; i++) a[i] = r.next() % 4;
  for (let i = 0; i < L; i++) b[i] = r.next() % 4;
  let prev = new Int32Array(L + 1);
  let cur = new Int32Array(L + 1);
  for (let i = 1; i <= L; i++) {
    const ai = a[i - 1];
    for (let j = 1; j <= L; j++) {
      if (ai === b[j - 1]) cur[j] = prev[j - 1] + 1;
      else {
        const up = prev[j];
        const left = cur[j - 1];
        cur[j] = up > left ? up : left;
      }
    }
    const t = prev;
    prev = cur;
    cur = t;
  }
  return { lcs: prev[L] };
}

function wBfs(p: Params): Result {
  const V = p.V;
  const E = p.E;
  const r = new XorShift32(31337);
  const us = new Uint32Array(E);
  const vs = new Uint32Array(E);
  const deg = new Int32Array(V);
  for (let e = 0; e < E; e++) {
    const u = r.next() % V;
    const v = r.next() % V;
    us[e] = u;
    vs[e] = v;
    deg[u]++;
  }
  const off = new Int32Array(V + 1);
  for (let i = 0; i < V; i++) off[i + 1] = off[i] + deg[i];
  const pos = off.slice(0, V);
  const adj = new Uint32Array(E);
  for (let e = 0; e < E; e++) {
    const u = us[e];
    adj[pos[u]++] = vs[e];
  }
  const dist = new Int32Array(V).fill(-1);
  dist[0] = 0;
  const queue = new Int32Array(V);
  let head = 0;
  let tail = 1;
  while (head < tail) {
    const u = queue[head++];
    const du = dist[u] + 1;
    const end = off[u + 1];
    for (let k = off[u]; k < end; k++) {
      const v = adj[k];
      if (dist[v] < 0) {
        dist[v] = du;
        queue[tail++] = v;
      }
    }
  }
  let reached = 0;
  let dsum = 0; // integral double, exact below 2^53
  let maxd = 0;
  for (let i = 0; i < V; i++) {
    const d = dist[i];
    if (d >= 0) {
      reached++;
      dsum += d;
      if (d > maxd) maxd = d;
    }
  }
  return { reached, dsum, maxd };
}

function wTradingSeq(p: Params): Result {
  const S = p.S;
  const B = p.bars;
  const ds = allocDataset(B, false);
  genDataset("default", B, ds);
  const ints = new Int32Array(3 * S);
  const flts = new Float64Array(2 * S);
  runAllSequential(S, ds, ints, flts);
  const { agg } = aggregate(S, ints, flts);
  return { ...agg };
}

interface Workload {
  fn: (p: Params) => Result;
  full: Params;
  test: Params;
}

const WORKLOADS: Record<string, Workload> = {
  noop: { fn: wNoop, full: {}, test: {} },
  int_arith: { fn: wIntArith, full: { N: 50_000_000 }, test: { N: 100_000 } },
  float_arith: { fn: wFloatArith, full: { N: 20_000_000 }, test: { N: 100_000 } },
  matmul: { fn: wMatmul, full: { n: 384 }, test: { n: 32 } },
  mem_seq: { fn: wMemSeq, full: { M: 16_777_216, passes: 4 }, test: { M: 65_536, passes: 4 } },
  mem_random: { fn: wMemRandom, full: { M: 16_777_216, steps: 16_777_216 }, test: { M: 65_536, steps: 65_536 } },
  sort_std: { fn: wSortStd, full: { N: 4_000_000 }, test: { N: 10_000 } },
  hashmap: { fn: wHashmap, full: { K: 2_000_000, keyspace: 4_000_000 }, test: { K: 10_000, keyspace: 20_000 } },
  merge_sort: { fn: wMergeSort, full: { N: 1_000_000 }, test: { N: 10_000 } },
  binary_search: { fn: wBinarySearch, full: { N: 4_000_000, Q: 2_000_000 }, test: { N: 10_000, Q: 5_000 } },
  hashing: { fn: wHashing, full: { B: 16_777_216 }, test: { B: 65_536 } },
  lcs_dp: { fn: wLcsDp, full: { L: 4000 }, test: { L: 200 } },
  bfs: { fn: wBfs, full: { V: 500_000, E: 3_000_000 }, test: { V: 2_000, E: 12_000 } },
  trading_seq: { fn: wTradingSeq, full: { S: 48, bars: 150_000 }, test: { S: 48, bars: 2_000 } },
};

async function main(): Promise<void> {
  const args = process.argv.slice(2);
  if (args.length === 0) {
    process.stderr.write("usage: v1bench <workload> [--iters K] [--test]\n");
    process.exit(1);
  }
  const wl = args[0];
  const test = args.includes("--test");
  let iters = 1;
  const ii = args.indexOf("--iters");
  if (ii >= 0) {
    iters = Number.parseInt(args[ii + 1] ?? "", 10);
    if (!(iters >= 1)) {
      process.stderr.write("bad --iters\n");
      process.exit(1);
    }
  }
  const w = WORKLOADS[wl];
  if (w === undefined) {
    process.stderr.write("unknown workload " + wl + "\n");
    process.exit(1);
  }
  const params = test ? w.test : w.full;

  let gcCount = 0;
  let gcPauseMs = 0;
  const obs = new PerformanceObserver((list) => {
    for (const e of list.getEntries()) {
      gcCount++;
      gcPauseMs += e.duration;
    }
  });
  obs.observe({ entryTypes: ["gc"] });

  const times: number[] = [];
  let resultJson: string | null = null;
  let result: Result = {};
  for (let it = 0; it < iters; it++) {
    const t0 = process.hrtime.bigint();
    const r = w.fn(params);
    const t1 = process.hrtime.bigint();
    times.push(Number(t1 - t0));
    const rj = JSON.stringify(r);
    if (resultJson !== null && rj !== resultJson) {
      process.stderr.write("checksum mismatch between iterations\n");
      process.exit(2);
    }
    resultJson = rj;
    result = r;
  }

  // GC entries are delivered asynchronously; yield to the event loop so pending observer
  // callbacks run, then drain anything still buffered.
  await setImmediateP();
  await setImmediateP();
  for (const e of obs.takeRecords()) {
    gcCount++;
    gcPauseMs += e.duration;
  }
  obs.disconnect();

  const out = {
    lang: "typescript",
    workload: wl,
    size: test ? "test" : "full",
    iters_ns: times,
    result,
    alloc_count: null,
    alloc_bytes: null,
    gc_count: gcCount,
    gc_pause_ns: Math.round(gcPauseMs * 1e6),
  };
  process.stdout.write(JSON.stringify(out) + "\n");
}

main().catch((e: unknown) => {
  process.stderr.write(String(e instanceof Error ? e.stack : e) + "\n");
  process.exit(1);
});
