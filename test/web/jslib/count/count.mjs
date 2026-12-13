let clicks = 0;

export default (h) => ({
	js_count_bump() { clicks += 1; },
	js_count_get() { return BigInt(clicks); },
	js_count_sees_exports() { return h.exports().memory instanceof WebAssembly.Memory; },
});
