# TypeScript (Node.js) implementation

## Toolchain
* Runtime: Node.js v24.11.1 (V8 JIT). **What runs is the JavaScript emitted by `tsc`**; TypeScript types
  are erased at compile time and have no runtime effect. Performance numbers are therefore V8 numbers.
* Compiler: TypeScript 7.0.2 (the native Go port of `tsc`), pinned exactly in `package.json` together
  with `@types/node` 24.19.4; `package-lock.json` is committed. `build.sh` runs `npm ci` only if
  `node_modules` is missing (that install time is printed separately and is NOT compile time).
* `tsconfig.json`: `target ES2023`, `module/moduleResolution nodenext` (package is `"type": "module"`, so
  output is ESM), `strict: true`, plus `noImplicitReturns`, `noFallthroughCasesInSwitch`.
* Build: `./build.sh` -> `dist/*.js`. It prints **"TypeScript compile time"**, the wall time of
  `tsc -p tsconfig.json` with tsc 7 (about 50-80 ms here). The timing comes from `perf_counter_ns` in a
  Python wrapper, because pairs of shell timestamps across processes were unreliable on macOS.
* Comparison metric: build.sh also compiles the same project with the classic JS-implemented compiler,
  **TypeScript 5.9.3**. It is installed once into `.tsc5/` (untimed) and its binary is called directly, so
  no npx overhead is counted. Output goes to `.tsc5-out/` and is never executed. That compile takes about
  420 ms here, against about 75 ms for tsc 7, roughly 5-6x. `SKIP_TSC5=1 ./build.sh` skips it.
  Runtime always uses the tsc 7 output.
* Run: `node dist/<prog>.js ...` with no extra V8 flags, through `run_v1.sh`, `run_v2.sh`, `run_http.sh`, `run_ws.sh`, `run_json.sh` and `run_db.sh`.
* Alternative not used: Node 24 runs `.ts` files directly through built-in type stripping. That would remove
  the compile step but changes nothing at runtime (the same JS reaches V8). It would also require `.ts`
  import specifiers and erasable-only syntax. We use `tsc` because the brief wants a compiled TS
  build with full type checking.

## Sources
* `src/common.ts`: xorshift32, `bits()` (DataView `setFloat64` + `getBigUint64` -> `%016x`), `fmtFixed()`, FNV-1a.
* `src/backtest_core.ts`: datasets (SPEC 2.1/2.2), `runStrategyInto` (SPEC 2.4) and aggregate (2.5).
* `src/v1bench.ts`: V1 workloads; `src/backtest.ts`: V2 program (main and worker in one file).
* `src/httpserver.ts`, `src/wsserver.ts`, `src/jsonbench.ts`, `src/dbbench.ts`: V3 (section 5).

## Numeric notes
* u32 arithmetic: `Math.imul(a,b)` for every u32 product, `>>> 0` after every add/xor that must wrap.
  `x % m` on a u32 held as a non-negative number is exact. Shares (`qty`) and `dsum` are integral doubles
  (exact below 2^53).
* `%.6f`/`%.9f`: `Number.prototype.toFixed` is exact, but it breaks exact decimal ties upward, while
  printf/Python round half to even. `fmtFixed` checks the exact expansion (`toFixed(100)`) for a tie and
  corrects it. It also prints a leading `-` for negative values and -0.0, which `toFixed` drops for -0.
  The two outputs agree with Python on test values such as 0.0078125 and -0.0. No golden currently hits a tie.
* No FMA: V8 does not contract `a*b+c`.

## V1 specifics
* Arrays: `Uint32Array` (mem_seq, mem_random, sort_std, merge_sort, binary_search, bfs edges/adj),
  `Float64Array` (matmul), `Int32Array` (lcs rows, CSR offsets, dist, queue), `Uint8Array` (hashing).
* sort_std: `Uint32Array.prototype.sort()` with no comparator (V8 sorts typed arrays numerically in C++;
  it does not call a JS comparator).
* hashmap: `Map<number, number>` (V8 OrderedHashMap). Keys are small integers (Smis).
* trading_seq: uses the same kernel as V2, sequential in the main thread, with plain (non-shared) arrays.
* Each iteration rebuilds everything. Iterations are compared through `JSON.stringify` of the result,
  and a mismatch exits with code 2.
* `gc_count` / `gc_pause_ns`: a `PerformanceObserver({entryTypes:['gc']})` covers all iterations. The
  sum of entry `duration` (ms) is converted to ns. Before printing, the program yields twice to the event
  loop (`timers/promises.setImmediate`) and drains `takeRecords()` so that no buffered GC entries are lost.
  Observer overhead is negligible but non-zero.
* `alloc_count` / `alloc_bytes`: `null`. V8 exposes no cheap allocation counter, and heap deltas
  (`process.memoryUsage`) are not allocation totals, so we report null rather than a misleading number.

## V2 worker model
* `--workers 0`: sequential in the main thread with plain typed arrays. No SharedArrayBuffer and no workers.
* `--workers W >= 1`: the main thread generates the dataset once, directly into
  `SharedArrayBuffer`-backed `Float64Array`s (open/high/low/close) and a `Uint32Array` (volume).
  The `node:worker_threads` workers run the same `dist/backtest.js`, branching on `isMainThread`. They get
  the typed arrays through `workerData`; structured clone of an SAB-backed view shares the memory and does
  not copy it.
* Dynamic distribution: each worker loops on `Atomics.add(counter, 0, 1)` over a shared `Int32Array(1)`
  until the index reaches S.
* Results: workers write into shared result buffers (`Int32Array` with 3 values per strategy,
  `Float64Array` with 2 values per strategy) at index s. Aggregation runs on the main thread in strategy
  order, so `sum_equity` does not depend on which worker computed what.
* Timing: `spawn_ns` runs from the first `new Worker` until every worker has posted `ready`. This includes
  each worker isolate's startup and module load. Then `compute_ns` starts: the main thread posts `go` to all
  workers and waits for every `done` message. The `done` postMessage is the synchronisation point, so each
  worker's writes to the result buffers are visible to the main thread when the message arrives.
* `total_ns` is measured from the first statement of `backtest.js`. ESM imports are evaluated before that
  statement, so it excludes Node bootstrap and module loading (a few ms). Process cold start is better
  measured externally (V1 `noop`).
* `--bars` defaults to 150000 for `default`, 2000000 for `long` and 5000 for the edge datasets.

## Deviations
* None in the algorithms. `fmtFixed` exists only to make JS formatting identical to printf.

## V3 packages (exact pins in package.json)
* `ws` 8.23.0 (+ `@types/ws` 8.18.2): the de-facto Node WebSocket server.
* `pg` 8.23.1 (+ `@types/pg` 8.23.1): node-postgres, pure-JS protocol (the `pg-native` libpq binding is not used).
* `ioredis` 6.1.0 (bundles its own types).
* `nats` 2.29.3: nats.js v2, the classic package. v3 is split into `@nats-io/*` packages, but its core
  protocol code is the same.
* The HTTP server uses `node:http` only, with no framework. A Fastify variant was not added.

## httpserver (section 5.1, port 8105)
* Dataset: the default 2.1 dataset with B=10000, generated per process at startup. `/backtest` runs
  `runKernelInto` (the same kernel as V1/V2) on `subarray(0, bars)` views, synchronously in the request
  path. `/marketdata` builds its JSON by string concatenation; `String(double)` is the shortest
  round-trip form, identical to `JSON.stringify`.
* `--threads T` (default `os.availableParallelism()`):
  * `T = 1`: a single process with one event loop.
  * `T > 1`: `node:cluster` forks T worker processes that share the port. The primary accepts
    connections and hands them out round-robin (SCHED_RR, the non-Windows default). The primary prints
    `READY <port>` after every worker has emitted `listening`. If a worker dies, the server exits.
* **Architectural limitation (cluster):** Node has no shared mutable heap between processes, so the
  strategy map, the order-id counter and `position[symbol]` are per worker process.
  * IDs are interleaved, `id = k*T + workerIdx` (k = 1, 2, ...). They are unique across the server and
    strictly increasing within a process, but not globally monotonic in arrival order.
  * **Positions are per process.** Two orders for the same symbol on different connections can land in
    different workers and see different positions. With `T = 1` the semantics are exact.
  * A correct shared version needs either IPC to the primary (a round trip per order) or an external
    store (Redis). Both were left out to keep the hot path comparable to other languages' in-process
    locks.
  * Within one process the event loop is single-threaded, so the read-modify-write of a position is
    atomic without a lock.
* Validation matches `tools/httpref`:
  * "int" fields must be integer literals. JSON.parse turns `5.0` into `5`, so a reviver reads
    `context.source` (JSON.parse source text access, available in Node 24) and rejects literals
    containing `.`, `e` or `E`. The reviver only sees key names, so a nested object with a key such as
    `"fast"` could in theory mark the top-level field. Bodies are flat, so this cannot happen in practice.
  * Name length is counted in code points.
  * `limit_price` is ignored on market orders.
  * Unknown fields are allowed. A non-object body returns 400.
* Differential test against `tools/bin/httpref` (44 requests: marketdata, backtest results bit-exact,
  validation errors, orders and 404s): 0 differences with `--threads 1`. With `--threads 3` the only
  differences are the ids and positions explained above.
* Keep-alive: `keepAliveTimeout` 65 s.
* `POST /jobs` (section 6.3): see V4 below.

## wsserver (section 5.2, port 8205)
* Single process: `node:http` + `ws` `WebSocketServer({path:'/ws', perMessageDeflate:false})`, and
  `GET /stats` on the same server. `--threads` is accepted and ignored (one event loop). Scaling past one
  core would need cluster with a broadcast fan-out over IPC, which is not done.
* Tick schedule: it is drift-free. Tick k is due at start + k*I, with a setTimeout re-armed for each
  absolute deadline. Plain `setInterval(10)` only reached about 89 ticks/s on macOS, against 100 for
  `tools/wsref`.
* Each tick is serialized once (template string) and the same string goes to every client.
  `ts` = `floor((performance.timeOrigin + performance.now()) * 1000)`: wall-clock epoch in us, read
  right before serialization.
* Backpressure: the per-client queue is the count of messages passed to `ws.send` whose write callback
  has not fired yet, meaning they are still queued in user space in ws/net and not yet handed to the
  kernel. At 1024 the tick is dropped for that client (`dropped++`). `ws.send` never blocks, so the
  publisher and the other clients are never held up.
* `sent` counts write callbacks that completed without an error, the same definition as wsref. Messages
  sent from the client are ignored.
* `tools/bin/wsload -check` passes. A tiny load (50 clients, 10% slow, 3 s) showed no gaps, no drops and
  100 ticks/s.

## jsonbench (section 5.3)
* Parsing: `JSON.parse` into `unknown`, then hand-written type guards (`isTick`, `isBook`,
  `isBarSeries`, `isPortfolio`, ...) narrow the value to the TS interfaces. They check every required
  field's presence and type. "int" means `Number.isSafeInteger`; "double" means any finite JSON number.
  The guards validate in place and do not copy into classes, which is idiomatic TS. Parse time includes
  validation.
* Serializing: `JSON.stringify` of the validated object, which gives shortest round-trip doubles. After
  the timed loop, a round-trip check re-decodes the output and compares checksums.
* Loop: at least 1 s or 200,000 iterations, whichever comes first (3 iterations with `--test`).
  `hrtime` is read on each of the first 16 iterations, then every 16. `parse_mb_s` uses the input
  size; `ser_mb_s` uses the serialized size.
* stream: the file is read into memory untimed. The timed pass covers line splitting (`indexOf`),
  `JSON.parse`, `isTick` and the aggregation. Lines that fail parsing or validation count as `rejected`.
* GC uses the same PerformanceObserver method as V1. Alloc fields are null. An extra `_sink` field keeps
  the loops from being optimized away.
* All checksums equal `expected/json/checksums.json`.

## dbbench (section 5.4)
* PostgreSQL:
  * Phases 1-4 use one dedicated `pg.Client`. Phase 5 uses `pg.Pool({max:16})`; its 16 connections
    are opened before timing starts. Phase 5 runs 16 async loops, each awaiting its own ops one at a time.
  * Statements are named (prepared once per connection). The batch insert is one 1000-row, 4000-parameter
    named statement.
  * BIGINT values (`ts`, and `count(*)` / `sum()` results) come back from pg as strings. `ts` (> 2^53)
    is built with BigInt and sent as decimal text. `count` and `sum` are converted with `Number()`
    (exact: both are below 2^53).
  * Phase 5 even ops read `id = 1 + ((c*2000 + k)*7919) % 200000`, which the spec leaves open; odd ops
    insert row 300000 + c*2000 + k as specified. `pg_copy` is not reported: it needs `pg-copy-streams`.
* Redis: `ioredis`, with auto-pipelining off for the sequential phase. Keys are `k:<i>` and the value
  is 100 bytes of 'v'. The pipeline phase writes keys `p:<i>`, one `pipeline().exec()` per 100 SETs.
* NATS: the subscriber and the publisher use separate connections. The subscription is flushed before
  publishing starts. The publisher yields to the event loop every 1024 messages, because in a
  single-threaded process the subscriber can only drain its socket when the publisher yields. Timing
  stops when the subscriber has counted all 500,000 messages. Request/reply uses a responder on the
  subscriber connection and `request()` on the other one, with a 128-byte payload, sequential.
* Percentiles are nearest-rank over per-op `hrtime` latencies, in us with 3 decimals. They are null for
  batch, pipeline and pub/sub.
* Output adds `verify_expected`, `verify_ok` and `scale` to the spec fields. The exit code is 3 if
  verify fails.
* Extra flags for isolated runs: `--ns X` suffixes the table, the Redis key prefixes and the NATS
  subjects with `_X`; `--quick` divides every count by 10.
* A full run (with `--ns`) gave verify `{"count":210000,"sum_qty":115305000}`, which is correct. The
  whole run took about 9 s.

## V4 (SPEC 6)

Build: `sh build.sh` (or `./node_modules/.bin/tsc -p tsconfig.json`); outputs also `dist/{controlplane,mockworker}.js`.
Validation, task split and aggregation are shared in `src/jobs.ts`; the wire codecs in `src/wire.ts`
(ts-proto output in `src/gen/bench.ts`).

### `POST /jobs` on `httpserver.js` (Architecture A)
* Run: `node dist/httpserver.js --port 8105 --threads 1 --pool N`.
* `--pool N` (default 4): a persistent `worker_threads` pool (`src/pool.ts`), created at startup. Each
  (dataset, bars) is generated once into SharedArrayBuffers and registered with every thread, so a task
  message carries only (key, start, count). `ship_data` is accepted but irrelevant in-process.
  With `--threads T > 1` every cluster process gets its own pool of N threads.
* Int fields reject `4.0`/`4e0` via the same JSON.parse `context.source` reviver as the V3 handlers.

### `controlplane.js` (SPEC 6.2, port 8305)
* Run: `node dist/controlplane.js --port 8305 --workers 'grpc://127.0.0.1:50051?threads=4,...'
  [--inflight K] [--task-timeout-ms 30000] [--worker-threads 4]`. Prints `READY 8305`.
* Clients: @grpc/grpc-js, undici (http-json), nats.js, UDS with one outstanding request per connection
  (idle connections reused). A type-255 UDS frame (worker error) fails the task, so it is retried.
* Scheduler: least `inflight/threads` worker, failed workers avoided for 500 ms, a failed task goes back
  to the queue head on a different worker, up to 3 retries, then 502.
* Shipped bars are encoded once per (dataset, bars) and per format.
* Not done: the control plane does not write the `--shm` dataset file.

### `mockworker.js` (a TypeScript SimWorker)
* `node dist/mockworker.js --transport grpc|http-json|nats|uds [--listen H:P] [--socket PATH]
  [--nats URL] [--threads T]`; prints `READY`. Jobs run on the same worker_threads pool (T threads).
* UDS: jobs on one connection run concurrently but are answered **in request order**, and a failed job
  gets a type-255 error frame, both like the Rust simworker. (Before, replies went out in completion
  order, which broke the pipelining Python control plane.) No `--shm` support.

### Verification (correctness only, no timed runs)
`../python/check_jobs.py PORT [--heavy]` (8 edge datasets x 4 chunk sizes x ship_data, S48/S480 B150000,
defaults, 12 invalid bodies -> 400):
* httpserver `--threads 1 --pool 4`: 285/285; `contract_http.py 8105` still 161/161.
* controlplane with Rust simworkers: grpc (2 workers), http-json, uds 285/285. nats 283/285: the two
  ship_data B=150000 cases fail because the request (4 MB) exceeds the NATS server's default 1 MB
  max_payload. `scripts/services.sh` now passes `--max_payload 8MB`, but the running server had not been
  restarted, so these two cases are unverified.
* controlplane with mockworkers on grpc, http-json, uds and nats: 269/269 each (the Python control plane
  against the mockworkers too).
* Failure recovery: `kill -9` of one of 2 Rust workers 0.5 s into an S=9600 B=150000 job (grpc, uds,
  http): same result as without the kill (and as the Python control plane), retries 3-5.
