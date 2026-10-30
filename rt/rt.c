/* The runtime linked into every pomarlang program: the memory image and its arenas,
 * maps, printing and formatting, panics, and the few OS calls the std library wraps. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef int64_t i64;
typedef uint64_t u64;
typedef uint8_t u8;

/* ---- the image: one reservation, one region per arena depth ---- */
#define REGION_SHIFT 34              /* 16 GB of address space per depth */
#define MAX_DEPTH 32
static u8 *image;
static u8 *bump[MAX_DEPTH];
static int depth;

static void rt_init_image(void) {
	size_t size = (size_t)MAX_DEPTH << REGION_SHIFT;
	image = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (image == MAP_FAILED) {
		/* fall back to a smaller reservation */
		size = (size_t)MAX_DEPTH << 30;
		image = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (image == MAP_FAILED) { fprintf(stderr, "cannot reserve memory\n"); exit(1); }
		for (int i = 0; i < MAX_DEPTH; i++) bump[i] = image + ((size_t)i << 30);
		return;
	}
	for (int i = 0; i < MAX_DEPTH; i++) bump[i] = image + ((size_t)i << REGION_SHIFT);
}

void rt_panic(const char *msg, i64 len, const char *file, i64 line);

void *rt_alloc(i64 size, i64 align) {
	if (size < 0) rt_panic("negative allocation size", 24, "", 0);
	u8 *p = (u8 *)(((uintptr_t)bump[depth] + (uintptr_t)align - 1) & ~((uintptr_t)align - 1));
	bump[depth] = p + size;
	return p;  /* fresh pages are zero; reused arena memory is cleared on reset */
}
void *rt_alloc_outer(i64 size, i64 align) {
	int d = depth > 0 ? depth - 1 : 0;
	u8 *p = (u8 *)(((uintptr_t)bump[d] + (uintptr_t)align - 1) & ~((uintptr_t)align - 1));
	bump[d] = p + size;
	return p;
}
void rt_arena_push(void) {
	if (depth + 1 >= MAX_DEPTH) rt_panic("arena blocks nested too deep", 28, "", 0);
	depth++;
}
void rt_arena_pop(void) {
	u8 *base = image + ((size_t)depth << REGION_SHIFT);
	size_t used = (size_t)(bump[depth] - base);
	/* keep the memory zero for the next block, and give big blocks back to the OS */
	if (used > (64u << 20)) madvise(base, used, MADV_DONTNEED);
	else memset(base, 0, used);
	bump[depth] = base;
	depth--;
}
int rt_arena_depth(void) { return depth; }

/* ---- output ---- */
static char obuf[1 << 16];
static size_t olen;
static void oflush(void) { if (olen) { fwrite(obuf, 1, olen, stdout); olen = 0; } fflush(stdout); }
static void owrite(const void *p, size_t n) {
	if (n > sizeof obuf / 2) { oflush(); fwrite(p, 1, n, stdout); return; }
	if (olen + n > sizeof obuf) oflush();
	memcpy(obuf + olen, p, n); olen += n;
}

/* A sink is either stdout, stderr, or a String being built at the top of the current arena. */
typedef struct { u64 ptr; i64 len, cap; } RtString;
#define SPTR(s) ((u8 *)(uintptr_t)(s)->ptr)
static int sink_kind;          /* 0 stdout, 1 stderr, 2 string */
static RtString *sink_str;

static void sink_write(const void *p, size_t n) {
	if (sink_kind == 0) owrite(p, n);
	else if (sink_kind == 1) { oflush(); fwrite(p, 1, n, stderr); }
	else {
		/* the string sits at the top of the arena and grows in place */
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
	if (sink_kind == 1) fflush(stderr);
	sink_kind = 0;
}
void rt_put_str(const u8 *p, i64 n) { sink_write(p, (size_t)n); }
void rt_put_i64(i64 v) { char b[32]; int n = snprintf(b, sizeof b, "%lld", (long long)v); sink_write(b, (size_t)n); }
void rt_put_u64(u64 v) { char b[32]; int n = snprintf(b, sizeof b, "%llu", (unsigned long long)v); sink_write(b, (size_t)n); }
void rt_put_f64(double v, i64 prec) {
	char b[64]; int n;
	if (prec >= 0) n = snprintf(b, sizeof b, "%.*f", (int)prec, v);
	else {
		n = snprintf(b, sizeof b, "%.15g", v);
		if (strtod(b, NULL) != v) n = snprintf(b, sizeof b, "%.17g", v);
		int has = 0; for (int i = 0; i < n; i++) if (b[i] == '.' || b[i] == 'e' || b[i] == 'n' || b[i] == 'i') has = 1;
		if (!has && n < 60) { b[n++] = '.'; b[n++] = '0'; }
	}
	sink_write(b, (size_t)n);
}
void rt_put_bool(i64 v) { if (v) sink_write("true", 4); else sink_write("false", 5); }
void rt_put_hex(u64 v) { char b[32]; int n = snprintf(b, sizeof b, "0x%llx", (unsigned long long)v); sink_write(b, (size_t)n); }
void rt_put_pad(i64 width, i64 used) { for (i64 i = used; i < width; i++) sink_write(" ", 1); }

void rt_panic(const char *msg, i64 len, const char *file, i64 line) {
	oflush();
	if (file && *file) fprintf(stderr, "%s:%lld: panic: %.*s\n", file, (long long)line, (int)len, msg);
	else fprintf(stderr, "panic: %.*s\n", (int)len, msg);
	exit(101);
}
void rt_panic_bounds(i64 i, i64 len, const char *file, i64 line) {
	char b[128]; int n = snprintf(b, sizeof b, "index %lld out of range for length %lld", (long long)i, (long long)len);
	rt_panic(b, n, file, line);
}
void rt_panic_full(const char *what, const char *file, i64 line) {
	char b[256]; int n = snprintf(b, sizeof b, "%s full", what);
	rt_panic(b, n, file, line);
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
i64 rt_parse_float(const u8 *s, i64 n, double *out) {
	char b[128];
	if (n <= 0 || n >= (i64)sizeof b) return 0;
	memcpy(b, s, (size_t)n); b[n] = 0;
	char *end; double d = strtod(b, &end);
	if (end != b + n) return 0;
	*out = d; return 1;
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

/* ---- the OS, for std/os ---- */
static int g_argc; static char **g_argv;
i64 rt_argc(void) { return g_argc; }
const u8 *rt_argv(i64 i) { return (const u8 *)g_argv[i]; }
i64 rt_strlen(const u8 *p) { return (i64)strlen((const char *)p); }
/* read a whole file into the current arena; returns the length, or -1 */
i64 rt_read_file(const u8 *path, i64 plen, u8 **out) {
	char p[4096]; if (plen >= (i64)sizeof p) return -1;
	memcpy(p, path, (size_t)plen); p[plen] = 0;
	FILE *f = fopen(p, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	u8 *buf = rt_alloc(n, 16);
	if (fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); return -1; }
	fclose(f);
	*out = buf;
	return n;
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
double rt_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
void rt_exit(i64 code) { oflush(); exit((int)code); }
void rt_sleep(double s) { struct timespec ts; ts.tv_sec = (time_t)s; ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9); nanosleep(&ts, NULL); }
i64 rt_read_stdin(u8 **out) {
	size_t cap = 1 << 16, n = 0;
	u8 *buf = malloc(cap);
	size_t r;
	while ((r = fread(buf + n, 1, cap - n, stdin)) > 0) { n += r; if (n == cap) { cap *= 2; buf = realloc(buf, cap); } }
	u8 *p = rt_alloc((i64)n, 16); memcpy(p, buf, n); free(buf);
	*out = p; return (i64)n;
}

/* ---- entry ---- */
extern void pmr_entry(void);
int main(int argc, char **argv) {
	g_argc = argc; g_argv = argv;
	rt_init_image();
	pmr_entry();
	oflush();
	return 0;
}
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
