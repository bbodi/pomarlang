// Canvas 2D, for a page without WebGL2 or one that lost it: the CPU renderer's frames on a
// second canvas laid over the page's. pomar's own code keeps the page's canvas, its WebGL2
// context and its input listeners, so this one lets the pointer through.
const hasPage = typeof document !== 'undefined';

export default (h) => {
	// Whether WebGL2 draws: probed once, false for good once the context is lost.
	let webgl = null;
	let cover = null, context = null, image = null;

	// A scratch canvas asks, so the page's keeps its first context for pomar's webgl.mjs.
	function probe() {
		const scratch = document.createElement('canvas');
		const gl = scratch.getContext('webgl2', { stencil: true, antialias: false });
		gl?.getExtension('WEBGL_lose_context')?.loseContext();
		if (!gl) return false;
		h.canvas.addEventListener('webglcontextlost', () => {
			webgl = false;
			h.exports().nanoui_web_gl_lost();
		});
		return true;
	}

	// The cover over the page's canvas, at its place and CSS size, `width` x `height` pixels.
	function place(width, height) {
		if (!cover) {
			cover = document.createElement('canvas');
			cover.setAttribute('aria-hidden', 'true');
			cover.style.cssText = 'position: fixed; margin: 0; pointer-events: none;';
			h.canvas.after(cover);
			context = cover.getContext('2d', { alpha: false });
			// The page's canvas moves with a scroll or a resize that draws no frame.
			window.addEventListener('scroll', follow, { capture: true, passive: true });
			window.addEventListener('resize', follow);
			window.visualViewport?.addEventListener('resize', follow);
			window.visualViewport?.addEventListener('scroll', follow);
		}
		follow();
		if (cover.width !== width || cover.height !== height) {
			cover.width = width;
			cover.height = height;
		}
		if (image?.width !== width || image?.height !== height) image = new ImageData(width, height);
	}

	function follow() {
		const box = h.canvas.getBoundingClientRect();
		Object.assign(cover.style, { left: `${box.left}px`, top: `${box.top}px`, width: `${box.width}px`, height: `${box.height}px` });
	}

	return {
		nanoui_web_gl_ok() {
			if (!hasPage || !h.canvas) return 0;
			if (webgl === null) webgl = probe();
			return webgl ? 1 : 0;
		},
		// The CPU's BGRA pixels as Canvas 2D's opaque RGBA, a word at a time (little-endian).
		nanoui_web_present_cpu(pixels, width, height) {
			if (!hasPage || !h.canvas) return;
			place(width, height);
			const from = new Uint32Array(h.memory().buffer, pixels, width * height);
			const to = new Uint32Array(image.data.buffer);
			for (let i = 0; i < to.length; i++) {
				const bgra = from[i];
				to[i] = 0xff000000 | ((bgra & 0xff) << 16) | (bgra & 0xff00) | ((bgra >>> 16) & 0xff);
			}
			context.putImageData(image, 0, 0);
		},
	};
};
