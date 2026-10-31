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

// os:: files over an in-memory map: reads stay synchronous, writes last until the page closes
export function memFiles(files) {
	const key = (p) => p.replace(/^(\.\/)+/, '');
	// a file's time is when the page got or wrote it; folders are implied by the paths
	const times = new Map();
	const loaded = Date.now() / 1000;
	return {
		size(p) { const d = files.get(key(p)); return d ? d.length : -1; },
		mtime(p) { return files.has(key(p)) ? times.get(key(p)) ?? loaded : null; },
		readAt(p, off, n) { const d = files.get(key(p)); return d ? d.subarray(Math.min(off, d.length), Math.min(off + n, d.length)) : null; },
		mkdir() { return true; },
		read(p) { return files.get(key(p)) || null; },
		write(p, b) { files.set(key(p), b); times.set(key(p), Date.now() / 1000); return true; },
		remove(p) { return files.delete(key(p)); },
	};
}

// the program's arguments from the page's query: ?a&b=1 is ["a", "b=1"]
function queryArgs() {
	const q = location.search.slice(1);
	return q ? q.split('&').map((s) => decodeURIComponent(s.replace(/\+/g, ' '))) : [];
}

export async function run({ wasm, preload: paths = [], canvas = document.querySelector('canvas'), panel = document.getElementById('panic') }) {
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
		const [files, bytes] = await Promise.all([preload(paths), fetch(wasm).then((r) => r.arrayBuffer())]);
		const io = { write, files: memFiles(files), stdin: () => new Uint8Array(0), now: () => performance.now() / 1000, detach: true };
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
		if (quiet) host.setCanvasSize(w, h); else host.resize(w, h);
	}
	if (canvas) {
		fit(true);
		host.setCanvasSize(canvas.width, canvas.height);
		window.addEventListener('resize', () => fit(false));
		const scrolls = new Set([32, 37, 38, 39, 40]);
		const key = (down) => (e) => { host.key(e.keyCode, down, mods(e)); if (scrolls.has(e.keyCode)) e.preventDefault(); };
		window.addEventListener('keydown', key(true));
		window.addEventListener('keyup', key(false));
		canvas.addEventListener('mousemove', (e) => host.mouseMove(...pos(e)));
		canvas.addEventListener('mousedown', (e) => { canvas.focus(); host.mouseButton(e.button, true, ...pos(e)); });
		window.addEventListener('mouseup', (e) => host.mouseButton(e.button, false, ...pos(e)));
		canvas.addEventListener('wheel', (e) => { host.wheel(e.deltaX, e.deltaY); e.preventDefault(); }, { passive: false });
		canvas.addEventListener('contextmenu', (e) => e.preventDefault());
		const touch = (phase) => (e) => { for (const t of e.changedTouches) host.touch(t.identifier, phase, ...pos(t)); e.preventDefault(); };
		canvas.addEventListener('touchstart', touch(0), { passive: false });
		canvas.addEventListener('touchmove', touch(1), { passive: false });
		canvas.addEventListener('touchend', touch(2), { passive: false });
		canvas.addEventListener('touchcancel', touch(2), { passive: false });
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
