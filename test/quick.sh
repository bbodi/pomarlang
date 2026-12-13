#!/bin/sh
# The fast suite, a few seconds: test/quick.pmr, built here when it or the compiler is newer than
# its last build. A release build: the front end it carries checks hundreds of files in this process.
# POMAR, FLAGS, RUN and JOBS as that file says.
cd "$(dirname "$0")/.."
unset POMAR_MEMREPORT   # golden output uses the fixture's build default
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
export POMAR FLAGS RUN JOBS
driver=build/quick
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) driver=build/quick.exe ;; esac
if [ ! -x "$driver" ] || [ test/quick.pmr -nt "$driver" ] || [ "$POMAR" -nt "$driver" ] || [ tools/pomarc/pomarc.pmr -nt "$driver" ] || [ src/pomarc.c -nt "$driver" ] || [ -n "$(find std -newer "$driver" -name '*.pmr' | head -1)" ]; then
	echo "== building the quick test driver $driver (release build, a minute or two)"
	$POMAR build test/quick.pmr --quiet --release -o "$driver" || exit 1
fi
echo "== testing large generic and match cases"
sh test/large_cases.sh || exit 1
echo "== running the quick tests with $POMAR"
exec "$driver"
