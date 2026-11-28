# V4: hybrid architectures and boundary cost

**Architectures compared:**
- **A, single-language:** each V3 HTTP server's own `POST /jobs`, computing in-process.
- **B, split:** a control plane (Go, TypeScript or Python) that splits each job into tasks and sends them to 2 compute workers (Rust, C++ or Go) with 4 threads each.

**Transports between control plane and worker:** gRPC, HTTP+JSON, NATS request/reply, and Unix domain sockets with protobuf framing, optionally with the dataset in shared memory (mmap).

**Correctness:** every job result is checked against the golden aggregate. All results matched, including every job where a worker was killed mid-run.

## Findings
1. **The cost of crossing a process boundary is small next to real computation, but large next to small jobs.**
   - **A 64 B echo round trip costs** 5–23 µs over a Unix socket, 26–28 µs over HTTP, 30–44 µs over gRPC and about 50 µs over NATS. A function call in the same process costs 0.04 µs.
   - **On the heavy job (S=480, B=150k), the split architecture matches in-process:**
     - Go control plane with Rust or C++ workers over gRPC: 31 ms.
     - A/C 29 ms, A/C++ 27 ms, A/Rust 30 ms.
     - TypeScript and Python control planes with Rust workers: 33–34 ms.
     - In-process TypeScript (A/typescript) takes 130 ms and in-process Python (A/python) 10.1 s.
     - **Moving the computation into Rust workers made the TypeScript stack 4× faster and the Python stack 300× faster.**
   - **On the small job under load (S=4, B=2,000, 16 clients), the extra hop costs:**
     - In-process: A/Go 88k and A/C++ 86k req/s.
     - Go control plane with Rust workers: Unix socket 25.9k, NATS 23.7k, HTTP 19.1k, gRPC 13.9k req/s. That's 3–6× less throughput, though p99 stays at or under 2 ms.
     - The TypeScript control plane manages about 8k req/s and the Python one about 6k.
2. **Transport choice:**
   - **Unix sockets:** the fastest and simplest option on a single host (25.9k req/s on the small job, 374k echo msg/s).
   - **NATS:** within 10% of Unix sockets on jobs, and it adds load balancing (queue groups) and works across hosts.
   - **gRPC:** the slowest of the four on small jobs from Go (13.9k req/s), but the most portable and typed.
   - **HTTP+JSON:** fine for small messages but poor for bulk data. Shipping 6 MB of bars by value takes 53–291 ms over JSON, against 11–25 ms over the binary transports.
3. **Send a reference to the data, not the data.** Sending a dataset name (the worker generates and caches the data) or a shared-memory file takes 4.6–7.9 ms on every transport. Sending the bars inside the request takes 11–25 ms on the binary transports and up to 291 ms on JSON. mmap gives no extra gain over a worker-side cache once the cache is warm.
4. **Failure recovery works in every control plane.**
   - When a Rust worker is killed (`kill -9`) partway through a 2.3 s job, the 4 tasks it had in flight are retried on the surviving worker. The job still returns **the correct result**, 0.14–0.19 s later (+6–9%).
   - A restarted worker is READY in 10–15 ms.
5. **Python research workflow (S=48, B=150k):**
   - pure Python takes 1,005 ms and numpy 914 ms.
   - The **Rust binding (PyO3) takes 17.6 ms and the C++ binding (ctypes) 18.2 ms. Both are about 57× faster than pure Python and 52× faster than numpy**, and both give identical results.
   - A remote Rust worker over gRPC takes 65 ms, and the Python control plane with 2 Rust workers 32 ms.
6. **Worker cold start:** Go 16.6 ms, Rust 20.7 ms, C++ 70 ms (gRPC and protobuf initialization).

_POST /jobs S=480 B=150000 chunk 10: wall s, control-plane RSS MB after the job, retries. A = in-process httpserver, B = controlplane + 2 workers x 4 threads._

| architecture | cp_rss_mb | retries | wall_s |
|---|---|---|---|
| A/c | 7.83 ±0.0164 | 0 ±0 | 0.0293 ±0.000123 |
| A/cpp | 9.06 ±0.0246 | 0 ±0 | 0.0269 ±0.00132 |
| A/rust | 8.86 ±0.0328 | 0 ±0 | 0.0297 ±0.000642 |
| A/go | 23.8 ±0.26 | 0 ±0 | 0.0392 ±0.00226 |
| A/typescript | 993 ±28.5 | 0 ±0 | 0.13 ±0.0096 |
| A/python | 575 ±0.00819 | 0 ±0 | 10.1 ±0.0202 |
| B/go-cp/rust/grpc | 21.2 ±0.27 | 0 ±0 | 0.031 ±0.000533 |
| B/go-cp/cpp/grpc | 20.7 ±0.84 | 0 ±0 | 0.0306 ±0.000479 |
| B/go-cp/go/grpc | 20.6 ±0.16 | 0 ±0 | 0.0395 ±0.000265 |
| B/go-cp/rust/http-json | 20.3 ±0.29 | 0 ±0 | 0.0323 ±0.00129 |
| B/go-cp/rust/uds | 17.8 ±0.32 | 0 ±0 | 0.0308 ±0.00055 |
| B/typescript-cp/rust/grpc | 88.4 ±2.46 | 0 ±0 | 0.0336 ±0.000677 |
| B/typescript-cp/cpp/grpc | 89.4 ±2.56 | 0 ±0 | 0.0333 ±0.00113 |
| B/typescript-cp/go/grpc | 89.5 ±2.42 | 0 ±0 | 0.0418 ±0.000391 |
| B/python-cp/rust/grpc | 65.0 ±0.00819 | 0 ±0 | 0.0332 ±9.91e-05 |
| B/python-cp/cpp/grpc | 65.0 ±0 | 0 ±0 | 0.0332 ±0.000538 |
| B/python-cp/go/grpc | 65.0 ±0 | 0 ±0 | 0.0429 ±0.000667 |
| B/go-cp/rust/nats | 18.4 ±0.24 | 0 ±0 | 0.0333 ±0.000222 |

_POST /jobs S=4 B=2000 chunk 1 under oha c=16 (rps, ms, success rate)._

| architecture | p50_ms | p99_ms | rps | success_rate |
|---|---|---|---|---|
| A/c | 0.32 ±0.000542 | 1.65 ±0.0527 | 39,836 ±175 | 1.00 ±0 |
| A/cpp | 0.17 ±0.00154 | 0.55 ±0.0124 | 86,007 ±130 | 1.00 ±0 |
| A/rust | 0.57 ±0.00127 | 1.62 ±0.0411 | 25,897 ±9.66 | 1.00 ±0 |
| A/go | 0.16 ±0.0005 | 0.54 ±0.00494 | 88,058 ±86.0 | 1.00 ±0 |
| A/typescript | 0.30 ±0.00285 | 1.86 ±0.0683 | 39,470 ±146 | 1.00 ±0 |
| A/python | 2.91 ±0.0948 | 11.0 ±3.92 | 4,104 ±46.6 | 1.00 ±0 |
| B/go-cp/rust/grpc | 1.13 ±0.00702 | 1.96 ±0.0105 | 13,857 ±82.0 | 1.00 ±0 |
| B/go-cp/cpp/grpc | 1.28 ±0.00442 | 2.25 ±0.0391 | 12,299 ±29.1 | 1.00 ±0 |
| B/go-cp/go/grpc | 0.91 ±0.0015 | 1.74 ±0.0165 | 17,054 ±78.2 | 1.00 ±0 |
| B/go-cp/rust/http-json | 0.74 ±0.000625 | 1.96 ±0.027 | 19,069 ±57.0 | 1.00 ±0 |
| B/go-cp/rust/uds | 0.59 ±0.00188 | 1.20 ±0.0253 | 25,941 ±104 | 1.00 ±0 |
| B/typescript-cp/rust/grpc | 1.88 ±0.0132 | 5.17 ±0.0604 | 7,748 ±68.4 | 1.00 ±0 |
| B/typescript-cp/cpp/grpc | 1.87 ±0.00379 | 5.10 ±0.0149 | 7,785 ±29.3 | 1.00 ±0 |
| B/typescript-cp/go/grpc | 1.76 ±0.00927 | 4.95 ±0.12 | 8,316 ±103 | 1.00 ±0 |
| B/python-cp/rust/grpc | 2.63 ±0.00179 | 3.49 ±0.0609 | 6,055 ±11.4 | 1.00 ±0 |
| B/python-cp/cpp/grpc | 2.66 ±0.00167 | 3.99 ±0.0318 | 5,937 ±45.4 | 1.00 ±0 |
| B/python-cp/go/grpc | 2.60 ±0.00329 | 3.89 ±0.00987 | 6,040 ±29.2 | 1.00 ±0 |
| B/go-cp/rust/nats | 0.65 ±0.00167 | 1.25 ±0.00373 | 23,685 ±55.8 | 1.00 ±0 |

_Echo round trip, one request in flight, client wall time p50 / p99 (us); median over process reps. go-inproc = in-process copy (no boundary)._

| transport payload | cpp | rust | go | go-inproc |
|---|---|---|---|---|
| local 64B | – | – | – | 0.041 / 0.042 |
| local 4KB | – | – | – | 0.12 / 0.92 |
| local 1MB | – | – | – | 15.5 / 84.1 |
| grpc 64B | 43.5 / 76.8 | 30.0 / 62.2 | 33.1 / 65.9 | – |
| grpc 4KB | 44.6 / 75.2 | 33.5 / 54.9 | 34.3 / 84.2 | – |
| grpc 1MB | 515 / 763 | 509 / 729 | 595 / 916 | – |
| http-json 64B | 26.4 / 56.8 | 25.7 / 59.1 | 28.0 / 58.7 | – |
| http-json 4KB | 136 / 199 | 28.0 / 101 | 31.8 / 119 | – |
| http-json 1MB | 27,429 / 28,364 | 571 / 806 | 972 / 1,233 | – |
| uds 64B | 22.5 / 42.0 | 10.3 / 23.8 | 5.46 / 13.4 | – |
| uds 4KB | 24.0 / 45.1 | 11.9 / 36.7 | 7.25 / 46.8 | – |
| uds 1MB | 2,639 / 2,871 | 1,802 / 1,922 | 1,805 / 1,934 | – |
| nats 64B | 50.0 / 83.2 | 53.6 / 85.2 | 49.1 / 82.4 | – |
| nats 4KB | 52.9 / 103 | 54.0 / 88.2 | 52.2 / 103 | – |
| nats 1MB | 554 / 761 | 568 / 776 | 792 / 1,116 | – |

_Echo closed loop, 64 requests in flight, 5 s. Unit: msgs/s at 64 in flight._

| transport payload | cpp | rust | go | go-inproc |
|---|---|---|---|---|
| local 64B | – | – | – | 19,450,922 ±48,299 |
| local 4KB | – | – | – | 2,967,246 ±3,886 |
| local 1MB | – | – | – | 50,197 ±290 |
| grpc 64B | 67,228 ±1,015 | 98,392 ±600 | 153,452 ±336 | – |
| grpc 4KB | 63,388 ±1,524 | 76,616 ±462 | 114,293 ±176 | – |
| grpc 1MB | 2,978 ±8.65 | 2,083 ±2.52 | 2,413 ±14.9 | – |
| http-json 64B | 147,150 ±1,099 | 142,732 ±113 | 126,168 ±630 | – |
| http-json 4KB | 48,939 ±118 | 58,690 ±363 | 50,340 ±195 | – |
| http-json 1MB | 954 ±1.10 | 3,214 ±5.69 | 2,346 ±8.14 | – |
| uds 64B | 308,877 ±2,110 | 283,744 ±337 | 373,349 ±2,738 | – |
| uds 4KB | 220,993 ±469 | 208,511 ±361 | 185,660 ±556 | – |
| uds 1MB | 2,657 ±17.6 | 2,496 ±3.22 | 2,073 ±5.96 | – |
| nats 64B | 38,413 ±1,654 | 246,848 ±377 | 241,369 ±470 | – |
| nats 4KB | 139,567 ±476 | 137,833 ±264 | 122,814 ±384 | – |
| nats 1MB | 2,401 ±4.05 | 2,180 ±14.5 | 1,919 ±8.19 | – |

_S=48, B=150,000 job straight to one worker (tools/boundary --mode job). Unit: ms (client wall, 4 tasks of 12, 4 in flight)._

| transport / data | cpp | rust | go |
|---|---|---|---|
| grpc by value | 10.9 ±0.11 | 12.9 ±0.067 | 14.4 ±0.58 |
| grpc by reference | 4.70 ±0.0256 | 5.14 ±0.32 | 7.85 ±0.72 |
| http-json by value | 291 ±0.93 | 52.6 ±1.14 | 103 ±0.30 |
| http-json by reference | 4.63 ±0.0141 | 5.21 ±0.23 | 6.63 ±0.55 |
| uds by value | 16.6 ±0.0634 | 17.6 ±0.11 | 24.6 ±0.28 |
| uds by reference | 4.64 ±0.0269 | 5.05 ±0.21 | 6.65 ±0.37 |
| uds shm (mmap) | 4.57 ±0.0184 | 5.40 ±0.27 | 6.98 ±0.36 |
| nats by value | 11.2 ±0.0269 | 13.5 ±0.19 | 13.4 ±0.11 |
| nats by reference | 4.68 ±0.0119 | 4.85 ±0.22 | 7.02 ±0.43 |

_Same, S=38400 (80x) so the job is still running when worker 2 is killed at 300 ms. Results checked against the in-process Go reference._

| architecture | baseline_s | killed_s | restart_ms | retries |
|---|---|---|---|---|
| go-cp/rust/grpc | 2.24 ±0.00325 | 2.43 ±0.00717 | 13.0 ±1.81 | 4.00 ±0 |
| typescript-cp/rust/grpc | 2.36 ±0.0074 | 2.50 ±0.00913 | 11.7 ±0.73 | 4.00 ±0 |
| python-cp/rust/grpc | 2.45 ±0.00334 | 2.63 ±0.00412 | 12.2 ±0.76 | 4.00 ±0 |

_Spec heavy job (S=480) with 2 Rust workers; kill -9 of worker 2 at 300 ms then restart (exec -> READY). The job finishes in ~35 ms on this machine, so the kill lands after it: retries 0 is expected; only restart_ms is meaningful._

| architecture | baseline_s | killed_s | restart_ms | retries |
|---|---|---|---|---|
| go-cp/rust/grpc | 0.0381 ±0.00137 | 0.0307 ±0.000203 | 22.7 ±0.25 | 0 ±0 |
| typescript-cp/rust/grpc | 0.0418 ±0.000839 | 0.0329 ±0.000454 | 22.7 ±0.31 | 0 ±0 |
| python-cp/rust/grpc | 0.042 ±0.000216 | 0.0327 ±0.000401 | 22.3 ±0.0521 | 0 ±0 |

_src/python/research_bench.py, S=48 B=150000: run time per method (ms); results are checked against the golden by the script (exit 1 on mismatch)._

| field | ms |
|---|---|
| dataset generation (Python) | 173 ±1.82 |
| a pure Python | 1,005 ±0.58 |
| b numpy | 914 ±2.17 |
| c Rust FFI (PyO3) | 17.6 ±0.0672 |
| d C++ FFI (ctypes) | 18.2 ±0.0742 |
| e remote Rust worker (gRPC) | 65.2 ±1.79 |
| f Python controlplane + Rust workers | 32.3 ±1.10 |

_Worker exec -> READY on grpc, measured from Python Popen (includes fork/exec)._

| worker | ready_ms |
|---|---|
| rust | 20.7 ±1.68 |
| cpp | 70.2 ±1.20 |
| go | 16.6 ±1.14 |

## Caveats and corrections made during the run
- **Recovery at the spec size didn't exercise failure.** The spec's heavy job (S=480) finishes in about 35 ms on this machine, so the kill at 300 ms always landed after the job had completed. The `recovery` table therefore shows 0 retries, and only its restart time is meaningful. `recovery_long` repeats the test with an 80× larger job (S=38,400), checked against the in-process Go reference, so the kill lands mid-job.
- **Go control plane connection bug (fixed).** The first run kept only 16 idle connections per worker. `--inflight` limits tasks per job, so with 16 jobs at once the control plane opened and closed a connection for nearly every task. That ran macOS out of ports (16,342 sockets in TIME_WAIT in 3 s), and the small job over HTTP failed. The fixed version gets 2× the throughput with zero TIME_WAIT sockets, and all of V4 was re-measured.
- **NATS cases re-measured.** The Mac rebooted between runs, and the services didn't restart, so NATS was down for the V4 rerun. The NATS cases were measured again once it was back, with the message size limit raised to 8 MB so 4 MB shipped-data jobs fit.
- **Unix-socket framing unified.** Go originally left the type byte out of the frame length while every other implementation counted it. Go now matches, and SPEC §6.1 states the rule.
- **Two C++ results look implementation-specific.** C++ HTTP+JSON is slow on large bodies (27 ms for a 1 MB echo, against 0.6 ms for Rust), and C++ NATS manages 38k msg/s at 64 B but 140k at 4 KB. C++ is competitive on gRPC and Unix sockets, so these point to the Boost.Beast session and cnats usage, not to C++. Setting TCP_NODELAY made no difference, and the root cause wasn't found.
- **Single host.** Everything ran on one machine, so the network round trip is loopback only. Across real hosts, add the network RTT to every boundary number.

_Cases that did not produce a valid measurement._

None.
