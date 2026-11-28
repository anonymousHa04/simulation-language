// Package jobs is POST /jobs (SPEC §6.2/§6.3): request validation, splitting into tasks of `chunk`
// strategies, bounded concurrent dispatch with retry on a different worker, and §2.5 aggregation.
// The control plane uses remote workers; the V3 httpserver uses one in-process sim.Engine.
package jobs

import (
	"context"
	"encoding/json"
	"fmt"
	"sync"
	"sync/atomic"
	"time"

	"tlbench/internal/benchpb"
	"tlbench/internal/kernel"
	"tlbench/internal/sim"
)

const (
	MaxStrategies = 1_000_000
	MaxRetries    = 3
	downFor       = 500 * time.Millisecond // a worker that just failed is avoided this long if others are up
)

// Spec is a validated POST /jobs body.
type Spec struct {
	Strategies, Bars, Chunk int
	Dataset                 string
	ShipData                bool
}

// ParseSpec validates the body (same rules as the TS control plane); the string is a 400 message.
func ParseSpec(body []byte) (Spec, string) {
	var v struct {
		Strategies *int64  `json:"strategies"`
		Bars       *int64  `json:"bars"`
		Chunk      *int64  `json:"chunk"`
		Dataset    *string `json:"dataset"`
		ShipData   *bool   `json:"ship_data"`
	}
	if err := json.Unmarshal(body, &v); err != nil {
		return Spec{}, "bad JSON: " + err.Error()
	}
	if v.Strategies == nil || *v.Strategies < 1 || *v.Strategies > MaxStrategies {
		return Spec{}, fmt.Sprintf("strategies must be an int in 1..%d", MaxStrategies)
	}
	if v.Bars == nil || *v.Bars < 1 || *v.Bars > sim.MaxBars {
		return Spec{}, fmt.Sprintf("bars must be an int in 1..%d", sim.MaxBars)
	}
	if v.Chunk == nil || *v.Chunk < 1 {
		return Spec{}, "chunk must be an int >= 1"
	}
	s := Spec{Strategies: int(*v.Strategies), Bars: int(*v.Bars), Chunk: int(*v.Chunk), Dataset: "default"}
	if v.Dataset != nil {
		s.Dataset = *v.Dataset
	}
	if _, err := kernel.GenDataset(s.Dataset, 1); err != nil { // the kernel's list of dataset names
		return Spec{}, "unknown dataset"
	}
	if v.ShipData != nil {
		s.ShipData = *v.ShipData
	}
	return s, ""
}

// Worker executes one task (a JobRequest) and must honour ctx's deadline.
type Worker interface {
	Call(ctx context.Context, req *benchpb.JobRequest) (*benchpb.JobResponse, error)
}

// Slot is a worker plus the scheduler's view of it. Fields after Threads are guarded by Run's mutex.
type Slot struct {
	W         Worker
	Name      string
	Threads   int
	inflight  int
	downUntil time.Time
}

var jobSeq atomic.Uint64

// pick prefers, in order: a worker the task has not failed on and that is not marked down; one the
// task has not failed on; any worker. Within a pass the least loaded (inflight/threads) wins.
func pick(ws []*Slot, failed map[*Slot]bool, rr int) *Slot {
	now := time.Now()
	for pass := 0; pass < 3; pass++ {
		var best *Slot
		bestScore := 0.0
		for k := range ws {
			w := ws[(rr+k)%len(ws)]
			if (pass < 2 && failed[w]) || (pass < 1 && now.Before(w.downUntil)) {
				continue
			}
			if score := float64(w.inflight) / float64(w.Threads); best == nil || score < bestScore {
				best, bestScore = w, score
			}
		}
		if best != nil {
			return best
		}
	}
	return ws[0]
}

// Run executes spec over ws with at most inflight tasks outstanding and returns the 200 body.
// ship != nil sends the bars inline (ship_data=true). timeout <= 0 means no per-task timeout.
func Run(spec Spec, ws []*Slot, inflight int, timeout time.Duration, ship *sim.Bars) ([]byte, error) {
	t0 := time.Now()
	jobID := jobSeq.Add(1)
	S := spec.Strategies
	res := make([]kernel.Result, S)
	seen := make([]bool, S)
	nTasks := (S + spec.Chunk - 1) / spec.Chunk

	var mu sync.Mutex // guards Slot scheduling fields, rr, retries, computeSum, seen, firstErr
	rr, retries := 0, 0
	var computeSum uint64
	var firstErr error
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	fail := func(err error) { // caller holds mu
		if firstErr == nil {
			firstErr = err
			cancel()
		}
	}

	sem := make(chan struct{}, inflight)
	var wg sync.WaitGroup
	for t := 0; t < nTasks && ctx.Err() == nil; t++ {
		sem <- struct{}{}
		start := t * spec.Chunk
		count := min(spec.Chunk, S-start)
		req := &benchpb.JobRequest{JobId: jobID, StrategyStart: uint32(start), StrategyCount: uint32(count),
			Bars: uint32(spec.Bars), Dataset: spec.Dataset}
		if ship != nil {
			req.ShipData, req.High, req.Low, req.Close, req.Volume = true, ship.High, ship.Low, ship.Close, ship.Volume
		}
		wg.Add(1)
		go func() {
			defer func() { <-sem; wg.Done() }()
			failed := map[*Slot]bool{}
			for attempt := 1; ; attempt++ {
				mu.Lock()
				w := pick(ws, failed, rr)
				rr++
				w.inflight++
				mu.Unlock()
				cctx, ccancel := ctx, context.CancelFunc(func() {})
				if timeout > 0 {
					cctx, ccancel = context.WithTimeout(ctx, timeout)
				}
				resp, err := w.W.Call(cctx, req)
				ccancel()

				mu.Lock()
				w.inflight--
				if err == nil {
					if err = collect(resp, start, count, res, seen); err != nil {
						fail(fmt.Errorf("worker %s: %w", w.Name, err))
					} else {
						computeSum += resp.ComputeNs
					}
					mu.Unlock()
					return
				}
				if ctx.Err() != nil { // job already failed elsewhere
					mu.Unlock()
					return
				}
				w.downUntil = time.Now().Add(downFor)
				if attempt > MaxRetries {
					fail(fmt.Errorf("task %d+%d failed after %d attempts: %w", start, count, attempt, err))
					mu.Unlock()
					return
				}
				retries++
				failed[w] = true
				if len(failed) >= len(ws) {
					clear(failed)
				}
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	if firstErr != nil {
		return nil, firstErr
	}
	agg := kernel.AggregateResults(res)
	return fmt.Appendf(nil, `{%s,"tasks":%d,"elapsed_ns":%d,"worker_compute_ns_sum":%d,"retries":%d}`,
		agg.JSONFields(), nTasks, time.Since(t0).Nanoseconds(), computeSum, retries), nil
}

// collect checks that resp covers exactly [start, start+count) and stores it. Caller holds mu.
func collect(resp *benchpb.JobResponse, start, count int, res []kernel.Result, seen []bool) error {
	if len(resp.Results) != count {
		return fmt.Errorf("expected %d results, got %d", count, len(resp.Results))
	}
	for _, r := range resp.Results {
		s := int(r.S)
		if s < start || s >= start+count || seen[s] {
			return fmt.Errorf("result s=%d outside task %d+%d or duplicated", s, start, count)
		}
		seen[s] = true
		res[s] = kernel.Result{S: s, Trades: int(r.Trades), Wins: int(r.Wins), Losses: int(r.Losses),
			FinalEquity: r.FinalEquity, MaxDD: r.MaxDd}
	}
	return nil
}
