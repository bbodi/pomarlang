// The host a pomarlang wasm program imports as `env`, shared by node (host.mjs) and the browser
// (web.mjs; pomar build --target web joins the two into pomar.js). Platform things come in as io:
//   write(fd, bytes)       output; fd 1 or 2
//   files                  { size(path), read(path) -> Uint8Array or null, write(path, bytes) -> bool, remove(path) -> bool,
//                            mtime(path) -> seconds or null, readAt(path, offset, n) -> Uint8Array or null, mkdir(path) -> bool,
//                            kind(path, follow) -> 0 nothing, 1 file, 2 folder, 3 other, list(path) -> [{ name, isDir }] or null,
//                            rename(from, to) -> bool, rmdir(path) -> bool, chdir(path) -> bool, cwd() -> string }
//   env                    optional { get(name) -> string or null, set(name, value) -> bool }, else a map of its own
//   tmpdir()               optional, the scratch folder; else /tmp
//   stdin()                -> Uint8Array
//   now()                  -> seconds on a monotonic clock
//   detach                 true in a browser: web::run returns to the host, which then calls frame()
export class Exit { constructor(code) { this.code = code; } }
class Detach {}

// event kinds in the runtime's ring, as std/web reads them
export const EV = { KEY: 1, MOUSE_MOVE: 2, MOUSE_BUTTON: 3, WHEEL: 4, TOUCH: 5, RESIZE: 6, FOCUS: 7 };
const RING_HEAD = 32, RECORD = 32;

export function createHost({ argv, io, libs = [], canvas = null }) {
	let memory, exports, ring = 0;
	const u8 = () => new Uint8Array(memory.buffer);
	const dv = () => new DataView(memory.buffer);
	const dec = new TextDecoder();
	const enc = new TextEncoder();
	const bytes = (p, n) => new Uint8Array(memory.buffer, Number(p), Number(n));
	const str = (p, n) => dec.decode(bytes(p, n));
	const args = argv.map((a) => enc.encode(a));
	let stdinData = null;
	// streaming files (std/os File): the whole file is held here and goes back to io.files.write on close
	const fhs = new Map();
	let nextFh = 1;
	const envMap = io.env ? null : new Map();
	const envGet = (n) => (envMap ? envMap.get(n) ?? null : io.env.get(n));
	// a string into dst when it fits in cap bytes; its byte length either way
	const putStr = (s, dst, cap) => {
		const b = enc.encode(s);
		if (b.length <= Number(cap)) u8().set(b, Number(dst));
		return BigInt(b.length);
	};
	const h = { memory: () => memory, u8, dv, str, canvas };

	const f32 = (f) => (x, y) => Math.fround(f(x, y));
	const env = {
		host_write(fd, p, n) { io.write(Number(fd) === 2 ? 2 : 1, bytes(p, n).slice()); },
		host_exit(code) { throw new Exit(Number(code)); },
		host_fmt_f64(v, prec, buf) {
			let s;
			if (prec >= 0n) s = v.toFixed(Number(prec));
			else if (Number.isInteger(v) && Math.abs(v) < 1e21) s = v.toFixed(1);
			else s = String(v);
			const b = enc.encode(s);
			u8().set(b, Number(buf));
			return BigInt(b.length);
		},
		host_parse_f64(p, n, outp) {
			const s = str(p, n);
			if (!/^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/.test(s)) return 0n;
			dv().setFloat64(Number(outp), Number(s), true);
			return 1n;
		},
		host_file_size(p, n) { return BigInt(io.files.size(str(p, n))); },
		host_file_read(p, n, dst) {
			const d = io.files.read(str(p, n));
			if (!d) return -1n;
			u8().set(d, Number(dst));
			return BigInt(d.length);
		},
		host_file_mtime(p, n, outp) {
			const t = io.files.mtime(str(p, n));
			if (t === null) return 0n;
			dv().setFloat64(Number(outp), t, true);
			return 1n;
		},
		host_file_read_at(p, n, off, len, dst) {
			const d = io.files.readAt(str(p, n), Number(off), Number(len));
			if (!d) return -1n;
			u8().set(d, Number(dst));
			return BigInt(d.length);
		},
		host_make_dir(p, n) { return io.files.mkdir(str(p, n)) ? 1n : 0n; },
		host_file_write(p, n, data, len) { return io.files.write(str(p, n), bytes(data, len).slice()) ? 1n : 0n; },
		host_file_remove(p, n) { return io.files.remove(str(p, n)) ? 1n : 0n; },
		host_path_kind(p, n, follow) { return BigInt(io.files.kind(str(p, n), follow !== 0n)); },
		// the entries as 'd' or 'f', the name, a nul; the length wanted (nothing is written beyond cap), -1 when it is no folder
		host_dir_list(p, n, dst, cap) {
			const l = io.files.list(str(p, n));
			if (!l) return -1n;
			const parts = [];
			let need = 0;
			for (const e of l) {
				const b = enc.encode(e.name);
				parts.push([e.isDir ? 100 : 102, b]);
				need += b.length + 2;
			}
			if (need <= Number(cap)) {
				let at = Number(dst);
				const m = u8();
				for (const [k, b] of parts) { m[at++] = k; m.set(b, at); at += b.length; m[at++] = 0; }
			}
			return BigInt(need);
		},
		host_rename(a, an, b, bn) { return io.files.rename(str(a, an), str(b, bn)) ? 1n : 0n; },
		host_remove_dir(p, n) { return io.files.rmdir(str(p, n)) ? 1n : 0n; },
		host_chdir(p, n) { return io.files.chdir(str(p, n)) ? 1n : 0n; },
		host_getcwd(dst, cap) { return putStr(io.files.cwd(), dst, cap); },
		host_getenv(p, n, dst, cap) { const v = envGet(str(p, n)); return v === null ? -1n : putStr(v, dst, cap); },
		host_setenv(p, n, v, vn) {
			if (envMap) envMap.set(str(p, n), str(v, vn)); else if (!io.env.set(str(p, n), str(v, vn))) return 0n;
			return 1n;
		},
		host_temp_dir(dst, cap) { return putStr(io.tmpdir ? io.tmpdir() : '/tmp', dst, cap); },
		// mode 0 read, 1 create or empty, 2 append; a handle, or -1
		host_fh_open(p, n, mode) {
			const path = str(p, n), m = Number(mode);
			let data;
			if (m === 1) { if (!io.files.write(path, new Uint8Array(0))) return -1n; data = new Uint8Array(0); }
			else {
				const d = io.files.read(path);
				if (m === 2) {
					if (!d && !io.files.write(path, new Uint8Array(0))) return -1n;
					data = d ? d.slice() : new Uint8Array(0);
				} else if (!d) return -1n;
				else data = d;
			}
			const h = nextFh++;
			fhs.set(h, { path, mode: m, data, len: data.length, pos: m === 2 ? data.length : 0, dirty: false });
			return BigInt(h);
		},
		host_fh_read(h, dst, n) {
			const f = fhs.get(Number(h));
			if (!f || f.mode !== 0) return -1n;
			const k = Math.max(0, Math.min(Number(n), f.len - f.pos));
			u8().set(f.data.subarray(f.pos, f.pos + k), Number(dst));
			f.pos += k;
			return BigInt(k);
		},
		host_fh_write(h, src, n) {
			const f = fhs.get(Number(h));
			if (!f || f.mode === 0) return -1n;
			const k = Number(n);
			if (f.mode === 2) f.pos = f.len;
			if (f.pos + k > f.data.length) {
				const bigger = new Uint8Array(Math.max(f.pos + k, 2 * f.data.length, 64));
				bigger.set(f.data.subarray(0, f.len));
				f.data = bigger;
			}
			f.data.set(bytes(src, k), f.pos);
			f.pos += k;
			if (f.pos > f.len) f.len = f.pos;
			f.dirty = true;
			return BigInt(k);
		},
		host_fh_seek(h, off, whence) {
			const f = fhs.get(Number(h));
			if (!f) return -1n;
			const at = [0, f.pos, f.len][Number(whence)] + Number(off);
			if (at < 0) return -1n;
			f.pos = at;
			return BigInt(at);
		},
		host_fh_close(h) {
			const f = fhs.get(Number(h));
			if (!f) return 0n;
			fhs.delete(Number(h));
			return !f.dirty || io.files.write(f.path, f.data.slice(0, f.len)) ? 1n : 0n;
		},
		host_stdin_size() { if (!stdinData) stdinData = io.stdin(); return BigInt(stdinData.length); },
		host_stdin_read(dst) { u8().set(stdinData, Number(dst)); },
		host_argc() { return BigInt(args.length); },
		host_arg_len(i) { return BigInt(args[Number(i)].length); },
		host_arg_copy(i, dst) { u8().set(args[Number(i)], Number(dst)); },
		host_now() { return io.now(); },
		host_wall_ms() { return Date.now(); },
		host_utc_offset() { return BigInt(-new Date().getTimezoneOffset() * 60); },
		host_web_detach() { if (io.detach) throw new Detach(); return 0n; },
		sqrt: Math.sqrt, sin: Math.sin, cos: Math.cos, tan: Math.tan, asin: Math.asin, acos: Math.acos,
		atan: Math.atan, atan2: Math.atan2, floor: Math.floor, ceil: Math.ceil, round: Math.round,
		pow: Math.pow, exp: Math.exp, log: Math.log, fmod: (a, b) => a % b,
		abs: (x) => Math.abs(x) | 0, fabs: Math.abs, fabsf: Math.abs, labs: (x) => (x < 0n ? -x : x),
		sqrtf: f32(Math.sqrt), sinf: f32(Math.sin), cosf: f32(Math.cos), tanf: f32(Math.tan),
		asinf: f32(Math.asin), acosf: f32(Math.acos), atanf: f32(Math.atan), atan2f: f32(Math.atan2),
		floorf: f32(Math.floor), ceilf: f32(Math.ceil), roundf: f32(Math.round), powf: f32(Math.pow),
		expf: f32(Math.exp), logf: f32(Math.log), fmodf: f32((a, b) => a % b),
		log2: Math.log2, hypot: Math.hypot, log2f: f32(Math.log2), hypotf: f32(Math.hypot),
	};
	for (const lib of libs) Object.assign(env, lib(h));

	// runs fn; an exit becomes its code, a detach null
	function guard(fn) {
		try { return fn(); }
		catch (e) {
			if (e instanceof Exit) return e.code;
			if (e instanceof Detach) return null;
			throw e;
		}
	}

	// one event into the ring; a mouse move replaces an unread one before it
	function push(kind, a, b, c, x, y) {
		if (!ring) return;
		const d = dv(), cap = d.getUint32(ring + 8, true);
		const head = d.getUint32(ring, true), tail = d.getUint32(ring + 4, true);
		let at;
		const last = ring + RING_HEAD + (((head - 1) >>> 0) % cap) * RECORD;
		if (kind === EV.MOUSE_MOVE && head !== tail && d.getInt32(last, true) === kind) at = last;
		else if (((head - tail) >>> 0) >= cap) return;
		else { at = ring + RING_HEAD + (head % cap) * RECORD; d.setUint32(ring, (head + 1) >>> 0, true); }
		d.setInt32(at, kind, true); d.setInt32(at + 4, a | 0, true); d.setInt32(at + 8, b | 0, true); d.setInt32(at + 12, c | 0, true);
		d.setFloat64(at + 16, x, true); d.setFloat64(at + 24, y, true);
	}

	return {
		env, h,
		async instantiate(wasmBytes) {
			const mod = await WebAssembly.compile(wasmBytes);
			for (const m of WebAssembly.Module.imports(mod)) {
				if (m.module === 'env' && !(m.name in env)) env[m.name] = () => { throw new Error(`the host has no ${m.name}`); };
			}
			const inst = await WebAssembly.instantiate(mod, { env });
			exports = inst.exports;
			memory = exports.memory;
			ring = exports.pmr_web_ring ? exports.pmr_web_ring() : 0;
			return inst;
		},
		// runs main: its exit code (0 when it returns), or null when web::run handed the loop to the host
		start() { return guard(() => { exports.pmr_start(); return 0; }); },
		// one frame after a detach: null to go on, else the exit code (0 when frame returned false)
		frame(dt) { return guard(() => (exports.pmr_web_frame(dt) ? null : 0)); },
		setCanvasSize(w, hgt) { if (ring) { dv().setUint32(ring + 12, w, true); dv().setUint32(ring + 16, hgt, true); } },
		key(code, down, mods) { push(EV.KEY, code, down ? 1 : 0, mods, 0, 0); },
		mouseMove(x, y) { push(EV.MOUSE_MOVE, 0, 0, 0, x, y); },
		mouseButton(button, down, x, y) { push(EV.MOUSE_BUTTON, button, down ? 1 : 0, 0, x, y); },
		wheel(dx, dy) { push(EV.WHEEL, 0, 0, 0, dx, dy); },
		touch(id, phase, x, y) { push(EV.TOUCH, id, phase, 0, x, y); },   // phase: 0 start, 1 move, 2 end
		resize(w, hgt) { this.setCanvasSize(w, hgt); push(EV.RESIZE, w, hgt, 0, 0, 0); },
		focus(on) { push(EV.FOCUS, on ? 1 : 0, 0, 0, 0, 0); },
	};
}
