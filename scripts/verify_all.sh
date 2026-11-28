#!/usr/bin/env bash
# Correctness gate before timed runs: one PASS/FAIL line per check; details in raw-results/logs/verify.log.
# usage: scripts/verify_all.sh            (needs scripts/services.sh start; ports 8101-8106, 8201-8206, 8304-8306 free)
cd "$(dirname "$0")/.." || exit 1
mkdir -p raw-results/logs; LOG=raw-results/logs/verify.log; : > "$LOG"
fails=0
check() { # check <name> <cmd...>
  if "${@:2}" >> "$LOG" 2>&1; then echo "PASS $1"; else echo "FAIL $1"; fails=$((fails+1)); fi
}
pids=()
start() { # start <ready-file> <cmd...>: run in background, wait up to 60s for READY
  "${@:2}" > "$1" 2>>"$LOG" & pids+=($!)
  for _ in $(seq 600); do grep -q READY "$1" && return 0; sleep 0.1; done; echo "no READY: ${*:2}" >> "$LOG"; return 1
}
stop() { kill "${pids[@]}" 2>/dev/null; wait "${pids[@]}" 2>/dev/null; pids=(); }
trap stop EXIT
T=$(mktemp -d)

# python-numpy is not in v1: it runs only a subset, and matmul is checked to a tolerance (see src/python-numpy).
for l in c cpp rust go typescript python; do check "v1 $l" python3 scripts/verify.py v1 $l test; done
for l in c cpp rust go typescript python python-threads python-ft python-numpy; do check "v2 $l" python3 scripts/verify.py v2 $l quick; done

db_ok() { "$1" 2>/dev/null | tail -1 | python3 -c '
import json,sys; v=json.loads(sys.stdin.read())["verify"]; assert (v["count"],v["sum_qty"])==(210000,115305000), v'; }
i=0
for l in c cpp rust go typescript python; do
  i=$((i+1)); hp=$((8100+i)); wp=$((8200+i)); extra=()
  case $l in python|typescript) extra=(--threads 1 --pool 4);; esac
  if start "$T/h$l" src/$l/run_http.sh --port $hp "${extra[@]}"; then
    check "http contract $l" python3 scripts/contract_http.py $hp --quiet
    check "jobs $l" python3 src/python/check_jobs.py $hp --heavy
  else echo "FAIL http start $l"; fails=$((fails+1)); fi
  if start "$T/w$l" src/$l/run_ws.sh --port $wp; then check "ws contract $l" python3 scripts/contract_ws.py $wp
  else echo "FAIL ws start $l"; fails=$((fails+1)); fi
  stop
  check "db $l" db_ok src/$l/run_db.sh
done

json_ok() { "$1" --test 2>/dev/null | tail -1 | python3 -c '
import json,sys
d=json.loads(sys.stdin.read()); g=json.load(open("expected/json/checksums.json"))
assert all(d["docs"][k]["checksum"]==g[k] for k in ("small","medium","large","nested")), "checksum"
assert all(d["stream"][k]==g["stream"][k] for k in ("lines","count","rejected","sum_qty","vwap")), "stream"'; }
for f in src/*/run_json*.sh; do check "json ${f#src/}" json_ok "$f"; done

# V4: every control plane with 2 Rust workers over nats (incl. 4 MB shipped data), and Go cp + Go/C++ uds workers.
W=src/rust/run_simworker.sh
start "$T/n1" $W --transport nats --nats nats://127.0.0.1:4222 --threads 4 && start "$T/n2" $W --transport nats --nats nats://127.0.0.1:4222 --threads 4
for cp in go:8304 typescript:8305 python:8306; do
  l=${cp%:*}; p=${cp#*:}; r=src/$l/run_controlplane.sh; [ -x $r ] || r=src/$l/bin/controlplane
  if start "$T/cp$l" $r --port $p --workers 'nats://127.0.0.1:4222?threads=8'; then check "controlplane $l nats" python3 src/python/check_jobs.py $p --heavy
  else echo "FAIL controlplane start $l"; fails=$((fails+1)); fi
  last=$(( ${#pids[@]} - 1 )); kill "${pids[$last]}" 2>/dev/null; wait "${pids[$last]}" 2>/dev/null; unset "pids[$last]"
done
stop
for w in go cpp rust; do
  S=/tmp/tlb_v_$w.sock; rm -f $S; r=src/$w/run_simworker.sh; [ -x $r ] || r=src/$w/bin/simworker
  if start "$T/u$w" $r --transport uds --socket $S --threads 4 && start "$T/ucp$w" src/go/bin/controlplane --port 8304 --workers "uds://$S?threads=4"; then
    check "go controlplane + $w uds" python3 src/python/check_jobs.py 8304
  else echo "FAIL uds start $w"; fails=$((fails+1)); fi
  stop; rm -f $S
done
rm -rf "$T"
echo "fails=$fails"; exit $((fails > 0))
