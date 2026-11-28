// wsload: WebSocket load client for SPEC.md §5.2 (wsserver).
//
//	wsload --url ws://127.0.0.1:8204/ws --clients 1000 --duration 20s --ramp 5s \
//	       --slow-fraction 0.1 --slow-delay-ms 50 --out result.json
//	wsload --check --url ws://127.0.0.1:8204/ws
//
// Limits (macOS, single client IP 127.0.0.1 -> single server ip:port): every
// connection needs a distinct ephemeral source port, and the default range is
// net.inet.ip.portrange.first..last = 49152..65535, so ~16,000 concurrent
// connections is the hard ceiling (lower if TIME_WAIT sockets linger from a
// previous run). macOS cannot use several 127.0.0.x source addresses without
// adding loopback aliases (ifconfig lo0 alias, needs root), so we do not try.
// kern.ipc.somaxconn (default 128) caps the server's listen backlog; use a
// --ramp long enough that the server can accept connections as they arrive.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"net/url"
	"os"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	hdr "github.com/HdrHistogram/hdrhistogram-go"
	"github.com/coder/websocket"
)

type config struct {
	url         string
	clients     int
	duration    time.Duration
	ramp        time.Duration
	slowFrac    float64
	slowDelay   time.Duration
	out         string
	check       bool
	validate    bool
	dialTimeout time.Duration
	quiet       bool
}

// ---------------------------------------------------------------------------
// latency histograms: sharded so 10k goroutines do not fight over one lock.

const histMax = 600_000_000 // 600 s in µs

type shardedHist struct {
	shards []struct {
		mu sync.Mutex
		h  *hdr.Histogram
	}
}

func newShardedHist(n int) *shardedHist {
	s := &shardedHist{shards: make([]struct {
		mu sync.Mutex
		h  *hdr.Histogram
	}, n)}
	for i := range s.shards {
		s.shards[i].h = hdr.New(1, histMax, 3)
	}
	return s
}

func (s *shardedHist) flush(id int, vals []int64) {
	sh := &s.shards[id%len(s.shards)]
	sh.mu.Lock()
	for _, v := range vals {
		if v < 1 {
			v = 1
		}
		if v > histMax {
			v = histMax
		}
		_ = sh.h.RecordValue(v)
	}
	sh.mu.Unlock()
}

func (s *shardedHist) merged() *hdr.Histogram {
	m := hdr.New(1, histMax, 3)
	for i := range s.shards {
		s.shards[i].mu.Lock()
		m.Merge(s.shards[i].h)
		s.shards[i].mu.Unlock()
	}
	return m
}

// ---------------------------------------------------------------------------

type clientStats struct {
	id         int
	slow       bool
	connected  bool
	connErr    string
	disconnect string // non-empty if the connection ended before the window end

	firstSeq    int64
	lastSeq     int64 // highest seq seen
	recvTotal   int64 // all messages over the connection lifetime
	recvWindow  int64 // messages inside the measurement window
	gapsTotal   int64 // missing seqs (lifetime, after the first received seq)
	gapsWindow  int64 // missing seqs detected by messages inside the window
	outOfOrder  int64 // seq < lastSeq
	duplicates  int64 // seq == lastSeq
	parseErrors int64
	nonText     int64
	negLatency  int64
	firstErr    string
}

var ()

// fast field extraction: finds `"key":<int>` in a small JSON object.
func findInt(b []byte, key []byte) (int64, bool) {
	i := bytes.Index(b, key)
	if i < 0 {
		return 0, false
	}
	j := i + len(key)
	for j < len(b) && (b[j] == ' ' || b[j] == '\t' || b[j] == '\n' || b[j] == '\r') {
		j++
	}
	if j >= len(b) || b[j] != ':' {
		return 0, false
	}
	j++
	for j < len(b) && (b[j] == ' ' || b[j] == '\t' || b[j] == '\n' || b[j] == '\r') {
		j++
	}
	neg := false
	if j < len(b) && b[j] == '-' {
		neg = true
		j++
	}
	start := j
	var v int64
	for j < len(b) && b[j] >= '0' && b[j] <= '9' {
		v = v*10 + int64(b[j]-'0')
		j++
	}
	if j == start {
		return 0, false
	}
	// reject floats like 1.5 / 1e3 for integer fields
	if j < len(b) && (b[j] == '.' || b[j] == 'e' || b[j] == 'E') {
		return 0, false
	}
	if neg {
		v = -v
	}
	return v, true
}

var (
	keySeq = []byte(`"seq"`)
	keyTs  = []byte(`"ts"`)
)

type tick struct {
	Seq *int64   `json:"seq"`
	Ts  *int64   `json:"ts"`
	Sym *string  `json:"sym"`
	Px  *float64 `json:"px"`
	Qty *int64   `json:"qty"`
}

func parseFull(b []byte) (seq, ts int64, ok bool) {
	var t tick
	if err := json.Unmarshal(b, &t); err != nil {
		return 0, 0, false
	}
	if t.Seq == nil || t.Ts == nil || t.Sym == nil || t.Px == nil || t.Qty == nil {
		return 0, 0, false
	}
	return *t.Seq, *t.Ts, true
}

func httpBase(wsURL string) (string, error) {
	u, err := url.Parse(wsURL)
	if err != nil {
		return "", err
	}
	scheme := "http"
	if u.Scheme == "wss" {
		scheme = "https"
	}
	return scheme + "://" + u.Host, nil
}

func getStats(base string) map[string]any {
	c := http.Client{Timeout: 3 * time.Second}
	resp, err := c.Get(base + "/stats")
	if err != nil {
		return map[string]any{"error": err.Error()}
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(resp.Body)
	m := map[string]any{}
	dec := json.NewDecoder(bytes.NewReader(body))
	dec.UseNumber()
	if err := dec.Decode(&m); err != nil {
		return map[string]any{"error": "bad json: " + err.Error(), "status": resp.StatusCode}
	}
	out := map[string]any{}
	for k, v := range m {
		if n, ok := v.(json.Number); ok {
			if i, err := n.Int64(); err == nil {
				out[k] = i
				continue
			}
			f, _ := n.Float64()
			out[k] = f
			continue
		}
		out[k] = v
	}
	return out
}

func statDelta(a, b map[string]any) map[string]any {
	d := map[string]any{}
	for k, bv := range b {
		bi, ok1 := bv.(int64)
		ai, ok2 := a[k].(int64)
		if ok1 && ok2 {
			d[k] = bi - ai
		}
	}
	return d
}

func raiseNofile() (uint64, uint64, string) {
	var rl syscall.Rlimit
	if err := syscall.Getrlimit(syscall.RLIMIT_NOFILE, &rl); err != nil {
		return 0, 0, err.Error()
	}
	want := rl.Max
	note := ""
	if runtime.GOOS == "darwin" {
		if v, err := syscall.SysctlUint32("kern.maxfilesperproc"); err == nil && uint64(v) < want {
			want = uint64(v)
		}
	}
	if rl.Cur < want {
		nl := syscall.Rlimit{Cur: want, Max: rl.Max}
		if err := syscall.Setrlimit(syscall.RLIMIT_NOFILE, &nl); err != nil {
			note = "setrlimit failed: " + err.Error()
		}
	}
	_ = syscall.Getrlimit(syscall.RLIMIT_NOFILE, &rl)
	return rl.Cur, rl.Max, note
}

func newDialOpts(timeout time.Duration) *websocket.DialOptions {
	tr := &http.Transport{
		DialContext:         (&net.Dialer{Timeout: timeout}).DialContext,
		DisableKeepAlives:   true,
		DisableCompression:  true,
		MaxIdleConnsPerHost: -1,
	}
	return &websocket.DialOptions{
		HTTPClient:      &http.Client{Transport: tr},
		CompressionMode: websocket.CompressionDisabled,
	}
}

// ---------------------------------------------------------------------------
// load mode

func runLoad(cfg config) int {
	nofileCur, nofileMax, nofileNote := raiseNofile()
	base, err := httpBase(cfg.url)
	if err != nil {
		fmt.Fprintln(os.Stderr, "bad url:", err)
		return 2
	}
	if cfg.clients > 16000 {
		fmt.Fprintln(os.Stderr, "warning: >16000 clients will exhaust the macOS ephemeral port range 49152-65535")
	}
	nSlow := int(math.Ceil(float64(cfg.clients) * cfg.slowFrac))
	if nSlow > cfg.clients {
		nSlow = cfg.clients
	}
	nShards := runtime.GOMAXPROCS(0) * 4
	fastH := newShardedHist(nShards)
	slowH := newShardedHist(nShards)

	statsPre := getStats(base)
	opts := newDialOpts(cfg.dialTimeout)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	t0 := time.Now()
	rampEnd := t0.Add(cfg.ramp)
	windowEnd := rampEnd.Add(cfg.duration)
	stats := make([]*clientStats, cfg.clients)
	var wg sync.WaitGroup
	var connected, connecting atomic.Int64

	for i := 0; i < cfg.clients; i++ {
		cs := &clientStats{id: i, slow: i < nSlow}
		stats[i] = cs
		var startAt time.Time
		if cfg.clients > 1 {
			startAt = t0.Add(time.Duration(int64(cfg.ramp) * int64(i) / int64(cfg.clients)))
		} else {
			startAt = t0
		}
		wg.Add(1)
		go func(cs *clientStats, startAt time.Time) {
			defer wg.Done()
			if d := time.Until(startAt); d > 0 {
				time.Sleep(d)
			}
			connecting.Add(1)
			dctx, dcancel := context.WithTimeout(ctx, cfg.dialTimeout)
			conn, _, err := websocket.Dial(dctx, cfg.url, opts)
			dcancel()
			if err != nil {
				cs.connErr = err.Error()
				return
			}
			cs.connected = true
			connected.Add(1)
			defer conn.CloseNow()
			conn.SetReadLimit(1 << 20)
			h := fastH
			if cs.slow {
				h = slowH
			}
			readLoop(ctx, conn, cs, h, rampEnd, windowEnd, cfg)
		}(cs, startAt)
	}

	// Snapshot server stats at window start and end.
	time.Sleep(time.Until(rampEnd))
	statsBefore := getStats(base)
	connAtWindowStart := connected.Load()
	if !cfg.quiet {
		fmt.Fprintf(os.Stderr, "wsload: ramp done, %d/%d connected, measuring %v\n", connAtWindowStart, cfg.clients, cfg.duration)
	}
	time.Sleep(time.Until(windowEnd))
	statsAfter := getStats(base)
	actualWindow := cfg.duration.Seconds()
	cancel()
	wg.Wait()
	time.Sleep(500 * time.Millisecond)
	statsFinal := getStats(base)

	// Aggregate.
	type group struct {
		clients, msgs, gaps, gapsTotal, ooo, dups, parseErr, nonText, neg int64
		minMsgs, maxMsgs                                                  int64
		backlog                                                           []int64
	}
	var fast, slow group
	fast.minMsgs, slow.minMsgs = math.MaxInt64, math.MaxInt64
	var connErrs, disconnects int64
	errSamples := map[string]int{}
	pubAfter, _ := statsAfter["published"].(int64)
	var total int64
	for _, cs := range stats {
		if !cs.connected {
			connErrs++
			errSamples[shortErr(cs.connErr)]++
			continue
		}
		if cs.disconnect != "" {
			disconnects++
			errSamples["disconnect: "+shortErr(cs.disconnect)]++
		}
		g := &fast
		if cs.slow {
			g = &slow
		}
		g.clients++
		g.msgs += cs.recvWindow
		g.gaps += cs.gapsWindow
		g.gapsTotal += cs.gapsTotal
		g.ooo += cs.outOfOrder
		g.dups += cs.duplicates
		g.parseErr += cs.parseErrors
		g.nonText += cs.nonText
		g.neg += cs.negLatency
		if cs.recvWindow < g.minMsgs {
			g.minMsgs = cs.recvWindow
		}
		if cs.recvWindow > g.maxMsgs {
			g.maxMsgs = cs.recvWindow
		}
		if pubAfter > 0 && cs.lastSeq > 0 {
			g.backlog = append(g.backlog, pubAfter-cs.lastSeq)
		}
		total += cs.recvWindow
	}
	mk := func(g group, h *hdr.Histogram) map[string]any {
		m := map[string]any{
			"clients":      g.clients,
			"count":        h.TotalCount(),
			"msgs":         g.msgs,
			"gaps":         g.gaps,
			"gaps_total":   g.gapsTotal,
			"out_of_order": g.ooo,
			"duplicates":   g.dups,
			"parse_errors": g.parseErr,
			"non_text":     g.nonText,
			"neg_latency":  g.neg,
		}
		if g.clients > 0 {
			m["min_client_msgs"] = g.minMsgs
			m["max_client_msgs"] = g.maxMsgs
			m["msgs_per_s"] = float64(g.msgs) / actualWindow
		}
		if h.TotalCount() > 0 {
			m["p50_us"] = h.ValueAtQuantile(50)
			m["p90_us"] = h.ValueAtQuantile(90)
			m["p95_us"] = h.ValueAtQuantile(95)
			m["p99_us"] = h.ValueAtQuantile(99)
			m["p999_us"] = h.ValueAtQuantile(99.9)
			m["max_us"] = h.Max()
			m["mean_us"] = h.Mean()
		} else {
			for _, k := range []string{"p50_us", "p90_us", "p95_us", "p99_us", "p999_us", "max_us", "mean_us"} {
				m[k] = nil
			}
		}
		if len(g.backlog) > 0 {
			sort.Slice(g.backlog, func(i, j int) bool { return g.backlog[i] < g.backlog[j] })
			var s int64
			for _, b := range g.backlog {
				s += b
			}
			m["backlog_seq_mean"] = float64(s) / float64(len(g.backlog))
			m["backlog_seq_max"] = g.backlog[len(g.backlog)-1]
		}
		return m
	}
	var ru syscall.Rusage
	_ = syscall.Getrusage(syscall.RUSAGE_SELF, &ru)
	cpu := float64(ru.Utime.Sec+ru.Stime.Sec) + float64(ru.Utime.Usec+ru.Stime.Usec)/1e6
	delta := statDelta(statsBefore, statsAfter)
	res := map[string]any{
		"tool":                        "wsload",
		"url":                         cfg.url,
		"clients_requested":           cfg.clients,
		"clients_connected":           connected.Load(),
		"clients_connected_at_window": connAtWindowStart,
		"slow_clients":                nSlow,
		"slow_delay_ms":               cfg.slowDelay.Milliseconds(),
		"connect_errors":              connErrs,
		"disconnects":                 disconnects,
		"error_samples":               errSamples,
		"ramp_s":                      cfg.ramp.Seconds(),
		"duration_s":                  actualWindow,
		"msgs_received_total":         total,
		"msgs_per_s":                  float64(total) / actualWindow,
		"fast":                        mk(fast, fastH.merged()),
		"slow":                        mk(slow, slowH.merged()),
		"server_stats_pre":            statsPre,
		"server_stats_before":         statsBefore,
		"server_stats_after":          statsAfter,
		"server_stats_delta":          delta,
		"server_stats_final":          statsFinal,
		"client_cpu_s":                cpu,
		"client_maxrss_bytes":         ru.Maxrss, // bytes on darwin
		"client_gomaxprocs":           runtime.GOMAXPROCS(0),
		"rlimit_nofile":               map[string]any{"cur": nofileCur, "max": nofileMax, "note": nofileNote},
	}
	if p, ok := delta["published"].(int64); ok && p > 0 && connAtWindowStart > 0 {
		res["server_ticks_per_s"] = float64(p) / actualWindow
		res["delivery_ratio"] = float64(total) / (float64(p) * float64(connAtWindowStart))
	}
	b, _ := json.MarshalIndent(res, "", "  ")
	if cfg.out != "" {
		if err := os.WriteFile(cfg.out, append(b, '\n'), 0o644); err != nil {
			fmt.Fprintln(os.Stderr, "write out:", err)
			return 2
		}
	} else {
		os.Stdout.Write(append(b, '\n'))
	}
	if !cfg.quiet {
		fm := res["fast"].(map[string]any)
		fmt.Fprintf(os.Stderr, "wsload: connected=%d/%d errs=%d disc=%d msgs/s=%.0f fast p50=%v p99=%v max=%v gaps=%v\n",
			connected.Load(), cfg.clients, connErrs, disconnects, res["msgs_per_s"], fm["p50_us"], fm["p99_us"], fm["max_us"], fm["gaps"])
	}
	if connected.Load() == 0 {
		return 1
	}
	return 0
}

func shortErr(s string) string {
	if len(s) > 120 {
		s = s[:120]
	}
	return s
}

func readLoop(ctx context.Context, conn *websocket.Conn, cs *clientStats, h *shardedHist,
	rampEnd, windowEnd time.Time, cfg config) {
	buf := make([]int64, 0, 256)
	defer func() {
		if len(buf) > 0 {
			h.flush(cs.id, buf)
		}
	}()
	var data bytes.Buffer
	for {
		typ, r, err := conn.Reader(ctx)
		if err != nil {
			if ctx.Err() == nil && time.Now().Before(windowEnd) {
				cs.disconnect = err.Error()
			}
			return
		}
		data.Reset()
		if _, err := data.ReadFrom(r); err != nil {
			if ctx.Err() == nil && time.Now().Before(windowEnd) {
				cs.disconnect = err.Error()
			}
			return
		}
		now := time.Now()
		nowUs := now.UnixMicro()
		inWin := !now.Before(rampEnd) && now.Before(windowEnd)
		cs.recvTotal++
		if typ != websocket.MessageText {
			cs.nonText++
		}
		b := data.Bytes()
		var seq, ts int64
		var ok bool
		if cfg.validate {
			seq, ts, ok = parseFull(b)
		} else {
			var ok2 bool
			seq, ok = findInt(b, keySeq)
			ts, ok2 = findInt(b, keyTs)
			ok = ok && ok2
		}
		if !ok {
			cs.parseErrors++
			if cs.firstErr == "" {
				cs.firstErr = string(b[:min(len(b), 200)])
			}
		} else {
			if cs.lastSeq == 0 {
				cs.firstSeq = seq
				cs.lastSeq = seq
			} else if seq > cs.lastSeq {
				if g := seq - cs.lastSeq - 1; g > 0 {
					cs.gapsTotal += g
					if inWin {
						cs.gapsWindow += g
					}
				}
				cs.lastSeq = seq
			} else if seq == cs.lastSeq {
				cs.duplicates++
			} else {
				cs.outOfOrder++
			}
			if inWin {
				cs.recvWindow++
				lat := nowUs - ts
				if lat < 0 {
					cs.negLatency++
					lat = 0
				}
				buf = append(buf, lat)
				if len(buf) == cap(buf) {
					h.flush(cs.id, buf)
					buf = buf[:0]
				}
			}
		}
		if cs.slow && cfg.slowDelay > 0 {
			select {
			case <-time.After(cfg.slowDelay):
			case <-ctx.Done():
				return
			}
		}
	}
}

// ---------------------------------------------------------------------------
// check mode: 3 clients, 2 s, strict schema validation.

type rawMsg struct {
	typ   websocket.MessageType
	data  []byte
	recvU int64
}

func runCheck(cfg config) int {
	raiseNofile()
	base, err := httpBase(cfg.url)
	if err != nil {
		fmt.Println("FAIL url:", err)
		return 1
	}
	const nClients = 3
	dur := 2 * time.Second
	ds := genDefault(10000)
	fails := 0
	pass := func(name, detail string) { fmt.Printf("PASS %s %s\n", name, detail) }
	fail := func(name, detail string) { fmt.Printf("FAIL %s %s\n", name, detail); fails++ }
	warn := func(name, detail string) { fmt.Printf("WARN %s %s\n", name, detail) }

	msgs := make([][]rawMsg, nClients)
	errs := make([]error, nClients)
	opts := newDialOpts(5 * time.Second)
	ctx, cancel := context.WithTimeout(context.Background(), dur)
	defer cancel()
	var wg sync.WaitGroup
	var statsDuring map[string]any
	for c := 0; c < nClients; c++ {
		wg.Add(1)
		go func(c int) {
			defer wg.Done()
			conn, _, err := websocket.Dial(ctx, cfg.url, opts)
			if err != nil {
				errs[c] = err
				return
			}
			defer conn.CloseNow()
			// Send a message: the server must ignore it (SPEC: client messages are ignored).
			_ = conn.Write(ctx, websocket.MessageText, []byte(`{"hello":"ignored"}`))
			for {
				typ, b, err := conn.Read(ctx)
				if err != nil {
					if ctx.Err() == nil {
						errs[c] = err
					}
					return
				}
				msgs[c] = append(msgs[c], rawMsg{typ, b, time.Now().UnixMicro()})
			}
		}(c)
	}
	wg.Add(1)
	go func() {
		defer wg.Done()
		time.Sleep(dur / 2)
		statsDuring = getStats(base)
	}()
	wg.Wait()
	time.Sleep(50 * time.Millisecond)

	for c := 0; c < nClients; c++ {
		if errs[c] != nil {
			fail("connect/read", fmt.Sprintf("client %d: %v", c, errs[c]))
		}
	}
	type parsed struct {
		seq, ts int64
		px      float64
		pxRaw   string
	}
	bySeq := map[int64]parsed{}
	schemaBad, pxBad, qtyBad, tsBad := 0, 0, 0, 0
	var firstBad string
	for c := 0; c < nClients; c++ {
		ms := msgs[c]
		if len(ms) == 0 {
			fail("messages_arrive", fmt.Sprintf("client %d received 0 messages in %v", c, dur))
			continue
		}
		pass("messages_arrive", fmt.Sprintf("client %d received %d messages (%.0f/s)", c, len(ms), float64(len(ms))/dur.Seconds()))
		if len(ms) < 20 {
			warn("rate", fmt.Sprintf("client %d: only %d messages in 2 s (default interval 10 ms -> ~200)", c, len(ms)))
		}
		var last int64
		nonInc, gaps, nonText := 0, int64(0), 0
		var lastTs int64
		for _, m := range ms {
			if m.typ != websocket.MessageText {
				nonText++
			}
			raw := map[string]json.RawMessage{}
			if err := json.Unmarshal(m.data, &raw); err != nil {
				schemaBad++
				if firstBad == "" {
					firstBad = "not a JSON object: " + string(m.data)
				}
				continue
			}
			missing := []string{}
			for _, k := range []string{"seq", "ts", "sym", "px", "qty"} {
				if _, ok := raw[k]; !ok {
					missing = append(missing, k)
				}
			}
			if len(raw) != 5 && len(missing) == 0 {
				keys := []string{}
				for k := range raw {
					keys = append(keys, k)
				}
				warn("schema_extra_keys", strings.Join(keys, ","))
			}
			if len(missing) > 0 {
				schemaBad++
				if firstBad == "" {
					firstBad = "missing " + strings.Join(missing, ",") + ": " + string(m.data)
				}
				continue
			}
			seq, e1 := strictInt(raw["seq"])
			ts, e2 := strictInt(raw["ts"])
			qty, e3 := strictInt(raw["qty"])
			var sym string
			e4 := json.Unmarshal(raw["sym"], &sym)
			var px float64
			e5 := json.Unmarshal(raw["px"], &px)
			if e5 == nil && strings.HasPrefix(strings.TrimSpace(string(raw["px"])), "\"") {
				e5 = errors.New("px is a string")
			}
			if e1 != nil || e2 != nil || e3 != nil || e4 != nil || e5 != nil || sym != "AAPL" || seq < 1 {
				schemaBad++
				if firstBad == "" {
					firstBad = fmt.Sprintf("bad types/values (%v %v %v %v %v sym=%q): %s", e1, e2, e3, e4, e5, sym, m.data)
				}
				continue
			}
			if px != ds.C[seq%10000] {
				pxBad++
				if firstBad == "" {
					firstBad = fmt.Sprintf("px mismatch seq=%d got %v want %v", seq, px, ds.C[seq%10000])
				}
			}
			if qty != 100+seq%900 {
				qtyBad++
				if firstBad == "" {
					firstBad = fmt.Sprintf("qty mismatch seq=%d got %d want %d", seq, qty, 100+seq%900)
				}
			}
			if ts > m.recvU+1000 || m.recvU-ts > 5_000_000 || ts < lastTs {
				tsBad++
				if firstBad == "" {
					firstBad = fmt.Sprintf("ts implausible: ts=%d recv=%d prev_ts=%d (must be wall-clock unix µs, non-decreasing)", ts, m.recvU, lastTs)
				}
			}
			lastTs = ts
			if last != 0 {
				if seq <= last {
					nonInc++
				} else if seq > last+1 {
					gaps += seq - last - 1
				}
			}
			if seq > last {
				last = seq
			}
			p := parsed{seq, ts, px, string(raw["px"])}
			if prev, ok := bySeq[seq]; ok {
				if prev.ts != ts || prev.px != px {
					fail("broadcast_consistency", fmt.Sprintf("seq %d differs between clients (ts %d vs %d)", seq, prev.ts, ts))
				}
			} else {
				bySeq[seq] = p
			}
		}
		if nonText > 0 {
			fail("text_frames", fmt.Sprintf("client %d: %d non-text frames", c, nonText))
		}
		if nonInc > 0 {
			fail("seq_increasing", fmt.Sprintf("client %d: %d non-increasing seqs", c, nonInc))
		} else {
			pass("seq_increasing", fmt.Sprintf("client %d: seq %d..%d", c, seqOf(ms[0].data), last))
		}
		if gaps > 0 {
			fail("no_gaps", fmt.Sprintf("client %d: %d missing seqs with only 3 fast clients", c, gaps))
		} else {
			pass("no_gaps", fmt.Sprintf("client %d", c))
		}
	}
	if schemaBad > 0 {
		fail("schema", fmt.Sprintf("%d bad messages; first: %s", schemaBad, firstBad))
	} else if pxBad > 0 || qtyBad > 0 || tsBad > 0 {
		fail("values", fmt.Sprintf("px_bad=%d qty_bad=%d ts_bad=%d; first: %s", pxBad, qtyBad, tsBad, firstBad))
	} else if len(bySeq) > 0 {
		pass("schema_and_values", "seq,ts(int µs),sym=AAPL,px=close[seq%10000] exact,qty=100+seq%900")
	}
	// /stats
	if statsDuring == nil {
		fail("stats", "no response")
	} else if e, ok := statsDuring["error"]; ok {
		fail("stats", fmt.Sprint(e))
	} else {
		bad := []string{}
		for _, k := range []string{"clients", "published", "sent", "dropped"} {
			v, ok := statsDuring[k].(int64)
			if !ok || v < 0 {
				bad = append(bad, k)
			}
		}
		if len(bad) > 0 {
			fail("stats_schema", fmt.Sprintf("missing/non-int: %v in %v", bad, statsDuring))
		} else if statsDuring["clients"].(int64) < nClients {
			fail("stats_clients", fmt.Sprintf("clients=%v while %d connected", statsDuring["clients"], nClients))
		} else {
			pass("stats", fmt.Sprint(statsDuring))
		}
	}
	if fails > 0 {
		fmt.Printf("FAIL (%d failed checks)\n", fails)
		return 1
	}
	fmt.Println("PASS")
	return 0
}

func strictInt(r json.RawMessage) (int64, error) {
	s := strings.TrimSpace(string(r))
	if s == "" || strings.ContainsAny(s, ".eE\"") {
		return 0, fmt.Errorf("not an integer: %s", s)
	}
	return strconv.ParseInt(s, 10, 64)
}

func seqOf(b []byte) int64 { v, _ := findInt(b, keySeq); return v }

func main() {
	var cfg config
	var slowMs int
	flag.StringVar(&cfg.url, "url", "ws://127.0.0.1:8299/ws", "WebSocket URL")
	flag.IntVar(&cfg.clients, "clients", 100, "number of connections")
	flag.DurationVar(&cfg.duration, "duration", 20*time.Second, "measurement window (after ramp)")
	flag.DurationVar(&cfg.ramp, "ramp", 5*time.Second, "connections are spread evenly over this period")
	flag.Float64Var(&cfg.slowFrac, "slow-fraction", 0, "fraction of clients (the first ceil(N*f)) that are slow")
	flag.IntVar(&slowMs, "slow-delay-ms", 50, "slow clients sleep this long after every message")
	flag.StringVar(&cfg.out, "out", "", "write result JSON here (default stdout)")
	flag.BoolVar(&cfg.check, "check", false, "conformance check: 3 clients for 2 s; prints PASS/FAIL")
	flag.BoolVar(&cfg.validate, "validate", false, "load mode: decode every message with encoding/json (slower)")
	flag.DurationVar(&cfg.dialTimeout, "dial-timeout", 15*time.Second, "per-connection dial+handshake timeout")
	flag.BoolVar(&cfg.quiet, "quiet", false, "no progress output on stderr")
	flag.Parse()
	cfg.slowDelay = time.Duration(slowMs) * time.Millisecond
	if cfg.check {
		os.Exit(runCheck(cfg))
	}
	os.Exit(runLoad(cfg))
}
