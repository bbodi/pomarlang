// What pomar's event ring (its web.mjs) leaves out of key and mouse events, told to web.c as each
// event comes: whether a key down repeats, a button event's modifiers and held buttons, a press
// cancelled, a page hidden. The listeners capture on the document, so they run before web.mjs's
// on the window writes the same event into the ring, and web.c pairs the two.
const hasPage = typeof document !== 'undefined';

// Apple's systems, where a shortcut takes Cmd: an iPad with a keyboard says it is a Mac.
export const mac = hasPage && /mac|iphone|ipad|ipod/i.test(navigator.userAgentData?.platform ?? navigator.platform ?? '');

export default (h) => {
	if (!hasPage) return { nanoui_web_mac() { return 0; } };
	// The program's exports, once they exist: an event before that has nothing to tell.
	const program = () => h.exports();
	const mods = (e) => (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);
	// Inside the page's hidden controls (web/semantics.mjs).
	const semantic = (e) => !!e.target?.closest?.('[data-nanoui-semantics]');

	document.addEventListener('keydown', (e) => {
		// A key the input method takes in the hidden editor: its text comes as the composition's.
		// web.mjs would send its key, and type it too.
		if ((e.isComposing || e.keyCode === 229) && semantic(e)) {
			e.stopPropagation();
			return;
		}
		program()?.nanoui_web_key_seen(e.keyCode, e.repeat ? 1 : 0);
	}, true);
	document.addEventListener('keyup', (e) => {
		if ((e.isComposing || e.keyCode === 229) && semantic(e)) e.stopPropagation();
	}, true);
	const button = (down) => (e) => {
		// web.mjs takes presses on the canvas and releases anywhere.
		if (down && e.target !== h.canvas) return;
		program()?.nanoui_web_button_seen(e.button, down ? 1 : 0, e.buttons, mods(e));
	};
	document.addEventListener('mousedown', button(true), true);
	document.addEventListener('mouseup', button(false), true);
	// A touch's own cancel comes through the ring.
	const cancel = (e) => {
		if (e.pointerType !== 'touch') program()?.nanoui_web_pointer_cancel();
	};
	h.canvas?.addEventListener('pointercancel', cancel);
	h.canvas?.addEventListener('lostpointercapture', (e) => { if (e.buttons !== 0) cancel(e); });
	document.addEventListener('visibilitychange', () => {
		if (document.visibilityState === 'hidden') program()?.nanoui_web_page_hidden();
	});
	return { nanoui_web_mac() { return mac ? 1 : 0; } };
};
