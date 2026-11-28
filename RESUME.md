Resume the trading-language-benchmarks project. You are taking over from an earlier session; this prompt has everything you need.

## Project
- ROOT = /Users/anonymous/Documents/projects/Testing/trading-language-benchmarks
- The brief is in /Users/anonymous/Documents/projects/Testing/V1-baseline.md and v2-v4.md: a reproducible performance benchmark of C, C++, Rust, Go, TypeScript/Node and Python for a stock-trading platform. V1 single-process workloads, V2 parallel backtesting, V3 HTTP/WebSocket/JSON/DB+queue, V4 hybrid architectures and language-boundary cost.
- The normative spec is ROOT/SPEC.md. Read it before changing any benchmark code.
- Brief rules (non-negotiable):
  - Never fabricate results; every number comes from a real run.
  - Use identical algorithms across languages.
  - Report medians and variability.
  - Measure cold start and warm runs separately.
  - Record the environment.
  - Verify correctness, including edge cases.
  - Mark anything blocked as BLOCKED with the reason.
  - Don't ask the user for permission between phases.
- The user has pre-approved package installs, all test and benchmark commands, any bash command, and using multiple agents.
- The full transcript of the previous session is at /Users/anonymous/.claude/projects/-Users-anonymous-Documents-projects-Testing/d7656e15-5dd7-4e97-83ac-1ec17f7abb84.jsonl. Search it with grep for specific details; don't read all of it.

## Working style (the user asked for all of this)
- Use the ponytail plugin for all coding (level full). Tell every agent you spawn to read /Users/anonymous/.claude/plugins/cache/ponytail/ponytail/5.3.3/skills/ponytail/SKILL.md and follow it. Ponytail never overrides the benchmark rules above.
- Keep token use low:
  - Keep tool output small.
  - Never stream benchmark logs into the conversation.
  - Ask agents for final reports of 15 lines or fewer, with no code dumps.
- Agents must never use `pkill -f`; they kill only PIDs they started. A shared reference server, tools/bin/httpref, runs on port 8199.
- Run all timed benchmarks one at a time on a quiet machine, never while agents are building or testing.

## State when this prompt was written (Nov 28, 2026)
Done and verified:
- **V1:** all 6 languages bit-exact on test and full sizes, plus python-numpy, whose matmul is within tolerance.
  - Check with `python3 scripts/verify.py v1 <lang> full`.
- **V2:** all 6 languages bit-exact on the quick and full suites. Python variants are set up as wrapper dirs: python-threads, python-ft (free-threaded 3.15.0rc1 via uv) and python-numpy.
  - Check with `python3 scripts/verify.py v2 <lang> full`.
- **V3:** complete for C++, Rust, Go, TypeScript and Python.
  - They pass `scripts/contract_http.py` (161/161) and `scripts/contract_ws.py`.
  - jsonbench checksums match expected/json/checksums.json.
  - dbbench verify gives count 210000 and sum_qty 115305000.
  - Python and Node keep positions and IDs per process; this is a documented limitation.
- **C V3:** httpserver, wsserver and jsonbench are built. dbbench.c is NOT finished.
- **Services:** Postgres :5432 (db `bench`, data in .services/pg), Redis :6379 and NATS :4222.
  - Manage them with `scripts/services.sh start|stop|status`.
- **Runners written:** scripts/bench_v1.py, bench_v2.py, bench_v3_http.py, bench_v3_ws.py and benchlib.py.
- **Quiet driver and report builder (written, not yet run on real data):**
  - scripts/run_all.sh runs the phases one at a time and writes logs to raw-results/logs/<phase>.log, with one line per phase in raw-results/logs/status.txt.
  - scripts/make_reports.py builds analysis/<report>.md from analysis/notes/<report>.md, filling `{{table:<phase>/<name>}}` placeholders from results/tables/.

Partly done (V4, from SPEC §6):
- Rust: src/rust/v4 has been started.
- Go: src/go/internal/sim has been started.
- Python: the C++ ctypes FFI at src/python/ffi/cpp has been started.
- Harness: tools/boundary has been started.

Not started:
- No final timed runs yet; raw-results/ doesn't exist.
- No analysis script, reports or README.

Each language's state, library choices and quirks are in src/<lang>/NOTES.md. Read those instead of re-deriving them.

## The approved plan (reduced, to save tokens)
The previous session's agents can't be reused. Spawn these 4 fresh agents in the background and tell each to start by reading SPEC.md §6 and the relevant src/*/NOTES.md:
1. **Rust:** V4 simworker (transports grpc, http-json, nats with queue group `workers` on subjects sim.run/sim.echo, uds framing = 4-byte big-endian length + 1-byte type + protobuf, and `--shm` mmap of a dataset file), a PyO3 module tlb_rust at src/python/ffi/rust, and POST /jobs on its HTTP server.
2. **Go:** V4 simworker, controlplane on port 8304 (POST /jobs with retry), /jobs, and cmd/recoverytest.
3. **Harness:**
   - tools/boundary, the Go echo/job client.
   - scripts/analyze.py, which writes results/summary.csv, results/benchmark-metadata.json, charts in results/charts/, and small markdown tables at results/tables/<v1|v2|v3|v4>/<name>.md.
   - Quiet runners scripts/bench_v3_json.py, bench_v3_db.py and bench_v4.py: raw data to raw-results/, one short line per case on stdout.
   - All of these must fit the phase map in scripts/run_all.sh and the placeholders in scripts/make_reports.py.
4. **Combined agent, one item at a time:**
   - Python V4: /jobs, controlplane.py on port 8306, the C++ ctypes FFI, and research_bench.py.
   - TypeScript V4: /jobs with `--threads 1 --pool N`, and controlplane on port 8305 with a mockworker.
   - C++ V4: simworker and /jobs. Use proto/bench.proto and the Rust and Go simworkers as the wire reference.

The proto is proto/bench.proto, package bench. Ports:
- HTTP 8101–8106 and WebSocket 8201–8206, in the order c, cpp, rust, go, ts, python.
- Controlplanes on 8304–8306.

Do the C items yourself while the agents work:
1. Finish src/c/dbbench.c to SPEC §5.4. It must reproduce count 210000 and sum_qty 115305000.
2. Add POST /jobs to src/c/httpserver.c.
3. Add src/c/run_db.sh, run_http.sh, run_ws.sh and run_json.sh if they're missing. Copy the pattern from src/cpp.
4. Check with contract_http.py and contract_ws.py.

## After all agents are done
1. Run `scripts/services.sh start`. Re-run the verify and contract scripts briefly for every language.
2. Start `scripts/run_all.sh` with Bash run_in_background. Read only raw-results/logs/status.txt when it finishes, and open a phase log only if that phase failed. Expect it to take several hours; it keeps the Mac awake with caffeinate.
3. Run `python3 scripts/analyze.py`.
4. Write short findings in analysis/notes/{v1-report,v2-report,v3-report,v4-report,final-recommendation}.md.
   - Read only results/tables/*.md and results/summary.csv.
   - Use `{{table:...}}` placeholders instead of pasting tables.
   - final-recommendation needs at least 3 architectures: performance-first, balanced and early-stage.
5. Run `python3 scripts/make_reports.py`. Write README.md with the exact reproduce commands.
6. Give the user an executive summary, the key findings, a comparison table, the recommended architecture, the list of artifacts and the reproduce commands.

## Known machine facts
- **Machine:** macOS on Apple Silicon with 16 GB RAM. Environment details are in environment/system-info.txt and versions.txt.
- **Timers:** CLOCK_MONOTONIC on macOS only resolves to µs, so C uses clock_gettime_nsec_np(CLOCK_UPTIME_RAW). Python's build scripts use time.time_ns().
- **Connection limits:** somaxconn is 128, and the ephemeral port range caps connections at about 16k.
- **Usage limit:** the previous session hit Claude's 5-hour limit. If it happens again, schedule a one-shot retry about an hour later with CronCreate, using this same prompt.

Start by running `scripts/services.sh start`, spawning the 4 agents and starting on the C work.
