// Faster drop-in for makefun-diff 1.0.0 (golden-lynx-61).
// Same rule, same answers: common prefix, then common suffix, then Myers's
// greedy search with make.fun's tie-break (deletion wins when both reach the
// same point), then the same patch format. Speed comes from integer line ids
// and Int32Array V-rows instead of one heap object per diagonal step.
//
// Written from the header rule in baselines/makefun-diff/vendor/makefun-diff/index.js.

const FORMAT = 'makefun-diff/1';
const CONTEXT = 3;
const KEEP = 0;
const DELETE = 1;
const INSERT = 2;

/** A text's lines, each with its "\n" (the last one without, when the text does not end in one). */
function tokenize(text) {
  const parts = text.split('\n');
  const lines = new Array(parts.length);
  const last = parts.length - 1;
  let n = 0;
  for (let i = 0; i < last; i++) lines[n++] = parts[i] + '\n';
  if (parts[last] !== '') lines[n++] = parts[last];
  lines.length = n;
  return lines;
}

/**
 * Edit runs of the middle slices, as [{ kind, count }], in order.
 * Forward Myers with one V-row snapshot per depth, then a backward walk that
 * rebuilds the runs directly (no per-line step list).
 */
export function editRuns(a, b) {
  const n = a.length;
  const m = b.length;
  if (n === 0 && m === 0) return [];
  const maxD = n + m;
  // snapshots[d] = V-row at depth d, index j = k + d, value x (old lines consumed), -1 = dead.
  const snapshots = [];
  // d = 0: the initial snake from (0, 0).
  let x = 0;
  let y = 0;
  while (x < n && y < m && a[x] === b[y]) { x++; y++; }
  const v0 = new Int32Array(1);
  v0[0] = x;
  snapshots.push(v0);
  let endD = 0;
  let endK = 0;
  if (x < n || y < m) {
    endD = -1;
    let prev = v0;
    outer: for (let d = 1; d <= maxD; d++) {
      const cur = new Int32Array(2 * d + 1).fill(-1);
      // j = k + d runs 0, 2, 4, ... 2d. Deletion source: prev[j - 2]; insertion source: prev[j].
      for (let j = 0; j <= 2 * d; j += 2) {
        const k = j - d;
        const xDelPrev = j >= 2 ? prev[j - 2] : -1;
        const xInsPrev = j <= 2 * d - 2 ? prev[j] : -1;
        const canDel = xDelPrev >= 0 && xDelPrev < n;
        // Insertion source's y: xInsPrev - (k + 1); valid while it is < m.
        const canIns = xInsPrev >= 0 && xInsPrev - k - 1 < m;
        if (!canDel && !canIns) continue;
        // Deletion wins the tie: its resulting x (xDelPrev + 1) >= insertion's (xInsPrev).
        let nx;
        if (canDel && (!canIns || xDelPrev + 1 >= xInsPrev)) nx = xDelPrev + 1;
        else nx = xInsPrev;
        let ny = nx - k;
        while (nx < n && ny < m && a[nx] === b[ny]) { nx++; ny++; }
        cur[j] = nx;
        if (nx >= n && ny >= m) { endD = d; endK = k; break outer; }
      }
      snapshots.push(cur);
      prev = cur;
    }
    if (endD < 0) throw new Error('makefun-diff: the search ended without reaching both ends');
  }
  // Backward walk from (n, m), merging runs in reverse, then flip them.
  const rev = [];
  let cx = n;
  let cy = m;
  let curKind = -1;
  let curCount = 0;
  const flush = () => { if (curCount > 0) { rev.push({ kind: curKind, count: curCount }); curCount = 0; } };
  const emit = (kind) => {
    if (kind === curKind) curCount++;
    else { flush(); curKind = kind; curCount = 1; }
  };
  for (let d = endD; d >= 1; d--) {
    const k = cx - cy;
    const prev = snapshots[d - 1];
    const j = k + d; // index of this diagonal in the depth-d row; sources in prev are j - 2 and j
    const xDelPrev = j >= 2 ? prev[j - 2] : -1;
    const xInsPrev = j <= 2 * d - 2 ? prev[j] : -1;
    const canDel = xDelPrev >= 0 && xDelPrev < n;
    const canIns = xInsPrev >= 0 && xInsPrev - k - 1 < m;
    let nx;
    let del;
    if (canDel && (!canIns || xDelPrev + 1 >= xInsPrev)) { nx = xDelPrev + 1; del = true; }
    else { nx = xInsPrev; del = false; }
    // The snake at this depth, backwards.
    while (cx > nx) { emit(KEEP); cx--; cy--; }
    // The one edit.
    if (del) { emit(DELETE); cx--; }
    else { emit(INSERT); cy--; }
  }
  // The initial snake at d = 0, backwards.
  while (cx > 0) { emit(KEEP); cx--; cy--; }
  flush();
  rev.reverse();
  return rev;
}

/** make.fun's own patch of input.old into input.new. */
export function run(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  const a = tokenize(input.old);
  const b = tokenize(input.new);
  const n = a.length;
  const m = b.length;
  // The common prefix, then the common suffix of what is left.
  let prefix = 0;
  while (prefix < n && prefix < m && a[prefix] === b[prefix]) prefix++;
  let suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix && a[n - 1 - suffix] === b[m - 1 - suffix]) suffix++;
  // Line ids for the middle slices only, so the search compares ints.
  const aMid = a.slice(prefix, n - suffix);
  const bMid = b.slice(prefix, m - suffix);
  const ids = new Map();
  let nextId = 0;
  const aIds = new Int32Array(aMid.length);
  for (let i = 0; i < aMid.length; i++) {
    let id = ids.get(aMid[i]);
    if (id === undefined) { id = nextId++; ids.set(aMid[i], id); }
    aIds[i] = id;
  }
  const bIds = new Int32Array(bMid.length);
  for (let i = 0; i < bMid.length; i++) {
    let id = ids.get(bMid[i]);
    if (id === undefined) { id = nextId++; ids.set(bMid[i], id); }
    bIds[i] = id;
  }
  const runs = [];
  if (prefix > 0) runs.push({ kind: KEEP, count: prefix });
  runs.push(...editRuns(aIds, bIds));
  if (suffix > 0) runs.push({ kind: KEEP, count: suffix });

  // The change runs: each a stretch of deletions and insertions between two kept lines, at old line o and new line p.
  const changes = [];
  let o = 0;
  let p = 0;
  let deleted = 0;
  let inserted = 0;
  for (const r of runs) {
    if (r.kind === KEEP) {
      o += r.count;
      p += r.count;
      continue;
    }
    let c = changes[changes.length - 1];
    if (c === undefined || c.o + c.dels !== o || c.p + c.ins !== p) {
      c = { o, p, dels: 0, ins: 0 };
      changes.push(c);
    }
    if (r.kind === DELETE) {
      c.dels += r.count;
      o += r.count;
      deleted += r.count;
    } else {
      c.ins += r.count;
      p += r.count;
      inserted += r.count;
    }
  }

  // The hunks: change runs at most 2 * CONTEXT kept lines apart share one.
  const hunks = [];
  for (const c of changes) {
    const h = hunks[hunks.length - 1];
    const prev = h !== undefined ? h[h.length - 1] : undefined;
    if (prev !== undefined && c.o - (prev.o + prev.dels) <= 2 * CONTEXT) h.push(c);
    else hunks.push([c]);
  }
  const out = [`${FORMAT} old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}\n`];
  for (const h of hunks) {
    const first = h[0];
    const last = h[h.length - 1];
    const oldStart = Math.max(0, first.o - CONTEXT);
    const newStart = first.p - (first.o - oldStart);
    const after = Math.min(CONTEXT, n - (last.o + last.dels));
    const oldEnd = last.o + last.dels + after;
    const newEnd = last.p + last.ins + after;
    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);
    let at = oldStart;
    for (const c of h) {
      for (; at < c.o; at++) {
        const line = a[at];
        if (line.charCodeAt(line.length - 1) === 10) out.push('=', line);
        else out.push('=', line, '\n%\n');
      }
      for (let i = 0; i < c.dels; i++) {
        const line = a[c.o + i];
        if (line.charCodeAt(line.length - 1) === 10) out.push('-', line);
        else out.push('-', line, '\n%\n');
      }
      for (let i = 0; i < c.ins; i++) {
        const line = b[c.p + i];
        if (line.charCodeAt(line.length - 1) === 10) out.push('+', line);
        else out.push('+', line, '\n%\n');
      }
      at = c.o + c.dels;
    }
    for (; at < oldEnd; at++) {
      const line = a[at];
      if (line.charCodeAt(line.length - 1) === 10) out.push('=', line);
      else out.push('=', line, '\n%\n');
    }
  }
  return out.join('');
}
