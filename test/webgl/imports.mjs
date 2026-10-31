// node test/webgl/imports.mjs prog.wasm: "webgl2" when every GL call the program can reach is one
// rt/wasm/webgl.mjs serves, else what is outside.
import fs from 'node:fs';
import webgl from '../../rt/wasm/webgl.mjs';

const env = webgl({ canvas: null });
const names = WebAssembly.Module.imports(new WebAssembly.Module(fs.readFileSync(process.argv[2]))).map((i) => i.name);
const outside = names.filter((n) => /^(pomar_)?gl[A-Z]/.test(n) && !(n in env));
if (names.includes('pmr_gl_unavailable')) outside.push('calls WebGL2 lacks');
console.log(outside.length ? 'outside: ' + outside.join(' ') : 'webgl2');
