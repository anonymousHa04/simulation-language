"""V4 Python research workflow (SPEC 6.4): generate the dataset in Python, then run S strategies via
  a = pure Python          (backtest_core, sequential)
  b = numpy-vectorized     (backtest_numpy.run_vectorized: all strategies per bar)
  c = Rust FFI             (ffi/rust tlb_rust.run_strategies, PyO3, zero-copy numpy buffers)
  d = C++ FFI              (ffi/cpp ctypes; the numpy buffers are copied once into the kernel's Dataset)
  e = remote Rust worker over gRPC (tasks of --chunk strategies, all in flight at once on one channel)
  f = Python control plane + Rust workers (POST /jobs to --controlplane)

usage: .venv/bin/python research_bench.py [--strategies 48] [--bars 5000] [--dataset default]
         [--methods abcdef] [--chunk 10] [--ship-data 1] [--worker 127.0.0.1:50051]
         [--controlplane http://127.0.0.1:8306]
--ship-data 1: (e) sends the Python-generated bars inline; (f) asks the control plane for ship_data=true
(the control plane generates its own copy). 0: the worker generates/caches the dataset itself.
Prints one JSON object: gen_ns, then per method run_ns and the SPEC 2.5 aggregate, `match` against the
expected/v2 golden when one exists (else against method a or the first method run). Exit 1 on mismatch.
"""
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "ffi", "rust")]
import numpy as np  # noqa: E402

import backtest_core as bt  # noqa: E402

KEYS = ("total_trades", "sum_equity", "sum_equity_bits", "strategies_hash")


def opts(argv):
    o = {"strategies": 48, "bars": 5000, "dataset": "default", "methods": "abcdef", "chunk": 10,
         "ship-data": 1, "worker": "127.0.0.1:50051", "controlplane": "http://127.0.0.1:8306"}
    for i in range(0, len(argv), 2):
        k = argv[i].lstrip("-")
        if k not in o or i + 1 >= len(argv):
            raise SystemExit("bad argument " + argv[i])
        o[k] = type(o[k])(argv[i + 1])
    return o


def via_grpc(o, S, B, arrays):
    import grpc
    from benchpb import bench_pb2 as pb
    ship = bool(o["ship-data"])
    data = pb.JobRequest(high=arrays[0], low=arrays[1], close=arrays[2], volume=arrays[3]).SerializeToString() \
        if ship else b""
    with grpc.insecure_channel(o["worker"], options=[("grpc.max_send_message_length", -1),
                                                     ("grpc.max_receive_message_length", -1)]) as ch:
        run = ch.unary_unary("/bench.SimWorker/Run", response_deserializer=pb.JobResponse.FromString)
        futs = [run.future(pb.JobRequest(job_id=1, strategy_start=a, strategy_count=n, bars=B,
                                         dataset=o["dataset"], ship_data=ship).SerializeToString() + data,
                           timeout=600) for a, n in jobs_split(S, o["chunk"])]
        return [(r.s, r.trades, r.wins, r.losses, r.final_equity, r.max_dd)
                for f in futs for r in f.result().results]


def jobs_split(S, C):
    return [(a, min(C, S - a)) for a in range(0, S, C)]


def via_controlplane(o, S, B):
    import urllib.request
    body = json.dumps({"strategies": S, "bars": B, "dataset": o["dataset"], "chunk": o["chunk"],
                       "ship_data": bool(o["ship-data"])}).encode()
    req = urllib.request.Request(o["controlplane"] + "/jobs", data=body, method="POST",
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=600) as r:
        return json.loads(r.read())


def main():
    o = opts(sys.argv[1:])
    S, B, name = o["strategies"], o["bars"], o["dataset"]
    t0 = time.perf_counter_ns()
    _o, h, l, c, v = bt.gen_dataset(name, B)
    arrays = (np.array(h), np.array(l), np.array(c), np.array(v, dtype=np.uint32))
    out = {"strategies": S, "bars": B, "dataset": name, "gen_ns": time.perf_counter_ns() - t0, "methods": {}}

    for m in o["methods"]:
        t0 = time.perf_counter_ns()
        if m == "a":
            res = [bt.run_strategy(s, h, l, c, v) for s in range(S)]
        elif m == "b":
            import backtest_numpy
            res = backtest_numpy.run_vectorized(S, h, l, c, v)
        elif m == "c":
            import tlb_rust
            res = tlb_rust.run_strategies(*arrays, 0, S)
        elif m == "d":
            from ffi.cpp.tlbcpp import CppDataset
            res = CppDataset.from_arrays(*arrays).run_strategies(0, S)
        elif m == "e":
            res = via_grpc(o, S, B, arrays)
        elif m == "f":
            res = via_controlplane(o, S, B)
        else:
            raise SystemExit("unknown method " + m)
        ns = time.perf_counter_ns() - t0
        agg = {k: res[k] for k in KEYS} if m == "f" else bt.aggregate(sorted(res))[0]
        out["methods"][m] = dict(agg, run_ns=ns)

    gold = os.path.join(HERE, "..", "..", "expected", "v2", "%s_S%d_B%d.json" % (name, S, B))
    ref = json.load(open(gold)) if os.path.exists(gold) else next(iter(out["methods"].values()), {})
    out["reference"] = "golden" if os.path.exists(gold) else "first method"
    ok = True
    for r in out["methods"].values():
        r["match"] = all(r[k] == ref[k] for k in KEYS)
        ok &= r["match"]
    print(json.dumps(out))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
