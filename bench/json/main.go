// The same measurements as main.pmr with Go's encoding/json, for comparison.
package main

import (
	"encoding/json"
	"fmt"
	"os"
	"time"
)

const runs = 20

type Geometry struct {
	Type        string        `json:"type"`
	Coordinates [][][]float64 `json:"coordinates"`
}

type Feature struct {
	Type       string `json:"type"`
	Properties struct {
		Name string `json:"name"`
	} `json:"properties"`
	Geometry Geometry `json:"geometry"`
}

type Collection struct {
	Type     string    `json:"type"`
	Features []Feature `json:"features"`
}

func read(path string) []byte {
	data, err := os.ReadFile(path)
	if err != nil {
		panic(err)
	}
	return data
}

func main() {
	dir := os.Args[1]
	for _, name := range []string{"twitter", "citm_catalog", "canada"} {
		data := read(dir + "/" + name + ".json")
		bp, be := time.Hour, time.Hour
		for i := 0; i < runs; i++ {
			t0 := time.Now()
			var v any
			if err := json.Unmarshal(data, &v); err != nil {
				panic(err)
			}
			p := time.Since(t0)
			t1 := time.Now()
			if _, err := json.Marshal(v); err != nil {
				panic(err)
			}
			bp, be = min(bp, p), min(be, time.Since(t1))
		}
		fmt.Printf("%s parse %d\n%s encode %d\n", name, bp.Microseconds(), name, be.Microseconds())
	}
	data := read(dir + "/canada.json")
	bd, be := time.Hour, time.Hour
	for i := 0; i < runs; i++ {
		t0 := time.Now()
		var c Collection
		if err := json.Unmarshal(data, &c); err != nil {
			panic(err)
		}
		d := time.Since(t0)
		t1 := time.Now()
		if _, err := json.Marshal(c); err != nil {
			panic(err)
		}
		bd, be = min(bd, d), min(be, time.Since(t1))
	}
	fmt.Printf("canada typed_decode %d\ncanada typed_encode %d\n", bd.Microseconds(), be.Microseconds())
}
