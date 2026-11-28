// Package sim is the transport-independent part of simworker (SPEC §6.1): dataset materialization
// (inline / generated+cached / mmapped shm file), a T-slot job semaphore and job execution.
package sim

import (
	"encoding/binary"
	"fmt"
	"os"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"tlbench/internal/benchpb"
	"tlbench/internal/kernel"
)

// MaxBars bounds generated datasets (the largest spec dataset, long, has 2,000,000).
const MaxBars = 5_000_000

// Bars are the four arrays the kernel needs.
type Bars struct {
	High, Low, Close []float64
	Volume           []uint32
}

func (b Bars) Len() int { return len(b.Close) }

func (b Bars) Truncate(n int) Bars {
	return Bars{b.High[:n], b.Low[:n], b.Close[:n], b.Volume[:n]}
}

type cacheKey struct {
	name string
	bars int
}

type cacheEntry struct {
	once sync.Once
	d    *kernel.Dataset
	err  error
}

type shmMap struct {
	dev, ino uint64
	size     int64
	bars     Bars
}

// Engine executes jobs. Safe for concurrent use.
type Engine struct {
	sem chan struct{}

	mu    sync.Mutex
	cache map[cacheKey]*cacheEntry

	shmPath string
	shmMu   sync.Mutex
	shm     *shmMap
}

func NewEngine(threads int, shmPath string) *Engine {
	return &Engine{sem: make(chan struct{}, threads), cache: map[cacheKey]*cacheEntry{}, shmPath: shmPath}
}

// Dataset returns the generated dataset (name, bars), generating it once per key.
func (e *Engine) Dataset(name string, bars int) (*kernel.Dataset, error) {
	k := cacheKey{name, bars}
	e.mu.Lock()
	ent := e.cache[k]
	if ent == nil {
		ent = &cacheEntry{}
		e.cache[k] = ent
	}
	e.mu.Unlock()
	ent.once.Do(func() { ent.d, ent.err = kernel.GenDataset(name, bars) })
	return ent.d, ent.err
}

// shmBars maps (or re-maps, if the file was replaced) the shm dataset file. Old mappings are never
// unmapped because concurrent jobs may still read them; the control plane only rewrites the file when
// the (dataset, bars) of a job changes, so the leak is bounded in practice.
func (e *Engine) shmBars() (Bars, error) {
	var st syscall.Stat_t
	if err := syscall.Stat(e.shmPath, &st); err != nil {
		return Bars{}, fmt.Errorf("shm stat: %w", err)
	}
	e.shmMu.Lock()
	defer e.shmMu.Unlock()
	if m := e.shm; m != nil && m.dev == uint64(st.Dev) && m.ino == st.Ino && m.size == st.Size {
		return m.bars, nil
	}
	m, err := MapShm(e.shmPath)
	if err != nil {
		return Bars{}, err
	}
	m.dev, m.ino = uint64(st.Dev), st.Ino
	e.shm = m
	return m.bars, nil
}

// MapShm mmaps a dataset file with layout: u64 bars, high[bars] f64, low[bars] f64, close[bars] f64,
// volume[bars] u32 (little-endian; this host is little-endian, so the arrays are used in place).
func MapShm(path string) (*shmMap, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return nil, err
	}
	size := fi.Size()
	if size < 8 {
		return nil, fmt.Errorf("shm file too small")
	}
	mem, err := syscall.Mmap(int(f.Fd()), 0, int(size), syscall.PROT_READ, syscall.MAP_SHARED)
	if err != nil {
		return nil, fmt.Errorf("mmap: %w", err)
	}
	n := int(binary.LittleEndian.Uint64(mem[:8]))
	if int64(8+n*28) != size {
		syscall.Munmap(mem)
		return nil, fmt.Errorf("shm file size %d does not match bars=%d", size, n)
	}
	base := unsafe.Pointer(&mem[8])
	f64 := func(off int) []float64 { return unsafe.Slice((*float64)(unsafe.Add(base, off)), n) }
	b := Bars{f64(0), f64(8 * n), f64(16 * n), unsafe.Slice((*uint32)(unsafe.Add(base, 24*n)), n)}
	return &shmMap{size: size, bars: b}, nil
}

// WriteShm writes bars in the §6.1 layout to path atomically (temp file + rename, so a worker that
// already mapped the old file keeps a valid mapping and notices the new inode).
func WriteShm(path string, b Bars) error {
	n := b.Len()
	buf := make([]byte, 8+28*n)
	binary.LittleEndian.PutUint64(buf, uint64(n))
	off := 8
	for _, arr := range [][]float64{b.High, b.Low, b.Close} {
		for _, v := range arr {
			binary.LittleEndian.PutUint64(buf[off:], *(*uint64)(unsafe.Pointer(&v)))
			off += 8
		}
	}
	for _, v := range b.Volume {
		binary.LittleEndian.PutUint32(buf[off:], v)
		off += 4
	}
	tmp := fmt.Sprintf("%s.tmp.%d", path, os.Getpid())
	if err := os.WriteFile(tmp, buf, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

// materialize returns the bars for req.
func (e *Engine) materialize(req *benchpb.JobRequest) (Bars, error) {
	bars := int(req.Bars)
	if req.ShipData {
		b := Bars{req.High, req.Low, req.Close, req.Volume}
		n := b.Len()
		if n == 0 || len(b.High) != n || len(b.Low) != n || len(b.Volume) != n || (bars != 0 && bars != n) {
			return Bars{}, fmt.Errorf("inline data length mismatch")
		}
		return b, nil
	}
	if bars <= 0 || bars > MaxBars {
		return Bars{}, fmt.Errorf("bars must be in 1..%d", MaxBars)
	}
	if e.shmPath != "" {
		b, err := e.shmBars()
		if err != nil {
			return Bars{}, err
		}
		if b.Len() < bars {
			return Bars{}, fmt.Errorf("shm has %d bars, job needs %d", b.Len(), bars)
		}
		return b.Truncate(bars), nil
	}
	name := req.Dataset
	if name == "" {
		name = "default"
	}
	d, err := e.Dataset(name, bars)
	if err != nil {
		return Bars{}, err
	}
	return Bars{d.High, d.Low, d.Close, d.Volume}, nil
}

// Run executes a job. decode is the transport's request-decode time; decode_ns = decode + dataset
// materialization (semaphore wait excluded). Blocks while all T job slots are busy.
func (e *Engine) Run(req *benchpb.JobRequest, decode time.Duration) (*benchpb.JobResponse, error) {
	e.sem <- struct{}{}
	defer func() { <-e.sem }()
	tm := time.Now()
	b, err := e.materialize(req)
	if err != nil {
		return nil, err
	}
	decodeNs := (decode + time.Since(tm)).Nanoseconds()
	if req.StrategyCount == 0 {
		return nil, fmt.Errorf("strategy_count must be > 0")
	}
	t0 := time.Now()
	res := make([]*benchpb.StrategyResult, 0, req.StrategyCount)
	for s := int(req.StrategyStart); s < int(req.StrategyStart+req.StrategyCount); s++ {
		fast, slow, th := kernel.Params(s)
		r := kernel.Simulate(fast, slow, th, b.High, b.Low, b.Close, b.Volume)
		res = append(res, &benchpb.StrategyResult{
			S: uint32(s), Trades: uint32(r.Trades), Wins: uint32(r.Wins), Losses: uint32(r.Losses),
			FinalEquity: r.FinalEquity, MaxDd: r.MaxDD,
		})
	}
	return &benchpb.JobResponse{JobId: req.JobId, Results: res, ComputeNs: uint64(time.Since(t0).Nanoseconds()), DecodeNs: uint64(decodeNs)}, nil
}
