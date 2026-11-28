// boundary: SPEC §6.5.1/§6.5.2 language-boundary client for a simworker.
//
//	boundary --transport grpc|http-json|nats|uds --addr ADDR --mode echo [--sizes 64,4096,1048576] [--n 2000] [--inflight 64] [--dur 5s]
//	boundary --transport ... --addr ADDR --mode job --strategies 48 --bars 150000 --chunk 12 [--ship-data] [--reps 5]
//	boundary --transport local --mode job ...  (in-process Go kernel: zero-boundary baseline / reference result)
//	boundary --write-shm PATH --bars B      (writes the §6.1 shm dataset file and exits)
//
// ADDR: host:port (grpc, http-json), nats://host:port (nats), socket path (uds).
// Prints exactly one JSON line. Latencies are client-side wall time per round trip.
package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/nats-io/nats.go"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/protobuf/proto"

	pb "tlb/boundary/benchpb"
	"tlb/boundary/wire"
)

type client interface {
	Echo(p []byte) ([]byte, error)
	Run(r *pb.JobRequest) (*pb.JobResponse, error)
}

// ---- grpc
type grpcC struct{ c pb.SimWorkerClient }

func (g grpcC) Echo(p []byte) ([]byte, error) {
	r, err := g.c.Echo(context.Background(), &pb.EchoMsg{Payload: p})
	if err != nil {
		return nil, err
	}
	return r.Payload, nil
}
func (g grpcC) Run(r *pb.JobRequest) (*pb.JobResponse, error) {
	return g.c.Run(context.Background(), r)
}

// ---- http-json
type httpC struct {
	base string
	h    *http.Client
}

func (c httpC) post(path, ct string, body []byte) ([]byte, error) {
	resp, err := c.h.Post(c.base+path, ct, bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(resp.Body)
	if err == nil && resp.StatusCode != 200 {
		err = fmt.Errorf("http %d: %.200s", resp.StatusCode, b)
	}
	return b, err
}
func (c httpC) Echo(p []byte) ([]byte, error) { return c.post("/echo", "application/octet-stream", p) }
func (c httpC) Run(r *pb.JobRequest) (*pb.JobResponse, error) {
	body, _ := json.Marshal(wire.JSONJobRequest{JobID: r.JobId, StrategyStart: r.StrategyStart, StrategyCount: r.StrategyCount,
		Bars: r.Bars, Dataset: r.Dataset, ShipData: r.ShipData, High: r.High, Low: r.Low, Close: r.Close, Volume: r.Volume})
	b, err := c.post("/run", "application/json", body)
	if err != nil {
		return nil, err
	}
	var j wire.JSONJobResponse
	if err := json.Unmarshal(b, &j); err != nil {
		return nil, err
	}
	out := &pb.JobResponse{JobId: uint64(j.JobID), ComputeNs: uint64(j.ComputeNs), DecodeNs: uint64(j.DecodeNs)}
	for _, x := range j.Results {
		out.Results = append(out.Results, &pb.StrategyResult{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDd: x.MaxDD})
	}
	return out, nil
}

// ---- nats
type natsC struct{ nc *nats.Conn }

func (c natsC) req(subj string, in, out proto.Message) error {
	b, _ := proto.Marshal(in)
	if int64(len(b)) > c.nc.MaxPayload() {
		return fmt.Errorf("BLOCKED: %d-byte message exceeds NATS max_payload %d", len(b), c.nc.MaxPayload())
	}
	m, err := c.nc.Request(subj, b, 60*time.Second)
	if err != nil {
		return err
	}
	return proto.Unmarshal(m.Data, out)
}
func (c natsC) Echo(p []byte) ([]byte, error) {
	var r pb.EchoMsg
	err := c.req("sim.echo", &pb.EchoMsg{Payload: p}, &r)
	return r.Payload, err
}
func (c natsC) Run(r *pb.JobRequest) (*pb.JobResponse, error) {
	var out pb.JobResponse
	return &out, c.req("sim.run", r, &out)
}

// ---- uds: one request at a time per connection, so each in-flight slot dials its own.
type udsC struct{ c net.Conn }

func (u *udsC) rt(typ byte, in, out proto.Message) error {
	b, _ := proto.Marshal(in)
	u.c.SetDeadline(time.Now().Add(60 * time.Second)) // a framing mismatch would otherwise hang forever
	if err := wire.WriteFrame(u.c, typ, b); err != nil {
		return err
	}
	t, rb, err := wire.ReadFrame(u.c, nil)
	if err != nil {
		return err
	}
	if t != typ {
		return fmt.Errorf("uds: response type %d: %.200s", t, rb)
	}
	return proto.Unmarshal(rb, out)
}
func (u *udsC) Echo(p []byte) ([]byte, error) {
	var r pb.EchoMsg
	err := u.rt(wire.TypeEcho, &pb.EchoMsg{Payload: p}, &r)
	return r.Payload, err
}
func (u *udsC) Run(r *pb.JobRequest) (*pb.JobResponse, error) {
	var out pb.JobResponse
	return &out, u.rt(wire.TypeRun, r, &out)
}

// ---- local: in-process Go kernel, no boundary at all (the zero-cost baseline and the small-job reference).
type localC struct{ ds *wire.Dataset }

func (localC) Echo(p []byte) ([]byte, error) { return append([]byte(nil), p...), nil }
func (l localC) Run(r *pb.JobRequest) (*pb.JobResponse, error) {
	B := int(r.Bars)
	v := make([]uint32, B)
	for i := range v {
		v[i] = uint32(l.ds.V[i])
	}
	out := &pb.JobResponse{JobId: r.JobId}
	for s := r.StrategyStart; s < r.StrategyStart+r.StrategyCount; s++ {
		x := wire.RunStrategy(int(s), l.ds.H[:B], l.ds.L[:B], l.ds.C[:B], v)
		out.Results = append(out.Results, &pb.StrategyResult{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDd: x.MaxDD})
	}
	return out, nil
}

// dialer returns a function giving a client for in-flight slot i. grpc, http and nats clients
// are concurrency-safe and shared (one HTTP/2 conn, one NATS conn, a keep-alive pool).
func dialer(transport, addr string, inflight, bars int) (func() (client, error), error) {
	switch transport {
	case "grpc":
		cc, err := grpc.NewClient(addr, grpc.WithTransportCredentials(insecure.NewCredentials()),
			grpc.WithDefaultCallOptions(grpc.MaxCallRecvMsgSize(wire.MaxFrame), grpc.MaxCallSendMsgSize(wire.MaxFrame)))
		if err != nil {
			return nil, err
		}
		c := grpcC{pb.NewSimWorkerClient(cc)}
		return func() (client, error) { return c, nil }, nil
	case "http-json":
		c := httpC{"http://" + addr, &http.Client{Transport: &http.Transport{MaxIdleConnsPerHost: inflight, MaxConnsPerHost: inflight}}}
		return func() (client, error) { return c, nil }, nil
	case "nats":
		nc, err := nats.Connect(addr)
		if err != nil {
			return nil, err
		}
		c := natsC{nc}
		return func() (client, error) { return c, nil }, nil
	case "local":
		c := localC{wire.GenDefault(bars)}
		return func() (client, error) { return c, nil }, nil
	case "uds":
		return func() (client, error) {
			c, err := net.Dial("unix", addr)
			return &udsC{c}, err
		}, nil
	}
	return nil, errors.New("unknown transport " + transport)
}

func pct(xs []float64, p float64) float64 {
	if len(xs) == 0 {
		return math.NaN()
	}
	return xs[int(math.Min(float64(len(xs)-1), p*float64(len(xs))))]
}

func latStats(us []float64) map[string]any {
	sort.Float64s(us)
	sum := 0.0
	for _, x := range us {
		sum += x
	}
	return map[string]any{"n": len(us), "p50_us": pct(us, .50), "p90_us": pct(us, .90), "p99_us": pct(us, .99),
		"min_us": us[0], "max_us": us[len(us)-1], "mean_us": sum / float64(len(us))}
}

func echoCase(dial func() (client, error), size, n, warm, inflight int, dur time.Duration) (map[string]any, error) {
	payload := make([]byte, size)
	for i := range payload {
		payload[i] = byte(i * 31)
	}
	c, err := dial()
	if err != nil {
		return nil, err
	}
	us := make([]float64, 0, n)
	for i := 0; i < warm+n; i++ {
		t0 := time.Now()
		got, err := c.Echo(payload)
		el := time.Since(t0)
		if err != nil {
			return nil, err
		}
		if !bytes.Equal(got, payload) {
			return nil, fmt.Errorf("echo mismatch at size %d (got %d bytes)", size, len(got))
		}
		if i >= warm {
			us = append(us, float64(el.Nanoseconds())/1e3)
		}
	}
	res := map[string]any{"single": latStats(us)}
	// throughput: `inflight` goroutines in a closed loop for `dur`
	var ops, bad atomic.Int64
	var firstErr atomic.Value
	var wg sync.WaitGroup
	stop := time.Now().Add(dur)
	t0 := time.Now()
	for g := 0; g < inflight; g++ {
		cl, err := dial()
		if err != nil {
			return nil, err
		}
		wg.Add(1)
		go func(cl client) {
			defer wg.Done()
			for time.Now().Before(stop) {
				got, err := cl.Echo(payload)
				if err != nil || len(got) != size {
					bad.Add(1)
					if err != nil {
						firstErr.CompareAndSwap(nil, err.Error())
					}
					continue
				}
				ops.Add(1)
			}
		}(cl)
	}
	wg.Wait()
	el := time.Since(t0).Seconds()
	res["throughput"] = map[string]any{"inflight": inflight, "secs": el, "ops": ops.Load(), "errors": bad.Load(),
		"msgs_per_s": float64(ops.Load()) / el, "mb_per_s": float64(ops.Load()) * float64(size) / el / 1e6, "first_error": firstErr.Load()}
	return res, nil
}

func jobOnce(dial func() (client, error), ds *wire.Dataset, S, B, chunk, inflight int, ship bool) (map[string]any, error) {
	type task struct{ start, count int }
	var tasks []task
	for s := 0; s < S; s += chunk {
		tasks = append(tasks, task{s, min(chunk, S-s)})
	}
	results := make([]wire.Result, S)
	var computeNs, decodeNs atomic.Uint64
	errs := make(chan error, len(tasks))
	sem := make(chan struct{}, inflight)
	var wg sync.WaitGroup
	t0 := time.Now()
	for i, t := range tasks {
		wg.Add(1)
		sem <- struct{}{}
		go func(i int, t task) {
			defer func() { <-sem; wg.Done() }()
			c, err := dial()
			if err != nil {
				errs <- err
				return
			}
			req := &pb.JobRequest{JobId: uint64(i), StrategyStart: uint32(t.start), StrategyCount: uint32(t.count), Bars: uint32(B), Dataset: "default", ShipData: ship}
			if ship {
				req.High, req.Low, req.Close = ds.H[:B], ds.L[:B], ds.C[:B]
				req.Volume = make([]uint32, B)
				for k := 0; k < B; k++ {
					req.Volume[k] = uint32(ds.V[k])
				}
			}
			r, err := c.Run(req)
			if u, ok := c.(*udsC); ok {
				u.c.Close()
			}
			if err != nil {
				errs <- err
				return
			}
			if len(r.Results) != t.count {
				errs <- fmt.Errorf("task %d: %d results, want %d", i, len(r.Results), t.count)
				return
			}
			computeNs.Add(r.ComputeNs)
			decodeNs.Add(r.DecodeNs)
			for _, x := range r.Results {
				if int(x.S) < t.start || int(x.S) >= t.start+t.count {
					errs <- fmt.Errorf("task %d: strategy %d out of range", i, x.S)
					return
				}
				results[x.S] = wire.Result{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDD: x.MaxDd}
			}
		}(i, t)
	}
	wg.Wait()
	el := time.Since(t0)
	close(errs)
	if err := <-errs; err != nil {
		return nil, err
	}
	a := wire.Aggregate(results)
	return map[string]any{"elapsed_ns": el.Nanoseconds(), "worker_compute_ns_sum": computeNs.Load(), "worker_decode_ns_sum": decodeNs.Load(),
		"tasks": len(tasks), "total_trades": a.TotalTrades, "sum_equity": a.SumEquity, "sum_equity_bits": a.SumEquityBits, "strategies_hash": a.StrategiesHash}, nil
}

func writeShm(path string, ds *wire.Dataset, B int) error {
	buf := make([]byte, 8+B*(8*3+4))
	binary.LittleEndian.PutUint64(buf, uint64(B))
	o := 8
	for _, a := range [][]float64{ds.H, ds.L, ds.C} {
		for i := 0; i < B; i++ {
			binary.LittleEndian.PutUint64(buf[o:], math.Float64bits(a[i]))
			o += 8
		}
	}
	for i := 0; i < B; i++ {
		binary.LittleEndian.PutUint32(buf[o:], uint32(ds.V[i]))
		o += 4
	}
	return os.WriteFile(path, buf, 0o644)
}

func main() {
	transport := flag.String("transport", "grpc", "grpc|http-json|nats|uds|local (in-process, no boundary)")
	addr := flag.String("addr", "127.0.0.1:50051", "host:port | nats://.. | socket path")
	mode := flag.String("mode", "echo", "echo|job")
	sizes := flag.String("sizes", "64,4096,1048576", "echo payload sizes in bytes")
	n := flag.Int("n", 2000, "single in-flight round trips per size (after warm-up)")
	warm := flag.Int("warmup", 200, "warm-up round trips per size (not recorded)")
	inflight := flag.Int("inflight", 64, "concurrent requests for the throughput / job phase")
	dur := flag.Duration("dur", 5*time.Second, "throughput phase duration per size")
	S := flag.Int("strategies", 48, "job: strategies")
	B := flag.Int("bars", 150000, "job: bars")
	chunk := flag.Int("chunk", 48, "job: strategies per task")
	ship := flag.Bool("ship-data", false, "job: send the bars inline (data by value)")
	reps := flag.Int("reps", 5, "job: measured repetitions (after 1 warm-up)")
	shm := flag.String("write-shm", "", "write the shm dataset file for --bars and exit")
	lenInc := flag.Bool("len-includes-type", true, "uds: frame length counts the type byte (as the Rust worker does)")
	flag.Parse()
	wire.LenIncludesType = *lenInc
	die := func(err error) {
		json.NewEncoder(os.Stdout).Encode(map[string]any{"transport": *transport, "mode": *mode, "error": err.Error()})
		os.Exit(1)
	}
	if *shm != "" {
		if err := writeShm(*shm, wire.GenDefault(*B), *B); err != nil {
			die(err)
		}
		return
	}
	dial, err := dialer(*transport, *addr, *inflight, *B)
	if err != nil {
		die(err)
	}
	out := map[string]any{"transport": *transport, "addr": *addr, "mode": *mode}
	switch *mode {
	case "echo":
		cases := map[string]any{}
		for _, s := range strings.Split(*sizes, ",") {
			sz, _ := strconv.Atoi(s)
			r, err := echoCase(dial, sz, *n, *warm, *inflight, *dur)
			if err != nil { // record the failure for this size, keep going with the others
				r = map[string]any{"error": err.Error()}
			}
			cases[s] = r
		}
		out["sizes"] = cases
	case "job":
		ds := wire.GenDefault(*B)
		out["config"] = map[string]any{"strategies": *S, "bars": *B, "chunk": *chunk, "ship_data": *ship, "inflight": *inflight}
		var runs []any
		for i := 0; i <= *reps; i++ {
			r, err := jobOnce(dial, ds, *S, *B, *chunk, *inflight, *ship)
			if err != nil {
				die(err)
			}
			if i > 0 { // run 0 is the warm-up (worker dataset cache, connections)
				runs = append(runs, r)
			}
		}
		out["runs"] = runs
	default:
		die(errors.New("unknown mode " + *mode))
	}
	json.NewEncoder(os.Stdout).Encode(out)
}
