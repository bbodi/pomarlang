/* A part of gen.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Builtins
 * ====================================================================== */

static __thread u32 bargs[33]; static __thread u32 bnargs;


/* a Str value from an argument that is a Str, a String, or a pointer to one */
static tyg_addr str_arg(u32 a) {
	TypeId t = vtype(a);
	if (TK(t) == TY_PTR) return tyg_at_val(gen_value(a).val, 0);
	return to_mem(gen_value(a), t);
}

/* ---- printing: a Writer (std/string) on the stack, and each value's core::fmt called with it ---- */

/* core::fmt(x, &w) for the declaration d */
static void call_fmt(u32 d, GenValue x, TypeId pt, tyg_addr w) {
	tyg_arg args[2]; int na = 0;
	push_arg(args, &na, x, pt);
	memset(&args[na], 0, sizeof args[na]); args[na++].val = tyg_addr_of(proc, w);
	tyg_call(proc, sig_of(decls.v[d].aux), tyg_direct(decl_sym(d)), args, na, NULL, NULL);
}

static void put_lit(StrId text, tyg_addr w) { rtcall("rt_w_bytes", 'v', "ppl", tyg_addr_of(proc, w), str_ptr(text), int_const(text_len(text))); }

/* a value of type t into w through op: PR_BI | kind for a builtin type, PR_NAME for an enum tag's name,
   else its core::fmt decl */
static void put_value(GenValue g, TypeId t, u32 op, tyg_addr w) {
	Type *ty = &types.v[t];
	if (op == NONE) return;
	if (op & PR_BI) {
		tyg_val wp = tyg_addr_of(proc, w);
		switch (op & ~PR_BI) {
		/* a String's first two words are a Str */
		case PR_STR:
			rtcall("rt_w_bytes", 'v', "ppl", wp, tyg_load(proc, TYG_PTR, g.addr), tyg_load(proc, TYG_I64, addr_off(g.addr, 8)));
			return;
		case PR_BOOL: rtcall("rt_w_bool", 'v', "pl", wp, num_convert(g.val, TYPE_U8, TYPE_U64)); return;
		case PR_INT: rtcall("rt_w_i64", 'v', "pl", wp, num_convert(g.val, t, TYPE_INT)); return;
		case PR_U64: rtcall("rt_w_u64", 'v', "pl", wp, g.val); return;
		case PR_F64: rtcall("rt_w_f64", 'v', "pdl", wp, g.val, int_const(-1)); return;
		case PR_F32: rtcall("rt_w_f32", 'v', "pf", wp, g.val); return;
		case PR_HEX: rtcall("rt_w_hex", 'v', "pl", wp, tyg_convert(proc, TYG_PTRTOINT, TYG_I64, g.val)); return;
		case PR_QSTR: rtcall("rt_w_quoted", 'v', "ppl", wp, tyg_load(proc, TYG_PTR, g.addr), tyg_load(proc, TYG_I64, addr_off(g.addr, 8))); return;
		case PR_FN: put_lit(text_c("fn"), w); return;
		case PR_OPAQUE: put_lit(text_c(type_str(t)), w); return;
		}
		return;
	}
	if (op & PR_DEF) {
		/* the generated printer takes the value's address */
		tyg_addr a = g.addr;
		if (!g.mem) { a = temp(t); store(a, g, t); }
		tyg_arg args[2]; memset(args, 0, sizeof args);
		args[0].val = tyg_addr_of(proc, a); args[1].val = tyg_addr_of(proc, w);
		tyg_call(proc, dfsig, tyg_direct(printer_sym(op & ~PR_DEF)), args, 2, NULL, NULL);
		return;
	}
	if (op == PR_NAME) {
		if (ty->kind != TY_ENUM && ty->kind != TY_ERRSET) { put_lit(ty->name, w); return; }   /* an error or variant struct */
		tyg_val tag = tag_load(g.addr, t);
		tyg_block done = tyg_block_new(proc);
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			i64 tv = ty->kind == TY_ERRSET ? types.v[f.type].tag : i;
			tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, tv)), yes, no);
			tyg_block_set(proc, yes);
			put_lit(f.name, w);
			tyg_jump(proc, done);
			tyg_block_set(proc, no);
		}
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return;
	}
	Sig *sg = &sigs.v[decls.v[op].aux];
	call_fmt(op, g, sparams.v[sg->pstart].type, w);
}

/* A #text binding is expanded only at a writer, never materialized as a String. */
static void put_text(u32 n, tyg_addr w) {
	if (NK(n) == N_IDENT && TK(node_type[n]) == TY_TEXT) {
		put_text(binds.v[dstore[node_ref[n]].base].body, w); return;
	}
	if (NK(n) == N_STR) { put_lit(NA(n), w); return; }
	if (NK(n) == N_CALL && NX(n) == CALL_ISTR) {
		u32 rec = node_aux[n], count = extra.v[rec];
		for (u32 i = 0; i < count; i++) {
			u32 a = extra.v[rec + 1 + i], op = extra.v[rec + 1 + count + i];
			if (NK(a) == N_STR) put_lit(NA(a), w);
			else if (op == (PR_BI | PR_TEXT)) put_text(a, w);
			else put_value(gen_value(a), vtype(a), op, w);
		}
		return;
	}
	/* the checker lets nothing else be #text: anything that slips through would be read as a Str */
	if (TK(vtype(n)) == TY_TEXT) { fprintf(stderr, "internal: #text value with no writer\n"); abort(); }
	put_value(gen_value(n), vtype(n), PR_BI | PR_STR, w);
}

static tyg_val alloc_bytes(tyg_val allocator, tyg_val bytes, u32 align, u32 tok);
static void fixed_writer(tyg_addr w, u32 off, u32 cap) {
	tyg_local buf = tyg_local_new(proc, cap, 8);
	tag_store(w, pr_writer_type, 3);
	tyg_store(proc, addr_off(w, off), tyg_addr_of(proc, tyg_at_local(buf, 0)));
	tyg_store(proc, addr_off(w, off + 8), int_const(0));
	tyg_store(proc, addr_off(w, off + 16), int_const(cap));
}

/* ---- assert and #dump ---- */

/* assert(cond) and assert(cond, msg): the parts check.c's assert_record lists are kept as the condition
   runs, and a failure writes each one that ran, a Str in quotes, below the message */
static NOINLINE GenValue gen_assert(u32 n, u32 *A, u32 na, u32 tok) {
	u32 rec = node_aux[n] + 1 + na;
	StrId ctext = extra.v[rec];
	u32 nc = extra.v[rec + 1];
	u32 *part = xrealloc(NULL, (4 * nc + 1) * sizeof *part), *node = xrealloc(NULL, (nc + 1) * sizeof *node);
	memcpy(part, &extra.v[rec + 2], 4 * nc * sizeof *part);
	tyg_addr *slot = xrealloc(NULL, (nc + 1) * sizeof *slot);
	tyg_local *ran = xrealloc(NULL, (nc + 1) * sizeof *ran);
	for (u32 i = 0; i < nc; i++) {
		node[i] = part[4 * i];
		slot[i] = temp(node_type[node[i]]);
		ran[i] = tyg_local_new(proc, 1, 1);
		tyg_store(proc, tyg_at_local(ran[i], 0), tyg_iconst(proc, TYG_I8, 0));
	}
	ACapGen c = {nc, node, slot, ran}, *outer = acap_cur;
	acap_cur = nc ? &c : NULL;
	tyg_val cv = gen_value(A[0]).val;
	acap_cur = outer;
	tyg_block good = tyg_block_new(proc), bad = tyg_block_new(proc);
	tyg_branch(proc, cv, good, bad);
	tyg_block_set(proc, bad);
	StrId ct = ctext != NONE ? ctext : text_c("");
	if (nc == 0) {
		if (na == 2 && TK(node_type[A[1]]) == TY_TEXT) {
			tyg_addr w = temp(pr_writer_type);
			tag_store(w, pr_writer_type, 2);
			rtcall("rt_panic_begin", 'v', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
			put_text(A[1], w);
			rtcall("rt_panic_end", 'n', "pl", str_ptr(file_str(tok)), int_const(line_of(tok))); tyg_unreachable(proc);
		} else if (na == 2) {
			tyg_addr m = str_arg(A[1]);
			rtcall("rt_panic", 'n', "plpl", tyg_load(proc, TYG_PTR, m), tyg_load(proc, TYG_I64, addr_off(m, 8)), str_ptr(file_str(tok)), int_const(line_of(tok)));
			tyg_unreachable(proc);
		} else {
			char *buf = xrealloc(NULL, text_len(ct) + 32);
			sprintf(buf, "assertion failed: %s", text_of(ct));
			panic_at(tok, buf);
			free(buf);
		}
	} else {
		/* Stream the message even when all memories are full. */
		tyg_addr w = temp(pr_writer_type);
		u32 off = types.v[pr_writer_type].payload_off;
		tag_store(w, pr_writer_type, 2);
		rtcall("rt_panic_begin", 'v', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
		if (na == 2 && TK(node_type[A[1]]) == TY_TEXT) put_text(A[1], w);
		else if (na == 2) {
			tyg_addr m = str_arg(A[1]);
			rtcall("rt_w_bytes", 'v', "ppl", tyg_addr_of(proc, w), tyg_load(proc, TYG_PTR, m), tyg_load(proc, TYG_I64, addr_off(m, 8)));
		} else { put_lit(text_c("assertion failed: "), w); put_lit(ct, w); }
		for (u32 i = 0; i < nc; i++) {
			TypeId t = node_type[node[i]];
			u32 op = part[4 * i + 1];
			StrId text = part[4 * i + 3];
			tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc), next = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_NE, tyg_load(proc, TYG_I8, tyg_at_local(ran[i], 0)), tyg_iconst(proc, TYG_I8, 0)), yes, no);
			tyg_block_set(proc, yes);
			put_lit(text_c("\n  "), w); put_lit(text, w); put_lit(text_c(" = "), w);
			/* Capture only this diagnostic value, so its existing 200-byte limit stays local. */
			tyg_addr value_writer = temp(pr_writer_type); fixed_writer(value_writer, off, 4096);
			put_value(load(slot[i], t), t, op == (PR_BI | PR_STR) ? PR_BI | PR_QSTR : op, value_writer);
			rtcall("rt_w_cap", 'v', "pll", tyg_addr_of(proc, value_writer), int_const(0), int_const(200));
			rtcall("rt_w_bytes", 'v', "ppl", tyg_addr_of(proc, w), tyg_load(proc, TYG_PTR, addr_off(value_writer, off)),
				tyg_load(proc, TYG_I64, addr_off(value_writer, off + 8)));
			tyg_jump(proc, next);
			tyg_block_set(proc, no);
			if (part[4 * i + 2]) { put_lit(text_c("\n  "), w); put_lit(text, w); put_lit(text_c(": not evaluated"), w); }   /* an and/or skipped it */
			tyg_jump(proc, next);
			tyg_block_set(proc, next);
		}
		rtcall("rt_panic_end", 'n', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
		tyg_unreachable(proc);
	}
	tyg_block_set(proc, good);
	free(part); free(node); free(slot); free(ran);
	return gv_val(0);
}

/* #dump e: e and the parts check.c's assert_record lists, kept as e runs, written to stderr:
   file:line: e = value, then one indented line per part. rec is [core::fmt of e, deref, condition text, n, parts...];
   a pointer, deref or 2 in a part's conditional word, shows what it points at.
   wrapped: e is the argument of a #dump call, its value; else e is a place #dump flagged, generated as a
   value, or as a place when place is given. The result is e's value. */
static COLD GenValue dump_emit(u32 rec, u32 e, int wrapped, tyg_addr *place, u32 tok) {
	u32 op = extra.v[rec], deref = extra.v[rec + 1];
	StrId ctext = extra.v[rec + 2];
	u32 nc = extra.v[rec + 3];
	const u32 *part = &extra.v[rec + 4];
	u32 *node = xrealloc(NULL, (nc + 1) * sizeof *node);
	tyg_addr *slot = xrealloc(NULL, (nc + 1) * sizeof *slot);
	tyg_local *ran = xrealloc(NULL, (nc + 1) * sizeof *ran);
	for (u32 i = 0; i < nc; i++) {
		node[i] = part[4 * i];
		slot[i] = temp(node_type[node[i]]);
		ran[i] = tyg_local_new(proc, 1, 1);
		tyg_store(proc, tyg_at_local(ran[i], 0), tyg_iconst(proc, TYG_I8, 0));
	}
	ACapGen c = {nc, node, slot, ran}, *outer = acap_cur;
	acap_cur = nc ? &c : NULL;
	u32 busy = dump_busy; dump_busy = e;
	TypeId t = wrapped ? vtype(e) : node_type[e];
	GenValue v; memset(&v, 0, sizeof v);
	tyg_addr shown = {0};
	int has = TK(t) != TY_NOTHING && TK(t) != TY_NEVER;
	if (place) { *place = gen_place(e); shown = *place; }
	else {
		v = wrapped ? gen_value(e) : gen_expr(e);
		if (has && !terminated()) { shown = temp(t); store(shown, v, t); }
	}
	dump_busy = busy;
	acap_cur = outer;
	if (terminated()) { free(node); free(slot); free(ran); return v; }
	tyg_addr w = temp(pr_writer_type);
	tag_store(w, pr_writer_type, 2);   /* Writer.Stderr */
	char head[64];
	snprintf(head, sizeof head, ":%lld: ", (long long)line_of(tok));
	put_lit(file_str(tok), w); put_lit(text_c(head), w);
	put_lit(ctext != NONE ? ctext : text_c("#dump"), w);
	/* a Str shows in quotes, as assert shows it */
	#define QOP(o) ((o) == (PR_BI | PR_STR) ? PR_BI | PR_QSTR : (o))
	if (op != NONE && has) {
		put_lit(text_c(" = "), w);
		if (deref) put_value(load(tyg_at_val(load(shown, t).val, 0), types.v[t].a), types.v[t].a, QOP(op), w);
		else put_value(load(shown, t), t, QOP(op), w);
	}
	for (u32 i = 0; i < nc; i++) {
		TypeId pt = node_type[node[i]];
		StrId text = part[4 * i + 3];
		tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc), next = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, tyg_load(proc, TYG_I8, tyg_at_local(ran[i], 0)), tyg_iconst(proc, TYG_I8, 0)), yes, no);
		tyg_block_set(proc, yes);
		put_lit(text_c("\n  "), w); put_lit(text, w); put_lit(text_c(" = "), w);
		if (part[4 * i + 2] & 2) put_value(load(tyg_at_val(load(slot[i], pt).val, 0), types.v[pt].a), types.v[pt].a, QOP(part[4 * i + 1]), w);
		else put_value(load(slot[i], pt), pt, QOP(part[4 * i + 1]), w);
		tyg_jump(proc, next);
		tyg_block_set(proc, no);
		if (part[4 * i + 2] & 1) { put_lit(text_c("\n  "), w); put_lit(text, w); put_lit(text_c(": not evaluated"), w); }   /* an and/or skipped it */
		tyg_jump(proc, next);
		tyg_block_set(proc, next);
	}
	#undef QOP
	put_lit(text_c("\n"), w);
	rtcall("rt_out_end", 'v', "");
	free(node); free(slot); free(ran);
	return wrapped && has ? load(shown, t) : v;
}
/* #dump e, the call: a statement has no value */
static NOINLINE GenValue gen_dump(u32 n, u32 *A, u32 tok) {
	GenValue v = dump_emit(node_aux[n] + 2, A[0], 1, NULL, tok);
	return TK(node_type[n]) == TY_NOTHING ? gv_val(0) : v;
}
/* a place #dump flagged */
static COLD GenValue gen_dumped(u32 n, tyg_addr *place) {
	for (u32 i = dump_recs.n; i >= 2; i -= 2)
		if (dump_recs.v[i - 2] == n) return dump_emit(dump_recs.v[i - 1], n, 0, place, NT(n));
	u32 busy = dump_busy; dump_busy = n;   /* never checked: no record */
	GenValue v; memset(&v, 0, sizeof v);
	if (place) *place = gen_place(n); else v = gen_expr(n);
	dump_busy = busy;
	return v;
}

/* print, println, eprintln, fmt and panic */
static GenValue gen_print(u32 n, int bi, u32 *A, u32 na, u32 tok) {
	/* "a ${x}" is written by put_text into its consumer's writer, never run as a print of its own */
	if (NX(n) == CALL_ISTR) { fprintf(stderr, "internal: interpolated string run as a print\n"); abort(); }
	u32 rec = node_aux[n];
	tyg_addr w = temp(pr_writer_type);
	u32 off = types.v[pr_writer_type].payload_off;
	int explicit = bi == BI_FMT && na && TK(vtype(A[0])) == TY_PTR;
	u32 first = explicit ? 1 : 0;
	if (bi == BI_PANIC) tag_store(w, pr_writer_type, 2);
	else if (bi == BI_FMT) {
		/* Writer.Buffer(String.with_cap(64)) */
		tag_store(w, pr_writer_type, 0);
		tyg_val allocator = explicit ? gen_ptr_arg(A[0]) : tyg_null(proc);
		tyg_store(proc, addr_off(w, off), alloc_bytes(allocator, int_const(64), 1, tok));
		tyg_store(proc, addr_off(w, off + 24), allocator);
		tyg_store(proc, addr_off(w, off + 8), int_const(0));
		tyg_store(proc, addr_off(w, off + 16), int_const(64));
	} else tag_store(w, pr_writer_type, bi == BI_EPRINTLN ? 2 : 1);   /* Writer.Stdout, Writer.Stderr */
	/* every argument is evaluated before anything is written, so a panicking one leaves no half line;
	   a literal needs no temporary */
	tyg_addr held[33]; TypeId ht[33];
	for (u32 i = first; i < na; i++) {
		if (NK(A[i]) == N_STR || TK(node_type[A[i]]) == TY_TEXT) continue;
		ht[i] = vtype(A[i]);
		held[i] = temp(ht[i]);
		store(held[i], gen_value(A[i]), ht[i]);
	}
	if (bi == BI_PANIC) rtcall("rt_panic_begin", 'v', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
	for (u32 i = first; i < na; i++) {
		if (TK(node_type[A[i]]) == TY_TEXT) put_text(A[i], w);
		else if (NK(A[i]) == N_STR) put_lit(NA(A[i]), w);
		else put_value(load(held[i], ht[i]), ht[i], extra.v[rec + 1 + na + i], w);
	}
	if (bi == BI_PRINTLN || bi == BI_EPRINTLN) put_lit(text_c("\n"), w);
	if (bi == BI_FMT) return gv_mem(addr_off(w, off));
	if (bi == BI_PANIC) {
		rtcall("rt_panic_end", 'n', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
		tyg_unreachable(proc);
		return gv_val(0);
	}
	rtcall("rt_out_end", 'v', "");
	return gv_val(0);
}

/* ---- math and sort ---- */

static const char *math_fn(int bi, int f32) {
	static const char *d[] = {"sqrt", "sin", "cos", "tan", "atan2", "floor", "ceil", "round", "pow", "exp", "log", "asin", "acos", "atan", "fmod",
		"log2", "hypot"};
	static const char *f[] = {"sqrtf", "sinf", "cosf", "tanf", "atan2f", "floorf", "ceilf", "roundf", "powf", "expf", "logf", "asinf", "acosf", "atanf",
		"fmodf", "log2f", "hypotf"};
	int i;
	switch (bi) {
	case BI_SQRT: i = 0; break; case BI_SIN: i = 1; break; case BI_COS: i = 2; break; case BI_TAN: i = 3; break;
	case BI_ATAN2: i = 4; break; case BI_FLOOR: i = 5; break; case BI_CEIL: i = 6; break; case BI_ROUND: i = 7; break;
	case BI_POW: i = 8; break; case BI_EXP: i = 9; break; case BI_LOG: i = 10; break; case BI_ASIN: i = 11; break;
	case BI_ACOS: i = 12; break; case BI_ATAN: i = 13; break; case BI_LOG2: i = 15; break; case BI_HYPOT: i = 16; break;
	default: i = 14; break;
	}
	return f32 ? f[i] : d[i];
}

/* op::cmp(a, b) == Ordering.Less: the call, then the tag of its result. Less is the first variant, tag 0 */
static tyg_val compare_less(u32 cmp, const tyg_arg *args) {
	tyg_addr order = temp(ordering_type);
	tyg_call(proc, sig_of(decls.v[cmp].aux), tyg_direct(decl_sym(cmp)), args, 2, NULL, &order);
	return tyg_cmp(proc, TYG_EQ, tag_load(order, ordering_type), tyg_iconst(proc, TYG_I32, 0));
}

/* a < b for sort: the block, or the natural order of numbers and Str */
static tyg_val sort_less(u32 blk, u32 cmp, TypeId et, tyg_val pa, tyg_val pb) {
	if (blk == NONE) {
		if (cmp != NONE) {
			/* the element type's op::cmp, each element copied in as a < b would */
			tyg_arg args[2]; int na = 0;
			push_arg(args, &na, hold(gv_mem(tyg_at_val(pa, 0)), et), et);
			push_arg(args, &na, hold(gv_mem(tyg_at_val(pb, 0)), et), et);
			return compare_less(cmp, args);
		}
		if (TK(et) == TY_STR) {
			tyg_val c = rtcall("rt_str_cmp", 'l', "pp", pa, pb);
			return tyg_cmp(proc, TYG_SLT, c, int_const(0));
		}
		tyg_val a = tyg_load(proc, scalar_of(et), tyg_at_val(pa, 0)), b = tyg_load(proc, scalar_of(et), tyg_at_val(pb, 0));
		return tyg_cmp(proc, cmp_cond(T_LT, et), a, b);
	}
	BlockBind b; b.frame = cur_frame; b.bt = node_type[blk]; b.np = 2; b.drec = node_aux[blk]; b.exit = -1;
	u32 rec = NA(blk); b.body = extra.v[rec + 1 + extra.v[rec]];
	Store vals[2];
	tyg_val ps[2] = {pa, pb};
	for (int i = 0; i < 2; i++) {
		tyg_local l = tyg_local_new(proc, tsize(et) ? tsize(et) : 1, talign(et));
		if (tsize(et)) tyg_copy(proc, tyg_at_local(l, 0), tyg_at_val(ps[i], 0), tsize(et));
		vals[i].kind = ST_LOCAL; vals[i].base = l;
	}
	return run_block(b, vals, 2).val;
}

/* heapsort in place: the build and extract phases share one sift loop */
static GenValue gen_sort(u32 call, u32 *A, u32 na, u32 tok) {
	(void)tok;
	TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
	TypeId et = types.v[ct].a;
	u32 es = tsize(et);
	u32 blk = na == 2 ? A[1] : NONE;
	u32 cmp = NONE;   /* the element type's op::cmp, found by the checker */
	if (blk == NONE) for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) if (sort_cmps.v[i] == call) { cmp = sort_cmps.v[i + 1]; break; }
	tyg_local hl = tyg_local_new(proc, 8, 8);
	/* sort leaves the header alone: an Array's or a Slice's own serves, only a [N]T gets one made */
	TypeId conv = conv_of(A[0]);
	int as_slice = conv != NONE && TK(conv) == TY_PTR && TK(types.v[conv].a) == TY_SLICE;
	tyg_store(proc, tyg_at_local(hl, 0), as_slice ? gen_slice_hdr(A[0], 0) : container_ptr(A[0]));
	tyg_local startl = tyg_local_new(proc, 8, 8), endl = tyg_local_new(proc, 8, 8), rootl = tyg_local_new(proc, 8, 8), childl = tyg_local_new(proc, 8, 8);
	tyg_addr tmp = temp(et);
#define LD(l) tyg_load(proc, TYG_I64, tyg_at_local(l, 0))
#define LDP(l) tyg_load(proc, TYG_PTR, tyg_at_local(l, 0))
#define ST(l, v) tyg_store(proc, tyg_at_local(l, 0), (v))
#define ELEM(i) tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(LDP(hl), 0)), tyg_bin(proc, TYG_MUL, (i), int_const(es)))
	tyg_val n = tyg_load(proc, TYG_I64, tyg_at_val(LDP(hl), 8));
	ST(endl, n);
	ST(startl, tyg_bin(proc, TYG_SDIV, n, int_const(2)));
	tyg_block head = tyg_block_new(proc), build = tyg_block_new(proc), extract = tyg_block_new(proc), sift = tyg_block_new(proc), done = tyg_block_new(proc);
	tyg_jump(proc, head);
	tyg_block_set(proc, head);
	tyg_branch(proc, tyg_cmp(proc, TYG_SGT, LD(startl), int_const(0)), build, extract);
	tyg_block_set(proc, build);
	ST(startl, tyg_bin(proc, TYG_SUB, LD(startl), int_const(1)));
	ST(rootl, LD(startl));
	tyg_jump(proc, sift);
	tyg_block_set(proc, extract);
	ST(endl, tyg_bin(proc, TYG_SUB, LD(endl), int_const(1)));
	tyg_block swap0 = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_SLE, LD(endl), int_const(0)), done, swap0);
	tyg_block_set(proc, swap0);
	if (es) {
		tyg_copy(proc, tmp, tyg_at_val(ELEM(int_const(0)), 0), es);
		tyg_move(proc, tyg_at_val(ELEM(int_const(0)), 0), tyg_at_val(ELEM(LD(endl)), 0), es);
		tyg_copy(proc, tyg_at_val(ELEM(LD(endl)), 0), tmp, es);
	}
	ST(rootl, int_const(0));
	tyg_jump(proc, sift);
	/* sift root down within [0, end) */
	tyg_block_set(proc, sift);
	tyg_block s1 = tyg_block_new(proc), s2 = tyg_block_new(proc), s3 = tyg_block_new(proc), s4 = tyg_block_new(proc), s5 = tyg_block_new(proc);
	ST(childl, tyg_bin(proc, TYG_ADD, tyg_bin(proc, TYG_MUL, LD(rootl), int_const(2)), int_const(1)));
	tyg_branch(proc, tyg_cmp(proc, TYG_SGE, LD(childl), LD(endl)), head, s1);
	tyg_block_set(proc, s1);
	tyg_branch(proc, tyg_cmp(proc, TYG_SLT, tyg_bin(proc, TYG_ADD, LD(childl), int_const(1)), LD(endl)), s2, s3);
	tyg_block_set(proc, s2);
	tyg_val lt = sort_less(blk, cmp, et, ELEM(LD(childl)), ELEM(tyg_bin(proc, TYG_ADD, LD(childl), int_const(1))));
	tyg_block s2b = tyg_block_new(proc);
	tyg_branch(proc, lt, s2b, s3);
	tyg_block_set(proc, s2b);
	ST(childl, tyg_bin(proc, TYG_ADD, LD(childl), int_const(1)));
	tyg_jump(proc, s3);
	tyg_block_set(proc, s3);
	tyg_val lt2 = sort_less(blk, cmp, et, ELEM(LD(rootl)), ELEM(LD(childl)));
	tyg_branch(proc, lt2, s4, s5);
	tyg_block_set(proc, s4);
	if (es) {
		tyg_copy(proc, tmp, tyg_at_val(ELEM(LD(rootl)), 0), es);
		tyg_move(proc, tyg_at_val(ELEM(LD(rootl)), 0), tyg_at_val(ELEM(LD(childl)), 0), es);
		tyg_copy(proc, tyg_at_val(ELEM(LD(childl)), 0), tmp, es);
	}
	ST(rootl, LD(childl));
	tyg_jump(proc, sift);
	tyg_block_set(proc, s5);
	tyg_jump(proc, head);
	tyg_block_set(proc, done);
#undef LD
#undef LDP
#undef ST
#undef ELEM
	return gv_val(0);
}

/* ---- gen_builtin: one case per builtin ---- */

/* Panics with "Array full" when need elements don't fit the capacity of the Array or String whose header address is
   in hl. Nothing grows here: push grows itself, the others grow by an explicit ensure_cap(…, allocator, cap). */
static void make_room(tyg_local hl, tyg_val need, TypeId et, u32 tok) {
	tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
	check_or_panic(tyg_cmp(proc, TYG_ULE, need, hdr_field(h, 16)), tok, "Array full");
}

/* Room for the element count in needl, in the Array or String whose header address is in hl. With an allocator (al >= 0)
   a full one grows through it to twice its capacity, the need, or least, whichever is more; a try_ form (al < 0) jumps to
   the block it gets back in *skip instead, where nothing happened. */
static void room_for(tyg_local hl, tyg_local needl, TypeId et, int least, tyg_local al, tyg_block *skip, u32 tok) {
	tyg_val h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
	tyg_block room = tyg_block_new(proc), full = tyg_block_new(proc);
	tyg_branch(proc, tyg_cmp(proc, TYG_SLE, tyg_load(proc, TYG_I64, tyg_at_local(needl, 0)), hdr_field(h, 16)), room, full);
	if (al < 0) { *skip = full; tyg_block_set(proc, room); return; }
	tyg_block_set(proc, full);
	h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
	tyg_val need = tyg_load(proc, TYG_I64, tyg_at_local(needl, 0)), twice = tyg_bin(proc, TYG_MUL, hdr_field(h, 16), int_const(2));
	tyg_val cap = tyg_select(proc, tyg_cmp(proc, TYG_SLT, twice, need), need, twice);
	cap = tyg_select(proc, tyg_cmp(proc, TYG_SLT, cap, int_const(least)), int_const(least), cap);
	rtcall("rt_grow_in", 'v', "pplllpl", tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), h, cap, int_const(tsize(et)), int_const(talign(et)),
		str_ptr(file_str(tok)), int_const(line_of(tok)));
	tyg_jump(proc, room); tyg_block_set(proc, room);
}
static tyg_local local_of(tyg_val v) { tyg_local l = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(l, 0), v); return l; }
/* a try_ form's result: false until the operation is done, then true at the block the room check skips to */
static tyg_local try_begin(void) { tyg_local r = tyg_local_new(proc, 1, 1); tyg_store(proc, tyg_at_local(r, 0), tyg_iconst(proc, TYG_I8, 0)); return r; }
static GenValue try_end(tyg_local r, tyg_block skip) {
	tyg_store(proc, tyg_at_local(r, 0), tyg_iconst(proc, TYG_I8, 1));
	tyg_jump(proc, skip); tyg_block_set(proc, skip);
	return gv_val(tyg_load(proc, TYG_I8, tyg_at_local(r, 0)));
}

/* Explicit allocation is carried all the way to the runtime; no ambient context. */
static tyg_val alloc_bytes(tyg_val allocator, tyg_val bytes, u32 align, u32 tok) {
	return rtcall("rt_alloc_in", 'p', "pllpl", allocator, bytes, int_const(align), str_ptr(file_str(tok)), int_const(line_of(tok)));
}
static void deep_copy_into(tyg_val allocator, int explicit, u32 tok, tyg_val value, tyg_val table, tyg_val root) {
	rtcall("rt_deep_copy_in", 'v', "ppplpl", allocator, value, table, root, str_ptr(file_str(tok)), int_const(line_of(tok)));
}
/* a < b for min, max and clamp of values that are not numbers: by the op::cmp, or as Str when there is none */
static tyg_val ordered_less(u32 cmp, TypeId t, GenValue a, GenValue b) {
	if (cmp != NONE) {
		tyg_arg args[2]; int na = 0;
		push_arg(args, &na, a, t); push_arg(args, &na, b, t);
		return compare_less(cmp, args);
	}
	return tyg_cmp(proc, TYG_SLT, rtcall("rt_str_cmp", 'l', "pp", tyg_addr_of(proc, a.addr), tyg_addr_of(proc, b.addr)), int_const(0));
}
/* a when yes, else b */
static GenValue ordered_pick(tyg_val yes, GenValue a, GenValue b, TypeId t) {
	if (is_scalar(t)) return gv_val(tyg_select(proc, yes, a.val, b.val));
	return gv_mem(tyg_at_val(tyg_select(proc, yes, tyg_addr_of(proc, a.addr), tyg_addr_of(proc, b.addr)), 0));
}
/* min, max and clamp of values that are not numbers. Of two that compare equal, min and max give the first */
static GenValue gen_ordered(u32 n, int bi, u32 *A, TypeId t) {
	u32 cmp = NONE;   /* the type's op::cmp, found by the checker */
	for (u32 i = 0; i + 1 < sort_cmps.n; i += 2) if (sort_cmps.v[i] == n) { cmp = sort_cmps.v[i + 1]; break; }
	GenValue a = hold(gen_value(A[0]), t);
	if (bi != BI_CLAMP) {
		GenValue b = gen_value(A[1]);
		return ordered_pick(bi == BI_MIN ? ordered_less(cmp, t, b, a) : ordered_less(cmp, t, a, b), b, a, t);
	}
	GenValue lo = hold(gen_value(A[1]), t), hi = gen_value(A[2]);
	GenValue raised = ordered_pick(ordered_less(cmp, t, a, lo), lo, a, t);
	return ordered_pick(ordered_less(cmp, t, hi, raised), hi, raised, t);
}

/* a channel argument is a pointer to the handle: the handle itself, and its message type */
static tyg_val chan_handle(u32 a) { return tyg_load(proc, TYG_PTR, tyg_at_val(gen_ptr_arg(a), 0)); }
static TypeId chan_msg_type(u32 a) {
	TypeId t = vtype(a);
	if (TK(t) == TY_PTR) t = types.v[t].a;
	return types.v[t].a;
}

static GenValue gen_builtin(u32 n, int bi) {
	u32 rec = node_aux[n];
	bnargs = extra.v[rec];
	for (u32 i = 0; i < bnargs && i < 33; i++) bargs[i] = extra.v[rec + 1 + i];
	u32 A[33]; u32 na = bnargs; memcpy(A, bargs, sizeof A);
	TypeId rt = node_type[n];
	u32 tok = NT(n);
	switch (bi) {
	case BI_ENSURE_CAP: {
		tyg_val h = container_ptr(A[0]), allocator = gen_ptr_arg(A[1]), cap = gen_value(A[2]).val;
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (TK(ct) == TY_MAP) rtcall("rt_map_grow_in", 'v', "pplpl", allocator, map_word(h, 0), cap, str_ptr(file_str(tok)), int_const(line_of(tok)));
		else {
			TypeId et = TK(ct) == TY_ARRAY ? types.v[ct].a : TYPE_U8;
			rtcall("rt_grow_in", 'v', "pplllpl", allocator, h, cap, int_const(tsize(et)), int_const(talign(et)), str_ptr(file_str(tok)), int_const(line_of(tok)));
		}
		return gv_val(0);
	}
	case BI_FREE: {
		/* by value: an Array's header, or a Map, whose one word is the runtime table's address */
		tyg_val h = hdr_addr(A[0]), allocator = gen_ptr_arg(A[1]);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (TK(ct) == TY_ARRAY) {
			tyg_val bytes = tyg_bin(proc, TYG_MUL, hdr_field(h, 16), int_const(tsize(types.v[ct].a)));
			rtcall("rt_free_in", 'v', "pplpl", allocator, hdr_ptr(h, 0), bytes, str_ptr(file_str(tok)), int_const(line_of(tok)));
		} else rtcall("rt_map_free_in", 'v', "pppl", allocator, map_word(h, 0), str_ptr(file_str(tok)), int_const(line_of(tok)));
		return gv_val(0);
	}
	case BI_TRY_PUSH: case BI_PUSH: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		TypeId et = TK(ct) == TY_ARRAY ? types.v[ct].a : TYPE_U8;
		tyg_local al = -1;
		if (bi == BI_PUSH) { al = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(al, 0), gen_ptr_arg(A[1])); }
		u32 val_arg = A[bi == BI_PUSH ? 2 : 1];
		GenValue v = gen_value(val_arg);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_block done = -1; tyg_local result = -1;
		if (bi == BI_PUSH) {
			/* An indirect aggregate (such as a[0]) can live inside the buffer rt_grow_in frees:
			   copy it to a temporary only on the grow path so the common push pays nothing. */
			tyg_local vp = -1;
			if (v.mem && !v.dead && v.addr.kind == TYG_ADDR_VAL && !arg_is_immutable_or_fresh(val_arg))
				vp = local_of(tyg_addr_of(proc, v.addr));
			/* full: twice the capacity, 8 at least (16 for a String's bytes), through the allocator */
			tyg_block full = tyg_block_new(proc), room = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_ULT, hdr_field(h, 8), hdr_field(h, 16)), room, full);
			tyg_block_set(proc, full);
			if (vp >= 0) {
				GenValue held = hold(v, et);
				tyg_store(proc, tyg_at_local(vp, 0), tyg_addr_of(proc, held.addr));
			}
			tyg_val twice = tyg_bin(proc, TYG_MUL, hdr_field(h, 16), int_const(2)), least = int_const(TK(ct) == TY_ARRAY ? 8 : 16);
			tyg_val cap = tyg_select(proc, tyg_cmp(proc, TYG_SLT, twice, least), least, twice);
			rtcall("rt_grow_in", 'v', "pplllpl", tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), h, cap, int_const(tsize(et)), int_const(talign(et)),
				str_ptr(file_str(tok)), int_const(line_of(tok)));
			tyg_jump(proc, room); tyg_block_set(proc, room);
			h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
			if (vp >= 0) v = gv_mem(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(vp, 0)), 0));
		}
		if (bi == BI_TRY_PUSH) {
			result = tyg_local_new(proc, 1, 1);
			tyg_store(proc, tyg_at_local(result, 0), tyg_iconst(proc, TYG_I8, 0));
			tyg_block room = tyg_block_new(proc); done = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_ULT, hdr_field(h, 8), hdr_field(h, 16)), room, done);
			tyg_block_set(proc, room);
		}
		if (bi == BI_TRY_PUSH) make_room(hl, tyg_bin(proc, TYG_ADD, hdr_field(h, 8), int_const(1)), et, tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val len = hdr_field(h, 8);
		u32 es = tsize(et);
		tyg_val ep = tyg_ptr_add(proc, hdr_ptr(h, 0), es == 1 ? len : tyg_bin(proc, TYG_MUL, len, int_const(es)));
		record_pointer_stores(v, et, DEST_ADDR, ep, tok);
		store(tyg_at_val(ep, 0), v, et);
		tyg_store(proc, tyg_at_val(h, 8), tyg_bin(proc, TYG_ADD, len, int_const(1)));
		if (bi == BI_TRY_PUSH) {
			tyg_store(proc, tyg_at_local(result, 0), tyg_iconst(proc, TYG_I8, 1));
			tyg_jump(proc, done); tyg_block_set(proc, done);
			return gv_val(tyg_load(proc, TYG_I8, tyg_at_local(result, 0)));
		}
		return gv_val(0);
	}
	case BI_POP: case BI_LAST: {
		tyg_val h = container_ptr(A[0]);
		TypeId et = types.v[rt].a;
		/* a [N]T has no header: h is its first element, and its length is in its type */
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		int fixed = TK(ct) == TY_FIXED;
		tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
		tyg_val len = fixed ? int_const(types.v[ct].b) : hdr_field(h, 8);
		tyg_block some = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SGT, len, int_const(0)), some, done);
		tyg_block_set(proc, some);
		tyg_val nl = tyg_bin(proc, TYG_SUB, len, int_const(1));
		u32 es = tsize(et);
		tyg_val ep = tyg_ptr_add(proc, fixed ? h : hdr_ptr(h, 0), tyg_bin(proc, TYG_MUL, nl, int_const(es)));
		tag_store(r, rt, 1);
		if (es) tyg_copy(proc, addr_off(r, types.v[rt].payload_off), tyg_at_val(ep, 0), es);
		if (bi == BI_POP) tyg_store(proc, tyg_at_val(h, 8), nl);
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_mem(r);
	}
	case BI_LEN: case BI_CAP: {
		{
			TypeId ft = vtype(A[0]); if (TK(ft) == TY_PTR) ft = types.v[ft].a;
			if (TK(ft) == TY_FIXED) return gv_val(int_const(types.v[ft].b));   /* a constant */
		}
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (TK(ct) == TY_MAP) return gv_val(tyg_load(proc, TYG_I64, tyg_at_val(map_word(h, 0), bi == BI_LEN ? 24 : 32)));
		return gv_val(hdr_field(h, bi == BI_LEN ? 8 : 16));
	}
	case BI_CLEAR: {
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (TK(ct) == TY_MAP) rtcall("rt_map_clear", 'v', "p", tyg_load(proc, TYG_PTR, tyg_at_val(h, 0)));
		else tyg_store(proc, tyg_at_val(h, 8), int_const(0));
		return gv_val(0);
	}
	case BI_GET: {
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		if (TK(ct) == TY_MAP) {
			TypeId vt = types.v[ct].b;
			tyg_addr k = to_mem(gen_value(A[1]), types.v[ct].a);
			tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)), 0));
			tyg_val slot = rtcall("rt_map_find", 'l', "pp", m, tyg_addr_of(proc, k));
			tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
			tyg_block yes = tyg_block_new(proc), done = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_SGE, slot, int_const(0)), yes, done);
			tyg_block_set(proc, yes);
			m = tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)), 0));
			tyg_val vp = tyg_ptr_add(proc, map_word(m, 8), tyg_bin(proc, TYG_MUL, slot, int_const(tsize(vt))));
			tag_store(r, rt, 1);
			if (tsize(vt)) tyg_copy(proc, addr_off(r, types.v[rt].payload_off), tyg_at_val(vp, 0), tsize(vt));
			tyg_jump(proc, done);
			tyg_block_set(proc, done);
			return gv_mem(r);
		}
		tyg_val idx = gen_value(A[1]).val;
		/* a [N]T has no header: h is its first element, and its length is in its type */
		int fixed = TK(ct) == TY_FIXED;
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		bounds(idx, fixed ? int_const(types.v[ct].b) : hdr_field(h, 8), tok);
		TypeId et = types.v[ct].a;
		u32 es = tsize(et);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val ep = tyg_ptr_add(proc, fixed ? h : hdr_ptr(h, 0), es == 1 ? idx : tyg_bin(proc, TYG_MUL, idx, int_const(es)));
		return load(tyg_at_val(ep, 0), et);
	}
	case BI_SWAP_REMOVE: case BI_REMOVE_AT: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		TypeId et = rt; u32 es = tsize(et);
		tyg_local il = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(il, 0), gen_value(A[1]).val);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val idx = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
		tyg_val len = hdr_field(h, 8);
		bounds(idx, len, tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		idx = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
		len = hdr_field(h, 8);
		tyg_val base = hdr_ptr(h, 0);
		tyg_val ep = tyg_ptr_add(proc, base, tyg_bin(proc, TYG_MUL, idx, int_const(es)));
		tyg_addr r = temp(et);
		if (es) tyg_copy(proc, r, tyg_at_val(ep, 0), es);
		tyg_val nl = tyg_bin(proc, TYG_SUB, len, int_const(1));
		if (bi == BI_SWAP_REMOVE) {
			tyg_val lp = tyg_ptr_add(proc, base, tyg_bin(proc, TYG_MUL, nl, int_const(es)));
			if (es) tyg_move(proc, tyg_at_val(ep, 0), tyg_at_val(lp, 0), es);
		} else {
			tyg_val next = tyg_ptr_add(proc, ep, int_const(es));
			tyg_val cnt = tyg_bin(proc, TYG_MUL, tyg_bin(proc, TYG_SUB, nl, idx), int_const(es));
			tyg_move_dyn(proc, ep, next, cnt);
		}
		tyg_store(proc, tyg_at_val(h, 8), nl);
		return load(r, et);
	}
	case BI_TRY_INSERT_AT:
	case BI_INSERT_AT: {
		int g = bi == BI_INSERT_AT;
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		tyg_local al = g ? local_of(gen_ptr_arg(A[1])) : -1;
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		TypeId et = types.v[ct].a; u32 es = tsize(et);
		tyg_local il = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(il, 0), gen_value(A[g + 1]).val);
		u32 val_arg = A[g + 2];
		GenValue v = gen_value(val_arg);
		/* v may live inside the buffer that room_for grows or tyg_move_dyn shifts before store. */
		if (v.mem && !arg_is_immutable_or_fresh(val_arg)) v = hold(v, et);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val idx = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
		tyg_val len = hdr_field(h, 8);
		bounds(idx, tyg_bin(proc, TYG_ADD, len, int_const(1)), tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_local res = g ? -1 : try_begin(); tyg_block skip = -1;
		room_for(hl, local_of(tyg_bin(proc, TYG_ADD, hdr_field(h, 8), int_const(1))), et, 8, al, &skip, tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		idx = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
		len = hdr_field(h, 8);
		tyg_val ep = tyg_ptr_add(proc, hdr_ptr(h, 0), tyg_bin(proc, TYG_MUL, idx, int_const(es)));
		record_pointer_stores(v, et, DEST_ADDR, ep, tok);
		tyg_move_dyn(proc, tyg_ptr_add(proc, ep, int_const(es)), ep, tyg_bin(proc, TYG_MUL, tyg_bin(proc, TYG_SUB, len, idx), int_const(es)));
		store(tyg_at_val(ep, 0), v, et);
		tyg_store(proc, tyg_at_val(h, 8), tyg_bin(proc, TYG_ADD, len, int_const(1)));
		return g ? gv_val(0) : try_end(res, skip);
	}
	case BI_TRY_RESIZE:
	case BI_RESIZE: {
		int g = bi == BI_RESIZE;
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		tyg_local al = g ? local_of(gen_ptr_arg(A[1])) : -1;
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		int str = TK(ct) != TY_ARRAY;
		TypeId et = str ? TYPE_U8 : types.v[ct].a;
		u32 es = tsize(et);
		tyg_local nl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(nl, 0), gen_value(A[g + 1]).val);
		tyg_val nv = tyg_load(proc, TYG_I64, tyg_at_local(nl, 0));
		check_or_panic(tyg_cmp(proc, TYG_SGE, nv, int_const(0)), tok, "negative length");
		tyg_local res = g ? -1 : try_begin(); tyg_block skip = -1;
		room_for(hl, nl, et, str ? 16 : 8, al, &skip, tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		nv = tyg_load(proc, TYG_I64, tyg_at_local(nl, 0));
		tyg_val len = hdr_field(h, 8);
		tyg_block grow = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SGT, nv, len), grow, done);
		tyg_block_set(proc, grow);
		tyg_val start = tyg_ptr_add(proc, hdr_ptr(h, 0), tyg_bin(proc, TYG_MUL, len, int_const(es)));
		tyg_set_dyn(proc, start, tyg_iconst(proc, TYG_I8, 0), tyg_bin(proc, TYG_MUL, tyg_bin(proc, TYG_SUB, nv, len), int_const(es)));
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_store(proc, tyg_at_val(h, 8), tyg_load(proc, TYG_I64, tyg_at_local(nl, 0)));
		return g ? gv_val(0) : try_end(res, skip);
	}
	case BI_SLICE: {
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		int fixed = TK(ct) == TY_FIXED;   /* [N]T: h is the address of the elements, the length is N */
		tyg_local fl = tyg_local_new(proc, 8, 8), tl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(fl, 0), gen_value(A[1]).val);
		tyg_store(proc, tyg_at_local(tl, 0), gen_value(A[2]).val);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val from = tyg_load(proc, TYG_I64, tyg_at_local(fl, 0)), to = tyg_load(proc, TYG_I64, tyg_at_local(tl, 0));
		tyg_val ok1 = tyg_cmp(proc, TYG_ULE, from, to);
		tyg_val ok2 = tyg_cmp(proc, TYG_ULE, to, fixed ? int_const(types.v[ct].b) : hdr_field(h, 8));
		check_or_panic(tyg_bin(proc, TYG_AND, ok1, ok2), tok, "slice out of range");
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		from = tyg_load(proc, TYG_I64, tyg_at_local(fl, 0)); to = tyg_load(proc, TYG_I64, tyg_at_local(tl, 0));
		u32 es = TK(ct) == TY_ARRAY || TK(ct) == TY_SLICE || fixed ? tsize(types.v[ct].a) : 1;
		tyg_addr r = temp(rt);
		tyg_store(proc, r, tyg_ptr_add(proc, fixed ? h : hdr_ptr(h, 0), tyg_bin(proc, TYG_MUL, from, int_const(es))));
		tyg_val nlen = tyg_bin(proc, TYG_SUB, to, from);
		tyg_store(proc, addr_off(r, 8), nlen);
		return gv_mem(r);
	}
	case BI_PUT: case BI_FETCH_PUT: case BI_TRY_PUT: case BI_HAS: case BI_REMOVE: case BI_GET_PTR: {
		tyg_val h = container_ptr(A[0]);
		tyg_local ml = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(ml, 0), tyg_load(proc, TYG_PTR, tyg_at_val(h, 0)));
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		TypeId kt = types.v[ct].a, vt = types.v[ct].b;
		/* put and fetch_put(m, allocator, k, v) grow a full Map */
		int grows = bi == BI_PUT || bi == BI_FETCH_PUT, stores = grows || bi == BI_TRY_PUT;
		tyg_local al = -1;
		if (grows) { al = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(al, 0), gen_ptr_arg(A[1])); }
		u32 k_arg = A[grows ? 2 : 1];
		GenValue kg = gen_value(k_arg);
		if (stores && kg.mem && !arg_is_immutable_or_fresh(k_arg)) kg = hold(kg, kt);
		tyg_addr k = to_mem(kg, kt);
		if (bi == BI_HAS) {
			tyg_val slot = rtcall("rt_map_find", 'l', "pp", tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)), tyg_addr_of(proc, k));
			return gv_val(tyg_cmp(proc, TYG_SGE, slot, int_const(0)));
		}
		if (stores) {
			u32 v_arg = A[grows ? 3 : 2];
			GenValue v = gen_value(v_arg);
			if (v.mem && v.addr.kind == TYG_ADDR_VAL && !arg_is_immutable_or_fresh(v_arg)) v = hold(v, vt);
			tyg_addr vm = to_mem(v, vt);
			tyg_local fresh = tyg_local_new(proc, 8, 8);
			tyg_val mp = tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)), kp0 = tyg_addr_of(proc, k), fp = tyg_addr_of(proc, tyg_at_local(fresh, 0));
			tyg_val slot = grows ? rtcall("rt_map_insert_in", 'l', "pppppl", tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), mp, kp0, fp,
					str_ptr(file_str(tok)), int_const(line_of(tok))) :
				rtcall("rt_map_try_insert", 'l', "ppp", mp, kp0, fp);
			tyg_local sl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(sl, 0), slot);
			tyg_addr r = {0};
			if (bi != BI_PUT) { r = temp(rt); tyg_zero(proc, r, tsize(rt)); }
			tyg_block full = -1;
			if (bi == BI_TRY_PUT) {
				/* full: false, and nothing changed */
				tyg_block room = tyg_block_new(proc); full = tyg_block_new(proc);
				tyg_branch(proc, tyg_cmp(proc, TYG_SGE, tyg_load(proc, TYG_I64, tyg_at_local(sl, 0)), int_const(0)), room, full);
				tyg_block_set(proc, room);
			}
			tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0));
			tyg_val vp = tyg_ptr_add(proc, map_word(m, 8), tyg_bin(proc, TYG_MUL, tyg_load(proc, TYG_I64, tyg_at_local(sl, 0)), int_const(tsize(vt))));
			tyg_local vpl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(vpl, 0), vp);
			tyg_val kp = tyg_ptr_add(proc, map_word(m, 0), tyg_bin(proc, TYG_MUL, tyg_load(proc, TYG_I64, tyg_at_local(sl, 0)), int_const(tsize(kt))));
			record_pointer_stores(gv_mem(k), kt, DEST_ADDR, kp, tok);
			record_pointer_stores(gv_mem(vm), vt, DEST_ADDR, tyg_load(proc, TYG_PTR, tyg_at_local(vpl, 0)), tok);
			if (bi == BI_TRY_PUT) {
				if (tsize(vt)) tyg_copy(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(vpl, 0)), 0), vm, tsize(vt));
				tyg_store(proc, r, tyg_iconst(proc, TYG_I8, 1));
				tyg_jump(proc, full); tyg_block_set(proc, full);
				return gv_val(tyg_load(proc, TYG_I8, r));
			}
			if (bi == BI_PUT) {
				if (tsize(vt)) tyg_copy(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(vpl, 0)), 0), vm, tsize(vt));
				return gv_val(0);
			}
			tyg_block old = tyg_block_new(proc), wr = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tyg_load(proc, TYG_I64, tyg_at_local(fresh, 0)), int_const(0)), old, wr);
			tyg_block_set(proc, old);
			tag_store(r, rt, 1);
			if (tsize(vt)) tyg_copy(proc, addr_off(r, types.v[rt].payload_off), tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(vpl, 0)), 0), tsize(vt));
			tyg_jump(proc, wr);
			tyg_block_set(proc, wr);
			if (tsize(vt)) tyg_copy(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(vpl, 0)), 0), vm, tsize(vt));
			return gv_mem(r);
		}
		tyg_val slot = rtcall(bi == BI_REMOVE ? "rt_map_remove" : "rt_map_find", 'l', "pp", tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)), tyg_addr_of(proc, k));
		tyg_local sl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(sl, 0), slot);
		tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
		tyg_block yes = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SGE, slot, int_const(0)), yes, done);
		tyg_block_set(proc, yes);
		tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0));
		tyg_val vp = tyg_ptr_add(proc, map_word(m, 8), tyg_bin(proc, TYG_MUL, tyg_load(proc, TYG_I64, tyg_at_local(sl, 0)), int_const(tsize(vt))));
		tag_store(r, rt, 1);
		if (bi == BI_GET_PTR) tyg_store(proc, addr_off(r, types.v[rt].payload_off), vp);
		else if (tsize(vt)) tyg_copy(proc, addr_off(r, types.v[rt].payload_off), tyg_at_val(vp, 0), tsize(vt));
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_mem(r);
	}
	case BI_EQUAL: case BI_STARTS_WITH: case BI_ENDS_WITH: case BI_INDEX_OF: {
		tyg_addr a = str_arg(A[0]);
		tyg_local al = tyg_local_new(proc, 16, 8); tyg_copy(proc, tyg_at_local(al, 0), a, 16);
		tyg_addr b = str_arg(A[1]);
		tyg_val ap = tyg_load(proc, TYG_PTR, tyg_at_local(al, 0)), an = tyg_load(proc, TYG_I64, tyg_at_local(al, 8));
		tyg_val bp = tyg_load(proc, TYG_PTR, b), bn = tyg_load(proc, TYG_I64, addr_off(b, 8));
		if (bi == BI_EQUAL) return gv_val(tyg_convert(proc, TYG_TRUNC, TYG_I8, rtcall("rt_str_eq", 'l', "plpl", ap, an, bp, bn)));
		if (bi == BI_INDEX_OF) {
			tyg_val pos = rtcall("rt_str_find", 'l', "plpl", ap, an, bp, bn);
			tyg_local pl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(pl, 0), pos);
			tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
			tyg_block yes = tyg_block_new(proc), done = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_SGE, pos, int_const(0)), yes, done);
			tyg_block_set(proc, yes);
			tag_store(r, rt, 1);
			tyg_store(proc, addr_off(r, types.v[rt].payload_off), tyg_load(proc, TYG_I64, tyg_at_local(pl, 0)));
			tyg_jump(proc, done);
			tyg_block_set(proc, done);
			return gv_mem(r);
		}
		/* starts_with / ends_with: compare the prefix or suffix of a */
		tyg_local res = tyg_local_new(proc, 1, 1);
		tyg_store(proc, tyg_at_local(res, 0), tyg_iconst(proc, TYG_I8, 0));
		tyg_block cmpb = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_SGE, an, bn), cmpb, done);
		tyg_block_set(proc, cmpb);
		tyg_val start = bi == BI_STARTS_WITH ? ap : tyg_ptr_add(proc, ap, tyg_bin(proc, TYG_SUB, an, bn));
		tyg_val e = rtcall("rt_str_eq", 'l', "plpl", start, bn, bp, bn);
		tyg_store(proc, tyg_at_local(res, 0), tyg_convert(proc, TYG_TRUNC, TYG_I8, e));
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_val(tyg_load(proc, TYG_I8, tyg_at_local(res, 0)));
	}
	case BI_TRY_PUSH_STR:
	case BI_PUSH_STR: {
		int g = bi == BI_PUSH_STR;
		tyg_val h = container_ptr(A[0]);
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), h);
		tyg_local al = g ? local_of(gen_ptr_arg(A[1])) : -1;
		tyg_addr s = str_arg(A[g + 1]);
		tyg_local sl = tyg_local_new(proc, 16, 8); tyg_copy(proc, tyg_at_local(sl, 0), s, 16);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val sn = tyg_load(proc, TYG_I64, tyg_at_local(sl, 8));
		tyg_local oldp = g ? local_of(hdr_ptr(h, 0)) : -1;
		tyg_local oldn = g ? local_of(hdr_field(h, 8)) : -1;
		tyg_local res = g ? -1 : try_begin(); tyg_block skip = -1;
		room_for(hl, local_of(tyg_bin(proc, TYG_ADD, hdr_field(h, 8), sn)), TYPE_U8, 16, al, &skip, tok);
		h = tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0));
		tyg_val dst_base = hdr_ptr(h, 0);
		tyg_val len = hdr_field(h, 8);
		tyg_val sp = tyg_load(proc, TYG_PTR, tyg_at_local(sl, 0));
		sn = tyg_load(proc, TYG_I64, tyg_at_local(sl, 8));
		if (g) {
			/* If the pushed text came from this String's own buffer (e.g. mut s.push_str(mut alloc, s)),
			   room_for may have moved that buffer: rebase sp onto the new one. */
			tyg_val op = tyg_load(proc, TYG_PTR, tyg_at_local(oldp, 0));
			tyg_val on = tyg_load(proc, TYG_I64, tyg_at_local(oldn, 0));
			tyg_val off = tyg_bin(proc, TYG_SUB, tyg_convert(proc, TYG_PTRTOINT, TYG_I64, sp), tyg_convert(proc, TYG_PTRTOINT, TYG_I64, op));
			tyg_val inside = tyg_cmp(proc, TYG_ULT, off, on);
			sp = tyg_select(proc, inside, tyg_ptr_add(proc, dst_base, tyg_select(proc, inside, off, int_const(0))), sp);
		}
		tyg_copy_dyn(proc, tyg_ptr_add(proc, dst_base, len), sp, sn);
		tyg_store(proc, tyg_at_val(h, 8), tyg_bin(proc, TYG_ADD, len, sn));
		return g ? gv_val(0) : try_end(res, skip);
	}
	case BI_AS_STR: {
		tyg_val h = container_ptr(A[0]);
		tyg_addr r = temp(TYPE_STR);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		if (TK(ct) == TY_FIXED) {   /* [N]u8: h is the address of the bytes, the length is N */
			tyg_store(proc, r, h);
			tyg_store(proc, addr_off(r, 8), int_const(types.v[ct].b));
		} else tyg_copy(proc, r, tyg_at_val(h, 0), 16);
		return gv_mem(r);
	}
	case BI_STR_AS_BYTES: {
		/* a Str and a Slice are both { ptr, len }: the header is the slice */
		return gv_mem(str_arg(A[0]));
	}
	case BI_PARSE_INT: case BI_PARSE_FLOAT: {
		tyg_addr s = str_arg(A[0]);
		tyg_local out = tyg_local_new(proc, 8, 8);
		tyg_val ok = rtcall(bi == BI_PARSE_INT ? "rt_parse_int" : "rt_parse_float", 'l', "plp", tyg_load(proc, TYG_PTR, s),
			tyg_load(proc, TYG_I64, addr_off(s, 8)), tyg_addr_of(proc, tyg_at_local(out, 0)));
		tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
		tyg_block yes = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, ok, int_const(0)), yes, done);
		tyg_block_set(proc, yes);
		tag_store(r, rt, 1);
		tyg_copy(proc, addr_off(r, types.v[rt].payload_off), tyg_at_local(out, 0), 8);
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		return gv_mem(r);
	}
	case BI_TRIM: {
		tyg_addr s = str_arg(A[0]);
		tyg_addr r = temp(TYPE_STR);
		tyg_copy(proc, r, s, 16);
		tyg_val rp = tyg_addr_of(proc, r);
		rtcall("rt_str_trim", 'v', "p", rp);
		return gv_mem(r);
	}
	case BI_PRINT: case BI_PRINTLN: case BI_EPRINTLN: case BI_FMT: case BI_PANIC: return gen_print(n, bi, A, na, tok);
	case BI_WRITE: {
		tyg_val wp = gen_ptr_arg(A[0]);
		tyg_local wl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(wl, 0), wp);
		TypeId t = vtype(A[1]);
		if (TK(t) == TY_TEXT) {
			put_text(A[1], tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(wl, 0)), 0)); return gv_val(0);
		}
		tyg_addr h = temp(t); store(h, gen_value(A[1]), t);
		put_value(load(h, t), t, extra.v[node_aux[n] + 1 + 2 + 1], tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(wl, 0)), 0));
		return gv_val(0);
	}
	case BI_ASSERT: return gen_assert(n, A, na, tok);
	case BI_DUMP: return gen_dump(n, A, tok);
	case BI_DEBUGGER: {   /* the trap only when rt_debugger found or started a debugger: unattached it would kill */
		tyg_val on = rtcall("rt_debugger", 'l', "pl", str_ptr(file_str(tok)), int_const(line_of(tok)));
		tyg_block trap = tyg_block_new(proc), next = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, on, int_const(0)), trap, next);
		tyg_block_set(proc, trap); tyg_debug_trap(proc); tyg_jump(proc, next);
		tyg_block_set(proc, next);
		return gv_val(0);
	}
	case BI_CLONE: {
		tyg_val allocator = na == 2 ? gen_ptr_arg(A[0]) : tyg_null(proc);
		u32 value = A[na == 2 ? 1 : 0];
		GenValue v = gen_value(value);
		TypeId t = vtype(value);
		if (TK(t) == TY_MAP) {
			tyg_local ml = tyg_local_new(proc, 8, 8);
			tyg_store(proc, tyg_at_local(ml, 0), v.val);
			deep_copy_into(allocator, na == 2, tok, tyg_addr_of(proc, tyg_at_local(ml, 0)), deep_table(t), int_const(deep_root(t)));
			return gv_val(tyg_load(proc, TYG_PTR, tyg_at_local(ml, 0)));
		}
		if (is_scalar(t)) return v;
		if (TK(t) == TY_FIXED) {
			tyg_addr r = temp(rt);
			tyg_store(proc, r, tyg_addr_of(proc, v.addr));
			tyg_store(proc, addr_off(r, 8), int_const(types.v[t].b));
			tyg_store(proc, addr_off(r, 16), int_const(types.v[t].b));
			deep_copy_into(allocator, na == 2, tok, tyg_addr_of(proc, r), deep_table(rt), int_const(deep_root(rt)));
			return gv_mem(r);
		}
		if (TK(t) == TY_SLICE) {
			/* the copy of a view is an Array of its own: len = cap = the view's length */
			tyg_addr r = temp(rt);
			tyg_copy(proc, r, v.addr, 16);
			tyg_store(proc, addr_off(r, 16), tyg_load(proc, TYG_I64, addr_off(r, 8)));
			deep_copy_into(allocator, na == 2, tok, tyg_addr_of(proc, r), deep_table(rt), int_const(deep_root(rt)));
			return gv_mem(r);
		}
		tyg_addr r = temp(rt);
		tyg_copy(proc, r, v.addr, tsize(t) < tsize(rt) ? tsize(t) : tsize(rt));
		if (deep_needed(t)) deep_copy_into(allocator, na == 2, tok, tyg_addr_of(proc, r), deep_table(t), int_const(deep_root(t)));
		return gv_mem(r);
	}
	case BI_FORGET: gen_value(A[0]); return gv_val(0);
	case BI_SOME: {
		GenValue v = gen_value(A[0]);
		tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
		tag_store(r, rt, 1);
		store(addr_off(r, types.v[rt].payload_off), v, types.v[rt].a);
		return gv_mem(r);
	}
	case BI_REPLACE: case BI_TAKE_VALUE: {
		tyg_val p = gen_value(A[0]).val;
		tyg_local pl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(pl, 0), p);
		tyg_addr r = temp(rt);
		tyg_copy(proc, r, tyg_at_val(p, 0), tsize(rt));
		if (bi == BI_TAKE_VALUE) tyg_zero(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)), 0), tsize(rt));
		else {
			GenValue v = gen_value(A[1]);
			record_pointer_stores(v, rt, DEST_ADDR, tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)), tok);
			store(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)), 0), v, rt);
		}
		return load(r, rt);
	}
	case BI_WITH_CAP: case BI_WITH_LEN: {
		/* the constructors: Array[T].with_cap(allocator, n), .with_len, Map[K, V].with_cap, String.with_cap */
		int has_len = bi == BI_WITH_LEN;
		tyg_val allocator = na == 2 ? gen_ptr_arg(A[0]) : tyg_null(proc);
		tyg_val cap = gen_value(A[na == 2 ? 1 : 0]).val;
		tyg_local cl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(cl, 0), cap);
		check_or_panic(tyg_cmp(proc, TYG_SGE, cap, int_const(0)), NT(n), "negative capacity");
		TypeId t = rt;
		if (TK(t) == TY_MAP) {
			TypeId k = types.v[t].a, v = types.v[t].b;
			int kstr = TK(k) == TY_STR || TK(k) == TY_STRING;
			return gv_val(rtcall("rt_map_new_in", 'p', "pllllppl", allocator, tyg_load(proc, TYG_I64, tyg_at_local(cl, 0)), int_const(tsize(k)), int_const(tsize(v)),
				int_const(kstr), key_table(k), str_ptr(file_str(tok)), int_const(line_of(tok))));
		}
		TypeId et = TK(t) == TY_ARRAY ? types.v[t].a : TYPE_U8;
		u32 es = tsize(et);
		tyg_val c = tyg_load(proc, TYG_I64, tyg_at_local(cl, 0));
		if (es) check_or_panic(tyg_cmp(proc, TYG_ULE, c, int_const(INT64_MAX / es)), tok, "allocation size overflow");
		tyg_val p = alloc_bytes(allocator, es == 1 ? c : tyg_bin(proc, TYG_MUL, c, int_const(es)), talign(et), tok);
		tyg_addr a = temp(t);
		tyg_store(proc, a, p);
		tyg_store(proc, addr_off(a, 8), has_len ? c : int_const(0));
		tyg_store(proc, addr_off(a, 16), c);
		return gv_mem(a);
	}
	case BI_BYTE_SIZE: {
		/* len times the element's size */
		tyg_val h = container_ptr(A[0]);
		TypeId ct = vtype(A[0]); if (TK(ct) == TY_PTR) ct = types.v[ct].a;
		u32 es = tsize(types.v[ct].a);
		tyg_val n = hdr_field(h, 8);
		return gv_val(es == 1 ? n : tyg_bin(proc, TYG_MUL, n, int_const(es)));
	}
	case BI_PTR: case BI_AS_BYTES: case BI_AS_BYTES_MUT: {
		/* the first word of the header: the buffer's address */
		tyg_val h = hdr_addr(A[0]);
		return gv_val(hdr_ptr(h, 0));
	}
	case BI_FROM_PTR: {
		/* Str { p, n }, Array { p, n, n }, or String { p, 0, cap } over memory that is not copied */
		tyg_val p = gen_ptr_arg(A[0]);
		tyg_local pl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(pl, 0), p);
		tyg_val nv = gen_value(A[1]).val;
		tyg_addr a = temp(rt);
		tyg_store(proc, a, tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)));
		if (TK(rt) == TY_STRING) {
			tyg_store(proc, addr_off(a, 8), int_const(0));
			tyg_store(proc, addr_off(a, 16), nv);
		} else {
			tyg_store(proc, addr_off(a, 8), nv);
			if (TK(rt) == TY_ARRAY) tyg_store(proc, addr_off(a, 16), nv);
		}
		return gv_mem(a);
	}
	case BI_MEM_AT: {
		tyg_val p = gen_value(A[0]).val;
		tyg_local pl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(pl, 0), p);
		tyg_val i = gen_value(A[1]).val;
		u32 es = tsize(types.v[vtype(A[0])].a);
		p = tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0));
		return gv_val(es ? tyg_ptr_add(proc, p, es == 1 ? i : tyg_bin(proc, TYG_MUL, i, int_const(es))) : p);
	}
	case BI_MEM_WRITE: {
		TypeId et = types.v[vtype(A[0])].a;
		tyg_val p = gen_value(A[0]).val;
		tyg_local pl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(pl, 0), p);
		GenValue v = gen_value(A[1]);
		record_pointer_stores(v, et, DEST_ADDR, tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)), tok);
		/* Initializing a recycled slot must overwrite the bytes regardless of its previous type. */
		store(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(pl, 0)), 0), v, et);
		return gv_val(0);
	}
	case BI_THREAD_SPAWN: {
		/* the record: the runtime's 64 bytes, the *fn, the argument, room for the result; the thunk moves them */
		TypeId ft = node_type[A[0]];
		TypeId pt = tfields.v[types.v[ft].fields].type, R = types.v[ft].b;
		u32 roff = thr_roff(pt);
		tyg_local rl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(rl, 0),
			rtcall("rt_thread_record_new", 'p', "lpl", int_const(roff + tsize(R)), str_ptr(file_str(tok)), int_const(line_of(tok))));
		tyg_store(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), THR_FN), gen_value(A[0]).val);
		GenValue v = TK(pt) == TY_PTR ? gv_val(gen_ptr_arg(A[1])) : gen_value(A[1]);
		if (terminated()) return gv_val(0);
		store(tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), THR_ARG), v, pt);
		trace_line(tok);   /* under wasm the thread runs inside this call */
		rtcall("rt_spawn", 'v', "pplppl", tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), tyg_addr_of(proc, tyg_at_sym(thread_entry_sym(spawn_index(ft)), 0)),
			int_const(roff), tyg_null(proc), str_ptr(file_str(tok)), int_const(line_of(tok)));
		return gv_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)));
	}
	case BI_THREAD_JOIN: {
		tyg_local hl = tyg_local_new(proc, 8, 8); tyg_store(proc, tyg_at_local(hl, 0), gen_value(A[0]).val);
		tyg_val rp = rtcall("rt_join", 'p', "ppl", tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)), str_ptr(file_str(tok)), int_const(line_of(tok)));
		if (rt == TYPE_NEVER) { tyg_unreachable(proc); return gv_val(0); }
		GenValue out = gv_val(0);
		if (rt == TYPE_NOTHING || !tsize(rt)) ;
		else if (is_scalar(rt)) out = gv_val(tyg_load(proc, scalar_of(rt), tyg_at_val(rp, 0)));
		else { tyg_addr r = temp(rt); tyg_copy(proc, r, tyg_at_val(rp, 0), tsize(rt)); out = gv_mem(r); }
		/* the result is out of the record: the next spawn may take its range */
		rtcall("rt_thread_record_free", 'v', "p", tyg_load(proc, TYG_PTR, tyg_at_local(hl, 0)));
		return out;
	}
	case BI_THREAD_DETACH:
		rtcall("rt_detach", 'v', "p", gen_value(A[0]).val);
		return gv_val(0);
	case BI_CHAN_MAKE: {
		TypeId mt = types.v[rt].a;
		tyg_val allocator = gen_ptr_arg(A[0]), cap = gen_value(A[1]).val;
		return gv_val(rtcall("rt_chan_make_in", 'p', "pllpl", allocator, cap, int_const(tsize(mt)), str_ptr(file_str(tok)), int_const(line_of(tok))));
	}
	case BI_CHAN_SEND: {
		TypeId mt = chan_msg_type(A[0]);
		tyg_local cl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(cl, 0), chan_handle(A[0]));
		GenValue v = gen_value(A[1]);
		if (terminated()) return gv_val(0);
		tyg_addr m = tsize(mt) ? to_mem(v, mt) : temp(mt);
		rtcall("rt_chan_send", 'v', "pppl", tyg_load(proc, TYG_PTR, tyg_at_local(cl, 0)), tyg_addr_of(proc, m), str_ptr(file_str(tok)), int_const(line_of(tok)));
		return gv_val(0);
	}
	case BI_CHAN_RECV: case BI_CHAN_TRY_RECV: {
		/* ?T: the tag says whether the runtime wrote a message into the payload */
		tyg_val ch = chan_handle(A[0]);
		tyg_addr r = temp(rt); tyg_zero(proc, r, tsize(rt));
		tyg_val ok = rtcall("rt_chan_recv", 'l', "pplpl", ch, tyg_addr_of(proc, addr_off(r, types.v[rt].payload_off)), int_const(bi == BI_CHAN_RECV),
			str_ptr(file_str(tok)), int_const(line_of(tok)));
		tag_store_val(r, rt, tyg_convert(proc, TYG_TRUNC, TYG_I32, ok));
		return gv_mem(r);
	}
	case BI_CHAN_CLOSE: rtcall("rt_chan_close", 'v', "ppl", chan_handle(A[0]), str_ptr(file_str(tok)), int_const(line_of(tok))); return gv_val(0);
	case BI_CHAN_LEN: return gv_val(rtcall("rt_chan_len", 'l', "p", chan_handle(A[0])));
	case BI_BUILD_FLAG: return gv_val(tyg_iconst(proc, TYG_I8, build_flag_call(n)));
	case BI_MOVE_OUT: {
		tyg_val p = gen_value(A[0]).val;
		tyg_addr r = temp(rt);
		if (tsize(rt)) tyg_copy(proc, r, tyg_at_val(p, 0), tsize(rt));
		return load(r, rt);
	}
	case BI_WRAPPING_ADD: case BI_WRAPPING_SUB: case BI_WRAPPING_MUL: {
		tyg_val a = gen_value(A[0]).val, b = gen_value(A[1]).val;
		wrapping_now = 1;
		tyg_val r = arith(bi == BI_WRAPPING_ADD ? T_PLUS : bi == BI_WRAPPING_SUB ? T_MINUS : T_STAR, a, b, rt);
		wrapping_now = 0;
		return gv_val(r);
	}
	case BI_POPCOUNT: case BI_CTZ: case BI_CLZ: {
		TypeId at = vtype(A[0]);
		tyg_val c = tyg_intrin(proc, bi == BI_POPCOUNT ? TYG_POPCOUNT : bi == BI_CTZ ? TYG_CTZ : TYG_CLZ, gen_value(A[0]).val);
		return gv_val(tsize(at) < 8 ? tyg_convert(proc, TYG_ZEXT, TYG_I64, c) : c);
	}
	case BI_MIN: case BI_MAX: {
		if (!type_is_num(rt)) return gen_ordered(n, bi, A, rt);
		tyg_val a = gen_value(A[0]).val, b = gen_value(A[1]).val;
		tyg_val c = tyg_cmp(proc, cmp_cond(T_LT, rt), a, b);
		return gv_val(bi == BI_MIN ? tyg_select(proc, c, a, b) : tyg_select(proc, c, b, a));
	}
	case BI_ABS: {
		tyg_val a = gen_value(A[0]).val;
		if (!type_is_signed(rt)) return gv_val(a);
		int f = type_is_float(rt);
		if (!f && !gen_unchecked) {
			/* abs(MIN) does not fit, as -MIN */
			i64 min = type_bits(rt) == 64 ? INT64_MIN : -(1ll << (type_bits(rt) - 1));
			check_or_panic(tyg_cmp(proc, TYG_NE, a, tyg_iconst(proc, scalar_of(rt), min)), tok, "integer overflow");
		}
		tyg_val neg = tyg_un(proc, f ? TYG_FNEG : TYG_NEG, a);
		tyg_val c = tyg_cmp(proc, f ? TYG_FLT : TYG_SLT, a, f ? tyg_fconst(proc, scalar_of(rt), 0) : tyg_iconst(proc, scalar_of(rt), 0));
		return gv_val(tyg_select(proc, c, neg, a));
	}
	case BI_CLAMP: {
		if (!type_is_num(rt)) return gen_ordered(n, bi, A, rt);
		tyg_val x = gen_value(A[0]).val, lo = gen_value(A[1]).val, hi = gen_value(A[2]).val;
		tyg_val c1 = tyg_cmp(proc, cmp_cond(T_LT, rt), x, lo);
		tyg_val y = tyg_select(proc, c1, lo, x);
		tyg_val c2 = tyg_cmp(proc, cmp_cond(T_GT, rt), y, hi);
		return gv_val(tyg_select(proc, c2, hi, y));
	}
	case BI_SORT: case BI_SORT_BY: return gen_sort(n, A, na, tok);
	default:
		if (bi >= BI_SQRT && bi <= BI_FMOD) {
			int f32 = scalar_of(rt) == TYG_F32;
			const char *fn = math_fn(bi, f32);
			char k = f32 ? 'f' : 'd';
			if (na == 2) {
				char kinds[3] = {k, k, 0};
				tyg_val a = gen_value(A[0]).val, b = gen_value(A[1]).val;
				return gv_val(rtcall(fn, k, kinds, a, b));
			}
			char kinds[2] = {k, 0};
			return gv_val(rtcall(fn, k, kinds, gen_value(A[0]).val));
		}
	}
	fprintf(stderr, "internal: builtin %s not generated\n", bi_names[bi]);
	abort();
}
