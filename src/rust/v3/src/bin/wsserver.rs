//! V3 WebSocket broadcast server (SPEC §5.2): axum 0.8 ws (tokio-tungstenite underneath).
//! usage: wsserver [--port 8203] [--threads T] [--interval-ms 10]
//!
//! Fan-out: one publisher task; every client owns a bounded tokio mpsc (1024 messages).
//! The publisher `try_send`s an Arc-backed `Utf8Bytes` (a refcount bump, no copy) to each
//! client and counts a drop when that client's queue is full. It never awaits a client.

use std::collections::HashMap;
use std::io::Write;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use axum::extract::ws::{Message, Utf8Bytes, WebSocket, WebSocketUpgrade};
use axum::extract::State;
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::serve::ListenerExt;
use axum::Router;
use futures_util::{SinkExt, StreamExt};
use serde::Serialize;
use tokio::sync::mpsc;
use tokio::sync::mpsc::error::TrySendError;

use tlb_v3::{ncpu, Args};

const QUEUE: usize = 1024;
const B: usize = 10_000;

struct Hub {
    clients: Mutex<HashMap<u64, mpsc::Sender<Utf8Bytes>>>,
    next_id: AtomicU64,
    published: AtomicU64,
    sent: AtomicU64,
    dropped: AtomicU64,
}

#[derive(Serialize)]
struct Tick {
    seq: u64,
    ts: u64,
    sym: &'static str,
    px: f64,
    qty: u64,
}

#[derive(Serialize)]
struct Stats {
    clients: usize,
    published: u64,
    sent: u64,
    dropped: u64,
}

async fn stats(State(hub): State<Arc<Hub>>) -> Response {
    let s = Stats {
        clients: hub.clients.lock().unwrap().len(),
        published: hub.published.load(Ordering::Relaxed),
        sent: hub.sent.load(Ordering::Relaxed),
        dropped: hub.dropped.load(Ordering::Relaxed),
    };
    (StatusCode::OK, [(header::CONTENT_TYPE, "application/json")], serde_json::to_vec(&s).unwrap()).into_response()
}

async fn not_found() -> Response {
    (StatusCode::NOT_FOUND, [(header::CONTENT_TYPE, "application/json")], r#"{"error":"not found"}"#).into_response()
}

async fn ws_upgrade(ws: WebSocketUpgrade, State(hub): State<Arc<Hub>>) -> Response {
    ws.on_upgrade(move |socket| client(socket, hub))
}

async fn client(socket: WebSocket, hub: Arc<Hub>) {
    let (tx, mut rx) = mpsc::channel::<Utf8Bytes>(QUEUE);
    let id = hub.next_id.fetch_add(1, Ordering::Relaxed);
    hub.clients.lock().unwrap().insert(id, tx);
    let (mut sink, mut stream) = socket.split();

    // Writer: drain the queue in batches, feed frames, flush once per batch.
    let whub = hub.clone();
    let mut writer = tokio::spawn(async move {
        let mut batch: Vec<Utf8Bytes> = Vec::with_capacity(64);
        while rx.recv_many(&mut batch, 64).await > 0 {
            let n = batch.len() as u64;
            for m in batch.drain(..) {
                if sink.feed(Message::Text(m)).await.is_err() {
                    return;
                }
            }
            if sink.flush().await.is_err() {
                return;
            }
            whub.sent.fetch_add(n, Ordering::Relaxed);
        }
    });

    // Reader: incoming messages are ignored; we only watch for close/error.
    loop {
        tokio::select! {
            msg = stream.next() => match msg {
                None | Some(Err(_)) | Some(Ok(Message::Close(_))) => break,
                Some(Ok(_)) => {}
            },
            _ = &mut writer => break,
        }
    }
    hub.clients.lock().unwrap().remove(&id);
    writer.abort();
}

async fn publisher(hub: Arc<Hub>, interval_ms: u64) {
    let close = tlb::gen_dataset("default", B).unwrap().close;
    let mut iv = tokio::time::interval(Duration::from_millis(interval_ms));
    iv.tick().await; // first tick completes immediately
    let mut seq: u64 = 0;
    loop {
        iv.tick().await;
        seq += 1;
        let ts = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_micros() as u64;
        let tick = Tick { seq, ts, sym: "AAPL", px: close[(seq % B as u64) as usize], qty: 100 + seq % 900 };
        let msg: Utf8Bytes = serde_json::to_string(&tick).unwrap().into();
        hub.published.fetch_add(1, Ordering::Relaxed);
        let mut dropped = 0u64;
        {
            let clients = hub.clients.lock().unwrap();
            for tx in clients.values() {
                match tx.try_send(msg.clone()) {
                    Ok(()) => {}
                    Err(TrySendError::Full(_)) => dropped += 1,
                    Err(TrySendError::Closed(_)) => {} // client task is tearing down
                }
            }
        }
        if dropped > 0 {
            hub.dropped.fetch_add(dropped, Ordering::Relaxed);
        }
    }
}

fn main() {
    let args = Args::parse(&["--port", "--threads", "--interval-ms"], &[]);
    let port: u16 = args.get("--port", 8203);
    let threads: usize = args.get("--threads", ncpu()).max(1);
    let interval_ms: u64 = args.get("--interval-ms", 10u64).max(1);

    let hub = Arc::new(Hub {
        clients: Mutex::new(HashMap::new()),
        next_id: AtomicU64::new(0),
        published: AtomicU64::new(0),
        sent: AtomicU64::new(0),
        dropped: AtomicU64::new(0),
    });

    let router = Router::new()
        .route("/ws", get(ws_upgrade))
        .route("/stats", get(stats))
        .fallback(not_found)
        .with_state(hub.clone());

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
        tokio::spawn(publisher(hub, interval_ms));
        println!("READY {}", port);
        let _ = std::io::stdout().flush();
        axum::serve(listener, router).await.expect("server");
    });
}
