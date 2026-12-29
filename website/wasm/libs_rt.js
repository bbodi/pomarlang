// JS libraries for the wasm host: each is (h) => ({ ...env imports }), merged into env.
// h = { memory, u8, dv, str, canvas, exports }; see doc/spec/ffi.md. pomar build --target web copies this
// file and every module it imports next to pomar.js.
import webgl from './webgl.mjs?v=2';
export default [webgl];
