#!/bin/sh
# Changing the worker count must leave every shard in the same order.
cd "$(dirname "$0")/.." || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
pomar=${POMAR:-./build/pomar}
pass=0
fail=0

build() {
	name=$1
	shift
	"$pomar" build test/ok/tui_status.pmr --quiet "$@" -o "$tmp/out" &&
		"$tmp/out" > "$tmp/got" &&
		diff -u test/ok/tui_status.out "$tmp/got" &&
		mv "$tmp/out" "$tmp/$name"
}

shards() {
	build "$@" --emit-c --cc || return 1
	[ -f "$tmp/out.1.c" ] || { echo "expected multiple C files"; return 1; }
	mkdir "$tmp/$1.c" && mv "$tmp"/out.*.c "$tmp/$1.c/"
}

check() {
	if "$@"; then pass=$((pass+1)); else echo "FAIL $*"; fail=$((fail+1)); fi
}

default_c() { shards a && shards b && diff -qr "$tmp/a.c" "$tmp/b.c"; }
jobs_c() { shards one -j 1 && shards four -j 4 && diff -qr "$tmp/one.c" "$tmp/four.c"; }
default_native() { build x && build y && cmp "$tmp/x" "$tmp/y"; }
jobs_native() { build j1 -j 1 && build j4 -j 4 && cmp "$tmp/j1" "$tmp/j4"; }

check default_c
check jobs_c
# Windows PE linkers can embed timestamps and GUIDs in linked executables.
case "$(uname -s)" in
	Linux|Darwin) check default_native; check jobs_native ;;
esac
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
