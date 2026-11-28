//! Small helpers shared by the V3 binaries.

use std::str::FromStr;

/// Minimal `--flag value` parser. `known` lists flags that take a value; `switches` lists boolean flags.
pub struct Args {
    pairs: Vec<(String, Option<String>)>,
}

impl Args {
    pub fn parse(known: &[&str], switches: &[&str]) -> Args {
        let raw: Vec<String> = std::env::args().skip(1).collect();
        let mut pairs = Vec::new();
        let mut i = 0;
        while i < raw.len() {
            let a = &raw[i];
            if switches.contains(&a.as_str()) {
                pairs.push((a.clone(), None));
            } else if known.contains(&a.as_str()) {
                let v = raw.get(i + 1).cloned().unwrap_or_else(|| die(&format!("missing value for {}", a)));
                pairs.push((a.clone(), Some(v)));
                i += 1;
            } else {
                die(&format!("unknown argument {}", a));
            }
            i += 1;
        }
        Args { pairs }
    }

    pub fn flag(&self, name: &str) -> bool {
        self.pairs.iter().any(|(k, _)| k == name)
    }

    pub fn str(&self, name: &str) -> Option<String> {
        self.pairs.iter().rev().find(|(k, _)| k == name).and_then(|(_, v)| v.clone())
    }

    pub fn get<T: FromStr>(&self, name: &str, default: T) -> T {
        match self.str(name) {
            None => default,
            Some(v) => v.parse().unwrap_or_else(|_| die(&format!("bad value for {}: {}", name, v))),
        }
    }
}

pub fn die(msg: &str) -> ! {
    eprintln!("{}", msg);
    std::process::exit(1)
}

pub fn ncpu() -> usize {
    std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1)
}

/// Nearest-rank percentile (q in 0..=100) of an already sorted slice, in microseconds.
pub fn pct_us(sorted_ns: &[u64], q: f64) -> f64 {
    if sorted_ns.is_empty() {
        return 0.0;
    }
    let n = sorted_ns.len();
    let rank = ((q / 100.0) * n as f64).ceil() as usize;
    let idx = rank.clamp(1, n) - 1;
    sorted_ns[idx] as f64 / 1000.0
}
