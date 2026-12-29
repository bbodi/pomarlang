// A recording stand-in for a WebGL2 context, for test/webgl.sh.
//
// As a preload, `node --import ./test/webgl/fake.mjs rt/wasm/host.mjs prog.wasm`, it adds the
// imports of rt/wasm/libs.js to host.mjs's env, with a fake canvas, and writes every WebGL call to
// $PMR_WEBGL_LOG when the program ends. PMR_FAKE_NO_CANVAS=1 gives the libraries no canvas.
//
// Each method checks its arguments against the WebGL2 IDL (as far as the kinds go: integer,
// number, boolean, string, array, typed array, object of a kind, nullable or not); a wrong one
// throws, and so does a method WebGL2 does not have.
import fs from 'node:fs';
import libs from '../../rt/wasm/libs.js';

// e integer, n number, b boolean, s string, a array, v typed array, v? or null; Kind, Kind? an object
const SIGS = {
	activeTexture: 'e', attachShader: 'Program Shader', beginQuery: 'e Query', beginTransformFeedback: 'e',
	bindAttribLocation: 'Program e s', bindBuffer: 'e Buffer?', bindBufferBase: 'e e Buffer?', bindBufferRange: 'e e Buffer? e e',
	bindFramebuffer: 'e Framebuffer?', bindRenderbuffer: 'e Renderbuffer?', bindSampler: 'e Sampler?', bindTexture: 'e Texture?',
	bindTransformFeedback: 'e TransformFeedback?', bindVertexArray: 'VertexArray?', blendColor: 'n n n n', blendEquation: 'e',
	blendEquationSeparate: 'e e', blendFunc: 'e e', blendFuncSeparate: 'e e e e', blitFramebuffer: 'e e e e e e e e e e',
	bufferData: ['e e e', 'e v e e e'], bufferSubData: 'e e v e e', checkFramebufferStatus: 'e', clear: 'e',
	clearBufferfi: 'e e n e', clearBufferfv: 'e e v', clearBufferiv: 'e e v', clearBufferuiv: 'e e v', clearColor: 'n n n n',
	clearDepth: 'n', clearStencil: 'e', clientWaitSync: 'Sync e e', colorMask: 'b b b b', compileShader: 'Shader',
	compressedTexImage2D: ['e e e e e e v e e', 'e e e e e e e e'], compressedTexImage3D: ['e e e e e e e v e e', 'e e e e e e e e e'],
	compressedTexSubImage2D: ['e e e e e e e v e e', 'e e e e e e e e e'], compressedTexSubImage3D: ['e e e e e e e e e v e e', 'e e e e e e e e e e e'],
	copyBufferSubData: 'e e e e e', copyTexImage2D: 'e e e e e e e e', copyTexSubImage2D: 'e e e e e e e e',
	copyTexSubImage3D: 'e e e e e e e e e', createBuffer: '', createFramebuffer: '', createProgram: '', createQuery: '',
	createRenderbuffer: '', createSampler: '', createShader: 'e', createTexture: '', createTransformFeedback: '',
	createVertexArray: '', cullFace: 'e', deleteBuffer: 'Buffer?', deleteFramebuffer: 'Framebuffer?', deleteProgram: 'Program?',
	deleteQuery: 'Query?', deleteRenderbuffer: 'Renderbuffer?', deleteSampler: 'Sampler?', deleteShader: 'Shader?',
	deleteSync: 'Sync?', deleteTexture: 'Texture?', deleteTransformFeedback: 'TransformFeedback?', deleteVertexArray: 'VertexArray?',
	depthFunc: 'e', depthMask: 'b', depthRange: 'n n', detachShader: 'Program Shader', disable: 'e', disableVertexAttribArray: 'e',
	drawArrays: 'e e e', drawArraysInstanced: 'e e e e', drawBuffers: 'a', drawElements: 'e e e e', drawElementsInstanced: 'e e e e e',
	drawRangeElements: 'e e e e e e', enable: 'e', enableVertexAttribArray: 'e', endQuery: 'e', endTransformFeedback: '',
	fenceSync: 'e e', finish: '', flush: '', framebufferRenderbuffer: 'e e e Renderbuffer?', framebufferTexture2D: 'e e e Texture? e',
	framebufferTextureLayer: 'e e Texture? e e', frontFace: 'e', generateMipmap: 'e', getActiveAttrib: 'Program e',
	getActiveUniform: 'Program e', getActiveUniformBlockName: 'Program e', getActiveUniformBlockParameter: 'Program e e',
	getActiveUniforms: 'Program a e', getAttachedShaders: 'Program', getAttribLocation: 'Program s', getBufferParameter: 'e e',
	getBufferSubData: 'e e v e e', getError: '', getFragDataLocation: 'Program s', getFramebufferAttachmentParameter: 'e e e',
	getIndexedParameter: 'e e', getInternalformatParameter: 'e e e', getParameter: 'e', getProgramInfoLog: 'Program',
	getProgramParameter: 'Program e', getQuery: 'e e', getQueryParameter: 'Query e', getRenderbufferParameter: 'e e',
	getSamplerParameter: 'Sampler e', getShaderInfoLog: 'Shader', getShaderParameter: 'Shader e', getShaderPrecisionFormat: 'e e',
	getSupportedExtensions: '', getSyncParameter: 'Sync e', getTexParameter: 'e e', getTransformFeedbackVarying: 'Program e',
	getUniform: 'Program Location', getUniformBlockIndex: 'Program s', getUniformIndices: 'Program a', getUniformLocation: 'Program s',
	getVertexAttrib: 'e e', getVertexAttribOffset: 'e e', hint: 'e e', invalidateFramebuffer: 'e a', invalidateSubFramebuffer: 'e a e e e e',
	isBuffer: 'Buffer?', isContextLost: '', isEnabled: 'e', isFramebuffer: 'Framebuffer?', isProgram: 'Program?', isQuery: 'Query?',
	isRenderbuffer: 'Renderbuffer?', isSampler: 'Sampler?', isShader: 'Shader?', isSync: 'Sync?', isTexture: 'Texture?',
	isTransformFeedback: 'TransformFeedback?', isVertexArray: 'VertexArray?', lineWidth: 'n', linkProgram: 'Program',
	pauseTransformFeedback: '', pixelStorei: 'e e', polygonOffset: 'n n', readBuffer: 'e',
	readPixels: ['e e e e e e v', 'e e e e e e v e', 'e e e e e e e'], renderbufferStorage: 'e e e e',
	renderbufferStorageMultisample: 'e e e e e', resumeTransformFeedback: '', sampleCoverage: 'n b', samplerParameterf: 'Sampler e n',
	samplerParameteri: 'Sampler e e', scissor: 'e e e e', shaderSource: 'Shader s', stencilFunc: 'e e e', stencilFuncSeparate: 'e e e e',
	stencilMask: 'e', stencilMaskSeparate: 'e e', stencilOp: 'e e e', stencilOpSeparate: 'e e e e',
	texImage2D: ['e e e e e e e e v?', 'e e e e e e e e v e', 'e e e e e e e e e'],
	texImage3D: ['e e e e e e e e e v?', 'e e e e e e e e e v e', 'e e e e e e e e e e'], texParameterf: 'e e n', texParameteri: 'e e e',
	texStorage2D: 'e e e e e', texStorage3D: 'e e e e e e', texSubImage2D: ['e e e e e e e e v e', 'e e e e e e e e e'],
	texSubImage3D: ['e e e e e e e e e e v e', 'e e e e e e e e e e e'], transformFeedbackVaryings: 'Program a e',
	uniformBlockBinding: 'Program e e', useProgram: 'Program?', validateProgram: 'Program', vertexAttribDivisor: 'e e',
	vertexAttribI4i: 'e e e e e', vertexAttribI4iv: 'e v', vertexAttribI4ui: 'e e e e e', vertexAttribI4uiv: 'e v',
	vertexAttribIPointer: 'e e e e e', vertexAttribPointer: 'e e e b e e', viewport: 'e e e e', waitSync: 'Sync e e',
};
for (const n of ['1', '2', '3', '4']) {
	SIGS[`vertexAttrib${n}f`] = 'e' + ' n'.repeat(Number(n));
	SIGS[`vertexAttrib${n}fv`] = 'e v';
	SIGS[`uniform${n}f`] = 'Location?' + ' n'.repeat(Number(n));
	SIGS[`uniform${n}i`] = SIGS[`uniform${n}ui`] = 'Location?' + ' e'.repeat(Number(n));
	for (const t of ['f', 'i', 'ui']) SIGS[`uniform${n}${t}v`] = 'Location? v';
}
for (const m of ['2', '3', '4', '2x3', '3x2', '2x4', '4x2', '3x4', '4x3']) SIGS[`uniformMatrix${m}fv`] = 'Location? b v';

class Obj {
	constructor(kind, n) { this.kind = kind; this.n = n; this.live = true; }
	toString() { return `${this.kind}#${this.n}`; }
}

function fits(kind, x) {
	if (kind === 'e') return Number.isInteger(x);
	if (kind === 'n') return typeof x === 'number' && Number.isFinite(x);
	if (kind === 'b') return typeof x === 'boolean';
	if (kind === 's') return typeof x === 'string';
	if (kind === 'a') return Array.isArray(x);
	if (kind === 'v') return ArrayBuffer.isView(x);
	if (kind === 'v?') return x === null || ArrayBuffer.isView(x);
	const nullable = kind.endsWith('?');
	if (x === null) return nullable;
	return x instanceof Obj && x.kind === kind.replace('?', '');
}

function show(x) {
	if (x === null) return 'null';
	if (typeof x === 'number') return Number.isInteger(x) && x > 255 ? '0x' + x.toString(16) : String(x);
	if (typeof x === 'string') return JSON.stringify(x);
	if (Array.isArray(x)) return '[' + x.map(show).join(', ') + ']';
	if (ArrayBuffer.isView(x)) return x.length > 64 ? `${x.constructor.name}(memory)` : `${x.constructor.name}[${Array.from(x).join(', ')}]`;
	return String(x);
}

// A view of all of wasm memory with an offset, shown as the data it starts with.
function data(v, off, n) { return `${v.constructor.name}[${Array.from(v.subarray(off, off + Math.min(n, 16))).join(', ')}${n > 16 ? ', ...' : ''}]`; }

const SIZE = { 0x1907: 3, 0x1908: 4, 0x1903: 1 };   // RGB RGBA RED

export function fakeContext(log) {
	const counts = {};
	const make = (kind) => new Obj(kind, (counts[kind] = (counts[kind] || 0) + 1));
	const shaderSrc = new Map();
	const attached = new Map();   // program -> its shaders; a shader whose source says unlinkable fails the link
	const unlinkable = (p) => (attached.get(p) ?? []).some((s) => (shaderSrc.get(s) ?? '').includes('unlinkable'));
	const returns = {
		getError: () => 0,
		getParameter: (p) => ({ 0x1F00: 'fake vendor', 0x1F01: 'fake renderer', 0x1F02: 'WebGL 2.0 (fake)', 0x8B8C: 'WebGL GLSL ES 3.00 (fake)', 0x0BA2: new Int32Array([0, 0, 3, 2]) })[p] ?? 0,
		getSupportedExtensions: () => ['EXT_color_buffer_float', 'OES_texture_float_linear'],
		getShaderParameter: (s, p) => (p === 0x8B81 ? (shaderSrc.get(s) ?? '').startsWith('#version 300 es\n') && !(shaderSrc.get(s) ?? '').includes('oops') : 0),
		getShaderInfoLog: (s) => ((shaderSrc.get(s) ?? '').includes('oops') ? "ERROR: 0:3: 'oops' : undeclared identifier" : ''),
		getProgramParameter: (p, n) => (n === 0x8B82 ? !unlinkable(p) : 0),
		getProgramInfoLog: (p) => (unlinkable(p) ? 'error: the stages do not link (fake)' : ''),
		getUniformLocation: (p, name) => (name.startsWith('missing') ? null : new Obj('Location', `${p}:${name}`)),
		getAttribLocation: () => 0,
		checkFramebufferStatus: () => 0x8CD5,
		getActiveAttrib: () => ({ name: 'a_pos', size: 1, type: 0x8B50 }),
		getActiveUniform: () => ({ name: 'tint', size: 1, type: 0x8B52 }),
		getTransformFeedbackVarying: () => ({ name: 'v_out', size: 1, type: 0x1406 }),
		getActiveUniformBlockName: () => 'Block',
		getShaderPrecisionFormat: () => ({ rangeMin: 127, rangeMax: 127, precision: 23 }),
		getAttachedShaders: () => [],
		getUniformIndices: (p, names) => names.map((_, i) => i),
		getActiveUniforms: (p, idx) => idx.map(() => 0),
		getInternalformatParameter: () => new Int32Array([4, 2]),
		clientWaitSync: () => 0x911A,
	};
	const gl = {};
	for (const [name, sig] of Object.entries(SIGS)) {
		const alts = (Array.isArray(sig) ? sig : [sig]).map((s) => (s ? s.split(' ') : []));
		gl[name] = (...args) => {
			if (!alts.some((a) => a.length === args.length && a.every((k, i) => fits(k, args[i]))))
				throw new TypeError(`fake WebGL2: ${name}(${args.map(show).join(', ')}) does not match ${JSON.stringify(sig)}`);
			let line;
			if (name === 'bufferData' && args.length === 5) line = `bufferData(${show(args[0])}, ${data(args[1], args[3], args[4])}, ${show(args[2])})`;
			else if (name === 'bufferSubData') line = `bufferSubData(${show(args[0])}, ${show(args[1])}, ${data(args[2], args[3], args[4])})`;
			else if (name === 'texImage2D' && args.length === 10) line = `texImage2D(${args.slice(0, 8).map(show).join(', ')}, ${data(args[8], args[9], args[3] * args[4] * (SIZE[args[6]] || 4))})`;
			else line = `${name}(${args.map(show).join(', ')})`;
			log.push(line);
			if (name.startsWith('create')) return make(name.slice(6));
			if (name === 'fenceSync') return make('Sync');
			if (name.startsWith('delete') && args[0]) args[0].live = false;
			if (name.startsWith('is') && name !== 'isEnabled') return !!args[0] && args[0].live;
			if (name === 'shaderSource') shaderSrc.set(args[0], args[1]);
			if (name === 'attachShader') attached.set(args[0], [...(attached.get(args[0]) ?? []), args[1]]);
			if (name === 'readPixels' && args.length === 7) for (let i = 0; i < args[6].length; i++) args[6][i] = (i % 4 === 3) ? 255 : (Math.floor(i / 4) * 10 + (i % 4)) & 255;
			return returns[name] ? returns[name](...args) : name.startsWith('get') ? 0 : undefined;
		};
	}
	return new Proxy(gl, {
		get(t, k) {
			if (typeof k === 'string' && !(k in t)) throw new TypeError(`fake WebGL2: no method ${k}`);
			return t[k];
		},
	});
}

export function fakeCanvas(log) {
	let ctx = null;
	return {
		getContext(type) {
			if (type !== 'webgl2') throw new TypeError(`fake canvas: getContext(${type})`);
			if (!ctx) { log.push('getContext("webgl2")'); ctx = fakeContext(log); }
			return ctx;
		},
	};
}

// The preload: host.mjs instantiates the program, the libraries join its env first.
if (process.env.PMR_WEBGL_LOG !== undefined) {
	const log = [];
	const canvas = process.env.PMR_FAKE_NO_CANVAS ? null : fakeCanvas(log);
	const instantiate = WebAssembly.instantiate;
	WebAssembly.instantiate = async function (mod, imports) {
		let memory;
		const h = {
			memory: () => memory,
			u8: () => new Uint8Array(memory.buffer),
			dv: () => new DataView(memory.buffer),
			str: (p, n) => Buffer.from(memory.buffer, p, n).toString('latin1'),
			canvas,
		};
		for (const lib of libs) Object.assign(imports.env, lib(h));
		const inst = await instantiate.call(WebAssembly, mod, imports);
		memory = inst.exports.memory;
		return inst;
	};
	process.on('exit', () => { if (process.env.PMR_WEBGL_LOG) fs.writeFileSync(process.env.PMR_WEBGL_LOG, log.join('\n') + '\n'); });
}
