# Thud endgame tablebases

Retrograde-solved endgame tables for [Thud](https://en.wikipedia.org/wiki/Thud_(game)),
the asymmetric board game from Terry Pratchett's Discworld. The project solves
the **1 dwarf vs k trolls** family (k ≤ 6 computed) exactly: for every legal
position it stores the game-theoretic value and the distance to the first
capture under optimal play.

Written in C++23; the only dependency beyond the standard library is libzstd,
which backs the table format. The solver and the table-scanning commands
(`verify`, `deepest`) are multi-threaded (`THUD_THREADS` overrides; the solver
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

Class sizes are after D4 symmetry folding (~6.3× smaller than the raw index).
Memory is in binary units (1 GiB = 2³⁰ B), file sizes in decimal (1 GB = 10⁹ B):

| k | folded positions | solve time | peak RSS | on disk | unpacked | ratio |
|--:|-----------------:|-----------:|---------:|--------:|---------:|------:|
| 0 | 52 | — | — | 120 B | 92 B | 0.8x |
| 1 | 8,476 | 3 ms | 5 MiB | 286 B | 10.6 kB | 37x |
| 2 | 686,556 | 40 ms | 6 MiB | 11.4 kB | 858 kB | 75x |
| 3 | 36,845,172 | 2.1 s | 27 MiB | 221 kB | 46.1 MB | 208x |
| 4 | 1,473,806,880 | 1.9 min | 0.91 GiB | 9.70 MB | 1.84 GB | 190x |
| 5 | 46,867,058,784 | 15.0 min | 27.7 GiB | 353 MB | 58.6 GB | 166x |
| 6 | 1,234,165,881,312 | **8 h 35 min** | 739 GiB | **11.45 GB** | 1.54 TB | 135x |

*Unpacked* is what the same data costs without the format's two tricks — a
2-bit value per position plus a `uint8` DTC — so it is the baseline the ratio
is against, not a file: nothing writes it, at any point. The ratio peaks around
k = 3 and eases to 135x at k = 6 as the stored DTC exceptions grow; the k = 6
table fits in RAM on the 31.3 GiB desktop. Only k = 0 shrinks the wrong way,
its 72-byte header outweighing a 52-position table.

The solve times are the 128-thread server's for k ≥ 5 and the 12-core desktop's
below that; peak RSS depends only on the class, so it is whichever run measured
it last. **k = 5 solves on the desktop**: 27.7 GiB of a 31.3 GiB machine, in
1 h 33 min against the server's 15. Only k = 6 needs the big machine. Peak RSS
is all anonymous — no output file is mapped — so the ceiling is exactly the
working set, 5 bits per position (see *The working set*).

At k = 6, pass 2 accounts for 6 h 44 min of the 8 h 35 min and stays
compute-bound: its operation count grew 25x from k = 5 against 26.3x more
positions. The whole DTC pass costs 13 min 40 s (12 min 22 s init, 1 min 14 s
propagation, and **4.7 s to sort 554 million exception records**); writing the
11.45 GB table — which means compressing 309 GB of values at level 19 — takes
14 min 10 s, and reading the k = 5 values back costs 2 min 10 s.

Peak RSS sits in the **DTC pass**, at 738.9 GiB against pass 2's 729.9; the
difference is essentially the 4.13 GiB of exception records plus per-thread
buffers. The profile above pass 1 is flat, and the bits-per-position model
called all four phases before the run measured them, none off by more than
0.1 GiB (see *The working set*).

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

- **Depth keeps growing, but slowly.** Max DTC by class: 1, 1, 3, 21, 37, 61
  for k = 0..6 — increments of +18, +16, +24 over the last three classes.

- **k = 5's deepest wins are mostly a commute.** All 43 positions at DTC 37
  are troll to move, and the dwarf stands on just three squares between them —
  h15, g15, e14, all in the top point of the octagon. The trolls split into
  two groups: three already forming the cage (e11, g12, h13, h14, f11 …) and
  two stragglers far away on the mid-line (m8/n9/l7 on one side, a8/b9/c8 on
  the other). So the dwarf is caught from the first move and most of the 37
  plies are the two distant trolls walking across the board to make the
  capture legal — the same motif as k = 4's DTC-21 win, where a nine-step
  staircase did the same job, rather than a longer chase.

  ```
  ./Thud_Endgames show <dir> t Dg15 Tj14 Tg12 Te11 Ta8 Tm8
  ```

- **The hardest win in the family** is a single k = 6 position at DTC 61 —
  one folded slot out of 1.23 trillion. Troll to move, and the trolls need
  61 plies to land the capture against best defence:

  ```
  ./Thud_Endgames show <dir> t De13 Ti13 Td10 Tf10 Tc7 Tk7 Th4
  ```

  `deepest` finds it in 2 seconds, off the stored DTC records alone.

  The line is the k = 4 caging motif run **twice**, with an escape in between.
  For 31 plies the dwarf shuttles a three-square cycle in the top left
  (f14→f15→e14→…) while the troll from k7 marches to g12 — and it marches in a
  strict three-move cycle, diagonal back then up then up, netting *one
  diagonal square per three moves*, in lockstep with the dwarf's three-square
  shuttle. Ply 31 (i13–h13) closes the cage, and the dwarf immediately runs:
  `f15 → a10`, five squares diagonally to the far side of the board. Then the
  whole construction is rebuilt around a10, the dwarf shuttling a10↔b11↔b10
  while the troll from h4 marches g4→…→c8 in the same rhythm, until c8–c10
  captures at b11 on ply 61.

  Of the six trolls, **two never move at all** (f10, c7), two move exactly
  once (d10–e11, i13–h13), and two do all the marching. So six trolls do not
  build a better cage than four; they are needed because the dwarf can make
  them build it twice, and the spare material is what covers the second
  corner's escape lines so there is no third flight. That reads the depth
  growth back as structure rather than scale: k = 4 is one staircase, k = 5 is
  one cage plus a commute, k = 6 is two staircases and the flight between them.

- **The hunt gets steadily more decisive.** The share of positions where the
  dwarf is caught under best play climbs 21% → 24.6% → 28.0% over k = 4, 5, 6,
  the perpetual-draw share shrinks 71% → 65.2% → 60.0%, and conversion via a
  hurl creeps up 8% → 10.2% → 12.0%. Even with six trolls a majority of
  placements are still drawn, and captures remain overwhelmingly immediate:
  99.89% of the 493 billion decided k = 6 positions have DTC = 1.

Values fall exactly into the four codes the theorem allows; at k = 6 (M = −23)
the histogram reads `−24: 345,218,517,161 | −23: 740,997,186,183 | −20:
64,309,614,202 | −19: 83,640,563,766`. In every class the DTC histogram thins
roughly geometrically with a strong odd-depth skew — forcing the *defender*
into zugzwang is the rare step — and stays thin to the very bottom: at k = 6,
DTC 59 holds 53 positions, DTC 60 holds 7, and a single position sits at
DTC 61, the one listed above.

## Building

```
cmake -DCMAKE_BUILD_TYPE=Release -B build
cmake --build build -j
```

Requires a C++23 compiler (developed with GCC) and libzstd with its headers
(`libzstd-dev` on Debian/Ubuntu), which backs the table format. All commands
below refer to the resulting `build/Thud_Endgames` binary.

## Usage

```
Thud_Endgames test
Thud_Endgames solve  <max_k> <dir>
Thud_Endgames verify <dir> <k> [samples]
Thud_Endgames probe  <dir> <max_k>
Thud_Endgames deepest <dir> <k> [show_max]
Thud_Endgames demo   <dir> <max_k>
Thud_Endgames show   <dir> <side> <piece...>
```

- **`test`** (default) — self-checks: perft, index round-trips, un-move
  soundness/completeness, fast-path vs spec-generator equivalence, then
  solver anchoring: the k=1 closed form over all positions, the k=1
  full-vs-folded index comparison, and the **full-sweep verify trio**
  (Bellman + DTC recurrence + behavioural playout) at k ≤ 2. It also solves
  k = 0..2 to disk and checks the written files against the in-RAM solve.
  `THUD_FULL=1` adds a full-index k=2 solve and fold cross-check.
- **`solve <max_k> <dir>`** — solves k = 0..max_k in order (each table feeds
  the next) and writes `<dir>/thud_1vK_<k>.ctb` straight out of the finished
  solve. `THUD_REUSE=1` adopts a class that is already on disk rather than
  re-solving it; it is off by default so a plain `solve` always regenerates.
- **`verify <dir> <k> [samples]`** — independent verification of a solved
  table; `samples = 0` sweeps every position, default is 5,000,000 random
  ones. Exit code 0/1. A full sweep checkpoints itself and resumes where it
  left off; `THUD_MATERIALIZE=1` decompresses both value regions into RAM
  first, which is what makes a large full sweep practical. See *Verification*
  below.
- **`probe <dir> <max_k>`** — histograms, the forced-but-not-immediate
  captures, and the deepest position of class max_k. Single-threaded, and it
  unranks every caught troll-to-move position, so it is for the small classes
  only; past k = 4 use `verify` for the histograms and `deepest` for the
  hardest wins.
- **`deepest <dir> <k> [show_max]`** — the max-DTC positions of class k: how
  many there are, and each one's board plus a ready-to-paste `show` command.
  It reads the stored DTC ≥ 2 records and decompresses nothing at all, which
  is the whole table's worth of information about deep positions in a few MB:
  k = 4 answers in under a millisecond at 8.8 MiB resident. `show_max`
  (default 64) caps how many are printed, which matters at k ≤ 2 where the
  deepest DTC is 1 and shared by thousands.
- **`demo <dir> <max_k>`** — picks a DTC-3 position and prints the optimal line.
- **`show <dir> <side> <piece...>`** — prints the optimal line from a concrete
  position. Side is `d`/`t` (side to move); pieces are `D`/`T` plus a
  coordinate, e.g. `show tb t Dh15 Tf12 Tf11 Ta10 Tm10`. Coordinates are
  files `a`–`o` and rows `1`–`15`; the Thudstone sits on h8.

Environment variables:

| variable | effect |
|---|---|
| `THUD_TIMING=1` | per-phase timing, op counters, and RSS/peak-RSS for the solver |
| `THUD_THREADS=n` | thread count for the solver's gang and for `verify` and `deepest` (default: hardware concurrency) |
| `THUD_FULL=1` | enables the slow parts of `test` |
| `THUD_CACHE_BLOCKS=n` | decompressed blocks cached per thread per table (default 64, 64 KiB each) |
| `THUD_MATERIALIZE=1` | `verify` decompresses both value regions into RAM up front instead of probing blocks — 2 bits per position of each class (0.37 GiB at k = 4, 10.9 at k = 5, 287 at k = 6) |
| `THUD_VERIFY_CKPT=path` | where a full-sweep `verify` keeps its checkpoint (default `<dir>/verify_k<k>.ckpt`) |
| `THUD_REUSE=1` | `solve` adopts classes already on disk instead of re-solving them |

## Source layout

| file | contents |
|---|---|
| `board.h/.cpp` | the octagonal board as a 225-byte array (`Void`/`Empty`/`Dwarf`/`Troll`/`Stone`), compile-time empty-board template, coordinate helpers, ASCII rendering |
| `moves.h/.cpp` | the **spec** move generator (`generate_moves`), quiet un-move generator (`generate_unmoves`), and validated 1-dwarf fast paths used by the solver (`troll_can_capture_1d`, `quiet_moves_1d`, `quiet_unmoves_1d`); perft |
| `index.h/.cpp` | compile-time geometry and binomial tables; `EndgameIndex` — plain combinatorial rank/unrank of (dwarf square, troll set, side to move), no symmetry |
| `sym_index.h/.cpp` | `SymIndex` — the D4-folded index the solver runs on (~6.3× smaller), including `rank_all` for twin slots and `sym_transform` |
| `solver.h` | `solve_endgame_retro` — the graph-free retrograde solver described below — plus its packed-storage primitives (`Pack2`, `Bit1`, `ValueView`) |
| `ctable.h/.cpp` | the table format: block-compressed values, derived DTC with a stored exception list, and `write_ctable`, which the solver hands its finished arrays to |
| `tablebase.h/.cpp` | `TableMap`, the read-only mapping every consumer probes a table through, and the `Tablebase` probe API for arbitrary boards |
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
4. **DTC pass** — a second retrograde over value-preserving edges only, which
   under generation order is an exact **BFS layering**: a node settles in the
   generation matching its DTC. Converters (who minimize) settle the first
   time any successor settles; defenders (who maximize) settle one layer after
   the last of theirs, which is why settlements publish into a "broadcast"
   bitmap only at generation end — a defender that saw a same-generation
   settle would land one layer short. The deferral is free: the settles of a
   generation are exactly the records each thread appended during it, so each
   thread publishes its own slice at the boundary. The init sweep re-derives
   each converter's best immediate capture on demand, since by now `val` is
   ambiguous (pass 2 spread −4k to capture-less nodes, the up-pass may have
   raised a node above its capture); DTC-1 nodes are globally minimal and are
   published as final without ever entering a frontier. Every slot settles
   once and is never read back, which is why there need be no `dtc[]` at all:
   each settle appends a record to its thread's buffer, and those records are
   the pass's whole output (see *Writing it straight from the solve*).

Two mechanisms make this fast and correct:

- **Dirty-bit rescans**: in every pass the side whose bound moves *toward* the
  incoming event needs no bookkeeping at all (an O(1) min-/max-rule update in
  place), while the opposing side — which may only move once its *entire*
  support has moved — is marked dirty in the next frontier and re-derives its
  state from ground truth when drained. No per-node counters exist anywhere,
  so a redundant mark is a no-op. Two things keep the rescan volume in check:
  marks are filtered through a 2-bit published-value shadow per changing side
  (`lastv`, `lastv_up`), so a node is dirtied only when the changing child
  actually sat on its min/max; and the frontier bitmap dedups marks within a
  generation, while the propagation wave moves outward in layers, so a node's
  supporters overwhelmingly change in the same one. At k = 4, pass 2's 9.6 G
  mark events collapse into 613 M rescans — one per touched node plus ~zero
  repeats.
- **The twin-slot rule**: `SymIndex` deliberately does not dedup the residual
  axis reflection, so a class whose dwarf sits on a mirror axis occupies *two*
  slot codes. Every retro event must be delivered to **every** slot of the
  predecessor's class (`rank_all`), never just the canonical one —
  under-delivery starves a twin and wedges the fixpoint (a bug class the
  k=3 cross-check caught); over-delivery is self-healing.

Storage is sized by the four-value theorem: the working value array and the
published-value shadows all hold 2-bit codes, and the stored value region uses
that same packed layout, so the writer compresses the working array where it
lies and the next class reads its predecessor back into exactly that layout.
Propagation runs on a pair of frontier bitmaps swept in alternating generations
rather than an explicit worklist — the passes are monotone fixpoints, so
processing order cannot change the result — which caps the scratch at a fixed
2 bits per position and is faster besides, since index-ordered sweeps are
kinder to the cache than LIFO popping. No byte-wide scratch remains anywhere.

The design is what it is because the obvious alternative does not fit: an
explicit successor graph with value iteration (which anchored the k ≤ 3 tables
byte-exact before being retired) would have needed ~150 GiB at k = 4, against
this solver's 0.91.

### The working set

Every array is sized in bits per position of the full class; at k = 6 one bit
is 143.7 GiB. Only `val` and the two frontiers live for the whole solve:

| array | bits/pos | live during |
|---|--:|---|
| `val` | 2 | everything |
| `cur`, `nxt` frontiers | 1 + 1 | up-pass through the DTC pass |
| `lastv_up` / `lastv` shadow | 1 | up-pass / pass 2 — never both |
| `bcast` | 1 | DTC pass |

So pass 1 runs at 2 bits and every pass after it at 5, plus the previous
class's values (10.9 GiB at k = 6, held throughout — pass 1 and the DTC init
both probe it) and the DTC records.

Two of those scopes are narrower than they look, and both were widened for no
reason until measurement said otherwise. Pass 1 queues nothing — every pass
finds its own seeds by scanning `val` — so the frontiers are allocated after
it and released after the DTC pass, the last thing that propagates. They are
2 bits per position, 287 GiB at k = 6, and `Bit1` first-touches every page at
construction (deliberately, to stripe them across the NUMA nodes), so held
early they are not merely reserved but resident. Releasing them at the end
also means the record sort claims its merge buffers, and the writer its block
buffers, against `val` alone.

Measured at every k. The k = 6 column stood as a projection from this model
until a re-solve went and measured it — the model's only out-of-sample test at
scale, and the reason to read the bits/pos column as a description rather than
a summary:

| phase | bits/pos | k = 4 | k = 5 | k = 6 projected | k = 6 measured |
|---|--:|--:|--:|--:|--:|
| pass 1 | 2 | 400 MiB | 11.3 GiB | ~299 GiB | **298.9 GiB** |
| up-pass | 5 | 927 MiB | **27.7 GiB** | ~730 GiB | **729.8 GiB** |
| pass 2 | 5 | 927 MiB | 27.1 GiB | ~730 GiB | **729.9 GiB** |
| DTC | 5 + records | 927 MiB | 27.6 GiB | ~739 GiB | **738.9 GiB** |

Four phases, four projections, none off by more than 0.1 GiB.

The profile is flat above pass 1, and measurably so at both scales: the three
propagation phases land within 0.6 GiB of each other at k = 5, where it is the
**up-pass** that peaks, and within 9.0 GiB at k = 6, where the DTC pass does by
roughly the width of its 4.13 GiB of exception records. Which of the three
leads is close to arbitrary — they hold the same five bits, differing only in
the records and in how much of the frontiers each has faulted in.

Everything on the hot path works on piece lists (dwarf square + sorted troll
squares) rather than boards: ranking, unranking (binary search over a binomial
column), move/un-move enumeration, and adjacency tests are a handful of
coordinate compares. Geometry and binomial tables are `constexpr`, so the
accessors compile to inline array loads.

## The table format

A finished class is a block-compressed value region plus a list of DTC
exceptions — k = 4 is **9.70 MB** where the same data unpacked is 1.84 GB
(190x), k = 6 **11.45 GB** against 1.54 TB (135x), where handing the unpacked
form to the filesystem's own compression manages ~10x. The two regions want
opposite treatment, and both choices were measured rather than assumed:

- **Values are block-compressed.** Runs average only 9.6 positions at k = 4, so
  run-length coding wins a mere 2.2x; the redundancy is long-range repetition —
  whole troll-rank stretches recur across dwarf slots — which zstd over
  independent 64 KiB blocks (2¹⁸ positions) turns into 39x. The block holding
  position *i* is `i >> 18`, so there is no search and no cross-block state.
  Block size is the largest whose ratio reproduces across classes (k = 3 42.0x,
  k = 4 38.9x); bigger blocks measured better but not consistently, and cost
  proportionally more per cold probe.
- **DTC is not stored at all.** `DTC = ∞` is exactly the `value == M` case the
  value region already records, and of the remainder 99.9% are DTC 1. Only
  DTC ≥ 2 is written out, as fixed-width per-block records that can be binary
  searched in place — 43,277 of them standing in for k = 4's 1.47 billion dtc
  bytes, a 14,000x reduction on that region. The count equals the solver's
  `settles` counter, so it is also a cross-check.

The cost is that zstd has no partial decode: one cold probe costs a whole
block. A per-thread LRU set of decompressed blocks absorbs that
(`THUD_CACHE_BLOCKS`, default 64) as long as the working set fits — enough for
a k = 3 full verify sweep in 22.2 s, but not for scattered probing of a large
class, which is what `THUD_MATERIALIZE` is for (see *Materializing the
values*). Index-ordered access is the case the format is built for: each block
is decompressed once instead of once per probe, so a sequential sweep of all
1.47 billion k = 4 positions costs 1.8 s.

The solver is the other case that would probe badly, and it sidesteps the
question entirely. Its probes rank a k−1 position with the dwarf moved onto the
captured troll's square, and the dwarf is the slowest-varying index coordinate,
so consecutive sweep positions land in unrelated blocks — probing block by
block costs 6x in pass 1 and 20x in DTC init once the cache no longer covers
it. So the previous class is **decompressed once, up front**, into a flat
packed region, and the solve proceeds at full speed. Only the value region is
materialized, since the solver never reads a previous class's DTCs: 10.9 GiB in
RAM at k = 5, at ~1.4 GB/s.

### Writing it straight from the solve

The solver emits the format directly, and no dtc region exists at any point.
Both halves of a table come out of the solve as they already are — the writer
compresses the working 2-bit value array where it lies, and the DTC pass hands
over its **exception records** rather than an array, since it settles each
position exactly once and never reads one back. At k = 6 that is 309 GB of
value copy and 1.23 TB of dtc writing (99.89% of it the constant 1) that simply
do not happen, worth three hours of the run and 134 GiB off its peak RSS.

The one thing standing between the two is ordering: the DTC pass settles in
BFS order and the format wants index order. Records are packed one to a
`uint64` — position in the high bits, dtc in the low 8 — so putting them in
index order is a plain sort of those words, parallel over the gang. Positions
are unique, so the order is total: **re-solving a class writes a byte-identical
file** regardless of how the threads interleaved. The test suite checks that at
k = 1, and k = 5 has been solved on both machines — 12 threads and 128 — for
the same SHA-256 over 352,644,881 bytes and 5,974,851 records. Thread count is
not a variable in the output. The sort is also not the bottleneck anyone
expects it to be: 554 million records at k = 6 order in **4.8 seconds** on 128
threads, against 16 minutes for the DTC pass that generated them.

Because there is no dtc region to read back, the derived-DTC contract is proved
by **counting** rather than position by position: seeds plus settles plus
M-positions must account for every position, and the three sets provably cannot
overlap. A mismatch throws rather than writing a table whose DTC cannot be
reconstructed.

## Verification

The live correctness anchor is the verify trio: **Bellman consistency alone
cannot certify a table** (draw cycles admit consistent phantom fixpoints), but
combined with the DTC recurrence and the behavioural playout it is grounded in
real captures. The test suite runs the trio full-sweep at k ≤ 2 on every `test`
invocation; `verify` runs it at any k. It deliberately uses only the spec paths
(`generate_moves`, board-based canonical ranking) — none of the solver's fast
paths can validate themselves — and checks:

- full-scan invariants: value range, "below M is exactly −4k", DTC finite ⟺
  value ≠ M — fused with both histograms into a single parallel sweep, since
  as three single-threaded loops they cost 17.0 s at k = 4 and k = 6 has 837x
  the positions (0.75 s on 12 threads after fusing, a 22.6x cut off a pass
  that would otherwise have spent ~4 hours ahead of the k = 6 sweep with every
  other thread idle);
- per position (sampled or full sweep, multi-threaded): a one-ply **Bellman
  recomputation** of the value, the **DTC recurrence**, a **behavioural
  playout** (walk an optimal line and confirm the capture lands at exactly DTC
  plies), and **twin consistency** (all 8 symmetry transforms rank to slots
  with identical data);
- the eight **corner-enclosure witnesses** at k = 4 (must be valued above M).

A deliberately corrupted table (one value flipped) fails four independent
checks. **Every class in the family has passed a full sweep**, k = 6 included:
all 1,234,165,881,312 folded positions through the trio and the symmetry check,
in a little over a day on 128 threads. The k = 4 sweep passes in 19.6 minutes
on 12 desktop threads with values materialized (1.27 M positions/s, 381 MB
resident); k = 5 passed on the 128-thread server.

The k = 6 sweep held **~15 M positions/s through the first half and ~11–12 M
through the second**, finishing at 25–26 hours. That shape is the index, not
fatigue: `SymIndex` lays the dwarf-to-move half below the troll-to-move half,
and a troll-to-move position generates far more moves — six trolls with shoves
against one dwarf — so an index-ordered sweep gets steadily more expensive as
it crosses the boundary.

Two solver counters double as **independent predictions about the finished
table**, since they come from the propagation's own bookkeeping while the
histograms come from the verifier's spec-path rescan:

- the up-pass `pops` count equals the number of positions valued above M;
- the DTC `settles` count equals the number of positions with DTC ≥ 2.

Both held exactly at k = 4 and k = 5. They were then used as genuine
*predictions* for k = 6, stated from the solve log before the table was read
back — 147,950,177,968 positions above M = −23, exactly 554,577,112 with
DTC ≥ 2, and a maximum DTC of 61 — and the verifier's rescan reproduced all
three. Agreement is strong evidence that every value landed in the slot it
belonged in, since it would break under any ranking, packing, or 64-bit-index
defect. It says nothing about the game logic, which a propagation flaw would
corrupt in counter and table alike; that part rests on the per-position trio,
k-generic code, now swept in full at every k. A re-solve of k = 6 on different
hardware reproduced both counters exactly and wrote a table of identical size
and record count, so the agreement is not an artifact of one run.

`verify` (like `probe`, `demo`, and `show`) reads tables through a read-only
mapping (`TableMap`) without loading them into RAM: values come from a
per-thread cache of decompressed blocks and DTCs are derived.

### Materializing the values

The per-position trio is the one workload that mapping is worst at. Sweeping
positions in index order is perfectly sequential, but a Bellman recomputation
probes *successors*, and those scatter across the whole index by construction —
the dwarf square is the slowest-varying index coordinate, so a position's
children live nowhere near it. Under block probing each cold successor costs a
whole 64 KiB decompression (10.5 µs measured). **That access pattern, not
compute, held the k = 6 sweep to 22,292 positions/s across 128 threads — about
three busy cores' worth**, which put a full sweep near 640 days and was for a
long time the reason k = 6 had no full verification.

`THUD_MATERIALIZE=1` removes it. Both value regions are decompressed once into
anonymous RAM up front, after which `value[i]` is a single array read and no
block is ever decompressed again. The DTC side needs nothing: it derives
`DTC_INF` from the value and binary-searches the block's exception records,
which are stored uncompressed and read straight out of the mapping — 118
records per block on average at k = 6, so about 470 bytes to search. It was
never the compressed part.

The cost is 2 bits per position of *both* classes, and the region is backed by
`MADV_HUGEPAGE` because at k = 6 it spans 75 million 4 KiB pages and random
probing into that many is a TLB problem before it is a bandwidth one:

| k | values, k−1 + k | measured effect |
|---|---|---|
| 4 | 0.38 GiB | 5 M samples on 12 threads: **167.3 s → 24.6 s (6.8x)**, 112 → 381 MB resident |
| 5 | 11.3 GiB | fits the 31.3 GiB desktop |
| 6 | 298.3 GiB | the full sweep, on a 756 GiB server — 15 M positions/s |

The k = 6 result is the one that matters: **22,292 positions/s became ~15 M**,
a ~670x change from a table that decodes identically either way. The
extrapolation from k = 4 was pessimistic, and instructively so — the guess was
3–6 days on the theory that k = 4's 0.38 GiB value array fits a big server's L3
while k = 6's 287 GiB cannot, so probe latency would dominate. It did not
happen. The trio is dominated by move generation and ranking, not by probe
latency, once `MADV_HUGEPAGE` absorbs the TLB pressure — which is also why
adding SMT threads does not help it, and why sorting the probes into batches
would be fighting for a small factor at the cost of exactly the independence
from the solver's fast paths that makes `verify` worth trusting.

Threads are worth measuring rather than assuming: on the desktop's 12 physical
cores, 20 M scattered samples ran **15% faster on 12 threads than on 24**
(613 k vs 532 k positions/s) — the same conclusion from the other direction,
since a workload already saturating its execution units gains nothing from a
second thread per core and pays for it in cache pressure. On the server, where
128 threads *are* 128 physical cores, per-core throughput matched the desktop's
almost exactly (117 k vs 106 k positions/s).

### Checkpointing

A full sweep of a large class is a multi-day run, so `verify` writes its
progress out every minute and resumes from it on the next start. Progress is a
**watermark** over 2¹⁸-position chunks rather than the hand-out cursor: chunks
are taken from an atomic and retire out of order, so the only thing safe to
skip is the longest completed prefix. The full-scan invariant pass is banked
too — at k = 6 it is a 1.43 h streaming read on its own, and a resumed run
inherits its verdict rather than repeating it.

A checkpoint is adopted only if its stamp matches: the table file's size and
mtime, **and the verifier binary's**. The binary is in there deliberately — the
verifier is the artifact being trusted, so a rebuilt one has to re-earn its
result rather than inherit a prefix some earlier code signed off on. A
completed sweep deletes its checkpoint, so a finished prefix cannot be
inherited either.

## Status

**k = 0..6 are solved and every one of them is verified by full sweep** — the
last of them, k = 6's 1.234 trillion positions, in a little over a day. There
is no sampled result left anywhere in the family. Every solver phase runs on a
thread gang; because all shared writes are monotone min/max updates or
idempotent dirty marks, races cannot change the fixpoint, and the output is
byte-identical whatever the thread count. k = 4 solves 9.6x faster on 12
threads and 51x faster on 128.

**k = 7 is not a matter of patience.** At roughly 2.9 × 10¹³ folded positions —
23x k = 6 — it would need a **~17 TiB anonymous working set**. Storage is not
what stops it (a few hundred GB, and no dtc region to write); the memory is the
wall, and the compute (~25x an 8 h 35 min run) is a month.

**So the project is finished.** The family is computed as far as it is going to
be, every class is verified in full, both deepest-position questions have been
played out (k = 6's DTC-61 line with its full playout in `deepest_6.txt`), and
the working-set model has been checked against the largest run it will ever
have to describe.

One open *question* remains, and it is cheap rather than large: the conjecture
that **7 trolls may be the critical number that covers the whole board**,
making the class near-constant-value with DTC carrying all the information.
Settling it does not need the class solved — fix seven troll squares, search
only the reachable subgraph, and the answer falls out. The evidence so far
points the other way: the drawn share falls only ~5 points per class
(71% → 65.2% → 60.0%, so ~55% at k = 7), and in k = 6's deepest line two of the
six trolls never move at all while two more move once, which suggests marginal
trolls buy coverage rather than a qualitatively better cage. A specific
configuration could still behave differently, which is the reason to check one.

One efficiency idea is recorded here so the analysis does not have to be redone,
though nothing is waiting on it: the **swept frontier** of each propagation
phase could be held compressed (the other frontier receives scattered mark bits
and cannot), which would take the working set from 5 bits per position to 4 —
roughly 144 GiB off the k = 6 peak — for about a minute of zstd-1. It would
have to be done in all three propagation phases, since they sit within 9 GiB of
each other and compressing one just makes the next the peak; the payoff is set
by the densest generation rather than the average, so measure per-generation
mark density first, at k = 5 rather than k = 6. `val` and its shadow are three
of the five bits and are scattered-access, so that 20% is the ceiling.
