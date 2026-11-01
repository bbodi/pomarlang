#!/bin/sh
# Replaces inc/ and src/ with BearSSL at commit $1, keeping only the C files ../tls.c reaches.
# Needs curl, cc, nm and python3. Run from this folder.
set -e
commit=${1:?usage: sh update.sh <commit>}
work=$(mktemp -d)
curl -sSfL -o "$work/b.tgz" "https://www.bearssl.org/gitweb/?p=BearSSL;a=snapshot;h=$commit;sf=tgz"
mkdir "$work/x" "$work/o"
tar -xzf "$work/b.tgz" -C "$work/x"
src=$(echo "$work"/x/*)
# every file to an object named dir_file.o
(cd "$src/src" && find . -name '*.c' | sed 's|^\./||' | while read -r f; do
	cc -O1 -w -I../inc -I. -c "$f" -o "$work/o/$(echo "$f" | tr / _ | sed 's/\.c$/.o/')"
done)
cc -O1 -w -I"$src/inc" -c ../tls.c -o "$work/tls.o"
python3 -I - "$work/o" "$work/tls.o" > "$work/need.txt" <<'PY'
import os, subprocess, sys
objdir, glue = sys.argv[1], sys.argv[2]
def syms(o):
    d, u = set(), set()
    for line in subprocess.run(["nm", o], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 2 and p[0] == "U": u.add(p[1])
        elif len(p) == 3 and p[1] in "TDRBC": d.add(p[2])
    return d, u
defs, undefs = {}, {}
for f in os.listdir(objdir):
    d, u = syms(os.path.join(objdir, f))
    undefs[f] = u
    for s in d: defs[s] = f
need, todo = set(), list(syms(glue)[1])
while todo:
    f = defs.get(todo.pop())
    if f and f not in need:
        need.add(f)
        todo.extend(undefs[f])
for f in sorted(need):
    d, rest = f.split("_", 1)   # the folders of src/ have no _ in their names
    print(d + "/" + rest[:-2] + ".c")
PY
rm -rf inc src
mkdir inc src
cp "$src"/inc/*.h inc/
cp "$src"/src/*.h src/
cp "$src/LICENSE.txt" .
while read -r f; do
	mkdir -p "src/$(dirname "$f")"
	cp "$src/src/$f" "src/$f"
done < "$work/need.txt"
echo "$(wc -l < "$work/need.txt") C files from $commit"
rm -rf "$work"
