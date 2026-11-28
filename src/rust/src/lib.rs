//! Shared code for the Rust entry: RNG (SPEC §0.1), float formatting (§0.2),
//! FNV-1a, the backtest kernel and datasets (§2), and a counting allocator.

use std::alloc::{GlobalAlloc, Layout, System};
use std::sync::atomic::{AtomicU64, Ordering};

// ---------------------------------------------------------------------------
// §0.1 xorshift32

#[derive(Clone)]
pub struct XorShift32 {
    state: u32,
}

impl XorShift32 {
    #[inline]
    pub fn new(seed: u32) -> Self {
        XorShift32 { state: seed }
    }

    #[inline(always)]
    pub fn next(&mut self) -> u32 {
        let mut x = self.state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        self.state = x;
        x
    }

    #[inline(always)]
    pub fn f64(&mut self) -> f64 {
        (self.next() >> 8) as f64 / 16777216.0
    }
}

// ---------------------------------------------------------------------------
// §0.2 output helpers

/// Lowercase 16-digit hex of the IEEE-754 bit pattern.
#[inline]
pub fn bits(d: f64) -> String {
    format!("{:016x}", d.to_bits())
}

/// FNV-1a 32-bit.
#[inline]
pub fn fnv1a32(data: &[u8]) -> u32 {
    let mut h: u32 = 2166136261;
    for &b in data {
        h ^= b as u32;
        h = h.wrapping_mul(16777619);
    }
    h
}

// ---------------------------------------------------------------------------
// Counting allocator (wraps System). Registered as #[global_allocator] by v1bench.

pub static ALLOC_COUNT: AtomicU64 = AtomicU64::new(0);
pub static ALLOC_BYTES: AtomicU64 = AtomicU64::new(0);

pub struct CountingAlloc;

unsafe impl GlobalAlloc for CountingAlloc {
    #[inline]
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        ALLOC_COUNT.fetch_add(1, Ordering::Relaxed);
        ALLOC_BYTES.fetch_add(layout.size() as u64, Ordering::Relaxed);
        System.alloc(layout)
    }
    #[inline]
    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        ALLOC_COUNT.fetch_add(1, Ordering::Relaxed);
        ALLOC_BYTES.fetch_add(layout.size() as u64, Ordering::Relaxed);
        System.alloc_zeroed(layout)
    }
    #[inline]
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        System.dealloc(ptr, layout)
    }
    #[inline]
    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        // A realloc counts as one allocation event of `new_size` bytes.
        ALLOC_COUNT.fetch_add(1, Ordering::Relaxed);
        ALLOC_BYTES.fetch_add(new_size as u64, Ordering::Relaxed);
        System.realloc(ptr, layout, new_size)
    }
}

// ---------------------------------------------------------------------------
// §2 backtest kernel

pub const FAST: [u32; 6] = [5, 8, 12, 16, 20, 26];
pub const SLOW: [u32; 8] = [30, 50, 80, 120, 160, 200, 250, 300];
pub const TH: [f64; 4] = [0.0, 0.0005, 0.001, 0.002];
pub const FEE: f64 = 0.0005;
pub const SLIP: f64 = 0.0002;
pub const CASH0: f64 = 100000.0;

pub struct Dataset {
    pub open: Vec<f64>,
    pub high: Vec<f64>,
    pub low: Vec<f64>,
    pub close: Vec<f64>,
    pub volume: Vec<u32>,
}

impl Dataset {
    fn with_len(b: usize) -> Self {
        Dataset {
            open: vec![0.0; b],
            high: vec![0.0; b],
            low: vec![0.0; b],
            close: vec![0.0; b],
            volume: vec![0; b],
        }
    }
}

fn gen_default(b: usize, extreme: bool) -> Dataset {
    let mut r = XorShift32::new(12345);
    let mut d = Dataset::with_len(b);
    let mut price = 100.0f64;
    for i in 0..b {
        let u1 = r.f64();
        let u2 = r.f64();
        let u3 = r.f64();
        let vint = r.next();
        let vol = if extreme {
            0.04
        } else if (i / 5000) % 2 == 0 {
            0.01
        } else {
            0.02
        };
        let mut ret = (u1 - 0.5) * vol;
        if extreme && i % 1000 == 999 {
            ret = ret * 12.5;
        }
        let o = price;
        let c = o * (1.0 + ret);
        let h = o.max(c) * (1.0 + u2 * 0.005);
        let l = o.min(c) * (1.0 - u3 * 0.005);
        d.open[i] = o;
        d.high[i] = h;
        d.low[i] = l;
        d.close[i] = c;
        d.volume[i] = (vint % 1000000) + 1000;
        price = c;
    }
    d
}

/// Default bar count for a dataset when `--bars` is not given.
pub fn default_bars(name: &str) -> usize {
    match name {
        "default" => 150_000,
        "long" => 2_000_000,
        _ => 5000,
    }
}

pub fn gen_dataset(name: &str, b: usize) -> Option<Dataset> {
    Some(match name {
        "default" | "long" => gen_default(b, false),
        "extreme" => gen_default(b, true),
        "zero_volume" => {
            let mut d = gen_default(b, false);
            d.volume.iter_mut().for_each(|v| *v = 0);
            d
        }
        "missing" => {
            let mut d = gen_default(b, false);
            for i in 0..b {
                if i % 97 == 50 {
                    d.close[i] = f64::NAN;
                }
            }
            d
        }
        "flat" => Dataset {
            open: vec![100.0; b],
            high: vec![100.0; b],
            low: vec![100.0; b],
            close: vec![100.0; b],
            volume: vec![1000; b],
        },
        "losing" => {
            const LV: [f64; 3] = [100.0, 101.0, 99.0];
            let mut d = Dataset::with_len(b);
            let mut prev = 100.0f64;
            for i in 0..b {
                let c = LV[(i / 400) % 3];
                let o = prev;
                d.open[i] = o;
                d.close[i] = c;
                d.high[i] = o.max(c) + 0.01;
                d.low[i] = o.min(c) - 0.01;
                d.volume[i] = 1000;
                prev = c;
            }
            d
        }
        "uptrend" | "downtrend" => {
            let up = name == "uptrend";
            let mut d = Dataset::with_len(b);
            let mut prev = if up { 100.0 } else { 200.0 };
            for i in 0..b {
                let c = if up { 100.0 + 0.01 * i as f64 } else { 200.0 - 0.01 * i as f64 };
                let o = prev;
                let (h, l) = if up { (c + 0.05, o - 0.05) } else { (o + 0.05, c - 0.05) };
                d.open[i] = o;
                d.high[i] = h;
                d.low[i] = l;
                d.close[i] = c;
                d.volume[i] = 1000;
                prev = c;
            }
            d
        }
        _ => return None,
    })
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct StratResult {
    pub s: usize,
    pub trades: u64,
    pub wins: u64,
    pub losses: u64,
    pub final_equity: f64,
    pub max_dd: f64,
}

#[inline]
pub fn params(s: usize) -> (u32, u32, f64) {
    (FAST[s % 6], SLOW[(s / 6) % 8], TH[(s / 48) % 4])
}

/// §2.4, rules exact. Operates on borrowed read-only slices.
#[inline]
pub fn run_strategy(s: usize, high: &[f64], low: &[f64], close: &[f64], volume: &[u32]) -> StratResult {
    let (fast, slow, th) = params(s);
    let mut r = run_kernel(fast, slow, th, high, low, close, volume);
    r.s = s;
    r
}

/// §2.4 kernel with explicit parameters (used by V3 `POST /backtest`). `s` is set to 0.
#[inline]
pub fn run_kernel(fast: u32, slow: u32, th: f64, high: &[f64], low: &[f64], close: &[f64], volume: &[u32]) -> StratResult {
    let s = 0usize;
    let af = 2.0 / (fast as f64 + 1.0);
    let as_ = 2.0 / (slow as f64 + 1.0);
    let n = close.len();
    // Re-slice to a common length so the optimizer can drop bounds checks.
    let high = &high[..n];
    let low = &low[..n];
    let volume = &volume[..n];
    let slow = slow as usize;

    let mut ema_f = close[0];
    let mut ema_s = close[0];
    let mut rng_ema = high[0] - low[0];
    let mut cash = CASH0;
    let mut qty: i64 = 0;
    let mut entry_cost = 0.0f64;
    let mut last = close[0];
    let mut peak = CASH0;
    let mut max_dd = 0.0f64;
    let mut trades = 0u64;
    let mut wins = 0u64;
    let mut losses = 0u64;

    for i in 1..n {
        let c = close[i];
        if c.is_nan() {
            continue;
        }
        ema_f = ema_f + af * (c - ema_f);
        ema_s = ema_s + as_ * (c - ema_s);
        rng_ema = rng_ema + as_ * ((high[i] - low[i]) - rng_ema);
        last = c;
        if i >= slow {
            let diff = (ema_f - ema_s) / ema_s;
            if qty == 0 {
                if diff > th && volume[i] > 0 && (rng_ema / c) < 0.02 {
                    let fill = c * (1.0 + SLIP);
                    let q = ((cash * 0.95) / (fill * (1.0 + FEE))).floor() as i64;
                    if q > 0 {
                        let cost = q as f64 * fill;
                        let fee = cost * FEE;
                        cash = cash - cost - fee;
                        qty = q;
                        entry_cost = cost + fee;
                        trades += 1;
                    }
                }
            } else if diff < -th {
                let fill = c * (1.0 - SLIP);
                let proceeds = qty as f64 * fill;
                let fee = proceeds * FEE;
                cash = cash + proceeds - fee;
                let pnl = (proceeds - fee) - entry_cost;
                if pnl > 0.0 {
                    wins += 1;
                } else {
                    losses += 1;
                }
                qty = 0;
                trades += 1;
            }
        }
        let equity = cash + qty as f64 * c;
        if equity > peak {
            peak = equity;
        }
        let dd = (peak - equity) / peak;
        if dd > max_dd {
            max_dd = dd;
        }
    }
    if qty > 0 {
        let fill = last * (1.0 - SLIP);
        let proceeds = qty as f64 * fill;
        let fee = proceeds * FEE;
        cash = cash + proceeds - fee;
        let pnl = (proceeds - fee) - entry_cost;
        if pnl > 0.0 {
            wins += 1;
        } else {
            losses += 1;
        }
        trades += 1;
    }
    StratResult { s, trades, wins, losses, final_equity: cash, max_dd }
}

pub struct Aggregate {
    pub total_trades: u64,
    pub sum_equity: f64,
    pub strategies_hash: u32,
}

/// §2.5. `results` must be in strategy index order.
pub fn aggregate(results: &[StratResult]) -> Aggregate {
    use std::fmt::Write;
    let mut total_trades = 0u64;
    let mut sum_equity = 0.0f64;
    let mut buf = String::with_capacity(results.len() * 48);
    for r in results {
        total_trades += r.trades;
        sum_equity = sum_equity + r.final_equity;
        let _ = write!(
            buf,
            "{}:{}:{}:{}:{:.6}:{:.9};",
            r.s, r.trades, r.wins, r.losses, r.final_equity, r.max_dd
        );
    }
    Aggregate { total_trades, sum_equity, strategies_hash: fnv1a32(buf.as_bytes()) }
}
