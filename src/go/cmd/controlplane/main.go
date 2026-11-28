// controlplane: SPEC §6.2. HTTP POST /jobs on --port (default 8304), dispatched to remote simworkers.
//
//	controlplane [--port 8304] --workers grpc://h:p,http://h:p,nats://h:p,uds:///path.sock
//	             [--inflight K] [--task-timeout-ms 30000] [--worker-threads 4] [--shm /path.bin]
//
// A worker entry may carry its thread count (grpc://127.0.0.1:50051?threads=4), else --worker-threads.
// --inflight defaults to the total worker threads. --shm: before a ship_data=false job, write its dataset
// to this file (SPEC §6.1 layout) for uds workers started with the same --shm; jobs needing a different
// dataset wait until the file is no longer in use.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/nats-io/nats.go"
	"google.golang.org/grpc"
	"google.golang.org/grpc/backoff"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/protobuf/proto"

	"tlbench/internal/benchpb"
	"tlbench/internal/jobs"
	"tlbench/internal/sim"
)

// ---- transports

type grpcWorker struct{ c benchpb.SimWorkerClient }

func (g grpcWorker) Call(ctx context.Context, req *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	return g.c.Run(ctx, req)
}

type httpWorker struct {
	url    string
	client *http.Client
	mu     sync.Mutex
	arrKey *float64 // &High[0] of the dataset whose JSON arrays are cached in arrJSON
	arrJSN []byte
}

// arrays returns `,"high":[..],"low":[..],"close":[..],"volume":[..]`, encoded once per shipped dataset.
func (h *httpWorker) arrays(r *benchpb.JobRequest) []byte {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.arrKey != &r.High[0] {
		b := append([]byte{}, `,"high":`...)
		b = sim.AppendF64s(b, r.High)
		b = sim.AppendF64s(append(b, `,"low":`...), r.Low)
		b = sim.AppendF64s(append(b, `,"close":`...), r.Close)
		b = append(b, `,"volume":[`...)
		for i, v := range r.Volume {
			if i > 0 {
				b = append(b, ',')
			}
			b = strconv.AppendUint(b, uint64(v), 10)
		}
		h.arrKey, h.arrJSN = &r.High[0], append(b, ']')
	}
	return h.arrJSN
}

func (h *httpWorker) Call(ctx context.Context, r *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	ds, _ := json.Marshal(r.Dataset)
	body := fmt.Appendf(nil, `{"job_id":%d,"strategy_start":%d,"strategy_count":%d,"bars":%d,"dataset":%s,"ship_data":%t`,
		r.JobId, r.StrategyStart, r.StrategyCount, r.Bars, ds, r.ShipData)
	if r.ShipData {
		body = append(body, h.arrays(r)...)
	}
	body = append(body, '}')
	hreq, err := http.NewRequestWithContext(ctx, http.MethodPost, h.url+"/run", bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	hreq.Header.Set("Content-Type", "application/json")
	res, err := h.client.Do(hreq)
	if err != nil {
		return nil, err
	}
	defer res.Body.Close()
	out, err := io.ReadAll(res.Body)
	if err != nil {
		return nil, err
	}
	if res.StatusCode != 200 {
		return nil, fmt.Errorf("http %d: %.200s", res.StatusCode, out)
	}
	var jr sim.JSONResponse
	if err := json.Unmarshal(out, &jr); err != nil {
		return nil, err
	}
	return jr.Proto(), nil
}

type natsWorker struct{ nc *nats.Conn }

func (n natsWorker) Call(ctx context.Context, r *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	data, err := proto.Marshal(r)
	if err != nil {
		return nil, err
	}
	if len(data) > int(n.nc.MaxPayload()) {
		return nil, fmt.Errorf("request of %d bytes exceeds the NATS server max_payload %d", len(data), n.nc.MaxPayload())
	}
	m, err := n.nc.RequestWithContext(ctx, "sim.run", data)
	if err != nil {
		return nil, err
	}
	if e := m.Header.Get("Sim-Error"); e != "" {
		return nil, errors.New("worker: " + e)
	}
	resp := &benchpb.JobResponse{}
	return resp, proto.Unmarshal(m.Data, resp)
}

// udsWorker keeps idle connections in a free list; each request uses one connection exclusively.
type udsWorker struct {
	path string
	free chan net.Conn
}

func (u *udsWorker) Call(ctx context.Context, r *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	data, err := proto.Marshal(r)
	if err != nil {
		return nil, err
	}
	var c net.Conn
	select {
	case c = <-u.free:
	default:
		var d net.Dialer
		if c, err = d.DialContext(ctx, "unix", u.path); err != nil {
			return nil, err
		}
	}
	dl, _ := ctx.Deadline() // zero time = no deadline
	c.SetDeadline(dl)
	stop := context.AfterFunc(ctx, func() { c.SetDeadline(time.Unix(1, 0)) }) // job cancellation
	defer stop()
	typ, payload, err := func() (byte, []byte, error) {
		if err := sim.WriteFrame(c, sim.FrameRun, data); err != nil {
			return 0, nil, err
		}
		return sim.ReadFrame(c)
	}()
	if err == nil && typ != sim.FrameRun {
		err = fmt.Errorf("unexpected frame type %d", typ)
	}
	if err != nil {
		c.Close()
		return nil, err
	}
	select {
	case u.free <- c:
	default:
		c.Close()
	}
	resp := &benchpb.JobResponse{}
	return resp, proto.Unmarshal(payload, resp)
}

func newSlot(spec string, defThreads int) (*jobs.Slot, error) {
	u, err := url.Parse(spec)
	if err != nil {
		return nil, err
	}
	threads := defThreads
	if t := u.Query().Get("threads"); t != "" {
		if threads, err = strconv.Atoi(t); err != nil || threads < 1 {
			return nil, fmt.Errorf("bad threads in %s", spec)
		}
	}
	s := &jobs.Slot{Name: spec, Threads: threads}
	switch u.Scheme {
	case "grpc":
		cc, err := grpc.NewClient(u.Host,
			grpc.WithTransportCredentials(insecure.NewCredentials()),
			grpc.WithDefaultCallOptions(grpc.MaxCallRecvMsgSize(sim.MaxFrame), grpc.MaxCallSendMsgSize(sim.MaxFrame)),
			// reconnect quickly after a worker restart (default backoff grows to 120 s)
			grpc.WithConnectParams(grpc.ConnectParams{Backoff: backoff.Config{BaseDelay: 50 * time.Millisecond, Multiplier: 1.6, MaxDelay: time.Second}, MinConnectTimeout: time.Second}))
		if err != nil {
			return nil, err
		}
		s.W = grpcWorker{benchpb.NewSimWorkerClient(cc)}
	case "http":
		tr := http.DefaultTransport.(*http.Transport).Clone()
		// --inflight is per job, so concurrent jobs can exceed any small idle cap and churn connections (port exhaustion).
		tr.MaxIdleConns, tr.MaxIdleConnsPerHost = 0, 1024
		s.W = &httpWorker{url: "http://" + u.Host, client: &http.Client{Transport: tr}}
	case "nats":
		nc, err := nats.Connect("nats://"+u.Host, nats.MaxReconnects(-1))
		if err != nil {
			return nil, err
		}
		s.W = natsWorker{nc}
	case "uds":
		s.W = &udsWorker{path: u.Path, free: make(chan net.Conn, 4*threads)}
	default:
		return nil, fmt.Errorf("unknown worker scheme in %s", spec)
	}
	return s, nil
}

// ---- shm dataset file: one (dataset, bars) at a time

type shmFile struct {
	path  string
	mu    sync.Mutex
	cond  *sync.Cond
	key   string
	users int
}

func (f *shmFile) acquire(key string, gen func() (sim.Bars, error)) (release func(), err error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	for f.key != key && f.users > 0 {
		f.cond.Wait()
	}
	if f.key != key {
		b, err := gen()
		if err == nil {
			err = sim.WriteShm(f.path, b)
		}
		if err != nil {
			f.key = ""
			return nil, err
		}
		f.key = key
	}
	f.users++
	return func() {
		f.mu.Lock()
		f.users--
		f.mu.Unlock()
		f.cond.Broadcast()
	}, nil
}

func main() {
	port := flag.Int("port", 8304, "listen port")
	workersFlag := flag.String("workers", "", "comma-separated worker URLs")
	inflight := flag.Int("inflight", 0, "max outstanding tasks (default: total worker threads)")
	timeoutMs := flag.Int("task-timeout-ms", 30000, "per-task timeout")
	workerThreads := flag.Int("worker-threads", 4, "threads of a worker URL without ?threads=")
	shmPath := flag.String("shm", "", "dataset file shared with uds workers")
	flag.Parse()

	var ws []*jobs.Slot
	total := 0
	for _, spec := range strings.Split(*workersFlag, ",") {
		if spec = strings.TrimSpace(spec); spec == "" {
			continue
		}
		s, err := newSlot(spec, *workerThreads)
		if err != nil {
			fmt.Fprintln(os.Stderr, "controlplane:", err)
			os.Exit(1)
		}
		ws = append(ws, s)
		total += s.Threads
	}
	if len(ws) == 0 {
		fmt.Fprintln(os.Stderr, "controlplane: --workers is required")
		os.Exit(1)
	}
	if *inflight <= 0 {
		*inflight = total
	}
	data := sim.NewEngine(1, "") // used only as the generated-dataset cache
	bars := func(sp jobs.Spec) (sim.Bars, error) {
		d, err := data.Dataset(sp.Dataset, sp.Bars)
		if err != nil {
			return sim.Bars{}, err
		}
		return sim.Bars{High: d.High, Low: d.Low, Close: d.Close, Volume: d.Volume}, nil
	}
	var shm *shmFile
	if *shmPath != "" {
		shm = &shmFile{path: *shmPath}
		shm.cond = sync.NewCond(&shm.mu)
	}

	h := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		reply := func(code int, body []byte) {
			w.Header().Set("Content-Type", "application/json")
			w.Header().Set("Content-Length", strconv.Itoa(len(body)))
			w.WriteHeader(code)
			w.Write(body)
		}
		errBody := func(msg string) []byte { b, _ := json.Marshal(map[string]string{"error": msg}); return b }
		if r.URL.Path == "/health" && r.Method == http.MethodGet {
			reply(200, []byte(`{"status":"ok"}`))
			return
		}
		if r.URL.Path != "/jobs" || r.Method != http.MethodPost {
			reply(404, errBody("not found"))
			return
		}
		body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 1<<20))
		if err != nil {
			reply(400, errBody(err.Error()))
			return
		}
		sp, msg := jobs.ParseSpec(body)
		if msg != "" {
			reply(400, errBody(msg))
			return
		}
		var ship *sim.Bars
		if sp.ShipData {
			b, err := bars(sp)
			if err != nil {
				reply(500, errBody(err.Error()))
				return
			}
			ship = &b
		} else if shm != nil {
			release, err := shm.acquire(fmt.Sprintf("%s/%d", sp.Dataset, sp.Bars), func() (sim.Bars, error) { return bars(sp) })
			if err != nil {
				reply(500, errBody(err.Error()))
				return
			}
			defer release()
		}
		out, err := jobs.Run(sp, ws, *inflight, time.Duration(*timeoutMs)*time.Millisecond, ship)
		if err != nil {
			reply(502, errBody(err.Error()))
			return
		}
		reply(200, out)
	})
	ln, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", *port))
	if err != nil {
		fmt.Fprintln(os.Stderr, "controlplane:", err)
		os.Exit(1)
	}
	fmt.Printf("READY %d\n", *port)
	fmt.Fprintln(os.Stderr, "controlplane:", http.Serve(ln, h))
	os.Exit(1)
}
