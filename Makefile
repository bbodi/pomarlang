# pomarlang: the compiler is C99 and links tinygen from TINYGEN (a checkout of github.com/bbodi/tinygen).
TINYGEN ?= $(HOME)/dev/misc/tinygen
CC ?= cc
# aligned functions, loops and jumps: without them small edits shift the lexer and parser loops and parse time moves by ~10%
ALIGN := -falign-functions=64 -falign-loops=32 $(shell $(CC) -falign-jumps=32 -Werror -c -x c /dev/null -o /dev/null 2>/dev/null && echo -falign-jumps=32)
# the compiler links as a fixed-address executable where the toolchain can (Linux): no PIE relocations for the loader
# to apply and no GOT indirection on globals, ~100K instructions off every run and ~5% off a big check
NOPIE := $(shell [ "$$(uname -s)" = Linux ] && echo 'int main(void){return 0;}' | $(CC) -fno-pie -no-pie -x c - -o /dev/null 2>/dev/null && echo -fno-pie -no-pie)
CFLAGS ?= -std=c99 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -D_DEFAULT_SOURCE $(ALIGN)
SRC = src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c src/gen.c src/fmt.c src/apicmd.c src/main.c

all: build/pomar build/rt.o

build/tinygen.o: $(TINYGEN)/src/*.c $(TINYGEN)/src/*.h $(TINYGEN)/include/tinygen.h
	@mkdir -p build
	$(CC) -std=c99 -O2 -c $(TINYGEN)/src/tinygen.c -I$(TINYGEN)/include -o $@

build/pomar: $(SRC) src/*.h build/tinygen.o
	@mkdir -p build
	$(CC) $(CFLAGS) $(NOPIE) -I$(TINYGEN)/include $(SRC) build/tinygen.o -lpthread -o $@.tmp && mv $@.tmp $@

# the compiler under AddressSanitizer: ASAN_OPTIONS=detect_leaks=0 POMAR=build/pomar_asan test/run.sh (it never frees, by design)
build/pomar_asan: $(SRC) src/*.h build/tinygen.o
	@mkdir -p build
	$(CC) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I$(TINYGEN)/include $(SRC) build/tinygen.o -lpthread -o $@.tmp && mv $@.tmp $@

# the compiler's front end as a library, for an editor (src/api.c); a pomarlang program uses tools/pomarc instead
LIBSRC = src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c src/fmt.c src/api.c
build/libpomarc.a: $(LIBSRC) src/*.h
	@mkdir -p build/lib
	cd build/lib && $(CC) $(CFLAGS) -c $(addprefix ../../,$(LIBSRC))
	ar rcs $@ $(addprefix build/lib/,$(notdir $(LIBSRC:.c=.o)))

build/rt.o: rt/rt.c rt/pow10.h rt/g10.h
	@mkdir -p build
	$(CC) -std=c99 -O2 -g -fno-omit-frame-pointer -D_GNU_SOURCE -c rt/rt.c -o $@.tmp && mv $@.tmp $@

# the wasm32 runtime, for --target wasm (needs clang with the wasm32 target)
build/rt_wasm.o: rt/rt.c rt/pow10.h rt/g10.h rt/wasm/include/*.h
	@mkdir -p build
	clang --target=wasm32 -O2 -ffreestanding -nostdlibinc -Irt/wasm/include -c rt/rt.c -o $@

wasm: all build/rt_wasm.o

asan: all build/pomar_asan

test: all
	./test/run.sh

quick: all
	sh test/quick.sh

# the language server; ~/.local/bin/pomar-lsp can link here
build/pomar-lsp: build/pomar build/rt.o tools/lsp/*.pmr tools/pomarc/*.pmr std/*.pmr
	./build/pomar build tools/lsp/lsp.pmr -o $@ --release

lsp: build/pomar-lsp

# pull main, then rebuild the compiler and the language server (a second make, so a pulled Makefile is used)
update:
	git pull --ff-only
	$(MAKE) all lsp

clean:
	rm -rf build

lib: build/libpomarc.a

.PHONY: all test quick clean wasm asan lib lsp update
