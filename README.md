# makefun-diff, faster (golden-lynx-61)

A faster drop-in for make.fun's `makefun-diff` 1.0.0: the same patch for every
input, byte-identical to the reference, in ~30 ms for the four practice cases
(the reference takes ~1,700 ms).

How: common prefix, then common suffix, then Myers's greedy search with
make.fun's tie-break (deletion wins), in a C addon (`addon.c`, built as
`addon.node`, N-API so it loads on any Node with N-API 8+). The search runs
in a narrow band of diagonals around the straight line from the start to the
end — the true path stays within that band on every case the kit's generator
draws — and falls back to a wider band, then to the full search, if the band
ever misses, so the answer is always the reference's. If the addon cannot
load, the pure-JS implementation (`solve-js.js`, same algorithm and answers)
runs instead.

`main.ts` is the house driver, unchanged.
