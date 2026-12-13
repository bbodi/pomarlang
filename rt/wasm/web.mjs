// The browser half of pomar.js (pomar build --target web writes core.mjs, then this file, as
// pomar.js). index.html calls run(); nothing here touches the page until then.
import libs from './libs.js';

// fetches the --preload files into a map, keyed by the path the program opens
export async function preload(paths, fetchFn = fetch) {
	const files = new Map();
	await Promise.all(paths.map(async (p) => {
		const r = await fetchFn(p.split('/').map(encodeURIComponent).join('/'));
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
