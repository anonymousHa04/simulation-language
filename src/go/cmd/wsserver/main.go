// wsserver: SPEC §5.2 tick broadcaster on net/http + github.com/coder/websocket.
//
// One publisher goroutine (time.Ticker) serializes each tick once and offers the same []byte to
// every client's buffered channel (cap 1024) with a non-blocking select; a full queue drops the
// message for that client only. Each client has a writer goroutine draining its queue and a
// reader goroutine discarding anything the client sends. --threads T sets GOMAXPROCS.
package main

import (
	"context"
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
	"time"

	"github.com/coder/websocket"

	"tlbench/internal/kernel"
)

const queueCap = 1024

type client struct {
	ch chan []byte
}

type hub struct {
	mu      sync.RWMutex
	clients map[*client]struct{}

	published atomic.Int64
	sent      atomic.Int64
	dropped   atomic.Int64
}

func (h *hub) add(c *client) {
	h.mu.Lock()
	h.clients[c] = struct{}{}
	h.mu.Unlock()
}

func (h *hub) remove(c *client) {
	h.mu.Lock()
	delete(h.clients, c)
	h.mu.Unlock()
}

func (h *hub) broadcast(msg []byte) {
	h.mu.RLock()
	for c := range h.clients {
		select {
		case c.ch <- msg:
		default:
			h.dropped.Add(1)
		}
	}
	h.mu.RUnlock()
}

func (h *hub) publisher(closes []float64, interval time.Duration) {
	t := time.NewTicker(interval)
	defer t.Stop()
	var seq int64
	buf := make([]byte, 0, 128)
	for range t.C {
		seq++
		px := closes[seq%int64(len(closes))]
		qty := 100 + seq%900
		ts := time.Now().UnixMicro()
		buf = buf[:0]
		buf = append(buf, `{"seq":`...)
		buf = strconv.AppendInt(buf, seq, 10)
		buf = append(buf, `,"ts":`...)
		buf = strconv.AppendInt(buf, ts, 10)
		buf = append(buf, `,"sym":"AAPL","px":`...)
		buf = strconv.AppendFloat(buf, px, 'g', -1, 64) // shortest round-trip
		buf = append(buf, `,"qty":`...)
		buf = strconv.AppendInt(buf, qty, 10)
		buf = append(buf, '}')
		msg := make([]byte, len(buf)) // shared read-only by all client queues
		copy(msg, buf)
		h.published.Add(1)
		h.broadcast(msg)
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
	ctx, cancel := context.WithCancel(r.Context())
	defer cancel()
	c := &client{ch: make(chan []byte, queueCap)}
	h.add(c)
	defer h.remove(c)

	// reader: ignore client messages, detect close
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

	for {
		select {
		case <-ctx.Done():
			conn.CloseNow()
			return
		case msg := <-c.ch:
			if err := conn.Write(ctx, websocket.MessageText, msg); err != nil {
				conn.CloseNow()
				return
			}
			h.sent.Add(1)
		}
	}
}

func (h *hub) serveStats(w http.ResponseWriter, r *http.Request) {
	h.mu.RLock()
	n := len(h.clients)
	h.mu.RUnlock()
	body := fmt.Sprintf(`{"clients":%d,"published":%d,"sent":%d,"dropped":%d}`,
		n, h.published.Load(), h.sent.Load(), h.dropped.Load())
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Content-Length", strconv.Itoa(len(body)))
	io.WriteString(w, body)
}

func main() {
	port := flag.Int("port", 8204, "listen port")
	threads := flag.Int("threads", runtime.NumCPU(), "GOMAXPROCS")
	intervalMs := flag.Int("interval-ms", 10, "tick interval in ms")
	flag.Parse()
	if *threads < 1 || *intervalMs < 1 {
		fmt.Fprintln(os.Stderr, "--threads and --interval-ms must be >= 1")
		os.Exit(1)
	}
	runtime.GOMAXPROCS(*threads)

	d, _ := kernel.GenDataset("default", 10000)
	h := &hub{clients: map[*client]struct{}{}}

	mux := http.NewServeMux()
	mux.HandleFunc("/ws", h.serveWS)
	mux.HandleFunc("/stats", h.serveStats)

	ln, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", *port))
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	go h.publisher(d.Close, time.Duration(*intervalMs)*time.Millisecond)
	fmt.Printf("READY %d\n", *port)
	if err := (&http.Server{Handler: mux}).Serve(ln); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
