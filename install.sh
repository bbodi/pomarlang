#!/bin/sh
# Installs pomar on Linux or macOS into ~/.pomar/<version> and links it into ~/.local/bin.
#
#   curl -fsSL https://raw.githubusercontent.com/bbodi/pomarlang/main/install.sh | sh
#   sh install.sh 0.1.0                          downloads that version from the GitHub release
#   sh install.sh pomar-0.1.0-linux-x64.tar.gz   from an archive you have (make dist writes one)
#
#   POMAR_HOME=dir   where versions go (default ~/.pomar)
#   POMAR_BIN=dir    where the links go (default ~/.local/bin)
set -eu

repo=bbodi/pomarlang
home=${POMAR_HOME:-$HOME/.pomar}
bindir=${POMAR_BIN:-$HOME/.local/bin}

case $(uname -s) in
    Linux) os=linux ;;
    Darwin) os=macos ;;
    *) echo "install.sh: Linux and macOS only; on Windows unpack the zip and add its bin folder to PATH" >&2; exit 1 ;;
esac
case $(uname -m) in
    x86_64 | amd64) arch=x64 ;;
    aarch64 | arm64) arch=arm64 ;;
    *) echo "install.sh: unknown CPU $(uname -m)" >&2; exit 1 ;;
esac

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

archive=
case ${1:-} in
    *.tar.gz) archive=$1 ;;
    *)
        tag=${1:+v${1#v}}
        if [ -n "$tag" ]; then
            ver=${tag#v}
            url="https://github.com/$repo/releases/download/$tag/pomar-$ver-$os-$arch.tar.gz"
            curl -fsSL "$url" -o "$tmp/pomar-$ver-$os-$arch.tar.gz" 2> "$tmp/curl.err" || {
                echo "install.sh: could not download pomar $ver for $os-$arch from $url" >&2
                echo "    curl said: $(cat "$tmp/curl.err")" >&2
                echo "    a 404 means that version has no release for $os-$arch: the releases are listed at https://github.com/$repo/releases" >&2
                echo "    no release yet? build from source: git clone https://github.com/$repo && cd pomarlang && make (needs a tinygen checkout, see the Makefile)" >&2
                exit 1
            }
        elif command -v gh > /dev/null && gh auth status > /dev/null 2>&1; then
            gh release download --repo "$repo" --pattern "pomar-*-$os-$arch.tar.gz" --dir "$tmp"
        else
            # the releases/latest page redirects to the newest tag; the API would cap us at 60 calls an hour
            tag=$(curl -fsSI "https://github.com/$repo/releases/latest" |
                tr -d '\r' |
                sed -n 's|^[Ll]ocation: .*/releases/tag/||p' |
                tail -1)
            [ -n "$tag" ] || {
                echo "install.sh: found no release of $repo (the releases/latest page did not redirect to a tag: no release yet, or no network)" >&2
                echo "    check https://github.com/$repo/releases, or build from source: git clone https://github.com/$repo && cd pomarlang && make" >&2
                exit 1
            }
            ver=${tag#v}
            url="https://github.com/$repo/releases/download/$tag/pomar-$ver-$os-$arch.tar.gz"
            curl -fsSL "$url" -o "$tmp/pomar-$ver-$os-$arch.tar.gz" ||
                {
                    echo "install.sh: release $tag has no $os-$arch archive at $url" >&2
                    echo "    check https://github.com/$repo/releases/tag/$tag, or build from source: git clone https://github.com/$repo && cd pomarlang && make" >&2
                    exit 1
                }
        fi
        archive=$(ls "$tmp"/*.tar.gz | head -1)
        ;;
esac

[ -f "$archive" ] || { echo "install.sh: no such archive: $archive" >&2; exit 1; }
tar -C "$tmp" -xzf "$archive"
dir=$(find "$tmp" -mindepth 1 -maxdepth 1 -type d -name 'pomar-*' | head -1)
[ -x "$dir/bin/pomar" ] || { echo "install.sh: $archive has no bin/pomar" >&2; exit 1; }
case $dir in *-$os-$arch) ;; *) echo "install.sh: $(basename "$dir") is not for $os-$arch" >&2; exit 1 ;; esac
version=$(cat "$dir/VERSION")

mkdir -p "$home" "$bindir"
rm -rf "$home/$version"
mv "$dir" "$home/$version"
# a browser marks a download as quarantined and tar copies the mark to every file: Gatekeeper then kills the binaries
if [ "$os" = macos ]; then xattr -dr com.apple.quarantine "$home/$version" 2> /dev/null || true; fi
ln -sfn "$version" "$home/current"
# links through current/, so installing another version switches them all
ln -sf "$home/current/bin/pomar" "$bindir/pomar"
ln -sf "$home/current/bin/pomar-lsp" "$bindir/pomar-lsp"

echo "pomar $version installed in $home/$version"
case ":$PATH:" in
    *":$bindir:"*) ;;
    *)
        # the file a new terminal of the user's shell reads: zsh ignores ~/.profile
        case ${SHELL:-} in
            */zsh) rc='~/.zshrc' ;;
            */fish) rc=fish ;;
            */bash) if [ "$os" = macos ]; then rc='~/.bash_profile'; else rc='~/.bashrc'; fi ;;
            *) rc='~/.profile' ;;
        esac
        if [ "$rc" = fish ]; then
            echo "$bindir is not in PATH. Add it for this and every new fish session:"
            echo "    fish_add_path $bindir"
        else
            echo "$bindir is not in PATH. Add it for new terminals:"
            echo "    echo 'export PATH=\"$bindir:\$PATH\"' >> $rc"
            echo "and for this one:"
            echo "    export PATH=\"$bindir:\$PATH\""
        fi
        ;;
esac
echo
"$bindir/pomar" doctor || echo "install.sh: pomar doctor exited with $?: the install is there, but see above for what is missing" >&2
