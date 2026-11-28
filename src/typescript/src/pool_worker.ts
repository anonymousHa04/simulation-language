// worker_threads entry for the persistent compute pool (src/pool.ts).
import { parentPort } from "node:worker_threads";
import { runStrategyInto } from "./backtest_core.js";
import type { PoolIn, PoolOut, Arrays } from "./pool.js";

const port = parentPort;
if (port === null) throw new Error("pool_worker must run inside worker_threads");

const datasets = new Map<string, Arrays>();

port.on("message", (m: PoolIn) => {
  if (m.kind === "ds") {
    datasets.set(m.key, m.arrays);
    return;
  }
  if (m.kind === "drop") {
    datasets.delete(m.key);
    return;
  }
  const a = m.inline ?? datasets.get(m.key);
  if (a === undefined) {
    const err: PoolOut = { kind: "err", id: m.id, message: "unknown dataset " + m.key };
    port.postMessage(err);
    return;
  }
  const ints = new Int32Array(3 * m.count);
  const flts = new Float64Array(2 * m.count);
  const t0 = process.hrtime.bigint();
  for (let k = 0; k < m.count; k++) {
    runStrategyInto(m.start + k, a.high, a.low, a.close, a.volume, ints, 3 * k, flts, 2 * k);
  }
  const computeNs = Number(process.hrtime.bigint() - t0);
  const out: PoolOut = { kind: "done", id: m.id, ints, flts, computeNs };
  port.postMessage(out, [ints.buffer, flts.buffer]);
});
