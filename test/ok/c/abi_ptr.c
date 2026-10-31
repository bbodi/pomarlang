#include <stdint.h>
typedef struct { uint8_t *p; int64_t n; } Slice;
typedef struct { int32_t *p; } OnlyPtr;
typedef struct { int32_t tag; double *p; } TagPtr;
typedef struct { double w; uint8_t *p; float f; } Mid;
typedef struct { Slice s; OnlyPtr o; int64_t k; } Nested;
typedef struct { void *a, *b; } Two;

/* the pointer is to the data the caller owns: C reads and writes through it, so both sides must agree on its value */
Slice c_slice_make(uint8_t *p, int64_t n) { Slice s = { p, n }; return s; }
int64_t c_slice_sum(Slice s) { int64_t t = 0; for (int64_t i = 0; i < s.n; i++) t += s.p[i]; return t; }
Slice c_slice_tail(Slice s, int64_t k) { s.p += k; s.n -= k; return s; }
OnlyPtr c_only_make(int32_t *p) { OnlyPtr o = { p }; return o; }
int32_t c_only_get(OnlyPtr o, int64_t i) { return o.p[i]; }
OnlyPtr c_only_next(OnlyPtr o) { o.p += 1; return o; }
TagPtr c_tag_make(int32_t t, double *p) { TagPtr r = { t, p }; return r; }
double c_tag_get(TagPtr r) { return r.tag + r.p[0]; }
Mid c_mid_bump(Mid m) { m.w += 1; m.p += 1; m.f += 1; return m; }
Nested c_nested_make(uint8_t *p, int64_t n, int32_t *q, int64_t k) { Nested r = { { p, n }, { q }, k }; return r; }
int64_t c_nested_sum(Nested r) { return c_slice_sum(r.s) + r.o.p[0] + r.k; }
Two c_two_swap(Two t) { Two r = { t.b, t.a }; return r; }
/* many arguments, so some pointer structs go to the stack */
int64_t c_ptr_pressure(int64_t a, Slice s1, int64_t b, Slice s2, Two t, int64_t c, int64_t d, int64_t e, Slice s3, double f, Mid m, OnlyPtr o) {
	return a + b + c + d + e + (int64_t)f + c_slice_sum(s1) + c_slice_sum(s2) + c_slice_sum(s3) + (t.a == t.b) * 1000
	     + (int64_t)m.w + *m.p + o.p[0];
}
Two c_ret_ptr_pressure(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, Two t) { Two r = { (void *)((intptr_t)t.b + a + b + c + d + e + f), t.a }; return r; }
