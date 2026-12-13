/* Checks the runtime's shortest float printing against the C library (glibc, macOS, UCRT), which rounds correctly:
   every output must read back as the same value, use the fewest digits that do, and be the
   closest such text. Built and run by test/float_fmt.sh. N random doubles and floats, then
   every f32 subnormal and the small f64 ones, then a list of edge cases. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

int64_t rt_fmt_f64(double v, int64_t prec, uint8_t *b);
int64_t rt_fmt_f32(float v, uint8_t *b);

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

/* the significant digits and the exponent of the first one, from text like -1.25e+07, 0.0031 or 120.0 */
static int digits_of(const char *s, char *dig, int *exp10) {
	char all[64]; int na = 0, intlen = -1, e = 0, first = -1;
	if (*s == '-') s++;
	for (; *s && *s != 'e'; s++) {
		if (*s == '.') { intlen = na; continue; }
		if (first < 0 && *s != '0') first = na;
		all[na++] = *s;
	}
	if (intlen < 0) intlen = na;
	if (*s == 'e') e = atoi(s + 1);
	if (first < 0) { dig[0] = '0'; dig[1] = 0; *exp10 = 0; return 0; }
	int nd = na - first;
	memcpy(dig, all + first, (size_t)nd);
	while (nd > 1 && dig[nd - 1] == '0') nd--;
	dig[nd] = 0;
	*exp10 = intlen - 1 - first + e;
	return nd;
}

static long fails;
static void fail(const char *what, const char *got, const char *want, double v) {
	if (fails++ < 20) printf("FAIL %s: got %s want %s (%a)\n", what, got, want, v);
}

static void check64(double v) {
	uint8_t b[512]; int n = (int)rt_fmt_f64(v, -1, b); b[n] = 0;
	const char *got = (const char *)b;
	if (v != v) { if (strcmp(got, "nan")) fail("nan", got, "nan", v); return; }
	if (isinf(v)) { if (strcmp(got, v < 0 ? "-inf" : "inf")) fail("inf", got, "inf", v); return; }
	if (strtod(got, NULL) != v) { fail("round trip", got, "", v); return; }
	if (!strchr(got, '.') && !strchr(got, 'e')) fail("no point", got, "x.0", v);
	char dig[32]; int e10; int nd = digits_of(got, dig, &e10);
	if (v == 0) { if (strcmp(got, signbit(v) ? "-0.0" : "0.0")) fail("zero", got, "0.0", v); return; }
	/* the shortest: glibc's correctly rounded p digits read back for the first time at p = nd */
	char ref[64]; int p;
	for (p = 1; p <= 17; p++) {
		snprintf(ref, sizeof ref, "%.*e", p - 1, v);
		if (strtod(ref, NULL) == v) break;
	}
	if (p < nd) { fail("not shortest", got, ref, v); return; }
	/* the closest: glibc's nd-digit text, when it reads back, must be ours */
	snprintf(ref, sizeof ref, "%.*e", nd - 1, v);
	if (strtod(ref, NULL) == v) {
		char rd[32]; int re; digits_of(ref, rd, &re);
		if (strcmp(rd, dig) || re != e10) fail("digits", got, ref, v);
	}
}

static void check32(float v) {
	uint8_t b[64]; int n = (int)rt_fmt_f32(v, b); b[n] = 0;
	const char *got = (const char *)b;
	if (v != v) { if (strcmp(got, "nan")) fail("nan32", got, "nan", v); return; }
	if (isinf(v)) { if (strcmp(got, v < 0 ? "-inf" : "inf")) fail("inf32", got, "inf", v); return; }
	if (strtof(got, NULL) != v) { fail("round trip 32", got, "", v); return; }
	char dig[32]; int e10; int nd = digits_of(got, dig, &e10);
	if (v == 0) return;
	char ref[64]; int p;
	for (p = 1; p <= 9; p++) {
		snprintf(ref, sizeof ref, "%.*e", p - 1, (double)v);
		if (strtof(ref, NULL) == v) break;
	}
	if (p < nd) { fail("not shortest 32", got, ref, v); return; }
	snprintf(ref, sizeof ref, "%.*e", nd - 1, (double)v);
	if (strtof(ref, NULL) == v) {
		char rd[32]; int re; digits_of(ref, rd, &re);
		if (strcmp(rd, dig) || re != e10) fail("digits 32", got, ref, v);
	}
}

static void expect64(double v, const char *want) {
	uint8_t b[512]; int n = (int)rt_fmt_f64(v, -1, b); b[n] = 0;
	if (strcmp((char *)b, want)) fail("text", (char *)b, want, v);
}
static void expect_fixed(double v, int prec, const char *want) {
	uint8_t b[640]; int n = (int)rt_fmt_f64(v, prec, b); b[n] = 0;
	if (strcmp((char *)b, want)) fail("fixed", (char *)b, want, v);
}

int64_t rt_argc(void);
const uint8_t *rt_argv(int64_t i);

/* the runtime owns main; a pomarlang program starts here */
/* the runtime asks the program for its function table: this one has none */
void pmr_trace_info(const uint8_t **out_tab, int64_t *out_nfn) { *out_tab = 0; *out_nfn = 0; }
void pmr_init(void) {}
void pmr_entry(void) {
	long N = rt_argc() > 1 ? atol((const char *)rt_argv(1)) : 10000000;
	/* the layout */
	expect64(0.0, "0.0"); expect64(-0.0, "-0.0"); expect64(1.0, "1.0"); expect64(100.0, "100.0");
	expect64(0.1, "0.1"); expect64(0.001, "0.001"); expect64(0.0001, "0.0001"); expect64(0.00001, "1e-05");
	expect64(1e15, "1000000000000000.0"); expect64(1e16, "1e+16"); expect64(9007199254740992.0, "9007199254740992.0");
	expect64(1.5e-7, "1.5e-07"); expect64(1e22, "1e+22"); expect64(1e21, "1e+21"); expect64(123456.789, "123456.789");
	expect64(1.7976931348623157e308, "1.7976931348623157e+308"); expect64(5e-324, "5e-324"); expect64(2.2250738585072014e-308, "2.2250738585072014e-308");
	expect64(-65.613616999999977, "-65.61361699999998"); expect64(1.0/3.0, "0.3333333333333333"); expect64(2.0/3.0, "0.6666666666666666");
	expect64(1e100, "1e+100"); expect64(-1.5, "-1.5"); expect64(1234567890123456.0, "1234567890123456.0"); expect64(12345678901234567.0, "1.2345678901234568e+16");
	expect_fixed(3.14159, 2, "3.14"); expect_fixed(2.5, 0, "2"); expect_fixed(1e300, 1, "1000000000000000052504760255204420248704468581108159154915854115511802457988908195786371375080447864043704443832883878176942523235360430575644792184786706982848387200926575803737830233794788090059368953234970799945081119038967640880074652742780142494579258788820056842838115669472196386865459400540160.0");
	for (long i = 0; i < N; i++) {
		uint64_t bits = next();
		double v; memcpy(&v, &bits, 8);
		check64(v);
		uint32_t b32 = (uint32_t)(bits >> 32);
		float f; memcpy(&f, &b32, 4);
		check32(f);
	}
	/* every f32 subnormal, the small f64 subnormals, and the first values of every binade */
	for (uint32_t t = 1; t < (1u << 23); t++) { float f; memcpy(&f, &t, 4); check32(f); }
	for (uint64_t t = 1; t < (1u << 20); t++) { double v; memcpy(&v, &t, 8); check64(v); }
	for (int e = 1; e < 2047; e++) for (uint64_t m = 0; m < 4; m++) {
		uint64_t bits = ((uint64_t)e << 52) | m; double v; memcpy(&v, &bits, 8); check64(v);
		bits = ((uint64_t)e << 52) | (((1ULL << 52) - 1) - m); memcpy(&v, &bits, 8); check64(v);
	}
	for (int e = 1; e < 255; e++) for (uint32_t m = 0; m < 4; m++) {
		uint32_t bits = ((uint32_t)e << 23) | m; float f; memcpy(&f, &bits, 4); check32(f);
		bits = ((uint32_t)e << 23) | ((1u << 23) - 1 - m); memcpy(&f, &bits, 4); check32(f);
	}
	/* powers of ten and their neighbours, where decimal and binary boundaries meet */
	for (int e = -324; e <= 308; e++) {
		double v = strtod((char[16]){0}, NULL); char s[32]; snprintf(s, sizeof s, "1e%d", e); v = strtod(s, NULL);
		check64(v); check64(nextafter(v, 0)); check64(nextafter(v, INFINITY));
		check32((float)v); check32(nextafterf((float)v, 0)); check32(nextafterf((float)v, INFINITY));
	}
	printf("%s: %ld failures\n", fails ? "FAIL" : "ok", fails);
	exit(fails != 0);
}
