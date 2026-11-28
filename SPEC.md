# Benchmark Specification (normative)

Every language implementation MUST follow this document exactly. If an implementation
must deviate (e.g. C has no stdlib hash map), the deviation is documented in
`src/<lang>/NOTES.md`.

The Python reference implementation (`src/python/v1bench.py`, `src/python/backtest.py`)
is the executable form of this spec. Golden outputs live in `expected/`.

---------------------------------------------------------------------------
## 0. Global numeric rules

* All "u32" arithmetic wraps mod 2^32. In JS use `Math.imul` and `>>> 0`; in Python mask with `& 0xFFFFFFFF`.
* All floating point is IEEE-754 binary64 (double).
* **No fused multiply-add.** C/C++: compile with `-ffp-contract=off`, never `-ffast-math`.
  Go: Go may fuse `x*y+z` on arm64, so wrap every product that feeds an add/sub
  in an explicit conversion: `float64(x*y) + z`. Rust, JS and Python do not fuse.
* Evaluate expressions exactly in the order written here (left-associative). Do not
  reassociate, and do not precompute reciprocals unless the spec does.
* Only `+ - * /`, `sqrt` and `floor` are allowed on doubles. Those are correctly rounded
  everywhere. No exp/log/pow.
* Integer division: `a / b` on integers means truncating integer division.

### 0.1 RNG: xorshift32

```
state: u32 (nonzero seed)
next():   x = state
          x ^= (x << 13) mod 2^32
          x ^= x >> 17
          x ^= (x << 5)  mod 2^32
          state = x
          return x
f64():    return (next() >> 8) / 16777216.0      # in [0,1), exact
```

### 0.2 Output formats

* u32 / integer checksums are printed in decimal.
* A double `d` is reported as **two** fields: `"<name>": "%.6f"` (a string, correctly
  rounded, so use printf/format/toFixed(6)) and `"<name>_bits": "%016x"` (lowercase hex of the
  IEEE-754 bit pattern as a u64). Python: `'%016x' % struct.unpack('<Q', struct.pack('<d', d))[0]`.
  JS: DataView `setFloat64`/`getBigUint64(0)`, then `.toString(16).padStart(16,'0')`.

---------------------------------------------------------------------------
## 1. V1 program: `v1bench`

CLI: `v1bench <workload> [--iters K] [--test]`

* `--iters K` (default 1) runs the workload K times **in the same process**. Iteration 1
  is the "cold in-process" time. Iterations 2..K are the warm times (they matter for JIT runtimes).
* `--test` uses the TEST size column below (for quick correctness checks).
* The workload `noop` does nothing and prints its JSON. It is used to measure process cold start.
* Each iteration recomputes everything from scratch: allocation, data generation and compute
  are all timed (time from the workload's start to its end, monotonic clock, nanoseconds).
* The checksum must be identical on every iteration. Abort with a nonzero exit if it is not.

Output: exactly ONE line of JSON on stdout:

```json
{"lang":"c","workload":"int_arith","size":"full","iters_ns":[123,118],
 "result":{...workload-specific fields...},
 "alloc_count":null,"alloc_bytes":null,"gc_count":null,"gc_pause_ns":null}
```

Key order does not matter. `result` must equal the golden file
`expected/v1/<workload>.<full|test>.json` exactly (string compare of each field).
alloc/gc fields hold what the runtime can measure cheaply, totals across all iterations:
Go has runtime.MemStats; Node has a PerformanceObserver 'gc' plus
`process.memoryUsage`; Python has `gc.get_stats()` collections
(alloc fields null unless measured in a separate tracemalloc run); Rust has a counting
`#[global_allocator]`; C++ overrides global `operator new`; C counts its own
malloc calls via a wrapper. Use `null` when a field is not measurable.

### Workloads

| workload | FULL params | TEST params |
|---|---|---|
| noop | none | none |
| int_arith | N=50,000,000 | N=100,000 |
| float_arith | N=20,000,000 | N=100,000 |
| matmul | n=384 | n=32 |
| mem_seq | M=16,777,216, passes=4 | M=65,536, passes=4 |
| mem_random | M=16,777,216, steps=16,777,216 | M=65,536, steps=65,536 |
| sort_std | N=4,000,000 | N=10,000 |
| hashmap | K=2,000,000, keyspace=4,000,000 | K=10,000, keyspace=20,000 |
| merge_sort | N=1,000,000 | N=10,000 |
| binary_search | N=4,000,000, Q=2,000,000 | N=10,000, Q=5,000 |
| hashing | B=16,777,216 bytes | B=65,536 |
| lcs_dp | L=4000 | L=200 |
| bfs | V=500,000, E=3,000,000 | V=2,000, E=12,000 |
| trading_seq | S=48, bars=150,000 | S=48, bars=2,000 |

#### int_arith
```
x = 1 (u32); acc = 0 (u32)
for i in 0..N-1:
    x   = x*1664525 + 1013904223          (u32)
    acc = acc + (x % 1000003)              (u32)
    acc = acc ^ (x >> 11)
result: {"acc": acc}
```

#### float_arith
```
s = 0.0; y = 1.0
for i in 0..N-1:
    d = (double)i + 1.0
    s = s + sqrt(d) / (d + 0.5)
    y = (y * 0.999999) + (1.0 / d)
result: {"s": "%.6f", "s_bits": ..., "y": "%.6f", "y_bits": ...}
```

#### matmul
Flat row-major double arrays A, B, C, each n*n. C starts zeroed.
```
A[i*n+j] = ((i*7 + j*3) % 101) / 101.0 - 0.5     (integer expr, then convert to double, divide, subtract)
B[i*n+j] = ((i*5 + j*11) % 103) / 103.0 - 0.5
for i in 0..n-1: for k in 0..n-1: a = A[i*n+k]; for j in 0..n-1: C[i*n+j] = C[i*n+j] + a*B[k*n+j]
sum = 0.0; for idx in 0..n*n-1 (row-major): sum = sum + C[idx]
result: {"sum": "%.6f", "sum_bits": ..., "c00": "%.6f", "c00_bits": ...}   (c00 = C[0])
```
Python: pure-Python lists (list of floats, flat). A NumPy variant is a separate entry
(`python-numpy`) and is labelled as a different algorithm (BLAS). Its checksum may differ
within 1e-9 relative tolerance.

#### mem_seq
```
rng seed 2463534242; arr = u32 array length M; arr[i] = next()
acc = 0 (u32); repeat passes times: for i in 0..M-1: acc = acc + arr[i]  (u32)
result: {"acc": acc}
```
Use a typed contiguous array: Python `array('I')`, JS `Uint32Array`.

#### mem_random (pointer chase, latency bound)
```
rng seed 88675123
perm = u32 array length M; perm[i] = i
Sattolo: for i from M-1 down to 1: j = next() % i; swap(perm[i], perm[j])
p = 0; acc = 0 (u32)
for s in 0..steps-1: p = perm[p]; acc = acc*31 + p  (u32)
result: {"acc": acc, "p": p}
```

#### sort_std (the standard library sort; the algorithm differs per language and is documented)
```
rng seed 42; data[i] = next(), N values (u32)
sort ascending with the language's standard sort
acc = 0 (u32); for i in 0..N-1: acc = acc + (data[i] ^ (i mod 2^32))  (u32)
result: {"acc": acc, "first": data[0], "last": data[N-1]}
```
C qsort, C++ std::sort, Rust slice::sort_unstable, Go slices.Sort, JS Uint32Array.prototype.sort, Python list.sort.

#### hashmap (the standard library hash map; C hand-rolls an open-addressing table, documented)
Keys and values are u32. One rng stream, seed 7, used continuously across all three phases.
```
insert:  for i in 0..K-1: k = next() % keyspace; map[k] = i      (insert or overwrite)
size1 = len(map)
lookup:  hits=0; acc=0(u32); for i in 0..K-1: k = next() % keyspace; if k in map: hits++; acc = acc + map[k]
delete:  deleted=0; for i in 0..K-1: k = next() % keyspace; if remove(k) succeeded: deleted++
result: {"size1": size1, "hits": hits, "acc": acc, "deleted": deleted, "size2": len(map)}
```

#### merge_sort (identical hand-written algorithm in every language)
```
rng seed 99; a[i] = next(), N values; b = scratch array of N
width = 1
while width < N:
   for lo in 0, 2*width, 4*width, ... while lo < N:
       mid = min(lo+width, N); hi = min(lo+2*width, N)
       i=lo; j=mid; k=lo
       while i<mid and j<hi: if a[i] <= a[j]: b[k]=a[i]; i++ else: b[k]=a[j]; j++ ; k++
       copy the rest of a[i..mid), then a[j..hi), into b
   swap(a, b); width *= 2
result: same fields as sort_std, computed on the sorted array
```

#### binary_search (identical hand-written lower_bound)
```
rng seed 12345
A[0] = 0; for i in 1..N-1: A[i] = A[i-1] + 1 + (next() % 8)
maxv = A[N-1]; found=0; acc=0(u32)
for q in 0..Q-1:
    t = next() % (maxv + 1)
    lo=0; hi=N; while lo<hi: mid = (lo+hi)/2 (integer); if A[mid] < t: lo=mid+1 else hi=mid
    if lo < N and A[lo] == t: found++
    acc = acc + lo  (u32)
result: {"found": found, "acc": acc}
```

#### hashing (FNV-1a 32-bit)
```
buf[j] = (j*31 + (j >> 8)) & 0xFF   for j in 0..B-1   (j as an integer; compute in u32)
full: h = 2166136261; for each byte b: h = h ^ b; h = h * 16777619 (u32)
chunks: x = 0; for each 64-byte chunk c in order (B is a multiple of 64): x = x*31 + fnv1a(c)   (u32)
result: {"full": h, "chunks_mix": x}
```

#### lcs_dp
```
rng seed 2024; a[i] = next() % 4 for i in 0..L-1, then b[i] = next() % 4 for i in 0..L-1 (same stream)
two rows prev, cur of length L+1 (int), zeroed
for i in 1..L: for j in 1..L:
    if a[i-1]==b[j-1]: cur[j] = prev[j-1]+1 else cur[j] = max(prev[j], cur[j-1])
  swap(prev, cur)    (cur[0] stays 0)
result: {"lcs": prev[L]}
```

#### bfs
```
rng seed 31337; for e in 0..E-1: u = next() % V; v = next() % V   (u first, then v); edge u->v
CSR: deg[u]++ ; off = exclusive prefix sum (length V+1); fill adj in generation order (pos[u] cursor)
dist = int array of V, -1; dist[0]=0; queue = array; head/tail; standard BFS iterating adj in CSR order
reached = count dist>=0; dsum = sum of dist>=0 (64-bit int); maxd = max dist
result: {"reached": reached, "dsum": dsum, "maxd": maxd}
```

#### trading_seq
Run §2's backtest on the default dataset with S strategies, **sequentially in the main thread**
(no thread pool). result = §2 aggregate fields: `{"total_trades", "sum_equity", "sum_equity_bits",
"strategies_hash"}`.

---------------------------------------------------------------------------
## 2. Backtest kernel (shared by V1 trading_seq, V2, V4)

### 2.1 Dataset "default" (bars B, seed 12345)
Arrays: open, high, low, close (double), volume (u32 or int).
```
price = 100.0
for i in 0..B-1:
    u1 = f64(); u2 = f64(); u3 = f64(); vint = next()
    vol = 0.01 if ((i / 5000) % 2 == 0) else 0.02         (integer division)
    ret = (u1 - 0.5) * vol
    o = price
    c = o * (1.0 + ret)
    h = max(o, c) * (1.0 + u2 * 0.005)
    l = min(o, c) * (1.0 - u3 * 0.005)
    v = (vint % 1000000) + 1000
    store; price = c
```

### 2.2 Edge-case datasets (`--dataset <name>`; bars default to 5000 unless --bars is given)
* `flat`: o=h=l=c=100.0, v=1000 for all bars. Expect zero trades.
* `uptrend`: c_i = 100.0 + 0.01*i  (that is `100.0 + 0.01 * (double)i`), o = c_{i-1} (o_0 = 100.0), h = c + 0.05, l = o - 0.05, v=1000. Monotonic, so the forced exit makes every round trip a win.
* `downtrend`: c_i = 200.0 - 0.01*i, o = c_{i-1} (o_0 = 200.0), h = o + 0.05, l = c - 0.05, v = 1000.
* `zero_volume`: the default generator, then set v=0 on every bar. No entries are allowed.
* `missing`: the default generator, then set c = NaN for every i where i % 97 == 50.
* `extreme`: the default generator, but vol = 0.04 on every bar, and on bars where i % 1000 == 999 multiply `ret` by 12.5 (ret = ret * 12.5) before computing c, giving gaps of up to ±25%.
* `losing`: price levels L = [100.0, 101.0, 99.0]; c_i = L[(i / 400) % 3]; o = c_{i-1} (o_0 = 100.0); h = max(o,c) + 0.01; l = min(o,c) - 0.01; v = 1000. Every round trip loses (buy at 100 or 101, exit at 99).
* `long`: the default generator with B = 2,000,000.

### 2.3 Strategy parameters (strategy index s = 0..S-1)
```
FAST = [5, 8, 12, 16, 20, 26]
SLOW = [30, 50, 80, 120, 160, 200, 250, 300]
TH   = [0.0, 0.0005, 0.001, 0.002]
fast = FAST[s % 6]; slow = SLOW[(s / 6) % 8]; th = TH[(s / 48) % 4]
```

### 2.4 Per-strategy simulation (rules are EXACT)
```
af = 2.0 / ((double)fast + 1.0); as = 2.0 / ((double)slow + 1.0)
FEE = 0.0005; SLIP = 0.0002; CASH0 = 100000.0
ema_f = close[0]; ema_s = close[0]; rng_ema = high[0] - low[0]
cash = CASH0; qty = 0 (int64 shares); entry_cost = 0.0; last = close[0]
peak = CASH0; max_dd = 0.0; trades = 0; wins = 0; losses = 0
for i in 1..B-1:
    c = close[i]
    if c is NaN: continue                       # missing bar: skip entirely
    ema_f   = ema_f + af * (c - ema_f)
    ema_s   = ema_s + as * (c - ema_s)
    rng_ema = rng_ema + as * ((high[i] - low[i]) - rng_ema)
    last = c
    if i >= slow:
        diff = (ema_f - ema_s) / ema_s
        if qty == 0:
            if diff > th and volume[i] > 0 and (rng_ema / c) < 0.02:
                fill = c * (1.0 + SLIP)
                q = floor((cash * 0.95) / (fill * (1.0 + FEE)))     # to int64
                if q > 0:
                    cost = (double)q * fill
                    fee  = cost * FEE
                    cash = cash - cost - fee
                    qty = q; entry_cost = cost + fee; trades += 1
        else if diff < -th:
            SELL(c)
    equity = cash + (double)qty * c
    if equity > peak: peak = equity
    dd = (peak - equity) / peak
    if dd > max_dd: max_dd = dd
# end of data: forced exit at the last valid close
if qty > 0: SELL(last)
final_equity = cash

SELL(px):
    fill = px * (1.0 - SLIP)
    proceeds = (double)qty * fill
    fee = proceeds * FEE
    cash = cash + proceeds - fee
    pnl = (proceeds - fee) - entry_cost
    if pnl > 0: wins += 1 else losses += 1
    qty = 0; trades += 1
```
Note: `cash - cost - fee` means `(cash - cost) - fee`. `cash + proceeds - fee` means `(cash + proceeds) - fee`.
Note: the forced exit does NOT update peak/max_dd.

Per-strategy result: `trades, wins, losses, final_equity (+bits), max_dd ("%.9f" + bits)`.

### 2.5 Aggregate
```
total_trades = sum of trades
sum_equity   = ((0.0 + eq_0) + eq_1) + ...      (in strategy index order, regardless of which worker computed it)
strategies_hash: FNV-1a 32 (§1 hashing) over the ASCII bytes of the concatenation, over s, of
    "<s>:<trades>:<wins>:<losses>:<final_equity %.6f>:<max_dd %.9f>;"
```

---------------------------------------------------------------------------
## 3. V2 program: `backtest`

CLI: `backtest --strategies S --bars B --workers W [--dataset default] [--per-strategy]`

* `--workers 0` means sequential in the main thread with no concurrency machinery.
  `W >= 1` means W workers using the language's idiomatic mechanism:
  C pthreads; C++ std::thread; Rust std::thread (scoped); Go goroutines; Node worker_threads;
  Python multiprocessing.
* The dataset is generated ONCE and shared read-only: threads share memory; Node uses a
  SharedArrayBuffer; for Python the strategy is documented in NOTES.md.
* Work distribution is dynamic: a shared atomic counter hands out strategy indices one at a time
  (Python: `imap_unordered` with chunksize=1, or an equivalent).
* Timings in ns (monotonic):
  * `gen_ns`: generating the dataset
  * `spawn_ns`: creating the workers until all are ready (0 for W=0). For Node this includes
    worker startup; for Python, pool creation.
  * `compute_ns`: from releasing work to all results collected
  * `total_ns`: from process main entry to just before printing
* Output: one JSON line
```json
{"lang":"rust","strategies":48,"bars":150000,"workers":4,"dataset":"default",
 "gen_ns":..,"spawn_ns":..,"compute_ns":..,"total_ns":..,
 "total_trades":..,"sum_equity":"..","sum_equity_bits":"..","strategies_hash":..,
 "per_strategy":[{"s":0,"trades":..,"wins":..,"losses":..,"final_equity":"..","final_equity_bits":"..","max_dd":"..","max_dd_bits":".."}, ...]}
```
`per_strategy` is included only with `--per-strategy`.
Golden: `expected/v2/<dataset>_S<S>_B<B>.json` (with per_strategy).

### 3.1 Standard V2 configurations
* `spec`:  S=48,  B=150,000 (the minimum the brief requires)
* `heavy`: S=480, B=150,000 (10x more work, so the compiled languages run long enough to show scaling; strategies 192..479 repeat parameter sets, which is intentional)
* worker counts: 0 (sequential), 1, 2, 3, 4, 6, 8, 10, 12, 16
* edge suite: datasets flat, uptrend, downtrend, losing, zero_volume, missing, extreme at S=48, B=5000; long at S=48, B=2,000,000

---------------------------------------------------------------------------
## 4. Repository conventions for each language (`src/<lang>/`)
* `build.sh`: an idempotent release build that prints the build wall time. Outputs go to `src/<lang>/bin/`
  (or `dist/` for TS). The binaries are named `v1bench` and `backtest` (the Node entry points are
  `dist/v1bench.js` and `dist/backtest.js`; Python's are `v1bench.py` and `backtest.py`).
* `run_v1.sh <args>` / `run_v2.sh <args>`: thin wrappers that exec the right binary
  (so the harness can treat every language uniformly).
* `NOTES.md`: toolchain, flags, deviations, libraries, and the reasoning behind non-obvious choices.
* Correctness check: `python3 scripts/verify.py v1 <lang>` and `python3 scripts/verify.py v2 <lang>` must pass.

---------------------------------------------------------------------------
## 5. V3 — backend workloads

Port map (127.0.0.1 only):

| lang | HTTP API | WebSocket server |
|---|---|---|
| c | 8101 | 8201 |
| cpp | 8102 | 8202 |
| rust | 8103 | 8203 |
| go | 8104 | 8204 |
| typescript | 8105 | 8205 |
| python | 8106 | 8206 |

Every server takes `--port P` (default from the table) and `--threads T` (default = all logical cores; how
T maps to threads, processes or event loops is documented in NOTES.md), logs nothing per request, and prints
`READY <port>` on stdout once it is listening. HTTP/1.1 with keep-alive is required. TLS is not used.
Choose a production-grade, popular HTTP/WS framework for the language (the choice is documented):
suggestions are C: hand-rolled kqueue+picohttpparser or libmicrohttpd, plus yyjson; C++: Drogon, Boost.Beast or uWebSockets, plus a JSON lib;
Rust: axum+tokio+serde_json; Go: net/http+encoding/json (WS: github.com/coder/websocket or gorilla);
Node: node:http (+ `cluster` for multi-core, documented) and `ws`; Python: FastAPI+uvicorn (uvloop, httptools) with workers=T, orjson allowed.

### 5.1 HTTP API (`httpserver`)
At startup: generate the §2.1 default dataset with B=10,000 (shared, read-only).

* `GET /health` → 200 `{"status":"ok"}`
* `GET /marketdata?symbol=<S>&n=<N>` (1 <= N <= 10000; missing or invalid → 400) → 200
  `{"symbol":"<S>","count":N,"bars":[{"i":0,"o":..,"h":..,"l":..,"c":..,"v":..}, ...first N bars]}`.
  Doubles may use any JSON number text that parses back to the identical double (shortest round-trip preferred).
  Standard sizes: small n=1 (~0.1 KB), medium n=100 (~10 KB), large n=5000 (~500 KB).
* `POST /strategies` body `{"name":str(1..64),"fast":int(2..500),"slow":int(fast<slow<=1000),"threshold":number(0..0.1)}`
  → 201 `{"id":<int, server-assigned, increasing>,"name":...,"status":"accepted"}` and the strategy is stored in a
  thread-safe in-memory map. Invalid (wrong type, missing field, out of range, malformed JSON) → 400 `{"error":"..."}`.
* `POST /backtest` body `{"fast":int,"slow":int,"threshold":number,"bars":int(100..10000)}` (same validation rules) →
  runs §2.4 **synchronously in the request path** on the first `bars` bars, with fast/slow/th taken from the body →
  200 `{"trades":..,"wins":..,"losses":..,"final_equity":<number>,"max_dd":<number>}`. This is the
  "backtest-result" endpoint: CPU work inside a request. Do not cache results.
* `POST /orders` body `{"symbol":str,"side":"buy"|"sell","qty":int(1..1000000),"type":"market"|"limit","limit_price":number (required for limit; ignored if present on a market order)}`
  → mark = close[9999]; fill = mark*(1.0+SLIP) for buy, mark*(1.0-SLIP) for sell.
  For limit orders: a buy with limit_price < fill, or a sell with limit_price > fill → status "resting" (no fill);
  otherwise "filled". When filled: fee = (double)qty*fill*FEE, and position[symbol] += qty (buy) or -= qty (sell),
  under a lock (shared mutable state). order_id comes from an atomic counter.
  → 200 `{"order_id":..,"status":"filled"|"resting","fill_price":<number|null>,"fee":<number|null>,"position":<int>}`
* Anything else → 404.

### 5.2 WebSocket server (`wsserver`)
* `ws://127.0.0.1:P/ws`: text frames, no compression. `GET /stats` on the same port → `{"clients":..,"published":..,"sent":..,"dropped":..}`.
* `--interval-ms I` (default 10): every I ms one tick is created and broadcast to every connected client:
  `{"seq":<n from 1>,"ts":<unix epoch MICROseconds as int (wall clock)>,"sym":"AAPL","px":<double>,"qty":<int>}` (µs keeps ts below 2^53, so it is exact in JS)
  (px = close[seq % 10000] from the §2.1 dataset with B=10000; qty = 100 + seq % 900).
  `ts` is taken right before the message is serialized, once per tick (not per client).
* Backpressure: each client has a bounded outbound queue of 1024 messages. If it is full, that message is
  DROPPED for that client only and counted in `dropped`. A slow client must never block the publisher or other clients.
* Clients only receive data (any message they send is ignored).

### 5.3 JSON benchmark (`jsonbench`)
Corpus: `expected/json/{small,medium,large,nested}.json` and `expected/json/stream.ndjson`, generated by
`scripts/make_json_corpus.py`. The schemas are described in `expected/json/SCHEMA.md`.
CLI: `jsonbench [--test]`. For each of small, medium, large and nested:
* Load the file into memory (not timed).
* parse: decode into **typed** structures (structs/classes; Python: dataclasses or dicts plus explicit validation;
  TS: interfaces plus runtime validation functions) and VALIDATE every required field's presence and type.
  Run repeatedly for at least 1 s or 200,000 iterations (whichever is first; --test: 3 iterations).
* serialize: encode the typed structure back to JSON text; repeat in the same way.
* checksum: computed from the parsed structure as defined in SCHEMA.md.
* stream: parse, validate and aggregate each NDJSON line in order (one pass, timed).
Output one JSON line:
`{"lang":..,"docs":{"small":{"bytes":..,"parse_ns_op":..,"ser_ns_op":..,"parse_mb_s":..,"ser_mb_s":..,"checksum":".."},...},
  "stream":{"lines":..,"ns_total":..,"msgs_per_s":..,"count":..,"rejected":..,"sum_qty":..,"vwap":"%.6f"},
  "alloc_count":..,"alloc_bytes":..,"gc_count":..,"gc_pause_ns":..}`
Golden: `expected/json/checksums.json`.

### 5.4 Database and queue (`dbbench`)
Infrastructure (shared, started by `scripts/services.sh start`): PostgreSQL 17 at 127.0.0.1:5432, database `bench`,
user = current OS user, no password; Redis 8 at 127.0.0.1:6379; NATS 2.x at 127.0.0.1:4222.
Schema (each run starts with DROP + CREATE):
```sql
CREATE TABLE ticks (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL);
CREATE INDEX ticks_sym_ts ON ticks (sym, ts);
```
Row r (r = 0,1,2,...): sym = "SYM" + (r % 50), ts = 1700000000000000 + r*1000, px = close[r % 10000], qty = 100 + r % 900.
Phases (each timed, with per-op latency recorded where ops are individual):
1. `pg_single_insert`: rows 0..9,999, one INSERT each (prepared/parameterized), autocommit.
2. `pg_batch_insert`: rows 10,000..209,999 in batches of 1,000, one multi-row parameterized INSERT per batch (COPY may be reported as an extra phase `pg_copy` if the driver supports it).
3. `pg_point_read`: 10,000 `SELECT ... WHERE id = $1` with ids 1 + (k*7919) % 200000.
4. `pg_range_read`: 2,000 `SELECT ... WHERE sym=$1 AND ts>=$2 ORDER BY ts LIMIT 100`, sym = "SYM"+(k%50), ts = 1700000000000000 + (k*104729 % 200000)*1000.
5. `pg_concurrent`: 16 concurrent clients (a pool of 16 connections), 2,000 ops each; op k on client c: even → point read of id = 1 + ((c*2000 + k)*7919) % 200000, odd → single insert of row 300000 + c*2000 + k.
6. `redis_set_get`: 50,000 SET then 50,000 GET (sequential, one round trip each); key "k:<i>", value = 100-byte string.
7. `redis_pipeline`: 200,000 SETs pipelined in batches of 100.
8. `nats_pubsub`: one subscriber, one publisher in the same process; publish 500,000 messages of 128 bytes to subject `ticks`, then flush; measure until the subscriber has received all of them.
9. `nats_request_reply`: 10,000 sequential request/replies (the responder runs in the same process, on a separate connection); report the latency distribution.
Output one JSON line: `{"lang":..,"phases":{"<name>":{"ops":..,"ns_total":..,"ops_per_s":..,"p50_us":..,"p95_us":..,"p99_us":..}, ...}}`
(percentiles are null for phases without per-op timing.) Verification: after phase 2, `SELECT count(*), sum(qty)` must equal
(210000, the expected sum) and be printed in the output as `"verify":{"count":..,"sum_qty":..}`.

---------------------------------------------------------------------------
## 6. V4 — hybrid architectures

### 6.1 Compute worker (`simworker`): Rust, C++ and Go
Serves the `bench.SimWorker` contract in `proto/bench.proto` over the transports below, selected with `--transport`:

| transport | addressing | framing |
|---|---|---|
| `grpc` | `--listen 127.0.0.1:P` | gRPC/HTTP2 + protobuf |
| `http-json` | `--listen 127.0.0.1:P` | `POST /run` with a JSON JobRequest (field names as in the proto, snake_case) → JSON JobResponse; `POST /echo` with a raw body → the same bytes back |
| `nats` | `--nats nats://127.0.0.1:4222` | request/reply on subjects `sim.run` / `sim.echo`, queue group `workers`, protobuf payloads |
| `uds` | `--socket /path.sock` | Unix domain socket; each message is a 4-byte big-endian length L + a 1-byte type (1=Run, 2=Echo) + L-1 bytes of protobuf (L counts the type byte); responses use the same framing |

* `--threads T`: maximum number of jobs it executes concurrently (each job runs its strategies sequentially in one thread).
* The worker prints `READY` after it binds or subscribes.
* Data by reference (`ship_data=false`): the worker generates the dataset on first use and caches it per (dataset, bars).
  With the `uds` transport plus `--shm /path.bin`, the worker instead **mmaps** a dataset file that the control plane
  wrote (layout: u64 bars, then high[bars] f64, low[bars] f64, close[bars] f64, volume[bars] u32, little-endian), so
  nothing is generated or copied: this is the "shared memory" variant.
* Results must equal the §2 goldens exactly, after aggregating per §2.5.

### 6.2 Control plane (`controlplane`): Go, TypeScript and Python
HTTP server on `--port`, `POST /jobs` body `{"strategies":S,"bars":B,"dataset":"default","chunk":C,"ship_data":bool}`
→ split into tasks of C strategies → dispatch concurrently to the configured workers (`--workers grpc://..,grpc://..` |
`http://..` | `nats://..` | `uds:///path` ...), keeping at most `--inflight K` tasks outstanding (default = the total worker threads)
→ aggregate per §2.5 in strategy-index order
→ 200 `{"total_trades":..,"sum_equity":"%.6f","sum_equity_bits":..,"strategies_hash":..,"tasks":..,"elapsed_ns":..,"worker_compute_ns_sum":..}`.
Failure handling: if a task fails (connection error, or a timeout of `--task-timeout-ms`, default 30000), retry it up to 3 times
on a different worker. Report `retries` in the response.

### 6.3 Single-language baselines (Architecture A)
Each language's V3 `httpserver` also gets `POST /jobs` (same body and response), which computes in-process
using the language's V2 parallel mechanism with `--threads` workers. Python uses a persistent process pool created at startup.

### 6.4 Python research layer and in-process FFI
* `src/python/ffi/`: a PyO3 extension over the Rust kernel (`tlb_rust.run_strategies(high, low, close, volume, start, count)`)
  and a ctypes or pybind11 binding over the C++ kernel. Called from Python with numpy arrays (zero-copy buffers).
* Python research workflow benchmark: generate the dataset → run S strategies via (a) pure Python, (b) numpy-vectorized,
  (c) Rust FFI, (d) C++ FFI, (e) a remote Rust worker over gRPC, (f) a Python control plane plus Rust workers.

### 6.5 Measurements
1. Boundary microbenchmarks (`tools/boundary`, a Go client): Echo round trips with payloads of 64 B, 4 KB and 1 MB over each
   transport to the Rust worker. Single in-flight latency p50/p99, and throughput at 64 in flight.
2. Data by value vs by reference: the S=48, B=150,000 job with ship_data true vs false (6 MB of bars per task).
3. End-to-end jobs through each architecture: (i) a heavy job S=480, B=150,000, chunk 10; (ii) a small job S=4, B=2,000,
   chunk 1, under load (oha, c=16, 10 s): rps, p50 and p99.
4. Worker process cold start: exec → READY (hyperfine-style, 10 runs).
5. Failure recovery: during a heavy job, `kill -9` one of the 2 workers 300 ms in; measure job completion time vs baseline,
   correctness of the result, and the retry count. The worker supervisor restart time is the time from exec to READY.
