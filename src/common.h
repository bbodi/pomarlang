/* Shared declarations for the pomarlang compiler. */
#ifndef PMR_COMMON_H
#define PMR_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define NONE 0xffffffffu

typedef uint32_t u32;
typedef int32_t i32;
typedef uint8_t u8;
typedef uint16_t u16;
typedef int64_t i64;
typedef uint64_t u64;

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

/* Growable arrays: a pointer, a length and a capacity next to it. */
#define VEC(T) struct { T *v; u32 n, cap; }
/* x is evaluated first: it may itself push to the same array */
#define vpush(a, x) do { __typeof__(*(a).v) vp_x_ = (x); if ((a).n == (a).cap) { (a).cap = (a).cap ? (a).cap * 2 : 64; \
	(a).v = xrealloc((a).v, (size_t)(a).cap * sizeof *(a).v); } (a).v[(a).n++] = vp_x_; } while (0)
#define vgrow(a, k) do { while ((a).n + (k) > (a).cap) { (a).cap = (a).cap ? (a).cap * 2 : 64; \
	(a).v = xrealloc((a).v, (size_t)(a).cap * sizeof *(a).v); } } while (0)

void *xrealloc(void *p, size_t n);
void *xcalloc(size_t n);
char *xstrdup(const char *s);
char *xfmt(const char *f, ...);

/* ---- strings ---- */
typedef u32 StrId;
StrId intern(const char *s, u32 len);
StrId intern_hashed(const char *s, u32 len, u32 hash);   /* hash: FNV-1a 32 of the bytes */
StrId intern_c(const char *s);
/* the interned names, in chunks of SCHUNK: inline, as str_of is called everywhere */
#define SCHUNK 4096
#define SCHUNKS 8192
extern const char **sptr_chunks[SCHUNKS];
extern u32 *slen_chunks[SCHUNKS];
static inline const char *str_of(StrId id) { return sptr_chunks[id / SCHUNK][id % SCHUNK]; }
static inline u32 str_len(StrId id) { return slen_chunks[id / SCHUNK][id % SCHUNK]; }

/* ---- tokens ---- */
enum {
	T_EOF, T_NL, T_IDENT, T_TIDENT, T_INT, T_FLOAT, T_STR, T_CHAR, T_DIRECTIVE,
	T_STR_HEAD, T_STR_MID, T_STR_TAIL,   /* the pieces of "a ${x} b ${y} c": head "a ", mid " b ", tail " c" */
	/* punctuation */
	T_LPAREN, T_RPAREN, T_LBRACK, T_RBRACK, T_LBRACE, T_RBRACE, T_COMMA, T_DOT, T_COLON,
	T_COLONCOLON, T_SEMI, T_FATARROW, T_ARROW, T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT,
	T_EQEQ, T_NE, T_LT, T_LE, T_GT, T_GE, T_EQ, T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ,
	T_AMP, T_PIPE, T_CARET, T_SHL, T_SHR, T_DOTDOT, T_DOTDOTEQ, T_QUESTION, T_TILDE,
	/* keywords */
	T_KW_FIRST,
	T_FN = T_KW_FIRST, T_LET, T_MUT, T_SET, T_OWN, T_IF, T_THEN, T_ELSE, T_AS, T_LOOP, T_WHILE,
	T_FOR, T_IN, T_BREAK, T_CONTINUE, T_RETURN, T_STRUCT, T_UNION, T_ERROR, T_IMPORT, T_PUB,
	T_EXTERN, T_ARENA, T_AND, T_OR, T_NOT, T_ORELSE, T_TRUE, T_FALSE,
	/* numeric type keywords, in NumKind order */
	T_INT_T, T_UINT_T, T_USIZE_T, T_ISIZE_T, T_I8_T, T_I16_T, T_I32_T, T_I64_T,
	T_U8_T, T_U16_T, T_U32_T, T_U64_T, T_F32_T, T_F64_T, T_BOOL_T,
	T_COUNT
};

typedef struct { u8 kind; u8 pad; uint16_t mod; u32 off; } Tok;

typedef VEC(Tok) VecTok;
typedef VEC(u32) VecU32;
typedef VEC(u64) VecU64;
extern VecTok toks;
extern VecU32 tok_val;     /* per token: StrId for names and strings, index into nums for numbers */
extern VecU64 nums;        /* integer and float literal bits */
const char *tok_name(int kind);

/* ---- modules ---- */
typedef struct {
	char *path;       /* file path */
	char *src;        /* source text, NUL terminated */
	u32 src_len;
	StrId name;       /* last path segment */
	StrId import_path;
	u32 tok_first, tok_end;
	u32 root;         /* list node of top-level declarations */
	u32 *line_start; u32 nlines;
	int checked_sigs;
	int is_std;       /* std_dir/NAME.pmr: may declare #builtin; std_name is NAME, kept when a prelude module is renamed */
	StrId std_name;
	u32 unit;         /* the module this file belongs to: the index of its first file. name_linux.pmr and the
	                     like are files of module name, loaded right after it; declarations carry the unit */
	int is_test;      /* a _test file: part of its module only in a pomar test build */
	char *key;        /* on a unit's first file: the path without .pmr or OS suffix, to find the module again */
} Module;
typedef VEC(Module) VecModule;
extern VecModule mods;

int lex_module(u32 mod);
u32 lex_lazy_body(u32 tok);   /* lazy std: the tokens of a body the lexer skipped, at the end of toks */

/* ---- diagnostics ---- */
extern int n_errors;
extern int n_repaired;
extern int intern_threads;   /* set while codegen workers run: intern takes its lock only then */
extern u32 err_site, err_moved_from;   /* a generic instance of std being checked: where it was made, and the error's own place */
#define MAX_ERRORS 2000   /* every real error gets reported; this only stops a pass stuck repeating one */
extern void (*error_hook)(void);   /* called after each error, for context notes */
extern int errors_quiet;           /* count errors without printing them */
extern int phase_open;             /* a phase timing line waits for its time: an error printed now ends it first */
void phase_break(void);
void error_at(u32 tok, const char *fmt, ...);
void note_at(u32 tok, const char *fmt, ...);
void fatal(const char *fmt, ...);
void tok_pos(u32 tok, u32 *line, u32 *col);
u32 tok_len(u32 tok);              /* the length of the token's text in its file */
void prepare_line_starts(void);

/* Collected diagnostics, for the library (src/api.c): with diag_collect set, error_at and note_at
   append here instead of printing, and too many errors stop at diag_bail instead of exiting. */
enum { DIAG_ERROR, DIAG_NOTE };
typedef struct { u8 kind; u32 file, off, len; char *msg; } Diag;   /* file: a mods index, NONE for none */
typedef VEC(Diag) VecDiag;
extern VecDiag diags;
extern int diag_collect;
#include <setjmp.h>
extern jmp_buf *diag_bail;
void diag_reset(void);             /* no diagnostics and no errors */
void diag_print(const Diag *d);    /* as error_at prints it */

/* Starting over: each pass empties its tables and keeps their memory. The interner is kept. */
void lex_reset(void);
void parse_reset(void);
void types_reset(void);
void check_reset(void);
void load_reset(void);

#endif
