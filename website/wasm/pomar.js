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
// The browser half of pomar.js (pomar build --target web writes core.mjs, then this file, as
// pomar.js). index.html calls run(); nothing here touches the page until then.
import libs from './libs.js?v=2';

// fetches the --preload files into a map, keyed by the path the program opens
export async function preload(paths, fetchFn = fetch) {
	const files = new Map();
	await Promise.all(paths.map(async (p) => {
		const r = await fetchFn(p.split('/').map(encodeURIComponent).join('/') + '?v=2');
		if (!r.ok) throw new Error(`cannot preload ${p}: ${r.status}`);
		files.set(p, new Uint8Array(await r.arrayBuffer()));
	}));
	return files;
}

// os:: files over an in-memory map: reads stay synchronous, writes last until the page closes.
// A folder exists when a file is under it or make_dir made it, and a file or folder needs its folder to
// exist, as on disk. The root and the working folder are "/" at first.
export function memFiles(files) {
	let cwd = '';   // the working folder as a key: no slashes at the ends, '' for the root
	// a path as the map's key: from cwd unless it starts with '/', with . and .. resolved
	const key = (p) => {
		const out = [];
		for (const part of (p.startsWith('/') ? p : `${cwd}/${p}`).split('/')) {
			if (part === '..') out.pop();
			else if (part !== '' && part !== '.') out.push(part);
		}
		return out.join('/');
	};
	// a file's time is when the page got or wrote it
	const times = new Map();
	const dirs = new Set(['tmp']);   // temp_dir()
	const loaded = Date.now() / 1000;
	const under = (k) => (k === '' ? '' : `${k}/`);
	const isDir = (k) => {
		if (k === '' || dirs.has(k)) return true;
		for (const f of files.keys()) if (f.startsWith(`${k}/`)) return true;
		return false;
	};
	// the folder a key is in; it must exist for the key to be made
	const parentOk = (k) => isDir(k.slice(0, Math.max(0, k.lastIndexOf('/'))));
	// the folders above a key become real, so they stay when the last file in them goes
	const keepParents = (k) => { for (let i = k.indexOf('/'); i >= 0; i = k.indexOf('/', i + 1)) dirs.add(k.slice(0, i)); };
	// the names directly under folder key k, with whether each is a folder
	const children = (k) => {
		const pre = under(k), found = new Map();
		for (const f of [...files.keys(), ...dirs]) {
			if (!f.startsWith(pre) || f === k) continue;
			const rest = f.slice(pre.length), slash = rest.indexOf('/');
			const name = slash < 0 ? rest : rest.slice(0, slash);
			if (slash >= 0 || dirs.has(f)) found.set(name, true);
			else if (!found.has(name)) found.set(name, false);
		}
		return found;
	};
	return {
		size(p) { const d = files.get(key(p)); return d ? d.length : -1; },
		mtime(p) { const k = key(p); return files.has(k) ? times.get(k) ?? loaded : null; },
		readAt(p, off, n) { const d = files.get(key(p)); return d ? d.subarray(Math.min(off, d.length), Math.min(off + n, d.length)) : null; },
		mkdir(p) { const k = key(p); if (files.has(k) || !parentOk(k)) return isDir(k); dirs.add(k); return true; },
		read(p) { return files.get(key(p)) || null; },
		write(p, b) { const k = key(p); if (k === '' || isDir(k) || !parentOk(k)) return false; files.set(k, b); times.set(k, Date.now() / 1000); return true; },
		remove(p) { const k = key(p); if (!files.has(k)) return false; keepParents(k); return files.delete(k); },
		kind(p) { const k = key(p); return files.has(k) ? 1 : isDir(k) ? 2 : 0; },
		list(p) {
			const k = key(p);
			if (!isDir(k)) return null;
			return [...children(k)].map(([name, dir]) => ({ name, isDir: dir }));
		},
		rename(a, b) {
			const from = key(a), to = key(b);
			if (from === '' || to === from) return from !== '';
			if (!parentOk(to) || (!files.has(from) && !isDir(from))) return false;
			keepParents(from);
			if (files.has(from)) {
				if (isDir(to)) return false;
				files.set(to, files.get(from)); times.set(to, times.get(from) ?? loaded);
				files.delete(from); times.delete(from);
				return true;
			}
			if (!isDir(from) || files.has(to) || to.startsWith(`${from}/`) || (isDir(to) && children(to).size > 0)) return false;
			// a folder moves with everything under it
			for (const f of [...files.keys()]) {
				if (f.startsWith(`${from}/`)) {
					const n = to + f.slice(from.length);
					files.set(n, files.get(f)); times.set(n, times.get(f) ?? loaded); files.delete(f); times.delete(f);
				}
			}
			for (const d of [...dirs]) if (d === from || d.startsWith(`${from}/`)) { dirs.delete(d); dirs.add(to + d.slice(from.length)); }
			dirs.add(to);
			return true;
		},
		rmdir(p) {
			const k = key(p);
			if (k === '' || files.has(k) || !isDir(k) || children(k).size > 0) return false;
			dirs.delete(k);
			return true;
		},
		chdir(p) { const k = key(p); if (!isDir(k)) return false; cwd = k; return true; },
		cwd() { return `/${cwd}`; },
	};
}

// ---- the page's services and typed text ----

// What std/web asks of the page: the canvas's cursor, the title, the clipboard, the theme.
function page(canvas) {
	return {
		setCursor(name) { if (canvas) canvas.style.cursor = name; },
		setTitle(s) { document.title = s; },
		// writeText needs a recent user gesture, which the Ctrl+C a frame ago is; else a copy command
		clipboardWrite(s) {
			const viaCommand = () => {
				const put = (e) => { e.clipboardData.setData('text/plain', s); e.preventDefault(); };
				document.addEventListener('copy', put, { once: true });
				try { document.execCommand('copy'); } finally { document.removeEventListener('copy', put); }
			};
			if (navigator.clipboard?.writeText) navigator.clipboard.writeText(s).catch(viaCommand); else viaCommand();
		},
		prefersDark() { return !!window.matchMedia?.('(prefers-color-scheme: dark)').matches; },
	};
}

// Whether a key down types its e.key: one character, and no Ctrl or Meta shortcut (AltGr, which
// Windows reports as Ctrl+Alt, still types). Dead keys and an IME's "Process" are not one character.
function typed(e) {
	if ([...e.key].length !== 1) return false;
	return !(e.ctrlKey || e.metaKey) || e.getModifierState?.('AltGraph');
}

// ---- std/fetch: the page's fetch, in the shape core.mjs asks of io.fetch ----

// A relative URL is relative to base, the page. fetchFn is the page's fetch, or a stand-in for tests.
export function pageFetch(fetchFn = (...a) => fetch(...a), base = globalThis.location?.href) {
	return async (url, { method, headers, body, signal }) => {
		let target;
		try { target = new URL(url, base); } catch (e) { throw Object.assign(new Error(e.message), { name: 'BadUrl' }); }
		try {
			const r = await fetchFn(target.href, { method, headers, body, signal });
			return { status: r.status, headers: [...r.headers], body: new Uint8Array(await r.arrayBuffer()) };
		} catch (e) {
			throw signal.aborted ? signal.reason : e;   // an AbortError; the reason says whether it was the timeout
		}
	};
}

// ---- std/tui: a terminal on the page, such as xterm.js ----

// The terminal std/tui draws on, over term: { write(bytes), cols, rows, onOpen(modes) and onClose() optional },
// which an xterm.js Terminal already is. What the user types goes to pushInput, as a string or bytes:
//   const t = terminal(xterm);
//   xterm.onData((s) => t.pushInput(s));
//   run({ wasm: 'app.wasm', terminal: t, canvas: null });
// The program runs on the page's thread, so no input arrives while it runs: a read takes what is queued and
// never waits. Run the frames from web::run with Frame(wait = some(0.0)), so each animation frame polls once.
// A read that would wait for ever with nothing queued throws, since nothing could ever come; a wait of some
// milliseconds gives what is queued at once.
export function terminal(term) {
	const enc = new TextEncoder();
	let queue = [];   // Uint8Arrays, oldest first
	return {
		pushInput(data) { queue.push(typeof data === 'string' ? enc.encode(data) : new Uint8Array(data)); },
		open(modes) { queue = []; term.onOpen?.(modes); },
		close() { term.onClose?.(); },
		size() { return [term.cols, term.rows]; },
		write(b) { term.write(b); return true; },
		read(cap, ms) {
			if (!queue.length) {
				if (ms < 0) throw new Error('std/tui waits for input for ever, which a page cannot do: run the frames from web::run with Frame(wait = some(0.0))');
				return new Uint8Array(0);
			}
			const out = new Uint8Array(Math.min(cap, queue.reduce((n, b) => n + b.length, 0)));
			let n = 0;
			while (n < out.length) {
				const b = queue[0], k = Math.min(b.length, out.length - n);
				out.set(b.subarray(0, k), n);
				n += k;
				if (k === b.length) queue.shift(); else queue[0] = b.subarray(k);
			}
			return out;
		},
	};
}

// the program's arguments from the page's query: ?a&b=1 is ["a", "b=1"]
function queryArgs() {
	const q = location.search.slice(1);
	return q ? q.split('&').map((s) => decodeURIComponent(s.replace(/\+/g, ' '))) : [];
}

// terminal: for std/tui, from terminal() above
export async function run({ wasm, preload: paths = [], canvas = document.querySelector('canvas'), panel = document.getElementById('panic'), terminal: term = null }) {
	const errText = [];
	// output goes to the console a line at a time
	const pending = { 1: '', 2: '' };
	const dec = { 1: new TextDecoder(), 2: new TextDecoder() };
	function write(fd, b) {
		const s = pending[fd] + dec[fd].decode(b, { stream: true });
		const lines = s.split('\n');
		pending[fd] = lines.pop();
		for (const l of lines) { if (fd === 2) { console.error(l); errText.push(l); } else console.log(l); }
	}
	function flushOut() { for (const fd of [1, 2]) if (pending[fd]) write(fd, new TextEncoder().encode('\n')); }
	function fail(text) {
		flushOut();
		if (panel) { panel.textContent = text; panel.style.display = 'block'; }
	}

	let host;
	try {
		const [files, bytes] = await Promise.all([preload(paths), fetch(wasm).then((r) => {
			if (!r.ok) throw new Error(`cannot load ${r.url || wasm}: ${r.status} ${r.statusText}`);
			return r.arrayBuffer();
		})]);
		const io = { write, files: memFiles(files), stdin: () => new Uint8Array(0), now: () => performance.now() / 1000, detach: true, page: page(canvas), fetch: pageFetch(), terminal: term };
		host = createHost({ argv: [wasm, ...queryArgs()], io, libs, canvas });
		await host.instantiate(bytes);
	} catch (e) { fail(String(e)); throw e; }

	const pos = (e) => {
		const r = canvas.getBoundingClientRect();
		return [(e.clientX - r.left) * (canvas.width / (r.width || 1)), (e.clientY - r.top) * (canvas.height / (r.height || 1))];
	};
	const mods = (e) => (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);
	// the backing store follows the canvas's CSS size in device pixels
	function fit(quiet) {
		const dpr = window.devicePixelRatio || 1;
		const w = Math.max(1, Math.round(canvas.clientWidth * dpr)), h = Math.max(1, Math.round(canvas.clientHeight * dpr));
		if (w === canvas.width && h === canvas.height) return;
		canvas.width = w; canvas.height = h;
		if (quiet) host.setCanvasSize(w, h, dpr); else host.resize(w, h, dpr);
	}
	if (canvas) {
		fit(true);
		host.setCanvasSize(canvas.width, canvas.height, window.devicePixelRatio || 1);
		window.addEventListener('resize', () => fit(false));
		const scrolls = new Set([32, 37, 38, 39, 40]);
		const key = (down) => (e) => {
			host.key(e.keyCode, down, mods(e));
			if (down && typed(e)) { host.text(e.key); e.preventDefault(); }   // also keeps Firefox's quick find shut
			else if (scrolls.has(e.keyCode)) e.preventDefault();
		};
		window.addEventListener('keydown', key(true));
		window.addEventListener('keyup', key(false));
		canvas.addEventListener('mousemove', (e) => host.mouseMove(...pos(e)));
		canvas.addEventListener('mousedown', (e) => { canvas.focus(); host.mouseButton(e.button, true, ...pos(e)); });
		window.addEventListener('mouseup', (e) => host.mouseButton(e.button, false, ...pos(e)));
		canvas.addEventListener('wheel', (e) => { host.wheel(e.deltaX, e.deltaY); e.preventDefault(); }, { passive: false });
		canvas.addEventListener('contextmenu', (e) => e.preventDefault());
		// preventDefault: no page scroll or zoom, no long-press menu, no mouse events made up after
		const touch = (phase) => (e) => { for (const t of e.changedTouches) host.touch(t.identifier, phase, ...pos(t), e.timeStamp); e.preventDefault(); };
		canvas.addEventListener('touchstart', touch(0), { passive: false });
		canvas.addEventListener('touchmove', touch(1), { passive: false });
		canvas.addEventListener('touchend', touch(2), { passive: false });
		canvas.addEventListener('touchcancel', touch(3), { passive: false });
		window.addEventListener('paste', (e) => { host.paste(e.clipboardData?.getData('text/plain') ?? ''); e.preventDefault(); });
		window.addEventListener('focus', () => host.focus(true));
		window.addEventListener('blur', () => host.focus(false));
	}

	function finish(code) {
		flushOut();
		if (code !== 0) fail(errText.join('\n') || `exit code ${code}`);
	}
	function guarded(fn) {
		try { return fn(); } catch (e) { fail(errText.concat(String(e && e.stack || e)).join('\n')); throw e; }
	}
	const code = guarded(() => host.start());
	if (code !== null) { finish(code); return; }
	let last = null;
	const tick = (t) => {
		const dt = last === null ? 0 : (t - last) / 1000;
		last = t;
		const c = guarded(() => host.frame(dt));
		if (c === null) requestAnimationFrame(tick); else finish(c);
	};
	requestAnimationFrame(tick);
}
