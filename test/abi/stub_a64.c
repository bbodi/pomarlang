/* freestanding runtime for the arm64 linux test (test/abi/cross.sh): output through the write syscall, exit through exit_group */
typedef long i64; typedef unsigned long u64; typedef unsigned char u8;
static i64 sys3(i64 n, i64 a, i64 b, i64 c) {
	register i64 x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
	return x0;
}
void *memset(void *d, int c, unsigned long n) __attribute__((optnone));
void *memset(void *d, int c, unsigned long n) { u8 *p = d; while (n--) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, unsigned long n) __attribute__((optnone));
void *memcpy(void *d, const void *s, unsigned long n) { u8 *p = d; const u8 *q = s; while (n--) *p++ = *q++; return d; }
void *memmove(void *d, const void *s, unsigned long n) __attribute__((optnone));
void *memmove(void *d, const void *s, unsigned long n) { u8 *p = d; const u8 *q = s; if (p < q) while (n--) *p++ = *q++; else { p += n; q += n; while (n--) *--p = *--q; } return d; }
static void out(const char *p, i64 n) { sys3(64, 1, (i64)p, n); }
/* the prelude's op_eq for Str compiles into every program, so its runtime call must link */
i64 rt_str_eq(const u8 *a, i64 an, const u8 *b, i64 bn) { if (an != bn) return 0; while (an--) if (*a++ != *b++) return 0; return 1; }
/* the prelude's Writer (std/string.pmr) prints through these */
void rt_out(i64 fd, const u8 *p, i64 n) { sys3(64, fd, (i64)p, n); }
void rt_out_end(void) {}
static i64 put_u(u64 v, u8 *b) { char t[24]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); for (int i = 0; i < n; i++) b[i] = (u8)t[n - 1 - i]; return n; }
i64 rt_fmt_u64(u64 v, u8 *b) { return put_u(v, b); }
i64 rt_fmt_i64(i64 v, u8 *b) { if (v < 0) { b[0] = '-'; return 1 + put_u(0 - (u64)v, b + 1); } return put_u((u64)v, b); }
i64 rt_fmt_hex(u64 v, u8 *b) { char t[20]; int k = 0, n = 0; do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v); b[n++] = '0'; b[n++] = 'x'; while (k) b[n++] = (u8)t[--k]; return n; }
i64 rt_fmt_f64(double v, i64 prec, u8 *b) { /* only the values the tests print: multiples of 1/4 */
	i64 n = 0; (void)prec;
	if (v < 0) { b[n++] = '-'; v = -v; }
	i64 w = (i64)v; n += rt_fmt_i64(w, b + n); double f = v - w; b[n++] = '.';
	if (f == 0) b[n++] = '0'; else while (f > 0) { f *= 10; int d = (int)f; b[n++] = (u8)('0' + d); f -= d; }
	return n;
}
i64 rt_fmt_f32(float v, u8 *b) { return rt_fmt_f64(v, -1, b); }
void rt_debug_on(void) {}
void rt_trace_init(const u8 *t, i64 n) {}
void rt_panic(const char *m, i64 n, const char *f, i64 l) { out("PANIC ", 6); out(m, n); out("\n", 1); sys3(94, 99, 0, 0); for (;;) {} }
void rt_panic_bounds(i64 i, i64 n, const char *f, i64 l) { out("PANIC bounds\n", 13); sys3(94, 98, 0, 0); for (;;) {} }
extern void pmr_entry(void);
void _start_c(void) { pmr_entry(); sys3(94, 0, 0, 0); for (;;) {} }
__asm__(".global _start\n_start:\n mov x29, #0\n mov x30, #0\n mov x0, sp\n and x0, x0, #-16\n mov sp, x0\n bl _start_c\n");
