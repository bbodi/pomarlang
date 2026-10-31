#!/bin/sh
# Builds every vendor example; the ones with expected/<name>.out are run and compared.
# The windowed ones (gl, sdl3, raylib) are only built: they need a display.
cd "$(dirname "$0")"
pass=0; fail=0
for f in *.pmr; do
	n=${f%.pmr}
	if ! ../../build/pomar build "$f" --quiet -o "/tmp/pomar_vex_$n" 2>/tmp/pomar_vex_err; then echo "FAIL $f: does not compile"; head -5 /tmp/pomar_vex_err; fail=$((fail+1)); continue; fi
	exp="expected/$n.out"
	if [ ! -f "$exp" ]; then pass=$((pass+1)); continue; fi
	"/tmp/pomar_vex_$n" > "/tmp/pomar_vex_$n.out" 2>/dev/null
	if cmp -s "/tmp/pomar_vex_$n.out" "$exp"; then pass=$((pass+1)); else echo "FAIL $f: output differs"; diff "$exp" "/tmp/pomar_vex_$n.out" | head -5; fail=$((fail+1)); fi
done
echo "$pass vendor examples ok, $fail failed"
[ $fail = 0 ]
