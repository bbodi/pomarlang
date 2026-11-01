#!/bin/sh
# The runtime's float printing against glibc: test/float_fmt.sh [N random values, default 10 million]
cd "$(dirname "$0")/.."
cc -std=c99 -O2 -o build/float_fmt test/float_fmt.c build/rt.o -lpthread -lm || exit 1
./build/float_fmt "$@"
