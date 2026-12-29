/* pomar build --memtrace: every allocation, resize, free, arena reset and temp scope, with its call chain,
 * goes to a log file. std/mem.pmr and std/heap.pmr call rt_memtrace_event under `if build::MEMTRACE`;
 * rt_memtrace_init (called once by pmr_init) switches the recorder on. The format is doc/spec/memory.md,
 * "Tracing: --memtrace". Like memory_debug.h, the tables are address space reserved once and committed as
 * they fill: nothing here allocates from the heap or from an arena after init. */
#if defined(PMR_HAS_TRACE) && !defined(__wasm__) && (defined(__linux__) || defined(__APPLE__) || defined(_WIN32))
#define MT_NATIVE 1
#endif
#ifndef MT_NATIVE
void rt_memtrace_init(void) {}
void rt_memtrace_event(i64 kind, const u8 *usage, const u8 *addr, const u8 *old_addr, i64 size, const u8 *file, i64 file_len, i64 line) {
	(void)kind; (void)usage; (void)addr; (void)old_addr; (void)size; (void)file; (void)file_len; (void)line;
}
void rt_memtrace_scan(void) {}
static void memtrace_memory(int index, const char *kind, const char *file, i64 line) { (void)index; (void)kind; (void)file; (void)line; }
static void memtrace_close(i64 kind, int in_signal) { (void)kind; (void)in_signal; }
static void memtrace_abandon(void) {}
#else
#ifdef __linux__
#include <link.h>
#endif
#include <setjmp.h>
#ifdef _WIN32
#include <malloc.h>
#define MT_ALLOCA _alloca
#else
#include <alloca.h>
#define MT_ALLOCA alloca
#endif
#define MT_VERSION 1
#define MT_BUF (1 << 20)
#define MT_DEPTH 64
#define MT_FLUSH_NS 100000000LL
enum { MT_EXE = 1, MT_STRING, MT_MEMORY, MT_FRAME, MT_STACK, MT_EVENT, MT_STORES_BEGIN, MT_STORE, MT_END, MT_SCAN, MT_EDGE };
/* where an EDGE's word is: in an arena or a heap, in the program's globals, or on the stack */
enum { MT_IN_MEMORY, MT_IN_GLOBALS, MT_IN_STACK };

/* a reserved table: base, the committed end, and its size */
typedef struct { u8 *base, *have; size_t cap; } MtTab;
#define MT_STR_HASH ((size_t)1 << 20)
#define MT_STR_MAX ((size_t)1 << 19)
#define MT_STR_BYTES ((size_t)1 << 26)
#define MT_FRAME_HASH ((size_t)1 << 22)
#define MT_FRAME_MAX ((size_t)1 << 21)
#define MT_STACK_HASH ((size_t)1 << 20)
#define MT_STACK_MAX ((size_t)1 << 19)
#define MT_POOL_MAX ((size_t)1 << 25)
typedef struct { u64 hash; u32 off, depth; } MtStack;
typedef struct { const void *p; i64 n; u32 sid; } MtSidCache;

static int mt_lock_word;
/* this thread holds mt_lock: a fault inside the recorder must not take it again */
static TLS int mt_held;
static int mt_broken;   /* a thread stopped in the middle of a record: nothing more is written */
static void mt_take(void) {
	while (atomic_xchg_int(&mt_lock_word, 1))
		while (atomic_load_int(&mt_lock_word)) {
#ifdef _WIN32
			SwitchToThread();
#else
			sched_yield();
#endif
		}
	mt_held = 1;
}
static int mt_try_take(void) {
	if (atomic_xchg_int(&mt_lock_word, 1)) return 0;
	mt_held = 1; return 1;
}
static void mt_give(void) { mt_held = 0; atomic_xchg_int(&mt_lock_word, 0); }
static UwImg mt_img; static int mt_have_img;
static i64 mt_start_ns, mt_last_flush;
static u8 mt_buf[MT_BUF]; static size_t mt_len;
#ifdef _WIN32
static HANDLE mt_fd = INVALID_HANDLE_VALUE;
#else
static int mt_fd = -1;
#endif
static MtTab mt_t_hash, mt_t_off, mt_t_len, mt_t_bytes, mt_t_frames, mt_t_stack_hash, mt_t_stacks, mt_t_pool;
static u32 mt_nstr = 1, mt_nframes, mt_nstacks; static size_t mt_bytes_used, mt_pool_used;
static MtSidCache mt_sid_cache[256];
static int mt_ntid;
static TLS unsigned mt_tid;
static int mt_closed;
/* the deepest this thread's stack went at an event: the scan reads the dead frames down to it, since the
 * function that owned the program's state may have returned already (main often only calls app::run) */
static TLS uintptr_t mt_low_sp = UINTPTR_MAX;

static int mt_reserve(MtTab *t, size_t cap, int commit_all) {
	t->base = plat_reserve(cap); t->have = 0; t->cap = cap;
	if (t->base == RESERVE_FAILED || !t->base) return 0;
	if (commit_all) plat_commit(t->base, &t->have, t->base + cap, cap);   /* Windows hands out zeroed pages only once committed */
	return 1;
}
/* the table's first n bytes usable */
static void mt_need(MtTab *t, size_t n) { plat_commit(t->base, &t->have, t->base + n, t->cap); }

static void mt_write_all(const u8 *p, size_t n) {
#ifdef _WIN32
	while (n) { DWORD w = 0; if (!WriteFile(mt_fd, p, (DWORD)(n > (1u << 30) ? (1u << 30) : n), &w, NULL) || !w) return; p += w; n -= w; }
#else
	while (n) { ssize_t w = write(mt_fd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) return; p += w; n -= (size_t)w; }
#endif
}
static void mt_flush(void) { if (mt_len) mt_write_all(mt_buf, mt_len); mt_len = 0; }
static void mt_put(const void *p, size_t n) {
	const u8 *s = p;
	while (n) {
		size_t k = MT_BUF - mt_len; if (k > n) k = n;
		memcpy(mt_buf + mt_len, s, k); mt_len += k; s += k; n -= k;
		if (mt_len == MT_BUF) mt_flush();
	}
}
/* one record: the head, the payload, zeros up to a multiple of 8. extra (n2 bytes) follows the first part. */
static void mt_rec(unsigned kind, unsigned flags, unsigned thread, const void *p1, size_t n1, const void *p2, size_t n2) {
	static const u8 zero[8];
	size_t len = (n1 + n2 + 7) & ~(size_t)7;
	u8 head[8] = { (u8)kind, (u8)flags, (u8)thread, (u8)(thread >> 8), (u8)len, (u8)(len >> 8), (u8)(len >> 16), (u8)(len >> 24) };
	mt_put(head, 8); if (n1) mt_put(p1, n1); if (n2) mt_put(p2, n2);
	if (len > n1 + n2) mt_put(zero, len - n1 - n2);
}

static u64 mt_hash_bytes(const void *p, size_t n) {
	const u8 *s = p; u64 h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 1099511628211ULL; }
	return h ^ (h >> 29);
}
/* the id of a string, by content; a STRING record the first time. 0 is the empty string. */
static u32 mt_intern(const char *s, size_t n) {
	if (!n || !s) return 0;
	u32 *hash = (u32 *)mt_t_hash.base, *off = (u32 *)mt_t_off.base, *len = (u32 *)mt_t_len.base;
	size_t i = mt_hash_bytes(s, n) & (MT_STR_HASH - 1);
	for (u32 id; (id = hash[i]); i = (i + 1) & (MT_STR_HASH - 1))
		if (len[id] == n && memcmp(mt_t_bytes.base + off[id], s, n) == 0) return id;
	if (mt_nstr >= MT_STR_MAX || mt_bytes_used + n > MT_STR_BYTES) return 0;
	u32 id = mt_nstr++;
	mt_need(&mt_t_off, (size_t)(id + 1) * 4); mt_need(&mt_t_len, (size_t)(id + 1) * 4); mt_need(&mt_t_bytes, mt_bytes_used + n);
	off[id] = (u32)mt_bytes_used; len[id] = (u32)n; memcpy(mt_t_bytes.base + mt_bytes_used, s, n); mt_bytes_used += n;
	hash[i] = id;
	u32 head[2] = { id, (u32)n };
	mt_rec(MT_STRING, 0, 0, head, 8, s, n);
	return id;
}
/* the file names of events are static literals: look the pointer up before hashing the text */
static u32 mt_intern_cached(const char *s, i64 n) {
	if (n <= 0 || !s) return 0;
	MtSidCache *c = &mt_sid_cache[((uintptr_t)s >> 4) & 255];
	if (c->p == s && c->n == n) return c->sid;
	u32 sid = mt_intern(s, (size_t)n);
	c->p = s; c->n = n; c->sid = sid;
	return sid;
}

/* a code address as a FRAME record, once */
static void mt_frame(u64 la) {
	u64 *tab = (u64 *)mt_t_frames.base;
	size_t i = (size_t)((la * 0x9E3779B97F4A7C15ULL) >> 40) & (MT_FRAME_HASH - 1);
	for (; tab[i]; i = (i + 1) & (MT_FRAME_HASH - 1)) if (tab[i] == la) return;
	if (mt_nframes >= MT_FRAME_MAX) return;
	mt_nframes++; tab[i] = la;
	const char *fnfile = 0, *name = 0, *rowfile = 0, *rawname = 0; u64 start = 0; size_t rawlen = 0; i64 line = 0, own = 0;
	u32 file_sid = 0, func_sid = 0, func_file_sid = 0;
	if (mt_have_img && uw_name(&mt_img, la, &fnfile, &name, &start)) {
		int have = uw_line(&mt_img, la, fnfile, &rowfile, &line, &own);
		func_sid = mt_intern(name, strlen(name)); func_file_sid = mt_intern(fnfile, strlen(fnfile));
		/* the file as the build spelled it, unless the row is code inlined from another file */
		file_sid = have && rowfile && !uw_same_path(rowfile, fnfile) ? mt_intern(rowfile, strlen(rowfile)) : func_file_sid;
		if (!have) line = 0;
	} else if (mt_have_img && uw_sym(&mt_img, la, &rawname, &rawlen, &start)) func_sid = mt_intern(rawname, rawlen);
	else func_sid = mt_intern("?", 1);
	u32 rec[6] = { (u32)la, (u32)(la >> 32), file_sid, (u32)line, func_sid, func_file_sid };
	mt_rec(MT_FRAME, 0, 0, rec, 24, 0, 0);
}
/* the id of a call chain, with its FRAME and STACK records the first time; 0xFFFFFFFF when the table is full */
static u32 mt_stack(const u64 *a, int n) {
	u64 h = 0xcbf29ce484222325ULL;
	for (int k = 0; k < n; k++) { h ^= a[k]; h *= 0x100000001b3ULL; h ^= h >> 32; }
	u32 *hash = (u32 *)mt_t_stack_hash.base; MtStack *st = (MtStack *)mt_t_stacks.base; u64 *pool = (u64 *)mt_t_pool.base;
	size_t i = (size_t)h & (MT_STACK_HASH - 1);
	for (u32 id; (id = hash[i]); i = (i + 1) & (MT_STACK_HASH - 1))
		if (st[id - 1].hash == h && st[id - 1].depth == (u32)n && memcmp(pool + st[id - 1].off, a, (size_t)n * 8) == 0) return id - 1;
	if (mt_nstacks >= MT_STACK_MAX || mt_pool_used + (size_t)n > MT_POOL_MAX) return 0xFFFFFFFFu;
	for (int k = 0; k < n; k++) mt_frame(a[k]);
	u32 id = mt_nstacks++;
	mt_need(&mt_t_stacks, (size_t)(id + 1) * sizeof(MtStack)); mt_need(&mt_t_pool, (mt_pool_used + (size_t)n) * 8);
	memcpy(pool + mt_pool_used, a, (size_t)n * 8);
	st[id].hash = h; st[id].off = (u32)mt_pool_used; st[id].depth = (u32)n; mt_pool_used += (size_t)n;
	hash[i] = id + 1;
	u32 head[2] = { id, (u32)n };
	mt_rec(MT_STACK, 0, 0, head, 8, a, (size_t)n * 8);
	return id;
}

#ifdef _WIN32
static int mt_is_pomar(u64 la) { const char *f, *nm; u64 s; return mt_have_img && uw_name(&mt_img, la, &f, &nm, &s); }
/* uw_unwind's walk, collecting: up to max addresses, and whether the chain went on */
static __declspec(noinline) int mt_collect(u64 *out, int max, int *more) {
	CONTEXT ctx; RtlCaptureContext(&ctx);
	int n = 0; *more = 0;
	while (ctx.Rip) {
		DWORD64 ib, sp = ctx.Rsp;
		PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &ib, NULL);
		if (fe) { void *hd; DWORD64 est; RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, ctx.Rip, fe, &ctx, &hd, &est, NULL); }
		else { ctx.Rip = *(DWORD64 *)ctx.Rsp; ctx.Rsp += 8; }
		if (!ctx.Rip || ctx.Rsp <= sp) break;
		fe = RtlLookupFunctionEntry(ctx.Rip, &ib, NULL);
		if (fe && ib + fe->BeginAddress == uw_stop) break;
		if (n == max) { *more = 1; break; }
		out[n++] = ctx.Rip - 1;
	}
	return n;
}
#endif

/* the first MT_DEPTH frames of the caller's chain, innermost first, as uw_walk finds them */
void rt_memtrace_event(i64 kind, const u8 *usage, const u8 *addr, const u8 *old_addr, i64 size, const u8 *file, i64 file_len, i64 line) {
	if (!memtrace_on) return;
	u64 chain[MT_DEPTH + 1]; int n = 0, more = 0;
	if ((uintptr_t)chain < mt_low_sp) mt_low_sp = (uintptr_t)chain;
#ifdef _WIN32
	n = mt_collect(chain, MT_DEPTH + 1, &more);
	/* the runtime's own frames lead: start at the first pomar function */
	int skip = 0;
	while (skip < n && !mt_is_pomar(chain[skip])) skip++;
#else
	uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
	while (fp && (fp & 7) == 0 && fp < uw_main_fp) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
		if (next == uw_main_fp || next <= fp || next > uw_main_fp || ret == 0) break;
		if (n == MT_DEPTH + 1) { more = 1; break; }
		chain[n++] = ret - 1;
		fp = next;
	}
	int skip = 0;
#endif
	/* the last frame found is pmr_entry's call site: uw_add holds it back and never shows it */
	int trunc = 0;
	if (more) { trunc = 1; if (n > MT_DEPTH) n = MT_DEPTH; }
	else if (n > skip) n--;
	mt_take();
	if (memtrace_on) {
		i64 t = plat_now_ns() - mt_start_ns;
		if (!mt_tid) mt_tid = (unsigned)++mt_ntid;
		RtMemory *m = memory_of((uintptr_t)usage);
		u32 mem = m ? (u32)(m - rt_memories) : 0xFFFFFFFFu;
		u32 stack = mt_stack(chain + skip, n - skip);
		u32 file_sid = mt_intern_cached((const char *)file, file_len);
		struct { i64 t; u32 mem, stack; u64 addr, old; i64 size; u32 file, line; } ev =
			{ t, mem, stack, (u64)(uintptr_t)addr, (u64)(uintptr_t)old_addr, size, file_sid, (u32)line };
		mt_rec(MT_EVENT, (unsigned)(kind & 0x7F) | (trunc ? 0x80u : 0), mt_tid, &ev, sizeof ev, 0, 0);
		if (t - mt_last_flush > MT_FLUSH_NS) { mt_flush(); mt_last_flush = t; }
	}
	mt_give();
}

/* a range was reserved: its MEMORY record. Its id is its index in rt_memories. */
static void memtrace_memory(int index, const char *kind, const char *file, i64 line) {
	mt_take();
	if (memtrace_on) {
		RtMemory *b = &rt_memories[index];
		u32 name = mt_intern(b->name, strlen(b->name)), fsid = file ? mt_intern(file, strlen(file)) : 0;
		/* the range also holds the aligned Usage record in front of the bytes (std/mem.pmr USAGE_BYTES) */
		i64 cap = (i64)(b->cap - b->extra - RT_USAGE_BYTES);
		struct { u32 id, kind; i64 cap, t; u32 name, file; i64 line; } r =
			{ (u32)index, kind && !strcmp(kind, "arena") ? 1u : 2u, cap, plat_now_ns() - mt_start_ns, name, fsid, line };
		mt_rec(MT_MEMORY, 0, 0, &r, sizeof r, 0, 0);
	}
	mt_give();
}

/* The reachability scan: every aligned word that holds an address inside a heap's handed-out bytes becomes an
 * EDGE record. A viewer marks from the roots (globals, the stack, arenas) to find heap blocks nothing points at.
 * It is conservative: a word that only looks like a pointer keeps its block alive. */
static int mt_scanned;
static uintptr_t mt_heap_lo, mt_heap_hi;
/* the registers at the scan, in the globals so the globals scan reads them */
static jmp_buf mt_regs;
#define MT_PAD ((size_t)1 << 20)

static void mt_scan_words(uintptr_t lo, uintptr_t hi, unsigned where, u32 from) {
	lo = (lo + 7) & ~(uintptr_t)7;
	for (uintptr_t p = lo; p + 8 <= hi; p += 8) {
		u64 v = *(const u64 *)p;
		if (v < mt_heap_lo || v >= mt_heap_hi) continue;
		RtMemory *m = memory_of((uintptr_t)v);
		if (!m || !m->heap || !m->head) continue;
		uintptr_t data = (uintptr_t)m->base + RT_USAGE_BYTES;   /* std/mem.pmr USAGE_BYTES */
		if (v < data || v >= data + (u64)m->head->reach) continue;
		if (p >= (uintptr_t)mt_buf && p < (uintptr_t)mt_buf + MT_BUF) continue;   /* the log's own bytes */
		struct { u64 place, value; u32 from, to; } e = { (u64)p, v, from, (u32)(m - rt_memories) };
		mt_rec(MT_EDGE, where, 0, &e, sizeof e, 0, 0);
	}
}

#if defined(__linux__)
static uintptr_t mt_global_lo[16], mt_global_hi[16];
static int mt_global_n;
static int mt_globals_cb(struct dl_phdr_info *info, size_t size, void *data) {
	(void)size; (void)data;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
		if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_W)) continue;
		if (mt_global_n < 16) {
			mt_global_lo[mt_global_n] = info->dlpi_addr + ph->p_vaddr;
			mt_global_hi[mt_global_n] = mt_global_lo[mt_global_n] + ph->p_memsz;
			mt_global_n++;
		}
	}
	return 1;   /* the first object is the program itself */
}
static void mt_globals_init(void) { mt_global_n = 0; dl_iterate_phdr(mt_globals_cb, 0); }
static void mt_scan_globals(void) {
	for (int i = 0; i < mt_global_n; i++) mt_scan_words(mt_global_lo[i], mt_global_hi[i], MT_IN_GLOBALS, 0xFFFFFFFFu);
}
#elif defined(__APPLE__)
static void mt_globals_init(void) {}
static void mt_scan_globals(void) {
	const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(0);
	intptr_t slide = _dyld_get_image_vmaddr_slide(0);
	const u8 *c = (const u8 *)(h + 1);
	for (u32 i = 0; i < h->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)c;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const struct segment_command_64 *)c;
			if (sg->initprot & VM_PROT_WRITE)
				mt_scan_words((uintptr_t)sg->vmaddr + slide, (uintptr_t)(sg->vmaddr + sg->vmsize) + slide, MT_IN_GLOBALS, 0xFFFFFFFFu);
		}
		c += lc->cmdsize;
	}
}
#elif defined(_WIN32)
static void mt_globals_init(void) {}
static void mt_scan_globals(void) {
	u8 *base = (u8 *)GetModuleHandleW(NULL);
	IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
	IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
		if (s->Characteristics & IMAGE_SCN_MEM_WRITE)
			mt_scan_words((uintptr_t)base + s->VirtualAddress, (uintptr_t)base + s->VirtualAddress + s->Misc.VirtualSize,
				MT_IN_GLOBALS, 0xFFFFFFFFu);
}
#endif

/* when: 0 main returned, 1 exit, 2 panic. The stack is scanned from `floor` (or the deepest point an event
 * saw, when higher) up to the thread's entry; the caller keeps the scan's own frames below floor. A panic may
 * run on the fault handler's own stack, so it scans no stack. */
static NOINLINE void mt_scan(u32 when, uintptr_t floor, size_t pad) {
	if (mt_scanned) return;
	mt_scanned = 1;
	mt_heap_lo = UINTPTR_MAX; mt_heap_hi = 0;
	for (int i = 0; i < rt_memory_count; i++) {
		RtMemory *m = &rt_memories[i];
		if (!m->heap || !m->head) continue;
		if ((uintptr_t)m->base < mt_heap_lo) mt_heap_lo = (uintptr_t)m->base;
		if ((uintptr_t)m->base + m->cap > mt_heap_hi) mt_heap_hi = (uintptr_t)m->base + m->cap;
	}
	/* floor + pad is about where the caller's frame ends: what lies above it is live, what lies below it and
	 * above the deepest event is dead but kept. With no pad the scan's own frames are there, and only live ones are read. */
	uintptr_t want = mt_low_sp < floor + pad ? mt_low_sp : floor + pad;
	uintptr_t lo = want > floor ? want : floor, hi = uw_main_fp;
	int stack = when != 2 && hi > lo && hi - lo < ((uintptr_t)1 << 30);
	struct { i64 t; u32 when, stack; } sb = { plat_now_ns() - mt_start_ns, when, (u32)stack };
	mt_rec(MT_SCAN, 0, 0, &sb, sizeof sb, 0, 0);
	if (mt_heap_hi == 0) return;
	mt_scan_globals();
	if (stack) mt_scan_words(lo, hi, MT_IN_STACK, 0xFFFFFFFFu);
	for (int i = 0; i < rt_memory_count; i++) {
		RtMemory *m = &rt_memories[i];
		if (!m->head) continue;
		/* reach stays high after a free_all that released the pages: an empty heap has nothing to read, and
		 * reading would bring its pages back */
		i64 n = m->heap && m->head->used > 0 ? m->head->reach : m->head->used;
#ifdef _WIN32
		/* a released heap that grew back a little: the pages past committed are not mapped */
		uintptr_t data = (uintptr_t)m->base + RT_USAGE_BYTES, committed = (uintptr_t)m->committed;
		i64 usable = committed > data ? (i64)(committed - data) : 0;
		if (n > usable) n = usable;
#endif
		if (n > 0) mt_scan_words((uintptr_t)m->base + RT_USAGE_BYTES, (uintptr_t)m->base + RT_USAGE_BYTES + (uintptr_t)n, MT_IN_MEMORY, (u32)i);
	}
}

static NOINLINE void mt_scan_pad(u32 when, size_t pad) {
	char here;
	mt_scan(when, (uintptr_t)(pad ? MT_ALLOCA(pad) : &here), pad);
}
/* The scan's pad, or 0 when this stack may not hold it: a panic runs on what is left of a stack, or on
 * the fault handler's 64 KiB one, and a thread the runtime did not start has a stack of unknown size. */
static size_t mt_pad(i64 kind) {
	char here;
	if (kind == 2 || !uw_main_fp) return 0;
	uintptr_t sp = (uintptr_t)&here, low = plat_stack_low();
	return low && sp > low && sp < uw_main_fp && sp - low > MT_PAD + ((size_t)256 << 10) ? MT_PAD : 0;
}

/* Called by main before it returns. Everything here runs 1 MB below this frame, so the frames of the function
 * main just called, dead but not yet overwritten, are still there to scan. */
void rt_memtrace_scan(void) {
	if (!memtrace_on) return;
	mt_take();
	if (memtrace_on && !mt_scanned) {
		setjmp(mt_regs);
		mt_scan_pad(0, mt_pad(0));
	}
	mt_give();
}

static void mt_exe_path(char *out, size_t cap) {
	out[0] = 0;
#if defined(__linux__) && defined(PMR_SHARED)
	Dl_info di;   /* the library's file, not its loader's */
	if (dladdr((void *)(uintptr_t)&mt_exe_path, &di) && di.dli_fname) { strncpy(out, di.dli_fname, cap - 1); out[cap - 1] = 0; }
#elif defined(__linux__)
	ssize_t k = readlink("/proc/self/exe", out, cap - 1); if (k > 0) out[k] = 0; else out[0] = 0;
#elif defined(__APPLE__)
	uint32_t sz = (uint32_t)cap; if (_NSGetExecutablePath(out, &sz) != 0) out[0] = 0;
#elif defined(_WIN32)
	DWORD k = GetModuleFileNameA(NULL, out, (DWORD)cap); if (k == 0 || k >= cap) out[0] = 0;
#endif
	if (!out[0] && g_argc > 0) { strncpy(out, g_argv[0], cap - 1); out[cap - 1] = 0; }
}

void rt_memtrace_init(void) {
	if (memtrace_on || mt_closed) return;
	char path[4200];
	const char *env = getenv("POMAR_MEMTRACE");
	if (env && *env) { strncpy(path, env, sizeof path - 1); path[sizeof path - 1] = 0; }
	else {
		const char *a = g_argc > 0 ? g_argv[0] : "pomar", *b = a;
		for (const char *c = a; *c; c++) if (*c == '/' || *c == '\\') b = c + 1;
		/* pomar run names its binary pomar-run-<pid>-<name>: the log is <name>.memtrace */
		if (!strncmp(b, "pomar-run-", 10)) { const char *d = b + 10; while (*d >= '0' && *d <= '9') d++; if (d > b + 10 && *d == '-') b = d + 1; }
		snprintf(path, sizeof path, "%s.memtrace", b);
	}
#ifdef _WIN32
	mt_fd = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (mt_fd == INVALID_HANDLE_VALUE) { fprintf(stderr, "memtrace: cannot write %s\n", path); return; }
#else
	mt_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (mt_fd < 0) { fprintf(stderr, "memtrace: cannot write %s\n", path); return; }
#endif
	if (!mt_reserve(&mt_t_hash, MT_STR_HASH * 4, 1) || !mt_reserve(&mt_t_off, MT_STR_MAX * 4, 0) || !mt_reserve(&mt_t_len, MT_STR_MAX * 4, 0)
	    || !mt_reserve(&mt_t_bytes, MT_STR_BYTES, 0) || !mt_reserve(&mt_t_frames, MT_FRAME_HASH * 8, 1)
	    || !mt_reserve(&mt_t_stack_hash, MT_STACK_HASH * 4, 1) || !mt_reserve(&mt_t_stacks, MT_STACK_MAX * sizeof(MtStack), 0)
	    || !mt_reserve(&mt_t_pool, MT_POOL_MAX * 8, 0)) { fprintf(stderr, "memtrace: cannot reserve its tables\n"); return; }
	mt_have_img = uw_img(&mt_img);
	mt_globals_init();
	mt_start_ns = plat_now_ns(); mt_last_flush = 0; mt_tid = 1; mt_ntid = 1;
	i64 wall = 0;
#ifndef _WIN32
	{ struct timespec ts; if (clock_gettime(CLOCK_REALTIME, &ts) == 0) wall = (i64)ts.tv_sec * 1000000000LL + ts.tv_nsec; }
	i64 pid = (i64)getpid();
#else
	i64 pid = (i64)GetCurrentProcessId();
#endif
	u8 head[64]; memset(head, 0, sizeof head);
	memcpy(head, "PMRMTR01", 8);
	u32 ver = MT_VERSION, hs = 64, bits = 64; u32 words[2] = { ver, hs };
	memcpy(head + 8, words, 8); memcpy(head + 16, &mt_start_ns, 8); memcpy(head + 24, &wall, 8); memcpy(head + 32, &pid, 8); memcpy(head + 40, &bits, 4);
	mt_put(head, 64);
	char exe[4200]; mt_exe_path(exe, sizeof exe);
	mt_rec(MT_EXE, 0, 0, exe, strlen(exe), 0, 0);
	memtrace_on = 1;
	int count = rt_memory_count;   /* ranges reserved before the recorder started */
	for (int i = 0; i < count; i++) memtrace_memory(i, rt_memories[i].heap ? "heap" : "arena", 0, 0);
	mt_flush();
}

static void mt_close_file(void) {
#ifdef _WIN32
	CloseHandle(mt_fd);
#else
	close(mt_fd);
#endif
}
/* A thread that stops for good while it holds the recorder's lock gives it back, so the thread that
 * ends the program does not wait for it; the record it was writing is cut, so the log ends there. */
static void memtrace_abandon(void) { if (mt_held) { mt_broken = 1; mt_give(); } }
/* writes STORES (debug builds) and END, flushes and closes: once. kind: 0 return, 1 exit, 2 panic */
static void memtrace_close(i64 kind, int in_signal) {
	if (!memtrace_on || mt_held) return;   /* a fault inside the recorder: the log ends where it is */
	if (in_signal) { if (!mt_try_take()) return; }
	else mt_take();
	if (memtrace_on && mt_broken) {
		mt_close_file(); memtrace_on = 0; mt_closed = 1;
	} else if (memtrace_on) {
		if (!mt_scanned) {
			setjmp(mt_regs);
			mt_scan_pad(kind == 0 ? 0 : kind == 1 ? 1 : 2, in_signal ? 0 : mt_pad(kind));
		}
		i64 t = plat_now_ns() - mt_start_ns;
#if !defined(PMR_RELEASE) && !defined(__wasm__) && !defined(PMR_SHARED)
		if (pointer_stores) {
			u32 count = 0, high = store_high < STORE_MAX ? (u32)store_high : STORE_MAX;
			uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
			for (u32 i = 0; i < high; i++) if (store_kept(&pointer_stores[i], sp)) count++;
			struct { i64 t; u32 count, pad; } sb = { t, count, 0 };
			mt_rec(MT_STORES_BEGIN, 0, 0, &sb, sizeof sb, 0, 0);
			for (u32 i = 0; i < high; i++) {
				RtStore *r = &pointer_stores[i];
				if (!store_kept(r, sp)) continue;
				RtSite *site = &store_sites[(r->site >> 2) - 1];
				RtMemory *owner = memory_of((uintptr_t)r->place), *target = memory_of((uintptr_t)r->value);
				u32 file = site->file ? mt_intern(site->file, strlen(site->file)) : 0;
				struct { u32 from, to; u64 place, value; u32 file, line; } s = {
					owner ? (u32)(owner - rt_memories) : 0xFFFFFFFFu, target ? (u32)(target - rt_memories) : 0xFFFFFFFFu,
					r->place, r->value, file, (u32)site->line };
				mt_rec(MT_STORE, 0, 0, &s, sizeof s, 0, 0);
			}
		}
#endif
		struct { i64 t, kind; } e = { t, kind };
		mt_rec(MT_END, 0, 0, &e, sizeof e, 0, 0);
		mt_flush();
		mt_close_file();
		memtrace_on = 0; mt_closed = 1;
	}
	mt_give();
}
#endif
