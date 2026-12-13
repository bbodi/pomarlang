// A page with a terminal for test/web.sh: loads a --target web folder's pomar.js under node and gives
// test/web/tui.pmr web.mjs's terminal() over a stand-in for xterm.js, typing between frames.
//   node test/web/tui.mjs outdir
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const dir = process.argv[2];
const { createHost, memFiles, terminal } = await import(pathToFileURL(path.resolve(dir, 'pomar.js')));
const say = (s) => fs.writeSync(1, s + '\n');
const shown = [];
const xterm = {
	cols: 20, rows: 3,
	write(b) { shown.push(Buffer.from(b)); },
	onOpen(modes) { say(`open, modes ${modes}`); },
	onClose() { say('close'); },
};
const t = terminal(xterm);
const io = { write(fd, b) { fs.writeSync(fd, b); }, files: memFiles(new Map()), stdin: () => new Uint8Array(0), now: () => performance.now() / 1000, detach: true, terminal: t };
const host = createHost({ argv: ['tui.wasm'], io, libs: [] });
await host.instantiate(fs.readFileSync(path.join(dir, 'tui.wasm')));
let code = host.start();
say(code === null ? 'detached' : `main returned ${code}`);
// what the user types, a frame apart; q quits
const typing = ['', 'ab', '', 'c', 'q'];
for (let i = 0; code === null && i < 20; i++) {
	if (i < typing.length) t.pushInput(typing[i]);
	code = host.frame(1 / 60);
}
say(`exit ${code}`);
const all = Buffer.concat(shown).toString('latin1');
say(`took the screen: ${all.startsWith('\x1b[?1049h\x1b[?25l\x1b[?2004h')}`);
// the text drawn, without escape codes: whole at first, then only the cells that changed
say(`drew: ${JSON.stringify(all.replace(/\x1b\[[0-9;?<>]*[A-Za-z]/g, "").replace(/ +/g, " "))}`);
say(`gave it back: ${all.endsWith('\x1b[?25h\x1b[?1049l')}`);
// an empty queue: a poll gets nothing, a wait for ever cannot be met on a page
say(`poll: ${t.read(16, 0).length} bytes`);
try { t.read(16, -1); say('wait for ever: returned'); } catch (e) { say(`wait for ever: ${e.message.split(':')[0]}`); }
