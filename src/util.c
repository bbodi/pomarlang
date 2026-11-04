/* Allocation, the string interner, and diagnostics. */
#include "common.h"

void *xrealloc(void *p, size_t n) {
	p = realloc(p, n ? n : 1);
	if (!p) { fprintf(stderr, "out of memory\n"); exit(2); }
	return p;
}
void *xcalloc(size_t n) {
	void *p = calloc(1, n ? n : 1);
	if (!p) { fprintf(stderr, "out of memory\n"); exit(2); }
	return p;
}
char *xstrdup(const char *s) { size_t n = strlen(s); char *d = xrealloc(NULL, n + 1); memcpy(d, s, n + 1); return d; }
char *xfmt(const char *f, ...) {
	va_list ap; va_start(ap, f);
	char buf[4096]; vsnprintf(buf, sizeof buf, f, ap);
	va_end(ap);
	return xstrdup(buf);
}

/* ---- interner: open addressing; the bytes live in blocks that never move, and the
   id -> pointer table is chunked so it never moves either: str_of needs no lock while
   code generator threads intern under the mutex ---- */
#include "os.h"
const char **sptr_chunks[SCHUNKS];
u32 *slen_chunks[SCHUNKS];
static u32 nstr;
static char *blk; static size_t blk_left;
static u32 *stab, *shash; static u32 stab_cap;   /* open addressing: the id, and its full hash to skip the compare */
static pmr_mutex intern_lock = PMR_MUTEX_INIT;
int intern_threads;   /* set while codegen workers run, the only time intern is entered from more than one thread */

/* ---- os.h: the mutex, threads and directory listing ---- */
#ifdef _MSC_VER
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
void pmr_mutex_lock(pmr_mutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void pmr_mutex_unlock(pmr_mutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }
typedef struct { void *(*fn)(void *); void *arg; } ThreadStart;
static unsigned __stdcall thread_main(void *p) { ThreadStart s = *(ThreadStart *)p; free(p); s.fn(s.arg); return 0; }
pmr_thread pmr_thread_start(void *(*fn)(void *), void *arg) {
	ThreadStart *s = xcalloc(sizeof *s); s->fn = fn; s->arg = arg;
	return (pmr_thread)_beginthreadex(NULL, 0, thread_main, s, 0, NULL);
}
void pmr_thread_join(pmr_thread t) { WaitForSingleObject((HANDLE)t, INFINITE); CloseHandle((HANDLE)t); }
struct DIR { HANDLE h; WIN32_FIND_DATAA fd; int first; struct dirent ent; };
DIR *opendir(const char *path) {
	char pattern[4096]; snprintf(pattern, sizeof pattern, "%s/*", path);
	DIR *d = xcalloc(sizeof *d);
	d->h = FindFirstFileA(pattern, &d->fd);
	if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
	d->first = 1;
	return d;
}
struct dirent *readdir(DIR *d) {
	if (!d->first && !FindNextFileA(d->h, &d->fd)) return NULL;
	d->first = 0;
	snprintf(d->ent.d_name, sizeof d->ent.d_name, "%s", d->fd.cFileName);
	return &d->ent;
}
int closedir(DIR *d) { FindClose(d->h); free(d); return 0; }
#else
void pmr_mutex_lock(pmr_mutex *m) { pthread_mutex_lock(m); }
void pmr_mutex_unlock(pmr_mutex *m) { pthread_mutex_unlock(m); }
pmr_thread pmr_thread_start(void *(*fn)(void *), void *arg) { pthread_t t; pthread_create(&t, NULL, fn, arg); return t; }
void pmr_thread_join(pmr_thread t) { pthread_join(t, NULL); }
#endif

static u32 hash_bytes(const char *s, u32 n) {
	u32 h = 2166136261u;
	for (u32 i = 0; i < n; i++) { h ^= (u8)s[i]; h *= 16777619u; }
	return h;
}
static void stab_grow(void) {
	u32 ncap = stab_cap ? stab_cap * 2 : 8192;
	u32 *nt = xrealloc(NULL, ncap * sizeof *nt), *nh = xrealloc(NULL, ncap * sizeof *nh);
	memset(nt, 0xff, ncap * sizeof *nt);
	for (u32 j = 0; j < stab_cap; j++) {   /* the full hashes are kept: no string is hashed again */
		if (stab[j] == NONE) continue;
		u32 fh = shash[j], h = fh & (ncap - 1);
		while (nt[h] != NONE) h = (h + 1) & (ncap - 1);
		nt[h] = stab[j]; nh[h] = fh;
	}
	free(stab); free(shash); stab = nt; shash = nh; stab_cap = ncap;
}
StrId intern(const char *s, u32 len) { return intern_hashed(s, len, hash_bytes(s, len)); }
/* fh is hash_bytes(s, len), found by a caller that read the bytes already (the lexer) */
StrId intern_hashed(const char *s, u32 len, u32 fh) {
	if (intern_threads) pmr_mutex_lock(&intern_lock);
	if ((nstr + 1) * 2 >= stab_cap) stab_grow();
	u32 h = fh & (stab_cap - 1);
	while (stab[h] != NONE) {
		if (shash[h] == fh) {
			u32 id = stab[h];
			if (str_len(id) == len && memcmp(str_of(id), s, len) == 0) { if (intern_threads) pmr_mutex_unlock(&intern_lock); return id; }
		}
		h = (h + 1) & (stab_cap - 1);
	}
	if (blk_left < (size_t)len + 1) {
		size_t want = len + 1 > (1u << 20) ? (size_t)len + 1 : (1u << 20);
		blk = xrealloc(NULL, want); blk_left = want;
	}
	memcpy(blk, s, len);
	blk[len] = 0;
	u32 id = nstr;
	if (id / SCHUNK >= SCHUNKS) { fprintf(stderr, "too many names\n"); exit(2); }
	if (!sptr_chunks[id / SCHUNK]) {
		slen_chunks[id / SCHUNK] = xrealloc(NULL, SCHUNK * sizeof(u32));
		sptr_chunks[id / SCHUNK] = xrealloc(NULL, SCHUNK * sizeof(char *));
	}
	sptr_chunks[id / SCHUNK][id % SCHUNK] = blk;
	slen_chunks[id / SCHUNK][id % SCHUNK] = len;
	nstr++;
	blk += len + 1; blk_left -= len + 1;
	stab[h] = id; shash[h] = fh;
	if (intern_threads) pmr_mutex_unlock(&intern_lock);
	return id;
}
StrId intern_c(const char *s) { return intern(s, (u32)strlen(s)); }

/* ---- diagnostics ---- */
int n_errors;
int n_repaired;
void (*error_hook)(void);
int errors_quiet;

static void line_starts(Module *m) {
	if (!m->line_start) {
		VecU32 ls = {0};
		vpush(ls, 0);
		for (u32 i = 0; i < m->src_len; i++) if (m->src[i] == '\n') vpush(ls, i + 1);
		m->line_start = ls.v; m->nlines = ls.n;
	}
}
void prepare_line_starts(void) { for (u32 i = 0; i < mods.n; i++) line_starts(&mods.v[i]); }
void tok_pos(u32 tok, u32 *line, u32 *col) {
	Module *m = &mods.v[toks.v[tok].mod];
	u32 off = toks.v[tok].off;
	line_starts(m);
	u32 lo = 0, hi = m->nlines;
	while (hi - lo > 1) { u32 mid = (lo + hi) / 2; if (m->line_start[mid] <= off) lo = mid; else hi = mid; }
	*line = lo + 1; *col = off - m->line_start[lo] + 1;
}

u32 tok_len(u32 tok) {
	if (tok == NONE || tok >= toks.n) return 0;
	Tok t = toks.v[tok];
	if (t.kind == T_NL || t.kind == T_EOF) return 0;
	Module *m = &mods.v[t.mod];
	const char *s = m->src;
	u32 end = m->src_len, i = t.off;
	if (tok + 1 < toks.n && toks.v[tok + 1].mod == t.mod && toks.v[tok + 1].off > t.off) end = toks.v[tok + 1].off;
	if (t.kind == T_STR && i + 2 < end && s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"') {   /* """raw""" */
		for (i += 3; i + 2 < end && !(s[i] == '"' && s[i + 1] == '"' && s[i + 2] == '"'); i++) {}
		return (i + 3 <= end ? i + 3 : end) - t.off;
	}
	if (t.kind == T_STR || t.kind == T_CHAR) {   /* to the closing quote, past escapes */
		while (i < end && s[i] != '"' && s[i] != '\'') i++;
		char q = i < end ? s[i++] : 0;
		while (i < end && s[i] != q && s[i] != '\n') i += s[i] == '\\' ? 2 : 1;
		return (i < end && s[i] == q ? i + 1 : i) - t.off;
	}
	if (t.kind == T_STR_HEAD || t.kind == T_STR_MID || t.kind == T_STR_TAIL) {   /* from " or } to the next ${ or the closing " */
		for (i++; i < end && s[i] != '"' && s[i] != '\n'; i += s[i] == '\\' ? 2 : 1) if (s[i] == '$' && i + 1 < end && s[i + 1] == '{') return i - t.off;
		return (i < end && s[i] == '"' ? i + 1 : i) - t.off;
	}
	/* anything else ends at the next token, a comment or a space */
	while (i < end && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n' && !(s[i] == '/' && i + 1 < end && s[i + 1] == '/')) i++;
	return i > t.off ? i - t.off : 1;
}

VecDiag diags;
int diag_collect;
jmp_buf *diag_bail;

void diag_reset(void) {
	for (u32 i = 0; i < diags.n; i++) free(diags.v[i].msg);
	diags.n = 0;
	n_errors = 0;
	n_repaired = 0;
}
static COLD void diag_push(int kind, u32 tok, const char *fmt, va_list ap) {
	char buf[4096];
	vsnprintf(buf, sizeof buf, fmt, ap);
	Diag d = {(u8)kind, NONE, 0, 0, xstrdup(buf)};
	if (tok != NONE && tok < toks.n) { d.file = toks.v[tok].mod; d.off = toks.v[tok].off; d.len = tok_len(tok); }
	vpush(diags, d);
}
int phase_open;
void phase_break(void) { if (phase_open) { fputc('\n', stderr); phase_open = 0; } }
static void report_pos(const char *kind, u32 file, u32 off) {
	phase_break();
	if (file == NONE) { fprintf(stderr, "%s: ", kind); return; }
	Module *m = &mods.v[file];
	line_starts(m);
	u32 lo = 0, hi = m->nlines;
	while (hi - lo > 1) { u32 mid = (lo + hi) / 2; if (m->line_start[mid] <= off) lo = mid; else hi = mid; }
	fprintf(stderr, "%s:%u:%u: %s: ", m->path, lo + 1, off - m->line_start[lo] + 1, kind);
}
void diag_print(const Diag *d) {
	report_pos(d->kind == DIAG_NOTE ? "note" : "error", d->file, d->off);
	fprintf(stderr, "%s\n", d->msg);
}
static void vreport(const char *kind, u32 tok, const char *fmt, va_list ap) {
	if (tok == NONE || tok >= toks.n) report_pos(kind, NONE, 0);
	else report_pos(kind, toks.v[tok].mod, toks.v[tok].off);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
}
u32 err_site = NONE, err_moved_from = NONE;
/* an error inside a generic instance of std, made from user code: reported at the call that made the instance */
static u32 err_place(u32 tok) {
	err_moved_from = NONE;
	if (err_site == NONE || tok == NONE || tok >= toks.n || err_site >= toks.n) return tok;
	if (!mods.v[toks.v[tok].mod].is_std || mods.v[toks.v[err_site].mod].is_std) return tok;
	err_moved_from = tok;
	return err_site;
}
void error_at(u32 tok, const char *fmt, ...) {
	tok = err_place(tok);
	if (diag_collect) {
		va_list ap; va_start(ap, fmt); diag_push(DIAG_ERROR, tok, fmt, ap); va_end(ap);
		if (error_hook) error_hook();
		/* a guard against a pass that keeps reporting the same thing: the library stops, it never exits */
		if (++n_errors > MAX_ERRORS && diag_bail) longjmp(*diag_bail, 1);
		return;
	}
	if (!errors_quiet) {
		va_list ap; va_start(ap, fmt); vreport("error", tok, fmt, ap); va_end(ap);
		if (error_hook) error_hook();
	}
	if (++n_errors > MAX_ERRORS) { fprintf(stderr, "too many errors\n"); exit(1); }
}
void note_at(u32 tok, const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	if (diag_collect) diag_push(DIAG_NOTE, tok, fmt, ap); else vreport("note", tok, fmt, ap);
	va_end(ap);
}
void fatal(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	fprintf(stderr, "pomar: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
	va_end(ap); exit(1);
}
