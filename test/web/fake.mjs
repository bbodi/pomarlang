// A browser stand-in for test/web.sh: loads a --target web folder's pomar.js under node, preloads
// what index.html lists from the folder, and drives frames by hand, injecting events between them.
//   node test/web/fake.mjs outdir
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const dir = process.argv[2];
const { createHost, preload, memFiles } = await import(pathToFileURL(path.resolve(dir, 'pomar.js')));
const html = fs.readFileSync(path.join(dir, 'index.html'), 'utf8');
const m = /run\(\{ wasm: ("[^"]*"), preload: (\[.*?\]) \}\)/.exec(html);
const wasm = JSON.parse(m[1]), list = JSON.parse(m[2]);
const fakeFetch = async (url) => {
	const p = path.join(dir, decodeURIComponent(url));
	return fs.existsSync(p) ? { ok: true, arrayBuffer: async () => fs.readFileSync(p) } : { ok: false, status: 404 };
};
const io = {
	write(fd, b) { fs.writeSync(fd, b); },
	files: memFiles(await preload(list, fakeFetch)),
	stdin: () => new Uint8Array(0),
	now: () => 0,
	detach: true,
};
// a JS library as libs.js would list it: its imports join env
const lib = (h) => ({ test_lib_len(p, n) { fs.writeSync(1, `lib got ${typeof p} ${typeof n} "${h.str(p, n)}", canvas ${h.canvas}, memory ${h.memory() instanceof WebAssembly.Memory}\n`); return BigInt(h.u8().length > 0); } });
const host = createHost({ argv: [wasm, 'from-query'], io, libs: [lib], canvas: null });
await host.instantiate(fs.readFileSync(path.join(dir, wasm)));
host.setCanvasSize(800, 600);
let code = host.start();
fs.writeSync(1, code === null ? 'detached\n' : `main returned ${code}\n`);
// frame 1: nothing; frame 2: one of each, mouse moves merged; frame 3: more than the ring holds
const batches = [
	() => {},
	() => {
		host.key(65, true, 1 | 2); host.mouseMove(1, 2); host.mouseMove(3.5, 4); host.mouseButton(2, true, 3.5, 4);
		host.wheel(0, -120); host.touch(7, 0, 5, 6); host.touch(7, 1, 6, 6); host.touch(7, 2, 6, 7);
		host.resize(640, 480); host.focus(false); host.key(37, false, 0); host.mouseMove(9, 9);
	},
	() => { for (let i = 0; i < 300; i++) host.key(48 + (i % 10), true, 0); },
];
for (let i = 0; code === null && i < 100; i++) {
	if (i < batches.length) batches[i]();
	code = host.frame(1 / 60);
}
fs.writeSync(1, `exit ${code}\n`);
