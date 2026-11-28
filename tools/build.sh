#!/bin/sh
# Builds the shared Go test tools into tools/bin/: wsload (WS load client),
# wsref (reference §5.2 WS server, port 8299), httpref (reference §5.1 HTTP server, port 8199),
# boundary (§6.5 V4 boundary client) and echoworker (a Go worker used only to self-test boundary).
set -eu
cd "$(dirname "$0")"
mkdir -p bin
start=$(date +%s)
for m in wsload wsref httpref; do
  (cd "$m" && go mod tidy >/dev/null 2>&1 || true; go build -trimpath -o ../bin/"$m" .)
  echo "built tools/bin/$m"
done
(cd boundary && go mod tidy >/dev/null 2>&1 || true; go build -trimpath -o ../bin/boundary . && go build -trimpath -o ../bin/echoworker ./cmd/echoworker)
echo "built tools/bin/boundary tools/bin/echoworker"
echo "build wall time: $(( $(date +%s) - start ))s"
