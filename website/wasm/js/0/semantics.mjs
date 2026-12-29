// The frame's semantics as hidden DOM nodes over the canvas, which keeps layout and paint: what a
// screen reader reads, the editor that a phone keyboard, an input method and the clipboard use,
// and a live region for announcements. surface/semantics.pmr sends the JSON after each frame.
//
// Keys, pastes and focus already reach the program through pomar's event ring, which listens on
// the window: the nodes here only send what it does not, typed text that came without a key
// (an input method's composition and commit, a phone keyboard) and a control a screen reader
// pressed or focused, and stop the browser's own action where the program takes the key.
import { mac } from './input.mjs?v=2';

const hasPage = typeof document !== 'undefined';

const buttonRoles = new Set(['button', 'tab', 'checkbox', 'switch', 'radio', 'row', 'option', 'menu_button', 'link']);
const ariaRoles = { checkbox: 'checkbox', switch: 'switch', radio: 'radio', tab: 'tab', option: 'option', link: 'link', menu_button: 'button' };
const checkedRoles = new Set(['checkbox', 'switch', 'radio']);
// The roles whose elements hold others (access.pmr's is_container), as divs; a list of tabs
// becomes a tab list after the walk.
const containerRoles = { list: 'group', listbox: 'listbox', tree: 'tree', group: 'group', popover: 'dialog' };
// What a reader names rather than reads: a picture, a slider, a splitter, a progress bar.
const namedRoles = { image: 'img', slider: 'slider', splitter: 'separator', progressbar: 'progressbar' };
const tagFor = (item, combobox) => item.role === 'text_field' ? (item.password || combobox ? 'input' : 'textarea') :
	item.role in containerRoles ? 'div' : buttonRoles.has(item.role) ? 'button' : 'span';
const isEditor = (node) => node?.tagName === 'TEXTAREA' || node?.tagName === 'INPUT';
// The keys web.c sends as named keys: the editor's or a button's own action would repeat them.
const namedKeys = new Set([8, 9, 13, 27, 33, 34, 35, 36, 37, 38, 39, 40, 46]);
const TYPED_BYTES = 65536;

export default (h) => {
	if (!hasPage) return { nanoui_web_semantics() {}, nanoui_web_text_focus() {} };
	const canvas = h.canvas;
	const encoder = new TextEncoder();
	let root = null, live = null;
	const nodes = new Map();
	let lastJson, focused = null, editor = null, snapshotItems = new Map();
	// Set while a frame's snapshot is applied: the focus moves it makes are not the person's.
	let reconciling = false;
	// The editor's composition, and whether the program dropped its draft (its end is ignored).
	let composition = null, muted = false;
	// A select-all key the program has not yet run a frame for: a copy right after it takes the
	// field's whole text, not the selection published before.
	let selectingAll = false;
	// The selectable text selected outside any field, as the last frame had it.
	let pageSelection = null;
	const domId = (id) => `nanoui-${id}`;

	// Inside a frame (a focus move made by publish) the program is running: wait for it to return.
	function send(fn) {
		if (reconciling) queueMicrotask(fn); else fn();
	}
	function sendTyped(id, value, caret) {
		const bytes = encoder.encode(value);
		if (bytes.length > TYPED_BYTES) return;
		send(() => {
			if (focused?.id !== id) return;
			const program = h.exports();
			h.u8().set(bytes, program.nanoui_web_typed_buffer());
			program.nanoui_web_typed(bytes.length, caret);
		});
	}
	// The composition's caret, in bytes of its text.
	const caretBytes = (node, text) => encoder.encode(text.slice(0, node.selectionEnd ?? text.length)).length;
	// The control's id, if the last frame has it enabled with a role that takes the action.
	function access(id, press) {
		const item = snapshotItems.get(id);
		if (!item || !item.enabled || !(buttonRoles.has(item.role) || (!press && (item.role === 'text_field' || item.focusable)))) return;
		send(() => h.exports().nanoui_web_access(BigInt(id), press ? 1 : 0));
	}

	function setup() {
		root = document.createElement('div');
		root.dataset.nanouiSemantics = '';
		live = document.createElement('span');
		live.setAttribute('role', 'status');
		live.style.cssText = 'position:fixed;width:1px;height:1px;overflow:hidden;clip-path:inset(50%)';
		root.append(live);
		canvas.after(root);
		root.addEventListener('keydown', (e) => {
			if (e.isComposing || e.keyCode === 229) return;
			if (tabbing(e)) return;
			const editing = isEditor(e.target), pressing = e.target.tagName === 'BUTTON' && e.keyCode === 13;
			if (editing && e.keyCode === 65 && (mac ? e.metaKey : e.ctrlKey)) selectingAll = true;
			// A slider or a splitter takes the arrows, which would scroll the page too.
			const stepping = e.target.tagName === 'SPAN' && e.target.tabIndex >= 0;
			if (pressing || ((editing || stepping) && namedKeys.has(e.keyCode))) e.preventDefault();
		});
		canvas.addEventListener('keydown', tabbing);
		// A copy on the canvas takes the selected text; a field's editor copies its own.
		canvas.addEventListener('copy', (e) => {
			if (!pageSelection) return;
			e.preventDefault();
			e.clipboardData?.setData('text/plain', pageSelection);
		});
		// A press on a field focuses its editor inside the gesture, as a phone shows its keyboard
		// only then: after web.mjs's own press focused the canvas. A finger focuses as it lifts,
		// so a scroll does not close the keyboard.
		const focusAt = (x, y) => {
			const box = canvas.getBoundingClientRect();
			editorAt(x - box.left, y - box.top)?.focus({ preventScroll: true });
		};
		window.addEventListener('mousedown', (e) => { if (e.target === canvas) focusAt(e.clientX, e.clientY); });
		window.addEventListener('touchend', (e) => {
			const touch = e.changedTouches[0];
			if (e.target === canvas && touch) focusAt(touch.clientX, touch.clientY);
		});
		// The canvas moves with page scroll, resizes and the on-screen keyboard.
		const relayout = () => {
			const bounds = canvas.getBoundingClientRect();
			for (const node of nodes.values()) if (node.anchor) place(node, node.anchor, bounds);
		};
		window.addEventListener('scroll', relayout, { capture: true, passive: true });
		window.addEventListener('resize', relayout);
		window.visualViewport?.addEventListener('resize', relayout);
		window.visualViewport?.addEventListener('scroll', relayout);
	}

	// Tab goes as on any page, through the nodes in reading order (each one the program is told
	// took the focus) and out past the last, so a keyboard is never kept in the canvas. The program
	// does not see it: its own Tab would move among the fields only.
	function tabbing(e) {
		if (e.keyCode !== 9 || e.ctrlKey || e.metaKey || e.altKey) return false;
		e.stopPropagation();
		return true;
	}

	// `anchor` is where the node sits: the control's area, or for the focused editor
	// the caret, so an input method's candidates appear beside it. `bounds` is the canvas's client
	// rect, read once by the caller before any write: reading it between writes forces a reflow each time.
	function place(node, rect, bounds) {
		node.anchor = rect;
		Object.assign(node.style, {
			left: `${bounds.left + rect.x}px`, top: `${bounds.top + rect.y}px`,
			width: `${Math.max(1, rect.w)}px`, height: `${Math.max(1, rect.h)}px`,
		});
	}

	function create(item, id, tag) {
		const node = document.createElement(tag);
		// 16px keeps iOS from zooming the page when the editor takes focus.
		node.style.cssText = 'position:fixed;opacity:0;pointer-events:none;margin:0;box-sizing:border-box;font-size:16px';
		node.id = domId(id);
		if (item.password) node.type = 'password';
		if (tag === 'button') {
			node.type = 'button';
			node.addEventListener('click', () => access(id, true));
		}
		node.addEventListener('focus', () => { if (!reconciling) access(id, false); });
		if (isEditor(node)) editorEvents(node, id, item.password);
		return node;
	}

	function editorEvents(node, id, password) {
		node.autocomplete = password ? 'current-password' : 'off';
		node.spellcheck = false;
		// Corrections would rewrite text the program already holds.
		node.setAttribute('autocapitalize', 'off');
		node.setAttribute('autocorrect', 'off');
		node.addEventListener('compositionstart', () => {
			composition = { id, marked: false };
			muted = false;
		});
		node.addEventListener('compositionupdate', (e) => {
			if (muted || !composition || password) return;
			const text = e.data ?? '';
			if (!text && !composition.marked) return;
			composition.marked = text !== '';
			sendTyped(id, text, caretBytes(node, text));
		});
		node.addEventListener('compositionend', (e) => {
			const was = composition;
			composition = null;
			node.value = '';
			// A password's too: the browser keeps input methods out of one, so what is composed there is
			// a dead key's letter. It is typed once complete, never shown as a draft.
			if (muted) { muted = false; return; }
			if (e.data) sendTyped(id, e.data, -1);
			// Cancelled: the draft goes.
			else if (was?.marked) sendTyped(id, '', 0);
		});
		node.addEventListener('blur', () => { node.value = ''; });
		// Text with no key: a phone keyboard's, an emoji picker's. Keys type through the ring. What was
		// composed is sent already; Firefox says it once more (insertCompositionText) and Safari too
		// (insertFromComposition).
		node.addEventListener('input', (e) => {
			if (composition || e.isComposing) return;
			if (e.inputType === 'insertText' || e.inputType === 'insertReplacementText') {
				const text = e.data ?? node.value;
				if (text) sendTyped(id, text, -1);
			}
			node.value = '';
		});
		for (const type of ['copy', 'cut']) node.addEventListener(type, (e) => {
			// The program cuts on its own Ctrl+X; the clipboard gets the selection here, at once.
			// A text too long to publish is left to the program's own write, a frame later.
			e.preventDefault();
			if (password || focused?.id !== id) return;
			const text = selectingAll ? snapshotItems.get(id)?.value : focused.selection;
			if (text) e.clipboardData?.setData('text/plain', text);
		});
	}

	function publish(json) {
		// The program has run a frame: what it published is its selection after the keys.
		selectingAll = false;
		if (json === lastJson) return;
		lastJson = json;
		if (!root) setup();
		const snapshot = JSON.parse(json);
		// The nodes are fixed and out of flow, so the canvas stays where it is while they change.
		const bounds = canvas.getBoundingClientRect();
		const active = document.activeElement;
		const owned = active === canvas || root.contains(active);
		const ids = new Set();
		reconciling = true;
		try {
			// Each parent's last placed child: the root's starts after the live region.
			const previous = new Map([[root, live]]);
			const lists = new Map();
			snapshotItems = new Map(snapshot.items.map((item) => [item.id, item]));
			pageSelection = snapshot.selection;
			const isCombobox = (item) => item.role === 'text_field' && !item.password && item.controls !== null &&
				(!snapshotItems.has(item.controls) || snapshotItems.get(item.controls).role === 'listbox');
			const popups = new Set(snapshot.items.filter(isCombobox).map((item) => item.controls));
			for (const item of snapshot.items) {
				const id = item.id;
				ids.add(id);
				let node = nodes.get(id);
				const combobox = isCombobox(item);
				const tag = tagFor(item, combobox);
				if (node && (node.localName !== tag || (tag === 'input' && (node.type === 'password') !== item.password))) {
					node.remove();
					nodes.delete(id);
					node = undefined;
				}
				if (!node) {
					node = create(item, id, tag);
					nodes.set(id, node);
					root.append(node);
				}
				// A container's elements live inside its node; a tree's rows all in the tree's.
				const list = nodes.get(holder(item)) ?? null;
				const parent = list?.tagName === 'DIV' ? list : root;
				if (parent === list) {
					const kinds = lists.get(list) ?? new Set();
					kinds.add(item.role);
					lists.set(list, kinds);
				}
				const last = previous.get(parent);
				const want = last ? last.nextSibling : parent.firstChild;
				// The active node stays in place within its parent: moving the others restores the
				// order without blurring it. A new parent still takes it.
				if (node !== want && (node !== active || node.parentNode !== parent)) parent.insertBefore(node, want);
				previous.set(parent, node);
				place(node, item.rect, bounds);
				if (node.tagName === 'SPAN') describeText(node, item);
				else describeControl(node, item, combobox, popups, snapshot.focused_id);
			}
			for (const [list, kinds] of lists) {
				if (kinds.has('tab') && list.getAttribute('role') === 'group') list.setAttribute('role', 'tablist');
			}
			for (const [id, node] of nodes) {
				if (!ids.has(id)) {
					node.remove();
					nodes.delete(id);
				}
			}
			focused = snapshot.focus;
			const nextEditor = focused ? nodes.get(focused.id) : null;
			if (isEditor(nextEditor)) {
				place(nextEditor, focused.rect, bounds);
				if (owned && document.activeElement !== nextEditor) nextEditor.focus({ preventScroll: true });
			} else if (owned && (active === editor || document.activeElement !== active)) {
				const restore = (snapshot.focused_id !== null && nodes.get(snapshot.focused_id)) || canvas;
				restore.focus({ preventScroll: true });
				// A node that takes no focus (text, a picture) leaves it on the page: the canvas keeps it.
				if (document.activeElement !== restore) canvas.focus({ preventScroll: true });
			}
			editor = nextEditor;
			if (snapshot.announcement) live.textContent = snapshot.announcement;
		} finally {
			reconciling = false;
		}
	}

	// The id of the container the item's node goes in: a row's parent row is passed for its tree.
	function holder(item) {
		let id = item.container;
		while (id !== null && snapshotItems.get(id)?.role === 'row') id = snapshotItems.get(id).container;
		return id;
	}

	const attributes = (node) => (name, value) => {
		if (value === null) node.removeAttribute(name);
		else if (node.getAttribute(name) !== value) node.setAttribute(name, value);
	};

	function describeText(node, item) {
		const attribute = attributes(node);
		const named = !item.header && item.role in namedRoles;
		const text = named ? '' : item.label;
		if (node.textContent !== text) node.textContent = text;
		attribute('role', item.header ? 'heading' : namedRoles[item.role] ?? null);
		attribute('aria-level', item.header ? String(item.level || 2) : null);
		attribute('aria-label', named ? item.label : null);
		// How far a progress bar is; without a number a reader says it is busy.
		const progress = item.role === 'progressbar';
		attribute('aria-valuemin', progress ? '0' : null);
		attribute('aria-valuemax', progress ? '100' : null);
		const slider = item.role === 'slider';
		const number = slider && item.value !== null ? parseFloat(item.value) : NaN;
		attribute('aria-valuetext', slider && item.value ? item.value : null);
		const now = progress ? item.progress_percent : Number.isFinite(number) ? number : null;
		attribute('aria-valuenow', now === null ? null : String(now));
		attribute('aria-disabled', item.focusable && !item.enabled ? 'true' : null);
		attribute('tabindex', item.focusable ? '0' : null);
	}

	function describeControl(node, item, combobox, popups, focusedId) {
		const attribute = attributes(node);
		const treeRow = item.role === 'row' && snapshotItems.get(holder(item))?.role === 'tree';
		attribute('aria-label', item.label);
		// aria-disabled keeps disabled controls in a screen reader's reach; the program ignores actions on them.
		attribute('aria-disabled', item.enabled ? null : 'true');
		attribute('role', combobox ? 'combobox' : treeRow ? 'treeitem' : containerRoles[item.role] ?? ariaRoles[item.role] ?? null);
		const checked = checkedRoles.has(item.role);
		const selectable = item.role === 'tab' || item.role === 'option' || treeRow;
		attribute('aria-checked', checked ? String(item.selected) : null);
		attribute('aria-selected', selectable ? String(item.selected) : null);
		attribute('aria-current', !checked && !selectable && item.selected ? 'true' : null);
		attribute('aria-level', treeRow && item.level ? String(item.level) : null);
		attribute('aria-posinset', item.role === 'option' && item.position ? String(item.position) : null);
		attribute('aria-setsize', item.role === 'option' && item.set_size ? String(item.set_size) : null);
		// The editor stays empty for the text it is sent: a reader hears the field's text this way.
		attribute('aria-description', item.role === 'text_field' && item.value ? item.value : null);
		const controls = item.controls !== null ? snapshotItems.get(item.controls) : undefined;
		const descendant = item.active_descendant !== null ? snapshotItems.get(item.active_descendant) : undefined;
		// Focus stays in the query while its listbox's options are active descendants.
		const expanded = combobox ? !!controls : treeRow ? item.expanded : null;
		attribute('aria-expanded', expanded === null ? null : String(expanded));
		attribute('aria-autocomplete', combobox ? 'list' : null);
		attribute('aria-controls', controls ? domId(controls.id) : null);
		attribute('aria-activedescendant', controls && descendant?.container === controls.id ? domId(descendant.id) : null);
		// A page's buttons and fields are its tab stops already; a container is one when the program's
		// Tab stops there, and else only keeps the focus a frame gave it.
		if ((item.role === 'option' && popups.has(item.container)) || (node.tagName === 'DIV' && item.id === focusedId)) node.tabIndex = item.focusable && node.tagName === 'DIV' ? 0 : -1;
		else if (node.tagName === 'DIV' && item.focusable) node.tabIndex = 0;
		else node.removeAttribute('tabindex');
	}

	// The enabled editor at a canvas point, if nothing drawn later covers it there: the snapshot
	// is in the order the view built its boxes, so what comes after is on top (a popover, a dialog).
	function editorAt(x, y) {
		const items = [...snapshotItems.values()];
		for (let i = items.length - 1; i >= 0; i--) {
			const r = items[i].rect;
			if (!(x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)) continue;
			const node = nodes.get(items[i].id);
			return isEditor(node) && node.getAttribute('aria-disabled') !== 'true' ? node : null;
		}
		return null;
	}

	// The program dropped the draft the editor's input method still composes (the field lost
	// the focus, or a click finished it): the composition ends, and its text is not sent again.
	function endComposition() {
		const node = editor;
		muted = true;
		queueMicrotask(() => {
			if (!node || document.activeElement !== node) return;
			reconciling = true;
			try {
				node.blur();
				node.focus({ preventScroll: true });
			} finally { reconciling = false; }
		});
	}
	let told = { field: '0', marked: false };

	return {
		nanoui_web_semantics(p, n) { publish(h.str(p, Number(n))); },
		nanoui_web_text_focus(field, marked) {
			const now = { field: String(field), marked: !!marked };
			if (composition?.marked && told.marked && (now.field !== told.field || !now.marked)) endComposition();
			told = now;
		},
	};
};
