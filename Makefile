# pomarlang: the compiler is C99 and links tinygen from TINYGEN (a checkout of github.com/bbodi/tinygen).
# a dist archive carries tinygen's source in ./tinygen; otherwise look in ../tinygen beside this repo
TINYGEN ?= $(firstword $(wildcard tinygen ../tinygen ../../tinygen) ../tinygen)
VERSION := $(shell cat VERSION)
CC ?= cc
AR ?= ar
# aligned functions, loops and jumps: without them small edits shift the lexer and parser loops and parse time moves by ~10%
ALIGN := -falign-functions=64 -falign-loops=32 $(shell $(CC) -falign-jumps=32 -Werror -c -x c /dev/null -o /dev/null 2>/dev/null && echo -falign-jumps=32)
# the compiler links as a fixed-address executable where the toolchain can (Linux): no PIE relocations for the loader
# to apply and no GOT indirection on globals, ~100K instructions off every run and ~5% off a big check
NOPIE := $(shell [ "$$(uname -s)" = Linux ] && echo 'int main(void){return 0;}' | $(CC) -fno-pie -no-pie -x c - -o /dev/null 2>/dev/null && echo -fno-pie -no-pie)
CFLAGS ?= -std=c99 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -D_DEFAULT_SOURCE $(ALIGN)
SRC = src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c src/gen.c src/fmt.c src/apicmd.c src/auditcmd.c src/main.c
# check.c and gen.c are in parts, which they include: not compiled alone, but a change to one is a change to them
PARTS = src/check/*.c src/gen/*.c
# the runtime is one translation unit, rt/rt.c, which includes the others
RT = rt/rt.c rt/pow10.h rt/g10.h rt/memory.h rt/memory_debug.h rt/memory_containers.h rt/memtrace.h

# a binary links in build/tmp under its own name, then moves into place: a failed link leaves no half binary in build/,
# and macOS names the code signature after the file the linker wrote. Its .dSYM (macOS debug info) moves with it
finish = rm -rf build/$(1).dSYM; [ ! -d build/tmp/$(1).dSYM ] || mv build/tmp/$(1).dSYM build/$(1).dSYM; mv build/tmp/$(1) build/$(1)

# the language server is part of every build: one left behind reports errors in code that compiles
all: build/pomar build/rt.o build/libbearssl.a build/gl_loader.o build/pomar-lsp

# listed first, so a missing checkout reports this and not "no rule to make target src/*.c"
$(TINYGEN)/src/tinygen.c:
	@echo "Makefile: no tinygen at '$(TINYGEN)' (src/tinygen.c is missing)." >&2
	@echo "  clone it beside this repo: git clone https://github.com/bbodi/tinygen $(CURDIR)/../tinygen" >&2
	@echo "  or point at a checkout: make TINYGEN=/path/to/tinygen" >&2
	@exit 1

build/tinygen.o: $(TINYGEN)/src/tinygen.c $(TINYGEN)/src/*.c $(TINYGEN)/src/*.h $(TINYGEN)/include/tinygen.h
	@mkdir -p build
	@echo "== compiling tinygen (one big C file, ~half a minute)"
	$(CC) -std=c99 -O2 -c $(TINYGEN)/src/tinygen.c -I$(TINYGEN)/include -o $@

build/pomar: $(SRC) src/*.h $(PARTS) build/tinygen.o VERSION
	@mkdir -p build
	@echo "== compiling the compiler: $(words $(SRC)) C files in one cc run (a few minutes at -O2)"
	@mkdir -p build/tmp
	$(CC) $(CFLAGS) $(NOPIE) -DPOMAR_VERSION='"$(VERSION)"' -I$(TINYGEN)/include $(SRC) build/tinygen.o -lpthread -o build/tmp/pomar
	$(call finish,pomar)

# the compiler under AddressSanitizer: ASAN_OPTIONS=detect_leaks=0 POMAR=build/pomar_asan test/run.sh (it never frees, by design)
# -Wno-format-truncation: at -O1 with the sanitizers GCC guesses a path could fill its whole buffer; the -O2 build has no such warning
build/pomar_asan: $(SRC) src/*.h $(PARTS) build/tinygen.o VERSION
	@mkdir -p build
	@echo "== compiling the compiler under AddressSanitizer"
	$(CC) $(CFLAGS) -O1 -Wno-format-truncation -fsanitize=address,undefined -fno-omit-frame-pointer -DPOMAR_VERSION='"$(VERSION)"' -I$(TINYGEN)/include $(SRC) build/tinygen.o -lpthread -o $@.tmp && mv $@.tmp $@

# the compiler for the Tracy profiler (github.com/wolfpld/tracy): make tracy TRACY=<a Tracy checkout>. Every zone of
# --time-trace goes to Tracy too. Start tracy-capture -o file.tracy or the Tracy window, then run build/pomar_tracy:
# it waits at exit until Tracy has taken its data
build/pomar_tracy: $(SRC) src/*.h $(PARTS) build/tinygen.o
	@test -f "$(TRACY)/public/TracyClient.cpp" || { echo "make tracy TRACY=<a Tracy checkout>"; exit 1; }
	@echo "== compiling Tracy's client, then the compiler with Tracy zones"
	$(CXX) -O2 -DTRACY_ENABLE -DTRACY_NO_EXIT -c $(TRACY)/public/TracyClient.cpp -o build/tracy.o
	$(CC) $(CFLAGS) $(NOPIE) -DPOMAR_TRACY -DTRACY_ENABLE -DPOMAR_VERSION='"$(VERSION)"' -I$(TINYGEN)/include -I$(TRACY)/public $(SRC) build/tinygen.o build/tracy.o -lstdc++ -lm -lpthread -ldl -o $@.tmp && mv $@.tmp $@

tracy: build/pomar_tracy build/rt.o

# the compiler's front end as a library, for an editor (src/pomarc.c); a pomarlang program uses tools/pomarc instead
LIBSRC = src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c src/fmt.c src/pomarc.c
build/libpomarc.a: $(LIBSRC) src/*.h $(PARTS)
	@mkdir -p build/lib
	cd build/lib && $(CC) $(CFLAGS) -c $(addprefix ../../,$(LIBSRC))
	$(AR) rcs $@ $(addprefix build/lib/,$(notdir $(LIBSRC:.c=.o)))

build/rt.o: $(RT)
	@mkdir -p build
	@echo "== compiling the runtime rt/rt.c"
	$(CC) -std=c99 -O2 -g -fno-omit-frame-pointer -D_GNU_SOURCE -c rt/rt.c -o $@.tmp && mv $@.tmp $@

# BearSSL and the GL loader, prebuilt for the host: pomar links these instead of compiling and hashing their C files
# on every cold cache. A build with --cc, --target, wasm or MSVC still compiles them itself.
BEARSSL_SRC := $(wildcard std/c/bearssl/src/*/*.c)
BEARSSL_OBJ := $(patsubst std/c/bearssl/src/%.c,build/bearssl/%.o,$(BEARSSL_SRC))
BEARSSL_HDR := $(wildcard std/c/bearssl/inc/*.h std/c/bearssl/src/*.h)

# -D_DEFAULT_SOURCE: strict c99 hides getentropy, which sysrng.c uses (the on-demand build passes no -std)
build/bearssl/%.o: std/c/bearssl/src/%.c $(BEARSSL_HDR)
	@mkdir -p $(@D)
	$(CC) -std=c99 -D_DEFAULT_SOURCE -O2 -w -fPIC -ffunction-sections -fdata-sections -Istd/c/bearssl/inc -Istd/c/bearssl/src -c $< -o $@.tmp && mv $@.tmp $@

build/libbearssl.a: $(BEARSSL_OBJ)
	@echo "== archiving BearSSL: $(words $(BEARSSL_OBJ)) objects"
	@rm -f $@.tmp
	$(AR) rcs $@.tmp $(BEARSSL_OBJ) && mv $@.tmp $@

build/gl_loader.o: vendor/gl/loader.c
	@mkdir -p build
	$(CC) -std=c99 -O2 -w -fPIC -ffunction-sections -fdata-sections -c vendor/gl/loader.c -o $@.tmp && mv $@.tmp $@

asan: all build/pomar_asan

test: all
	@echo "== running the full test suite (test/run.sh, several minutes)"
	./test/run.sh

quick: all
	@echo "== running the quick test suite (test/quick.sh)"
	sh test/quick.sh

# the language server; ~/.local/bin/pomar-lsp can link here
build/pomar-lsp: build/pomar build/rt.o tools/lsp/*.pmr tools/pomarc/*.pmr std/*.pmr std/*/*.pmr src/*.c src/*.h $(PARTS)
	@echo "== building the language server"
	@mkdir -p build/tmp
	./build/pomar build tools/lsp/lsp.pmr -o build/tmp/pomar-lsp --release
	$(call finish,pomar-lsp)

lsp: build/pomar-lsp

# pull main, then rebuild the compiler and the language server (a second make, so a pulled Makefile is used)
update:
	git pull --ff-only
	$(MAKE) all

clean:
	rm -rf build

# an archive for one OS in dist/: the prebuilt compiler, runtime and language server in bin/, the full source
# beside them, tinygen's source in tinygen/. tools/dist.sh says how the Linux build stays portable.
dist:
	sh tools/dist.sh

lib: build/libpomarc.a

.PHONY: all test quick clean asan lib lsp update dist tracy
