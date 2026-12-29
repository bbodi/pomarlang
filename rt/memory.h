/* Arenas and heaps are pomar code: std/mem.pmr and std/heap.pmr. The runtime keeps what pomar
 * cannot do itself: address space from the OS, the list of reserved ranges that the debug pointer
 * checks and the failure messages look up, and the Allocator calls that compiled containers make. */
/* std/mem.pmr's Request enum: a one-byte tag (the variant's index), then the variant's fields from offset 8. */
enum { RQ_ALLOC, RQ_RESIZE, RQ_FREE, RQ_FREE_ALL, RQ_IS_OWNER };
typedef struct {
	u8 tag, pad[7];
	union {
		struct { i64 size, align; } alloc;
		struct { u64 memory; i64 old_size, new_size, align; } resize;
		struct { u64 memory; } free, is_owner;
	};
} RtRequest;
/* SourceCodeLocation: file as a Str, then the line */
typedef struct { u64 file; i64 file_len, line; } RtLoc;
typedef struct { u64 handler, state; } RtAllocator;
typedef void *(*RtHandler)(void *state, RtRequest request, RtLoc loc);
/* std/mem.pmr's Usage record, at the start of an arena's or a heap's range. */
typedef struct { i64 cap, used, peak, allocations, reach, limit; const char *over_file; i64 over_line, resets; } RtMemoryHead;
#define RT_USAGE_BYTES ((sizeof(RtMemoryHead) + 63) & ~(size_t)63)   /* std/mem.pmr USAGE_BYTES */
/* One reserved range: an arena or a heap. cap counts extra, the room a debug build's soft cap adds. */
typedef struct {
	u8 *base, *committed; size_t cap, extra; RtMemoryHead *head;
	int heap;
	char name[160];
} RtMemory;
#define RT_MEMORY_MAX 1024
static RtMemory rt_memories[RT_MEMORY_MAX];
static int rt_memory_count;
#ifndef __wasm__
static rt_mutex memory_lock = RT_MUTEX_INIT;
#define MEMORY_LOCK() mu_lock(&memory_lock)
#define MEMORY_UNLOCK() mu_unlock(&memory_lock)
#else
#define MEMORY_LOCK() ((void)0)
#define MEMORY_UNLOCK() ((void)0)
static uintptr_t memory_wasm_top;
#endif
static void memory_fail(const char *s, const char *file, i64 line) { rt_panic(s, (i64)strlen(s), file, line); }
#ifndef __wasm__
#define MEMORY_REGIONS 16
/* Ranges of similar size share a reserved block of equal slots, so finding the range of an address
 * is one division. */
typedef struct { u8 *base; size_t bytes; int shift, count; RtMemory *owner[MEMORY_REGIONS]; } RtMemoryBlock;
static RtMemoryBlock memory_blocks[RT_MEMORY_MAX];
static int memory_block_count;
static RtMemory *memory_in_block(RtMemoryBlock *block, uintptr_t p) {
	uintptr_t off = p - (uintptr_t)block->base; if (off >= block->bytes) return 0;
	RtMemory *b = block->owner[off >> block->shift];
	return b && p - (uintptr_t)b->base < b->cap ? b : 0;
}
#endif
static RtMemory *memory_of(uintptr_t p) {
#ifndef __wasm__
	for (int i = 0; i < memory_block_count; i++) { RtMemory *b = memory_in_block(&memory_blocks[i], p); if (b) return b; }
#else
	for (int i = 0; i < rt_memory_count; i++) if (p - (uintptr_t)rt_memories[i].base < rt_memories[i].cap) return &rt_memories[i];
#endif
	return 0;
}
static TLS uintptr_t memory_death_sp;
/* why memory dies, for the trap's message: null for a free or a reset */
static TLS const char *memory_death_cause;
#if defined(__GNUC__) || defined(__clang__)
#define MEMORY_CALLER_SP ((uintptr_t)__builtin_frame_address(0) + 2 * sizeof(void *))
#else
#define MEMORY_CALLER_SP ((uintptr_t)_AddressOfReturnAddress() + sizeof(void *))
#endif
static void memory_trap_pointers(RtMemory *b, u8 *lo, u8 *hi, const char *file, i64 line);
static void memory_fill_dead(u8 *lo, u8 *hi);
static void memory_die(RtMemory *b, u8 *lo, u8 *hi, const char *file, i64 line);
/* A runtime entry that pomar code calls: frames below its caller are dead while memory dies inside it.
 * The outermost entry sets it, so the runtime's own frames, which may hold the dying pointer, are never poisoned.
 * why, when not null, says why memory dies in it. Release builds poison nothing. */
#ifndef PMR_RELEASE
#define MEMORY_ENTER(why) uintptr_t death_saved = memory_death_sp; const char *cause_saved = memory_death_cause; \
	if (!death_saved) memory_death_sp = MEMORY_CALLER_SP; memory_death_cause = (why) ? (why) : cause_saved
#define MEMORY_LEAVE() (memory_death_sp = death_saved, memory_death_cause = cause_saved)
#else
#define MEMORY_ENTER(why) ((void)0)
#define MEMORY_LEAVE() ((void)0)
#endif

/* A range of cap bytes for an arena or a heap, named name, or after the line that reserved it,
 * plus extra bytes past the cap where a debug build lets it run on. */
u8 *rt_memory_range(i64 cap, i64 extra, const u8 *name, i64 name_len, const char *kind, const char *file, i64 line) {
	if (cap <= 0 || extra < 0 || (u64)cap > SIZE_MAX - 4095 - (u64)extra) memory_fail("invalid memory capacity", file, line);
	size_t declared = (size_t)cap; cap += extra;
	MEMORY_LOCK(); if (rt_memory_count == RT_MEMORY_MAX) { MEMORY_UNLOCK(); memory_fail("too many arenas and heaps", file, line); }
	RtMemory *b = &rt_memories[rt_memory_count]; size_t bytes = ((size_t)cap + 4095) & ~(size_t)4095;
#ifdef __wasm__
	if (!memory_wasm_top) memory_wasm_top = (uintptr_t)image;
	if (bytes > UINT32_MAX - memory_wasm_top) { MEMORY_UNLOCK(); memory_fail("cannot reserve memory", file, line); }
	b->base = (u8 *)memory_wasm_top; memory_wasm_top += bytes;
#else
	int shift = 32; while (shift < 60 && ((u64)1 << shift) < (u64)cap) shift++;
	if (shift >= 60) { MEMORY_UNLOCK(); memory_fail("memory capacity exceeds address space", file, line); }
	RtMemoryBlock *block = 0;
	for (int i = 0; i < memory_block_count; i++)
		if (memory_blocks[i].shift == shift && memory_blocks[i].count < MEMORY_REGIONS) { block = &memory_blocks[i]; break; }
	if (!block) {
		block = &memory_blocks[memory_block_count]; block->bytes = ((size_t)1 << shift) * MEMORY_REGIONS; block->shift = shift;
		block->base = plat_reserve(block->bytes);
		if (block->base == RESERVE_FAILED) { MEMORY_UNLOCK(); memory_fail("cannot reserve memory", file, line); }
		memory_block_count++;
	}
	b->base = block->base + ((size_t)block->count << shift); block->owner[block->count++] = b;
	(void)bytes;
#endif
	int is_thread = kind && kind[0] == 't';
	b->heap = kind && kind[0] == 'h'; b->cap = (size_t)cap; b->extra = b->cap - declared; b->committed = b->base; b->head = is_thread ? 0 : (RtMemoryHead *)b->base;
	if (name_len > 0) { size_t n = (size_t)name_len < sizeof b->name - 1 ? (size_t)name_len : sizeof b->name - 1; memcpy(b->name, name, n); b->name[n] = 0; }
	else {
		/* "the arena reserved at main.pmr:12" */
		size_t n = 0, cap = sizeof b->name - 1; const char *parts[3] = {"the ", kind, " reserved at "};
		for (int k = 0; k < 3; k++) for (const char *c = parts[k]; *c && n < cap; c++) b->name[n++] = *c;
		for (const char *c = file ? file : "?"; *c && n < cap; c++) b->name[n++] = *c;
		char ln[32]; int k = fmt_i64(line, ln); if (n < cap) b->name[n++] = ':'; for (int j = 0; j < k && n < cap; j++) b->name[n++] = ln[j];
		b->name[n] = 0;
	}
	int index = rt_memory_count++; MEMORY_UNLOCK();
	if (memtrace_on && !is_thread) memtrace_memory(index, kind, file, line);
	return b->base;
}
/* Makes the range's first end bytes usable and gives how many are: all of them where the OS
 * commits pages on first touch, else at least end. */
i64 rt_memory_commit(u8 *base, i64 end) {
	RtMemory *b = memory_of((uintptr_t)base); if (!b) return 0;
	plat_commit(b->base, &b->committed, b->base + end, b->cap);
#if defined(_WIN32) || defined(__wasm__)
	return (i64)(b->committed - b->base);
#else
	/* commit_now touches this whole prefix, even if the allocator never hands it out. */
	if (b->committed < b->base + end) b->committed = b->base + end;
	return (i64)b->cap;
#endif
}
/* lo..hi of a range is reset or freed: debug builds poison the pointers still stored into it. */
void rt_memory_die(u8 *lo, u8 *hi, const char *file, i64 line) {
	if (hi <= lo) return;
	RtMemory *b = memory_of((uintptr_t)lo); if (!b) return;
	MEMORY_ENTER(0); memory_die(b, lo, hi, file, line); MEMORY_LEAVE();
}
/* The first used data bytes of the range die, and every page past the first goes back to the OS. The first page
 * holds the Usage record. Gives how many data bytes are usable now, as rt_memory_commit does. */
i64 rt_memory_release(u8 *base, i64 used, const char *file, i64 line) {
	RtMemory *b = memory_of((uintptr_t)base); if (!b || base != b->base || !b->head) return 0;
	u8 *data = b->base + RT_USAGE_BYTES;
	size_t room = b->cap - RT_USAGE_BYTES, dying = used > 0 ? (size_t)used : 0; if (dying > room) dying = room;
	u8 *hi = data + dying;
	MEMORY_ENTER(0);
#ifdef __wasm__
	if (dying) memory_die(b, data, hi, file, line);
#else
	/* touched pages can lie past hi: after a temp_end, a plain free_all or a commit_now */
	size_t page = plat_page_size(), end = RT_USAGE_BYTES + (size_t)b->head->reach, committed = (size_t)(b->committed - b->base);
	if (end < committed) end = committed;
	if (end < RT_USAGE_BYTES + dying) end = RT_USAGE_BYTES + dying;
	end = (end + page - 1) & ~(page - 1); if (end > b->cap) end = b->cap;
#ifdef _WIN32
	if (end > committed) end = committed;
#endif
	u8 *page1 = b->base + page, *rel_end = b->base + end;
	if (dying) memory_trap_pointers(b, data, hi, file, line);
	/* forget the records of places in the tail too: a later death would read them, and Windows unmaps the page */
	if (rel_end > page1 && rel_end > hi) memory_trap_pointers(b, hi, rel_end, file, line);
	/* fill only what stays: a fill of the released pages would fault them in first */
	if (rel_end > page1 && plat_release_pages(page1, rel_end)) {
		memory_fill_dead(data, hi < page1 ? hi : page1);
		if (b->committed > page1) b->committed = page1;
	} else memory_fill_dead(data, hi);
#endif
	MEMORY_LEAVE();
#if defined(_WIN32) || defined(__wasm__)
	return b->committed > data ? (i64)(b->committed - data) : 0;
#else
	return (i64)room;
#endif
}
void rt_memory_zero(u8 *p, i64 n) { if (n > 0) memset(p, 0, (size_t)n); }
void rt_memory_move(u8 *dst, const u8 *src, i64 n) { if (n > 0) memmove(dst, src, (size_t)n); }
i64 rt_memory_count_all(void) { return rt_memory_count; }
const char *rt_memory_name(i64 i) { return i >= 0 && i < rt_memory_count ? rt_memories[i].name : ""; }
RtMemoryHead *rt_memory_head(i64 i) { return i >= 0 && i < rt_memory_count ? rt_memories[i].head : 0; }
/* Bytes of range i that hold a page of memory now, or -1 where the OS cannot tell (Windows, wasm).
 * Only the header, handed-out bytes and the prefix touched by commit_now can be resident. */
i64 rt_memory_resident(i64 i) {
#if defined(_WIN32) || defined(__wasm__)
	(void)i; return -1;
#else
	if (i < 0 || i >= rt_memory_count || !rt_memories[i].head) return -1;
	RtMemory *m = &rt_memories[i];
	size_t page = (size_t)sysconf(_SC_PAGESIZE), end = RT_USAGE_BYTES + (size_t)m->head->reach;
	size_t committed = (size_t)(m->committed - m->base);
	if (end < committed) end = committed;
	if (end > m->cap) end = m->cap;
	size_t pages = (end + page - 1) / page, resident = 0;
#ifdef __APPLE__
	char vec[4096];
#else
	unsigned char vec[4096];
#endif
	for (size_t at = 0; at < pages; at += sizeof vec) {
		size_t n = pages - at < sizeof vec ? pages - at : sizeof vec;
		if (mincore(m->base + at * page, n * page, vec) != 0) return -1;
		for (size_t k = 0; k < n; k++) resident += vec[k] & 1;
	}
	return (i64)(resident * page);
#endif
}

/* The range an arena's or a heap's allocator works on. Their state (std/mem.pmr Arena, std/heap.pmr
 * Heap) starts with a pointer to the Usage record at the start of their range. */
static RtMemory *memory_of_allocator(RtAllocator *a) {
	if (!a || !a->state || a->handler == 0) return 0;
	u64 usage; memcpy(&usage, (void *)(uintptr_t)a->state, 8);
	RtMemory *b = memory_of((uintptr_t)usage); return b && (uintptr_t)b->head == (uintptr_t)usage ? b : 0;
}
static RtLoc memory_loc(const char *file, i64 line) {
	RtLoc l; l.file = (u64)(uintptr_t)file; l.file_len = file ? (i64)strlen(file) : 0; l.line = line; return l;
}
/* panics: the allocator has no room for size bytes, naming it when it is an arena or a heap */
void rt_allocation_failed(RtAllocator *a, i64 size, const char *file, i64 line) {
	char msg[400]; size_t n = 0; memcpy(msg, "allocation of ", 14); n = 14;
	n += (size_t)fmt_i64(size, msg + n); memcpy(msg + n, " bytes failed: ", 15); n += 15;
	RtMemory *b = memory_of_allocator(a); const char *name = b ? b->name : "the allocator";
	size_t k = strlen(name); if (k > 180) k = 180; memcpy(msg + n, name, k); n += k; memcpy(msg + n, " is full", 8); n += 8;
	if (b && b->head && b->head->limit > b->head->cap) {
		/* a debug build ran past the cap and hit the soft limit */
		const char *t = ", past its cap of "; memcpy(msg + n, t, strlen(t)); n += strlen(t); n += (size_t)fmt_i64(b->head->cap, msg + n);
		t = " bytes up to the debug build's limit of "; memcpy(msg + n, t, strlen(t)); n += strlen(t); n += (size_t)fmt_i64(b->head->limit, msg + n);
	}
	rt_panic(msg, (i64)n, file, line);
}
static void *memory_ask(RtAllocator *a, RtRequest r, const char *file, i64 line) {
	if (!a || !a->handler) memory_fail("null allocator", file, line);
	return ((RtHandler)(uintptr_t)a->handler)((void *)(uintptr_t)a->state, r, memory_loc(file, line));
}
static int memory_owns(RtAllocator *a, void *p, const char *file, i64 line) {
	RtRequest r = {0}; r.tag = RQ_IS_OWNER; r.is_owner.memory = (u64)(uintptr_t)p;
	return memory_ask(a, r, file, line) != 0;
}
void *rt_alloc_in(RtAllocator *a, i64 size, i64 align, const char *file, i64 line) {
	if (size == 0) return 0;  /* an empty container needs no memory; ensure_cap and free take the null */
	RtRequest r = {0}; r.tag = RQ_ALLOC; r.alloc.size = size; r.alloc.align = align;
	void *p = memory_ask(a, r, file, line); if (!p) rt_allocation_failed(a, size, file, line); return p;
}
static void memory_check_owner(RtAllocator *a, void *p, const char *file, i64 line) {
#ifndef PMR_RELEASE
	if (p && !memory_owns(a, p, file, line)) memory_fail("the buffer does not belong to this allocator", file, line);
#else
	(void)a; (void)p; (void)file; (void)line;
#endif
}
/* An arena keeps the bytes a container moved out of or freed: a debug build lets them die all the same, so the
 * pointers stored into them trap. A heap's own free does it for a heap. */
static void memory_retire(RtAllocator *a, void *p, i64 size, const char *file, i64 line) {
#ifndef PMR_RELEASE
	RtMemory *b = memory_of_allocator(a);
	if (b && !b->heap && p && size > 0) memory_die(b, (u8 *)p, (u8 *)p + size, file, line);
#else
	(void)a; (void)p; (void)size; (void)file; (void)line;
#endif
}
void *rt_resize_in(RtAllocator *a, void *p, i64 old_size, i64 size, i64 align, const char *file, i64 line) {
	memory_check_owner(a, p, file, line);
	MEMORY_ENTER("grew and moved");
	RtRequest r = {0}; r.tag = RQ_RESIZE; r.resize.memory = (u64)(uintptr_t)p; r.resize.old_size = old_size; r.resize.new_size = size; r.resize.align = align;
	void *q = memory_ask(a, r, file, line); if (!q) rt_allocation_failed(a, size, file, line);
	if (q != p) memory_retire(a, p, old_size, file, line);
	MEMORY_LEAVE(); return q;
}
void rt_free_in(RtAllocator *a, void *p, i64 size, const char *file, i64 line) {
	if (!p) return;
	memory_check_owner(a, p, file, line); MEMORY_ENTER(0);
	RtRequest r = {0}; r.tag = RQ_FREE; r.free.memory = (u64)(uintptr_t)p; memory_ask(a, r, file, line);
	memory_retire(a, p, size, file, line); MEMORY_LEAVE();
}
void rt_free_everything(RtAllocator *a, const char *file, i64 line) { RtRequest r = {0}; r.tag = RQ_FREE_ALL; memory_ask(a, r, file, line); }
/* std/mem.pmr supplies its build default only for native soft-cap builds. */
typedef enum { REPORT_OFF, REPORT_ANOMALIES, REPORT_ACTIVE, REPORT_ALL, REPORT_UNAVAILABLE } ReportMode;
static int memory_report_default = REPORT_UNAVAILABLE;
void rt_memory_report_mode(i64 mode) { atomic_xchg_int(&memory_report_default, (int)mode); }
/* The report's temp scopes: one per arena, temp_begin line and enclosing scope, however often it ran.
 * Ids count from 1; 0 is "no scope", -1 one past the table, and its scopes inside are dropped too. */
#define TEMP_SCOPE_MAX 4096
#define TEMP_SCOPE_BUCKETS 8192
typedef struct { RtMemoryHead *head; const char *file; i64 line, runs, kept, peak; int parent, next; } RtTempScope;
static RtTempScope temp_scopes[TEMP_SCOPE_MAX + 1];
static int temp_scope_hash[TEMP_SCOPE_BUCKETS];
static int temp_scope_count;
static i64 temp_scope_dropped;
static int temp_scope_find(size_t k, RtMemoryHead *head, i64 parent, const char *file, i64 line) {
	int id = atomic_load_int(&temp_scope_hash[k]);
	for (; id; id = temp_scopes[id].next) {
		RtTempScope *t = &temp_scopes[id];
		if (t->head == head && t->parent == parent && t->line == line && (t->file == file || !strcmp(t->file, file))) break;
	}
	return id;
}
i64 rt_memory_temp_begin(RtMemoryHead *head, i64 parent, const char *file, i64 line) {
	if (parent < 0) { temp_scope_dropped++; return -1; }
	if (!file) file = "";
	size_t k = (((uintptr_t)head >> 6) * 31 + (size_t)parent * 131 + (size_t)line * 7) & (TEMP_SCOPE_BUCKETS - 1);
	/* a scope seen before is found without the lock: an entry is complete before its bucket names it */
	int id = temp_scope_find(k, head, parent, file, line); if (id) return id;
	MEMORY_LOCK();
	id = temp_scope_find(k, head, parent, file, line);
	if (!id && temp_scope_count < TEMP_SCOPE_MAX) {
		id = temp_scope_count + 1; RtTempScope *t = &temp_scopes[id];
		t->head = head; t->file = file; t->line = line; t->parent = (int)parent; t->next = temp_scope_hash[k];
		temp_scope_count = id; atomic_xchg_int(&temp_scope_hash[k], id);
	}
	if (!id) { temp_scope_dropped++; id = -1; }
	MEMORY_UNLOCK();
	return id;
}
void rt_memory_temp_end(i64 id, i64 peak, i64 kept) {
	if (id < 1 || id > temp_scope_count) return;
	RtTempScope *t = &temp_scopes[id]; t->runs++; t->kept += kept != 0; if (peak > t->peak) t->peak = peak;
}
#ifndef __wasm__
static ReportMode report_mode(void) {
	ReportMode mode = (ReportMode)atomic_load_int(&memory_report_default);
	if (mode == REPORT_UNAVAILABLE) return REPORT_OFF;
	const char *env = getenv("POMAR_MEMREPORT");
	if (!env) return mode;
	if (!strcmp(env, "0")) return REPORT_OFF;
	if (!strcmp(env, "1")) return REPORT_ACTIVE;
	if (!strcmp(env, "all")) return REPORT_ALL;
	return mode;
}
/* "3.2 MB": one decimal below ten units, none above */
static const char *report_size(i64 v, char *out) {
	if (v < 0) return "-";
	static const char *units[] = {"B", "KB", "MB", "GB", "TB"}; int u = 0; i64 unit = 1;
	while (u < 4 && v >= unit * 1024) { unit *= 1024; u++; }
	int n = 0;
	if (u == 0) n = fmt_i64(v, out);
	else {
		i64 tenths = (v / (unit / 1024) * 10 + 512) / 1024;   /* v/unit to a tenth, without overflowing */
		if (tenths >= 100 || tenths % 10 == 0) n = fmt_i64((tenths + 5) / 10, out);
		else { n = fmt_i64(tenths / 10, out); out[n++] = '.'; out[n++] = (char)('0' + tenths % 10); }
	}
	out[n++] = ' '; for (const char *c = units[u]; *c; c++) out[n++] = *c; out[n] = 0; return out;
}
static const char *report_percent(i64 value, i64 total, char out[32]) {
	if (total <= 0) return "-";
	double percent = 100.0 * value / total;
	if (value > 0 && percent < 1) return "<1%";
	snprintf(out, 32, "%lld%%", (long long)percent);
	return out;
}
/* where the counts start on head's scope lines: past the longest "temp at file:line" shown */
static int report_scope_col(RtMemoryHead *head, int col) {
	char b[24];
	for (int id = 1; id <= temp_scope_count; id++) {
		RtTempScope *t = &temp_scopes[id]; if (t->head != head || t->runs == 0 || t->peak < head->peak / 20 + (head->peak % 20 != 0)) continue;
		int depth = 1; for (int p = t->parent; p > 0 && depth < 17; p = temp_scopes[p].parent) depth++;
		int w = 2 + 2 * depth + 8 + (int)strlen(t->file) + 1 + fmt_i64(t->line, b) + 2; if (w > col) col = w;
	}
	return col < 120 ? col : 120;
}
/* head's temp scopes inside parent, and theirs below, depth 1 at the top; scopes under 5% of the
 * arena's peak are left out with what is inside them, and counted in *hidden */
static void report_scopes(RtMemoryHead *head, int parent, int depth, int col, int *hidden) {
	char size[48];
	for (int id = 1; id <= temp_scope_count; id++) {
		RtTempScope *t = &temp_scopes[id]; if (t->head != head || t->parent != parent || t->runs == 0) continue;
		if (t->peak < head->peak / 20 + (head->peak % 20 != 0)) { (*hidden)++; continue; }
		int width = fprintf(stderr, "%*stemp at %s:%lld", 2 + 2 * depth, "", t->file, (long long)t->line);
		fprintf(stderr, "%*s%lld %s, up to %s", col > width + 2 ? col - width : 2, "",
			(long long)t->runs, t->runs == 1 ? "time" : "times", report_size(t->peak, size));
		if (t->kept) fprintf(stderr, ", kept %lld %s", (long long)t->kept, t->kept == 1 ? "time" : "times");
		fputc('\n', stderr);
		if (depth < 16) report_scopes(head, id, depth + 1, col, hidden);
	}
}
/* Leave a quarter above reach, round up to a convenient size, and only suggest increases. */
static i64 report_suggest(RtMemoryHead *h) {
	i64 t = h->reach + (h->reach + 3) / 4;
	if (t <= h->cap) t = h->cap + 1;
	i64 p = 1; while (p <= t / 2) p *= 2;
	i64 step = p / 4 < 1024 ? 1024 : p / 4;
	return (t + step - 1) / step * step;
}
static int report_tight(RtMemoryHead *h) { return h->cap > 0 && h->reach >= h->cap - h->cap / 5; }
static int report_show(ReportMode mode, RtMemory *m) {
	RtMemoryHead *h = m->head;
	if (mode == REPORT_ALL) return 1;
	if (mode == REPORT_ACTIVE) return h->allocations > 0;
	return report_tight(h) || (m->heap && h->peak > 0 && h->reach - h->peak >= (h->peak + 3) / 4);
}
static void report_row(RtMemory *m, int name_w, i64 resident, ReportMode mode) {
	RtMemoryHead *h = m->head;
	char cap[48], peak[48], rss[48], used[48], pct[32], size[48];
	fprintf(stderr, "  %-*s  %-5s  %7s  %7s  %4s  %8s  %7s  %7lld  %6lld", name_w, m->name, m->heap ? "heap" : "arena",
		report_size(h->cap, cap), report_size(h->peak, peak), report_percent(h->reach, h->cap, pct),
		report_size(resident, rss), report_size(h->used, used),
		(long long)h->allocations, (long long)h->resets);
	if (report_tight(h)) {
		if (h->over_file) fprintf(stderr, "  over its cap from %s:%lld, where --release fails", h->over_file, (long long)h->over_line);
		else fputs("  near cap", stderr);
		fprintf(stderr, ", suggested >= %s", report_size(report_suggest(h), size));
	}
	if (m->heap && h->reach > h->peak && h->peak > 0)
		fprintf(stderr, "  reach %s (%s over peak from holes)", report_size(h->reach, size), report_percent(h->reach - h->peak, h->peak, pct));
	if (!h->allocations) fputs("  no allocations this run", stderr);
	fputc('\n', stderr);
	if (mode != REPORT_ANOMALIES && !m->heap && h->peak > 0) {
		int hidden = 0; report_scopes(h, 0, 1, report_scope_col(h, name_w + 11), &hidden);
		if (hidden) fprintf(stderr, "    and %d temp scope%s under 5%% of the peak\n", hidden, hidden == 1 ? "" : "s");
	}
}
static void memory_report(void) {
	ReportMode mode = report_mode();
	if (mode == REPORT_OFF) return;
	int ranges = 0, active = 0, shown = 0, name_w = 4;
	for (int i = 0; i < rt_memory_count; i++) {
		RtMemory *m = &rt_memories[i]; if (!m->head) continue;
		ranges++;
		if (m->head->allocations) active++;
		if (!report_show(mode, m)) continue;
		shown++;
		int w = (int)strlen(m->name); if (w > name_w) name_w = w;
	}
	if (!ranges || (mode == REPORT_ANOMALIES && !shown)) return;
	if (name_w > 48) name_w = 48;
	fputs("memory at exit (debug)", stderr);
	if (mode == REPORT_ANOMALIES) fputs(", ranges needing attention (POMAR_MEMREPORT=1 for active ranges)", stderr);
	fputc('\n', stderr);
	if (shown) fprintf(stderr, "  %-*s  %-5s  %7s  %7s  %4s  %8s  %7s  %7s  %6s  notes\n",
		name_w, "name", "kind", "cap", "peak", "%cap", "resident", "used", "allocs", "resets");
	i64 total_resident = 0, allocations = 0;
	for (int i = 0; i < rt_memory_count; i++) {
		RtMemory *m = &rt_memories[i]; if (!m->head) continue;
		int show = report_show(mode, m);
		if (mode == REPORT_ANOMALIES && !show) continue;
		i64 resident = rt_memory_resident(i);
		if (show) report_row(m, name_w, resident, mode);
		if (resident < 0) total_resident = -1;
		else if (total_resident >= 0) total_resident += resident;
		allocations += m->head->allocations;
	}
	if (mode == REPORT_ANOMALIES) return;
	if (temp_scope_dropped) fprintf(stderr, "  %lld temp scope runs not shown: more than 4096 temp_begin lines\n", (long long)temp_scope_dropped);
	if (mode == REPORT_ACTIVE && ranges > active) fprintf(stderr,
		"  %d range%s without allocations this run omitted (POMAR_MEMREPORT=all to show)\n", ranges - active, ranges - active == 1 ? "" : "s");
	char size[48];
	if (total_resident < 0) fputs("total: resident unavailable", stderr);
	else fprintf(stderr, "total: %s resident", report_size(total_resident, size));
	fprintf(stderr, ", %d active / %d range%s, %lld allocation%s\n",
		active, ranges, ranges == 1 ? "" : "s", (long long)allocations, allocations == 1 ? "" : "s");
}
#else
static void memory_report(void) {}
#endif
static int memory_fault(uintptr_t address, uintptr_t pc, uintptr_t sp, uintptr_t fp, void *context, int in_signal);
