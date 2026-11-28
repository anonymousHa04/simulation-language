# JSON corpus schemas (SPEC §5.3)

All numbers that look like `123.4567` are doubles. Integers are integers, and every integer is below 2^53.
"Validate" means every listed field is present with the listed JSON type. Unknown fields are allowed and ignored.
A document that fails validation is an error (for the stream: count it as `rejected` and skip it).

* **small** (Tick): `{seq:int, ts:int, sym:string, px:double, qty:int, side:"buy"|"sell", venue:string}`
  checksum = `"%d:%d:%.6f:%s:%s" % (seq, qty, px, sym, side)`
* **medium** (BookSnapshot): `{sym:string, ts:int, seq:int, bids:[Level], asks:[Level]}`, Level = `{px:double, qty:int, orders:int}`
  checksum: s = 0.0; for each level in bids then asks, in order: s = s + px * (double)qty; o += orders → `"%.6f:%d" % (s, o)`
* **large** (BarSeries): `{symbol:string, interval:string, bars:[{t:int, o:double, h:double, l:double, c:double, v:int}]}`
  checksum: s = s + c (in order); v summed as int64 → `"%.6f:%d"`
* **nested** (Portfolio): `{portfolio_id:string, as_of:int, accounts:[Account], meta:{source:string, version:int, flags:{intraday:bool, stale:bool}}}`
  Account = `{id:string, currency:string, positions:[Position], limits:{max_notional:double, max_pos:int}}`
  Position = `{sym:string, qty:int, avg_px:double, lots:[{px:double, qty:int, ts:int}], greeks:{delta:double,gamma:double,vega:double,theta:double}, tags:[string]}`
  checksum: traverse accounts → positions → lots in order: s = s + lot.px * (double)lot.qty; n = number of positions; dl = dl + greeks.delta
  → `"%.6f:%d:%.6f" % (s, n, dl)`
* **stream** (NDJSON of Tick): every line with `seq % 1000 == 0` has qty encoded as a string and MUST be rejected by validation.
  Aggregate over the valid lines in file order: count; sum_qty (int64); num = num + px * (double)qty; vwap = num / (double)sum_qty → `"%.6f"`.

Serialization does not have to be byte-identical to the input. It must be valid JSON whose doubles round-trip.
Golden checksums: `checksums.json`.
