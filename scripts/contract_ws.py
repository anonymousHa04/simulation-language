#!/usr/bin/env python3
"""Contract test for the SPEC §5.2 WebSocket server (wsserver). Stdlib only.

usage: python3 scripts/contract_ws.py <port> [--host 127.0.0.1]

1. GET /stats twice (300 ms apart): JSON object with non-negative integer clients/published/sent/dropped,
   `published` must increase (the publisher ticks even with zero clients is NOT required, so a
   non-increasing value is only a WARN), counters must be monotonic.
2. Runs `tools/bin/wsload --check` (3 clients, 2 s: messages arrive, seq strictly increasing and gap-free,
   schema/values exact, broadcast identical across clients, client->server messages ignored, /stats sane).
Exit code 0 = PASS, 1 = FAIL, 2 = cannot connect / wsload missing.
"""
import json
import os
import subprocess
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WSLOAD = os.path.join(ROOT, "tools", "bin", "wsload")
KEYS = ("clients", "published", "sent", "dropped")


def get_stats(host, port):
    with urllib.request.urlopen("http://%s:%d/stats" % (host, port), timeout=5) as r:
        return r.status, r.headers.get("Content-Type", ""), json.loads(r.read())


def main():
    args = sys.argv[1:]
    host = "127.0.0.1"
    if "--host" in args:
        i = args.index("--host")
        host = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        print(__doc__)
        return 2
    port = int(args[0])
    fails = 0

    def rep(ok, name, detail=""):
        nonlocal fails
        if not ok:
            fails += 1
        print("%s %s  %s" % ("PASS" if ok else "FAIL", name, detail))

    try:
        st, ct, s1 = get_stats(host, port)
        time.sleep(0.3)
        _, _, s2 = get_stats(host, port)
    except Exception as e:  # noqa: BLE001
        print("FAIL /stats: %r" % e)
        return 2
    rep(st == 200, "stats status", str(st))
    if "application/json" not in ct:
        print("WARN stats content-type  %r" % ct)
    ok = isinstance(s1, dict) and all(
        isinstance(s.get(k), int) and not isinstance(s.get(k), bool) and s[k] >= 0 for s in (s1, s2) for k in KEYS)
    rep(ok, "stats schema", json.dumps(s1))
    if ok:
        rep(all(s2[k] >= s1[k] for k in ("published", "sent", "dropped")), "stats counters monotonic",
            "%s -> %s" % (json.dumps(s1), json.dumps(s2)))
        if s2["published"] <= s1["published"]:
            print("WARN stats published did not increase in 300 ms with no clients "
                  "(allowed if the server only ticks while clients are connected)")
    if not os.access(WSLOAD, os.X_OK):
        print("FAIL %s missing: run tools/build.sh" % WSLOAD)
        return 2
    p = subprocess.run([WSLOAD, "--check", "--url", "ws://%s:%d/ws" % (host, port)],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True, timeout=60)
    sys.stdout.write(p.stdout)
    rep(p.returncode == 0, "wsload --check", "exit %d" % p.returncode)
    try:
        _, _, s3 = get_stats(host, port)
        if isinstance(s3, dict) and isinstance(s3.get("published"), int) and ok:
            rep(s3["published"] > s2["published"], "stats published increased during check",
                "%d -> %d" % (s2["published"], s3["published"]))
    except Exception as e:  # noqa: BLE001
        rep(False, "stats after check", repr(e))
    print("PASS" if fails == 0 else "FAIL (%d failed)" % fails)
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
