#!/usr/bin/env bash
# Start/stop the shared V3/V4 infrastructure with repo-local state (.services/), all on 127.0.0.1.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; S="$ROOT/.services"; mkdir -p "$S"
PGBIN=/opt/homebrew/opt/postgresql@17/bin
case "${1:-status}" in
start)
  if [ ! -d "$S/pg" ]; then "$PGBIN/initdb" -D "$S/pg" -A trust -U "$USER" >/dev/null; fi
  # bench-friendly but durable settings; documented in environment/versions.txt
  "$PGBIN/pg_ctl" -D "$S/pg" -l "$S/pg.log" -o "-c listen_addresses=127.0.0.1 -c port=5432 -c max_connections=300 -c shared_buffers=512MB" -w start >/dev/null || true
  "$PGBIN/psql" -h 127.0.0.1 -d postgres -tAc "SELECT 1 FROM pg_database WHERE datname='bench'" | grep -q 1 || "$PGBIN/createdb" -h 127.0.0.1 bench
  redis-cli -h 127.0.0.1 ping >/dev/null 2>&1 || redis-server --bind 127.0.0.1 --port 6379 --daemonize yes --save "" --appendonly no --logfile "$S/redis.log" --dir "$S"
  if ! nc -z 127.0.0.1 4222 2>/dev/null; then nohup nats-server -a 127.0.0.1 -p 4222 -c "$(dirname "$0")/nats.conf" > "$S/nats.log" 2>&1 & echo $! > "$S/nats.pid"; sleep 0.5; fi
  "$0" status ;;
stop)
  "$PGBIN/pg_ctl" -D "$S/pg" -m fast stop >/dev/null 2>&1 || true
  redis-cli -h 127.0.0.1 shutdown nosave >/dev/null 2>&1 || true
  [ -f "$S/nats.pid" ] && kill "$(cat "$S/nats.pid")" 2>/dev/null || true; rm -f "$S/nats.pid" ;;
status)
  printf "postgres: "; "$PGBIN/pg_isready" -h 127.0.0.1 -p 5432 || true
  printf "redis:    "; redis-cli -h 127.0.0.1 ping 2>&1 || true
  printf "nats:     "; nc -z 127.0.0.1 4222 && echo up || echo down ;;
esac
