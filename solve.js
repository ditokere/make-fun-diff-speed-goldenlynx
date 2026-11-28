// Drop-in for make.fun's makefun-diff 1.0.0 (golden-lynx-61).
// Same answers as the reference (byte-identical on every case), much faster:
// the Myers search runs in a C addon in a narrow band of diagonals, with a
// full search fallback if the band ever fails. If the addon cannot load on
// the machine running the entry, the pure-JS implementation (solve-js.js,
// the same algorithm and the same answers, only slower) runs instead.
import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
let nativeRun = null;
try {
  nativeRun = require('./addon.node').run;
} catch {
  nativeRun = null;
}
const { run: jsRun } = await import('./solve-js.js');

export function run(input) {
  if (input === null || typeof input !== 'object') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  const { old, new: newText } = input;
  if (typeof old !== 'string' || typeof newText !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  if (nativeRun) return nativeRun(old, newText);
  return jsRun(input);
}
