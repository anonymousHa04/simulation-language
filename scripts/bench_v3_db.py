"""V3 database/queue runner (SPEC §5.4): each language's run_db.sh, R process runs, round-robin.
Needs `scripts/services.sh start` (Postgres :5432, Redis :6379, NATS :4222); if any is down every case is BLOCKED.
Writes raw-results/v3/db_<tag>.jsonl; checks verify == (210000, 115305000).
usage: python3 scripts/bench_v3_db.py [--reps 5] [--langs c,cpp,...] [--tag final]
"""
import argparse, os, socket, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from benchlib import ROOT, LANGS, timed_run, append_jsonl

VERIFY = {"count": 210000, "sum_qty": 115305000}


def down_services():
    bad = []
    for name, port in (("postgres", 5432), ("redis", 6379), ("nats", 4222)):
        try: socket.create_connection(("127.0.0.1", port), 1).close()
        except OSError: bad.append(name)
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--langs", default=",".join(LANGS))
    ap.add_argument("--tag", default="final")
    a = ap.parse_args()
    out = os.path.join(ROOT, "raw-results", "v3", f"db_{a.tag}.jsonl")
    langs = a.langs.split(",")
    down = down_services()
    todo = []
    for l in langs:
        run = os.path.join(ROOT, "src", l, "run_db.sh")
        reason = f"services down: {','.join(down)}" if down else None if os.path.exists(run) else f"no src/{l}/run_db.sh"
        if reason:
            append_jsonl(out, {"lang": l, "status": "BLOCKED", "reason": reason})
            print(f"db {l:10s} BLOCKED ({reason})", flush=True)
        else:
            todo.append(l)
    for rep in range(a.reps):
        for l in todo:
            rec = timed_run([os.path.join(ROOT, "src", l, "run_db.sh")], timeout=1800)
            o = rec.get("out") or {}
            v = o.get("verify") or {}
            ok = rec["rc"] == 0 and all(v.get(k) == x for k, x in VERIFY.items())
            rec.update({"lang": l, "rep": rep, "status": "ok" if ok else "FAIL"})
            append_jsonl(out, rec)
            ph = o.get("phases") or {}
            g = lambda k: round((ph.get(k) or {}).get("ops_per_s") or 0)
            print(f"db {l:10s} rep{rep} {rec['status']} rc={rec['rc']} verify={v} single_ins={g('pg_single_insert')}/s "
                  f"point={g('pg_point_read')}/s redis={g('redis_set_get')}/s nats_rr={g('nats_request_reply')}/s", flush=True)


if __name__ == "__main__":
    main()
