// One file the person picks with the page's file input, for ui/dialog.pmr's pick_file. A browser
// opens the input only during a user gesture: a click or key, which the frame that handles it is
// still inside. The answer comes later: the file's bytes wait here until the program takes them,
// in the frame web.c is asked for.
const hasPage = typeof document !== 'undefined';

// The answers' codes, as dialog.pmr reads them.
const NONE = 0, PICKED = 1, IO = 2, TOO_LARGE = 3, CANCELLED = 4, BUSY = 5, UNAVAILABLE = 6;

export default (h) => {
	// The open input, and the answer it gave: { status }, with { name, bytes } when PICKED.
	let input = null;
	let answer = null;
	// The chosen file is being read: the input has answered, and a new ask waits for it.
	let reading = false;

	function finish(found) {
		input?.remove();
		input = null;
		reading = false;
		answer = found;
		h.exports().nanoui_web_redraw();
	}

	// The chosen file, bounded: one byte past the limit is read to see a file that grew.
	async function read(file, maxBytes) {
		if (file.size > maxBytes) return { status: TOO_LARGE };
		const bytes = new Uint8Array(await file.slice(0, maxBytes + 1).arrayBuffer());
		if (bytes.length > maxBytes) return { status: TOO_LARGE };
		if (bytes.length !== file.size) return { status: IO };
		const name = new TextEncoder().encode(file.name);
		if (name.length === 0 || name.length > 4096) return { status: IO };
		return { status: PICKED, name, bytes };
	}

	return {
		// Opens the input; NONE when it opened, else why not. `accept` is ".png,.txt" or empty.
		nanoui_web_file_ask(accept, acceptLength, maxBytes) {
			if (!hasPage || !document.body) return UNAVAILABLE;
			if (reading || answer) return BUSY;
			if (navigator.userActivation?.isActive === false) return UNAVAILABLE;
			// An input still open was never shown, or closed with no word (a browser that blocked
			// the click, or has no cancel event): the picker it opened would have kept the page from
			// this new click or key. It goes, and its late events with it.
			if (input) {
				input.remove();
				input = null;
			}
			const limit = Number(maxBytes);
			input = document.createElement('input');
			input.type = 'file';
			input.accept = h.str(accept, Number(acceptLength));
			input.hidden = true;
			const mine = input;
			const done = (found) => { if (input === mine) finish(found); };
			input.addEventListener('cancel', () => done({ status: CANCELLED }), { once: true });
			input.addEventListener('change', async () => {
				const file = mine.files?.[0];
				if (!file) return done({ status: CANCELLED });
				if (input === mine) reading = true;
				try { done(await read(file, limit)); } catch { done({ status: IO }); }
			}, { once: true });
			document.body.append(input);
			try { input.click(); } catch {
				input.remove();
				input = null;
				return UNAVAILABLE;
			}
			return NONE;
		},
		// The answer's code; one that is not PICKED is forgotten as it is read.
		nanoui_web_file_answer() {
			const status = answer?.status ?? NONE;
			if (status !== PICKED) answer = null;
			return status;
		},
		nanoui_web_file_name_length() { return answer?.name?.length ?? 0; },
		nanoui_web_file_size() { return answer?.bytes?.length ?? 0; },
		// The picked file's name and bytes into the program's memory, then forgotten.
		nanoui_web_file_take(name, bytes) {
			if (answer?.status !== PICKED) return;
			const memory = h.u8();
			memory.set(answer.name, name);
			memory.set(answer.bytes, bytes);
			answer = null;
		},
	};
};
