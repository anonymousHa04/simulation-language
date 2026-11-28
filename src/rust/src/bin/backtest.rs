//! V2 parallel backtest (SPEC §2/§3).
//! usage: backtest --strategies S --bars B --workers W [--dataset default] [--per-strategy]

use std::process::exit;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Barrier;
use std::thread;
use std::time::Instant;

use tlb::{aggregate, bits, gen_dataset, run_strategy, StratResult};

fn die(msg: &str) -> ! {
    eprintln!("{}", msg);
    eprintln!("usage: backtest --strategies S --bars B --workers W [--dataset default] [--per-strategy]");
    exit(1);
}

fn main() {
    let t_main = Instant::now();

    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut strategies = 48usize;
    let mut bars: Option<usize> = None;
    let mut workers = 0usize;
    let mut dataset = String::from("default");
    let mut per_strategy = false;
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        let mut val = || -> String {
            i += 1;
            args.get(i).cloned().unwrap_or_else(|| die(&format!("missing value for {}", a)))
        };
        match a {
            "--strategies" => strategies = val().parse().unwrap_or_else(|_| die("bad --strategies")),
            "--bars" => bars = Some(val().parse().unwrap_or_else(|_| die("bad --bars"))),
            "--workers" => workers = val().parse().unwrap_or_else(|_| die("bad --workers")),
            "--dataset" => dataset = val(),
            "--per-strategy" => per_strategy = true,
            _ => die(&format!("unknown argument {}", a)),
        }
        i += 1;
    }
    let bars = bars.unwrap_or_else(|| tlb::default_bars(&dataset));
    if bars < 1 {
        die("--bars must be >= 1");
    }

    // Dataset generated once; workers borrow it read-only.
    let t0 = Instant::now();
    let data = gen_dataset(&dataset, bars).unwrap_or_else(|| die(&format!("unknown dataset {}", dataset)));
    let gen_ns = t0.elapsed().as_nanos();

    let (high, low, close, volume) = (&data.high[..], &data.low[..], &data.close[..], &data.volume[..]);

    let mut results: Vec<StratResult> = Vec::with_capacity(strategies);
    let spawn_ns: u128;
    let compute_ns: u128;

    if workers == 0 {
        spawn_ns = 0;
        let tc = Instant::now();
        for s in 0..strategies {
            results.push(run_strategy(s, high, low, close, volume));
        }
        compute_ns = tc.elapsed().as_nanos();
    } else {
        let counter = AtomicUsize::new(0);
        let barrier = Barrier::new(workers + 1);
        let mut slots: Vec<Option<StratResult>> = vec![None; strategies];
        let (mut sp, mut cp) = (0u128, 0u128);
        thread::scope(|sc| {
            let ts = Instant::now();
            let handles: Vec<_> = (0..workers)
                .map(|_| {
                    let (counter, barrier) = (&counter, &barrier);
                    sc.spawn(move || {
                        barrier.wait(); // ready
                        barrier.wait(); // wait for work release
                        let mut local: Vec<StratResult> = Vec::new();
                        loop {
                            let s = counter.fetch_add(1, Ordering::Relaxed);
                            if s >= strategies {
                                break;
                            }
                            local.push(run_strategy(s, high, low, close, volume));
                        }
                        local
                    })
                })
                .collect();
            barrier.wait(); // all workers ready
            // Start the clock before releasing: if main is descheduled after the release, workers run uncounted.
            let tc = Instant::now();
            barrier.wait(); // release work
            sp = (tc - ts).as_nanos();
            for h in handles {
                for r in h.join().expect("worker panicked") {
                    slots[r.s] = Some(r);
                }
            }
            cp = tc.elapsed().as_nanos();
        });
        spawn_ns = sp;
        compute_ns = cp;
        results.extend(slots.into_iter().map(|r| r.expect("missing strategy result")));
    }

    let agg = aggregate(&results);
    let mut out = String::with_capacity(256 + if per_strategy { strategies * 200 } else { 0 });
    let per = if per_strategy {
        let items: Vec<String> = results
            .iter()
            .map(|r| {
                format!(
                    "{{\"s\":{},\"trades\":{},\"wins\":{},\"losses\":{},\"final_equity\":\"{:.6}\",\"final_equity_bits\":\"{}\",\"max_dd\":\"{:.9}\",\"max_dd_bits\":\"{}\"}}",
                    r.s, r.trades, r.wins, r.losses, r.final_equity, bits(r.final_equity), r.max_dd, bits(r.max_dd)
                )
            })
            .collect();
        format!(",\"per_strategy\":[{}]", items.join(","))
    } else {
        String::new()
    };
    let total_ns = t_main.elapsed().as_nanos();
    out.push_str(&format!(
        "{{\"lang\":\"rust\",\"strategies\":{},\"bars\":{},\"workers\":{},\"dataset\":\"{}\",\"gen_ns\":{},\"spawn_ns\":{},\"compute_ns\":{},\"total_ns\":{},\"total_trades\":{},\"sum_equity\":\"{:.6}\",\"sum_equity_bits\":\"{}\",\"strategies_hash\":{}{}}}",
        strategies, bars, workers, dataset, gen_ns, spawn_ns, compute_ns, total_ns,
        agg.total_trades, agg.sum_equity, bits(agg.sum_equity), agg.strategies_hash, per
    ));
    println!("{}", out);
}
