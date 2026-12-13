// the build copies this file and what it imports by './' to js/<k>/
import { codePoints } from './lib/helper.mjs';

export default (h) => ({
	js_greet_code_points(p, n) { return BigInt(codePoints(h.str(p, n))); },
});
