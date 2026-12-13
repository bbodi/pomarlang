// Opening a link from the page (desktop::open_url): an address with a scheme in a new tab, a
// path such as ../api.html in this one, from the page's own folder.
const hasPage = typeof window !== 'undefined';

export default (h) => ({
	nanoui_web_open(p, n) {
		if (!hasPage) return 0;
		const target = h.str(p, n);
		// Called from a frame right after the click, so the browser still counts it as the user's.
		if (/^[a-z][a-z0-9+.-]*:/i.test(target)) window.open(target, '_blank', 'noopener');
		else window.location.assign(target);
		return 1;
	},
});
