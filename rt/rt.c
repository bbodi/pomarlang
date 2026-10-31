/* The runtime linked into every pomarlang program: the memory image and its arenas,
 * maps, printing and formatting, panics, and the few OS calls the std library wraps.
 * It builds for Linux and macOS with libc, and freestanding for wasm32, where a small
 * host (rt/wasm/host.mjs) provides output, files, time and math. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* ucontext register names, for the stack overflow handler */
#endif
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef int64_t i64;
typedef uint64_t u64;
typedef uint8_t u8;
typedef uint32_t u32;

/* ======================================================================
 * Platform layer
 * ====================================================================== */
#ifdef __wasm__
#define HOST(name) __attribute__((import_module("env"), import_name(#name)))
HOST(host_write) void host_write(i64 fd, const u8 *p, i64 n);
HOST(host_exit) void host_exit(i64 code);
HOST(host_fmt_f64) i64 host_fmt_f64(double v, i64 prec, u8 *buf);
HOST(host_parse_f64) i64 host_parse_f64(const u8 *s, i64 n, double *out);
HOST(host_file_size) i64 host_file_size(const u8 *path, i64 plen);
HOST(host_file_read) i64 host_file_read(const u8 *path, i64 plen, u8 *dst);
HOST(host_file_write) i64 host_file_write(const u8 *path, i64 plen, const u8 *data, i64 n);
HOST(host_stdin_size) i64 host_stdin_size(void);
HOST(host_stdin_read) void host_stdin_read(u8 *dst);
HOST(host_argc) i64 host_argc(void);
HOST(host_arg_len) i64 host_arg_len(i64 i);
HOST(host_arg_copy) void host_arg_copy(i64 i, u8 *dst);
HOST(host_now) double host_now(void);
HOST(host_file_remove) i64 host_file_remove(const u8 *path, i64 plen);

/* freestanding: the C the compiler and clang emit call these */
void *memcpy(void *d, const void *s, size_t n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, size_t n) {
	u8 *a = d; const u8 *b = s;
	if (a < b) while (n--) *a++ = *b++;
	else { a += n; b += n; while (n--) *--a = *--b; }
	return d;
}
void *memset(void *d, int c, size_t n) { u8 *a = d; while (n--) *a++ = (u8)c; return d; }
int memcmp(const void *x, const void *y, size_t n) {
	const u8 *a = x, *b = y;
	for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
	return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (u8)*a - (u8)*b; }

/* clang lowers 64-bit overflow checks to a 128-bit multiply, normally from compiler-rt */
typedef union { __int128 v; struct { u64 lo, hi; } p; } U128;
__int128 __multi3(__int128 a, __int128 b) {
	U128 x, y, r; x.v = a; y.v = b;
	u64 a0 = x.p.lo & 0xffffffffu, a1 = x.p.lo >> 32, b0 = y.p.lo & 0xffffffffu, b1 = y.p.lo >> 32;
	u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
	u64 mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
	r.p.lo = (p00 & 0xffffffffu) | (mid << 32);
	r.p.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + x.p.lo * y.p.hi + x.p.hi * y.p.lo;
	return r.v;
}
void abort(void) { host_exit(134); __builtin_unreachable(); }

#define MAX_DEPTH 16
extern u8 __heap_base;
static u8 *image;
static size_t region_size(int d) { return d == 0 ? ((size_t)1 << 30) : ((size_t)192 << 20); }
static u8 *region_base(int d) { return d == 0 ? image : image + ((size_t)1 << 30) + (size_t)(d - 1) * ((size_t)192 << 20); }
static void plat_init_image(void) { image = (u8 *)(((uintptr_t)&__heap_base + 4095) & ~(uintptr_t)4095); }
/* make sure memory exists up to end */
static void plat_commit(u8 *end) {
	size_t have = __builtin_wasm_memory_size(0) * 65536;
	if ((uintptr_t)end <= have) return;
	size_t need = ((uintptr_t)end - have + 65535) / 65536;
	if (__builtin_wasm_memory_grow(0, need) == (size_t)-1) { host_write(2, (const u8 *)"out of memory\n", 14); host_exit(1); }
}
static void plat_release(u8 *base, size_t used) { memset(base, 0, used); }
/* the depth of an image address (-1: outside the image). Region 0 is 1 GB, the rest 192 MB each. */
static int addr_region(uintptr_t a) {
	uintptr_t off = a - (uintptr_t)image;
	if (off < ((uintptr_t)1 << 30)) return 0;
	uintptr_t d = (off - ((uintptr_t)1 << 30)) / ((uintptr_t)192 << 20);
	return d < MAX_DEPTH - 1 ? (int)d + 1 : -1;
}
/* threads run where they are spawned, so there is one slot of regions */
#define MAX_SLOTS 1
static u8 *slot_region(int s, int d) { (void)s; return region_base(d); }
#define SLOTS_USABLE 1
static void plat_write(int fd, const void *p, size_t n) { host_write(fd, p, (i64)n); }
static void plat_exit(int code) { host_exit(code); __builtin_unreachable(); }
static int fmt_f64(double v, i64 prec, char *b) { return (int)host_fmt_f64(v, prec, (u8 *)b); }
i64 rt_parse_float(const u8 *s, i64 n, double *out) { return host_parse_f64(s, n, out); }
#else
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#ifdef __linux__
#include <elf.h>
#endif
#ifdef __APPLE__
#include <dlfcn.h>
#endif

#define MAX_DEPTH 32
#define MAX_SLOTS 64                 /* main and up to 63 running threads, MAX_DEPTH regions each */
static u8 *image;
static int region_shift = 34;        /* 16 GB of address space per region */
static int nslots = MAX_SLOTS;
#define SLOTS_USABLE nslots
static size_t region_size(int d) { (void)d; return (size_t)1 << region_shift; }
static u8 *slot_region(int s, int d) { return image + (((size_t)s * MAX_DEPTH + (size_t)d) << region_shift); }
/* one reservation for every thread's regions, smaller where the system refuses the big one */
static void plat_init_image(void) {
	static const struct { int slots, shift; } try[] = { {64, 34}, {64, 32}, {64, 30}, {8, 30}, {1, 30} };
	for (size_t i = 0; i < sizeof try / sizeof *try; i++) {
		image = mmap(NULL, ((size_t)try[i].slots * MAX_DEPTH) << try[i].shift, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (image != MAP_FAILED) { nslots = try[i].slots; region_shift = try[i].shift; return; }
	}
	fprintf(stderr, "cannot reserve memory\n"); exit(1);
}
static void plat_commit(u8 *end) { (void)end; }
/* keep the memory zero for the next block, and give big blocks back to the OS */
static void plat_release(u8 *base, size_t used) {
	if (used > ((size_t)64 << 20)) madvise(base, used, MADV_DONTNEED);
	else memset(base, 0, used);
}
/* the region of an image address, slot * MAX_DEPTH + depth (-1: outside the image): one subtraction and a shift */
static int addr_region(uintptr_t a) {
	uintptr_t off = a - (uintptr_t)image;
	if (off >= ((uintptr_t)nslots * MAX_DEPTH) << region_shift) return -1;
	return (int)(off >> region_shift);
}
static void plat_write(int fd, const void *p, size_t n) { fwrite(p, 1, n, fd == 2 ? stderr : stdout); if (fd == 2) fflush(stderr); }
static void plat_exit(int code) { fflush(stdout); exit(code); }
static int fmt_f64(double v, i64 prec, char *b) {
	int n;
	if (prec >= 0) return snprintf(b, 64, "%.*f", (int)prec, v);
	n = snprintf(b, 64, "%.15g", v);
	if (strtod(b, NULL) != v) n = snprintf(b, 64, "%.17g", v);
	int has = 0; for (int i = 0; i < n; i++) if (b[i] == '.' || b[i] == 'e' || b[i] == 'n' || b[i] == 'i') has = 1;
	if (!has && n < 60) { b[n++] = '.'; b[n++] = '0'; }
	return n;
}
i64 rt_parse_float(const u8 *s, i64 n, double *out) {
	char b[128];
	if (n <= 0 || n >= (i64)sizeof b) return 0;
	memcpy(b, s, (size_t)n); b[n] = 0;
	char *end; double d = strtod(b, &end);
	if (end != b + n) return 0;
	*out = d; return 1;
}
#endif

/* ======================================================================
 * Arenas: one region of the image per depth, a bump pointer in each. Every thread
 * has a slot of MAX_DEPTH regions (main's is slot 0); A is the calling thread's.
 * ====================================================================== */
#ifdef __wasm__
#define TLS
#else
#define TLS __thread
#endif
typedef struct { u8 *bump[MAX_DEPTH]; u8 *dirty[MAX_DEPTH]; int depth, slot; } Arenas;
static Arenas arenas[MAX_SLOTS];
static TLS Arenas *A = &arenas[0];
static u8 *region_of(Arenas *a, int d) { return slot_region(a->slot, d); }

/* Debug builds poison freed arena memory with 0xDD. Allocation promises zeroed memory
 * (Array(T, len = n), Map, Pool), so poisoned memory is zeroed again when it is handed out:
 * dirty[d] is the top of what resets of depth d have poisoned. Release builds zero on reset. */
#ifdef PMR_RELEASE
static void arena_free(Arenas *a, int d, u8 *base, size_t used) { (void)a; (void)d; plat_release(base, used); }
static void zero_dirty(Arenas *a, int d, u8 *p, i64 size) { (void)a; (void)d; (void)p; (void)size; }
#else
static int poison;
void rt_debug_on(void) { poison = 1; }
static void arena_free(Arenas *a, int d, u8 *base, size_t used) {
	if (!poison) { plat_release(base, used); return; }
	memset(base, 0xDD, used);
	if (base + used > a->dirty[d]) a->dirty[d] = base + used;
}
static void zero_dirty(Arenas *a, int d, u8 *p, i64 size) {
	if (!poison || p >= a->dirty[d]) return;
	size_t n = (size_t)(a->dirty[d] - p);
	memset(p, 0, n < (size_t)size ? n : (size_t)size);
}
#endif

void rt_panic(const char *msg, i64 len, const char *file, i64 line);

static void *bump_alloc(Arenas *a, int d, i64 size, i64 align) {
	u8 *p = (u8 *)(((uintptr_t)a->bump[d] + (uintptr_t)align - 1) & ~((uintptr_t)align - 1));
	if ((size_t)(p + size - region_of(a, d)) > region_size(d)) rt_panic("arena region exhausted", 22, "", 0);
	a->bump[d] = p + size;
	plat_commit(a->bump[d]);
	zero_dirty(a, d, p, size);
	return p;  /* fresh memory is zero; reused memory is cleared on reset, or here when poisoned */
}
void *rt_alloc(i64 size, i64 align) {
	if (size < 0) rt_panic("negative allocation size", 24, "", 0);
	Arenas *a = A;
	return bump_alloc(a, a->depth, size, align);
}
void *rt_alloc_outer(i64 size, i64 align) { Arenas *a = A; return bump_alloc(a, a->depth > 0 ? a->depth - 1 : 0, size, align); }
void rt_arena_push(void) {
	Arenas *a = A;
	if (a->depth + 1 >= MAX_DEPTH) rt_panic("arena blocks nested too deep", 28, "", 0);
	a->depth++;
	a->bump[a->depth] = region_of(a, a->depth);
}
void rt_arena_pop(void) {
	Arenas *a = A;
	u8 *base = region_of(a, a->depth);
	arena_free(a, a->depth, base, (size_t)(a->bump[a->depth] - base));
	a->bump[a->depth] = base;
	a->depth--;
}
int rt_arena_depth(void) { return A->depth; }

/* ======================================================================
 * Output and formatting
 * ====================================================================== */
static char obuf[1 << 16];
static size_t olen;
static void oflush(void) { if (olen) { plat_write(1, obuf, olen); olen = 0; } }
static void owrite(const void *p, size_t n) {
	if (n > sizeof obuf / 2) { oflush(); plat_write(1, p, n); return; }
	if (olen + n > sizeof obuf) oflush();
	memcpy(obuf + olen, p, n); olen += n;
}

/* A sink is stdout, stderr, or a String being built at the top of the current arena. */
typedef struct { u64 ptr; i64 len, cap; } RtString;
#define SPTR(s) ((u8 *)(uintptr_t)(s)->ptr)
static TLS int sink_kind;          /* 0 stdout, 1 stderr, 2 string */
static TLS RtString *sink_str;

/* While threads run, each print call collects its text here and hands it over whole under
 * out_lock, so lines from different threads interleave but never mix. */
static int threads_live;          /* threads spawned and not joined yet */
#ifdef __wasm__
static int multi(void) { return 0; }
static void tput(const void *p, size_t n) { (void)p; (void)n; }
static void tflush(void) {}
#else
#include <pthread.h>
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static TLS char tbuf[4096];
static TLS size_t tlen;
static int multi(void) { return __atomic_load_n(&threads_live, __ATOMIC_ACQUIRE) > 0; }
static void temit(const void *p, size_t n) {
	if (sink_kind == 0) owrite(p, n);
	else { oflush(); plat_write(2, p, n); }
}
static void tflush(void) {
	if (!tlen) return;
	pthread_mutex_lock(&out_lock);
	temit(tbuf, tlen);
	pthread_mutex_unlock(&out_lock);
	tlen = 0;
}
static void tput(const void *p, size_t n) {
	if (tlen + n > sizeof tbuf) tflush();
	if (n > sizeof tbuf) { pthread_mutex_lock(&out_lock); temit(p, n); pthread_mutex_unlock(&out_lock); return; }
	memcpy(tbuf + tlen, p, n); tlen += n;
}
#endif

static void sink_write(const void *p, size_t n) {
	if (sink_kind == 2) {
		/* the string sits at the top of the arena and grows in place */
		plat_commit(SPTR(sink_str) + sink_str->len + n);
		memcpy(SPTR(sink_str) + sink_str->len, p, n);
		sink_str->len += (i64)n;
		A->bump[A->depth] = SPTR(sink_str) + sink_str->len;
	} else if (multi()) tput(p, n);
	else if (sink_kind == 0) owrite(p, n);
	else { oflush(); plat_write(2, p, n); }
}
void rt_sink_stdout(void) { sink_kind = 0; }
void rt_sink_stderr(void) { sink_kind = 1; }
void rt_sink_string(RtString *s) { sink_kind = 2; sink_str = s; s->ptr = (u64)(uintptr_t)A->bump[A->depth]; s->len = 0; s->cap = 0; }
void rt_sink_end(void) {
	if (sink_kind == 2) sink_str->cap = sink_str->len;
	else tflush();
	sink_kind = 0;
}
/* the first thread to panic or exit owns the output from then on; the others stop where they are */
static void out_final(void) {
#ifndef __wasm__
	static int ending;
	if (__atomic_exchange_n(&ending, 1, __ATOMIC_SEQ_CST)) for (;;) pause();
	if (multi()) {
		pthread_mutex_lock(&out_lock);
		if (tlen) { temit(tbuf, tlen); tlen = 0; }
	}
#endif
	oflush();
}

static int fmt_u64(u64 v, char *b) {
	char t[24]; int n = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	for (int i = 0; i < n; i++) b[i] = t[n - 1 - i];
	return n;
}
static int fmt_i64(i64 v, char *b) {
	if (v < 0) { b[0] = '-'; return 1 + fmt_u64((u64)0 - (u64)v, b + 1); }
	return fmt_u64((u64)v, b);
}
void rt_put_str(const u8 *p, i64 n) { sink_write(p, (size_t)n); }
void rt_put_i64(i64 v) { char b[32]; sink_write(b, (size_t)fmt_i64(v, b)); }
void rt_put_u64(u64 v) { char b[32]; sink_write(b, (size_t)fmt_u64(v, b)); }
void rt_put_f64(double v, i64 prec) { char b[400]; int n = fmt_f64(v, prec, b); sink_write(b, (size_t)n); }
void rt_put_bool(i64 v) { if (v) sink_write("true", 4); else sink_write("false", 5); }
void rt_put_hex(u64 v) {
	char b[24]; int n = 0; char t[20]; int k = 0;
	do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
	b[n++] = '0'; b[n++] = 'x';
	while (k) b[n++] = t[--k];
	sink_write(b, (size_t)n);
}

static void err_write(const char *s, size_t n) { plat_write(2, s, n); }
static void err_str(const char *s) { err_write(s, strlen(s)); }

/* ---- the call chain a panic prints ----
 * Native: nothing is recorded while the program runs. A panic walks the frame-pointer chain
 * (every tinygen function keeps [fp] = the caller's fp and [fp+8] = the return address; C code
 * built for a trace gets -fno-omit-frame-pointer, and so does this file), then names each
 * return address from the program's own ELF .symtab and DWARF .debug_line, read from
 * /proc/self/exe. gen hands over a table that turns a symbol into the source file and name
 * (rt_trace_init); without the call there is no chain. Everything on the panic path uses static
 * buffers and a read-only mapping of the executable: no arena memory.
 * wasm has no stack to walk, so there the generated code keeps a shadow stack instead.
 * Both print the same format. */
#if !defined(PMR_RELEASE) || defined(PMR_TRACE)
#define PMR_HAS_TRACE 1
#endif
#ifdef PMR_HAS_TRACE
#define SS_HEAD 20                    /* a deeper chain shows this many innermost frames ... */
#define SS_TAIL 10                    /* ... and this many outermost */
static void ss_put_int(i64 v) { char b[32]; err_write(b, (size_t)fmt_i64(v, b)); }
static void ss_line(const char *file, i64 line, const char *name, const char *pre) {
	err_str("  at "); err_str(file);
	if (line > 0) { err_write(":", 1); ss_put_int(line); }
	if (pre) err_str(pre);
	if (name) { err_str(" in "); err_str(name); }
	err_write("\n", 1);
}
static void ss_more(i64 n) { err_str("  ... "); ss_put_int(n); err_str(" more\n"); }
#endif

#if defined(PMR_HAS_TRACE) && defined(__wasm__)
/* ---- wasm: the shadow call stack ----
 * Each function pushes a frame {function id, line} on a fixed array at entry and pops it at
 * every return; the caller stores its current line into its own frame before each call. The
 * generated code reads and writes rt_ss_top directly (an 8-byte slot holding an address, like
 * every pointer in memory), and rt_trace_init hands over the name table. */
#define SS_MAX 65536                  /* slots; slot 0 is a sentinel. V8's stack is about 8 MB: a deeper chain overflows it first */
typedef struct { u32 fn, line; } SsFrame;
/* aligned to its own size: the generated code finds the end by testing the address's low bits */
static SsFrame ss_frames[SS_MAX] __attribute__((aligned(SS_MAX * sizeof(SsFrame))));
u64 rt_ss_top;
/* table: u32 offsets {file, name} per function, then their NUL-terminated strings */
static const u8 *ss_tab;
static i64 ss_nfn;
static const char *ss_file(u32 fn) { return fn < (u64)ss_nfn ? (const char *)ss_tab + ((const u32 *)ss_tab)[2 * fn] : ""; }
static const char *ss_name(u32 fn) { return fn < (u64)ss_nfn ? (const char *)ss_tab + ((const u32 *)ss_tab)[2 * fn + 1] : "?"; }
void rt_trace_init(const u8 *table, i64 nfn) {
	ss_tab = table; ss_nfn = nfn;
	rt_ss_top = (u64)(uintptr_t)&ss_frames[0];
}
/* the chain below the panic's first line, innermost first. (file, line) is where the panic
 * is: the innermost frame's own line is not recorded, only the lines of its calls. */
static void ss_print(const char *file, i64 line) {
	if (!ss_tab) return;
	i64 n = (i64)(((SsFrame *)(uintptr_t)rt_ss_top) - ss_frames);
	if (n <= 0 || n >= SS_MAX) return;
	for (i64 k = n; k >= 1; k--) {
		if (n > SS_HEAD + SS_TAIL && k == n - SS_HEAD) {
			ss_more(n - SS_HEAD - SS_TAIL);
			k = SS_TAIL + 1; continue;
		}
		SsFrame *f = &ss_frames[k];
		const char *ff = ss_file(f->fn);
		if (k == n && file && *file) {
			/* a panic in code inlined from another module: show it, then the frame it runs in */
			if (strcmp(file, ff) != 0) { ss_line(file, line, 0, " (inlined)"); ss_line(ff, f->line, ss_name(f->fn), 0); }
			else ss_line(file, line, ss_name(f->fn), 0);
		} else if (k == n) ss_line(ff, 0, ss_name(f->fn), 0);
		else ss_line(ff, f->line, ss_name(f->fn), 0);
	}
}
/* a function is about to push past the last slot: its caller is the innermost frame */
void rt_ss_overflow(i64 fn) {
	char b[260]; size_t k = strlen(ss_name((u32)fn)); if (k > 200) k = 200;
	memcpy(b, "stack overflow in ", 18); memcpy(b + 18, ss_name((u32)fn), k);
	SsFrame *top = (SsFrame *)(uintptr_t)rt_ss_top;
	rt_panic(b, (i64)(18 + k), ss_file(top->fn), top->line);
}
#elif defined(PMR_HAS_TRACE) && (defined(__linux__) || defined(__APPLE__))
/* ---- native: the frame-pointer walk ---- */
extern int main(int argc, char **argv);
/* the table gen writes: nfn records "symbol\0file\0name\0", one per function with a body */
static const char *ss_tab;
static i64 ss_nfn;
static __thread uintptr_t uw_main_fp; /* main's frame (a thread's entry): the walk stops below it, at pmr_entry (the thunk) */

typedef struct {
#ifdef __linux__
	const u8 *base; size_t size;
	const Elf64_Sym *sym; size_t nsym; const char *str; size_t strsz;
	const u8 *line; size_t linesz;
	uintptr_t bias;                   /* where the program is loaded, against the addresses in its file */
#else
	int unused;
#endif
} UwImg;

static int uw_table(const char *sym, size_t n, const char **file, const char **name) {
	const char *r = ss_tab;
	for (i64 i = 0; i < ss_nfn; i++) {
		size_t sl = strlen(r); const char *f = r + sl + 1; const char *nm = f + strlen(f) + 1;
		if (sl == n && memcmp(r, sym, n) == 0) { *file = f; *name = nm; return 1; }
		r = nm + strlen(nm) + 1;
	}
	return 0;
}
/* a path the line table spelled, against the one the program was built with: the table drops
 * the directory when it is the build's own */
static int uw_same_path(const char *a, const char *b) {
	size_t na = strlen(a), nb = strlen(b);
	if (na < nb) { const char *t = a; a = b; b = t; size_t s = na; na = nb; nb = s; }
	if (memcmp(a + na - nb, b, nb) != 0) return 0;
	return na == nb || a[na - nb - 1] == '/';
}

#ifdef __linux__
static int uw_in(const UwImg *im, u64 off, u64 len) { return off <= im->size && len <= im->size - off; }
/* maps the running executable and finds its symbols and line table */
static int uw_img(UwImg *im) {
	memset(im, 0, sizeof *im);
	int fd = open("/proc/self/exe", O_RDONLY);
	if (fd < 0) return 0;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) { close(fd); return 0; }
	void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return 0;
	im->base = m; im->size = (size_t)st.st_size;
	const Elf64_Ehdr *eh = m;
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_shentsize != sizeof(Elf64_Shdr)
	    || eh->e_shstrndx >= eh->e_shnum || !uw_in(im, eh->e_shoff, (u64)eh->e_shnum * sizeof(Elf64_Shdr))) return 0;
	const Elf64_Shdr *sh = (const Elf64_Shdr *)(im->base + eh->e_shoff);
	const Elf64_Shdr *ss = &sh[eh->e_shstrndx];
	if (!uw_in(im, ss->sh_offset, ss->sh_size)) return 0;
	const char *names = (const char *)im->base + ss->sh_offset;
	for (unsigned i = 0; i < eh->e_shnum; i++) {
		if (!uw_in(im, sh[i].sh_offset, sh[i].sh_size) || sh[i].sh_name >= ss->sh_size) continue;
		if (sh[i].sh_type == SHT_SYMTAB && sh[i].sh_link < eh->e_shnum) {
			const Elf64_Shdr *st2 = &sh[sh[i].sh_link];
			if (!uw_in(im, st2->sh_offset, st2->sh_size)) continue;
			im->sym = (const Elf64_Sym *)(im->base + sh[i].sh_offset); im->nsym = sh[i].sh_size / sizeof(Elf64_Sym);
			im->str = (const char *)im->base + st2->sh_offset; im->strsz = st2->sh_size;
		} else if (strcmp(names + sh[i].sh_name, ".debug_line") == 0) {
			im->line = im->base + sh[i].sh_offset; im->linesz = sh[i].sh_size;
		}
	}
	if (!im->sym) return 0;
	/* PIE: main's address now against its address in the file */
	for (size_t i = 0; i < im->nsym; i++) {
		const Elf64_Sym *s = &im->sym[i];
		if (ELF64_ST_TYPE(s->st_info) == STT_FUNC && s->st_name < im->strsz && strcmp(im->str + s->st_name, "main") == 0) {
			im->bias = (uintptr_t)&main - (uintptr_t)s->st_value; return 1;
		}
	}
	return 0;
}
/* the function symbol holding runtime address la: its name up to a C compiler's ".part.0" or
 * ".constprop.0" suffix, and its start */
static int uw_sym(const UwImg *im, u64 la, const char **nm, size_t *len, u64 *start) {
	u64 a = la - im->bias;
	for (size_t i = 0; i < im->nsym; i++) {
		const Elf64_Sym *s = &im->sym[i];
		if (ELF64_ST_TYPE(s->st_info) != STT_FUNC || s->st_shndx == SHN_UNDEF || s->st_name >= im->strsz) continue;
		if (a < s->st_value || a >= s->st_value + (s->st_size ? s->st_size : 1)) continue;
		*nm = im->str + s->st_name;
		size_t l = 0; while ((*nm)[l] && (*nm)[l] != '.') l++;
		*len = l; *start = s->st_value + im->bias;
		return 1;
	}
	return 0;
}

/* ---- DWARF .debug_line, versions 2 to 4 (tinygen's, and the C compiler's with -gdwarf-4) ---- */
typedef struct { const u8 *p, *e; } UwCur;
static u64 uw_u(UwCur *c, int n) { u64 v = 0; for (int i = 0; i < n && c->p < c->e; i++) v |= (u64)*c->p++ << (8 * i); return v; }
static u64 uw_uleb(UwCur *c) {
	u64 v = 0; int sh = 0;
	while (c->p < c->e) { u8 b = *c->p++; if (sh < 64) v |= (u64)(b & 0x7f) << sh; sh += 7; if (!(b & 0x80)) break; }
	return v;
}
static i64 uw_sleb(UwCur *c) {
	i64 v = 0; int sh = 0; u8 b = 0;
	while (c->p < c->e) { b = *c->p++; if (sh < 64) v |= (i64)(b & 0x7f) << sh; sh += 7; if (!(b & 0x80)) break; }
	if (sh < 64 && (b & 0x40)) v |= -((i64)1 << sh);
	return v;
}
static const char *uw_str(UwCur *c) { const char *s = (const char *)c->p; while (c->p < c->e && *c->p) c->p++; if (c->p < c->e) c->p++; return s; }

#define UW_DIRS 512
#define UW_FILES 8192
static const char *uw_dirs[UW_DIRS]; static u32 uw_ndirs;
static struct { const char *name; u32 dir; } uw_files[UW_FILES]; static u32 uw_nfiles;
static u8 uw_own[UW_FILES];           /* per file of the unit: 0 not asked, 1 the function's file, 2 another */
static char uw_rowbuf[2048];          /* the spelling of the file of the row found */

static void uw_join(u32 f) {
	uw_rowbuf[0] = 0;
	if (f < 1 || f > uw_nfiles) { memcpy(uw_rowbuf, "?", 2); return; }
	const char *name = uw_files[f - 1].name; u32 d = uw_files[f - 1].dir;
	size_t n = 0;
	if (d >= 1 && d <= uw_ndirs && name[0] != '/') {
		size_t dl = strlen(uw_dirs[d - 1]); if (dl > sizeof uw_rowbuf - 2) dl = sizeof uw_rowbuf - 2;
		memcpy(uw_rowbuf, uw_dirs[d - 1], dl); n = dl; uw_rowbuf[n++] = '/';
	}
	size_t nl = strlen(name); if (nl > sizeof uw_rowbuf - 1 - n) nl = sizeof uw_rowbuf - 1 - n;
	memcpy(uw_rowbuf + n, name, nl); uw_rowbuf[n + nl] = 0;
}

/* One unit's program: the last row at or before `target`. rows[].file is joined into uw_rowbuf.
 * `own` is the line of the last row before it in the function's own file: where a call sits
 * when the row itself comes from code inlined from another module. */
static int uw_unit(UwCur c, int ver, u64 target, const char *fnfile, i64 *line, i64 *own) {
	u32 hlen = (u32)uw_u(&c, 4);
	const u8 *prog = c.p + hlen;
	if (prog > c.e) return 0;
	u32 minins = (u32)uw_u(&c, 1);
	if (ver >= 4) uw_u(&c, 1);
	uw_u(&c, 1);
	int lbase = (int8_t)uw_u(&c, 1);
	u32 lrange = (u32)uw_u(&c, 1), opbase = (u32)uw_u(&c, 1);
	u8 lens[256]; memset(lens, 0, sizeof lens);
	for (u32 i = 1; i < opbase; i++) { u8 v = (u8)uw_u(&c, 1); if (i < 256) lens[i] = v; }
	if (lrange == 0) return 0;
	uw_ndirs = 0; uw_nfiles = 0;
	while (c.p < prog && *c.p) { const char *s = uw_str(&c); if (uw_ndirs < UW_DIRS) uw_dirs[uw_ndirs++] = s; }
	c.p++;
	while (c.p < prog && *c.p) {
		const char *s = uw_str(&c); u32 d = (u32)uw_uleb(&c); uw_uleb(&c); uw_uleb(&c);
		if (uw_nfiles < UW_FILES) { uw_files[uw_nfiles].name = s; uw_files[uw_nfiles].dir = d; uw_nfiles++; }
	}
	memset(uw_own, 0, uw_nfiles);
	UwCur p = { prog, c.e };
	u64 addr = 0; u32 file = 1; i64 ln = 1;
	int have = 0; u64 pfile = 0; i64 pline = 0, pown = 0, curown = 0;
	while (p.p < p.e) {
		u8 op = *p.p++;
		int emit = 0, end = 0;
		if (op >= opbase) {
			u32 adj = op - opbase;
			addr += (u64)(adj / lrange) * minins; ln += lbase + (i64)(adj % lrange); emit = 1;
		} else if (op == 0) {
			u64 len = uw_uleb(&p);
			const u8 *next = p.p + len;
			if (len == 0 || next > p.e) return 0;
			u8 sub = *p.p++;
			if (sub == 1) end = 1;
			else if (sub == 2) addr = uw_u(&p, (int)(len - 1 > 8 ? 8 : len - 1));
			p.p = next;
		} else switch (op) {
		case 1: emit = 1; break;
		case 2: addr += uw_uleb(&p) * minins; break;
		case 3: ln += uw_sleb(&p); break;
		case 4: file = (u32)uw_uleb(&p); break;
		case 8: addr += (u64)((255 - opbase) / lrange) * minins; break;
		case 9: addr += uw_u(&p, 2); break;
		case 5: case 12: uw_uleb(&p); break;
		default: for (u8 i = 0; i < lens[op]; i++) uw_uleb(&p); break;   /* 6, 7, 10, 11 take none */
		}
		if (emit || end) {
			if (addr > target) {
				if (have) { *line = pline; *own = pown; uw_join((u32)pfile); return 1; }
				if (end) { addr = 0; file = 1; ln = 1; }
				continue;             /* the sequence starts after the target */
			}
			if (end) { have = 0; curown = 0; addr = 0; file = 1; ln = 1; continue; }
			/* a row at or before the target; the last one wins */
			if (file >= 1 && file <= uw_nfiles) {
				if (!uw_own[file - 1]) { uw_join(file); uw_own[file - 1] = uw_same_path(uw_rowbuf, fnfile) ? 1 : 2; }
				if (uw_own[file - 1] == 1) curown = ln;
			}
			have = 1; pfile = file; pline = ln; pown = curown;
		}
	}
	return 0;
}
static int uw_line(const UwImg *im, u64 la, const char *fnfile, const char **rowfile, i64 *line, i64 *own) {
	u64 target = la - im->bias;
	const u8 *p = im->line, *end = p + im->linesz;
	while (p && end - p > 16) {
		u32 ulen = (u32)((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24);
		if (ulen == 0 || ulen >= 0xfffffff0u || (u64)ulen > (u64)(end - p - 4)) break;
		UwCur c = { p + 4, p + 4 + ulen };
		int ver = (int)uw_u(&c, 2);
		if (ver >= 2 && ver <= 4 && uw_unit(c, ver, target, fnfile, line, own)) { *rowfile = uw_rowbuf; return 1; }
		p = c.e;
	}
	return 0;
}
#else /* __APPLE__ */
/* macOS: the linker leaves DWARF in the object files (a .dSYM holds it), so no lines; the
 * function names come from dladdr and the same table */
static int uw_img(UwImg *im) { (void)im; return 1; }
static int uw_sym(const UwImg *im, u64 la, const char **nm, size_t *len, u64 *start) {
	(void)im;
	Dl_info di;
	if (!dladdr((void *)(uintptr_t)la, &di) || !di.dli_sname) return 0;
	*nm = di.dli_sname;
	if ((*nm)[0] == '_') (*nm)++;        /* Mach-O prefixes C names */
	size_t l = 0; while ((*nm)[l] && (*nm)[l] != '.') l++;
	*len = l; *start = (u64)(uintptr_t)di.dli_saddr;
	return 1;
}
static int uw_line(const UwImg *im, u64 la, const char *fnfile, const char **rowfile, i64 *line, i64 *own) {
	(void)im; (void)la; (void)fnfile; (void)rowfile; (void)line; (void)own; return 0;
}
#endif

/* the module's file and the source name of the function at la, when it is one of the program's */
static int uw_name(const UwImg *im, u64 la, const char **file, const char **name, u64 *start) {
	const char *nm; size_t len;
	if (!uw_sym(im, la, &nm, &len, start)) return 0;
	return uw_table(nm, len, file, name);
}

/* ---- collecting the frames: the first SS_HEAD and last SS_TAIL, and how many there are ---- */
static u64 uw_head[SS_HEAD], uw_tail[SS_TAIL];
static i64 uw_n;
static u64 uw_pend; static int uw_havep, uw_started;
/* A frame is held back until the next arrives: the last one found is pmr_entry's caller side
 * and never shown. Runtime frames before the first generated function are left out. */
static void uw_add(const UwImg *im, u64 la) {
	if (!uw_started) {
		const char *f, *n; u64 s;
		if (!uw_name(im, la, &f, &n, &s)) return;
		uw_started = 1;
	}
	if (uw_havep) {
		if (uw_n < SS_HEAD) uw_head[uw_n] = uw_pend;
		uw_tail[uw_n % SS_TAIL] = uw_pend;
		uw_n++;
	}
	uw_pend = la; uw_havep = 1;
}
/* fp: a frame record, [fp] the caller's fp and [fp+8] the return address, up to main's */
static void uw_walk(const UwImg *im, uintptr_t fp, uintptr_t lo) {
	while (fp >= lo && (fp & 7) == 0 && fp < uw_main_fp) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
		if (next == uw_main_fp || next <= fp || next > uw_main_fp || ret == 0) break;
		uw_add(im, ret - 1);          /* inside the call instruction, not after it */
		fp = next;
	}
}

static void uw_print_frame(const UwImg *im, u64 la, const char *file, i64 line) {
	const char *fnfile, *name; u64 start;
	if (!uw_name(im, la, &fnfile, &name, &start)) return;
	const char *rowfile = 0; i64 rl = 0, own = 0;
	int have = uw_line(im, la, fnfile, &rowfile, &rl, &own);
	if (file && *file) {              /* the innermost frame: the panic's own place */
		if (uw_same_path(file, fnfile)) ss_line(file, line, name, 0);
		else { ss_line(file, line, 0, " (inlined)"); ss_line(fnfile, own, name, 0); }
	} else if (!have) ss_line(fnfile, 0, name, 0);
	else if (uw_same_path(rowfile, fnfile)) ss_line(fnfile, rl, name, 0);
	else { ss_line(rowfile, rl, 0, " (inlined)"); ss_line(fnfile, own, name, 0); }
}
static void uw_report(const UwImg *im, const char *file, i64 line) {
	i64 n = uw_n;
	for (i64 k = 0; k < n; k++) {
		if (n > SS_HEAD + SS_TAIL && k == SS_HEAD) { ss_more(n - SS_HEAD - SS_TAIL); k = n - SS_TAIL; }
		uw_print_frame(im, k < SS_HEAD ? uw_head[k] : uw_tail[k % SS_TAIL], k == 0 ? file : 0, line);
	}
}
static void ss_print(const char *file, i64 line) {
	if (!ss_tab) return;
	UwImg im;
	if (!uw_img(&im)) return;
	uw_n = 0; uw_havep = 0; uw_started = 0;
	uw_walk(&im, (uintptr_t)__builtin_frame_address(0), 0);
	uw_report(&im, file, line);
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
/* ---- runaway recursion: the stack's end is a SIGSEGV, caught on a stack of its own ---- */
static u8 uw_alt[65536] __attribute__((aligned(16)));
static void ss_header(const char *msg, i64 len, const char *file, i64 line);
static void uw_segv(int sig, siginfo_t *si, void *ucv) {
	ucontext_t *uc = ucv;
	uintptr_t pc, sp, fp, lr = 0;
#if defined(__x86_64__)
	pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP]; sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP]; fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
#else
	pc = (uintptr_t)uc->uc_mcontext.pc; sp = (uintptr_t)uc->uc_mcontext.sp; fp = (uintptr_t)uc->uc_mcontext.regs[29]; lr = (uintptr_t)uc->uc_mcontext.regs[30];
#endif
	uintptr_t a = (uintptr_t)si->si_addr;
	/* a fault just below the stack pointer is the stack running out; anything else is a real crash */
	if (a + 65536 < sp || a >= uw_main_fp) { signal(sig, SIG_DFL); return; }
	out_final();
	char msg[260]; size_t ml = 14; memcpy(msg, "stack overflow", ml);
	const char *hfile = "", *callee = 0; i64 hline = 0;
	UwImg im;
	uw_n = 0; uw_havep = 0; uw_started = 0;
	if (uw_img(&im)) {
		const char *ff, *nm, *sn; size_t sl; u64 start = 0;
		int insym = uw_sym(&im, pc, &sn, &sl, &start);
		if (uw_name(&im, pc, &ff, &nm, &start)) callee = nm;
		if (insym && pc == start) {
			/* the push of the new frame failed: the caller is the innermost frame, its return address is on top */
#if defined(__x86_64__)
			lr = *(uintptr_t *)sp;
#endif
			if (lr) uw_add(&im, lr - 1);
		} else uw_add(&im, pc);
		uw_walk(&im, fp, sp);
		if (uw_n > 0) {
			const char *rf = 0; i64 rl = 0, own = 0;
			if (uw_name(&im, uw_head[0], &ff, &nm, &start)) {
				if (!callee) callee = nm;
				hfile = ff;
				if (uw_line(&im, uw_head[0], ff, &rf, &rl, &own)) { hline = rl; if (!uw_same_path(rf, ff)) hfile = rf; }
			}
		}
	}
	if (callee) { size_t k = strlen(callee); if (k > 200) k = 200; memcpy(msg + ml, " in ", 4); memcpy(msg + ml + 4, callee, k); ml += 4 + k; }
	ss_header(msg, (i64)ml, hfile, hline);
	if (uw_n > 0) uw_report(&im, 0, 0);
	plat_exit(101);
}
#define UW_HAVE_SEGV 1
#endif
#endif /* native */

#ifdef PMR_HAS_TRACE
#ifndef __wasm__
/* the chain needs the machine stack to hold what it counts: the 8 MB default is short for
 * runaway or just deep recursion, and the main thread's stack grows up to the limit when
 * touched, so raise the soft limit */
static void ss_grow_stack(void) {
	struct rlimit rl;
	rlim_t want = (rlim_t)256 << 20;
	if (getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= want) return;
	rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= want ? want : rl.rlim_max;
	setrlimit(RLIMIT_STACK, &rl);
}
void rt_trace_init(const u8 *table, i64 nfn) {
	ss_tab = (const char *)table; ss_nfn = nfn;
	ss_grow_stack();
#ifdef UW_HAVE_SEGV
	stack_t st; memset(&st, 0, sizeof st);
	st.ss_sp = uw_alt; st.ss_size = sizeof uw_alt;
	sigaltstack(&st, NULL);
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = uw_segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
#endif
}
#endif
#else
static void ss_print(const char *file, i64 line) { (void)file; (void)line; }
#endif

static void ss_header(const char *msg, i64 len, const char *file, i64 line) {
	if (file && *file) {
		char b[32];
		err_str(file); err_write(":", 1); err_write(b, (size_t)fmt_i64(line, b)); err_str(": ");
	}
	err_str("panic: "); err_write(msg, (size_t)len); err_write("\n", 1);
}
void rt_panic(const char *msg, i64 len, const char *file, i64 line) {
	out_final();
	ss_header(msg, len, file, line);
	ss_print(file, line);
	plat_exit(101);
}
/* Debug builds: a value of arena depth dv stored into depth dd outlives its place. A value
 * outside the image (C pointers, string literals, the stack) has no depth and passes. */
static void depth_panic(int dv, int dd, int is_static, const char *file, i64 line) {
	char b[160]; int n = 0;
	memcpy(b, "value from arena depth ", 23); n = 23;
	n += fmt_i64(dv, b + n);
	memcpy(b + n, " stored into depth ", 19); n += 19;
	n += fmt_i64(dd, b + n);
	if (is_static) { memcpy(b + n, " (a static)", 11); n += 11; }
	memcpy(b + n, ", use copy", 10); n += 10;
	rt_panic(b, n, file, line);
}
static void thread_escape_panic(const char *file, i64 line) {
	static const char m[] = "value from a thread's arena stored outside it: the arena ends with the thread";
	rt_panic(m, (i64)sizeof m - 1, file, line);
}
/* v: the memory a value points at; dest: an address inside the place it is stored into. Depths
 * compare within one thread's slot; a thread's own memory stored into another thread's memory
 * outlives the thread. Memory of another thread stored into the caller's is older: it passes. */
void rt_depth_check(const void *v, const void *dest, const char *file, i64 line) {
	int rv = addr_region((uintptr_t)v);
	if (rv <= 0) return;
	int rd = addr_region((uintptr_t)dest);
	if (rd < 0) return;
	if (rv / MAX_DEPTH != rd / MAX_DEPTH) { if (rv / MAX_DEPTH == A->slot) thread_escape_panic(file, line); return; }
	if (rv % MAX_DEPTH > rd % MAX_DEPTH) depth_panic(rv % MAX_DEPTH, rd % MAX_DEPTH, 0, file, line);
}
/* statics count as depth 0 of main's slot */
void rt_depth_check_static(const void *v, const char *file, i64 line) {
	int rv = addr_region((uintptr_t)v);
	if (rv <= 0) return;
	if (rv / MAX_DEPTH != 0) thread_escape_panic(file, line);
	depth_panic(rv, 0, 1, file, line);
}
void rt_panic_bounds(i64 i, i64 len, const char *file, i64 line) {
	char b[128]; int n = 0;
	memcpy(b, "index ", 6); n = 6;
	n += fmt_i64(i, b + n);
	memcpy(b + n, " out of range for length ", 25); n += 25;
	n += fmt_i64(len, b + n);
	rt_panic(b, n, file, line);
}
void rt_panic_full(const char *what, const char *file, i64 line) {
	char b[256]; size_t k = strlen(what); if (k > 200) k = 200;
	memcpy(b, what, k); memcpy(b + k, " full", 5);
	rt_panic(b, (i64)(k + 5), file, line);
}

/* ---- maps: open addressing, keys of plain types or Str ---- */
/* every field is 8 bytes on every target: the code generator reads them by offset */
typedef struct {
	u64 keys, vals, used;     /* pointers; used: 0 empty, 1 full, 2 deleted */
	i64 len, cap, slots;
	i64 ksize, vsize, kstr;
} RtMap;
#define MKEYS(m) ((u8 *)(uintptr_t)(m)->keys)
#define MVALS(m) ((u8 *)(uintptr_t)(m)->vals)
#define MUSED(m) ((u8 *)(uintptr_t)(m)->used)
/* a Str in memory: an 8-byte pointer and an 8-byte length */
static const u8 *str_ptr8(const u8 *s) { u64 p; memcpy(&p, s, 8); return (const u8 *)(uintptr_t)p; }
static i64 str_len8(const u8 *s) { i64 n; memcpy(&n, s + 8, 8); return n; }

static u64 hash_bytes(const u8 *p, i64 n) {
	u64 h = 1469598103934665603ull;
	for (i64 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
	return h ^ (h >> 29);
}
static u64 key_hash(RtMap *m, const u8 *k) {
	if (m->kstr) return hash_bytes(str_ptr8(k), str_len8(k));
	return hash_bytes(k, m->ksize);
}
static int key_eq(RtMap *m, const u8 *a, const u8 *b) {
	if (m->kstr) {
		i64 na = str_len8(a), nb = str_len8(b);
		return na == nb && memcmp(str_ptr8(a), str_ptr8(b), (size_t)na) == 0;
	}
	return memcmp(a, b, (size_t)m->ksize) == 0;
}
RtMap *rt_map_new(i64 cap, i64 ksize, i64 vsize, i64 kstr) {
	RtMap *m = rt_alloc(sizeof(RtMap), 8);
	i64 slots = 8;
	while (slots < cap * 2) slots *= 2;
	m->cap = cap; m->slots = slots; m->ksize = ksize; m->vsize = vsize; m->kstr = kstr;
	m->keys = (u64)(uintptr_t)rt_alloc(slots * ksize, 8);
	m->vals = (u64)(uintptr_t)rt_alloc(slots * (vsize ? vsize : 1), 8);
	m->used = (u64)(uintptr_t)rt_alloc(slots, 1);
	return m;
}
i64 rt_map_find(RtMap *m, const u8 *k) {
	u64 mask = (u64)m->slots - 1;
	u64 i = key_hash(m, k) & mask;
	for (i64 probes = 0; probes < m->slots; probes++) {
		if (MUSED(m)[i] == 0) return -1;
		if (MUSED(m)[i] == 1 && key_eq(m, MKEYS(m) + i * m->ksize, k)) return (i64)i;
		i = (i + 1) & mask;
	}
	return -1;
}
/* slot for k; *fresh is 1 when the key was not there */
i64 rt_map_insert(RtMap *m, const u8 *k, i64 *fresh, const char *file, i64 line) {
	i64 f = rt_map_find(m, k);
	if (f >= 0) { *fresh = 0; return f; }
	if (m->len >= m->cap) rt_panic_full("Map", file, line);
	u64 mask = (u64)m->slots - 1;
	u64 i = key_hash(m, k) & mask;
	while (MUSED(m)[i] == 1) i = (i + 1) & mask;
	MUSED(m)[i] = 1;
	memcpy(MKEYS(m) + i * m->ksize, k, (size_t)m->ksize);
	m->len++;
	*fresh = 1;
	return (i64)i;
}
i64 rt_map_remove(RtMap *m, const u8 *k) {
	i64 f = rt_map_find(m, k);
	if (f < 0) return -1;
	MUSED(m)[f] = 2;
	m->len--;
	return f;
}
void rt_map_clear(RtMap *m) { memset(MUSED(m), 0, (size_t)m->slots); m->len = 0; }

/* ---- pools: fixed slots, a free list, a generation per slot (odd: in use) ----
   Pool(T) of std/pool.pmr: these 56 bytes are the whole value, every field 8 bytes on every target. A handle is
   the generation over the slot index in one 64-bit word. */
typedef struct { u64 elems, gens, free; i64 len, cap, top, nfree; } RtPool;
#define PGENS(p) ((uint32_t *)(uintptr_t)(p)->gens)
#define PFREE(p) ((uint32_t *)(uintptr_t)(p)->free)
void rt_pool_init(RtPool *p, i64 cap, i64 esize, i64 align, const char *file, i64 line) {
	if (cap > 0xffffffffll) rt_panic("Pool capacity too large", 23, file, line);
	p->elems = (u64)(uintptr_t)rt_alloc(cap * (esize ? esize : 1), align);
	p->gens = (u64)(uintptr_t)rt_alloc(cap * 4, 4);
	p->free = (u64)(uintptr_t)rt_alloc(cap * 4, 4);
	p->len = 0; p->cap = cap; p->top = 0; p->nfree = 0;
}
/* a slot for a new element; the handle packs the generation over the index */
i64 rt_pool_take(RtPool *p, const char *file, i64 line) {
	i64 i;
	if (p->nfree) i = PFREE(p)[--p->nfree];
	else if (p->top < p->cap) i = p->top++;
	else { rt_panic_full("Pool", file, line); return 0; }
	PGENS(p)[i]++;
	p->len++;
	return (i64)(((u64)PGENS(p)[i] << 32) | (u64)i);
}
static int pool_live(RtPool *p, i64 h) {
	u64 i = (u64)h & 0xffffffffu, g = (u64)h >> 32;
	return (i64)i < p->top && PGENS(p)[i] == g && (g & 1);
}
i64 rt_pool_has(RtPool *p, i64 h) { return pool_live(p, h); }
/* the slot a live handle names; a stale one panics */
i64 rt_pool_slot(RtPool *p, i64 h, const char *file, i64 line) {
	if (!pool_live(p, h)) rt_panic("stale handle: its element was removed", 37, file, line);
	return (i64)((u64)h & 0xffffffffu);
}
void rt_pool_release(RtPool *p, i64 i) {
	PGENS(p)[i]++;
	PFREE(p)[p->nfree++] = (uint32_t)i;
	p->len--;
}
void rt_pool_clear(RtPool *p) {
	for (i64 i = 0; i < p->top; i++) if (PGENS(p)[i] & 1) { PGENS(p)[i]++; PFREE(p)[p->nfree++] = (uint32_t)i; }
	p->len = 0;
}

/* ---- copy(x): deep copy of what a value holds memory for ----
   The compiler passes a table describing the type as u32 words, one node per type,
   nodes refer to each other by word index (so recursive types are fine):
     1 Str   2 String   3 Array es elem align   4 Map kstr vsize val
     5 struct n (offset node)*n   6 union poff n (tag node)*n   7 Maybe poff node
     8 [N]T n es elem   9 Pool es elem align   10 a pointer, kept (relocation tables only)
   elem/val/node are DC_NONE when that part holds no memory. rt_deep_copy fixes up the
   bitwise copy at p in place, allocating in the enclosing arena.
   The same walk moves a value between threads (relocation, with dcx set): only buffers inside
   [lo, hi), the memory that is going away, are copied, into the current arena or a channel's
   byte ring; the rest is kept. A sizing pass first counts what the copy will take and writes
   nothing. A raw pointer into [lo, hi) cannot be kept: what it points to ends. */
#define DC_NONE 0xFFFFFFFFu
typedef struct {
	uintptr_t lo, hi;      /* the memory that is moved out of */
	int sizing;            /* only count: used is the bytes the copy will take */
	i64 used;              /* the count, or the next offset in ring */
	u8 *ring;              /* copy into ring + used instead of the current arena */
	uintptr_t place;       /* where the value goes: a kept pointer must not outlive it */
	const char *what;      /* the panic when it would */
	const char *file; i64 line;
} DcCtx;
static TLS DcCtx *dcx;
static u32 dc_rd(const u8 *tab, u32 w) { u32 v; memcpy(&v, tab + (size_t)w * 4, 4); return v; }
static u8 *dc_dup(u64 src, i64 keep, i64 size, i64 align) {
	DcCtx *c = dcx;
	if (c) {
		if (src < c->lo || src >= c->hi) return (u8 *)(uintptr_t)src;
		c->used = (c->used + align - 1) & ~(align - 1);
		if (c->sizing) { c->used += size; return (u8 *)(uintptr_t)src; }
		u8 *d = c->ring ? c->ring + c->used : bump_alloc(A, A->depth, size, align);
		c->used += size;
		if (keep > 0) memcpy(d, (const u8 *)(uintptr_t)src, (size_t)keep);
		return d;
	}
	u8 *d = rt_alloc_outer(size, align);
	if (keep > 0) memcpy(d, (const u8 *)(uintptr_t)src, (size_t)keep);
	return d;
}
/* a sizing pass leaves the value alone: dc_dup handed back the same addresses */
static void dc_put8(u8 *p, u64 v) { if (!dcx || !dcx->sizing) memcpy(p, &v, 8); }
static int addr_region(uintptr_t a);
/* a pointer kept by a relocation: inside the memory moved out of, it must point no deeper than the place */
static void dc_keep(u64 v) {
	DcCtx *c = dcx;
	if (!c || v < c->lo || v >= c->hi) return;
	int rv = addr_region((uintptr_t)v), rp = addr_region(c->place);
	if (rv >= 0 && rp >= 0 && rv / MAX_DEPTH == rp / MAX_DEPTH && rv % MAX_DEPTH <= rp % MAX_DEPTH) return;
	rt_panic(c->what, (i64)strlen(c->what), c->file, c->line);
}
/* does a relocation move what src points to? (copy moves everything) A kept buffer is not walked into. */
static int dc_moves(u64 src) { return !dcx || (src >= dcx->lo && src < dcx->hi); }
static void dc_fix(u8 *p, const u8 *tab, u32 nd);
static void dc_str(u8 *p) {   /* a Str or the Str key of a map */
	u64 ptr; i64 len; memcpy(&ptr, p, 8); memcpy(&len, p + 8, 8);
	u64 d = (u64)(uintptr_t)dc_dup(ptr, len, len, 1);
	dc_put8(p, d);
}
static void dc_fix(u8 *p, const u8 *tab, u32 nd) {
	switch (dc_rd(tab, nd)) {
	case 1: dc_str(p); break;
	case 2: case 3: {
		u64 ptr; i64 len, cap; memcpy(&ptr, p, 8); memcpy(&len, p + 8, 8); memcpy(&cap, p + 16, 8);
		if (!dc_moves(ptr)) break;
		int arr = dc_rd(tab, nd) == 3;
		i64 es = arr ? (i64)dc_rd(tab, nd + 1) : 1, al = arr ? (i64)dc_rd(tab, nd + 3) : 1;
		u8 *d = dc_dup(ptr, len * es, cap * es, al);
		dc_put8(p, (u64)(uintptr_t)d);
		if (arr && dc_rd(tab, nd + 2) != DC_NONE) for (i64 i = 0; i < len; i++) dc_fix(d + i * es, tab, dc_rd(tab, nd + 2));
		break;
	}
	case 4: {
		u64 mp; memcpy(&mp, p, 8);
		if (!mp || !dc_moves(mp)) break;
		RtMap *o = (RtMap *)(uintptr_t)mp;
		RtMap *m = (RtMap *)dc_dup(mp, (i64)sizeof(RtMap), (i64)sizeof(RtMap), 8);
		i64 vs = o->vsize ? o->vsize : 1;
		dc_put8((u8 *)&m->keys, (u64)(uintptr_t)dc_dup(o->keys, o->slots * o->ksize, o->slots * o->ksize, 8));
		dc_put8((u8 *)&m->vals, (u64)(uintptr_t)dc_dup(o->vals, o->slots * vs, o->slots * vs, 8));
		dc_put8((u8 *)&m->used, (u64)(uintptr_t)dc_dup(o->used, o->slots, o->slots, 1));
		u32 vn = dc_rd(tab, nd + 3);
		for (i64 i = 0; i < m->slots; i++) {
			if (MUSED(m)[i] != 1) continue;
			if (m->kstr) dc_str(MKEYS(m) + i * m->ksize);
			if (vn != DC_NONE) dc_fix(MVALS(m) + i * vs, tab, vn);
		}
		dc_put8(p, (u64)(uintptr_t)m);
		break;
	}
	case 5: {
		u32 n = dc_rd(tab, nd + 1);
		for (u32 k = 0; k < n; k++) dc_fix(p + dc_rd(tab, nd + 2 + 2 * k), tab, dc_rd(tab, nd + 3 + 2 * k));
		break;
	}
	case 6: {
		u32 poff = dc_rd(tab, nd + 1), n = dc_rd(tab, nd + 2), tag;
		memcpy(&tag, p, 4);
		for (u32 k = 0; k < n; k++) if (dc_rd(tab, nd + 3 + 2 * k) == tag) { dc_fix(p + poff, tab, dc_rd(tab, nd + 4 + 2 * k)); break; }
		break;
	}
	case 7: {
		u32 tag; memcpy(&tag, p, 4);
		if (tag) dc_fix(p + dc_rd(tab, nd + 1), tab, dc_rd(tab, nd + 2));
		break;
	}
	case 8: {
		u32 n = dc_rd(tab, nd + 1), es = dc_rd(tab, nd + 2), e = dc_rd(tab, nd + 3);
		for (u32 i = 0; i < n; i++) dc_fix(p + (size_t)i * es, tab, e);
		break;
	}
	case 9: {
		/* a Pool: its three tables are copied, and the live slots' elements fixed up in the copy */
		RtPool q; memcpy(&q, p, sizeof q);
		if (!dc_moves(q.elems)) break;
		i64 es = (i64)dc_rd(tab, nd + 1), al = (i64)dc_rd(tab, nd + 3), cs = es ? es : 1;
		u32 en = dc_rd(tab, nd + 2);
		q.elems = (u64)(uintptr_t)dc_dup(q.elems, q.top * es, q.cap * cs, al);
		q.gens = (u64)(uintptr_t)dc_dup(q.gens, q.top * 4, q.cap * 4, 4);
		q.free = (u64)(uintptr_t)dc_dup(q.free, q.nfree * 4, q.cap * 4, 4);
		if (en != DC_NONE) for (i64 i = 0; i < q.top; i++) if (PGENS(&q)[i] & 1) dc_fix((u8 *)(uintptr_t)q.elems + i * es, tab, en);
		if (!dcx || !dcx->sizing) memcpy(p, &q, sizeof q);
		break;
	}
	case 10: { u64 v; memcpy(&v, p, 8); dc_keep(v); break; }
	}
}
void rt_deep_copy(u8 *p, const u8 *tab, i64 root) { dc_fix(p, tab, (u32)root); }

/* ---- strings ---- */
i64 rt_str_find(const u8 *h, i64 hn, const u8 *n, i64 nn) {
	if (nn == 0) return 0;
	for (i64 i = 0; i + nn <= hn; i++) if (h[i] == n[0] && memcmp(h + i, n, (size_t)nn) == 0) return i;
	return -1;
}
i64 rt_str_eq(const u8 *a, i64 an, const u8 *b, i64 bn) { return an == bn && memcmp(a, b, (size_t)an) == 0; }
/* returns 1 and stores the value when s is a whole integer */
i64 rt_parse_int(const u8 *s, i64 n, i64 *out) {
	i64 i = 0, neg = 0, v = 0;
	if (n == 0) return 0;
	if (s[0] == '-' || s[0] == '+') { neg = s[0] == '-'; i = 1; }
	if (i >= n) return 0;
	for (; i < n; i++) { if (s[i] < '0' || s[i] > '9') return 0; v = v * 10 + (s[i] - '0'); }
	*out = neg ? -v : v;
	return 1;
}
i64 rt_utf8_decode(const u8 *s, i64 n, i64 i, i64 *cp) {
	u8 c = s[i];
	if (c < 0x80) { *cp = c; return 1; }
	int len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
	if (i + len > n || len == 1) { *cp = 0xfffd; return 1; }
	i64 v = c & (0x7f >> len);
	for (int k = 1; k < len; k++) v = (v << 6) | (s[i + k] & 0x3f);
	*cp = v; return len;
}

/* ======================================================================
 * The OS, for std/os
 * ====================================================================== */
#ifdef __wasm__
i64 rt_argc(void) { return host_argc(); }
const u8 *rt_argv(i64 i) {
	i64 n = host_arg_len(i);
	u8 *p = rt_alloc(n + 1, 1);
	host_arg_copy(i, p);
	return p;
}
i64 rt_strlen(const u8 *p) { return (i64)strlen((const char *)p); }
/* the size of a file, or -1; then its bytes into a buffer of that size (the caller allocates) */
i64 rt_file_size(const u8 *path, i64 plen) { return host_file_size(path, plen); }
i64 rt_file_read(const u8 *path, i64 plen, u8 *buf, i64 n) { return host_file_read(path, plen, buf) == n ? n : -1; }
i64 rt_write_file(const u8 *path, i64 plen, const u8 *data, i64 n) { return host_file_write(path, plen, data, n); }
i64 rt_remove_file(const u8 *path, i64 plen) { return host_file_remove(path, plen); }
double rt_now(void) { return host_now(); }
void rt_exit(i64 code) { out_final(); plat_exit((int)code); }
void rt_sleep(double s) { (void)s; }
i64 rt_read_stdin(u8 **out) {
	i64 n = host_stdin_size();
	u8 *p = rt_alloc(n, 16);
	host_stdin_read(p);
	*out = p;
	return n;
}
#else
static int g_argc; static char **g_argv;
i64 rt_argc(void) { return g_argc; }
const u8 *rt_argv(i64 i) { return (const u8 *)g_argv[i]; }
i64 rt_strlen(const u8 *p) { return (i64)strlen((const char *)p); }
/* the size of a file, or -1; then its bytes into a buffer of that size (the caller allocates) */
i64 rt_file_size(const u8 *path, i64 plen) {
	char p[4096]; if (plen >= (i64)sizeof p) return -1;
	memcpy(p, path, (size_t)plen); p[plen] = 0;
	FILE *f = fopen(p, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END); long n = ftell(f);
	fclose(f);
	return n;
}
i64 rt_file_read(const u8 *path, i64 plen, u8 *buf, i64 n) {
	char p[4096]; if (plen >= (i64)sizeof p) return -1;
	memcpy(p, path, (size_t)plen); p[plen] = 0;
	FILE *f = fopen(p, "rb");
	if (!f) return -1;
	size_t got = fread(buf, 1, (size_t)n, f);
	fclose(f);
	return got == (size_t)n ? n : -1;
}
i64 rt_write_file(const u8 *path, i64 plen, const u8 *data, i64 n) {
	char p[4096]; if (plen >= (i64)sizeof p) return 0;
	memcpy(p, path, (size_t)plen); p[plen] = 0;
	FILE *f = fopen(p, "wb");
	if (!f) return 0;
	size_t w = fwrite(data, 1, (size_t)n, f);
	fclose(f);
	return w == (size_t)n;
}
i64 rt_remove_file(const u8 *path, i64 plen) {
	char p[4096]; if (plen >= (i64)sizeof p) return 0;
	memcpy(p, path, (size_t)plen); p[plen] = 0;
	return remove(p) == 0;
}
double rt_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
void rt_exit(i64 code) { out_final(); plat_exit((int)code); }
void rt_sleep(double s) { struct timespec ts; ts.tv_sec = (time_t)s; ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9); nanosleep(&ts, NULL); }
i64 rt_read_stdin(u8 **out) {
	size_t cap = 1 << 16, n = 0;
	u8 *buf = malloc(cap);
	size_t r;
	while ((r = fread(buf + n, 1, cap - n, stdin)) > 0) { n += r; if (n == cap) { cap *= 2; buf = realloc(buf, cap); } }
	u8 *p = rt_alloc((i64)n, 16); memcpy(p, buf, n); free(buf);
	*out = p; return (i64)n;
}
#endif

void rt_str_trim(u8 *s) {
	const u8 *p = str_ptr8(s); i64 n = str_len8(s);
	while (n > 0 && (p[0] == ' ' || p[0] == '\t' || p[0] == '\n' || p[0] == '\r')) { p++; n--; }
	while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\n' || p[n - 1] == '\r')) n--;
	u64 pv = (u64)(uintptr_t)p;
	memcpy(s, &pv, 8); memcpy(s + 8, &n, 8);
}
i64 rt_str_cmp(const u8 *a, const u8 *b) {
	const u8 *pa = str_ptr8(a), *pb = str_ptr8(b); i64 na = str_len8(a), nb = str_len8(b);
	i64 n = na < nb ? na : nb;
	int c = memcmp(pa, pb, (size_t)n);
	if (c) return c;
	return na < nb ? -1 : na > nb ? 1 : 0;
}

/* ======================================================================
 * std/web: the frame loop and the input events
 * ====================================================================== */
typedef u8 (*WebFrame)(double dt);
/* one frame in an arena of its own, so what it allocates is gone before the next one */
static u8 web_call(WebFrame f, double dt) {
	rt_arena_push();
	u8 go = f(dt);
	rt_arena_pop();
	oflush();
	return go;
}
static void web_loop(WebFrame f) {
	double t = rt_now(), dt = 0;
	while (web_call(f, dt)) { double n = rt_now(); dt = n - t; t = n; }
}
/* one event as std/web reads it: kind, three integers, two floats */
typedef struct { int32_t kind, a, b, c; double x, y; } WebEvent;
#ifdef __wasm__
HOST(host_web_detach) i64 host_web_detach(void);
/* The browser writes events at head, the program reads at tail; nothing calls into wasm per
 * event. The host finds the ring through pmr_web_ring and also keeps the canvas size here. */
#define WEB_RING 256
static struct { u32 head, tail, cap, width, height, pad[3]; WebEvent ev[WEB_RING]; } web_ring = {0, 0, WEB_RING, 0, 0, {0}, {{0}}};
__attribute__((export_name("pmr_web_ring"))) void *pmr_web_ring(void) { return &web_ring; }
i64 rt_web_poll(WebEvent *out) {
	if (web_ring.tail == web_ring.head) return 0;
	*out = web_ring.ev[web_ring.tail % WEB_RING];
	web_ring.tail++;
	return 1;
}
i64 rt_web_canvas_w(void) { return web_ring.width; }
i64 rt_web_canvas_h(void) { return web_ring.height; }
static WebFrame web_frame;
/* A browser must not block: its host throws out of host_web_detach, leaving main's frames and
 * the arena depth as they are, and calls pmr_web_frame on every animation frame. Under node it
 * returns 0 and the loop runs here. */
void rt_web_run(void *f) {
	web_frame = (WebFrame)f;
	oflush();
	if (!host_web_detach()) web_loop(web_frame);
}
__attribute__((export_name("pmr_web_frame"))) int32_t pmr_web_frame(double dt) { return web_frame ? web_call(web_frame, dt) : 0; }
#else
i64 rt_web_poll(WebEvent *out) { (void)out; return 0; }
i64 rt_web_canvas_w(void) { return 0; }
i64 rt_web_canvas_h(void) { return 0; }
void rt_web_run(void *f) { web_loop((WebFrame)f); }
#endif

/* ======================================================================
 * Threads and channels, for std/thread
 * ====================================================================== */
/* A Thread(R) is the address of this record, in the spawner's arena. The argument follows at
 * byte 64 and the result at roff: the generated thunk reads the one and writes the other. A thread
 * allocates in a slot of its own, which lives until join moves the result out of it. Under wasm a
 * thread runs to its end inside spawn, in an arena block, and join only hands over the result. */
typedef struct RtThread {
	void (*thunk)(struct RtThread *);
	const u8 *tab;      /* the result's relocation table, or 0 when it holds no memory */
	i64 roff;
	i64 slot;
#ifndef __wasm__
	pthread_t th;
#endif
} RtThread;
typedef char rt_thread_fits[sizeof(RtThread) <= 64 ? 1 : -1];

/* the result moves out of the thread's memory [lo, hi) into the caller's current arena */
static void thr_relocate(RtThread *t, uintptr_t lo, uintptr_t hi, const char *file, i64 line) {
	if (!t->tab) return;
	DcCtx c; memset(&c, 0, sizeof c);
	c.lo = lo; c.hi = hi; c.place = (uintptr_t)t;
	c.what = "the thread's result points into the thread's own arena, which ends at join";
	c.file = file; c.line = line;
	dcx = &c;
	dc_fix((u8 *)t + t->roff, t->tab, 0);
	dcx = 0;
}
static void msg_panic(const char *a, i64 x, const char *b, i64 y, const char *c, const char *file, i64 line) {
	char m[256]; int n = 0;
	size_t k = strlen(a); memcpy(m, a, k); n += (int)k;
	n += fmt_i64(x, m + n);
	k = strlen(b); memcpy(m + n, b, k); n += (int)k;
	if (c) { n += fmt_i64(y, m + n); k = strlen(c); memcpy(m + n, c, k); n += (int)k; }
	rt_panic(m, n, file, line);
}

#ifdef __wasm__
void rt_spawn(u8 *rec, void *thunk, i64 roff, const u8 *tab, const char *file, i64 line) {
	RtThread *t = (RtThread *)rec;
	t->thunk = (void (*)(RtThread *))thunk; t->tab = tab; t->roff = roff;
	Arenas *a = A;
	int base = a->depth;
	rt_arena_push();
	t->thunk(t);
	a->depth = base;   /* the result goes to the spawner's arena, then the thread's goes */
	thr_relocate(t, (uintptr_t)region_of(a, base + 1), UINTPTR_MAX, file, line);
	a->depth = base + 1;
	rt_arena_pop();
}
u8 *rt_join(u8 *rec, const char *file, i64 line) { (void)file; (void)line; return rec + ((RtThread *)rec)->roff; }
i64 rt_cpu_count(void) { return 1; }
i64 rt_atomic_add(i64 *p, i64 n) { i64 o = *p; *p = o + n; return o; }
i64 rt_atomic_load(const i64 *p) { return *p; }
void rt_atomic_store(i64 *p, i64 v) { *p = v; }
#else
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;
static u8 slot_busy[MAX_SLOTS];
static void *thr_main(void *p) {
	RtThread *t = p;
	A = &arenas[t->slot];
#ifdef PMR_HAS_TRACE
	uw_main_fp = (uintptr_t)__builtin_frame_address(0);   /* a panic's chain ends at the thunk */
#endif
#ifdef UW_HAVE_SEGV
	/* the overflow handler runs on a stack of its own, one per thread */
	stack_t st; memset(&st, 0, sizeof st);
	void *alt = ss_tab ? mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
	if (alt != MAP_FAILED) { st.ss_sp = alt; st.ss_size = 65536; sigaltstack(&st, NULL); }
#endif
	t->thunk(t);
	tflush();
#ifdef UW_HAVE_SEGV
	if (alt != MAP_FAILED) { st.ss_flags = SS_DISABLE; sigaltstack(&st, NULL); munmap(alt, 65536); }
#endif
	return NULL;
}
void rt_spawn(u8 *rec, void *thunk, i64 roff, const u8 *tab, const char *file, i64 line) {
	RtThread *t = (RtThread *)rec;
	t->thunk = (void (*)(RtThread *))thunk; t->tab = tab; t->roff = roff;
	int s = -1;
	pthread_mutex_lock(&slot_lock);
	for (int i = 1; i < nslots; i++) if (!slot_busy[i]) { slot_busy[i] = 1; s = i; break; }
	pthread_mutex_unlock(&slot_lock);
	if (s < 0) msg_panic("too many threads: ", nslots - 1, " are running, join one first", 0, 0, file, line);
	t->slot = s;
	__atomic_add_fetch(&threads_live, 1, __ATOMIC_ACQ_REL);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, (size_t)64 << 20);
	int err = pthread_create(&t->th, &at, thr_main, t);
	pthread_attr_destroy(&at);
	if (err) rt_panic("cannot start a thread", 21, file, line);
}
/* waits for the thread, moves its result into the caller's arena, and frees its slot */
u8 *rt_join(u8 *rec, const char *file, i64 line) {
	RtThread *t = (RtThread *)rec;
	pthread_join(t->th, NULL);
	int s = (int)t->slot;
	Arenas *w = &arenas[s];
	thr_relocate(t, (uintptr_t)slot_region(s, 0), (uintptr_t)slot_region(s + 1, 0), file, line);
	for (int d = 0; d < MAX_DEPTH; d++) {
		u8 *base = slot_region(s, d);
		if (w->bump[d] > base) arena_free(w, d, base, (size_t)(w->bump[d] - base));
		w->bump[d] = base;
	}
	w->depth = 0;
	pthread_mutex_lock(&slot_lock); slot_busy[s] = 0; pthread_mutex_unlock(&slot_lock);
	__atomic_sub_fetch(&threads_live, 1, __ATOMIC_ACQ_REL);
	return rec + t->roff;
}
i64 rt_cpu_count(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (i64)n : 1; }
i64 rt_atomic_add(i64 *p, i64 n) { return __atomic_fetch_add(p, n, __ATOMIC_SEQ_CST); }
i64 rt_atomic_load(const i64 *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
void rt_atomic_store(i64 *p, i64 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
#endif

/* A Channel(T) is the address of this record, in the arena it was made in. Messages are copied
 * into slots; what they hold memory for is relocated into the byte ring, one span per message in
 * send order, and out of it into the receiver's arena. */
typedef struct {
#ifndef __wasm__
	pthread_mutex_t mu;
	pthread_cond_t can_recv, can_send;
#endif
	u8 *slots;          /* cap messages of esize bytes, the oldest at head */
	i64 cap, esize, head, count;
	u8 *ring;           /* bytes long; the live spans run from btail to bhead */
	i64 bytes, bhead, btail, bused;
	i64 *span;          /* per slot: the bytes its message took, a skipped end of the ring included */
	i64 *bend;          /* per slot: where the tail moves when it is received */
	const u8 *tab;      /* the message type's relocation table, or 0 */
	i64 closed;
} RtChan;
#ifdef __wasm__
#define ch_lock(c) ((void)0)
#define ch_unlock(c) ((void)0)
#define ch_wake(c, cv) ((void)0)
#else
#define ch_lock(c) pthread_mutex_lock(&(c)->mu)
#define ch_unlock(c) pthread_mutex_unlock(&(c)->mu)
#define ch_wake(c, cv) pthread_cond_broadcast(&(c)->cv)
#endif

void *rt_chan_make(i64 cap, i64 esize, i64 bytes, const u8 *tab, const char *file, i64 line) {
	if (cap < 1) rt_panic("a channel needs room for at least one message", 45, file, line);
	if (bytes < 0) rt_panic("negative channel size", 21, file, line);
	RtChan *c = rt_alloc((i64)sizeof(RtChan), 16);
	c->slots = rt_alloc(cap * (esize ? esize : 1), 16);
	c->span = rt_alloc(cap * 8, 8);
	c->bend = rt_alloc(cap * 8, 8);
	c->ring = bytes ? rt_alloc(bytes, 16) : 0;
	c->cap = cap; c->esize = esize; c->bytes = bytes; c->tab = tab;
#ifndef __wasm__
	pthread_mutex_init(&c->mu, NULL);
	pthread_cond_init(&c->can_recv, NULL);
	pthread_cond_init(&c->can_send, NULL);
#endif
	return c;
}
/* n bytes of the ring as one 16-aligned span; its offset, or -1 when there is no room now */
static i64 ring_take(RtChan *c, i64 n, i64 *taken) {
	n = (n + 15) & ~(i64)15;
	if (c->bused == 0) c->bhead = c->btail = 0;
	if (n > c->bytes - c->bused) return -1;
	i64 at;
	if (n == 0) { *taken = 0; return c->bhead; }
	if (c->bhead >= c->btail && c->bhead + n <= c->bytes) { at = c->bhead; *taken = n; }
	else if (c->bhead >= c->btail && n <= c->btail) { at = 0; *taken = c->bytes - c->bhead + n; }   /* skip the end */
	else if (c->bhead < c->btail && c->bhead + n <= c->btail) { at = c->bhead; *taken = n; }
	else return -1;
	c->bhead = at + n;
	c->bused += *taken;
	return at;
}
void rt_chan_send(RtChan *c, const u8 *v, const char *file, i64 line) {
	DcCtx dc; memset(&dc, 0, sizeof dc);
	i64 need = 0;
	if (c->tab) {
		/* the sender's memory may end before the message is received: it is copied */
#ifdef __wasm__
		dc.lo = (uintptr_t)image; dc.hi = UINTPTR_MAX;
#else
		dc.lo = (uintptr_t)slot_region(A->slot, 0); dc.hi = (uintptr_t)slot_region(A->slot + 1, 0);
#endif
		dc.place = (uintptr_t)c; dc.file = file; dc.line = line;
		dc.what = "the message points into the sender's arena, which can end before it is received";
		dc.sizing = 1;
		dcx = &dc; dc_fix((u8 *)v, c->tab, 0); dcx = 0;
		need = dc.used;
		if (need > c->bytes) msg_panic("the message needs ", need, " bytes, the channel has room for ", c->bytes, ": make it with more bytes", file, line);
	}
	ch_lock(c);
	i64 at = 0, taken = 0;
	for (;;) {
		if (c->closed) { ch_unlock(c); rt_panic("send on a closed channel", 24, file, line); }
		if (c->count < c->cap && (at = ring_take(c, need, &taken)) >= 0) break;
#ifdef __wasm__
		rt_panic("deadlock: the channel is full and no other thread can run", 57, file, line);
#else
		pthread_cond_wait(&c->can_send, &c->mu);
#endif
	}
	i64 i = (c->head + c->count) % c->cap;
	u8 *dst = c->slots + i * c->esize;
	if (c->esize) memcpy(dst, v, (size_t)c->esize);
	if (c->tab) {
		dc.sizing = 0; dc.used = 0; dc.ring = c->ring + at;
		dcx = &dc; dc_fix(dst, c->tab, 0); dcx = 0;
	}
	c->span[i] = taken; c->bend[i] = c->bhead;
	c->count++;
	ch_wake(c, can_recv);
	ch_unlock(c);
}
/* the oldest message into dst, in the caller's arena: 1, or 0 when the channel is closed and
   empty (or just empty, when wait is 0) */
i64 rt_chan_recv(RtChan *c, u8 *dst, i64 wait, const char *file, i64 line) {
	(void)file; (void)line;
	ch_lock(c);
	while (c->count == 0) {
		if (c->closed || !wait) { ch_unlock(c); return 0; }
#ifdef __wasm__
		rt_panic("deadlock: the channel is empty and no other thread can run", 58, file, line);
#else
		pthread_cond_wait(&c->can_recv, &c->mu);
#endif
	}
	i64 i = c->head;
	if (c->esize) memcpy(dst, c->slots + i * c->esize, (size_t)c->esize);
	if (c->tab) {
		DcCtx dc; memset(&dc, 0, sizeof dc);
		dc.lo = (uintptr_t)c->ring; dc.hi = (uintptr_t)c->ring + (uintptr_t)c->bytes;
		dcx = &dc; dc_fix(dst, c->tab, 0); dcx = 0;
	}
	c->bused -= c->span[i];
	c->btail = c->bend[i];
	c->head = (c->head + 1) % c->cap;
	c->count--;
	ch_wake(c, can_send);
	ch_unlock(c);
	return 1;
}
void rt_chan_close(RtChan *c, const char *file, i64 line) {
	ch_lock(c);
	if (c->closed) { ch_unlock(c); rt_panic("close of a closed channel", 25, file, line); }
	c->closed = 1;
	ch_wake(c, can_recv);
	ch_wake(c, can_send);
	ch_unlock(c);
}
i64 rt_chan_len(RtChan *c) { ch_lock(c); i64 n = c->count; ch_unlock(c); return n; }

/* ======================================================================
 * Entry
 * ====================================================================== */
extern void pmr_entry(void);
static void rt_init(void) {
	plat_init_image();
	for (int s = 0; s < MAX_SLOTS; s++) {
		arenas[s].slot = s;
		for (int i = 0; i < MAX_DEPTH; i++) arenas[s].bump[i] = s < SLOTS_USABLE ? slot_region(s, i) : 0;
	}
}
#ifdef __wasm__
__attribute__((export_name("pmr_start"))) void pmr_start(void) {
	rt_init();
	pmr_entry();
	oflush();
}
#else
int main(int argc, char **argv) {
	g_argc = argc; g_argv = argv;
#if defined(PMR_HAS_TRACE) && !defined(__wasm__)
	uw_main_fp = (uintptr_t)__builtin_frame_address(0);   /* the frame chain ends here */
#endif
	rt_init();
	pmr_entry();
	oflush();
	fflush(stdout);
	return 0;
}
#endif
