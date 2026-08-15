# Thud endgame tablebases

Retrograde-solved endgame tables for [Thud](https://en.wikipedia.org/wiki/Thud_(game)),
the asymmetric board game from Terry Pratchett's Discworld. The project solves
the **1 dwarf vs k trolls** family (k ≤ 6) exactly: for every legal position it
stores the game-theoretic value and the distance to the first capture under
optimal play. All 1.234 trillion positions of the largest class are solved and
verified — and the k = 7 question those tables were built to answer, whether
seven trolls can deny a lone dwarf the whole board, is settled by search on top
of them: they can.

C++23; libzstd is the only dependency beyond the standard library.

## The game, briefly

Thud is played on a 15×15 board with a leg-5 triangle cut from each corner —
an octagon of 165 cells, of which the centre (h8) holds the immovable
Thudstone. Dwarfs move like chess queens and capture by *hurling* the front
dwarf of a line onto a troll; a lone dwarf can only hurl itself onto an
adjacent troll. Trolls step one square and capture **every** dwarf adjacent to
where they land, and a line of trolls can shove its front troll several
squares. The board has full 8-fold (D4) symmetry, which the solver folds away.

Each position is scored as the **optimal margin from the dwarfs' point of
view**, a troll being worth 4 dwarfs. With `M = 1 − 4k` the value of "neither
side can force anything", every position turns out to be worth one of exactly
four values: `M−1` (the dwarf is caught), `M` (perpetual draw), or `M+3`/`M+4`
(the dwarf forces a hurl and the game converts into the solved 1-vs-(k−1)
table). Alongside it, **DTC** counts plies to that capture — infinite exactly
when the value is M.

## Results

Positions are after symmetry folding. Memory is binary (1 GiB = 2³⁰ B), file
sizes decimal (1 GB = 10⁹ B).

| k | folded positions | solve time | peak RSS | on disk | unpacked | ratio |
|--:|-----------------:|-----------:|---------:|--------:|---------:|------:|
| 0 | 52 | — | — | 120 B | 92 B | 0.8x |
| 1 | 8,476 | 3 ms | 5 MiB | 286 B | 10.6 kB | 37x |
| 2 | 686,556 | 40 ms | 6 MiB | 11.4 kB | 858 kB | 75x |
| 3 | 36,845,172 | 2.1 s | 27 MiB | 221 kB | 46.1 MB | 208x |
| 4 | 1,473,806,880 | 1.9 min | 0.91 GiB | 9.70 MB | 1.84 GB | 190x |
| 5 | 46,867,058,784 | 15.0 min | 27.7 GiB | 353 MB | 58.6 GB | 166x |
| 6 | 1,234,165,881,312 | **8 h 35 min** | 739 GiB | **11.45 GB** | 1.54 TB | 135x |

*Unpacked* is what the same data costs without the format's two tricks, and is
a baseline rather than a file — nothing writes it. Solve times are the
128-thread server's for k ≥ 5 and a 12-core desktop's below that; k = 5 also
fits the desktop, at 27.7 GiB of 31.3 and 1 h 33 min. Only k = 6 needs the big
machine.

What the tables say:

- **One or two trolls can never catch a lone dwarf**, and every capture they
  do get is immediate. **Three can**, but only in 77 folded positions.
- **Depth grows slowly**: max DTC by class is 1, 1, 3, 21, 37, 61 for
  k = 0..6.
- **Deep wins are cage-building, not chasing.** The k = 4 record seals the
  dwarf into two squares, then walks a distant troll a nine-step staircase to
  the capture while two trolls never move at all. The hardest win in the
  family — one position out of 1.23 trillion, at DTC 61 — is that same motif
  run twice, with the dwarf escaping five squares across the board in between:

  ```
  ./Thud_Endgames show <dir> t De13 Ti13 Td10 Tf10 Tc7 Tk7 Th4
  ```

  Six trolls do not build a better cage than four. They are needed because the
  dwarf can make them build it twice.
- **Six trolls cannot cover the board — 21 squares always remain.** Put k
  trolls wherever you like, with them to move, and ask how many of the other
  squares a dwarf can still survive on. The worst placement leaves 164, 139,
  114, 89, 64, 45, **21** safe squares for k = 0..6, and at k = 6 exactly one
  symmetry class out of 24.6 billion configurations achieves it. Through k = 4
  the best the trolls can do is `24k` — k disjoint copies of the 5×5 box one
  troll covers in a single move — with multi-ply cages buying nothing over that
  packing; k = 5 falls short only because the cut corners leave no room for
  five unclipped boxes; and **k = 6 is the first class where cooperation beats
  packing**, hunting 10 squares more than its six kill zones cover.
  `cover <dir> <k>` computes it, and `combine` estimates the unsolved k = 7
  from it.
- **Seven trolls do cover it — the sequence ends 21 → 0.** Seven is the
  critical number, and it was settled *without* the k = 7 table, which will
  never exist. `prove` runs a proof-number search from one fixed troll
  placement, putting the dwarf on each of the other 157 squares and forcing a
  capture on every one — 13 plies at the worst square, and 142 of the 157 in a
  single ply:

  ```
  ./Thud_Endgames prove tables Th13 Tl11 Tc9 Tg8 Tl6 Td4 Ti3
  ```

  It emits a proof tree that `provecheck` re-verifies through the plain move
  generator, so the claim can be checked without trusting the search. The file
  keeps only the non-trivial skeleton — squares the trolls take in one ply, and
  dwarf replies that lose at once, are omitted and re-derived by the checker —
  which puts the entire result in **3 kB**. Both are in `prove_7.txt` and
  `prove_7.tree`. The estimate from `combine` had said four squares would
  survive; three of those four turned out to be the three *deepest* squares on
  the board, which is exactly the cooperation the estimate is blind to.

  One configuration settles all of them. From any placement the trolls can walk
  to a covering one and finish there, so **every** seven-troll placement covers
  — which is a statement about placements with the trolls to move, not about the
  k = 7 class, most of which is still drawn.
- **The hunt gets more decisive with material, slowly.** Over k = 4, 5, 6 the
  dwarf is caught in 21% → 24.6% → 28.0% of positions and draws 71% → 65.2% →
  60.0%. Even with six trolls most placements are still drawn, and 99.89% of
  decided positions capture immediately.

## Building

```
cmake -DCMAKE_BUILD_TYPE=Release -B build
cmake --build build -j
```

Needs a C++23 compiler (developed with GCC) and libzstd with headers
(`libzstd-dev` on Debian/Ubuntu).

## Usage

```
Thud_Endgames test                              self-checks (default)
Thud_Endgames solve   <max_k> <dir>             solve k = 0..max_k into <dir>
Thud_Endgames verify  <dir> <k> [samples]       independent verification; 0 = full sweep
Thud_Endgames deepest <dir> <k> [show_max]      the max-DTC positions of a class
Thud_Endgames cover   <dir> <k> [shards]        safe-square histogram over troll placements
Thud_Endgames combine <dir> <ka> <kb> <shared>  estimate class ka+kb-shared from two solved ones
Thud_Endgames prove   <dir> <troll...>          search for a forced capture on every dwarf square
Thud_Endgames provecheck <dir> <tree>           recheck a prove tree through the spec move generator
Thud_Endgames show    <dir> <side> <piece...>   play out one concrete position
```

`solve` writes `<dir>/thud_1vK_<k>.ctb`, each class feeding the next. `show`
takes a side (`d`/`t`) and pieces as `D`/`T` plus a coordinate — files `a`–`o`,
ranks `1`–`15`, e.g. `show tables t Dh15 Tf12 Tf11 Ta10 Tm10`.

`verify` and `deepest` are the tools for large classes: `deepest` answers off
the stored distance records in seconds at any k, and `verify` sweeps a whole
class through independent recomputation. Set `THUD_THREADS` to override the
thread count and `THUD_MATERIALIZE=1` to trade RAM for speed on a big sweep;
`CLAUDE.md` lists the rest.

## Approach

The solver never builds the game graph. Within a class, capturing moves never
change the value — a troll capture ends the game and a dwarf hurl converts
into the already-solved smaller class — so only quiet moves stay inside the
class, and propagation runs backwards over quiet un-moves alone. It also keeps
no per-node bookkeeping, so the whole working set is a fixed 5 bits per
position — four possible values fit in 2 of them. That is what puts a 1.23
trillion-position class on one machine.

The tables are stored compressed, and the solver writes that format directly
out of the finished solve — the values are compressed where they lie, and the
distance information is emitted as a list of the 0.11% of *decided* positions
that need more than one ply. Re-solving a class reproduces its file byte for
byte, whatever the thread count.

Correctness rests on `verify`, which recomputes each position through the
plain move generator rather than the solver's fast paths and checks the value,
the distance, an actual playout to the capture, and all 8 symmetry images.
Every class in the family has passed a full sweep — k = 6's took a little over
a day on 128 threads.

The k = 7 result is not a table and rests on `provecheck` instead: it replays
the emitted proof through that same plain generator, and every dwarf reply the
file leaves out it must itself *show* to lose at once. So the claim is checkable
without trusting the search that found it, and a proof with a reply missing is
rejected rather than believed.

It is also checkable without the tables. No proof in `prove_7.tree` reaches a
hurl, so nothing is ever looked up, and a fresh checkout can re-derive the whole
result from the 3 kB file and the move generator in well under a second:

```
./Thud_Endgames provecheck . prove_7.tree
```

The family stops at k = 6: k = 7 would need a ~17 TiB working set, which is a
memory wall rather than a patience one. The one k = 7 question worth asking did
not need the class — whether seven trolls cover the board is about a single
troll placement, and `prove` settles it by search, holding one position at a
time instead of 29 trillion.

**`CLAUDE.md` has the details** — solver phases, the working-set model and its
measurements, the table format, the verification methodology, and the full
analysis of the deepest lines.
