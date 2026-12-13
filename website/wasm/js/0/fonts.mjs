// Characters no bundled font has, drawn by the browser's own fonts (ui/glyph_fallback.pmr): each
// grapheme cluster measured and drawn on a scratch 2D canvas. Without OffscreenCanvas, or its 2D
// context, every call declines and those characters stay missing-glyph boxes.
const family = (px) => `${px}px system-ui, -apple-system, "Segoe UI", "Noto Sans", "Noto Sans CJK SC", "PingFang SC", "Hiragino Sans", "Microsoft YaHei", sans-serif`;

export default (h) => {
	let canvas = null, context;

	// The scratch canvas's context, made on the first ask; null for good when there is none.
	function glyphs() {
		if (context !== undefined) return context;
		context = null;
		try {
			if (typeof OffscreenCanvas === 'function') {
				canvas = new OffscreenCanvas(64, 64);
				context = canvas.getContext('2d', { willReadFrequently: true }) ?? null;
			}
		} catch { context = null; }
		return context;
	}

	return {
		// The cluster's advance at `size` points; 0 when it can't be drawn.
		nanoui_web_glyph_measure(p, n, size) {
			const g = glyphs();
			if (!g) return 0;
			g.font = family(size);
			return g.measureText(h.str(p, n)).width;
		},
		// Its box at `px` pixels into the 4 floats at `out`: width, height, ascent, left.
		nanoui_web_glyph_box(p, n, px, out) {
			const g = glyphs();
			if (!g) return 0n;
			g.font = family(px);
			const m = g.measureText(h.str(p, n));
			const left = Math.ceil(m.actualBoundingBoxLeft ?? 0) + 1;
			const right = Math.ceil(m.actualBoundingBoxRight ?? m.width) + 1;
			const ascent = Math.ceil(m.actualBoundingBoxAscent ?? m.fontBoundingBoxAscent ?? px * 0.9) + 1;
			const descent = Math.ceil(m.actualBoundingBoxDescent ?? m.fontBoundingBoxDescent ?? px * 0.25) + 1;
			new Float32Array(h.memory().buffer, Number(out), 4).set([left + right, ascent + descent, ascent, left]);
			return 1n;
		},
		// The cluster in white (emoji in their colours), straight RGBA, `width` x `height` at `out`.
		nanoui_web_glyph_draw(p, n, px, out, width, height, ascent, left) {
			const g = glyphs();
			if (!g) return 0n;
			const cols = Number(width), rows = Number(height);
			if (canvas.width < cols) canvas.width = cols;
			if (canvas.height < rows) canvas.height = rows;
			g.clearRect(0, 0, cols, rows);
			g.font = family(px);
			g.fillStyle = '#fff';
			g.textBaseline = 'alphabetic';
			g.fillText(h.str(p, n), left, ascent);
			h.u8().set(g.getImageData(0, 0, cols, rows).data, Number(out));
			return 1n;
		},
	};
};
