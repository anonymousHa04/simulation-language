package main

import (
	stdjson "encoding/json"
	"testing"

	gojson "github.com/goccy/go-json"
)

func TestValidation(t *testing.T) {
	codecs := []codec{{"go", stdjson.Unmarshal, stdjson.Marshal}, {"go-goccy", gojson.Unmarshal, gojson.Marshal}}
	good := `{"seq":1,"ts":2,"sym":"A","px":1.5,"qty":3,"side":"buy","venue":"X"}`
	bad := []string{
		`{"ts":2,"sym":"A","px":1.5,"qty":3,"side":"buy","venue":"X"}`,           // missing seq
		`{"seq":1,"ts":2,"sym":"A","px":1.5,"qty":"3","side":"buy","venue":"X"}`, // qty string
		`{"seq":1,"ts":2,"sym":"A","px":1.5,"qty":3.5,"side":"buy","venue":"X"}`, // qty float
		`{"seq":1,"ts":2,"sym":"A","px":null,"qty":3,"side":"buy","venue":"X"}`,  // px null
		`{"seq":1,"ts":2,"sym":"A","px":"1","qty":3,"side":"buy","venue":"X"}`,   // px string
		`{"seq":1,"ts":2,"sym":7,"px":1.5,"qty":3,"side":"buy","venue":"X"}`,     // sym number
		`{"seq":1,"ts":2,"sym":"A","px":1.5,"qty":3,"side":"hold","venue":"X"}`,  // bad side
		`{"seq":1,"ts":2,"sym":"A","px":1.5,"qty":3,"side":"buy","venue":"X"`,    // malformed
	}
	badPortfolio := `{"portfolio_id":"P","as_of":1,"accounts":[],"meta":{"source":"s","version":1,"flags":{"intraday":true}}}`
	for _, c := range codecs {
		if _, err := parseOne[Tick](c, []byte(good)); err != nil {
			t.Fatalf("%s: good rejected: %v", c.name, err)
		}
		for _, b := range bad {
			if _, err := parseOne[Tick](c, []byte(b)); err == nil {
				t.Errorf("%s: accepted invalid %s", c.name, b)
			}
		}
		if _, err := parseOne[Portfolio](c, []byte(badPortfolio)); err == nil {
			t.Errorf("%s: accepted portfolio missing flags.stale", c.name)
		}
	}
}
