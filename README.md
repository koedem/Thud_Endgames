# Thud endgame tablebases

Retrograde-solved endgame tables for [Thud](https://en.wikipedia.org/wiki/Thud_(game)),
the asymmetric board game from Terry Pratchett's Discworld. The project currently
solves the **1 dwarf vs k trolls** family (k ≤ 6 computed) exactly: for every
legal position it stores the game-theoretic value and the distance to the first
capture under optimal play.

Written in C++23; the only dependency beyond the standard library is libzstd,
which backs the compressed table format. The solver and the table-scanning
commands (`verify`, `deepest`, `compress`, `compare`) are all multi-threaded
(`THUD_THREADS` overrides; the solver defaults to the physical core count).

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

| k | folded positions | solve time | peak RSS | v4 on disk | compressed | ratio |
|--:|-----------------:|-----------:|---------:|-----------:|-----------:|------:|
| 0 | 52 | — | — | 92 B | 120 B | 0.8x |
| 1 | 8,476 | 3 ms | 5 MiB | 10.6 kB | 286 B | 37x |
| 2 | 686,556 | 40 ms | 6 MiB | 858 kB | 11.4 kB | 75x |
| 3 | 36,845,172 | 2.1 s | 27 MiB | 46.1 MB | 221 kB | 208x |
| 4 | 1,473,806,880 | 1.9 min | 0.91 GiB | 1.84 GB | 9.70 MB | 190x |
| 5 | 46,867,058,784 | 15.0 min | 27.7 GiB | 58.6 GB | 353 MB | 166x |
| 6 | 1,234,165,881,312 | **8 h 35 min** | 739 GiB | 1.54 TB | **11.45 GB** | 135x |

The compressed column is the v5 format described under *Compression*, each
one checked position-by-position against its v4 file (`compare`). The ratio
peaks around k = 3 and eases to 135x at k = 6 as the stored DTC exceptions
grow; the k = 6 table fits in RAM on the 31.3 GiB desktop, which would need
46 times its memory to hold the v4 file. Only k = 0 shrinks the wrong way, its
72-byte header outweighing a 52-position table.

The solve times are the 128-thread server's for k ≥ 5 and the 12-core desktop's
below that; peak RSS depends only on the class, so it is whichever run measured
it last. Every row is now post-shrink, k = 6 included.

**k = 5 now solves on the desktop**: 27.7 GiB of a 31.3 GiB machine, in
1 h 33 min against the server's 15. Only k = 6 still needs the big machine.
Peak RSS is all anonymous now — no output file is mapped, so the ceiling is
exactly the working set, 5 bits per position (see *The working set*). It used
to include the mapped file's resident pages, which is much of why every figure
above fell: k = 6 from 1,016 GiB, k = 5 from 33.3, k = 4 from 2.4.

At k = 6, pass 2 accounts for 6 h 44 min of the 8 h 35 min and stays
compute-bound — its operation count grew 25x from k = 5 against 26.3x more
positions. What used to be the rest of the story is simply gone: the first
k = 6 run spent ~2 h 55 min writing the 1.23 TB dtc region and the 309 GB
value region at ~200 MB/s, and neither is built at all now. The whole DTC pass
costs 13 min 40 s (12 min 22 s init, 1 min 14 s propagation, and **4.7 s to
sort 554 million exception records**), writing the 11.45 GB `.ctb` — which
means compressing 309 GB of values at level 19 — takes 14 min 10 s, and reading
the k = 5 values back costs 2 min 10 s. Against the original 11 h 41 min that
is **over 3 hours saved**, on output 135x smaller.

Peak RSS moved with it, to the **DTC pass** — 739 GiB against pass 2's 730.
It got there in two steps of quite different kinds. The first, 1,016 GiB to
882, was page cache rather than working set: both runs held the same 6 bits per
position, and the newer one simply stopped mapping an output file whose
resident pages had been counted. The second, 882 GiB to 739, is a real
reduction — deleting the DTC pass's second bitmap (see *The working set*) —
and it is worth stating what was predicted before it was measured: **exactly
one bit per position, 143.68 GiB. The measured saving was 143.6 GiB**, and the
new peak of 738.9 GiB against a projection of ~739 lands inside a tenth of a
GiB. The bits-per-position model is not an approximation of this program's
memory use; it is a description of it.

The same change took DTC propagation from 3 min 34 s to 1 min 14 s (2.86x,
against 6.8x measured at k = 4), and the profile above pass 1 is now flat: the
DTC pass leads pass 2 by 9.0 GiB, which is essentially the 4.13 GiB of
exception records plus per-thread buffers. There is no longer a phase worth
singling out as the peak.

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

  Finding it used to mean streaming the whole 1.23 TB dtc region; on the
  compressed table `deepest` reads the stored DTC ≥ 2 records instead and
  answers in 2 seconds.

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
DTC 61 — the position listed above, now that `deepest` answers off a
compressed table in seconds.

## Building

```
cmake -DCMAKE_BUILD_TYPE=Release -B build
cmake --build build -j
```

Requires a C++23 compiler (developed with GCC) and libzstd with its headers
(`libzstd-dev` on Debian/Ubuntu), which backs the compressed table format.
All commands below refer to the resulting `build/Thud_Endgames` binary.

## Usage

```
Thud_Endgames test
Thud_Endgames solve  <max_k> <dir>
Thud_Endgames verify <dir> <k> [samples]
Thud_Endgames compress <dir> <k> [level]
Thud_Endgames compare  <dir> <k> [samples]
Thud_Endgames probe  <dir> <max_k>
Thud_Endgames deepest <dir> <k> [show_max]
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
  the next) and writes `<dir>/thud_1vK_<k>.ctb` in the compressed format
  directly, straight out of the finished solve. `THUD_REUSE=1` adopts a class
  that is already on disk rather than re-solving it, in either format; it is
  off by default so a plain `solve` always regenerates. When both formats are
  present it takes the uncompressed one — see *Compression* for why the solver
  is the one consumer that prefers it.
- **`verify <dir> <k> [samples]`** — independent verification of a solved
  table; `samples = 0` sweeps every position, default is 5,000,000 random
  ones. Exit code 0/1. A full sweep checkpoints itself and resumes where it
  left off; `THUD_MATERIALIZE=1` decompresses both value regions into RAM
  first, which is what makes a large full sweep practical. See *Verification*
  below.
- **`compress <dir> <k> [level]`** — converts an uncompressed `.tb` to `.ctb`.
  One streaming pass on a thread gang; the `.tb` is left alone. Nothing
  produces `.tb` any more, so this is for the tables solved before the
  compressed format existed.
- **`compare <dir> <k> [samples]`** — the content-identity gate: every position
  of `.ctb` must decode to exactly what `.tb` holds. `samples = 0` (the
  default) sweeps everything; a sample strides rather than randomizes so the
  scan stays sequential. A full sweep also checks the stored record count
  against the DTC ≥ 2 positions it finds. Exit code 0/1. Needs both formats
  present, so it applies to the pre-compression tables that still have a
  `.tb` — which is exactly the corpus worth keeping one for.
- **`probe <dir> <max_k>`** — histograms, the forced-but-not-immediate
  captures, and the deepest position of class max_k. Single-threaded, and it
  unranks every caught troll-to-move position, so it is for the small classes
  only; past k = 4 use `verify` for the histograms and `deepest` for the
  hardest wins.
- **`deepest <dir> <k> [show_max]`** — the max-DTC positions of class k: how
  many there are, and each one's board plus a ready-to-paste `show` command.
  On a v4 table it streams the mapped dtc region, one sequential pass with
  nothing held resident. On a compressed one it reads the stored DTC ≥ 2
  records instead and decompresses nothing at all, which is the whole table's
  worth of information about deep positions in a few MB: k = 4 drops from
  192 ms and 1.44 GiB resident to under a millisecond and 8.8 MiB.
  `show_max` (default 64) caps how many are printed, which matters at
  k ≤ 2 where the deepest DTC is 1 and shared by thousands.
- **`demo <dir> <max_k>`** — picks a DTC-3 position and prints the optimal line.
- **`show <dir> <side> <piece...>`** — prints the optimal line from a concrete
  position. Side is `d`/`t` (side to move); pieces are `D`/`T` plus a
  coordinate, e.g. `show tb t Dh15 Tf12 Tf11 Ta10 Tm10`. Coordinates are
  files `a`–`o` and rows `1`–`15`; the Thudstone sits on h8.

Environment variables:

| variable | effect |
|---|---|
| `THUD_TIMING=1` | per-phase timing, op counters, and RSS/peak-RSS for the solver |
| `THUD_THREADS=n` | thread count for the solver's gang and for `verify`, `deepest`, `compress` and `compare` (default: hardware concurrency) |
| `THUD_FULL=1` | enables the slow parts of `test` |
| `THUD_CACHE_BLOCKS=n` | decompressed blocks cached per thread per compressed table (default 64, 64 KiB each) |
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
| `tablebase.h/.cpp` | the uncompressed v4 format (header, packed 2-bit value codes, `uint8 dtc[]`) — read-only now that solves write v5 — the `TableMap` mapping every consumer probes tables through, v4 or v5 chosen from the header, and the `Tablebase` probe API for arbitrary boards |
| `ctable.h/.cpp` | the v5 compressed format: block-compressed values, derived DTC with a stored exception list, `write_ctable` (straight from a solve) and `compress_table` (from a v4 file) |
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
   settle would land one layer short. The init sweep re-derives each
   converter's best immediate capture on demand, since by now `val` is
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
published-value shadows all hold 2-bit codes, and the v4 file format uses the
same packed layout, so "decoding the output" is a single sequential word copy
into the mapped file and the next class reads its predecessor table back
*packed* through a read-only mapping (`TableMap`). Propagation runs on a pair
of frontier bitmaps swept in alternating generations rather than an explicit
worklist — the passes are monotone fixpoints, so processing order cannot
change the result — which caps the scratch at a fixed 2 bits per position and
is faster besides, since index-ordered sweeps are kinder to the cache than
LIFO popping. No byte-wide scratch remains anywhere.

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
both probe it) and the DTC records. Summed against the k = 6 log this model
lands within 1% at every phase.

Two of those scopes are narrower than they look, and both were widened for no
reason until measurement said otherwise. Pass 1 queues nothing — every pass
finds its own seeds by scanning `val` — so the frontiers are allocated after
it and released after the DTC pass, the last thing that propagates. They are
2 bits per position, 287 GiB at k = 6, and `Bit1` first-touches every page at
construction (deliberately, to stripe them across the NUMA nodes), so held
early they are not merely reserved but resident. Releasing them at the end
also means the record sort claims its merge buffers, and the writer its block
buffers, against `val` alone.

There used to be a second DTC-pass bitmap, `newly_settled`, holding the layer
being settled until it was merged into `bcast` at the generation boundary —
settlements have to be deferred, or a defender settling in the same generation
as its last successor would be cut a layer short. It is gone: the settles of a
generation are exactly the records each thread appended during it, so each
thread publishes its own slice at the boundary and the deferral costs nothing.
That removed a full bit per position and, with it, 61 merge-and-clear sweeps
over two class-sized arrays per k = 6 solve, replaced by one atomic set per
settle. At k = 4 the DTC pass's peak fell by exactly one bit per position and
`dtc-prop` got 6.8x faster; at k = 6 the same change is worth 143.6 GiB —
against a predicted 143.68, one bit over 1.234 trillion positions — and 2.86x
on `dtc-prop`.

Measured at every k. The k = 6 column stood as a projection from this model
until a re-solve went and measured it, so both numbers are given — this is the
model's only out-of-sample test at scale, and it is the reason to trust the
bits/pos column as a description rather than a summary:

| phase | bits/pos | k = 4 | k = 5 | k = 6 projected | k = 6 measured |
|---|--:|--:|--:|--:|--:|
| pass 1 | 2 | 400 MiB | 11.3 GiB | ~299 GiB | **298.9 GiB** |
| up-pass | 5 | 927 MiB | **27.7 GiB** | ~730 GiB | **729.8 GiB** |
| pass 2 | 5 | 927 MiB | 27.1 GiB | ~730 GiB | **729.9 GiB** |
| DTC | 5 + records | 927 MiB | 27.6 GiB | ~739 GiB | **738.9 GiB** |
| *peak before* | *6* | *1,103 MiB* | *33.3 GiB* | — | *882.5 GiB* |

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

(Historical note: an independent reference solver — full CSR successor graph
plus value iteration — anchored the k ≤ 3 tables byte-exact and has since
been retired; its graph for k = 4 would have needed ~150 GiB, which is what
motivated the retrograde design at ~2.4 GiB peak. Its correctness role is now
carried by the full-sweep verify trio in the test suite and by `verify`.)

## Compression

`compress` converts a solved table to a v5 `.ctb`, which every consumer probes
through the same `TableMap`. k = 4 goes from **1.84 GB to 9.70 MB (190x)** and
k = 6 from **1.54 TB to 11.45 GB (135x)**, against the ~10x the filesystem
manages. The two regions want opposite
treatment, and both choices were measured rather than assumed:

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
(`THUD_CACHE_BLOCKS`, default 64), which is enough to bring the k = 3 full
verify sweep to 22.2 s against v4's 21.3 s — but only while the working set
fits. **Where the v4 file still fits in RAM, v4 stays faster**: sampled k = 4
verification is 93 s at 83 MiB resident against 17 s at 1.81 GiB. The trade only
turns over at k = 6, where v4's 1.23 TB dtc region cannot cache and every probe
falls back to a major fault.

Index-ordered access is the exception, and it is what the format is built for:
each block is decompressed once instead of once per probe, so `compare` sweeps
all 1.47 billion positions of k = 4 in 1.8 s.

The solver is the other case that would probe badly, and it sidesteps the
question entirely. Its probes rank a k−1 position with the dwarf moved onto the
captured troll's square, and the dwarf is the slowest-varying index coordinate,
so consecutive sweep positions land in unrelated blocks — probing a compressed
previous class block by block costs 6x in pass 1 and 20x in DTC init once the
cache no longer covers it. So a compressed previous class is **decompressed
once, up front**, into the same packed layout a v4 mapping would have handed
over, and the solve proceeds at full speed. Only the value region is
materialized, since the solver never reads a previous class's DTCs: 10.9 GiB
in RAM against the 58.6 GB v4 file it stands in for at k = 5, at ~1.4 GB/s.
A k = 4 solve off a compressed k = 3 matches the v4 timing to within noise and
is byte-identical. `THUD_REUSE=1` is what adopts an existing class rather than
re-solving it; the uncompressed file still wins when both are present, since it
needs no decompression pass and its pages are evictable page cache.

### Writing it straight from the solve

The solver emits this format directly: no `.tb` is written and no dtc region
exists at any point. Both halves of a table come out of the solve as they
already are — the writer compresses the working 2-bit value array where it
lies, and the DTC pass hands over its **exception records** rather than an
array, since it settles each position exactly once and never reads one back.
At k = 6 that is 309 GB of value copy and 1.23 TB of dtc writing (99.89% of it
the constant 1) that simply do not happen, along with the read of that region
back for conversion — three hours of the run, and 134 GiB off its peak RSS.

The one thing standing between the two is ordering: the DTC pass settles in
BFS order and the format wants index order. Records are packed one to a
`uint64` — position in the high bits, dtc in the low 8 — so putting them in
index order is a plain sort of those words, parallel over the gang. Positions
are unique, so the order is total: **re-solving a class writes a byte-identical
file** regardless of how the threads interleaved. The test suite checks that at
k = 1, the k = 6 re-solve confirmed it against the tables the old path had
produced, and k = 5 has now been solved on both machines — 12 threads and 128 —
for the same SHA-256 over 352,644,881 bytes and 5,974,851 records. Thread count
is not a variable in the output. The sort is also not the bottleneck anyone
expects it to be: 554 million records at k = 6 order in **4.8 seconds** on 128
threads, against 16 minutes for the DTC pass that generated them.

Dropping the dtc region also drops the check that used to come with it.
`compress` proved `DTC_INF ⇔ value == M` position by position while converting,
because it had a stored dtc to read; a direct write has nothing to read, so the
solver proves the same partition by **counting** — seeds plus settles plus
M-positions must account for every position, and the three sets provably cannot
overlap. A mismatch throws rather than writing a table whose DTC cannot be
reconstructed.

`compress` remains for the tables solved before the format existed, so the two
formats still coexist in a directory. libzstd is the one dependency this adds
beyond the standard library.

## Verification

Tables for k ≤ 3 were originally verified **byte-exact** against an
independent reference solver (since retired), and each format migration is
checked content-identical against the previously verified tables through an
independent decoder — that is what `compare` does for the compressed format.
Solver changes were long gated on reproducing `~/thud_tb` byte-for-byte; now
that solves emit `.ctb` and nothing emits `.tb`, that corpus is a fixed
reference to `compare` new output against rather than something a solve
reproduces directly. Little is lost, because a full-sweep `verify` is the
stronger statement of the two: two runs agreeing says only that they agree,
and the fixpoint is unique, so a race cannot produce a different-but-correct
table. The live correctness anchor is the verify trio:
**Bellman consistency alone cannot certify a table** (draw cycles admit
consistent phantom fixpoints), but combined with the DTC recurrence and the
behavioural playout it is grounded in real captures. The test suite runs the
trio full-sweep at k ≤ 2 on every `test` invocation; `verify` runs it at any
k. It deliberately uses only the spec paths (`generate_moves`, board-based
canonical ranking) — none of the solver's fast paths can validate themselves —
and checks:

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
checks. **Every class in the family has now passed a full sweep**, k = 6
included: all 1,234,165,881,312 folded positions through the trio and the
symmetry check, in a little over a day on 128 threads. The k = 4 sweep passed
in ~22 minutes on 24 threads against the uncompressed table and 19.6 minutes on
12 desktop threads against the compressed one with values materialized (1.27 M
positions/s, 381 MB resident); k = 5 passed on the 128-thread server.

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
k-generic code, now swept in full at every k. A later re-solve of k = 6 on
different hardware reproduced both counters exactly and wrote a table of
identical size and record count, so the agreement is not an artifact of one
run.

`verify` (like `probe`, `demo`, and `show`) reads tables through a read-only
mapping (`TableMap`), in either format and without loading either into RAM.
For a v4 file, values are unpacked per access from the mapped 2-bit words and
DTCs are read in place, so the resident footprint is evictable page cache and
the 58.6 GB k = 5 table stays verifiable on a 31.3 GiB machine. For a compressed
one, values come from a per-thread cache of decompressed blocks and DTCs are
derived.

### Materializing the values

The per-position trio is the one workload this mapping is worst at. Sweeping
positions in index order is perfectly sequential, but a Bellman recomputation
probes *successors*, and those scatter across the whole index by construction —
the dwarf square is the slowest-varying index coordinate, so a position's
children live nowhere near it. Under block probing each cold successor costs a
whole 64 KiB decompression (10.5 µs measured); under a v4 mapping at k = 6 it
cost a major fault. **That access pattern, not compute, is what once held the
k = 6 sweep to 22,292 positions/s across 128 threads — about three busy cores'
worth.** A 500-million sample (0.04% of the class) took 7.7 hours, which put a
full sweep near 640 days, and for a long time that was the reason k = 6 had no
full verification.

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
adding SMT threads does not help it.

Threads are worth measuring rather than assuming: on the desktop's 12 physical
cores, 20 M scattered samples ran **15% faster on 12 threads than on 24**
(613 k vs 532 k positions/s) — the same conclusion from the other direction,
since a workload already saturating its execution units gains nothing from a
second thread per core and pays for it in cache pressure. On the server, where
128 threads *are* 128 physical cores, per-core throughput matched the desktop's
almost exactly (117 k vs 106 k positions/s).

At ~300 GiB for k = 6, the server's 756 GiB leaves better than 2x headroom —
so the decimal-vs-binary question that decided whether the *solve* fit does not
arise for the verify. And with successor probes
costing a DRAM access rather than a decompression, the batched index-sorted
verifier that was previously the plan is no longer needed: a probe now costs
about what computing its index does, so sorting the batches would be fighting
for a small factor at the cost of exactly the independence from the solver's
fast paths that makes `verify` worth trusting.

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

## Status / roadmap

**k = 0..6 are solved and every one of them is verified by full sweep** — the
last of them, k = 6's 1.234 trillion positions, in a little over a day. There
is no sampled result left anywhere in the family.

Every solver phase has run on a thread gang since July 2026. Because all
shared writes are monotone min/max updates or idempotent dirty marks, races
cannot change the fixpoint, and the output stays byte-identical to the
sequential solver. k = 4 solves 9.6x faster on 12 threads and 51x faster
on 128.

**k = 7 is not a matter of patience.** At roughly 2.9 × 10¹³ folded positions —
23x k = 6 — it would need a **~17 TiB anonymous working set**. Storage is no
longer what stops it: the v4 table would have been ~36 TB, but v5 writes a few
hundred GB and the dtc region does not exist. The memory is the wall, and the
compute (~25x an 8 h 35 min run) is a month.

**So the project is finished.** The family is computed as far as it is going to
be, every class is verified in full, both deepest-position questions have been
played out, and the working-set model has been checked against the largest run
it will ever have to describe. What is written below is kept because the
analysis exists, not because anything is waiting on it.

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
### Shrinking the working set further — possible, not planned

**No longer urgent, and deliberately parked.** k = 5 fits a 32 GB desktop and
k = 6 fits the big machines with room to spare; k = 7 is out of reach by 20x,
which no bit-per-position saving closes. Nothing is waiting on this. Recorded
here because the analysis is done and would otherwise have to be redone.

The one compressible array is the **swept frontier**: of any pass's two, the
other receives scattered mark bits, and a compressed block cannot take a random
write. That would take the working set from 5 bits per position to 4 — about
586 GiB at k = 6, roughly 144 GiB off the peak — for around a minute of
zstd-1. `val` and the shadow beside it are three of the five bits and are
scattered-access, so **that 20% is the ceiling**.

It would have to be done in **all three propagation phases**. With
`newly_settled` gone the up-pass, pass 2 and the DTC pass sit at 5 bits each —
within 0.6 GiB of one another at k = 5, and 9.0 GiB at k = 6, which is just the
exception records' width — so compress one and the next becomes the peak, for a
gain of that fraction. Two cautions if it is ever
picked up: free the swept generation's compressed buffer *before* compressing
the newly marked one, or the transition holds more than it saves; and the
payoff is set by the densest generation rather than the average, so measure
per-generation mark density first, at k = 5 rather than k = 6.

A smaller one alongside it: `lastv` holds 2 bits over half the class, and pass
2's values are nearly binary, so 1 bit may do — worth ~72 GiB, if the shadow
turns out not to need the above-M states the up-pass writes. Unchecked.

The generation side is finished and now fully measured: the tables are
compressed (see *Compression* and *Results*), every class `compare`d against
its v4 file, the solver writes the compressed format directly with no dtc
region built at all, and that path has been re-run end to end — k = 0..6 solved
fresh produce files **byte-identical** to the ones solve-then-convert made, in
8 h 35 min instead of 11 h 41. The two working-set reductions have since been
run at k = 6 as well, landing the peak at 738.9 GiB against a projection of
~739 and writing a table of identical size and record count on different
hardware.

Both deepest-position questions are now closed: k = 5's 43 positions at DTC 37
and k = 6's single DTC-61 line are described under *Findings*, the latter with
its full playout kept in `deepest_6.txt`.
