//! V3 JSON benchmark (SPEC §5.3, expected/json/SCHEMA.md): serde + serde_json typed structs.
//! usage: jsonbench [--test] [--corpus DIR]
//!
//! Validation = type-checked deserialization into the derived structs: every field is required
//! (no `#[serde(default)]`), and the type has to match (an integer field rejects strings and floats,
//! `side` rejects anything except "buy"/"sell"). Unknown fields are ignored.

use std::hint::black_box;
use std::path::PathBuf;
use std::sync::atomic::Ordering;
use std::time::{Duration, Instant};

use serde::de::DeserializeOwned;
use serde::{Deserialize, Serialize};

use tlb::{CountingAlloc, ALLOC_BYTES, ALLOC_COUNT};
use tlb_v3::{die, Args};

#[global_allocator]
static GLOBAL: CountingAlloc = CountingAlloc;

// ---------------------------------------------------------------------------
// schemas

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Debug)]
#[serde(rename_all = "lowercase")]
enum Side {
    Buy,
    Sell,
}

impl Side {
    fn as_str(self) -> &'static str {
        match self {
            Side::Buy => "buy",
            Side::Sell => "sell",
        }
    }
}

#[derive(Serialize, Deserialize)]
struct Tick {
    seq: i64,
    ts: i64,
    sym: String,
    px: f64,
    qty: i64,
    side: Side,
    venue: String,
}

#[derive(Serialize, Deserialize)]
struct Level {
    px: f64,
    qty: i64,
    orders: i64,
}

#[derive(Serialize, Deserialize)]
struct BookSnapshot {
    sym: String,
    ts: i64,
    seq: i64,
    bids: Vec<Level>,
    asks: Vec<Level>,
}

#[derive(Serialize, Deserialize)]
struct Bar {
    t: i64,
    o: f64,
    h: f64,
    l: f64,
    c: f64,
    v: i64,
}

#[derive(Serialize, Deserialize)]
struct BarSeries {
    symbol: String,
    interval: String,
    bars: Vec<Bar>,
}

#[derive(Serialize, Deserialize)]
struct Lot {
    px: f64,
    qty: i64,
    ts: i64,
}

#[derive(Serialize, Deserialize)]
struct Greeks {
    delta: f64,
    gamma: f64,
    vega: f64,
    theta: f64,
}

#[derive(Serialize, Deserialize)]
struct Position {
    sym: String,
    qty: i64,
    avg_px: f64,
    lots: Vec<Lot>,
    greeks: Greeks,
    tags: Vec<String>,
}

#[derive(Serialize, Deserialize)]
struct Limits {
    max_notional: f64,
    max_pos: i64,
}

#[derive(Serialize, Deserialize)]
struct Account {
    id: String,
    currency: String,
    positions: Vec<Position>,
    limits: Limits,
}

#[derive(Serialize, Deserialize)]
struct Flags {
    intraday: bool,
    stale: bool,
}

#[derive(Serialize, Deserialize)]
struct Meta {
    source: String,
    version: i64,
    flags: Flags,
}

#[derive(Serialize, Deserialize)]
struct Portfolio {
    portfolio_id: String,
    as_of: i64,
    accounts: Vec<Account>,
    meta: Meta,
}

// ---------------------------------------------------------------------------
// checksums (SCHEMA.md)

fn ck_small(d: &Tick) -> String {
    format!("{}:{}:{:.6}:{}:{}", d.seq, d.qty, d.px, d.sym, d.side.as_str())
}

fn ck_medium(d: &BookSnapshot) -> String {
    let mut s = 0.0f64;
    let mut o = 0i64;
    for lv in d.bids.iter().chain(d.asks.iter()) {
        s = s + lv.px * lv.qty as f64;
        o += lv.orders;
    }
    format!("{:.6}:{}", s, o)
}

fn ck_large(d: &BarSeries) -> String {
    let mut s = 0.0f64;
    let mut v = 0i64;
    for b in &d.bars {
        s = s + b.c;
        v += b.v;
    }
    format!("{:.6}:{}", s, v)
}

fn ck_nested(d: &Portfolio) -> String {
    let (mut s, mut n, mut dl) = (0.0f64, 0i64, 0.0f64);
    for a in &d.accounts {
        for p in &a.positions {
            n += 1;
            dl = dl + p.greeks.delta;
            for lot in &p.lots {
                s = s + lot.px * lot.qty as f64;
            }
        }
    }
    format!("{:.6}:{}:{:.6}", s, n, dl)
}

// ---------------------------------------------------------------------------

const MIN_TIME: Duration = Duration::from_secs(1);
const MAX_ITERS: u64 = 200_000;

/// Repeat `f` for >= 1 s or 200,000 iterations, whichever is first (3 with --test).
/// The clock is read every 16 iterations so that reading it does not dominate tiny documents.
fn repeat(test: bool, mut f: impl FnMut()) -> (u64, u128) {
    let t0 = Instant::now();
    let mut n = 0u64;
    loop {
        f();
        n += 1;
        if test {
            if n == 3 {
                break;
            }
        } else if n >= MAX_ITERS || (n % 16 == 0 && t0.elapsed() >= MIN_TIME) {
            break;
        }
    }
    (n, t0.elapsed().as_nanos())
}

fn mb_s(bytes: usize, ns_op: f64) -> f64 {
    if ns_op <= 0.0 {
        return 0.0;
    }
    bytes as f64 / ns_op * 1e9 / 1e6
}

fn bench_doc<T: DeserializeOwned + Serialize>(name: &str, bytes: &[u8], test: bool, ck: fn(&T) -> String) -> String {
    let parsed: T = serde_json::from_slice(bytes).unwrap_or_else(|e| die(&format!("{}: invalid document: {}", name, e)));
    let checksum = ck(&parsed);

    let (pn, pns) = repeat(test, || {
        let v: T = serde_json::from_slice(black_box(bytes)).expect("parse");
        black_box(&v);
    });

    let mut buf: Vec<u8> = Vec::with_capacity(bytes.len() * 2);
    let (sn, sns) = repeat(test, || {
        buf.clear();
        serde_json::to_writer(&mut buf, black_box(&parsed)).expect("serialize");
        black_box(&buf);
    });
    // Sanity check (untimed): the serialized text parses back to the same checksum.
    let back: T = serde_json::from_slice(&buf).expect("re-parse");
    if ck(&back) != checksum {
        die(&format!("{}: round-trip checksum mismatch", name));
    }

    let p_op = pns as f64 / pn as f64;
    let s_op = sns as f64 / sn as f64;
    format!(
        "\"{}\":{{\"bytes\":{},\"parse_ns_op\":{:.1},\"ser_ns_op\":{:.1},\"parse_mb_s\":{:.3},\"ser_mb_s\":{:.3},\"parse_iters\":{},\"ser_iters\":{},\"checksum\":\"{}\"}}",
        name,
        bytes.len(),
        p_op,
        s_op,
        mb_s(bytes.len(), p_op),
        mb_s(bytes.len(), s_op),
        pn,
        sn,
        checksum
    )
}

fn default_corpus() -> PathBuf {
    // <ROOT>/src/rust/bin/jsonbench -> <ROOT>/expected/json
    if let Ok(exe) = std::env::current_exe() {
        if let Ok(exe) = exe.canonicalize() {
            for anc in exe.ancestors() {
                let p = anc.join("expected").join("json");
                if p.join("checksums.json").exists() {
                    return p;
                }
            }
        }
    }
    PathBuf::from("expected/json")
}

fn main() {
    let args = Args::parse(&["--corpus"], &["--test"]);
    let test = args.flag("--test");
    let dir = args.str("--corpus").map(PathBuf::from).unwrap_or_else(default_corpus);
    let load = |f: &str| std::fs::read(dir.join(f)).unwrap_or_else(|e| die(&format!("read {}: {}", dir.join(f).display(), e)));
    let small = load("small.json");
    let medium = load("medium.json");
    let large = load("large.json");
    let nested = load("nested.json");
    let stream = load("stream.ndjson");

    let c0 = ALLOC_COUNT.load(Ordering::Relaxed);
    let b0 = ALLOC_BYTES.load(Ordering::Relaxed);

    let docs = [
        bench_doc::<Tick>("small", &small, test, ck_small),
        bench_doc::<BookSnapshot>("medium", &medium, test, ck_medium),
        bench_doc::<BarSeries>("large", &large, test, ck_large),
        bench_doc::<Portfolio>("nested", &nested, test, ck_nested),
    ];

    // stream: one timed pass; parse + validate + aggregate each line in order.
    let t0 = Instant::now();
    let (mut lines, mut count, mut rejected, mut sum_qty, mut num) = (0u64, 0u64, 0u64, 0i64, 0.0f64);
    for line in stream.split(|&b| b == b'\n') {
        if line.is_empty() {
            continue;
        }
        lines += 1;
        match serde_json::from_slice::<Tick>(line) {
            Ok(t) => {
                count += 1;
                sum_qty += t.qty;
                num = num + t.px * t.qty as f64;
            }
            Err(_) => rejected += 1,
        }
    }
    let vwap = num / sum_qty as f64;
    let st_ns = t0.elapsed().as_nanos();

    let alloc_count = ALLOC_COUNT.load(Ordering::Relaxed) - c0;
    let alloc_bytes = ALLOC_BYTES.load(Ordering::Relaxed) - b0;
    let msgs_per_s = if st_ns > 0 { lines as f64 / (st_ns as f64 / 1e9) } else { 0.0 };

    println!(
        "{{\"lang\":\"rust\",\"docs\":{{{}}},\"stream\":{{\"lines\":{},\"ns_total\":{},\"msgs_per_s\":{:.1},\"count\":{},\"rejected\":{},\"sum_qty\":{},\"vwap\":\"{:.6}\"}},\"alloc_count\":{},\"alloc_bytes\":{},\"gc_count\":null,\"gc_pause_ns\":null}}",
        docs.join(","),
        lines,
        st_ns,
        msgs_per_s,
        count,
        rejected,
        sum_qty,
        vwap,
        alloc_count,
        alloc_bytes
    );
}
