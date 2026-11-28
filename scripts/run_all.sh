#!/usr/bin/env bash
# Run the timed benchmarks one at a time, quietly. Full output goes to raw-results/logs/<phase>.log;
# raw-results/logs/status.txt gets one line per phase (start, end, rc, last log line).
# usage: scripts/run_all.sh [phase ...]
# phases: v1 v2spec v2heavy v3http v3ws v3json v3db v4 analyze   (default: all, in that order)
set -u
cd "$(dirname "$0")/.."
LOG=raw-results/logs; mkdir -p "$LOG"; STATUS=$LOG/status.txt

cmd_for() {
  case $1 in
    v1)      echo "scripts/bench_v1.py" ;;
    v2spec)  echo "scripts/bench_v2.py --config spec" ;;
    v2heavy) echo "scripts/bench_v2.py --config heavy" ;;
    v3http)  echo "scripts/bench_v3_http.py" ;;
    v3ws)    echo "scripts/bench_v3_ws.py" ;;
    v3json)  echo "scripts/bench_v3_json.py" ;;
    v3db)    echo "scripts/bench_v3_db.py" ;;
    v4)      echo "scripts/bench_v4.py" ;;
    analyze) echo "scripts/analyze.py" ;;
    *)       echo "" ;;
  esac
}

phases=("$@")
[ ${#phases[@]} -eq 0 ] && phases=(v1 v2spec v2heavy v3http v3ws v3json v3db v4 analyze)

scripts/sysinfo.sh > "$LOG/sysinfo_at_start.txt" 2>&1 || true
echo "=== run_all $(date '+%F %T') phases: ${phases[*]}" >> "$STATUS"
for p in "${phases[@]}"; do
  c=$(cmd_for "$p"); script=${c%% *}
  if [ -z "$c" ]; then echo "UNKNOWN $p" >> "$STATUS"; continue; fi
  if [ ! -f "$script" ]; then echo "SKIP    $p (missing $script)" >> "$STATUS"; continue; fi
  t0=$(date +%s); echo "START   $p $(date '+%T')" >> "$STATUS"
  caffeinate -i python3 $c > "$LOG/$p.log" 2>&1; rc=$?
  t1=$(date +%s)
  echo "END     $p rc=$rc $(( (t1 - t0) / 60 ))min | $(tail -n 1 "$LOG/$p.log" | cut -c1-150)" >> "$STATUS"
done
echo "=== done $(date '+%F %T')" >> "$STATUS"
