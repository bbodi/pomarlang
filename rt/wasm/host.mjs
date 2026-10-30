// Runs a pomarlang program compiled for wasm32 under Node:
//   node rt/wasm/host.mjs prog.wasm [args...]
// The program imports a small host interface: output, files, arguments, time, math.
import fs from 'node:fs';

const [, , wasmPath, ...args] = process.argv;
if (!wasmPath) { console.error('usage: node host.mjs prog.wasm [args...]'); process.exit(2); }

class Exit { constructor(code) { this.code = code; } }
let memory;
const u8 = () => new Uint8Array(memory.buffer);
const dv = () => new DataView(memory.buffer);
const str = (p, n) => Buffer.from(memory.buffer, Number(p), Number(n)).toString('latin1');
const bytes = (p, n) => Buffer.from(memory.buffer, Number(p), Number(n));
const enc = new TextEncoder();
const argv = [wasmPath, ...args].map((a) => Buffer.from(a, 'utf8'));
let stdinData = null;

const out = [[], []];
function flush(fd) {
	if (out[fd].length) { fs.writeSync(fd + 1, Buffer.concat(out[fd])); out[fd] = []; }
}

const f32 = (f) => (x, y) => Math.fround(f(x, y));
const env = {
	host_write(fd, p, n) { out[Number(fd) === 2 ? 1 : 0].push(Buffer.from(bytes(p, n))); if (Number(fd) === 2) { flush(0); flush(1); } },
	host_exit(code) { throw new Exit(Number(code)); },
	host_fmt_f64(v, prec, buf) {
		let s;
		if (prec >= 0n) s = v.toFixed(Number(prec));
		else {
			if (Number.isInteger(v) && Math.abs(v) < 1e21) s = v.toFixed(1);
			else s = String(v).replace('e+', 'e+');
		}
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
	host_file_size(p, n) { try { return BigInt(fs.statSync(str(p, n)).size); } catch { return -1n; } },
	host_file_read(p, n, dst) {
		try { const d = fs.readFileSync(str(p, n)); u8().set(d, Number(dst)); return BigInt(d.length); } catch { return -1n; }
	},
	host_file_write(p, n, data, len) {
		try { fs.writeFileSync(str(p, n), bytes(data, len)); return 1n; } catch { return 0n; }
	},
	host_file_remove(p, n) { try { fs.unlinkSync(str(p, n)); return 1n; } catch { return 0n; } },
	host_stdin_size() { if (!stdinData) { try { stdinData = fs.readFileSync(0); } catch { stdinData = Buffer.alloc(0); } } return BigInt(stdinData.length); },
	host_stdin_read(dst) { u8().set(stdinData, Number(dst)); },
	host_argc() { return BigInt(argv.length); },
	host_arg_len(i) { return BigInt(argv[Number(i)].length); },
	host_arg_copy(i, dst) { u8().set(argv[Number(i)], Number(dst)); },
	host_now() { return performance.now() / 1000; },
	sqrt: Math.sqrt, sin: Math.sin, cos: Math.cos, tan: Math.tan, asin: Math.asin, acos: Math.acos,
	atan: Math.atan, atan2: Math.atan2, floor: Math.floor, ceil: Math.ceil, round: Math.round,
	pow: Math.pow, exp: Math.exp, log: Math.log, fmod: (a, b) => a % b,
	abs: (x) => Math.abs(x) | 0, fabs: Math.abs, fabsf: Math.abs, labs: (x) => (x < 0n ? -x : x),
	sqrtf: f32(Math.sqrt), sinf: f32(Math.sin), cosf: f32(Math.cos), tanf: f32(Math.tan),
	asinf: f32(Math.asin), acosf: f32(Math.acos), atanf: f32(Math.atan), atan2f: f32(Math.atan2),
	floorf: f32(Math.floor), ceilf: f32(Math.ceil), roundf: f32(Math.round), powf: f32(Math.pow),
	expf: f32(Math.exp), logf: f32(Math.log), fmodf: f32((a, b) => a % b),
};

const mod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const missing = WebAssembly.Module.imports(mod).filter((i) => i.module === 'env' && !(i.name in env));
for (const m of missing) env[m.name] = () => { throw new Error(`the host has no ${m.name}`); };
const inst = await WebAssembly.instantiate(mod, { env });
memory = inst.exports.memory;
let code = 0;
try { inst.exports.pmr_start(); }
catch (e) { if (e instanceof Exit) code = e.code; else { flush(0); flush(1); throw e; } }
flush(0); flush(1);
process.exitCode = code;
