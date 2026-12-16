#!/bin/sh
# The front end as a library must start over cleanly between checks: test/same_process_recheck_twice.pmr
# checks every test file twice in one process and compares. Built here when it, the compiler or a front end source it embeds is newer.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
driver=build/same_process_recheck_twice
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) driver=$driver.exe ;; esac
src=test/same_process_recheck_twice.pmr
# The driver embeds the front end: the #c_source files of tools/pomarc/pomarc.pmr, the headers and the parts
# check.c includes. A fixed external POMAR does not change when those do, so they are checked by their own time.
stale() {
	embedded=$(sed -n 's|^[[:space:]]*#c_source("\([^"]*\)").*|tools/pomarc/\1|p' tools/pomarc/pomarc.pmr) || return 0
	for file in "$src" test/same_process_recheck_roots.c tools/pomarc/*.pmr src/*.h src/check/*.c $embedded; do
		if [ ! -f "$file" ] || [ "$file" -nt "$driver" ]; then return 0; fi
	done
	return 1
}
if [ ! -x "$driver" ] || [ "$POMAR" -nt "$driver" ] || stale; then
	$POMAR build "$src" --quiet --release -o "$driver" || exit 1
fi
exec "$driver" "$@"
