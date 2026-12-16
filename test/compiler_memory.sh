#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
# -w: the compiler's warnings are make's to show
${CC:-cc} -std=c99 -O1 -g -w -D_DEFAULT_SOURCE ${CFLAGS:-} test/compiler_memory.c \
  src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c src/fmt.c src/pomarc.c \
  -lpthread -o "$tmp/compiler-memory"
"$tmp/compiler-memory" "$PWD/std" "${1:-100}" "$tmp/input.pmr" "$tmp/big.pmr"
"$tmp/compiler-memory" "$PWD/std" lint "$tmp"
if "$tmp/compiler-memory" "$PWD/std" full > "$tmp/full" 2>&1; then
  echo 'compiler memory: exhaustion unexpectedly succeeded' >&2
  exit 1
else
  code=$?
  test "$code" = 2
  grep -q 'compiler memory is full' "$tmp/full"
fi
echo '4 passed, 0 failed'
