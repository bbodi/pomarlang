#!/bin/sh
# Check every declaration, including the prototypes seen by the other C shards.
cd "$(dirname "$0")/.." || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
pomar=${POMAR:-./build/pomar}
pass=0
fail=0
for mode in checked unchecked debug; do
	case $mode in
		checked) opts=--release ;;
		unchecked) opts='--release --unchecked' ;;
		debug) opts=--cc ;;
	esac
	if "$pomar" build test/release/effects.pmr $opts --emit-c -j 3 --quiet $FLAGS -o "$tmp/$mode" &&
		awk -v mode="$mode" '
		BEGIN {
			want["bits"] = want["through_bits"] = want["default_value"] = want["generic"] = "TYG_CONST"
			want["get"] = want["through_get"] = want["through_ptr"] = "TYG_PURE"
			want["scan_range"] = "TYG_CONST"
			want["scan_fixed"] = want["scan_bytes"] = want["scan_split"] = "TYG_PURE"
			want["write_scan"] = ""
			want["first_branch"] = "TYG_PURE TYG_READ_ONLY(1)"
			want["short_circuit"] = "TYG_PURE"
			want["view_length"] = "TYG_CONST"
			want["from_header"] = "TYG_PURE"
			want["read_ptr"] = "TYG_PURE TYG_READ_ONLY(1)"
			want["read_both"] = "TYG_PURE TYG_READ_ONLY(1) TYG_READ_ONLY(2)"
			want["copy"] = want["value_to_extern"] = "TYG_READ_ONLY(1)"
			want["pointer_to_extern"] = want["through_cast"] = ""
			want["checked"] = mode == "unchecked" ? "TYG_CONST" : ""
			want["change"] = want["use_default"] = want["apply"] = want["quotient"] = ""
			want["even"] = want["odd"] = want["recursive_caller"] = want["clear_bits"] = ""
		}
		/^[^# \t].* p_effects_[a-z_0-9]+\(/ {
			name = $0
			sub(/^.* p_effects_/, "", name)
			sub(/\(.*/, "", name)
			sub(/_[0-9]+$/, "", name)
			if (!(name in want)) next
			got = ""
			for (i = 1; i <= NF; i++) if ($i ~ /^TYG_(CONST$|PURE$|READ_ONLY\()/) got = got (got ? " " : "") $i
			if (got != (mode == "debug" ? "" : want[name])) { print mode ": unexpected declaration: " $0; bad = 1 }
			if ($0 ~ /\{$/) def[name] = 1
			else proto[name] = 1
		}
		END {
			for (name in want) if (!def[name] || !proto[name]) { print mode ": missing declaration of " name; bad = 1 }
			exit bad
		}' "$tmp/$mode".*.c; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
if "$pomar" build test/release/local_borrows.pmr --release --emit-c --quiet $FLAGS -o "$tmp/borrows" &&
	awk '
		/ p_local_borrows_after_(inspect|wrap|other_write)(_[0-9]+)?\(.*\) \{$/ { probe = 1 }
		probe && /^[[:space:]]*return / {
			if ($0 ~ /l[0-9]+/) { print "unexpected local reload: " $0; bad = 1 }
			probe = 0; checked++
		}
		END { exit (bad || checked != 3) }
	' "$tmp/borrows".*.c; then pass=$((pass+1)); else fail=$((fail+1)); fi
for mode in release debug; do
	case $mode in
		release) opts=--release ;;
		debug) opts=--cc ;;
	esac
	if "$pomar" build test/release/noalias.pmr $opts --emit-c -j 3 --quiet $FLAGS -o "$tmp/noalias-$mode" &&
		awk -v mode="$mode" '
		BEGIN {
			want["single_mut"] = want["single_fnaddr"] = "10"
			want["copy_disjoint"] = want["with_temp"] = want["scale_disjoint"] = "11"
			want["add_two"] = "100"
			want["read_only_pair"] = want["aliased_call"] = want["via_ptr_var"] = want["via_index"] = "00"
			want["touches_global"] = want["has_slice"] = want["holds_ptr"] = want["uses_cast"] = "00"
			want["escaped_pair"] = want["called_in_inline"] = "00"
			want["block_temp"] = want["with_sqrt"] = "00"
			want["reads_global_pointer"] = "0"
			want["optional_bitcast"] = "00"
		}
		/^[^# \t].* p_noalias_[a-z_0-9]+\(/ {
			name = $0
			sub(/^.* p_noalias_/, "", name)
			sub(/\(.*/, "", name)
			sub(/_[0-9]+$/, "", name)
			if (!(name in want)) next
			args = $0
			sub(/^.* p_noalias_[a-z_0-9]+\(/, "", args)
			sub(/\).*/, "", args)
			count = split(args, param, ",")
			mask = ""
			for (i = 1; i <= count; i++) mask = mask (param[i] ~ /TYG_RESTRICT/ ? "1" : "0")
			expected = want[name]
			if (mode == "debug") gsub(/1/, "0", expected)
			if (mask != expected) { print mode ": expected " expected ", got " mask ": " $0; bad = 1 }
			if ($0 ~ /\{$/) def[name] = 1
			else proto[name] = 1
		}
		END {
			for (name in want) if (!def[name] || !proto[name]) { print mode ": missing declaration of " name; bad = 1 }
			exit bad
		}' "$tmp/noalias-$mode".*.c; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
if $RUN "$tmp/noalias-release" > "$tmp/noalias.out" && diff -u test/release/noalias.out "$tmp/noalias.out"; then
	pass=$((pass+1))
else
	fail=$((fail+1))
fi
# Debug builds normally leave a module for process exit. With more files than
# threads, even a debug build must start each file with fresh symbol caches.
check_reuse() {
	jobs=$1
	base="$tmp/reuse-$jobs"
	"$pomar" build test/ok/tui_status.pmr --emit-c --quiet $FLAGS -j "$jobs" -o "$base" || return 1
	set -- "$base".*.c
	if [ "$#" -le "$jobs" ]; then
		echo "expected more than $jobs C files for -j $jobs, got $#"
		return 1
	fi
	$RUN "$base" > "$base.out" && diff -u test/ok/tui_status.out "$base.out"
}
for jobs in 1 2; do
	if check_reuse "$jobs"; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
