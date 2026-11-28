// wsref: minimal reference implementation of SPEC.md §5.2 (wsserver) in Go.
//
//	wsref [--port 8299] [--interval-ms 10] [--threads T]
//
// Design (the pattern every language should follow):
//   - one publisher goroutine; every interval it builds ONE tick, takes ts right
//     before serialising, serialises it ONCE, and offers the same []byte to every
//     client's bounded queue (cap 1024) with a non-blocking send. Full queue ->
//     the message is dropped for that client only (dropped++).
//   - one writer goroutine per client drains its queue to the socket; a slow
//     socket only blocks its own writer.
//   - client->server messages are read and discarded (CloseRead).
//
// /stats: clients = currently connected, published = ticks created,
// sent = messages written to a client socket successfully, dropped = queue-full drops.
package main

import (
	"context"
	"flag"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"github.com/coder/websocket"
)

const queueCap = 1024

type client struct {
	ch chan []byte
}

type hub struct {
	mu        sync.RWMutex
	clients   map[*client]struct{}
	published atomic.Int64
	sent      atomic.Int64
	dropped   atomic.Int64
	nclients  atomic.Int64
}

// appendJSONFloat formats like encoding/json: shortest round-trip text.
func appendJSONFloat(b []byte, f float64) []byte {
	abs := math.Abs(f)
	fmtc := byte('f')
	if abs != 0 && (abs < 1e-6 || abs >= 1e21) {
		fmtc = 'e'
	}
	return strconv.AppendFloat(b, f, fmtc, -1, 64)
}

func (h *hub) publish(ds *dataset, interval time.Duration) {
	t := time.NewTicker(interval)
	defer t.Stop()
	var seq int64
	buf := make([]byte, 0, 128)
	for range t.C {
		seq++
		ts := time.Now().UnixMicro()
		buf = buf[:0]
		buf = append(buf, `{"seq":`...)
		buf = strconv.AppendInt(buf, seq, 10)
		buf = append(buf, `,"ts":`...)
		buf = strconv.AppendInt(buf, ts, 10)
		buf = append(buf, `,"sym":"AAPL","px":`...)
		buf = appendJSONFloat(buf, ds.C[seq%10000])
		buf = append(buf, `,"qty":`...)
		buf = strconv.AppendInt(buf, 100+seq%900, 10)
		buf = append(buf, '}')
		msg := append([]byte(nil), buf...) // shared, immutable
		h.published.Add(1)
		var drops int64
		h.mu.RLock()
		for c := range h.clients {
			select {
			case c.ch <- msg:
			default:
				drops++
			}
		}
		h.mu.RUnlock()
		if drops > 0 {
			h.dropped.Add(drops)
		}
	}
}

func (h *hub) serveWS(w http.ResponseWriter, r *http.Request) {
	conn, err := websocket.Accept(w, r, &websocket.AcceptOptions{
		CompressionMode:    websocket.CompressionDisabled,
		InsecureSkipVerify: true,
	})
	if err != nil {
		return
	}
	defer conn.CloseNow()
	// Read and discard client messages (SPEC: they are ignored). This loop also
	// processes ping/close control frames; ctx ends when the peer goes away.
	// (coder/websocket's CloseRead would instead close on any data message.)
	ctx, cancel := context.WithCancel(r.Context())
	defer cancel()
	go func() {
		defer cancel()
		for {
			_, rd, err := conn.Reader(ctx)
			if err != nil {
				return
			}
			if _, err := io.Copy(io.Discard, rd); err != nil {
				return
			}
		}
	}()
	c := &client{ch: make(chan []byte, queueCap)}
	h.mu.Lock()
	h.clients[c] = struct{}{}
	h.mu.Unlock()
	h.nclients.Add(1)
	defer func() {
		h.mu.Lock()
		delete(h.clients, c)
		h.mu.Unlock()
		h.nclients.Add(-1)
	}()
	for {
		select {
		case <-ctx.Done():
			return
		case m := <-c.ch:
			if err := conn.Write(ctx, websocket.MessageText, m); err != nil {
				return
			}
			h.sent.Add(1)
		}
	}
}

func (h *hub) serveStats(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	fmt.Fprintf(w, `{"clients":%d,"published":%d,"sent":%d,"dropped":%d}`,
		h.nclients.Load(), h.published.Load(), h.sent.Load(), h.dropped.Load())
}

func main() {
	port := flag.Int("port", 8299, "listen port")
	intervalMs := flag.Int("interval-ms", 10, "tick interval in ms")
	threads := flag.Int("threads", runtime.NumCPU(), "GOMAXPROCS")
	flag.Parse()
	runtime.GOMAXPROCS(*threads)
	ds := genDefault(10000)
	h := &hub{clients: map[*client]struct{}{}}
	mux := http.NewServeMux()
	mux.HandleFunc("/ws", h.serveWS)
	mux.HandleFunc("GET /stats", h.serveStats)
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) { http.NotFound(w, r) })
	lc := net.ListenConfig{}
	ln, err := lc.Listen(context.Background(), "tcp", fmt.Sprintf("127.0.0.1:%d", *port))
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	go h.publish(ds, time.Duration(*intervalMs)*time.Millisecond)
	fmt.Printf("READY %d\n", *port)
	srv := &http.Server{Handler: mux, ReadHeaderTimeout: 10 * time.Second}
	if err := srv.Serve(ln); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
