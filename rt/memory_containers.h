/* Checked byte counts at the ABI boundary prevent malformed input wrapping a cap. */
static i64 memory_bytes(i64 n, i64 size, const char *file, i64 line) {
	if (n < 0 || size < 0 || (size && (u64)n > INT64_MAX / (u64)size)) memory_fail("allocation size overflow", file, line);
	return n * size;
}
void *rt_try_alloc_in(RtAllocator *a, i64 size, i64 align, const char *file, i64 line) {
	if (!a || !a->handler) return 0;
	RtRequest r = {0}; r.tag = RQ_ALLOC; r.alloc.size = size; r.alloc.align = align;
	return memory_ask(a, r, file, line);
}
RtMap *rt_map_new_in(RtAllocator *a, i64 cap, i64 ks, i64 vs, i64 kstr, const u8 *ktab, const char *file, i64 line) {
	if (cap < 0 || cap > INT64_MAX / 4) memory_fail("invalid Map capacity", file, line); i64 slots = 8; while (slots < cap * 2) slots *= 2;
	RtMap *m = rt_alloc_in(a, sizeof *m, 8, file, line); m->cap = cap; m->slots = slots; m->ksize = ks; m->vsize = vs; m->kstr = kstr; m->ktab = (u64)(uintptr_t)ktab; m->dead = 0;
	m->keys = (u64)(uintptr_t)rt_alloc_in(a, memory_bytes(slots, ks, file, line), 8, file, line);
	m->vals = (u64)(uintptr_t)rt_alloc_in(a, memory_bytes(slots, vs ? vs : 1, file, line), 8, file, line);
	m->used = (u64)(uintptr_t)rt_alloc_in(a, slots, 1, file, line); return m;
}
void rt_grow_in(RtAllocator *a, u8 *h, i64 cap, i64 es, i64 align, const char *file, i64 line) {
	u64 ptr; i64 len, old; memcpy(&ptr, h, 8); memcpy(&len, h + 8, 8); memcpy(&old, h + 16, 8);
	if (cap < old || cap < len) memory_fail("grow cannot shrink capacity", file, line);
	if (cap == old) return;
	MEMORY_ENTER(0);
	void *p = rt_resize_in(a, (void *)(uintptr_t)ptr, memory_bytes(old, es, file, line), memory_bytes(cap, es, file, line), align, file, line);
	ptr = (u64)(uintptr_t)p; memcpy(h, &ptr, 8); memcpy(h + 16, &cap, 8); MEMORY_LEAVE();
}
void rt_map_grow_in(RtAllocator *a, RtMap *m, i64 cap, const char *file, i64 line) {
	if (cap < m->cap) memory_fail("grow cannot shrink capacity", file, line); if (cap == m->cap) return;
	memory_check_owner(a, m, file, line); MEMORY_ENTER("grew and moved");
	RtMap *n = rt_map_new_in(a, cap, m->ksize, m->vsize, m->kstr, (const u8 *)(uintptr_t)m->ktab, file, line);
	for (i64 i = 0; i < m->slots; i++) if (MUSED(m)[i] == 1) {   /* the keys differ: no compare, one hash each */
		const u8 *k = MKEYS(m) + i * m->ksize; i64 fresh, j = map_place(n, k, map_empty_slot(n, key_hash(m, k)), &fresh);
		if (m->vsize > 0) memcpy(MVALS(n) + j * m->vsize, MVALS(m) + i * m->vsize, (size_t)m->vsize);
	}
	rt_free_in(a, MKEYS(m), m->slots * m->ksize, file, line);
	rt_free_in(a, MVALS(m), m->slots * (m->vsize ? m->vsize : 1), file, line);
	rt_free_in(a, MUSED(m), m->slots, file, line);
	*m = *n; rt_free_in(a, n, sizeof *n, file, line);
	MEMORY_LEAVE();
}
/* rt_map_insert, but a new key in a full Map first grows it through a, to twice its capacity, 8 at least */
i64 rt_map_insert_in(RtAllocator *a, RtMap *m, const u8 *k, i64 *fresh, const char *file, i64 line) {
	u64 h = key_hash(m, k);
	i64 open, f = map_probe(m, k, h, &open);
	if (f >= 0) { *fresh = 0; return f; }
	if (m->len >= m->cap) {   /* the new tables have no deleted slots: k goes in the first empty one on its path */
		MEMORY_ENTER(0); rt_map_grow_in(a, m, m->cap < 4 ? 8 : m->cap * 2, file, line); MEMORY_LEAVE();
		open = map_empty_slot(m, h);
	} else if (map_crowded(m)) { map_rehash(m, file, line); open = map_empty_slot(m, h); }
	return map_place(m, k, open, fresh);
}
void rt_map_free_in(RtAllocator *a, RtMap *m, const char *file, i64 line) {
	if (!m) return; memory_check_owner(a, m, file, line); MEMORY_ENTER(0);
	rt_free_in(a, MKEYS(m), m->slots * m->ksize, file, line);
	rt_free_in(a, MVALS(m), m->slots * (m->vsize ? m->vsize : 1), file, line);
	rt_free_in(a, MUSED(m), m->slots, file, line);
	rt_free_in(a, m, sizeof *m, file, line); MEMORY_LEAVE();
}
void rt_deep_copy_in(RtAllocator *a, u8 *p, const u8 *tab, i64 root, const char *file, i64 line) {
	RtAllocator *old = dc_allocator; const char *of = dc_file; i64 ol = dc_line;
	dc_allocator = a; dc_file = file; dc_line = line; dc_fix(p, tab, (u32)root); dc_allocator = old; dc_file = of; dc_line = ol;
}
