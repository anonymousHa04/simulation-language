//! V4 compute worker (SPEC §6.1).
//! usage: simworker --transport grpc|http-json|nats|uds
//!                  (--listen 127.0.0.1:P | --socket PATH [--shm PATH] | --nats URL)
//!                  [--threads T] [--io-threads N]
//!
//! Concurrency: a tokio multi-thread runtime does the I/O (`--io-threads`, default = all cores).
//! Every Run job takes a permit from `Semaphore(T)` and then runs on tokio's blocking pool
//! (`spawn_blocking`): decode + materialize + kernel, strategies sequentially in that one thread.
//! So at most T jobs execute at once, and queued jobs wait for a permit without holding a thread.
//! Echo is not a job: it bypasses the semaphore and is answered on the I/O threads.

use std::io::Write;
use std::sync::Arc;
use std::time::{Duration, Instant};

use axum::body::Bytes as AxBytes;
use axum::extract::{DefaultBodyLimit, State};
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::post;
use axum::Router;
use bytes::Bytes;
use futures_util::StreamExt;
use prost::Message;
use tokio::sync::Semaphore;

use tlb_v4::pb::sim_worker_server::{SimWorker, SimWorkerServer};
use tlb_v4::pb::{EchoMsg, JobRequest, JobResponse};
use tlb_v4::{Engine, JobRequestJson, JobResponseJson, Shm, UDS_ECHO, UDS_ERROR, UDS_RUN};

struct Worker {
    engine: Arc<Engine>,
    sem: Arc<Semaphore>,
    threads: usize,
}

impl Worker {
    /// Gate by the semaphore, then decode + execute on the blocking pool.
    async fn run<F>(self: &Arc<Self>, decode: F) -> Result<JobResponse, String>
    where
        F: FnOnce() -> Result<JobRequest, String> + Send + 'static,
    {
        let _permit = self.sem.clone().acquire_owned().await.map_err(|e| e.to_string())?;
        let engine = self.engine.clone();
        tokio::task::spawn_blocking(move || {
            let t0 = Instant::now();
            let req = decode()?;
            engine.execute(req, t0)
        })
        .await
        .map_err(|e| format!("job task failed: {}", e))?
    }

    /// Waits (bounded) for in-flight jobs after shutdown was requested.
    async fn drain(&self) {
        let _ = tokio::time::timeout(Duration::from_secs(30), self.sem.acquire_many(self.threads as u32)).await;
    }
}

fn ready(what: &str) {
    println!("READY {}", what);
    let _ = std::io::stdout().flush();
}

async fn shutdown_signal() {
    use tokio::signal::unix::{signal, SignalKind};
    let mut term = signal(SignalKind::terminate()).expect("SIGTERM handler");
    tokio::select! {
        _ = term.recv() => {},
        _ = tokio::signal::ctrl_c() => {},
    }
}

// ---------------------------------------------------------------------------
// gRPC (tonic). tonic decodes the protobuf before the handler runs, so decode_ns here covers
// dataset materialization only.

struct GrpcSvc(Arc<Worker>);

#[tonic::async_trait]
impl SimWorker for GrpcSvc {
    async fn run(&self, req: tonic::Request<JobRequest>) -> Result<tonic::Response<JobResponse>, tonic::Status> {
        let r = req.into_inner();
        self.0
            .run(move || Ok(r))
            .await
            .map(tonic::Response::new)
            .map_err(tonic::Status::invalid_argument)
    }
    async fn echo(&self, req: tonic::Request<EchoMsg>) -> Result<tonic::Response<EchoMsg>, tonic::Status> {
        Ok(tonic::Response::new(req.into_inner()))
    }
}

async fn serve_grpc(w: Arc<Worker>, listen: &str) {
    let listener = tokio::net::TcpListener::bind(listen)
        .await
        .unwrap_or_else(|e| die(&format!("bind {}: {}", listen, e)));
    let incoming = tokio_stream::wrappers::TcpListenerStream::new(listener).map(|s| {
        if let Ok(s) = &s {
            let _ = s.set_nodelay(true);
        }
        s
    });
    let svc = SimWorkerServer::new(GrpcSvc(w))
        .max_decoding_message_size(1 << 30)
        .max_encoding_message_size(1 << 30);
    ready(listen);
    tonic::transport::Server::builder()
        .add_service(svc)
        .serve_with_incoming_shutdown(incoming, shutdown_signal())
        .await
        .unwrap_or_else(|e| die(&format!("grpc server: {}", e)));
}

// ---------------------------------------------------------------------------
// http-json (axum): POST /run (JSON JobRequest -> JSON JobResponse), POST /echo (raw bytes back)

fn json_resp(status: StatusCode, body: Vec<u8>) -> Response {
    (status, [(header::CONTENT_TYPE, "application/json")], body).into_response()
}

async fn http_run(State(w): State<Arc<Worker>>, body: AxBytes) -> Response {
    let res = w
        .run(move || {
            serde_json::from_slice::<JobRequestJson>(&body)
                .map(JobRequest::from)
                .map_err(|e| format!("bad JobRequest JSON: {}", e))
        })
        .await;
    match res {
        Ok(r) => json_resp(StatusCode::OK, serde_json::to_vec(&JobResponseJson::from(&r)).unwrap()),
        Err(e) => json_resp(StatusCode::BAD_REQUEST, serde_json::to_vec(&serde_json::json!({ "error": e })).unwrap()),
    }
}

async fn http_echo(body: AxBytes) -> Response {
    (StatusCode::OK, [(header::CONTENT_TYPE, "application/octet-stream")], body).into_response()
}

async fn serve_http(w: Arc<Worker>, listen: &str) {
    let app = Router::new()
        .route("/run", post(http_run))
        .route("/echo", post(http_echo))
        .layer(DefaultBodyLimit::disable())
        .with_state(w);
    let listener = tokio::net::TcpListener::bind(listen)
        .await
        .unwrap_or_else(|e| die(&format!("bind {}: {}", listen, e)));
    use axum::serve::ListenerExt;
    let listener = listener.tap_io(|tcp| {
        let _ = tcp.set_nodelay(true);
    });
    ready(listen);
    axum::serve(listener, app)
        .with_graceful_shutdown(shutdown_signal())
        .await
        .unwrap_or_else(|e| die(&format!("http server: {}", e)));
}

// ---------------------------------------------------------------------------
// NATS: queue group "workers" on sim.run / sim.echo; protobuf payloads.
// Errors are replied with an empty body and header `Sim-Error: <message>`.

async fn serve_nats(w: Arc<Worker>, url: &str) {
    let client = async_nats::ConnectOptions::new()
        .subscription_capacity(1 << 16)
        .connect(url)
        .await
        .unwrap_or_else(|e| die(&format!("nats connect {}: {}", url, e)));
    let mut run_sub = client.queue_subscribe("sim.run", "workers".into()).await.expect("subscribe sim.run");
    let mut echo_sub = client.queue_subscribe("sim.echo", "workers".into()).await.expect("subscribe sim.echo");
    client.flush().await.expect("nats flush");
    ready(url);
    let shutdown = shutdown_signal();
    tokio::pin!(shutdown);
    loop {
        tokio::select! {
            m = run_sub.next() => {
                let Some(m) = m else { break };
                let (w, client) = (w.clone(), client.clone());
                tokio::spawn(async move {
                    let Some(reply) = m.reply else { return };
                    let payload = m.payload;
                    let res = w.run(move || JobRequest::decode(payload).map_err(|e| format!("bad JobRequest: {}", e))).await;
                    let _ = match res {
                        Ok(r) => client.publish(reply, Bytes::from(r.encode_to_vec())).await,
                        Err(e) => {
                            let mut h = async_nats::HeaderMap::new();
                            h.insert("Sim-Error", e.as_str());
                            client.publish_with_headers(reply, h, Bytes::new()).await
                        }
                    };
                });
            }
            m = echo_sub.next() => {
                let Some(m) = m else { break };
                if let Some(reply) = m.reply {
                    let _ = client.publish(reply, m.payload).await;
                }
            }
            _ = &mut shutdown => break,
        }
    }
    let _ = run_sub.unsubscribe().await;
    let _ = echo_sub.unsubscribe().await;
    w.drain().await;
    let _ = client.flush().await;
}

// ---------------------------------------------------------------------------
// UDS: frames [u32 BE len][u8 type][protobuf]. Requests on one connection are processed
// concurrently (subject to the semaphore) but answered in request order.

async fn uds_conn(w: Arc<Worker>, stream: tokio::net::UnixStream) {
    let (mut rd, mut wr) = stream.into_split();
    let (tx, mut rx) = tokio::sync::mpsc::channel::<tokio::task::JoinHandle<(u8, Vec<u8>)>>(256);
    let writer = tokio::spawn(async move {
        while let Some(h) = rx.recv().await {
            let Ok((t, body)) = h.await else { return };
            if tlb_v4::write_frame(&mut wr, t, &body).await.is_err() {
                return;
            }
        }
    });
    loop {
        let frame = match tlb_v4::read_frame(&mut rd).await {
            Ok(Some(f)) => f,
            Ok(None) => break,
            Err(e) => {
                eprintln!("uds: {}", e);
                break;
            }
        };
        let w = w.clone();
        let h = tokio::spawn(async move {
            match frame {
                (UDS_RUN, body) => {
                    let res = w
                        .run(move || JobRequest::decode(&body[..]).map_err(|e| format!("bad JobRequest: {}", e)))
                        .await;
                    match res {
                        Ok(r) => (UDS_RUN, r.encode_to_vec()),
                        Err(e) => (UDS_ERROR, e.into_bytes()),
                    }
                }
                (UDS_ECHO, body) => (UDS_ECHO, body),
                (t, _) => (UDS_ERROR, format!("unknown frame type {}", t).into_bytes()),
            }
        });
        if tx.send(h).await.is_err() {
            break;
        }
    }
    drop(tx);
    let _ = writer.await;
}

async fn serve_uds(w: Arc<Worker>, path: &str) {
    let _ = std::fs::remove_file(path);
    let listener = tokio::net::UnixListener::bind(path).unwrap_or_else(|e| die(&format!("bind {}: {}", path, e)));
    ready(path);
    let shutdown = shutdown_signal();
    tokio::pin!(shutdown);
    loop {
        tokio::select! {
            c = listener.accept() => match c {
                Ok((s, _)) => { tokio::spawn(uds_conn(w.clone(), s)); }
                Err(e) => eprintln!("uds accept: {}", e),
            },
            _ = &mut shutdown => break,
        }
    }
    drop(listener);
    let _ = std::fs::remove_file(path);
    w.drain().await;
}

// ---------------------------------------------------------------------------

fn die(msg: &str) -> ! {
    eprintln!("simworker: {}", msg);
    std::process::exit(1)
}

fn main() {
    let raw: Vec<String> = std::env::args().skip(1).collect();
    let mut opt = std::collections::HashMap::<String, String>::new();
    let mut i = 0;
    while i < raw.len() {
        let k = raw[i].as_str();
        match k {
            "--transport" | "--listen" | "--socket" | "--shm" | "--nats" | "--threads" | "--io-threads" => {
                let v = raw.get(i + 1).cloned().unwrap_or_else(|| die(&format!("missing value for {}", k)));
                opt.insert(k.to_string(), v);
                i += 2;
            }
            _ => die(&format!("unknown argument {}", k)),
        }
    }
    let ncpu = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1);
    let num = |k: &str, d: usize| -> usize {
        opt.get(k).map(|v| v.parse().unwrap_or_else(|_| die(&format!("bad {}", k)))).unwrap_or(d).max(1)
    };
    let threads = num("--threads", ncpu);
    let io_threads = num("--io-threads", ncpu);
    let transport = opt.get("--transport").cloned().unwrap_or_else(|| die("--transport is required"));

    let shm = match opt.get("--shm") {
        Some(p) => {
            if transport != "uds" {
                die("--shm is only supported with --transport uds");
            }
            Some(Shm::open(p).unwrap_or_else(|e| die(&format!("shm {}: {}", p, e))))
        }
        None => None,
    };
    let w = Arc::new(Worker { engine: Arc::new(Engine::new(shm)), sem: Arc::new(Semaphore::new(threads)), threads });

    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(io_threads)
        .max_blocking_threads(threads.max(1) + 4)
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async move {
        match transport.as_str() {
            "grpc" => serve_grpc(w, opt.get("--listen").map(String::as_str).unwrap_or("127.0.0.1:50051")).await,
            "http-json" => serve_http(w, opt.get("--listen").map(String::as_str).unwrap_or("127.0.0.1:8080")).await,
            "nats" => serve_nats(w, opt.get("--nats").map(String::as_str).unwrap_or("nats://127.0.0.1:4222")).await,
            "uds" => serve_uds(w, opt.get("--socket").map(String::as_str).unwrap_or_else(|| die("--socket is required"))).await,
            t => die(&format!("unknown transport {}", t)),
        }
    });
    rt.shutdown_timeout(Duration::from_secs(1));
}
