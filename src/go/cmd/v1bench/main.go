// v1bench: SPEC §1 single-process workloads.
package main

import (
	"fmt"
	"math"
	"os"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"time"

	"tlbench/internal/kernel"
)

// field is one key of a result object; Val is already JSON-encoded.
type field struct{ Key, Val string }

type result []field

func (r result) json() string {
	parts := make([]string, len(r))
	for i, f := range r {
		parts[i] = strconv.Quote(f.Key) + ":" + f.Val
	}
	return "{" + strings.Join(parts, ",") + "}"
}

func u(k string, v uint64) field  { return field{k, strconv.FormatUint(v, 10)} }
func i64(k string, v int64) field { return field{k, strconv.FormatInt(v, 10)} }
func f6(k string, d float64) []field {
	return []field{{k, strconv.Quote(kernel.F6(d))}, {k + "_bits", strconv.Quote(kernel.Bits(d))}}
}

func wNoop(test bool) result { return result{} }

func wIntArith(test bool) result {
	N := 50_000_000
	if test {
		N = 100_000
	}
	x := uint32(1)
	acc := uint32(0)
	for i := 0; i < N; i++ {
		x = x*1664525 + 1013904223
		acc = acc + (x % 1000003)
		acc = acc ^ (x >> 11)
	}
	return result{u("acc", uint64(acc))}
}

func wFloatArith(test bool) result {
	N := 20_000_000
	if test {
		N = 100_000
	}
	s, y := 0.0, 1.0
	for i := 0; i < N; i++ {
		d := float64(i) + 1.0
		s = s + math.Sqrt(d)/(d+0.5)
		y = float64(y*0.999999) + (1.0 / d)
	}
	return append(f6("s", s), f6("y", y)...)
}

func wMatmul(test bool) result {
	n := 384
	if test {
		n = 32
	}
	A := make([]float64, n*n)
	B := make([]float64, n*n)
	C := make([]float64, n*n)
	for i := 0; i < n; i++ {
		for j := 0; j < n; j++ {
			A[i*n+j] = float64((i*7+j*3)%101)/101.0 - 0.5
			B[i*n+j] = float64((i*5+j*11)%103)/103.0 - 0.5
		}
	}
	for i := 0; i < n; i++ {
		crow := C[i*n : i*n+n]
		for k := 0; k < n; k++ {
			a := A[i*n+k]
			brow := B[k*n : k*n+n]
			for j := range crow {
				crow[j] = crow[j] + float64(a*brow[j])
			}
		}
	}
	sum := 0.0
	for _, v := range C {
		sum = sum + v
	}
	return append(f6("sum", sum), f6("c00", C[0])...)
}

func wMemSeq(test bool) result {
	M, passes := 16_777_216, 4
	if test {
		M = 65_536
	}
	r := kernel.XorShift32{State: 2463534242}
	arr := make([]uint32, M)
	for i := range arr {
		arr[i] = r.Next()
	}
	acc := uint32(0)
	for p := 0; p < passes; p++ {
		for _, v := range arr {
			acc += v
		}
	}
	return result{u("acc", uint64(acc))}
}

func wMemRandom(test bool) result {
	M, steps := 16_777_216, 16_777_216
	if test {
		M, steps = 65_536, 65_536
	}
	r := kernel.XorShift32{State: 88675123}
	perm := make([]uint32, M)
	for i := range perm {
		perm[i] = uint32(i)
	}
	for i := uint32(M - 1); i >= 1; i-- {
		j := r.Next() % i
		perm[i], perm[j] = perm[j], perm[i]
	}
	p := uint32(0)
	acc := uint32(0)
	for s := 0; s < steps; s++ {
		p = perm[p]
		acc = acc*31 + p
	}
	return result{u("acc", uint64(acc)), u("p", uint64(p))}
}

func sortedChecksum(data []uint32) result {
	acc := uint32(0)
	for i, v := range data {
		acc += v ^ uint32(i)
	}
	return result{u("acc", uint64(acc)), u("first", uint64(data[0])), u("last", uint64(data[len(data)-1]))}
}

func wSortStd(test bool) result {
	N := 4_000_000
	if test {
		N = 10_000
	}
	r := kernel.XorShift32{State: 42}
	data := make([]uint32, N)
	for i := range data {
		data[i] = r.Next()
	}
	slices.Sort(data)
	return sortedChecksum(data)
}

func wHashmap(test bool) result {
	K, keyspace := uint32(2_000_000), uint32(4_000_000)
	if test {
		K, keyspace = 10_000, 20_000
	}
	r := kernel.XorShift32{State: 7}
	m := map[uint32]uint32{}
	for i := uint32(0); i < K; i++ {
		m[r.Next()%keyspace] = i
	}
	size1 := len(m)
	hits := 0
	acc := uint32(0)
	for i := uint32(0); i < K; i++ {
		if v, ok := m[r.Next()%keyspace]; ok {
			hits++
			acc += v
		}
	}
	deleted := 0
	for i := uint32(0); i < K; i++ {
		k := r.Next() % keyspace
		if _, ok := m[k]; ok {
			delete(m, k)
			deleted++
		}
	}
	return result{i64("size1", int64(size1)), i64("hits", int64(hits)), u("acc", uint64(acc)),
		i64("deleted", int64(deleted)), i64("size2", int64(len(m)))}
}

func wMergeSort(test bool) result {
	N := 1_000_000
	if test {
		N = 10_000
	}
	r := kernel.XorShift32{State: 99}
	a := make([]uint32, N)
	b := make([]uint32, N)
	for i := range a {
		a[i] = r.Next()
	}
	for width := 1; width < N; width *= 2 {
		for lo := 0; lo < N; lo += 2 * width {
			mid := min(lo+width, N)
			hi := min(lo+2*width, N)
			i, j, k := lo, mid, lo
			for i < mid && j < hi {
				if a[i] <= a[j] {
					b[k] = a[i]
					i++
				} else {
					b[k] = a[j]
					j++
				}
				k++
			}
			k += copy(b[k:], a[i:mid])
			copy(b[k:], a[j:hi])
		}
		a, b = b, a
	}
	return sortedChecksum(a)
}

func wBinarySearch(test bool) result {
	N, Q := 4_000_000, 2_000_000
	if test {
		N, Q = 10_000, 5_000
	}
	r := kernel.XorShift32{State: 12345}
	A := make([]uint32, N)
	for i := 1; i < N; i++ {
		A[i] = A[i-1] + 1 + (r.Next() % 8)
	}
	maxv := A[N-1]
	found := 0
	acc := uint32(0)
	for q := 0; q < Q; q++ {
		t := r.Next() % (maxv + 1)
		lo, hi := 0, N
		for lo < hi {
			mid := (lo + hi) / 2
			if A[mid] < t {
				lo = mid + 1
			} else {
				hi = mid
			}
		}
		if lo < N && A[lo] == t {
			found++
		}
		acc += uint32(lo)
	}
	return result{i64("found", int64(found)), u("acc", uint64(acc))}
}

func wHashing(test bool) result {
	B := 16_777_216
	if test {
		B = 65_536
	}
	buf := make([]byte, B)
	for j := 0; j < B; j++ {
		uj := uint32(j)
		buf[j] = byte((uj*31 + (uj >> 8)) & 0xFF)
	}
	full := kernel.FNV1a32(buf)
	x := uint32(0)
	for off := 0; off < B; off += 64 {
		x = x*31 + kernel.FNV1a32(buf[off:off+64])
	}
	return result{u("full", uint64(full)), u("chunks_mix", uint64(x))}
}

func wLcsDp(test bool) result {
	L := 4000
	if test {
		L = 200
	}
	r := kernel.XorShift32{State: 2024}
	a := make([]uint32, L)
	b := make([]uint32, L)
	for i := range a {
		a[i] = r.Next() % 4
	}
	for i := range b {
		b[i] = r.Next() % 4
	}
	prev := make([]int32, L+1)
	cur := make([]int32, L+1)
	for i := 1; i <= L; i++ {
		ai := a[i-1]
		for j := 1; j <= L; j++ {
			if ai == b[j-1] {
				cur[j] = prev[j-1] + 1
			} else {
				cur[j] = max(prev[j], cur[j-1])
			}
		}
		prev, cur = cur, prev
	}
	return result{i64("lcs", int64(prev[L]))}
}

func wBfs(test bool) result {
	V, E := 500_000, 3_000_000
	if test {
		V, E = 2_000, 12_000
	}
	r := kernel.XorShift32{State: 31337}
	us := make([]uint32, E)
	vs := make([]uint32, E)
	deg := make([]int32, V)
	for e := 0; e < E; e++ {
		uu := r.Next() % uint32(V)
		vv := r.Next() % uint32(V)
		us[e], vs[e] = uu, vv
		deg[uu]++
	}
	off := make([]int32, V+1)
	for i := 0; i < V; i++ {
		off[i+1] = off[i] + deg[i]
	}
	pos := make([]int32, V)
	copy(pos, off[:V])
	adj := make([]uint32, E)
	for e := 0; e < E; e++ {
		uu := us[e]
		adj[pos[uu]] = vs[e]
		pos[uu]++
	}
	dist := make([]int32, V)
	for i := range dist {
		dist[i] = -1
	}
	dist[0] = 0
	queue := make([]uint32, V)
	head, tail := 0, 1
	for head < tail {
		uu := queue[head]
		head++
		du := dist[uu] + 1
		for _, v := range adj[off[uu]:off[uu+1]] {
			if dist[v] < 0 {
				dist[v] = du
				queue[tail] = v
				tail++
			}
		}
	}
	reached := 0
	var dsum int64
	maxd := int32(0)
	for _, d := range dist {
		if d >= 0 {
			reached++
			dsum += int64(d)
			if d > maxd {
				maxd = d
			}
		}
	}
	return result{i64("reached", int64(reached)), i64("dsum", dsum), i64("maxd", int64(maxd))}
}

func wTradingSeq(test bool) result {
	S, bars := 48, 150_000
	if test {
		bars = 2_000
	}
	d, err := kernel.GenDataset("default", bars)
	if err != nil {
		panic(err)
	}
	res := make([]kernel.Result, S)
	for s := 0; s < S; s++ {
		res[s] = kernel.RunStrategy(s, d)
	}
	a := kernel.AggregateResults(res)
	return result{i64("total_trades", int64(a.TotalTrades)),
		{"sum_equity", strconv.Quote(kernel.F6(a.SumEquity))},
		{"sum_equity_bits", strconv.Quote(kernel.Bits(a.SumEquity))},
		u("strategies_hash", uint64(a.StrategiesHash))}
}

var workloads = map[string]func(bool) result{
	"noop": wNoop, "int_arith": wIntArith, "float_arith": wFloatArith, "matmul": wMatmul,
	"mem_seq": wMemSeq, "mem_random": wMemRandom, "sort_std": wSortStd, "hashmap": wHashmap,
	"merge_sort": wMergeSort, "binary_search": wBinarySearch, "hashing": wHashing,
	"lcs_dp": wLcsDp, "bfs": wBfs, "trading_seq": wTradingSeq,
}

func die(msg string, code int) {
	fmt.Fprintln(os.Stderr, msg)
	os.Exit(code)
}

func main() {
	args := os.Args[1:]
	if len(args) == 0 {
		die("usage: v1bench <workload> [--iters K] [--test]", 1)
	}
	wl := args[0]
	iters := 1
	test := false
	for i := 1; i < len(args); i++ {
		switch args[i] {
		case "--test":
			test = true
		case "--iters":
			if i+1 >= len(args) {
				die("--iters needs a value", 1)
			}
			k, err := strconv.Atoi(args[i+1])
			if err != nil || k < 1 {
				die("bad --iters", 1)
			}
			iters = k
			i++
		default:
			die("unknown arg "+args[i], 1)
		}
	}
	fn, ok := workloads[wl]
	if !ok {
		die("unknown workload "+wl, 1)
	}

	var ms0, ms1 runtime.MemStats
	runtime.ReadMemStats(&ms0)
	times := make([]int64, 0, iters)
	var resStr string
	for it := 0; it < iters; it++ {
		t0 := time.Now()
		r := fn(test)
		el := time.Since(t0).Nanoseconds()
		times = append(times, el)
		s := r.json()
		if it > 0 && s != resStr {
			die("checksum mismatch between iterations", 2)
		}
		resStr = s
	}
	runtime.ReadMemStats(&ms1)

	size := "full"
	if test {
		size = "test"
	}
	ts := make([]string, len(times))
	for i, t := range times {
		ts[i] = strconv.FormatInt(t, 10)
	}
	fmt.Printf(`{"lang":"go","workload":%q,"size":%q,"iters_ns":[%s],"result":%s,"alloc_count":%d,"alloc_bytes":%d,"gc_count":%d,"gc_pause_ns":%d}`+"\n",
		wl, size, strings.Join(ts, ","), resStr,
		ms1.Mallocs-ms0.Mallocs, ms1.TotalAlloc-ms0.TotalAlloc,
		ms1.NumGC-ms0.NumGC, ms1.PauseTotalNs-ms0.PauseTotalNs)
}
