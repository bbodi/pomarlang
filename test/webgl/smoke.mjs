// rt/wasm/webgl.mjs without a program: it provides exactly the calls vendor/gl/loader.c leaves to the
// host, each one reaches a WebGL2 method with arguments of the right kinds, and desktop GLSL is
// rewritten as GLSL ES. Prints failures; exits 1 if any.
import fs from 'node:fs';
import webgl, { glslES } from '../../rt/wasm/webgl.mjs';
import { fakeCanvas } from './fake.mjs';

let failed = 0;
const fail = (msg) => { console.log('FAIL ' + msg); failed++; };

const loader = fs.readFileSync(new URL('../../vendor/gl/loader.c', import.meta.url), 'utf8');
const at = loader.indexOf('imported from the host as');
const want = loader.slice(at, loader.indexOf('*/', at)).split(/\s+/).filter((w) => /^gl[A-Z]/.test(w));

const log = [];
const memory = new WebAssembly.Memory({ initial: 1 });
const h = {
	memory: () => memory,
	u8: () => new Uint8Array(memory.buffer),
	dv: () => new DataView(memory.buffer),
	str: (p, n) => Buffer.from(memory.buffer, p, n).toString('latin1'),
	canvas: fakeCanvas(log),
};
const env = webgl(h);
const have = Object.keys(env).filter((k) => k.startsWith('pomar_')).map((k) => k.slice(6));
if (want.length < 200) fail(`loader.c lists only ${want.length} imported calls`);
for (const n of want) if (!have.includes(n)) fail(`webgl.mjs lacks ${n}, which loader.c imports`);
for (const n of have) if (!want.includes(n)) fail(`webgl.mjs has ${n}, which loader.c does not import`);
for (const n of want) if (env[n] !== env['pomar_' + n]) fail(`webgl.mjs has no ${n} beside pomar_${n}`);

// every call once with every argument 1, after one object of each kind exists as 1
const zero = () => new Uint8Array(memory.buffer).fill(0);
for (const g of want.filter((n) => /^gl(Gen|Create)/.test(n))) env['pomar_' + g](1, 64);
env.pomar_glFenceSync(0x9117, 0);
env.pomar_glGetUniformLocation(1, 0);
const order = [...want.filter((n) => !/^glDelete/.test(n)), ...want.filter((n) => /^glDelete/.test(n))];
for (const n of order) {
	zero();
	const f = env['pomar_' + n];
	try { f(...Array(f.length).fill(1)); } catch (e) { fail(`${n}: ${e.message}`); }
}

zero();
try { env.pmr_gl_unavailable(16, new TextEncoder().encodeInto('glPolygonMode', h.u8().subarray(16)).written); fail('pmr_gl_unavailable returned'); }
catch (e) { if (e.message !== 'not available in WebGL2: glPolygonMode') fail(`pmr_gl_unavailable: ${e.message}`); }
const n = env.pmr_gl_string(0x1F02, -1, 100, 64);
if (h.str(100, n) !== 'WebGL 2.0 (fake)') fail(`glGetString(VERSION) gave ${h.str(100, n)}`);
if (env.pmr_gl_string(0x1F03, 1, 100, 64) !== 'GL_OES_texture_float_linear'.length) fail('glGetStringi(EXTENSIONS, 1)');
if (env.pmr_gl_string(0x1F03, 5, 100, 64) !== -1) fail('glGetStringi past the last extension');
if (env.pmr_gl_string(0x1F02, -1, 100, 5) !== 5) fail('glGetString does not stop at cap');

const cases = [
	['#version 330 core\nin vec2 p;\nvoid main() {}\n', /^#version 300 es\nprecision highp float;.*\n#line 2\nin vec2 p;\n/],
	['#version 430\n#extension GL_ARB_foo : enable\nvoid main() {}', /^#version 300 es\n#extension GL_ARB_foo : enable\nprecision .*\n#line 3\nvoid main/],
	['#version 300 es\nvoid main() {}', /^#version 300 es\nvoid main\(\) \{\}$/],
	['#version 120\nvoid main() {}', /^#version 120\n/],
	['// a comment\n#version 330\nvoid main() {}', /^#version 300 es\n\/\/ a comment\n\nprecision .*\n#line 3\nvoid main/],
	['void main() {}', /^void main/],
];
for (const [src, re] of cases) if (!re.test(glslES(src))) fail(`glslES(${JSON.stringify(src)}) = ${JSON.stringify(glslES(src))}`);

const none = webgl({ ...h, canvas: null });
try { none.pomar_glClear(0); fail('no canvas, yet glClear worked'); }
catch (e) { if (!/no canvas/.test(e.message)) fail(`no canvas: ${e.message}`); }

// has_context answers 0 where a GL call would throw, and recovers when a context appears or returns
if (env.pmr_gl_has_context() !== 1) fail('has_context is not 1 on a live context');
if (none.pmr_gl_has_context() !== 0) fail('has_context is not 0 without a canvas');
const hasContext = (getContext) => webgl({ ...h, canvas: { getContext } }).pmr_gl_has_context();
if (hasContext(() => null) !== 0) fail('has_context is not 0 without WebGL2');
if (hasContext(() => ({ isContextLost: () => true })) !== 0) fail('has_context is not 0 on a lost context');
try { if (hasContext(() => { throw new Error('transferred'); }) !== 0) fail('has_context is not 0 when getContext throws'); }
catch (e) { fail(`has_context threw: ${e.message}`); }
let ready = false, lost = false;
const rec = webgl({ ...h, canvas: { getContext: () => ready ? { isContextLost: () => lost } : null } });
if (rec.pmr_gl_has_context() !== 0) fail('has_context should be 0 before context is ready');
ready = true;
if (rec.pmr_gl_has_context() !== 1) fail('has_context should recover once getContext returns a context');
lost = true;
if (rec.pmr_gl_has_context() !== 0) fail('has_context should be 0 while context is lost');
lost = false;
if (rec.pmr_gl_has_context() !== 1) fail('has_context should recover once context is restored');

if (failed) process.exit(1);
console.log(`${want.length} calls ok`);
