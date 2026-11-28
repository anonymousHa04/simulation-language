// Package kernel implements the shared helpers (SPEC §0) and the backtest kernel (SPEC §2).
//
// FMA rule: Go may fuse x*y+z into one FMA on arm64, even across statements. Every
// floating-point product in this file is wrapped in an explicit float64(...) conversion,
// which the Go spec guarantees rounds to float64 and so forbids fusion.
package kernel

import (
	"fmt"
	"math"
	"strings"
)

// XorShift32 is the RNG of SPEC §0.1.
type XorShift32 struct{ State uint32 }

func (r *XorShift32) Next() uint32 {
	x := r.State
	x ^= x << 13
	x ^= x >> 17
	x ^= x << 5
	r.State = x
	return x
}

func (r *XorShift32) F64() float64 {
	return float64(float64(r.Next()>>8) / 16777216.0) // explicit conversion: no fusion with caller
}

// Bits returns the lowercase 16-digit hex of the IEEE-754 bit pattern.
func Bits(d float64) string { return fmt.Sprintf("%016x", math.Float64bits(d)) }

// F6 formats with %.6f (Go's strconv is correctly rounded).
func F6(d float64) string { return fmt.Sprintf("%.6f", d) }

// F9 formats with %.9f.
func F9(d float64) string { return fmt.Sprintf("%.9f", d) }

func FNV1a32(data []byte) uint32 {
	h := uint32(2166136261)
	for _, b := range data {
		h ^= uint32(b)
		h *= 16777619
	}
	return h
}

// Dataset holds bar arrays. Shared read-only between workers.
type Dataset struct {
	Open, High, Low, Close []float64
	Volume                 []uint32
}

func newDataset(B int) *Dataset {
	return &Dataset{
		Open: make([]float64, B), High: make([]float64, B), Low: make([]float64, B),
		Close: make([]float64, B), Volume: make([]uint32, B),
	}
}

// pyMax/pyMin mirror Python's max(a,b)/min(a,b) (first arg wins unless second is strictly better).
func pyMax(a, b float64) float64 {
	if b > a {
		return b
	}
	return a
}

func pyMin(a, b float64) float64 {
	if b < a {
		return b
	}
	return a
}

func genDefault(B int, extreme bool) *Dataset {
	r := XorShift32{12345}
	d := newDataset(B)
	price := 100.0
	for i := 0; i < B; i++ {
		u1 := r.F64()
		u2 := r.F64()
		u3 := r.F64()
		vint := r.Next()
		var vol float64
		if extreme {
			vol = 0.04
		} else if (i/5000)%2 == 0 {
			vol = 0.01
		} else {
			vol = 0.02
		}
		ret := float64((u1 - 0.5) * vol)
		if extreme && i%1000 == 999 {
			ret = float64(ret * 12.5)
		}
		o := price
		c := float64(o * (1.0 + ret))
		h := float64(pyMax(o, c) * (1.0 + float64(u2*0.005)))
		l := float64(pyMin(o, c) * (1.0 - float64(u3*0.005)))
		d.Open[i] = o
		d.High[i] = h
		d.Low[i] = l
		d.Close[i] = c
		d.Volume[i] = (vint % 1000000) + 1000
		price = c
	}
	return d
}

// DefaultBars returns the default bar count for a dataset when --bars is not given.
func DefaultBars(name string) int {
	switch name {
	case "default":
		return 150000
	case "long":
		return 2000000
	}
	return 5000
}

// GenDataset builds the named dataset of SPEC §2.1/§2.2.
func GenDataset(name string, B int) (*Dataset, error) {
	switch name {
	case "default", "long":
		return genDefault(B, false), nil
	case "extreme":
		return genDefault(B, true), nil
	case "zero_volume":
		d := genDefault(B, false)
		for i := range d.Volume {
			d.Volume[i] = 0
		}
		return d, nil
	case "missing":
		d := genDefault(B, false)
		nan := math.NaN()
		for i := 0; i < B; i++ {
			if i%97 == 50 {
				d.Close[i] = nan
			}
		}
		return d, nil
	case "flat":
		d := newDataset(B)
		for i := 0; i < B; i++ {
			d.Open[i], d.High[i], d.Low[i], d.Close[i], d.Volume[i] = 100.0, 100.0, 100.0, 100.0, 1000
		}
		return d, nil
	case "losing":
		LV := [3]float64{100.0, 101.0, 99.0}
		d := newDataset(B)
		prev := 100.0
		for i := 0; i < B; i++ {
			c := LV[(i/400)%3]
			o := prev
			d.Open[i] = o
			d.Close[i] = c
			d.High[i] = pyMax(o, c) + 0.01
			d.Low[i] = pyMin(o, c) - 0.01
			d.Volume[i] = 1000
			prev = c
		}
		return d, nil
	case "uptrend", "downtrend":
		up := name == "uptrend"
		d := newDataset(B)
		prev := 200.0
		if up {
			prev = 100.0
		}
		for i := 0; i < B; i++ {
			var c, h, l float64
			o := prev
			if up {
				c = 100.0 + float64(0.01*float64(i))
				h = c + 0.05
				l = o - 0.05
			} else {
				c = 200.0 - float64(0.01*float64(i))
				h = o + 0.05
				l = c - 0.05
			}
			d.Open[i], d.High[i], d.Low[i], d.Close[i], d.Volume[i] = o, h, l, c, 1000
			prev = c
		}
		return d, nil
	}
	return nil, fmt.Errorf("unknown dataset %s", name)
}

var (
	FAST = [6]int{5, 8, 12, 16, 20, 26}
	SLOW = [8]int{30, 50, 80, 120, 160, 200, 250, 300}
	TH   = [4]float64{0.0, 0.0005, 0.001, 0.002}
)

const (
	FEE   = 0.0005
	SLIP  = 0.0002
	CASH0 = 100000.0
)

// Result is the per-strategy outcome of SPEC §2.4.
type Result struct {
	S, Trades, Wins, Losses int
	FinalEquity, MaxDD      float64
}

// RunStrategy simulates strategy s on dataset d (SPEC §2.4).
func RunStrategy(s int, d *Dataset) Result {
	r := Simulate(FAST[s%6], SLOW[(s/6)%8], TH[(s/48)%4], d.High, d.Low, d.Close, d.Volume)
	r.S = s
	return r
}

// Simulate runs SPEC §2.4 with explicit parameters over the given (equal-length) bar slices.
func Simulate(fast, slow int, th float64, high, low, close []float64, volume []uint32) Result {
	af := 2.0 / (float64(fast) + 1.0)
	as := 2.0 / (float64(slow) + 1.0)
	B := len(close)

	emaF := close[0]
	emaS := close[0]
	rngEma := high[0] - low[0]
	cash := CASH0
	var qty int64
	entryCost := 0.0
	last := close[0]
	peak := CASH0
	maxDD := 0.0
	trades, wins, losses := 0, 0, 0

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
				// SELL(c)
				fill := float64(c * (1.0 - SLIP))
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
		// SELL(last): forced exit, does not touch peak/max_dd
		fill := float64(last * (1.0 - SLIP))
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
	return Result{Trades: trades, Wins: wins, Losses: losses, FinalEquity: cash, MaxDD: maxDD}
}

// Aggregate is SPEC §2.5.
type Aggregate struct {
	TotalTrades    int
	SumEquity      float64
	StrategiesHash uint32
}

// AggregateResults expects results indexed by strategy (results[s].S == s).
func AggregateResults(results []Result) Aggregate {
	var sb strings.Builder
	total := 0
	sum := 0.0
	for _, r := range results {
		total += r.Trades
		sum = sum + r.FinalEquity
		fmt.Fprintf(&sb, "%d:%d:%d:%d:%.6f:%.9f;", r.S, r.Trades, r.Wins, r.Losses, r.FinalEquity, r.MaxDD)
	}
	return Aggregate{TotalTrades: total, SumEquity: sum, StrategiesHash: FNV1a32([]byte(sb.String()))}
}

// AggregateJSON renders the four aggregate fields (no braces).
func (a Aggregate) JSONFields() string {
	return fmt.Sprintf(`"total_trades":%d,"sum_equity":"%s","sum_equity_bits":"%s","strategies_hash":%d`,
		a.TotalTrades, F6(a.SumEquity), Bits(a.SumEquity), a.StrategiesHash)
}

// PerStrategyJSON renders one per_strategy object.
func (r Result) JSON() string {
	return fmt.Sprintf(`{"s":%d,"trades":%d,"wins":%d,"losses":%d,"final_equity":"%s","final_equity_bits":"%s","max_dd":"%s","max_dd_bits":"%s"}`,
		r.S, r.Trades, r.Wins, r.Losses, F6(r.FinalEquity), Bits(r.FinalEquity), F9(r.MaxDD), Bits(r.MaxDD))
}

// Params returns the §2.3 parameters of strategy s.
func Params(s int) (fast, slow int, th float64) {
	return FAST[s%6], SLOW[(s/6)%8], TH[(s/48)%4]
}
