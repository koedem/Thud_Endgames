# Working notes

Everything about *how* this program works and *why* it is built this way. The
README is the summary; this file is the record. If a design choice here looks
arbitrary, it was measured — the numbers are kept so nobody has to re-derive
them.

## Build, run, and the checks that gate a change

```
cmake -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build -j
```

Release matters: an unoptimized k=5 solve is hours, not minutes, so a bare
`cmake -B build` defaults to Release rather than to no optimization.

Three gates, cheapest first. Run them after any change to the solver, the
writer, the reader, or the index:

1. `./build/Thud_Endgames test` — the full self-test suite (~29 s). It solves
   k = 0..2 both in RAM and to disk, runs the full-sweep verify trio at k ≤ 2,
   and round-trips `prove`/`provecheck` on the classes it just solved — the
   search's depths against the exact k = 2 table, and a written tree back
   through `generate_moves`. `THUD_FULL=1` adds a full-index k=2 solve and fold
   cross-check.
2. **Byte-identity**: `solve 3 <scratch>` must reproduce a known-good table
   set exactly (`cmp`). The output is a function of the class alone — not of
   thread count, not of interleaving — so any difference is a real defect.
   This is the fastest way to catch a writer or solver regression.
3. `verify <dir> <k> [samples]` — independent verification through the spec
   code paths, exit code 0/1. Sampled is fine for a spot check (the default is
   5,000,000 random positions); `samples = 0` is the full sweep, which
   checkpoints itself and resumes.

The reference set for gate 2 is `tables/`, whatever classes it holds — gate 2
itself needs only k ≤ 3, and gate 4 below needs k ≤ 6. It is **not in the
repo** — k ≤ 5 alone is 346 MB, too much for git, so it is ignored and local,
and a fresh checkout has to bring its own or regenerate one from a commit it
trusts.

Tracked artifacts, on the other hand, are one per result and every number
quoted here comes from one of them: `solve_k6.log` is the k = 6 solve (peak
756,617 MB), `deepest_6.txt` its DTC-61 playout, `combine_6_6_5.log` the search
that produced the three k = 7 candidates, and `prove_7.txt` / `prove_7.tree`
the k = 7 coverage result with the proof trees behind it.

`prove_7.tree` doubles as a fourth gate, and a cheap one — 3 kB, needing no
table above k = 6 and no solve:

```
./build/Thud_Endgames provecheck tables prove_7.tree   # ~1 s, exit 0/1
```

It re-derives the headline k = 7 result from scratch through `generate_moves`,
so any change that breaks the move generator, the board, or the probe path
fails it immediately.

## Conventions

- **Units**: memory in binary (1 GiB = 2³⁰ B), file sizes in decimal
  (1 GB = 10⁹ B). The two get mixed up easily — 287 GiB of k=6 values is
  309 GB on disk, and both numbers appear.
- **One table format.** v4 (packed values + a `uint8` dtc region) was deleted
  along with its converter and comparison commands; the header rejects
  anything but version 5. Do not reintroduce a second format without a reason
  the README can state in one sentence.
- Comments explain *why*, with the measurement that decided it. The codebase
  is heavily commented by design; match that density.

## Source layout

| file | contents |
|---|---|
| `board.h/.cpp` | the octagonal board as a 225-byte array (`Void`/`Empty`/`Dwarf`/`Troll`/`Stone`), compile-time empty-board template, coordinate helpers, ASCII rendering |
| `moves.h/.cpp` | the **spec** move generator (`generate_moves`), quiet un-move generator (`generate_unmoves`), and validated 1-dwarf fast paths used by the solver (`troll_can_capture_1d`, `quiet_moves_1d`, `quiet_unmoves_1d`); perft |
| `index.h/.cpp` | compile-time geometry and binomial tables; `EndgameIndex` — plain combinatorial rank/unrank of (dwarf square, troll set, side to move), no symmetry |
| `sym_index.h/.cpp` | `SymIndex` — the D4-folded index the solver runs on (~6.3× smaller), including `rank_all` for twin slots and `sym_transform` |
| `solver.h` | `solve_endgame_retro` — the graph-free retrograde solver — plus its packed-storage primitives (`Pack2`, `Bit1`, `ValueView`) and `par_sort`/`par_sweep` |
| `ctable.h/.cpp` | the table format: block-compressed values, derived DTC with a stored exception list, and `write_ctable`, which the solver hands its finished arrays to |
| `tablebase.h/.cpp` | `TableMap`, the read-only mapping every consumer probes a table through, and the `Tablebase` probe API for arbitrary boards |
| `main.cpp` | test suite, CLI commands, the independent verifier, the `cover` / `combine` analyses, and the `prove` / `provecheck` search that settled k = 7 |

Environment variables:

| variable | effect |
|---|---|
| `THUD_TIMING=1` | per-phase timing, op counters, and RSS/peak-RSS for the solver |
| `THUD_THREADS=n` | thread count for the solver's gang — including the table writer and the previous-class decompression — and for `verify` and `deepest` (default: hardware concurrency) |
| `THUD_FULL=1` | enables the slow parts of `test`, and `cover`'s direct-probe cross-check where the class is small enough (k ≤ 3) |
| `THUD_COMBINE_PROBE=1` | `combine` builds its safe bitboards by probing instead of by scanning — the cross-check path, and 287 GiB dearer at k = 6 |
| `THUD_CACHE_BLOCKS=n` | decompressed blocks cached per thread per table (default 64, 64 KiB each) |
| `THUD_MATERIALIZE=1` | `verify` decompresses both value regions into RAM up front instead of probing blocks — 2 bits per position of each class (0.34 GiB at k = 4, 10.9 at k = 5, 287 at k = 6) |
| `THUD_VERIFY_CKPT=path` | where a full-sweep `verify` keeps its checkpoint (default `<dir>/verify_k<k>.ckpt`) |
| `THUD_REUSE=1` | `solve` adopts classes already on disk instead of re-solving them |
| `THUD_PROVE_MAXN=n` | deepest N `prove` searches (default 25) |
| `THUD_PROVE_MINN=n` | where its sweep starts (default 1); set equal to `MAXN` to ask only "do the trolls win" and skip every failed level below |
| `THUD_PROVE_DTC=1` | build the depth map: prove once at `MAXN`, then walk the bound down to an exact depth |
| `THUD_PROVE_NODES=n` | per-search node cap (default 20,000,000); the tree is resident, at 40 B a node per thread |
| `THUD_PROVE_SQ=e14` | search one dwarf square instead of all of them |
| `THUD_PROVE_TREE=path` | write the proof trees there, for `provecheck` |
| `THUD_PROVE_DFSTREE=1` | build the refuter's tree for every square, not only where PNS has none (it is larger; see *Depth-minimal is not proof-minimal*) |
| `THUD_PROVE_UNIQ=1` | report how many search nodes are distinct positions (the transposition-table diagnostic) |
| `THUD_PROVE_TT=mb` | transposition table for the depth-first refuter, per thread (default 256) |
| `THUD_PROVE_DFSNODES=n` | node limit for the refuter (default 4e9); it is a time budget, not a memory one |

## The four-value theorem, and why everything is 2 bits

Each position stores the optimal score margin from the dwarfs' point of view,
a troll being worth 4 dwarfs. With `M = 1 − 4k` the no-progress value:

- values **below** M are exactly `−4k` — the dwarf was caught without
  converting. Any hurl first would put the line above M, because
  `−4(k−1) = M + 3`;
- values **above** M mean the dwarf forces a hurl and the game converts into
  the solved 1-vs-(k−1) table.

So every position of the class is worth one of `M−1`, `M`, `M+3`, `M+4`: a
converting hurl can never be followed by a second conversion, because a troll
landing next to the dwarf captures it in the same move, so no wall can ever
close around a live dwarf. Every value-like array — the working array, the
published-value shadows, the stored value region — is 2-bit codes indexing
`VAL_DEC`. `value_code()` is the inverse and **throws** rather than
mis-encode, so a value outside the set would disprove the theorem loudly
instead of silently corrupting a table.

DTC (distance to capture, in plies) rides alongside: the converting side
drives toward the nearest value-preserving capture, the defender delays it,
and `DTC = ∞` exactly when the value is M.

## Solver

`solve_endgame_retro` never stores the game graph. While solving class (1, k),
**capturing moves never change value**: a troll capture ends the game (`−4k`)
and a dwarf hurl converts into the already-solved (1, k−1) table. Only *quiet*
moves stay inside the class, so backward propagation needs only the quiet
un-move generator, and no capture array is stored at all — captures are
grounded into the value array once at the start, and the one late consumer
recomputes them on demand.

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
   shadow, not by counting. Empty for k ≤ 3; real from k = 4 (the corner
   enclosures).
3. **Pass 2** — monotone-decreasing propagation of the region *below* M
   (dwarf caught), the mirror image and the bulk of the runtime: troll (min)
   predecessors take an O(1) min-rule, dwarf (max) predecessors are
   dirty-marked and rescanned. Because below-M values are binary (−4k or not),
   every node changes value at most once.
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
   published as final without ever entering a frontier.

Two mechanisms make this fast and correct:

- **Dirty-bit rescans.** In every pass the side whose bound moves *toward* the
  incoming event needs no bookkeeping at all (an O(1) min-/max-rule update in
  place), while the opposing side — which may only move once its *entire*
  support has moved — is marked dirty in the next frontier and re-derives its
  state from ground truth when drained. No per-node counters exist anywhere,
  so a redundant mark is a no-op. Two things keep rescan volume in check:
  marks are filtered through a 2-bit published-value shadow per changing side
  (`lastv`, `lastv_up`), so a node is dirtied only when the changing child
  actually sat on its min/max; and the frontier bitmap dedups marks within a
  generation, while the propagation wave moves outward in layers, so a node's
  supporters overwhelmingly change in the same one. At k = 4, pass 2's 9.6 G
  mark events collapse into 613 M rescans — one per touched node plus ~zero
  repeats.
- **The twin-slot rule.** `SymIndex` deliberately does not dedup the residual
  axis reflection, so a class whose dwarf sits on a mirror axis occupies *two*
  slot codes. Every retro event must be delivered to **every** slot of the
  predecessor's class (`rank_all`), never just the canonical one —
  under-delivery starves a twin and wedges the fixpoint (a bug class the k=3
  cross-check caught); over-delivery is self-healing.

Propagation runs on a pair of frontier bitmaps swept in alternating
generations rather than an explicit worklist. The passes are monotone
fixpoints, so processing order cannot change the result; the bitmaps cap the
scratch at a fixed 2 bits per position and are faster besides, since
index-ordered sweeps are kinder to the cache than LIFO popping. No byte-wide
scratch remains anywhere. Everything on the hot path works on piece lists
(dwarf square + sorted troll squares) rather than boards: ranking, unranking
(binary search over a binomial column), move/un-move enumeration and adjacency
tests are a handful of coordinate compares, and the geometry and binomial
tables are `constexpr`.

Because all shared writes are monotone min/max updates or idempotent dirty
marks, races cannot change the fixpoint — which is what makes the output
byte-identical whatever the thread count. k = 4 solves 9.6x faster on 12
threads and 51x faster on 128.

The alternative does not fit, which is the whole reason for this design: an
explicit successor graph with value iteration (it anchored the k ≤ 3 tables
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

Pass 1 runs at 2 bits and every pass after it at 5, plus the previous class's
values (10.9 GiB at k = 6, held throughout — pass 1 and the DTC init both
probe it) and the DTC records.

Two of those scopes are narrower than they look, and both were widened for no
reason until measurement said otherwise. Pass 1 queues nothing — every pass
finds its own seeds by scanning `val` — so the frontiers are allocated after
it and released after the DTC pass, the last thing that propagates. They are
2 bits per position, 287 GiB at k = 6, and `Bit1` first-touches every page at
construction (deliberately, to stripe them across the NUMA nodes), so held
early they are not merely reserved but resident. Releasing them at the end
also means the record sort claims its merge buffers, and the writer its block
buffers, against `val` alone.

The k = 6 column stood as a projection from this model until a re-solve
measured it — the model's only out-of-sample test at scale, and the reason to
read the bits/pos column as a description rather than a summary:

| phase | bits/pos | k = 4 | k = 5 | k = 6 projected | k = 6 measured |
|---|--:|--:|--:|--:|--:|
| pass 1 | 2 | 400 MiB | 11.3 GiB | ~299 GiB | **298.9 GiB** |
| up-pass | 5 | 927 MiB | **27.7 GiB** | ~730 GiB | **729.8 GiB** |
| pass 2 | 5 | 927 MiB | 27.1 GiB | ~730 GiB | **729.9 GiB** |
| DTC | 5 + records | 927 MiB | 27.6 GiB | ~739 GiB | **738.9 GiB** |

Four phases, four projections, none off by more than 0.1 GiB. The profile is
flat above pass 1 at both scales: the three propagation phases land within
0.6 GiB of each other at k = 5, where the **up-pass** peaks, and within
9.0 GiB at k = 6, where the DTC pass does by roughly the width of its 4.13 GiB
of exception records. Which of the three leads is close to arbitrary.

### k = 6 phase profile (`solve_k6.log`)

Total 8 h 34 min 54 s on 128 threads. pass 1 36 m 44 s | up-pass 43 m 10 s |
**pass 2 6 h 43 m 41 s** | dtc-init 12 m 22 s | dtc-prop 1 m 14 s | dtc-sort
4.7 s | table write 14 m 10 s | reading the k = 5 values back 3.6 s. Pass 2
stays compute-bound: its operation count grew 25x from k = 5 against 26.3x
more positions.

## Table format

Two measured properties of a solved table drive the layout, and both choices
were measured rather than assumed:

- **Values are block-compressed.** Runs average only 9.6 positions at k = 4,
  so run-length coding wins a mere 2.2x; the redundancy is long-range
  repetition — whole troll-rank stretches recur across dwarf slots — which
  zstd over independent 64 KiB blocks (2¹⁸ positions) turns into 39x. The
  block holding position *i* is `i >> 18`, so there is no search and no
  cross-block state. Block size is the largest whose ratio reproduces across
  classes (k = 3 42.0x, k = 4 38.9x); bigger blocks measured better but not
  consistently, and cost proportionally more per cold probe. Level 19: the
  format is written once and read many times.
- **DTC is not stored at all.** `DTC = ∞` is exactly the `value == M` case the
  value region already records, and of the remainder 99.9% are DTC 1. Only
  DTC ≥ 2 is written out, as fixed-width 4-byte per-block records that can be
  binary searched in place — 43,277 of them standing in for k = 4's 1.47
  billion dtc bytes, a 14,000x reduction on that region. A packed 3-byte
  record would save ~0.5 GB at k = 6 but caps DTC at 65 against an observed
  maximum of 61 — too tight to build a format on. The record count equals the
  solver's `settles` counter, so it doubles as a cross-check.

The cost is that zstd has no partial decode: one cold probe costs a whole
block (10.5 µs measured). A per-thread LRU set of decompressed blocks absorbs
that (`THUD_CACHE_BLOCKS`, default 64) as long as the working set fits —
enough for a k = 3 full verify sweep in 22.2 s, not enough for scattered
probing of a large class, which is what `THUD_MATERIALIZE` is for. Index-
ordered access is the case the format is built for: each block is decompressed
once instead of once per probe, so streaming a whole class back is a
seconds-scale operation on the gang (11.7 GB of k = 5 values in 3.6 s on 128
threads).

The solver would probe badly and sidesteps the question entirely. Its probes
rank a k−1 position with the dwarf moved onto the captured troll's square, and
the dwarf is the slowest-varying index coordinate, so consecutive sweep
positions land in unrelated blocks — probing block by block costs 6x in pass 1
and 20x in DTC init once the cache no longer covers it. So the previous class
is **decompressed once, up front**, into a flat packed region. Only the value
region is materialized, since the solver never reads a previous class's DTCs.
The last class solved skips even that: nothing goes on to read those values,
and at k = 6 the pass costs 287 GiB and 2 min 10 s. (`solve` still maps the
finished file, so the header check still read-backs what it just wrote.)

### Writing it straight from the solve

The solver emits the format directly and no dtc region exists at any point.
Both halves come out of the solve as they already are — the writer compresses
the working 2-bit value array where it lies, and the DTC pass hands over its
**exception records** rather than an array, since it settles each position
exactly once and never reads one back. At k = 6 that is 309 GB of value copy
and 1.23 TB of dtc writing (99.89% of it the constant 1) that simply do not
happen: three hours of the run and 134 GiB off its peak RSS.

The one thing standing between the two is ordering: the DTC pass settles in
BFS order and the format wants index order. Records are packed one to a
`uint64` — position in the high bits, dtc in the low 8 — so putting them in
index order is a plain sort of those words, parallel over the gang
(`par_sort`). Positions are unique, so the order is total: **re-solving a
class writes a byte-identical file** regardless of how the threads
interleaved. The suite checks it at k = 1; k = 5 has been solved on both
machines, 12 threads and 128, for the same SHA-256 over 352,644,881 bytes and
5,974,851 records. The sort is not the bottleneck anyone expects: 554 million
records at k = 6 order in 4.7 s, against the 13 min 40 s DTC pass that
generated them.

With no dtc region to read back, the derived-DTC contract is proved by
**counting**: seeds plus settles plus M-positions must account for every
position, and the three sets provably cannot overlap (a seed never queues, a
settled node is bcast-guarded). A mismatch throws rather than writing a table
whose DTC cannot be reconstructed.

## Verification

**Bellman consistency alone cannot certify a table** — draw cycles admit
consistent phantom fixpoints — but combined with the DTC recurrence and a
behavioural playout it is grounded in real captures. That trio is the live
correctness anchor. It deliberately uses only the spec paths
(`generate_moves`, board-based canonical ranking), since none of the solver's
fast paths can validate themselves. `verify` checks:

- full-scan invariants: value range, "below M is exactly −4k", DTC finite ⟺
  value ≠ M — fused with both histograms into one parallel sweep, since as
  three single-threaded loops they cost 17.0 s at k = 4 and k = 6 has 837x the
  positions (0.75 s on 12 threads after fusing, a 22.6x cut off a pass that
  would otherwise have spent ~4 hours ahead of the k = 6 sweep with every
  other thread idle);
- per position (sampled or full sweep, multi-threaded): a one-ply **Bellman
  recomputation**, the **DTC recurrence**, a **behavioural playout** (walk an
  optimal line and confirm the capture lands at exactly DTC plies), and **twin
  consistency** (all 8 symmetry transforms rank to slots with identical data);
- the eight **corner-enclosure witnesses** at k = 4 (must be valued above M).

A deliberately corrupted table (one value flipped) fails four independent
checks. Every class has passed a full sweep, k = 6 included: all
1,234,165,881,312 folded positions in a little over a day on 128 threads. k =
4 passes in 19.6 minutes on 12 desktop threads with values materialized
(1.27 M positions/s, 381 MB resident).

The k = 6 sweep held ~15 M positions/s through the first half and ~11–12 M
through the second, finishing at 25–26 hours. That shape is the index, not
fatigue: `SymIndex` lays the dwarf-to-move half below the troll-to-move half,
and a troll-to-move position generates far more moves — six trolls with shoves
against one dwarf — so an index-ordered sweep gets steadily more expensive as
it crosses the boundary.

### The counters are predictions

Two solver counters come from the propagation's own bookkeeping while the
histograms come from the verifier's spec-path rescan, so they are independent
statements about the finished table:

- the up-pass `pops` count equals the number of positions valued above M;
- the DTC `settles` count equals the number of positions with DTC ≥ 2.

Both held exactly at k = 4 and k = 5, and were then used as genuine
*predictions* for k = 6, stated from the solve log before the table was read
back — 147,950,177,968 positions above M = −23, exactly 554,577,112 with
DTC ≥ 2, and a maximum DTC of 61. The verifier's rescan reproduced all three.
Agreement is strong evidence that every value landed in the slot it belonged
in, since it would break under any ranking, packing, or 64-bit-index defect.
It says nothing about the game logic, which a propagation flaw would corrupt
in counter and table alike; that rests on the per-position trio, k-generic
code, now swept in full at every k.

### Materializing the values

The per-position trio is the one workload the mapping is worst at. Sweeping in
index order is perfectly sequential, but a Bellman recomputation probes
*successors*, and those scatter across the whole index by construction — the
dwarf square is the slowest-varying index coordinate, so a position's children
live nowhere near it. Under block probing each cold successor costs a whole
64 KiB decompression. **That access pattern, not compute, held the k = 6 sweep
to 22,292 positions/s across 128 threads — about three busy cores' worth**,
which put a full sweep near 640 days and was for a long time the reason k = 6
had no full verification.

`THUD_MATERIALIZE=1` removes it: both value regions are decompressed once into
anonymous RAM, after which `value[i]` is a single array read. The DTC side
needs nothing — it derives `DTC_INF` from the value and binary-searches the
block's exception records, which are stored uncompressed and read straight out
of the mapping (118 records per block on average at k = 6, about 470 bytes to
search). It was never the compressed part.

The region is backed by `MADV_HUGEPAGE` because at k = 6 it spans 75 million
4 KiB pages and random probing into that many is a TLB problem before it is a
bandwidth one. It is anonymous `mmap` rather than a vector, because a vector
would zero 287 GiB before the decompression overwrote it.

| k | values, k−1 + k | measured effect |
|---|---|---|
| 4 | 0.35 GiB | 5 M samples on 12 threads: **167.3 s → 24.6 s (6.8x)**, 112 → 381 MB resident |
| 5 | 11.3 GiB | fits the 31.3 GiB desktop |
| 6 | 298.3 GiB | the full sweep, on a 756 GiB server — 15 M positions/s |

**22,292 positions/s became ~15 M** at k = 6, a ~670x change from a table that
decodes identically either way. The extrapolation from k = 4 was pessimistic
and instructively so: the guess was 3–6 days, on the theory that k = 4's
0.35 GiB value array fits a big server's L3 while k = 6's 287 GiB cannot, so
probe latency would dominate. It did not happen. The trio is dominated by move
generation and ranking, not probe latency, once `MADV_HUGEPAGE` absorbs the
TLB pressure — which is also why adding SMT threads does not help, and why
sorting the probes into batches would be fighting for a small factor at the
cost of exactly the independence from the solver's fast paths that makes
`verify` worth trusting.

Threads are worth measuring rather than assuming: on the desktop's 12 physical
cores, 20 M scattered samples ran **15% faster on 12 threads than on 24**
(613 k vs 532 k positions/s) — a workload already saturating its execution
units gains nothing from a second thread per core and pays for it in cache
pressure. On the server, where 128 threads *are* 128 physical cores, per-core
throughput matched the desktop's almost exactly (117 k vs 106 k positions/s).

### Checkpointing

A full sweep of a large class is a multi-day run, so `verify` writes progress
every minute and resumes from it. Progress is a **watermark** over
2¹⁸-position chunks rather than the hand-out cursor: chunks are taken from an
atomic and retire out of order, so the only thing safe to skip is the longest
completed prefix. The full-scan invariant pass is banked too — at k = 6 it is
a 1.43 h streaming read on its own.

A checkpoint is adopted only if its stamp matches: the table file's size and
mtime, **and the verifier binary's**. The binary is in there deliberately —
the verifier is the artifact being trusted, so a rebuilt one has to re-earn
its result rather than inherit a prefix some earlier code signed off on. A
completed sweep deletes its checkpoint, so a finished prefix cannot be
inherited either.

## Results in detail

Value histogram at k = 6 (M = −23): `−24: 345,218,517,161 | −23:
740,997,186,183 | −20: 64,309,614,202 | −19: 83,640,563,766`, summing exactly
to the class size. In every class the DTC histogram thins roughly
geometrically with a strong odd-depth skew — forcing the *defender* into
zugzwang is the rare step — and stays thin to the bottom: at k = 6, DTC 59
holds 53 positions, DTC 60 holds 7, and a single position sits at DTC 61.

- **One or two trolls can never catch a lone dwarf.** Every k ≤ 2 capture is
  immediate; there are zero forced-but-not-immediate positions.
- **Three trolls can**: 77 folded troll-to-move positions, max DTC 3.
- **Four trolls hunt in earnest**: 25,445 such positions, max DTC 21. The
  deepest is a pure caging pattern — `show <dir> t Dh15 Tf12 Tf11 Ta10 Tm10`.
  One preparatory move (f12–g12) seals a two-square cage, the dwarf can only
  shuttle f15↔g15, then the far troll marches a nine-step staircase from m10
  to h13 while two trolls never move at all, and h13–g14 captures.
- **k = 4 is the first class with an "upward" region**: positions above M that
  are not direct conversion seeds. The minimal witnesses are the eight corner
  squares with exactly four neighbours — four trolls occupying all four have
  no capture but must vacate one, giving the dwarf a hurl. Three trolls can
  never enclose this way, which is why k ≤ 3 has no such region. `verify`
  checks these witnesses explicitly.
- **k = 5's 43 deepest positions (DTC 37) are mostly a commute.** All are
  troll to move and the dwarf stands on just three squares between them (h15,
  g15, e14). Three trolls already form the cage; two stragglers walk across
  the board to make the capture legal. `show <dir> t Dg15 Tj14 Tg12 Te11 Ta8
  Tm8`.
- **The hardest win in the family**, one folded slot out of 1.23 trillion:
  `show <dir> t De13 Ti13 Td10 Tf10 Tc7 Tk7 Th4`, DTC 61, full playout in
  `deepest_6.txt`. It is the k = 4 caging motif run **twice**. For 31 plies
  the dwarf shuttles a three-square cycle in the top left while the troll from
  k7 marches to g12 in a strict three-move cycle — one diagonal square per
  three moves, in lockstep with the shuttle. Ply 31 (i13–h13) closes the cage
  and the dwarf runs `f15 → a10`, five squares to the far side. The whole
  construction is then rebuilt around a10 while the troll from h4 marches
  g4→…→c8, until c8–c10 captures at b11 on ply 61. Two trolls never move at
  all (f10, c7) and two move exactly once. Six trolls do not build a better
  cage than four; they are needed because the dwarf can make them build it
  twice, and the spare material covers the second corner's escape lines so
  there is no third flight.
- **The hunt gets steadily more decisive.** Caught-under-best-play climbs
  21% → 24.6% → 28.0% over k = 4, 5, 6; the perpetual-draw share shrinks
  71% → 65.2% → 60.0%; conversion via a hurl creeps up 8% → 10.2% → 12.0%.
  Captures stay overwhelmingly immediate: 99.89% of the 493 billion decided
  k = 6 positions have DTC = 1.

## Coverage: how much of the board k trolls deny

`cover <dir> <k>` answers "how close do k trolls get to catching a lone dwarf,
if they are allowed to stand wherever they like". Fix a troll configuration —
k squares, **trolls to move** — and each of the other 164−k squares is either
**safe** (a dwarf placed there is never captured under optimal play) or hunted.
That safe set is a bitboard; its popcount is the metric, and the smallest one
over all configurations is the tightest net k trolls can weave.

"Never captured" is a parity test on the value and nothing more. The dwarf ends
up captured at exactly two of the four values — `M−1 = −4k` (caught outright)
and `M+3 = −4(k−1)` (it forces a hurl first and is caught after it) — which are
the two **even 2-bit codes**, `VAL_DEC` mapping code 0 to offset −1. `M` and
`M+4` leave it alive forever and are the odd codes. So the scan's test is
`(code & 1) == 0` and the board-level one is `(value − M) & 1`, with opposite
parities; the two have been mixed up once already.

| k | dwarf squares | min safe | max hunted | 24k | configurations at the minimum | hunted, all placements |
|--:|--:|--:|--:|--:|--:|--:|
| 0 | 164 | 164 | 0 | 0 | 1 | 0% |
| 1 | 163 | 139 | 24 | 24 | 36 | 12.11% |
| 2 | 162 | 114 | 48 | 48 | 310 | 22.88% |
| 3 | 161 | 89 | 72 | 72 | 480 | 32.45% |
| 4 | 160 | **64** | 96 | 96 | 21 | 40.93% |
| 5 | 159 | **45** | 114 | 120 | 148 | 48.44% |
| 6 | 158 | **21** | 137 | 144 | 8 (**one class**) | 55.09% |
| 7 | 157 | **0** | 157 | 168 | all of them | 100% |

**Six trolls do not cover the board.** The minimum is 21 safe squares, not 0,
and it is reached by a single symmetry class — 8 of 24.6 billion
configurations, `t Tg13 Tl10 Tg8 Tc7 Tl5 Tg4`. Nothing about shuffle positions
has to be argued from this; it is the direct statement.

**Seven do.** The k = 7 row is the one line of this table that is not a `cover`
scan — there is no k = 7 table to scan — but the quantity is the same one, and 0
is the floor, so a single configuration achieving it settles the minimum. Three
are known to; see *Settling k = 7 by search* below.

Its last two columns are exact rather than unmeasured, and for a reason that
costs nothing: from any placement the trolls can walk to a configuration known
to cover and finish there, so **every** seven-troll configuration covers. The
row is 100% by argument, not by sweep — which is just as well, since the sweep
would be C(164,7) = 5.6 × 10¹¹ configurations against a table that does not
exist. Note what this does *not* say: it is about placements with the trolls to
move, not about the k = 7 class, most of which is still drawn.

**Through k = 4 the tightest net is exactly k disjoint one-move kill zones, and
nothing cleverer.** A single troll hunts precisely the squares within Chebyshev
distance 2 — it steps one square and captures everything adjacent to where it
lands — which is 24 squares when the whole 5×5 is on the board. `24k` is
therefore the trivial packing bound, and k = 1..4 hit it exactly: both k = 4
minima are four pairwise-disjoint unclipped boxes (`t Th13 Tc8 Tm8 Th5` is the
symmetric one). Multi-ply hunting exists from k = 3 and deep cages from k = 4,
but neither buys a square over the packing at the optimum.

k = 5 falls short of the bound at 114 against 120, and **geometry rather than
play is what costs it**: the optimum is still five pairwise-disjoint boxes
(`t Tj12 Te11 Tm7 Tc6 Th5`), but the octagon has no room for five unclipped
ones, and those five lose 1 + 1 + 3 + 1 + 0 = 6 squares to the cut corners —
exactly the shortfall. Cooperation contributes nothing.

**k = 6 is the first class where the optimum is not a packing.** Its six kill
zones cover 127 squares between them, well short of the 137 it hunts: 10
squares fall to multi-ply play that no single troll could reach, and the six
boxes are not even disjoint (g13, g8 and g4 share a file, and the g8/g4 boxes
overlap in five squares). So the answer to "does cooperation ever beat
packing" is yes, and it starts exactly where the corners stop allowing a clean
packing.

The average tells a different story from the minimum: the hunted share of all
(configuration, square) placements climbs about 8–10 points per troll and is
still under half at k = 5, so a *typical* five-troll placement leaves the dwarf
82% of the board.

### Why it is a scan and not a probe

The obvious loop — configuration by configuration, 164−k probes each — is the
scattered access the block format is worst at, and 3.9 × 10¹² probes at k = 6
besides. `cover` runs the other way: **one index-ordered streaming pass over the
troll-to-move half**, each block decompressed exactly once, scattering into a
counter per configuration. The counters are the only random access and there is
exactly one increment per captured position. At k = 3, where the direct probe is
still affordable, that is 570 ms against 122 s — 214x, and the gap grows with k.

What keeps it to *one* increment is keying on the **canonical** configuration.
A folded slot stands for a whole D4 orbit of (dwarf square, configuration)
pairs; all 8 images share one canonical configuration, so they collapse onto a
single counter, incremented by the number of distinct dwarf squares the
transforms reaching it produce. The counter then holds that configuration's
hunted-square count outright, and its images are known to have the same one.
Two things have to be right here and are the entire difficulty:

- **the twin-slot rule again.** A dwarf rep on a mirror axis leaves the class of
  (rep, T) stored at two slots, (rep, T) and (rep, t2·T). Retrograde propagation
  has to write *both* (over-delivery is self-healing there); counting has to
  take *one*, or every such class is counted twice. `cover` keeps the
  lower-ranking troll set.
- **multiplicity.** The contribution is `#{u·w : u·T = canonical}`, not 8 and
  not 1: a configuration with a nontrivial stabilizer collects several dwarf
  squares from one class, and one whose stabilizer also fixes the dwarf square
  collects fewer.

Memory **reserved** is a byte per configuration, `C(164,k)`: 29 MB at k = 4,
0.93 GB at k = 5, 24.6 GB at k = 6. A byte is enough because the count cannot
exceed 164−k, and the reduction throws if one does.

Memory **resident** is roughly half of that, and the reason is worth knowing
before sizing a machine: a canonical configuration is the colex-*minimum* of its
orbit, so canonical ranks are not spread uniformly over `C(164,k)` — they
cluster low, and the top of the array is never written at all. Under
`MAP_NORESERVE` those pages cost address space rather than memory. Measured at
k = 5: 521 MB peak RSS against a 929 MB array (and ~115 MB of that is the block
caches and the mapping, not counters). Expect k = 6 to sit near 11–13 GB of a
24.6 GB reservation, which is what makes it a desktop job at all.

`cover <dir> <k> [shards]` splits the counter range into that many passes over
the table, trading a re-scan per shard for 1/shards of the reservation. Shard
counts are cross-checked against one shard: identical at k = 4 (3 shards) and
k = 5 (6 shards).

Times on 24 desktop threads: k = 4 3.5 s, k = 5 **2 min 30 s**, k = 6
**1 h 33 min** at 11.03 GB peak RSS — which is the resident-set argument above
landing where it said it would, against a 24.6 GB reservation. Measure these
uncontended: a competing run put the same k = 5 scan at 5 min 10 s.

Three checks, and they are independent of each other:

- the **direct probe** — every configuration, every dwarf square, board-based
  ranking, no symmetry reasoning anywhere — reproduces the histogram exactly at
  k = 0, 1, 2 (in the suite) and k = 3 (`THUD_FULL=1 cover tables 3`, 122 s).
  This is the check on the orbit bookkeeping, and it is the one that matters:
  both of the traps above are invisible to any self-consistency test.
- **scan against reduction**: the scan adds up each position class's own orbit
  size as it goes, the reduction multiplies the finished counters by their
  configurations' orbit sizes. Same quantity, disjoint code paths.
- each printed tightest configuration has its safe set **recomputed by probing**,
  and its popcount has to be the one the scan reported.

## Estimating k = 7 by combining solved classes

k = 7 cannot be solved (~17 TiB), but the question it would settle is narrow:
**do 7 trolls cover the board** — is there a placement with no safe square at
all? `combine <dir> <ka> <kb> <shared>` estimates it without the class. Split a
7-troll configuration into two parts that are each a solved class and take the
**intersection of their safe sets** as an estimate of the union's, so
`ka + kb − shared = 7`: 3+4 disjoint, 4+4 sharing one troll, 5+5 sharing three,
6+6 sharing five. A shared troll does double duty in both halves.

The search is keyed on the **shared set**, not on pairs of configurations, so
`shared` costs nothing to raise: a group is one shared set S, and the two parts
are S plus disjoint complements drawn from the other 164−s squares. At
shared = 5 a group is the 159 configurations extending one 5-set and the pairs
within it are exactly the "differs in one troll" neighbours — 929,632,032
groups of 159, never a quadratic sweep of the 24.6 billion configurations.

Read this section as how the **candidates** were found rather than as how the
question was answered: `prove` answered it, in *Settling k = 7 by search*, and
the three configurations it was pointed at are the ones `combine` produced here.
The estimate landed within 4 of the truth, which the calibration below had
predicted to within one.

### Concrete configurations, never folded ones

The obvious trap is intersecting two *canonical* configurations' bitboards,
which asks what two troll groups do in two different frames. So nothing is
folded: the per-class array holds one bitboard per **concrete** configuration,
all `C(164,k)` of them, indexed by colex rank — A and B are then already in a
common frame and there is no "do the double-duty trolls align" case to get
wrong. D4 comes back only as an 8-fold redundancy in the *search*, removed by
requiring the outer configuration to be canonical: the transform that
canonicalizes A carries B and the shared trolls with it, so every pair is still
reached.

The cost is 8x the memory of a folded array — 24 B per configuration, so 17 MB
at k = 3, 697 MB at k = 4, 22.3 GB at k = 5, and 591 GB (550 GiB) at k = 6.
Everything through 4+4 fits a desktop.

There are two builders, and which one runs decides whether that 550 GiB is the
whole cost. **Probing** (`THUD_COMBINE_PROBE=1`) walks configuration by
configuration, and those 164 probes scatter across the whole index, so it
materializes the value region first — 287 GiB at k = 6, for an **838 GiB peak**.
**Scanning** is the default: one index-ordered pass over the troll-to-move half,
each block decompressed once, no materialized region at all, so the peak is the
board array alone. That is the difference between 6+6 sharing 5 needing the 1 TB
machine and fitting the 756 GiB one, and it is less work besides — one pass over
the class against 164 probes per configuration.

The scan fill is far simpler than `cover`'s counter fill, for one reason:
setting a bit is **idempotent**. Each slot's 8 images are delivered
unconditionally, so neither of the two traps that make the counter version
delicate applies — a class stored at two slots writes the same bits twice, and a
configuration with a stabilizer receives an image more than once. There is no
multiplicity to compute and nothing to deduplicate. Keeping the probing builder
is what makes that checkable: the two reach the same boards by disjoint routes,
and the suite holds both against the direct probe at k <= 2, with k = 3 and k = 4
agreeing on estimate *and* pair count (which needs the arrays bit-identical, not
merely equal at the minimum).

Each table is also scoped to its own build, so a materialized region is released
before the search rather than standing next to the board array for its
duration.

One thing is deliberately *not* stored: the troll set. It is implicit in the
rank, and a group's list is walked as combinations of the available squares, so
the overlap mask is the loop variable — it lives in the per-group buffer and
never in the per-configuration array.

### The calibration says it is conservative

Aimed at 5 or 6 trolls the same machinery lands in a class `cover` knows
exactly, so the bias is measured rather than argued:

| target | exact minimum | estimate | splits tried |
|--:|--:|--:|---|
| 2 | 114 | 114 | 1+1 |
| 3 | 89 | 89 | 1+2, 2+2∩1 |
| 4 | 64 | 64 | 1+3 |
| 5 | 45 | 45 | 2+3, 3+3∩1, 1+4 |
| 6 | **21** | **26** | 3+3, 2+4, 3+4∩1, 4+4∩2, 5+5∩4 |
| 7 | **0** | **4** | 6+6∩5 (3+4 says 12) |

Exact through k = 5 and **+5 at k = 6**, where every split agrees on 26 — which
is not the true optimum. That is the predicted failure mode and it lines up with
the `cover` finding above: the intersection reproduces packing exactly and is
blind to cooperation, and k = 6 is exactly where cooperation starts to matter.
Read a k = 7 estimate as an **upper bound in practice, biased high by at least
~5**, and treat a configuration with a small estimate as a candidate for a
targeted search rather than as an answer.

The target-7 row was written after the fact, and it is the strongest thing this
table says. The bias there is **+4**, against the +5 predicted from one class
down, and the true value is 0 — so the reading above was right on both counts:
the estimate was an upper bound, it was biased high by about five, and its
residue was small enough that the conjecture came out the way the bias
suggested. See *Settling k = 7 by search* for how the 0 was established. The
estimate's four surviving squares turn out to be three of the four deepest
squares on the board, which is the cooperation blindness in its purest form.

The splits agree on the score and **disagree on the winners**, which is worth
knowing before reading a candidate list:

| split at target 6 | splits at the minimum | distinct configurations |
|---|--:|--:|
| 3+3 | 44 | **2** |
| 2+4 | 37 | 5 |
| 3+4∩1 | 144 | 5 |
| 4+4∩2 | 228 | 5 |

The three shapes carrying a 4-troll part find the same 5; 3+3, whose halves are
both weak, finds only 2 of them. A 4-troll half hunts to DTC 21 where a 3-troll
half stops at 3, so **one strong half matters more than balance** — and no shape
dominates another, since going from 3+3 to 2+4 strengthens one part and weakens
the other. A configuration can therefore score 26 under a 2+4 cut and strictly
more under all ten of its 3+3 cuts, which is exactly what
`Te12 Tj12 Tc7 Th7 Tm7 Th3` does.

Why any of them win is visible in the part sizes: the winners sit exactly on the
inclusion-exclusion floor `|safe(A)| + |safe(B)| − 164`, at 118 + 72 for the 2+4
winner and 94 + 96 for the 3+3 one. Equality means the two halves' safe sets
**tile the board** — every square is safe in at most one half — so a
configuration wins when it admits a cut into complementary halves, and which
cuts exist depends on the shape.

Note also that the split counts overstate the candidates badly and must not be
read as configuration counts: one target configuration decomposes 42 ways under
6+6∩5, 140 under 4+4∩1, 210 under 5+5∩3.

**Part size does not move the floor at target 6 — and does move it a lot at
target 7.** The natural hope is that bigger parts do better, since a k ≤ 4 class
is a pure packing with no cooperation in it to contribute. At target 6 that is
false: 5+5∩4, whose halves are one troll short of the target and whose winners
sit near their own class optimum (46 and 52 safe against a minimum of 45),
returns the same 26 as 3+3 does. `cover`'s k = 6 optimum shows why — the 10
squares it hunts cooperatively are hunted by *neither* half under *any* split,
so every split scores them safe, and the 5+5∩4 search proves it by having scored
all 15 ways of cutting that optimum and still reporting 26 against its true 21.

**That did not extrapolate, and the k = 7 numbers are the correction.** 5+5∩4 → 6
and 6+6∩5 → 7 are the same shape, so the target-6 result was used to argue that
the 550 GiB of k = 6 bitboards would buy nothing over 3+4. It bought a factor of
three: 3+4 estimates k = 7 at **12**, 6+6∩5 at **4**. Whatever makes the
target-6 floor shape-independent is not a general property of the intersection,
and a same-shape proxy one class down is not evidence about the class above.
Prefer the finest split that fits the machine.

The errors can in principle go the other way too — B's trolls can block the
maneuver A would have hunted with, and they add hurl targets, so the dwarf may
convert into a drawn smaller class and survive a square the intersection calls
hunted. Nothing in the calibration shows that effect winning anywhere.

### Two performance results worth not re-deriving

- **Tiling the pair loop does not pay _where the B list is small_.** Holding 32
  A entries in L1 and streaming B once per tile measured **3% slower** on 3+3
  disjoint (24 threads: 35.2 s tiled against 34.3 s plain) — the access is
  sequential and the prefetcher covers it. That result does not generalize, and
  the note used to claim it did: 3+3's B list is 34.6 MB, while 3+4's is 1.36 GB
  and ran at 1.28e9 pairs/s against 1.9e9 for the small-list runs, which is
  bandwidth-bound. Tiling would likely pay there and in the group-parallel path.
  It is irrelevant to 6+6∩5, whose groups are 7.6 KB.
- **The single-group path needs an adaptive chunk.** With `shared = 0` there is
  one group, so the gang is split over the A list; at a fixed 4096 the
  13,366-entry list of a 2+4 split came to four chunks and twenty of
  twenty-four threads idled — 300.9 s for a third of 3+3's pairs, which took
  35 s. Sized against the thread count it is 54.4 s.

Times on 24 desktop threads: 3+3 35 s, 2+4 54 s, 4+4∩2 2 min 42 s, 3+4∩1
4 min 19 s, 5+5∩4 **16 min 59 s** — of which the search is only 1 min 40 s and
the rest is building 929 M bitboards. That build wants 20.8 GiB of boards next
to 10.9 GiB of materialized values on a 31 GiB desktop, so it swapped (1.76 M
major faults, 27.1 GiB peak RSS) and cost ~3x what it should; it stayed at 99%
user and 0% iowait throughout, because the evicted pages are the written-once
board entries nothing reads again until the search.

At k = 7, 3+4 is 2.6e12 pairs and measured **36 min** here. 4+4∩1 is 1.0e13 and
was abandoned at ~5 h — three times the rate its pair count predicts, because
the group-parallel path gives every thread its *own* 32 MiB list, so 24 threads
pull 768 MB of distinct streams at once. (3+3, which the rate was calibrated on,
shares one 34.6 MB list across the gang.) 6+6∩5 is only ~3e12 pairs after the
canonical cut and its groups are 7.6 KB, so that pathology cannot arise; about
ten minutes on 128 threads, and its real cost is the bitboard build.

Progress reporting has to be printed by whichever thread crosses the mark, in
both paths, and got this wrong twice. In the group-parallel path,
`tid == 0 && d % step == 0` is silent, because `d` is the gang's shared counter
and thread 0 sees only its own scattered 1/nt of the values. In the
single-group path the per-group line cannot fire at all, since there is one
group — that left the 36-minute 3+4 run without a single line of output; it
reports over the A list instead.

### The k = 7 estimate

| split | estimate | splits at it | distinct configurations | where |
|---|--:|--:|--:|---|
| 3+4 disjoint | 12 | 28 | 18 | 36 min, 24 threads |
| 6+6∩5 | **4** | 6 | **3** | 48 min build + 48 min search, 128 threads |

**4 is the number to reason from**, and against the +5 bias measured at target 6
it did not leave much room above zero. It was the right call: the true value is
0 and all three of the candidates below cover the board, which `prove` settled
directly (*Settling k = 7 by search*). The bias for this shape at this target
could not be measured at the time — there was no exact k = 7 to compare against
— and turned out to be +4.

The two searches also disagree about the shape of the answer. 3+4 spreads across
18 near-equivalent configurations, several sharing the safe set
`e14 k14 d3 e3 k3 l3 e2 k2 f1 g1 i1 j1` and differing by one troll. 6+6∩5 finds
3, each from exactly one of its 21 part pairs — a sharp optimum, and only **two
structural families**, since candidates 1 and 2 are the same configuration up to
the main diagonal with one troll moved one square.

### The three k = 7 candidates

`candidate <dir> <troll...>` rebuilds an estimate from the n parts of size n−1 by
probing directly, and labels every denied square with the shortest DTC any part
achieves on it. All three reproduce exactly — 4 safe squares each, the squares
the search named. In a common frame:

| # | configuration | safe | DTC 1 | longer | max | conversions |
|--:|---|---|--:|--:|--:|--:|
| 1 | `Th13 Tl11 Tc9 Tg8 Tl6 Td4 Ti3` | e14 k14 o10 f1 | 142 | 11 | 21 | 0 |
| 2 | `Th13 Tl11 Tb9 Tg8 Tl6 Td4 Ti3` | e14 k14 o10 f1 | 141 | 12 | 21 | 0 |
| 3 | `Tk13 Td12 Th9 Tm8 Tc7 Tf4 Tk3` | g12 n11 i6 n5 | 139 | 14 | 23 | 7 double-digit |

(2 is the mirror of the search's second candidate, `Tg14 Tl12 Th9 Tc8 Tm7 Te4
Tj4`, brought into 1's frame.)

**All three cover the board**, and none of their "safe" squares is safe — see
*Settling k = 7 by search*. The three observations below were written while the
question was open, and they are kept because each of them turned out to point
the right way: the deep pockets were the real content of these configurations,
the absence of conversions is why the k = 6 table is never consulted in the
proofs, and the waiting move is the mechanism that makes the trolls' win
possible at all.

- **~92% of the denied board falls in one ply.** These are packings with a few
  deep pockets, and every pocket sits directly against a surviving square.
- **Not one conversion anywhere**, on denied or safe squares. All four open
  squares of candidate 1 are value −23 = M in both parts: pure perpetual draw.
  With seven trolls the dwarf never wins material, so this is clean pursuit and
  evasion with no material subtlety.
- **1 and 2 differ by a single troll step, b9 ↔ c9, and have identical safe
  sets** — the only difference in the whole map is e11 going from DTC 1 to 9.
  That is a **waiting move**: the trolls can shuffle indefinitely and hand the
  move back without conceding a square. It matters because the canonical way
  trolls lose a caging fight in this family is zugzwang against *them* — the
  k = 4 corner-enclosure witnesses, where four trolls must vacate and concede a
  hurl. A spare tempo defeats that whole mechanism.

## Settling k = 7 by search

`combine` narrowed the coverage question to three candidate configurations and
then ran out of road: the intersection is blind to cooperation, and the four
squares it called safe at candidate 1 were precisely the ones where cooperation
would have to happen. `prove <dir> <troll...>` answers it directly, and the
answer is that **seven trolls do cover the board**.

The instrument is a proof-number search rather than a solve. Nothing is folded,
indexed, or enumerated over the class — the state is one position at a time, so
the cost is the search tree instead of the ~17 TiB the class would need. Fix the
k troll squares, put the dwarf on each of the other 164 − k squares in turn, and
prove *the trolls force a capture with at most N plies played in this class*.
Two things about that formulation:

- N is a search device, not part of the claim. A forced capture has some finite
  depth, so raising N finds it, and the smallest N that proves a square is
  exactly its DTC — the same "plies to the next capture" the tables store, since
  a dwarf's hurl is a capture too. That is what makes the cross-check against
  k ≤ 6 an equality rather than a one-sided comparison.
- the bound counts only plies **inside** this class. A hurl leaves it, landing in
  a (k−1)-troll position the tables answer exactly, so a hurl is a *leaf resolved
  by one probe* and not a subtree. Depth accounting never crosses a class
  boundary, and the tables carry all of the material reasoning.

PNS fits because the tree is enormously lopsided. At a dwarf node nearly every
move walks into a capture and dies one ply later, so the effective branching on
the AND side is only the few moves that do not. The k = 4 record line is the
extreme case: the dwarf shuttles between two squares because its other forty
moves all lose at once.

The search is **one-sided by construction** and this is the property to keep in
mind when reading any output from it. It can only ever prove that the trolls
win; a square it fails on is not shown safe, because survival is infinite play
and has no terminal to bottom out on. That is fine for the question it was
pointed at, which asserts the trolls win everywhere.

### The result

`prove tables Th13 Tl11 Tc9 Tg8 Tl6 Td4 Ti3` — combine's candidate 1 — proves
**all 157 squares** in 3.74 M nodes and 2.2 s on 12 threads at N = 15. The depth
map costs 367 M nodes and 3 min 35 s, and pins **all 157 exactly**:

```
plies to the forced capture
       a   b   c   d   e   f   g   h   i   j   k   l   m   n   o
15                         1   1   1   1   1
14                    11   1   1   1   1   1  13
13                 9   9   1   1   T   1   1   1   1
12             9   7   9   1   1   1   1   1   1   1   1
11         1   1   1   1   1   1   1   1   1   1   T   1   1
10     1   1   1   1   1   1   1   1   1   1   1   1   1   1  11
 9     1   1   T   1   1   1   1   1   1   1   1   1   1   1   7
 8     1   1   1   1   1   1   T   #   1   1   1   1   1   1   7
 7     1   1   1   1   1   1   1   1   1   1   1   1   1   1   7
 6     3   1   1   1   1   1   1   1   1   1   1   T   1   1   7
 5         1   1   1   1   1   1   1   1   1   1   1   1   1
 4             1   T   1   1   1   1   1   1   1   1   1
 3                 1   1   1   1   1   T   1   1   3
 2                     1   1   1   1   1   1   1
 1                         5   1   1   1   1
```

Depth histogram `1:142  3:2  5:1  7:5  9:4  11:2  13:1`, so the deepest forced
capture in the configuration is **13 plies**.

Like the tables, the proof file is **a function of the question alone**: roots
are independent and each is searched by one thread, so `prove` writes a
byte-identical tree whatever the thread count (checked at 1, 4 and 12). All three of
`combine`'s candidates cover, each verified in full: candidate 2
(`Th13 Tl11 Tb9 Tg8 Tl6 Td4 Ti3`) at N ≤ 17 in 14.4 M nodes, candidate 3
(`Tk13 Td12 Th9 Tm8 Tc7 Tf4 Tk3`) at N ≤ 17 in 30.8 M.

Two things in that map are worth reading twice. **The four squares `combine`
called safe are e14, k14, o10 and f1 — at depths 11, 13, 11 and 5.** Three of
the four are the three deepest squares on the board, which is the estimate's
blind spot showing up exactly where the calibration said it would: the
intersection reproduces packing and misses cooperation, and cooperation is what
long forced lines are made of. And **the run makes zero table probes**, as does
every other configuration tried: no hurl is ever reached, so this result does
not rest on the tablebases at all — only on the move generator.

### Why the answer is believable

An affirmative answer to a standing conjecture, from a fresh search, is exactly
the result that is usually a bug. Four independent things hold it up.

- **The falsification test.** The same search at the same N = 15, pointed at the
  k = 6 `cover` optimum whose 21 safe squares are known exactly. It proved 129
  squares — **every one of them genuinely hunted according to the table, and not
  one of the 21 safe squares among them.** A search that over-proves would have
  produced a safe square here, and this is the test that would have caught it.
- **Depth equality at k ≤ 4.** Sweeping from N = 1, the smallest proving N equals
  the table's DTC on every square of the classes that have one. `prove` runs the
  cross-check automatically whenever `<dir>` holds a solved table for the class
  being searched, and exits nonzero on disagreement.
- **`provecheck <dir> <tree>`,** which re-verifies a proof tree with no part of
  the search involved — the same split as solver-versus-`verify`, since a PNS
  bookkeeping bug cannot be caught by the PNS. Everything goes through
  `generate_moves`/`apply_move` and a fresh probe. At a troll node one move is
  required (the trolls owe only a strategy); at a dwarf node **every legal reply
  must be either listed or shown to lose at once**, which is the load-bearing
  check, because a wrong proof is precisely one that forgot a dwarf reply.
  Negative-tested: a dropped reply, a dropped root, a near-miss troll move and a
  non-capturing move tagged `capture` are all rejected.
- **The proofs are small and readable.** The whole k = 7 result is **3.0 kB**:
  233 move lines over 15 trees. The DTC-3 wins are a single move each, and the
  DTC-7 win at o9 is seven lines one can follow by eye.

### Two loop bounds are worth more than the engine

Both of these are about *which* N to search, not how, and together they are the
difference between "DTC 21 is unreachable" and a 2.2-second run.

- **Odd N only.** From a troll-to-move root a troll capture always lands on an
  odd ply, and only a hurl can end on an even one — so even levels cannot
  succeed, and failing is far dearer than succeeding. Measured on the first
  configuration tried: levels 1–5 cost 359 k nodes, level 6 cost **4,433 k**,
  and the level-7 proof that followed cost 292 k. The even levels were **89% of
  all nodes**, and level 6 alone ran 15x the proof it preceded. Skipping them
  is exact, not a heuristic: a proof within an even N is a proof within N + 1,
  so the odd sweep loses no completeness.
- **Start high; do not sweep up.** This one was measured the wrong way round
  first. A proof at a *deeper* N is **cheaper**, not dearer, because the search
  no longer has to find the tightest line — proving one square cost 292 k nodes
  at N = 7 and 99 k at N = 15. Sweeping 1→7 cost 558 k. So a run that only wants
  "do the trolls win" sets `THUD_PROVE_MINN` equal to `MAXN` and skips the whole
  exponential ladder of failed levels underneath every proof.

What is *not* needed, which is the pleasant surprise: the k = 6 subset oracle.
The plan was to probe the seven 6-troll subsets at each troll node and expand
only the move their tables recommend — sound, since restricting the winner's
choices cannot make a proof wrong, but it needs the 550 GiB `combine` array
precomputed to be affordable at all (7 live probes a node is 70 µs against a
current per-node cost near 0.9 µs). The two loop bounds made it unnecessary.

### Two searches, one for each direction

PNS proves and a depth-first walk refutes, and the split is not a tuning
choice — it follows from what the two directions cost.

A **proof** is narrow: at a troll node one move suffices, and at a dwarf node
almost every reply walks into a capture, so best-first search finds a thin deep
tree quickly. A **refutation** is exhaustive: it has to survive *every* troll
move at *every* troll node, and no ordering and no proof number can cut that.
That asymmetry is the whole cost model — refutations grow ~56–65x per two
plies while proofs stay flat or get cheaper with slack.

PNS is best-first, so its tree stays resident at 36 B a node, and on a
refutation that is fatal rather than merely expensive: refuting `e14` at N = 9
was **OOM-killed at 150 M nodes and 10.4 GB**. The value being searched is one
bit, though, so an alpha-beta over it is a **zero-window search by
construction** — no window is left to narrow and it degenerates to a plain
AND/OR depth-first walk with immediate cutoffs. Nothing is given up on the
refutation side, since the work was exhaustive anyway, and the memory model
changes completely: O(depth) state, so memory becomes the size of a
transposition table rather than a budget that kills the run.

The numbers are decisive. The same `e14` refutation the tree search could not
survive **finishes in 32 s and 27.9 M nodes**. The k = 4 record, where PNS burnt
its whole 60 M budget failing to refute 19, comes back **exactly 21 — the
table's DTC — in 4 min 9 s over 567 M nodes at 2.4 GB resident**, and that
2.4 GB is the table, not the search. All three of the depths that had been left
as bounds are now exact, and `o10` in particular fell from `15~` to 11, so the
bound had been loose by four.

One ordering detail is worth more than it looks: the troll node scans its
**whole** move list for a capture before recursing into any quiet move. Checking
inline as the loop walks the moves means a capture sitting late in generation
order is found only after the quiet moves ahead of it have had their subtrees
searched — work underneath a node that was already won. The answer is the same
either way; the cost is not. Fixing it took the k = 4 record's refutation from
2.0 G nodes to 567 M (3.5x) and the whole k = 7 depth map from 702 M to 386 M,
and it removed every hurl the search had appeared to reach.

`refute()` is the fallback the descent reaches for when PNS reports BUDGET, and
`THUD_PROVE_TT` sizes its table (per thread; it is the only memory the refuter
spends). One consequence to keep in mind: the refuter can settle a depth PNS
cannot build a tree for, so the dumped proof for such a square is taken at the
looser depth PNS *can* prove. That is still a proof, and `provecheck` checks
validity rather than minimality.

#### The table is keyed on the position, not on (position, depth)

"The trolls capture within d" is **monotone in d** — a strategy winning within
d also wins within d+1 — so for each position there is a single threshold D,
its DTC, with the value true exactly for d >= D. Two bytes bracket it:

```
max_no_win  <  D  <=  min_win
```

A lookup at depth d answers WIN when `d >= min_win`, NOT-WIN when
`d <= max_no_win`, and "search it" in between. So refuting at 3 says nothing
about 5: it closes the band from below only, and a query at 5 falls in the
unknown band and gets searched. Keying on (position, depth) would be both
larger and weaker — an entry per depth, and having proved the win within 7 it
still could not answer 9, which here follows immediately.

Two things this rests on, neither incidental: the value is a **pure function of
(board, side, d)**, true because depth is bounded rather than repetition
detected, which is also exactly why graph-history interaction cannot arise; and
**hurl leaves carry no depth**, since the k-1 table states the eventual outcome
rather than a distance, so monotonicity is not disturbed at the class boundary.

The key itself is an `EndgameIndex` rank, not a Zobrist hash. Ranking a piece
list costs more than an incremental XOR, but it is a **bijection** onto
[0, 2*C(164,k)*(164-k)) — 1.75e14 at k = 7 — so storing the rank next to the
entry makes a slot match exact. Key collisions do not exist, and nothing about
the refuter's correctness has to be argued probabilistically. (`SymIndex` would
fold eight positions onto one entry, since the value is D4 invariant, and is a
standing upgrade — but it canonicalizes by ranking all eight transforms, which
is 8x the work on the hot path.)

#### The tree holds only what it has to

A dwarf reply the trolls take at once is a **proved** child, and at an AND node
a proved child contributes 0 to the pn sum and INF to the dn min — nothing at
all. So it is never stored. PNS is memory-bound, so this is the change that
buys headroom rather than speed, and it makes the resident tree mirror the
emitted one exactly: the same replies are dropped in both, and re-derived in
both.

It costs no extra work. The child's own `evaluate()` was going to generate the
trolls' moves and scan them for a capture anyway; `troll_can_capture_1d`
answers the same question off the piece list, without a move vector at all.
That is also the prefilter one would otherwise write by hand — it tests for a
troll within Chebyshev distance 2 for a step capture and two adjacent trolls
for a shove, then consults the board only for emptiness, so it catches both the
blocked-diagonal case and the shove-from-further-away case that a plain 5x5 box
scan would get wrong in opposite directions. It is validated against
`generate_moves` in the suite.

Measured on the memory-bound case, `o10` at depth 11: **130.6 M nodes and
4.86 GB to 96.9 M and 3.67 GB**, and 108.9 s to 53.1 s. The time gain outruns
the node gain because the piece-list test replaces a full move generation for
the majority of dwarf children.

One consequence is worth knowing and was measured rather than guessed. A dropped
reply never becomes a node, but it still counts in the **mobility seed**, since
`evaluate` sets an unexpanded dwarf node's `pn` to its total move count before
anything is dropped — so that seed now overstates the node's difficulty by the
10–40x of replies that die at once. Flattening it to `pn = 1` is a large win
where the proof is tight and deep (`o10` at depth 11: **96.9 M nodes and 52.6 s
to 9.3 M and 18.0 s**) and a loss where it is loose and shallow (the N = 15
coverage run: 3.74 M nodes in 2.21 s becomes 3.23 M in **3.70 s**, and the proof
grows from 257 lines to 335). The flat seed always visits fewer nodes and pays
about twice as much per node, because `select` rescans every child on the way
down and `update` on the way up, so a differently shaped tree costs differently
even at the same count. The depth map — which is what writes the artifact —
comes out at 367 M nodes and a 233-line proof against 236 M and 243 lines, so
the seed stays as it is.

The other thing to watch is the depth. A dropped reply is still a dwarf move at
ply+1 answered by a capture at ply+2, so it sets a floor that no node records;
`proof_depth` adds it back from a flag on the parent. Getting this wrong would
under-report by two plies, and the k <= 6 cross-check would fail rather than
quietly lie, but it would be wrong.

What is left of the constant-factor item: `quiet_moves_1d` into a stack buffer
in place of the remaining `generate_moves` calls, and the make/unmake that a
depth-first walk allows instead of rebuilding a 225-byte `Board` per node.

### The depth map, built downward

`THUD_PROVE_DTC=1` produces the k = 7 equivalent of a class's DTC map **without
the class**. Sweeping N upward would pay for a failed level under every proof,
so the descent runs the other way: prove the square once at the deepest N
allowed, then walk the bound down. Each step down is nearly free, because a
proof within N is equally a proof within *its own tree's* depth — so the bound
tightens without searching anything, and a square the trolls take at once
collapses to 1 on the first shot however deep the search was allowed to go.

Only the single failure that finally stops the descent is expensive, and that
failure is exactly what turns an upper bound into an exact depth. Squares whose
confirming disproof busts the node cap keep their bound and are printed with a
trailing `~`. The k = 4 record shows both halves of this cleanly: from N = 25
the descent reached **21 — the table's exact DTC — for free**, and then spent
its whole 60 M budget failing to refute 19, so it is reported as `21~`.

The descent steps by **two**, and never searches the even level in between.
That omission was worth more than everything else in the descent put together:
at the four depth-9 squares of candidate 1 the odd refutation costs 17.3 M
nodes and completes, while the even level above it had not finished in 100 M
and was the sole reason those squares were reported as bounds. It is also very
nearly free of risk. A capture on an even ply is a dwarf hurl, and for the
trolls to *force* one, every legal dwarf move at that node has to be a hurl —
the dwarf boxed in on all eight sides with no empty neighbour to slide to.
Then the trolls have no capture either, since there is no empty square next to
the dwarf to land on. No such position turns up in any configuration examined,
and if one ever did the depth printed would be one too **high**, never too low,
so nothing about coverage depends on it.

### Only the non-trivial part is written down

The file carries the skeleton where the trolls must play a **quiet** move, and
nothing else. Two omissions do the work, and neither is a matter of trust:

- a dwarf reply the trolls answer by capturing at once is not listed;
- a root square the trolls take in one ply gets no tree at all — 142 of the 157
  at candidate 1.

`provecheck` enumerates the legal moves itself, and anything it does not find
listed it must **show** to lose immediately: a reply that neither appears nor
falls to a capture fails the check, and so does a square with no tree and no
immediate capture. Omission is a claim the checker discharges, not a gap.
Hurls stay listed, since they are refuted by a table probe rather than by a
capture and so are not re-derivable under that rule. In practice the case never
comes up, for the reason the next paragraph gives, so this is a contract for
arbitrary input rather than a line the artifact ever contains.

**No search here has ever reached a hurl.** Every run over every configuration
tried reports zero table probes, and there is an argument for why. A dwarf on
move beside a troll needs the trolls to have no capture, and a troll captures by
**landing** beside the dwarf rather than by standing there — so every empty
square next to the dwarf has to be out of reach of every troll. The extreme form
is a dwarf **boxed in**, all eight neighbours troll, Void or Thudstone, which is
the k = 4 corner-enclosure witness: 13 legal troll moves, none capturing, and a
dwarf whose every move is a hurl.

That position exists but **cannot be entered**. A quiet troll move cannot
complete the box, because landing beside the dwarf is a capture and therefore
not quiet; and the dwarf cannot move into one, because it arrives along a line
and the square it came from is a neighbour of its destination, left empty behind
it. So a boxed dwarf can only ever be *set up* as a root, never reached — which
is also why the even-depth case the descent skips cannot arise in play, a
stronger statement than the one made there.

This was briefly believed to be otherwise, on the strength of a k = 4 run
reporting 13.3 M probes. Those were an artifact of the move-ordering defect
noted above: the refuter was searching under troll nodes that were already won,
and the hurls lived in positions correct play never visits. With captures
checked first the same run probes zero times.

It is worth 29x: **89,057 bytes to 3,042**, 5,619 move lines to 233. The
verification does not shrink with it — both forms check the same **2,764**
terminal facts, because every omission is re-derived. A k = 3 DTC-3 win that
took 143 lines to state now reads in full as

```
config Ti14 Tc12 Tf12
root f15 depth 3
0 T i14 h13
```

(The tree sizes quoted in *Depth-minimal is not proof-minimal* below are in the
older full form, and are a comparison between trees rather than a file size.)

#### Depth-minimal is not proof-minimal

The refuter can also emit a proof tree, walking a warm table so each node costs
a probe rather than a search. It exists as a **fallback** -- it guarantees a
tree for a square PNS cannot build one for, which is what keeps every square in
the artifact independently checkable -- and deliberately not as a size
candidate, because the obvious hope for it does not survive measurement.

The hope was that emitting at the exact depth would give a smaller proof than
PNS's looser one. On `o10`, whose exact depth is 11 and whose committed tree
is at 15:

| tree | depth | move lines |
|---|--:|--:|
| PNS | 15 | **995** |
| PNS | 11 | 1529 |
| refuter | 11 | 3559 |

Both gaps have reasons. Size against allowed depth is **U-shaped** --
11:1529, 13:not proved in 60 M, 15:**995**, 17:1155, 19:1293, 21:1371 -- because
a tight budget forces the trolls into the *fastest* win rather than the most
*forcing* one, leaving the dwarf more surviving replies at every node, while a
loose budget lets the chosen line wander and adds dwarf nodes, each of which
multiplies. The optimum sits a little above the true depth. And the refuter is
a decision procedure, not a proof optimiser: it takes the first move that
works, whereas a proof number is literally an estimate of how many leaves are
left to prove, so PNS is optimising very nearly the right quantity.

So `prove` keeps PNS's tree whenever there is one, and the depth printed in the
map is the exact depth while the depth in the tree file is the one the proof
was built at. `provecheck` checks validity, not minimality, so the two need not
agree.

## Status and non-goals

The family is computed as far as it is going to be and every class is verified
in full. **k = 7 is out of reach on memory alone**: ~2.9 × 10¹³ folded
positions, 23x k = 6, needing a ~17 TiB anonymous working set. Storage is not
the problem (a few hundred GB, no dtc region) and neither is compute (~25x an
8 h 35 min run, about nine days) — there is simply no machine.

**The k = 7 question is closed, and the answer is yes.** Seven trolls are the
critical number: they cover the whole board, six do not. The minimum safe-square
count falls 164 → 139 → 114 → 89 → 64 → 45 → 21 → **0**, and the last step is
the whole of what was left. It was settled without the class, by `prove` — a
proof-number search over one position at a time, whose output is a proof tree
that `provecheck` re-verifies through the spec move generator. Three
configurations are known to cover; the depth map for one of them is in
*Settling k = 7 by search*, and `prove_7.txt` holds the run.

Two things about that, both cheap to state and easy to over-read:

- it is a statement about **placements**, the same one `cover` and `combine`
  make: fix seven troll squares, trolls to move, and no square is left for the
  dwarf. It is *not* a statement about the k = 7 class as a whole, most of which
  is still drawn — a class that no longer needs solving is not a class that has
  been solved.
- the search is one-sided. It proves the trolls win and can never prove the
  dwarf survives, which cost nothing here only because every square resolved.

"**How many** seven-troll configurations cover" looks like the question left
over, and is not one. From any placement the trolls can walk to a configuration
already known to cover and finish there, so **every** seven-troll configuration
covers and exhibiting one settles all of them. The walk must concede no hurl on
the way — six trolls provably do not cover, so losing one loses the guarantee —
which is a remark rather than a difficulty: the trolls choose their own moves,
and a dwarf that comes to them is a dwarf that gets captured.

Nothing is planned on `prove`. What was open when its section was first written
— three depths standing as upper bounds — closed with the depth-first refuter,
and every square now has an exact one. The measurements behind the choices that
remain are recorded there rather than acted on: the mobility seed, which is
worth 10x on a tight deep proof and costs more than that on a shallow one; the
two tree formats; and the constant factors still on the table, which nothing
needs.

One efficiency idea is recorded so the analysis need not be redone, though
nothing waits on it: the **swept frontier** of each propagation phase could be
held compressed (the other frontier takes scattered mark bits and cannot),
taking the working set from 5 bits per position to 4 — roughly 144 GiB off the
k = 6 peak — for about a minute of zstd-1. It would have to be done in all
three propagation phases, since they sit within 9 GiB of each other and
compressing one just makes the next the peak. Two traps: free the swept
generation's compressed buffer *before* compressing the newly marked one, or
the transition holds more than it saves; and the payoff is set by the densest
generation rather than the average, so measure per-generation mark density
first, at k = 5 rather than k = 6. `val` and its shadow are three of the five
bits and are scattered-access, so ~20% is this idea's ceiling.
