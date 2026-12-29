/* Pointer-store records and trap entries live in address ranges reserved once, at first use.
 * Pages are committed as the tables fill, the way an arena commits its memory, so a program
 * pays only for the records it uses. Records are recycled once their place dies or changes.
 * Each thread keeps its records in a pool of its own, under the pool's lock: a store takes no lock
 * another thread wants, and a death visits every pool.
 * A library has none of this: a trap is found by a fault handler, and the host's signals are not ours to take. */
#if !defined(PMR_RELEASE) && !defined(__wasm__) && !defined(PMR_SHARED)
#ifndef _WIN32
#include <sched.h>
#endif
#define STORE_MAX ((u32)1 << 26)
#define STORE_BLOCK ((u32)4096)
#define STORE_BUCKETS ((u32)1 << 22)
#define CHUNK_BUCKETS ((size_t)1 << 20)
#define SITE_MAX ((u32)1 << 18)
#define SITE_BUCKETS ((u32)1 << 19)
#define TRAP_BYTES ((size_t)1 << 30)
#define TRAP_MAX ((int)1 << 22)
/* where a place is: in an arena or a heap (on its chunk's place list), a local of the pool's thread
 * (on the pool's stack list), or elsewhere: a global, another thread's stack */
enum { STORE_OTHER, STORE_OWNED, STORE_LOCAL };
/* Records link by 1-based index into pointer_stores; 0 ends a list. A free record has place 0. */
typedef struct {
	u64 place, value;
	u32 next_target, prev_target, next_place, prev_place, next_hash;
	u32 site;   /* index into store_sites << 2 | the STORE_ kind */
} RtStore;
typedef struct { const char *file; i64 line; } RtSite;
typedef struct {
	int lock, ready;
	u32 *hash, *targets, *places;   /* by place; by the 64 KiB chunk of the value; of an owned place */
	u32 free, block_next, block_end, stack, stack_count, sweep_at;
	const char *last_file; i64 last_line; u32 last_site;
	i64 stack_lo, stack_top;   /* the stack of the thread that has the pool now, 0 with none */
} RtPool;
/* offset: where the poisoned pointer points in the trap range; end: the end of its dying span's window there */
typedef struct { const char *store_file, *death_file, *name, *cause; i64 store_line, death_line; size_t offset, end; } RtTrap;
static RtStore *pointer_stores;
static i64 store_high;   /* records handed to pools, a block at a time */
static RtSite *store_sites;
static u32 *site_hash;
static int site_count;
static RtPool store_pools[MAX_SLOTS];
static int pool_count;
/* this thread's pool: the main thread's for a thread the runtime did not start */
static TLS RtPool *memory_pool;
/* the top of this thread's stack, where it is known: a place between the stack pointer and it is a local */
static TLS uintptr_t memory_stack_top;
/* its lowest address, so another thread's stack next to it is not taken for this one's dead frames */
static TLS uintptr_t memory_stack_lo;
static RtTrap *pointer_traps;
static size_t chunk_bucket(uintptr_t p) { return (p >> 16) & (CHUNK_BUCKETS - 1); }
static size_t traps_committed;
static int trap_count, trap_epoch;
static u8 *trap_base;
static size_t trap_used;
/* readable and writable address space; pages commit on first touch (on Windows, by debug_commit) */
static void *debug_reserve(size_t bytes) {
#ifdef _WIN32
	return VirtualAlloc(0, bytes, MEM_RESERVE, PAGE_READWRITE);
#else
	void *p = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return p == MAP_FAILED ? 0 : p;
#endif
}
/* reserved bytes usable at once: tables whose every part is in use from the start */
static void *debug_reserve_all(size_t bytes) {
	void *p = debug_reserve(bytes);
#ifdef _WIN32
	if (p && !VirtualAlloc(p, bytes, MEM_COMMIT, PAGE_READWRITE)) p = 0;
#endif
	if (!p) memory_fail("cannot reserve debug pointer records", "", 0);
	return p;
}
/* makes the first `need` bytes of a reserved table usable, a MiB at a time */
static void debug_commit(void *base, size_t *committed, size_t need, const char *file, i64 line) {
	if (need <= *committed) return;
#ifdef _WIN32
	size_t want = (need + ((size_t)1 << 20) - 1) & ~(((size_t)1 << 20) - 1);
	if (!VirtualAlloc((u8 *)base + *committed, want - *committed, MEM_COMMIT, PAGE_READWRITE)) {
		MEMORY_UNLOCK(); memory_fail("cannot commit debug pointer records", file, line);
	}
	*committed = want;
#else
	(void)base; (void)file; (void)line; *committed = need;
#endif
}
static void pool_init(RtPool *p) {
	p->hash = debug_reserve_all((size_t)STORE_BUCKETS * sizeof(u32));
	p->targets = debug_reserve_all(CHUNK_BUCKETS * sizeof(u32));
	p->places = debug_reserve_all(CHUNK_BUCKETS * sizeof(u32));
	p->sweep_at = 4096;
	MEMORY_LOCK(); int i = (int)(p - store_pools); if (i >= pool_count) atomic_xchg_int(&pool_count, i + 1); MEMORY_UNLOCK();
	atomic_xchg_int(&p->ready, 1);
}
static void memory_debug_init(void) {
	if (trap_base) return;
#ifdef _WIN32
	trap_base = VirtualAlloc(0, TRAP_BYTES, MEM_RESERVE, PAGE_NOACCESS);
#else
	void *p = mmap(0, TRAP_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p != MAP_FAILED) trap_base = p;
#endif
	if (!trap_base) memory_fail("cannot reserve debug trap range", "", 0);
	pointer_stores = debug_reserve((size_t)STORE_MAX * sizeof(RtStore));
	pointer_traps = debug_reserve((size_t)TRAP_MAX * sizeof(RtTrap));
	if (!pointer_stores || !pointer_traps) memory_fail("cannot reserve debug pointer records", "", 0);
	store_sites = debug_reserve_all((size_t)SITE_MAX * sizeof(RtSite));
	site_hash = debug_reserve_all((size_t)SITE_BUCKETS * sizeof(u32));
	pool_init(&store_pools[0]);
}
/* 0 not set up, 2 ready. A lock of its own: memory_debug_init takes the memory lock, and some callers hold it */
static int memory_debug_state, memory_debug_lock;
static void memory_debug_ensure(void) {
	if (atomic_load_int(&memory_debug_state) == 2) return;
	while (atomic_xchg_int(&memory_debug_lock, 1)) {
#ifdef _WIN32
		SwitchToThread();
#else
		sched_yield();
#endif
	}
	if (atomic_load_int(&memory_debug_state) != 2) {
		memory_debug_init();
		atomic_xchg_int(&memory_debug_state, 2);
	}
	atomic_xchg_int(&memory_debug_lock, 0);
}
/* a thread the runtime started: its pool is its slot's, which a later thread in that slot takes over */
static void pool_lock(RtPool *p);
static void pool_unlock(RtPool *p);
static void memory_thread_begin(int slot, uintptr_t stack_top) {
	memory_debug_ensure();
	RtPool *p = &store_pools[slot]; if (!p->ready) pool_init(p);
	uintptr_t lo = plat_stack_low(); if (!lo || lo >= stack_top) lo = stack_top - ((uintptr_t)256 << 20);
	memory_pool = p; memory_stack_top = stack_top; memory_stack_lo = lo;
	pool_lock(p); atomic_store64(&p->stack_lo, (i64)lo); atomic_store64(&p->stack_top, (i64)stack_top); pool_unlock(p);
}
static void pool_lock(RtPool *p) {
	while (atomic_xchg_int(&p->lock, 1))
		while (atomic_load_int(&p->lock)) {
#ifdef _WIN32
			SwitchToThread();
#else
			sched_yield();
#endif
		}
}
static void pool_unlock(RtPool *p) { atomic_xchg_int(&p->lock, 0); }
static unsigned store_bucket(u64 p) { return (unsigned)((p >> 3) ^ (p >> 23)) & (STORE_BUCKETS - 1); }
static RtStore *store_at(u32 i) { return &pointer_stores[i - 1]; }
/* the id of a store's file and line: written once, then read without a lock */
static u32 site_of(RtPool *pool, const char *file, i64 line) {
	if (file == pool->last_file && line == pool->last_line && pool->last_site) return pool->last_site;
	unsigned h = (unsigned)(((uintptr_t)file >> 3) * 31 + (u64)line * 2654435761u) & (SITE_BUCKETS - 1), k = h; u32 id;
	while ((id = (u32)atomic_load_int((int *)&site_hash[k])) && (store_sites[id - 1].file != file || store_sites[id - 1].line != line)) k = (k + 1) & (SITE_BUCKETS - 1);
	if (!id) {
		MEMORY_LOCK(); k = h;
		while ((id = site_hash[k]) && (store_sites[id - 1].file != file || store_sites[id - 1].line != line)) k = (k + 1) & (SITE_BUCKETS - 1);
		if (!id) {
			if ((u32)site_count == SITE_MAX - 1) { MEMORY_UNLOCK(); pool_unlock(pool); memory_fail("more than 262,144 lines store pointers", file, line); }
			store_sites[site_count] = (RtSite){file, line}; id = (u32)++site_count;
			atomic_xchg_int((int *)&site_hash[k], (int)id);
		}
		MEMORY_UNLOCK();
	}
	pool->last_file = file; pool->last_line = line; pool->last_site = id;
	return id;
}
/* a slot of the calling thread's stack below its stack pointer belongs to no frame any more */
static int store_dead_local(const RtStore *r, uintptr_t sp) {
	uintptr_t lo = memory_stack_lo ? memory_stack_lo : sp - ((uintptr_t)256 << 20);
	return (r->site & 3) != STORE_OWNED && r->place < sp && r->place >= lo;
}
/* the pool of the runtime's thread whose stack holds p, or null: a hint, read again under the pool's lock */
static RtPool *stack_pool(uintptr_t p) {
	int pools = atomic_load_int(&pool_count);
	for (int k = 0; k < pools; k++) {
		RtPool *q = &store_pools[k];
		if (p >= (uintptr_t)atomic_load64(&q->stack_lo) && p < (uintptr_t)atomic_load64(&q->stack_top)) return &store_pools[k];
	}
	return 0;
}
/* a record in use whose place may still be alive */
static int store_kept(const RtStore *r, uintptr_t sp) { return r->place && !store_dead_local(r, sp); }
static void target_link(RtPool *pool, u32 i) {
	RtStore *r = store_at(i); u32 *head = &pool->targets[chunk_bucket((uintptr_t)r->value)];
	r->prev_target = 0; r->next_target = *head; if (*head) store_at(*head)->prev_target = i; *head = i;
}
static void target_unlink(RtPool *pool, u32 i) {
	RtStore *r = store_at(i);
	if (r->prev_target) store_at(r->prev_target)->next_target = r->next_target;
	else pool->targets[chunk_bucket((uintptr_t)r->value)] = r->next_target;
	if (r->next_target) store_at(r->next_target)->prev_target = r->prev_target;
}
static void store_remove(RtPool *pool, u32 i) {
	RtStore *r = store_at(i); target_unlink(pool, i);
	int kind = r->site & 3;
	if (kind != STORE_OTHER) {
		u32 *head = kind == STORE_OWNED ? &pool->places[chunk_bucket((uintptr_t)r->place)] : &pool->stack;
		if (r->prev_place) store_at(r->prev_place)->next_place = r->next_place; else *head = r->next_place;
		if (r->next_place) store_at(r->next_place)->prev_place = r->prev_place;
		if (kind == STORE_LOCAL) pool->stack_count--;
	}
	u32 *link = &pool->hash[store_bucket(r->place)]; while (*link && *link != i) link = &store_at(*link)->next_hash;
	if (*link) *link = r->next_hash;
	r->place = 0; r->next_hash = pool->free; pool->free = i;
}
/* a free record; a fresh block of them when the pool has none */
static u32 store_new(RtPool *pool, const char *file, i64 line) {
	u32 i = pool->free;
	if (i) { pool->free = store_at(i)->next_hash; return i; }
	if (pool->block_next == pool->block_end) {
		i64 first = atomic_fetch_add64(&store_high, STORE_BLOCK);
		if (first + STORE_BLOCK > STORE_MAX) { pool_unlock(pool); memory_fail("more than 64 million pointers into arenas and heaps are stored at once", file, line); }
#ifdef _WIN32
		if (!VirtualAlloc(&pointer_stores[first], STORE_BLOCK * sizeof(RtStore), MEM_COMMIT, PAGE_READWRITE)) {
			pool_unlock(pool); memory_fail("cannot commit debug pointer records", file, line);
		}
#endif
		pool->block_next = (u32)first + 1; pool->block_end = (u32)first + 1 + STORE_BLOCK;
	}
	return pool->block_next++;
}
/* Forgets the thread's records of locals below sp, whose frames are gone. */
static void pool_sweep(RtPool *pool, uintptr_t sp) {
	for (u32 i = pool->stack, next; i; i = next) { next = store_at(i)->next_place; if (store_at(i)->place < sp) store_remove(pool, i); }
}
void rt_record_pointer_store(void *place, const void *value, const char *file, i64 line) {
	memory_debug_ensure();
	RtPool *own = memory_pool ? memory_pool : &store_pools[0], *pool = own;
	uintptr_t sp = (uintptr_t)__builtin_frame_address(0), p = (uintptr_t)place;
	int has_target = memory_of((uintptr_t)value) != 0;
	int kind = memory_stack_top && p >= sp && p < memory_stack_top ? STORE_LOCAL : memory_of(p) ? STORE_OWNED : STORE_OTHER;
	/* A local of another thread goes to that thread's pool, which forgets it when the thread ends:
	 * a death must not read a stack that is gone. A foreign (non-runtime) thread's stack is untracked,
	 * so skip STORE_OTHER from foreign threads rather than touching an unmapped stack later. */
	RtPool *other = kind == STORE_OTHER ? stack_pool(p) : 0;
	if (other) { pool = other; kind = STORE_LOCAL; }
	else if (!memory_pool && kind == STORE_OTHER) return;
	pool_lock(pool);
	if (other && !(p >= (uintptr_t)pool->stack_lo && p < (uintptr_t)pool->stack_top)) { pool_unlock(pool); return; }   /* it ended meanwhile */
	unsigned hash = store_bucket((u64)p); u32 i = pool->hash[hash];
	while (i && store_at(i)->place != (u64)p) i = store_at(i)->next_hash;
	if (i) {
		/* the same place again: its record takes the new value */
		RtStore *r = store_at(i);
		if (!has_target) store_remove(pool, i);
		else {
			if (chunk_bucket((uintptr_t)r->value) != chunk_bucket((uintptr_t)value)) { target_unlink(pool, i); r->value = (u64)(uintptr_t)value; target_link(pool, i); }
			else r->value = (u64)(uintptr_t)value;
			r->site = site_of(pool, file, line) << 2 | (r->site & 3);
		}
		pool_unlock(pool); return;
	}
	if (!has_target) { pool_unlock(pool); return; }
	i = store_new(pool, file, line); RtStore *r = store_at(i);
	r->place = (u64)p; r->value = (u64)(uintptr_t)value; r->site = site_of(pool, file, line) << 2 | (u32)kind;
	r->next_hash = pool->hash[hash]; pool->hash[hash] = i;
	target_link(pool, i);
	r->prev_place = r->next_place = 0;
	if (kind != STORE_OTHER) {
		u32 *head = kind == STORE_OWNED ? &pool->places[chunk_bucket(p)] : &pool->stack;
		r->next_place = *head; if (*head) store_at(*head)->prev_place = i; *head = i;
	}
	/* the sweep goes by this thread's stack pointer: only its own pool */
	if (kind == STORE_LOCAL && ++pool->stack_count > pool->sweep_at && pool == own) {
		pool_sweep(pool, sp); pool->sweep_at = pool->stack_count * 2 > 4096 ? pool->stack_count * 2 : 4096;
	}
	pool_unlock(pool);
}
/* The thread ends: its stack goes, and with it every local its pool recorded. */
static void memory_thread_end(void) {
	RtPool *pool = memory_pool; if (!pool) return;
	pool_lock(pool); while (pool->stack) store_remove(pool, pool->stack); atomic_store64(&pool->stack_top, 0); atomic_store64(&pool->stack_lo, 0); pool_unlock(pool);
	memory_pool = 0; memory_stack_top = 0; memory_stack_lo = 0;
}
/* One window of the span's size holds every pointer a death poisons, placed at its first trap.
 * A full range starts over: old traps stay unreadable, only their records are forgotten. */
typedef struct { size_t window, base; int placed, epoch; } RtDeath;
#define TRAP_BATCH 256
typedef struct { u64 place, value; u32 site; } RtPending;
/* The trap goes in only while the place still holds the dying pointer, in one step: the place may be a
 * local of a running thread, which has since put something else there. */
static void place_poison(uintptr_t place, u64 value, u64 trap) {
	if (place & 7) { u64 now; memcpy(&now, (void *)place, 8); if (now == value) memcpy((void *)place, &trap, 8); return; }
	atomic_cas64((i64 *)place, (i64)value, (i64)trap);
}
static void traps_write(RtDeath *d, RtPending *batch, int n, RtMemory *b, u8 *lo, const char *file, i64 line) {
	MEMORY_LOCK();
	if (!d->placed || d->epoch != trap_epoch) {
		if (d->window > TRAP_BYTES - trap_used) { trap_used = 0; trap_count = 0; trap_epoch++; }
		d->base = trap_used; trap_used += d->window; d->placed = 1; d->epoch = trap_epoch;
	}
	for (int k = 0; k < n; k++) {
		if (trap_count == TRAP_MAX) trap_count = 0;
		debug_commit(pointer_traps, &traps_committed, (size_t)(trap_count + 1) * sizeof(RtTrap), file, line);
		size_t at = d->base + (size_t)(batch[k].value - (u64)(uintptr_t)lo) % d->window;
		RtSite *s = &store_sites[(batch[k].site >> 2) - 1];
		pointer_traps[trap_count++] = (RtTrap){s->file, file, b->name, memory_death_cause, s->line, line, at, d->base + d->window};
		place_poison((uintptr_t)batch[k].place, batch[k].value, (u64)(uintptr_t)(trap_base + at));
	}
	MEMORY_UNLOCK();
}
/* Every recorded pointer into the dying span becomes a trap, and the records of places in it are forgotten. */
static void memory_trap_pointers(RtMemory *b, u8 *lo, u8 *hi, const char *file, i64 line) {
	memory_debug_ensure();
	uintptr_t sp = memory_death_sp ? memory_death_sp : (uintptr_t)&b;
	/* every bucket the span overlaps, each once: a span past the table wraps onto buckets already seen */
	size_t chunks = (size_t)(((uintptr_t)hi + 65535) >> 16) - (size_t)((uintptr_t)lo >> 16);
	if (hi <= lo) chunks = 0; if (chunks > CHUNK_BUCKETS) chunks = CHUNK_BUCKETS;
	RtDeath d = {((size_t)(hi - lo) + 65535) & ~(size_t)65535, 0, 0, 0}; if (d.window > TRAP_BYTES) d.window = TRAP_BYTES;
	RtPending batch[TRAP_BATCH]; RtPool *mine = memory_pool ? memory_pool : &store_pools[0];
	int pools = atomic_load_int(&pool_count);
	for (int k = 0; k < pools; k++) {
		RtPool *pool = &store_pools[k]; if (!atomic_load_int(&pool->ready)) continue;
		pool_lock(pool);
		/* Forget places in the dying span before looking at incoming pointers. */
		for (size_t c = 0; c < chunks; c++)
			for (u32 i = pool->places[chunk_bucket((uintptr_t)lo + (c << 16))], next; i; i = next) {
				RtStore *r = store_at(i); next = r->next_place;
				if (r->place >= (u64)(uintptr_t)lo && r->place < (u64)(uintptr_t)hi) store_remove(pool, i);
			}
		int pending = 0;
		for (size_t c = 0; c < chunks; c++)
			for (u32 i = pool->targets[chunk_bucket((uintptr_t)lo + (c << 16))], next; i; i = next) {
				RtStore *r = store_at(i); next = r->next_target;
				if (r->value < (u64)(uintptr_t)lo || r->value >= (u64)(uintptr_t)hi) continue;
				uintptr_t place = (uintptr_t)r->place; u64 current;
				/* sp is this thread's: it says nothing about a local of the thread that has another pool */
				if (pool == mine && store_dead_local(r, sp)) { store_remove(pool, i); continue; }
				if (pool != mine && (r->site & 3) == STORE_LOCAL) {
					if (place & 7) { store_remove(pool, i); continue; }
					current = (u64)atomic_load64((const i64 *)place);
				} else memcpy(&current, (void *)place, 8);
				if (current == r->value) {
					batch[pending++] = (RtPending){r->place, r->value, r->site};
					if (pending == TRAP_BATCH) { traps_write(&d, batch, pending, b, lo, file, line); pending = 0; }
				}
				store_remove(pool, i);
			}
		if (pending) traps_write(&d, batch, pending, b, lo, file, line);
		pool_unlock(pool);
	}
}
/* Rehash moved entries in place: poison surviving pointers into the live span (except skip_place, e.g. m->vals)
 * without overwriting the span's own bytes. */
static void memory_poison_targets(u8 *lo, u8 *hi, uintptr_t skip_place, const char *cause, const char *file, i64 line) {
	if (hi <= lo) return;
	memory_debug_ensure();
	RtMemory *b = memory_of((uintptr_t)lo); if (!b) return;
	const char *prev_cause = memory_death_cause; memory_death_cause = cause;
	uintptr_t sp = memory_death_sp ? memory_death_sp : (uintptr_t)&b;
	size_t chunks = (size_t)(((uintptr_t)hi + 65535) >> 16) - (size_t)((uintptr_t)lo >> 16);
	if (chunks > CHUNK_BUCKETS) chunks = CHUNK_BUCKETS;
	RtDeath d = {((size_t)(hi - lo) + 65535) & ~(size_t)65535, 0, 0, 0}; if (d.window > TRAP_BYTES) d.window = TRAP_BYTES;
	RtPending batch[TRAP_BATCH]; RtPool *mine = memory_pool ? memory_pool : &store_pools[0];
	int pools = atomic_load_int(&pool_count);
	for (int k = 0; k < pools; k++) {
		RtPool *pool = &store_pools[k]; if (!atomic_load_int(&pool->ready)) continue;
		pool_lock(pool);
		int pending = 0;
		for (size_t c = 0; c < chunks; c++)
			for (u32 i = pool->targets[chunk_bucket((uintptr_t)lo + (c << 16))], next; i; i = next) {
				RtStore *r = store_at(i); next = r->next_target;
				if (r->value < (u64)(uintptr_t)lo || r->value >= (u64)(uintptr_t)hi) continue;
				if ((uintptr_t)r->place == skip_place) continue;
				uintptr_t place = (uintptr_t)r->place; u64 current;
				if (pool == mine && store_dead_local(r, sp)) { store_remove(pool, i); continue; }
				if (pool != mine && (r->site & 3) == STORE_LOCAL) {
					if (place & 7) { store_remove(pool, i); continue; }
					current = (u64)atomic_load64((const i64 *)place);
				} else memcpy(&current, (void *)place, 8);
				if (current == r->value) {
					batch[pending++] = (RtPending){r->place, r->value, r->site};
					if (pending == TRAP_BATCH) { traps_write(&d, batch, pending, b, lo, file, line); pending = 0; }
				}
				store_remove(pool, i);
			}
		if (pending) traps_write(&d, batch, pending, b, lo, file, line);
		pool_unlock(pool);
	}
	memory_death_cause = prev_cause;
}
static void place_relink(RtPool *pool, u32 i, u64 new_place) {
	RtStore *r = store_at(i);
	u32 *link = &pool->hash[store_bucket(r->place)]; while (*link && *link != i) link = &store_at(*link)->next_hash;
	if (*link) *link = r->next_hash;
	if ((r->site & 3) == STORE_OWNED) {
		u32 *head = &pool->places[chunk_bucket((uintptr_t)r->place)];
		if (r->prev_place) store_at(r->prev_place)->next_place = r->next_place; else *head = r->next_place;
		if (r->next_place) store_at(r->next_place)->prev_place = r->prev_place;
	}
	r->place = new_place;
	unsigned nh = store_bucket(new_place);
	r->next_hash = pool->hash[nh]; pool->hash[nh] = i;
	if ((r->site & 3) == STORE_OWNED) {
		u32 *head = &pool->places[chunk_bucket((uintptr_t)new_place)];
		r->prev_place = 0; r->next_place = *head; if (*head) store_at(*head)->prev_place = i; *head = i;
	}
}
/* Keeps pointer-store place addresses in sync when map_rehash swaps two slots [a, a+n) and [b, b+n). */
static void memory_swap_places(const u8 *a, const u8 *b, i64 n) {
	if (n <= 0 || a == b) return;
	uintptr_t alo = (uintptr_t)a, ahi = alo + (uintptr_t)n;
	uintptr_t blo = (uintptr_t)b, bhi = blo + (uintptr_t)n;
	int pools = atomic_load_int(&pool_count);
	for (int k = 0; k < pools; k++) {
		RtPool *pool = &store_pools[k]; if (!atomic_load_int(&pool->ready)) continue;
		pool_lock(pool);
		size_t ca0 = alo >> 16, ca1 = (ahi - 1) >> 16, cb0 = blo >> 16, cb1 = (bhi - 1) >> 16;
		u32 moved[256]; u64 dest[256]; int nm = 0;
		for (size_t pass = 0; pass < 2; pass++) {
			size_t c0 = pass == 0 ? ca0 : cb0, c1 = pass == 0 ? ca1 : cb1;
			for (size_t c = c0; c <= c1; c++) {
				if (pass == 1 && c >= ca0 && c <= ca1) continue;
				for (u32 i = pool->places[c & (CHUNK_BUCKETS - 1)]; i; i = store_at(i)->next_place) {
					uintptr_t p = (uintptr_t)store_at(i)->place;
					if (p >= alo && p < ahi && nm < 256) { moved[nm] = i; dest[nm] = (u64)(blo + (p - alo)); nm++; }
					else if (p >= blo && p < bhi && nm < 256) { moved[nm] = i; dest[nm] = (u64)(alo + (p - blo)); nm++; }
				}
			}
		}
		for (int m = 0; m < nm; m++) place_relink(pool, moved[m], dest[m]);
		pool_unlock(pool);
	}
}
static int memory_fault(uintptr_t address, uintptr_t pc, uintptr_t sp, uintptr_t fp, void *context, int in_signal) {
	uintptr_t off = address - (uintptr_t)trap_base; if (!trap_base || off >= TRAP_BYTES) return 0;
	/* the trap whose window holds the address, the nearest below it: deaths on several threads interleave theirs */
	RtTrap *t = 0; char n[32]; out_final(2, in_signal);
	for (int k = 0; k < trap_count; k++) {
		RtTrap *c = &pointer_traps[k];
		if (c->offset <= off && off < c->end && (!t || c->offset >= t->offset)) t = c;
	}
	if (!t)
		err_str("panic: read through a pointer into memory that was freed or reset long ago (its record was recycled)\n");
	else {
		err_str("panic: read through a pointer into "); err_str(t->name);
		if (t->cause) { err_str(", into a container that "); err_str(t->cause); err_str(" at "); }
		else err_str(", which was freed or reset at ");
		err_str(t->death_file); err_str(":"); err_write(n, (size_t)fmt_i64(t->death_line, n));
		err_str("\n  the pointer was stored at "); err_str(t->store_file); err_str(":"); err_write(n, (size_t)fmt_i64(t->store_line, n));
		err_str("\n");
	}
#ifdef PMR_HAS_TRACE
	if (pc) { UwImg im; if (uw_img(&im)) { uw_n = 0; uw_havep = 0; uw_started = 0;
	uw_add(&im, pc);
#ifdef _WIN32
	uw_unwind(&im, context);
#else
	uw_walk(&im, fp, sp);
#endif
	uw_report(&im, 0, 0); } }
	else ss_print("", 0);
#else
	(void)pc; (void)sp; (void)fp; (void)context;
#endif
	plat_exit(101); return 1;
}
#else
static void memory_thread_begin(int slot, uintptr_t stack_top) { (void)slot; (void)stack_top; }
static void memory_thread_end(void) {}
void rt_record_pointer_store(void *place, const void *value, const char *file, i64 line) { (void)value; (void)place; (void)file; (void)line; }
static void memory_trap_pointers(RtMemory *b, u8 *lo, u8 *hi, const char *file, i64 line) {
	(void)b; (void)lo; (void)hi; (void)file; (void)line;
}
static void memory_poison_targets(u8 *lo, u8 *hi, uintptr_t skip_place, const char *cause, const char *file, i64 line) {
	(void)lo; (void)hi; (void)skip_place; (void)cause; (void)file; (void)line;
}
static void memory_swap_places(const u8 *a, const u8 *b, i64 n) { (void)a; (void)b; (void)n; }
static int memory_fault(uintptr_t address, uintptr_t pc, uintptr_t sp, uintptr_t fp, void *context, int in_signal) {
	(void)address; (void)pc; (void)sp; (void)fp; (void)context; (void)in_signal; return 0;
}
#endif
static void memory_fill_dead(u8 *lo, u8 *hi) {
#ifdef PMR_RELEASE
	if (hi > lo) memset(lo, 0, (size_t)(hi - lo));
#else
	if (hi > lo) memset(lo, 0xDD, (size_t)(hi - lo));
#endif
}
static void memory_die(RtMemory *b, u8 *lo, u8 *hi, const char *file, i64 line) {
	memory_trap_pointers(b, lo, hi, file, line);
	memory_fill_dead(lo, hi);
}
