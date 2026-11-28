//! V4 shared code: protobuf types (prost/tonic codegen from proto/bench.proto), the job engine
//! (dataset cache, shared-memory dataset, kernel loop), JSON mirror types for the http-json
//! transport, and UDS framing.

use std::collections::HashMap;
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Instant;

pub mod pb {
    tonic::include_proto!("bench");
}

use pb::{JobRequest, JobResponse, StrategyResult};

// ---------------------------------------------------------------------------
// shared-memory dataset (SPEC §6.1): u64 bars, high[bars] f64, low[bars] f64, close[bars] f64,
// volume[bars] u32, little-endian.

pub struct Shm {
    map: memmap2::Mmap,
    pub bars: usize,
}

impl Shm {
    pub fn open(path: &str) -> std::io::Result<Shm> {
        let f = std::fs::File::open(path)?;
        // SAFETY: the control plane writes the file before starting the worker and doesn't modify it while mapped.
        let map = unsafe { memmap2::Mmap::map(&f)? };
        let bad = |m: &str| std::io::Error::new(std::io::ErrorKind::InvalidData, m.to_string());
        if map.len() < 8 {
            return Err(bad("shm file too short"));
        }
        let bars = u64::from_le_bytes(map[0..8].try_into().unwrap()) as usize;
        if bars == 0 || map.len() < 8 + bars * 28 {
            return Err(bad("shm file shorter than its header says"));
        }
        if !cfg!(target_endian = "little") {
            return Err(bad("shm requires a little-endian host"));
        }
        let s = Shm { map, bars };
        let _ = s.slices(); // alignment check
        Ok(s)
    }

    /// Zero-copy views into the mapping.
    pub fn slices(&self) -> (&[f64], &[f64], &[f64], &[u32]) {
        let n = self.bars;
        let b = &self.map[..];
        let f = |off: usize| -> &[f64] {
            // SAFETY: mmap is page aligned and off is a multiple of 8; length is checked in open().
            let (pre, mid, _) = unsafe { b[off..off + 8 * n].align_to::<f64>() };
            assert!(pre.is_empty(), "shm f64 section misaligned");
            mid
        };
        let voff = 8 + 24 * n;
        // SAFETY: as above; voff is a multiple of 4.
        let (pre, vol, _) = unsafe { b[voff..voff + 4 * n].align_to::<u32>() };
        assert!(pre.is_empty(), "shm u32 section misaligned");
        (f(8), f(8 + 8 * n), f(8 + 16 * n), vol)
    }
}

/// Writes a dataset in the §6.1 shm layout.
pub fn write_shm(path: &str, d: &tlb::Dataset) -> std::io::Result<()> {
    let n = d.close.len();
    let mut out = Vec::with_capacity(8 + 28 * n);
    out.extend_from_slice(&(n as u64).to_le_bytes());
    for arr in [&d.high, &d.low, &d.close] {
        for x in arr.iter() {
            out.extend_from_slice(&x.to_le_bytes());
        }
    }
    for v in &d.volume {
        out.extend_from_slice(&v.to_le_bytes());
    }
    let tmp = format!("{}.tmp{}", path, std::process::id());
    std::fs::write(&tmp, &out)?;
    std::fs::rename(&tmp, path)
}

// ---------------------------------------------------------------------------
// engine

type CacheCell = Arc<OnceLock<Option<Arc<tlb::Dataset>>>>;

pub struct Engine {
    cache: Mutex<HashMap<(String, u32), CacheCell>>,
    pub shm: Option<Shm>,
}

impl Engine {
    pub fn new(shm: Option<Shm>) -> Engine {
        Engine { cache: Mutex::new(HashMap::new()), shm }
    }

    /// Generated once per (dataset, bars) on first use; concurrent first users wait for the same cell.
    pub fn dataset(&self, name: &str, bars: u32) -> Result<Arc<tlb::Dataset>, String> {
        let cell = {
            let mut m = self.cache.lock().unwrap();
            m.entry((name.to_string(), bars)).or_default().clone()
        };
        cell.get_or_init(|| tlb::gen_dataset(name, bars as usize).map(Arc::new))
            .clone()
            .ok_or_else(|| format!("unknown dataset {:?}", name))
    }

    /// Runs a decoded job. `t_decode` marks when request decoding started; `decode_ns` covers
    /// decoding plus dataset materialization (cache lookup / generation / shm view / inline checks).
    pub fn execute(&self, req: JobRequest, t_decode: Instant) -> Result<JobResponse, String> {
        let start = req.strategy_start as usize;
        let count = req.strategy_count as usize;
        if req.ship_data {
            let n = if req.bars > 0 { req.bars as usize } else { req.close.len() };
            if n == 0 || req.high.len() < n || req.low.len() < n || req.close.len() < n || req.volume.len() < n {
                return Err(format!(
                    "ship_data: arrays shorter than bars={} (high {}, low {}, close {}, volume {})",
                    n,
                    req.high.len(),
                    req.low.len(),
                    req.close.len(),
                    req.volume.len()
                ));
            }
            let decode_ns = t_decode.elapsed().as_nanos() as u64;
            Ok(compute(req.job_id, start, count, &req.high[..n], &req.low[..n], &req.close[..n], &req.volume[..n], decode_ns))
        } else if let Some(shm) = &self.shm {
            let n = if req.bars == 0 { shm.bars } else { req.bars as usize };
            if n > shm.bars {
                return Err(format!("bars={} exceeds shm dataset bars={}", n, shm.bars));
            }
            let (h, l, c, v) = shm.slices();
            let decode_ns = t_decode.elapsed().as_nanos() as u64;
            Ok(compute(req.job_id, start, count, &h[..n], &l[..n], &c[..n], &v[..n], decode_ns))
        } else {
            if req.bars == 0 {
                return Err("bars must be >= 1".into());
            }
            let name = if req.dataset.is_empty() { "default" } else { req.dataset.as_str() };
            let d = self.dataset(name, req.bars)?;
            let decode_ns = t_decode.elapsed().as_nanos() as u64;
            Ok(compute(req.job_id, start, count, &d.high, &d.low, &d.close, &d.volume, decode_ns))
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn compute(job_id: u64, start: usize, count: usize, h: &[f64], l: &[f64], c: &[f64], v: &[u32], decode_ns: u64) -> JobResponse {
    let t0 = Instant::now();
    let results = (start..start + count)
        .map(|s| {
            let r = tlb::run_strategy(s, h, l, c, v);
            StrategyResult {
                s: s as u32,
                trades: r.trades as u32,
                wins: r.wins as u32,
                losses: r.losses as u32,
                final_equity: r.final_equity,
                max_dd: r.max_dd,
            }
        })
        .collect();
    let compute_ns = t0.elapsed().as_nanos() as u64;
    JobResponse { job_id, results, compute_ns, decode_ns }
}

// ---------------------------------------------------------------------------
// JSON mirror types (http-json transport). Field names are the proto's snake_case names.
// Lenient like proto3 JSON: every field is optional (proto3 default), lowerCamelCase aliases are
// accepted, and 64-bit integers may be numbers or strings.

mod u64_lenient {
    use serde::{Deserialize, Deserializer};
    #[derive(Deserialize)]
    #[serde(untagged)]
    enum NumOrStr {
        N(u64),
        S(String),
    }
    pub fn de<'de, D: Deserializer<'de>>(d: D) -> Result<u64, D::Error> {
        match NumOrStr::deserialize(d)? {
            NumOrStr::N(n) => Ok(n),
            NumOrStr::S(s) => s.parse().map_err(serde::de::Error::custom),
        }
    }
}

// JSON has no NaN (the `missing` dataset): accept null (what serde_json and JS JSON.stringify emit)
// and the proto3-JSON strings "NaN"/"Infinity"/"-Infinity" in the bar arrays.
mod f64s_lenient {
    use serde::de::{Deserialize, Deserializer, Error, Visitor};
    // A direct visitor (not #[serde(untagged)], which buffers every element) keeps decode cost honest.
    struct F(f64);
    impl<'de> Deserialize<'de> for F {
        fn deserialize<D: Deserializer<'de>>(d: D) -> Result<F, D::Error> {
            struct V;
            impl<'de> Visitor<'de> for V {
                type Value = F;
                fn expecting(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result {
                    f.write_str("a number, null, \"NaN\", \"Infinity\" or \"-Infinity\"")
                }
                fn visit_f64<E: Error>(self, v: f64) -> Result<F, E> { Ok(F(v)) }
                fn visit_u64<E: Error>(self, v: u64) -> Result<F, E> { Ok(F(v as f64)) }
                fn visit_i64<E: Error>(self, v: i64) -> Result<F, E> { Ok(F(v as f64)) }
                fn visit_unit<E: Error>(self) -> Result<F, E> { Ok(F(f64::NAN)) }
                fn visit_str<E: Error>(self, s: &str) -> Result<F, E> {
                    match s {
                        "NaN" => Ok(F(f64::NAN)),
                        "Infinity" => Ok(F(f64::INFINITY)),
                        "-Infinity" => Ok(F(f64::NEG_INFINITY)),
                        _ => s.parse().map(F).map_err(E::custom),
                    }
                }
            }
            d.deserialize_any(V)
        }
    }
    pub fn de<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<f64>, D::Error> {
        Ok(Vec::<F>::deserialize(d)?.into_iter().map(|x| x.0).collect())
    }
}

#[derive(serde::Deserialize, serde::Serialize, Default)]
#[serde(default)]
pub struct JobRequestJson {
    #[serde(alias = "jobId", deserialize_with = "u64_lenient::de")]
    pub job_id: u64,
    #[serde(alias = "strategyStart")]
    pub strategy_start: u32,
    #[serde(alias = "strategyCount")]
    pub strategy_count: u32,
    pub bars: u32,
    pub dataset: String,
    #[serde(alias = "shipData")]
    pub ship_data: bool,
    #[serde(deserialize_with = "f64s_lenient::de")]
    pub high: Vec<f64>,
    #[serde(deserialize_with = "f64s_lenient::de")]
    pub low: Vec<f64>,
    #[serde(deserialize_with = "f64s_lenient::de")]
    pub close: Vec<f64>,
    pub volume: Vec<u32>,
}

impl From<JobRequestJson> for JobRequest {
    fn from(j: JobRequestJson) -> Self {
        JobRequest {
            job_id: j.job_id,
            strategy_start: j.strategy_start,
            strategy_count: j.strategy_count,
            bars: j.bars,
            dataset: j.dataset,
            ship_data: j.ship_data,
            high: j.high,
            low: j.low,
            close: j.close,
            volume: j.volume,
        }
    }
}

impl From<&JobRequest> for JobRequestJson {
    fn from(j: &JobRequest) -> Self {
        JobRequestJson {
            job_id: j.job_id,
            strategy_start: j.strategy_start,
            strategy_count: j.strategy_count,
            bars: j.bars,
            dataset: j.dataset.clone(),
            ship_data: j.ship_data,
            high: j.high.clone(),
            low: j.low.clone(),
            close: j.close.clone(),
            volume: j.volume.clone(),
        }
    }
}

#[derive(serde::Serialize, serde::Deserialize, Default)]
#[serde(default)]
pub struct StrategyResultJson {
    pub s: u32,
    pub trades: u32,
    pub wins: u32,
    pub losses: u32,
    pub final_equity: f64,
    pub max_dd: f64,
}

#[derive(serde::Serialize, serde::Deserialize, Default)]
#[serde(default)]
pub struct JobResponseJson {
    #[serde(alias = "jobId", deserialize_with = "u64_lenient::de")]
    pub job_id: u64,
    pub results: Vec<StrategyResultJson>,
    #[serde(alias = "computeNs", deserialize_with = "u64_lenient::de")]
    pub compute_ns: u64,
    #[serde(alias = "decodeNs", deserialize_with = "u64_lenient::de")]
    pub decode_ns: u64,
}

impl From<&JobResponse> for JobResponseJson {
    fn from(r: &JobResponse) -> Self {
        JobResponseJson {
            job_id: r.job_id,
            results: r
                .results
                .iter()
                .map(|x| StrategyResultJson {
                    s: x.s,
                    trades: x.trades,
                    wins: x.wins,
                    losses: x.losses,
                    final_equity: x.final_equity,
                    max_dd: x.max_dd,
                })
                .collect(),
            compute_ns: r.compute_ns,
            decode_ns: r.decode_ns,
        }
    }
}

impl From<JobResponseJson> for JobResponse {
    fn from(r: JobResponseJson) -> Self {
        JobResponse {
            job_id: r.job_id,
            results: r
                .results
                .into_iter()
                .map(|x| StrategyResult {
                    s: x.s,
                    trades: x.trades,
                    wins: x.wins,
                    losses: x.losses,
                    final_equity: x.final_equity,
                    max_dd: x.max_dd,
                })
                .collect(),
            compute_ns: r.compute_ns,
            decode_ns: r.decode_ns,
        }
    }
}

// ---------------------------------------------------------------------------
// UDS framing: [u32 BE length L][u8 type][L-1 bytes protobuf]
// L counts the type byte plus the protobuf payload (= every byte after the length field).

pub const UDS_RUN: u8 = 1;
pub const UDS_ECHO: u8 = 2;
/// Error reply (worker extension): payload is a UTF-8 message.
pub const UDS_ERROR: u8 = 255;
pub const MAX_FRAME: usize = 1 << 30;

pub async fn read_frame<R: tokio::io::AsyncRead + Unpin>(r: &mut R) -> std::io::Result<Option<(u8, Vec<u8>)>> {
    use tokio::io::AsyncReadExt;
    let mut hdr = [0u8; 4];
    match r.read_exact(&mut hdr).await {
        Ok(_) => {}
        Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => return Ok(None),
        Err(e) => return Err(e),
    }
    let len = u32::from_be_bytes(hdr) as usize;
    if len < 1 || len > MAX_FRAME {
        return Err(std::io::Error::new(std::io::ErrorKind::InvalidData, format!("bad frame length {}", len)));
    }
    let mut t = [0u8; 1];
    r.read_exact(&mut t).await?;
    let mut body = vec![0u8; len - 1];
    r.read_exact(&mut body).await?;
    Ok(Some((t[0], body)))
}

pub async fn write_frame<W: tokio::io::AsyncWrite + Unpin>(w: &mut W, typ: u8, body: &[u8]) -> std::io::Result<()> {
    use tokio::io::AsyncWriteExt;
    let mut hdr = [0u8; 5];
    hdr[..4].copy_from_slice(&((body.len() + 1) as u32).to_be_bytes());
    hdr[4] = typ;
    w.write_all(&hdr).await?;
    w.write_all(body).await?;
    Ok(())
}
