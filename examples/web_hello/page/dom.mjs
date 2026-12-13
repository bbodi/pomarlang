// Elements over the page's canvas, in a panel made on first use. page.mjs imports this file by
// './dom.mjs', so the build copies it too.
let panel = null;

function ensurePanel() {
	if (panel) return panel;
	panel = document.createElement('div');
	panel.style.cssText = 'position: fixed; top: 16px; left: 16px; color: #eee; font: 18px sans-serif;';
	document.body.append(panel);
	return panel;
}

export function line(text) {
	const p = document.createElement('p');
	p.textContent = text;
	ensurePanel().append(p);
}

export function button(text, onClick) {
	const b = document.createElement('button');
	b.textContent = text;
	b.style.font = 'inherit';
	b.addEventListener('click', onClick);
	ensurePanel().append(b);
	return b;
}
