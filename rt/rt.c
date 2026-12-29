/* The runtime linked into every pomarlang program: the memory image and its arenas,
 * maps, printing and formatting, panics, threads, and the clock, exit and arguments. The rest of
 * std/os is pomarlang, in std/os_unix.pmr, os_wasm.pmr and os_windows.pmr.
 * It builds for Linux and macOS with libc, for Windows with MinGW (zig cc), and freestanding
 * for wasm32, where a small host (rt/wasm/host.mjs) provides output, files, time and math.
 *
 * One translation unit. The parts, in file order, each a boxed heading below. The six .h files
 * beside this one are not interfaces: each is a part of this file, included at its place.
 *
 *   Platform layer          the C compiler, the OS: pages, output, the clock, mutexes
 *                           pow10.h: text to floats
 *   Output and formatting   buffered stdout and stderr, integers to text
 *   Floats to text          g10.h: the table Schubfach reads
 *   Memory, and the Writer  memory.h: reserved ranges, the Allocator calls, the exit report
 *   Panics                  the call chain (a shadow stack on wasm, the frame walk and DWARF
 *                           natively), runaway recursion, rt_panic
 *   Containers              memory_debug.h: pointer-store records; maps, clone;
 *                           memory_containers.h: the Allocator calls of containers; strings
 *   The OS, for std/os
 *   std/web                 the frame loop and the input events
 *   std/web, the page       the cursor, the title, the clipboard, the theme
 *   std/fetch               natively, the copy a request waits in
 *   Threads and channels
 *   Entry                   memtrace.h: the --memtrace recorder; tests, main */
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
/* ---- the C compiler: gcc or clang, or MSVC, whose spellings differ ---- */
#ifdef _MSC_VER
#include <intrin.h>
#if defined(_M_X64) && !defined(__x86_64__)
#define __x86_64__ 1   /* the arch checks below read gcc's name */
#endif
#define NOINLINE __declspec(noinline)
#define MAYBE_UNUSED
#define __builtin_frame_address(level) ((void *)_AddressOfReturnAddress())   /* where this frame starts, near enough: a bound for the walk */
#pragma comment(lib, "shell32.lib")   /* CommandLineToArgvW */
static u64 mul128(u64 a, u64 b, u64 *hi) { return _umul128(a, b, hi); }
static int clz64(u64 x) { unsigned long i; _BitScanReverse64(&i, x); return 63 - (int)i; }
static int atomic_load_int(int *p) { return _InterlockedOr((volatile long *)p, 0); }
static int atomic_xchg_int(int *p, int v) { return _InterlockedExchange((volatile long *)p, v); }
static void atomic_add_int(int *p, int d) { _InterlockedExchangeAdd((volatile long *)p, d); }
static i64 atomic_fetch_add64(i64 *p, i64 n) { return _InterlockedExchangeAdd64((volatile long long *)p, n); }
static i64 atomic_load64(const i64 *p) { return _InterlockedOr64((volatile long long *)p, 0); }
static void atomic_store64(i64 *p, i64 v) { _InterlockedExchange64((volatile long long *)p, v); }
static i64 atomic_swap64(i64 *p, i64 v) { return _InterlockedExchange64((volatile long long *)p, v); }
static i64 atomic_cas64(i64 *p, i64 expected, i64 v) { return _InterlockedCompareExchange64((volatile long long *)p, v, expected) == expected; }
#else
#define NOINLINE __attribute__((noinline))
#define MAYBE_UNUSED __attribute__((unused))
/* a * b in 128 bits: the low half, and the high half in *hi */
static u64 mul128(u64 a, u64 b, u64 *hi) { unsigned __int128 x = (unsigned __int128)a * b; *hi = (u64)(x >> 64); return (u64)x; }
static int clz64(u64 x) { return __builtin_clzll(x); }
static int atomic_load_int(int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static int atomic_xchg_int(int *p, int v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static void atomic_add_int(int *p, int d) { __atomic_add_fetch(p, d, __ATOMIC_ACQ_REL); }
static i64 atomic_fetch_add64(i64 *p, i64 n) { return __atomic_fetch_add(p, n, __ATOMIC_SEQ_CST); }
static i64 atomic_load64(const i64 *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void atomic_store64(i64 *p, i64 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
static i64 atomic_swap64(i64 *p, i64 v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
/* stores v when *p is expected: 1 when it did */
static i64 atomic_cas64(i64 *p, i64 expected, i64 v) { return __atomic_compare_exchange_n(p, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
#endif
/* the longest float text: a sign, 309 digits, the point, 300 digits after it, and printf's NUL */
#define RT_F64_BYTES 640
#ifdef __wasm__
#define HOST(name) __attribute__((import_module("env"), import_name(#name)))
HOST(host_write) void host_write(i64 fd, const u8 *p, i64 n);
HOST(host_exit) void host_exit(i64 code);
HOST(host_fmt_f64) i64 host_fmt_f64(double v, i64 prec, u8 *buf);
HOST(host_parse_f64) i64 host_parse_f64(const u8 *s, i64 n, double *out);
HOST(host_now) double host_now(void);
HOST(host_argc) i64 host_argc(void);
HOST(host_arg_len) i64 host_arg_len(i64 i);
HOST(host_arg_copy) void host_arg_copy(i64 i, u8 *dst);
/* arguments, files and stdin are host calls straight from std/os_wasm.pmr */

/* freestanding: the C the compiler and clang emit call these. With bulk memory (clang's default for
 * wasm32) the builtins are one memory.copy or memory.fill, which handles overlap, and not a call back
 * here; a copy byte by byte was most of a frame's time in a big view. */
#ifdef __wasm_bulk_memory__
void *memcpy(void *d, const void *s, size_t n) { __builtin_memmove(d, s, n); return d; }
void *memmove(void *d, const void *s, size_t n) { __builtin_memmove(d, s, n); return d; }
void *memset(void *d, int c, size_t n) { __builtin_memset(d, c, n); return d; }
#else
void *memcpy(void *d, const void *s, size_t n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, size_t n) {
	u8 *a = d; const u8 *b = s;
	if (a < b) while (n--) *a++ = *b++;
	else { a += n; b += n; while (n--) *--a = *--b; }
	return d;
}
void *memset(void *d, int c, size_t n) { u8 *a = d; while (n--) *a++ = (u8)c; return d; }
#endif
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

extern u8 __heap_base;
static u8 *image;
static void plat_init_image(void) { image = (u8 *)(((uintptr_t)&__heap_base + 4095) & ~(uintptr_t)4095); }
/* make sure memory exists from `from` up to end */
static void plat_commit(u8 *base, u8 **mark, u8 *end, size_t cap) {
	u64 have = (u64)__builtin_wasm_memory_size(0) * 65536ULL;
	u64 want = (u64)(uintptr_t)end;
	if (want > have) {
		u64 need = (want - have + 65535ULL) / 65536ULL;
		if (need > UINT32_MAX || __builtin_wasm_memory_grow(0, (size_t)need) == (size_t)-1) {
			host_write(2, (const u8 *)"out of memory\n", 14); host_exit(1);
		}
		have += need * 65536ULL;
	}
	/* the ranges lie one after another in linear memory: all of this one below its end is there */
	u64 base_u = (u64)(uintptr_t)base;
	*mark = have > base_u && have - base_u < (u64)cap ? (u8 *)(uintptr_t)have : base + cap;
}
#define MAX_SLOTS 1
static void plat_write(int fd, const void *p, size_t n) { host_write(fd, p, (i64)n); }
static void plat_exit(int code) { host_exit(code); __builtin_unreachable(); }
static double plat_now(void) { return host_now(); }
static i64 plat_now_ns(void) { return (i64)(host_now() * 1e9); }   /* the page's clock, rounded as the browser rounds it */
static int fmt_fixed(double v, i64 prec, char *b) { return (int)host_fmt_f64(v, prec, (u8 *)b); }   /* the page writes printf's digits */
i64 rt_parse_float(const u8 *s, i64 n, double *out) { return host_parse_f64(s, n, out); }
#else
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <locale.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <sys/wait.h>
#endif
#ifdef __linux__
#include <elf.h>
#include <sys/syscall.h>
#endif
/* pomar build --shared: a library, whose entry is pomar_main, called by the program that loads it;
   the stack trace reads the library's own file, which dladdr names */
#ifdef PMR_SHARED
#define PMR_MAIN pomar_main
#define PMR_MAIN_NAME "pomar_main"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#else
#define PMR_MAIN main
#define PMR_MAIN_NAME "main"
#endif
/* threads, a mutex and a condition variable: Win32's own on Windows, else pthreads */
#ifdef _WIN32
typedef SRWLOCK rt_mutex;
typedef CONDITION_VARIABLE rt_cond;
typedef HANDLE rt_thread;
#define RT_MUTEX_INIT SRWLOCK_INIT
static void mu_init(rt_mutex *m) { InitializeSRWLock(m); }
static void mu_lock(rt_mutex *m) { AcquireSRWLockExclusive(m); }
static void mu_unlock(rt_mutex *m) { ReleaseSRWLockExclusive(m); }
static void cv_init(rt_cond *c) { InitializeConditionVariable(c); }
static void cv_wait(rt_cond *c, rt_mutex *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static void cv_broadcast(rt_cond *c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>
typedef pthread_mutex_t rt_mutex;
typedef pthread_cond_t rt_cond;
typedef pthread_t rt_thread;
#define RT_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
static void mu_init(rt_mutex *m) { pthread_mutex_init(m, NULL); }
static void mu_lock(rt_mutex *m) { pthread_mutex_lock(m); }
static void mu_unlock(rt_mutex *m) { pthread_mutex_unlock(m); }
static void cv_init(rt_cond *c) { pthread_cond_init(c, NULL); }
static void cv_wait(rt_cond *c, rt_mutex *m) { pthread_cond_wait(c, m); }
static void cv_broadcast(rt_cond *c) { pthread_cond_broadcast(c); }
#endif
#ifdef __APPLE__
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/ucontext.h>
#endif

#define MAX_SLOTS 64
#ifdef _WIN32
/* Windows does not overcommit: memory is reserved, and committed as a bump pointer passes the end
 * of what is committed, a megabyte at a time. */
static void *plat_reserve(size_t n) { return VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_READWRITE); }
#define RESERVE_FAILED NULL
/* commits [base, end) of the span that starts at base and holds cap bytes; *have is its committed end */
static void plat_commit(u8 *base, u8 **have, u8 *end, size_t cap) {
	u8 *c = *have ? *have : base;
	if (end <= c) return;
	size_t want = ((size_t)(end - base) + ((size_t)1 << 20) - 1) & ~(((size_t)1 << 20) - 1);
	if (want > cap) want = cap;
	if (!VirtualAlloc(c, (size_t)(base + want - c), MEM_COMMIT, PAGE_READWRITE)) { fprintf(stderr, "out of memory\n"); exit(1); }
	*have = base + want;
}
static size_t plat_page_size(void) { SYSTEM_INFO si; GetSystemInfo(&si); return (size_t)si.dwPageSize; }
/* gives the pages of [lo, hi), all committed, back to the OS; 0 when it refuses. They need a plat_commit before reuse */
static int plat_release_pages(u8 *lo, u8 *hi) { return VirtualFree(lo, (size_t)(hi - lo), MEM_DECOMMIT) != 0; }
#else
static void *plat_reserve(size_t n) { return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); }
#define RESERVE_FAILED MAP_FAILED
static void plat_commit(u8 *base, u8 **have, u8 *end, size_t cap) { (void)base; (void)have; (void)end; (void)cap; }
static size_t plat_page_size(void) { return (size_t)sysconf(_SC_PAGESIZE); }
/* gives the pages of [lo, hi) back to the OS; 0 when it refuses. They stay usable. On Linux they read as zero
 * from then on; macOS may keep the old bytes until it needs the page */
static int plat_release_pages(u8 *lo, u8 *hi) {
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
	return madvise(lo, (size_t)(hi - lo), MADV_FREE_REUSABLE) == 0;
#elif defined(__APPLE__)
	return madvise(lo, (size_t)(hi - lo), MADV_FREE) == 0;
#else
	return madvise(lo, (size_t)(hi - lo), MADV_DONTNEED) == 0;
#endif
}
#endif
/* the lowest address of the calling thread's stack, 0 where the system does not say */
static uintptr_t plat_stack_low(void) {
#ifdef _WIN32
	MEMORY_BASIC_INFORMATION mi; char here = 0;
	return VirtualQuery(&here, &mi, sizeof mi) ? (uintptr_t)mi.AllocationBase : 0;
#elif defined(__APPLE__)
	pthread_t t = pthread_self();
	return (uintptr_t)pthread_get_stackaddr_np(t) - pthread_get_stacksize_np(t);
#elif defined(__linux__)
	pthread_attr_t at; void *lo = 0; size_t n = 0;
	if (pthread_getattr_np(pthread_self(), &at) != 0) return 0;
	if (pthread_attr_getstack(&at, &lo, &n) != 0) lo = 0;
	pthread_attr_destroy(&at);
	return (uintptr_t)lo;
#else
	return 0;
#endif
}
static volatile sig_atomic_t uw_signal_ctx;
static void plat_write(int fd, const void *p, size_t n) {
	if (!n) return;
#ifndef _WIN32
	if (uw_signal_ctx) {
		const u8 *q = (const u8 *)p;
		while (n > 0) {
			ssize_t w = write(fd, q, n);
			if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
			q += (size_t)w; n -= (size_t)w;
		}
		return;
	}
#endif
	if (fd == 2) fflush(stdout);   /* what stdout holds came first: a test run captures both in one file */
	fwrite(p, 1, n, fd == 2 ? stderr : stdout);
	if (fd == 2) fflush(stderr);
}
#ifdef _WIN32
/* exit() with other threads still alive lost the exit code (seen under wine) */
static void plat_exit(int code) { fflush(stdout); fflush(stderr); TerminateProcess(GetCurrentProcess(), (UINT)code); exit(code); }
#else
#ifdef PMR_SHARED
/* a library ends the process from its loader's thread: exit's destructors would pull the loader's
   state from under its other threads (Android's own abort on it). The library's own C may say a last
   word first, e.g. an Android host forwarding stderr to the system log on a thread, the panic included. */
#ifdef __APPLE__
/* Mach-O needs a definition at link time. A host-supplied strong definition in the library wins. */
__attribute__((weak)) void pomar_before_exit(void) {}
#else
__attribute__((weak)) void pomar_before_exit(void);
#endif
static void plat_exit(int code) { if (!uw_signal_ctx) fflush(NULL); if (pomar_before_exit) pomar_before_exit(); _exit(code); }
#else
static void plat_exit(int code) { if (uw_signal_ctx) _exit(code); fflush(stdout); exit(code); }
#endif
#endif
#ifdef _WIN32
static double plat_now(void) {
	static LARGE_INTEGER freq; LARGE_INTEGER t;
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart / (double)freq.QuadPart;
}
static i64 plat_now_ns(void) {
	static LARGE_INTEGER freq; LARGE_INTEGER t;
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	/* whole seconds first, so the product does not overflow at a 10 MHz counter */
	return (t.QuadPart / freq.QuadPart) * 1000000000LL + (t.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart;
}
#else
static double plat_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
static i64 plat_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (i64)ts.tv_sec * 1000000000LL + ts.tv_nsec; }
#endif
/* v with prec digits after the point, as printf does; the UCRT spells nan and inf its own way */
static int fmt_fixed(double v, i64 prec, char *b) {
	if (v != v || isinf(v)) {
		int n = 0;
		if (signbit(v)) b[n++] = '-';
		memcpy(b + n, v != v ? "nan" : "inf", 3);
		return n + 3;
	}
	int n = snprintf(b, RT_F64_BYTES, "%.*f", (int)prec, v);
	return n < 0 ? 0 : n < RT_F64_BYTES ? n : RT_F64_BYTES - 1;
}

/* ---- text to floats ---- */
#include "pow10.h"   /* the powers of ten rt_parse_float multiplies by */

/* Eisel-Lemire: w * 10^e10 correctly rounded, w != 0. 0 when it cannot be sure (then strtod decides). */
static int eisel_lemire(u64 w, i64 e10, int neg, double *out) {
	if (e10 < POW10_MIN || e10 > POW10_MAX) return 0;
	int clz = clz64(w);
	w <<= clz;
	u64 exp2 = (u64)(((217706 * e10) >> 16) + 64 + 1023) - (u64)clz;   /* 217706/2^16 is log2(10) */
	const unsigned long long *p = pow10_128[e10 - POW10_MIN];
	u64 hi, lo = mul128(w, p[0], &hi);
	/* the table is rounded down, so the true product is below x + w: widen when that can carry into the bits kept */
	if ((hi & 0x1FF) == 0x1FF && lo + w < w) {
		u64 yhi, ylo = mul128(w, p[1], &yhi);
		u64 mhi = hi, mlo = lo + yhi;
		if (mlo < lo) mhi++;
		if ((mhi & 0x1FF) == 0x1FF && mlo + 1 == 0 && ylo + w < w) return 0;
		hi = mhi; lo = mlo;
	}
	u64 msb = hi >> 63;
	u64 mant = hi >> (msb + 9);
	exp2 -= 1 ^ msb;
	if (lo == 0 && (hi & 0x1FF) == 0 && (mant & 3) == 1) return 0;   /* exactly halfway: ties need the full digits */
	mant += mant & 1;
	mant >>= 1;
	if (mant >> 53) { mant >>= 1; exp2++; }
	if (exp2 - 1 >= 0x7FF - 1) return 0;   /* subnormal, infinite: strtod's job */
	u64 bits = exp2 << 52 | (mant & 0x000FFFFFFFFFFFFFULL) | (neg ? 1ULL << 63 : 0);
	memcpy(out, &bits, 8);
	return 1;
}

/* [+-]digits[.digits][(e|E)[+-]digits] with at most 19 significant digits: 1 and the value, else 0 */
static int parse_f64_fast(const u8 *s, i64 n, double *out) {
	static const double p10[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
		1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
	i64 i = 0, e10 = 0, ndig = 0;
	int neg = 0, nd = 0;   /* nd: significant digits in w */
	u64 w = 0;
	if (i < n && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
	for (; i < n && s[i] >= '0' && s[i] <= '9'; i++, ndig++) {
		if (nd < 19) { w = w * 10 + (u64)(s[i] - '0'); nd += w != 0; }
		else if (s[i] != '0') return 0;
		else e10++;
	}
	if (i < n && s[i] == '.') {
		for (i++; i < n && s[i] >= '0' && s[i] <= '9'; i++, ndig++) {
			if (nd < 19) { w = w * 10 + (u64)(s[i] - '0'); nd += w != 0; e10--; }
			else if (s[i] != '0') return 0;
		}
	}
	if (!ndig) return 0;
	if (i < n && (s[i] == 'e' || s[i] == 'E')) {
		int eneg = 0;
		i++;
		if (i < n && (s[i] == '+' || s[i] == '-')) eneg = s[i++] == '-';
		if (i >= n || s[i] < '0' || s[i] > '9') return 0;
		i64 x = 0;
		for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) if (x < 100000) x = x * 10 + (s[i] - '0');
		e10 += eneg ? -x : x;
	}
	if (i != n) return 0;
	if (w == 0) { *out = neg ? -0.0 : 0.0; return 1; }
	/* Clinger: w and 10^|e10| are exact doubles, so one rounding gives the right answer */
	if (w <= 1ULL << 53 && e10 >= -22 && e10 <= 22) {
		double d = e10 < 0 ? (double)w / p10[-e10] : (double)w * p10[e10];
		*out = neg ? -d : d;
		return 1;
	}
	return eisel_lemire(w, e10, neg, out);
}

/* the grammar parse_f64_fast reads, with any number of digits; the offset of the point, -1 for none, in *point */
static int f64_syntax(const u8 *s, i64 n, i64 *point) {
	i64 i = 0, ndig = 0;
	*point = -1;
	if (i < n && (s[i] == '+' || s[i] == '-')) i++;
	for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) ndig++;
	if (i < n && s[i] == '.') { *point = i; for (i++; i < n && s[i] >= '0' && s[i] <= '9'; i++) ndig++; }
	if (!ndig) return 0;
	if (i < n && (s[i] == 'e' || s[i] == 'E')) {
		i++;
		if (i < n && (s[i] == '+' || s[i] == '-')) i++;
		if (i >= n || s[i] < '0' || s[i] > '9') return 0;
		while (i < n && s[i] >= '0' && s[i] <= '9') i++;
	}
	return i == n;
}
i64 rt_parse_float(const u8 *s, i64 n, double *out) {
	if (n <= 0) return 0;
	if (parse_f64_fast(s, n, out)) return 1;
	/* the rest: more digits, subnormals, overflow. strtod alone would also take hex, inf, nan and
	 * leading spaces, which the wasm host does not */
	char sb[4096]; i64 point;
	if (!f64_syntax(s, n, &point)) return 0;
	/* strtod reads the C locale's decimal point, which a library may have changed from "." */
	const char *dp = localeconv()->decimal_point; size_t dl = strlen(dp);
	if (point < 0 || !dl) { dl = 1; dp = "."; }
	if ((size_t)n + dl >= sizeof sb) return 0;
	size_t k = (size_t)n;
	if (point < 0) memcpy(sb, s, k);
	else {
		memcpy(sb, s, (size_t)point); memcpy(sb + point, dp, dl);
		memcpy(sb + point + dl, s + point + 1, (size_t)(n - point - 1)); k = (size_t)n - 1 + dl;
	}
	sb[k] = 0;
	char *end; double d = strtod(sb, &end);
	if (end != sb + k) return 0;
	*out = d; return 1;
}
#endif

#if defined(__wasm__)
#define TLS
#elif defined(_MSC_VER)
#define TLS __declspec(thread)
#else
#define TLS __thread
#endif
void rt_panic(const char *msg, i64 len, const char *file, i64 line);

/* ======================================================================
 * Output and formatting
 * ====================================================================== */
static char obuf[1 << 16];
static size_t olen;
static void oflush(void) { if (olen) { plat_write(1, obuf, olen); olen = 0; } }
static void owrite(const void *p, size_t n) {
	if (!n) return;
	if (n > sizeof obuf / 2) { oflush(); plat_write(1, p, n); return; }
	if (olen + n > sizeof obuf) oflush();
	memcpy(obuf + olen, p, n); olen += n;
}

/* While threads run, each print call collects its text here and hands it over whole under
 * out_lock, so lines from different threads interleave but never mix. */
static int threads_live;          /* threads spawned and not joined yet */
#ifdef __wasm__
static int multi(void) { return 0; }
static void tput(int fd, const void *p, size_t n) { (void)fd; (void)p; (void)n; }
static void tflush(void) {}
#else
static rt_mutex out_lock = RT_MUTEX_INIT;
/* this thread holds out_lock: a fault while it does (a stale pointer read by a print) must not take it again */
static TLS int out_held;
static void out_take(void) { mu_lock(&out_lock); out_held = 1; }
static void out_give(void) { out_held = 0; mu_unlock(&out_lock); }
static TLS char tbuf[4096];
static TLS size_t tlen;
static TLS int tfd = 1;           /* the stream the collected text is for */
static int multi(void) {
#ifdef PMR_SHARED
	return 1;   /* host threads can call concurrently without going through thread::spawn */
#else
	return atomic_load_int(&threads_live) > 0;
#endif
}
static void temit(int fd, const void *p, size_t n) {
	if (fd == 1) owrite(p, n);
	else { oflush(); plat_write(2, p, n); }
}
static void tflush(void) {
	if (!tlen) return;
	out_take();
	temit(tfd, tbuf, tlen);
	out_give();
	tlen = 0;
}
static void tput(int fd, const void *p, size_t n) {
	if (!n) return;
	if (fd != tfd) { tflush(); tfd = fd; }
	if (tlen + n > sizeof tbuf) tflush();
	if (n > sizeof tbuf) { out_take(); temit(fd, p, n); out_give(); return; }
	memcpy(tbuf + tlen, p, n); tlen += n;
}
#endif

/* text for stdout (1) or stderr (2), from std/string's Writer */
void rt_out(i64 fd, const u8 *p, i64 n) {
	if (multi()) tput((int)fd, p, (size_t)n);
	else if (fd == 1) owrite(p, (size_t)n);
	else { oflush(); plat_write(2, p, (size_t)n); }
}
/* a print call is over: its text is handed over whole; a test under Windows writes it out too,
 * stdio's buffer included, as a timeout ends it with TerminateProcess, which no handler sees */
static int test_flush;
/* stdio's own buffer, which wasm does not have */
static void stdio_flush(void) {
#ifndef __wasm__
	fflush(stdout);
#endif
}
/* the recorder of --memtrace (rt/memtrace.h) */
static int memtrace_on;
static void memtrace_memory(int index, const char *kind, const char *file, i64 line);
static void memtrace_close(i64 kind, int in_signal);
static void memtrace_abandon(void);
/* everything printed so far reaches stdout now: before a child inherits the stream, so its output follows ours */
void rt_out_flush(void) {
	tflush();
#ifndef __wasm__
	if (multi()) { out_take(); oflush(); stdio_flush(); out_give(); return; }
#endif
	oflush(); stdio_flush();
}
void rt_out_end(void) {
#ifdef PMR_SHARED
	rt_out_flush();
#else
	tflush(); if (test_flush) { oflush(); stdio_flush(); }
#endif
}
/* the first thread to panic or exit owns the output from then on; the others stop where they are */
static void out_final(int kind, int in_signal) {
#ifndef __wasm__
	static int ending;
	if (atomic_xchg_int(&ending, 1)) {
		if (in_signal) { plat_exit(101); }
		/* the thread that ends the program must not wait for a lock this one stops under */
		if (out_held) out_give();
		memtrace_abandon();
#ifdef _WIN32
		for (;;) Sleep(INFINITE);
#else
		for (;;) pause();
#endif
	}
	memtrace_close(kind, in_signal);
	if (in_signal) {
		if (!multi()) oflush();
		return;
	}
	if (multi()) {
		if (!out_held) out_take();
		if (tlen) { temit(tfd, tbuf, tlen); tlen = 0; }
	}
#else
	(void)kind; (void)in_signal;
#endif
	oflush();
}

static const char dig2[] =
	"0001020304050607080910111213141516171819"
	"2021222324252627282930313233343536373839"
	"4041424344454647484950515253545556575859"
	"6061626364656667686970717273747576777879"
	"8081828384858687888990919293949596979899";

/* the digits of v, two per division, written backwards to end just before end: where they start */
static char *u64_back(u64 v, char *end) {
	while (v >= 100) { u64 q = v / 100; end -= 2; memcpy(end, dig2 + 2 * (v - q * 100), 2); v = q; }
	if (v >= 10) { end -= 2; memcpy(end, dig2 + 2 * v, 2); }
	else *--end = (char)('0' + v);
	return end;
}

static int fmt_u64(u64 v, char *b) {
	char t[20], *p = u64_back(v, t + 20);
	int n = (int)(t + 20 - p);
	memcpy(b, p, (size_t)n);
	return n;
}
static int fmt_i64(i64 v, char *b) {
	if (v < 0) { b[0] = '-'; return 1 + fmt_u64((u64)0 - (u64)v, b + 1); }
	return fmt_u64((u64)v, b);
}

/* ======================================================================
 * Floats to text: the fewest digits that read back as the same value, found
 * as Schubfach does (Giulietti, "The Schubfach way to render doubles"), after
 * the Java reference. f32 gets its own shortest digits, not those of the f64 it widens to.
 * ====================================================================== */
#include "g10.h"   /* its table of powers of ten */

/* floor(log10(2^e)), floor(log10(3/4 * 2^e)) and floor(log2(10^e)) */
static int flog10pow2(int e) { return (int)(((i64)e * 661971961083LL) >> 41); }
static int flog10tq2(int e) { return (int)(((i64)e * 661971961083LL - 274743187321LL) >> 41); }
static int flog2pow10(int e) { return (int)(((i64)e * 1741647LL) >> 19); }

/* cp * g / 2^128 rounded to odd, with g = g1 * 2^63 + g0 */
static u64 rop(u64 g1, u64 g0, u64 cp) {
	u64 x1; mul128(g0, cp, &x1);
	u64 y1, y0 = mul128(g1, cp, &y1);
	u64 z = (y0 >> 1) + x1;
	u64 vbp = y1 + (z >> 63);
	return vbp | (((z & 0x7fffffffffffffffULL) + 0x7fffffffffffffffULL) >> 63);
}

/* The shortest d * 10^k that reads back as c * 2^q, for a normal or subnormal c with the hidden bit cmin
   (2^52 or 2^23) and the smallest exponent qmin. Ties go to the even digit. */
static u64 schubfach(u64 c, int q, u64 cmin, int qmin, int *k_out) {
	int out = (int)(c & 1);   /* an odd c excludes the boundaries of its rounding interval */
	u64 cb = c << 2, cbr = cb + 2, cbl;
	int k;
	if (c != cmin || q == qmin) { cbl = cb - 2; k = flog10pow2(q); }
	else { cbl = cb - 1; k = flog10tq2(q); }   /* at a power of two the lower neighbour is closer */
	int h = q + flog2pow10(-k) + 2;
	const unsigned long long *g = g10[-k - G10_MIN];
	u64 vb = rop(g[0], g[1], cb << h), vbl = rop(g[0], g[1], cbl << h), vbr = rop(g[0], g[1], cbr << h);
	u64 s = vb >> 2;
	*k_out = k;
	if (s >= 10) {   /* one digit fewer: the interval spans under ten units, so at most one multiple of 10 is in it */
		u64 sp10 = s / 10 * 10, tp10 = sp10 + 10;
		int upin = vbl + out <= (sp10 << 2), wpin = (tp10 << 2) + out <= vbr;
		if (upin != wpin) return upin ? sp10 : tp10;
	}
	u64 t = s + 1;
	int uin = vbl + out <= (s << 2), win = (t << 2) + out <= vbr;
	if (uin != win) return uin ? s : t;
	i64 cmp = (i64)(vb - ((s + t) << 1));
	return cmp < 0 || (cmp == 0 && (s & 1) == 0) ? s : t;
}

/* d * 10^k as text: 123.45, 100.0, 0.001, 1e+22, 1.5e-07. Decimal notation while the first digit's
   exponent is in -4..15, as Python prints; a whole number always ends in .0 */
static int fmt_decimal(int neg, u64 d, int k, char *b) {
	int n = 0;
	if (neg) b[n++] = '-';
	if (d == 0) { memcpy(b + n, "0.0", 3); return n + 3; }
	while (d % 10 == 0) { d /= 10; k++; }
	char tb[20], *t = u64_back(d, tb + 20);
	int nd = (int)(tb + 20 - t);
	int e = nd - 1 + k;
	if (e >= -4 && e < 16) {
		if (k >= 0) {
			memcpy(b + n, t, (size_t)nd); n += nd;
			for (int i = 0; i < k; i++) b[n++] = '0';
			b[n++] = '.'; b[n++] = '0';
		} else if (nd + k > 0) {
			int ip = nd + k;
			memcpy(b + n, t, (size_t)ip); n += ip;
			b[n++] = '.';
			memcpy(b + n, t + ip, (size_t)(nd - ip)); n += nd - ip;
		} else {
			b[n++] = '0'; b[n++] = '.';
			for (int i = 0; i < -(nd + k); i++) b[n++] = '0';
			memcpy(b + n, t, (size_t)nd); n += nd;
		}
		return n;
	}
	b[n++] = t[0];
	if (nd > 1) { b[n++] = '.'; memcpy(b + n, t + 1, (size_t)(nd - 1)); n += nd - 1; }
	b[n++] = 'e'; b[n++] = e < 0 ? '-' : '+';
	int ae = e < 0 ? -e : e;
	if (ae < 10) b[n++] = '0';
	return n + fmt_u64((u64)ae, b + n);
}

static int fmt_special(int neg, int is_nan, char *b) {
	if (is_nan) { memcpy(b, "nan", 3); return 3; }
	if (neg) { memcpy(b, "-inf", 4); return 4; }
	memcpy(b, "inf", 3); return 3;
}

/* v as text into b (at least RT_F64_BYTES): prec digits after the point, or the shortest digits when prec < 0 */
i64 rt_fmt_f64(double v, i64 prec, u8 *b) {
	if (prec >= 0) return fmt_fixed(v, prec > 300 ? 300 : prec, (char *)b);
	u64 bits; memcpy(&bits, &v, 8);
	int neg = (int)(bits >> 63), bq = (int)(bits >> 52) & 0x7ff;
	u64 t = bits & ((1ULL << 52) - 1), d; int k;
	if (bq == 0x7ff) return fmt_special(neg, t != 0, (char *)b);
	if (bq) {
		int mq = 1075 - bq; u64 c = (1ULL << 52) | t;
		if (mq > 0 && mq < 53 && ((c >> mq) << mq) == c) { d = c >> mq; k = 0; }   /* a whole number below 2^53 */
		else d = schubfach(c, -mq, 1ULL << 52, -1074, &k);
	} else if (t) d = schubfach(t, -1074, 1ULL << 52, -1074, &k);
	else { d = 0; k = 0; }
	return fmt_decimal(neg, d, k, (char *)b);
}

i64 rt_fmt_f32(float v, u8 *b) {
	u32 bits; memcpy(&bits, &v, 4);
	int neg = (int)(bits >> 31), bq = (int)(bits >> 23) & 0xff;
	u64 t = bits & 0x7fffff, d; int k;
	if (bq == 0xff) return fmt_special(neg, t != 0, (char *)b);
	if (bq) {
		int mq = 150 - bq; u64 c = (1ULL << 23) | t;
		if (mq > 0 && mq < 24 && ((c >> mq) << mq) == c) { d = c >> mq; k = 0; }
		else d = schubfach(c, -mq, 1ULL << 23, -149, &k);
	} else if (t) d = schubfach(t, -149, 1ULL << 23, -149, &k);
	else { d = 0; k = 0; }
	return fmt_decimal(neg, d, k, (char *)b);
}

/* ======================================================================
 * Memory, and the Writer that print and fmt build text through
 * ====================================================================== */
#include "memory.h"   /* reserved ranges, the Allocator calls, the exit report */

/* Writer payload is String + allocator for Buffer, String for FixedBuffer.
 * Stdout and Stderr have no payload. FixedBuffer truncates without allocating. */
typedef struct { u8 tag, pad[7]; u64 ptr; i64 len, cap; u64 allocator; } RtWriter;
void rt_w_bytes(RtWriter *w, const u8 *p, i64 n) {
	if (n <= 0) return;
	if (w->tag == 3) {
		if (n > w->cap - w->len) n = w->cap - w->len;
		if (n > 0) { memcpy((u8 *)(uintptr_t)w->ptr + w->len, p, (size_t)n); w->len += n; }
		return;
	}
	if (w->tag != 0) { rt_out(w->tag, p, n); return; }
	if (w->len + n > w->cap) {
		i64 cap = 2 * (w->cap + n);
		u8 *b;
		if (w->allocator) b = rt_resize_in((RtAllocator *)(uintptr_t)w->allocator, (void *)(uintptr_t)w->ptr, w->cap, cap, 1, "fmt", 0);
		else { memory_fail("Buffer writer needs an allocator","fmt",0); return; }
		w->ptr = (u64)(uintptr_t)b; w->cap = cap;
	}
	memcpy((u8 *)(uintptr_t)w->ptr + w->len, p, (size_t)n);
	w->len += n;
}
/* s in quotes with the escapes a literal takes, for a Str inside a printed value: "a\n\"b\"" */
void rt_w_quoted(RtWriter *w, const u8 *p, i64 n) {
	char b[64]; int k = 0;
	b[k++] = '"';
	for (i64 i = 0; i < n; i++) {
		u8 c = p[i];
		if (k > 56) { rt_w_bytes(w, (u8 *)b, k); k = 0; }
		if (c == '"' || c == '\\') { b[k++] = '\\'; b[k++] = (char)c; }
		else if (c == '\n') { b[k++] = '\\'; b[k++] = 'n'; }
		else if (c == '\t') { b[k++] = '\\'; b[k++] = 't'; }
		else if (c == '\r') { b[k++] = '\\'; b[k++] = 'r'; }
		else if (c == '$' && i + 1 < n && p[i + 1] == '{') { b[k++] = '\\'; b[k++] = '$'; }
		else if (c < 0x20 || c == 0x7f) { b[k++] = '\\'; b[k++] = 'x'; b[k++] = "0123456789abcdef"[c >> 4]; b[k++] = "0123456789abcdef"[c & 15]; }
		else b[k++] = (char)c;
	}
	b[k++] = '"';
	rt_w_bytes(w, (u8 *)b, k);
}
/* a Buffer's text written since start, cut to max bytes and an ellipsis; a cut never splits a UTF-8 sequence */
void rt_w_cap(RtWriter *w, i64 start, i64 max) {
	if ((w->tag != 0 && w->tag != 3) || w->len - start <= max + 3) return;
	const u8 *b = (const u8 *)(uintptr_t)w->ptr;
	i64 cut = start + max;
	while (cut > start && (b[cut] & 0xC0) == 0x80) cut--;
	w->len = cut;
	rt_w_bytes(w, (const u8 *)"\xe2\x80\xa6", 3);
}
void rt_w_i64(RtWriter *w, i64 v) { char b[24]; rt_w_bytes(w, (u8 *)b, fmt_i64(v, b)); }
void rt_w_u64(RtWriter *w, u64 v) { char b[24]; rt_w_bytes(w, (u8 *)b, fmt_u64(v, b)); }
void rt_w_bool(RtWriter *w, i64 v) { if (v) rt_w_bytes(w, (const u8 *)"true", 4); else rt_w_bytes(w, (const u8 *)"false", 5); }
void rt_w_f64(RtWriter *w, double v, i64 prec) { u8 b[RT_F64_BYTES]; rt_w_bytes(w, b, rt_fmt_f64(v, prec, b)); }
void rt_w_f32(RtWriter *w, float v) { u8 b[64]; rt_w_bytes(w, b, rt_fmt_f32(v, b)); }
void rt_w_hex(RtWriter *w, u64 v) {
	char t[20], b[24]; int k = 0, n = 0;
	do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
	b[n++] = '0'; b[n++] = 'x';
	while (k) b[n++] = t[--k];
	rt_w_bytes(w, (u8 *)b, n);
}

/* ======================================================================
 * Panics: the call chain, runaway recursion, rt_panic and the debugger
 * ====================================================================== */

static void err_write(const char *s, size_t n) { plat_write(2, s, n); }
static void err_str(const char *s) { err_write(s, strlen(s)); }

/* ---- the call chain a panic prints ----
 * Native: nothing is recorded while the program runs. A panic walks the frame-pointer chain
 * (every tinygen function keeps [fp] = the caller's fp and [fp+8] = the return address; C code
 * built for a trace gets -fno-omit-frame-pointer, and so does this file), then names each
 * return address from the program's own ELF .symtab and DWARF .debug_line, read from
 * /proc/self/exe. gen writes a table that turns a symbol into the source file and name, which
 * the generated pmr_trace_info gives; without a table there is no chain. Everything on the panic path uses static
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
/* generated: the frame name table and how many functions it holds, null and 0 in a build without a trace */
extern void pmr_trace_info(const u8 **out_tab, i64 *out_nfn);
MAYBE_UNUSED static int trace_table(const char **tab, i64 *nfn) {
	const u8 *t = 0; i64 n = 0;
	pmr_trace_info(&t, &n);
	*tab = (const char *)t; *nfn = n;
	return t != 0 && n > 0;
}
#endif

#if defined(PMR_HAS_TRACE) && defined(__wasm__)
/* ---- wasm: the shadow call stack ----
 * Each function pushes a frame {function id, line} on a fixed array at entry and pops it at
 * every return; the caller stores its current line into its own frame before each call. The
 * generated code reads and writes rt_ss_top directly (an 8-byte slot holding an address, like
 * every pointer in memory); pmr_start points it at the first slot. */
#define SS_MAX 65536                  /* slots; slot 0 is a sentinel. V8's stack is about 8 MB: a deeper chain overflows it first */
typedef struct { u32 fn, line; } SsFrame;
/* aligned to its own size: the generated code finds the end by testing the address's low bits */
static SsFrame ss_frames[SS_MAX] __attribute__((aligned(SS_MAX * sizeof(SsFrame))));
u64 rt_ss_top;
/* table: u32 offsets {file, name} per function, then their NUL-terminated strings */
static const char *ss_file(u32 fn) {
	const char *tab; i64 nfn;
	return trace_table(&tab, &nfn) && fn < (u64)nfn ? tab + ((const u32 *)tab)[2 * fn] : "";
}
static const char *ss_name(u32 fn) {
	const char *tab; i64 nfn;
	return trace_table(&tab, &nfn) && fn < (u64)nfn ? tab + ((const u32 *)tab)[2 * fn + 1] : "?";
}
/* the chain below the panic's first line, innermost first. (file, line) is where the panic
 * is: the innermost frame's own line is not recorded, only the lines of its calls. */
static void ss_print(const char *file, i64 line) {
	const char *tab; i64 nfn;
	if (!trace_table(&tab, &nfn)) return;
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
#elif defined(PMR_HAS_TRACE) && (defined(__linux__) || defined(__APPLE__) || defined(_WIN32))
/* ---- native: the frame-pointer walk (on Windows the unwind tables) ---- */
extern int PMR_MAIN(int argc, char **argv);
/* main's frame (a thread's entry): the walk stops below it, at pmr_entry (the thunk). 0 on a thread the
   runtime did not start, a host's that calls into a library */
static TLS uintptr_t uw_main_fp;

typedef struct {
	const u8 *base; size_t size;
	const u8 *line; size_t linesz;
	uintptr_t bias;                   /* where the program is loaded, against the addresses in its file */
#ifdef __linux__
	const Elf64_Sym *sym; size_t nsym; const char *str; size_t strsz;
#elif defined(_WIN32)
	const u8 *info, *abbrev, *dstr; size_t infosz, abbrevsz, dstrsz;   /* .debug_info names the functions */
#endif
} UwImg;

/* the table gen writes: nfn records "symbol\0file\0name\0", one per function with a body */
static int uw_table(const char *sym, size_t n, const char **file, const char **name) {
	const char *r; i64 nfn;
	if (!trace_table(&r, &nfn)) return 0;
	for (i64 i = 0; i < nfn; i++) {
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
	return na == nb || a[na - nb - 1] == '/' || a[na - nb - 1] == '\\';
}

static int uw_in(const UwImg *im, u64 off, u64 len) { return off <= im->size && len <= im->size - off; }
#ifdef __linux__
#ifdef PMR_SHARED
static char uw_shared_path[4096];
static void uw_cache_path(void) {
	if (uw_shared_path[0]) return;
	Dl_info di;
	if (dladdr((void *)(uintptr_t)&uw_cache_path, &di) && di.dli_fname) {
		size_t n = strlen(di.dli_fname);
		if (n >= sizeof uw_shared_path) n = sizeof uw_shared_path - 1;
		memcpy(uw_shared_path, di.dli_fname, n); uw_shared_path[n] = 0;
	}
}
#else
static void uw_cache_path(void) {}
#endif
/* maps the running executable (or the library) and finds its symbols and line table */
static int uw_img(UwImg *im) {
	memset(im, 0, sizeof *im);
#ifdef PMR_SHARED
	if (!uw_shared_path[0]) uw_cache_path();
	int fd = uw_shared_path[0] ? open(uw_shared_path, O_RDONLY) : -1;
	if (fd < 0) fd = open("/proc/self/exe", O_RDONLY);
#else
	int fd = open("/proc/self/exe", O_RDONLY);
#endif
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
	/* PIE: a function's address now against its address in the file; pmr_trace_info first, which every program has */
	for (int pass = 0; pass < 2; pass++) {
		const char *want = "pmr_trace_info";
		uintptr_t now = (uintptr_t)&pmr_trace_info;
#ifdef PMR_NO_MAIN
		if (pass) break;
#else
		if (pass) { want = PMR_MAIN_NAME; now = (uintptr_t)&PMR_MAIN; }
#endif
		for (size_t i = 0; i < im->nsym; i++) {
			const Elf64_Sym *s = &im->sym[i];
			if (ELF64_ST_TYPE(s->st_info) == STT_FUNC && s->st_name < im->strsz && strcmp(im->str + s->st_name, want) == 0) {
				im->bias = now - (uintptr_t)s->st_value; return 1;
			}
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
#elif defined(_WIN32)
static u32 uw_rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static unsigned uw_rd16(const u8 *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static wchar_t uw_path[32768];        /* static: the overflow handler runs on what is left of the stack */
/* MSVC's link keeps the first 8 bytes of a long section name: ".debug_i" is .debug_info */
static int uw_section(const char *name, const char *want) {
	return !strcmp(name, want) || (strlen(name) == 8 && !strncmp(name, want, 8));
}
/* maps the running executable and finds its DWARF: .debug_info and .debug_abbrev for the
 * functions, .debug_line for the lines. No symbol table: zig's linker writes none. */
static int uw_img(UwImg *im) {
	memset(im, 0, sizeof *im);
	DWORD pn = GetModuleFileNameW(NULL, uw_path, 32768);
	if (pn == 0 || pn >= 32768) return 0;
	HANDLE f = CreateFileW(uw_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	LARGE_INTEGER sz;
	HANDLE m = GetFileSizeEx(f, &sz) ? CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	CloseHandle(f);
	if (!m) return 0;
	const u8 *b = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
	CloseHandle(m);
	if (!b) return 0;
	im->base = b; im->size = (size_t)sz.QuadPart;
	if (im->size < 64 || b[0] != 'M' || b[1] != 'Z') return 0;
	u32 pe = uw_rd32(b + 0x3c);
	if (!uw_in(im, pe, 24) || memcmp(b + pe, "PE\0\0", 4) != 0) return 0;
	const u8 *coff = b + pe + 4, *opt = coff + 20;
	unsigned nsec = uw_rd16(coff + 2), optsz = uw_rd16(coff + 16);
	u32 symptr = uw_rd32(coff + 8), nsym = uw_rd32(coff + 12);
	if (optsz < 32 || !uw_in(im, (u64)(opt - b), (u64)optsz + (u64)nsec * 40) || uw_rd16(opt) != 0x20b) return 0;  /* PE32+ */
	u64 imagebase; memcpy(&imagebase, opt + 24, 8);
	/* a section name longer than 8 bytes is "/offset" into the string table after the symbols */
	const char *strtab = NULL; u64 strsz = 0, so = (u64)symptr + (u64)nsym * 18;
	if (symptr && uw_in(im, so, 4)) { strtab = (const char *)b + so; strsz = im->size - so; }
	const u8 *sh = opt + optsz;
	for (unsigned i = 0; i < nsec; i++, sh += 40) {
		char name[64]; memcpy(name, sh, 8); name[8] = 0;
		if (name[0] == '/' && strtab) {
			u64 off = strtoull(name + 1, NULL, 10);
			if (off >= strsz) continue;
			size_t k = 0; while (k < 63 && off + k < strsz && strtab[off + k]) { name[k] = strtab[off + k]; k++; }
			name[k] = 0;
		}
		u32 vsize = uw_rd32(sh + 8), rawsz = uw_rd32(sh + 16), raw = uw_rd32(sh + 20);
		u32 n = vsize && vsize < rawsz ? vsize : rawsz;   /* the raw size is padded to the file alignment */
		if (!uw_in(im, raw, n)) continue;
		if (uw_section(name, ".debug_info")) { im->info = b + raw; im->infosz = n; }
		else if (uw_section(name, ".debug_abbrev")) { im->abbrev = b + raw; im->abbrevsz = n; }
		else if (uw_section(name, ".debug_line")) { im->line = b + raw; im->linesz = n; }
		else if (uw_section(name, ".debug_str")) { im->dstr = b + raw; im->dstrsz = n; }
	}
	im->bias = (uintptr_t)GetModuleHandleW(NULL) - (uintptr_t)imagebase;
	return im->info && im->abbrev;
}
#endif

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
#ifdef _WIN32
/* ---- DWARF .debug_info, versions 2 to 4: the function holding an address ---- */
/* one attribute's value: a number, or a string */
static int uw_form(const UwImg *im, UwCur *c, u64 form, int asz, int ver, u64 *v, const char **s) {
	*v = 0; *s = 0;
	u64 n;
	switch (form) {
	case 0x01: *v = uw_u(c, asz); break;                              /* addr */
	case 0x0b: case 0x0c: case 0x11: *v = uw_u(c, 1); break;          /* data1 flag ref1 */
	case 0x05: case 0x12: *v = uw_u(c, 2); break;                     /* data2 ref2 */
	case 0x06: case 0x13: case 0x17: *v = uw_u(c, 4); break;          /* data4 ref4 sec_offset */
	case 0x07: case 0x14: case 0x20: *v = uw_u(c, 8); break;          /* data8 ref8 ref_sig8 */
	case 0x0d: *v = (u64)uw_sleb(c); break;
	case 0x0f: case 0x15: *v = uw_uleb(c); break;                     /* udata ref_udata */
	case 0x10: *v = uw_u(c, ver <= 2 ? asz : 4); break;               /* ref_addr */
	case 0x08: *s = uw_str(c); break;                                 /* string */
	case 0x0e: n = uw_u(c, 4); *s = n < im->dstrsz ? (const char *)im->dstr + n : 0; break;  /* strp */
	case 0x19: break;                                                 /* flag_present */
	case 0x09: case 0x18: n = uw_uleb(c); goto skip;                  /* block exprloc */
	case 0x0a: n = uw_u(c, 1); goto skip;
	case 0x03: n = uw_u(c, 2); goto skip;
	case 0x04: n = uw_u(c, 4); goto skip;
	case 0x16: return uw_form(im, c, uw_uleb(c), asz, ver, v, s);     /* indirect */
	default: return 0;
	}
	return 1;
skip:
	c->p = n < (u64)(c->e - c->p) ? c->p + n : c->e;
	return 1;
}
#define UW_ABBRS 4096
static const u8 *uw_abbr[UW_ABBRS];   /* the unit's abbreviations by code */
/* the function symbol holding runtime address la, from its DW_TAG_subprogram: the linkage
 * name, else the name, up to a ".", and its start */
static int uw_sym(const UwImg *im, u64 la, const char **nm, size_t *len, u64 *start) {
	u64 a = la - im->bias;
	const u8 *p = im->info, *end = p + im->infosz;
	while (end - p > 11) {
		u32 ulen = uw_rd32(p);
		if (ulen == 0 || ulen >= 0xfffffff0u || (u64)ulen > (u64)(end - p - 4)) break;
		UwCur c = { p + 4, p + 4 + ulen };
		p = c.e;
		int ver = (int)uw_u(&c, 2);
		if (ver < 2 || ver > 4) continue;
		u64 aoff = uw_u(&c, 4); int asz = (int)uw_u(&c, 1);
		if (aoff >= im->abbrevsz) continue;
		/* an abbreviation: its code, tag, a children byte, then (attribute, form) pairs up to 0, 0 */
		memset((void *)uw_abbr, 0, sizeof uw_abbr);
		UwCur ac = { im->abbrev + aoff, im->abbrev + im->abbrevsz };
		for (;;) {
			u64 code = uw_uleb(&ac);
			if (!code || ac.p >= ac.e) break;
			if (code < UW_ABBRS) uw_abbr[code] = ac.p;
			uw_uleb(&ac); ac.p++;
			while (ac.p < ac.e) { u64 at = uw_uleb(&ac), fm = uw_uleb(&ac); if (!at && !fm) break; }
		}
		while (c.p < c.e) {
			u64 code = uw_uleb(&c);
			if (!code) continue;                  /* the end of a DIE's children */
			if (code >= UW_ABBRS || !uw_abbr[code]) break;
			UwCur d = { uw_abbr[code], im->abbrev + im->abbrevsz };
			u64 tag = uw_uleb(&d); d.p++;
			u64 lo = 0, hi = 0; int has_lo = 0, hi_len = 0, ok = 1;
			const char *name = 0, *link = 0;
			for (;;) {
				u64 at = uw_uleb(&d), fm = uw_uleb(&d), v; const char *sv;
				if (!at && !fm) break;
				if (!uw_form(im, &c, fm, asz, ver, &v, &sv)) { ok = 0; break; }
				if (at == 0x11) { lo = v; has_lo = 1; }                  /* low_pc */
				else if (at == 0x12) { hi = v; hi_len = fm != 0x01; }    /* high_pc: a length unless an address */
				else if (at == 0x03) name = sv;
				else if (at == 0x6e || at == 0x2007) link = sv;           /* linkage_name, MIPS_linkage_name */
			}
			if (!ok) break;
			if (tag == 0x2e && has_lo && (link || name) && a >= lo && a < (hi_len ? lo + hi : hi)) {
				*nm = link ? link : name;
				size_t l = 0; while ((*nm)[l] && (*nm)[l] != '.') l++;
				*len = l; *start = lo + im->bias;
				return 1;
			}
		}
	}
	return 0;
}
#endif
#ifdef __APPLE__
/* macOS: the linker leaves DWARF in the object files, and the driver gathers it with dsymutil
 * into <exe>.dSYM; the lines come from its __debug_line. Without the .dSYM a frame has no line.
 * The function names come from dladdr and the same table. */
static char uw_exe[2048], uw_dsym[4200];   /* static: the overflow handler runs on what is left of the stack */
static uintptr_t uw_fbase;
static void uw_cache_path(void) {
	if (uw_fbase) return;
	Dl_info di;
	if (!dladdr((void *)(uintptr_t)&pmr_trace_info, &di) || !di.dli_fbase) return;
	uw_fbase = (uintptr_t)di.dli_fbase;
#ifdef PMR_SHARED
	if (!di.dli_fname || strlen(di.dli_fname) >= sizeof uw_exe) return;
	strcpy(uw_exe, di.dli_fname);
#else
	uint32_t n = sizeof uw_exe;
	if (_NSGetExecutablePath(uw_exe, &n) != 0) return;
#endif
	const char *base = strrchr(uw_exe, '/'); base = base ? base + 1 : uw_exe;
	snprintf(uw_dsym, sizeof uw_dsym, "%s.dSYM/Contents/Resources/DWARF/%s", uw_exe, base);
}
static int uw_img(UwImg *im) {
	memset(im, 0, sizeof *im);
	if (!uw_fbase) uw_cache_path();
	if (!uw_fbase) return 0;
	if (!uw_dsym[0]) return 1;
	int fd = open(uw_dsym, O_RDONLY);
	if (fd < 0) return 1;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct mach_header_64)) { close(fd); return 1; }
	void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return 1;
	im->base = m; im->size = (size_t)st.st_size;
	const struct mach_header_64 *mh = m;
	if (mh->magic != MH_MAGIC_64 || !uw_in(im, sizeof *mh, mh->sizeofcmds)) return 1;
	const u8 *lc = im->base + sizeof *mh, *lend = lc + mh->sizeofcmds;
	int text = 0; const u8 *line = 0; size_t linesz = 0;
	for (u32 i = 0; i < mh->ncmds && lend - lc >= (ptrdiff_t)sizeof(struct load_command); i++) {
		const struct load_command *c = (const void *)lc;
		if (c->cmdsize < sizeof *c || c->cmdsize > (size_t)(lend - lc)) break;
		if (c->cmd == LC_SEGMENT_64 && c->cmdsize >= sizeof(struct segment_command_64)) {
			const struct segment_command_64 *sg = (const void *)lc;
			if (!strncmp(sg->segname, "__TEXT", 16)) { im->bias = uw_fbase - (uintptr_t)sg->vmaddr; text = 1; }
			const struct section_64 *sc = (const void *)(sg + 1);
			for (u32 k = 0; k < sg->nsects && (const u8 *)(sc + k + 1) <= lc + c->cmdsize; k++)
				if (!strncmp(sc[k].segname, "__DWARF", 16) && !strncmp(sc[k].sectname, "__debug_line", 16) && uw_in(im, sc[k].offset, sc[k].size)) {
					line = im->base + sc[k].offset; linesz = (size_t)sc[k].size;
				}
		}
		lc += c->cmdsize;
	}
	if (text) { im->line = line; im->linesz = linesz; }
	return 1;
}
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
#ifdef _WIN32
static TLS uintptr_t uw_stop;    /* main, or thr_main in a thread: the walk ends at its frame */
/* ctx's callers, through the unwind tables (.pdata): a Win64 prologue saves rbp but does not
 * leave it pointing at the saved one, so there is no frame chain to follow */
static void uw_unwind(const UwImg *im, CONTEXT *ctx) {
	while (ctx->Rip) {
		DWORD64 ib, sp = ctx->Rsp;
		PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx->Rip, &ib, NULL);
		if (fe) { void *hd; DWORD64 est; RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, ctx->Rip, fe, ctx, &hd, &est, NULL); }
		else { ctx->Rip = *(DWORD64 *)ctx->Rsp; ctx->Rsp += 8; }   /* a leaf: the return address is on top */
		if (!ctx->Rip || ctx->Rsp <= sp) break;
		fe = RtlLookupFunctionEntry(ctx->Rip, &ib, NULL);
		if (fe && ib + fe->BeginAddress == uw_stop) break;
		uw_add(im, ctx->Rip - 1);     /* inside the call instruction, not after it */
	}
}
#else
/* fp: a frame record, [fp] the caller's fp and [fp+8] the return address, up to main's */
static void uw_walk(const UwImg *im, uintptr_t fp, uintptr_t lo) {
	if (!uw_main_fp) {
		/* a thread the runtime did not start: up to the first return address outside this image */
		for (int depth = 0; depth < 256 && fp >= lo && (fp & 7) == 0; depth++) {
			uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
			if (ret == 0) break;
			const char *snm; size_t slen; u64 sstart;
			if (!uw_sym(im, ret - 1, &snm, &slen, &sstart)) break;
			uw_add(im, ret - 1);
			if (next <= fp || next - fp > ((uintptr_t)16 << 20)) break;
			fp = next;
		}
		/* no pmr_entry frame to hold back here: the pending frame is the outermost one of the program */
		if (uw_havep) {
			if (uw_n < SS_HEAD) uw_head[uw_n] = uw_pend;
			uw_tail[uw_n % SS_TAIL] = uw_pend;
			uw_n++; uw_havep = 0;
		}
		return;
	}
	while (fp >= lo && (fp & 7) == 0 && fp < uw_main_fp) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
		if (next == uw_main_fp || next <= fp || next > uw_main_fp || ret == 0) break;
		uw_add(im, ret - 1);          /* inside the call instruction, not after it */
		fp = next;
	}
}
#endif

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
	const char *tab; i64 nfn;
	if (!trace_table(&tab, &nfn)) return;
	UwImg im;
	if (!uw_img(&im)) return;
	uw_n = 0; uw_havep = 0; uw_started = 0;
#ifdef _WIN32
	CONTEXT ctx; RtlCaptureContext(&ctx);
	uw_unwind(&im, &ctx);
#else
	uw_walk(&im, (uintptr_t)__builtin_frame_address(0), 0);
#endif
	uw_report(&im, file, line);
}

#if ((defined(__linux__) || defined(__APPLE__)) && (defined(__x86_64__) || defined(__aarch64__))) || (defined(_WIN32) && defined(__x86_64__))
/* ---- runaway recursion: the end of the stack, caught on a stack of its own (Linux, macOS) or in
 * the reserve Windows keeps for it ---- */
static void ss_header(const char *msg, i64 len, const char *file, i64 line);
/* the registers where the stack ran out; ctx is Windows' context of the fault */
/* fault is the address that could not be touched, 0 when unknown */
static void uw_overflow(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t lr, uintptr_t fault, void *ctx, int in_signal) {
	(void)fp; (void)ctx; (void)fault;
	out_final(2, in_signal);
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
#if defined(__x86_64__) && !defined(_WIN32)
			/* a stack pointer on the faulting page, or outside the main stack / misaligned, has no return address to read */
			lr = ((sp >> 12) > (fault >> 12) && sp < uw_main_fp && !(sp & 7)) ? *(uintptr_t *)sp : 0;
#endif
#ifndef _WIN32
			if (lr) uw_add(&im, lr - 1);
#endif
		} else uw_add(&im, pc);
#ifdef _WIN32
		uw_unwind(&im, ctx);              /* from the start of a function, its first step is to the caller */
#else
		uw_walk(&im, fp, sp);
#endif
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
#ifdef _WIN32
static LONG CALLBACK uw_veh(EXCEPTION_POINTERS *ep) {
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
			memory_fault((uintptr_t)ep->ExceptionRecord->ExceptionInformation[1], (uintptr_t)ep->ContextRecord->Rip,
				(uintptr_t)ep->ContextRecord->Rsp, (uintptr_t)ep->ContextRecord->Rbp, ep->ContextRecord, 0))
		return EXCEPTION_CONTINUE_SEARCH;
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
	CONTEXT *c = ep->ContextRecord;
	uw_overflow((uintptr_t)c->Rip, (uintptr_t)c->Rsp, (uintptr_t)c->Rbp, 0, 0, c, 0);
	return EXCEPTION_CONTINUE_SEARCH;
}
/* the stack the handler gets once the guard page is gone */
static void uw_guarantee(void) { ULONG g = 128 << 10; SetThreadStackGuarantee(&g); }
#define UW_HAVE_VEH 1
#else
static u8 uw_alt[65536] __attribute__((aligned(16)));
/* the handlers before ours: a fault that is not ours goes back to them (the default in a program; in a
   library, the loader's, Android's runtime among them) */
static struct sigaction uw_old_segv, uw_old_bus;
static int uw_segv_active;
static void uw_segv(int sig, siginfo_t *si, void *ucv) {
	if (atomic_xchg_int(&uw_segv_active, 1)) _exit(101);
	uw_signal_ctx = 1;
	ucontext_t *uc = ucv;
	uintptr_t pc, sp, fp, lr = 0;
#if defined(__APPLE__) && defined(__x86_64__)
	pc = (uintptr_t)uc->uc_mcontext->__ss.__rip; sp = (uintptr_t)uc->uc_mcontext->__ss.__rsp; fp = (uintptr_t)uc->uc_mcontext->__ss.__rbp;
#elif defined(__APPLE__)
	pc = (uintptr_t)uc->uc_mcontext->__ss.__pc; sp = (uintptr_t)uc->uc_mcontext->__ss.__sp; fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
	lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
#elif defined(__x86_64__)
	pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP]; sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP]; fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
#else
	pc = (uintptr_t)uc->uc_mcontext.pc; sp = (uintptr_t)uc->uc_mcontext.sp; fp = (uintptr_t)uc->uc_mcontext.regs[29]; lr = (uintptr_t)uc->uc_mcontext.regs[30];
#endif
	uintptr_t a = (uintptr_t)si->si_addr;
	if (memory_fault(a, pc, sp, fp, 0, 1)) _exit(101);
	/* a fault near or inside the current frame (just below sp, or between sp and fp on a large frame) is stack overflow */
	if (a + 65536 < sp || (a > fp && a > sp + 65536) || a >= uw_main_fp) {
		uw_signal_ctx = 0;
		atomic_xchg_int(&uw_segv_active, 0);
		sigaction(sig, sig == SIGSEGV ? &uw_old_segv : &uw_old_bus, NULL);
		return;
	}
	uw_overflow(pc, sp, fp, lr, a, 0, 1);
}
#define UW_HAVE_SEGV 1
#endif
#endif
#endif /* native */

#ifdef PMR_HAS_TRACE
#if !defined(__wasm__) && !defined(PMR_SHARED)
#ifndef _WIN32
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
#endif
/* A program only: the stack limit and the fault handlers, which also diagnose stale pointers with
 * --no-stack-trace. A library leaves its host's signals, alternate stack and stack size alone.
 * On Windows the main thread's stack is set at link time (the driver gives 256 MB with a trace). */
static void exe_signals_init(void) {
#ifdef _WIN32
#ifdef UW_HAVE_VEH
	uw_guarantee();
	AddVectoredExceptionHandler(1, uw_veh);
#endif
#else
	ss_grow_stack();
#ifdef UW_HAVE_SEGV
	uw_cache_path();
	stack_t st; memset(&st, 0, sizeof st);
	st.ss_sp = uw_alt; st.ss_size = sizeof uw_alt;
	sigaltstack(&st, NULL);
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = uw_segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGSEGV);
	sigaddset(&sa.sa_mask, SIGBUS);
	sigaction(SIGSEGV, &sa, &uw_old_segv);
#ifdef __APPLE__
	sigaction(SIGBUS, &sa, &uw_old_bus);  /* the guard page below the stack is a protection fault there */
#endif
#endif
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
	out_final(2, 0);
	ss_header(msg, len, file, line);
	ss_print(file, line);
	plat_exit(101);
}
void rt_panic_begin(const char *file, i64 line) {
	out_final(2, 0);
	if (file && *file) { char n[32]; err_str(file); err_str(":"); err_write(n, (size_t)fmt_i64(line, n)); err_str(": "); }
	err_str("panic: ");
}
void rt_panic_end(const char *file, i64 line) {
	/* out_final already holds out_lock, so flush this thread's line without locking again. */
#ifndef __wasm__
	if (tlen) { temit(tfd, tbuf, tlen); tlen = 0; }
#endif
	err_str("\n"); ss_print(file, line); plat_exit(101);
}
/* #debugger: 1 when a debugger is attached and the trap after this call stops in it. Unattached, it
 * starts one on this process ($POMAR_DEBUGGER, else gdb, else lldb; %d in it is the pid) and waits for it. */
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
static int dbg_attached(void) {
#if defined(_WIN32)
	return IsDebuggerPresent();
#elif defined(__linux__)
	char b[4096]; int fd = open("/proc/self/status", O_RDONLY); if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 0; b[n] = 0;
	char *t = strstr(b, "TracerPid:"); return t && atoi(t + 10) != 0;
#elif defined(__APPLE__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()}; struct kinfo_proc k; size_t sz = sizeof k;
	memset(&k, 0, sizeof k);
	return sysctl(mib, 4, &k, &sz, NULL, 0) == 0 && (k.kp_proc.p_flag & P_TRACED);
#else
	return 0;
#endif
}
i64 rt_debugger(const char *file, i64 line) {
	rt_out_flush();
	char n[32];
	err_str(file); err_str(":"); err_write(n, (size_t)fmt_i64(line, n)); err_str(": #debugger");
	if (dbg_attached()) { err_str("\n"); return 1; }
#if (defined(__linux__) || defined(__APPLE__)) && !defined(__wasm__)
	char cmd[512]; int pid = (int)getpid();
	const char *user = getenv("POMAR_DEBUGGER");
	if (user && *user) {   /* each %d becomes the pid */
		size_t k = 0; char ps[16]; int pl = snprintf(ps, sizeof ps, "%d", pid);
		for (const char *q = user; *q && k + 16 < sizeof cmd; q++)
			if (q[0] == '%' && q[1] == 'd') { memcpy(cmd + k, ps, (size_t)pl); k += (size_t)pl; q++; }
			else cmd[k++] = *q;
		cmd[k] = 0;
	}
	else snprintf(cmd, sizeof cmd, "if command -v gdb >/dev/null; then exec gdb -q -p %d -ex continue; "
		"elif command -v lldb >/dev/null; then exec lldb -p %d -o continue; else exit 127; fi", pid, pid);
#ifdef __linux__
	prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);   /* Yama lets only an ancestor attach otherwise */
#endif
	err_str(": starting a debugger\n");
	pid_t child = fork();
	if (child == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
	if (child > 0) {
		for (;;) {   /* until it attaches, or gives up */
			if (dbg_attached()) return 1;
			int st; if (waitpid(child, &st, WNOHANG) == child) break;
			struct timespec ts = {0, 20 * 1000 * 1000}; nanosleep(&ts, NULL);
		}
	}
	err_str("#debugger: no debugger attached (set POMAR_DEBUGGER, or install gdb or lldb), going on\n");
	return 0;
#else
	err_str(": no debugger attached, going on\n");
	return 0;
#endif
}
void rt_panic_bounds(i64 i, i64 len, const char *file, i64 line) {
	char b[128]; int n = 0;
	memcpy(b, "index ", 6); n = 6;
	n += fmt_i64(i, b + n);
	memcpy(b + n, " out of range for length ", 25); n += 25;
	n += fmt_i64(len, b + n);
	rt_panic(b, n, file, line);
}
void rt_panic_key(const char *file, i64 line) { rt_panic("key not in Map", 14, file, line); }
void rt_panic_key_dup(const char *file, i64 line) { rt_panic("key already in Map", 18, file, line); }
void rt_panic_map_full(const char *file, i64 line) {
	static const char why[] = "Map full: mut map.put(mut allocator, key, value) grows it";
	rt_panic(why, (i64)sizeof why - 1, file, line);
}

/* ======================================================================
 * Containers: maps, clone and strings, and the debug records of
 * the pointers stored into arenas and heaps
 * ====================================================================== */
#include "memory_debug.h"   /* pointer-store records: a read through a pointer into freed memory panics */

/* ---- maps: open addressing, keys of plain types or Str ---- */
/* every field is 8 bytes on every target: the code generator reads them by offset */
typedef struct {
	u64 keys, vals, used;     /* pointers; used: 0 empty, 1 full, 2 deleted */
	i64 len, cap, slots;
	i64 ksize, vsize, kstr;
	u64 ktab;                 /* the key's table when it is compared part by part, else 0 */
	i64 dead;                 /* deleted slots; the runtime's own, the generated code does not read it */
} RtMap;
#define MKEYS(m) ((u8 *)(uintptr_t)(m)->keys)
#define MVALS(m) ((u8 *)(uintptr_t)(m)->vals)
#define MUSED(m) ((u8 *)(uintptr_t)(m)->used)
/* a Str in memory: an 8-byte pointer and an 8-byte length */
static const u8 *str_ptr8(const u8 *s) { u64 p; memcpy(&p, s, 8); return (const u8 *)(uintptr_t)p; }
static i64 str_len8(const u8 *s) { i64 n; memcpy(&n, s + 8, 8); return n; }
/* n bytes are the same; an empty Str may hold a null pointer, which memcmp must not get */
static int bytes_eq(const u8 *a, const u8 *b, i64 n) { return n <= 0 || memcmp(a, b, (size_t)n) == 0; }

/* the key hash, wyhash's shape: 16 bytes a step through a 64x64->128 multiply, seeded so parts chain */
#define HK0 0x2d358dccaa6c78a5ull
#define HK1 0x8bb84b93962eacc9ull
#define HK2 0x4b33a62ed433d4a3ull
static u64 hash_mix(u64 a, u64 b) { u64 hi, lo = mul128(a, b, &hi); return lo ^ hi; }
static u64 hash_rd64(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }
static u64 hash_rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 hash_bytes(const u8 *p, i64 n, u64 seed) {
	seed ^= hash_mix(seed ^ HK0, HK1);
	u64 a, b;
	if (n <= 16) {
		if (n >= 4) {   /* two overlapping reads from each end cover 4..16 bytes */
			i64 q = (n >> 3) << 2;
			a = (hash_rd32(p) << 32) | hash_rd32(p + q);
			b = (hash_rd32(p + n - 4) << 32) | hash_rd32(p + n - 4 - q);
		} else if (n > 0) { a = ((u64)p[0] << 16) | ((u64)p[n >> 1] << 8) | p[n - 1]; b = 0; }
		else a = b = 0;
	} else {
		i64 i = n;
		for (; i > 16; i -= 16, p += 16) seed = hash_mix(hash_rd64(p) ^ HK1, hash_rd64(p + 8) ^ seed);
		a = hash_rd64(p + i - 16); b = hash_rd64(p + i - 8);   /* the last 16 bytes, some read twice */
	}
	u64 hi, lo = mul128(a ^ HK1, b ^ seed, &hi);
	return hash_mix(lo ^ HK0 ^ (u64)n, hi ^ HK1);
}
/* a word folded into the hash so far: a tag, a flag, the value from op::hash */
static u64 hash_word(u64 h, u64 v) { return hash_mix(h ^ HK2, v ^ HK1); }
/* A key that holds text, a payload or padding is compared part by part, by a table of u32 words the compiler
   writes, one node per type, nodes referring to each other by word index:
     1 Str or String   2 bytes n   3 struct n (offset node)*n   4 enum poff n (tag node)*n (poff's top bit: the tag is
     one byte; a variant with no node has no payload)   5 Maybe poff node (a one-byte tag)   6 [N]T n es elem
     7 call slot: a part with an op::eq implementation; words slot.. hold the 8-byte addresses of its keq(a, b) and kh(x) */
#define KT_BYTE_TAG 0x80000000u
static u32 kt_rd(const u8 *tab, u32 w) { u32 v; memcpy(&v, tab + (size_t)w * 4, 4); return v; }
static u32 kt_tag(const u8 *tab, u32 nd, const u8 *p) {
	u32 tag; if (kt_rd(tab, nd + 1) & KT_BYTE_TAG) tag = *p; else memcpy(&tag, p, 4); return tag;
}
/* the node of the payload that tag selects, or 0 for none: node 0 is the root, never a payload */
static u32 kt_variant(const u8 *tab, u32 nd, u32 tag) {
	u32 n = kt_rd(tab, nd + 2);
	for (u32 k = 0; k < n; k++) if (kt_rd(tab, nd + 3 + 2 * k) == tag) return kt_rd(tab, nd + 4 + 2 * k);
	return 0;
}
typedef i64 (*KtEq)(const u8 *a, const u8 *b);
typedef u64 (*KtHash)(const u8 *x);
static void *kt_fn(const u8 *tab, u32 nd, int second) {
	u64 a; memcpy(&a, tab + (size_t)kt_rd(tab, nd + 1) * 4 + (second ? 8 : 0), 8); return (void *)(uintptr_t)a;
}
static u64 kt_hash(u64 h, const u8 *p, const u8 *tab, u32 nd) {
	switch (kt_rd(tab, nd)) {
	case 1: return hash_bytes(str_ptr8(p), str_len8(p), h);   /* the length goes in with the bytes */
	case 2: return hash_bytes(p, kt_rd(tab, nd + 1), h);
	case 3: {
		u32 n = kt_rd(tab, nd + 1);
		for (u32 k = 0; k < n; k++) h = kt_hash(h, p + kt_rd(tab, nd + 2 + 2 * k), tab, kt_rd(tab, nd + 3 + 2 * k));
		return h;
	}
	case 4: {
		u32 tag = kt_tag(tab, nd, p), vn = kt_variant(tab, nd, tag);
		h = hash_word(h, tag);
		return vn ? kt_hash(h, p + (kt_rd(tab, nd + 1) & ~KT_BYTE_TAG), tab, vn) : h;
	}
	case 5: h = hash_word(h, *p); return *p ? kt_hash(h, p + kt_rd(tab, nd + 1), tab, kt_rd(tab, nd + 2)) : h;
	case 6: {
		u32 n = kt_rd(tab, nd + 1), es = kt_rd(tab, nd + 2);
		for (u32 i = 0; i < n; i++) h = kt_hash(h, p + (size_t)i * es, tab, kt_rd(tab, nd + 3));
		return h;
	}
	case 7: return hash_word(h, ((KtHash)kt_fn(tab, nd, 1))(p));
	}
	return h;
}
static int kt_eq(const u8 *a, const u8 *b, const u8 *tab, u32 nd) {
	switch (kt_rd(tab, nd)) {
	case 1: { i64 n = str_len8(a); return n == str_len8(b) && bytes_eq(str_ptr8(a), str_ptr8(b), n); }
	case 2: { u32 len = kt_rd(tab, nd + 1); return !len || memcmp(a, b, len) == 0; }
	case 3: {
		u32 n = kt_rd(tab, nd + 1);
		for (u32 k = 0; k < n; k++) { u32 off = kt_rd(tab, nd + 2 + 2 * k); if (!kt_eq(a + off, b + off, tab, kt_rd(tab, nd + 3 + 2 * k))) return 0; }
		return 1;
	}
	case 4: {
		u32 tag = kt_tag(tab, nd, a), vn = kt_variant(tab, nd, tag), poff = kt_rd(tab, nd + 1) & ~KT_BYTE_TAG;
		return tag == kt_tag(tab, nd, b) && (!vn || kt_eq(a + poff, b + poff, tab, vn));
	}
	case 5: return *a == *b && (!*a || kt_eq(a + kt_rd(tab, nd + 1), b + kt_rd(tab, nd + 1), tab, kt_rd(tab, nd + 2)));
	case 6: {
		u32 n = kt_rd(tab, nd + 1), es = kt_rd(tab, nd + 2);
		for (u32 i = 0; i < n; i++) if (!kt_eq(a + (size_t)i * es, b + (size_t)i * es, tab, kt_rd(tab, nd + 3))) return 0;
		return 1;
	}
	case 7: return ((KtEq)kt_fn(tab, nd, 0))(a, b) != 0;
	}
	return 1;
}
/* one key, one hash: every operation computes it once and probes with it */
static u64 key_hash(RtMap *m, const u8 *k) {
	if (m->kstr) return hash_bytes(str_ptr8(k), str_len8(k), 0);
	if (m->ktab) return kt_hash(0, k, (const u8 *)(uintptr_t)m->ktab, 0);
	return hash_bytes(k, m->ksize, 0);
}
static int key_eq(RtMap *m, const u8 *a, const u8 *b) {
	if (m->kstr) {
		i64 na = str_len8(a), nb = str_len8(b);
		return na == nb && bytes_eq(str_ptr8(a), str_ptr8(b), na);
	}
	if (m->ktab) return kt_eq(a, b, (const u8 *)(uintptr_t)m->ktab, 0);
	return !m->ksize || memcmp(a, b, (size_t)m->ksize) == 0;
}
/* k's slot, or -1; *open is the first slot on k's path that holds no key, where an insert puts it */
static i64 map_probe(RtMap *m, const u8 *k, u64 h, i64 *open) {
	u64 mask = (u64)m->slots - 1, i = h & mask;
	*open = -1;
	for (i64 probes = 0; probes < m->slots; probes++, i = (i + 1) & mask) {
		u8 u = MUSED(m)[i];
		if (u == 1) { if (key_eq(m, MKEYS(m) + i * m->ksize, k)) return (i64)i; continue; }
		if (*open < 0) *open = (i64)i;
		if (u == 0) return -1;
	}
	return -1;
}
/* k into the slot an insert picked: a new entry */
static i64 map_place(RtMap *m, const u8 *k, i64 at, i64 *fresh) {
	if (MUSED(m)[at] == 2) m->dead--;
	MUSED(m)[at] = 1;
	if (m->ksize > 0) memcpy(MKEYS(m) + at * m->ksize, k, (size_t)m->ksize);
	m->len++;
	*fresh = 1;
	return at;
}
/* the first empty slot on hash h's path: a key known not to be there, in tables with no deleted slots */
static i64 map_empty_slot(RtMap *m, u64 h) {
	u64 mask = (u64)m->slots - 1, i = h & mask;
	while (MUSED(m)[i] != 0) i = (i + 1) & mask;
	return (i64)i;
}
static void bytes_swap(u8 *a, u8 *b, i64 n) {
	u8 t[256];
	while (n > 0) {
		size_t k = n < (i64)sizeof t ? (size_t)n : sizeof t;
		memcpy(t, a, k); memcpy(a, b, k); memcpy(b, t, k);
		a += k; b += k; n -= (i64)k;
	}
}
/* Every probe walks over deleted slots, so a Map that keeps removing and adding keys would end up
 * scanning its whole table. Past a quarter of the slots, a new key first puts every entry back on
 * its own path, in place: no deleted slot is left, and entries move, as they do when a Map grows. */
static int map_crowded(RtMap *m) { return m->dead > m->slots / 4; }
static void map_rehash(RtMap *m, const char *file, i64 line) {
	u8 *used = MUSED(m); u64 mask = (u64)m->slots - 1;
	u8 *vals = MVALS(m); i64 vbytes = m->slots * (m->vsize ? m->vsize : 1);
	memory_poison_targets(vals, vals + vbytes, (uintptr_t)&m->vals, "rehashed and moved", file, line);
	for (i64 i = 0; i < m->slots; i++) used[i] = used[i] == 1 ? 3 : 0;   /* 3: an entry not placed yet */
	for (i64 i = 0; i < m->slots; i++) {
		while (used[i] == 3) {
			u64 j = key_hash(m, MKEYS(m) + i * m->ksize) & mask;
			while (used[j] == 1) j = (j + 1) & mask;
			if (j == (u64)i) { used[i] = 1; break; }
			/* its slot is free, or holds an entry that has to move too: that one comes here and is placed next */
			int waiting = used[j] == 3;
			bytes_swap(MKEYS(m) + i * m->ksize, MKEYS(m) + j * m->ksize, m->ksize);
			memory_swap_places(MKEYS(m) + i * m->ksize, MKEYS(m) + j * m->ksize, m->ksize);
			bytes_swap(MVALS(m) + i * m->vsize, MVALS(m) + j * m->vsize, m->vsize);
			memory_swap_places(MVALS(m) + i * m->vsize, MVALS(m) + j * m->vsize, m->vsize);
			used[j] = 1;
			if (!waiting) used[i] = 0;
		}
	}
	m->dead = 0;
}
i64 rt_map_find(RtMap *m, const u8 *k) { i64 open; return map_probe(m, k, key_hash(m, k), &open); }
/* slot for k; *fresh is 1 when the key was not there */
i64 rt_map_insert(RtMap *m, const u8 *k, i64 *fresh, const char *file, i64 line) {
	u64 h = key_hash(m, k);
	i64 open, f = map_probe(m, k, h, &open);
	if (f >= 0) { *fresh = 0; return f; }
	if (m->len >= m->cap) rt_panic_map_full(file, line);
	if (map_crowded(m)) { map_rehash(m, file, line); open = map_empty_slot(m, h); }
	return map_place(m, k, open, fresh);
}
/* the slot for k, or -1 when k is new and the Map is full */
i64 rt_map_try_insert(RtMap *m, const u8 *k, i64 *fresh) {
	u64 h = key_hash(m, k);
	i64 open, f = map_probe(m, k, h, &open);
	if (f >= 0) { *fresh = 0; return f; }
	if (m->len >= m->cap) return -1;
	if (map_crowded(m)) { map_rehash(m, "map", 0); open = map_empty_slot(m, h); }
	return map_place(m, k, open, fresh);
}
i64 rt_map_remove(RtMap *m, const u8 *k) {
	i64 f = rt_map_find(m, k);
	if (f < 0) return -1;
	u8 *used = MUSED(m); u64 mask = (u64)m->slots - 1;
	if (used[((u64)f + 1) & mask] == 0) {
		/* the end of its run: no path goes on past it, nor past the deleted slots right before it */
		used[f] = 0;
		for (u64 i = ((u64)f - 1) & mask; used[i] == 2; i = (i - 1) & mask) { used[i] = 0; m->dead--; }
	} else { used[f] = 2; m->dead++; }
	m->len--;
	return f;
}
void rt_map_clear(RtMap *m) { memset(MUSED(m), 0, (size_t)m->slots); m->len = 0; m->dead = 0; }

/* ---- clone(x): deep copy of what a value holds memory for ----
   The compiler passes a table describing the type as u32 words, one node per type,
   nodes refer to each other by word index (so recursive types are fine):
     1 Str   2 String   3 Array es elem align   4 Map key vsize val
     5 struct n (offset node)*n   6 union poff n (tag node)*n (poff's top bit: the tag is one byte)   7 Maybe poff node (a one-byte tag)
     8 [N]T n es elem   9 a borrowed pointer or slice buffer, kept and recorded in native debug builds
   elem/val/node are DC_NONE when that part holds no memory. The explicit
   allocator is scoped to this recursive walk; pointer views are copied unchanged. */
#define DC_NONE 0xFFFFFFFFu
static TLS RtAllocator *dc_allocator;
static TLS const char *dc_file;
static TLS i64 dc_line;
static u32 dc_rd(const u8 *tab, u32 w) { u32 v; memcpy(&v, tab + (size_t)w * 4, 4); return v; }
static u8 *dc_dup(u64 src, i64 keep, i64 size, i64 align) {
	u8 *d = rt_alloc_in(dc_allocator, size, align, dc_file, dc_line);
	if (keep > 0) memcpy(d, (const void *)(uintptr_t)src, (size_t)keep); return d;
}
/* a buffer of the copy goes into its header: a debug build records the store, as compiled code does for a
 * push or a set, so the pointer is poisoned when the copy's memory dies */
static void dc_put8(u8 *p, u64 v) {
	memcpy(p, &v, 8);
#if !defined(PMR_RELEASE) && !defined(__wasm__)
	rt_record_pointer_store(p, (const void *)(uintptr_t)v, dc_file, dc_line);
#endif
}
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
		int arr = dc_rd(tab, nd) == 3;
		i64 es = arr ? (i64)dc_rd(tab, nd + 1) : 1, al = arr ? (i64)dc_rd(tab, nd + 3) : 1;
		u8 *d = dc_dup(ptr, len * es, cap * es, al);
		dc_put8(p, (u64)(uintptr_t)d);
		if (arr && dc_rd(tab, nd + 2) != DC_NONE) for (i64 i = 0; i < len; i++) dc_fix(d + i * es, tab, dc_rd(tab, nd + 2));
		break;
	}
	case 4: {
		u64 mp; memcpy(&mp, p, 8);
		if (!mp) break;
		RtMap *o = (RtMap *)(uintptr_t)mp;
		RtMap *m = (RtMap *)dc_dup(mp, (i64)sizeof(RtMap), (i64)sizeof(RtMap), 8);
		i64 vs = o->vsize ? o->vsize : 1;
		/* the tables' addresses are the Map's own, unrecorded as in rt_map_new_in */
		m->keys = (u64)(uintptr_t)dc_dup(o->keys, o->slots * o->ksize, o->slots * o->ksize, 8);
		m->vals = (u64)(uintptr_t)dc_dup(o->vals, o->slots * vs, o->slots * vs, 8);
		m->used = (u64)(uintptr_t)dc_dup(o->used, o->slots, o->slots, 1);
		u32 kn = dc_rd(tab, nd + 1), vn = dc_rd(tab, nd + 3);
		for (i64 i = 0; i < m->slots; i++) {
			if (MUSED(m)[i] != 1) continue;
			if (kn != DC_NONE) dc_fix(MKEYS(m) + i * m->ksize, tab, kn);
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
		if (poff & 0x80000000u) { tag = *(const u8 *)p; poff &= 0x7FFFFFFFu; } else memcpy(&tag, p, 4);
		for (u32 k = 0; k < n; k++) if (dc_rd(tab, nd + 3 + 2 * k) == tag) { dc_fix(p + poff, tab, dc_rd(tab, nd + 4 + 2 * k)); break; }
		break;
	}
	case 7: {
		if (*(const u8 *)p) dc_fix(p + dc_rd(tab, nd + 1), tab, dc_rd(tab, nd + 2));
		break;
	}
	case 8: {
		u32 n = dc_rd(tab, nd + 1), es = dc_rd(tab, nd + 2), e = dc_rd(tab, nd + 3);
		for (u32 i = 0; i < n; i++) dc_fix(p + (size_t)i * es, tab, e);
		break;
	}
	case 9: {
#if !defined(PMR_RELEASE) && !defined(__wasm__)
		u64 value; memcpy(&value, p, sizeof value);
		rt_record_pointer_store(p, (const void *)(uintptr_t)value, dc_file, dc_line);
#endif
		break;
	}
	}
}

#include "memory_containers.h"   /* the Allocator calls compiled containers make */

/* ---- strings ---- */
i64 rt_str_find(const u8 *h, i64 hn, const u8 *n, i64 nn) {
	if (nn == 0) return 0;
	for (i64 i = 0; i + nn <= hn; i++) if (h[i] == n[0] && memcmp(h + i, n, (size_t)nn) == 0) return i;
	return -1;
}
i64 rt_str_eq(const u8 *a, i64 an, const u8 *b, i64 bn) { return an == bn && bytes_eq(a, b, an); }
/* returns 1 and stores the value when s is a whole integer that fits in an i64 */
i64 rt_parse_int(const u8 *s, i64 n, i64 *out) {
	i64 i = 0, neg = 0;
	u64 v = 0;
	if (n == 0) return 0;
	if (s[0] == '-' || s[0] == '+') { neg = s[0] == '-'; i = 1; }
	if (i >= n) return 0;
	/* the smallest i64's magnitude is one more than the largest's */
	u64 limit = neg ? (u64)1 << 63 : ((u64)1 << 63) - 1;
	for (; i < n; i++) {
		if (s[i] < '0' || s[i] > '9') return 0;
		u64 dg = (u64)(s[i] - '0');
		if (v > (limit - dg) / 10) return 0;
		v = v * 10 + dg;
	}
	*out = neg ? (i64)(0 - v) : (i64)v;
	return 1;
}

/* ======================================================================
 * The OS, for std/os. Files, stdin and sleep are in std/os_unix.pmr, os_wasm.pmr and
 * os_windows.pmr; these few are here because the runtime needs them too.
 * ====================================================================== */
i64 rt_strlen(const u8 *p) { return (i64)strlen((const char *)p); }
double rt_now(void) { return plat_now(); }
i64 rt_now_ns(void) { return plat_now_ns(); }   /* std/time: the same clock in whole nanoseconds */
void rt_exit(i64 code) { out_final(1, 0); memory_report(); plat_exit((int)code); }
#if !defined(__wasm__) && !defined(_WIN32)
/* for std/os_unix.pmr: struct stat's layout differs by OS and by arch, so C reads it */
i64 rt_file_stat(const u8 *path, i64 *size, double *mtime, i64 *is_dir) {
	struct stat st;
	if (stat((const char *)path, &st) != 0) return 0;
	*size = st.st_size;
	*is_dir = S_ISDIR(st.st_mode) != 0;
#ifdef __APPLE__
	*mtime = (double)st.st_mtimespec.tv_sec + st.st_mtimespec.tv_nsec / 1e9;
#else
	*mtime = (double)st.st_mtim.tv_sec + st.st_mtim.tv_nsec / 1e9;
#endif
	return 1;
}
/* 1 when path is a folder afterwards: made now with perm (masked by the umask), or there already */
i64 rt_make_dir(const u8 *path, i64 perm) {
	struct stat st;
	if (mkdir((const char *)path, (mode_t)(perm & 07777)) == 0) return 1;
	return stat((const char *)path, &st) == 0 && S_ISDIR(st.st_mode);
}
/* for the streaming File: mode 0 read, 1 create or truncate, 2 append, 3 create only when nothing is there
   (-2 when something is); flag values differ by OS. perm is for a file it makes, masked by the umask */
i64 rt_file_open(const u8 *path, i64 mode, i64 perm) {
	int flags = mode == 0 ? O_RDONLY : mode == 1 ? (O_WRONLY | O_CREAT | O_TRUNC) : mode == 2 ? (O_WRONLY | O_CREAT | O_APPEND) : (O_WRONLY | O_CREAT | O_EXCL);
	int fd = open((const char *)path, flags | O_CLOEXEC, (mode_t)(perm & 07777));
	return fd < 0 && mode == 3 && errno == EEXIST ? -2 : fd;
}
#endif

#ifndef __wasm__
/* For std/os_unix.pmr and os_windows.pmr: folders, environment, working folder. Paths and names are
 * UTF-8 with a nul. Calls that fill a buffer return the length wanted (retry when it is above cap) or -1. */
#ifdef _WIN32
/* GetFileAttributesExW describes a reparse point itself. Open it for metadata to follow its target. */
i64 rt_win_file_stat(const wchar_t *path, i64 *size, double *mtime, i64 *is_dir) {
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data)) return 0;
	if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
		HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
		if (h == INVALID_HANDLE_VALUE) return 0;
		BY_HANDLE_FILE_INFORMATION target;
		BOOL ok = GetFileInformationByHandle(h, &target);
		CloseHandle(h);
		if (!ok) return 0;
		data.dwFileAttributes = target.dwFileAttributes;
		data.ftLastWriteTime = target.ftLastWriteTime;
		data.nFileSizeHigh = target.nFileSizeHigh;
		data.nFileSizeLow = target.nFileSizeLow;
	}
	u64 ticks = ((u64)data.ftLastWriteTime.dwHighDateTime << 32) | data.ftLastWriteTime.dwLowDateTime;
	*mtime = (double)ticks / 10000000.0 - 11644473600.0; /* 100 ns since 1601 to seconds since 1970 */
	*size = (i64)(((u64)data.nFileSizeHigh << 32) | data.nFileSizeLow);
	*is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	return 1;
}
static int rt_wide(const u8 *s, wchar_t *w, int wn) { return MultiByteToWideChar(CP_UTF8, 0, (const char *)s, -1, w, wn); }
static i64 rt_narrow(const wchar_t *w, u8 *buf, i64 cap) {   /* the UTF-8 length of w; copied with a nul when it fits */
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
	if (n <= 0) return -1;
	if (n <= cap) WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)buf, (int)cap, 0, 0);
	return n - 1;
}
#define RT_WPATH(var, path) wchar_t var[4096]; if (rt_wide(path, var, 4096) <= 0) return -1
#else
#include <dirent.h>
#endif
/* 0 missing, 1 file, 2 folder, 3 other; follow = 0 looks at a link itself (never 2 for a link) */
i64 rt_path_kind(const u8 *path, i64 follow) {
#ifdef _WIN32
	RT_WPATH(w, path);
	DWORD a = GetFileAttributesW(w);
	if (a == INVALID_FILE_ATTRIBUTES) return 0;
	if (!follow && (a & FILE_ATTRIBUTE_REPARSE_POINT)) return 3;
	return (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
#else
	struct stat st;
	if ((follow ? stat((const char *)path, &st) : lstat((const char *)path, &st)) != 0) return 0;
	return S_ISDIR(st.st_mode) ? 2 : S_ISREG(st.st_mode) ? 1 : 3;
#endif
}
/* the entries of a folder, minus . and .., as repeated: 'd' or 'f', the name, a nul. A link is an 'f'. */
i64 rt_list_dir(const u8 *path, u8 *buf, i64 cap) {
	i64 need = 0;
#ifdef _WIN32
	wchar_t pat[4100]; int n = rt_wide(path, pat, 4096);
	if (n <= 0) return -1;
	if (n > 1 && pat[n - 2] != L'\\' && pat[n - 2] != L'/') pat[n++ - 1] = L'\\';
	pat[n - 1] = L'*'; pat[n] = 0;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE) return -1;
	do {
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
		u8 tmp[1024]; i64 len = rt_narrow(fd.cFileName, tmp, 1024);
		if (len < 0 || len >= 1024) continue;
		if (need + len + 2 <= cap) {
			buf[need] = ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) ? 'd' : 'f';
			memcpy(buf + need + 1, tmp, (size_t)len + 1);
		}
		need += len + 2;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
#else
	int fd = open((const char *)path, O_RDONLY | O_DIRECTORY);
	if (fd < 0) return -1;
	u8 entries[16384];
#ifdef __APPLE__
	off_t base = 0;
#endif
	for (;;) {
#ifdef __linux__
		long n = syscall(SYS_getdents64, fd, entries, sizeof entries);
#elif defined(__APPLE__)
		/* getdirentries is not linkable with 64-bit inodes; this is the call libc's readdir makes */
		extern ssize_t __getdirentries64(int, void *, size_t, off_t *);
		ssize_t n = __getdirentries64(fd, entries, sizeof entries, &base);
#else
		long n = -1;
#endif
		if (n < 0) { if (errno == EINTR) continue; close(fd); return -1; }
		if (!n) break;
		size_t off = 0;
		while (off < (size_t)n) {
#ifdef __linux__
			struct KernelDirent { u64 ino; i64 offset; unsigned short reclen; u8 type; char name[]; };
			struct KernelDirent *e = (void *)(entries + off); size_t reclen = e->reclen; const char *name = e->name; int type = e->type;
#elif defined(__APPLE__)
			struct dirent *e = (void *)(entries + off); size_t reclen = e->d_reclen; const char *name = e->d_name; int type = e->d_type;
#else
			size_t reclen = 0; const char *name = ""; int type = 0;
#endif
			if (!reclen || reclen > (size_t)n - off) { close(fd); return -1; } off += reclen;
			if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
			size_t len = strlen(name); int dir = type == DT_DIR;
			if (type == DT_UNKNOWN) { struct stat st; dir = fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode); }
			if (need + (i64)len + 2 <= cap) { buf[need] = dir ? 'd' : 'f'; memcpy(buf + need + 1, name, len + 1); } need += (i64)len + 2;
		}
	}
	close(fd);
#endif
	return need;
}
i64 rt_rename(const u8 *from, const u8 *to) {
#ifdef _WIN32
	RT_WPATH(a, from); RT_WPATH(b, to);
	return MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING) ? 1 : 0;
#else
	return rename((const char *)from, (const char *)to) == 0;
#endif
}
i64 rt_remove_dir(const u8 *path) {
#ifdef _WIN32
	RT_WPATH(w, path);
	return RemoveDirectoryW(w) ? 1 : 0;
#else
	return rmdir((const char *)path) == 0;
#endif
}
/* Permissions and links. The permission bits of path (its mode & 07777, a link followed), or -1. Windows
   has only read-only: 0444 or 0666, plus 0111 for a folder. */
i64 rt_file_mode(const u8 *path) {
#ifdef _WIN32
	RT_WPATH(w, path);
	DWORD a = GetFileAttributesW(w);
	if (a == INVALID_FILE_ATTRIBUTES) return -1;
	return ((a & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666) | ((a & FILE_ATTRIBUTE_DIRECTORY) ? 0111 : 0);
#else
	struct stat st;
	if (stat((const char *)path, &st) != 0) return -1;
	return st.st_mode & 07777;
#endif
}
/* 1 when done; on Windows only the owner's write bit counts: without it the file is read-only */
i64 rt_chmod(const u8 *path, i64 mode) {
#ifdef _WIN32
	RT_WPATH(w, path);
	DWORD a = GetFileAttributesW(w);
	if (a == INVALID_FILE_ATTRIBUTES) return 0;
	a = (mode & 0200) ? (a & ~(DWORD)FILE_ATTRIBUTE_READONLY) : (a | FILE_ATTRIBUTE_READONLY);
	return SetFileAttributesW(w, a) ? 1 : 0;
#else
	return chmod((const char *)path, (mode_t)mode) == 0;
#endif
}
/* 1 when path is a symbolic link itself (on Windows any reparse point: links and junctions) */
i64 rt_is_link(const u8 *path) {
#ifdef _WIN32
	RT_WPATH(w, path);
	DWORD a = GetFileAttributesW(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
	struct stat st;
	return lstat((const char *)path, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}
/* where the link at path points, as written in it: its length (retry when above cap), or -1. On Windows also a junction. */
i64 rt_read_link(const u8 *path, u8 *buf, i64 cap) {
#ifdef _WIN32
	RT_WPATH(w, path);
	HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
		FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, 0);
	if (h == INVALID_HANDLE_VALUE) return -1;
	DWORD rb[16384 / 4], got = 0;   /* MAXIMUM_REPARSE_DATA_BUFFER_SIZE */
	BOOL ok = DeviceIoControl(h, 0x000900A8 /* FSCTL_GET_REPARSE_POINT */, 0, 0, rb, sizeof rb, &got, 0);
	CloseHandle(h);
	if (!ok || got < 16) return -1;
	/* REPARSE_DATA_BUFFER: tag, sizes, then substitute and print name offset/length in bytes, then the names */
	const u8 *r = (const u8 *)rb, *names;
	const USHORT *f = (const USHORT *)(r + 8);
	if (rb[0] == 0xA000000C) names = r + 20;        /* IO_REPARSE_TAG_SYMLINK: a flags word before the names */
	else if (rb[0] == 0xA0000003) names = r + 16;   /* IO_REPARSE_TAG_MOUNT_POINT, a junction */
	else return -1;
	USHORT off = f[2], len = f[3];
	if (len == 0) { off = f[0]; len = f[1]; }   /* no print name: the NT path, \??\C:\... */
	if (names + off + len > r + got) return -1;
	const wchar_t *t = (const wchar_t *)(names + off);
	int tn = len / 2;
	if (tn >= 4 && t[0] == L'\\' && t[1] == L'?' && t[2] == L'?' && t[3] == L'\\') { t += 4; tn -= 4; }
	if (tn == 0) return 0;
	int n = WideCharToMultiByte(CP_UTF8, 0, t, tn, 0, 0, 0, 0);
	if (n <= 0) return -1;
	if (n <= cap) WideCharToMultiByte(CP_UTF8, 0, t, tn, (char *)buf, (int)cap, 0, 0);
	return n;
#else
	ssize_t n = readlink((const char *)path, (char *)buf, (size_t)cap);
	return n < 0 ? -1 : n == cap ? cap + 1 : n;   /* readlink truncates silently: a full buffer may be cut */
#endif
}
/* 1 when a link at link pointing to target was made. Windows needs developer mode or the right to make links. */
i64 rt_symlink(const u8 *target, const u8 *link) {
#ifdef _WIN32
	RT_WPATH(t, target); RT_WPATH(l, link);
	DWORD a = GetFileAttributesW(t);
	DWORD fl = 0x2;   /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */
	if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) fl |= 0x1;   /* SYMBOLIC_LINK_FLAG_DIRECTORY */
	return CreateSymbolicLinkW(l, t, fl) ? 1 : 0;
#else
	return symlink((const char *)target, (const char *)link) == 0;
#endif
}
/* 1 when the descriptor's data reached the disk */
i64 rt_fsync(i64 fd) {
#ifdef _WIN32
	return _commit((int)fd) == 0;
#else
	return fsync((int)fd) == 0;
#endif
}
i64 rt_chdir(const u8 *path) {
#ifdef _WIN32
	RT_WPATH(w, path);
	return SetCurrentDirectoryW(w) ? 1 : 0;
#else
	return chdir((const char *)path) == 0;
#endif
}
i64 rt_getcwd(u8 *buf, i64 cap) {
#ifdef _WIN32
	wchar_t w[4096];
	DWORD n = GetCurrentDirectoryW(4096, w);
	if (n == 0 || n >= 4096) return -1;
	return rt_narrow(w, buf, cap);
#else
	char tmp[4096];
	if (!getcwd(tmp, sizeof tmp)) return -1;
	i64 n = (i64)strlen(tmp);
	if (n + 1 <= cap) memcpy(buf, tmp, (size_t)n + 1);
	return n;
#endif
}
/* the running program's own file, absolute: its length (retry when not below cap), or -1 */
i64 rt_executable(u8 *buf, i64 cap) {
#ifdef _WIN32
	wchar_t w[32768];
	DWORD n = GetModuleFileNameW(0, w, 32768);
	if (n == 0 || n >= 32768) return -1;
	return rt_narrow(w, buf, cap);
#else
	char tmp[4096];
#ifdef __APPLE__
	char raw[4096]; uint32_t sz = sizeof raw;
	if (_NSGetExecutablePath(raw, &sz) != 0 || !realpath(raw, tmp)) return -1;   /* raw may be relative or go through links */
	i64 n = (i64)strlen(tmp);
#else
	ssize_t r = readlink("/proc/self/exe", tmp, sizeof tmp - 1);
	if (r < 0 || r >= (ssize_t)sizeof tmp - 1) return -1;
	i64 n = r; tmp[n] = 0;
#endif
	if (n + 1 <= cap) memcpy(buf, tmp, (size_t)n + 1);
	return n;
#endif
}
#ifndef _WIN32
#ifdef __APPLE__
#include <crt_externs.h>
#endif
/* the environment as execve takes it, for std/process_unix.pmr: environ is a variable, which extern cannot name */
char **rt_environ(void) {
#ifdef __APPLE__
	return *_NSGetEnviron();
#else
	extern char **environ;
	return environ;
#endif
}
/* signal and waitpid as shims, because stdlib.h on macOS declares them and a pmr extern of the
   same name with other types would not compile through the C compiler (--release) */
void rt_ignore_sigpipe(void) { signal(SIGPIPE, SIG_IGN); }
i64 rt_waitpid(i64 pid, int *status, i64 options) { return waitpid((pid_t)pid, status, (int)options); }
/* a pipe with both ends close-on-exec, for macOS where pipe2 is missing: fcntl is variadic, and a pmr
   extern with a fixed prototype passes its third argument where Apple's arm64 ABI does not look */
i64 rt_pipe_cloexec(int *fds) {
	if (pipe(fds) != 0) return -1;
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	return 0;
}
#endif
/* -1 when the variable is not set */
i64 rt_getenv(const u8 *name, u8 *buf, i64 cap) {
#ifdef _WIN32
	RT_WPATH(wn, name);
	wchar_t w[32768];
	DWORD n = GetEnvironmentVariableW(wn, w, 32768);
	if (n == 0 || n >= 32768) return -1;   /* an empty value counts as unset on Windows */
	return rt_narrow(w, buf, cap);
#else
	const char *v = getenv((const char *)name);
	if (!v) return -1;
	i64 n = (i64)strlen(v);
	if (n + 1 <= cap) memcpy(buf, v, (size_t)n + 1);
	return n;
#endif
}
i64 rt_setenv(const u8 *name, const u8 *value) {
#ifdef _WIN32
	RT_WPATH(wn, name); RT_WPATH(wv, value);
	return SetEnvironmentVariableW(wn, wv) ? 1 : 0;
#else
	return setenv((const char *)name, (const char *)value, 1) == 0;
#endif
}
i64 rt_temp_dir(u8 *buf, i64 cap) {
#ifdef _WIN32
	wchar_t w[4096];
	DWORD n = GetTempPathW(4096, w);
	if (n == 0 || n >= 4096) return -1;
	if (n > 3 && (w[n - 1] == L'\\' || w[n - 1] == L'/')) w[n - 1] = 0;   /* no trailing slash, except for C:\ */
	return rt_narrow(w, buf, cap);
#else
	const char *v = getenv("TMPDIR");
#ifdef __ANDROID__
	if (!v || !*v) v = "/data/local/tmp";   /* Android has no /tmp: adb shell's TMPDIR is this, and an app sets its cache folder */
#else
	if (!v || !*v) v = "/tmp";
#endif
	i64 n = (i64)strlen(v);
	while (n > 1 && v[n - 1] == '/') n--;   /* macOS's TMPDIR ends in a slash */
	if (n + 1 <= cap) { memcpy(buf, v, (size_t)n); buf[n] = 0; }
	return n;
#endif
}
#endif

void rt_str_trim(u8 *s) {
	const u8 *p = str_ptr8(s); i64 n = str_len8(s);
	/* ASCII whitespace: space, \t \n \v \f \r */
	while (n > 0 && (p[0] == ' ' || (p[0] >= 9 && p[0] <= 13))) { p++; n--; }
	while (n > 0 && (p[n - 1] == ' ' || (p[n - 1] >= 9 && p[n - 1] <= 13))) n--;
	u64 pv = (u64)(uintptr_t)p;
	memcpy(s, &pv, 8); memcpy(s + 8, &n, 8);
}
i64 rt_str_cmp(const u8 *a, const u8 *b) {
	const u8 *pa = str_ptr8(a), *pb = str_ptr8(b); i64 na = str_len8(a), nb = str_len8(b);
	i64 n = na < nb ? na : nb;
	int c = n > 0 ? memcmp(pa, pb, (size_t)n) : 0;
	if (c) return c;
	return na < nb ? -1 : na > nb ? 1 : 0;
}

/* ======================================================================
 * std/web: the frame loop and the input events
 * ====================================================================== */
/* std/web runs the frame loop itself; a browser instead calls pmr_web_frame on every animation frame,
 * which runs the step web::run handed over. */
typedef u8 (*WebStep)(double dt);
/* one event as std/web reads it: kind, three integers, two floats */
typedef struct { int32_t kind, a, b, c; double x, y; } WebEvent;
#ifdef __wasm__
HOST(host_web_detach) i64 host_web_detach(void);
/* The browser writes events at head, the program reads at tail; nothing calls into wasm per
 * event. The host finds the ring through pmr_web_ring and also keeps the canvas size and its
 * devicePixelRatio here. */
#define WEB_RING 256
static struct { u32 head, tail, cap, width, height, pad; double scale; WebEvent ev[WEB_RING]; } web_ring = {0, 0, WEB_RING, 0, 0, 0, 1.0, {{0}}};
__attribute__((export_name("pmr_web_ring"))) void *pmr_web_ring(void) { return &web_ring; }
i64 rt_web_poll(WebEvent *out) {
	if (web_ring.tail == web_ring.head) return 0;
	*out = web_ring.ev[web_ring.tail % WEB_RING];
	web_ring.tail++;
	return 1;
}
i64 rt_web_canvas_w(void) { return web_ring.width; }
i64 rt_web_canvas_h(void) { return web_ring.height; }
double rt_web_scale(void) { return web_ring.scale; }
static WebStep web_step;
/* Whether the page took over the loop: then it calls step on every animation frame. */
i64 rt_web_detach(void *step) {
	web_step = (WebStep)step;
	oflush();
	return host_web_detach();
}
__attribute__((export_name("pmr_web_frame"))) int32_t pmr_web_frame(double dt) { u8 go = web_step ? web_step(dt) : 0; oflush(); return go; }
#else
i64 rt_web_poll(WebEvent *out) { (void)out; return 0; }
i64 rt_web_canvas_w(void) { return 0; }
i64 rt_web_canvas_h(void) { return 0; }
double rt_web_scale(void) { return 1.0; }
i64 rt_web_detach(void *step) { (void)step; return 0; }
#endif

/* ======================================================================
 * std/web: the page's services: the cursor, the title, the clipboard, the theme
 * ====================================================================== */
/* Pasted text waits in the host, under the id its Paste event carries, until the program takes it. */
#ifdef __wasm__
HOST(host_web_set_cursor) void host_web_set_cursor(i64 which);
HOST(host_web_set_title) void host_web_set_title(const u8 *p, i64 n);
HOST(host_web_clipboard_write) void host_web_clipboard_write(const u8 *p, i64 n);
HOST(host_web_prefers_dark) i64 host_web_prefers_dark(void);
HOST(host_web_paste) i64 host_web_paste(i64 id, u8 *dst, i64 cap);
void rt_web_set_cursor(i64 which) { host_web_set_cursor(which); }
void rt_web_set_title(const u8 *p, i64 n) { host_web_set_title(p, n); }
void rt_web_clipboard_write(const u8 *p, i64 n) { host_web_clipboard_write(p, n); }
i64 rt_web_prefers_dark(void) { return host_web_prefers_dark(); }
i64 rt_web_paste(i64 id, u8 *dst, i64 cap) { return host_web_paste(id, dst, cap); }
#else
void rt_web_set_cursor(i64 which) { (void)which; }
void rt_web_set_title(const u8 *p, i64 n) { (void)p; (void)n; }
void rt_web_clipboard_write(const u8 *p, i64 n) { (void)p; (void)n; }
i64 rt_web_prefers_dark(void) { return 0; }
i64 rt_web_paste(i64 id, u8 *dst, i64 cap) { (void)id; (void)dst; (void)cap; return -1; }
#endif

/* ======================================================================
 * std/fetch: natively, a request waits here until finish sends it
 * ====================================================================== */
/* A copy of what fetch::Request.start was given, so the caller may free its memory before finish.
 * Under wasm the page keeps that copy instead (host_fetch_* in rt/wasm/core.mjs). Parts: 0 the method,
 * 1 the url, 2 the headers as "name: value\r\n" lines, 3 the body. */
#ifndef __wasm__
typedef struct { u8 *p[4]; i64 n[4], cap[4]; } FetchCopy;
i64 rt_fetch_open(void) {
	FetchCopy *c = calloc(1, sizeof *c);
	if (!c) rt_panic("fetch: out of memory", 20, "std/fetch", 0);
	return (i64)(uintptr_t)c;
}
void rt_fetch_append(i64 h, i64 part, const u8 *p, i64 n) {
	FetchCopy *c = (FetchCopy *)(uintptr_t)h;
	if (c->n[part] + n > c->cap[part]) {
		i64 cap = c->cap[part] * 2 > c->n[part] + n ? c->cap[part] * 2 : c->n[part] + n;
		u8 *bigger = realloc(c->p[part], (size_t)cap);
		if (!bigger) rt_panic("fetch: out of memory", 20, "std/fetch", 0);
		c->p[part] = bigger; c->cap[part] = cap;
	}
	if (n > 0) memcpy(c->p[part] + c->n[part], p, (size_t)n);
	c->n[part] += n;
}
const u8 *rt_fetch_part(i64 h, i64 part) { const u8 *p = ((FetchCopy *)(uintptr_t)h)->p[part]; return p ? p : (const u8 *)""; }
i64 rt_fetch_part_len(i64 h, i64 part) { return ((FetchCopy *)(uintptr_t)h)->n[part]; }
void rt_fetch_free(i64 h) {
	FetchCopy *c = (FetchCopy *)(uintptr_t)h;
	for (int i = 0; i < 4; i++) free(c->p[i]);
	free(c);
}
#endif

/* ======================================================================
 * Threads and channels, for std/thread
 * ====================================================================== */
/* Spawn reserves its result record during setup. The argument and result are
 * bit copies; all pointed-to storage belongs to allocators supplied by the caller. */
typedef struct RtThread {
	void (*thunk)(struct RtThread *);
	const u8 *tab;      /* reserved ABI field */
	i64 roff;
	i64 slot;
	i64 rec_size;
#ifndef __wasm__
	rt_thread th;
	int detached, finished;   /* under slot_lock: whichever of rt_detach and the worker's end comes second cleans up */
#endif
} RtThread;
typedef char rt_thread_fits[sizeof(RtThread) <= 64 ? 1 : -1];

/* A record has a range of its own, from spawn until the join has read the result out of it
 * (rt_thread_record_free, which the generated code calls after its copy). Then the range waits for the
 * next spawn, so a program holds as many ranges as it has threads at once, however many it starts. */
#ifdef __wasm__
#define THREAD_RECORD_MIN ((i64)4096)       /* linear memory is short: only what the record needs */
#else
#define THREAD_RECORD_MIN ((i64)64 << 10)   /* a range fits nearly any later record; Windows commits up to the cap */
#endif
static u8 *thread_records[RT_MEMORY_MAX];   /* the free ones */
static int thread_record_count;
void *rt_thread_record_new(i64 size, const char *file, i64 line) {
	u8 *p = 0;
	MEMORY_LOCK();
	for (int i = thread_record_count - 1; i >= 0; i--) {
		RtMemory *b = memory_of((uintptr_t)thread_records[i]);
		if (b && (i64)b->cap >= size) { p = b->base; thread_records[i] = thread_records[--thread_record_count]; break; }
	}
#ifndef __wasm__
	/* On native, every 32-bit-shift range has 4 GiB of virtual space: widen an existing free slot
	 * instead of allocating a new rt_memories entry when thread record sizes grow across spawns. */
	if (!p && (u64)size <= ((u64)1 << 32) && thread_record_count > 0) {
		RtMemory *b = memory_of((uintptr_t)thread_records[thread_record_count - 1]);
		if (b && b->cap <= ((size_t)1 << 32)) {
			b->cap = (size_t)size;
			p = b->base;
			thread_record_count--;
		}
	}
#endif
	MEMORY_UNLOCK();
	if (!p) {
		p = rt_memory_range(size < THREAD_RECORD_MIN ? THREAD_RECORD_MIN : size, 0, (const u8 *)"thread metadata", 15, "thread", file, line);
	}
	rt_memory_commit(p, size); memset(p, 0, (size_t)size);
	((RtThread *)p)->rec_size = size;
	return p;
}
void rt_thread_record_free(u8 *rec) {
	if (!rec) return;
	i64 sz = ((RtThread *)rec)->rec_size;
	if (sz > 0) rt_memory_die(rec, rec + sz, "thread", 0);
	MEMORY_LOCK();
	if (thread_record_count < RT_MEMORY_MAX) thread_records[thread_record_count++] = rec;
	MEMORY_UNLOCK();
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
	t->thunk(t);
}
u8 *rt_join(u8 *rec, const char *file, i64 line) { (void)file; (void)line; return rec + ((RtThread *)rec)->roff; }
void rt_detach(u8 *rec) { rt_thread_record_free(rec); }   /* the thread ran to its end inside spawn */
i64 rt_atomic_add(i64 *p, i64 n) { i64 o = *p; *p = o + n; return o; }
i64 rt_atomic_load(const i64 *p) { return *p; }
void rt_atomic_store(i64 *p, i64 v) { *p = v; }
i64 rt_atomic_swap(i64 *p, i64 v) { i64 o = *p; *p = v; return o; }
i64 rt_atomic_cas(i64 *p, i64 expected, i64 v) { if (*p != expected) return 0; *p = v; return 1; }
#else
static rt_mutex slot_lock = RT_MUTEX_INIT;
static u8 slot_busy[MAX_SLOTS];
/* a detached thread that has ended: its slot and record go back. t is not touched after this */
static void thr_reclaim(RtThread *t) {
	int s = (int)t->slot;
	rt_thread_record_free((u8 *)t);
	mu_lock(&slot_lock); slot_busy[s] = 0; mu_unlock(&slot_lock);
	atomic_add_int(&threads_live, -1);
}
static void *thr_main(void *p) {
	RtThread *t = p;
#ifdef PMR_HAS_TRACE
	uw_main_fp = (uintptr_t)__builtin_frame_address(0);   /* a panic's chain ends at the thunk */
#ifdef _WIN32
	uw_stop = (uintptr_t)&thr_main;
#endif
#endif
#ifndef PMR_SHARED   /* a library's threads keep the host's fault handling as it is */
#if defined(UW_HAVE_VEH) || defined(UW_HAVE_SEGV)
	const char *trace_tab; i64 trace_nfn;
	int traced = trace_table(&trace_tab, &trace_nfn);
#endif
#ifdef UW_HAVE_VEH
	if (traced) uw_guarantee();
#endif
#ifdef UW_HAVE_SEGV
	/* the overflow handler runs on a stack of its own, one per thread */
	stack_t st; memset(&st, 0, sizeof st);
	void *alt = traced ? mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
	if (alt != MAP_FAILED) { st.ss_sp = alt; st.ss_size = 65536; sigaltstack(&st, NULL); }
#endif
#endif
	memory_thread_begin((int)t->slot, (uintptr_t)__builtin_frame_address(0));
	t->thunk(t);
	memory_thread_end();
	tflush();
#if defined(UW_HAVE_SEGV) && !defined(PMR_SHARED)
	if (alt != MAP_FAILED) { st.ss_flags = SS_DISABLE; sigaltstack(&st, NULL); munmap(alt, 65536); }
#endif
	mu_lock(&slot_lock);
	int detached = t->detached;
	if (!detached) t->finished = 1;
	mu_unlock(&slot_lock);
	if (detached) thr_reclaim(t);
	return NULL;
}
#ifdef _WIN32
static unsigned __stdcall thr_entry(void *p) { thr_main(p); return 0; }
#endif
/* starts thr_main(t) on a 64 MB stack; false when the system refuses */
static int thr_start(RtThread *t) {
#ifdef _WIN32
	t->th = (HANDLE)_beginthreadex(NULL, 64u << 20, thr_entry, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
	return t->th != NULL;
#else
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, (size_t)64 << 20);
	int err = pthread_create(&t->th, &at, thr_main, t);
	pthread_attr_destroy(&at);
	return err == 0;
#endif
}
static void thr_wait(RtThread *t) {
#ifdef _WIN32
	WaitForSingleObject(t->th, INFINITE);
	CloseHandle(t->th);
#else
	pthread_join(t->th, NULL);
#endif
}
void rt_spawn(u8 *rec, void *thunk, i64 roff, const u8 *tab, const char *file, i64 line) {
	RtThread *t = (RtThread *)rec;
	t->thunk = (void (*)(RtThread *))thunk; t->tab = tab; t->roff = roff;
	int s = -1;
	mu_lock(&slot_lock);
	for (int i = 1; i < MAX_SLOTS; i++) if (!slot_busy[i]) { slot_busy[i] = 1; s = i; break; }
	int ready = s >= 0;
	if (s >= 0 && !ready) slot_busy[s] = 0;
	mu_unlock(&slot_lock);
	if (s < 0) msg_panic("too many threads: ", MAX_SLOTS - 1, " are running, join one first", 0, 0, file, line);
	if (!ready) rt_panic("cannot reserve memory for another thread", 40, file, line);
	t->slot = s;
	atomic_add_int(&threads_live, 1);
	if (!thr_start(t)) rt_panic("cannot start a thread", 21, file, line);
}
/* Waits for the worker and hands its result over as a plain bit copy. */
u8 *rt_join(u8 *rec, const char *file, i64 line) {
	RtThread *t = (RtThread *)rec;
	thr_wait(t);
	int s = (int)t->slot;
	mu_lock(&slot_lock); slot_busy[s] = 0; mu_unlock(&slot_lock);
	atomic_add_int(&threads_live, -1);
	return rec + t->roff;
}
/* Lets the worker run on: the OS frees the thread when it ends, and whichever ends second, this call or
 * the worker, gives back the slot and the record. */
void rt_detach(u8 *rec) {
	RtThread *t = (RtThread *)rec;
#ifdef _WIN32
	CloseHandle(t->th);
#else
	pthread_detach(t->th);
#endif
	mu_lock(&slot_lock);
	int finished = t->finished;
	if (!finished) t->detached = 1;
	mu_unlock(&slot_lock);
	if (finished) thr_reclaim(t);
}
i64 rt_atomic_add(i64 *p, i64 n) { return atomic_fetch_add64(p, n); }
i64 rt_atomic_load(const i64 *p) { return atomic_load64(p); }
void rt_atomic_store(i64 *p, i64 v) { atomic_store64(p, v); }
i64 rt_atomic_swap(i64 *p, i64 v) { return atomic_swap64(p, v); }
i64 rt_atomic_cas(i64 *p, i64 expected, i64 v) { return atomic_cas64(p, expected, v); }
#endif

/* Only contended words enter this list. Each waiter owns its condition variable until
 * it reacquires the lock. The waker unlinks it before signalling, under the same lock. */
#ifndef __wasm__
typedef struct WordWaiter {
	const i64 *word;
	rt_cond changed;
	int notified;
	struct WordWaiter *next;
} WordWaiter;
static rt_mutex word_lock = RT_MUTEX_INIT;
static WordWaiter *word_waiters;
#endif

void rt_wait_word(const i64 *word, i64 expected) {
#ifdef __wasm__
	if (*word == expected) {
		static const char message[] = "deadlock: no other thread can run";
		rt_panic(message, sizeof message - 1, "std/thread", 0);
	}
#else
	mu_lock(&word_lock);
	if (atomic_load64(word) == expected) {
		WordWaiter waiter;
		waiter.word = word;
		waiter.notified = 0;
		cv_init(&waiter.changed);
		waiter.next = word_waiters;
		word_waiters = &waiter;
		while (!waiter.notified) cv_wait(&waiter.changed, &word_lock);
#ifndef _WIN32
		pthread_cond_destroy(&waiter.changed);
#endif
	}
	mu_unlock(&word_lock);
#endif
}

void rt_wake_word(const i64 *word, i64 all) {
#ifndef __wasm__
	mu_lock(&word_lock);
	for (WordWaiter **link = &word_waiters; *link;) {
		WordWaiter *waiter = *link;
		if (waiter->word != word) {
			link = &waiter->next;
			continue;
		}
		*link = waiter->next;
		waiter->notified = 1;
		cv_broadcast(&waiter->changed);
		if (!all) break;
	}
	mu_unlock(&word_lock);
#endif
}

/* A Channel[T] owns a bounded slot array. Sending copies bits; pointed-to
 * storage remains owned by its original allocator and must outlive reception. */
typedef struct {
#ifndef __wasm__
	rt_mutex mu;
	rt_cond can_recv, can_send;
#endif
	u8 *slots;          /* cap messages of esize bytes, the oldest at head */
	i64 cap, esize, head, count;
	i64 closed;
} RtChan;
#ifdef __wasm__
#define ch_lock(c) ((void)0)
#define ch_unlock(c) ((void)0)
#define ch_wake(c, cv) ((void)0)
#else
#define ch_lock(c) mu_lock(&(c)->mu)
#define ch_unlock(c) mu_unlock(&(c)->mu)
#define ch_wake(c, cv) cv_broadcast(&(c)->cv)
#endif

/* The explicit allocator channel owns only slots. Messages are plain bit copies. */
void *rt_chan_make_in(RtAllocator *a, i64 cap, i64 esize, const char *file, i64 line) {
	if (cap < 1) memory_fail("a channel needs room for at least one message", file, line);
	RtChan *c = rt_alloc_in(a, sizeof *c, 16, file, line);
	c->slots = rt_alloc_in(a, memory_bytes(cap, esize ? esize : 1, file, line), 16, file, line);
	c->cap = cap; c->esize = esize;
#ifndef __wasm__
	mu_init(&c->mu); cv_init(&c->can_recv); cv_init(&c->can_send);
#endif
	return c;
}
void rt_chan_send(RtChan *c, const u8 *v, const char *file, i64 line) {
	ch_lock(c);
	for (;;) {
		if (c->closed) { ch_unlock(c); rt_panic("send on a closed channel", 24, file, line); }
		if (c->count < c->cap) break;
#ifdef __wasm__
		rt_panic("deadlock: the channel is full and no other thread can run", 57, file, line);
#else
		cv_wait(&c->can_send, &c->mu);
#endif
	}
	i64 i = (c->head + c->count) % c->cap;
	u8 *dst = c->slots + i * c->esize;
	if (c->esize) memcpy(dst, v, (size_t)c->esize);
	c->count++;
	ch_wake(c, can_recv);
	ch_unlock(c);
}
/* the oldest message bit-copied into dst: 1, or 0 when the channel is closed and
   empty (or just empty, when wait is 0) */
i64 rt_chan_recv(RtChan *c, u8 *dst, i64 wait, const char *file, i64 line) {
	(void)file; (void)line;
	ch_lock(c);
	while (c->count == 0) {
		if (c->closed || !wait) { ch_unlock(c); return 0; }
#ifdef __wasm__
		rt_panic("deadlock: the channel is empty and no other thread can run", 58, file, line);
#else
		cv_wait(&c->can_recv, &c->mu);
#endif
	}
	i64 i = c->head;
	if (c->esize) memcpy(dst, c->slots + i * c->esize, (size_t)c->esize);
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
extern void pmr_init(void);
static int rt_lib_inited;
#ifdef __wasm__
void rt_lib_init(void) {
	if (rt_lib_inited) return;
	rt_lib_inited = 1;
	plat_init_image();
#ifdef PMR_HAS_TRACE
	rt_ss_top = (u64)(uintptr_t)&ss_frames[0];
#endif
	pmr_init();
}
#else
static TLS int rt_lib_initing;
static rt_mutex rt_lib_init_lock = RT_MUTEX_INIT;
void rt_lib_init(void) {
	if (atomic_load_int(&rt_lib_inited) || rt_lib_initing) return;
	mu_lock(&rt_lib_init_lock);
	if (!atomic_load_int(&rt_lib_inited)) {
		rt_lib_initing = 1;
		pmr_init();
		rt_lib_initing = 0;
		atomic_xchg_int(&rt_lib_inited, 1);
	}
	mu_unlock(&rt_lib_init_lock);
}
#endif
static int g_argc; static char **g_argv;
#include "memtrace.h"   /* --memtrace: the allocation recorder */

/* pomar test: 1 when the test binary was asked for the test called name (its first argument).
   With --list it prints the name instead and answers 0. */
static i64 test_arg_is(const char *a, i64 an, const char *name, i64 len) {
	if (an == 6 && !memcmp(a, "--list", 6)) { owrite(name, (size_t)len); owrite("\n", 1); return 0; }
	return an == len && !memcmp(a, name, (size_t)len);
}
#ifdef __wasm__
i64 rt_test_want(const char *name, i64 len) {
	char buf[512];
	if (host_argc() < 2 || host_arg_len(1) >= (i64)sizeof buf) return 0;
	i64 an = host_arg_len(1);
	host_arg_copy(1, (u8 *)buf);
	return test_arg_is(buf, an, name, len);
}
#else
/* pomar test's timeout sends a SIGTERM first, so what a hung test printed reaches the report */
/* if stdio is mid-call and this blocks, the runner's SIGKILL follows */
static void test_term(int sig) { (void)sig; oflush(); fflush(stdout); fflush(stderr); _exit(124); }
i64 rt_test_want(const char *name, i64 len) {
	if (g_argc < 2) return 0;
	i64 want = test_arg_is(g_argv[1], (i64)strlen(g_argv[1]), name, len);
	if (want) signal(SIGTERM, test_term);
#ifdef _WIN32
	if (want) test_flush = 1;
#endif
	return want;
}
#endif

/* std/os: cap bytes for the arguments, zeroed, the same ones on every call. The memory is no arena's, so
   os::args() needs no startup code and nothing shows in a memory report. */
static u8 *g_args_buf;
static i64 g_args_cap;
u8 *rt_args_storage(i64 cap) {
	if (g_args_buf && g_args_cap >= cap) return g_args_buf;
	if (cap <= 0) return 0;
#ifdef __wasm__
	if (!image) plat_init_image();   /* os::args() may run before anything else set the image up */
	if (!memory_wasm_top) memory_wasm_top = (uintptr_t)image;
	u8 *p = (u8 *)memory_wasm_top, *mark = p;
	memory_wasm_top += (size_t)cap;
	plat_commit(p, &mark, p + cap, (size_t)cap);
#elif defined(_WIN32)
	u8 *p = VirtualAlloc(0, (size_t)cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
	u8 *p = mmap(0, (size_t)cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) p = 0;
#endif
	if (!p) rt_panic("out of memory for program arguments", 35, "", 0);
	g_args_buf = p;
	g_args_cap = cap;
	return p;
}
#ifdef __wasm__
__attribute__((export_name("pmr_start"))) void pmr_start(void) {
	pmr_entry();
	oflush();
}
#else
#ifdef _WIN32
/* the arguments as UTF-8, and stdio without the \n to \r\n translation */
static void win_init(int *argc, char ***argv) {
	_setmode(_fileno(stdin), _O_BINARY); _setmode(_fileno(stdout), _O_BINARY); _setmode(_fileno(stderr), _O_BINARY);
	int n = 0;
	wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
	if (!w) return;
	char **v = malloc(sizeof(char *) * (size_t)(n + 1));
	for (int i = 0; i < n; i++) {
		int k = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
		v[i] = malloc((size_t)(k > 0 ? k : 1)); v[i][0] = 0;
		if (k > 0) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, v[i], k, NULL, NULL);
	}
	v[n] = NULL;
	LocalFree(w);
	*argc = n; *argv = v;
}
#endif
/* the arguments, for std/os_unix.pmr */
i64 rt_argc(void) { return g_argc; }
const u8 *rt_argv(i64 i) { return (const u8 *)g_argv[i]; }
#ifdef PMR_SHARED
#ifndef PMR_NO_MAIN
/* a library: its host owns the process, so nothing here touches signals, stdio buffers or the stack limit */
#ifndef _MSC_VER
__attribute__((visibility("default")))
#endif
int PMR_MAIN(int argc, char **argv) {
	(void)plat_stack_low;   /* builds without a trace do not call it */
	g_argc = argc; g_argv = argv;
#ifdef PMR_HAS_TRACE
	uw_main_fp = (uintptr_t)__builtin_frame_address(0);   /* the frame chain ends here */
#ifdef _WIN32
	uw_stop = (uintptr_t)&PMR_MAIN;
#endif
#endif
	pmr_entry();
	memtrace_close(0, 0);
	oflush();
	fflush(stdout);
	return 0;
}
#endif
#else
int PMR_MAIN(int argc, char **argv) {
	(void)plat_stack_low;   /* release builds without a trace do not call it */
#ifdef _WIN32
	win_init(&argc, &argv);
#endif
	g_argc = argc; g_argv = argv;
	static char stdout_buffer[4096], stderr_buffer[4096];
	setvbuf(stdout, stdout_buffer, _IOFBF, sizeof stdout_buffer);
	setvbuf(stderr, stderr_buffer, _IONBF, sizeof stderr_buffer);
#ifdef PMR_HAS_TRACE
	uw_main_fp = (uintptr_t)__builtin_frame_address(0);   /* the frame chain ends here */
#ifdef _WIN32
	uw_stop = (uintptr_t)&PMR_MAIN;
#endif
	exe_signals_init();
#endif
	memory_thread_begin(0, (uintptr_t)__builtin_frame_address(0));
	pmr_entry();
	memtrace_close(0, 0);
	oflush();
	fflush(stdout);
	memory_report();
	return 0;
}
#endif
#endif
