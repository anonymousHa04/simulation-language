// echoworker: a minimal SimWorker (Echo + Run, no --shm) used only to self-test the boundary client.
// It is NOT a benchmarked worker. usage: echoworker --transport grpc|http-json|nats|uds --addr ADDR
package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"sync"
	"time"

	"github.com/nats-io/nats.go"
	"google.golang.org/grpc"
	"google.golang.org/protobuf/proto"

	pb "tlb/boundary/benchpb"
	"tlb/boundary/wire"
)

var dsOnce = map[uint32]*wire.Dataset{}
var dsMu sync.Mutex

func run(r *pb.JobRequest) *pb.JobResponse {
	t0 := time.Now()
	B := int(r.Bars)
	h, l, c, v := r.High, r.Low, r.Close, r.Volume
	if !r.ShipData {
		dsMu.Lock()
		ds := dsOnce[r.Bars]
		if ds == nil {
			ds = wire.GenDefault(B)
			dsOnce[r.Bars] = ds
		}
		dsMu.Unlock()
		h, l, c, v = ds.H, ds.L, ds.C, make([]uint32, B)
		for i := range v {
			v[i] = uint32(ds.V[i])
		}
	}
	t1 := time.Now()
	out := &pb.JobResponse{JobId: r.JobId, DecodeNs: uint64(t1.Sub(t0))}
	for s := r.StrategyStart; s < r.StrategyStart+r.StrategyCount; s++ {
		x := wire.RunStrategy(int(s), h, l, c, v)
		out.Results = append(out.Results, &pb.StrategyResult{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDd: x.MaxDD})
	}
	out.ComputeNs = uint64(time.Since(t1))
	return out
}

type srv struct {
	pb.UnimplementedSimWorkerServer
}

func (srv) Run(_ context.Context, r *pb.JobRequest) (*pb.JobResponse, error) { return run(r), nil }
func (srv) Echo(_ context.Context, m *pb.EchoMsg) (*pb.EchoMsg, error)       { return m, nil }

func main() {
	transport := flag.String("transport", "grpc", "")
	addr := flag.String("addr", "127.0.0.1:50051", "")
	flag.Parse()
	wire.LenIncludesType = true
	switch *transport {
	case "grpc":
		ln, err := net.Listen("tcp", *addr)
		check(err)
		g := grpc.NewServer(grpc.MaxRecvMsgSize(wire.MaxFrame), grpc.MaxSendMsgSize(wire.MaxFrame))
		pb.RegisterSimWorkerServer(g, srv{})
		fmt.Println("READY", *addr)
		check(g.Serve(ln))
	case "http-json":
		http.HandleFunc("/echo", func(w http.ResponseWriter, r *http.Request) {
			b, _ := io.ReadAll(r.Body) // read fully first: net/http may close the body once the handler writes
			w.Write(b)
		})
		http.HandleFunc("/run", func(w http.ResponseWriter, r *http.Request) {
			var j wire.JSONJobRequest
			if err := json.NewDecoder(r.Body).Decode(&j); err != nil {
				http.Error(w, err.Error(), 400)
				return
			}
			o := run(&pb.JobRequest{JobId: j.JobID, StrategyStart: j.StrategyStart, StrategyCount: j.StrategyCount, Bars: j.Bars,
				Dataset: j.Dataset, ShipData: j.ShipData, High: j.High, Low: j.Low, Close: j.Close, Volume: j.Volume})
			resp := wire.JSONJobResponse{JobID: wire.Uint64(o.JobId), ComputeNs: wire.Uint64(o.ComputeNs), DecodeNs: wire.Uint64(o.DecodeNs)}
			for _, x := range o.Results {
				resp.Results = append(resp.Results, wire.JSONStrategyResult{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDD: x.MaxDd})
			}
			json.NewEncoder(w).Encode(resp)
		})
		ln, err := net.Listen("tcp", *addr)
		check(err)
		fmt.Println("READY", *addr)
		check(http.Serve(ln, nil))
	case "nats":
		nc, err := nats.Connect(*addr)
		check(err)
		nc.QueueSubscribe("sim.echo", "workers", func(m *nats.Msg) { m.Respond(m.Data) })
		nc.QueueSubscribe("sim.run", "workers", func(m *nats.Msg) {
			var r pb.JobRequest
			if proto.Unmarshal(m.Data, &r) == nil {
				b, _ := proto.Marshal(run(&r))
				m.Respond(b)
			}
		})
		check(nc.Flush())
		fmt.Println("READY", *addr)
		select {}
	case "uds":
		os.Remove(*addr)
		ln, err := net.Listen("unix", *addr)
		check(err)
		fmt.Println("READY", *addr)
		for {
			c, err := ln.Accept()
			check(err)
			go func(c net.Conn) {
				defer c.Close()
				for {
					t, b, err := wire.ReadFrame(c, nil)
					if err != nil {
						return
					}
					if t == wire.TypeRun {
						var r pb.JobRequest
						if proto.Unmarshal(b, &r) != nil {
							return
						}
						b, _ = proto.Marshal(run(&r))
					} // Echo: the EchoMsg bytes go back unchanged
					if wire.WriteFrame(c, t, b) != nil {
						return
					}
				}
			}(c)
		}
	}
}

func check(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
