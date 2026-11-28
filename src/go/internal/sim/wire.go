package sim

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"strconv"
	"unsafe"

	"tlbench/internal/benchpb"
)

// Call adapts Engine to the jobs.Worker interface (in-process execution; ctx is not observed).
func (e *Engine) Call(_ context.Context, req *benchpb.JobRequest) (*benchpb.JobResponse, error) {
	return e.Run(req, 0)
}

// ---- uds framing (SPEC §6.1): 4-byte big-endian length L, 1-byte type, L-1 protobuf bytes.
// L counts the type byte (same as the Rust, C++, TS and Python implementations).

const (
	FrameRun  = 1
	FrameEcho = 2
	MaxFrame  = 256 << 20
)

// WriteFrame writes header and payload with a single Write.
func WriteFrame(w io.Writer, typ byte, payload []byte) error {
	buf := make([]byte, 5, 5+len(payload))
	binary.BigEndian.PutUint32(buf, uint32(len(payload)+1))
	buf[4] = typ
	_, err := w.Write(append(buf, payload...))
	return err
}

func ReadFrame(r io.Reader) (byte, []byte, error) {
	var hdr [5]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return 0, nil, err
	}
	n := binary.BigEndian.Uint32(hdr[:4])
	if n < 1 || n > MaxFrame {
		return 0, nil, fmt.Errorf("bad frame length %d", n)
	}
	buf := make([]byte, n-1)
	if _, err := io.ReadFull(r, buf); err != nil {
		return 0, nil, err
	}
	return hdr[4], buf, nil
}

// ---- http-json (SPEC §6.1): proto field names, 64-bit ints as JSON numbers (strings accepted on decode).
// NaN (dataset "missing") has no JSON form; it is sent as null and decoded back to NaN.

type U64 uint64

func (u *U64) UnmarshalJSON(b []byte) error {
	s := string(bytes.Trim(b, `"`))
	if s == "null" {
		*u = 0
		return nil
	}
	v, err := strconv.ParseUint(s, 10, 64)
	*u = U64(v)
	return err
}

// F64s is a []float64 whose JSON null elements mean NaN.
type F64s []float64

func (a *F64s) UnmarshalJSON(b []byte) error {
	b = bytes.TrimSpace(b)
	if string(b) == "null" {
		*a = nil
		return nil
	}
	if len(b) < 2 || b[0] != '[' || b[len(b)-1] != ']' {
		return errors.New("expected an array of numbers")
	}
	body := bytes.TrimSpace(b[1 : len(b)-1])
	out := make([]float64, 0, bytes.Count(body, []byte{','})+1)
	for len(body) > 0 {
		// encoding/json has already validated the document, so elements are numbers or literals.
		tok, rest, _ := bytes.Cut(body, []byte{','})
		tok = bytes.TrimSpace(tok)
		if len(tok) == 0 {
			return errors.New("empty array element")
		}
		if string(tok) == "null" {
			out = append(out, math.NaN())
		} else {
			v, err := strconv.ParseFloat(unsafe.String(&tok[0], len(tok)), 64)
			if err != nil {
				return fmt.Errorf("bad number %q", tok)
			}
			out = append(out, v)
		}
		body = rest
	}
	*a = out
	return nil
}

// AppendF64s appends a JSON array of shortest round-trip doubles, NaN as null.
func AppendF64s(dst []byte, xs []float64) []byte {
	dst = append(dst, '[')
	for i, v := range xs {
		if i > 0 {
			dst = append(dst, ',')
		}
		if v != v {
			dst = append(dst, "null"...)
		} else {
			dst = strconv.AppendFloat(dst, v, 'g', -1, 64)
		}
	}
	return append(dst, ']')
}

type JSONRequest struct {
	JobID         U64      `json:"job_id"`
	StrategyStart uint32   `json:"strategy_start"`
	StrategyCount uint32   `json:"strategy_count"`
	Bars          uint32   `json:"bars"`
	Dataset       string   `json:"dataset"`
	ShipData      bool     `json:"ship_data"`
	High          F64s     `json:"high"`
	Low           F64s     `json:"low"`
	Close         F64s     `json:"close"`
	Volume        []uint32 `json:"volume"`
}

func (j *JSONRequest) Proto() *benchpb.JobRequest {
	return &benchpb.JobRequest{
		JobId: uint64(j.JobID), StrategyStart: j.StrategyStart, StrategyCount: j.StrategyCount, Bars: j.Bars,
		Dataset: j.Dataset, ShipData: j.ShipData, High: j.High, Low: j.Low, Close: j.Close, Volume: j.Volume,
	}
}

type JSONResult struct {
	S           uint32  `json:"s"`
	Trades      uint32  `json:"trades"`
	Wins        uint32  `json:"wins"`
	Losses      uint32  `json:"losses"`
	FinalEquity float64 `json:"final_equity"`
	MaxDd       float64 `json:"max_dd"`
}

type JSONResponse struct {
	JobID     U64          `json:"job_id"`
	Results   []JSONResult `json:"results"`
	ComputeNs U64          `json:"compute_ns"`
	DecodeNs  U64          `json:"decode_ns"`
}

func ToJSON(r *benchpb.JobResponse) *JSONResponse {
	out := &JSONResponse{JobID: U64(r.JobId), ComputeNs: U64(r.ComputeNs), DecodeNs: U64(r.DecodeNs), Results: make([]JSONResult, len(r.Results))}
	for i, x := range r.Results {
		out.Results[i] = JSONResult{x.S, x.Trades, x.Wins, x.Losses, x.FinalEquity, x.MaxDd}
	}
	return out
}

func (j *JSONResponse) Proto() *benchpb.JobResponse {
	out := &benchpb.JobResponse{JobId: uint64(j.JobID), ComputeNs: uint64(j.ComputeNs), DecodeNs: uint64(j.DecodeNs), Results: make([]*benchpb.StrategyResult, len(j.Results))}
	for i, x := range j.Results {
		out.Results[i] = &benchpb.StrategyResult{S: x.S, Trades: x.Trades, Wins: x.Wins, Losses: x.Losses, FinalEquity: x.FinalEquity, MaxDd: x.MaxDd}
	}
	return out
}
