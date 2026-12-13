#!/bin/sh
# The front end as a library must start over cleanly between checks: test/same_process_recheck_twice.pmr
# checks every test file twice in one process and compares. Built here when it or the compiler is newer.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
driver=build/same_process_recheck_twice
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) driver=$driver.exe ;; esac
src=test/same_process_recheck_twice.pmr
if [ ! -x "$driver" ] || [ "$src" -nt "$driver" ] || [ "$POMAR" -nt "$driver" ] || [ tools/pomarc/pomarc.pmr -nt "$driver" ] || [ src/pomarc.c -nt "$driver" ]; then
	$POMAR build "$src" --quiet --release -o "$driver" || exit 1
fi
exec "$driver" "$@"
