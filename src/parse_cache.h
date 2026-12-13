/* The editor supplies two scratch regions for successive loads. All pointers in a generation
   expire together. A record only describes a clean file, before type checking rewrites its AST. */
typedef struct {
    u32 tokens, numbers, nodes, extra, generics, cases;
} SyntaxMark;

typedef struct SyntaxFile {
    struct SyntaxFile *next;
    SyntaxMark at, count;
    u32 module, root, source_len, path_len, lexed, mode;
    int has_use, has_extern;
    /* Followed by path, source, tokens, token values, numbers, nodes, extra, generics and cases.
       Read with memcpy: a text of odd length leaves the array images unaligned. */
} SyntaxFile;

static struct {
    u8 *region[2];
    size_t capacity, used;
    unsigned current;
    SyntaxFile *first, *last, *reader;
    u32 reused;
} syntax_cache;

void parse_cache_set(u8 *memory, size_t bytes) {
    memset(&syntax_cache, 0, sizeof syntax_cache);
    size_t alignment = sizeof(void *);
    size_t pad = (-(uintptr_t)memory) & (alignment - 1);
    if (!memory || bytes <= pad) return;
    size_t capacity = ((bytes - pad) / 2) & ~(alignment - 1);
    if (capacity < sizeof(SyntaxFile)) return;
    syntax_cache.region[0] = memory + pad;
    syntax_cache.region[1] = memory + pad + capacity;
    syntax_cache.capacity = capacity;
}

void parse_cache_forget(void) { syntax_cache.first = syntax_cache.last = syntax_cache.reader = NULL; }

void parse_cache_begin(void) {
    syntax_cache.reader = syntax_cache.first;
    syntax_cache.first = syntax_cache.last = NULL;
    syntax_cache.used = syntax_cache.reused = 0;
    syntax_cache.current ^= 1;
}

u32 parse_cache_reused(void) { return syntax_cache.reused; }

static SyntaxMark syntax_mark(void) {
    SyntaxMark m = {toks.n, nums.n, nodes.n, extra.n, generics.n, case_checks.n};
    return m;
}

static void copy_image(u8 **dst, const void *src, size_t size) {
    if (size) memcpy(*dst, src, size);
    *dst += size;
}

/* Do not cache a parse that read another file or folded the current build configuration. */
static int external_syntax(const Module *m) {
    for (u32 t = m->tok_first; t < m->tok_end; t++) if (K(t) == T_DIRECTIVE) {
        const char *name = str_of(TOKSTR(t));
        if (!strcmp(name, "#embed") || !strcmp(name, "#build")) return 1;
    }
    return 0;
}

static void remember_syntax(u32 mi, u32 mode, SyntaxMark at, int has_use) {
    Module *m = &mods.v[mi];
    SyntaxMark n = {toks.n - at.tokens, nums.n - at.numbers, nodes.n - at.nodes,
        extra.n - at.extra, generics.n - at.generics, case_checks.n - at.cases};
    size_t pn = strlen(m->path);
    u64 bytes = sizeof(SyntaxFile) + (u64)pn + m->src_len + (u64)n.tokens * (sizeof(Tok) + sizeof(u32))
        + (u64)n.numbers * sizeof(u64) + (u64)n.nodes * sizeof(Node)
        + ((u64)n.extra + n.generics + n.cases) * sizeof(u32);
    bytes = (bytes + sizeof(void *) - 1) & ~(u64)(sizeof(void *) - 1);
    if (bytes > syntax_cache.capacity - syntax_cache.used || external_syntax(m)) return;
    SyntaxFile *f = (SyntaxFile *)(syntax_cache.region[syntax_cache.current] + syntax_cache.used);
    *f = (SyntaxFile){NULL, at, n, mi, m->root, m->src_len, (u32)pn, m->tok_end - m->tok_first, mode, has_use, m->c_binding};
    if (syntax_cache.last) syntax_cache.last->next = f; else syntax_cache.first = f;
    syntax_cache.last = f;
    syntax_cache.used += (size_t)bytes;
    u8 *dst = (u8 *)(f + 1);
    copy_image(&dst, m->path, pn);
    copy_image(&dst, m->src, m->src_len);
#define SAVE(vec, start, count) do { if (count) copy_image(&dst, (vec).v + (start), (size_t)(count) * sizeof *(vec).v); } while (0)
    SAVE(toks, at.tokens, n.tokens);
    SAVE(tok_val, at.tokens, n.tokens);
    SAVE(nums, at.numbers, n.numbers);
    SAVE(nodes, at.nodes, n.nodes);
    SAVE(extra, at.extra, n.extra);
    SAVE(generics, at.generics, n.generics);
    SAVE(case_checks, at.cases, n.cases);
#undef SAVE
}

static int reuse_syntax(u32 mi, u32 mode, SyntaxMark at, int *has_use) {
    Module *m = &mods.v[mi];
    SyntaxFile *f = syntax_cache.reader;
    while (f && f->module < mi) f = f->next;
    syntax_cache.reader = f;
    if (!f || f->module != mi || f->mode != mode || f->source_len != m->src_len || f->path_len != strlen(m->path)) return 0;
    const u8 *src = (const u8 *)(f + 1);
    if (memcmp(src, m->path, f->path_len) || memcmp(src + f->path_len, m->src, m->src_len)) return 0;
    src += f->path_len + m->src_len;
    /* Names are interned across resets. Numbers can move. Node and extra records carry absolute
       indices of several kinds, so only restore them if all the bases they address still match. */
    int tree = at.tokens == f->at.tokens && at.numbers == f->at.numbers && at.nodes == f->at.nodes && at.extra == f->at.extra;
    u32 nt = tree ? f->count.tokens : f->lexed;
#define RESTORE(vec, take, stored) do { \
    u32 amount = (take); \
    if (amount) { \
        vgrow(vec, amount); \
        memcpy((vec).v + (vec).n, src, (size_t)amount * sizeof *(vec).v); \
        (vec).n += amount; \
    } \
    src += (size_t)(stored) * sizeof *(vec).v; \
} while (0)
    RESTORE(toks, nt, f->count.tokens);
    RESTORE(tok_val, nt, f->count.tokens);
    RESTORE(nums, f->count.numbers, f->count.numbers);
    m->tok_first = at.tokens;
    m->tok_end = at.tokens + f->lexed;
    if (!tree) {
        if (at.numbers != f->at.numbers) for (u32 t = at.tokens; t < m->tok_end; t++)
            if (K(t) == T_INT || K(t) == T_FLOAT || K(t) == T_CHAR)
                tok_val.v[t] = at.numbers + (tok_val.v[t] - f->at.numbers);
        return 1;
    }
    RESTORE(nodes, f->count.nodes, f->count.nodes);
    RESTORE(extra, f->count.extra, f->count.extra);
    RESTORE(generics, f->count.generics, f->count.generics);
    RESTORE(case_checks, f->count.cases, f->count.cases);
#undef RESTORE
    parse_flags_reset();
    mod_id = mi;
    P = m->tok_end - 1;
    m->c_binding = f->has_extern;
    if (m->is_std && m->c_binding) m->quiet_lints = 1;
    m->root = f->root;
    *has_use = f->has_use;
    syntax_cache.reused++;
    return 2;
}

void parse_loaded_file(u32 mi) {
    SyntaxMark at = syntax_mark();
    u32 mode = (mods.v[mi].is_std ? 1u : 0u) | (mods.v[mi].quiet_lints ? 2u : 0u) | (parse_lazy_std ? 4u : 0u);
    u32 diagnostics = diags.n, errors = n_errors;
    int previously_used = parsed_use, file_used = 0;
    int reused = syntax_cache.capacity ? reuse_syntax(mi, mode, at, &file_used) : 0;
    if (!reused) {
        ZONE("lex", mods.v[mi].path);
        lex_module(mi);
        ZONE_END();
    }
    if (reused < 2) {
        ZONE("parse file", mods.v[mi].path);
        parsed_use = 0;
        parse_module(mi);
        file_used = parsed_use;
        ZONE_END();
    }
    parsed_use = previously_used || file_used;
    if (syntax_cache.capacity && diagnostics == diags.n && errors == n_errors)
        remember_syntax(mi, mode, at, file_used);
}
