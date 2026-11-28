// httpserver: SPEC §5.1 HTTP API on net/http + encoding/json.
//
// --threads T sets GOMAXPROCS (net/http runs one goroutine per connection; T bounds the number of
// OS threads executing Go code). Routing is a single handler switching on method+path so that
// anything not listed in the spec (including a wrong method on a known path) is a 404.
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"unicode/utf8"

	"tlbench/internal/jobs"
	"tlbench/internal/kernel"
	"tlbench/internal/sim"
)

const nBars = 10000

type mdBar struct {
	I int     `json:"i"`
	O float64 `json:"o"`
	H float64 `json:"h"`
	L float64 `json:"l"`
	C float64 `json:"c"`
	V uint32  `json:"v"`
}

type mdResp struct {
	Symbol string  `json:"symbol"`
	Count  int     `json:"count"`
	Bars   []mdBar `json:"bars"`
}

type strategyReq struct {
	Name      *string  `json:"name"`
	Fast      *int64   `json:"fast"`
	Slow      *int64   `json:"slow"`
	Threshold *float64 `json:"threshold"`
}

type strategy struct {
	ID        int64
	Name      string
	Fast      int64
	Slow      int64
	Threshold float64
}

type backtestReq struct {
	Fast      *int64   `json:"fast"`
	Slow      *int64   `json:"slow"`
	Threshold *float64 `json:"threshold"`
	Bars      *int64   `json:"bars"`
}

type backtestResp struct {
	Trades      int     `json:"trades"`
	Wins        int     `json:"wins"`
	Losses      int     `json:"losses"`
	FinalEquity float64 `json:"final_equity"`
	MaxDD       float64 `json:"max_dd"`
}

type orderReq struct {
	Symbol     *string         `json:"symbol"`
	Side       *string         `json:"side"`
	Qty        *int64          `json:"qty"`
	Type       *string         `json:"type"`
	LimitPrice json.RawMessage `json:"limit_price"` // decoded only for limit orders; ignored for market
}

type orderResp struct {
	OrderID   int64    `json:"order_id"`
	Status    string   `json:"status"`
	FillPrice *float64 `json:"fill_price"`
	Fee       *float64 `json:"fee"`
	Position  int64    `json:"position"`
}

type server struct {
	data *kernel.Dataset
	bars []mdBar

	stratMu  sync.Mutex
	strats   map[int64]strategy
	stratSeq atomic.Int64

	jobSlots []*jobs.Slot // one in-process sim.Engine with --threads job slots (POST /jobs, SPEC §6.3)
	threads  int

	posMu     sync.Mutex
	positions map[string]int64
	orderSeq  atomic.Int64
}

var healthBody = []byte(`{"status":"ok"}`)

func writeJSON(w http.ResponseWriter, code int, body []byte) {
	h := w.Header()
	h["Content-Type"] = []string{"application/json"}
	h["Content-Length"] = []string{strconv.Itoa(len(body))}
	w.WriteHeader(code)
	w.Write(body)
}

func writeObj(w http.ResponseWriter, code int, v any) {
	b, err := json.Marshal(v)
	if err != nil {
		writeJSON(w, 500, []byte(`{"error":"encode"}`))
		return
	}
	writeJSON(w, code, b)
}

func badRequest(w http.ResponseWriter, msg string) {
	b, _ := json.Marshal(map[string]string{"error": msg})
	writeJSON(w, 400, b)
}

var notFound = []byte(`{"error":"not found"}`)

// decodeBody reads the whole body and unmarshals it; wrong JSON types and malformed JSON are errors.
func decodeBody(r *http.Request, w http.ResponseWriter, v any) error {
	b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 1<<20))
	if err != nil {
		return err
	}
	return json.Unmarshal(b, v)
}

// validParams checks fast/slow/threshold per §5.1 (shared by /strategies and /backtest).
func validParams(fast, slow *int64, th *float64) string {
	if fast == nil || slow == nil || th == nil {
		return "missing field"
	}
	if *fast < 2 || *fast > 500 {
		return "fast out of range"
	}
	if *slow <= *fast || *slow > 1000 {
		return "slow out of range"
	}
	if !(*th >= 0 && *th <= 0.1) {
		return "threshold out of range"
	}
	return ""
}

func (s *server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	switch r.URL.Path {
	case "/health":
		if r.Method == http.MethodGet {
			writeJSON(w, 200, healthBody)
			return
		}
	case "/marketdata":
		if r.Method == http.MethodGet {
			s.marketdata(w, r)
			return
		}
	case "/strategies":
		if r.Method == http.MethodPost {
			s.strategies(w, r)
			return
		}
	case "/backtest":
		if r.Method == http.MethodPost {
			s.backtest(w, r)
			return
		}
	case "/jobs":
		if r.Method == http.MethodPost {
			s.jobs(w, r)
			return
		}
	case "/orders":
		if r.Method == http.MethodPost {
			s.orders(w, r)
			return
		}
	}
	writeJSON(w, 404, notFound)
}

func (s *server) marketdata(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	sym := q.Get("symbol")
	if sym == "" {
		badRequest(w, "symbol required")
		return
	}
	ns := q.Get("n")
	n, err := strconv.Atoi(ns)
	if err != nil || n < 1 || n > nBars || ns[0] == '+' {
		badRequest(w, "n must be an integer in 1..10000")
		return
	}
	writeObj(w, 200, mdResp{Symbol: sym, Count: n, Bars: s.bars[:n]})
}

func (s *server) strategies(w http.ResponseWriter, r *http.Request) {
	var req strategyReq
	if err := decodeBody(r, w, &req); err != nil {
		badRequest(w, "invalid JSON: "+err.Error())
		return
	}
	if req.Name == nil {
		badRequest(w, "missing field name")
		return
	}
	if n := utf8.RuneCountInString(*req.Name); n < 1 || n > 64 {
		badRequest(w, "name length must be 1..64")
		return
	}
	if msg := validParams(req.Fast, req.Slow, req.Threshold); msg != "" {
		badRequest(w, msg)
		return
	}
	id := s.stratSeq.Add(1)
	s.stratMu.Lock()
	s.strats[id] = strategy{ID: id, Name: *req.Name, Fast: *req.Fast, Slow: *req.Slow, Threshold: *req.Threshold}
	s.stratMu.Unlock()
	writeObj(w, 201, struct {
		ID     int64  `json:"id"`
		Name   string `json:"name"`
		Status string `json:"status"`
	}{id, *req.Name, "accepted"})
}

func (s *server) backtest(w http.ResponseWriter, r *http.Request) {
	var req backtestReq
	if err := decodeBody(r, w, &req); err != nil {
		badRequest(w, "invalid JSON: "+err.Error())
		return
	}
	if msg := validParams(req.Fast, req.Slow, req.Threshold); msg != "" {
		badRequest(w, msg)
		return
	}
	if req.Bars == nil || *req.Bars < 100 || *req.Bars > nBars {
		badRequest(w, "bars must be an integer in 100..10000")
		return
	}
	n := int(*req.Bars)
	d := s.data
	res := kernel.Simulate(int(*req.Fast), int(*req.Slow), *req.Threshold, d.High[:n], d.Low[:n], d.Close[:n], d.Volume[:n])
	writeObj(w, 200, backtestResp{res.Trades, res.Wins, res.Losses, res.FinalEquity, res.MaxDD})
}

// jobs computes in-process: tasks of `chunk` strategies run on up to --threads goroutines at once
// (the engine's semaphore also caps concurrent requests at --threads tasks in total). ship_data is
// accepted but irrelevant: the dataset is generated once per (dataset, bars) and shared read-only.
func (s *server) jobs(w http.ResponseWriter, r *http.Request) {
	b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 1<<20))
	if err != nil {
		badRequest(w, err.Error())
		return
	}
	sp, msg := jobs.ParseSpec(b)
	if msg != "" {
		badRequest(w, msg)
		return
	}
	out, err := jobs.Run(sp, s.jobSlots, s.threads, 0, nil)
	if err != nil {
		writeObj(w, 500, map[string]string{"error": err.Error()})
		return
	}
	writeJSON(w, 200, out)
}

func (s *server) orders(w http.ResponseWriter, r *http.Request) {
	var req orderReq
	if err := decodeBody(r, w, &req); err != nil {
		badRequest(w, "invalid JSON: "+err.Error())
		return
	}
	if req.Symbol == nil || req.Side == nil || req.Qty == nil || req.Type == nil {
		badRequest(w, "missing field")
		return
	}
	if *req.Symbol == "" {
		badRequest(w, "symbol must be non-empty")
		return
	}
	buy := *req.Side == "buy"
	if !buy && *req.Side != "sell" {
		badRequest(w, "side must be buy or sell")
		return
	}
	if *req.Qty < 1 || *req.Qty > 1000000 {
		badRequest(w, "qty out of range")
		return
	}
	limit := *req.Type == "limit"
	if !limit && *req.Type != "market" {
		badRequest(w, "type must be market or limit")
		return
	}
	var lp float64
	if limit {
		var p *float64
		if len(req.LimitPrice) == 0 || json.Unmarshal(req.LimitPrice, &p) != nil || p == nil {
			badRequest(w, "limit_price (number) required for limit orders")
			return
		}
		lp = *p
	}
	mark := s.data.Close[nBars-1]
	var fill float64
	if buy {
		fill = float64(mark * (1.0 + kernel.SLIP))
	} else {
		fill = float64(mark * (1.0 - kernel.SLIP))
	}
	filled := true
	if limit {
		if (buy && lp < fill) || (!buy && lp > fill) {
			filled = false
		}
	}
	resp := orderResp{OrderID: s.orderSeq.Add(1)}
	s.posMu.Lock()
	if filled {
		if buy {
			s.positions[*req.Symbol] += *req.Qty
		} else {
			s.positions[*req.Symbol] -= *req.Qty
		}
	}
	resp.Position = s.positions[*req.Symbol]
	s.posMu.Unlock()
	if filled {
		fee := float64(float64(float64(*req.Qty)*fill) * kernel.FEE)
		resp.Status = "filled"
		resp.FillPrice = &fill
		resp.Fee = &fee
	} else {
		resp.Status = "resting"
	}
	writeObj(w, 200, resp)
}

func main() {
	port := flag.Int("port", 8104, "listen port")
	threads := flag.Int("threads", runtime.NumCPU(), "GOMAXPROCS")
	flag.Parse()
	if *threads < 1 {
		fmt.Fprintln(os.Stderr, "--threads must be >= 1")
		os.Exit(1)
	}
	runtime.GOMAXPROCS(*threads)

	d, _ := kernel.GenDataset("default", nBars)
	s := &server{data: d, strats: map[int64]strategy{}, positions: map[string]int64{}, threads: *threads}
	s.jobSlots = []*jobs.Slot{{W: sim.NewEngine(*threads, ""), Name: "local", Threads: *threads}}
	s.bars = make([]mdBar, nBars)
	for i := range s.bars {
		s.bars[i] = mdBar{i, d.Open[i], d.High[i], d.Low[i], d.Close[i], d.Volume[i]}
	}

	ln, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", *port))
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Printf("READY %d\n", *port)
	srv := &http.Server{Handler: s}
	if err := srv.Serve(ln); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
