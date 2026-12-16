/* A part of gen.c, included there: not a translation unit of its own. */
/* ======================================================================
 * Functions and the program
 * ====================================================================== */

/* the visibility of the program's own symbols: hidden in a --shared library, so that its code reaches
   them directly and only its C entry points are exported */
static unsigned own_vis(void) { return gen_shared ? TYG_SYM_HIDDEN : 0; }

static void gen_fn(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	proc = tyg_proc_begin(out_module, fn_def_sym(d), sig_of(decls.v[d].aux));
	local_aliasing.n = 0;
	rfacts.n = branch_facts.n = 0;
	frames.n = 0; gloops.n = 0; trace_in_fn = 0;
	trace_mod = toks.v[decls.v[d].tok].mod; inline_depth = 0;
	Frame f; memset(&f, 0, sizeof f); f.ret = s->ret;
	vpush(frames, f); cur_frame = 0;
	u32 tok = decls.v[d].tok;
	u32 line, col; tok_pos(tok, &line, &col);
	tyg_loc(proc, mod_file_of(toks.v[tok].mod), (int)line, (int)col);
	trace_enter(d);
	gen_in_main = gen_memtrace && d == main_decl;
	int pi = 0;
	for (u32 i = 0; i < s->np; i++) {
		SigParam *sp = &sparams.v[s->pstart + i];
		if (TK(sp->type) == TY_BLOCK || TK(sp->type) == TY_TEXT) continue;
		tyg_val v = tyg_param(proc, pi++);
		if (can_bind_scalar(sp->decl)) dstore[sp->decl] = (Store){ST_SCALAR, v};
		else if (is_scalar(sp->type)) {
			tyg_local l = typed_local(sp->type);
			tyg_store(proc, tyg_at_local(l, 0), v);
			dstore[sp->decl].kind = ST_LOCAL; dstore[sp->decl].base = l;
		} else {
			tyg_local l = tyg_local_new(proc, 8, 8);
			tyg_store(proc, tyg_at_local(l, 0), v);
			/* the param is an address the procedure may write; keep it in a local so it survives */
			dstore[sp->decl].kind = ST_VAL; dstore[sp->decl].base = tyg_load(proc, TYG_PTR, tyg_at_local(l, 0));
		}
	}
	u32 body = extra.v[NA(decls.v[d].node) + 3];
	gen_block(body);
	if (!terminated() && gen_in_main) rtcall("rt_memtrace_scan", 'v', "");
	if (!terminated()) {
		if (s->ret == TYPE_NOTHING) { trace_pop(); tyg_ret_void(proc); }
		else if (type_void_result(s->ret)) {   /* the end of Nothing | E succeeds (tag 0) */
			tyg_addr r = temp(s->ret); tyg_zero(proc, r, tsize(s->ret));
			trace_pop();
			if (is_scalar(s->ret)) tyg_ret(proc, tyg_load(proc, scalar_of(s->ret), r));
			else tyg_ret_mem(proc, r);
		} else tyg_unreachable(proc);
	}
	trace_in_fn = 0; gen_in_main = 0;
	for (u32 l = 0; l < local_aliasing.n; l++)
		if (local_aliasing.v[l]) tyg_local_set_aliasing(proc, (tyg_local)l, local_aliasing.v[l]);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in %s)\n", tyg_error(out_module), str_of(decls.v[d].name)); exit(1); }
}

/* the thread entry for a *fn type, pt_fn<type>(rec): the runtime calls it on the new thread with the record
   spawn filled. It reads the *fn at THR_FN and the argument at THR_ARG, calls through the pointer, and
   leaves the result at thr_roff. */
static void gen_thunk(u32 k) {
	TypeId ft = spawn_types.v[k];
	TypeId pt = tfields.v[types.v[ft].fields].type, R = types.v[ft].b;
	const tyg_type *ps[1] = { tyg_type_ptr(out_module) };
	proc = tyg_proc_begin(out_module, thread_entry_sym(k), tyg_sig_new(out_module, tyg_type_scalar(out_module, TYG_VOID), ps, 1, 0));
	tyg_loc(proc, mod_file_of(0), 1, 1);
	tyg_local rl = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(rl, 0), tyg_param(proc, 0));
	tyg_arg args[1]; memset(args, 0, sizeof args);
	tyg_addr ap = tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), THR_ARG);
	if (is_scalar(pt)) args[0].val = tyg_load(proc, scalar_of(pt), ap); else args[0].mem = ap;
	const tyg_type *fps[1] = { tgtype(pt) };
	tyg_sig *fs = tyg_sig_new(out_module, tgtype(R), fps, 1, R == TYPE_NEVER ? TYG_SIG_NORETURN : 0);
	tyg_callee c = tyg_indirect(tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), THR_FN)));
	if (is_scalar(R)) {
		tyg_val v = tyg_call(proc, fs, c, args, 1, NULL, NULL);
		tyg_store(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), thr_roff(pt)), v);
	} else if (R == TYPE_NOTHING || R == TYPE_NEVER) tyg_call(proc, fs, c, args, 1, NULL, NULL);
	else {
		tyg_addr r = temp(R);
		tyg_call(proc, fs, c, args, 1, NULL, &r);
		tyg_copy(proc, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(rl, 0)), thr_roff(pt)), r, tsize(R));
	}
	if (R == TYPE_NEVER) tyg_unreachable(proc); else tyg_ret_void(proc);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in the thread entry for %s)\n", tyg_error(out_module), type_str(ft)); exit(1); }
}

/* C callers enter here; pomar calls use the internal function directly. */
static void gen_export_thunk(u32 d) {
	Sig *s = &sigs.v[decls.v[d].aux];
	const char *ename = str_of(s->link != NONE ? s->link : decls.v[d].name);
	tyg_sig *sg = sig_of(decls.v[d].aux);
	tyg_sym esym = tyg_symbol(out_module, ename, TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_EXPORT);
	/* The exported entry also calls rt_lib_init. Only the internal callee has sg's effects. */
	proc = tyg_proc_begin(out_module, esym, fn_effects ? make_fn_sig(s, 0) : sg);
	trace_in_fn = 0; ss_syms[0] = TYG_NO_SYM;
	u32 tok = decls.v[d].tok, line, col;
	tok_pos(tok, &line, &col);
	tyg_loc(proc, mod_file_of(toks.v[tok].mod), (int)line, (int)col);
	tyg_local pl[64];
	for (u32 i = 0; i < s->np; i++) {
		TypeId pt = sparams.v[s->pstart + i].type;
		tyg_val v = tyg_param(proc, (int)i);
		pl[i] = is_scalar(pt) ? tyg_local_new(proc, tsize(pt), talign(pt)) : tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(pl[i], 0), v);
	}
	rtcall("rt_lib_init", 'v', "");
	tyg_arg args[64] = {0};
	for (u32 i = 0; i < s->np; i++) {
		TypeId pt = sparams.v[s->pstart + i].type;
		if (is_scalar(pt)) args[i].val = tyg_load(proc, scalar_of(pt), tyg_at_local(pl[i], 0));
		else args[i].mem = tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(pl[i], 0)), 0);
	}
	TypeId R = s->ret;
	tyg_callee fn = tyg_direct(decl_sym(d));
	if (R == TYPE_NOTHING || R == TYPE_NEVER) {
		tyg_call(proc, sg, fn, args, (int)s->np, NULL, NULL);
		if (R == TYPE_NOTHING) tyg_ret_void(proc); else tyg_unreachable(proc);
	} else if (is_scalar(R)) {
		tyg_val rv = tyg_call(proc, sg, fn, args, (int)s->np, NULL, NULL);
		tyg_ret(proc, rv);
	} else {
		tyg_addr r = temp(R);
		tyg_call(proc, sg, fn, args, (int)s->np, NULL, &r);
		tyg_ret_mem(proc, r);
	}
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in #export %s)\n", tyg_error(out_module), ename); exit(1); }
}

/* ---- a Map key part's calls, keq<type>(a: *T, b: *T) -> i64 and kh<type>(x: *T) -> u64: rt calls them from the
   key table, so they take the parts by address, and call the part's op::eq and op::hash ---- */
static void gen_key_call(u32 k, int eq) {
	TypeId t = key_ops.v[3 * k];
	u32 d = key_ops.v[3 * k + 1 + !eq], np = eq ? 2 : 1;
	const tyg_type *ps[2] = { tyg_type_ptr(out_module), tyg_type_ptr(out_module) };
	proc = tyg_proc_begin(out_module, key_call_sym(k, eq), tyg_sig_new(out_module, tyg_type_scalar(out_module, TYG_I64), ps, np, 0));
	tyg_loc(proc, mod_file_of(0), 1, 1);
	tyg_arg args[2]; memset(args, 0, sizeof args);
	for (u32 i = 0; i < np; i++) {
		tyg_addr p = tyg_at_val(tyg_param(proc, i), 0);
		if (is_scalar(t)) args[i].val = tyg_load(proc, scalar_of(t), p); else args[i].mem = p;
	}
	tyg_val r = tyg_call(proc, sig_of(decls.v[d].aux), tyg_direct(decl_sym(d)), args, np, NULL, NULL);
	tyg_ret(proc, eq ? tyg_convert(proc, TYG_ZEXT, TYG_I64, r) : r);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in the Map key call for %s)\n", tyg_error(out_module), type_str(t)); exit(1); }
}

/* ---- default printers: pf<type>(x: *T, w: *mut Writer), the value as source would write it ---- */

/* the name a struct prints with: Point, Box for an instance of Box[T], Packet.Welcome for a variant */
static const char *deffmt_name(TypeId t) {
	Type *ty = &types.v[t];
	if ((ty->flags & TF_VARIANT) || ty->name == NONE) return type_str(t);
	return str_of(ty->name);
}

#define DF_MAX_ITEMS 16   /* an Array or Map prints this many, then how many more there are */

/* a loop over n items that prints the first DF_MAX_ITEMS, ", " between them, and ", ... N more" after;
   item(i) prints item i. The count n is in nl. */
typedef void (*DfItem)(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il);
static void df_items(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local nl, DfItem item) {
#define W tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(wl, 0)), 0)
	tyg_local il = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(il, 0), int_const(0));
	tyg_block head = tyg_block_new(proc), body = tyg_block_new(proc), sep = tyg_block_new(proc), put = tyg_block_new(proc), done = tyg_block_new(proc),
		more = tyg_block_new(proc), end = tyg_block_new(proc);
	tyg_jump(proc, head);
	tyg_block_set(proc, head);
	tyg_val iv = tyg_load(proc, TYG_I64, tyg_at_local(il, 0));
	tyg_val n = tyg_load(proc, TYG_I64, tyg_at_local(nl, 0));
	tyg_val go = tyg_bin(proc, TYG_AND, tyg_convert(proc, TYG_ZEXT, TYG_I64, tyg_cmp(proc, TYG_SLT, iv, n)),
		tyg_convert(proc, TYG_ZEXT, TYG_I64, tyg_cmp(proc, TYG_SLT, iv, int_const(DF_MAX_ITEMS))));
	tyg_branch(proc, tyg_cmp(proc, TYG_NE, go, int_const(0)), body, done);
	tyg_block_set(proc, body);
	tyg_branch(proc, tyg_cmp(proc, TYG_SGT, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(0)), sep, put);
	tyg_block_set(proc, sep);
	put_lit(text_c(", "), W);
	tyg_jump(proc, put);
	tyg_block_set(proc, put);
	item(t, k, xl, wl, il);
	tyg_store(proc, tyg_at_local(il, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(1)));
	tyg_jump(proc, head);
	tyg_block_set(proc, done);
	tyg_branch(proc, tyg_cmp(proc, TYG_SGT, tyg_load(proc, TYG_I64, tyg_at_local(nl, 0)), int_const(DF_MAX_ITEMS)), more, end);
	tyg_block_set(proc, more);
	put_lit(text_c(", ... "), W);
	rtcall("rt_w_i64", 'v', "pl", tyg_addr_of(proc, W), tyg_bin(proc, TYG_SUB, tyg_load(proc, TYG_I64, tyg_at_local(nl, 0)), int_const(DF_MAX_ITEMS)));
	put_lit(text_c(" more"), W);
	tyg_jump(proc, end);
	tyg_block_set(proc, end);
}

/* element il of an Array or Slice (pointer at 0), or of a [N]T (inline) */
static void df_elem(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il) {
	TypeId et = types.v[t].a;
	u32 es = tsize(et);
	tyg_val x = tyg_load(proc, TYG_PTR, tyg_at_local(xl, 0));
	tyg_val base = TK(t) == TY_FIXED ? x : tyg_load(proc, TYG_PTR, tyg_at_val(x, 0));
	tyg_val p = tyg_ptr_add(proc, base, tyg_bin(proc, TYG_MUL, tyg_load(proc, TYG_I64, tyg_at_local(il, 0)), int_const(es)));
	put_value(load(tyg_at_val(p, 0), et), et, deffmt_ops.v[deffmt_first.v[k]], W);
}

/* the il-th full slot of a Map: the runtime's table at the pointer, keys at 0, values at 8, used at 16;
   il counts printed entries, the slot index walks on in the local after it */
static __thread tyg_local df_slot;
static void df_entry(TypeId t, u32 k, tyg_local xl, tyg_local wl, tyg_local il) {
	(void)il;
	TypeId kt = types.v[t].a, vt = types.v[t].b;
	tyg_block find = tyg_block_new(proc), next = tyg_block_new(proc), got = tyg_block_new(proc);
	tyg_jump(proc, find);
	tyg_block_set(proc, find);
	tyg_val m = tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(xl, 0)), 0));
	tyg_val s = tyg_load(proc, TYG_I64, tyg_at_local(df_slot, 0));
	tyg_val used = tyg_load(proc, TYG_I8, tyg_at_val(tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 16)), s), 0));
	tyg_branch(proc, tyg_cmp(proc, TYG_EQ, used, tyg_iconst(proc, TYG_I8, 1)), got, next);
	tyg_block_set(proc, next);
	tyg_store(proc, tyg_at_local(df_slot, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(df_slot, 0)), int_const(1)));
	tyg_jump(proc, find);
	tyg_block_set(proc, got);
	m = tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(xl, 0)), 0));
	s = tyg_load(proc, TYG_I64, tyg_at_local(df_slot, 0));
	u32 first = deffmt_first.v[k];
	tyg_val kp = tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 0)), tyg_bin(proc, TYG_MUL, s, int_const(tsize(kt))));
	put_value(load(tyg_at_val(kp, 0), kt), kt, deffmt_ops.v[first], W);
	put_lit(text_c(": "), W);
	m = tyg_load(proc, TYG_PTR, tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(xl, 0)), 0));
	s = tyg_load(proc, TYG_I64, tyg_at_local(df_slot, 0));
	tyg_val vp = tyg_ptr_add(proc, tyg_load(proc, TYG_PTR, tyg_at_val(m, 8)), tyg_bin(proc, TYG_MUL, s, int_const(tsize(vt))));
	if (tsize(vt)) put_value(load(tyg_at_val(vp, 0), vt), vt, deffmt_ops.v[first + 1], W);
	tyg_store(proc, tyg_at_local(df_slot, 0), tyg_bin(proc, TYG_ADD, tyg_load(proc, TYG_I64, tyg_at_local(df_slot, 0)), int_const(1)));
}

static void gen_deffmt(u32 k) {
	TypeId t = deffmt_types.v[k];
	Type *ty = &types.v[t];
	u32 first = deffmt_first.v[k];
	proc = tyg_proc_begin(out_module, printer_sym(k), dfsig);
	tyg_loc(proc, mod_file_of(0), 1, 1);
	tyg_local xl = tyg_local_new(proc, 8, 8), wl = tyg_local_new(proc, 8, 8);
	tyg_store(proc, tyg_at_local(xl, 0), tyg_param(proc, 0));
	tyg_store(proc, tyg_at_local(wl, 0), tyg_param(proc, 1));
#define X(off) tyg_at_val(tyg_load(proc, TYG_PTR, tyg_at_local(xl, 0)), (off))
	char buf[600];
	switch (ty->kind) {
	case TY_STRUCT: {
		/* Point(x = 1, y = 2); Packet.Ping(42) for a variant that wraps one value; Packet.Empty */
		const char *nm = deffmt_name(t);
		if (ty->count == 0) { put_lit(text_c(nm), W); break; }
		int wrap = (ty->flags & TF_VARIANT) && ty->count == 1 && !strcmp(str_of(tfields.v[ty->fields].name), "value");
		for (u32 i = 0; i < ty->count; i++) {
			TField f = tfields.v[types.v[t].fields + i];
			size_t cap = strlen(nm) + str_len(f.name) + 8;   /* the whole text, however long the names */
			char *text = cap <= sizeof buf ? buf : xrealloc(NULL, cap);
			if (wrap) snprintf(text, cap, "%s(", nm);
			else snprintf(text, cap, "%s%s%s = ", i ? ", " : nm, i ? "" : "(", str_of(f.name));
			put_lit(text_c(text), W);
			if (text != buf) free(text);
			put_value(load(X(f.offset), f.type), f.type, deffmt_ops.v[first + i], W);
		}
		put_lit(text_c(")"), W);
		break;
	}
	case TY_ENUM: {
		/* the tag picks the variant, which prints as the struct it is */
		tyg_val tag = tag_load(X(0), t);
		tyg_block done = tyg_block_new(proc);
		for (u32 i = 0; i < ty->count; i++) {
			TypeId vt = tfields.v[types.v[t].fields + i].type;
			tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, (i64)i)), yes, no);
			tyg_block_set(proc, yes);
			put_value(gv_mem(X(ty->payload_off)), vt, deffmt_ops.v[first + i], W);
			tyg_jump(proc, done);
			tyg_block_set(proc, no);
		}
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		break;
	}
	case TY_ERRSET: {
		/* the tag is the error's own, and the error prints through its op */
		tyg_val tag = tag_load(X(0), t);
		tyg_block done = tyg_block_new(proc);
		for (u32 i = 0; i < ty->count; i++) {
			TypeId et = tfields.v[types.v[t].fields + i].type;
			tyg_block yes = tyg_block_new(proc), no = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag, tyg_iconst(proc, TYG_I32, types.v[et].tag)), yes, no);
			tyg_block_set(proc, yes);
			put_value(load(X(ty->payload_off), et), et, deffmt_ops.v[first + i], W);
			tyg_jump(proc, done);
			tyg_block_set(proc, no);
		}
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		break;
	}
	case TY_OPT: case TY_RESULT: {
		/* some(x) or none; a value or an error. The tag: ?T's 1 is some, a T | E's 1 is the error */
		int opt = ty->kind == TY_OPT;
		tyg_block one = tyg_block_new(proc), zero = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_EQ, tag_load(X(0), t), tyg_iconst(proc, TYG_I32, 1)), one, zero);
		for (int side = 1; side >= 0; side--) {
			tyg_block_set(proc, side ? one : zero);
			TypeId pt = opt ? ty->a : (side ? ty->b : ty->a);
			if (opt && !side) put_lit(text_c("none"), W);
			else {
				put_lit(text_c(opt ? "some(" : side ? "err(" : "ok("), W);
				if (tsize(pt)) put_value(load(X(ty->payload_off), pt), pt, deffmt_ops.v[first + (!opt && side)], W);
				put_lit(text_c(")"), W);
			}
			tyg_jump(proc, done);
		}
		tyg_block_set(proc, done);
		break;
	}
	case TY_ARRAY: case TY_SLICE: case TY_FIXED: {
		/* [1, 2, 3], the first DF_MAX_ITEMS then ", ... N more" */
		tyg_local nl = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(nl, 0), ty->kind == TY_FIXED ? int_const(ty->b) : tyg_load(proc, TYG_I64, X(8)));
		put_lit(text_c("["), W);
		if (tsize(ty->a)) df_items(t, k, xl, wl, nl, df_elem);
		put_lit(text_c("]"), W);
		break;
	}
	case TY_MAP: {
		/* {"a": 1, "b": 2} in the table's order; a Map never made prints {} */
		tyg_local nl = tyg_local_new(proc, 8, 8);
		df_slot = tyg_local_new(proc, 8, 8);
		tyg_store(proc, tyg_at_local(df_slot, 0), int_const(0));
		tyg_val m = tyg_load(proc, TYG_PTR, X(0));
		tyg_block has = tyg_block_new(proc), none = tyg_block_new(proc), go = tyg_block_new(proc);
		tyg_store(proc, tyg_at_local(nl, 0), int_const(0));
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, m, tyg_null(proc)), has, none);
		tyg_block_set(proc, has);
		tyg_store(proc, tyg_at_local(nl, 0), tyg_load(proc, TYG_I64, tyg_at_val(tyg_load(proc, TYG_PTR, X(0)), 24)));   /* len */
		tyg_jump(proc, go);
		tyg_block_set(proc, none);
		tyg_jump(proc, go);
		tyg_block_set(proc, go);
		put_lit(text_c("{"), W);
		df_items(t, k, xl, wl, nl, df_entry);
		put_lit(text_c("}"), W);
		break;
	}
	default: put_lit(text_c(type_str(t)), W); break;
	}
#undef X
	tyg_ret_void(proc);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in the printer for %s)\n", tyg_error(out_module), type_str(t)); exit(1); }
}
#undef W

/* ---- statics and the entry ---- */

/* void pmr_trace_info(const u8 **out_tab, i64 *out_nfn): the table the panic path names frames from, null and 0
   without a trace. A function and not a data symbol: C output types data as a struct, which LTO rejects
   against the runtime's const u8[]. */
static void gen_trace_info(void) {
	const tyg_type *ps[2] = { tyg_type_ptr(out_module), tyg_type_ptr(out_module) };
	tyg_sig *sg = tyg_sig_new(out_module, tyg_type_scalar(out_module, TYG_VOID), ps, 2, 0);
	proc = tyg_proc_begin(out_module, tyg_symbol(out_module, "pmr_trace_info", TYG_SYM_FUNC | TYG_SYM_GLOBAL | own_vis()), sg);
	trace_in_fn = 0; ss_syms[0] = TYG_NO_SYM;
	tyg_val p0 = tyg_param(proc, 0), p1 = tyg_param(proc, 1);
	if (gen_trace) {
		tyg_sym ts = tyg_symbol(out_module, ".Lfntable", 0);
		tyg_data(out_module, ts, TYG_SECTION_RODATA, trace_blob, trace_blob_len, 4);
		tyg_store(proc, tyg_at_val(p0, 0), tyg_addr_of(proc, tyg_at_sym(ts, 0)));
		tyg_store(proc, tyg_at_val(p1, 0), int_const(trace_nfn));
	} else {
		tyg_store(proc, tyg_at_val(p0, 0), tyg_null(proc));
		tyg_store(proc, tyg_at_val(p1, 0), int_const(0));
	}
	tyg_ret_void(proc);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in pmr_trace_info)\n", tyg_error(out_module)); exit(1); }
}

static void begin_entry(const char *name) {
	tyg_sig *sg = tyg_sig_new(out_module, tyg_type_scalar(out_module, TYG_VOID), NULL, 0, 0);
	proc = tyg_proc_begin(out_module, tyg_symbol(out_module, name, TYG_SYM_FUNC | TYG_SYM_GLOBAL | own_vis()), sg);
	frames.n = 0; gloops.n = 0;
	Frame f; memset(&f, 0, sizeof f); f.ret = TYPE_NOTHING;
	vpush(frames, f); cur_frame = 0;
	trace_in_fn = 0; ss_syms[0] = TYG_NO_SYM;
}

static void gen_init(void) {
	begin_entry("pmr_init");
	if (gen_memtrace) rtcall("rt_memtrace_init", 'v', "");
	tyg_ret_void(proc);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in init)\n", tyg_error(out_module)); exit(1); }
}

static void gen_entry(void) {
	begin_entry("pmr_entry");
	rtcall("rt_lib_init", 'v', "");
	if (test_build) {
		/* each test: if the binary was asked for it by name, run it. rt_test_want also answers --list. */
		for (u32 k = 0; k < test_decls.n; k++) {
			u32 d = test_decls.v[k];
			size_t cap = str_len(mods.v[decls.v[d].mod].name) + str_len(decls.v[d].name) + 2;
			char small[256], *id = cap <= sizeof small ? small : xrealloc(NULL, cap);
			snprintf(id, cap, "%s.%s", str_of(mods.v[decls.v[d].mod].name), str_of(decls.v[d].name));
			tyg_val want = rtcall("rt_test_want", 'l', "pl", cstr(id), int_const((i64)strlen(id)));
			if (id != small) free(id);
			tyg_block run = tyg_block_new(proc), next = tyg_block_new(proc);
			tyg_branch(proc, tyg_cmp(proc, TYG_NE, want, int_const(0)), run, next);
			tyg_block_set(proc, run);
			TypeId R = sigs.v[decls.v[d].aux].ret;
			if (R == TYPE_NOTHING) tyg_call(proc, sig_of(decls.v[d].aux), tyg_direct(decl_sym(d)), NULL, 0, NULL, NULL);
			else {   /* Nothing | E: an error (tag 1) prints as main's does, then fails the test */
				tyg_addr res = temp(R);
				tyg_call(proc, sig_of(decls.v[d].aux), tyg_direct(decl_sym(d)), NULL, 0, NULL, &res);
				tyg_block failed = tyg_block_new(proc);
				tyg_branch(proc, tyg_cmp(proc, TYG_NE, tag_load(res, R), tyg_iconst(proc, TYG_I32, 0)), failed, next);
				tyg_block_set(proc, failed);
				u32 op = test_err_ops.v[k];
				if (op != NONE) {
					TypeId E = types.v[R].b;
					tyg_addr w = temp(pr_writer_type);
					tag_store(w, pr_writer_type, 2);   /* Writer.Stderr */
					put_lit(text_c("error: "), w);
					put_value(load(addr_off(res, types.v[R].payload_off), E), E, op, w);
					put_lit(text_c("\n"), w);
					rtcall("rt_out_end", 'v', "");
				}
				panic_at(decls.v[d].tok, "test returned an error");
				tyg_block_set(proc, next);
				continue;
			}
			tyg_jump(proc, next);
			tyg_block_set(proc, next);
		}
		tyg_ret_void(proc);
		if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(out_module)); exit(1); }
		return;
	}
	if (main_decl == NONE) {
		tyg_ret_void(proc);
		if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(out_module)); exit(1); }
		return;
	}
	if (main_err_op != NONE) {   /* fn main() -> Nothing | E: an error prints "error: " and E on stderr, and exits 1 */
		TypeId R = sigs.v[decls.v[main_decl].aux].ret, E = types.v[R].b;
		tyg_addr res = temp(R);
		tyg_call(proc, sig_of(decls.v[main_decl].aux), tyg_direct(decl_sym(main_decl)), NULL, 0, NULL, &res);
		tyg_block failed = tyg_block_new(proc), done = tyg_block_new(proc);
		tyg_branch(proc, tyg_cmp(proc, TYG_NE, tag_load(res, R), tyg_iconst(proc, TYG_I32, 0)), failed, done);
		tyg_block_set(proc, failed);
		tyg_addr w = temp(pr_writer_type);
		tag_store(w, pr_writer_type, 2);   /* Writer.Stderr */
		put_lit(text_c("error: "), w);
		put_value(load(addr_off(res, types.v[R].payload_off), E), E, main_err_op, w);
		put_lit(text_c("\n"), w);
		rtcall("rt_out_end", 'v', "");
		rtcall("rt_exit", 'v', "l", int_const(1));
		tyg_jump(proc, done);
		tyg_block_set(proc, done);
		tyg_ret_void(proc);
		if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(out_module)); exit(1); }
		return;
	}
	tyg_call(proc, sig_of(decls.v[main_decl].aux), tyg_direct(decl_sym(main_decl)), NULL, 0, NULL, NULL);
	tyg_ret_void(proc);
	if (tyg_proc_end(proc)) { fprintf(stderr, "tinygen: %s (in entry)\n", tyg_error(out_module)); exit(1); }
}

/* ---- Each file owns one tinygen module. A thread may generate several files in turn.
   File 0 also defines statics, printers, key calls, thread entries and the entry. ---- */

/* budget: the nodes a file takes before it stops taking functions; 0 takes until the queue is empty */
typedef struct { int index, emit_c; char *path; int failed; u64 budget; } GenFile;
static GenFile *gen_files;
static int gen_files_n, gen_file_next;
/* the functions to generate, largest first: each worker takes the next one when it is free, so which
   object gets a function varies from run to run when there are several */
static u32 *fn_queue, fn_queue_n, fn_next;
static pmr_mutex fn_next_lock = PMR_MUTEX_INIT;
static u32 next_fn(void) {
	pmr_mutex_lock(&fn_next_lock);
	u32 d = fn_next < fn_queue_n ? fn_queue[fn_next++] : NONE;
	pmr_mutex_unlock(&fn_next_lock);
	return d;
}
static u32 fn_weight(u32 d) { return fn_nodes && fn_nodes[d] ? fn_nodes[d] : 1; }

/* the module part of the object symbols: its name with every other character as _ */
static char sym_ch(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? c : '_'; }
/* per module: 1 when another module's symbols would start the same (std/utf8 and ui/utf8) */
static u8 *mod_sym_dup;
static int cmp_sym_mod(const void *a, const void *b) {
	const char *x = str_of(mods.v[*(const u32 *)a].name), *y = str_of(mods.v[*(const u32 *)b].name);
	for (;; x++, y++) {
		char cx = *x ? sym_ch(*x) : 0, cy = *y ? sym_ch(*y) : 0;
		if (cx != cy) return cx < cy ? -1 : 1;
		if (!cx) return 0;
	}
}
static void find_sym_dups(void) {
	mod_sym_dup = xcalloc(mods.n + 1);
	u32 *units = xcalloc(sizeof(u32) * (mods.n + 1)), n = 0;
	for (u32 m = 0; m < mods.n; m++) if (mods.v[m].unit == m) units[n++] = m;
	qsort(units, n, sizeof *units, cmp_sym_mod);
	for (u32 i = 0; i + 1 < n; i++) if (!cmp_sym_mod(&units[i], &units[i + 1])) mod_sym_dup[units[i]] = mod_sym_dup[units[i + 1]] = 1;
	free(units);
}

/* the object symbol of a function or static: p_<module>_<name>, plus the decl for a generic's instance;
   a module whose name another one shares adds its index: p_<module><index>_<name>.
   The whole name, however long: b grows to hold it, with room left for a caller's ".ready" */
typedef struct { char *v; size_t cap; } SymBuf;
static char *sym_name(u32 d, SymBuf *b) {
	Decl *dd = &decls.v[d];
	const char *mod = str_of(mods.v[dd->mod].name), *nm = str_of(dd->name);
	size_t ml = strlen(mod), nl = strlen(nm), need = ml + nl + 48;
	if (need > b->cap) { b->cap = need < 512 ? 512 : need * 2; b->v = xrealloc(b->v, b->cap); }
	char *q = b->v;
	*q++ = 'p'; *q++ = '_';
	for (size_t i = 0; i < ml; i++) *q++ = sym_ch(mod[i]);
	if (mod_sym_dup[dd->mod]) q += sprintf(q, "%u", dd->mod);
	*q++ = '_';
	/* an instance or a shared name (a module has one per type): the decl index keeps the symbol unique */
	int numbered = dd->kind == D_FN && ((dd->flags & DF_INSTANCE) || dd->shared);
	/* fn Point.zero is p_mod_Point__zero: a symbol has no dots, and a fn name never starts with a capital */
	const char *dot = strchr(nm, '.');
	if (dot) {
		memcpy(q, nm, (size_t)(dot - nm)); q += dot - nm;
		*q++ = '_'; *q++ = '_';
		nl -= (size_t)(dot + 1 - nm); nm = dot + 1;
	}
	memcpy(q, nm, nl); q += nl;
	if (numbered) q += sprintf(q, "_%u", d);
	*q = 0;
	return b->v;
}

static __thread SymBuf symbuf;
static __thread int file_index;
static tyg_sym *syms_new(u32 n) {
	tyg_sym *v = xrealloc(NULL, n * sizeof *v);
	memset(v, 0xff, n * sizeof *v);   /* TYG_NO_SYM */
	return v;
}
/* what file 0 defines (statics, printers, key calls, thread entries) is foreign to the other files */
static unsigned file0_flags(void) { return TYG_SYM_GLOBAL | own_vis() | (file_index == 0 ? 0 : TYG_SYM_FOREIGN); }

/* a function, extern or static, declared in this file's module the first time it is needed */
static tyg_sym decl_sym(u32 d) {
	if (dsym[d]) return (tyg_sym)(dsym[d] - 1);
	Decl *dd = &decls.v[d];
	tyg_sym sym;
	if (dd->kind == D_EXTERN) {
		Sig *s = &sigs.v[dd->aux];
		sym = tyg_symbol(out_module, s->link != NONE ? str_of(s->link) : str_of(dd->name), TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
	} else if (dd->kind == D_STATIC) sym = tyg_symbol(out_module, sym_name(d, &symbuf), file0_flags());
	else {   /* named before this file defines it, or defined by another file */
		unsigned fl = TYG_SYM_FUNC | TYG_SYM_GLOBAL | own_vis() | (gen_files_n == 1 ? 0 : TYG_SYM_FOREIGN);
		sym = tyg_symbol(out_module, sym_name(d, &symbuf), fl);
		/* A different file may only take its address, then call it via a generic *fn. */
		if (param_noalias && param_noalias[d]) tyg_symbol_prototype(out_module, sym, sig_of(dd->aux));
	}
	dsym[d] = (u32)sym + 1;
	return sym;
}
/* a function this file defines. One named earlier keeps TYG_SYM_FOREIGN, which only changes how data is
   reached and how C output calls a function it does not define */
static tyg_sym fn_def_sym(u32 d) {
	if (!dsym[d]) dsym[d] = (u32)tyg_symbol(out_module, sym_name(d, &symbuf), TYG_SYM_FUNC | TYG_SYM_GLOBAL | own_vis()) + 1;
	return (tyg_sym)(dsym[d] - 1);
}
/* the thread entry of spawn_types[k]: pt_fn<type>, which no p_ symbol can be */
static tyg_sym thread_entry_sym(u32 k) {
	if (thsym[k] != TYG_NO_SYM) return thsym[k];
	char name[32]; snprintf(name, sizeof name, "pt_fn%u", spawn_types.v[k]);
	return thsym[k] = tyg_symbol(out_module, name, TYG_SYM_FUNC | file0_flags());
}
/* the default printer of deffmt_types[k]: pf<type> */
static tyg_sym printer_sym(u32 k) {
	if (dfsym[k] != TYG_NO_SYM) return dfsym[k];
	char name[32]; snprintf(name, sizeof name, "pf%u", deffmt_types.v[k]);
	return dfsym[k] = tyg_symbol(out_module, name, TYG_SYM_FUNC | file0_flags());
}
/* the Map key calls of key part k: keq<type> and kh<type> */
static tyg_sym key_call_sym(u32 k, int eq) {
	tyg_sym *v = eq ? kesym : khsym;
	if (v[k] != TYG_NO_SYM) return v[k];
	char name[32]; snprintf(name, sizeof name, "%s%u", eq ? "keq" : "kh", key_ops.v[3 * k]);
	return v[k] = tyg_symbol(out_module, name, TYG_SYM_FUNC | file0_flags());
}

/* file 0: a global is data in the object, laid out from its initializer: nothing runs before main */
static void define_static(u32 d) {
	Decl *dd = &decls.v[d];
	if (NF(dd->node) & F_DISCARD) return;
	if (static_dead && static_dead[d]) return;   /* a std global nothing reads */
	TypeId t = dd->type;
	u32 sz = tsize(t);
	u8 *bytes = xcalloc(sz ? sz : 1);
	ConstRelocs relocs = {0};
	if (sz && !constant_bytes_env(NA(dd->node), t, bytes, 0, &relocs, NULL, 0)) {
		fprintf(stderr, "compiler bug: static %s could not be lowered to constant data\n", str_of(dd->name));
		exit(1);
	}
	/* a NoCopy global (a Mutex, an AtomicInt) changes through a read-only pointer: it is never read-only data */
	int writable = (dd->flags & DF_MUT) || type_is_nocopy(t);
	int all_zero = relocs.n == 0;
	for (u32 i = 0; all_zero && i < sz; i++) if (bytes[i]) all_zero = 0;
	tyg_sym sym = decl_sym(d);
	if (writable && all_zero) tyg_data(out_module, sym, TYG_SECTION_BSS, NULL, sz ? sz : 1, talign(t));
	else {
		tyg_data(out_module, sym, writable ? TYG_SECTION_DATA : TYG_SECTION_RODATA, bytes, sz ? sz : 1, talign(t));
		for (u32 i = 0; i < relocs.n; i++) tyg_data_reloc(out_module, sym, relocs.v[i].offset, 8, relocs.v[i].target, 0);
	}
	free(bytes);
	free(relocs.v);
}

static void tinygen_stage_begin(void *ctx, const char *name) { (void)ctx; zone_begin(name, NULL); }
static void tinygen_stage_end(void *ctx) { (void)ctx; zone_end(); }

/* No file-local storage is allocated until tinygen accepts the target. */
static int gen_file_begin(const GenFile *file) {
	tyg_target tg = tyg_host_target();
	if (gen_arch >= 0) { tg.arch = (tyg_arch)gen_arch; tg.os = (tyg_os)gen_os; }
	tg.debug_info = gen_dwarf ? TYG_DEBUG_DWARF : TYG_DEBUG_DEFAULT;
	if (file->emit_c) tg.output = TYG_OUTPUT_C;
	gen_c = file->emit_c;
	out_module = tyg_module_new(tg, shown_path(0));
	if (!out_module) return 0;
	if (zones_on) tyg_module_trace(out_module, tinygen_stage_begin, tinygen_stage_end, NULL);
	ss_syms[0] = TYG_NO_SYM;
	literal_serial = 0;
	file_index = file->index;
	u32 dcap = decls.n + 1;
	dstore = xcalloc(dcap * sizeof *dstore);
	dsym = xcalloc(dcap * sizeof *dsym);
	thsym = syms_new(spawn_types.n + 1);
	dfsym = syms_new(deffmt_types.n + 1);
	kesym = syms_new(key_ops.n / 3 + 1); khsym = syms_new(key_ops.n / 3 + 1);
	sigcache = xcalloc((sigs.n + 1) * sizeof *sigcache);
	tgc = xcalloc((types.n + 1) * sizeof *tgc);
	mod_file = xrealloc(NULL, (mods.n + 1) * sizeof *mod_file);
	memset(mod_file, 0xff, (mods.n + 1) * sizeof *mod_file);
	mod_path = xrealloc(NULL, (mods.n + 1) * sizeof *mod_path);
	memset(mod_path, 0xff, (mods.n + 1) * sizeof *mod_path);
	const tyg_type *ps[2] = { tyg_type_ptr(out_module), tyg_type_ptr(out_module) };
	dfsig = tyg_sig_new(out_module, tyg_type_scalar(out_module, TYG_VOID), ps, 2, 0);
	return 1;
}

static void gen_file_end(void) {
	ZONE("free module", NULL);
	/* A one-shot build may leave the module to process exit. A thread that
	   can take another file must discard all handles into this module. */
	if (gen_free_modules || gen_threads < gen_files_n) {
		tyg_module_free(out_module);
		out_module = NULL; proc = NULL; dfsig = NULL;
		free(dstore); dstore = NULL;
		free(dsym); dsym = NULL;
		free(thsym); thsym = NULL;
		free(dfsym); dfsym = NULL;
		free(kesym); kesym = NULL;
		free(khsym); khsym = NULL;
		free(sigcache); sigcache = NULL;
		free(tgc); tgc = NULL;
		free(mod_file); mod_file = NULL;
		free(embedsyms); embedsyms = NULL; embedsyms_cap = 0;
		free(deep_syms); deep_syms = NULL; deep_syms_cap = 0;
		free(key_syms); key_syms = NULL; key_syms_cap = 0;
		free(local_aliasing.v); memset(&local_aliasing, 0, sizeof local_aliasing);
		free(binds.v); memset(&binds, 0, sizeof binds);
		free(frames.v); memset(&frames, 0, sizeof frames);
		free(gloops.v); memset(&gloops, 0, sizeof gloops);
		free(if_frames.v); memset(&if_frames, 0, sizeof if_frames);
		free(rfacts.v); memset(&rfacts, 0, sizeof rfacts);
		free(branch_facts.v); memset(&branch_facts, 0, sizeof branch_facts);
	}
	/* Always release the scratch buffers and file-local text. */
	free(symbuf.v); symbuf.v = NULL; symbuf.cap = 0;
	free(rtcalls); rtcalls = NULL; rtcalls_n = rtcalls_cap = 0;
	free(strsyms); strsyms = NULL; strsyms_cap = 0;
	free(mod_path); mod_path = NULL;
	own_texts_free();
	ZONE_END();
}

static void gen_worker(GenFile *file) {
	ZONE("codegen worker", file->path);
	if (!gen_file_begin(file)) {
		fprintf(stderr, "tinygen: unsupported target\n");
		file->failed = 1;
		ZONE_END();
		return;
	}
	if (file->index == 0) {   /* first, while the others take the largest functions */
		ZONE("define statics", NULL);
		for (u32 d = 0; d < decls.n; d++) if (decls.v[d].kind == D_STATIC) define_static(d);
		ZONE_END();
		ZONE("gen default printers", NULL);
		for (u32 k = 0; k < deffmt_types.n; k++) if (!deffmt_live || deffmt_live[k]) gen_deffmt(k);
		ZONE_END();
		for (u32 k = 0; k < key_ops.n / 3; k++) { gen_key_call(k, 1); gen_key_call(k, 0); }
		ZONE("gen thread entries", NULL);
		for (u32 k = 0; k < spawn_types.n; k++) gen_thunk(k);
		ZONE_END();
		ZONE("gen exports", NULL);
		for (u32 k = 0; k < export_decls.n; k++) gen_export_thunk(export_decls.v[k]);
		ZONE_END();
		ZONE("gen entry", NULL);
		gen_trace_info();
		gen_init();
		gen_entry();
		ZONE_END();
	}
	u64 taken = 0;
	for (u32 d; (!file->budget || taken < file->budget) && (d = next_fn()) != NONE; ) {
		ZONE("gen fn", str_of(decls.v[d].name));
		gen_fn(d);
		ZONE_END();
		taken += fn_weight(d);
	}
	ZONE("write module", file->path);
	if (tyg_module_write(out_module, file->path)) {
		fprintf(stderr, "tinygen: %s\n", tyg_error(out_module));
		file->failed = 1;
	}
	ZONE_END();
	gen_file_end();
	ZONE_END();
}

/* The table the runtime prints frames from.
   Native: one record per function, "symbol\0file\0name\0": the runtime finds a frame's symbol
   in the object's symbol table, and this turns it into the module's file and the source name.
   wasm: u32 {file, name} offsets per function, then the strings; a function's id is its place
   in fn_order. */
static void build_fn_table(int shadow) {
	u32 n = fn_order.n;
	size_t cap = 16;
	for (u32 i = 0; i < n; i++) {
		Decl *dd = &decls.v[fn_order.v[i]];
		/* native: the symbol too, at most its module's name, its own and what sym_name adds */
		cap += strlen(shown_path(toks.v[dd->tok].mod)) + str_len(dd->name) + 2 + (shadow ? 8 : str_len(mods.v[dd->mod].name) + str_len(dd->name) + 48);
	}
	SymBuf sb = {0};
	trace_blob = xcalloc(cap);
	size_t at = shadow ? 8 * (size_t)n : 0;
	u32 *offs = (u32 *)trace_blob;
	for (u32 i = 0; i < n; i++) {
		u32 d = fn_order.v[i];
		Decl *dd = &decls.v[d];
		const char *path = shown_path(toks.v[dd->tok].mod);
		if (shadow) {
			offs[2 * i] = (u32)at;
		} else {
			const char *sym = sym_name(d, &sb);
			memcpy(trace_blob + at, sym, strlen(sym)); at += strlen(sym) + 1;
		}
		memcpy(trace_blob + at, path, strlen(path)); at += strlen(path) + 1;
		if (shadow) offs[2 * i + 1] = (u32)at;
		memcpy(trace_blob + at, str_of(dd->name), str_len(dd->name)); at += str_len(dd->name) + 1;
		if (shadow) fn_tid[d] = i + 1;
	}
	free(sb.v);
	trace_nfn = n; trace_blob_len = (u32)at;
}

/* largest first; functions of one size stay in fn_order's order, so the queue is the same on every run */
typedef struct { u32 index, size; } FnWork;
static int cmp_deal(const void *a, const void *b) {
	const FnWork *x = a, *y = b;
	if (x->size != y->size) return x->size < y->size ? 1 : -1;
	return x->index < y->index ? -1 : x->index > y->index;
}

/* the threads take the files in order, so one thread writes them the same way on every run */
static void *gen_file_thread(void *arg) {
	GenFile *file = arg;   /* each thread starts with its own file */
	for (;;) {
		gen_worker(file);
		if (gen_threads == gen_files_n) return NULL;
		pmr_mutex_lock(&fn_next_lock);
		int k = gen_file_next < gen_files_n ? gen_file_next++ : -1;
		pmr_mutex_unlock(&fn_next_lock);
		if (k < 0) return NULL;
		file = &gen_files[k];
	}
}

int gen_threads;   /* the threads the last gen_program ran */

/* One scan of the checked nodes, including rewritten calls, generic instances and inline bodies, marks the
   address-taken locals and (unless gen_unchecked) collects what the nonneg-int analysis needs. A projection
   through a pointer reads its value. Other projections need the base's address. */

/* A guard on a frame scalar proves its sign at entry to the then arm. A writable scalar can change again,
   so only use its guard on the first set. Pairs (set, guarded decl) go to `guards`: the decl's
   DF_ADDR_TAKEN is only final after the scan, so it is checked there. */
static void mark_nonneg_increments(u32 n, VecU32 *guards) {
	u32 cond = NA(n);
	if (cond == NONE || NK(cond) != N_BIN || (NX(cond) != T_GT && NX(cond) != T_GE) ||
			(NF(cond) & F_DUMP) || (node_cfl[cond] & (C_FOLD | C_CONV | C_CAPTURE | C_OPTCMP)) ||
			(node_cfl[n] & (C_IF_THEN | C_IF_ELSE))) return;
	u32 a = NA(cond), b = NB(cond);
	if (!range_plain(a) || NK(a) != N_IDENT) return;
	u32 d = node_ref[a];
	i64 lower;
	if (d >= decls.n || (decls.v[d].kind != D_LOCAL && decls.v[d].kind != D_PARAM) ||
			decls.v[d].type != TYPE_INT ||
			!integer_constant(b, &lower) || lower < 0 || vtype(b) != TYPE_INT) return;
	u32 arm = extra.v[NB(n)];
	u32 count = NK(arm) == N_BLOCK ? NB(arm) : 1;
	if (!(decls.v[d].flags & DF_RO) && count > 1) count = 1;
	for (u32 j = 0; j < count; j++) {
		u32 stmt = NK(arm) == N_BLOCK ? extra.v[NA(arm) + j] : arm;
		if (NK(stmt) != N_SET || NX(stmt) != T_PLUSEQ) continue;
		u32 rhs = NB(stmt);
		if (range_plain(rhs) && NK(rhs) == N_IDENT && node_ref[rhs] == d) {
			vpush(*guards, stmt);
			vpush(*guards, d);
		}
	}
}

/* is set `stmt` guarded by a decl that stayed unaliased */
static int set_guarded(const VecU32 *guards, u32 stmt) {
	for (u32 i = 0; i < guards->n; i += 2)
		if (guards->v[i] == stmt && !(decls.v[guards->v[i + 1]].flags & DF_ADDR_TAKEN)) return 1;
	return 0;
}

static void mark_address_taken(void) {
	int nonneg = !gen_unchecked;
	VecU32 guards = {0}, cands = {0}, int_sets = {0};   /* guarded sets; nonneg candidates; sets of mutable int locals */
	if (nonneg) nonneg_local = xcalloc(decls.n + 1);
	/* Most nodes are plain reads or have no place to inspect. Filter them before the
	   switch; an identifier or mark matters only with a dump or a checker flag. */
	static const u8 inspect[N_COUNT] = {
		[N_FIELDX] = 1, [N_INDEX] = 1, [N_ADDR] = 1, [N_SET] = 1, [N_MATCH] = 1,
		[N_IFAS] = 1, [N_IS] = 1, [N_IFLET] = 1, [N_IF] = 1, [N_LET] = 1
	};
	for (u32 n = 0; n < nodes.n; n++) {
		if (!(inspect[NK(n)] | (NF(n) & F_DUMP) | (node_cfl[n] & (C_ADDR | C_CAPTURE | C_NARROW)))) continue;
		u32 place;
		switch (NK(n)) {
		case N_IDENT: case N_QUAL: place = n; break;
		case N_MARK:
			if (!(NF(n) & F_DUMP) && !(node_cfl[n] & (C_ADDR | C_CAPTURE))) continue;
			place = NA(n); break;
		case N_FIELDX:
			if (node_cfl[n] & C_AUTODEREF) continue;
			place = NA(n); break;
		case N_INDEX:
			place = NA(n);
			if (place != NONE && node_type[place] != NONE && TK(node_type[place]) == TY_PTR) continue;
			break;
		case N_ADDR: case N_SET:
		case N_MATCH: case N_IFAS: place = NA(n); break;
		case N_IS: place = NB(n); break;
		case N_IFLET: place = extra.v[NA(n)]; break;  /* gen_iflet reads the tag through its address */
		case N_IF:
			if (nonneg) mark_nonneg_increments(n, &guards);
			continue;
		case N_LET: {
			u32 d = node_ref[n];
			/* DF_ADDR_TAKEN may still come from a later node: the candidates are filtered after the scan */
			if (nonneg && d < decls.n && decls.v[d].kind == D_LOCAL && decls.v[d].type == TYPE_INT &&
					(decls.v[d].flags & DF_MUT) && expr_is_nonneg(NA(n))) {
				nonneg_local[d] = 1;
				vpush(cands, d);
			}
			continue;
		}
		default: continue;
		}
		while (place != NONE && NK(place) == N_MARK) place = NA(place);
		if (place == NONE || (NK(place) != N_IDENT && NK(place) != N_QUAL)) continue;
		u32 d = node_ref[place];
		/* A mutable binding already has a slot. Direct assignment creates no alias. */
		if (NK(n) == N_SET && d < decls.n && (decls.v[d].flags & DF_MUT)) {
			if (nonneg && decls.v[d].kind == D_LOCAL && decls.v[d].type == TYPE_INT) vpush(int_sets, n);
			continue;
		}
		if (d < decls.n && (decls.v[d].kind == D_LOCAL || decls.v[d].kind == D_PARAM))
			decls.v[d].flags |= DF_ADDR_TAKEN;
	}
	if (nonneg) {
		for (u32 i = 0; i < cands.n; i++)
			if (decls.v[cands.v[i]].flags & DF_ADDR_TAKEN) nonneg_local[cands.v[i]] = 0;
		/* The flat checked-node table also covers sets in default arguments and
		   block callbacks. Checked addition of nonnegative ints preserves sign. */
		for (u32 i = 0; i < int_sets.n; i++) {
			u32 n = int_sets.v[i], place = NA(n), rhs = NB(n);
			while (NK(place) == N_MARK) place = NA(place);
			u32 d = node_ref[place];
			if (!nonneg_decl(d)) continue;
			if (NX(n) == T_EQ && range_plain(rhs) && NK(rhs) == N_IDENT && node_ref[rhs] == d) continue;
			if ((NX(n) == T_EQ || NX(n) == T_PLUSEQ) && (expr_is_nonneg(rhs) || set_guarded(&guards, n))) continue;
			nonneg_local[d] = 0;
		}
	}
	free(guards.v); free(cands.v); free(int_sets.v);
}

/* Writes the program as objects (or C files) base.0.o, base.1.o, ...; their paths go into `objs`.
   `threads` caps the threads (0: by program size); one_file writes a single file. */
int gen_program(const char *base, int emit_c, int threads, int one_file, StrList *objs) {
	/* everything the workers read is settled first: layouts, line tables */
	ZONE("lay out types", NULL);
	for (u32 t = 0; t < types.n; t++) type_layout(t, NONE);
	ZONE_END();
	ZONE("name symbols", NULL);
	find_sym_dups();
	prepare_line_starts();
	ZONE_END();
	ZONE("prune unreached functions", NULL);
	if (!getenv("POMAR_KEEP_ALL")) prune_fns();
	else { free(deffmt_live); deffmt_live = NULL; }
	ZONE_END();
	if (emit_c && gen_release) {
		ZONE("infer function effects", NULL);
		infer_fn_effects();
		ZONE_END();
		assert(fn_effects && param_ro && param_noalias && param_deref_only);
	} else {
		assert(!fn_effects && !param_ro && !param_noalias && !param_deref_only);
	}
	ZONE("mark address-taken locals", NULL);
	mark_address_taken();
	ZONE_END();
	/* a function's size is its nodes; POMAR_KEEP_ALL leaves them uncounted */
	u64 work = 0;
	FnWork *order = xcalloc(sizeof *order * (fn_order.n + 1));
	for (u32 i = 0; i < fn_order.n; i++) {
		order[i].index = i;
		order[i].size = fn_weight(fn_order.v[i]);
		work += order[i].size;
	}
	/* nodes per worker, measured: tinygen splits evenly and a worker's fixed cost (its module, the linker
	   reads one more object) stays small down to ~3k nodes. At most one per CPU, and 16: on 12 cores with
	   SMT, 20 and 24 workers build no faster than 16; 12 take 2 ms longer on a 100 ms build, with 13% less CPU */
	int count = threads;
	if (count <= 0) {
		count = (int)(work / (emit_c ? 4000 : 3000)) + 1;
		if (count > 16) count = 16;
		if (count > 1) { int cpus = pmr_cpus(); if (count > cpus) count = cpus; }
	}
	/* C files stay ~4k nodes whatever the threads: a C compiler's memory grows with its file, and the
	   files compile a few at a time. At least one per thread; objects are one per thread */
	int files = count;
	if (emit_c && (int)(work / 4000) + 1 > files) files = (int)(work / 4000) + 1;
	if (one_file) files = 1;
	if (files > GEN_MAX_FILES) files = GEN_MAX_FILES;
	if ((u32)files > fn_order.n) files = fn_order.n ? (int)fn_order.n : 1;
	if (count > files) count = files;
	if (gen_shadow) fn_tid = xcalloc((decls.n + 1) * sizeof *fn_tid);
	trace_nfn = 0;
	ZONE("build the frame name table", NULL);
	if (gen_trace) build_fn_table(gen_shadow);
	ZONE_END();
	ZONE("queue functions", NULL);
	GenFile *outputs = xcalloc(sizeof *outputs * (size_t)files);
	for (int k = 0; k < files; k++) {
		outputs[k].index = k; outputs[k].emit_c = emit_c;
		outputs[k].path = xfmt("%s.%d.%s", base, k, emit_c ? "c" : "o");
		/* Any C file may finish first. Together their budgets exceed the queued work. */
		if (emit_c) outputs[k].budget = work / (u64)files + 1;
	}
	qsort(order, fn_order.n, sizeof *order, cmp_deal);
	fn_queue = xrealloc(NULL, sizeof(u32) * (fn_order.n + 1));
	for (u32 i = 0; i < fn_order.n; i++) fn_queue[i] = fn_order.v[order[i].index];
	fn_queue_n = fn_order.n; fn_next = 0;
	free(order);
	ZONE_END();
	zone_count("functions generated", fn_order.n);
	zone_count("codegen workers", (u64)count);
	zone_count("generated files", (u64)files);
	gen_nstr = intern_count();
	gen_files = outputs; gen_files_n = files; gen_file_next = count;
	gen_threads = count;
	if (count == 1) gen_file_thread(outputs);
	else {
		pmr_thread *th = xcalloc(sizeof *th * (size_t)count);
		int started = 0;
		for (; started < count; started++) {
			int err = pmr_thread_start(&th[started], gen_file_thread, &outputs[started]);
			if (err) { fprintf(stderr, "pomar: could not start a code generation thread: %s\n", strerror(err)); break; }
		}
		/* A thread not joined may still write what is freed below and its zone list. _Exit, not fatal:
		   exit's handlers (zones_finish) would read those lists while it runs */
		for (int k = 0; k < started; k++)
			if (pmr_thread_join(th[k])) {
				fputs("pomar: could not wait for a code generation thread\n", stderr);
				fflush(stderr);
				_Exit(1);
			}
		for (int k = started; k < count; k++) outputs[k].failed = 1;   /* no thread wrote it: nothing links */
		free(th);
	}
	gen_files = NULL;
	int failed = 0;
	for (int k = 0; k < files; k++) {
		failed |= outputs[k].failed;
		vpush(*objs, outputs[k].path);
	}
	free(outputs);
	free(fn_queue); fn_queue = NULL;
	free_fn_effects();
	free(nonneg_local); nonneg_local = NULL;
	if (gen_free_modules) { free(fn_tid); fn_tid = NULL; free(trace_blob); trace_blob = NULL; }
	return failed;
}
