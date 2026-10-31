/* The runtime linked into every pomarlang program: the memory image and its arenas,
 * maps, printing and formatting, panics, and the few OS calls the std library wraps.
 * It builds for Linux and macOS with libc, and freestanding for wasm32, where a small
 * host (rt/wasm/host.mjs) provides output, files, time and math. */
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
static int addr_depth(uintptr_t a) {
	uintptr_t off = a - (uintptr_t)image;
	if (off < ((uintptr_t)1 << 30)) return 0;
	uintptr_t d = (off - ((uintptr_t)1 << 30)) / ((uintptr_t)192 << 20);
	return d < MAX_DEPTH - 1 ? (int)d + 1 : -1;
}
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

#define MAX_DEPTH 32
#define REGION_SHIFT 34              /* 16 GB of address space per depth */
static u8 *image;
static int region_shift = REGION_SHIFT;
static size_t region_size(int d) { (void)d; return (size_t)1 << region_shift; }
static u8 *region_base(int d) { return image + ((size_t)d << region_shift); }
static void plat_init_image(void) {
	image = mmap(NULL, (size_t)MAX_DEPTH << REGION_SHIFT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (image == MAP_FAILED) {
		region_shift = 30;
		image = mmap(NULL, (size_t)MAX_DEPTH << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (image == MAP_FAILED) { fprintf(stderr, "cannot reserve memory\n"); exit(1); }
	}
}
static void plat_commit(u8 *end) { (void)end; }
/* keep the memory zero for the next block, and give big blocks back to the OS */
static void plat_release(u8 *base, size_t used) {
	if (used > ((size_t)64 << 20)) madvise(base, used, MADV_DONTNEED);
	else memset(base, 0, used);
}
/* the depth of an image address (-1: outside the image): one subtraction and a shift */
static int addr_depth(uintptr_t a) {
	uintptr_t off = a - (uintptr_t)image;
	if (off >= (uintptr_t)MAX_DEPTH << region_shift) return -1;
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
 * Arenas: one region of the image per depth, a bump pointer in each
 * ====================================================================== */
static u8 *bump[MAX_DEPTH];
static int depth;

/* Debug builds poison freed arena memory with 0xDD. Allocation promises zeroed memory
 * (Array(T, len = n), Map, Pool), so poisoned memory is zeroed again when it is handed out:
 * dirty[d] is the top of what resets of depth d have poisoned. Release builds zero on reset. */
#ifdef PMR_RELEASE
static void arena_free(int d, u8 *base, size_t used) { (void)d; plat_release(base, used); }
static void zero_dirty(int d, u8 *p, i64 size) { (void)d; (void)p; (void)size; }
#else
static int poison;
static u8 *dirty[MAX_DEPTH];
void rt_debug_on(void) { poison = 1; }
static void arena_free(int d, u8 *base, size_t used) {
	if (!poison) { plat_release(base, used); return; }
	memset(base, 0xDD, used);
	if (base + used > dirty[d]) dirty[d] = base + used;
}
static void zero_dirty(int d, u8 *p, i64 size) {
	if (!poison || p >= dirty[d]) return;
	size_t n = (size_t)(dirty[d] - p);
	memset(p, 0, n < (size_t)size ? n : (size_t)size);
}
#endif

void rt_panic(const char *msg, i64 len, const char *file, i64 line);

static void *bump_alloc(int d, i64 size, i64 align) {
	u8 *p = (u8 *)(((uintptr_t)bump[d] + (uintptr_t)align - 1) & ~((uintptr_t)align - 1));
	if ((size_t)(p + size - region_base(d)) > region_size(d)) rt_panic("arena region exhausted", 22, "", 0);
	bump[d] = p + size;
	plat_commit(bump[d]);
	zero_dirty(d, p, size);
	return p;  /* fresh memory is zero; reused memory is cleared on reset, or here when poisoned */
}
void *rt_alloc(i64 size, i64 align) {
	if (size < 0) rt_panic("negative allocation size", 24, "", 0);
	return bump_alloc(depth, size, align);
}
void *rt_alloc_outer(i64 size, i64 align) { return bump_alloc(depth > 0 ? depth - 1 : 0, size, align); }
void rt_arena_push(void) {
	if (depth + 1 >= MAX_DEPTH) rt_panic("arena blocks nested too deep", 28, "", 0);
	depth++;
	bump[depth] = region_base(depth);
}
void rt_arena_pop(void) {
	u8 *base = region_base(depth);
	arena_free(depth, base, (size_t)(bump[depth] - base));
	bump[depth] = base;
	depth--;
}
int rt_arena_depth(void) { return depth; }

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
static int sink_kind;          /* 0 stdout, 1 stderr, 2 string */
static RtString *sink_str;

static void sink_write(const void *p, size_t n) {
	if (sink_kind == 0) owrite(p, n);
	else if (sink_kind == 1) { oflush(); plat_write(2, p, n); }
	else {
		/* the string sits at the top of the arena and grows in place */
		plat_commit(SPTR(sink_str) + sink_str->len + n);
		memcpy(SPTR(sink_str) + sink_str->len, p, n);
		sink_str->len += (i64)n;
		bump[depth] = SPTR(sink_str) + sink_str->len;
	}
}
void rt_sink_stdout(void) { sink_kind = 0; }
void rt_sink_stderr(void) { sink_kind = 1; }
void rt_sink_string(RtString *s) { sink_kind = 2; sink_str = s; s->ptr = (u64)(uintptr_t)bump[depth]; s->len = 0; s->cap = 0; }
void rt_sink_end(void) {
	if (sink_kind == 2) sink_str->cap = sink_str->len;
	sink_kind = 0;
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

/* ---- the shadow call stack ----
 * A program built with stack traces (debug by default, --stack-trace in release) pushes
 * a frame {function id, line} on a fixed array at every function entry and pops it at every
 * return; the caller stores its current line into its own frame before each call. A panic
 * prints the frames, so the chain costs a few instructions per call and no allocation.
 * The generated code reads and writes rt_ss_top directly (an 8-byte slot holding an
 * address, like every pointer in memory), and rt_trace_init hands over the name table.
 * The runtime is single-threaded; threads would need rt_ss_top and the array in thread-local storage. */
#if !defined(PMR_RELEASE) || defined(PMR_TRACE)
#define PMR_HAS_TRACE 1
#endif
#ifdef PMR_HAS_TRACE
#ifdef __wasm__
#define SS_MAX 65536                  /* slots; slot 0 is a sentinel. V8's stack is about 8 MB: a deeper chain overflows it first */
#else
#define SS_MAX 262144                 /* slots; slot 0 is a sentinel, so 262143 frames */
#endif
#define SS_HEAD 20                    /* a deeper chain shows this many innermost frames ... */
#define SS_TAIL 10                    /* ... and this many outermost */
typedef struct { u32 fn, line; } SsFrame;
/* aligned to its own size: the generated code finds the end by testing the address's low bits */
static SsFrame ss_frames[SS_MAX] __attribute__((aligned(SS_MAX * sizeof(SsFrame))));
u64 rt_ss_top;
/* table: u32 offsets {file, name} per function, then their NUL-terminated strings */
static const u8 *ss_tab;
static i64 ss_nfn;
static const char *ss_file(u32 fn) { return fn < (u64)ss_nfn ? (const char *)ss_tab + ((const u32 *)ss_tab)[2 * fn] : ""; }
static const char *ss_name(u32 fn) { return fn < (u64)ss_nfn ? (const char *)ss_tab + ((const u32 *)ss_tab)[2 * fn + 1] : "?"; }
#ifndef __wasm__
static void ss_grow_stack(void);
#endif
void rt_trace_init(const u8 *table, i64 nfn) {
	ss_tab = table; ss_nfn = nfn;
	rt_ss_top = (u64)(uintptr_t)&ss_frames[0];
#ifndef __wasm__
	ss_grow_stack();
#endif
}
#ifndef __wasm__
/* 262143 frames of machine stack: the 8 MB default is short of that for frames over 32 bytes,
 * and the main thread's stack grows up to the limit when touched, so raise the soft limit */
static void ss_grow_stack(void) {
	struct rlimit rl;
	rlim_t want = (rlim_t)256 << 20;
	if (getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= want) return;
	rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= want ? want : rl.rlim_max;
	setrlimit(RLIMIT_STACK, &rl);
}
#endif
static void ss_put_int(i64 v) { char b[32]; err_write(b, (size_t)fmt_i64(v, b)); }
static void ss_line(const char *file, i64 line, const char *name, const char *pre) {
	err_str("  at "); err_str(file);
	if (line > 0) { err_write(":", 1); ss_put_int(line); }
	if (pre) err_str(pre);
	if (name) { err_str(" in "); err_str(name); }
	err_write("\n", 1);
}
/* the chain below the panic's first line, innermost first. (file, line) is where the panic
 * is: the innermost frame's own line is not recorded, only the lines of its calls. */
static void ss_print(const char *file, i64 line) {
	if (!ss_tab) return;
	i64 n = (i64)(((SsFrame *)(uintptr_t)rt_ss_top) - ss_frames);
	if (n <= 0 || n >= SS_MAX) return;
	for (i64 k = n; k >= 1; k--) {
		if (n > SS_HEAD + SS_TAIL && k == n - SS_HEAD) {
			err_str("  ... "); ss_put_int(n - SS_HEAD - SS_TAIL); err_str(" more\n");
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
#else
static void ss_print(const char *file, i64 line) { (void)file; (void)line; }
#endif

void rt_panic(const char *msg, i64 len, const char *file, i64 line) {
	oflush();
	if (file && *file) {
		char b[32];
		err_str(file); err_write(":", 1); err_write(b, (size_t)fmt_i64(line, b)); err_str(": ");
	}
	err_str("panic: "); err_write(msg, (size_t)len); err_write("\n", 1);
	ss_print(file, line);
	plat_exit(101);
}
#ifdef PMR_HAS_TRACE
/* a function is about to push past the last slot: its caller is the innermost frame */
void rt_ss_overflow(i64 fn) {
	char b[260]; size_t k = strlen(ss_name((u32)fn)); if (k > 200) k = 200;
	memcpy(b, "stack overflow in ", 18); memcpy(b + 18, ss_name((u32)fn), k);
	SsFrame *top = (SsFrame *)(uintptr_t)rt_ss_top;
	rt_panic(b, (i64)(18 + k), ss_file(top->fn), top->line);
}
#endif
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
/* v: the memory a value points at; dest: an address inside the place it is stored into */
void rt_depth_check(const void *v, const void *dest, const char *file, i64 line) {
	int dv = addr_depth((uintptr_t)v);
	if (dv <= 0) return;
	int dd = addr_depth((uintptr_t)dest);
	if (dd >= 0 && dv > dd) depth_panic(dv, dd, 0, file, line);
}
/* statics count as depth 0 */
void rt_depth_check_static(const void *v, const char *file, i64 line) {
	int dv = addr_depth((uintptr_t)v);
	if (dv > 0) depth_panic(dv, 0, 1, file, line);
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

/* ---- copy(x): deep copy of what a value holds memory for ----
   The compiler passes a table describing the type as u32 words, one node per type,
   nodes refer to each other by word index (so recursive types are fine):
     1 Str   2 String   3 Array es elem align   4 Map kstr vsize val
     5 struct n (offset node)*n   6 union poff n (tag node)*n   7 Maybe poff node
     8 [N]T n es elem
   elem/val/node are DC_NONE when that part holds no memory. rt_deep_copy fixes up the
   bitwise copy at p in place, allocating in the enclosing arena. */
#define DC_NONE 0xFFFFFFFFu
static u32 dc_rd(const u8 *tab, u32 w) { u32 v; memcpy(&v, tab + (size_t)w * 4, 4); return v; }
static u8 *dc_dup(u64 src, i64 keep, i64 size, i64 align) {
	u8 *d = rt_alloc_outer(size, align);
	if (keep > 0) memcpy(d, (const u8 *)(uintptr_t)src, (size_t)keep);
	return d;
}
static void dc_fix(u8 *p, const u8 *tab, u32 nd);
static void dc_str(u8 *p) {   /* a Str or the Str key of a map */
	u64 ptr; i64 len; memcpy(&ptr, p, 8); memcpy(&len, p + 8, 8);
	u64 d = (u64)(uintptr_t)dc_dup(ptr, len, len, 1);
	memcpy(p, &d, 8);
}
static void dc_fix(u8 *p, const u8 *tab, u32 nd) {
	switch (dc_rd(tab, nd)) {
	case 1: dc_str(p); break;
	case 2: case 3: {
		u64 ptr; i64 len, cap; memcpy(&ptr, p, 8); memcpy(&len, p + 8, 8); memcpy(&cap, p + 16, 8);
		int arr = dc_rd(tab, nd) == 3;
		i64 es = arr ? (i64)dc_rd(tab, nd + 1) : 1, al = arr ? (i64)dc_rd(tab, nd + 3) : 1;
		u8 *d = dc_dup(ptr, len * es, cap * es, al);
		u64 dp = (u64)(uintptr_t)d; memcpy(p, &dp, 8);
		if (arr && dc_rd(tab, nd + 2) != DC_NONE) for (i64 i = 0; i < len; i++) dc_fix(d + i * es, tab, dc_rd(tab, nd + 2));
		break;
	}
	case 4: {
		u64 mp; memcpy(&mp, p, 8);
		if (!mp) break;
		RtMap *o = (RtMap *)(uintptr_t)mp;
		RtMap *m = (RtMap *)dc_dup(mp, (i64)sizeof(RtMap), (i64)sizeof(RtMap), 8);
		i64 vs = o->vsize ? o->vsize : 1;
		m->keys = (u64)(uintptr_t)dc_dup(o->keys, o->slots * o->ksize, o->slots * o->ksize, 8);
		m->vals = (u64)(uintptr_t)dc_dup(o->vals, o->slots * vs, o->slots * vs, 8);
		m->used = (u64)(uintptr_t)dc_dup(o->used, o->slots, o->slots, 1);
		u32 vn = dc_rd(tab, nd + 3);
		for (i64 i = 0; i < m->slots; i++) {
			if (MUSED(m)[i] != 1) continue;
			if (m->kstr) dc_str(MKEYS(m) + i * m->ksize);
			if (vn != DC_NONE) dc_fix(MVALS(m) + i * vs, tab, vn);
		}
		u64 np = (u64)(uintptr_t)m; memcpy(p, &np, 8);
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
void rt_memcpy(u8 *d, const u8 *s, i64 n) { memcpy(d, s, (size_t)n); }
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
void rt_exit(i64 code) { oflush(); plat_exit((int)code); }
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
void rt_exit(i64 code) { oflush(); plat_exit((int)code); }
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
 * Entry
 * ====================================================================== */
extern void pmr_entry(void);
static void rt_init(void) {
	plat_init_image();
	for (int i = 0; i < MAX_DEPTH; i++) bump[i] = region_base(i);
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
	rt_init();
	pmr_entry();
	oflush();
	fflush(stdout);
	return 0;
}
#endif
