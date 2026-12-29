// vendor/gl under wasm: the GL calls WebGL2 has, as env imports named pomar_glFoo (the link names
// vendor/gl.pmr uses) and glFoo, on the WebGL2 context of h.canvas. vendor/gl/loader.c lists them; the core
// calls WebGL2 lacks are stubs there that call pmr_gl_unavailable.
//
// GL names objects with integers and WebGL with JS objects, so every object kind has a table here:
// the integer is the index, 0 is none. Uniform locations get one table, -1 is none.
//
// Pointers are wasm32 addresses. An array of pointers (glShaderSource's strings) is pomarlang's,
// whose pointer slots are 8 bytes wide.

const PRECISION = 'precision highp float; precision highp int; precision highp sampler2D; precision highp samplerCube; ' +
	'precision highp sampler3D; precision highp sampler2DArray; precision highp sampler2DShadow; precision highp samplerCubeShadow; ' +
	'precision highp sampler2DArrayShadow; precision highp isampler2D; precision highp isampler3D; precision highp isamplerCube; ' +
	'precision highp isampler2DArray; precision highp usampler2D; precision highp usampler3D; precision highp usamplerCube; ' +
	'precision highp usampler2DArray;';

// Desktop GLSL (#version 130 and up) as GLSL ES 3.00, keeping its line numbers for error logs.
export function glslES(src) {
	const lines = src.split('\n');
	const v = lines.findIndex((l) => l.trim() !== '' && !l.trim().startsWith('//'));
	const m = v >= 0 && /^\s*#version\s+(\d+)\s*(\w*)/.exec(lines[v]);
	if (!m || m[2] === 'es' || Number(m[1]) < 130) return src;
	let at = v + 1;
	while (at < lines.length && /^\s*(#extension\b.*)?$/.test(lines[at])) at++;
	lines.splice(at, 0, PRECISION, `#line ${at + 1}`);
	if (v === 0) { lines[0] = '#version 300 es'; return lines.join('\n'); }
	lines[v] = '';
	return '#version 300 es\n' + lines.join('\n');
}

// GL pixel type -> the typed array WebGL wants for it
const PIXEL_ARRAY = {
	0x1400: Int8Array, 0x1401: Uint8Array, 0x1402: Int16Array, 0x1403: Uint16Array, 0x1404: Int32Array,
	0x1405: Uint32Array, 0x1406: Float32Array, 0x140B: Uint16Array, 0x8033: Uint16Array, 0x8034: Uint16Array,
	0x8363: Uint16Array, 0x8368: Uint32Array, 0x8C3B: Uint32Array, 0x8C3E: Uint32Array, 0x84FA: Uint32Array,
};
const MATRIX = { '2': 4, '3': 9, '4': 16, '2x3': 6, '3x2': 6, '2x4': 8, '4x2': 8, '3x4': 12, '4x3': 12 };
const enc = new TextEncoder();

class Table {
	constructor(ids) { this.ids = ids; this.objs = [null]; this.free = []; }
	add(o) {
		if (!o) return 0;
		const i = this.free.length ? this.free.pop() : this.objs.length;
		this.objs[i] = o;
		this.ids.set(o, i);
		return i;
	}
	get(i) { return (i > 0 && this.objs[i]) || null; }
	del(i) {
		const o = this.get(i);
		if (o) { this.objs[i] = null; this.free.push(i); }
		return o;
	}
}

export default function (h) {
	let gl = null;
	// The canvas's context, or null when there is no canvas or no WebGL2.
	function open() {
		// Single-sampled, as a desktop window's framebuffer is: WebGL2 cannot blit into a multisampled one.
		if (!gl && h.canvas) gl = h.canvas.getContext('webgl2', { stencil: true, antialias: false });
		return gl;
	}
	function ctx() {
		if (gl) return gl;
		if (!h.canvas) throw new Error('vendor/gl: no canvas to draw on, WebGL2 needs the page\'s canvas');
		open();
		if (!gl) throw new Error('vendor/gl: no WebGL2 context (the browser lacks WebGL2, or the canvas has another context)');
		return gl;
	}

	const ids = new WeakMap();   // WebGL object -> its integer, for the queries that return objects
	const buffers = new Table(ids), textures = new Table(ids), programs = new Table(ids), shaders = new Table(ids);
	const vaos = new Table(ids), framebuffers = new Table(ids), renderbuffers = new Table(ids), queries = new Table(ids);
	const samplers = new Table(ids), feedbacks = new Table(ids), syncs = new Table(ids), locs = new Table(ids);
	const progLocs = new Map();       // program -> Map(uniform name -> location), so a per-frame lookup costs no new handle
	const sources = new Map();        // shader -> the source as given, before glslES
	let packBuffer = 0, unpackBuffer = 0, packAlign = 4;

	const u8 = () => h.u8();
	const dv = () => h.dv();
	const ptr = (p) => p >>> 0;
	const cstr = (p) => { const m = u8(); const a = ptr(p); let e = a; while (m[e]) e++; return h.str(a, e - a); };
	const ptrAt = (p, i) => dv().getUint32(ptr(p) + 8 * i, true);
	const i32At = (p, i) => dv().getInt32(ptr(p) + 4 * i, true);
	const u32s = (n, p) => { const a = []; for (let i = 0; i < n; i++) a.push(dv().getUint32(ptr(p) + 4 * i, true)); return a; };
	function view(T, p, n) {
		const a = ptr(p), buf = h.memory().buffer;
		return a % T.BYTES_PER_ELEMENT ? new T(buf.slice(a, a + n * T.BYTES_PER_ELEMENT)) : new T(buf, a, n);
	}
	// pixel data in wasm memory as WebGL2's (view, element offset) pair
	function pixels(fn, type, p) {
		const T = PIXEL_ARRAY[type] || Uint8Array;
		const a = ptr(p);
		if (a % T.BYTES_PER_ELEMENT) throw new Error(`${fn}: pixel data at ${a} is not aligned to its type`);
		return [new T(h.memory().buffer), a / T.BYTES_PER_ELEMENT];
	}

	// Writes a query result: kind i (i32), u (u32), f (f32), b (u8), l (i64). Objects become their integer.
	function put(kind, p, v, max = Infinity) {
		if (!p) return 0;
		const list = ArrayBuffer.isView(v) || Array.isArray(v) ? v : [v];
		const d = dv(), a = ptr(p), n = Math.min(list.length, max);
		for (let i = 0; i < n; i++) {
			let x = list[i];
			if (x === null || x === undefined) x = 0;
			else if (typeof x === 'boolean') x = x ? 1 : 0;
			else if (typeof x === 'object') x = ids.get(x) || 0;
			else if (typeof x === 'string') throw new Error('vendor/gl: a string query through a number getter');
			if (kind === 'i') d.setInt32(a + 4 * i, Number(x), true);
			else if (kind === 'u') d.setUint32(a + 4 * i, Number(x), true);
			else if (kind === 'f') d.setFloat32(a + 4 * i, Number(x), true);
			else if (kind === 'b') d.setUint8(a + i, x ? 1 : 0);
			else d.setBigInt64(a + 8 * i, BigInt(Math.trunc(Number(x))), true);
		}
		return n;
	}
	// GL's string out-parameters: at most cap-1 bytes and a nul, the length without it in *len
	function putStr(s, cap, lenp, buf) {
		const b = enc.encode(s || '');
		const n = cap > 0 ? Math.min(b.length, cap - 1) : 0;
		if (cap > 0 && buf) { u8().set(b.subarray(0, n), ptr(buf)); u8()[ptr(buf) + n] = 0; }
		if (lenp) dv().setInt32(ptr(lenp), n, true);
	}
	const strLen = (s) => (s ? enc.encode(s).length + 1 : 0);

	// pnames WebGL2 does not take, answered as GLES 3.0 would
	function param(pname) {
		if (pname === 0x821B) return 3;   // MAJOR_VERSION
		if (pname === 0x821C) return 0;   // MINOR_VERSION
		if (pname === 0x821D) return (ctx().getSupportedExtensions() || []).length;   // NUM_EXTENSIONS
		return ctx().getParameter(pname);
	}

	function shaderParam(s, pname) {
		const g = ctx(), sh = shaders.get(s);
		if (pname === 0x8B84) return strLen(g.getShaderInfoLog(sh));   // INFO_LOG_LENGTH
		if (pname === 0x8B88) return strLen(sources.get(s));           // SHADER_SOURCE_LENGTH
		return g.getShaderParameter(sh, pname);
	}
	function programParam(p, pname) {
		const g = ctx(), pr = programs.get(p);
		const longest = (count, info) => {
			let n = 0;
			for (let i = 0; i < g.getProgramParameter(pr, count); i++) n = Math.max(n, strLen(info(i)?.name));
			return n;
		};
		switch (pname) {
		case 0x8B84: return strLen(g.getProgramInfoLog(pr));   // INFO_LOG_LENGTH
		case 0x8B87: return longest(0x8B86, (i) => g.getActiveUniform(pr, i));   // ACTIVE_UNIFORM_MAX_LENGTH
		case 0x8B8A: return longest(0x8B89, (i) => g.getActiveAttrib(pr, i));    // ACTIVE_ATTRIBUTE_MAX_LENGTH
		case 0x8C76: return longest(0x8C83, (i) => g.getTransformFeedbackVarying(pr, i));
		case 0x8A35: return longest(0x8A36, (i) => ({ name: g.getActiveUniformBlockName(pr, i) }));
		}
		return g.getProgramParameter(pr, pname);
	}
	function active(info, bufSize, lenp, sizep, typep, name) {
		if (!info) return;
		put('i', sizep, info.size);
		put('u', typep, info.type);
		putStr(info.name, bufSize, lenp, name);
	}
	function gen(table, make) { return (n, out) => { for (let i = 0; i < n; i++) put('u', out + 4 * i, table.add(make())); }; }
	function del(table, drop) { return (n, p) => { for (let i = 0; i < n; i++) { const o = table.del(i32At(p, i)); if (o) drop(o); } }; }
	const L = (loc) => locs.get(loc);
	function readRGB(x, y, w, hgt, out) {
		// WebGL2 reads RGBA; RGB rows are packed here, PACK_ALIGNMENT honoured
		const tmp = new Uint8Array(w * hgt * 4);
		ctx().readPixels(x, y, w, hgt, 0x1908, 0x1401, tmp);
		const stride = Math.ceil((w * 3) / packAlign) * packAlign, m = u8(), a = ptr(out);
		for (let r = 0; r < hgt; r++) for (let c = 0; c < w; c++) {
			const s = (r * w + c) * 4, d = a + r * stride + c * 3;
			m[d] = tmp[s]; m[d + 1] = tmp[s + 1]; m[d + 2] = tmp[s + 2];
		}
	}

	const G = {
		// state
		glCullFace: (m) => ctx().cullFace(m),
		glFrontFace: (m) => ctx().frontFace(m),
		glHint: (t, m) => ctx().hint(t, m),
		glLineWidth: (w) => ctx().lineWidth(w),
		glScissor: (x, y, w, hgt) => ctx().scissor(x, y, w, hgt),
		glViewport: (x, y, w, hgt) => ctx().viewport(x, y, w, hgt),
		glClear: (mask) => ctx().clear(mask),
		glClearColor: (r, g, b, a) => ctx().clearColor(r, g, b, a),
		glClearStencil: (s) => ctx().clearStencil(s),
		glClearDepth: (d) => ctx().clearDepth(d),
		glClearDepthf: (d) => ctx().clearDepth(d),
		glDepthRange: (n, f) => ctx().depthRange(n, f),
		glDepthRangef: (n, f) => ctx().depthRange(n, f),
		glStencilMask: (m) => ctx().stencilMask(m >>> 0),
		glStencilMaskSeparate: (face, m) => ctx().stencilMaskSeparate(face, m >>> 0),
		glStencilFunc: (f, ref, m) => ctx().stencilFunc(f, ref, m >>> 0),
		glStencilFuncSeparate: (face, f, ref, m) => ctx().stencilFuncSeparate(face, f, ref, m >>> 0),
		glStencilOp: (a, b, c) => ctx().stencilOp(a, b, c),
		glStencilOpSeparate: (face, a, b, c) => ctx().stencilOpSeparate(face, a, b, c),
		glColorMask: (r, g, b, a) => ctx().colorMask(!!r, !!g, !!b, !!a),
		glDepthMask: (on) => ctx().depthMask(!!on),
		glDepthFunc: (f) => ctx().depthFunc(f),
		glEnable: (cap) => ctx().enable(cap),
		glDisable: (cap) => ctx().disable(cap),
		glIsEnabled: (cap) => (ctx().isEnabled(cap) ? 1 : 0),
		glFinish: () => ctx().finish(),
		glFlush: () => ctx().flush(),
		glBlendFunc: (s, d) => ctx().blendFunc(s, d),
		glBlendFuncSeparate: (sr, dr, sa, da) => ctx().blendFuncSeparate(sr, dr, sa, da),
		glBlendColor: (r, g, b, a) => ctx().blendColor(r, g, b, a),
		glBlendEquation: (m) => ctx().blendEquation(m),
		glBlendEquationSeparate: (m, a) => ctx().blendEquationSeparate(m, a),
		glPolygonOffset: (f, u) => ctx().polygonOffset(f, u),
		glSampleCoverage: (v, inv) => ctx().sampleCoverage(v, !!inv),
		glPixelStorei: (name, v) => { if (name === 0x0D05) packAlign = v; ctx().pixelStorei(name, v); },
		glGetError: () => ctx().getError(),
		glGetBooleanv: (pname, out) => put('b', out, param(pname)),
		glGetIntegerv: (pname, out) => put('i', out, param(pname)),
		glGetFloatv: (pname, out) => put('f', out, param(pname)),
		glGetInteger64v: (pname, out) => put('l', out, param(pname)),
		glGetIntegeri_v: (t, i, out) => put('i', out, ctx().getIndexedParameter(t, i)),
		glGetInteger64i_v: (t, i, out) => put('l', out, ctx().getIndexedParameter(t, i)),
		glGetInternalformativ: (t, f, pname, n, out) => put('i', out, ctx().getInternalformatParameter(t, f, pname), n),
		glGetShaderPrecisionFormat: (stage, prec, range, out) => {
			const f = ctx().getShaderPrecisionFormat(stage, prec);
			put('i', range, f ? [f.rangeMin, f.rangeMax] : [0, 0]);
			put('i', out, f ? f.precision : 0);
		},

		// buffers
		glGenBuffers: gen(buffers, () => ctx().createBuffer()),
		glDeleteBuffers: (n, p) => {
			for (let i = 0; i < n; i++) {
				const id = i32At(p, i);
				if (id === packBuffer) packBuffer = 0;
				if (id === unpackBuffer) unpackBuffer = 0;
				const o = buffers.del(id);
				if (o) ctx().deleteBuffer(o);
			}
		},
		glIsBuffer: (b) => (ctx().isBuffer(buffers.get(b)) ? 1 : 0),
		glBindBuffer: (t, b) => {
			if (t === 0x88EB) packBuffer = b;
			if (t === 0x88EC) unpackBuffer = b;
			ctx().bindBuffer(t, buffers.get(b));
		},
		glBindBufferBase: (t, i, b) => ctx().bindBufferBase(t, i, buffers.get(b)),
		glBindBufferRange: (t, i, b, off, size) => ctx().bindBufferRange(t, i, buffers.get(b), Number(off), Number(size)),
		glBufferData: (t, size, data, usage) => {
			if (data) ctx().bufferData(t, u8(), usage, ptr(data), Number(size));
			else ctx().bufferData(t, Number(size), usage);
		},
		glBufferSubData: (t, off, size, data) => ctx().bufferSubData(t, Number(off), u8(), ptr(data), Number(size)),
		glGetBufferSubData: (t, off, size, data) => ctx().getBufferSubData(t, Number(off), u8(), ptr(data), Number(size)),
		glCopyBufferSubData: (r, w, ro, wo, size) => ctx().copyBufferSubData(r, w, Number(ro), Number(wo), Number(size)),
		glGetBufferParameteriv: (t, pname, out) => put('i', out, ctx().getBufferParameter(t, pname)),
		glGetBufferParameteri64v: (t, pname, out) => put('l', out, ctx().getBufferParameter(t, pname)),

		// vertex arrays and attributes
		glGenVertexArrays: gen(vaos, () => ctx().createVertexArray()),
		glDeleteVertexArrays: del(vaos, (o) => ctx().deleteVertexArray(o)),
		glIsVertexArray: (v) => (ctx().isVertexArray(vaos.get(v)) ? 1 : 0),
		glBindVertexArray: (v) => ctx().bindVertexArray(vaos.get(v)),
		glVertexAttribPointer: (i, size, type, norm, stride, off) => ctx().vertexAttribPointer(i, size, type, !!norm, stride, ptr(off)),
		glVertexAttribIPointer: (i, size, type, stride, off) => ctx().vertexAttribIPointer(i, size, type, stride, ptr(off)),
		glEnableVertexAttribArray: (i) => ctx().enableVertexAttribArray(i),
		glDisableVertexAttribArray: (i) => ctx().disableVertexAttribArray(i),
		glVertexAttribDivisor: (i, d) => ctx().vertexAttribDivisor(i, d),
		glVertexAttrib1f: (i, x) => ctx().vertexAttrib1f(i, x),
		glVertexAttrib2f: (i, x, y) => ctx().vertexAttrib2f(i, x, y),
		glVertexAttrib3f: (i, x, y, z) => ctx().vertexAttrib3f(i, x, y, z),
		glVertexAttrib4f: (i, x, y, z, w) => ctx().vertexAttrib4f(i, x, y, z, w),
		glVertexAttrib1fv: (i, p) => ctx().vertexAttrib1fv(i, view(Float32Array, p, 1)),
		glVertexAttrib2fv: (i, p) => ctx().vertexAttrib2fv(i, view(Float32Array, p, 2)),
		glVertexAttrib3fv: (i, p) => ctx().vertexAttrib3fv(i, view(Float32Array, p, 3)),
		glVertexAttrib4fv: (i, p) => ctx().vertexAttrib4fv(i, view(Float32Array, p, 4)),
		glVertexAttribI4i: (i, x, y, z, w) => ctx().vertexAttribI4i(i, x, y, z, w),
		glVertexAttribI4ui: (i, x, y, z, w) => ctx().vertexAttribI4ui(i, x >>> 0, y >>> 0, z >>> 0, w >>> 0),
		glVertexAttribI4iv: (i, p) => ctx().vertexAttribI4iv(i, view(Int32Array, p, 4)),
		glVertexAttribI4uiv: (i, p) => ctx().vertexAttribI4uiv(i, view(Uint32Array, p, 4)),
		glGetVertexAttribfv: (i, pname, out) => put('f', out, ctx().getVertexAttrib(i, pname)),
		glGetVertexAttribiv: (i, pname, out) => put('i', out, ctx().getVertexAttrib(i, pname)),
		glGetVertexAttribIiv: (i, pname, out) => put('i', out, ctx().getVertexAttrib(i, pname)),
		glGetVertexAttribIuiv: (i, pname, out) => put('u', out, ctx().getVertexAttrib(i, pname)),
		glGetVertexAttribPointerv: (i, pname, out) => {
			// one pomarlang pointer slot: the offset, high half 0
			dv().setUint32(ptr(out), ctx().getVertexAttribOffset(i, pname), true);
			dv().setUint32(ptr(out) + 4, 0, true);
		},

		// drawing
		glDrawArrays: (m, first, n) => ctx().drawArrays(m, first, n),
		glDrawElements: (m, n, type, off) => ctx().drawElements(m, n, type, ptr(off)),
		glDrawRangeElements: (m, s, e, n, type, off) => ctx().drawRangeElements(m, s, e, n, type, ptr(off)),
		glDrawArraysInstanced: (m, first, n, k) => ctx().drawArraysInstanced(m, first, n, k),
		glDrawElementsInstanced: (m, n, type, off, k) => ctx().drawElementsInstanced(m, n, type, ptr(off), k),
		glDrawBuffers: (n, p) => ctx().drawBuffers(u32s(n, p)),
		glReadBuffer: (b) => ctx().readBuffer(b),
		glClearBufferfv: (b, i, p) => ctx().clearBufferfv(b, i, view(Float32Array, p, b === 0x1800 ? 4 : 1)),
		glClearBufferiv: (b, i, p) => ctx().clearBufferiv(b, i, view(Int32Array, p, b === 0x1800 ? 4 : 1)),
		glClearBufferuiv: (b, i, p) => ctx().clearBufferuiv(b, i, view(Uint32Array, p, b === 0x1800 ? 4 : 1)),
		glClearBufferfi: (b, i, d, s) => ctx().clearBufferfi(b, i, d, s),
		glReadPixels: (x, y, w, hgt, format, type, out) => {
			if (packBuffer) ctx().readPixels(x, y, w, hgt, format, type, ptr(out));
			else if (format === 0x1907 && type === 0x1401) readRGB(x, y, w, hgt, out);
			else ctx().readPixels(x, y, w, hgt, format, type, ...pixels('glReadPixels', type, out));
		},

		// shaders and programs
		glCreateShader: (type) => shaders.add(ctx().createShader(type)),
		glDeleteShader: (s) => { const o = shaders.del(s); sources.delete(s); if (o) ctx().deleteShader(o); },
		glIsShader: (s) => (ctx().isShader(shaders.get(s)) ? 1 : 0),
		glShaderSource: (s, count, strs, lens) => {
			let src = '';
			for (let i = 0; i < count; i++) {
				const p = ptrAt(strs, i), n = lens ? i32At(lens, i) : -1;
				src += n < 0 ? cstr(p) : h.str(p, n);
			}
			sources.set(s, src);
			ctx().shaderSource(shaders.get(s), glslES(src));
		},
		glGetShaderSource: (s, cap, lenp, buf) => putStr(sources.get(s), cap, lenp, buf),
		glCompileShader: (s) => ctx().compileShader(shaders.get(s)),
		glGetShaderiv: (s, pname, out) => put('i', out, shaderParam(s, pname)),
		glGetShaderInfoLog: (s, cap, lenp, buf) => putStr(ctx().getShaderInfoLog(shaders.get(s)), cap, lenp, buf),
		glCreateProgram: () => programs.add(ctx().createProgram()),
		glDeleteProgram: (p) => { const o = programs.del(p); progLocs.delete(p); if (o) ctx().deleteProgram(o); },
		glIsProgram: (p) => (ctx().isProgram(programs.get(p)) ? 1 : 0),
		glAttachShader: (p, s) => ctx().attachShader(programs.get(p), shaders.get(s)),
		glDetachShader: (p, s) => ctx().detachShader(programs.get(p), shaders.get(s)),
		glGetAttachedShaders: (p, max, countp, out) => {
			const n = put('u', out, ctx().getAttachedShaders(programs.get(p)) || [], max);
			put('i', countp, n);
		},
		glLinkProgram: (p) => { progLocs.delete(p); ctx().linkProgram(programs.get(p)); },
		glValidateProgram: (p) => ctx().validateProgram(programs.get(p)),
		glUseProgram: (p) => ctx().useProgram(programs.get(p)),
		glGetProgramiv: (p, pname, out) => put('i', out, programParam(p, pname)),
		glGetProgramInfoLog: (p, cap, lenp, buf) => putStr(ctx().getProgramInfoLog(programs.get(p)), cap, lenp, buf),
		glBindAttribLocation: (p, i, name) => ctx().bindAttribLocation(programs.get(p), i, cstr(name)),
		glGetAttribLocation: (p, name) => ctx().getAttribLocation(programs.get(p), cstr(name)),
		glGetFragDataLocation: (p, name) => ctx().getFragDataLocation(programs.get(p), cstr(name)),
		glGetActiveAttrib: (p, i, cap, lenp, sizep, typep, name) => active(ctx().getActiveAttrib(programs.get(p), i), cap, lenp, sizep, typep, name),
		glGetActiveUniform: (p, i, cap, lenp, sizep, typep, name) => active(ctx().getActiveUniform(programs.get(p), i), cap, lenp, sizep, typep, name),
		glGetUniformLocation: (p, name) => {
			let m = progLocs.get(p);
			if (!m) progLocs.set(p, (m = new Map()));
			const key = cstr(name);
			let id = m.get(key);
			if (id === undefined) {
				const l = ctx().getUniformLocation(programs.get(p), key);
				id = l ? locs.add(l) : -1;
				m.set(key, id);
			}
			return id;
		},
		glGetUniformfv: (p, l, out) => put('f', out, ctx().getUniform(programs.get(p), L(l))),
		glGetUniformiv: (p, l, out) => put('i', out, ctx().getUniform(programs.get(p), L(l))),
		glGetUniformuiv: (p, l, out) => put('u', out, ctx().getUniform(programs.get(p), L(l))),
		glUniform1f: (l, x) => ctx().uniform1f(L(l), x),
		glUniform2f: (l, x, y) => ctx().uniform2f(L(l), x, y),
		glUniform3f: (l, x, y, z) => ctx().uniform3f(L(l), x, y, z),
		glUniform4f: (l, x, y, z, w) => ctx().uniform4f(L(l), x, y, z, w),
		glUniform1i: (l, x) => ctx().uniform1i(L(l), x),
		glUniform2i: (l, x, y) => ctx().uniform2i(L(l), x, y),
		glUniform3i: (l, x, y, z) => ctx().uniform3i(L(l), x, y, z),
		glUniform4i: (l, x, y, z, w) => ctx().uniform4i(L(l), x, y, z, w),
		glUniform1ui: (l, x) => ctx().uniform1ui(L(l), x >>> 0),
		glUniform2ui: (l, x, y) => ctx().uniform2ui(L(l), x >>> 0, y >>> 0),
		glUniform3ui: (l, x, y, z) => ctx().uniform3ui(L(l), x >>> 0, y >>> 0, z >>> 0),
		glUniform4ui: (l, x, y, z, w) => ctx().uniform4ui(L(l), x >>> 0, y >>> 0, z >>> 0, w >>> 0),
		glUniformBlockBinding: (p, i, b) => ctx().uniformBlockBinding(programs.get(p), i, b),
		glGetUniformBlockIndex: (p, name) => ctx().getUniformBlockIndex(programs.get(p), cstr(name)),
		glGetActiveUniformBlockiv: (p, i, pname, out) => {
			const pr = programs.get(p);
			// UNIFORM_BLOCK_NAME_LENGTH is not a WebGL2 pname
			put('i', out, pname === 0x8A41 ? strLen(ctx().getActiveUniformBlockName(pr, i)) : ctx().getActiveUniformBlockParameter(pr, i, pname));
		},
		glGetActiveUniformBlockName: (p, i, cap, lenp, buf) => putStr(ctx().getActiveUniformBlockName(programs.get(p), i), cap, lenp, buf),
		glGetUniformIndices: (p, n, names, out) => {
			const list = [];
			for (let i = 0; i < n; i++) list.push(cstr(ptrAt(names, i)));
			put('u', out, ctx().getUniformIndices(programs.get(p), list) || []);
		},
		glGetActiveUniformsiv: (p, n, idx, pname, out) => put('i', out, ctx().getActiveUniforms(programs.get(p), u32s(n, idx), pname) || []),
		glTransformFeedbackVaryings: (p, n, names, mode) => {
			const list = [];
			for (let i = 0; i < n; i++) list.push(cstr(ptrAt(names, i)));
			ctx().transformFeedbackVaryings(programs.get(p), list, mode);
		},
		glGetTransformFeedbackVarying: (p, i, cap, lenp, sizep, typep, name) => active(ctx().getTransformFeedbackVarying(programs.get(p), i), cap, lenp, sizep, typep, name),

		// textures and samplers
		glGenTextures: gen(textures, () => ctx().createTexture()),
		glDeleteTextures: del(textures, (o) => ctx().deleteTexture(o)),
		glIsTexture: (t) => (ctx().isTexture(textures.get(t)) ? 1 : 0),
		glBindTexture: (target, t) => ctx().bindTexture(target, textures.get(t)),
		glActiveTexture: (u) => ctx().activeTexture(u),
		glGenerateMipmap: (t) => ctx().generateMipmap(t),
		glTexParameteri: (t, pname, v) => ctx().texParameteri(t, pname, v),
		glTexParameterf: (t, pname, v) => ctx().texParameterf(t, pname, v),
		glTexParameteriv: (t, pname, p) => ctx().texParameteri(t, pname, i32At(p, 0)),
		glTexParameterfv: (t, pname, p) => ctx().texParameterf(t, pname, view(Float32Array, p, 1)[0]),
		glGetTexParameteriv: (t, pname, out) => put('i', out, ctx().getTexParameter(t, pname)),
		glGetTexParameterfv: (t, pname, out) => put('f', out, ctx().getTexParameter(t, pname)),
		glTexImage2D: (t, lvl, ifmt, w, hgt, border, fmt, type, data) => {
			if (unpackBuffer) ctx().texImage2D(t, lvl, ifmt, w, hgt, border, fmt, type, ptr(data));
			else if (!data) ctx().texImage2D(t, lvl, ifmt, w, hgt, border, fmt, type, null);
			else ctx().texImage2D(t, lvl, ifmt, w, hgt, border, fmt, type, ...pixels('glTexImage2D', type, data));
		},
		glTexImage3D: (t, lvl, ifmt, w, hgt, d, border, fmt, type, data) => {
			if (unpackBuffer) ctx().texImage3D(t, lvl, ifmt, w, hgt, d, border, fmt, type, ptr(data));
			else if (!data) ctx().texImage3D(t, lvl, ifmt, w, hgt, d, border, fmt, type, null);
			else ctx().texImage3D(t, lvl, ifmt, w, hgt, d, border, fmt, type, ...pixels('glTexImage3D', type, data));
		},
		glTexSubImage2D: (t, lvl, x, y, w, hgt, fmt, type, data) => {
			if (unpackBuffer) ctx().texSubImage2D(t, lvl, x, y, w, hgt, fmt, type, ptr(data));
			else ctx().texSubImage2D(t, lvl, x, y, w, hgt, fmt, type, ...pixels('glTexSubImage2D', type, data));
		},
		glTexSubImage3D: (t, lvl, x, y, z, w, hgt, d, fmt, type, data) => {
			if (unpackBuffer) ctx().texSubImage3D(t, lvl, x, y, z, w, hgt, d, fmt, type, ptr(data));
			else ctx().texSubImage3D(t, lvl, x, y, z, w, hgt, d, fmt, type, ...pixels('glTexSubImage3D', type, data));
		},
		glCompressedTexImage2D: (t, lvl, ifmt, w, hgt, border, size, data) => {
			if (unpackBuffer) ctx().compressedTexImage2D(t, lvl, ifmt, w, hgt, border, size, ptr(data));
			else ctx().compressedTexImage2D(t, lvl, ifmt, w, hgt, border, u8(), ptr(data), size);
		},
		glCompressedTexImage3D: (t, lvl, ifmt, w, hgt, d, border, size, data) => {
			if (unpackBuffer) ctx().compressedTexImage3D(t, lvl, ifmt, w, hgt, d, border, size, ptr(data));
			else ctx().compressedTexImage3D(t, lvl, ifmt, w, hgt, d, border, u8(), ptr(data), size);
		},
		glCompressedTexSubImage2D: (t, lvl, x, y, w, hgt, fmt, size, data) => {
			if (unpackBuffer) ctx().compressedTexSubImage2D(t, lvl, x, y, w, hgt, fmt, size, ptr(data));
			else ctx().compressedTexSubImage2D(t, lvl, x, y, w, hgt, fmt, u8(), ptr(data), size);
		},
		glCompressedTexSubImage3D: (t, lvl, x, y, z, w, hgt, d, fmt, size, data) => {
			if (unpackBuffer) ctx().compressedTexSubImage3D(t, lvl, x, y, z, w, hgt, d, fmt, size, ptr(data));
			else ctx().compressedTexSubImage3D(t, lvl, x, y, z, w, hgt, d, fmt, u8(), ptr(data), size);
		},
		glCopyTexImage2D: (t, lvl, ifmt, x, y, w, hgt, border) => ctx().copyTexImage2D(t, lvl, ifmt, x, y, w, hgt, border),
		glCopyTexSubImage2D: (t, lvl, dx, dy, x, y, w, hgt) => ctx().copyTexSubImage2D(t, lvl, dx, dy, x, y, w, hgt),
		glCopyTexSubImage3D: (t, lvl, dx, dy, dz, x, y, w, hgt) => ctx().copyTexSubImage3D(t, lvl, dx, dy, dz, x, y, w, hgt),
		glTexStorage2D: (t, levels, ifmt, w, hgt) => ctx().texStorage2D(t, levels, ifmt, w, hgt),
		glTexStorage3D: (t, levels, ifmt, w, hgt, d) => ctx().texStorage3D(t, levels, ifmt, w, hgt, d),
		glGenSamplers: gen(samplers, () => ctx().createSampler()),
		glDeleteSamplers: del(samplers, (o) => ctx().deleteSampler(o)),
		glIsSampler: (s) => (ctx().isSampler(samplers.get(s)) ? 1 : 0),
		glBindSampler: (unit, s) => ctx().bindSampler(unit, samplers.get(s)),
		glSamplerParameteri: (s, pname, v) => ctx().samplerParameteri(samplers.get(s), pname, v),
		glSamplerParameterf: (s, pname, v) => ctx().samplerParameterf(samplers.get(s), pname, v),
		glSamplerParameteriv: (s, pname, p) => ctx().samplerParameteri(samplers.get(s), pname, i32At(p, 0)),
		glSamplerParameterfv: (s, pname, p) => ctx().samplerParameterf(samplers.get(s), pname, view(Float32Array, p, 1)[0]),
		glGetSamplerParameteriv: (s, pname, out) => put('i', out, ctx().getSamplerParameter(samplers.get(s), pname)),
		glGetSamplerParameterfv: (s, pname, out) => put('f', out, ctx().getSamplerParameter(samplers.get(s), pname)),

		// framebuffers and renderbuffers
		glGenFramebuffers: gen(framebuffers, () => ctx().createFramebuffer()),
		glDeleteFramebuffers: del(framebuffers, (o) => ctx().deleteFramebuffer(o)),
		glIsFramebuffer: (f) => (ctx().isFramebuffer(framebuffers.get(f)) ? 1 : 0),
		glBindFramebuffer: (t, f) => ctx().bindFramebuffer(t, framebuffers.get(f)),
		glCheckFramebufferStatus: (t) => ctx().checkFramebufferStatus(t),
		glFramebufferTexture2D: (t, att, tt, tex, lvl) => ctx().framebufferTexture2D(t, att, tt, textures.get(tex), lvl),
		glFramebufferTextureLayer: (t, att, tex, lvl, layer) => ctx().framebufferTextureLayer(t, att, textures.get(tex), lvl, layer),
		glFramebufferRenderbuffer: (t, att, rt, r) => ctx().framebufferRenderbuffer(t, att, rt, renderbuffers.get(r)),
		glGetFramebufferAttachmentParameteriv: (t, att, pname, out) => put('i', out, ctx().getFramebufferAttachmentParameter(t, att, pname)),
		glBlitFramebuffer: (a, b, c, d, e, f, g, i, mask, filter) => ctx().blitFramebuffer(a, b, c, d, e, f, g, i, mask, filter),
		glInvalidateFramebuffer: (t, n, p) => ctx().invalidateFramebuffer(t, u32s(n, p)),
		glInvalidateSubFramebuffer: (t, n, p, x, y, w, hgt) => ctx().invalidateSubFramebuffer(t, u32s(n, p), x, y, w, hgt),
		glGenRenderbuffers: gen(renderbuffers, () => ctx().createRenderbuffer()),
		glDeleteRenderbuffers: del(renderbuffers, (o) => ctx().deleteRenderbuffer(o)),
		glIsRenderbuffer: (r) => (ctx().isRenderbuffer(renderbuffers.get(r)) ? 1 : 0),
		glBindRenderbuffer: (t, r) => ctx().bindRenderbuffer(t, renderbuffers.get(r)),
		glRenderbufferStorage: (t, f, w, hgt) => ctx().renderbufferStorage(t, f, w, hgt),
		glRenderbufferStorageMultisample: (t, n, f, w, hgt) => ctx().renderbufferStorageMultisample(t, n, f, w, hgt),
		glGetRenderbufferParameteriv: (t, pname, out) => put('i', out, ctx().getRenderbufferParameter(t, pname)),

		// queries, syncs, transform feedback
		glGenQueries: gen(queries, () => ctx().createQuery()),
		glDeleteQueries: del(queries, (o) => ctx().deleteQuery(o)),
		glIsQuery: (q) => (ctx().isQuery(queries.get(q)) ? 1 : 0),
		glBeginQuery: (t, q) => ctx().beginQuery(t, queries.get(q)),
		glEndQuery: (t) => ctx().endQuery(t),
		glGetQueryiv: (t, pname, out) => put('i', out, ctx().getQuery(t, pname)),
		glGetQueryObjectuiv: (q, pname, out) => put('u', out, ctx().getQueryParameter(queries.get(q), pname)),
		glFenceSync: (cond, flags) => syncs.add(ctx().fenceSync(cond, flags)),
		glIsSync: (s) => (ctx().isSync(syncs.get(s)) ? 1 : 0),
		glDeleteSync: (s) => { const o = syncs.del(s); if (o) ctx().deleteSync(o); },
		glClientWaitSync: (s, flags, timeout) => ctx().clientWaitSync(syncs.get(s), flags, Number(timeout)),
		glWaitSync: (s, flags, timeout) => ctx().waitSync(syncs.get(s), flags, Number(timeout)),
		glGetSynciv: (s, pname, n, lenp, out) => put('i', lenp, put('i', out, ctx().getSyncParameter(syncs.get(s), pname), n)),
		glGenTransformFeedbacks: gen(feedbacks, () => ctx().createTransformFeedback()),
		glDeleteTransformFeedbacks: del(feedbacks, (o) => ctx().deleteTransformFeedback(o)),
		glIsTransformFeedback: (f) => (ctx().isTransformFeedback(feedbacks.get(f)) ? 1 : 0),
		glBindTransformFeedback: (t, f) => ctx().bindTransformFeedback(t, feedbacks.get(f)),
		glBeginTransformFeedback: (m) => ctx().beginTransformFeedback(m),
		glEndTransformFeedback: () => ctx().endTransformFeedback(),
		glPauseTransformFeedback: () => ctx().pauseTransformFeedback(),
		glResumeTransformFeedback: () => ctx().resumeTransformFeedback(),
	};
	for (const k of ['1', '2', '3', '4']) {
		G[`glUniform${k}fv`] = (l, n, p) => ctx()[`uniform${k}fv`](L(l), view(Float32Array, p, n * Number(k)));
		G[`glUniform${k}iv`] = (l, n, p) => ctx()[`uniform${k}iv`](L(l), view(Int32Array, p, n * Number(k)));
		G[`glUniform${k}uiv`] = (l, n, p) => ctx()[`uniform${k}uiv`](L(l), view(Uint32Array, p, n * Number(k)));
	}
	for (const [k, size] of Object.entries(MATRIX)) {
		G[`glUniformMatrix${k}fv`] = (l, n, tr, p) => ctx()[`uniformMatrix${k}fv`](L(l), !!tr, view(Float32Array, p, n * size));
	}

	const env = {
		pmr_gl_unavailable(p, n) { throw new Error('not available in WebGL2: ' + h.str(ptr(p), n)); },
		// glGetString and glGetStringi, for loader.c: the bytes at buf, or -1 for an unknown name
		pmr_gl_string(name, index, buf, cap) {
			let s = null;
			if (name === 0x1F03) {   // EXTENSIONS, with GL's prefix
				const ex = ctx().getSupportedExtensions() || [];
				s = index < 0 ? ex.map((e) => 'GL_' + e).join(' ') : index < ex.length ? 'GL_' + ex[index] : null;
			} else if (index < 0) {
				const v = ctx().getParameter(name);
				s = typeof v === 'string' ? v : null;
			}
			if (s === null) return -1;
			const b = enc.encode(s).subarray(0, Math.max(0, cap));
			u8().set(b, ptr(buf));
			return b.length;
		},
		// Asked again on every call: a context can be lost and come back. getContext throws on a canvas
		// that was transferred to an OffscreenCanvas: that is no context either.
		pmr_gl_has_context() {
			try { return open() && !gl.isContextLost() ? 1 : 0; } catch { return 0; }
		},
	};
	// pomar_glFoo for vendor/gl, glFoo for a program's own #link("glFoo") extern
	for (const [k, f] of Object.entries(G)) env['pomar_' + k] = env[k] = f;
	return env;
}
