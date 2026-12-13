#!/bin/sh
# Builds a C helper program for the tests with the C compiler pomar uses here: $CC, else cl (MSVC,
# the Windows default), else cc, gcc or clang. One spelling for all of them, cl's flags are made here:
#   sh test/cc.sh OUT [-O1|-O2] [-g] [--asan] FILE.c|FILE.o ...   C99, no warnings, libm and pthreads
#   sh test/cc.sh --which   prints the compiler, or fails when there is none
cc=$CC
[ -z "$cc" ] && for c in cl cc gcc clang; do command -v $c > /dev/null 2>&1 && { cc=$c; break; }; done
command -v "$cc" > /dev/null 2>&1 || { echo "test/cc.sh: no C compiler (cl, cc, gcc, clang or CC)" >&2; exit 3; }
[ "$1" = --which ] && { echo "$cc"; exit 0; }
out=$1; shift
msvc=""; case "$(basename "$cc")" in cl|cl.exe) msvc=1 ;; esac
# cl: dashes, not slashes, and C:\ paths: Git Bash rewrites the arguments that look like /x or a:/x
w() { if [ -n "$msvc" ] && command -v cygpath > /dev/null 2>&1; then cygpath -w "$1"; else echo "$1"; fi; }
objs=""
set -- "$@" --end
for a in "$@"; do
	shift
	case "$a" in
		--end) break ;;
		--asan) if [ -n "$msvc" ]; then set -- "$@" -fsanitize=address
			else set -- "$@" -fsanitize=address,undefined -fno-omit-frame-pointer; fi ;;
		-g) if [ -n "$msvc" ]; then set -- "$@" -Z7; else set -- "$@" -g; fi ;;
		*.o|*.obj) if [ -n "$msvc" ]; then objs="$objs $(w "$a")"; else set -- "$@" "$a"; fi ;;
		-*) set -- "$@" "$a" ;;
		*) set -- "$@" "$(w "$a")" ;;
	esac
done
[ -z "$msvc" ] && exec "$cc" -std=c99 -D_DEFAULT_SOURCE -w "$@" -o "$out" -lpthread -lm
# its objects go to a scratch folder, not here; the stack is the compiler's own (build.bat), for the front end it runs
tmp=$(mktemp -d)
# cl prints its errors on stdout
# shellcheck disable=SC2086
"$cc" -nologo -std:clatest -w -D_CRT_SECURE_NO_WARNINGS -D_CRT_NONSTDC_NO_DEPRECATE "$@" -Fo"$(w "$tmp")\\" -Fe"$(w "$out")" -link -STACK:67108864 $objs >&2
rc=$?
rm -rf "$tmp"
exit $rc
