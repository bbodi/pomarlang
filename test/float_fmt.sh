#!/bin/sh
# The runtime's float printing against the C library's: test/float_fmt.sh [N random values, default 10 million]
cd "$(dirname "$0")/.."
sh test/cc.sh --which > /dev/null 2>&1 || { echo "skipped: no C compiler"; exit 0; }
sh test/cc.sh build/float_fmt -O2 test/float_fmt.c build/rt.o || exit 1
./build/float_fmt "$@"
