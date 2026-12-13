/* A part of gen.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Statements
 * ====================================================================== */

static void gen_return(u32 n) {
	Frame *f = &frames.v[cur_frame];
	GenValue g = gv_val(0);
	int has = NA(n) != NONE;
	if (has) g = gen_value(NA(n));
	if (terminated()) return;
	f = &frames.v[cur_frame];
	if (f->is_inline) {
		if (f->has_result) {
			if (has) store(f->result, g, f->ret);
			else if (type_void_result(f->ret)) tyg_zero(proc, f->result, tsize(f->ret));   /* ok (tag 0) */
		}
		tyg_jump(proc, f->exit);
		return;
	}
	if (gen_in_main) rtcall("rt_memtrace_scan", 'v', "");
	trace_pop();
	if (f->ret == TYPE_NOTHING) { tyg_ret_void(proc); return; }
	if (!has && type_void_result(f->ret)) {   /* a bare return in Nothing | E succeeds: tag 0 */
		tyg_addr r = temp(f->ret);
		tyg_zero(proc, r, tsize(f->ret));
		if (is_scalar(f->ret)) tyg_ret(proc, tyg_load(proc, scalar_of(f->ret), r));
		else tyg_ret_mem(proc, r);
		return;
	}
	if (!has) { tyg_ret_void(proc); return; }
	if (is_scalar(f->ret)) tyg_ret(proc, g.val);
	else tyg_ret_mem(proc, g.addr);
}

static void gen_jump(u32 n, int is_break) {
	StrId label = NB(n);
	int target = -1;
	for (u32 i = gloops.n; i-- > 0;) {
		GLoop *l = &gloops.v[i];
		if (label != NONE) {
			if (l->kind == GL_LOOP && l->label == label && l->frame == cur_frame) {
				if (!is_break && l->inline_for) {
					/* continue on an inline for: end this run of its block, the run in the for's own frame */
					for (u32 j = i + 1; j < gloops.n; j++) if (gloops.v[j].kind == GL_BLOCKRUN && gloops.v[j].frame == l->frame) { target = (int)j; break; }
				} else target = (int)i;
				break;
			}
			continue;
		}
		/* a block run: break leaves the inline call the block was passed to, continue ends this run */
		target = (int)i;
		break;
	}
	if (target < 0) { tyg_unreachable(proc); return; }
	GLoop *l = &gloops.v[target];
	tyg_jump(proc, is_break ? l->brk : l->cont);
}

/* ---- loops ---- */

static void push_gloop(StrId label, tyg_block brk, tyg_block cont) {
	GLoop g; memset(&g, 0, sizeof g);
	g.kind = GL_LOOP; g.label = label; g.frame = cur_frame; g.brk = brk; g.cont = cont;
	vpush(gloops, g);
}

static void set_decl_local(u32 d, TypeId t) {
	tyg_local l = typed_local(t);
	dstore[d].kind = ST_LOCAL; dstore[d].base = l;
}

enum { FK_RANGE, FK_ARRAY, FK_ARRAY_PTR, FK_MAP, FK_MAP_PTR, FK_STR, FK_FREE, FK_DRAIN, FK_INLINE, FK_SPLIT };
enum { FK_FIXED = 100, FK_FIXED_PTR };   /* for over a [N]T */
enum { FK_CHAN = 105 };   /* for over a Channel: received into the variable until closed and empty */
/* for k, v in consume(own m): the map consumed, each own value handed over;
   free(own m, mut a): the same, then the tables go back */
enum { FK_MAP_FREE = 106, FK_MAP_RELEASE };
enum { FK_CHAN_FREE = 108 };   /* for message in consume(own channel): runs as FK_CHAN */
enum { FK_ARRAY_RELEASE = 109 };   /* for x in free(own a, mut allocator): runs as FK_FREE, then the buffer goes back */

/* address of a container header (Array, String, Str) or of a Map handle */
static tyg_val container_ptr(u32 a);
/* the same for an argument that may be passed by value (a String or Str parameter): a value is put in a temporary */
static tyg_val hdr_addr(u32 a) {
	TypeId t = vtype(a);
	if (TK(t) == TY_PTR || (node_cfl[a] & C_ADDR) || (NK(a) == N_MARK && NX(a) == MARK_OWN)) return container_ptr(a);
	return tyg_addr_of(proc, to_mem(gen_value(a), t));
}
static tyg_val container_ptr(u32 a) {
	if (NK(a) == N_MARK && NX(a) == MARK_OWN) {
		u32 in = NA(a);
		if (gen_is_place(in)) return tyg_addr_of(proc, gen_place(in));
		return tyg_addr_of(proc, to_mem(gen_value(in), node_type[in]));
	}
	return gen_ptr_arg(a);
}

/* A captured range bound may be compared with the live header on later
   iterations only if nothing in the body can change that header. */
static int range_body_preserves_len(u32 n, int depth) {
	if (n == NONE) return 1;
	if (depth > 100 || (NF(n) & F_DUMP) || (node_cfl[n] & C_CAPTURE)) return 0;
	if (node_cfl[n] & C_FOLD) return 1;
	switch (NK(n)) {
	case N_BLOCK:
		for (u32 j = 0; j < NB(n); j++)
			if (!range_body_preserves_len(extra.v[NA(n) + j], depth + 1)) return 0;
		return 1;
	case N_RETURN: case N_EXPRSTMT: case N_LET: return range_body_preserves_len(NA(n), depth + 1);
	case N_BREAK: case N_CONTINUE: return 1;
	case N_IF:
		return range_body_preserves_len(NA(n), depth + 1) &&
			range_body_preserves_len(extra.v[NB(n)], depth + 1) &&
			range_body_preserves_len(extra.v[NB(n) + 1], depth + 1);
	case N_SET: {
		/* A private integer accumulator cannot alias the header. */
		u32 place = NA(n);
		return place_key_of(place).kind == PK_DECL && range_body_preserves_len(NB(n), depth + 1);
	}
	case N_CALL: case N_DOTCALL:
		return (node_cfl[n] & C_BUILTIN) && (node_ref[n] == BI_LEN || node_ref[n] == BI_STR_AS_BYTES || node_ref[n] == BI_SOME) &&
			node_aux[n] != NONE && extra.v[node_aux[n]] == 1 &&
			range_body_preserves_len(extra.v[node_aux[n] + 1], depth + 1);
	case N_INT: case N_FLOAT: case N_BOOL: case N_CHAR: case N_STR: case N_NONE:
	case N_IDENT: case N_QUAL: case N_SIZEOF: return 1;
	case N_MARK: case N_UN: case N_DEREF: case N_FIELDX: return range_body_preserves_len(NA(n), depth + 1);
	case N_CAST: return range_body_preserves_len(NB(n), depth + 1);
	case N_INDEX: {
		TypeId t = node_type[NA(n)];
		if (t == NONE) return 0;
		if (TK(t) == TY_PTR) t = types.v[t].a;
		if (TK(t) == TY_MAP) return 0;   /* key hooks */
	}
	/* fall through */
	case N_BIN:
		return !(node_cfl[n] & C_OPTCMP) && range_body_preserves_len(NA(n), depth + 1) &&
			range_body_preserves_len(NB(n), depth + 1);
	default: return 0;
	}
}

static void gen_for(u32 n) {
	u32 rec = NA(n);
	u32 nv = extra.v[rec];
	u32 body = extra.v[rec + 2 + nv];
	StrId label = extra.v[rec + 3 + nv];
	u32 iter = extra.v[rec + 1 + nv];
	u32 drec = node_aux[n];
	int kind = (int)extra.v[drec];
	if (kind == FK_INLINE) {
		tyg_block after = tyg_block_new(proc);
		push_gloop(label, after, after);
		gloops.v[gloops.n - 1].inline_for = 1;
		gen_inline(iter, n);
		gloops.n--;
		if (!terminated()) tyg_jump(proc, after);
		tyg_block_set(proc, after);
		return;
	}
	u32 vd[8];
	for (u32 k = 0; k < nv && k < 8; k++) vd[k] = extra.v[drec + 2 + k];
	u32 cont_node = extra.v[drec + 2 + nv];
	tyg_block head = tyg_block_new(proc), bodyb = tyg_block_new(proc), step = tyg_block_new(proc), done = tyg_block_new(proc);
	tyg_local i = tyg_local_new(proc, 8, 8);
	tyg_local lim = tyg_local_new(proc, 8, 8);
	tyg_local hp = tyg_local_new(proc, 8, 8);   /* header pointer */
	tyg_local aux = tyg_local_new(proc, 8, 8);
	for (u32 k = 0; k < nv; k++) set_decl_local(vd[k], decls.v[vd[k]].type);
	TypeId ct = NONE;
	switch (kind) {
	case FK_RANGE: {
		TypeId t = node_type[iter];
		tyg_val lo = gen_value(NA(iter)).val, hi = gen_value(NB(iter)).val;
		tyg_store(proc, tyg_at_local(i, 0), num_convert(lo, t, TYPE_INT));
		tyg_store(proc, tyg_at_local(lim, 0), num_convert(hi, t, TYPE_INT));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_branch(proc, tyg_cmp(proc, NX(iter) == T_DOTDOTEQ ? (type_is_signed(t) ? TYG_SLE : TYG_ULE) : (type_is_signed(t) ? TYG_SLT : TYG_ULT),
			iv, tyg_load(proc, TYG_I64, tyg_at_local(lim, 0))), bodyb, done);
		tyg_block_set(proc, bodyb);
		tyg_store(proc, store_addr(dstore[vd[0]]), num_convert(tyg_load(proc, TYG_I64, tyg_at_local(i, 0)), TYPE_INT, t));
		break;
	}
	case FK_ARRAY: case FK_ARRAY_PTR: case FK_STR: case FK_FREE: case FK_DRAIN: case FK_ARRAY_RELEASE: {
		tyg_store(proc, tyg_at_local(hp, 0), container_ptr(cont_node));
		/* the allocator the buffer goes back to, evaluated once, before the body */
		if (kind == FK_ARRAY_RELEASE) tyg_store(proc, tyg_at_local(aux, 0), gen_ptr_arg(extra.v[node_aux[iter] + 2]));
		ct = node_type[NK(cont_node) == N_MARK ? NA(cont_node) : cont_node];
		if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (kind == FK_FREE || kind == FK_ARRAY_RELEASE) {
			/* the array is consumed: copy its header so later code cannot see it */
			tyg_addr h = temp(ct);
			tyg_copy(proc, h, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0)), 0), 24);
			tyg_store(proc, tyg_at_local(hp, 0), tyg_addr_of(proc, h));
		}
		tyg_store(proc, tyg_at_local(i, 0), int_const(0));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_val len = hdr_field(h, 8);
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, iv, len), bodyb, done);
		tyg_block_set(proc, bodyb);
		TypeId et = kind == FK_STR ? TYPE_U8 : types.v[ct].a;
		u32 es = tsize(et);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_val ep = tyg_ptr_add(proc, hdr_ptr(h, 0), es == 1 ? iv : tyg_bin(proc, TYG_MUL, iv, int_const(es)));
		u32 ev = vd[nv - 1];
		if (nv == 2) tyg_store(proc, store_addr(dstore[vd[0]]), iv);
		if (kind == FK_ARRAY_PTR) tyg_store(proc, store_addr(dstore[ev]), ep);
		else store(store_addr(dstore[ev]), load(tag_elem(tyg_at_val(ep, 0), et), et), et);
		break;
	}
	case FK_FIXED: case FK_FIXED_PTR: {
		/* hp: the address of the array; the length is a constant */
		tyg_store(proc, tyg_at_local(hp, 0), container_ptr(cont_node));
		ct = node_type[cont_node];
		if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		TypeId et = types.v[ct].a;
		u32 es = tsize(et);
		tyg_store(proc, tyg_at_local(i, 0), int_const(0));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, iv, int_const(types.v[ct].b)), bodyb, done);
		tyg_block_set(proc, bodyb);
		iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_val ep = tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0)), es == 1 ? iv : tyg_bin(proc, TYG_MUL, iv, int_const(es)));
		u32 ev = vd[nv - 1];
		if (nv == 2) tyg_store(proc, store_addr(dstore[vd[0]]), iv);
		if (kind == FK_FIXED_PTR) tyg_store(proc, store_addr(dstore[ev]), ep);
		else store(store_addr(dstore[ev]), load(tyg_at_val(ep, 0), et), et);
		break;
	}
	case FK_MAP: case FK_MAP_PTR: case FK_MAP_FREE: case FK_MAP_RELEASE: {
		tyg_val mp;
		mp = tyg_load(proc, TYG_PTR, tyg_at_val(container_ptr(cont_node), 0));
		/* the allocator the tables go back to, evaluated once, before the body */
		if (kind == FK_MAP_RELEASE) tyg_store(proc, tyg_at_local(aux, 0), gen_ptr_arg(extra.v[node_aux[iter] + 2]));
		ct = node_type[NK(cont_node) == N_MARK ? NA(cont_node) : cont_node]; if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		tyg_store(proc, tyg_at_local(hp, 0), mp);
		tyg_store(proc, tyg_at_local(i, 0), int_const(0));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_block chk = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, iv, tyg_load(proc, TYG_I64, tyg_at_val(m, 40))), chk, done);
		tyg_block_set(proc, chk);
		m = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_val used = tyg_load(proc, TYG_I8, tyg_at_val(tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 16)), iv), 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_EQ, used, tyg_iconst(proc, TYG_I8, 1)), bodyb, step);
		tyg_block_set(proc, bodyb);
		TypeId kt = types.v[ct].a, vt = types.v[ct].b;
		m = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_val kp = tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 0)), tyg_bin(proc, TYG_MUL, iv, int_const(tsize(kt))));
		store(store_addr(dstore[vd[0]]), load(tyg_at_val(kp, 0), kt), kt);
		if (nv == 2) {
			tyg_val vp = tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 8)), tyg_bin(proc, TYG_MUL, iv, int_const(tsize(vt))));
			if (kind == FK_MAP_PTR) tyg_store(proc, store_addr(dstore[vd[1]]), vp);
			else store(store_addr(dstore[vd[1]]), load(tyg_at_val(vp, 0), vt), vt);
		}
		break;
	}
	case FK_CHAN: case FK_CHAN_FREE: {
		tyg_store(proc, tyg_at_local(hp, 0), tyg_load(proc, TYG_PTR, tyg_at_val(container_ptr(cont_node), 0)));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		u32 ctok = NT(n);
		tyg_val ok = rtcall("rt_chan_recv", 'l', "pplpl", tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0)), tyg_addr_of(proc, store_addr(dstore[vd[0]])), int_const(1),
			str_ptr(file_str(ctok)), int_const(line_of(ctok)));
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, ok, int_const(0)), bodyb, done);
		tyg_block_set(proc, bodyb);
		break;
	}
	case FK_SPLIT: {
		/* i: start of the piece, aux: its end */
		u32 rec2 = node_aux[iter];
		u32 s_node = extra.v[rec2 + 1], sep_node = extra.v[rec2 + 2];
		tyg_addr s = to_mem(gen_value(s_node), TYPE_STR);
		tyg_store(proc, tyg_at_local(hp, 0), tyg_addr_of(proc, s));
		tyg_local sepl = tyg_local_new(proc, 1, 1);
		tyg_store(proc, tyg_at_local(sepl, 0), gen_value(sep_node).val);
		tyg_store(proc, tyg_at_local(i, 0), int_const(0));
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_val len = hdr_field(h, 8);
		tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		tyg_block find = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SLE, iv, len), find, done);
		tyg_block_set(proc, find);
		/* aux = position of the next separator, or len */
		tyg_store(proc, tyg_at_local(aux, 0), iv);
		tyg_block fh = tyg_block_new(proc), fb = tyg_block_new(proc), fn = tyg_block_new(proc);
		tyg_jump(proc, fh);
		tyg_block_set(proc, fh);
		tyg_val j = tyg_load(proc, TYG_I64, tyg_at_local(aux, 0));
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, j, hdr_field(h, 8)), fb, bodyb);
		tyg_block_set(proc, fb);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		j = tyg_load(proc, TYG_I64, tyg_at_local(aux, 0));
		tyg_val c = tyg_load(proc, TYG_I8, tyg_at_val(tyg_ptr_add(proc, hdr_ptr(h, 0), j), 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_EQ, c, tyg_load(proc, TYG_I8, tyg_at_local(sepl, 0))), bodyb, fn);
		tyg_block_set(proc, fn);
		tyg_store(proc, tyg_at_local(aux, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(aux, 0)), int_const(1)));
		tyg_jump(proc, fh);
		tyg_block_set(proc, bodyb);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		iv = tyg_load(proc, TYG_I64, tyg_at_local(i, 0));
		j = tyg_load(proc, TYG_I64, tyg_at_local(aux, 0));
		tyg_addr part = store_addr(dstore[vd[0]]);
		tyg_store(proc, part, tyg_ptr_add(proc, hdr_ptr(h, 0), iv));
		tyg_store(proc, addr_off(part, 8), tyg_bin(proc, TYG_SUB, j, iv));
		break;
	}
	}
	push_gloop(label, done, step);
	u32 mark = rfacts.n;
	if (kind == FK_RANGE && NX(iter) == T_DOTDOT && type_is_signed(node_type[iter]))
		push_range_facts(iter, vd[0], range_body_preserves_len(body, 0));
	gen_block(body);
	rfacts.n = mark;
	gloops.n--;
	if (!terminated()) tyg_jump(proc, step);
	tyg_block_set(proc, step);
	/* Stop before incrementing the inclusive endpoint, including MAX_INT/MAX_UINT.
	   continue targets this check too. Bounds have already been evaluated once. */
	if (kind == FK_RANGE && NX(iter) == T_DOTDOTEQ) {
		tyg_block increment = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tyg_load(proc, TYG_I64, tyg_at_local(i, 0)), tyg_load(proc, TYG_I64, tyg_at_local(lim, 0))), done, increment);
		tyg_block_set(proc, increment);
	}
	if (kind == FK_SPLIT) {
		/* The final piece may end at INT64_MAX. Recheck the live header after its body. */
		tyg_block increment = tyg_block_new(proc);
		tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_val end = tyg_load(proc, TYG_I64, tyg_at_local(aux, 0));
		tyg_branch(proc, tyg_cmp(proc, TYG_SLT, end, hdr_field(h, 8)), increment, done);
		tyg_block_set(proc, increment);
		tyg_store(proc, tyg_at_local(i, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(aux, 0)), int_const(1)));
	} else tyg_store(proc, tyg_at_local(i, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(i, 0)), int_const(1)));
	tyg_jump(proc, head);
	tyg_block_set(proc, done);
	if (kind == FK_DRAIN) tyg_store(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0)), 8), int_const(0));
	if (kind == FK_MAP_RELEASE) {
		u32 tok = NT(iter);   /* every value is out: break and return cannot leave the loop early */
		rtcall("rt_map_free_in", 'v', "pppl", tyg_load(proc, TYG_PTR, tyg_at_local(aux, 0)), tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0)),
			str_ptr(file_str(tok)), int_const(line_of(tok)));
	}
	if (kind == FK_ARRAY_RELEASE) {
		u32 tok = NT(iter);   /* every element is out: break and return cannot leave the loop early */
		tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hp, 0));
		tyg_val bytes = tyg_bin(proc, TYG_MUL, hdr_field(h, 16), int_const(tsize(types.v[ct].a)));
		rtcall("rt_free_in", 'v', "pplpl", tyg_load(proc, TYG_PTR, tyg_at_local(aux, 0)), hdr_ptr(h, 0), bytes,
			str_ptr(file_str(tok)), int_const(line_of(tok)));
	}
}

/* ---- set, and gen_stmt: one case per statement ---- */

static int is_trivial_rhs(u32 n) {
	if (n == NONE || (NF(n) & F_DUMP) || (node_cfl[n] & C_CAPTURE)) return 0;
	if (node_cfl[n] & C_FOLD) return 1;
	switch (NK(n)) {
	case N_INT: case N_FLOAT: case N_CHAR: case N_BOOL: case N_SIZEOF: return 1;
	case N_IDENT: case N_QUAL: return is_scalar(node_type[n]) && !(node_cfl[n] & C_FNADDR);
	default: return 0;
	}
}

static void gen_set(u32 n) {
	u32 place = NA(n), val = NB(n);
	int op = NX(n);
	TypeId pt = node_type[place];
	u32 outer_place = map_insert_place;
	if (op == T_EQ) map_insert_place = place;
	tyg_addr a = gen_place(place);
	map_insert_place = outer_place;
	int direct = a.kind == TYG_ADDR_LOCAL || a.kind == TYG_ADDR_SYM || is_trivial_rhs(val);
	tyg_local al = 0;
	if (!direct) {
		al = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(al, 0), tyg_addr_of(proc, a));
	}
	GenValue v = gen_value(val);
	if (terminated()) return;
	if (op == T_EQ) {
		if (direct) {
			if (!gen_release && (types.v[pt].flags & TF_HOLDS_MEM)) {
				int dest = place_dest(place);
				if (dest != DEST_NONE) record_pointer_stores(v, pt, dest, tyg_addr_of(proc, a), NT(n));
			}
			store(a, v, pt);
		} else {
			record_pointer_stores(v, pt, place_dest(place), tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), NT(n));
			store(same_tag(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), 0), a), v, pt);
		}
		return;
	}
	tyg_val rhs = num_convert(v.val, vtype(val), pt);
	tyg_addr pa = direct ? a : same_tag(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), 0), a);
	tyg_val cur = tyg_load(proc, scalar_of(pt), pa);
	int bop = op == T_PLUSEQ ? T_PLUS : op == T_MINUSEQ ? T_MINUS : op == T_STAREQ ? T_STAR : T_SLASH;
	arith_tok = !wrapping_now && can_skip_overflow(bop, place, val, pt) ? NONE : NT(n);
	tyg_store(proc, pa, arith(bop, cur, rhs, pt));
}

static void gen_stmt(u32 n) {
	if (terminated()) return;
	{
		u32 line, col; tok_pos(NT(n), &line, &col);
		tyg_loc(proc, mod_file_of(toks.v[NT(n)].mod), (int)line, (int)col);
	}
	switch (NK(n)) {
	case N_LET: {
		GenValue v = gen_value(NA(n));
		if (terminated() || (NF(n) & F_DISCARD)) return;
		u32 d = node_ref[n];
		TypeId t = decls.v[d].type;
		if (can_bind_scalar(d)) { dstore[d] = (Store){ST_SCALAR, v.val}; break; }
		set_decl_local(d, t);
		if (gen_release && !type_is_nocopy(t)) {
			u32 flags = decls.v[d].flags & (DF_RO | DF_MUT);
			u32 l = dstore[d].base;
			while (local_aliasing.n <= l) vpush(local_aliasing, 0);
			if (flags == DF_RO) local_aliasing.v[l] = TYG_LOCAL_IMMUTABLE;
			if (flags == DF_MUT) local_aliasing.v[l] = TYG_LOCAL_CALL_BORROWED;
		}
		if (!gen_release && tracked_local(t)) record_pointer_stores(v, t, DEST_ADDR, tyg_addr_of(proc, store_addr(dstore[d])), NT(n));
		if (tsize(t)) store(store_addr(dstore[d]), v, t);
		break;
	}
	case N_SET:
		if (UNLIKELY(NF(NA(n)) & F_DUMP)) {   /* set #dump x = v: x shown once it holds v */
			u32 busy = dump_busy; dump_busy = NA(n);
			gen_set(n);
			dump_busy = busy;
			if (!terminated()) gen_dumped(NA(n), NULL);
		} else gen_set(n);
		range_store_barrier(NA(n));
		break;
	case N_IF: gen_if(n, 0); break;
	case N_MATCH: gen_match(n, 0); break;
	case N_IFAS: gen_ifas(n, 0); break;
	case N_IFLET: gen_iflet(n, 0); break;
	case N_BLOCK: gen_block(n); break;
	case N_LOOP: {
		forget_range_facts();
		tyg_block head = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		push_gloop(NB(n), done, head);
		gen_block(NA(n));
		gloops.n--;
		if (!terminated()) tyg_jump(proc, head);
		tyg_block_set(proc, done);
		break;
	}
	case N_WHILE: {
		forget_range_facts();
		u32 mark = rfacts.n;
		u32 rec = NB(n);
		tyg_block head = tyg_block_new(proc), body = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_jump(proc, head);
		tyg_block_set(proc, head);
		gen_cond(NA(n), body, done);
		push_cond_facts(NA(n));
		tyg_block_set(proc, body);
		push_gloop(extra.v[rec + 1], done, head);
		gen_block(extra.v[rec]);
		rfacts.n = mark;
		gloops.n--;
		if (!terminated()) tyg_jump(proc, head);
		tyg_block_set(proc, done);
		break;
	}
	case N_FOR: forget_range_facts(); gen_for(n); break;
	case N_BREAK: gen_jump(n, 1); break;
	case N_CONTINUE: gen_jump(n, 0); break;
	case N_RETURN: gen_return(n); break;
	case N_EXPRSTMT: {
		u32 e = NA(n);
		if (NK(e) == N_IF) gen_if(e, 0);
		else if (NK(e) == N_MATCH) gen_match(e, 0);
		else gen_value(e);
		break;
	}
	}
}

static void gen_block(u32 n) {
	if (NK(n) != N_BLOCK) { gen_branch(n, NULL, TYPE_NOTHING); return; }
	for (u32 i = 0; i < NB(n); i++) {
		if (terminated()) break;
		gen_stmt(extra.v[NA(n) + i]);
	}
}
