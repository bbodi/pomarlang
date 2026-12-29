#!/bin/sh
# make dist: dist/pomar-<version>-<os>-<arch>.tar.gz for this machine.
#
# The archive is the full source (pomarlang's and tinygen's) plus bin/ with the prebuilt
# compiler, runtime and language server. The compiler finds std/, vendor/ and rt/ next to
# bin/, so the folder works from wherever it is unpacked.
#
# The build runs inside the staged copy, so a dist that unpacks also rebuilds with `make`.
# On Linux it compiles with zig cc against glibc 2.28, so the binaries and rt.o run and link
# on any distro from 2018 on; without zig they need this machine's glibc or newer.
# On macOS it builds for macOS 13 or newer (MACOSX_DEPLOYMENT_TARGET overrides it).
#
#   TINYGEN=path   tinygen's checkout (default: ../tinygen beside this repo)
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
version=$(cat VERSION)
if [ -n "${TINYGEN:-}" ]; then
    tinygen=$TINYGEN
elif [ ! -f "$root/../tinygen/include/tinygen.h" ] && [ -f "$root/../../tinygen/include/tinygen.h" ]; then
    tinygen=$root/../../tinygen
else
    tinygen=$root/../tinygen
fi

case $(uname -s) in
    Linux) os=linux ;;
    Darwin) os=macos ;;
    *) echo "dist.sh: $(uname -s) is not supported; Windows has build.bat" >&2; exit 1 ;;
esac
case $(uname -m) in
    x86_64 | amd64) arch=x64 ;;
    aarch64 | arm64) arch=arm64 ;;
    *) echo "dist.sh: unknown CPU $(uname -m)" >&2; exit 1 ;;
esac

name=pomar-$version-$os-$arch
stage=$root/dist/work/$name
rm -rf "$stage"
mkdir -p "$stage/tinygen" "$stage/bin"

# tracked and new files, never build output or ignored files
echo "== copying the source"
git ls-files -co --exclude-standard -z | (cd "$root" && xargs -0 cp --parents -t "$stage" 2> /dev/null) ||
    git ls-files -co --exclude-standard | while IFS= read -r f; do mkdir -p "$stage/$(dirname "$f")"; cp "$f" "$stage/$f"; done
# tinygen's tracked files only: its .gitignore does not cover its build output (tinygen.o)
(cd "$tinygen" && git ls-files) | while IFS= read -r f; do
    [ -f "$tinygen/$f" ] || continue
    mkdir -p "$stage/tinygen/$(dirname "$f")"
    cp "$tinygen/$f" "$stage/tinygen/$f"
done

# the debug info names files by full path: the staged copy becomes ., so no archive holds this machine's folders.
# CC is split at spaces, so a path with one goes without
case $stage in
    *[[:space:]]*) maps= ;;
    *) maps="-ffile-prefix-map=$stage=." ;;
esac
if [ "$os" = linux ] && command -v zig > /dev/null; then
    # zig's -fsanitize=undefined default would pull its own runtime into rt.o, which cc cannot link
    zig_arch=$([ "$arch" = x64 ] && echo x86_64 || echo aarch64)
    # zig's own folder too, from either form of zig env: "lib_dir": "x" or .lib_dir = "x"
    zig_lib=$(zig env | sed -n 's/.*lib_dir[^"]*"\([^"]*\)".*/\1/p' | head -1)
    case $zig_lib in
        "" | *[[:space:]]*) ;;
        *) maps="$maps -ffile-prefix-map=$zig_lib=zig" ;;
    esac
    CC="zig cc -target $zig_arch-linux-gnu.2.28 -fno-sanitize=undefined $maps"
    AR="zig ar"; export AR
    echo "== building with $CC"
    # zig keeps its C library's startup files in its cache, with the folder of the build that first made them:
    # a cache of this build's own, filled from /, so they name neither another build's folder nor this one's.
    # One link per way the build links: the Makefile's for the compiler, pomar build --release's for the language server
    export ZIG_GLOBAL_CACHE_DIR="$root/dist/work/zig-cache"
    echo 'int main(void){return 0;}' > "$root/dist/work/prime.c"
    for mode in "-O2 -g -fno-pie -no-pie" "-O2 -flto -Wl,--gc-sections"; do
        (cd / && $CC $mode "$root/dist/work/prime.c" -o "$root/dist/work/prime")
    done
else
    [ "$os" != linux ] || echo "== no zig on PATH: the binaries need glibc $(ldd --version | head -1 | awk '{print $NF}') or newer" >&2
    CC="${CC:-cc} $maps"
fi
export CC
if [ "$os" = macos ]; then
    # cc targets the macOS it runs on; without this the binaries and rt.o refuse older macOS
    MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-13.0}
    export MACOSX_DEPLOYMENT_TARGET
    echo "== building for macOS $MACOSX_DEPLOYMENT_TARGET or newer"
fi

make -C "$stage" TINYGEN=tinygen all

cp "$stage/build/pomar" "$stage/build/rt.o" "$stage/build/libbearssl.a" "$stage/build/gl_loader.o" "$stage/build/pomar-lsp" "$stage/bin/"
rm -rf "$stage/build"

# zig compiles its C library's startup files itself, and their debug info names its folder whatever CC says
for f in pomar pomar-lsp rt.o libbearssl.a gl_loader.o; do
    for dir in "${HOME:-}" "$root"; do
        if [ -n "$dir" ] && grep -aqF "$dir/" "$stage/bin/$f"; then
            echo "== note: bin/$f names folders under $dir in its debug info; the archives of a release come from release.yml" >&2
        fi
    done
done

echo "== checking the staged compiler"
"$stage/bin/pomar" version
env -u CC "$stage/bin/pomar" doctor

tar -C "$root/dist/work" -czf "$root/dist/$name.tar.gz" "$name"
rm -rf "$root/dist/work"
echo "== dist/$name.tar.gz ($(du -h "$root/dist/$name.tar.gz" | cut -f1))"
