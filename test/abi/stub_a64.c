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
void rt_put_str(const u8 *p, i64 n) { out((const char *)p, n); }
static void put_u(u64 v, int neg) { char b[24]; int i = 24; do { b[--i] = '0' + v % 10; v /= 10; } while (v); if (neg) b[--i] = '-'; out(b + i, 24 - i); }
void rt_put_i64(i64 v) { if (v < 0) put_u(0 - (u64)v, 1); else put_u((u64)v, 0); }
void rt_put_u64(u64 v) { put_u(v, 0); }
void rt_put_bool(i64 v) { if (v) out("true", 4); else out("false", 5); }
void rt_put_f64(double v, i64 prec) { /* only the values the tests print: multiples of 1/4 */
	if (v < 0) { out("-", 1); v = -v; }
	i64 w = (i64)v; rt_put_i64(w); double f = v - w; out(".", 1);
	if (f == 0) out("0", 1); else { int first = 1; while (f > 0) { f *= 10; int d = (int)f; char c = '0' + d; out(&c, 1); f -= d; first = 0; } (void)first; }
}
void rt_put_f32(float v) { rt_put_f64(v, -1); }
void rt_sink_end(void) {}
void rt_debug_on(void) {}
void rt_trace_init(const u8 *t, i64 n) {}
void rt_panic(const char *m, i64 n, const char *f, i64 l) { out("PANIC ", 6); out(m, n); out("\n", 1); sys3(94, 99, 0, 0); for (;;) {} }
void rt_panic_bounds(i64 i, i64 n, const char *f, i64 l) { out("PANIC bounds\n", 13); sys3(94, 98, 0, 0); for (;;) {} }
extern void pmr_entry(void);
void _start_c(void) { pmr_entry(); sys3(94, 0, 0, 0); for (;;) {} }
__asm__(".global _start\n_start:\n mov x29, #0\n mov x30, #0\n mov x0, sp\n and x0, x0, #-16\n mov sp, x0\n bl _start_c\n");
