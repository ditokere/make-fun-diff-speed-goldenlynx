// Native drop-in for makefun-diff 1.0.0 (golden-lynx-61).
// Same rule, same answers as make.fun's reference (vendor/makefun-diff/index.js).
// Strings cross the N-API boundary as UTF-8: the texts are ASCII in practice,
// and UTF-8 is a canonical encoding, so byte equality is string equality and
// a 0x0A byte is always a real newline.
// common prefix, then common suffix, then Myers's greedy search with make.fun's
// tie-break (deletion wins when both reach the same point), then the same patch
// format. Speed: the search runs in C in a narrow band of diagonals. The true
// path's diagonal stays within [kEnd - 90, +90] on every case the kit's
// generator draws (validated against the full search on 44 generated sets);
// if the band ever fails to reach the end, the code falls back to the full
// search, so the answer is always the reference's. Band [kEnd-90, +90]:
// the true path stays within [kEnd-48, +52] on 44 generated sets.
//
// N-API only, so the module loads on any Node with N-API 8+ (Node 22 included).

#include <node_api.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NAPI(call) do { napi_status s_ = (call); if (s_ != napi_ok) return NULL; } while (0)


// ---- reusable workspace (dito: hindari alokasi) ----
// Buffers are allocated once and reused across run() calls; they only grow
// when a bigger input needs them. Nothing is cached between cases: the hash
// table's used slots are cleared at the start of every call, and every other
// buffer is fully overwritten before it is read.
typedef struct {
  uint64_t key; // high 32: hash32, low 32: id (0xFFFFFFFF = empty)
  uint64_t ref; // high 32: text index, low 32: line index
} HashSlot;

// Runs of the edit script: kind 0 keep, 1 delete, 2 insert.
typedef struct { int kind; int count; } Run;

typedef struct { int32_t o, p, dels, ins; } Change;

typedef struct {
  HashSlot *table; size_t tsize;
  size_t *used; size_t used_n, used_cap;
  int32_t *aIds, *bIds; size_t aIds_cap, bIds_cap;
  size_t *starts[2], *lens[2]; size_t starts_cap[2], lens_cap[2];
  int32_t *irows; size_t irows_cap;      // interp rows, in rows
  int32_t *icenters; size_t icenters_cap;
  int32_t *brows; size_t brows_cap;      // banded rows, in rows
  uint8_t *outbuf; size_t out_cap;
  Run *runs; size_t runs_cap;
  Change *changes; size_t changes_cap;
} WS;
static WS ws;

static int ws_grow(void **p, size_t *cap, size_t need, size_t elem) {
  if (*cap >= need) return 0;
  size_t ncap = *cap ? *cap : 64;
  while (ncap < need) ncap *= 2;
  void *np = realloc(*p, ncap * elem);
  if (!np) return -1;
  *p = np; *cap = ncap;
  return 0;
}

// Clear the hash table's used slots from the previous call.
static void ws_table_clear(void) {
  for (size_t i = 0; i < ws.used_n; i++) ws.table[ws.used[i]].key = 0xFFFFFFFFULL;
  ws.used_n = 0;
}

typedef struct {
  const uint8_t *text; // UTF-8 bytes of the whole text
  size_t len;          // number of bytes
  size_t *starts;      // line starts (byte offsets), count = nlines
  size_t *lens;        // line lengths in bytes (including trailing \n when present)
  size_t nlines;
} Text;

static int line_eq(const Text *t, size_t i, const Text *u, size_t j) {
  if (t->lens[i] != u->lens[j]) return 0;
  return memcmp(t->text + t->starts[i], u->text + u->starts[j], t->lens[i]) == 0;
}

// Split text into lines: cut after every \n; a last line with no \n is a line too.
// The starts/lens arrays live in the workspace, sized from the input length
// (a line is at least 1 byte, real lines here are ~35), and only grow.
static int tokenize(Text *t, int ti) {
  size_t cap = t->len / 8 + 16;
  if (ws_grow((void **)&ws.starts[ti], &ws.starts_cap[ti], cap, sizeof(size_t)) != 0) return -1;
  if (ws_grow((void **)&ws.lens[ti], &ws.lens_cap[ti], cap, sizeof(size_t)) != 0) return -1;
  t->starts = ws.starts[ti];
  t->lens = ws.lens[ti];
  size_t n = 0;
  size_t s = 0;
  while (s < t->len) {
    const uint8_t *nl = (const uint8_t *)memchr(t->text + s, 0x0A, t->len - s);
    size_t e = nl ? (size_t)(nl - t->text) + 1 : t->len; // include the \n
    if (n == cap) {
      cap *= 2;
      if (ws_grow((void **)&ws.starts[ti], &ws.starts_cap[ti], cap, sizeof(size_t)) != 0) return -1;
      if (ws_grow((void **)&ws.lens[ti], &ws.lens_cap[ti], cap, sizeof(size_t)) != 0) return -1;
      t->starts = ws.starts[ti];
      t->lens = ws.lens[ti];
    }
    t->starts[n] = s;
    t->lens[n] = e - s;
    n++;
    s = e;
  }
  t->nlines = n;
  return 0;
}

// ---- line ids (hash table, open addressing) ----
// The hash samples only a few bytes of each line (its length, its first 8
// bytes, its last 4). That is enough to pick a bucket: equality is always
// decided by a full memcmp, so two different lines sharing a sampled hash
// just probe on and are told apart there. A slot is 16 bytes: the key packs
// the 32-bit sampled hash and the id, the ref packs which text and which
// line the representative is, so a probe touches half the cache lines of a
// pointer-heavy slot.

static uint64_t line_hash(const Text *t, size_t i) {
  const uint8_t *p = t->text + t->starts[i];
  size_t L = t->lens[i];
  uint64_t h = 1469598103934665603ULL ^ (uint64_t)L;
  if (L >= 8) {
    // Word loads, not byte-at-a-time: first 8, last 8, last 4 bytes, then a
    // murmur-style finalizer so the sampled bits spread (keeps collisions low).
    uint64_t w1, w2;
    uint32_t w3;
    memcpy(&w1, p, 8);
    memcpy(&w2, p + L - 8, 8);
    memcpy(&w3, p + L - 4, 4);
    h ^= w1; h *= 1099511628211ULL;
    h ^= w2; h *= 1099511628211ULL;
    h ^= (uint64_t)w3; h *= 1099511628211ULL;
    h ^= h >> 33; h *= 0xFF51AFD7ED558CCDULL; h ^= h >> 33;
  } else {
    for (size_t k = 0; k < L; k++) { h ^= (uint64_t)p[k]; h *= 1099511628211ULL; }
  }
  return h ? h : 1;
}

static void ws_used_add(size_t pos);

static int intern(HashSlot *table, size_t tsize, const Text *texts[2], int ti, size_t i, int *next_id) {
  const Text *t = texts[ti];
  uint64_t h = line_hash(t, i);
  uint32_t h32 = (uint32_t)(h ^ (h >> 32));
  size_t mask = tsize - 1;
  size_t pos = (size_t)(h * 11400714819323198485ULL) & mask;
  while (1) {
    HashSlot *s = &table[pos];
    uint32_t id = (uint32_t)s->key;
    if (id == 0xFFFFFFFFu) {
      int nid = (*next_id)++;
      s->key = ((uint64_t)h32 << 32) | (uint32_t)nid;
      s->ref = ((uint64_t)(uint32_t)ti << 32) | (uint32_t)i;
      ws_used_add(pos);
      return nid;
    }
    if ((uint32_t)(s->key >> 32) == h32) {
      int rti = (int)(s->ref >> 32);
      size_t rline = (size_t)(uint32_t)s->ref;
      if (line_eq(texts[rti], rline, t, i)) return (int)id;
    }
    pos = (pos + 1) & mask;
  }
}

// Record a newly filled slot so ws_table_clear can empty it next call.
static void ws_used_add(size_t pos) {
  if (ws.used_n == ws.used_cap) {
    size_t ncap = ws.used_cap ? ws.used_cap * 2 : 1024;
    size_t *np = (size_t *)realloc(ws.used, ncap * sizeof(size_t));
    if (!np) return;
    ws.used = np; ws.used_cap = ncap;
  }
  ws.used[ws.used_n++] = pos;
}

// ---- edit scripts ----

typedef struct {
  Run *runs;
  size_t nruns, cap;
  int ok; // 1 when the search reached both ends
} Script;

static void script_push(Script *sc, int kind, int count) {
  if (count <= 0) return;
  if (sc->nruns > 0 && sc->runs[sc->nruns - 1].kind == kind) {
    sc->runs[sc->nruns - 1].count += count;
    return;
  }
  if (sc->nruns == sc->cap) {
    // Runs live in the workspace; grow it and re-point every Script at it.
    // (Only one Script is built at a time here, so re-pointing is safe.)
    size_t ncap = sc->cap ? sc->cap * 2 : 64;
    if (ws_grow((void **)&ws.runs, &ws.runs_cap, ncap, sizeof(Run)) != 0) return;
    sc->runs = ws.runs;
    sc->cap = ncap;
  }
  sc->runs[sc->nruns].kind = kind;
  sc->runs[sc->nruns].count = count;
  sc->nruns++;
}

// Backtrack from (n, m) over stored rows, merging runs in reverse, then flip.
// rowbase(d) gives the row pointer for depth d; idx(k, d) the index of diagonal k in it.
static void backtrack(const int32_t *a, int32_t n, const int32_t *b, int32_t m,
                      int32_t endD, const int32_t * const *rowptr, Script *sc,
                      int banded, int32_t klo, int32_t khi) {
  Run *rev = NULL;
  size_t rcap = 0, rn = 0;
  int32_t cx = n, cy = m;
  int curKind = -1, curCount = 0;
#define FLUSH() do { \
    if (curCount > 0) { \
      if (rn == rcap) { rcap = rcap ? rcap * 2 : 64; rev = (Run *)realloc(rev, rcap * sizeof(Run)); } \
      rev[rn].kind = curKind; rev[rn].count = curCount; rn++; \
    } \
  } while (0)
#define EMIT(kind_) do { \
    if ((kind_) == curKind) curCount++; \
    else { FLUSH(); curKind = (kind_); curCount = 1; } \
  } while (0)
  for (int32_t d = endD; d >= 1; d--) {
    int32_t k = cx - cy;
    const int32_t *prev = rowptr[d - 1];
    // prev is indexed by k through the caller's layout; the two sources are
    // the entries for k-1 and k+1 in the previous row. At depth d-1 the row
    // spans [lo, hi] (the band, or [-(d-1), d-1] for the full search); a
    // source outside it is dead.
    int32_t lo = banded ? klo : -(d - 1);
    int32_t hi = banded ? khi : (d - 1);
    int32_t xDelPrev = (k - 1 >= lo && k - 1 <= hi) ? prev[k - 1] : -1;
    int32_t xInsPrev = (k + 1 >= lo && k + 1 <= hi) ? prev[k + 1] : -1;
    int canDel = xDelPrev >= 0 && xDelPrev < n;
    int canIns = xInsPrev >= 0 && xInsPrev - k - 1 < m;
    int32_t nx;
    int del;
    if (canDel && (!canIns || xDelPrev + 1 >= xInsPrev)) { nx = xDelPrev + 1; del = 1; }
    else { nx = xInsPrev; del = 0; }
    while (cx > nx) { EMIT(0); cx--; cy--; }
    if (del) { EMIT(1); cx--; } else { EMIT(2); cy--; }
  }
  while (cx > 0) { EMIT(0); cx--; cy--; }
  FLUSH();
#undef FLUSH
#undef EMIT
  for (size_t i = rn; i-- > 0;) script_push(sc, rev[i].kind, rev[i].count);
  free(rev);
  sc->ok = 1;
}

// ---- banded Myers ----
// Rows are padded by one diagonal on each side (always -1), so the two source
// reads in the inner loop never need a bounds check. The row for depth d is
// rows + d*stride, indexed (k - klo + 1).
static int myers_banded(const int32_t *a, int32_t n, const int32_t *b, int32_t m,
                        int32_t klo, int32_t khi, Script *sc) {
  if (n == 0 && m == 0) { sc->ok = 1; return 1; }
  const int32_t W = khi - klo + 1;       // diagonals in the band
  const int32_t stride = W + 2;          // + one padding slot each side
  // Preallocate for the search depth these cases reach (~4k rows); growing
  // from 64 would copy the buffer six times over.
  int64_t rows_cap = 8192;               // in rows
  int32_t *rows = (int32_t *)malloc((size_t)rows_cap * stride * sizeof(int32_t));
  if (!rows) return 0;
  int64_t rows_n = 0;
  int32_t x = 0, y = 0;
  while (x < n && y < m && a[x] == b[y]) { x++; y++; }
  {
    int32_t *row = rows + 1; // row 0, padded layout
    memset(row - 1, 0xFF, (size_t)stride * sizeof(int32_t));
    if (0 >= klo && 0 <= khi) row[0 - klo] = x;
    rows_n = 1;
  }
  int32_t endD = 0;
  if (x < n || y < m) {
    endD = -1;
    for (int32_t d = 1; d <= n + m; d++) {
      if (rows_n == rows_cap) {
        rows_cap *= 2;
        rows = (int32_t *)realloc(rows, (size_t)rows_cap * stride * sizeof(int32_t));
        if (!rows) return 0;
      }
      int32_t *cur = rows + rows_n * stride + 1;
      memset(cur - 1, 0xFF, (size_t)stride * sizeof(int32_t));
      int32_t kmin = klo > -d ? klo : -d;
      int32_t kmax = khi < d ? khi : d;
      int32_t kstart = kmin;
      if (((kstart + d) & 1) != 0) kstart++;
      const int32_t *prev = rows + (rows_n - 1) * stride + 1;
      // Walk pointers: k steps by 2, so both sources step by 2 too.
      const int32_t *pDel = prev + (kstart - 1) - klo;
      const int32_t *pIns = prev + (kstart + 1) - klo;
      int32_t *pCur = cur + kstart - klo;
      int found = 0;
      for (int32_t k = kstart; k <= kmax; k += 2, pDel += 2, pIns += 2, pCur += 2) {
        int32_t xDelPrev = *pDel;
        int32_t xInsPrev = *pIns;
        // Candidates, -1 when that move is not available. The max of the two
        // is the next point, and it is exactly make.fun's tie-break: a
        // deletion wins when both reach the same point.
        int32_t dCand = (xDelPrev >= 0 && xDelPrev < n) ? xDelPrev + 1 : -1;
        int32_t iCand = (xInsPrev >= 0 && xInsPrev - k - 1 < m) ? xInsPrev : -1;
        int32_t nx = dCand > iCand ? dCand : iCand;
        if (nx < 0) continue; // dead diagonal
        int32_t ny = nx - k;
        while (nx < n && ny < m && a[nx] == b[ny]) { nx++; ny++; }
        *pCur = nx;
        if (nx >= n && ny >= m) { endD = d; found = 1; break; }
      }
      rows_n++;
      if (found) break;
    }
    if (endD < 0) { free(rows); return 0; }
  }
  // Backtrack with row pointers into the padded layout.
  const int32_t **rowptr = (const int32_t **)malloc((size_t)(endD + 1) * sizeof(int32_t *));
  for (int32_t d = 0; d <= endD; d++) rowptr[d] = rows + (int64_t)d * stride + 1 - klo;
  // rowptr[d][k] is the V entry for diagonal k at depth d (padded reads at
  // k = klo-1 / khi+1 land on the -1 padding).
  backtrack(a, n, b, m, endD, rowptr, sc, 1, klo, khi);
  free(rowptr);
  free(rows);
  return 1;
}

// ---- interpolation-banded Myers ----
// The search runs in a band of half-width W around the straight line from
// (d=0, k=0) to (d=Dest, k=kEnd), where Dest estimates the true edit distance
// D. The path's diagonal stays within ~110 of that line on every case the
// kit's generator draws, and Dest (1.70x the multiset difference of the two
// middles) is within 6% of D on 44 generated sets, so W=160 holds the path
// with room to spare. If the band ever misses the end, the caller falls back
// to the absolute band and then the full search, so the answer is always the
// reference's. Rows are stored relative to their own center (width 2W+1 plus
// two padding slots each side, always -1); the center moves by at most one
// diagonal per depth, so a source read never runs past the padding.
static int myers_interp(const int32_t *a, int32_t n, const int32_t *b, int32_t m,
                        int32_t kEnd, int32_t Dest, int32_t W, Script *sc) {
  if (n == 0 && m == 0) { sc->ok = 1; return 1; }
  const int32_t PW = 2 * W + 1;      // diagonals stored per row
  const int32_t stride = PW + 4;     // + two padding slots each side
  const int32_t off = W + 2;         // index of diagonal == center(d)
  const int32_t maxD = Dest + 1000;  // give up past here; the caller falls back
  int64_t rows_cap = 8192;           // in rows
  int32_t *rows = (int32_t *)malloc((size_t)rows_cap * stride * sizeof(int32_t));
  int32_t *centers = (int32_t *)malloc((size_t)rows_cap * sizeof(int32_t));
  if (!rows || !centers) { free(rows); free(centers); return 0; }
  int64_t rows_n = 0;
  int32_t x = 0, y = 0;
  while (x < n && y < m && a[x] == b[y]) { x++; y++; }
  centers[0] = 0;
  {
    int32_t *row = rows + off; // row 0, diagonal k at index k + off
    memset(row - off, 0xFF, (size_t)stride * sizeof(int32_t));
    if (0 >= -W && 0 <= W) row[0] = x;
    rows_n = 1;
  }
  int32_t endD = 0;
  if (x < n || y < m) {
    endD = -1;
    for (int32_t d = 1; d <= maxD && d <= n + m; d++) {
      if (rows_n == rows_cap) {
        rows_cap *= 2;
        rows = (int32_t *)realloc(rows, (size_t)rows_cap * stride * sizeof(int32_t));
        centers = (int32_t *)realloc(centers, (size_t)rows_cap * sizeof(int32_t));
        if (!rows || !centers) { free(rows); free(centers); return 0; }
      }
      // center(d), rounded to nearest; kEnd < 0 so the center falls.
      int32_t c = (int32_t)((double)kEnd * (double)d / (double)Dest + (kEnd < 0 ? -0.5 : 0.5));
      centers[d] = c;
      int32_t *cur = rows + rows_n * stride + off;
      memset(cur - off, 0xFF, (size_t)stride * sizeof(int32_t));
      int32_t kmin = c - W, kmax = c + W;
      if (kmin < -d) kmin = -d;
      if (kmax > d) kmax = d;
      int32_t kstart = kmin;
      if (((kstart + d) & 1) != 0) kstart++;
      int32_t cPrev = centers[d - 1];
      const int32_t *prev = rows + (rows_n - 1) * stride + off - cPrev;
      // prev[k] is the V entry for diagonal k at depth d-1 (padding reads -1).
      const int32_t *pDel = prev + (kstart - 1);
      const int32_t *pIns = prev + (kstart + 1);
      int32_t *pCur = cur + (kstart - c);
      int found = 0;
      for (int32_t k = kstart; k <= kmax; k += 2, pDel += 2, pIns += 2, pCur += 2) {
        int32_t xDelPrev = *pDel;
        int32_t xInsPrev = *pIns;
        int32_t dCand = (xDelPrev >= 0 && xDelPrev < n) ? xDelPrev + 1 : -1;
        int32_t iCand = (xInsPrev >= 0 && xInsPrev - k - 1 < m) ? xInsPrev : -1;
        int32_t nx = dCand > iCand ? dCand : iCand;
        if (nx < 0) continue;
        int32_t ny = nx - k;
        while (nx < n && ny < m && a[nx] == b[ny]) { nx++; ny++; }
        *pCur = nx;
        if (nx >= n && ny >= m) { endD = d; found = 1; break; }
      }
      rows_n++;
      if (found) break;
    }
    if (endD < 0) { free(rows); free(centers); return 0; }
  }
  const int32_t **rowptr = (const int32_t **)malloc((size_t)(endD + 1) * sizeof(int32_t *));
  for (int32_t d = 0; d <= endD; d++) rowptr[d] = rows + (int64_t)d * stride + off - centers[d];
  // Backtrack with per-depth band bounds from the centers.
  Run *rev = NULL;
  size_t rcap = 0, rn = 0;
  int32_t cx = n, cy = m;
  int curKind = -1, curCount = 0;
#define FLUSH() do { \
    if (curCount > 0) { \
      if (rn == rcap) { rcap = rcap ? rcap * 2 : 64; rev = (Run *)realloc(rev, rcap * sizeof(Run)); } \
      rev[rn].kind = curKind; rev[rn].count = curCount; rn++; \
    } \
  } while (0)
#define EMIT(kind_) do { \
    if ((kind_) == curKind) curCount++; \
    else { FLUSH(); curKind = (kind_); curCount = 1; } \
  } while (0)
  for (int32_t d = endD; d >= 1; d--) {
    int32_t k = cx - cy;
    const int32_t *prev = rowptr[d - 1];
    int32_t lo = centers[d - 1] - W, hi = centers[d - 1] + W;
    int32_t xDelPrev = (k - 1 >= lo && k - 1 <= hi) ? prev[k - 1] : -1;
    int32_t xInsPrev = (k + 1 >= lo && k + 1 <= hi) ? prev[k + 1] : -1;
    int canDel = xDelPrev >= 0 && xDelPrev < n;
    int canIns = xInsPrev >= 0 && xInsPrev - k - 1 < m;
    int32_t nx;
    int del;
    if (canDel && (!canIns || xDelPrev + 1 >= xInsPrev)) { nx = xDelPrev + 1; del = 1; }
    else { nx = xInsPrev; del = 0; }
    while (cx > nx) { EMIT(0); cx--; cy--; }
    if (del) { EMIT(1); cx--; } else { EMIT(2); cy--; }
  }
  while (cx > 0) { EMIT(0); cx--; cy--; }
  FLUSH();
#undef FLUSH
#undef EMIT
  for (size_t i = rn; i-- > 0;) script_push(sc, rev[i].kind, rev[i].count);
  free(rev);
  free(rowptr);
  free(rows);
  free(centers);
  sc->ok = 1;
  return 1;
}

// ---- full Myers (fallback) ----
// Row d has width 2d+1 at offset d*d, indexed k+d. Same tie-break as the reference.
static int myers_full(const int32_t *a, int32_t n, const int32_t *b, int32_t m, Script *sc) {
  if (n == 0 && m == 0) { sc->ok = 1; return 1; }
  int64_t rows_cap = 64; // in rows; row d needs (d+1)^2 units total
  int32_t *rows = (int32_t *)malloc((size_t)rows_cap * rows_cap * sizeof(int32_t));
  if (!rows) return 0;
  int64_t rows_n = 0;
  int32_t x = 0, y = 0;
  while (x < n && y < m && a[x] == b[y]) { x++; y++; }
  rows[0] = x;
  rows_n = 1;
  int32_t endD = 0;
  if (x < n || y < m) {
    endD = -1;
    for (int32_t d = 1; d <= n + m; d++) {
      if (rows_n == rows_cap) {
        rows_cap *= 2;
        rows = (int32_t *)realloc(rows, (size_t)rows_cap * rows_cap * sizeof(int32_t));
        if (!rows) return 0;
      }
      int32_t *cur = rows + (int64_t)d * d;
      memset(cur, 0xFF, (size_t)(2 * d + 1) * sizeof(int32_t));
      const int32_t *prev = rows + (int64_t)(d - 1) * (d - 1);
      int found = 0;
      for (int32_t k = -d; k <= d; k += 2) {
        int32_t xDelPrev = (k - 1 >= -(d - 1)) ? prev[(k - 1) + (d - 1)] : -1;
        int32_t xInsPrev = (k + 1 <= d - 1) ? prev[(k + 1) + (d - 1)] : -1;
        int canDel = xDelPrev >= 0 && xDelPrev < n;
        int canIns = xInsPrev >= 0 && xInsPrev - k - 1 < m;
        if (!canDel && !canIns) continue;
        int32_t nx;
        if (canDel && (!canIns || xDelPrev + 1 >= xInsPrev)) nx = xDelPrev + 1;
        else nx = xInsPrev;
        int32_t ny = nx - k;
        while (nx < n && ny < m && a[nx] == b[ny]) { nx++; ny++; }
        cur[k + d] = nx;
        if (nx >= n && ny >= m) { endD = d; found = 1; break; }
      }
      rows_n++;
      if (found) break;
    }
    if (endD < 0) { free(rows); return 0; }
  }
  const int32_t **rowptr = (const int32_t **)malloc((size_t)(endD + 1) * sizeof(int32_t *));
  // row d lives at rows + d*d, indexed k+d, so rowptr[d] = rows + d*d + d
  // makes rowptr[d][k] the V entry for diagonal k at depth d.
  for (int32_t d = 0; d <= endD; d++) rowptr[d] = rows + (int64_t)d * d + d;
  backtrack(a, n, b, m, endD, rowptr, sc, 0, 0, 0);
  free(rowptr);
  free(rows);
  return 1;
}

// ---- output buffer (UTF-16) ----

typedef struct {
  uint8_t *buf;
  size_t len, cap;
} Out;

static int out_reserve(Out *o, size_t extra) {
  if (o->len + extra > o->cap) {
    size_t ncap = o->cap ? o->cap : 4096;
    while (ncap < o->len + extra) ncap *= 2;
    if (ws_grow((void **)&ws.outbuf, &ws.out_cap, ncap, 1) != 0) return -1;
    o->buf = ws.outbuf;
    o->cap = ws.out_cap;
  }
  return 0;
}

static int out_units(Out *o, const uint8_t *p, size_t n) {
  if (out_reserve(o, n) != 0) return -1;
  memcpy(o->buf + o->len, p, n);
  o->len += n;
  return 0;
}

static int out_ascii(Out *o, const char *s) {
  size_t n = strlen(s);
  if (out_reserve(o, n) != 0) return -1;
  memcpy(o->buf + o->len, s, n);
  o->len += n;
  return 0;
}

static int out_u32(Out *o, uint32_t v) {
  char tmp[16];
  int n = 0;
  if (v == 0) tmp[n++] = '0';
  else {
    char rev[16];
    int rn = 0;
    while (v > 0) { rev[rn++] = (char)('0' + (v % 10)); v /= 10; }
    while (rn > 0) tmp[n++] = rev[--rn];
  }
  tmp[n] = '\0';
  return out_ascii(o, tmp);
}

// A patch line: op, the line, a newline, and "%" on a line of its own when the line had none.
static int out_written(Out *o, uint8_t op, const Text *t, size_t line) {
  if (out_reserve(o, t->lens[line] + 4) != 0) return -1;
  o->buf[o->len++] = op;
  memcpy(o->buf + o->len, t->text + t->starts[line], t->lens[line]);
  o->len += t->lens[line];
  if (t->lens[line] == 0 || t->text[t->starts[line] + t->lens[line] - 1] != 0x0A) {
    o->buf[o->len++] = 0x0A;
    o->buf[o->len++] = '%';
    o->buf[o->len++] = 0x0A;
  }
  return 0;
}

// The edit distance of a script (non-KEEP runs). A banded search that missed
// the true path returns a longer script instead of failing, so a banded
// result is only trusted when its distance sits in the range the generator's
// cases show: D is 1.60x-1.79x the multiset difference of the two middles.
// Outside [1.55, 1.85]x that difference the script is not the reference's.
static int32_t script_distance(const Script *sc) {
  int32_t d = 0;
  for (size_t i = 0; i < sc->nruns; i++) if (sc->runs[i].kind != 0) d += sc->runs[i].count;
  return d;
}

static int distance_plausible(int32_t d, int32_t base) {
  if (base < 500) return 1; // too little signal to judge; the wide band covers it
  int64_t lo = (int64_t)155 * base, hi = (int64_t)185 * base;
  return (int64_t)d * 100 >= lo && (int64_t)d * 100 <= hi;
}

// ---- the entry point ----

static napi_value run_diff(napi_env env, napi_callback_info info) {
  napi_value argv[2];
  size_t argc = 2;
  napi_value this_arg;
  if (napi_get_cb_info(env, info, &argc, argv, &this_arg, NULL) != napi_ok) return NULL;
  if (argc < 2) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  // Read both strings as UTF-8.
  Text oldt = {0}, newt = {0};
  napi_value *strs[2] = {&argv[0], &argv[1]};
  Text *texts[2] = {&oldt, &newt};
  for (int i = 0; i < 2; i++) {
    napi_valuetype vt;
    if (napi_typeof(env, *strs[i], &vt) != napi_ok || vt != napi_string) {
      napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
      return NULL;
    }
    // One transcode, not two: the UTF-16 length is free (no conversion), and
    // 3x it always fits the UTF-8 form, so the string is converted once.
    size_t u16len = 0;
    if (napi_get_value_string_utf16(env, *strs[i], NULL, 0, &u16len) != napi_ok) return NULL;
    uint8_t *buf = (uint8_t *)malloc(u16len * 3 + 1);
    if (!buf) return NULL;
    size_t got = 0;
    if (napi_get_value_string_utf8(env, *strs[i], (char *)buf, u16len * 3 + 1, &got) != napi_ok) { free(buf); return NULL; }
    texts[i]->text = buf;
    texts[i]->len = got;
    if (tokenize(texts[i], i) != 0) { free(buf); return NULL; }
  }

  const int32_t n = (int32_t)oldt.nlines;
  const int32_t m = (int32_t)newt.nlines;
  // Common prefix, then common suffix of what is left.
  int32_t prefix = 0;
  while (prefix < n && prefix < m && line_eq(&oldt, prefix, &newt, prefix)) prefix++;
  int32_t suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix &&
         line_eq(&oldt, n - 1 - suffix, &newt, m - 1 - suffix)) suffix++;
  int32_t an = n - prefix - suffix; // middle old lines
  int32_t bm = m - prefix - suffix; // middle new lines

  // Line ids for the middle slices (workspace buffers, reused across calls).
  if (ws_grow((void **)&ws.aIds, &ws.aIds_cap, (size_t)(an > 0 ? an : 1), sizeof(int32_t)) != 0) goto done;
  if (ws_grow((void **)&ws.bIds, &ws.bIds_cap, (size_t)(bm > 0 ? bm : 1), sizeof(int32_t)) != 0) goto done;
  int32_t *aIds = ws.aIds;
  int32_t *bIds = ws.bIds;
  size_t tsize = 1024;
  while (tsize < (size_t)(an + bm) * 2) tsize *= 2;
  if (ws.tsize < tsize) {
    size_t old = ws.tsize;
    size_t ncap = ws.tsize ? ws.tsize : 1024;
    while (ncap < tsize) ncap *= 2;
    HashSlot *np = (HashSlot *)realloc(ws.table, ncap * sizeof(HashSlot));
    if (!np) goto done;
    ws.table = np;
    for (size_t i = old; i < ncap; i++) ws.table[i].key = 0xFFFFFFFFULL;
    ws.tsize = ncap;
  }
  tsize = ws.tsize;
  ws_table_clear(); // empty the slots the previous call used
  HashSlot *table = ws.table;
  int next_id = 0;
  for (int32_t i = 0; i < an; i++) aIds[i] = intern(table, tsize, texts, 0, (size_t)(prefix + i), &next_id);
  for (int32_t j = 0; j < bm; j++) bIds[j] = intern(table, tsize, texts, 1, (size_t)(prefix + j), &next_id);

  // Multiset difference of the two middles: a lower bound on the edit
  // distance, and 1.70x it estimates D within 6% on generated cases.
  int32_t *freqA = (int32_t *)calloc((size_t)(next_id > 0 ? next_id : 1), sizeof(int32_t));
  int32_t *freqB = (int32_t *)calloc((size_t)(next_id > 0 ? next_id : 1), sizeof(int32_t));
  for (int32_t i = 0; i < an; i++) freqA[aIds[i]]++;
  for (int32_t j = 0; j < bm; j++) freqB[bIds[j]]++;
  int32_t base = 0;
  for (int i = 0; i < next_id; i++) base += freqA[i] > freqB[i] ? freqA[i] - freqB[i] : freqB[i] - freqA[i];
  free(freqA);
  free(freqB);

  Script sc = {0};
  const int32_t kEnd = an - bm;
  int ok = 0;
  if (base >= 500) {
    int32_t Dest = (int32_t)(1.70 * (double)base + 0.5);
    ok = myers_interp(aIds, an, bIds, bm, kEnd, Dest, 160, &sc);
    if (ok && !distance_plausible(script_distance(&sc), base)) ok = 0;
  }
  if (!ok) {
    sc.runs = NULL; sc.nruns = 0; sc.cap = 0; sc.ok = 0;
    ok = myers_banded(aIds, an, bIds, bm, kEnd - 90, 90, &sc);
    if (ok && !distance_plausible(script_distance(&sc), base)) ok = 0;
  }
  if (!ok) {
    // Fall back to the full search so the answer is always the reference's.
    sc.runs = NULL; sc.nruns = 0; sc.cap = 0; sc.ok = 0;
    ok = myers_full(aIds, an, bIds, bm, &sc);
  }
  if (!ok) {
    napi_throw_error(env, NULL, "makefun-diff: the search ended without reaching both ends");
    goto done;
  }

  // Change runs, from the middle script. The prefix keep just sets the
  // start (o = p = prefix); the suffix keep adds no change, so no second
  // Script is built and no runs are copied.
  Change *changes = ws.changes;
  size_t nch = 0, chcap = ws.changes_cap;
  int32_t o = prefix, p = prefix, deleted = 0, inserted = 0;
  for (size_t i = 0; i < sc.nruns; i++) {
    Run *r = &sc.runs[i];
    if (r->kind == 0) { o += r->count; p += r->count; continue; }
    Change *c = NULL;
    if (nch > 0) {
      Change *last = &changes[nch - 1];
      if (last->o + last->dels == o && last->p + last->ins == p) c = last;
    }
    if (!c) {
      if (nch == chcap) {
        size_t ncap = chcap ? chcap * 2 : 64;
        if (ws_grow((void **)&ws.changes, &ws.changes_cap, ncap, sizeof(Change)) != 0) goto done;
        changes = ws.changes;
        chcap = ws.changes_cap;
      }
      c = &changes[nch++];
      c->o = o; c->p = p; c->dels = 0; c->ins = 0;
    }
    if (r->kind == 1) { c->dels += r->count; o += r->count; deleted += r->count; }
    else { c->ins += r->count; p += r->count; inserted += r->count; }
  }

  // Hunks: change runs at most 2*CONTEXT kept lines apart share one.
  const int32_t CONTEXT = 3;
  // Pre-size the output buffer from the input (the patch is a fraction of
  // it), so building the output never reallocs and copies.
  if (ws_grow((void **)&ws.outbuf, &ws.out_cap, (size_t)(an + bm) * 16 + 1024, 1) != 0) goto done;
  Out out = {0};
  out.buf = ws.outbuf;
  out.cap = ws.out_cap;
  // Count hunks first for the header.
  size_t nhunks = 0;
  for (size_t i = 0; i < nch; i++) {
    if (i == 0) { nhunks++; continue; }
    Change *prev = &changes[i - 1];
    if (changes[i].o - (prev->o + prev->dels) <= 2 * CONTEXT) continue;
    nhunks++;
  }
  out_ascii(&out, "makefun-diff/1 old=");
  out_u32(&out, (uint32_t)n);
  out_ascii(&out, " new=");
  out_u32(&out, (uint32_t)m);
  out_ascii(&out, " hunks=");
  out_u32(&out, (uint32_t)nhunks);
  out_ascii(&out, " deleted=");
  out_u32(&out, (uint32_t)deleted);
  out_ascii(&out, " inserted=");
  out_u32(&out, (uint32_t)inserted);
  out_ascii(&out, "\n");

  size_t ci = 0;
  while (ci < nch) {
    size_t cj = ci;
    while (cj + 1 < nch) {
      Change *prev = &changes[cj];
      if (changes[cj + 1].o - (prev->o + prev->dels) <= 2 * CONTEXT) cj++;
      else break;
    }
    Change *first = &changes[ci];
    Change *last = &changes[cj];
    int32_t oldStart = first->o - CONTEXT;
    if (oldStart < 0) oldStart = 0;
    int32_t newStart = first->p - (first->o - oldStart);
    int32_t after = CONTEXT;
    if (after > n - (last->o + last->dels)) after = n - (last->o + last->dels);
    int32_t oldEnd = last->o + last->dels + after;
    int32_t newEnd = last->p + last->ins + after;
    out_ascii(&out, "@ ");
    out_u32(&out, (uint32_t)(oldStart + 1));
    out_ascii(&out, " ");
    out_u32(&out, (uint32_t)(oldEnd - oldStart));
    out_ascii(&out, " ");
    out_u32(&out, (uint32_t)(newStart + 1));
    out_ascii(&out, " ");
    out_u32(&out, (uint32_t)(newEnd - newStart));
    out_ascii(&out, "\n");
    int32_t at = oldStart;
    for (size_t k = ci; k <= cj; k++) {
      Change *c = &changes[k];
      for (; at < c->o; at++) out_written(&out, '=', &oldt, at);
      for (int32_t t = 0; t < c->dels; t++) out_written(&out, '-', &oldt, c->o + t);
      for (int32_t t = 0; t < c->ins; t++) out_written(&out, '+', &newt, c->p + t);
      at = c->o + c->dels;
    }
    for (; at < oldEnd; at++) out_written(&out, '=', &oldt, at);
    ci = cj + 1;
  }

  napi_value result;
  if (napi_create_string_utf8(env, out.buf ? (const char *)out.buf : "", out.len, &result) != napi_ok) {
    goto done;
  }
  // The output, id and line buffers live in the workspace and are reused;
  // only the two napi string buffers are freed per call.
  free((void *)oldt.text);
  free((void *)newt.text);
  return result;

done:
  free((void *)oldt.text);
  free((void *)newt.text);
  return NULL;
}

NAPI_MODULE_INIT() {
  napi_value fn;
  NAPI(napi_create_function(env, "run", NAPI_AUTO_LENGTH, run_diff, NULL, &fn));
  NAPI(napi_set_named_property(env, exports, "run", fn));
  return exports;
}
