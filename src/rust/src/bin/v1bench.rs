//! V1 single-process baseline workloads (SPEC §1).
//! usage: v1bench <workload> [--iters K] [--test]

use std::collections::HashMap;
use std::hint::black_box;
use std::process::exit;
use std::sync::atomic::Ordering;
use std::time::Instant;

use tlb::{bits, fnv1a32, CountingAlloc, XorShift32, ALLOC_BYTES, ALLOC_COUNT};

#[global_allocator]
static GLOBAL: CountingAlloc = CountingAlloc;

#[derive(Clone, PartialEq, Debug)]
enum Val {
    U(u64),
    S(String),
}

type Res = Vec<(&'static str, Val)>;

fn u(k: &'static str, v: impl Into<u64>) -> (&'static str, Val) {
    (k, Val::U(v.into()))
}

fn f6(out: &mut Res, k: &'static str, kb: &'static str, d: f64) {
    out.push((k, Val::S(format!("{:.6}", d))));
    out.push((kb, Val::S(bits(d))));
}

// ---------------------------------------------------------------------------

fn w_int_arith(n: u32) -> Res {
    let mut x: u32 = 1;
    let mut acc: u32 = 0;
    for _ in 0..n {
        x = x.wrapping_mul(1664525).wrapping_add(1013904223);
        acc = acc.wrapping_add(x % 1000003);
        acc ^= x >> 11;
    }
    vec![u("acc", acc)]
}

fn w_float_arith(n: u32) -> Res {
    let mut s = 0.0f64;
    let mut y = 1.0f64;
    for i in 0..n {
        let d = i as f64 + 1.0;
        s = s + d.sqrt() / (d + 0.5);
        y = (y * 0.999999) + (1.0 / d);
    }
    let mut r = Vec::new();
    f6(&mut r, "s", "s_bits", s);
    f6(&mut r, "y", "y_bits", y);
    r
}

fn w_matmul(n: usize) -> Res {
    let mut a = vec![0.0f64; n * n];
    let mut b = vec![0.0f64; n * n];
    for i in 0..n {
        for j in 0..n {
            a[i * n + j] = ((i * 7 + j * 3) % 101) as f64 / 101.0 - 0.5;
            b[i * n + j] = ((i * 5 + j * 11) % 103) as f64 / 103.0 - 0.5;
        }
    }
    let mut c = vec![0.0f64; n * n];
    for i in 0..n {
        let crow = &mut c[i * n..(i + 1) * n];
        for k in 0..n {
            let av = a[i * n + k];
            let brow = &b[k * n..(k + 1) * n];
            for (cv, &bv) in crow.iter_mut().zip(brow) {
                *cv = *cv + av * bv;
            }
        }
    }
    let mut sum = 0.0f64;
    for &v in &c {
        sum = sum + v;
    }
    let mut r = Vec::new();
    f6(&mut r, "sum", "sum_bits", sum);
    f6(&mut r, "c00", "c00_bits", c[0]);
    r
}

fn w_mem_seq(m: usize, passes: u32) -> Res {
    let mut rng = XorShift32::new(2463534242);
    let arr: Vec<u32> = (0..m).map(|_| rng.next()).collect();
    let mut acc: u32 = 0;
    for _ in 0..passes {
        for &v in &arr {
            acc = acc.wrapping_add(v);
        }
    }
    vec![u("acc", acc)]
}

fn w_mem_random(m: usize, steps: u32) -> Res {
    let mut rng = XorShift32::new(88675123);
    let mut perm: Vec<u32> = (0..m as u32).collect();
    for i in (1..m).rev() {
        let j = (rng.next() % i as u32) as usize;
        perm.swap(i, j);
    }
    let mut p: u32 = 0;
    let mut acc: u32 = 0;
    for _ in 0..steps {
        p = perm[p as usize];
        acc = acc.wrapping_mul(31).wrapping_add(p);
    }
    vec![u("acc", acc), u("p", p)]
}

fn sorted_checksum(data: &[u32]) -> Res {
    let mut acc: u32 = 0;
    for (i, &v) in data.iter().enumerate() {
        acc = acc.wrapping_add(v ^ (i as u32));
    }
    vec![u("acc", acc), u("first", data[0]), u("last", data[data.len() - 1])]
}

fn w_sort_std(n: usize) -> Res {
    let mut rng = XorShift32::new(42);
    let mut data: Vec<u32> = (0..n).map(|_| rng.next()).collect();
    data.sort_unstable();
    sorted_checksum(&data)
}

fn w_hashmap(k: u32, keyspace: u32) -> Res {
    let mut rng = XorShift32::new(7);
    // std HashMap with the default SipHash-1-3 hasher (DoS-resistant, not the fastest).
    let mut m: HashMap<u32, u32> = HashMap::new();
    for i in 0..k {
        m.insert(rng.next() % keyspace, i);
    }
    let size1 = m.len() as u64;
    let mut hits = 0u64;
    let mut acc: u32 = 0;
    for _ in 0..k {
        let key = rng.next() % keyspace;
        if let Some(&v) = m.get(&key) {
            hits += 1;
            acc = acc.wrapping_add(v);
        }
    }
    let mut deleted = 0u64;
    for _ in 0..k {
        let key = rng.next() % keyspace;
        if m.remove(&key).is_some() {
            deleted += 1;
        }
    }
    vec![
        u("size1", size1),
        u("hits", hits),
        u("acc", acc),
        u("deleted", deleted),
        u("size2", m.len() as u64),
    ]
}

fn w_merge_sort(n: usize) -> Res {
    let mut rng = XorShift32::new(99);
    let mut a: Vec<u32> = (0..n).map(|_| rng.next()).collect();
    let mut b: Vec<u32> = vec![0; n];
    let mut width = 1usize;
    while width < n {
        let mut lo = 0usize;
        while lo < n {
            let mid = (lo + width).min(n);
            let hi = (lo + 2 * width).min(n);
            let (mut i, mut j, mut k) = (lo, mid, lo);
            while i < mid && j < hi {
                if a[i] <= a[j] {
                    b[k] = a[i];
                    i += 1;
                } else {
                    b[k] = a[j];
                    j += 1;
                }
                k += 1;
            }
            let r1 = mid - i;
            b[k..k + r1].copy_from_slice(&a[i..mid]);
            k += r1;
            b[k..k + (hi - j)].copy_from_slice(&a[j..hi]);
            lo += 2 * width;
        }
        std::mem::swap(&mut a, &mut b);
        width *= 2;
    }
    sorted_checksum(&a)
}

fn w_binary_search(n: usize, q: u32) -> Res {
    let mut rng = XorShift32::new(12345);
    let mut arr: Vec<u32> = vec![0; n];
    for i in 1..n {
        arr[i] = arr[i - 1] + 1 + (rng.next() % 8);
    }
    let maxv = arr[n - 1];
    let mut found = 0u64;
    let mut acc: u32 = 0;
    for _ in 0..q {
        let t = rng.next() % (maxv + 1);
        let (mut lo, mut hi) = (0usize, n);
        while lo < hi {
            let mid = (lo + hi) / 2;
            if arr[mid] < t {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if lo < n && arr[lo] == t {
            found += 1;
        }
        acc = acc.wrapping_add(lo as u32);
    }
    vec![u("found", found), u("acc", acc)]
}

fn w_hashing(b: usize) -> Res {
    let buf: Vec<u8> = (0..b as u32)
        .map(|j| (j.wrapping_mul(31).wrapping_add(j >> 8) & 0xFF) as u8)
        .collect();
    let full = fnv1a32(&buf);
    let mut x: u32 = 0;
    for chunk in buf.chunks_exact(64) {
        x = x.wrapping_mul(31).wrapping_add(fnv1a32(chunk));
    }
    vec![u("full", full), u("chunks_mix", x)]
}

fn w_lcs_dp(l: usize) -> Res {
    let mut rng = XorShift32::new(2024);
    let a: Vec<u32> = (0..l).map(|_| rng.next() % 4).collect();
    let b: Vec<u32> = (0..l).map(|_| rng.next() % 4).collect();
    let mut prev: Vec<u32> = vec![0; l + 1];
    let mut cur: Vec<u32> = vec![0; l + 1];
    for i in 1..=l {
        let ai = a[i - 1];
        for j in 1..=l {
            cur[j] = if ai == b[j - 1] { prev[j - 1] + 1 } else { prev[j].max(cur[j - 1]) };
        }
        std::mem::swap(&mut prev, &mut cur);
    }
    vec![u("lcs", prev[l])]
}

fn w_bfs(v: usize, e: usize) -> Res {
    let mut rng = XorShift32::new(31337);
    let vv = v as u32;
    let mut us: Vec<u32> = vec![0; e];
    let mut vs: Vec<u32> = vec![0; e];
    let mut deg: Vec<u32> = vec![0; v];
    for k in 0..e {
        let a = rng.next() % vv;
        let b = rng.next() % vv;
        us[k] = a;
        vs[k] = b;
        deg[a as usize] += 1;
    }
    let mut off: Vec<u32> = vec![0; v + 1];
    for i in 0..v {
        off[i + 1] = off[i] + deg[i];
    }
    let mut pos: Vec<u32> = off[..v].to_vec();
    let mut adj: Vec<u32> = vec![0; e];
    for k in 0..e {
        let a = us[k] as usize;
        adj[pos[a] as usize] = vs[k];
        pos[a] += 1;
    }
    let mut dist: Vec<i32> = vec![-1; v];
    dist[0] = 0;
    let mut queue: Vec<u32> = vec![0; v];
    let (mut head, mut tail) = (0usize, 1usize);
    while head < tail {
        let x = queue[head] as usize;
        head += 1;
        let du = dist[x] + 1;
        for &y in &adj[off[x] as usize..off[x + 1] as usize] {
            if dist[y as usize] < 0 {
                dist[y as usize] = du;
                queue[tail] = y;
                tail += 1;
            }
        }
    }
    let (mut reached, mut dsum, mut maxd) = (0u64, 0i64, 0i32);
    for &d in &dist {
        if d >= 0 {
            reached += 1;
            dsum += d as i64;
            if d > maxd {
                maxd = d;
            }
        }
    }
    vec![u("reached", reached), u("dsum", dsum as u64), u("maxd", maxd as u32)]
}

fn w_trading_seq(s: usize, bars: usize) -> Res {
    let d = tlb::gen_dataset("default", bars).unwrap();
    let res: Vec<tlb::StratResult> =
        (0..s).map(|i| tlb::run_strategy(i, &d.high, &d.low, &d.close, &d.volume)).collect();
    let agg = tlb::aggregate(&res);
    let mut r = vec![u("total_trades", agg.total_trades)];
    f6(&mut r, "sum_equity", "sum_equity_bits", agg.sum_equity);
    r.push(u("strategies_hash", agg.strategies_hash));
    r
}

// ---------------------------------------------------------------------------

fn run(wl: &str, test: bool) -> Option<Res> {
    let t = test;
    let pick = |full: usize, small: usize| black_box(if t { small } else { full });
    Some(match wl {
        "noop" => Vec::new(),
        "int_arith" => w_int_arith(pick(50_000_000, 100_000) as u32),
        "float_arith" => w_float_arith(pick(20_000_000, 100_000) as u32),
        "matmul" => w_matmul(pick(384, 32)),
        "mem_seq" => w_mem_seq(pick(16_777_216, 65_536), black_box(4)),
        "mem_random" => w_mem_random(pick(16_777_216, 65_536), pick(16_777_216, 65_536) as u32),
        "sort_std" => w_sort_std(pick(4_000_000, 10_000)),
        "hashmap" => w_hashmap(pick(2_000_000, 10_000) as u32, pick(4_000_000, 20_000) as u32),
        "merge_sort" => w_merge_sort(pick(1_000_000, 10_000)),
        "binary_search" => w_binary_search(pick(4_000_000, 10_000), pick(2_000_000, 5_000) as u32),
        "hashing" => w_hashing(pick(16_777_216, 65_536)),
        "lcs_dp" => w_lcs_dp(pick(4000, 200)),
        "bfs" => w_bfs(pick(500_000, 2_000), pick(3_000_000, 12_000)),
        "trading_seq" => w_trading_seq(black_box(48), pick(150_000, 2_000)),
        _ => return None,
    })
}

fn json_str(s: &str) -> String {
    // Workload names and values are plain ASCII without quotes/backslashes.
    format!("\"{}\"", s)
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        eprintln!("usage: v1bench <workload> [--iters K] [--test]");
        exit(1);
    }
    let wl = args[0].clone();
    let test = args.iter().any(|a| a == "--test");
    let mut iters = 1usize;
    if let Some(p) = args.iter().position(|a| a == "--iters") {
        iters = match args.get(p + 1).and_then(|s| s.parse().ok()) {
            Some(k) if k >= 1 => k,
            _ => {
                eprintln!("bad --iters");
                exit(1);
            }
        };
    }
    if run_check(&wl) {
        eprintln!("unknown workload {}", wl);
        exit(1);
    }

    let mut times: Vec<u128> = Vec::with_capacity(iters);
    let mut result: Option<Res> = None;
    let mut c_sum = 0u64;
    let mut b_sum = 0u64;
    for _ in 0..iters {
        let ca = ALLOC_COUNT.load(Ordering::Relaxed);
        let ba = ALLOC_BYTES.load(Ordering::Relaxed);
        let t0 = Instant::now();
        let r = black_box(run(&wl, test).unwrap());
        let dt = t0.elapsed().as_nanos();
        c_sum += ALLOC_COUNT.load(Ordering::Relaxed) - ca;
        b_sum += ALLOC_BYTES.load(Ordering::Relaxed) - ba;
        times.push(dt);
        if let Some(prev) = &result {
            if *prev != r {
                eprintln!("checksum mismatch between iterations");
                exit(2);
            }
        }
        result = Some(r);
    }

    let res = result.unwrap();
    let fields: Vec<String> = res
        .iter()
        .map(|(k, v)| match v {
            Val::U(n) => format!("{}:{}", json_str(k), n),
            Val::S(s) => format!("{}:{}", json_str(k), json_str(s)),
        })
        .collect();
    let times_s: Vec<String> = times.iter().map(|t| t.to_string()).collect();
    println!(
        "{{\"lang\":\"rust\",\"workload\":{},\"size\":\"{}\",\"iters_ns\":[{}],\"result\":{{{}}},\"alloc_count\":{},\"alloc_bytes\":{},\"gc_count\":null,\"gc_pause_ns\":null}}",
        json_str(&wl),
        if test { "test" } else { "full" },
        times_s.join(","),
        fields.join(","),
        c_sum,
        b_sum
    );
}

fn run_check(wl: &str) -> bool {
    !matches!(
        wl,
        "noop" | "int_arith" | "float_arith" | "matmul" | "mem_seq" | "mem_random" | "sort_std"
            | "hashmap" | "merge_sort" | "binary_search" | "hashing" | "lcs_dp" | "bfs"
            | "trading_seq"
    )
}
