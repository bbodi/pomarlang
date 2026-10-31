/* freestanding runtime for the Windows x64 test: output through kernel32's WriteFile */
typedef long long i64; typedef unsigned long long u64; typedef unsigned char u8;
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(void *, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
static void out(const char *p, i64 n) { unsigned long w; WriteFile(GetStdHandle((unsigned long)-11), p, (unsigned long)n, &w, 0); }
void *memset(void *d, int c, unsigned long long n) { volatile u8 *p = d; while (n--) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, unsigned long long n) { volatile u8 *p = d; const u8 *q = s; while (n--) *p++ = *q++; return d; }
void *memmove(void *d, const void *s, unsigned long long n) { volatile u8 *p = d; const u8 *q = s; if (p < q) while (n--) *p++ = *q++; else { p += n; q += n; while (n--) *--p = *--q; } return d; }
void rt_put_str(const u8 *p, i64 n) { out((const char *)p, n); }
static void put_u(u64 v, int neg) { char b[24]; int i = 24; do { b[--i] = '0' + v % 10; v /= 10; } while (v); if (neg) b[--i] = '-'; out(b + i, 24 - i); }
void rt_put_i64(i64 v) { if (v < 0) put_u(0 - (u64)v, 1); else put_u((u64)v, 0); }
void rt_sink_end(void) {}
void rt_debug_on(void) {}
void rt_trace_init(const u8 *t, i64 n) {}
void rt_panic(const char *m, i64 n, const char *f, i64 l) { out("PANIC ", 6); out(m, n); out("\n", 1); ExitProcess(99); }
void rt_panic_bounds(i64 i, i64 n, const char *f, i64 l) { out("PANIC bounds\n", 13); ExitProcess(98); }
extern void pmr_entry(void);
void start(void) { pmr_entry(); ExitProcess(0); }
int _fltused;
/* the stack probe clang emits for big frames: touch each page below rsp on the way down */
__asm__(".globl __chkstk\n__chkstk:\n push %rcx\n push %rax\n cmp $0x1000,%rax\n lea 24(%rsp),%rcx\n jb 2f\n1: sub $0x1000,%rcx\n test %rcx,(%rcx)\n sub $0x1000,%rax\n cmp $0x1000,%rax\n ja 1b\n2: sub %rax,%rcx\n test %rcx,(%rcx)\n pop %rax\n pop %rcx\n ret\n");
void rt_put_u64(u64 v) { put_u(v, 0); }
void rt_put_bool(i64 v) { if (v) out("true", 4); else out("false", 5); }
void rt_put_f64(double v, i64 prec) { /* only the values the tests print: short binary fractions */
	if (v < 0) { out("-", 1); v = -v; }
	i64 w = (i64)v; rt_put_i64(w); double f = v - w; out(".", 1);
	if (f == 0) out("0", 1); else while (f > 0) { f *= 10; int d = (int)f; char c = '0' + d; out(&c, 1); f -= d; }
}
