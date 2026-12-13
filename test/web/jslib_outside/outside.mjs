import { count } from '../jslib/greet/lib/words.mjs';

export default () => ({ js_outside_count: (n) => BigInt(count(new Array(Number(n)))) });
