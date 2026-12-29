// nanoui's page code: the imports ui/platform/web.c and nanoui's browser-only pomar code call,
// one file a topic. Each topic default-exports (h) => ({ import_name(args) { ... } }), as
// #js_source asks of this file.
import canvas2d from './canvas2d.mjs?v=2';
import files from './files.mjs?v=2';
import fonts from './fonts.mjs?v=2';
import input from './input.mjs?v=2';
import links from './links.mjs?v=2';
import semantics from './semantics.mjs?v=2';
import theme from './theme.mjs?v=2';

const topics = [canvas2d, files, fonts, input, links, semantics, theme];

export default (h) => Object.assign({}, ...topics.map((topic) => topic(h)));
