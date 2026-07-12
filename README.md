# Thud endgame tablebases

Retrograde-solved endgame tables for [Thud](https://en.wikipedia.org/wiki/Thud_(game)),
the asymmetric board game from Terry Pratchett's Discworld. The project currently
solves the **1 dwarf vs k trolls** family (k ≤ 4 computed so far) exactly: for every
legal position it stores the game-theoretic value and the distance to the first
capture under optimal play.

Written in C++23, no dependencies beyond the standard library. Solver and
verifier are both multi-threaded (`THUD_THREADS` overrides; the solver
defaults to the physical core count).

## The game, briefly

Thud is played on a 15×15 board with a leg-5 triangle cut from each corner
(an octagon of 165 playable cells). The central square (h8) holds the immovable
Thudstone, leaving 164 occupiable squares. The board has full 8-fold (D4)
symmetry.

- **Dwarfs** move like chess queens (any distance, no jumping, never capture by
  moving). A *line* of n dwarfs can hurl the front dwarf up to n squares onto a
  troll, capturing it. A lone dwarf is a line of 1: it can only "hurl" itself
  onto a troll on an **adjacent** square.
- **Trolls** step one square in any direction; on landing they capture **all**
  dwarfs adjacent to the landing square. A line of n trolls can shove the front
  troll up to n squares, but only onto a square adjacent to at least one dwarf
  (distance ≥ 2, and again everything adjacent to the landing square is taken).

## Value model

Each position stores the **optimal score margin from the dwarfs' point of
view**, with a troll worth 4 dwarfs. In the 1-vs-k class the interesting
quantities are:

- `M = 1 − 4k` — the *no-progress* value: dwarf alive, k trolls alive, and
  neither side can force a capture (the dwarf shuffles forever).
- Values **below** M are exactly `−4k`: the dwarf was caught without converting.
  (This is a theorem, not a convention: any hurl first would put the line above
  M, because `−4(k−1) = M + 3`.)
- Values **above** M mean the dwarf forces a hurl and the game converts to the
  solved 1-vs-(k−1) table.

Together these give the **four-value theorem**: every position of the class is
worth exactly one of `M−1`, `M`, `M+3`, `M+4` — a converting hurl can never be
followed by a second conversion, because a troll landing next to the dwarf
captures it in the same move, so no wall can ever close around a live dwarf.
The solver exploits this by storing all value-like arrays as 2-bit codes.

Alongside the value, each position stores **DTC** (distance to capture, in
plies): the converting side drives toward the nearest value-preserving capture,
the defender delays it. `DTC = ∞` iff the value is exactly M.

## Results

Folded class sizes and solve cost on 12 threads (12-core / 24-thread
desktop, 32 GB RAM); the single-threaded numbers are kept for scale:

| k | folded positions | solve time | 1-thread | peak RSS | table on disk |
|--:|-----------------:|-----------:|---------:|---------:|--------------:|
| 0 | 52 | — | — | — | 92 B |
| 1 | 8,476 | 3 ms | 6 ms | — | 11 KB |
| 2 | 686,556 | 40 ms | 0.34 s | ~7 MB | 0.9 MB |
| 3 | 36,845,172 | 2.1 s | 19 s | 0.07 GB | 46 MB |
| 4 | 1,473,806,880 | 2.0 min | 18.7 min | 2.5 GB | 1.85 GB |

(Peak RSS includes the resident pages of the memory-mapped output file, which
are evictable page cache rather than anonymous RAM — the hard anonymous
footprint at k = 4 is ~1.1 GB, the DTC phase's 6 bits/position.)

Findings so far:

- **One or two trolls can never catch a lone dwarf.** Every k ≤ 2 capture is
  immediate (max DTC = 1); there are zero positions where a capture is forced
  but takes preparation.
- **Three trolls can.** The pursuit theorem breaks at k = 3: 77 folded
  troll-to-move positions are forced-but-not-immediate wins, with max DTC = 3.
- **Four trolls hunt in earnest.** k = 4 has 25,445 forced-but-not-immediate
  positions and **max DTC = 21**. The deepest win is a pure caging pattern:
  dwarf h15, trolls f12/f11/a10/m10, troll to move. One preparatory move
  (f12–g12) seals a two-square cage — the dwarf can only shuttle f15↔g15 —
  then the far troll marches a nine-step staircase from m10 to h13 while two
  trolls never move at all, and h13–g14 lands adjacent and captures.
  Reproduce it with:

  ```
  ./Thud_Endgames show <dir> t Dh15 Tf12 Tf11 Ta10 Tm10
  ```

- **k = 4 is also the first class with an "upward" region**: positions above M
  that are not direct conversion seeds. The minimal witnesses are the eight
  corner squares with exactly four neighbours — four trolls occupying all four
  neighbours have no capture (no empty square adjacent to the dwarf) but must
  vacate one on their turn, giving the dwarf a hurl. Three trolls can never
  enclose this way, which is why k ≤ 3 solves have no such region.

k = 4 value histogram (M = −15): `−16: 306,654,347 | −15: 1,044,628,328 |
−12: 34,950,240 | −11: 87,573,965` — so with best play, 21% of placements end
with the dwarf caught, 71% shuffle forever, and 8% convert via a hurl.
The DTC histogram thins roughly geometrically (`2: 17,056 … 21: 20`) with a
strong odd-depth skew: forcing the *defender* into zugzwang is the rare step.

## Building

```
cmake -DCMAKE_BUILD_TYPE=Release -B build
cmake --build build -j
```

Requires a C++23 compiler (developed with GCC). All commands below refer to the
resulting `build/Thud_Endgames` binary.

## Usage

```
Thud_Endgames test
Thud_Endgames solve  <max_k> <dir>
Thud_Endgames verify <dir> <k> [samples]
Thud_Endgames probe  <dir> <max_k>
Thud_Endgames demo   <dir> <max_k>
Thud_Endgames show   <dir> <side> <piece...>
```

- **`test`** (default) — self-checks: perft, index round-trips, un-move
  soundness/completeness, fast-path vs spec-generator equivalence, then
  solver anchoring: the k=1 closed form over all positions, the k=1
  full-vs-folded index comparison, and the **full-sweep verify trio**
  (Bellman + DTC recurrence + behavioural playout) at k ≤ 2.
  `THUD_FULL=1` adds a full-index k=2 solve and fold cross-check.
- **`solve <max_k> <dir>`** — solves k = 0..max_k in order (each table feeds
  the next) and writes `<dir>/thud_1vK_<k>.tb`.
- **`verify <dir> <k> [samples]`** — independent verification of a solved
  table; `samples = 0` sweeps every position, default is 5,000,000 random
  ones. Exit code 0/1. See *Verification* below.
- **`probe <dir> <max_k>`** — histograms, the list of forced-but-not-immediate
  captures, and the deepest (max-DTC) position of class max_k.
- **`demo <dir> <max_k>`** — picks a DTC-3 position and prints the optimal line.
- **`show <dir> <side> <piece...>`** — prints the optimal line from a concrete
  position. Side is `d`/`t` (side to move); pieces are `D`/`T` plus a
  coordinate, e.g. `show tb t Dh15 Tf12 Tf11 Ta10 Tm10`. Coordinates are
  files `a`–`o` and rows `1`–`15`; the Thudstone sits on h8.

Environment variables:

| variable | effect |
|---|---|
| `THUD_TIMING=1` | per-phase timing, op counters, and RSS/peak-RSS for the solver |
| `THUD_THREADS=n` | thread count for `verify` (default: hardware concurrency) |
| `THUD_FULL=1` | enables the slow parts of `test` |

## Source layout

| file | contents |
|---|---|
| `board.h/.cpp` | the octagonal board as a 225-byte array (`Void`/`Empty`/`Dwarf`/`Troll`/`Stone`), compile-time empty-board template, coordinate helpers, ASCII rendering |
| `moves.h/.cpp` | the **spec** move generator (`generate_moves`), quiet un-move generator (`generate_unmoves`), and validated 1-dwarf fast paths used by the solver (`troll_can_capture_1d`, `quiet_moves_1d`, `quiet_unmoves_1d`); perft |
| `index.h/.cpp` | compile-time geometry and binomial tables; `EndgameIndex` — plain combinatorial rank/unrank of (dwarf square, troll set, side to move), no symmetry |
| `sym_index.h/.cpp` | `SymIndex` — the D4-folded index the solver runs on (~6.3× smaller), including `rank_all` for twin slots and `sym_transform` |
| `solver.h` | `solve_endgame_retro` — the graph-free retrograde solver described below — plus its packed-storage primitives (`Pack2`, `Bit1`, `ValueView`) |
| `tablebase.h/.cpp` | binary table format (v4: header, packed 2-bit value codes, `uint8 dtc[]`), the `TableFileWriter` mapped-output writer the solver fills in place, the `TableMap` read-only mapping every consumer probes tables through, and the `Tablebase` probe API for arbitrary boards |
| `main.cpp` | test suite, CLI commands, and the independent verifier |

## How the solver works

`solve_endgame_retro` never stores the game graph. The key observation is that
while solving class (1, k), **capturing moves never change value**: a troll
capture ends the game (`−4k`) and a dwarf hurl converts into the already-solved
(1, k−1) table. Only *quiet* moves stay inside the class, so backward
propagation only needs the quiet un-move generator, and no capture array is
stored at all: captures are grounded into the value array once at the start,
and the one late consumer recomputes them on demand.

The solve then runs in phases:

1. **Pass 1** — ground every immediate capture directly in `val`, from local
   piece-list tests (no move generation): can a troll step/shove next to the
   dwarf (→ −4k), can the dwarf hurl onto an adjacent troll (→ best child
   value from the k−1 table; every dwarf capture beats M, so the write also
   marks the node). Afterwards each pass finds its seeds by scanning `val`
   for entries off M.
2. **Upward pass** — monotone-increasing propagation of the region *above* M
   (dwarf converts). Seeds are `val > M` dwarf nodes; dwarf (max) predecessors
   take an O(1) max-rule, troll (min) predecessors rise only when *all* quiet
   children rose — detected by dirty-bit rescans against the published-value
   shadow, not by counting (see below). Empty for k ≤ 3; real from k = 4
   (the corner enclosures).
3. **Pass 2** — monotone-decreasing propagation of the region *below* M
   (dwarf caught), the mirror image and the bulk of the runtime: troll (min)
   predecessors take an O(1) min-rule, dwarf (max) predecessors are
   dirty-marked and rescanned. Because below-M values are binary (−4k or
   not), every node changes value at most once.
4. **DTC pass** — a second retrograde over value-preserving edges only, and
   under generation order it is an exact **BFS layering**: a node settles in
   the generation matching its DTC. A settling node marks its
   value-preserving predecessors *dirty* in the next frontier; a drained
   dirty node re-derives its state by rescanning ground truth, so no
   per-node counters survive between generations. Converters (who minimize)
   settle immediately — "dirty" means some successor settled in the previous
   layer, and the first time that happens is the min. Defenders (who
   maximize) settle one layer after the last of their value-preserving
   successors: their rescan walks the children and early-exits on the first
   unpublished one (harmless — that child's own settlement re-marks the
   defender dirty). Settlements publish into the "broadcast" bitmap only at
   generation end: a defender must not see a same-generation settle, or it
   would land one layer short. The init sweep re-derives each decided
   converter's best immediate capture on demand — the same local tests and
   k−1-table lookups as pass 1 — because by now `val` is ambiguous (pass 2
   spread −4k to capture-less nodes, the up-pass may have raised a node above
   its capture). DTC-1 nodes are globally minimal, so they are
   published as final at init without ever entering a frontier. Every slot
   is written exactly once and never read back — which is why `dtc[]` does
   not live in RAM at all: the solver writes it straight into the
   memory-mapped output file, whose dirty pages are evictable page cache.

Two mechanisms make this fast and correct:

- **Dirty-bit rescans**: in every pass, the side whose bound moves *toward*
  the incoming event needs no bookkeeping at all (an O(1) min-/max-rule
  update in place), while the opposing side — which may only move once its
  *entire* support has moved — is marked dirty in the next frontier and
  re-derives its state from ground truth when drained. No per-node counters
  exist anywhere; a redundant mark is a no-op, which also disposes of the
  twin over-delivery reasoning entirely. Two things keep the rescan volume
  in check. First, marks are filtered through a 2-bit published-value shadow
  per changing side (`lastv`, `lastv_up`): a node is only dirtied when the
  changing child actually sat on its min/max, which is exact because rescans
  read only published values. Second, the frontier bitmap dedups marks
  within a generation, and the propagation wave moves outward in layers, so
  a node's supporters overwhelmingly change in the *same* generation — at
  k = 4, pass 2's 9.6 G mark events collapse into 613 M rescans, one per
  touched node plus ~zero repeats. (An earlier design kept exact support
  *counts* per max-side node to make every event O(1); under generational
  sweeps that bought nothing — the count-init already cost one rescan per
  node — and its byte-per-position array and random-access decrements made
  it a net loss in both memory and time.)
- **The twin-slot rule**: `SymIndex` deliberately does not dedup the residual
  axis reflection, so a class whose dwarf sits on a mirror axis occupies *two*
  slot codes. Every retro event must be delivered to **every** slot of the
  predecessor's class (`rank_all`), never just the canonical one —
  under-delivery starves a twin and wedges the fixpoint (a bug class the
  k=3 cross-check caught); over-delivery is self-healing.

Storage is sized by the four-value theorem: the working value array and the
published-value shadows all hold 2-bit codes.
The v4 file format stores values in exactly the same packed layout, so
"decoding the output" is a single sequential word copy into the mapped file,
and the next class reads its predecessor table back *packed* through a
read-only mapping (`TableMap`) — the values of both the class being
solved and the class below it never exist byte-wide in RAM.
Propagation runs on a pair of frontier bitmaps swept in alternating
generations instead of an explicit worklist — the passes are monotone
fixpoints, so processing order cannot change the result — which caps the
scratch at a fixed 2 bits per position (a worklist's spikes grow with the
event burst; at k = 4 they added ~4 GB) and turns out to be faster, since
index-ordered sweeps are kinder to the cache than LIFO popping. No byte-wide
scratch remains anywhere: every working structure is a 2-bit packed array or
a bitmap, and the DTC values themselves go straight to the mapped file.

Everything on the hot path works on piece lists (dwarf square + sorted troll
squares) rather than boards: ranking, unranking (binary search over a binomial
column), move/un-move enumeration, and adjacency tests are a handful of
coordinate compares. Geometry and binomial tables are `constexpr`, so the
accessors compile to inline array loads.

(Historical note: an independent reference solver — full CSR successor graph
plus value iteration — anchored the k ≤ 3 tables byte-exact and has since
been retired; its graph for k = 4 would have needed ~150 GB, which is what
motivated the retrograde design at ~2.5 GB peak. Its correctness role is now
carried by the full-sweep verify trio in the test suite and by `verify`.)

## Verification

Tables for k ≤ 3 were originally verified **byte-exact** against an
independent reference solver (since retired), and each format migration is
checked content-identical against the previously verified tables through an
independent decoder — every solver change since is gated on reproducing
`~/thud_tb` byte-for-byte. The live correctness anchor is the verify trio:
**Bellman consistency alone cannot certify a table** (draw cycles admit
consistent phantom fixpoints), but combined with the DTC recurrence and the
behavioural playout it is grounded in real captures. The test suite runs the
trio full-sweep at k ≤ 2 on every `test` invocation; `verify` runs it at any
k. It deliberately uses only the spec paths (`generate_moves`, board-based
canonical ranking) — none of the solver's fast paths can validate themselves —
and checks:

- full-scan invariants: value range, "below M is exactly −4k", DTC finite ⟺
  value ≠ M;
- per position (sampled or full sweep, multi-threaded): a one-ply **Bellman
  recomputation** of the value, the **DTC recurrence**, a **behavioural
  playout** (walk an optimal line and confirm the capture lands at exactly DTC
  plies), and **twin consistency** (all 8 symmetry transforms rank to slots
  with identical data);
- the eight **corner-enclosure witnesses** at k = 4 (must be valued above M).

A deliberately corrupted table (one value flipped) fails four independent
checks. The full 1.47-billion-position k = 4 sweep passed in ~22 minutes on
24 threads.

`verify` (like `probe`, `demo`, and `show`) reads the tables through a
read-only mapping (`TableMap`) and never decodes them into RAM: values are
unpacked per access from the mapped 2-bit words, DTCs are read in place. Its
resident footprint is evictable page cache, so tables far larger than memory
— the 59 GB k = 5 table, say — remain verifiable on a 32 GB machine.

## Status / roadmap

- k = 0..4 solved and verified; tables total ~1.9 GB on disk (v4).
- k = 5 (≈ 47 billion folded positions) now projects to ~35 GB of anonymous
  peak (6 bits/position, set by the DTC phase; `dtc[]` and both value tables
  live in file mappings) and a 59 GB table — i.e. k = 5 fits a 64 GB machine
  with room to spare. A k = 6 solve (~1.24 T positions) projects to ~0.93 TB
  anonymous peak (middle phases ~0.78 TB, pass 1 ~0.62 TB) — within reach of
  a 1 TB machine, with runtime (weeks single-threaded, days parallel) as the
  real blocker. The uint8 DTC format caps at 254 plies; the DTC pass throws
  rather than alias into ∞, and a uint16 dtc region would be the (mechanical)
  escape hatch.
- All table consumers (`verify`/`probe`/`demo`/`show`) read through mapped
  files, so verifying a k = 5 result needs no more RAM than the verifier's
  working set.
- The solver is parallel as of July 2026: every pass (pass 1, up-pass,
  pass 2, DTC init + BFS) runs on a gang of threads — full scans claim
  aligned position blocks off an atomic cursor, propagation drains claim
  word-ranges of the frontier bitmap, and a `std::barrier` completion step
  is the generation end. All shared writes go through atomic CAS/bit-OR ops
  on the packed words; since every update is a monotone min/max or an
  idempotent dirty mark, races cannot change the fixpoint and the output
  stays byte-identical to the sequential solver (verified k = 0..4, with
  every op counter matching exactly). Speedup at k = 4: 9.6x on 12 threads
  (memory bandwidth caps scaling beyond the physical cores). k = 5 now
  projects to ~1 h.
