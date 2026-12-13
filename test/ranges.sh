#!/bin/sh
# Inspect function definitions in every shard. #line directives associate each
# operation with its source even as unrelated checks in put_quoted change.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
pomar=${POMAR:-./build/pomar}
FLAGS=${FLAGS:-}
"$pomar" build test/release/range_sum.pmr --release --emit-c --quiet $FLAGS -o "$tmp/sum"
"$pomar" build bench/json/main.pmr --release --emit-c --quiet $FLAGS -o "$tmp/json"
awk '
    / p_range_sum_sum_from(_[0-9]+)?\(.*\) \{$/ { probe = found = 1 }
    probe && /rt_panic_bounds\(/ { print "range sum retained its bounds check"; bad = 1 }
    /^}/ { probe = 0 }
    END { exit (bad || !found) }
' "$tmp"/sum.*.c
awk '
    NR == FNR {
        if (/^fn (put_quoted|skip_space)\(/) src = 1
        if (src && /set (cursor|parser\.pos) \+= 1/) { op[FNR] = "increment"; inc++ }
        if (src && /let byte = text\.as_bytes\(\)\[cursor\]/) { op[FNR] = "index"; idx++ }
        if (src && /let byte = parser\.text\.as_bytes\(\)\[parser\.pos\]/) op[FNR] = "signed index"
        if (/^}/) src = 0
        next
    }
    / p_json_(put_quoted|skip_space)(_[0-9]+)?\(.*\) \{$/ { probe = 1 }
    /^}/ { probe = 0 }
    probe && /^#line / { line = $2; if ($3 ~ /json.pmr"/ && line in op) seen[line] = 1 }
    probe && /TYG_OVF_SADD/ && op[line] == "increment" { print "checked increment at std/json.pmr line", line; bad = 1 }
    probe && /rt_panic_bounds\(/ {
        if (op[line] == "index") { print "checked cursor at std/json.pmr line", line; bad = 1 }
        if (op[line] == "signed index") signed_check = 1
    }
    END {
        for (line in op) if (op[line] && !seen[line]) { print "missing code for std/json.pmr line", line; bad = 1 }
        exit (bad || inc != 3 || idx != 1 || !signed_check)
    }
' std/json.pmr "$tmp"/json.*.c
echo "range sum and JSON checks passed"
