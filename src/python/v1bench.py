"""V1 single-process baseline workloads (SPEC.md section 1). Pure CPython."""
import sys, json, time, gc, math
from array import array
from common import XorShift32, bits, fnv1a32, M32
import backtest_core as bt

SIZES = {
    "noop": ({}, {}),
    "int_arith": ({"N": 50_000_000}, {"N": 100_000}),
    "float_arith": ({"N": 20_000_000}, {"N": 100_000}),
    "matmul": ({"n": 384}, {"n": 32}),
    "mem_seq": ({"M": 16_777_216, "passes": 4}, {"M": 65_536, "passes": 4}),
    "mem_random": ({"M": 16_777_216, "steps": 16_777_216}, {"M": 65_536, "steps": 65_536}),
    "sort_std": ({"N": 4_000_000}, {"N": 10_000}),
    "hashmap": ({"K": 2_000_000, "keyspace": 4_000_000}, {"K": 10_000, "keyspace": 20_000}),
    "merge_sort": ({"N": 1_000_000}, {"N": 10_000}),
    "binary_search": ({"N": 4_000_000, "Q": 2_000_000}, {"N": 10_000, "Q": 5_000}),
    "hashing": ({"B": 16_777_216}, {"B": 65_536}),
    "lcs_dp": ({"L": 4000}, {"L": 200}),
    "bfs": ({"V": 500_000, "E": 3_000_000}, {"V": 2_000, "E": 12_000}),
    "trading_seq": ({"S": 48, "bars": 150_000}, {"S": 48, "bars": 2_000}),
}


def w_noop():
    return {}


def w_int_arith(N):
    x = 1; acc = 0
    for i in range(N):
        x = (x * 1664525 + 1013904223) & M32
        acc = (acc + (x % 1000003)) & M32
        acc = acc ^ (x >> 11)
    return {"acc": acc}


def w_float_arith(N):
    s = 0.0; y = 1.0
    sqrt = math.sqrt
    for i in range(N):
        d = float(i) + 1.0
        s = s + sqrt(d) / (d + 0.5)
        y = (y * 0.999999) + (1.0 / d)
    return {"s": "%.6f" % s, "s_bits": bits(s), "y": "%.6f" % y, "y_bits": bits(y)}


def w_matmul(n):
    A = [((i * 7 + j * 3) % 101) / 101.0 - 0.5 for i in range(n) for j in range(n)]
    B = [((i * 5 + j * 11) % 103) / 103.0 - 0.5 for i in range(n) for j in range(n)]
    C = [0.0] * (n * n)
    for i in range(n):
        row = i * n
        Crow = C[row:row + n]
        for k in range(n):
            a = A[row + k]
            kb = k * n
            Brow = B[kb:kb + n]
            for j in range(n):
                Crow[j] = Crow[j] + a * Brow[j]
        C[row:row + n] = Crow
    s = 0.0
    for v in C:
        s = s + v
    return {"sum": "%.6f" % s, "sum_bits": bits(s), "c00": "%.6f" % C[0], "c00_bits": bits(C[0])}


def w_mem_seq(M, passes):
    r = XorShift32(2463534242)
    nx = r.next
    arr = array("I", [0]) * M
    for i in range(M):
        arr[i] = nx()
    acc = 0
    for _ in range(passes):
        for v in arr:
            acc = (acc + v) & M32
    return {"acc": acc}


def w_mem_random(M, steps):
    r = XorShift32(88675123)
    nx = r.next
    perm = array("I", range(M))
    for i in range(M - 1, 0, -1):
        j = nx() % i
        perm[i], perm[j] = perm[j], perm[i]
    p = 0; acc = 0
    for _ in range(steps):
        p = perm[p]
        acc = (acc * 31 + p) & M32
    return {"acc": acc, "p": p}


def _sorted_checksum(data):
    acc = 0
    for i, v in enumerate(data):
        acc = (acc + (v ^ (i & M32))) & M32
    return {"acc": acc, "first": data[0], "last": data[-1]}


def w_sort_std(N):
    r = XorShift32(42)
    nx = r.next
    data = [nx() for _ in range(N)]
    data.sort()
    return _sorted_checksum(data)


def w_hashmap(K, keyspace):
    r = XorShift32(7)
    nx = r.next
    m = {}
    for i in range(K):
        m[nx() % keyspace] = i
    size1 = len(m)
    hits = 0; acc = 0
    for i in range(K):
        k = nx() % keyspace
        v = m.get(k)
        if v is not None:
            hits += 1
            acc = (acc + v) & M32
    deleted = 0
    for i in range(K):
        k = nx() % keyspace
        if m.pop(k, None) is not None:
            deleted += 1
    return {"size1": size1, "hits": hits, "acc": acc, "deleted": deleted, "size2": len(m)}


def w_merge_sort(N):
    r = XorShift32(99)
    nx = r.next
    a = [nx() for _ in range(N)]
    b = [0] * N
    width = 1
    while width < N:
        lo = 0
        while lo < N:
            mid = min(lo + width, N); hi = min(lo + 2 * width, N)
            i = lo; j = mid; k = lo
            while i < mid and j < hi:
                if a[i] <= a[j]:
                    b[k] = a[i]; i += 1
                else:
                    b[k] = a[j]; j += 1
                k += 1
            if i < mid:
                b[k:k + (mid - i)] = a[i:mid]; k += mid - i
            if j < hi:
                b[k:k + (hi - j)] = a[j:hi]
            lo += 2 * width
        a, b = b, a
        width *= 2
    return _sorted_checksum(a)


def w_binary_search(N, Q):
    r = XorShift32(12345)
    nx = r.next
    A = [0] * N
    for i in range(1, N):
        A[i] = A[i - 1] + 1 + (nx() % 8)
    maxv = A[N - 1]
    found = 0; acc = 0
    for _ in range(Q):
        t = nx() % (maxv + 1)
        lo = 0; hi = N
        while lo < hi:
            mid = (lo + hi) >> 1
            if A[mid] < t:
                lo = mid + 1
            else:
                hi = mid
        if lo < N and A[lo] == t:
            found += 1
        acc = (acc + lo) & M32
    return {"found": found, "acc": acc}


def w_hashing(B):
    buf = bytes([(j * 31 + (j >> 8)) & 0xFF for j in range(B)])
    full = fnv1a32(buf)
    x = 0
    for off in range(0, B, 64):
        h = 2166136261
        for b in buf[off:off + 64]:
            h = ((h ^ b) * 16777619) & M32
        x = (x * 31 + h) & M32
    return {"full": full, "chunks_mix": x}


def w_lcs_dp(L):
    r = XorShift32(2024)
    nx = r.next
    a = [nx() % 4 for _ in range(L)]
    b = [nx() % 4 for _ in range(L)]
    prev = [0] * (L + 1); cur = [0] * (L + 1)
    for i in range(1, L + 1):
        ai = a[i - 1]
        left = 0
        for j in range(1, L + 1):
            if ai == b[j - 1]:
                left = prev[j - 1] + 1
            else:
                p = prev[j]
                left = p if p > left else left
            cur[j] = left
        prev, cur = cur, prev
    return {"lcs": prev[L]}


def w_bfs(V, E):
    r = XorShift32(31337)
    nx = r.next
    us = array("I", [0]) * E; vs = array("I", [0]) * E
    deg = [0] * V
    for e in range(E):
        u = nx() % V; v = nx() % V
        us[e] = u; vs[e] = v; deg[u] += 1
    off = [0] * (V + 1)
    for i in range(V):
        off[i + 1] = off[i] + deg[i]
    pos = off[:V]
    adj = array("I", [0]) * E
    for e in range(E):
        u = us[e]
        adj[pos[u]] = vs[e]; pos[u] += 1
    dist = [-1] * V
    dist[0] = 0
    queue = [0] * V
    head = 0; tail = 1
    while head < tail:
        u = queue[head]; head += 1
        du = dist[u] + 1
        for k in range(off[u], off[u + 1]):
            v = adj[k]
            if dist[v] < 0:
                dist[v] = du
                queue[tail] = v; tail += 1
    reached = 0; dsum = 0; maxd = 0
    for d in dist:
        if d >= 0:
            reached += 1; dsum += d
            if d > maxd:
                maxd = d
    return {"reached": reached, "dsum": dsum, "maxd": maxd}


def w_trading_seq(S, bars):
    o, h, l, c, v = bt.gen_dataset("default", bars)
    res = [bt.run_strategy(s, h, l, c, v) for s in range(S)]
    agg, _ = bt.aggregate(res)
    return agg


def main():
    args = sys.argv[1:]
    if not args:
        raise SystemExit("usage: v1bench <workload> [--iters K] [--test]")
    wl = args[0]
    iters = 1
    test = "--test" in args
    if "--iters" in args:
        iters = int(args[args.index("--iters") + 1])
    if wl not in SIZES:
        raise SystemExit("unknown workload " + wl)
    params = SIZES[wl][1 if test else 0]
    fn = globals()["w_" + wl]
    times = []
    result = None
    gc0 = sum(s["collections"] for s in gc.get_stats())
    for _ in range(iters):
        t0 = time.perf_counter_ns()
        r = fn(**params)
        t1 = time.perf_counter_ns()
        times.append(t1 - t0)
        if result is not None and r != result:
            sys.stderr.write("checksum mismatch between iterations\n")
            sys.exit(2)
        result = r
    gc1 = sum(s["collections"] for s in gc.get_stats())
    out = {"lang": "python", "workload": wl, "size": "test" if test else "full",
           "iters_ns": times, "result": result, "alloc_count": None, "alloc_bytes": None,
           "gc_count": gc1 - gc0, "gc_pause_ns": None}
    print(json.dumps(out))


if __name__ == "__main__":
    main()
