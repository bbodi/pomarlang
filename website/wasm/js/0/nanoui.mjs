// nanoui's page code: the imports ui/platform/web.c and nanoui's browser-only pomar code call,
// one file a topic. Each topic default-exports (h) => ({ import_name(args) { ... } }), as
// #js_source asks of this file.
import canvas2d from './canvas2d.mjs';
import files from './files.mjs';
import fonts from './fonts.mjs';
import input from './input.mjs';
import links from './links.mjs';
import semantics from './semantics.mjs';
import theme from './theme.mjs';

const topics = [canvas2d, files, fonts, input, links, semantics, theme];

export default (h) => Object.assign({}, ...topics.map((topic) => topic(h)));
