# V3: backend workloads

**Setup:** HTTP and WebSocket servers per SPEC §5, each using a production framework:
- **C:** kqueue + picohttpparser + yyjson, with libwebsockets for WebSocket.
- **C++:** Boost.Beast + glaze.
- **Rust:** axum + tokio.
- **Go:** net/http.
- **Node:** node:http with cluster.
- **Python:** FastAPI + uvicorn.

Every server ran with 6 threads, workers or processes. The load generator was `oha` for HTTP and `wsload` for WebSocket. Postgres 17, Redis 8 and NATS 2 ran natively on the same machine.

**Correctness:**
- Every server passes the 161-check HTTP contract and the WebSocket contract.
- Every JSON implementation reproduces the golden checksums.
- Every DB client gives count 210000 and sum_qty 115305000.

## HTTP
1. **For small payloads, the server isn't the bottleneck.** C, C++, Rust, Go and Node all serve 194–215k req/s for health and small market data (C, C++ and Rust also on strategies, orders and backtest; Go and Node 153–200k there). That's the ceiling of this one machine with `oha` running on it too. Python gets 73–91k.
2. **Larger responses and CPU work separate them:**
   - **Medium market data (~10 KB JSON):** C 198k, C++ 191k, Rust 170k, Node 112k, Go 77k, Python 58k req/s.
   - **Large market data (~500 KB JSON):** C++ 14.1k, C 9.1k, Rust 8.9k, Go 3.2k, Python 2.9k, Node 1.8k req/s. Node's p99 there is 81 ms, and Go's p99 jumps to 149 ms.
   - **Backtest, CPU work inside the request:** C, C++ and Rust stay near 200k, Node manages 153k, and Python drops to 11k because the GIL serializes the work.
3. **Latency:** with one connection, p50 is 34–38 µs for C, C++ and Rust, 54 µs for Node, 68 µs for Go and 88 µs for Python. At 1,024 connections, C, C++ and Rust p99 is 12–15 ms, Go 20 ms, Node 22 ms and Python 38 ms.
4. **Resources:**
   - **Idle RSS:** C, C++ and Rust 2–3 MB, Go 14 MB, Python 430 MB across 8 processes, Node 684 MB across 7 cluster processes.
   - **Under load:** Node peaks at 2.5–2.9 GB.
   - **Startup to READY:** C, C++, Rust and Go 21–27 ms, Node 162 ms, Python 419 ms.
5. **Burst of 10,000 fresh connections (no keep-alive):** all languages handled 33–43k connections/s with p50 under 3.5 ms.

{{table:v3/http_rps}}

{{table:v3/http_latency}}

{{table:v3/http_resources}}

{{table:v3/http_startup}}

## WebSocket
1. **At 100 and 1,000 clients with 10 ms ticks, every server delivers every message**, at 10k and 100k msg/s. Rust, C++ and C have the lowest latency (p50 0.5–0.6 ms at 100 clients). With 10% of clients deliberately slow, all servers keep the fast clients unaffected and drop nothing, so backpressure works everywhere.
2. **The 10,000-client and 1 ms-tick cases are overload tests on this machine, so check `ws_clients` before comparing them.**
   - **TypeScript and Python accepted only about 2,000 of 10,000 clients**, and about 340 of 1,000 at the 1 ms tick. Their good latency in those rows comes from serving 3–5× fewer clients.
   - At 1,000 clients and 1 ms ticks, a full feed would be 1M msg/s. **Go delivered 808k msg/s with only 792 drops.** C, C++ and Rust dropped millions of messages, correctly following the drop-on-full rule, while delivering 306–484k msg/s.
   - At 10,000 clients, no server got everyone connected. That's a machine-wide limit: about 16k ephemeral ports, and a listen backlog (somaxconn) of 128.
3. **Memory per connection:** C 8–24 KB, Python 19–33 KB, C++ 18–42 KB, Go 110–146 KB, Rust 140–201 KB (tokio-tungstenite buffers). Node uses 20 KB at 1,000 clients and grows above 1 MB per connection once it's overloaded.

{{table:v3/ws_throughput}}

{{table:v3/ws_clients}}

{{table:v3/ws_latency}}

{{table:v3/ws_resources}}

## JSON
1. **Parsing into typed structures with validation:**
   - **C (yyjson) is fastest, at 1.3–1.5 GB/s** on the medium, large and nested documents (0.8 GB/s on the small one, where C++ glaze leads at 1.24 GB/s). C++ glaze manages 0.9–1.2 GB/s overall.
   - **Go:** `encoding/json` manages only 107–120 MB/s. goccy/go-json is 4–6× faster.
   - **C++ nlohmann:** 91–116 MB/s, roughly 10× slower than glaze.
   - **Python:** msgspec reaches 450–600 MB/s, 5–8× the standard library.
2. **Serializing:** C++ glaze is fastest (1.7–2.3 GB/s). C (yyjson) and Rust (serde) follow at 0.8–1.5 GB/s.
3. **NDJSON streaming:** C++ 10.4M msgs/s, C 6.9M, go-goccy 4.9M, Rust 4.2M, python-msgspec 3.5M, Node 3.3M, Go stdlib 1.1M, Python stdlib 0.67M.
4. **GC:** Go stdlib paused for 2 ms in total over a full run. Python's GC paused for 342 ms and Node's for 39 ms.

The practical lesson is that **in Go, Python and C++, the choice of JSON library matters more than the choice of language.**

{{table:v3/json_parse}}

{{table:v3/json_serialize}}

{{table:v3/json_stream}}

## Database and queue
1. **The database is the bottleneck, not the language.** Single inserts are 23–28k/s and point reads 30–46k/s for every language.
2. **Bulk paths differ more:**
   - **COPY:** C++ 2.4M rows/s, Python (psycopg) 1.7M, Go 1.5M, C 1.3M. The Rust and Node drivers have no COPY.
   - **Redis pipelines:** Go 871k/s, Rust 792k/s, Node 481k/s, Python 215k/s.
   - **NATS pub/sub:** Go 4.4M, Rust 4.3M, C and C++ 4.0M, Node 1.8M, Python 0.36M msg/s.
3. **Python only falls behind when concurrency is involved.** With 16 concurrent DB clients it manages 25k ops/s, against 93–137k for the other languages, at a p99 of 1.6 ms.

{{table:v3/db_throughput}}

{{table:v3/db_latency}}

## Caveats and corrections made during the run
- **Load generator on the same machine.** `oha`, `wsload` and the databases share the 10 cores with the server. The HTTP figure of about 210k req/s is that combined ceiling, not a server limit.
- **Burst test redesigned.** The original 5-second no-keep-alive flood ran this Mac's client out of ephemeral ports: about 16k ports, each held 30 s in TIME_WAIT, which `sudo` would be needed to change. Every server failed it the same way. It is now a fixed burst of 10,000 fresh connections, with a 31 s pause before each one. C++ rep 0 still hit 77 port errors out of 10,000 (99.2% success), as shown in the blocked table.
- **WebSocket rerun.** The first WebSocket run crashed in the *runner*: the Rust server took more than 5 s to close 8,000+ connections, and the runner's kill call raised `EPERM`. That code is fixed, and all six languages were re-measured.
- **State per process.** In Python and Node, positions and order IDs live in each worker process, not in one shared map.

{{table:v3/blocked}}
