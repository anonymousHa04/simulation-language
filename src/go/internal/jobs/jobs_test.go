package jobs

import (
	"context"
	"errors"
	"strings"
	"sync/atomic"
	"testing"

	"tlbench/internal/benchpb"
	"tlbench/internal/kernel"
	"tlbench/internal/sim"
)

type flaky struct {
	e     *sim.Engine
	fails atomic.Int32 // fail this many calls first
	calls atomic.Int32
}

func (f *flaky) Call(ctx context.Context, r *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	f.calls.Add(1)
	if f.fails.Add(-1) >= 0 {
		return nil, errors.New("injected")
	}
	return f.e.Call(ctx, r)
}

func TestRetryAndAggregate(t *testing.T) {
	d, _ := kernel.GenDataset("missing", 5000)
	res := make([]kernel.Result, 48)
	for s := range res {
		res[s] = kernel.RunStrategy(s, d)
	}
	want := kernel.AggregateResults(res).JSONFields()

	bad := &flaky{e: sim.NewEngine(2, "")}
	bad.fails.Store(1 << 20) // always fails
	good := &flaky{e: sim.NewEngine(2, "")}
	good.fails.Store(1) // with bad always failing, a task needs at most bad,good,bad before succeeding
	ws := []*Slot{{W: bad, Name: "bad", Threads: 2}, {W: good, Name: "good", Threads: 2}}
	sp, msg := ParseSpec([]byte(`{"strategies":48,"bars":5000,"dataset":"missing","chunk":5}`))
	if msg != "" {
		t.Fatal(msg)
	}
	out, err := Run(sp, ws, 4, 0, nil)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(string(out), "{"+want+`,"tasks":10,`) || strings.Contains(string(out), `"retries":0}`) {
		t.Fatalf("got %s\nwant prefix %s", out, want)
	}

	// every worker always failing: the job fails after 1+MaxRetries attempts of a task
	good.fails.Store(1 << 20)
	if _, err := Run(sp, ws, 4, 0, nil); err == nil || !strings.Contains(err.Error(), "after 4 attempts") {
		t.Fatalf("want failure after 4 attempts, got %v", err)
	}
}

func TestParseSpec(t *testing.T) {
	for _, b := range []string{`{}`, `[]`, `{"strategies":1,"bars":1}`, `{"strategies":1.5,"bars":1,"chunk":1}`,
		`{"strategies":1,"bars":5000001,"chunk":1}`, `{"strategies":1,"bars":1,"chunk":1,"dataset":"x"}`,
		`{"strategies":1,"bars":1,"chunk":1,"ship_data":"yes"}`} {
		if _, msg := ParseSpec([]byte(b)); msg == "" {
			t.Errorf("accepted %s", b)
		}
	}
	if sp, msg := ParseSpec([]byte(`{"strategies":3,"bars":10,"chunk":2}`)); msg != "" || sp.Dataset != "default" || sp.ShipData {
		t.Errorf("defaults: %+v %s", sp, msg)
	}
}
