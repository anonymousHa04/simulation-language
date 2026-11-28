// Package wire holds what both the boundary client and the Go echo worker need:
// SPEC §2.4 kernel, §2.5 aggregation, the uds framing and the http-json types.
package wire

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"strconv"
	"strings"
)

// ---------------------------------------------------------------------------
// §2.3 / §2.4 kernel. Every product is wrapped in float64() (no FMA on arm64).

var (
	FAST = []int{5, 8, 12, 16, 20, 26}
	SLOW = []int{30, 50, 80, 120, 160, 200, 250, 300}
	TH   = []float64{0.0, 0.0005, 0.001, 0.002}
)

const (
	FEE   = 0.0005
	SLIP  = 0.0002
	CASH0 = 100000.0
)

type Result struct {
	S, Trades, Wins, Losses uint32
	FinalEquity, MaxDD      float64
}

func Params(s int) (int, int, float64) { return FAST[s%6], SLOW[(s/6)%8], TH[(s/48)%4] }

func RunStrategy(s int, high, low, close []float64, volume []uint32) Result {
	fast, slow, th := Params(s)
	af := 2.0 / (float64(fast) + 1.0)
	as := 2.0 / (float64(slow) + 1.0)
	B := len(close)
	emaF, emaS := close[0], close[0]
	rngEma := high[0] - low[0]
	cash := CASH0
	var qty int64
	entryCost, last := 0.0, close[0]
	peak, maxDD := CASH0, 0.0
	var trades, wins, losses uint32
	sell := func(px float64) {
		fill := float64(px * (1.0 - SLIP))
		proceeds := float64(float64(qty) * fill)
		fee := float64(proceeds * FEE)
		cash = (cash + proceeds) - fee
		if (proceeds-fee)-entryCost > 0 {
			wins++
		} else {
			losses++
		}
		qty = 0
		trades++
	}
	for i := 1; i < B; i++ {
		c := close[i]
		if c != c {
			continue
		}
		emaF = emaF + float64(af*(c-emaF))
		emaS = emaS + float64(as*(c-emaS))
		rngEma = rngEma + float64(as*((high[i]-low[i])-rngEma))
		last = c
		if i >= slow {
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
		if dd := (peak - equity) / peak; dd > maxDD {
			maxDD = dd
		}
	}
	if qty > 0 {
		sell(last)
	}
	return Result{uint32(s), trades, wins, losses, cash, maxDD}
}

// Aggregate implements §2.5 over results sorted by s.
type Agg struct {
	TotalTrades    uint64 `json:"total_trades"`
	SumEquity      string `json:"sum_equity"`
	SumEquityBits  string `json:"sum_equity_bits"`
	StrategiesHash uint32 `json:"strategies_hash"`
}

func Aggregate(rs []Result) Agg {
	var tt uint64
	sum := 0.0
	var sb strings.Builder
	for _, r := range rs {
		tt += uint64(r.Trades)
		sum = sum + r.FinalEquity
		fmt.Fprintf(&sb, "%d:%d:%d:%d:%.6f:%.9f;", r.S, r.Trades, r.Wins, r.Losses, r.FinalEquity, r.MaxDD)
	}
	h := uint32(2166136261)
	for _, b := range []byte(sb.String()) {
		h ^= uint32(b)
		h *= 16777619
	}
	return Agg{tt, fmt.Sprintf("%.6f", sum), fmt.Sprintf("%016x", math.Float64bits(sum)), h}
}

// ---------------------------------------------------------------------------
// uds framing: 4-byte big-endian length, 1-byte type (1=Run, 2=Echo), protobuf.
// LenIncludesType selects whether the length counts the type byte (SPEC is ambiguous;
// default false = length of the protobuf bytes only).

const (
	TypeRun  = 1
	TypeEcho = 2
)

var LenIncludesType = false

const MaxFrame = 256 << 20

func WriteFrame(w io.Writer, typ byte, payload []byte) error {
	var hdr [5]byte
	n := len(payload)
	if LenIncludesType {
		n++
	}
	binary.BigEndian.PutUint32(hdr[:4], uint32(n))
	hdr[4] = typ
	// one write for small frames, avoiding two syscalls (and Nagle-like effects)
	if len(payload) <= 64<<10 {
		buf := make([]byte, 0, 5+len(payload))
		buf = append(buf, hdr[:]...)
		buf = append(buf, payload...)
		_, err := w.Write(buf)
		return err
	}
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	_, err := w.Write(payload)
	return err
}

func ReadFrame(r io.Reader, buf []byte) (byte, []byte, error) {
	var hdr [5]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return 0, nil, err
	}
	n := int(binary.BigEndian.Uint32(hdr[:4]))
	if LenIncludesType {
		n--
	}
	if n < 0 || n > MaxFrame {
		return 0, nil, fmt.Errorf("bad frame length %d", n)
	}
	if cap(buf) < n {
		buf = make([]byte, n)
	}
	buf = buf[:n]
	if _, err := io.ReadFull(r, buf); err != nil {
		return 0, nil, err
	}
	return hdr[4], buf, nil
}

// ---------------------------------------------------------------------------
// http-json types: proto field names (snake_case). 64-bit integers are written as JSON
// numbers; on decode both numbers and proto3-JSON strings ("123") are accepted.

type Uint64 uint64

func (u *Uint64) UnmarshalJSON(b []byte) error {
	s := strings.Trim(string(b), `"`)
	if s == "null" || s == "" {
		*u = 0
		return nil
	}
	v, err := strconv.ParseUint(s, 10, 64)
	if err != nil {
		f, ferr := strconv.ParseFloat(s, 64)
		if ferr != nil || f < 0 || f != math.Trunc(f) {
			return errors.New("not a uint64: " + s)
		}
		v = uint64(f)
	}
	*u = Uint64(v)
	return nil
}

type JSONJobRequest struct {
	JobID         uint64    `json:"job_id"`
	StrategyStart uint32    `json:"strategy_start"`
	StrategyCount uint32    `json:"strategy_count"`
	Bars          uint32    `json:"bars"`
	Dataset       string    `json:"dataset"`
	ShipData      bool      `json:"ship_data"`
	High          []float64 `json:"high,omitempty"`
	Low           []float64 `json:"low,omitempty"`
	Close         []float64 `json:"close,omitempty"`
	Volume        []uint32  `json:"volume,omitempty"`
}

type JSONStrategyResult struct {
	S           uint32  `json:"s"`
	Trades      uint32  `json:"trades"`
	Wins        uint32  `json:"wins"`
	Losses      uint32  `json:"losses"`
	FinalEquity float64 `json:"final_equity"`
	MaxDD       float64 `json:"max_dd"`
}

type JSONJobResponse struct {
	JobID     Uint64               `json:"job_id"`
	Results   []JSONStrategyResult `json:"results"`
	ComputeNs Uint64               `json:"compute_ns"`
	DecodeNs  Uint64               `json:"decode_ns"`
}
