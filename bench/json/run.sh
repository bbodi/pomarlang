#!/bin/sh
# std/json speed on the usual files (twitter, citm_catalog, canada), next to Go's encoding/json
# when go is installed. The files are downloaded once into build/json_bench.
#   bench/json/run.sh
cd "$(dirname "$0")/../.."
out=build/json_bench
mkdir -p "$out/data"
get() {
	[ -s "$out/data/$1" ] || curl -fsSL -o "$out/data/$1" "$2" || { echo "cannot download $1"; exit 1; }
}
get twitter.json https://raw.githubusercontent.com/simdjson/simdjson/master/jsonexamples/twitter.json
get citm_catalog.json https://raw.githubusercontent.com/simdjson/simdjson/master/jsonexamples/citm_catalog.json
get canada.json https://raw.githubusercontent.com/miloyip/nativejson-benchmark/master/data/canada.json
make -s >/dev/null 2>&1 || { echo "build failed"; exit 1; }
./build/pomar build bench/json/main.pmr --release --quiet -o "$out/pomar" || exit 1
"$out/pomar" "$out/data" > "$out/pomar.txt" || exit 1
if command -v go >/dev/null 2>&1 && go build -o "$out/go" bench/json/main.go && "$out/go" "$out/data" > "$out/go.txt"; then
	# the same lines in the same order: file, what, microseconds
	paste -d ' ' "$out/pomar.txt" "$out/go.txt" | awk '{ printf "%-14s %-12s pomar %7d us   go %7d us\n", $1, $2, $3, $6 }'
else
	awk '{ printf "%-14s %-12s pomar %7d us\n", $1, $2, $3 }' "$out/pomar.txt"
fi
