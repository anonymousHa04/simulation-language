// backtest: SPEC §3 V2 program.
//
// --workers 0: sequential in the main goroutine, no concurrency machinery.
// --workers W: W goroutines; each pulls strategy indices from a shared atomic.Int64
// counter (one index per fetch) and writes its Result into results[s] (each slot written by
// exactly one goroutine, so no lock is needed). The dataset is generated once and shared
// read-only via a pointer.
package main

import (
	"fmt"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"tlbench/internal/kernel"
)

func die(msg string) {
	fmt.Fprintln(os.Stderr, msg)
	os.Exit(1)
}

func main() {
	tMain := time.Now()
	S, B, W := 48, -1, 0
	dataset := "default"
	perStrategy := false
	args := os.Args[1:]
	intArg := func(i int) int {
		if i+1 >= len(args) {
			die(args[i] + " needs a value")
		}
		v, err := strconv.Atoi(args[i+1])
		if err != nil {
			die("bad value for " + args[i])
		}
		return v
	}
	for i := 0; i < len(args); i++ {
		switch args[i] {
		case "--strategies":
			S = intArg(i)
			i++
		case "--bars":
			B = intArg(i)
			i++
		case "--workers":
			W = intArg(i)
			i++
		case "--dataset":
			if i+1 >= len(args) {
				die("--dataset needs a value")
			}
			dataset = args[i+1]
			i++
		case "--per-strategy":
			perStrategy = true
		default:
			die("unknown arg " + args[i])
		}
	}
	if B < 0 {
		B = kernel.DefaultBars(dataset)
	}
	if S < 1 || B < 1 || W < 0 {
		die("strategies and bars must be >= 1, workers >= 0")
	}

	t0 := time.Now()
	d, err := kernel.GenDataset(dataset, B)
	if err != nil {
		die(err.Error())
	}
	genNs := time.Since(t0).Nanoseconds()

	results := make([]kernel.Result, S)
	var spawnNs, computeNs int64

	if W == 0 {
		t1 := time.Now()
		for s := 0; s < S; s++ {
			results[s] = kernel.RunStrategy(s, d)
		}
		computeNs = time.Since(t1).Nanoseconds()
	} else {
		var next atomic.Int64
		var ready, done sync.WaitGroup
		start := make(chan struct{})
		ready.Add(W)
		done.Add(W)
		tSpawn := time.Now()
		for w := 0; w < W; w++ {
			go func() {
				defer done.Done()
				ready.Done()
				<-start
				for {
					s := int(next.Add(1) - 1)
					if s >= S {
						return
					}
					results[s] = kernel.RunStrategy(s, d)
				}
			}()
		}
		ready.Wait()
		spawnNs = time.Since(tSpawn).Nanoseconds()
		tCompute := time.Now()
		close(start)
		done.Wait()
		computeNs = time.Since(tCompute).Nanoseconds()
	}

	agg := kernel.AggregateResults(results)
	var sb strings.Builder
	fmt.Fprintf(&sb, `{"lang":"go","strategies":%d,"bars":%d,"workers":%d,"dataset":%q,`, S, B, W, dataset)
	if perStrategy {
		sb.WriteString(`"per_strategy":[`)
		for i, r := range results {
			if i > 0 {
				sb.WriteByte(',')
			}
			sb.WriteString(r.JSON())
		}
		sb.WriteString("],")
	}
	sb.WriteString(agg.JSONFields())
	totalNs := time.Since(tMain).Nanoseconds()
	fmt.Fprintf(&sb, `,"gen_ns":%d,"spawn_ns":%d,"compute_ns":%d,"total_ns":%d}`+"\n", genNs, spawnNs, computeNs, totalNs)
	os.Stdout.WriteString(sb.String())
}
