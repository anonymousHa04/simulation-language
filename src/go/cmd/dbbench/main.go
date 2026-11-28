// dbbench: SPEC §5.4 with pgx/v5 (pgxpool, 16 conns), go-redis/v9 and nats.go.
//
// Extra flags (defaults match the spec; only used to isolate test runs from other agents):
//
//	--table NAME     PostgreSQL table (default "ticks")
//	--subject NAME   NATS pub/sub subject (default "ticks"); request/reply uses "<subject>.rr"
//	--pg URL, --redis ADDR, --nats URL  connection overrides
package main

import (
	"context"
	"flag"
	"fmt"
	"math"
	"os"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/nats-io/nats.go"
	"github.com/redis/go-redis/v9"

	"tlbench/internal/kernel"
)

const (
	tsBase    = int64(1700000000000000)
	poolConns = 16
)

type phase struct {
	name    string
	ops     int
	nsTotal int64
	lat     []time.Duration // nil => percentiles null
}

func pct(sorted []time.Duration, p float64) float64 {
	idx := int(math.Ceil(p*float64(len(sorted)))) - 1
	if idx < 0 {
		idx = 0
	}
	return float64(sorted[idx].Nanoseconds()) / 1e3
}

func (p phase) json() string {
	ps := "null"
	p95, p99 := "null", "null"
	if len(p.lat) > 0 {
		s := slices.Clone(p.lat)
		slices.Sort(s)
		ps = strconv.FormatFloat(pct(s, 0.50), 'f', 3, 64)
		p95 = strconv.FormatFloat(pct(s, 0.95), 'f', 3, 64)
		p99 = strconv.FormatFloat(pct(s, 0.99), 'f', 3, 64)
	}
	return fmt.Sprintf(`%q:{"ops":%d,"ns_total":%d,"ops_per_s":%.1f,"p50_us":%s,"p95_us":%s,"p99_us":%s}`,
		p.name, p.ops, p.nsTotal, float64(p.ops)*1e9/float64(p.nsTotal), ps, p95, p99)
}

type row struct {
	sym string
	ts  int64
	px  float64
	qty int32
}

var closes []float64

func mkRow(r int) row {
	return row{"SYM" + strconv.Itoa(r%50), tsBase + int64(r)*1000, closes[r%10000], int32(100 + r%900)}
}

func die(format string, a ...any) {
	fmt.Fprintf(os.Stderr, "dbbench: "+format+"\n", a...)
	os.Exit(1)
}

func must(err error, what string) {
	if err != nil {
		die("%s: %v", what, err)
	}
}

func main() {
	table := flag.String("table", "ticks", "PostgreSQL table name")
	subject := flag.String("subject", "ticks", "NATS subject")
	pgURL := flag.String("pg", "postgres://127.0.0.1:5432/bench?sslmode=disable", "PostgreSQL URL (user defaults to OS user)")
	redisAddr := flag.String("redis", "127.0.0.1:6379", "Redis address")
	natsURL := flag.String("nats", "nats://127.0.0.1:4222", "NATS URL")
	flag.Parse()

	d, _ := kernel.GenDataset("default", 10000)
	closes = d.Close
	ctx := context.Background()
	var phases []phase

	// ---------------- PostgreSQL ----------------
	cfg, err := pgxpool.ParseConfig(*pgURL)
	must(err, "pg config")
	cfg.MaxConns = poolConns
	cfg.MinConns = poolConns
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	must(err, "pg connect")
	defer pool.Close()

	T := pgx.Identifier{*table}.Sanitize()
	idx := pgx.Identifier{*table + "_sym_ts"}.Sanitize()
	_, err = pool.Exec(ctx, "DROP TABLE IF EXISTS "+T)
	must(err, "drop")
	_, err = pool.Exec(ctx, "CREATE TABLE "+T+" (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)")
	must(err, "create")
	_, err = pool.Exec(ctx, "CREATE INDEX "+idx+" ON "+T+" (sym, ts)")
	must(err, "create index")

	insertSQL := "INSERT INTO " + T + " (sym, ts, px, qty) VALUES ($1, $2, $3, $4)"
	pointSQL := "SELECT id, sym, ts, px, qty FROM " + T + " WHERE id = $1"
	rangeSQL := "SELECT id, sym, ts, px, qty FROM " + T + " WHERE sym = $1 AND ts >= $2 ORDER BY ts LIMIT 100"

	// 1. pg_single_insert (one connection, autocommit, prepared via pgx's statement cache)
	{
		conn, err := pool.Acquire(ctx)
		must(err, "acquire")
		lat := make([]time.Duration, 0, 10000)
		t0 := time.Now()
		for r := 0; r < 10000; r++ {
			x := mkRow(r)
			s := time.Now()
			_, err := conn.Exec(ctx, insertSQL, x.sym, x.ts, x.px, x.qty)
			lat = append(lat, time.Since(s))
			must(err, "single insert")
		}
		phases = append(phases, phase{"pg_single_insert", 10000, time.Since(t0).Nanoseconds(), lat})
		conn.Release()
	}

	// 2. pg_batch_insert: 200 multi-row INSERTs of 1000 rows (4000 parameters each)
	{
		var sb strings.Builder
		sb.WriteString("INSERT INTO " + T + " (sym, ts, px, qty) VALUES ")
		for i := 0; i < 1000; i++ {
			if i > 0 {
				sb.WriteByte(',')
			}
			fmt.Fprintf(&sb, "($%d,$%d,$%d,$%d)", 4*i+1, 4*i+2, 4*i+3, 4*i+4)
		}
		batchSQL := sb.String()
		conn, err := pool.Acquire(ctx)
		must(err, "acquire")
		args := make([]any, 4000)
		t0 := time.Now()
		for b := 0; b < 200; b++ {
			for i := 0; i < 1000; i++ {
				x := mkRow(10000 + b*1000 + i)
				args[4*i], args[4*i+1], args[4*i+2], args[4*i+3] = x.sym, x.ts, x.px, x.qty
			}
			_, err := conn.Exec(ctx, batchSQL, args...)
			must(err, "batch insert")
		}
		phases = append(phases, phase{"pg_batch_insert", 200000, time.Since(t0).Nanoseconds(), nil})
		conn.Release()
	}

	// verification after phase 2
	var vCount, vSum int64
	must(pool.QueryRow(ctx, "SELECT count(*), sum(qty) FROM "+T).Scan(&vCount, &vSum), "verify")
	var expSum int64
	for r := 0; r < 210000; r++ {
		expSum += int64(100 + r%900)
	}
	if vCount != 210000 || vSum != expSum {
		die("verify failed: count=%d sum=%d expected 210000/%d", vCount, vSum, expSum)
	}

	scanRow := func(rw pgx.Row) error {
		var id int64
		var x row
		return rw.Scan(&id, &x.sym, &x.ts, &x.px, &x.qty)
	}

	// 3. pg_point_read
	{
		conn, err := pool.Acquire(ctx)
		must(err, "acquire")
		lat := make([]time.Duration, 0, 10000)
		t0 := time.Now()
		for k := 0; k < 10000; k++ {
			id := int64(1 + (k*7919)%200000)
			s := time.Now()
			err := scanRow(conn.QueryRow(ctx, pointSQL, id))
			lat = append(lat, time.Since(s))
			must(err, "point read")
		}
		phases = append(phases, phase{"pg_point_read", 10000, time.Since(t0).Nanoseconds(), lat})
		conn.Release()
	}

	// 4. pg_range_read
	{
		conn, err := pool.Acquire(ctx)
		must(err, "acquire")
		lat := make([]time.Duration, 0, 2000)
		total := 0
		t0 := time.Now()
		for k := 0; k < 2000; k++ {
			sym := "SYM" + strconv.Itoa(k%50)
			ts := tsBase + int64((k*104729)%200000)*1000
			s := time.Now()
			rows, err := conn.Query(ctx, rangeSQL, sym, ts)
			must(err, "range read")
			for rows.Next() {
				must(scanRow(rows), "range scan")
				total++
			}
			must(rows.Err(), "range rows")
			lat = append(lat, time.Since(s))
		}
		phases = append(phases, phase{"pg_range_read", 2000, time.Since(t0).Nanoseconds(), lat})
		conn.Release()
		if total == 0 {
			die("range reads returned no rows")
		}
	}

	// 5. pg_concurrent: 16 goroutines, each holding its own pool connection, 2000 ops each
	{
		const clients, perClient = 16, 2000
		lats := make([][]time.Duration, clients)
		var wg sync.WaitGroup
		var failed atomic.Value
		start := make(chan struct{})
		conns := make([]*pgxpool.Conn, clients)
		for c := range conns {
			conns[c], err = pool.Acquire(ctx)
			must(err, "acquire")
		}
		for c := 0; c < clients; c++ {
			wg.Add(1)
			go func(c int) {
				defer wg.Done()
				conn := conns[c]
				l := make([]time.Duration, 0, perClient)
				<-start
				for k := 0; k < perClient; k++ {
					s := time.Now()
					var err error
					if k%2 == 0 {
						id := int64(1 + ((c*perClient+k)*7919)%200000)
						err = scanRow(conn.QueryRow(ctx, pointSQL, id))
					} else {
						x := mkRow(300000 + c*perClient + k)
						_, err = conn.Exec(ctx, insertSQL, x.sym, x.ts, x.px, x.qty)
					}
					l = append(l, time.Since(s))
					if err != nil {
						failed.Store(err)
						return
					}
				}
				lats[c] = l
			}(c)
		}
		t0 := time.Now()
		close(start)
		wg.Wait()
		ns := time.Since(t0).Nanoseconds()
		for _, c := range conns {
			c.Release()
		}
		if e := failed.Load(); e != nil {
			die("concurrent: %v", e)
		}
		phases = append(phases, phase{"pg_concurrent", clients * perClient, ns, slices.Concat(lats...)})
	}

	// extra: pg_copy (COPY FROM STDIN via pgx.CopyFrom) of rows 10000..209999 into a separate table
	{
		CT := pgx.Identifier{*table + "_copy"}.Sanitize()
		_, err := pool.Exec(ctx, "DROP TABLE IF EXISTS "+CT)
		must(err, "drop copy")
		_, err = pool.Exec(ctx, "CREATE TABLE "+CT+" (id BIGSERIAL PRIMARY KEY, sym TEXT NOT NULL, ts BIGINT NOT NULL, px DOUBLE PRECISION NOT NULL, qty INTEGER NOT NULL)")
		must(err, "create copy")
		r := 10000
		src := pgx.CopyFromFunc(func() ([]any, error) {
			if r >= 210000 {
				return nil, nil
			}
			x := mkRow(r)
			r++
			return []any{x.sym, x.ts, x.px, x.qty}, nil
		})
		t0 := time.Now()
		n, err := pool.CopyFrom(ctx, pgx.Identifier{*table + "_copy"}, []string{"sym", "ts", "px", "qty"}, src)
		ns := time.Since(t0).Nanoseconds()
		must(err, "copy")
		if n != 200000 {
			die("copy inserted %d rows", n)
		}
		phases = append(phases, phase{"pg_copy", 200000, ns, nil})
		_, err = pool.Exec(ctx, "DROP TABLE "+CT)
		must(err, "drop copy")
	}

	// ---------------- Redis ----------------
	{
		rdb := redis.NewClient(&redis.Options{Addr: *redisAddr, PoolSize: 1})
		defer rdb.Close()
		must(rdb.Ping(ctx).Err(), "redis ping")
		val := strings.Repeat("v", 100)
		keys := make([]string, 200000)
		for i := range keys {
			keys[i] = "k:" + strconv.Itoa(i)
		}

		// 6. redis_set_get
		lat := make([]time.Duration, 0, 100000)
		t0 := time.Now()
		for i := 0; i < 50000; i++ {
			s := time.Now()
			err := rdb.Set(ctx, keys[i], val, 0).Err()
			lat = append(lat, time.Since(s))
			must(err, "redis set")
		}
		for i := 0; i < 50000; i++ {
			s := time.Now()
			v, err := rdb.Get(ctx, keys[i]).Result()
			lat = append(lat, time.Since(s))
			must(err, "redis get")
			if len(v) != 100 {
				die("redis get returned %d bytes", len(v))
			}
		}
		phases = append(phases, phase{"redis_set_get", 100000, time.Since(t0).Nanoseconds(), lat})

		// 7. redis_pipeline
		t0 = time.Now()
		for b := 0; b < 2000; b++ {
			pipe := rdb.Pipeline()
			for i := 0; i < 100; i++ {
				pipe.Set(ctx, keys[b*100+i], val, 0)
			}
			_, err := pipe.Exec(ctx)
			must(err, "redis pipeline")
		}
		phases = append(phases, phase{"redis_pipeline", 200000, time.Since(t0).Nanoseconds(), nil})
	}

	// ---------------- NATS ----------------
	{
		subConn, err := nats.Connect(*natsURL)
		must(err, "nats connect")
		defer subConn.Close()
		pubConn, err := nats.Connect(*natsURL)
		must(err, "nats connect")
		defer pubConn.Close()

		// 8. nats_pubsub
		const nMsgs = 500000
		var got atomic.Int64
		done := make(chan struct{})
		sub, err := subConn.Subscribe(*subject, func(m *nats.Msg) {
			if got.Add(1) == nMsgs {
				close(done)
			}
		})
		must(err, "nats subscribe")
		must(sub.SetPendingLimits(-1, -1), "pending limits")
		must(subConn.Flush(), "nats flush")
		payload := make([]byte, 128)
		for i := range payload {
			payload[i] = 'x'
		}
		t0 := time.Now()
		for i := 0; i < nMsgs; i++ {
			must(pubConn.Publish(*subject, payload), "nats publish")
		}
		must(pubConn.Flush(), "nats flush")
		select {
		case <-done:
		case <-time.After(60 * time.Second):
			die("nats pubsub: received %d of %d", got.Load(), nMsgs)
		}
		phases = append(phases, phase{"nats_pubsub", nMsgs, time.Since(t0).Nanoseconds(), nil})
		sub.Unsubscribe()

		// 9. nats_request_reply (responder on its own connection)
		rrSubject := *subject + ".rr"
		resp, err := subConn.Subscribe(rrSubject, func(m *nats.Msg) { m.Respond(m.Data) })
		must(err, "nats responder")
		defer resp.Unsubscribe()
		must(subConn.Flush(), "nats flush")
		lat := make([]time.Duration, 0, 10000)
		t0 = time.Now()
		for i := 0; i < 10000; i++ {
			s := time.Now()
			m, err := pubConn.Request(rrSubject, payload, 5*time.Second)
			lat = append(lat, time.Since(s))
			must(err, "nats request")
			if len(m.Data) != len(payload) {
				die("nats reply size %d", len(m.Data))
			}
		}
		phases = append(phases, phase{"nats_request_reply", 10000, time.Since(t0).Nanoseconds(), lat})
	}

	parts := make([]string, len(phases))
	for i, p := range phases {
		parts[i] = p.json()
	}
	fmt.Printf(`{"lang":"go","phases":{%s},"verify":{"count":%d,"sum_qty":%d,"expected_count":210000,"expected_sum_qty":%d,"ok":true}}`+"\n",
		strings.Join(parts, ","), vCount, vSum, expSum)
}
