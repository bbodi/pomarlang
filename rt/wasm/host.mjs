// Runs a pomarlang program compiled for wasm32 under Node:
//   node rt/wasm/host.mjs prog.wasm [args...]
// The imports are core.mjs's; this file gives them node's files, output and clock.
import fs from 'node:fs';
import os from 'node:os';
import { createHost } from './core.mjs';
import libs from './libs.js';

const [, , wasmPath, ...args] = process.argv;
if (!wasmPath) { console.error('usage: node host.mjs prog.wasm [args...]'); process.exit(2); }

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
};

const host = createHost({ argv: [wasmPath, ...args], io, libs });
await host.instantiate(fs.readFileSync(wasmPath));
let code;
try { code = host.start(); }
finally { flush(0); flush(1); }
process.exitCode = code;
