#!/bin/sh
# The fast suite, a few seconds: test/quick.pmr, built here when it or the compiler is newer than
# its last build. A release build: the front end it carries checks hundreds of files in this process.
# POMAR, FLAGS, RUN and JOBS as that file says.
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR FLAGS RUN JOBS
driver=build/quick
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) driver=build/quick.exe ;; esac
if [ ! -x "$driver" ] || [ test/quick.pmr -nt "$driver" ] || [ "$POMAR" -nt "$driver" ] || [ tools/pomarc/pomarc.pmr -nt "$driver" ] || [ src/api.c -nt "$driver" ] || [ -n "$(find std -newer "$driver" -name '*.pmr' | head -1)" ]; then
	$POMAR build test/quick.pmr --quiet --release -o "$driver" || exit 1
fi
exec "$driver"
