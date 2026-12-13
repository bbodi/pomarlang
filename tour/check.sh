#!/bin/sh
# Checks (--deny-warnings) and runs every chapter of the language tour.
set -eu

POMAR="${POMAR:-$(dirname "$0")/../build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac
cd "$(dirname "$0")"

pass=0
for f in [0-9]*.pmr; do
    "$POMAR" check "$f" --deny-warnings --quiet
    "$POMAR" run "$f" --quiet > /dev/null 2>&1
    pass=$((pass + 1))
done
echo "$pass passed, 0 failed"
