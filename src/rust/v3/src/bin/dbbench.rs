//! V3 database and queue benchmark (SPEC §5.4).
//! PostgreSQL: tokio-postgres (+ deadpool-postgres pool of 16). Redis: redis-rs (tokio,
//! multiplexed connection). NATS: async-nats.
//! usage: dbbench [--pg "host=.. user=.."] [--redis URL] [--nats URL] [--tag T] [--only a,b,..]
//!   --tag T  namespaces the table (ticks_T), redis keys (T:...) and NATS subjects (....T), so
//!            concurrent test runs don't collide. With no tag, the SPEC names are used.

use std::error::Error;
use std::time::{Duration, Instant};

use bytes::Bytes;
use deadpool_postgres::{ManagerConfig, Pool, PoolConfig, RecyclingMethod, Runtime};
use futures_util::StreamExt;
use serde_json::{json, Map, Value};
use tokio_postgres::types::ToSql;
use tokio_postgres::NoTls;

use tlb_v3::{pct_us, Args};

type R<T> = Result<T, Box<dyn Error + Send + Sync>>;

const TS0: i64 = 1_700_000_000_000_000;

struct Rows {
    syms: Vec<String>,
    close: Vec<f64>,
}

impl Rows {
    fn sym(&self, r: usize) -> &str {
        &self.syms[r % 50]
    }
    fn ts(r: usize) -> i64 {
        TS0 + r as i64 * 1000
    }
    fn px(&self, r: usize) -> f64 {
        self.close[r % 10000]
    }
    fn qty(r: usize) -> i32 {
        (100 + r % 900) as i32
    }
}

/// Phase result -> JSON object. `lat` = per-op latencies in ns (None = no per-op timing).
fn phase(ops: u64, ns: u128, lat: Option<Vec<u64>>, extra: &[(&str, Value)]) -> Value {
    let secs = ns as f64 / 1e9;
    let mut m = Map::new();
    m.insert("ops".into(), json!(ops));
    m.insert("ns_total".into(), json!(ns as u64));
    m.insert("ops_per_s".into(), json!(if secs > 0.0 { ops as f64 / secs } else { 0.0 }));
    match lat {
        Some(mut l) => {
            l.sort_unstable();
            m.insert("p50_us".into(), json!(pct_us(&l, 50.0)));
            m.insert("p95_us".into(), json!(pct_us(&l, 95.0)));
            m.insert("p99_us".into(), json!(pct_us(&l, 99.0)));
        }
        None => {
            m.insert("p50_us".into(), Value::Null);
            m.insert("p95_us".into(), Value::Null);
            m.insert("p99_us".into(), Value::Null);
        }
    }
    for (k, v) in extra {
        m.insert((*k).into(), v.clone());
    }
    Value::Object(m)
}

fn point_id(k: usize) -> i64 {
    1 + ((k * 7919) % 200_000) as i64
}

async fn postgres(pg: &str, table: &str, rows: &Rows, phases: &mut Map<String, Value>) -> R<Value> {
    let pgcfg: tokio_postgres::Config = pg.parse()?;
    let mgr = deadpool_postgres::Manager::from_config(
        pgcfg,
        NoTls,
        ManagerConfig { recycling_method: RecyclingMethod::Fast },
    );
    let pool: Pool = Pool::builder(mgr)
        .config(PoolConfig::new(16))
        .runtime(Runtime::Tokio1)
        .build()?;
    let client = pool.get().await?;

    client
        .batch_execute(&format!(
            "DROP TABLE IF EXISTS {t};
             CREATE TABLE {t} (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL);
             CREATE INDEX {t}_sym_ts ON {t} (sym, ts);",
            t = table
        ))
        .await?;

    let insert_sql = format!("INSERT INTO {} (sym, ts, px, qty) VALUES ($1, $2, $3, $4)", table);
    let point_sql = format!("SELECT id, sym, ts, px, qty FROM {} WHERE id = $1", table);
    let range_sql = format!("SELECT id, sym, ts, px, qty FROM {} WHERE sym = $1 AND ts >= $2 ORDER BY ts LIMIT 100", table);

    // 1. pg_single_insert
    let ins = client.prepare(&insert_sql).await?;
    let mut lat = Vec::with_capacity(10_000);
    let t0 = Instant::now();
    for r in 0..10_000usize {
        let s = Instant::now();
        client.execute(&ins, &[&rows.sym(r), &Rows::ts(r), &rows.px(r), &Rows::qty(r)]).await?;
        lat.push(s.elapsed().as_nanos() as u64);
    }
    phases.insert("pg_single_insert".into(), phase(10_000, t0.elapsed().as_nanos(), Some(lat), &[]));

    // 2. pg_batch_insert: 200 multi-row parameterized INSERTs of 1,000 rows.
    const BATCH: usize = 1000;
    let mut sql = format!("INSERT INTO {} (sym, ts, px, qty) VALUES ", table);
    for j in 0..BATCH {
        if j > 0 {
            sql.push(',');
        }
        sql.push_str(&format!("(${},${},${},${})", 4 * j + 1, 4 * j + 2, 4 * j + 3, 4 * j + 4));
    }
    let batch = client.prepare(&sql).await?;
    let mut blat = Vec::with_capacity(200);
    let t0 = Instant::now();
    let mut start = 10_000usize;
    while start < 210_000 {
        let s = Instant::now();
        let syms: Vec<&str> = (start..start + BATCH).map(|r| rows.sym(r)).collect();
        let tss: Vec<i64> = (start..start + BATCH).map(Rows::ts).collect();
        let pxs: Vec<f64> = (start..start + BATCH).map(|r| rows.px(r)).collect();
        let qtys: Vec<i32> = (start..start + BATCH).map(Rows::qty).collect();
        let mut params: Vec<&(dyn ToSql + Sync)> = Vec::with_capacity(4 * BATCH);
        for j in 0..BATCH {
            params.push(&syms[j]);
            params.push(&tss[j]);
            params.push(&pxs[j]);
            params.push(&qtys[j]);
        }
        client.execute(&batch, &params).await?;
        blat.push(s.elapsed().as_nanos() as u64);
        start += BATCH;
    }
    let bns = t0.elapsed().as_nanos();
    blat.sort_unstable();
    phases.insert(
        "pg_batch_insert".into(),
        phase(
            200_000,
            bns,
            None,
            &[
                ("batches", json!(200)),
                ("batch_p50_us", json!(pct_us(&blat, 50.0))),
                ("batch_p99_us", json!(pct_us(&blat, 99.0))),
            ],
        ),
    );

    // verification
    let row = client.query_one(&format!("SELECT count(*), sum(qty) FROM {}", table), &[]).await?;
    let count: i64 = row.get(0);
    let sum_qty: i64 = row.get(1);
    let expected_sum: i64 = (0..210_000i64).map(|r| 100 + r % 900).sum();
    let verify = json!({"count": count, "sum_qty": sum_qty,
                        "ok": count == 210_000 && sum_qty == expected_sum, "expected_sum_qty": expected_sum});

    // 3. pg_point_read
    let point = client.prepare(&point_sql).await?;
    let mut lat = Vec::with_capacity(10_000);
    let mut found = 0u64;
    let t0 = Instant::now();
    for k in 0..10_000usize {
        let s = Instant::now();
        let id = point_id(k);
        if let Some(row) = client.query_opt(&point, &[&id]).await? {
            let _sym: &str = row.get(1);
            let _px: f64 = row.get(3);
            found += 1;
        }
        lat.push(s.elapsed().as_nanos() as u64);
    }
    phases.insert("pg_point_read".into(), phase(10_000, t0.elapsed().as_nanos(), Some(lat), &[("found", json!(found))]));

    // 4. pg_range_read
    let range = client.prepare(&range_sql).await?;
    let mut lat = Vec::with_capacity(2_000);
    let mut nrows = 0u64;
    let t0 = Instant::now();
    for k in 0..2_000usize {
        let s = Instant::now();
        let sym = rows.sym(k);
        let ts = TS0 + ((k * 104_729) % 200_000) as i64 * 1000;
        let res = client.query(&range, &[&sym, &ts]).await?;
        for row in &res {
            let _px: f64 = row.get(3);
        }
        nrows += res.len() as u64;
        lat.push(s.elapsed().as_nanos() as u64);
    }
    phases.insert("pg_range_read".into(), phase(2_000, t0.elapsed().as_nanos(), Some(lat), &[("rows", json!(nrows))]));
    drop(client);

    // 5. pg_concurrent: 16 clients, pool of 16, 2,000 ops each.
    //    even k -> point read of id point_id(c*2000+k); odd k -> insert row 300000 + c*2000 + k.
    let t0 = Instant::now();
    let mut tasks = Vec::new();
    for c in 0..16usize {
        let pool = pool.clone();
        let (insert_sql, point_sql) = (insert_sql.clone(), point_sql.clone());
        let syms = rows.syms.clone();
        let close = rows.close.clone();
        tasks.push(tokio::spawn(async move {
            let rows = Rows { syms, close };
            let mut lat = Vec::with_capacity(2000);
            for k in 0..2000usize {
                let s = Instant::now();
                let cl = pool.get().await?;
                if k % 2 == 0 {
                    let st = cl.prepare_cached(&point_sql).await?;
                    let _ = cl.query_opt(&st, &[&point_id(c * 2000 + k)]).await?;
                } else {
                    let r = 300_000 + c * 2000 + k;
                    let st = cl.prepare_cached(&insert_sql).await?;
                    cl.execute(&st, &[&rows.sym(r), &Rows::ts(r), &rows.px(r), &Rows::qty(r)]).await?;
                }
                drop(cl);
                lat.push(s.elapsed().as_nanos() as u64);
            }
            Ok::<Vec<u64>, Box<dyn Error + Send + Sync>>(lat)
        }));
    }
    let mut lat = Vec::with_capacity(32_000);
    for t in tasks {
        lat.extend(t.await??);
    }
    phases.insert("pg_concurrent".into(), phase(32_000, t0.elapsed().as_nanos(), Some(lat), &[("clients", json!(16))]));
    Ok(verify)
}

async fn redis_phases(url: &str, prefix: &str, phases: &mut Map<String, Value>) -> R<()> {
    let client = redis::Client::open(url)?;
    let mut con = client.get_multiplexed_async_connection().await?;
    let value = "v".repeat(100);

    // 6. redis_set_get: 50,000 SET then 50,000 GET, one round trip each.
    let keys: Vec<String> = (0..50_000).map(|i| format!("{}k:{}", prefix, i)).collect();
    let mut lat = Vec::with_capacity(100_000);
    let t0 = Instant::now();
    for k in &keys {
        let s = Instant::now();
        redis::cmd("SET").arg(k).arg(&value).query_async::<()>(&mut con).await?;
        lat.push(s.elapsed().as_nanos() as u64);
    }
    let mut hits = 0u64;
    for k in &keys {
        let s = Instant::now();
        let v: Option<Vec<u8>> = redis::cmd("GET").arg(k).query_async(&mut con).await?;
        if v.map_or(false, |v| v.len() == 100) {
            hits += 1;
        }
        lat.push(s.elapsed().as_nanos() as u64);
    }
    phases.insert("redis_set_get".into(), phase(100_000, t0.elapsed().as_nanos(), Some(lat), &[("get_hits", json!(hits))]));

    // 7. redis_pipeline: 200,000 SETs pipelined in batches of 100.
    let t0 = Instant::now();
    let mut blat = Vec::with_capacity(2000);
    for b in 0..2000usize {
        let s = Instant::now();
        let mut p = redis::pipe();
        for i in b * 100..(b + 1) * 100 {
            p.cmd("SET").arg(format!("{}p:{}", prefix, i)).arg(&value).ignore();
        }
        p.query_async::<()>(&mut con).await?;
        blat.push(s.elapsed().as_nanos() as u64);
    }
    let ns = t0.elapsed().as_nanos();
    blat.sort_unstable();
    phases.insert(
        "redis_pipeline".into(),
        phase(
            200_000,
            ns,
            None,
            &[
                ("batches", json!(2000)),
                ("batch_p50_us", json!(pct_us(&blat, 50.0))),
                ("batch_p99_us", json!(pct_us(&blat, 99.0))),
            ],
        ),
    );
    Ok(())
}

async fn nats_phases(url: &str, suffix: &str, phases: &mut Map<String, Value>) -> R<()> {
    // 8. nats_pubsub: subscriber and publisher on separate connections in this process.
    const N: u64 = 500_000;
    let subject = format!("ticks{}", suffix);
    let sub_client = async_nats::ConnectOptions::new()
        .subscription_capacity(1 << 20) // the client must never drop as a "slow consumer"
        .connect(url)
        .await?;
    let mut sub = sub_client.subscribe(subject.clone()).await?;
    sub_client.flush().await?;
    let receiver = tokio::spawn(async move {
        let mut n = 0u64;
        while let Some(_m) = sub.next().await {
            n += 1;
            if n == N {
                break;
            }
        }
        n
    });
    let pub_client = async_nats::connect(url).await?;
    let payload = Bytes::from(vec![b'x'; 128]);
    let t0 = Instant::now();
    for _ in 0..N {
        pub_client.publish(subject.clone(), payload.clone()).await?;
    }
    pub_client.flush().await?;
    let received = match tokio::time::timeout(Duration::from_secs(60), receiver).await {
        Ok(r) => r?,
        Err(_) => 0,
    };
    let ns = t0.elapsed().as_nanos();
    phases.insert("nats_pubsub".into(), phase(N, ns, None, &[("received", json!(received))]));

    // 9. nats_request_reply: responder on its own connection.
    let rpc = format!("bench.rpc{}", suffix);
    let resp_client = async_nats::connect(url).await?;
    let mut rsub = resp_client.subscribe(rpc.clone()).await?;
    resp_client.flush().await?;
    let rc = resp_client.clone();
    let responder = tokio::spawn(async move {
        while let Some(m) = rsub.next().await {
            if let Some(reply) = m.reply {
                if rc.publish(reply, m.payload).await.is_err() {
                    break;
                }
            }
        }
    });
    let req_payload = Bytes::from(vec![b'r'; 128]);
    let mut lat = Vec::with_capacity(10_000);
    let t0 = Instant::now();
    for _ in 0..10_000 {
        let s = Instant::now();
        let _resp = pub_client.request(rpc.clone(), req_payload.clone()).await?;
        lat.push(s.elapsed().as_nanos() as u64);
    }
    phases.insert("nats_request_reply".into(), phase(10_000, t0.elapsed().as_nanos(), Some(lat), &[]));
    responder.abort();
    drop(sub_client);
    Ok(())
}

#[tokio::main]
async fn main() -> R<()> {
    let args = Args::parse(&["--pg", "--redis", "--nats", "--tag", "--only"], &[]);
    let user = std::env::var("USER").unwrap_or_else(|_| "postgres".into());
    let pg = args.str("--pg").unwrap_or(format!("host=127.0.0.1 port=5432 dbname=bench user={}", user));
    let redis_url = args.str("--redis").unwrap_or("redis://127.0.0.1:6379/".into());
    let nats_url = args.str("--nats").unwrap_or("nats://127.0.0.1:4222".into());
    let tag = args.str("--tag").unwrap_or_default();
    let only = args.str("--only").unwrap_or("pg,redis,nats".into());
    let (table, rprefix, nsuffix) = if tag.is_empty() {
        ("ticks".to_string(), String::new(), String::new())
    } else {
        (format!("ticks_{}", tag), format!("{}:", tag), format!(".{}", tag))
    };

    let close = tlb::gen_dataset("default", 10_000).unwrap().close;
    let rows = Rows { syms: (0..50).map(|i| format!("SYM{}", i)).collect(), close };

    let mut phases = Map::new();
    let mut verify = Value::Null;
    if only.contains("pg") {
        verify = postgres(&pg, &table, &rows, &mut phases).await?;
    }
    if only.contains("redis") {
        redis_phases(&redis_url, &rprefix, &mut phases).await?;
    }
    if only.contains("nats") {
        nats_phases(&nats_url, &nsuffix, &mut phases).await?;
    }
    let out = json!({"lang": "rust", "phases": Value::Object(phases), "verify": verify});
    println!("{}", out);
    Ok(())
}
