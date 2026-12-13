/* The compiler's front end as a library (pomarc.c, built as libpomarc.a by make lib): load a program,
 * check it, then ask about a place in a file. For an editor's language server.
 *
 * This header stands alone, so a C program includes it and links the library. pomarc.c says what each
 * call does, and how long ids and strings stay valid; a pomarlang program uses tools/pomarc instead.
 * Numbers are int64_t; a file is an index, a position a byte offset into its text; -1 is none. */
#ifndef PMR_POMARC_H
#define PMR_POMARC_H
#include <stdint.h>

/* ---- what crosses to a caller ---- */
typedef struct { const char *ptr; int64_t len; } PStr;        /* not NUL terminated; len -1 is none */
typedef struct { int64_t file, off, len; } PSpan;             /* file -1 is none */
typedef struct { int64_t file, off, len, kind; } PDiag;       /* kind: DIAG_ERROR, DIAG_NOTE or DIAG_WARNING */
typedef struct { int64_t off, len; PStr text; } PFix;         /* an edit in the diagnostic's file: off, len replaced by text */
typedef struct { int64_t off, len, sem, mods; } PToken;       /* sem: a SEM_*, mods: SM_* bits */
typedef struct { int64_t kind, off, len, pub; } POutline;     /* kind: D_FN, D_EXTERN, D_TYPE or D_STATIC */

/* What each token is, for semantic highlighting: SEM_* and the SM_* bits. Comments, which the lexer
 * drops, come back from the gaps between tokens; punctuation and newlines are SEM_NONE. */
enum { SEM_NONE = -1, SEM_NAMESPACE, SEM_TYPE, SEM_VARIANT, SEM_FUNCTION, SEM_METHOD, SEM_PARAM, SEM_VAR,
	SEM_FIELD, SEM_KEYWORD, SEM_STRING, SEM_NUMBER, SEM_COMMENT, SEM_OPERATOR, SEM_DIRECTIVE, SEM_TPARAM };
enum { SM_DECL = 1, SM_READONLY = 2, SM_STATIC = 4, SM_STD = 8, SM_MUT = 16, SM_MEMORY = 32 };

/* ---- the session: where things are, unsaved buffers, load and check ---- */
int64_t pc_set_memory(uint8_t *memory, int64_t bytes);
/* Optional separate scratch for reusing clean syntax across loads. Keep it alive until replaced.
 * Set NULL and zero to release it. Running out of cache space simply parses the remaining files. */
void pc_set_syntax_memory(uint8_t *memory, int64_t bytes);
int64_t pc_reused_syntax_files(void);
int64_t pc_memory_used(void);
int64_t pc_memory_peak(void);
void pc_set_std_dir(const uint8_t *p, int64_t n);
void pc_set_vendor_dir(const uint8_t *p, int64_t n);
void pc_set_import_dir(const uint8_t *p, int64_t n);
void pc_set_os(const uint8_t *p, int64_t n);
void pc_set_test(int64_t on);
void pc_overlay(const uint8_t *path, int64_t pn, const uint8_t *text, int64_t tn);
PStr pc_overlay_text(const uint8_t *path, int64_t pn);
void pc_overlay_drop(const uint8_t *path, int64_t pn);
void pc_reset(void);
int64_t pc_load(const uint8_t *root, int64_t n);
int64_t pc_check(void);
int64_t pc_out_of_memory(void);
PStr pc_same_process_recheck_twice(const uint8_t *root, int64_t n);

/* ---- files and modules ---- */
int64_t pc_file_count(void);
PStr pc_file_path(int64_t f);
PStr pc_file_text(int64_t f);
int64_t pc_file_module(int64_t f);
int64_t pc_file_find(const uint8_t *path, int64_t n);
PStr pc_module_name(int64_t m);

/* ---- diagnostics ---- */
int64_t pc_diag_count(void);
PDiag pc_diag(int64_t i);
PStr pc_diag_msg(int64_t i);
/* what an error is, so a quick fix never reads the message: common.h's DiagCode, 0 (DCODE_NONE) for the rest;
 * the name it is about; and the edits that answer it, which only DCODE_MARK_MISSING and DCODE_PAREN_RECEIVER have */
int64_t pc_diag_code(int64_t i);
PStr pc_diag_subject(int64_t i);
int64_t pc_diag_fix_count(int64_t i);
PFix pc_diag_fix(int64_t i, int64_t k);

/* ---- a place in a file: the token, node, declaration or module there ---- */
PSpan pc_token_at(int64_t f, int64_t off);
PSpan pc_tok_span(int64_t t);
int64_t pc_node_at(int64_t f, int64_t off);
int64_t pc_closed_at(int64_t f, int64_t off);
int64_t pc_node_kind(int64_t n);
PSpan pc_node_span(int64_t n);
int64_t pc_node_type(int64_t n);
int64_t pc_node_decl(int64_t n);
PSpan pc_node_def(int64_t n);
PSpan pc_variant_at(int64_t f, int64_t off);
int64_t pc_module_at(int64_t f, int64_t off);
PSpan pc_named_at(int64_t f, int64_t off);
int64_t pc_name_key(int64_t f, int64_t off);
int64_t pc_decl_at(int64_t f, int64_t off);
int64_t pc_receiver_type(int64_t f, int64_t off);
int64_t pc_enclosing(int64_t f, int64_t off);

/* ---- types ---- */
int64_t pc_type_count(void);
PStr pc_type_str(int64_t t);
int64_t pc_type_kind(int64_t t);
int64_t pc_type_decl(int64_t t);
int64_t pc_type_inner(int64_t t);
int64_t pc_type_is_mut_pointer(int64_t t);
int64_t pc_type_field_count(int64_t t);
PStr pc_type_field_name(int64_t t, int64_t i);
int64_t pc_type_field_type(int64_t t, int64_t i);
PSpan pc_type_field_span(int64_t t, int64_t i);
int64_t pc_type_field_private(int64_t t, int64_t i);

/* ---- declarations ---- */
/* Declaration slots include module discards. pc_decl_name is absent for these initializers. */
int64_t pc_decl_count(void);
int64_t pc_decl_kind(int64_t d);
int64_t pc_decl_flags(int64_t d);
PStr pc_decl_name(int64_t d);
int64_t pc_decl_module(int64_t d);
PSpan pc_decl_span(int64_t d);
int64_t pc_decl_type(int64_t d);
int64_t pc_decl_import(int64_t d);
int64_t pc_decl_root(int64_t d);
int64_t pc_decl_param_count(int64_t d);
PStr pc_decl_param_name(int64_t d, int64_t i);
int64_t pc_decl_param_type(int64_t d, int64_t i);
int64_t pc_decl_param_default(int64_t d, int64_t i);
int64_t pc_decl_ret(int64_t d);
PStr pc_decl_signature(int64_t d);
PSpan pc_decl_extent(int64_t d);

/* ---- text for a hover: doc comments, and what a name at a place means ---- */
PStr pc_doc_above(int64_t f, int64_t off);
PStr pc_decl_doc(int64_t d);
PStr pc_variant_text(int64_t f, int64_t off);
PStr pc_named_text(int64_t f, int64_t off);
PStr pc_own_word(int64_t f, int64_t off);

/* ---- lists: each query fills one list and returns its length; read it with pc_found ---- */
int64_t pc_found_count(void);
int64_t pc_found(int64_t i);
int64_t pc_module_decls(int64_t m);
int64_t pc_prelude_modules(void);
int64_t pc_refs(int64_t d);
int64_t pc_name_refs(int64_t key);
int64_t pc_scope(int64_t f, int64_t off);
int64_t pc_members(int64_t t, int64_t f);
/* how a parameter pc_takers found takes the value */
enum { TAKES_VALUE, TAKES_POINTER, TAKES_WRITABLE, TAKES_OWN };   /* x, &x for a *T, &mut x for a *mut T, own x */
int64_t pc_takers(int64_t t, int64_t f);

/* ---- rename: why a new name would not do, or none ---- */
PStr pc_rename_problem(int64_t f, int64_t off, const uint8_t *p, int64_t n);
PStr pc_label_rename_problem(int64_t f, int64_t off, const uint8_t *p, int64_t n);

/* ---- the tokens of a file, for an editor's highlighting; the words completion offers ---- */
int64_t pc_tokens(int64_t f);
PToken pc_token(int64_t i);
int64_t pc_word_count(void);
PStr pc_word(int64_t i);

/* ---- a text that need not be loaded: its outline, its formatted form ---- */
int64_t pc_outline(const uint8_t *src, int64_t n);
POutline pc_outline_item(int64_t i);
PStr pc_fmt(const uint8_t *src, int64_t n);

/* ---- memory: where arenas and heaps are made, and which one each call is given; a generic's body is skipped ---- */
enum { MR_UNRESOLVED, MR_PARAM, MR_SITE, MR_FIELD, MR_GLOBAL };   /* a source's root */
enum { MF_ITSELF, MF_ALLOCATOR, MF_TEMP };                        /* the root itself, its .allocator(), its .temp_begin() */
enum { MB_UNBOUND, MB_LOCAL, MB_FIELD, MB_GLOBAL };               /* what a site's arena or heap is put in */
enum { MK_ARENA, MK_HEAP };
enum { MRESET_NONE = -1, MRESET_FREE_ALL, MRESET_FREE_EVERYTHING, MRESET_TEMP_BEGIN };
/* root MR_PARAM, MR_GLOBAL: a is the declaration; MR_SITE: a is the create call's node; MR_FIELD: a is the struct
 * type, b the field's index; at: the expression's token; via: the local or global the argument reads, -1 for none */
typedef struct { int64_t root, a, b, form, via; PSpan at; } PMemSource;
/* bound MB_LOCAL, MB_GLOBAL: bound_a is the declaration; MB_FIELD: bound_a is the struct type, bound_b the field's
 * index; name.len -1 when no name = "..." is written; cap: the first argument's text */
typedef struct { int64_t node, kind; PStr name; PSpan call, cap; int64_t enclosing, bound, bound_a, bound_b, loop, block; } PMemSite;
/* param: the callee's parameter index, the receiver 0; loop, block, temp: the loops, block arguments and open temp
 * scopes around the call; reset: an MRESET_* for free_all, free_everything or temp_begin on its memory; scope: the
 * innermost loop body or block argument around the call, { to }, file -1 for none */
typedef struct { int64_t callee, param; PMemSource source; PSpan call; int64_t loop, block, temp, reset; PSpan scope; } PMemPass;
int64_t pc_memory_sites(void);
PMemSite pc_memory_site(int64_t i);
int64_t pc_memory_passes(int64_t d);
PMemPass pc_memory_pass(int64_t i);

#endif
