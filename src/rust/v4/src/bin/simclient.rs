//! V4 test driver for simworker (not a benchmark: correctness only).
//! usage:
//!   simclient --target grpc://H:P | http://H:P | nats://H:P | uds:///path.sock
//!             [--dataset default] [--strategies 48] [--bars B] [--chunk 10] [--ship-data]
//!             [--golden FILE]          # default: expected/v2/<dataset>_S<S>_B<B>.json if present
//!   simclient --target ... --echo N    # Echo round trip with an N-byte payload, checks bytes
//!   simclient --write-shm PATH [--dataset D] [--bars B]   # writes a §6.1 shm dataset file
//! Prints one JSON line with "ok"; exit code 1 when not ok.
//! Chunks are sent sequentially, except uds, where all frames are pipelined on one connection
//! before any reply is read (this also checks that replies come back in request order).

use prost::Message;
use tlb_v4::pb::{sim_worker_client::SimWorkerClient, EchoMsg, JobRequest, JobResponse};
use tlb_v4::{JobRequestJson, JobResponseJson, UDS_ECHO, UDS_RUN};

fn die(m: &str) -> ! {
    eprintln!("simclient: {}", m);
    std::process::exit(2)
}

fn opt<'a>(a: &'a [String], k: &str) -> Option<&'a str> {
    a.iter().position(|x| x == k).map(|i| a.get(i + 1).map(String::as_str).unwrap_or_else(|| die(k)))
}

fn golden_path(ds: &str, s: usize, b: usize) -> std::path::PathBuf {
    // walk up from the executable to the repo's expected/ dir
    let exe = std::env::current_exe().unwrap();
    for d in exe.ancestors() {
        let p = d.join("expected/v2").join(format!("{}_S{}_B{}.json", ds, s, b));
        if d.join("expected/v2").is_dir() {
            return p;
        }
    }
    die("expected/v2 not found")
}

async fn run_all(target: &str, reqs: Vec<JobRequest>) -> Result<Vec<JobResponse>, String> {
    let e = |x: &dyn std::fmt::Display| x.to_string();
    let mut out = Vec::new();
    if target.starts_with("grpc://") {
        let mut c = SimWorkerClient::connect(target.replace("grpc://", "http://"))
            .await
            .map_err(|x| e(&x))?
            .max_decoding_message_size(1 << 30)
            .max_encoding_message_size(1 << 30);
        for r in reqs {
            out.push(c.run(r).await.map_err(|x| e(&x))?.into_inner());
        }
    } else if target.starts_with("http://") {
        let c = reqwest::Client::new();
        for r in reqs {
            let body = serde_json::to_vec(&JobRequestJson::from(&r)).unwrap();
            let resp = c.post(format!("{}/run", target)).body(body).send().await.map_err(|x| e(&x))?;
            let st = resp.status();
            let b = resp.bytes().await.map_err(|x| e(&x))?;
            if !st.is_success() {
                return Err(format!("http {}: {}", st, String::from_utf8_lossy(&b)));
            }
            out.push(serde_json::from_slice::<JobResponseJson>(&b).map_err(|x| e(&x))?.into());
        }
    } else if target.starts_with("nats://") {
        let c = async_nats::connect(target).await.map_err(|x| e(&x))?;
        for r in reqs {
            let m = c.request("sim.run", r.encode_to_vec().into()).await.map_err(|x| e(&x))?;
            if let Some(err) = m.headers.as_ref().and_then(|h| h.get("Sim-Error")) {
                return Err(err.to_string());
            }
            out.push(JobResponse::decode(m.payload).map_err(|x| e(&x))?);
        }
    } else if let Some(path) = target.strip_prefix("uds://") {
        let s = tokio::net::UnixStream::connect(path).await.map_err(|x| e(&x))?;
        let (mut rd, mut wr) = s.into_split();
        let n = reqs.len();
        let w = tokio::spawn(async move {
            for r in reqs {
                tlb_v4::write_frame(&mut wr, UDS_RUN, &r.encode_to_vec()).await?;
            }
            Ok::<_, std::io::Error>(wr)
        });
        for _ in 0..n {
            match tlb_v4::read_frame(&mut rd).await.map_err(|x| e(&x))? {
                Some((UDS_RUN, b)) => out.push(JobResponse::decode(&b[..]).map_err(|x| e(&x))?),
                Some((t, b)) => return Err(format!("uds frame type {}: {}", t, String::from_utf8_lossy(&b))),
                None => return Err("uds: connection closed".into()),
            }
        }
        w.await.map_err(|x| e(&x))?.map_err(|x| e(&x))?;
    } else {
        die("unknown --target scheme");
    }
    Ok(out)
}

async fn echo(target: &str, payload: Vec<u8>) -> Result<Vec<u8>, String> {
    let e = |x: &dyn std::fmt::Display| x.to_string();
    if target.starts_with("grpc://") {
        let mut c = SimWorkerClient::connect(target.replace("grpc://", "http://"))
            .await
            .map_err(|x| e(&x))?
            .max_decoding_message_size(1 << 30)
            .max_encoding_message_size(1 << 30);
        Ok(c.echo(EchoMsg { payload }).await.map_err(|x| e(&x))?.into_inner().payload)
    } else if target.starts_with("http://") {
        let r = reqwest::Client::new().post(format!("{}/echo", target)).body(payload).send().await.map_err(|x| e(&x))?;
        Ok(r.bytes().await.map_err(|x| e(&x))?.to_vec())
    } else if target.starts_with("nats://") {
        let c = async_nats::connect(target).await.map_err(|x| e(&x))?;
        let m = c.request("sim.echo", EchoMsg { payload }.encode_to_vec().into()).await.map_err(|x| e(&x))?;
        Ok(EchoMsg::decode(m.payload).map_err(|x| e(&x))?.payload)
    } else if let Some(path) = target.strip_prefix("uds://") {
        let mut s = tokio::net::UnixStream::connect(path).await.map_err(|x| e(&x))?;
        tlb_v4::write_frame(&mut s, UDS_ECHO, &EchoMsg { payload }.encode_to_vec()).await.map_err(|x| e(&x))?;
        match tlb_v4::read_frame(&mut s).await.map_err(|x| e(&x))? {
            Some((UDS_ECHO, b)) => Ok(EchoMsg::decode(&b[..]).map_err(|x| e(&x))?.payload),
            _ => Err("uds: bad echo reply".into()),
        }
    } else {
        die("unknown --target scheme")
    }
}

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let ds = opt(&a, "--dataset").unwrap_or("default");
    let num = |k: &str, d: usize| opt(&a, k).map(|v| v.parse().unwrap_or_else(|_| die(k))).unwrap_or(d);
    let bars = num("--bars", tlb::default_bars(ds));

    if let Some(p) = opt(&a, "--write-shm") {
        let d = tlb::gen_dataset(ds, bars).unwrap_or_else(|| die("unknown dataset"));
        tlb_v4::write_shm(p, &d).unwrap_or_else(|x| die(&x.to_string()));
        println!("{{\"ok\":true,\"wrote\":{:?},\"bars\":{}}}", p, bars);
        return;
    }
    let target = opt(&a, "--target").unwrap_or_else(|| die("--target is required"));

    if let Some(n) = opt(&a, "--echo") {
        let n: usize = n.parse().unwrap_or_else(|_| die("--echo"));
        let payload: Vec<u8> = (0..n).map(|i| (i * 31 + 7) as u8).collect();
        let got = echo(target, payload.clone()).await.unwrap_or_else(|x| die(&x));
        let ok = got == payload;
        println!("{{\"ok\":{},\"echo_bytes\":{},\"got_bytes\":{}}}", ok, n, got.len());
        std::process::exit(if ok { 0 } else { 1 });
    }

    let strategies = num("--strategies", 48);
    let chunk = num("--chunk", 10).max(1);
    let ship = a.iter().any(|x| x == "--ship-data");
    let d = if ship { tlb::gen_dataset(ds, bars) } else { None };
    let reqs: Vec<JobRequest> = (0..strategies)
        .step_by(chunk)
        .enumerate()
        .map(|(k, st)| {
            let mut r = JobRequest {
                job_id: k as u64 + 1,
                strategy_start: st as u32,
                strategy_count: chunk.min(strategies - st) as u32,
                bars: bars as u32,
                dataset: ds.to_string(),
                ship_data: ship,
                ..Default::default()
            };
            if let Some(d) = &d {
                (r.high, r.low, r.close, r.volume) = (d.high.clone(), d.low.clone(), d.close.clone(), d.volume.clone());
            }
            r
        })
        .collect();
    let ids: Vec<u64> = reqs.iter().map(|r| r.job_id).collect();
    let resps = run_all(target, reqs).await.unwrap_or_else(|x| die(&x));

    let mut res = Vec::with_capacity(strategies);
    let mut bad: Vec<String> = Vec::new();
    for (id, r) in ids.iter().zip(&resps) {
        if r.job_id != *id {
            bad.push(format!("job_id {} != {}", r.job_id, id));
        }
        for x in &r.results {
            res.push(tlb::StratResult {
                s: x.s as usize,
                trades: x.trades as u64,
                wins: x.wins as u64,
                losses: x.losses as u64,
                final_equity: x.final_equity,
                max_dd: x.max_dd,
            });
        }
    }
    if res.len() != strategies || res.iter().enumerate().any(|(i, r)| r.s != i) {
        bad.push("results not exactly strategies 0..S in order".into());
    }
    let agg = tlb::aggregate(&res);

    let gp = opt(&a, "--golden").map(std::path::PathBuf::from).unwrap_or_else(|| golden_path(ds, strategies, bars));
    let golden = std::fs::read(&gp).ok().map(|b| serde_json::from_slice::<serde_json::Value>(&b).unwrap());
    if let Some(g) = &golden {
        if g["total_trades"].as_u64() != Some(agg.total_trades)
            || g["sum_equity_bits"].as_str() != Some(&tlb::bits(agg.sum_equity))
            || g["strategies_hash"].as_u64() != Some(agg.strategies_hash as u64)
        {
            bad.push("aggregate != golden".into());
        }
        for (r, gs) in res.iter().zip(g["per_strategy"].as_array().into_iter().flatten()) {
            if gs["trades"].as_u64() != Some(r.trades)
                || gs["wins"].as_u64() != Some(r.wins)
                || gs["losses"].as_u64() != Some(r.losses)
                || gs["final_equity_bits"].as_str() != Some(&tlb::bits(r.final_equity))
                || gs["max_dd_bits"].as_str() != Some(&tlb::bits(r.max_dd))
            {
                bad.push(format!("strategy {} != golden", r.s));
            }
        }
    }
    let ok = bad.is_empty() && golden.is_some();
    println!(
        "{{\"ok\":{},\"golden\":{},\"tasks\":{},\"total_trades\":{},\"sum_equity\":\"{:.6}\",\"sum_equity_bits\":\"{}\",\"strategies_hash\":{},\"errors\":{}}}",
        ok,
        golden.is_some(),
        resps.len(),
        agg.total_trades,
        agg.sum_equity,
        tlb::bits(agg.sum_equity),
        agg.strategies_hash,
        serde_json::to_string(&bad[..bad.len().min(5)]).unwrap()
    );
    std::process::exit(if ok { 0 } else { 1 });
}
