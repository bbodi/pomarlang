#!/bin/sh
# pomar run and pomar test for --target android-*: copies the program to the device or emulator adb
# reaches, runs it there with its arguments, removes it, and exits with its exit code.
# ANDROID_SERIAL picks the device when there are several.
set -u
adb=adb
if ! command -v adb >/dev/null 2>&1; then
	case "$(uname -s)" in
	Darwin) sdk="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}" ;;
	*) sdk="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}" ;;
	esac
	adb="$sdk/platform-tools/adb"
	if [ ! -x "$adb" ]; then
		echo "pomar: no adb on PATH or in $sdk/platform-tools: install Android's platform tools" >&2
		exit 127
	fi
fi
exe="$1"
shift
remote="/data/local/tmp/pomar-$$-$(basename "$exe")"
if ! out=$("$adb" push "$exe" "$remote" 2>&1); then
	echo "$out" >&2
	exit 1
fi
# the device's shell reads the command again: each argument in single quotes. It runs in
# /data/local/tmp, where a program may write.
cmd="cd /data/local/tmp && '$remote'"
for a in "$@"; do
	cmd="$cmd '$(printf '%s' "$a" | sed "s/'/'\\\\''/g")'"
done
"$adb" shell "$cmd"
rc=$?
"$adb" shell rm -f "'$remote'" >/dev/null 2>&1
exit $rc
