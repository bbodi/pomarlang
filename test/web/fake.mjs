// A browser stand-in for test/web.sh: loads a --target web folder's pomar.js under node, preloads
// what index.html lists from the folder, and drives frames by hand, injecting events between them.
//   node test/web/fake.mjs outdir
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const dir = process.argv[2];
const { createHost, preload, memFiles, pageFetch } = await import(pathToFileURL(path.resolve(dir, 'pomar.js')));
const html = fs.readFileSync(path.join(dir, 'index.html'), 'utf8');
const m = /run\(\{ wasm: ("[^"]*"), preload: (\[.*?\]) \}\)/.exec(html);
const wasm = JSON.parse(m[1]), list = JSON.parse(m[2]);
const fakeFetch = async (url) => {
	const p = path.join(dir, decodeURIComponent(url));
	return fs.existsSync(p) ? { ok: true, arrayBuffer: async () => fs.readFileSync(p) } : { ok: false, status: 404 };
};
// ---- std/fetch: a stand-in network that answers from a table, each answer a turn of the event loop later ----
const pageUrl = 'http://page.test/app/index.html';
const bigBody = new Uint8Array(600000).map((_, i) => 97 + (i % 26));
async function network(url, { method, headers, body, signal }) {
	await new Promise((r) => setTimeout(r, 0));
	const u = new URL(url), sent = new Headers(headers);
	const answer = (status, type, data) => new Response(data, { status, headers: { 'Content-Type': type } });
	switch (u.href) {
	case 'http://page.test/state': return answer(200, 'application/json', '{"jobs":3}');
	case 'http://page.test/app/more': return answer(200, 'text/plain', 'relative to the page');
	case 'http://other.test/x': return answer(200, 'text/plain', 'another origin');
	case 'http://page.test/big': return answer(200, 'application/octet-stream', bigBody);
	case 'http://page.test/cmd': {
		const text = new TextDecoder().decode(body);
		return answer(200, 'text/plain', `${method} ${sent.get('content-type') ?? '-'} ${sent.get('x-token') ?? '-'} ${text}`);
	}
	case 'http://page.test/down': throw new TypeError('Failed to fetch');
	case 'http://page.test/timeout': throw Object.assign(new Error('signal timed out'), { name: 'TimeoutError' });
	case 'http://page.test/slow': return new Promise((_, reject) => signal.addEventListener('abort', () => reject(signal.reason)));
	default: return answer(404, 'text/plain', 'not here');
	}
}

const io = {
	write(fd, b) { fs.writeSync(fd, b); },
	files: memFiles(await preload(list, fakeFetch)),
	stdin: () => new Uint8Array(0),
	now: () => 0,
	detach: true,
	page: {
		setCursor(name) { fs.writeSync(1, `page cursor ${name}\n`); },
		setTitle(s) { fs.writeSync(1, `page title ${s}\n`); },
		clipboardWrite(s) { fs.writeSync(1, `page clipboard ${s}\n`); },
		prefersDark: () => true,
	},
	fetch: pageFetch(network, pageUrl),
};
// the folder's libraries, as the page takes them, and one of the test's own: their imports join env
const { default: pageLibs } = await import(pathToFileURL(path.resolve(dir, 'libs.js')));
const lib = (h) => ({ test_lib_len(p, n) { fs.writeSync(1, `lib got ${typeof p} ${typeof n} "${h.str(p, n)}", canvas ${h.canvas}, memory ${h.memory() instanceof WebAssembly.Memory}\n`); return BigInt(h.u8().length > 0); } });
const host = createHost({ argv: [wasm, 'from-query'], io, libs: [...pageLibs, lib], canvas: null });
await host.instantiate(fs.readFileSync(path.join(dir, wasm)));
host.setCanvasSize(800, 600);
let code = host.start();
fs.writeSync(1, code === null ? 'detached\n' : `main returned ${code}\n`);
// frame 1: nothing; frame 2: one of each, mouse moves merged; frame 3: more than the ring holds
const batches = [
	() => {},
	() => {
		host.key(65, true, 1 | 2); host.mouseMove(1, 2); host.mouseMove(3.5, 4); host.mouseButton(2, true, 3.5, 4);
		host.wheel(0, -120); host.touch(7, 0, 5, 6); host.touch(7, 1, 6, 6, 12.5); host.touch(7, 2, 6, 7); host.touch(8, 3, 1, 1);
		host.resize(640, 480, 2); host.focus(false); host.key(37, false, 0); host.mouseMove(9, 9);
		host.text('é€😀'); host.paste('pasted ő'); host.paste('');
	},
	() => { for (let i = 0; i < 300; i++) host.key(48 + (i % 10), true, 0); },
];
for (let i = 0; code === null && i < 100; i++) {
	if (i < batches.length) batches[i]();
	code = host.frame(1 / 60);
	await new Promise((r) => setTimeout(r, 0));   // a browser's event loop runs between frames
}
fs.writeSync(1, `exit ${code}\n`);
