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

_oha, keep-alive, per-scenario concurrency (see bench_v3_http.py); median ±half-IQR over reps. Unit: requests/s._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| health | 210,798 ±155 | 213,015 ±214 | 211,234 ±250 | 200,567 ±55.0 | 201,195 ±233 | 91,495 ±244 |
| md_small | 211,222 ±384 | 213,393 ±502 | 209,858 ±115 | 194,427 ±287 | 199,447 ±608 | 81,544 ±1,119 |
| md_medium | 197,546 ±689 | 191,073 ±184 | 169,515 ±662 | 76,630 ±187 | 112,268 ±451 | 57,920 ±1,060 |
| md_large | 9,097 ±51.4 | 14,100 ±31.2 | 8,910 ±13.1 | 3,169 ±5.31 | 1,815 ±22.3 | 2,858 ±3.29 |
| strategies | 211,549 ±232 | 212,888 ±361 | 207,416 ±406 | 198,952 ±921 | 180,279 ±57.3 | 73,704 ±51.0 |
| backtest | 214,888 ±233 | 202,342 ±737 | 197,849 ±328 | 174,225 ±1,484 | 153,247 ±683 | 11,146 ±33.0 |
| orders | 211,818 ±140 | 213,588 ±185 | 209,146 ±306 | 198,818 ±1,038 | 182,651 ±536 | 73,230 ±425 |
| conc_1 | 27,759 ±68.0 | 27,972 ±25.1 | 25,275 ±36.3 | 14,387 ±86.3 | 17,873 ±105 | 11,121 ±19.0 |
| conc_16 | 167,717 ±267 | 158,157 ±156 | 148,704 ±134 | 85,030 ±376 | 96,935 ±544 | 51,647 ±616 |
| conc_256 | 201,097 ±516 | 195,927 ±340 | 176,071 ±511 | 87,279 ±495 | 111,194 ±371 | 57,714 ±334 |
| conc_1024 | 198,367 ±652 | 194,475 ±574 | 171,795 ±945 | 86,500 ±338 | 107,847 ±587 | 55,374 ±1,072 |
| fixed_rate_10k | 9,995 ±0.47 | 9,995 ±0.16 | 9,996 ±0.30 | 9,995 ±0.27 | 9,995 ±0.78 | 9,996 ±0.071 |
| sustained | 198,882 | 194,878 | 171,397 | 88,821 | 113,557 | 58,444 |
| burst_noka | 42,484 ±745 | 40,458 ±954 | 42,755 ±936 | 39,884 ±1,285 | 37,700 ±759 | 33,606 ±1,157 |

_Median over reps of oha p50 / p99 (ms)._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| health | 0.30 / 0.72 | 0.27 / 1.18 | 0.29 / 0.59 | 0.26 / 1.24 | 0.23 / 1.93 | 0.53 / 2.74 |
| md_small | 0.29 / 0.96 | 0.25 / 1.33 | 0.29 / 0.60 | 0.26 / 1.37 | 0.24 / 1.79 | 0.57 / 3.25 |
| md_medium | 0.26 / 1.50 | 0.33 / 0.98 | 0.36 / 0.77 | 0.37 / 4.34 | 0.49 / 1.87 | 0.83 / 4.01 |
| md_large | 6.34 / 17.1 | 3.94 / 9.27 | 7.16 / 13.7 | 8.24 / 149 | 32.7 / 80.6 | 20.1 / 54.2 |
| strategies | 0.29 / 0.93 | 0.26 / 0.96 | 0.30 / 0.60 | 0.25 / 1.35 | 0.27 / 1.75 | 0.60 / 4.00 |
| backtest | 0.23 / 1.58 | 0.27 / 1.46 | 0.30 / 0.73 | 0.29 / 1.43 | 0.34 / 1.59 | 5.03 / 14.5 |
| orders | 0.29 / 0.91 | 0.26 / 1.01 | 0.30 / 0.60 | 0.25 / 1.30 | 0.27 / 1.75 | 0.66 / 3.39 |
| conc_1 | 0.0353 / 0.046 | 0.0343 / 0.0459 | 0.0382 / 0.0522 | 0.0683 / 0.0904 | 0.0543 / 0.0717 | 0.0883 / 0.11 |
| conc_16 | 0.09 / 0.20 | 0.0953 / 0.21 | 0.10 / 0.19 | 0.16 / 0.54 | 0.13 / 0.55 | 0.26 / 1.25 |
| conc_256 | 1.12 / 5.37 | 1.29 / 3.25 | 1.34 / 3.36 | 2.75 / 6.36 | 2.09 / 6.51 | 4.03 / 11.9 |
| conc_1024 | 4.72 / 14.9 | 4.93 / 12.2 | 5.37 / 14.5 | 11.2 / 20.0 | 8.44 / 21.9 | 15.8 / 37.7 |
| fixed_rate_10k | 0.24 / 1.09 | 0.25 / 1.08 | 0.27 / 1.26 | 0.34 / 1.76 | 0.21 / 0.49 | 0.31 / 0.76 |
| sustained | 0.26 / 1.46 | 0.32 / 1.00 | 0.36 / 0.74 | 0.54 / 2.91 | 0.47 / 1.86 | 0.84 / 3.90 |
| burst_noka | 2.73 / 9.14 | 2.86 / 8.99 | 2.70 / 8.45 | 2.97 / 7.71 | 3.10 / 7.07 | 3.49 / 7.52 |

_Server process tree: CPU cores used / peak RSS MB (median over reps)._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| health | 2.81 / 3.88 | 3.93 / 3.72 | 3.52 / 6.16 | 4.19 / 25.8 | 4.65 / 798 | 5.46 / 432 |
| md_small | 3.00 / 5.23 | 4.07 / 3.90 | 3.72 / 6.42 | 4.34 / 27.9 | 4.74 / 844 | 5.46 / 433 |
| md_medium | 5.06 / 7.37 | 5.09 / 7.70 | 4.88 / 7.01 | 5.08 / 29.1 | 5.39 / 1,199 | 5.68 / 433 |
| md_large | 5.74 / 116 | 5.70 / 37.4 | 5.75 / 70.1 | 5.90 / 133 | 6.23 / 2,866 | 5.96 / 460 |
| strategies | 3.05 / 296 | 4.18 / 426 | 3.87 / 602 | 4.68 / 826 | 5.06 / 2,845 | 5.49 / 1,303 |
| backtest | 4.39 / 396 | 4.83 / 598 | 4.55 / 789 | 5.21 / 1,556 | 5.23 / 2,727 | 5.81 / 1,733 |
| orders | 3.02 / 396 | 4.18 / 598 | 3.86 / 640 | 4.69 / 1,635 | 5.00 / 1,843 | 5.50 / 1,733 |
| conc_1 | 0.36 / 396 | 0.43 / 527 | 0.46 / 640 | 0.99 / 1,650 | 0.59 / 1,973 | 0.79 / 1,733 |
| conc_16 | 4.33 / 396 | 4.52 / 527 | 4.56 / 640 | 5.44 / 1,651 | 5.22 / 1,975 | 5.37 / 1,733 |
| conc_256 | 4.67 / 400 | 5.01 / 536 | 5.14 / 647 | 5.53 / 1,657 | 5.56 / 2,366 | 5.68 / 1,737 |
| conc_1024 | 4.55 / 116 | 4.80 / 569 | 5.12 / 679 | 5.53 / 1,657 | 5.61 / 2,540 | 5.65 / 1,758 |
| fixed_rate_10k | 0.45 / 116 | 0.51 / 570 | 0.60 / 679 | 1.26 / 1,638 | 0.54 / 2,573 | 1.10 / 1,758 |
| sustained | 5.07 / 55.9 | 5.09 / 570 | 4.92 / 493 | 5.52 / 1,690 | 5.44 / 2,522 | 5.65 / 1,758 |
| burst_noka | 0.038 / 2.62 | 0.068 / 3.51 | 0.078 / 3.56 | 0.092 / 23.3 | 0.20 / 797 | 0.24 / 432 |

_Server exec -> READY (10 cold starts), idle RSS after start, process count._

| metric | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| ready_ms | 21.6 ±0.90 | 24.4 ±0.68 | 20.5 ±1.05 | 26.7 ±2.41 | 162 ±5.55 | 419 ±2.07 |
| idle_rss_mb | 1.97 | 2.92 | 2.65 | 14.4 | 684 | 430 |
| processes | 1.00 | 1.00 | 1.00 | 1.00 | 7.00 | 8.00 |

## WebSocket
1. **At 100 and 1,000 clients with 10 ms ticks, every server delivers every message**, at 10k and 100k msg/s. Rust, C++ and C have the lowest latency (p50 0.5–0.6 ms at 100 clients). With 10% of clients deliberately slow, all servers keep the fast clients unaffected and drop nothing, so backpressure works everywhere.
2. **The 10,000-client and 1 ms-tick cases are overload tests on this machine, so check `ws_clients` before comparing them.**
   - **TypeScript and Python accepted only about 2,000 of 10,000 clients**, and about 340 of 1,000 at the 1 ms tick. Their good latency in those rows comes from serving 3–5× fewer clients.
   - At 1,000 clients and 1 ms ticks, a full feed would be 1M msg/s. **Go delivered 808k msg/s with only 792 drops.** C, C++ and Rust dropped millions of messages, correctly following the drop-on-full rule, while delivering 306–484k msg/s.
   - At 10,000 clients, no server got everyone connected. That's a machine-wide limit: about 16k ephemeral ports, and a listen backlog (somaxconn) of 128.
3. **Memory per connection:** C 8–24 KB, Python 19–33 KB, C++ 18–42 KB, Go 110–146 KB, Rust 140–201 KB (tokio-tungstenite buffers). Node uses 20 KB at 1,000 clients and grows above 1 MB per connection once it's overloaded.

_wsload window throughput. Unit: msgs/s received by all clients._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| c100_i10 | 10,000 ±0 | 10,000 ±0 | 10,000 ±0 | 10,000 ±3.75 | 10,000 ±0.12 | 10,000 ±0.59 |
| c1000_i10 | 100,000 ±8.38 | 100,000 ±2.93 | 100,000 ±4.25 | 100,000 ±0 | 100,000 ±0 | 99,972 ±3.12 |
| c10000_i10 | 252,650 ±1,851 | 286,239 ±63,239 | 86,639 ±132,803 | 82,462 ±13,009 | 211,118 ±2,230 | 201,776 ±502 |
| c1000_i1 | 468,678 ±678 | 483,612 ±83,238 | 306,117 ±86,145 | 807,583 ±11,397 | 283,371 ±1,518 | 249,494 ±919 |
| c1000_slow10pct | 91,998 ±0.60 | 91,995 ±1.00 | 91,996 ±0.57 | 91,997 ±0.49 | 91,998 ±0.0375 | 91,954 ±4.36 |

_Clients actually connected (of the case's target); compare throughput/latency only at equal counts. Unit: clients._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| c100_i10 | 100 ±0 | 100 ±0 | 100 ±0 | 100 ±0 | 100 ±0 | 100 ±0 |
| c1000_i10 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 |
| c10000_i10 | 5,820 ±18.2 | 4,982 ±218 | 4,374 ±1,182 | 6,143 ±202 | 2,211 ±112 | 2,044 ±5.75 |
| c1000_i1 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 342 ±1.25 | 336 ±0.75 |
| c1000_slow10pct | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 | 1,000 ±0 |

_Fast clients, tick ts -> receive (us): p50 / p99, median over reps._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| c100_i10 | 578 / 1,308 | 534 / 1,093 | 489 / 1,020 | 884 / 2,487 | 1,016 / 2,805 | 1,798 / 4,127 |
| c1000_i10 | 2,367 / 3,885 | 2,119 / 3,673 | 2,036 / 3,271 | 1,928 / 3,703 | 2,349 / 4,599 | 3,295 / 8,647 |
| c10000_i10 | 7,860,223 / 13,598,719 | 750,591 / 14,843,903 | 782,847 / 7,311,359 | 2,455,551 / 14,155,775 | 4,883 / 15,479 | 33,439 / 431,359 |
| c1000_i1 | 2,146,303 / 2,187,263 | 1,388,543 / 3,067,903 | 1,215,487 / 4,044,799 | 50,559 / 505,087 | 675 / 2,237 | 586,751 / 1,318,911 |
| c1000_slow10pct | 2,757 / 4,355 | 1,940 / 3,625 | 1,995 / 4,151 | 2,003 / 4,143 | 2,873 / 4,823 | 3,415 / 6,531 |

_RSS per connection KB / server CPU cores / messages dropped (median over reps)._

| case | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| c100_i10 | 10.2 / 0.0793 / 0 | 26.4 / 0.14 / 0 | 144 / 0.10 / 0 | 146 / 0.20 / 0 | 67.8 / 0.19 / 0 | 20.3 / 0.28 / 0 |
| c1000_i10 | 8.11 / 0.30 / 0 | 17.9 / 1.03 / 0 | 140 / 0.98 / 0 | 110 / 0.91 / 0 | 20.5 / 0.38 / 0 | 19.3 / 0.54 / 0 |
| c10000_i10 | 22.8 / 0.87 / – | 26.1 / 1.88 / 2,654,345 | 140 / 0.72 / 415,367 | 111 / -0.000463 / – | 1,311 / 1.01 / – | 21.8 / 0.83 / – |
| c1000_i1 | 23.8 / 0.96 / 9,984,709 | 42.4 / 2.88 / 6,468,256 | 201 / 1.10 / 9,723,142 | 121 / 4.96 / 792 | 2,763 / 1.10 / – | 32.6 / 0.96 / – |
| c1000_slow10pct | 8.13 / 0.29 / 0 | 17.8 / 0.99 / 0 | 140 / 0.83 / 0 | 111 / 0.91 / 0 | 20.1 / 0.37 / 0 | 19.4 / 0.55 / 0 |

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

_Typed decode + validation throughput. Unit: MB/s._

| doc | c | cpp | rust | go | typescript | python | python-orjson | python-msgspec | cpp-nlohmann | go-goccy |
|---|---|---|---|---|---|---|---|---|---|---|
| small | 796 ±19.9 | 1,241 ±6.64 | 548 ±1.33 | 110 ±0.45 | 377 ±7.12 | 74.4 ±0.36 | 162 ±0.25 | 605 ±5.02 | 91.0 ±1.43 | 481 ±0.08 |
| medium | 1,471 ±6.06 | 1,139 ±1.36 | 611 ±1.11 | 107 ±0.49 | 446 ±2.67 | 91.6 ±0.38 | 145 ±0.98 | 507 ±0.18 | 108 ±0.081 | 570 ±2.64 |
| large | 1,407 ±1.31 | 1,131 ±2.80 | 632 ±4.06 | 119 ±0.42 | 440 ±1.73 | 103 ±1.12 | 149 ±0.26 | 513 ±0.41 | 112 ±0.28 | 671 ±4.42 |
| nested | 1,311 ±2.06 | 905 ±3.76 | 527 ±7.36 | 120 ±0.36 | 371 ±0.99 | 92.2 ±0.18 | 134 ±0.21 | 453 ±0.70 | 116 ±0.33 | 606 ±0.74 |

_Encode of the typed structure. Unit: MB/s._

| doc | c | cpp | rust | go | typescript | python | python-orjson | python-msgspec | cpp-nlohmann | go-goccy |
|---|---|---|---|---|---|---|---|---|---|---|
| small | 828 ±14.3 | 1,877 ±22.0 | 1,410 ±5.07 | 464 ±0.79 | 435 ±2.22 | 66.3 ±0.13 | 281 ±0.56 | 915 ±7.13 | 57.5 ±0.62 | 1,018 ±3.29 |
| medium | 1,437 ±15.6 | 2,266 ±9.59 | 1,199 ±6.54 | 398 ±0.07 | 471 ±0.71 | 98.8 ±0.44 | 172 ±0.50 | 756 ±0.92 | 60.3 ±0.67 | 848 ±1.40 |
| large | 1,397 ±2.98 | 2,099 ±1.14 | 1,148 ±2.09 | 315 ±0.55 | 324 ±0.33 | 90.5 ±0.14 | 263 ±0.46 | 583 ±2.54 | 66.3 ±0.13 | 535 ±1.40 |
| nested | 1,462 ±1.78 | 1,698 ±2.70 | 1,127 ±1.68 | 427 ±0.69 | 397 ±4.26 | 109 ±0.17 | 228 ±0.63 | 798 ±0.48 | 71.6 ±0.21 | 798 ±1.84 |

_NDJSON stream rate, plus allocation/GC totals of the whole jsonbench run (null = not measurable)._

| metric | c | cpp | rust | go | typescript | python | python-orjson | python-msgspec | cpp-nlohmann | go-goccy |
|---|---|---|---|---|---|---|---|---|---|---|
| stream msgs/s | 6,933,430 ±69,015 | 10,360,502 ±34,345 | 4,173,126 ±32,144 | 1,116,829 ±2,016 | 3,305,876 ±25,638 | 671,052 ±9,949 | 1,316,754 ±13,052 | 3,487,858 ±655 | 927,323 ±3,672 | 4,890,304 ±37,010 |
| alloc_count (M) | 3.75 ±0.000101 | 19.1 ±0.075 | 11.6 ±0.13 | 34.9 ±0.0913 | – | – | – | – | 130 ±0.30 | 147 ±0.63 |
| alloc_bytes (MB) | 43,037 ±5.22 | 25,871 ±29.5 | 2,874 ±0.55 | 2,263 ±6.00 | – | – | – | – | 7,021 ±16.1 | 5,809 ±15.1 |
| peak RSS (MB) | 31.0 ±0.32 | 74.4 ±0 | 26.3 ±0 | 62.1 ±0.41 | 208 ±3.60 | 97.9 ±0.0328 | 81.5 ±0.0246 | 76.5 ±0.0655 | 80.6 ±0.0164 | 65.4 ±0.38 |
| gc_count | – | – | – | 106 ±0 | 810 ±4.00 | 3,195 ±0 | 3,328 ±0 | 4,096 ±0 | – | 271 ±0.50 |
| gc_pause (ms) | – | – | – | 1.98 ±0.0461 | 38.7 ±0.40 | 342 ±0.33 | 432 ±0.92 | 175 ±0.87 | – | 4.74 ±0.14 |

## Database and queue
1. **The database is the bottleneck, not the language.** Single inserts are 23–28k/s and point reads 30–46k/s for every language.
2. **Bulk paths differ more:**
   - **COPY:** C++ 2.4M rows/s, Python (psycopg) 1.7M, Go 1.5M, C 1.3M. The Rust and Node drivers have no COPY.
   - **Redis pipelines:** Go 871k/s, Rust 792k/s, Node 481k/s, Python 215k/s.
   - **NATS pub/sub:** Go 4.4M, Rust 4.3M, C and C++ 4.0M, Node 1.8M, Python 0.36M msg/s.
3. **Python only falls behind when concurrency is involved.** With 16 concurrent DB clients it manages 25k ops/s, against 93–137k for the other languages, at a p99 of 1.6 ms.

_SPEC §5.4 phases. Unit: ops/s._

| phase | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| pg_single_insert | 28,162 ±840 | 27,607 ±132 | 23,888 ±230 | 25,885 ±696 | 23,350 ±166 | 24,068 ±543 |
| pg_batch_insert | 428,315 ±12,098 | 489,644 ±7,180 | 521,869 ±9,017 | 467,595 ±5,051 | 430,294 ±2,178 | 187,869 ±1,194 |
| pg_point_read | 46,051 ±176 | 44,986 ±283 | 34,480 ±177 | 41,373 ±192 | 30,266 ±83.2 | 35,795 ±544 |
| pg_range_read | 16,701 ±134 | 18,438 ±266 | 15,310 ±66.0 | 15,296 ±30.9 | 9,148 ±67.9 | 11,865 ±93.4 |
| pg_concurrent | 136,730 ±5,345 | 129,505 ±3,566 | 133,855 ±3,538 | 120,016 ±937 | 92,667 ±1,145 | 24,596 ±438 |
| pg_copy | 1,326,268 ±10,142 | 2,392,509 ±22,127 | – | 1,505,722 ±50,291 | – | 1,658,427 ±751 |
| redis_set_get | 19,034 ±65.8 | 19,038 ±71.0 | 16,032 ±257 | 16,404 ±65.4 | 16,209 ±63.8 | 14,479 ±23.8 |
| redis_pipeline | 655,680 ±2,281 | 669,713 ±5,714 | 791,778 ±1,694 | 870,977 ±939 | 481,065 ±1,343 | 214,538 ±775 |
| nats_pubsub | 4,039,652 ±26,139 | 4,066,057 ±15,218 | 4,270,762 ±8,872 | 4,436,101 ±11,318 | 1,844,422 ±8,938 | 361,507 ±1,354 |
| nats_request_reply | 20,010 ±29.4 | 20,053 ±14.3 | 20,092 ±24.5 | 22,048 ±6.75 | 13,368 ±18.8 | 7,236 ±11.1 |

_Per-op latency p50 / p99 (us), median over runs; – = no per-op timing._

| phase | c | cpp | rust | go | typescript | python |
|---|---|---|---|---|---|---|
| pg_single_insert | 34.5 / 51.8 | 35.2 / 52.3 | 40.5 / 67.3 | 37.1 / 65.1 | 40.8 / 68.1 | 38.8 / 59.0 |
| pg_point_read | 19.9 / 56.9 | 20.5 / 56.7 | 27.1 / 58.4 | 22.7 / 57.8 | 30.6 / 64.5 | 26.7 / 58.7 |
| pg_range_read | 59.0 / 74.9 | 53.3 / 69.7 | 62.8 / 83.0 | 64.0 / 106 | 104 / 149 | 83.3 / 106 |
| pg_concurrent | 100 / 285 | 107 / 293 | 106 / 269 | 118 / 324 | 152 / 426 | 602 / 1,562 |
| redis_set_get | 52.0 / 65.8 | 52.0 / 65.8 | 61.4 / 82.3 | 61.4 / 73.5 | 61.2 / 73.4 | 68.1 / 82.1 |
| nats_request_reply | 47.8 / 71.1 | 47.8 / 70.7 | 48.7 / 72.4 | 44.0 / 64.2 | 73.6 / 99.7 | 137 / 190 |

## Caveats and corrections made during the run
- **Load generator on the same machine.** `oha`, `wsload` and the databases share the 10 cores with the server. The HTTP figure of about 210k req/s is that combined ceiling, not a server limit.
- **Burst test redesigned.** The original 5-second no-keep-alive flood ran this Mac's client out of ephemeral ports: about 16k ports, each held 30 s in TIME_WAIT, which `sudo` would be needed to change. Every server failed it the same way. It is now a fixed burst of 10,000 fresh connections, with a 31 s pause before each one. C++ rep 0 still hit 77 port errors out of 10,000 (99.2% success), as shown in the blocked table.
- **WebSocket rerun.** The first WebSocket run crashed in the *runner*: the Rust server took more than 5 s to close 8,000+ connections, and the runner's kill call raised `EPERM`. That code is fixed, and all six languages were re-measured.
- **State per process.** In Python and Node, positions and order IDs live in each worker process, not in one shared map.

_Cases that did not produce a valid measurement._

| case | status | reason |
|---|---|---|
| http/burst_noka/cpp/rep0 | FAIL | success=0.9923 errors={"Can't assign requested address (os error 49)": 77} |
