# Python (CPython 3.15) — notes

## Toolchain
* Interpreter: `/opt/homebrew/bin/python3.15` — CPython 3.15.0 (Homebrew, Clang 21), built with
  `--enable-optimizations --with-lto --with-tail-call-interp` (PGO + LTO + the tail-calling
  interpreter loop). Default (GIL) build.
* **JIT:** `sys._jit.is_available()` is `False`. The Homebrew build is not configured with
  `--enable-experimental-jit`, so `PYTHON_JIT=1` does nothing. All numbers are the specializing
  adaptive interpreter only. An experimental-JIT build would need a source build.
* **Free-threading:** the Homebrew interpreter is a GIL build (`Py_GIL_DISABLED=0`). The
  free-threaded interpreter comes from `uv python install 3.15t`, which resolves to
  **CPython 3.15.0rc1 free-threading build** (`cpython-3.15.0rc1+freethreaded-macos-aarch64-none`,
  Clang 22.1.3). uv offers no 3.15.0-final freethreaded build, so this is an rc versus the final
  release, which is a confound. It also has no JIT (`sys._jit.is_available()` is False).
  `src/python-ft/run_v*.sh` use it with `PYTHON_GIL=0`.
* NumPy 2.5.5 in `.venv` (made by `uv venv --python 3.15`), linked against Apple **Accelerate**
  for BLAS/LAPACK. It is used only by the `python-numpy` variants.
* `build.sh` creates or updates the venv, installs numpy and byte-compiles the modules
  (`compileall`). Python has no real build step.

## Entry points
| script | program | interpreter |
|---|---|---|
| `run_v1.sh` | `v1bench.py` (reference, pure Python) | python3.15 |
| `run_v2.sh` | `backtest.py` (pure Python + multiprocessing) | python3.15 |
| `run_v1_numpy.sh` | `v1bench_numpy.py` (lang `python-numpy`) | .venv python |
| `run_v2_numpy.sh` | `backtest_numpy.py` (lang `python-numpy`) | .venv python |

`../python-numpy/run_v1.sh` and `../python-numpy/run_v2.sh` delegate to the numpy scripts, so
the harness can treat `python-numpy` as its own language (`verify.py v2 python-numpy`).

`v1bench.py`, `common.py` and `backtest_core.py` are the reference implementation the goldens
come from, and they are unchanged.

## V2 `backtest.py`
* `--workers 0`: a plain list comprehension over `bt.run_strategy` in the main process. There is
  no multiprocessing import cost on the hot path (the module is imported, but no pool is created).
* `--workers W`: `multiprocessing.Pool(W)` via `mp.get_context(start_method)`, with
  `imap_unordered(_work, range(S), chunksize=1)` (dynamic, one strategy per task). Results are
  sorted by `s` before aggregation.
* `--start-method spawn|fork|forkserver` (default **spawn**, the macOS default since 3.8. Since
  3.14 the POSIX default is forkserver on Linux, and spawn is still the default on macOS).
  `fork` is unsafe on macOS with some system frameworks. Here it works, and it is much cheaper.
* Dataset sharing: `--share shm|copy|pickle` (default **shm**).
  * `shm`: the parent copies high/low/close (float64) and volume (int64) into **one**
    `multiprocessing.shared_memory.SharedMemory` block. Each worker attaches by name
    (`track=False`) and wraps the block zero-copy with `memoryview.cast('d')` and `.cast('q')`. The
    kernel (`backtest_core.run_strategy`, unchanged) indexes those memoryviews directly. This
    is the "generated once, shared read-only" layout of the spec, and it is what production code
    does with large arrays (usually with NumPy views on the shm buffer).
    Cost: indexing a memoryview is about 15–20% slower per element than indexing a list, because
    each read boxes a new float.
  * `copy`: the same shm block, but each worker calls `.tolist()` once in its initializer. That is
    one O(B) copy per worker, inside `spawn_ns`. The kernel then runs at list speed.
  * `pickle`: no shm. The lists go in as Pool `initargs`, so they are pickled by the parent and
    unpickled in every worker. With spawn this is the most expensive option (about 2x spawn_ns at
    B=150k), and it costs W full copies of memory.
* Timings:
  * `gen_ns`: `gen_dataset` only.
  * `spawn_ns` covers: copying into shm (or preparing the pickle initargs), `Pool(W)` creation,
    each worker starting up and running its initializer, and a readiness handshake. For the
    handshake, `pool.map(_ready, range(W), chunksize=1)` runs W tasks that each wait on a
    `multiprocessing.Barrier(W)`. The barrier is passed through the initializer, because sync
    primitives can only be inherited at process creation. Since no task can finish until all W
    workers are blocked in it, every worker is proven alive and initialized.
  * `compute_ns`: from the first `imap_unordered` call until all S results are back.
  * `total_ns`: measured from the first line of the script, before importing json and
    multiprocessing. Interpreter startup before that line is not included (the harness sees it
    in process wall time). Pool teardown (`close`/`join`) and the shm unlink happen *after* the
    JSON is printed.
* Indicative numbers (noisy machine, S=8, B=150k, W=4): spawn_ns is about 100 ms with spawn or
  forkserver and shm, about 250 ms with spawn and pickle, and about 20–40 ms with fork.
  With spawn, each worker is a fresh interpreter that re-imports `__main__` (backtest.py as
  `__mp_main__`), `backtest_core`, `common`, `json` and `multiprocessing`, and that cost is paid
  in parallel across the W workers. Per-task IPC (pickling `s` and the result tuple through
  pipes) is negligible next to a strategy run of about 20–25 ms.

### Why processes, not threads (the GIL)
The kernel is pure-Python bytecode doing float arithmetic: every operation creates or
destroys a boxed `float` and touches refcounts. In the default build only the thread holding the
GIL executes bytecode, so W threads run one at a time. They would give about 1x throughput
(slightly worse, from GIL handoff, every 5 ms by default via `sys.getswitchinterval()`). NumPy
or C extensions release the GIL inside their C loops, but this kernel never leaves the
interpreter. The idiomatic CPU-parallel answer in GIL CPython is `multiprocessing`: separate
interpreters, separate GILs. The cost is process startup, data that must be copied or shared
explicitly, and results that must be pickled back.

### What free-threaded 3.15t would change
On a `python3.15t` (PEP 703/779) build, `concurrent.futures.ThreadPoolExecutor` or plain threads
could run `run_strategy` truly in parallel over the **same lists** in one process:
* no spawn or re-import (thread start takes microseconds)
* no shm, copy or pickle step
* results returned as plain objects

So spawn_ns would drop to near 0, and scaling would be limited only by cores and by contention
on shared objects. This kernel only *reads* the shared lists, which is cheap thanks to
per-object biased refcounting, though reads of shared list items still touch refcounts.
Free-threaded builds have historically cost about 5–10% single-thread speed versus the GIL build.
Since 3.14, the specializing interpreter is enabled in free-threaded builds.
Subinterpreters (`concurrent.interpreters`, 3.14+) are another in-process option. Each has its
own GIL, but data has to cross through shareable types or memoryviews, much like shm.

## `python-numpy` variants (separately labelled, different algorithms)
### `backtest_numpy.py`: different algorithmic layout
It loops over the bars **once** and advances all S strategies per bar. All per-strategy state
(EMAs, cash, qty, entry_cost, peak, max_dd, trade counters) lives in length-S NumPy arrays.
It performs the same elementwise IEEE ops in the same order as SPEC 2.4, so the results are
**bit-identical** to the goldens. Verified: `verify.py v2 python-numpy quick` and `full`
all pass, and so does a cross-check against the reference at S=200 (non-zero thresholds) on the
default, extreme and missing datasets.
* qty is a float64 array holding `floor(...)` (an integer-valued double). The reference's
  `int(floor(x))` followed by `float(q)` round-trips exactly below 2^53.
* `peak = maximum(peak, equity)` and `max_dd = maximum(max_dd, dd)` are equivalent to the
  reference's `if >` updates (NaN bars are skipped for the whole bar, before any update).
* Entry and exit masks are evaluated per bar. The masked updates (`np.where`) only run when a mask
  is non-empty, because trades are rare.
* `--workers` is accepted and ignored (warning on stderr). The output always has `workers: 0` and
  `spawn_ns: 0`.
* Performance character: about 25 ufunc calls per bar, each with fixed overhead of hundreds of
  ns. It barely beats the scalar loop at S=48 (about 0.9 s vs 1.0 s at B=150k). Its cost is
  almost independent of S, so at S=480 it takes about 1.3 s vs about 10 s.

### `v1bench_numpy.py`
| workload | numpy formulation | exact? |
|---|---|---|
| noop | (measures interpreter + numpy import start-up) | — |
| matmul | `A @ B` (BLAS dgemm, Accelerate), `C.sum()` (pairwise) | **no**: tolerance |
| mem_seq | `arr.sum(dtype=uint64)` per pass, then `& 0xFFFFFFFF` | yes |
| sort_std | `np.sort` (uint32; NumPy's SIMD/introsort), `(data ^ arange).sum(uint64)` | yes |
| binary_search | cumsum for A, `np.searchsorted(side='left')` = lower_bound | yes |
| trading_seq | `backtest_numpy.run_vectorized` | yes |

* **matmul tolerance:** Accelerate reorders and fuses (FMA) the dot products, and `C.sum()` uses
  pairwise summation. The `%.6f` strings match, but the bits differ. At n=384 the sum is 67 ulp
  off (relative about 1e-14) and c00 is 3 ulp off. At n=32 both are 1 ulp off. The spec allows
  1e-9 relative.
* Data generation still uses the serial xorshift32 stream in pure Python, which is timed as the
  spec requires. It dominates mem_seq, sort_std and binary_search.
* Not applicable, so those workloads exit with status 3:
  * int_arith, float_arith: serial recurrences
  * mem_random: a dependent pointer chase
  * hashmap: dict semantics
  * merge_sort: the spec mandates the hand-written algorithm
  * **hashing**: FNV-1a is a serial per-byte dependency (`h = (h ^ b) * p`), so it cannot be
    vectorized
  * lcs_dp: a serial DP dependency
  * bfs: would need scipy.sparse.csgraph

## Verification status
* `verify.py v1 python test`: ALL PASS
* `verify.py v2 python quick`: ALL PASS (spawn + shm)
* `verify.py v2 python full`: ALL PASS (W0 and W4, including S480 and long B=2M)
* All start-method and share combinations give identical hashes (checked at S48 B5000 W3).
* `verify.py v2 python-numpy quick` and `full`: ALL PASS
* `verify.py v1 python-numpy test`: noop, mem_seq, sort_std, binary_search and trading_seq pass.
  matmul FAILs the string compare on `_bits` only (that is the expected BLAS tolerance). The other
  8 workloads exit 3 (not applicable). Full-size mem_seq, sort_std, binary_search and
  trading_seq also match the `.full` goldens.

`v1bench.py` is unchanged. `backtest_core.run_strategy` now delegates to a new
`run_params(fast, slow, th, ...)`, which the HTTP server needs. The arithmetic is unchanged and all goldens still pass.

## GIL experiment (`--mode threads`)
`backtest.py --mode threads --workers W` starts W `threading.Thread`s over the **same plain lists**.
The threads pull strategy indices from a shared counter under a `threading.Lock`, one at a time,
and write their results into a preallocated list.
* `spawn_ns` runs from thread creation until all W threads and main have met at a `threading.Barrier(W+1)`.
* `compute_ns` runs from releasing an Event until all threads are joined.
* The output adds `mode: "threads"` and `gil_enabled`.

| entry | interpreter | what it shows |
|---|---|---|
| `src/python-threads/run_v2.sh` | Homebrew 3.15.0 (GIL) | threads serialize on the GIL: W=3 runs as fast as W=0 (both about 33 ms at S48 B5000) |
| `src/python-ft/run_v2.sh` | 3.15.0rc1t, `PYTHON_GIL=0` | true parallel threads: W=3 takes about 14 ms against 37 ms at W=0 (S48 B5000) |
| `src/python-ft/run_v1.sh` | 3.15.0rc1t | free-threading overhead on single-threaded code (V1 test sizes are similar; compare full runs) |

All three pass verification: `verify.py v2 python-ft quick`, `verify.py v2 python-threads quick`
and `verify.py v1 python-ft test`. W=0 is identical in every mode (sequential in main).

## V3

### `httpserver.py` (port 8106): FastAPI + uvicorn (uvloop, httptools), orjson, Pydantic v2
* **`--threads T` means T processes.** Each process runs one uvicorn server and one
  event loop, and all of them share ONE listening socket bound by the parent. That is the model
  `uvicorn --workers T` uses.
  * The supervisor is custom (spawn context), for two reasons. Every worker needs its index, and
    the parent prints `READY <port>` only after **every** worker has finished uvicorn startup (each
    one reports through an mp.Queue).
  * T=1 serves in the main process.
  * SIGTERM or SIGINT to the parent terminates the workers. The bench script also kills the whole
    process group.
* **State is per process:** the strategy map, order counter and positions.
  * Ids are interleaved: `id = k*T + idx` (k = 1, 2, ...). They are unique server-wide and
    increase within each process, but are not globally monotonic.
  * **Positions are per process**, the same model as the TypeScript cluster. With T>1, orders for one
    symbol that the kernel balances onto different workers see different positions. So the
    contract check "orders concurrent: final position" FAILS at T>1 by design, and all 161 checks
    pass at T=1. Making positions exact across processes would take shared memory with a lock,
    or Redis.
  * Within a process every handler is `async def`, with no `await` between the read and write of
    a counter or position. The single event loop therefore makes them atomic, which is the
    per-process equivalent of the spec's lock.
* **Validation:** Pydantic v2 models in strict mode.
  * Rejected: `12.0` for an int, bools, numeric strings, NaN and Infinity.
  * A JSON int is accepted for a number.
  * Cross-field rules use `model_validator`: slow > fast, and limit_price present iff the order is a limit order.
  * Bodies are parsed with `Model.model_validate_json(await request.body())`, so pydantic-core
    parses and validates the JSON in one pass and the Content-Type header is ignored. FastAPI's
    declared-body form returned 400 for clients that send no `application/json`, and it runs
    `json.loads` before validation.
  * Every error returns 400 `{"error": ...}`. Unknown paths and wrong methods (405) are mapped to 404.
* **Responses:** `orjson.dumps` (shortest round-trip doubles) in a plain `Response`, which skips
  FastAPI's response-model encoding. Rows for `/marketdata` are built for each request from the
  columnar dataset lists, with no caching.
* **`/backtest`** runs the pure-Python kernel **inline in the async handler**, so it blocks that
  worker's event loop for its whole duration: about 0.3 ms per 1000 bars. That is the realistic
  behaviour being measured: one CPU-heavy request stalls every other connection on that worker.
  * `await loop.run_in_executor(process_pool, ...)` would keep the loop responsive, but adds IPC
    and does not add throughput beyond T.
  * A thread executor would not help under the GIL.
* uvicorn options: `access_log=False`, `log_level=warning`, no server or date header, `lifespan=off`,
  `backlog=4096`.

### `wsserver.py` (port 8206): the `websockets` library (asyncio on uvloop)
* **Single process, single event loop; `--threads` is ignored.** A broadcast hub needs all clients
  in one place. Fanning out across processes would need a broker (Redis or NATS pub/sub), which is
  a different architecture.
* `/stats` is served on the same port through websockets' `process_request` hook. Other non-`/ws`
  paths return 404.
* **Publisher:** an absolute-deadline loop (`loop.time()`), which avoids drift. Each tick is
  serialized once (`ts` = `time.time_ns()//1000`, taken right before `json.dumps`) and goes
  `put_nowait` into every client's `asyncio.Queue(maxsize=1024)`. If a queue is full, the message
  is dropped for that client only and counted in `dropped`. `published` counts ticks.
* **Clients:** one sender task per client awaits `ws.send()`, which applies the websockets write
  high-water mark, and `sent` counts completed sends. Incoming client messages are read and discarded.
* **Other settings:**
  * permessage-deflate is disabled (`compression=None`).
  * Keepalive pings are disabled (`ping_interval=None`), as in the other implementations.
  * RLIMIT_NOFILE is raised to 65536 at startup, so 10k clients can connect.
* Contract `scripts/contract_ws.py 8206`: PASS.

### `jsonbench.py`: three entries
| lang | run script | parse + validate | serialize |
|---|---|---|---|
| `python` | `run_json.sh` | stdlib `json.loads`, then explicit type checks into `@dataclass(slots=True)` (`type(v) is int` rejects bool) | explicit `to_obj()` dicts, then `json.dumps(separators=(",",":"))` |
| `python-orjson` | `../python-orjson/run_json.sh` | `orjson.loads` plus the same explicit validation and dataclasses | `orjson.dumps(dataclass)` (native dataclass support) |
| `python-msgspec` | `../python-msgspec/run_json.sh` | `msgspec.json.Decoder(Struct)`, typed decode and validation in one C pass (`Literal["buy","sell"]` for side) | `msgspec.json.Encoder` |

* All checksums and stream aggregates equal `expected/json/checksums.json` for all three entries.
* Each document is also round-tripped: our own serialized output is re-parsed and must give the same checksum.
* `gc_pause_ns` comes from `gc.callbacks`. For stdlib it is significant, about 0.5 s total in a
  full run, because of the object-heavy dataclass trees.
* `alloc_*` is null.

### `dbbench.py`
* **PostgreSQL:** psycopg 3.3, sync, libpq binary wheel, `prepare=True`, autocommit.
  * Batch insert is one 1000-row multi-row parameterized INSERT per batch.
  * `pg_copy` is an extra phase: `cursor.copy(...).write_row` into a side table `ticks_copy`, which
    is dropped afterwards. It runs after the verify step, so it does not affect it.
  * `pg_concurrent` uses `psycopg_pool.ConnectionPool(16)` and **16 OS threads**, checking out a
    connection per op. libpq releases the GIL while it waits on I/O, so threads are the idiomatic
    choice with sync psycopg. The Python-side work per op still serializes on the GIL.
* **Redis:** redis-py, sync. `pipeline(transaction=False)` sends batches of 100.
* **NATS:** nats-py, asyncio on uvloop.
  * The subscriber uses `pending_msgs_limit` = N+1, so it never becomes a slow consumer.
  * Request/reply uses a responder on its own connection.
* `--tag T` namespaces the table, keys and subjects (as in the Rust entry). `--only pg,redis,nats`
  selects which systems to run.
* One test run (`--tag pytest`) gave verify `{count: 210000, sum_qty: 115305000, ok: true}`, and
  every phase completed (500000/500000 messages received).

### Run scripts
`run_http.sh`, `run_ws.sh`, `run_json.sh` and `run_db.sh` all use the venv Python.

## V4 (SPEC 6)

### Build
`sh build.sh` (venv also gets aiohttp, grpcio, protobuf; builds `ffi/cpp/libtlbcpp.dylib`).
The Rust FFI (`ffi/rust/tlb_rust.so`) is built by its own `ffi/rust/build.sh`.

### `POST /jobs` on `httpserver.py` (SPEC 6.3, Architecture A)
* Run: `.venv/bin/python httpserver.py --port 8106 --threads 1 --pool N`.
* `--pool N`: a persistent `ProcessPoolExecutor(N)` (spawn), created and warmed (N processes up) before
  READY. Tasks go to it with `loop.run_in_executor`, so the event loop stays free. `--pool` needs
  `--threads 1` (the T>1 server processes are daemonic and cannot have children). `--pool 0` (default,
  V3 runs unchanged): /jobs runs its tasks inline and sequentially, blocking the loop.
* ship_data=false: each pool process generates and caches the dataset per (dataset, bars) on first use.
  ship_data=true: the server generates it once and the bars are pickled into every task (data by value).
* SIGTERM/SIGINT shut the pool down (uvicorn re-raises the signal after its shutdown; a Python-level
  handler turns that into SystemExit so the pool's workers do not leak). SIGKILL of the server does leak them.
* Shared code: `jobs.py` (validation with the same limits and messages as TypeScript `jobs.ts`,
  task split, pool task, SPEC 2.5 reply). Reply also has `retries: 0`.

### `controlplane.py` (SPEC 6.2, port 8306)
* Run: `.venv/bin/python controlplane.py --port 8306 --workers 'grpc://127.0.0.1:50051?threads=4,...'
  [--inflight K] [--task-timeout-ms 30000] [--worker-threads 4]`. Prints `READY 8306`.
* asyncio on uvloop, aiohttp server. Clients: grpc.aio (bytes in, JobResponse out), aiohttp
  (`POST /run` JSON; NaN goes out as `null`), nats-py (`sim.run`, `Sim-Error` header = worker error),
  UDS (one pipelined connection per worker, replies in order; a timeout drops the connection).
* Scheduler is the TypeScript one: least `inflight/threads` worker, failed workers avoided for 0.5 s,
  a failed task goes back to the queue head on a different worker, up to 3 retries, else 502.
* Shipped bars are protobuf-encoded once per (dataset, bars) and appended to each task's header bytes.
* Not done: the control plane does not write the `--shm` dataset file (the TypeScript one does not either).

### `research_bench.py` (SPEC 6.4)
`.venv/bin/python research_bench.py --strategies S --bars B --dataset D --methods abcdef --chunk C
--ship-data 1 --worker 127.0.0.1:50051 --controlplane http://127.0.0.1:8306`
(a) pure Python, (b) numpy, (c) Rust FFI, (d) C++ FFI, (e) a Rust worker over gRPC (all tasks in flight
on one channel), (f) POST /jobs to the Python control plane. One JSON line with `gen_ns` and per method
`run_ns` + aggregate + `match` (vs the expected/v2 golden, else vs the first method).

### Verification (correctness only, no timed runs)
* `ffi/cpp/check.py [--all]`: all 11 goldens bit-exact (per strategy and aggregate), with the dataset
  from Python (numpy buffers) and generated natively in C++; both datasets identical.
* `check_jobs.py PORT [--heavy]` (works on any /jobs endpoint): 8 edge datasets x chunk 1/7/48/1000 x
  ship_data true/false, plus S48/S480 B150000, defaults, 12 invalid bodies -> 400.
  httpserver `--pool 4` and `--pool 0`: 285/285. `contract_http.py 8106` still 161/161.
  controlplane with Rust simworkers: grpc (2 workers), http-json, uds: 285/285 each.
* **nats + ship_data at B=150000 fails** (MaxPayloadError): the bars are about 4.2 MB and the NATS server
  runs with the default 1 MB max_payload (`scripts/services.sh`). `scripts/services.sh` now passes `--max_payload 8MB`;
  the running server had not been restarted, so these two cases are unverified. Everything else on nats passes (283/285).
* Failure recovery: `kill -9` of one of 2 workers 0.5 s into an S=9600 B=150000 job (grpc, uds, http):
  result identical to the run without the kill, retries 3-4. `--task-timeout-ms 5` gives 502 after 4 attempts.
* research_bench: methods a-f all match the goldens on missing, zero_volume, extreme, flat, losing,
  default S48 B150000, and agree on S200 B3000 chunk 13.
