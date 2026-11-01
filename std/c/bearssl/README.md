BearSSL for std/tls: https://bearssl.org, MIT licence (LICENSE.txt).

Pinned to git commit 7bea48e5e850ab4cafbe68d3765cdaba13a86d6f (2026-04-06), which has fixes made after
the 0.6 release (record lengths, P-256 carries, RSA-PSS). `inc/` and `src/*.h` are copied whole and
unchanged. `src/` holds only the 115 of its 294 C files that `../tls.c` reaches, found by following
undefined symbols through the objects with nm, so a program links no code TLS cannot call. The files are
copied unchanged.

To update: `sh update.sh <commit>` downloads that commit's snapshot, rebuilds the file list for the
current `../tls.c` and replaces `inc/` and `src/`. Then run test/ok/tls.pmr, natively and under wine.
