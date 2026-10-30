#!/bin/sh
# Runs every test: test/ok/*.pmr must compile, run, and print their .out file;
# test/err/*.pmr must fail to compile with every "// error: text" they list.
cd "$(dirname "$0")/.."
POMAR="./build/pomar"
pass=0; fail=0
tmp=$(mktemp -d)
for f in test/ok/*.pmr; do
	name=$(basename "$f" .pmr)
	exp="test/ok/$name.out"
	if ! $POMAR build "$f" --quiet -o "$tmp/$name" 2> "$tmp/$name.err"; then
		echo "FAIL $f: does not compile"; sed 's/^/    /' "$tmp/$name.err" | head -20; fail=$((fail+1)); continue
	fi
	"$tmp/$name" > "$tmp/$name.got" 2>&1
	if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/$name.got"; then
		echo "FAIL $f: output differs"; diff "$exp" "$tmp/$name.got" | head -20; fail=$((fail+1)); continue
	fi
	pass=$((pass+1))
done
for f in test/err/*.pmr; do
	if $POMAR check "$f" --quiet 2> "$tmp/err.txt"; then echo "FAIL $f: compiled but should not"; fail=$((fail+1)); continue; fi
	ok=1
	grep -o '// error: .*' "$f" | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do
		if ! grep -qF -- "$want" "$tmp/err.txt"; then echo "FAIL $f: missing error: $want"; sed 's/^/    /' "$tmp/err.txt" | head -10; ok=0; fi
	done < "$tmp/want.txt"
	if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
# a project directory: pomar build dir finds the one file with fn main
if $POMAR build test/project --quiet -o "$tmp/project" 2> "$tmp/project.err" && "$tmp/project" | cmp -s - test/project/expected.out; then
	pass=$((pass+1))
else
	echo "FAIL test/project"; cat "$tmp/project.err"; fail=$((fail+1))
fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
