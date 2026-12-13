// The browser's color scheme and the page around the canvas. The view's theme follows
// prefers-color-scheme unless the app fixed or chose one; the page's background and
// color-scheme follow the theme the last frame was drawn with, so no other color shows
// at the canvas's edges or while it resizes.
const hasPage = typeof document !== 'undefined';

export default (h) => {
	// The media query, made on the first ask; its change asks web.c for a frame.
	let scheme = null;
	// What the page was last given, so a frame that changed nothing touches no style.
	let told = '';

	function media() {
		if (scheme || !hasPage || !window.matchMedia) return scheme;
		scheme = window.matchMedia('(prefers-color-scheme: dark)');
		scheme.addEventListener('change', () => h.exports().nanoui_web_redraw());
		return scheme;
	}

	return {
		nanoui_web_prefers_dark() { return media()?.matches ? 1 : 0; },
		// The drawn theme: whether dark, and the opaque color behind the view, 0 to 1 a channel.
		nanoui_web_page_theme(dark, red, green, blue) {
			if (!hasPage) return;
			const byte = (channel) => Math.round(255 * Math.max(0, Math.min(1, channel)));
			const color = `rgb(${byte(red)}, ${byte(green)}, ${byte(blue)})`;
			const look = `${dark ? 'dark' : 'light'} ${color}`;
			if (look === told) return;
			told = look;
			const root = document.documentElement.style;
			root.setProperty('color-scheme', dark ? 'dark' : 'light');
			// A custom page's own stylesheet can use the variable; pomar's sets html and body.
			root.setProperty('--nanoui-background', color);
			root.setProperty('background-color', color);
			document.body?.style.setProperty('background-color', color);
		},
	};
};
