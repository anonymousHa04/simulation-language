# Final recommendation: languages and architecture for the trading platform

All numbers come from real runs on one Apple M4 (10 cores, 16 GB RAM), timed one at a time. The V1–V4 reports have every table, its variability and the caveats. Every result here was checked against golden outputs, so the comparisons are between correct implementations.

## Scorecard

| | C | C++ | Rust | Go | TypeScript | Python |
|---|---|---|---|---|---|---|
| Trading kernel, 1 thread (× C) | 1.00 | 1.00 | **0.98** | 1.39 | 3.38 | 65.8 |
| V2 heavy, best W (ms) | 25.3 | 24.9 | **23.2** | 31.2 | 125 | 2,190 (multiprocessing) |
| Parallel speedup at 10 cores | 6.6× | 6.7× | 6.6× | **7.1×** | 2.8× | 4.6× |
| HTTP, 10 KB JSON (k req/s) | **198** | 191 | 170 | 77 | 112 | 58 |
| HTTP p99 at 1,024 connections (ms) | 14.9 | **12.2** | 14.5 | 20.0 | 21.9 | 37.7 |
| WebSocket, 1,000 clients × 1 ms tick (k msg/s, all clients connected?) | 469 (yes) | 484 (yes) | 306 (yes) | **808 (yes)** | 283 (342 of 1,000) | 249 (336 of 1,000) |
| JSON parse, large document (MB/s, best library) | **1,407** | 1,131 | 632 | 671 (goccy) | 440 | 513 (msgspec) |
| Server idle RSS (MB) | **2.0** | 2.9 | 2.7 | 14.4 | 684 | 430 |
| Server startup to READY (ms) | 21.6 | 24.4 | **20.5** | 26.7 | 162 | 419 |
| Memory safety | no | partial | **yes** | yes (GC) | yes (GC) | yes (GC) |

The quantitative pattern is simple:
- C, C++ and Rust form the top tier for computation and I/O.
- Go is about 1.4× slower on a single thread but scales best across cores, and it has the best WebSocket fan-out under overload.
- Node is fine for I/O-bound HTTP but weak for computation (2.8× maximum parallel speedup) and heavy on memory.
- Python shouldn't run the computation itself. Behind a Rust binding, though, it gets within about 1% of native speed: 17.6 ms against 17.4 ms for Rust's trading kernel.

**On the split architecture:** V4 shows that splitting into a control plane plus compute workers costs almost nothing on heavy jobs. The Go control plane with Rust workers takes 31 ms, against 30 ms for Rust in-process. On small jobs the extra process hop cuts throughput 3–6×, from 88k to 14–26k req/s, while p99 stays at or under 2 ms. Failure handling works: when a worker is killed mid-job, the job still finishes correctly, about 0.2 s later, after 4 retries.

## Architecture 1: Performance-first (latency-critical trading path)
- **Market-data and order gateways:** Rust (axum/tokio). C++ is the alternative if the team already has deep C++ and Boost experience.
- **Strategy and risk computation:** in-process in the same Rust services for small, latency-sensitive jobs (A/Rust: p50 0.57 ms). The hop to separate workers costs 3–6× throughput on small jobs.
- **Heavy backtests:** Rust workers on the same host, with data passed by reference (a dataset name or a shared-memory file) over Unix sockets. That's 4.6–5.4 ms against 17.6 ms for sending the bars inside the request.
- **Data:** Postgres with COPY for bulk loads, and Redis pipelines.
- **Why Rust over C and C++:** it matches them on speed (it's the fastest in V1 and V2), and memory safety removes a whole category of production incidents for no runtime cost. C stays reasonable only for small, already-proven components.
- **Costs:** the steepest learning curve. Rust's WebSocket stack uses the most memory per connection (140–201 KB), so plan capacity for that, or use C++ for the fan-out tier. The Rust and Node Postgres drivers have no COPY.

## Architecture 2: Balanced (recommended default)
- **API, orchestration, WebSocket fan-out and the job control plane:** Go. Use net/http and goroutines, with protobuf or goccy/go-json rather than `encoding/json`, which parses at about 110 MB/s against 670 MB/s for goccy. Go had the best WebSocket delivery under the 1 ms-tick overload (808k msg/s, 792 drops), the fastest worker cold start (16.6 ms), and clean retry and recovery.
- **Compute:** Rust workers behind the Go control plane over NATS (queue group `workers`) or gRPC.
  - NATS was within 10% of Unix sockets on small jobs (23.7k req/s), and it gives load balancing and multi-host scale-out with nothing else to run.
  - On heavy jobs this split is as fast as in-process computation.
- **Research:** Python calling the *same* Rust kernel through PyO3, which is 52× faster than numpy and 57× faster than pure Python on the trading kernel. Researchers and production then share one implementation and get bit-identical results.
- **Why this is the default:** close to top-tier performance where it matters (31 ms against 30 ms for in-process Rust on heavy jobs), a simpler language for most of the code, quick hiring, and a single compute kernel.

## Architecture 3: Early-stage (speed of development first)
- **One Python service:** FastAPI with msgspec, which parses 5–8× faster than the standard JSON library. Researchers and backend developers work in the same language.
- **From day one, move the trading kernel into a Rust or C++ binding** (PyO3 or ctypes). That's 18 ms against 1,005 ms for pure Python, and it's the one optimization that matters most. Nothing else in this list needs to change early.
- **Shared state (positions, order IDs) goes in Postgres or Redis, not in process memory.** Uvicorn workers are separate processes, as the V3 limitation notes.
- **Scaling path:**
  1. When CPU-heavy requests start to saturate the Python workers, add a control plane with Rust workers (the Python control plane plus Rust workers runs heavy jobs in 33 ms).
  2. When concurrent load reaches the limits seen here, move the API to Go. Python handled about 6k small jobs per second through its control plane, 25k concurrent DB ops per second, and about 2,000 WebSocket clients.
- **TypeScript is an alternative** for teams that are already Node-first. It handles I/O-bound HTTP well (112–201k req/s), but uses 0.7–2.9 GB of RAM and scales poorly for computation.

## Target deployment: local compute host + shared GPU host
This is the chosen deployment. It applies Architecture 2 to two machines: all computation stays on one local host, and model inference (LLMs and ML models) runs on a shared GPU host.

```
┌──────────────────────── Compute host (local) ─────────────────────────┐
│  Go API + control plane ──Unix socket + shared memory──► Rust workers  │
│        │                                                 (kernel)      │
│        │ NATS (local, events)     Postgres · Redis                     │
│  Python research (PyO3 → Rust kernel, in-process)                      │
│  TypeScript UI (dashboards, explorers) via the Go API                  │
└────────┬──────────────────────────────────────────────┬────────────────┘
         │ HTTP / gRPC (OpenAI-compatible API)           │
┌────────▼──────────────────────────────────────────────▼───────────────┐
│                     Shared GPU host                                   │
│  Model gateway (queue + priority) ──► LLM server (vLLM / llama.cpp)   │
│                                   └─► ML model server (Triton / ONNX) │
└───────────────────────────────────────────────────────────────────────┘
```

### Services
| Service | Language | Role |
|---|---|---|
| api-gateway / control plane | Go | REST and WebSocket, auth, job splitting, retries, WebSocket fan-out |
| compute-worker | Rust | Runs the kernel: backtests, sweeps, risk, signals |
| orders + risk | Go or Rust | Order intake, positions, pre-trade checks (risk kernel linked in-process) |
| research | Python + PyO3 | Notebooks, statistics, ML; submits large sweeps to the control plane |
| web-ui | TypeScript | Dashboards and visualisation only, no computation |
| model gateway | Go | Front of the GPU host: queue, priorities, quotas, result cache |
| LLM / ML serving | vLLM or llama.cpp; Triton or ONNX Runtime | News and filings summaries, sentiment, research assistant; forecasting, embeddings |
| storage | Postgres, Redis | Trades and history (COPY for bulk); cache and shared state (positions, order IDs) |

### Compute host: use the transports that measured fastest on one machine
| Path | Choice | Measured |
|---|---|---|
| Control plane → workers | Unix socket | 25.9k small jobs/s (best of 4 transports); 5–23 µs per 64 B round trip |
| Bulk data to workers | Shared memory (mmap) or a worker-side cache | 4.6–7.0 ms, against 11–25 ms shipped as protobuf and 53–291 ms as JSON |
| Research → kernel | PyO3, in-process | 17.6 ms for S=48, B=150,000, against 17.4 ms for native Rust |
| Events between services | NATS (local) | 4.3–4.4M msg/s pub/sub (Go, Rust); optional if Unix sockets cover every job path |
| Small latency-critical calls | In-process | The cross-process hop costs 3–6× throughput on tiny jobs |

### GPU host rules
1. **The GPU is never on the order path.** Model outputs are produced asynchronously and written to Redis or Postgres, and trading logic reads the stored value.
2. **Priority queues at the gateway:** production signals, then interactive research, then batch jobs.
3. **One gateway per GPU,** so the servers can batch requests. Batching is where vLLM and Triton get most of their throughput.
4. **Cache results** by content hash, so the same news item is never processed twice.
5. **Store the model name and version with every output,** so backtests that use model signals can be reproduced.
6. **Isolate tenants** with MIG or time-slicing on NVIDIA, or separate server instances per model, and track GPU memory per team.

### State and failure
- **No state in process memory.** Positions, order IDs and sessions live in Postgres or Redis, so any service can restart. In the V3 implementations, Python and Node keep this state per process.
- **Retries and idempotent tasks.** When a worker was killed mid-job, the job was still correct after 4 retries, finishing about 0.2 s later, and a restarted worker was READY in about 12 ms. Use NATS JetStream for orders and fills if a message must not be lost while a consumer is down. JetStream wasn't benchmarked.

### Growth path
- **One host:** run the services with Docker Compose. The repo's `docker-compose.yml` covers Postgres, Redis and NATS; benchmark numbers come from native services.
- **More compute:** move the workers to their own machines first. They're stateless and scale independently. They then switch from Unix sockets to NATS, with datasets fetched by ID from an object store and cached locally.
- **Keep orders and risk together.** That's the path where every network hop costs you.

### Not measured
- **GPU and model serving:** no LLM latency, GPU throughput or model-serving cost was measured. This benchmark covered CPU languages and transports only.
- **Network distance:** every compute-host number above comes from the same single machine, so it applies directly to this deployment. The GPU host is a network hop away, so model calls add its round-trip time.

## What to avoid
- **Pure-Python or numpy computation on path-dependent strategy logic.** It's 60–66× slower than C even with numpy.
- **Node worker_threads for CPU-bound work.** They top out at 2.8×, and get slower past 6 threads on small jobs.
- **HTTP+JSON for bulk data between services.** Shipping 6 MB by value takes 53–291 ms, against 11–25 ms over the binary transports.
- **Sending full datasets with every request** when the worker can cache them or map them from shared memory.

## Limits of this study
- **One host, loopback networking only.** On real networks, every boundary number gets the network round trip added.
- **Load generators shared the machine,** which caps HTTP at about 210k req/s.
- **WebSocket results at 10,000 clients are bounded by macOS:** about 16k ephemeral ports and a listen backlog of 128.
- **Two C++ transport results (HTTP+JSON with large bodies, NATS at 64 B) look implementation-specific,** and their root cause wasn't found (see the V4 report).
- **The spec-size recovery test finished before the worker was killed.** A job 80× larger was used to measure real recovery.
