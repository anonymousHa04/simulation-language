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

{{table:v4/e2e_heavy}}

{{table:v4/e2e_small}}

{{table:v4/boundary_latency}}

{{table:v4/boundary_throughput}}

{{table:v4/shipdata}}

{{table:v4/recovery_long}}

{{table:v4/recovery}}

{{table:v4/research}}

{{table:v4/coldstart}}

## Caveats and corrections made during the run
- **Recovery at the spec size didn't exercise failure.** The spec's heavy job (S=480) finishes in about 35 ms on this machine, so the kill at 300 ms always landed after the job had completed. The `recovery` table therefore shows 0 retries, and only its restart time is meaningful. `recovery_long` repeats the test with an 80× larger job (S=38,400), checked against the in-process Go reference, so the kill lands mid-job.
- **Go control plane connection bug (fixed).** The first run kept only 16 idle connections per worker. `--inflight` limits tasks per job, so with 16 jobs at once the control plane opened and closed a connection for nearly every task. That ran macOS out of ports (16,342 sockets in TIME_WAIT in 3 s), and the small job over HTTP failed. The fixed version gets 2× the throughput with zero TIME_WAIT sockets, and all of V4 was re-measured.
- **NATS cases re-measured.** The Mac rebooted between runs, and the services didn't restart, so NATS was down for the V4 rerun. The NATS cases were measured again once it was back, with the message size limit raised to 8 MB so 4 MB shipped-data jobs fit.
- **Unix-socket framing unified.** Go originally left the type byte out of the frame length while every other implementation counted it. Go now matches, and SPEC §6.1 states the rule.
- **Two C++ results look implementation-specific.** C++ HTTP+JSON is slow on large bodies (27 ms for a 1 MB echo, against 0.6 ms for Rust), and C++ NATS manages 38k msg/s at 64 B but 140k at 4 KB. C++ is competitive on gRPC and Unix sockets, so these point to the Boost.Beast session and cnats usage, not to C++. Setting TCP_NODELAY made no difference, and the root cause wasn't found.
- **Single host.** Everything ran on one machine, so the network round trip is loopback only. Across real hosts, add the network RTT to every boundary number.

{{table:v4/blocked}}
