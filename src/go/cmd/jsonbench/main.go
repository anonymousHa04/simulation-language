// jsonbench: SPEC §5.3.
//
// Typed structs decoded with encoding/json (default, lang "go") or github.com/goccy/go-json
// (--lib goccy, lang "go-goccy"; drop-in API, same structs and validation).
//
// Presence validation: encoding/json silently leaves missing fields at their zero value, so
// every required scalar is a pointer field (nil => missing or JSON null) and every required
// array/object is a slice/pointer checked for nil. Wrong JSON types (e.g. qty as a string,
// 1.5 into an int) are reported by the decoder as *UnmarshalTypeError and count as invalid.
package main

import (
	"bytes"
	stdjson "encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"time"

	gojson "github.com/goccy/go-json"
)

// ---------- schemas ----------

type Tick struct {
	Seq   *int64   `json:"seq"`
	Ts    *int64   `json:"ts"`
	Sym   *string  `json:"sym"`
	Px    *float64 `json:"px"`
	Qty   *int64   `json:"qty"`
	Side  *string  `json:"side"`
	Venue *string  `json:"venue"`
}

type Level struct {
	Px     *float64 `json:"px"`
	Qty    *int64   `json:"qty"`
	Orders *int64   `json:"orders"`
}

type BookSnapshot struct {
	Sym  *string `json:"sym"`
	Ts   *int64  `json:"ts"`
	Seq  *int64  `json:"seq"`
	Bids []Level `json:"bids"`
	Asks []Level `json:"asks"`
}

type Bar struct {
	T *int64   `json:"t"`
	O *float64 `json:"o"`
	H *float64 `json:"h"`
	L *float64 `json:"l"`
	C *float64 `json:"c"`
	V *int64   `json:"v"`
}

type BarSeries struct {
	Symbol   *string `json:"symbol"`
	Interval *string `json:"interval"`
	Bars     []Bar   `json:"bars"`
}

type Lot struct {
	Px  *float64 `json:"px"`
	Qty *int64   `json:"qty"`
	Ts  *int64   `json:"ts"`
}

type Greeks struct {
	Delta *float64 `json:"delta"`
	Gamma *float64 `json:"gamma"`
	Vega  *float64 `json:"vega"`
	Theta *float64 `json:"theta"`
}

type Position struct {
	Sym    *string   `json:"sym"`
	Qty    *int64    `json:"qty"`
	AvgPx  *float64  `json:"avg_px"`
	Lots   []Lot     `json:"lots"`
	Greeks *Greeks   `json:"greeks"`
	Tags   []*string `json:"tags"`
}

type Limits struct {
	MaxNotional *float64 `json:"max_notional"`
	MaxPos      *int64   `json:"max_pos"`
}

type Account struct {
	ID        *string    `json:"id"`
	Currency  *string    `json:"currency"`
	Positions []Position `json:"positions"`
	Limits    *Limits    `json:"limits"`
}

type Flags struct {
	Intraday *bool `json:"intraday"`
	Stale    *bool `json:"stale"`
}

type Meta struct {
	Source  *string `json:"source"`
	Version *int64  `json:"version"`
	Flags   *Flags  `json:"flags"`
}

type Portfolio struct {
	PortfolioID *string   `json:"portfolio_id"`
	AsOf        *int64    `json:"as_of"`
	Accounts    []Account `json:"accounts"`
	Meta        *Meta     `json:"meta"`
}

// ---------- validation ----------

var errMissing = errors.New("missing required field")

func all(ok ...bool) error {
	for _, b := range ok {
		if !b {
			return errMissing
		}
	}
	return nil
}

func (t *Tick) Validate() error {
	if err := all(t.Seq != nil, t.Ts != nil, t.Sym != nil, t.Px != nil, t.Qty != nil, t.Side != nil, t.Venue != nil); err != nil {
		return err
	}
	if *t.Side != "buy" && *t.Side != "sell" {
		return errors.New("bad side")
	}
	return nil
}

func validLevels(ls []Level) bool {
	if ls == nil {
		return false
	}
	for i := range ls {
		l := &ls[i]
		if l.Px == nil || l.Qty == nil || l.Orders == nil {
			return false
		}
	}
	return true
}

func (b *BookSnapshot) Validate() error {
	return all(b.Sym != nil, b.Ts != nil, b.Seq != nil, validLevels(b.Bids), validLevels(b.Asks))
}

func (s *BarSeries) Validate() error {
	if err := all(s.Symbol != nil, s.Interval != nil, s.Bars != nil); err != nil {
		return err
	}
	for i := range s.Bars {
		b := &s.Bars[i]
		if b.T == nil || b.O == nil || b.H == nil || b.L == nil || b.C == nil || b.V == nil {
			return errMissing
		}
	}
	return nil
}

func (p *Portfolio) Validate() error {
	if err := all(p.PortfolioID != nil, p.AsOf != nil, p.Accounts != nil, p.Meta != nil); err != nil {
		return err
	}
	m := p.Meta
	if err := all(m.Source != nil, m.Version != nil, m.Flags != nil); err != nil {
		return err
	}
	if err := all(m.Flags.Intraday != nil, m.Flags.Stale != nil); err != nil {
		return err
	}
	for i := range p.Accounts {
		a := &p.Accounts[i]
		if err := all(a.ID != nil, a.Currency != nil, a.Positions != nil, a.Limits != nil); err != nil {
			return err
		}
		if err := all(a.Limits.MaxNotional != nil, a.Limits.MaxPos != nil); err != nil {
			return err
		}
		for j := range a.Positions {
			ps := &a.Positions[j]
			if err := all(ps.Sym != nil, ps.Qty != nil, ps.AvgPx != nil, ps.Lots != nil, ps.Greeks != nil, ps.Tags != nil); err != nil {
				return err
			}
			g := ps.Greeks
			if err := all(g.Delta != nil, g.Gamma != nil, g.Vega != nil, g.Theta != nil); err != nil {
				return err
			}
			for k := range ps.Lots {
				l := &ps.Lots[k]
				if l.Px == nil || l.Qty == nil || l.Ts == nil {
					return errMissing
				}
			}
			for _, t := range ps.Tags {
				if t == nil {
					return errMissing
				}
			}
		}
	}
	return nil
}

// ---------- checksums (SCHEMA.md); products wrapped in float64() to forbid FMA ----------

func (t *Tick) Checksum() string {
	return fmt.Sprintf("%d:%d:%.6f:%s:%s", *t.Seq, *t.Qty, *t.Px, *t.Sym, *t.Side)
}

func (b *BookSnapshot) Checksum() string {
	s := 0.0
	var o int64
	for _, side := range [2][]Level{b.Bids, b.Asks} {
		for i := range side {
			s = s + float64(*side[i].Px*float64(*side[i].Qty))
			o += *side[i].Orders
		}
	}
	return fmt.Sprintf("%.6f:%d", s, o)
}

func (bs *BarSeries) Checksum() string {
	s := 0.0
	var v int64
	for i := range bs.Bars {
		s = s + *bs.Bars[i].C
		v += *bs.Bars[i].V
	}
	return fmt.Sprintf("%.6f:%d", s, v)
}

func (p *Portfolio) Checksum() string {
	s, dl := 0.0, 0.0
	n := 0
	for i := range p.Accounts {
		for j := range p.Accounts[i].Positions {
			ps := &p.Accounts[i].Positions[j]
			for k := range ps.Lots {
				s = s + float64(*ps.Lots[k].Px*float64(*ps.Lots[k].Qty))
			}
			n++
			dl = dl + *ps.Greeks.Delta
		}
	}
	return fmt.Sprintf("%.6f:%d:%.6f", s, n, dl)
}

// ---------- harness ----------

type codec struct {
	name      string
	unmarshal func([]byte, any) error
	marshal   func(any) ([]byte, error)
}

type doc interface {
	Validate() error
	Checksum() string
}

// ptrDoc constrains T so that *T is a doc.
type ptrDoc[T any] interface {
	*T
	doc
}

type docResult struct {
	Bytes     int
	ParseNsOp float64
	SerNsOp   float64
	Checksum  string
}

const (
	minDur   = time.Second
	maxIters = 200_000
)

func parseOne[T any, P ptrDoc[T]](c codec, data []byte) (P, error) {
	v := P(new(T))
	if err := c.unmarshal(data, v); err != nil {
		return nil, err
	}
	if err := v.Validate(); err != nil {
		return nil, err
	}
	return v, nil
}

func benchDoc[T any, P ptrDoc[T]](c codec, data []byte, test bool) docResult {
	// parse
	var parsed P
	iters := 0
	t0 := time.Now()
	for {
		v, err := parseOne[T, P](c, data)
		if err != nil {
			fatal("parse/validate failed: " + err.Error())
		}
		parsed = v
		iters++
		if test {
			if iters >= 3 {
				break
			}
		} else if iters >= maxIters || time.Since(t0) >= minDur {
			break
		}
	}
	parseNs := float64(time.Since(t0).Nanoseconds()) / float64(iters)

	// serialize
	var out []byte
	iters = 0
	t0 = time.Now()
	for {
		b, err := c.marshal(parsed)
		if err != nil {
			fatal("serialize failed: " + err.Error())
		}
		out = b
		iters++
		if test {
			if iters >= 3 {
				break
			}
		} else if iters >= maxIters || time.Since(t0) >= minDur {
			break
		}
	}
	serNs := float64(time.Since(t0).Nanoseconds()) / float64(iters)

	sum := parsed.Checksum()
	// untimed sanity check: the serialized text must parse back to the same checksum
	back, err := parseOne[T, P](c, out)
	if err != nil || back.Checksum() != sum {
		fatal("serialized output does not round-trip")
	}
	return docResult{Bytes: len(data), ParseNsOp: parseNs, SerNsOp: serNs, Checksum: sum}
}

type streamResult struct {
	Lines, Count, Rejected int
	SumQty                 int64
	Vwap                   float64
	NsTotal                int64
}

func benchStream(c codec, data []byte) streamResult {
	var r streamResult
	num := 0.0
	t0 := time.Now()
	for len(data) > 0 {
		var line []byte
		if i := bytes.IndexByte(data, '\n'); i >= 0 {
			line, data = data[:i], data[i+1:]
		} else {
			line, data = data, nil
		}
		if len(line) == 0 {
			continue
		}
		r.Lines++
		var t Tick
		if c.unmarshal(line, &t) != nil || t.Validate() != nil {
			r.Rejected++
			continue
		}
		r.Count++
		r.SumQty += *t.Qty
		num = num + float64(*t.Px*float64(*t.Qty))
	}
	r.Vwap = num / float64(r.SumQty)
	r.NsTotal = time.Since(t0).Nanoseconds()
	return r
}

func fatal(msg string) {
	fmt.Fprintln(os.Stderr, "jsonbench: "+msg)
	os.Exit(1)
}

func corpusDir() string {
	if d := os.Getenv("JSON_CORPUS"); d != "" {
		return d
	}
	exe, err := os.Executable()
	if err == nil {
		// src/go/bin/jsonbench -> ROOT/expected/json
		d := filepath.Join(filepath.Dir(exe), "..", "..", "..", "expected", "json")
		if _, err := os.Stat(d); err == nil {
			return d
		}
	}
	return filepath.Join("expected", "json")
}

func load(name string) []byte {
	b, err := os.ReadFile(filepath.Join(corpusDir(), name))
	if err != nil {
		fatal(err.Error())
	}
	return b
}

func main() {
	test := false
	c := codec{"go", stdjson.Unmarshal, stdjson.Marshal}
	args := os.Args[1:]
	for i := 0; i < len(args); i++ {
		switch args[i] {
		case "--test":
			test = true
		case "--lib":
			if i+1 >= len(args) {
				fatal("--lib needs a value")
			}
			switch args[i+1] {
			case "std":
			case "goccy":
				c = codec{"go-goccy", gojson.Unmarshal, gojson.Marshal}
			default:
				fatal("unknown --lib " + args[i+1])
			}
			i++
		default:
			fatal("unknown arg " + args[i])
		}
	}

	small, medium, large, nested := load("small.json"), load("medium.json"), load("large.json"), load("nested.json")
	stream := load("stream.ndjson")

	var ms0, ms1 runtime.MemStats
	runtime.ReadMemStats(&ms0)
	docs := []struct {
		name string
		r    docResult
	}{
		{"small", benchDoc[Tick](c, small, test)},
		{"medium", benchDoc[BookSnapshot](c, medium, test)},
		{"large", benchDoc[BarSeries](c, large, test)},
		{"nested", benchDoc[Portfolio](c, nested, test)},
	}
	sr := benchStream(c, stream)
	runtime.ReadMemStats(&ms1)

	var sb strings.Builder
	fmt.Fprintf(&sb, `{"lang":%q,"docs":{`, c.name)
	for i, d := range docs {
		if i > 0 {
			sb.WriteByte(',')
		}
		mb := func(ns float64) float64 { return float64(d.r.Bytes) * 1e3 / ns } // MB = 1e6 bytes
		fmt.Fprintf(&sb, `%q:{"bytes":%d,"parse_ns_op":%.1f,"ser_ns_op":%.1f,"parse_mb_s":%.2f,"ser_mb_s":%.2f,"checksum":%s}`,
			d.name, d.r.Bytes, d.r.ParseNsOp, d.r.SerNsOp, mb(d.r.ParseNsOp), mb(d.r.SerNsOp), strconv.Quote(d.r.Checksum))
	}
	msgs := float64(sr.Lines) * 1e9 / float64(sr.NsTotal)
	fmt.Fprintf(&sb, `},"stream":{"lines":%d,"ns_total":%d,"msgs_per_s":%.1f,"count":%d,"rejected":%d,"sum_qty":%d,"vwap":"%.6f"}`,
		sr.Lines, sr.NsTotal, msgs, sr.Count, sr.Rejected, sr.SumQty, sr.Vwap)
	fmt.Fprintf(&sb, `,"alloc_count":%d,"alloc_bytes":%d,"gc_count":%d,"gc_pause_ns":%d}`,
		ms1.Mallocs-ms0.Mallocs, ms1.TotalAlloc-ms0.TotalAlloc, ms1.NumGC-ms0.NumGC, ms1.PauseTotalNs-ms0.PauseTotalNs)
	fmt.Println(sb.String())
}
