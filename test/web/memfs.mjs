// std/os over the browser's in-memory files (memFiles): runs a --target web folder's program
// against an empty map under node and prints its output.
//   node test/web/memfs.mjs outdir
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const dir = process.argv[2];
const { createHost, memFiles } = await import(pathToFileURL(path.resolve(dir, 'pomar.js')));
const html = fs.readFileSync(path.join(dir, 'index.html'), 'utf8');
const wasm = JSON.parse(/run\(\{ wasm: ("[^"]*")/.exec(html)[1]);
const io = { write(fd, b) { fs.writeSync(fd, b); }, files: memFiles(new Map()), stdin: () => new Uint8Array(0), now: () => 0, detach: true };
const host = createHost({ argv: [wasm], io, libs: [], canvas: null });
await host.instantiate(fs.readFileSync(path.join(dir, wasm)));
process.exitCode = host.start();
