#!/bin/sh
# Succeeds when --target wasm can build and run here, else prints what is missing. The tools as pomar
# picks them: clang, else zig; wasm-ld (POMAR_WASM_LD, PATH, Homebrew's lld or llvm), else zig's;
# node to run the program.
if ! command -v clang >/dev/null 2>&1 && ! command -v zig >/dev/null 2>&1; then
	echo "no clang or zig to compile wasm32 (sudo apt install clang lld; or zig: https://ziglang.org/download/, on Windows winget install zig.zig)"; exit 1
fi
if [ -z "$POMAR_WASM_LD" ] && ! command -v wasm-ld >/dev/null 2>&1 && ! command -v zig >/dev/null 2>&1 &&
	[ -z "$(ls -d /opt/homebrew/opt/lld*/bin/wasm-ld /opt/homebrew/opt/llvm*/bin/wasm-ld /usr/local/opt/lld*/bin/wasm-ld /usr/local/opt/llvm*/bin/wasm-ld 2>/dev/null)" ]; then
	echo "no wasm-ld or zig to link wasm32 (sudo apt install lld; macOS: brew install lld)"; exit 1
fi
command -v node >/dev/null 2>&1 || { echo "no node to run wasm (https://nodejs.org/)"; exit 1; }
exit 0
