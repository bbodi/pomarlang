#!/bin/sh
# Runs every test: test/ok/*.pmr must compile, run, and print their .out file;
# test/err/*.pmr must fail to compile with every "// error: text" they list.
# If test/ok/<name>.aborts exists, the program must exit nonzero, its stdout must
# match <name>.out, and every nonblank line of <name>.stderr must be in its stderr.
# FLAGS adds build flags, RUN runs the programs: FLAGS="--target windows-x64" RUN=wine test/run.sh
# <name>.<os>.out replaces <name>.out on that OS. <name>.skip lists, one per line, the OSes
# and runners (wine) the test does not run on.
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
pass=0; fail=0; skip=0
tmp=$(mktemp -d)
# the OS the programs are built for: the --target in FLAGS, else this machine's
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
for f in test/ok/*.pmr; do
	name=$(basename "$f" .pmr)
	if [ -f "test/ok/$name.skip" ] && grep -qxE "$skips" "test/ok/$name.skip"; then skip=$((skip+1)); continue; fi
	exp="test/ok/$name.out"
	[ -f "test/ok/$name.$tos.out" ] && exp="test/ok/$name.$tos.out"
	if ! $POMAR build "$f" --quiet $FLAGS -o "$tmp/$name" 2> "$tmp/$name.err"; then
		echo "FAIL $f: does not compile"; sed 's/^/    /' "$tmp/$name.err" | head -20; fail=$((fail+1)); continue
	fi
	if [ -f "test/ok/$name.aborts" ]; then
		$RUN "$tmp/$name" > "$tmp/$name.got" 2> "$tmp/$name.stderr"
		code=$?
		if [ $code = 0 ]; then echo "FAIL $f: should abort but exited 0"; fail=$((fail+1)); continue; fi
		if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/$name.got"; then
			echo "FAIL $f: stdout differs"; diff "$exp" "$tmp/$name.got" | head -20; fail=$((fail+1)); continue
		fi
		bad=0
		if [ -f "test/ok/$name.stderr" ]; then
			while IFS= read -r want; do
				case "$want" in *[![:space:]]*) ;; *) continue ;; esac
				if ! grep -qF -- "$want" "$tmp/$name.stderr"; then
					echo "FAIL $f: stderr lacks: $want"; sed 's/^/    /' "$tmp/$name.stderr" | head -5; bad=1
				fi
			done < "test/ok/$name.stderr"
		fi
		if [ $bad = 1 ]; then fail=$((fail+1)); continue; fi
		pass=$((pass+1))
		continue
	fi
	$RUN "$tmp/$name" > "$tmp/$name.got" 2>&1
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
# project directories (test/project, test/project_*): pomar build dir finds the one file with fn main
for dir in test/project test/project_*; do
	[ -f "$dir/expected.out" ] || continue
	exp="$dir/expected.out"
	[ -f "$dir/expected.$tos.out" ] && exp="$dir/expected.$tos.out"
	if $POMAR build "$dir" --quiet $FLAGS -o "$tmp/project" 2> "$tmp/project.err" && $RUN "$tmp/project" | cmp -s - "$exp"; then
		pass=$((pass+1))
	else
		echo "FAIL $dir"; cat "$tmp/project.err"; fail=$((fail+1))
	fi
done
# std/os reads all of a big stdin, past its first buffer, and sees the arguments
if $POMAR build test/stdin/big.pmr --quiet -o "$tmp/stdin" 2> "$tmp/stdin.err" &&
	awk 'BEGIN { for (i = 0; i < 200000; i++) printf "%c", 65 + (i % 26) }' | "$tmp/stdin" x y | grep -qx "200000 bytes, sum 15499928, args 2"; then pass=$((pass+1))
else echo "FAIL test/stdin/big.pmr"; cat "$tmp/stdin.err"; fail=$((fail+1)); fi
# OS files: pomar check --os reads another OS's files; a file for another OS is not built by name
for os in linux macos windows wasm; do
	if $POMAR check test/project_os --os $os --quiet 2> "$tmp/os.err"; then pass=$((pass+1)); else echo "FAIL test/project_os --os $os"; cat "$tmp/os.err"; fail=$((fail+1)); fi
done
if $POMAR build test/project_os/tool_windows.pmr --quiet -o "$tmp/tool" 2> "$tmp/os.err"; then echo "FAIL tool_windows.pmr built on this OS"; fail=$((fail+1))
elif grep -qF "is a file for windows" "$tmp/os.err"; then pass=$((pass+1)); else echo "FAIL tool_windows.pmr: wrong error"; cat "$tmp/os.err"; fail=$((fail+1)); fi
# the declarations of the builtins in std all resolve
if POMAR_RESOLVE_DECLS=1 $POMAR check test/lint/decls.pmr --quiet 2> "$tmp/lint.err"; then pass=$((pass+1)); else echo "FAIL std builtin declarations"; cat "$tmp/lint.err"; fail=$((fail+1)); fi
# a call of a builtin maps to its std declaration
POMAR_DECL_MAP=1 $POMAR check test/lint/decl_map.pmr --quiet 2>&1 | grep '^test/lint' | sed 's|[^ :]*/||g; s|\.pmr:[0-9]*$|.pmr|' > "$tmp/map.got"
if cmp -s "$tmp/map.got" test/lint/decl_map.expected; then pass=$((pass+1)); else echo "FAIL builtin call to declaration map"; diff test/lint/decl_map.expected "$tmp/map.got" | head; fail=$((fail+1)); fi
# release builds (wrapping, truncation): test/release.sh prints its own "N passed, M failed" last
sh test/release.sh > "$tmp/release.out" 2>&1
sed '$d' "$tmp/release.out"
rel=$(tail -n 1 "$tmp/release.out")
rp=${rel%% passed*}
rf=${rel#*, }; rf=${rf%% failed*}
case "$rp$rf" in *[!0-9]*|"") echo "FAIL test/release.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+rp)); fail=$((fail+rf)) ;; esac
# wasm: a few programs again under node (skipped without `make wasm` and node)
sh test/wasm.sh > "$tmp/wasm.out" 2>&1
sed '$d' "$tmp/wasm.out" | grep -v '^$'
wr=$(tail -n 1 "$tmp/wasm.out")
wp=${wr%% passed*}
wf=${wr#*, }; wf=${wf%% failed*}
case "$wp$wf" in *[!0-9]*|"") echo "FAIL test/wasm.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+wp)); fail=$((fail+wf)) ;; esac
# --target web: the event ring and preload under a node stand-in, and Firefox when there is one
sh test/web.sh > "$tmp/web.out" 2>&1
sed '$d' "$tmp/web.out" | grep -v '^$'
wr=$(tail -n 1 "$tmp/web.out")
wp=${wr%% passed*}
wf=${wr#*, }; wf=${wf%% failed*}
case "$wp$wf" in *[!0-9]*|"") echo "FAIL test/web.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+wp)); fail=$((fail+wf)) ;; esac
# vendor/gl on a fake WebGL2 under node (skipped like wasm.sh)
sh test/webgl.sh > "$tmp/webgl.out" 2>&1
sed '$d' "$tmp/webgl.out" | grep -v '^$'
gr=$(tail -n 1 "$tmp/webgl.out")
gp=${gr%% passed*}
gf=${gr#*, }; gf=${gf%% failed*}
case "$gp$gf" in *[!0-9]*|"") echo "FAIL test/webgl.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+gp)); fail=$((fail+gf)) ;; esac
# the C ABI matrix: structs by value to C, in every native build mode
sh test/abi.sh > "$tmp/abi.out" 2>&1
sed '$d' "$tmp/abi.out" | grep -v '^$'
ar=$(tail -n 1 "$tmp/abi.out")
ap=${ar%% passed*}
af=${ar#*, }; af=${af%% failed*}
case "$ap$af" in *[!0-9]*|"") echo "FAIL test/abi.sh: no summary line"; fail=$((fail+1)) ;; *) pass=$((pass+ap)); fail=$((fail+af)) ;; esac
rm -rf "$tmp"
[ $skip = 0 ] || echo "skipped $skip on $tos${RUN:+ under $RUN} (their .skip files)"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
