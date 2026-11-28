//! V3 HTTP API (SPEC §5.1): axum 0.8 + tokio multi-thread runtime + serde_json.
//! usage: httpserver [--port 8103] [--threads T]
//! V4 (SPEC §6.3): POST /jobs computes in-process with the V2 mechanism (scoped std::threads).

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::atomic::AtomicUsize;
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Instant;

use axum::body::Bytes;
use axum::extract::rejection::QueryRejection;
use axum::extract::{Query, State};
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use axum::serve::ListenerExt;
use axum::Router;
use serde::{Deserialize, Serialize};
use std::io::Write;

use tlb::{Dataset, FEE, SLIP};
use tlb_v3::{ncpu, Args};

const B: usize = 10_000;

#[allow(dead_code)]
struct StoredStrategy {
    name: String,
    fast: i64,
    slow: i64,
    threshold: f64,
}

struct App {
    data: Dataset,
    strategies: Mutex<HashMap<u64, StoredStrategy>>,
    next_strategy: AtomicU64,
    positions: Mutex<HashMap<String, i64>>,
    next_order: AtomicU64,
    threads: usize,
    // shortcut: unbounded (dataset, bars) cache, like the Python/TS servers; bound it if untrusted clients can vary bars.
    job_data: Mutex<HashMap<(String, usize), Arc<OnceLock<Arc<Dataset>>>>>,
}

type Shared = Arc<App>;

// ---------------------------------------------------------------------------
// responses

fn json_bytes(status: StatusCode, body: Vec<u8>) -> Response {
    (status, [(header::CONTENT_TYPE, "application/json")], body).into_response()
}

fn json_ok<T: Serialize>(status: StatusCode, v: &T) -> Response {
    json_bytes(status, serde_json::to_vec(v).expect("serialize"))
}

#[derive(Serialize)]
struct ErrorBody<'a> {
    error: &'a str,
}

fn bad(msg: &str) -> Response {
    json_ok(StatusCode::BAD_REQUEST, &ErrorBody { error: msg })
}

/// Typed, type-checked decoding. Rejects anything that is not a JSON object
/// (serde's derived struct visitor would otherwise also accept a JSON array).
fn decode<'a, T: Deserialize<'a>>(body: &'a [u8]) -> Result<T, Response> {
    match body.iter().find(|b| !b.is_ascii_whitespace()) {
        Some(b'{') => {}
        _ => return Err(bad("body must be a JSON object")),
    }
    serde_json::from_slice(body).map_err(|e| bad(&e.to_string()))
}

fn validate_params(fast: i64, slow: i64, threshold: f64) -> Result<(), Response> {
    if !(2..=500).contains(&fast) {
        return Err(bad("fast must be an integer in 2..500"));
    }
    if !(slow > fast && slow <= 1000) {
        return Err(bad("slow must be an integer with fast < slow <= 1000"));
    }
    if !(0.0..=0.1).contains(&threshold) {
        return Err(bad("threshold must be a number in 0..0.1"));
    }
    Ok(())
}

// ---------------------------------------------------------------------------
// handlers

async fn health() -> Response {
    json_bytes(StatusCode::OK, br#"{"status":"ok"}"#.to_vec())
}

async fn not_found() -> Response {
    json_bytes(StatusCode::NOT_FOUND, br#"{"error":"not found"}"#.to_vec())
}

#[derive(Serialize)]
struct BarOut {
    i: usize,
    o: f64,
    h: f64,
    l: f64,
    c: f64,
    v: u32,
}

#[derive(Serialize)]
struct MarketData<'a> {
    symbol: &'a str,
    count: usize,
    bars: Vec<BarOut>,
}

async fn marketdata(State(app): State<Shared>, q: Result<Query<Vec<(String, String)>>, QueryRejection>) -> Response {
    let Ok(Query(q)) = q else { return bad("malformed query string") };
    let symbol = q.iter().find(|(k, _)| k == "symbol").map(|(_, v)| v.as_str());
    let n = q.iter().find(|(k, _)| k == "n").map(|(_, v)| v.as_str());
    let Some(symbol) = symbol.filter(|s| !s.is_empty()) else { return bad("missing symbol") };
    let n: usize = match n.and_then(|n| n.parse::<i64>().ok()) {
        Some(n) if (1..=B as i64).contains(&n) => n as usize,
        _ => return bad("n must be an integer in 1..10000"),
    };
    let d = &app.data;
    let bars = (0..n)
        .map(|i| BarOut { i, o: d.open[i], h: d.high[i], l: d.low[i], c: d.close[i], v: d.volume[i] })
        .collect();
    json_ok(StatusCode::OK, &MarketData { symbol, count: n, bars })
}

#[derive(Deserialize)]
struct StrategyReq {
    name: String,
    fast: i64,
    slow: i64,
    threshold: f64,
}

#[derive(Serialize)]
struct StrategyResp<'a> {
    id: u64,
    name: &'a str,
    status: &'static str,
}

async fn strategies(State(app): State<Shared>, body: Bytes) -> Response {
    let r: StrategyReq = match decode(&body) {
        Ok(r) => r,
        Err(e) => return e,
    };
    let nlen = r.name.chars().count();
    if !(1..=64).contains(&nlen) {
        return bad("name must be a string of 1..64 characters");
    }
    if let Err(e) = validate_params(r.fast, r.slow, r.threshold) {
        return e;
    }
    let id = app.next_strategy.fetch_add(1, Ordering::Relaxed) + 1;
    let resp = json_ok(StatusCode::CREATED, &StrategyResp { id, name: &r.name, status: "accepted" });
    app.strategies.lock().unwrap().insert(
        id,
        StoredStrategy { name: r.name, fast: r.fast, slow: r.slow, threshold: r.threshold },
    );
    resp
}

#[derive(Deserialize)]
struct BacktestReq {
    fast: i64,
    slow: i64,
    threshold: f64,
    bars: i64,
}

#[derive(Serialize)]
struct BacktestResp {
    trades: u64,
    wins: u64,
    losses: u64,
    final_equity: f64,
    max_dd: f64,
}

/// The §2.4 kernel runs inline on the tokio worker thread (no spawn_blocking):
/// at most 10,000 bars is ~10-40 µs of CPU, comparable to the cost of a
/// spawn_blocking hop itself, and well under the ~100 µs guideline for
/// blocking inside async tasks.
async fn backtest(State(app): State<Shared>, body: Bytes) -> Response {
    let r: BacktestReq = match decode(&body) {
        Ok(r) => r,
        Err(e) => return e,
    };
    if let Err(e) = validate_params(r.fast, r.slow, r.threshold) {
        return e;
    }
    if !(100..=B as i64).contains(&r.bars) {
        return bad("bars must be an integer in 100..10000");
    }
    let n = r.bars as usize;
    let d = &app.data;
    let res = tlb::run_kernel(
        r.fast as u32,
        r.slow as u32,
        r.threshold,
        &d.high[..n],
        &d.low[..n],
        &d.close[..n],
        &d.volume[..n],
    );
    json_ok(
        StatusCode::OK,
        &BacktestResp {
            trades: res.trades,
            wins: res.wins,
            losses: res.losses,
            final_equity: res.final_equity,
            max_dd: res.max_dd,
        },
    )
}

#[derive(Deserialize, PartialEq, Clone, Copy)]
#[serde(rename_all = "lowercase")]
enum Side {
    Buy,
    Sell,
}

#[derive(Deserialize, PartialEq, Clone, Copy)]
#[serde(rename_all = "lowercase")]
enum OrderType {
    Market,
    Limit,
}

#[derive(Deserialize)]
struct OrderReq {
    symbol: String,
    side: Side,
    qty: i64,
    #[serde(rename = "type")]
    otype: OrderType,
    #[serde(default)]
    limit_price: Option<f64>,
}

#[derive(Serialize)]
struct OrderResp {
    order_id: u64,
    status: &'static str,
    fill_price: Option<f64>,
    fee: Option<f64>,
    position: i64,
}

async fn orders(State(app): State<Shared>, body: Bytes) -> Response {
    let r: OrderReq = match decode(&body) {
        Ok(r) => r,
        Err(e) => return e,
    };
    if r.symbol.is_empty() {
        return bad("symbol must be a non-empty string");
    }
    if !(1..=1_000_000).contains(&r.qty) {
        return bad("qty must be an integer in 1..1000000");
    }
    if r.otype == OrderType::Limit && r.limit_price.is_none() {
        return bad("limit_price is required for limit orders");
    }
    // A limit_price on a market order is ignored (SPEC §5.1).
    let mark = app.data.close[B - 1];
    let fill = if r.side == Side::Buy { mark * (1.0 + SLIP) } else { mark * (1.0 - SLIP) };
    let resting = match (r.otype, r.limit_price) {
        (OrderType::Limit, Some(lp)) => (r.side == Side::Buy && lp < fill) || (r.side == Side::Sell && lp > fill),
        _ => false,
    };
    let order_id = app.next_order.fetch_add(1, Ordering::Relaxed) + 1;
    let resp = if resting {
        let position = app.positions.lock().unwrap().get(&r.symbol).copied().unwrap_or(0);
        OrderResp { order_id, status: "resting", fill_price: None, fee: None, position }
    } else {
        let fee = r.qty as f64 * fill * FEE;
        let delta = if r.side == Side::Buy { r.qty } else { -r.qty };
        let position = {
            let mut pos = app.positions.lock().unwrap();
            let p = pos.entry(r.symbol).or_insert(0);
            *p += delta;
            *p
        };
        OrderResp { order_id, status: "filled", fill_price: Some(fill), fee: Some(fee), position }
    };
    json_ok(StatusCode::OK, &resp)
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// POST /jobs (SPEC §6.3)

const JOB_DATASETS: [&str; 9] = ["default", "flat", "uptrend", "downtrend", "zero_volume", "missing", "extreme", "losing", "long"];

fn default_dataset() -> String {
    "default".into()
}

#[derive(Deserialize)]
struct JobsReq {
    strategies: i64,
    bars: i64,
    chunk: i64,
    #[serde(default = "default_dataset")]
    dataset: String,
    #[serde(default)]
    ship_data: bool,
}

#[derive(Serialize)]
struct JobsResp {
    total_trades: u64,
    sum_equity: String,
    sum_equity_bits: String,
    strategies_hash: u32,
    tasks: usize,
    elapsed_ns: u64,
    worker_compute_ns_sum: u64,
    retries: u32,
}

/// Generated once per (dataset, bars); concurrent first users wait on the same cell.
fn job_dataset(app: &App, name: &str, bars: usize) -> Arc<Dataset> {
    let cell = app.job_data.lock().unwrap().entry((name.to_string(), bars)).or_default().clone();
    cell.get_or_init(|| Arc::new(tlb::gen_dataset(name, bars).expect("dataset name validated"))).clone()
}

/// Tasks of `chunk` strategies are handed out by a shared atomic counter to min(threads, tasks)
/// scoped threads (as V2). ship_data: each task first copies the arrays (data by value in-process).
fn run_jobs(d: &Dataset, s_total: usize, chunk: usize, ship: bool, threads: usize) -> (Vec<tlb::StratResult>, usize, u64) {
    let ntasks = s_total.div_ceil(chunk);
    let next = AtomicUsize::new(0);
    let work = || {
        let mut out: Vec<(Vec<tlb::StratResult>, u64)> = Vec::new();
        loop {
            let t = next.fetch_add(1, Ordering::Relaxed);
            if t >= ntasks {
                return out;
            }
            let (a, b) = (t * chunk, ((t + 1) * chunk).min(s_total));
            let owned;
            let (h, l, c, v): (&[f64], &[f64], &[f64], &[u32]) = if ship {
                owned = (d.high.clone(), d.low.clone(), d.close.clone(), d.volume.clone());
                (&owned.0, &owned.1, &owned.2, &owned.3)
            } else {
                (&d.high, &d.low, &d.close, &d.volume)
            };
            let t0 = Instant::now();
            let r: Vec<_> = (a..b).map(|s| tlb::run_strategy(s, h, l, c, v)).collect();
            out.push((r, t0.elapsed().as_nanos() as u64));
        }
    };
    let w = threads.min(ntasks);
    let parts: Vec<_> = if w <= 1 {
        work()
    } else {
        std::thread::scope(|sc| {
            let hs: Vec<_> = (0..w).map(|_| sc.spawn(work)).collect();
            hs.into_iter().flat_map(|h| h.join().unwrap()).collect()
        })
    };
    let compute: u64 = parts.iter().map(|p| p.1).sum();
    let mut res: Vec<tlb::StratResult> = parts.into_iter().flat_map(|p| p.0).collect();
    res.sort_unstable_by_key(|r| r.s);
    (res, ntasks, compute)
}

async fn jobs(State(app): State<Shared>, body: Bytes) -> Response {
    let t0 = Instant::now();
    let r: JobsReq = match decode(&body) {
        Ok(r) => r,
        Err(e) => return e,
    };
    if !(1..=1_000_000).contains(&r.strategies) {
        return bad("strategies must be an int in 1..1000000");
    }
    if !(1..=5_000_000).contains(&r.bars) {
        return bad("bars must be an int in 1..5000000");
    }
    if r.chunk < 1 {
        return bad("chunk must be an int >= 1");
    }
    if !JOB_DATASETS.contains(&r.dataset.as_str()) {
        return bad("unknown dataset");
    }
    // CPU-heavy (up to seconds): off the async workers.
    let res = tokio::task::spawn_blocking(move || {
        let d = job_dataset(&app, &r.dataset, r.bars as usize);
        run_jobs(&d, r.strategies as usize, r.chunk as usize, r.ship_data, app.threads)
    })
    .await;
    let Ok((res, tasks, compute)) = res else {
        return json_ok(StatusCode::INTERNAL_SERVER_ERROR, &ErrorBody { error: "job failed" });
    };
    let agg = tlb::aggregate(&res);
    json_ok(
        StatusCode::OK,
        &JobsResp {
            total_trades: agg.total_trades,
            sum_equity: format!("{:.6}", agg.sum_equity),
            sum_equity_bits: tlb::bits(agg.sum_equity),
            strategies_hash: agg.strategies_hash,
            tasks,
            elapsed_ns: t0.elapsed().as_nanos() as u64,
            worker_compute_ns_sum: compute,
            retries: 0,
        },
    )
}

fn main() {
    let args = Args::parse(&["--port", "--threads"], &[]);
    let port: u16 = args.get("--port", 8103);
    let threads: usize = args.get("--threads", ncpu()).max(1);

    let app = Arc::new(App {
        data: tlb::gen_dataset("default", B).unwrap(),
        strategies: Mutex::new(HashMap::new()),
        next_strategy: AtomicU64::new(0),
        positions: Mutex::new(HashMap::new()),
        next_order: AtomicU64::new(0),
        threads,
        job_data: Mutex::new(HashMap::new()),
    });

    let router = Router::new()
        .route("/health", get(health))
        .route("/marketdata", get(marketdata))
        .route("/strategies", post(strategies))
        .route("/backtest", post(backtest))
        .route("/orders", post(orders))
        .route("/jobs", post(jobs))
        .fallback(not_found)
        .method_not_allowed_fallback(not_found)
        .with_state(app);

    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(threads)
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async move {
        let listener = tokio::net::TcpListener::bind(("127.0.0.1", port))
            .await
            .unwrap_or_else(|e| tlb_v3::die(&format!("bind 127.0.0.1:{}: {}", port, e)))
            .tap_io(|tcp| {
                let _ = tcp.set_nodelay(true);
            });
        println!("READY {}", port);
        let _ = std::io::stdout().flush();
        axum::serve(listener, router).await.expect("server");
    });
}
