/* What every file of the compiler shares: the basic types, growable arrays, memory, file names, the
 * string interner, tokens, the module table and diagnostics. Each block names the file that defines it.
 * The headers build on one another: common.h, ast.h (nodes, the parser), sema.h (types,
 * declarations, the checker's tables), load.h (the loader). */
#ifndef PMR_COMMON_H
#define PMR_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>

#define NONE 0xffffffffu

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;

/* ---- the C compiler: gcc or clang, or MSVC in its C11 mode (typeof needs /std:clatest) ---- */
#ifdef _MSC_VER
#define COLD __declspec(noinline)
#define NOINLINE __declspec(noinline)
#define ALWAYS_INLINE __forceinline
#define UNLIKELY(x) (x)
#define __thread __declspec(thread)
#define __typeof__ typeof
#define strtok_r strtok_s
#include <intrin.h>
/* a + b, a - b and a * b in 64 bits, true when the result does not fit */
static inline int add_ovf64(i64 a, i64 b, i64 *r) { u64 s = (u64)a + (u64)b; *r = (i64)s; return (int)((((u64)a ^ s) & ((u64)b ^ s)) >> 63); }
static inline int sub_ovf64(i64 a, i64 b, i64 *r) { u64 s = (u64)a - (u64)b; *r = (i64)s; return (int)((((u64)a ^ (u64)b) & ((u64)a ^ s)) >> 63); }
static inline int mul_ovf64(i64 a, i64 b, i64 *r) { i64 hi; *r = _mul128(a, b, &hi); return hi != (*r >> 63); }
#else
#define COLD __attribute__((cold, noinline))
#define NOINLINE __attribute__((noinline))
#define ALWAYS_INLINE inline __attribute__((always_inline))
#define UNLIKELY(x) __builtin_expect(x, 0)
#define add_ovf64(a, b, r) __builtin_add_overflow(a, b, r)
#define sub_ovf64(a, b, r) __builtin_sub_overflow(a, b, r)
#define mul_ovf64(a, b, r) __builtin_mul_overflow(a, b, r)
#endif

/* ---- growable arrays: a pointer, a length and a capacity next to it ---- */
#define VEC(T) struct { T *v; u32 n, cap; }
/* x is evaluated first: it may itself push to the same array */
#define vpush(a, x) do { __typeof__(*(a).v) vp_x_ = (x); if ((a).n == (a).cap) { u32 vp_cap_ = (a).cap ? (a).cap * 2 : 64; \
	(a).v = xrealloc((a).v, (size_t)vp_cap_ * sizeof *(a).v); (a).cap = vp_cap_; } (a).v[(a).n++] = vp_x_; } while (0)
#define vgrow(a, k) do { while ((a).n + (k) > (a).cap) { u32 vg_cap_ = (a).cap ? (a).cap * 2 : 64; \
	(a).v = xrealloc((a).v, (size_t)vg_cap_ * sizeof *(a).v); (a).cap = vg_cap_; } } while (0)

/* ---- a map from u32 to u32, open-addressed: for a per-node fact that few nodes have ---- */
typedef struct { u32 *slots; u32 n, cap; } U32Map;   /* slots: key, value pairs; a NONE key is empty; cap is a power of two */
void u32map_put(U32Map *m, u32 key, u32 val);
void u32map_clear(U32Map *m);
void u32map_reserve(U32Map *m, u32 entries);
/* the product's high bits are the mixed ones: node ids next to each other must not land next to each other */
static inline u32 u32map_hash(u32 key) { u32 h = key * 2654435761u; return h ^ (h >> 16); }
static inline u32 u32map_get(const U32Map *m, u32 key) {   /* NONE when the key is absent */
	if (!m->cap) return NONE;
	for (u32 h = u32map_hash(key); ; h++) {
		const u32 *s = m->slots + 2 * (size_t)(h & (m->cap - 1));
		if (s[0] == key) return s[1];
		if (s[0] == NONE) return NONE;
	}
}

/* ---- memory (util.c) ---- */
void *xrealloc(void *p, size_t n);
void *xcalloc(size_t n);
void xfree(void *p);
/* All compiler frees match xrealloc, including when the library uses a memory. */
#define free(p) xfree(p)
int xset_memory(void *memory, size_t bytes); /* before the first compiler allocation */
size_t xmemory_used(void);
size_t xmemory_peak(void);
char *xstrdup(const char *s);
char *xread_file(const char *path, u32 *len);
char *xfmt(const char *f, ...);
void buf_addf(char *buf, size_t cap, size_t *len, const char *fmt, ...);

/* ---- file names, and lists of them (util.c) ---- */
int ends_with(const char *s, const char *suf);
int is_pmr_name(const char *name);                 /* x.pmr */
int is_test_name(const char *name);                /* x_test.pmr */
int is_test_stem(const char *name, size_t len);    /* the first len bytes of name end in _test: a file's name without .pmr */
typedef struct { char **v; u32 n, cap; } StrList;  /* vpush works on it, for a string the list may keep */
void list_push(StrList *l, const char *s);         /* a copy of s */
int cmp_str(const void *a, const void *b);         /* qsort's, over char * */
int dir_names(const char *dir, StrList *out);      /* the names in dir that do not start with a dot, sorted, into the
                                                      empty list out; 0 when dir cannot be opened */
int skip_walk_dir(const char *name);               /* a folder a project walk passes over, as go does: testdata, .x, _x */

/* ---- strings: the interner (util.c) ---- */
typedef u32 StrId;
StrId intern(const char *s, u32 len);
StrId intern_hashed(const char *s, u32 len, u32 hash);   /* hash: FNV-1a 32 of the bytes */
StrId intern_c(const char *s);
u32 intern_hash(const char *s, u32 len);   /* FNV-1a 32, the hash intern_hashed and intern_find take */
StrId intern_find(const char *s, u32 len, u32 hash);   /* the id, or NONE: no lock, so only while no thread interns */
u32 intern_count(void);   /* ids below it are taken */
/* the interned names, in chunks of SCHUNK: inline, as str_of is called everywhere */
#define SCHUNK 4096
#define SCHUNKS 8192
extern const char **sptr_chunks[SCHUNKS];
extern u32 *slen_chunks[SCHUNKS];
static inline const char *str_of(StrId id) { return sptr_chunks[id / SCHUNK][id % SCHUNK]; }
static inline u32 str_len(StrId id) { return slen_chunks[id / SCHUNK][id % SCHUNK]; }

/* ---- tokens (lex.c) ---- */
enum {
	T_EOF, T_NL, T_IDENT, T_TIDENT, T_INT, T_FLOAT, T_STR, T_CHAR, T_DIRECTIVE,
	T_STR_HEAD, T_STR_MID, T_STR_TAIL,   /* the pieces of "a ${x} b ${y} c": head "a ", mid " b ", tail " c" */
	/* punctuation */
	T_LPAREN, T_RPAREN, T_LBRACK, T_RBRACK, T_LBRACE, T_RBRACE, T_COMMA, T_DOT, T_COLON,
	T_COLONCOLON, T_SEMI, T_FATARROW, T_ARROW, T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT,
	T_EQEQ, T_NE, T_LT, T_LE, T_GT, T_GE, T_EQ, T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ,
	T_AMP, T_PIPE, T_CARET, T_SHL, T_SHR, T_DOTDOT, T_DOTDOTEQ, T_QUESTION, T_TILDE,
	T_ERROR,   /* contextual: the parser marks the start of an error declaration */
	/* keywords */
	T_KW_FIRST,
	T_FN = T_KW_FIRST, T_LET, T_MUT, T_SET, T_OWN, T_IF, T_THEN, T_ELSE, T_AS, T_LOOP, T_WHILE,
	T_FOR, T_IN, T_BREAK, T_CONTINUE, T_RETURN, T_STRUCT, T_ENUM, T_IMPORT, T_PUB,
	T_EXTERN, T_AND, T_OR, T_NOT, T_ORELSE, T_TRUE, T_FALSE, T_NONE,
	/* numeric type keywords, in NumKind order */
	T_INT_T, T_UINT_T, T_USIZE_T, T_ISIZE_T, T_I8_T, T_I16_T, T_I32_T, T_I64_T,
	T_U8_T, T_U16_T, T_U32_T, T_U64_T, T_F32_T, T_F64_T, T_BOOL_T,
	T_COUNT
};

typedef struct { u8 kind; u8 pad; u16 mod; u32 off; } Tok;

typedef VEC(Tok) VecTok;
typedef VEC(u32) VecU32;
typedef VEC(u64) VecU64;
extern VecTok toks;
extern VecU32 tok_val;     /* per token: StrId for names and strings, index into nums for numbers */
extern VecU64 nums;        /* integer and float literal bits */
const char *tok_name(int kind);
int word_count(void);            /* the keywords, then the words only the parser knows and the directives */
const char *word_name(int i);
int lex_module(u32 mod);
u32 lex_lazy_body(u32 tok);   /* lazy std: the tokens of a body the lexer skipped, at the end of toks */
extern int parse_lazy_std;    /* parse.c: std function bodies are skipped, by the lexer too, until first used */

/* ---- modules: one record per file (load.c fills the table) ---- */
typedef struct {
	u32 value_end; /* one past a type, right operand, named argument (its name token), argument list or block */
	u32 end;       /* one past an expression, statement or declaration; a named argument has none: see LAYOUT_NAMED_ARG */
	u8 role, form; /* form is the source statement or declaration's node kind plus one */
} LayoutToken;
typedef struct {
	char *path;       /* file path */
	char *src;        /* source text, NUL terminated */
	u32 src_len;
	StrId name;       /* last path segment */
	StrId import_path;
	u32 tok_first, tok_end;
	LayoutToken *layout; /* formatter scratch for this parse only, indexed from tok_first */
	u32 root;         /* list node of top-level declarations */
	u32 *line_start; u32 nlines;
	int checked_sigs;
	int is_std;       /* std_dir/NAME.pmr: may declare #builtin; std_name is NAME, kept when a prelude module is renamed */
	int c_binding;    /* mirrors C field names and constants */
	u32 too_deep;     /* the lexer cut the tokens at a bracket past MAX_NEST (its token, plus one): the parser reports nothing more */
	int quiet_lints;  /* C-binding std files, vendor, and what pomar fmt parses: the style lints (check/lint.c) leave it alone */
	StrId std_name;
	u32 unit;         /* the module this file belongs to: the index of its first file. name_linux.pmr and the
	                     like are files of module name, loaded right after it; declarations carry the unit */
	int is_test;      /* a _test file: part of its module only in a pomar test build */
	int tests_run;    /* a _test file of a module named to pomar test: its test_ fns run. An imported module's
	                     _test file joins too, for the helpers it declares, but its tests stay out */
	char *key;        /* on a unit's first file: the path without .pmr or OS suffix, as the import spelled it */
	char *real_key;   /* key with its folder resolved: vendor/stb/image and <vendor_dir>/stb/image are one module */
	u32 real_key_next; /* next unit with the same canonical path hash, or NONE */
} Module;
typedef VEC(Module) VecModule;
extern VecModule mods;

/* ---- diagnostics (util.c) ---- */
extern int n_errors;
extern int n_repaired;
extern u32 err_site, err_moved_from;   /* a generic instance of std being checked: where it was made, and the error's own place */
#define MAX_ERRORS 2000   /* every real error gets reported; this only stops a pass stuck repeating one */
/* brackets, prefix operators and then-bodies nest at most this deep: past it the file is one error, and the
   parser's recursion stays well inside its stack */
#define MAX_NEST 512
extern void (*error_hook)(void);   /* called after each error, for context notes */
extern int errors_quiet;           /* count errors without printing them */
extern int err_peeking;            /* checking an expression that gets checked again: what it reports prints once */
void err_peek_forget(void);        /* a new function body: its errors are its own, though an earlier instance said the same */
extern int phase_open;             /* a phase timing line waits for its time: an error printed now ends it first */
void phase_break(void);
extern int n_warnings, n_errors_shown;
void diag_flush(void);             /* on a terminal, a phase's errors wait for its end, to come after its warnings */
void diag_summary(void);           /* on a terminal: "3 errors, 2 warnings" */
void error_at(u32 tok, const char *fmt, ...);
void note_at(u32 tok, const char *fmt, ...);
void warn_at(u32 tok, const char *fmt, ...);   /* printed (collected, for the library), not counted: the build goes on */
void fatal(const char *fmt, ...);
void tok_pos(u32 tok, u32 *line, u32 *col);
u32 tok_len(u32 tok);              /* the length of the token's text in its file */
void prepare_line_starts(void);

/* Collected diagnostics, for the library (src/pomarc.c): with diag_collect set, error_at, note_at and warn_at
   append here instead of printing, and too many errors stop at diag_bail instead of exiting. */
enum { DIAG_ERROR, DIAG_NOTE, DIAG_WARNING };
/* What an error is, for an editor's quick fix, so it never reads the wording. Append only: pomarc
   callers keep the numbers (tools/pomarc's DiagCode lists them in this order). */
typedef enum {
	DCODE_NONE, DCODE_MIXED_OPERATORS, DCODE_NOT_LET_MUT, DCODE_NOT_IMPORTED_MODULE, DCODE_MARK_MISSING, DCODE_PAREN_RECEIVER,
	DCODE_DROP_MUT, DCODE_GLOBAL_NEEDS_UNSAFE, DCODE_LET_OWN, DCODE_UNKNOWN_NAME
} DiagCode;
/* file: a mods index, NONE for none; subject: the name the error is about, NONE for none */
typedef struct { u8 kind; u32 file, off, len; char *msg; u16 code; u32 subject; } Diag;
typedef VEC(Diag) VecDiag;
extern VecDiag diags;
/* an edit that answers diagnostic diag, in its file: off and len in bytes, replaced by text */
typedef struct { u32 diag, off, len; char *text; } DiagFix;
typedef VEC(DiagFix) VecDiagFix;
extern VecDiagFix diag_fixes;
void error_code_at(u32 tok, DiagCode code, StrId subject, const char *fmt, ...);
void diag_fix_stage(u32 off, u32 len, const char *text);   /* an edit for the next error_code_at, which takes it */
void diag_truncate(u32 n);         /* only the first n diagnostics are kept */
extern int diag_collect;
extern jmp_buf *diag_bail;
extern jmp_buf *xoom_bail;   /* set: an allocation that finds the compiler's memory full jumps here instead of exiting */
void diag_reset(void);             /* no diagnostics and no errors */
void diag_print(const Diag *d);    /* as error_at prints it */

/* ---- --time-trace (util.c): where the time goes, as nested zones ---- */
extern int zones_on;
void zones_start(const char *path);   /* from here on zones are recorded; the trace is written to path at exit */
void zones_finish(void);              /* writes the trace now, once; later zones are dropped */
/* a zone opens here and lasts until its zone_end, on the same thread. name is a string literal;
   detail says which function or file, NULL for none, and must stay alive until the trace is written */
void zone_begin(const char *name, const char *detail);
void zone_end(void);
void zone_count(const char *key, u64 value);   /* a number about the whole run: lines, functions */
#define ZONE(name, detail) do { if (UNLIKELY(zones_on)) zone_begin(name, detail); } while (0)
#define ZONE_END() do { if (UNLIKELY(zones_on)) zone_end(); } while (0)

/* ---- starting over: each pass empties its tables and keeps their memory. The interner is kept ---- */
void lex_reset(void);
void parse_reset(void);
void types_reset(void);
void check_reset(void);
void check_free_scratch(void);
void load_reset(void);

#endif
