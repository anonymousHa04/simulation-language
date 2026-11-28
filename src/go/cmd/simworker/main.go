// simworker: SPEC §6.1 compute worker serving bench.SimWorker over grpc | http-json | nats | uds.
//
//	simworker --transport grpc|http-json --listen 127.0.0.1:P [--threads T]
//	simworker --transport nats [--nats nats://127.0.0.1:4222] [--threads T]
//	simworker --transport uds --socket /path.sock [--shm /path.bin] [--threads T]
//
// At most T jobs execute concurrently (sim.Engine semaphore); each job runs its strategies
// sequentially in its goroutine. Prints READY once bound/subscribed.
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"runtime"
	"time"

	"github.com/nats-io/nats.go"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
	"google.golang.org/protobuf/proto"

	"tlbench/internal/benchpb"
	"tlbench/internal/sim"
)

func die(err error) {
	fmt.Fprintln(os.Stderr, "simworker:", err)
	os.Exit(1)
}

func main() {
	transport := flag.String("transport", "grpc", "grpc | http-json | nats | uds")
	listen := flag.String("listen", "127.0.0.1:50051", "host:port for grpc / http-json")
	natsURL := flag.String("nats", "nats://127.0.0.1:4222", "NATS server URL")
	socket := flag.String("socket", "", "unix socket path for uds")
	shm := flag.String("shm", "", "dataset file to mmap for ship_data=false jobs (SPEC §6.1 layout)")
	threads := flag.Int("threads", runtime.NumCPU(), "max concurrent jobs")
	flag.Parse()
	if *threads < 1 {
		die(fmt.Errorf("--threads must be >= 1"))
	}
	e := sim.NewEngine(*threads, *shm)

	switch *transport {
	case "grpc":
		ln, err := net.Listen("tcp", *listen)
		if err != nil {
			die(err)
		}
		s := grpc.NewServer(grpc.MaxRecvMsgSize(sim.MaxFrame), grpc.MaxSendMsgSize(sim.MaxFrame))
		benchpb.RegisterSimWorkerServer(s, grpcServer{e: e})
		fmt.Println("READY")
		die(s.Serve(ln))
	case "http-json":
		ln, err := net.Listen("tcp", *listen)
		if err != nil {
			die(err)
		}
		fmt.Println("READY")
		die(http.Serve(ln, httpServer{e}))
	case "nats":
		serveNATS(e, *natsURL)
	case "uds":
		if *socket == "" {
			die(fmt.Errorf("--socket is required for uds"))
		}
		os.Remove(*socket) // stale socket from a killed predecessor
		ln, err := net.Listen("unix", *socket)
		if err != nil {
			die(err)
		}
		fmt.Println("READY")
		for {
			c, err := ln.Accept()
			if err != nil {
				die(err)
			}
			go serveUDS(e, c)
		}
	default:
		die(fmt.Errorf("unknown transport %q", *transport))
	}
}

// ---- grpc (decode happens inside grpc before the handler, so decode_ns covers only materialization)

type grpcServer struct {
	benchpb.UnimplementedSimWorkerServer
	e *sim.Engine
}

func (g grpcServer) Run(_ context.Context, req *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	r, err := g.e.Run(req, 0)
	if err != nil {
		return nil, status.Error(codes.InvalidArgument, err.Error())
	}
	return r, nil
}

func (grpcServer) Echo(_ context.Context, m *benchpb.EchoMsg) (*benchpb.EchoMsg, error) { return m, nil }

// ---- http-json

type httpServer struct{ e *sim.Engine }

func (h httpServer) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost || (r.URL.Path != "/run" && r.URL.Path != "/echo") {
		http.Error(w, "not found", 404)
		return
	}
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, sim.MaxFrame))
	if err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	if r.URL.Path == "/echo" {
		w.Header().Set("Content-Type", "application/octet-stream")
		w.Write(body)
		return
	}
	t := time.Now()
	var jr sim.JSONRequest
	if err := json.Unmarshal(body, &jr); err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	resp, err := h.e.Run(jr.Proto(), time.Since(t))
	if err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	out, _ := json.Marshal(sim.ToJSON(resp))
	w.Header().Set("Content-Type", "application/json")
	w.Write(out)
}

// ---- nats: request/reply, queue group "workers". Errors are replied with a Sim-Error header and an empty body.

func serveNATS(e *sim.Engine, url string) {
	nc, err := nats.Connect(url, nats.MaxReconnects(-1))
	if err != nil {
		die(err)
	}
	reply := func(m *nats.Msg, data []byte, err error) {
		if err != nil {
			em := nats.NewMsg(m.Reply)
			em.Header.Set("Sim-Error", err.Error())
			m.RespondMsg(em)
			return
		}
		m.Respond(data)
	}
	run := func(m *nats.Msg) {
		t := time.Now()
		req := &benchpb.JobRequest{}
		if err := proto.Unmarshal(m.Data, req); err != nil {
			reply(m, nil, err)
			return
		}
		resp, err := e.Run(req, time.Since(t))
		if err != nil {
			reply(m, nil, err)
			return
		}
		out, err := proto.Marshal(resp)
		reply(m, out, err)
	}
	// Subscription callbacks are serialized, so each Run gets its own goroutine (the engine caps at T).
	runSub, err := nc.QueueSubscribe("sim.run", "workers", func(m *nats.Msg) { go run(m) })
	if err != nil {
		die(err)
	}
	echoSub, err := nc.QueueSubscribe("sim.echo", "workers", func(m *nats.Msg) {
		var em benchpb.EchoMsg
		err := proto.Unmarshal(m.Data, &em)
		var out []byte
		if err == nil {
			out, err = proto.Marshal(&em)
		}
		reply(m, out, err)
	})
	if err != nil {
		die(err)
	}
	for _, s := range []*nats.Subscription{runSub, echoSub} {
		s.SetPendingLimits(-1, -1)
	}
	if err := nc.Flush(); err != nil { // subscriptions are registered on the server before READY
		die(err)
	}
	fmt.Println("READY")
	select {}
}

// ---- uds: frames are handled in order per connection; a client uses several connections for concurrency.
// A job error closes the connection (the framing has no error type).

func serveUDS(e *sim.Engine, c net.Conn) {
	defer c.Close()
	r := bufio.NewReaderSize(c, 64<<10)
	for {
		typ, payload, err := sim.ReadFrame(r)
		if err != nil {
			return
		}
		t := time.Now()
		var out []byte
		switch typ {
		case sim.FrameRun:
			req := &benchpb.JobRequest{}
			if err = proto.Unmarshal(payload, req); err == nil {
				var resp *benchpb.JobResponse
				if resp, err = e.Run(req, time.Since(t)); err == nil {
					out, err = proto.Marshal(resp)
				}
			}
		case sim.FrameEcho:
			var em benchpb.EchoMsg
			if err = proto.Unmarshal(payload, &em); err == nil {
				out, err = proto.Marshal(&em)
			}
		default:
			err = fmt.Errorf("unknown frame type %d", typ)
		}
		if err != nil {
			fmt.Fprintln(os.Stderr, "simworker uds:", err)
			return
		}
		if sim.WriteFrame(c, typ, out) != nil {
			return
		}
	}
}
