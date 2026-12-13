// The imports of page/page.pmr's externs: (h) => ({ name(args) { ... } }). h.str(p, n) reads the
// program's text; an int arrives and goes back as a BigInt. Under node there is no document, so
// every call that touches the page checks first. The button appears when the program first asks
// for its clicks.
import { line, button } from './dom.mjs';

const hasPage = typeof document !== 'undefined';
let clicks = 0;
let label = null;

export default (h) => ({
	page_say(p, n) { if (hasPage) line(h.str(p, n)); },
	page_language(dst, cap) {
		const text = new TextEncoder().encode(globalThis.navigator?.language ?? 'unknown');
		if (text.length <= Number(cap)) h.u8().set(text, Number(dst));
		return BigInt(text.length);
	},
	page_clicks() {
		if (hasPage && !label) label = button('Click me', () => { clicks += 1; });
		return BigInt(clicks);
	},
	page_set_label(p, n) { if (label) label.textContent = h.str(p, n); },
});
