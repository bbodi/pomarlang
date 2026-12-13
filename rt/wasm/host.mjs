// Runs a pomarlang program compiled for wasm32 under Node:
//   node rt/wasm/host.mjs prog.wasm [args...]
// The imports are core.mjs's; this file gives them node's files, output and clock.
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { Worker, MessageChannel, receiveMessageOnPort } from 'node:worker_threads';
import { createHost } from './core.mjs';
import runtimeLibs from './libs.js';

const [, , wasmPath, ...args] = process.argv;
if (!wasmPath) { console.error('usage: node host.mjs prog.wasm [args...]'); process.exit(2); }

// the program's #js_source libraries: pomar build lists them in prog.libs.mjs beside prog.wasm. They come
// after the runtime's, so one of theirs replaces a runtime import of the same name
const ownLibs = wasmPath.replace(/\.wasm$/, '') + '.libs.mjs';
const libs = fs.existsSync(ownLibs) ? [...runtimeLibs, ...(await import(pathToFileURL(path.resolve(ownLibs)).href)).default] : runtimeLibs;

// stdout and stderr in order: stderr flushes what stdout holds first
const out = [[], []];
function flush(i) {
	if (out[i].length) { fs.writeSync(i + 1, Buffer.concat(out[i])); out[i] = []; }
}
const io = {
	write(fd, b) { out[fd - 1].push(b); if (fd === 2) { flush(0); flush(1); } },
	files: {
		size(p) { try { return fs.statSync(p).size; } catch { return -1; } },
		read(p) { try { return fs.readFileSync(p); } catch { return null; } },
		write(p, b) { try { fs.writeFileSync(p, b); return true; } catch { return false; } },
		remove(p) { try { fs.unlinkSync(p); return true; } catch { return false; } },
		mtime(p) { try { return fs.statSync(p).mtimeMs / 1000; } catch { return null; } },
		readAt(p, off, n) {
			let fd;
			try {
				fd = fs.openSync(p, 'r');
				const b = Buffer.alloc(n);
				let got = 0, r;
				while (got < n && (r = fs.readSync(fd, b, got, n - got, off + got)) > 0) got += r;
				return b.subarray(0, got);
			} catch { return null; } finally { if (fd !== undefined) fs.closeSync(fd); }
		},
		kind(p, follow) {
			try { const st = follow ? fs.statSync(p) : fs.lstatSync(p); return st.isDirectory() ? 2 : st.isFile() ? 1 : 3; } catch { return 0; }
		},
		list(p) { try { return fs.readdirSync(p, { withFileTypes: true }).map((e) => ({ name: e.name, isDir: e.isDirectory() })); } catch { return null; } },
		rename(a, b) { try { fs.renameSync(a, b); return true; } catch { return false; } },
		rmdir(p) { try { fs.rmdirSync(p); return true; } catch { return false; } },
		chdir(p) { try { process.chdir(p); return true; } catch { return false; } },
		cwd() { return process.cwd(); },
		mkdir(p) { try { fs.mkdirSync(p); return true; } catch { try { return fs.statSync(p).isDirectory(); } catch { return false; } } },
	},
	env: { get: (n) => process.env[n] ?? null, set: (n, v) => { process.env[n] = v; return true; } },
	tmpdir: () => os.tmpdir(),
	stdin() { try { return fs.readFileSync(0); } catch { return new Uint8Array(0); } },
	now: () => performance.now() / 1000,
	detach: false,
	fetch: fetchNow,
};
// A wasm program has '/' paths on every OS. Under Windows the folders it asks for go in as /C:/x, which is
// absolute to it, and a path that comes back in that form loses its first slash.
if (process.platform === 'win32') {
	const toGuest = (p) => '/' + p.replace(/\\/g, '/');
	const toHost = (p) => (typeof p === 'string' && /^\/[A-Za-z]:\//.test(p) ? p.slice(1) : p);
	for (const [name, f] of Object.entries(io.files)) io.files[name] = (...a) => f(...a.map(toHost));
	io.files.cwd = () => toGuest(process.cwd());
	io.tmpdir = () => toGuest(os.tmpdir());
}

// ---- std/fetch: node's fetch, waited for ----

// The program cannot give node's event loop a turn, so a worker thread fetches and this one sleeps in
// Atomics.wait until it answers: a request is done when it is sent, as natively.
let fetcher = null;
function fetchNow(url, { method, headers, body, timeout }) {
	if (!fetcher) {
		const { port1, port2 } = new MessageChannel();
		const flag = new Int32Array(new SharedArrayBuffer(4));
		const worker = new Worker(FETCH_WORKER, { eval: true, workerData: { port: port2, flag }, transferList: [port2] });
		worker.unref();
		fetcher = { worker, port: port1, flag };
	}
	Atomics.store(fetcher.flag, 0, 0);
	fetcher.worker.postMessage({ url, method, headers, body, timeout });
	// the worker times the fetch out itself; this is for a worker that died
	if (Atomics.wait(fetcher.flag, 0, 0, (timeout + 5) * 1000) === 'timed-out') {
		fetcher.worker.terminate();
		fetcher = null;
		throw Object.assign(new Error('the fetch worker did not answer'), { name: 'TimeoutError' });
	}
	const m = receiveMessageOnPort(fetcher.port).message;
	if (m.error) throw Object.assign(new Error(m.error.message), { name: m.error.name });
	return m.answer;
}
const FETCH_WORKER = `
const { parentPort, workerData: { port, flag } } = require('node:worker_threads');
parentPort.on('message', async ({ url, method, headers, body, timeout }) => {
	let m;
	try {
		try { new URL(url); } catch (e) { throw Object.assign(new Error(e.message), { name: 'BadUrl' }); }
		const r = await fetch(url, { method, headers, body, signal: AbortSignal.timeout(timeout * 1000) });
		m = { answer: { status: r.status, headers: [...r.headers], body: new Uint8Array(await r.arrayBuffer()) } };
	} catch (e) {
		m = { error: { name: e.name, message: String(e.cause?.message ?? e.message) } };
	}
	port.postMessage(m);
	Atomics.store(flag, 0, 1);
	Atomics.notify(flag, 0);
});
`;

const host = createHost({ argv: [wasmPath, ...args], io, libs });
await host.instantiate(fs.readFileSync(wasmPath));
let code;
try { code = host.start(); }
finally { flush(0); flush(1); }
process.exitCode = code;
