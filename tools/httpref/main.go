// httpref: minimal reference implementation of SPEC.md §5.1 (httpserver) in Go net/http.
//
//	httpref [--port 8199] [--threads T]
//
// Validation choices where SPEC §5.1 is ambiguous:
//   - "int" fields must be JSON integer literals (no fraction/exponent): 5 ok, 5.0 / 5.5 / "5" / true -> 400.
//   - "number" fields accept any JSON number literal (integers included).
//   - string length is counted in Unicode code points.
//   - unknown extra fields are ignored; body must be a single JSON object.
//   - limit_price is required for type=limit; for type=market it is ignored if present.
//   - symbol (marketdata and orders) must be a non-empty string.
package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"
)

const (
	FEE   = 0.0005
	SLIP  = 0.0002
	CASH0 = 100000.0
	NBARS = 10000
)

var ds *dataset

// ---------------------------------------------------------------------------
// §2.4 kernel with explicit params, run on the first `bars` bars.
// Every product is wrapped in float64() to forbid FMA contraction.

type btResult struct {
	Trades, Wins, Losses int64
	FinalEquity, MaxDD   float64
}

func backtest(fast, slow int64, th float64, bars int) btResult {
	high, low, close, volume := ds.H[:bars], ds.L[:bars], ds.C[:bars], ds.V[:bars]
	af := 2.0 / (float64(fast) + 1.0)
	as := 2.0 / (float64(slow) + 1.0)
	emaF, emaS := close[0], close[0]
	rngEma := high[0] - low[0]
	cash := CASH0
	var qty int64
	entryCost := 0.0
	last := close[0]
	peak := CASH0
	maxDD := 0.0
	var trades, wins, losses int64
	sell := func(px float64) {
		fill := float64(px * (1.0 - SLIP))
		proceeds := float64(float64(qty) * fill)
		fee := float64(proceeds * FEE)
		cash = (cash + proceeds) - fee
		pnl := (proceeds - fee) - entryCost
		if pnl > 0 {
			wins++
		} else {
			losses++
		}
		qty = 0
		trades++
	}
	for i := 1; i < bars; i++ {
		c := close[i]
		if c != c {
			continue
		}
		emaF = emaF + float64(af*(c-emaF))
		emaS = emaS + float64(as*(c-emaS))
		rngEma = rngEma + float64(as*((high[i]-low[i])-rngEma))
		last = c
		if int64(i) >= slow {
			diff := (emaF - emaS) / emaS
			if qty == 0 {
				if diff > th && volume[i] > 0 && (rngEma/c) < 0.02 {
					fill := float64(c * (1.0 + SLIP))
					q := int64(math.Floor(float64(cash*0.95) / float64(fill*(1.0+FEE))))
					if q > 0 {
						cost := float64(float64(q) * fill)
						fee := float64(cost * FEE)
						cash = (cash - cost) - fee
						qty = q
						entryCost = cost + fee
						trades++
					}
				}
			} else if diff < -th {
				sell(c)
			}
		}
		equity := cash + float64(float64(qty)*c)
		if equity > peak {
			peak = equity
		}
		dd := (peak - equity) / peak
		if dd > maxDD {
			maxDD = dd
		}
	}
	if qty > 0 {
		sell(last)
	}
	return btResult{trades, wins, losses, cash, maxDD}
}

// ---------------------------------------------------------------------------
// JSON helpers

type obj map[string]json.RawMessage

func parseObj(r *http.Request) (obj, error) {
	body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		return nil, err
	}
	t := bytes.TrimSpace(body)
	if len(t) == 0 || t[0] != '{' {
		return nil, errors.New("body must be a JSON object")
	}
	var o obj
	if err := json.Unmarshal(t, &o); err != nil {
		return nil, fmt.Errorf("malformed JSON: %v", err)
	}
	return o, nil
}

func (o obj) intField(k string, lo, hi int64) (int64, error) {
	raw, ok := o[k]
	if !ok {
		return 0, fmt.Errorf("missing field %s", k)
	}
	s := string(bytes.TrimSpace(raw))
	if s == "" || strings.ContainsAny(s, ".eE\"tfn[{") {
		return 0, fmt.Errorf("%s must be an integer", k)
	}
	v, err := strconv.ParseInt(s, 10, 64)
	if err != nil {
		return 0, fmt.Errorf("%s must be an integer", k)
	}
	if v < lo || v > hi {
		return 0, fmt.Errorf("%s out of range [%d,%d]", k, lo, hi)
	}
	return v, nil
}

func (o obj) numField(k string) (float64, error) {
	raw, ok := o[k]
	if !ok {
		return 0, fmt.Errorf("missing field %s", k)
	}
	s := bytes.TrimSpace(raw)
	if len(s) == 0 || !(s[0] == '-' || (s[0] >= '0' && s[0] <= '9')) {
		return 0, fmt.Errorf("%s must be a number", k)
	}
	var f float64
	if err := json.Unmarshal(s, &f); err != nil {
		return 0, fmt.Errorf("%s must be a number", k)
	}
	return f, nil
}

func (o obj) strField(k string) (string, error) {
	raw, ok := o[k]
	if !ok {
		return "", fmt.Errorf("missing field %s", k)
	}
	s := bytes.TrimSpace(raw)
	if len(s) == 0 || s[0] != '"' {
		return "", fmt.Errorf("%s must be a string", k)
	}
	var v string
	if err := json.Unmarshal(s, &v); err != nil {
		return "", fmt.Errorf("%s must be a string", k)
	}
	return v, nil
}

func writeJSON(w http.ResponseWriter, code int, body []byte) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Content-Length", strconv.Itoa(len(body)))
	w.WriteHeader(code)
	w.Write(body)
}

func writeErr(w http.ResponseWriter, code int, msg string) {
	b, _ := json.Marshal(map[string]string{"error": msg})
	writeJSON(w, code, b)
}

func appendFloat(b []byte, f float64) []byte {
	abs := math.Abs(f)
	c := byte('f')
	if abs != 0 && (abs < 1e-6 || abs >= 1e21) {
		c = 'e'
	}
	return strconv.AppendFloat(b, f, c, -1, 64)
}

// ---------------------------------------------------------------------------
// handlers

type server struct {
	stratID  atomic.Int64
	orderID  atomic.Int64
	stratMu  sync.RWMutex
	strats   map[int64]strategy
	posMu    sync.Mutex
	position map[string]int64
}

type strategy struct {
	Name       string
	Fast, Slow int64
	Threshold  float64
}

func validateStrategyParams(o obj) (fast, slow int64, th float64, err error) {
	if fast, err = o.intField("fast", 2, 500); err != nil {
		return
	}
	if slow, err = o.intField("slow", math.MinInt64, 1000); err != nil {
		return
	}
	if slow <= fast {
		err = errors.New("slow must be > fast")
		return
	}
	if th, err = o.numField("threshold"); err != nil {
		return
	}
	if !(th >= 0 && th <= 0.1) {
		err = errors.New("threshold out of range [0,0.1]")
	}
	return
}

func (s *server) health(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, 200, []byte(`{"status":"ok"}`))
}

func (s *server) marketdata(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	sym := q.Get("symbol")
	if sym == "" {
		writeErr(w, 400, "missing symbol")
		return
	}
	ns := q.Get("n")
	n, err := strconv.Atoi(ns)
	if err != nil || n < 1 || n > NBARS {
		writeErr(w, 400, "n must be an integer in [1,10000]")
		return
	}
	symJSON, _ := json.Marshal(sym)
	b := make([]byte, 0, 64+n*110)
	b = append(b, `{"symbol":`...)
	b = append(b, symJSON...)
	b = append(b, `,"count":`...)
	b = strconv.AppendInt(b, int64(n), 10)
	b = append(b, `,"bars":[`...)
	for i := 0; i < n; i++ {
		if i > 0 {
			b = append(b, ',')
		}
		b = append(b, `{"i":`...)
		b = strconv.AppendInt(b, int64(i), 10)
		b = append(b, `,"o":`...)
		b = appendFloat(b, ds.O[i])
		b = append(b, `,"h":`...)
		b = appendFloat(b, ds.H[i])
		b = append(b, `,"l":`...)
		b = appendFloat(b, ds.L[i])
		b = append(b, `,"c":`...)
		b = appendFloat(b, ds.C[i])
		b = append(b, `,"v":`...)
		b = strconv.AppendInt(b, ds.V[i], 10)
		b = append(b, '}')
	}
	b = append(b, "]}"...)
	writeJSON(w, 200, b)
}

func (s *server) postStrategy(w http.ResponseWriter, r *http.Request) {
	o, err := parseObj(r)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	name, err := o.strField("name")
	if err == nil {
		if n := utf8.RuneCountInString(name); n < 1 || n > 64 {
			err = errors.New("name length must be 1..64")
		}
	}
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	fast, slow, th, err := validateStrategyParams(o)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	id := s.stratID.Add(1)
	s.stratMu.Lock()
	s.strats[id] = strategy{name, fast, slow, th}
	s.stratMu.Unlock()
	b, _ := json.Marshal(struct {
		ID     int64  `json:"id"`
		Name   string `json:"name"`
		Status string `json:"status"`
	}{id, name, "accepted"})
	writeJSON(w, 201, b)
}

func (s *server) postBacktest(w http.ResponseWriter, r *http.Request) {
	o, err := parseObj(r)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	fast, slow, th, err := validateStrategyParams(o)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	bars, err := o.intField("bars", 100, NBARS)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	res := backtest(fast, slow, th, int(bars))
	b := make([]byte, 0, 128)
	b = append(b, `{"trades":`...)
	b = strconv.AppendInt(b, res.Trades, 10)
	b = append(b, `,"wins":`...)
	b = strconv.AppendInt(b, res.Wins, 10)
	b = append(b, `,"losses":`...)
	b = strconv.AppendInt(b, res.Losses, 10)
	b = append(b, `,"final_equity":`...)
	b = appendFloat(b, res.FinalEquity)
	b = append(b, `,"max_dd":`...)
	b = appendFloat(b, res.MaxDD)
	b = append(b, '}')
	writeJSON(w, 200, b)
}

func (s *server) postOrder(w http.ResponseWriter, r *http.Request) {
	o, err := parseObj(r)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	sym, err := o.strField("symbol")
	if err == nil && sym == "" {
		err = errors.New("symbol must be non-empty")
	}
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	side, err := o.strField("side")
	if err == nil && side != "buy" && side != "sell" {
		err = errors.New(`side must be "buy" or "sell"`)
	}
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	qty, err := o.intField("qty", 1, 1000000)
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	typ, err := o.strField("type")
	if err == nil && typ != "market" && typ != "limit" {
		err = errors.New(`type must be "market" or "limit"`)
	}
	if err != nil {
		writeErr(w, 400, err.Error())
		return
	}
	var limit float64
	if typ == "limit" {
		if limit, err = o.numField("limit_price"); err != nil {
			writeErr(w, 400, err.Error())
			return
		}
	}
	mark := ds.C[NBARS-1]
	var fill float64
	if side == "buy" {
		fill = float64(mark * (1.0 + SLIP))
	} else {
		fill = float64(mark * (1.0 - SLIP))
	}
	filled := true
	if typ == "limit" && ((side == "buy" && limit < fill) || (side == "sell" && limit > fill)) {
		filled = false
	}
	id := s.orderID.Add(1)
	var pos int64
	s.posMu.Lock()
	if filled {
		if side == "buy" {
			s.position[sym] += qty
		} else {
			s.position[sym] -= qty
		}
	}
	pos = s.position[sym]
	s.posMu.Unlock()
	b := make([]byte, 0, 128)
	b = append(b, `{"order_id":`...)
	b = strconv.AppendInt(b, id, 10)
	if filled {
		fee := float64(float64(float64(qty)*fill) * FEE)
		b = append(b, `,"status":"filled","fill_price":`...)
		b = appendFloat(b, fill)
		b = append(b, `,"fee":`...)
		b = appendFloat(b, fee)
	} else {
		b = append(b, `,"status":"resting","fill_price":null,"fee":null`...)
	}
	b = append(b, `,"position":`...)
	b = strconv.AppendInt(b, pos, 10)
	b = append(b, '}')
	writeJSON(w, 200, b)
}

func main() {
	port := flag.Int("port", 8199, "listen port")
	threads := flag.Int("threads", runtime.NumCPU(), "GOMAXPROCS")
	flag.Parse()
	runtime.GOMAXPROCS(*threads)
	ds = genDefault(NBARS)
	s := &server{strats: map[int64]strategy{}, position: map[string]int64{}}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /health", s.health)
	mux.HandleFunc("GET /marketdata", s.marketdata)
	mux.HandleFunc("POST /strategies", s.postStrategy)
	mux.HandleFunc("POST /backtest", s.postBacktest)
	mux.HandleFunc("POST /orders", s.postOrder)
	ln, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", *port))
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	// Everything not matched above (unknown path, or wrong method on a known path) -> 404.
	root := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if _, pat := mux.Handler(r); pat == "" {
			writeErr(w, 404, "not found")
			return
		}
		mux.ServeHTTP(w, r)
	})
	fmt.Printf("READY %d\n", *port)
	srv := &http.Server{Handler: root, ReadHeaderTimeout: 10 * time.Second, IdleTimeout: 120 * time.Second}
	if err := srv.Serve(ln); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
