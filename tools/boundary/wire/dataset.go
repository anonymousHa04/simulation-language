package wire

// SPEC.md §0.1 xorshift32 and §2.1 "default" dataset generator.
// Every product is wrapped in an explicit float64() conversion so the Go
// compiler cannot fuse it into an FMA on arm64 (SPEC §0).

type xorshift32 struct{ s uint32 }

func (r *xorshift32) next() uint32 {
	x := r.s
	x ^= x << 13
	x ^= x >> 17
	x ^= x << 5
	r.s = x
	return x
}

func (r *xorshift32) f64() float64 { return float64(r.next()>>8) / 16777216.0 }

type Dataset struct {
	O, H, L, C []float64
	V          []int64
}

func GenDefault(B int) *Dataset {
	d := &Dataset{make([]float64, B), make([]float64, B), make([]float64, B), make([]float64, B), make([]int64, B)}
	r := xorshift32{12345}
	price := 100.0
	for i := 0; i < B; i++ {
		u1 := r.f64()
		u2 := r.f64()
		u3 := r.f64()
		vint := r.next()
		vol := 0.01
		if (i/5000)%2 != 0 {
			vol = 0.02
		}
		ret := float64((u1 - 0.5) * vol)
		o := price
		c := float64(o * (1.0 + ret))
		mx, mn := o, c
		if c > o {
			mx, mn = c, o
		}
		h := float64(mx * (1.0 + float64(u2*0.005)))
		l := float64(mn * (1.0 - float64(u3*0.005)))
		d.O[i], d.H[i], d.L[i], d.C[i] = o, h, l, c
		d.V[i] = int64(vint%1000000) + 1000
		price = c
	}
	return d
}
