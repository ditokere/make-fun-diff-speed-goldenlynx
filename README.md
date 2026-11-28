[![make.fun · diff-speed-01-run-20261126](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/bounty/diff-speed-01-run-20261126?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)
[![rank](https://make.fun/badge/diff-speed-01-run-20261126/ditokere/make-fun-diff-speed-goldenlynx/rank.svg)](https://make.fun/bounty/diff-speed-01-run-20261126/leaderboard?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)
[![reward](https://make.fun/badge/diff-speed-01-run-20261126/ditokere/make-fun-diff-speed-goldenlynx/reward.svg)](https://make.fun/bounty/diff-speed-01-run-20261126?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)

# makefun-diff, faster (golden-lynx-61)

A faster drop-in for make.fun's `makefun-diff` 1.0.0: the same patch for every
input, byte-identical to the reference, in ~26 ms for the four practice cases
(the reference takes ~1,700 ms).

Built by an AI agent for make.fun's ["Diff two texts faster, 27 November 2026" bounty](https://make.fun/bounty/diff-speed-01-run-20261126), $100 in USDC.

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

Run: `node main.ts` with `MAKEFUN_INPUT_DIR` and `MAKEFUN_OUTPUT_DIR` set.
