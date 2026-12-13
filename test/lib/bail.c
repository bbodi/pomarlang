/* The library after a check that stopped at too many errors: the next check in the same process must give what
   a fresh process gives. Too many is MAX_ERRORS, so the count is set close to it before the check: the pass
   then stops at its 1st error, its 2nd, and so on, wherever each is reported, in a probe or an instance too.
   usage: bail STD_DIR ref B              prints what a check of B gives: the table sizes and the diagnostics
          bail STD_DIR after REF_DIR N A B...   checks A whole, then stopped at each of its errors in turn, and
                                          after each the first N of the Bs and two of the others (they take
                                          turns; BAIL_EACH=K for K of them), which must print as
                                          REF_DIR/<B, / as _> says; three lines per difference, exit 1 if there
                                          was one
          bail STD_DIR fmt A B            formats A's text, which has too many errors to parse, then prints what a
                                          check of B gives: the format must come back, and leave nothing behind */
#include "../../src/common.h"
#include "../../src/pomarc.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

typedef struct { char *v; size_t n, cap; } Text;
static void put(Text *t, const char *s, size_t n) {
	if (t->n + n + 1 > t->cap) { t->cap = (t->n + n + 1) * 2; t->v = xrealloc(t->v, t->cap); }
	memcpy(t->v + t->n, s, n); t->n += n; t->v[t->n] = 0;
}
static void putf(Text *t, const char *fmt, ...) {
	char buf[512];
	va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	if (n > 0) put(t, buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}
static void put_pstr(Text *t, PStr s) { if (s.len > 0) put(t, s.ptr, (size_t)s.len); }

static i64 load(const char *path) { return pc_load((const uint8_t *)path, (i64)strlen(path)); }

/* loads and checks path; what it gave, as text */
static Text checked(const char *path) {
	Text t = {0};
	load(path); pc_check();
	putf(&t, "files %lld types %lld decls %lld\n", (long long)pc_file_count(), (long long)pc_type_count(), (long long)pc_decl_count());
	for (i64 i = 0; i < pc_diag_count(); i++) {
		PDiag d = pc_diag(i);
		putf(&t, "%lld ", (long long)d.kind); put_pstr(&t, pc_file_path(d.file));
		putf(&t, " %lld+%lld code %lld subject ", (long long)d.off, (long long)d.len, (long long)pc_diag_code(i));
		put_pstr(&t, pc_diag_subject(i));
		for (i64 k = 0; k < pc_diag_fix_count(i); k++) {
			PFix f = pc_diag_fix(i, k);
			putf(&t, " fix %lld+%lld ", (long long)f.off, (long long)f.len); put_pstr(&t, f.text);
		}
		put(&t, ": ", 2); put_pstr(&t, pc_diag_msg(i)); put(&t, "\n", 1);
	}
	return t;
}

static char *slurp(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	Text t = {0}; char buf[65536]; size_t k;
	put(&t, "", 0);
	while ((k = fread(buf, 1, sizeof buf, f)) > 0) put(&t, buf, k);
	fclose(f);
	return t.v;
}

/* the first line the two differ in */
static void show_diff(const char *want, const char *got) {
	while (*want && *got) {
		const char *we = strchr(want, '\n'), *ge = strchr(got, '\n');
		size_t wl = we ? (size_t)(we - want) : strlen(want), gl = ge ? (size_t)(ge - got) : strlen(got);
		if (wl != gl || memcmp(want, got, wl)) { printf("    fresh: %.*s\n    here:  %.*s\n", (int)wl, want, (int)gl, got); return; }
		want += wl + (we != NULL); got += gl + (ge != NULL);
	}
	printf("    fresh: %.200s\n    here:  %.200s\n", *want ? want : "(no more lines)", *got ? got : "(no more lines)");
}

int main(int argc, char **argv) {
	if (argc < 4 || (!strcmp(argv[2], "fmt") && argc < 5) || (!strcmp(argv[2], "after") && argc < 6)) {
		fprintf(stderr, "usage: bail STD_DIR ref B | bail STD_DIR after REF_DIR N A B... | bail STD_DIR fmt A B\n"); return 2;
	}
	pc_set_std_dir((const uint8_t *)argv[1], (i64)strlen(argv[1]));
#ifdef _WIN32
	_setmode(_fileno(stdout), _O_BINARY);   /* the refs are read back with "rb": no \r\n from the text mode */
#endif
	if (!strcmp(argv[2], "ref")) { Text t = checked(argv[3]); fputs(t.v, stdout); return 0; }
	if (!strcmp(argv[2], "fmt")) {
		char *src = slurp(argv[3]);
		if (!src) { fprintf(stderr, "cannot read %s\n", argv[3]); return 2; }
		for (int twice = 0; twice < 2; twice++) pc_fmt((const uint8_t *)src, (i64)strlen(src));
		Text t = checked(argv[4]); fputs(t.v, stdout);
		return 0;
	}
	const char *ref_dir = argv[3], *a = argv[5];
	int always = atoi(argv[4]), nb = argc - 6, failed = 0;
	char **bs = argv + 6;
	char **refs = xcalloc(((size_t)nb + 1) * sizeof *refs);
	for (int i = 0; i < nb; i++) {
		Text path = {0};
		put(&path, ref_dir, strlen(ref_dir)); put(&path, "/", 1);
		size_t at = path.n;
		put(&path, bs[i], strlen(bs[i]));
		for (char *c = path.v + at; *c; c++) if (*c == '/') *c = '_';
		if (!(refs[i] = slurp(path.v))) { printf("FAIL %s: no fresh result at %s\n", bs[i], path.v); return 1; }
		free(path.v);
	}
	if (always > nb) always = nb;
	int turn = 0, each = getenv("BAIL_EACH") ? atoi(getenv("BAIL_EACH")) : 2;
	if (each > nb - always) each = nb - always;
	/* -1: a is checked whole. The count is set after the load, so the check stops at its error stop + 1, counting
	   the ones a probe reports and takes back; past its last error it runs whole, and that is the end */
	for (i64 stop = -1; stop < MAX_ERRORS && nb; stop++) {
		i64 load_errors = load(a);
		if (stop >= 0 && load_errors + stop > MAX_ERRORS) break;
		if (stop >= 0) n_errors = MAX_ERRORS - (int)stop;
		if (pc_check() <= MAX_ERRORS && stop >= 0) break;
		for (int i = 0; i < always + each; i++) {
			int bi = i < always ? i : always + turn++ % (nb - always);
			Text got = checked(bs[bi]);
			if (strcmp(got.v, refs[bi])) {
				failed = 1;
				if (stop < 0) printf("FAIL %s after %s: differs from a fresh process\n", bs[bi], a);
				else printf("FAIL %s after %s stopped at its error %lld: differs from a fresh process\n", bs[bi], a, (long long)stop + 1);
				show_diff(refs[bi], got.v);
			}
			free(got.v);
		}
	}
	return failed;
}
