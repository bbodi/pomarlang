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
//   page                   optional, the browser's services; without it they do nothing:
//                          { setCursor(cssName), setTitle(s), clipboardWrite(s), prefersDark() -> bool }
//   fetch(url, init)       optional, for std/fetch: init is { method, headers: [[name, value]], body, signal,
//                          timeout (seconds) }; gives { status, headers: [[name, value]], body: Uint8Array },
//                          or a promise of it. A thrown error named TimeoutError or BadUrl says which failure
//   terminal               optional, for std/tui; without it Terminal.open fails with "no terminal attached":
//                          { size() -> [cols, rows], read(cap, ms) -> Uint8Array (empty for nothing in time) or
//                          null when input is gone, write(bytes) -> bool, open(modes) and close() optional }.
//                          It only moves bytes: the escape codes for the modes are written here. ms: 0 polls,
//                          -1 waits for ever; web.mjs's terminal() never waits
export class Exit { constructor(code) { this.code = code; } }
class Detach {}

// event kinds in the runtime's ring, as std/web reads them
export const EV = { KEY: 1, MOUSE_MOVE: 2, MOUSE_BUTTON: 3, WHEEL: 4, TOUCH: 5, RESIZE: 6, FOCUS: 7, TEXT: 8, PASTE: 9 };
const RING_HEAD = 32, RECORD = 32;

export function createHost({ argv, io, libs = [], canvas = null }) {
	let memory, exports, ring = 0;
	const u8 = () => new Uint8Array(memory.buffer);
	const dv = () => new DataView(memory.buffer);
	const dec = new TextDecoder();
	const enc = new TextEncoder();
	// A wasm32 pointer comes as an i32 (or an i64 BigInt): one past 2 GB is negative until read unsigned.
	const addr = (p) => Number(p) >>> 0;
	const bytes = (p, n) => new Uint8Array(memory.buffer, addr(p), Number(n));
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
		if (b.length <= Number(cap)) u8().set(b, addr(dst));
		return BigInt(b.length);
	};
	const h = { memory: () => memory, u8, dv, str, canvas, exports: () => exports };

	// v with prec digits after the point, as C's printf("%.*f") writes it: the exact value, a tie to the even
	// digit. toFixed stops at 100 digits, turns to 1e+21 above that size and rounds a tie up.
	const f64bits = new DataView(new ArrayBuffer(8));
	const fixed = (v, prec) => {
		f64bits.setFloat64(0, v);
		const bits = f64bits.getBigUint64(0), sign = bits >> 63n ? "-" : "";
		if (Number.isNaN(v)) return sign + "nan";
		if (!Number.isFinite(v)) return sign + "inf";
		const exp = Number((bits >> 52n) & 0x7ffn), frac = bits & ((1n << 52n) - 1n);
		const shift = (exp || 1) - 1075;   // v is mant * 2^shift
		const scaled = (exp ? frac | (1n << 52n) : frac) * 10n ** BigInt(prec);
		let q;
		if (shift >= 0) q = scaled << BigInt(shift);
		else {
			const d = 1n << BigInt(-shift), rest = scaled % d;
			q = scaled / d;
			if (rest * 2n > d || (rest * 2n === d && (q & 1n))) q++;
		}
		const digits = q.toString().padStart(prec + 1, "0");
		return sign + (prec ? digits.slice(0, -prec) + "." + digits.slice(-prec) : digits);
	};

	const f32 = (f) => (x, y) => Math.fround(f(x, y));
	const env = {
		host_write(fd, p, n) { io.write(Number(fd) === 2 ? 2 : 1, bytes(p, n).slice()); },
		host_exit(code) { throw new Exit(Number(code)); },
		host_fmt_f64(v, prec, buf) {   // fixed digits only; the shortest digits are the runtime's own
			const b = enc.encode(fixed(v, Number(prec)));
			u8().set(b, addr(buf));
			return BigInt(b.length);
		},
		host_parse_f64(p, n, outp) {
			const s = str(p, n);
			if (!/^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/.test(s)) return 0n;
			dv().setFloat64(addr(outp), Number(s), true);
			return 1n;
		},
		host_file_size(p, n) { return BigInt(io.files.size(str(p, n))); },
		host_file_read(p, n, dst) {
			const d = io.files.read(str(p, n));
			if (!d) return -1n;
			u8().set(d, addr(dst));
			return BigInt(d.length);
		},
		host_file_mtime(p, n, outp) {
			const t = io.files.mtime(str(p, n));
			if (t === null) return 0n;
			dv().setFloat64(addr(outp), t, true);
			return 1n;
		},
		host_file_read_at(p, n, off, len, dst) {
			const d = io.files.readAt(str(p, n), Number(off), Number(len));
			if (!d) return -1n;
			u8().set(d, addr(dst));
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
				let at = addr(dst);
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
			u8().set(f.data.subarray(f.pos, f.pos + k), addr(dst));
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
		host_stdin_read(dst) { u8().set(stdinData, addr(dst)); },
		host_argc() { return BigInt(args.length); },
		host_arg_len(i) { return BigInt(args[Number(i)].length); },
		host_arg_copy(i, dst) { u8().set(args[Number(i)], addr(dst)); },
		host_now() { return io.now(); },
		host_wall_ms() { return Date.now(); },
		host_utc_offset() { return BigInt(-new Date().getTimezoneOffset() * 60); },
		host_random(dst, n) {
			if (!globalThis.crypto?.getRandomValues) return 0n;
			// getRandomValues takes 64 KiB at most in one call
			const all = bytes(dst, n);
			for (let at = 0; at < all.length; at += 65536) globalThis.crypto.getRandomValues(all.subarray(at, at + 65536));
			return 1n;
		},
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

	// ---- the page: cursor, title, clipboard, theme, pasted text ----
	// std/web's Cursor, in its order
	const CURSORS = ['default', 'text', 'pointer', 'col-resize', 'row-resize', 'move', 'grab', 'grabbing', 'not-allowed', 'wait', 'crosshair', 'none'];
	// pasted text by its event's id until the program takes it; only the last few are kept
	const pastes = new Map();
	let nextPaste = 1;
	Object.assign(env, {
		host_web_set_cursor(which) { io.page?.setCursor(CURSORS[Number(which)] ?? 'default'); },
		host_web_set_title(p, n) { io.page?.setTitle(str(p, n)); },
		host_web_clipboard_write(p, n) { io.page?.clipboardWrite(str(p, n)); },
		host_web_prefers_dark() { return io.page?.prefersDark() ? 1n : 0n; },
		// the bytes copied, at most cap and cut before a character; -1 when the id is not kept
		host_web_paste(id, dst, cap) {
			const b = pastes.get(Number(id));
			if (!b) return -1n;
			pastes.delete(Number(id));
			let n = Math.min(b.length, Number(cap));
			while (n < b.length && n > 0 && (b[n] & 0xC0) === 0x80) n--;
			u8().set(b.subarray(0, n), addr(dst));
			return BigInt(n);
		},
	});

	// ---- std/tui: the host's terminal, which only moves bytes; the modes' escape codes are made here ----
	const term = io.terminal;
	let tui = null;   // while open: { leave, rowsBelow, touched }
	const tuiWrite = (s) => term.write(enc.encode(s));
	// gives the terminal back as std/c/tui.c does: past an inline UI, the modes off, what the program changed put back
	function tuiRestore() {
		if (!tui) return;
		const t = tui;
		tui = null;
		if (t.rowsBelow >= 0) tuiWrite((t.rowsBelow > 0 ? `\x1b[${t.rowsBelow}B` : '') + '\r\n');
		tuiWrite(t.leave + (t.touched & 1 ? '\x1b[0 q' : '') + (t.touched & 2 ? '\x1b[23;2t' : ''));
		term.close?.();
	}
	Object.assign(env, {
		// 0 open, -1 no terminal attached, -2 it would not open (it is open already)
		host_tui_open(bits) {
			if (!term) return -1n;
			if (tui) return -2n;
			// std/tui's TermMode bits; the same codes as std/c/tui.c's build()
			const m = Number(bits), inline = m & 16, held = m & 32;
			let enter = (inline ? '' : '\x1b[?1049h') + '\x1b[?25l\x1b[?2004h' + (held ? '\x1b[>27u' : m & 8 ? '\x1b[>1u' : '\x1b[>0u') + (inline ? '' : '\x1b[2J');
			let leave = '';
			if (m & 1) {
				enter += m & 2 ? '\x1b[?1000h\x1b[?1003h\x1b[?1006h' : '\x1b[?1000h\x1b[?1002h\x1b[?1006h';
				leave += m & 2 ? '\x1b[?1006l\x1b[?1003l\x1b[?1000l' : '\x1b[?1006l\x1b[?1002l\x1b[?1000l';
			}
			if (m & (4 | 32)) { enter += '\x1b[?1004h'; leave += '\x1b[?1004l'; }
			leave += '\x1b[0m\x1b[<u\x1b[?2004l\x1b[?25h' + (inline ? '' : '\x1b[?1049l');
			term.open?.(m);
			tui = { leave, rowsBelow: inline ? 0 : -1, touched: 0 };
			tuiWrite(enter);
			return 0n;
		},
		host_tui_close() { tuiRestore(); },
		host_tui_size(wp, hp) {
			if (!term) return;
			const [w, hgt] = term.size();
			dv().setBigInt64(addr(wp), BigInt(w), true);
			dv().setBigInt64(addr(hp), BigInt(hgt), true);
		},
		// the bytes read, 0 for none in time, -1 when input is gone
		host_tui_read(dst, cap, ms) {
			const b = term?.read(Number(cap), Number(ms));
			if (!b) return -1n;
			const n = Math.min(b.length, Number(cap));
			u8().set(b.subarray(0, n), addr(dst));
			return BigInt(n);
		},
		host_tui_write(p, n) { return term?.write(bytes(p, n).slice()) ? 0n : -1n; },
		host_tui_rows_below(n) { if (tui) tui.rowsBelow = Number(n); },
		host_tui_touched(bits) { if (tui) tui.touched |= Number(bits); },
	});

	Object.assign(env, fetchImports(io, { u8, str, bytes, enc, addr }));
	for (const lib of libs) Object.assign(env, lib(h));

	// runs fn; an exit becomes its code, a detach null. When the program ends, as it returns, exits or panics,
	// the terminal goes back, as natively
	function guard(fn) {
		let code;
		try { code = fn(); }
		catch (e) {
			if (e instanceof Detach) return null;
			tuiRestore();
			if (e instanceof Exit) return e.code;
			throw e;
		}
		if (code !== null) tuiRestore();
		return code;
	}

	// one event into the ring, false when it is full; a mouse move replaces an unread one before it
	function push(kind, a, b, c, x, y) {
		if (!ring) return false;
		const d = dv(), cap = d.getUint32(ring + 8, true);
		const head = d.getUint32(ring, true), tail = d.getUint32(ring + 4, true);
		let at;
		const last = ring + RING_HEAD + (((head - 1) >>> 0) % cap) * RECORD;
		if (kind === EV.MOUSE_MOVE && head !== tail && d.getInt32(last, true) === kind) at = last;
		else if (((head - tail) >>> 0) >= cap) return false;
		else { at = ring + RING_HEAD + (head % cap) * RECORD; d.setUint32(ring, (head + 1) >>> 0, true); }
		d.setInt32(at, kind, true); d.setInt32(at + 4, a | 0, true); d.setInt32(at + 8, b | 0, true); d.setInt32(at + 12, c | 0, true);
		d.setFloat64(at + 16, x, true); d.setFloat64(at + 24, y, true);
		return true;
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
			ring = exports.pmr_web_ring ? exports.pmr_web_ring() >>> 0 : 0;
			return inst;
		},
		// runs main: its exit code (0 when it returns), or null when web::run handed the loop to the host
		start() { return guard(() => { exports.pmr_start(); return 0; }); },
		// one frame after a detach: null to go on, else the exit code (0 when frame returned false)
		frame(dt) { return guard(() => (exports.pmr_web_frame(dt) ? null : 0)); },
		// scale: devicePixelRatio, the canvas pixels to a CSS pixel
		setCanvasSize(w, hgt, scale = 1) { if (ring) { dv().setUint32(ring + 12, w, true); dv().setUint32(ring + 16, hgt, true); dv().setFloat64(ring + 24, scale, true); } },
		key(code, down, mods) { push(EV.KEY, code, down ? 1 : 0, mods, 0, 0); },
		mouseMove(x, y) { push(EV.MOUSE_MOVE, 0, 0, 0, x, y); },
		mouseButton(button, down, x, y) { push(EV.MOUSE_BUTTON, button, down ? 1 : 0, 0, x, y); },
		wheel(dx, dy) { push(EV.WHEEL, 0, 0, 0, dx, dy); },
		// phase: 0 start, 1 move, 2 end, 3 cancelled (std/web reads it as an end); ms: the event's
		// timeStamp, the clock rt_now reads, so a reader can tell a finger's speed
		touch(id, phase, x, y, ms = 0) { push(EV.TOUCH, id, phase, ms, x, y); },
		resize(w, hgt, scale = 1) { this.setCanvasSize(w, hgt, scale); push(EV.RESIZE, w, hgt, 0, 0, 0); },
		focus(on) { push(EV.FOCUS, on ? 1 : 0, 0, 0, 0, 0); },
		// typed text, a record per code point
		text(s) { for (const ch of s) push(EV.TEXT, ch.codePointAt(0), 0, 0, 0, 0); },
		// pasted text: a record with its id and byte length; the bytes wait in pastes
		paste(s) {
			const b = enc.encode(s), id = nextPaste++;
			if (!push(EV.PASTE, id, b.length, 0, 0, 0)) return;
			pastes.set(id, b);
			for (const old of pastes.keys()) if (old <= id - 16) pastes.delete(old);
		},
	};
}

// ---- std/fetch: requests the host sends, kept here by number until the program closes them ----

// a request's state, as std/fetch's State reads it
const FETCH = { RUNNING: 0, ANSWERED: 1, FAILED: 2, TIMED_OUT: 3, BAD_URL: 4 };

function fetchImports(io, { u8, str, bytes, enc, addr }) {
	const requests = new Map();
	let next = 1;
	// the answer once it is in; ignored when the program closed the request first
	function settle(id, state, status, head, body) {
		const r = requests.get(id);
		if (!r || r.state !== FETCH.RUNNING) return;
		clearTimeout(r.timer);
		Object.assign(r, { state, status, parts: [enc.encode(head), body, enc.encode(r.url)] });
	}
	function answered(id, a) {
		settle(id, FETCH.ANSWERED, a.status, a.headers.map(([n, v]) => `${n}: ${v}\r\n`).join(''), a.body);
	}
	function failed(id, e) {
		const state = e?.name === 'TimeoutError' ? FETCH.TIMED_OUT : e?.name === 'BadUrl' ? FETCH.BAD_URL : FETCH.FAILED;
		settle(id, state, 0, '', enc.encode(String(e?.message ?? e)));
	}
	return {
		host_fetch_open(mp, mn, up, un) {
			const id = next++;
			requests.set(id, { method: str(mp, mn), url: str(up, un), headers: [], state: FETCH.RUNNING });
			return BigInt(id);
		},
		host_fetch_header(id, np, nn, vp, vn) { requests.get(Number(id)).headers.push([str(np, nn), str(vp, vn)]); },
		host_fetch_send(id, bp, bn, timeout) {
			const n = Number(id), r = requests.get(n);
			if (!io.fetch) { failed(n, new Error('this host has no fetch')); return; }
			r.abort = new AbortController();
			r.timer = setTimeout(() => r.abort.abort(Object.assign(new Error('timed out'), { name: 'TimeoutError' })), timeout * 1000);
			const init = { method: r.method, headers: r.headers, body: bn > 0n ? bytes(bp, bn).slice() : null, signal: r.abort.signal, timeout };
			let got;
			try { got = io.fetch(r.url, init); } catch (e) { failed(n, e); return; }
			if (typeof got?.then === 'function') got.then((a) => answered(n, a), (e) => failed(n, e));
			else answered(n, got);
		},
		host_fetch_state(id) { return BigInt(requests.get(Number(id))?.state ?? FETCH.FAILED); },
		host_fetch_status(id) { return BigInt(requests.get(Number(id)).status); },
		// part 0 the headers as "name: value\r\n" lines, 1 the body or the failure's message, 2 the url
		host_fetch_len(id, part) { return BigInt(requests.get(Number(id)).parts[Number(part)].length); },
		host_fetch_copy(id, part, dst) { u8().set(requests.get(Number(id)).parts[Number(part)], addr(dst)); },
		host_fetch_close(id) {
			const r = requests.get(Number(id));
			requests.delete(Number(id));
			if (r?.state === FETCH.RUNNING && r.abort) { clearTimeout(r.timer); r.abort.abort(); }
		},
	};
}
