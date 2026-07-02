#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "board.h"
#include "index.h"   // geometry helpers (square_index) + MAX_K
#include "moves.h"

namespace thud {

// DTC sentinel: no capture occurs under optimal play (a drawn shuffle).
constexpr std::uint16_t DTC_INF = 0xFFFF;

// A solved tablebase for "1 dwarf vs k trolls":
//  - value[code]: optimal score margin (dwarf POV)
//  - dtc[code]:   plies to the next capture under optimal, value-preserving
//                 play (the side it favours minimizes, the other maximizes);
//                 DTC_INF when value == the no-progress margin M.
struct Table {
    int                       k = 0;
    std::vector<int16_t>      value;
    std::vector<std::uint16_t> dtc;
};

// Solve class (1 dwarf, k trolls) over the given Index type (EndgameIndex or
// SymIndex). `prev` must be the solved (k-1) table for the same Index, or
// nullptr when k == 0.
//
// Value iteration from the no-progress margin M = 1-4k, applying scored
// minimax (dwarf maximizes, troll minimizes) over quiet moves plus resolving
// captures (troll-takes-dwarf -> -4k; dwarf-hurls-troll -> table k-1).
template <class Index>
Table solve_endgame(int k, const Table* prev) {
    Index               idx(k);
    const std::uint64_t S    = idx.size();
    const std::uint64_t half = idx.per_side();
    const int           M    = 1 - 4 * k;

    Table out{k, std::vector<int16_t>(S, static_cast<int16_t>(M))};
    if (k == 0) { // lone dwarf: value +1 everywhere, no captures ever
        std::fill(out.value.begin(), out.value.end(), static_cast<int16_t>(1));
        out.dtc.assign(S, DTC_INF);
        return out;
    }

    Index     prev_idx(k - 1);
    constexpr int NEG_INF = std::numeric_limits<int>::min();
    constexpr int POS_INF = std::numeric_limits<int>::max();

    // CSR adjacency over quiet (in-class) moves + per-position resolving value.
    std::vector<std::uint64_t> off(S + 1, 0);
    std::vector<std::uint32_t> succ;
    std::vector<int>           resolve(S, NEG_INF);
    succ.reserve(S * 6);

    for (std::uint64_t p = 0; p < S; ++p) {
        auto [b, stm] = idx.unrank(p);
        off[p] = succ.size();
        const std::vector<Move> moves = generate_moves(b, stm);

        if (stm == Side::Dwarf) {
            int best = NEG_INF;
            for (const Move& m : moves) {
                const Board nb = apply_move(b, m, Side::Dwarf);
                if (m.n_captures > 0)
                    best = std::max(best, int(prev->value[prev_idx.rank(nb, Side::Troll)]));
                else
                    succ.push_back(static_cast<std::uint32_t>(idx.rank(nb, Side::Troll)));
            }
            resolve[p] = best;
        } else {
            bool can_capture = false;
            for (const Move& m : moves) {
                if (m.n_captures > 0)
                    can_capture = true;
                else
                    succ.push_back(static_cast<std::uint32_t>(
                        idx.rank(apply_move(b, m, Side::Troll), Side::Dwarf)));
            }
            resolve[p] = can_capture ? -4 * k : NEG_INF;
        }
    }
    off[S] = succ.size();

    bool changed = true;
    while (changed) {
        changed = false;
        for (std::uint64_t p = 0; p < S; ++p) {
            int best;
            if (p < half) { // dwarf to move: maximize
                best = resolve[p];
                for (std::uint64_t e = off[p]; e < off[p + 1]; ++e)
                    best = std::max(best, int(out.value[succ[e]]));
                if (best == NEG_INF) best = M;
            } else {        // troll to move: minimize
                best = (resolve[p] == NEG_INF) ? POS_INF : resolve[p];
                for (std::uint64_t e = off[p]; e < off[p + 1]; ++e)
                    best = std::min(best, int(out.value[succ[e]]));
                if (best == POS_INF) best = M;
            }
            if (best != out.value[p]) {
                out.value[p] = static_cast<int16_t>(best);
                changed = true;
            }
        }
    }

    // Second retrograde: distance to the next capture along optimal lines.
    // Converter (the side the capture favours) minimizes; defender maximizes;
    // both only over value-preserving moves. Iterate from DTC_INF downward.
    out.dtc.assign(S, DTC_INF);
    bool d_changed = true;
    while (d_changed) {
        d_changed = false;
        for (std::uint64_t p = 0; p < S; ++p) {
            const int v = out.value[p];
            if (v == M) continue; // drawn shuffle -> DTC_INF

            const bool dwarf_to_move = (p < half);
            const bool troll_converts = (v < M);
            const bool converter =
                dwarf_to_move ? !troll_converts : troll_converts;

            std::uint32_t best;
            if (converter) {
                best = (resolve[p] == v) ? 1u : DTC_INF; // capture this move
                for (std::uint64_t e = off[p]; e < off[p + 1]; ++e)
                    if (out.value[succ[e]] == v) {
                        const std::uint16_t cq = out.dtc[succ[e]];
                        if (cq != DTC_INF) best = std::min(best, std::uint32_t(cq) + 1u);
                    }
            } else { // defender: maximize delay over value-preserving moves
                std::uint32_t mx = (resolve[p] == v) ? 1u : 0u;
                bool all_known = true;
                for (std::uint64_t e = off[p]; e < off[p + 1]; ++e)
                    if (out.value[succ[e]] == v) {
                        const std::uint16_t cq = out.dtc[succ[e]];
                        if (cq == DTC_INF) { all_known = false; break; }
                        mx = std::max(mx, std::uint32_t(cq) + 1u);
                    }
                best = (all_known && mx > 0) ? mx : DTC_INF;
            }
            if (best >= DTC_INF) best = DTC_INF;
            if (static_cast<std::uint16_t>(best) < out.dtc[p]) {
                out.dtc[p] = static_cast<std::uint16_t>(best);
                d_changed = true;
            }
        }
    }
    return out;
}

// Graph-free retrograde solver: identical result to solve_endgame, but never
// materializes the forward successor graph. Instead it regenerates a position's
// forward moves on demand and propagates changes backwards through quiet
// predecessors (generate_unmoves). This removes the CSR memory ceiling that
// makes k>=4 infeasible for solve_endgame.
//
// Captures are handled exactly as before: a per-position `resolve` value (best
// immediate capture) folded into the minimax. Only quiet, in-class edges are
// followed backwards, which is why the quiet-only un-move generator suffices.
template <class Index>
Table solve_endgame_retro(int k, const Table* prev) {
    Index               idx(k);
    const std::uint64_t S    = idx.size();
    const std::uint64_t half = idx.per_side();
    const int           M    = 1 - 4 * k;

    Table out{k, std::vector<int16_t>(S, static_cast<int16_t>(M))};
    if (k == 0) {
        std::fill(out.value.begin(), out.value.end(), static_cast<int16_t>(1));
        out.dtc.assign(S, DTC_INF);
        return out;
    }

    Index             prev_idx(k - 1);
    constexpr int     NEG_INF = std::numeric_limits<int>::min();
    constexpr int     POS_INF = std::numeric_limits<int>::max();
    constexpr int16_t NO_CAP  = std::numeric_limits<int16_t>::min();

    // Per-position value of the best immediate capture (NO_CAP if none).
    std::vector<int16_t> resolve(S, NO_CAP);

    std::vector<std::uint64_t> stack;        // worklist of changed positions
    std::vector<std::uint8_t>  inq(S, 0);
    auto push = [&](std::uint64_t q) { if (!inq[q]) { inq[q] = 1; stack.push_back(q); } };

    // Optional phase timing (THUD_TIMING=1) to see where the work actually is.
    const bool timing = std::getenv("THUD_TIMING") != nullptr;
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto report = [&](const char* phase, std::chrono::steady_clock::time_point a) {
        if (timing)
            std::fprintf(stderr, "  [retro k=%d] %-12s %6lld ms\n", k, phase,
                         (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                             now() - a).count());
    };
    auto t_phase = now();

    // Pass 1: resolve[] + seed the worklist with capture-grounded values.
    // With all quiet successors still at M, the initial minimax reduces to a
    // comparison of resolve[] against M.
    for (std::uint64_t p = 0; p < S; ++p) {
        auto [b, stm] = idx.unrank(p);
        const std::vector<Move> moves = generate_moves(b, stm);
        if (stm == Side::Dwarf) {
            int best = NEG_INF;
            for (const Move& m : moves)
                if (m.n_captures > 0)
                    best = std::max(best, int(prev->value[prev_idx.rank(
                                              apply_move(b, m, Side::Dwarf), Side::Troll)]));
            if (best != NEG_INF) {
                resolve[p] = static_cast<int16_t>(best);
                if (best > M) { out.value[p] = resolve[p]; push(p); }
            }
        } else {
            for (const Move& m : moves)
                if (m.n_captures > 0) { resolve[p] = static_cast<int16_t>(-4 * k); break; }
            if (resolve[p] != NO_CAP) { out.value[p] = resolve[p]; push(p); } // -4k < M
        }
    }
    report("pass1", t_phase);

    // Operation counters (gated by THUD_TIMING) to locate the hotspot.
    std::uint64_t c_pops = 0, c_recompute = 0, c_succ_rank = 0, c_min_update = 0,
                  c_decr = 0;

    // Counting method: for each dwarf (maximizing) node q, nsupport[q] holds the
    // number of DISTINCT quiet-successor codes currently at value[q]. When a
    // successor drops off the max that costs O(1) (a decrement) instead of a
    // rescan; only when the count reaches 0 -- and resolve[] does not hold the
    // value -- must q actually be rescanned. Counts are created lazily, on the
    // first supporter drop (NSUP_UNKNOWN until then). Distinct codes, not moves:
    // symmetry folding can map several children of one canonical board to one
    // code, which pops (and thus decrements) only once.
    constexpr std::uint8_t NSUP_UNKNOWN = 0xFF; // > max quiet dwarf mobility
    std::vector<std::uint8_t> nsupport(half, NSUP_UNKNOWN);

    // lastv[c - half]: the value of troll-to-move node c as of its last pop,
    // i.e. the value its predecessors have last been told about. Dwarf rescans
    // read lastv (not value[]) so counts stay consistent with the pop-time
    // decrements: every lastv drop is broadcast with its old value in hand.
    // Pending queue entries close any lastv/value gap when they pop.
    std::vector<int16_t> lastv(half, static_cast<int16_t>(M));

    // Rescan a dwarf (maximizing) node: value = max(resolve, quiet successors),
    // counting the distinct successor codes at that max. Successors are ranked
    // directly from compact piece-indices (rank_pieces) rather than building a
    // board per move and re-scanning it -- a quiet move only shifts one piece.
    std::array<int, MAX_K>        trolls_buf{};
    std::array<std::uint64_t, 64> at_max{}; // >= max quiet dwarf mobility (~56)
    auto rescan_dwarf = [&](std::uint64_t q) {
        ++c_recompute;
        auto [b, stm] = idx.unrank(q); // stm == Side::Dwarf
        int dwarf_si = 0, tc = 0;
        for (Square s = 0; s < NUM_CELLS; ++s) {
            const Cell c = b.at(s);
            if (c == Cell::Troll)      trolls_buf[tc++] = square_index(s);
            else if (c == Cell::Dwarf) dwarf_si = square_index(s);
        }
        int best = NEG_INF, n_at = 0;
        for (const Move& m : generate_moves(b, Side::Dwarf))
            if (m.n_captures == 0) {
                ++c_succ_rank;
                const std::uint64_t c = idx.rank_pieces(
                    square_index(m.to), trolls_buf.data(), tc, Side::Troll);
                const int v = int(lastv[c - half]);
                if (v > best) { best = v; n_at = 1; at_max[0] = c; }
                else if (v == best) {
                    bool seen = false;
                    for (int j = 0; j < n_at; ++j) if (at_max[j] == c) { seen = true; break; }
                    if (!seen) at_max[n_at++] = c;
                }
            }
        if (resolve[q] != NO_CAP && int(resolve[q]) > best) { best = int(resolve[q]); n_at = 0; }
        if (best == NEG_INF) best = M; // no moves at all
        nsupport[q] = static_cast<std::uint8_t>(n_at);
        if (best != int(out.value[q])) { out.value[q] = static_cast<int16_t>(best); push(q); }
    };

    // Pass 2: propagate. All values are monotonically non-increasing here.
    // A troll (minimizing) predecessor needs no recompute: its new value is
    // min(old, value[p]). A dwarf (maximizing) predecessor is only affected
    // when the successor drops off its max (old == value[q]), and even then a
    // decrement usually suffices; rescans happen only on support depletion.
    t_phase = now();
    while (!stack.empty()) {
        const std::uint64_t p = stack.back();
        stack.pop_back();
        inq[p] = 0;
        ++c_pops;
        auto [b, stm] = idx.unrank(p);
        if (stm == Side::Dwarf) { // predecessors are troll (min) nodes
            const int vp = int(out.value[p]);
            for (const Board& qb : generate_unmoves(b, Side::Troll)) {
                const std::uint64_t q = idx.rank(qb, Side::Troll);
                ++c_min_update;
                if (vp < int(out.value[q])) { out.value[q] = static_cast<int16_t>(vp); push(q); }
            }
        } else { // p troll-to-move: publish to lastv, notify dwarf (max) preds
            const int old = int(lastv[p - half]);
            lastv[p - half] = out.value[p];
            for (const Board& qb : generate_unmoves(b, Side::Dwarf)) {
                const std::uint64_t q = idx.rank(qb, Side::Dwarf);
                if (int(out.value[q]) != old) continue; // p was not a top supporter
                const std::uint8_t c = nsupport[q];
                if (c == NSUP_UNKNOWN) { rescan_dwarf(q); continue; } // lazy init
                if (c == 0) continue; // depleted before; resolve[] holds the value
                nsupport[q] = c - 1;
                ++c_decr;
                if (c == 1) { // support depleted: value must drop, unless resolve holds it
                    if (resolve[q] != NO_CAP && int(resolve[q]) == int(out.value[q])) continue;
                    rescan_dwarf(q);
                }
            }
        }
    }

    report("pass2", t_phase);
    if (timing)
        std::fprintf(stderr,
                     "  [retro k=%d] pass2 ops: pops=%llu recompute=%llu succ_rank=%llu min_upd=%llu decr=%llu\n",
                     k, (unsigned long long)c_pops, (unsigned long long)c_recompute,
                     (unsigned long long)c_succ_rank, (unsigned long long)c_min_update,
                     (unsigned long long)c_decr);

    // ---- DTC: distance to the next capture along optimal lines ----
    out.dtc.assign(S, DTC_INF);
    auto recompute_dtc = [&](std::uint64_t q) -> std::uint16_t {
        const int v = out.value[q];
        if (v == M) return DTC_INF;
        auto [b, stm] = idx.unrank(q);
        int dwarf_si = 0, tc = 0;
        for (Square s = 0; s < NUM_CELLS; ++s) {
            const Cell c = b.at(s);
            if (c == Cell::Troll)      trolls_buf[tc++] = square_index(s);
            else if (c == Cell::Dwarf) dwarf_si = square_index(s);
        }
        // Code of the quiet child after move m (ranked from piece-indices).
        auto child_code = [&](const Move& m) -> std::uint64_t {
            if (stm == Side::Dwarf)
                return idx.rank_pieces(square_index(m.to), trolls_buf.data(), tc, Side::Troll);
            const int fr = square_index(m.from), to = square_index(m.to);
            for (int j = 0; j < tc; ++j) if (trolls_buf[j] == fr) { trolls_buf[j] = to; break; }
            const std::uint64_t c = idx.rank_pieces(dwarf_si, trolls_buf.data(), tc, Side::Dwarf);
            for (int j = 0; j < tc; ++j) if (trolls_buf[j] == to) { trolls_buf[j] = fr; break; }
            return c;
        };

        const bool dwarf_to_move = (q < half);
        const bool troll_converts = (v < M);
        const bool converter = dwarf_to_move ? !troll_converts : troll_converts;
        const bool cap_optimal = (resolve[q] != NO_CAP && int(resolve[q]) == v);
        const std::vector<Move> moves = generate_moves(b, stm);

        if (converter) { // minimize distance to the capture
            std::uint32_t best = cap_optimal ? 1u : DTC_INF;
            for (const Move& m : moves)
                if (m.n_captures == 0) {
                    const std::uint64_t c = child_code(m);
                    if (out.value[c] == v && out.dtc[c] != DTC_INF)
                        best = std::min(best, std::uint32_t(out.dtc[c]) + 1u);
                }
            return static_cast<std::uint16_t>(std::min<std::uint32_t>(best, DTC_INF));
        }
        std::uint32_t mx = cap_optimal ? 1u : 0u; // defender: maximize delay
        for (const Move& m : moves)
            if (m.n_captures == 0) {
                const std::uint64_t c = child_code(m);
                if (out.value[c] == v) {
                    if (out.dtc[c] == DTC_INF) return DTC_INF; // can hold forever
                    mx = std::max(mx, std::uint32_t(out.dtc[c]) + 1u);
                }
            }
        return (mx > 0) ? static_cast<std::uint16_t>(mx) : DTC_INF;
    };

    t_phase = now();
    std::fill(inq.begin(), inq.end(), 0);
    stack.clear();
    for (std::uint64_t p = 0; p < S; ++p) {
        const std::uint16_t d = recompute_dtc(p);
        if (d != DTC_INF) { out.dtc[p] = d; push(p); }
    }
    report("dtc-init", t_phase);
    t_phase = now();
    while (!stack.empty()) {
        const std::uint64_t p = stack.back();
        stack.pop_back();
        inq[p] = 0;
        auto [b, stm] = idx.unrank(p);
        const Side mover = other(stm);
        for (const Board& qb : generate_unmoves(b, mover)) {
            const std::uint64_t q = idx.rank(qb, mover);
            const std::uint16_t nd = recompute_dtc(q);
            if (nd != out.dtc[q]) { out.dtc[q] = nd; push(q); }
        }
    }
    report("dtc-prop", t_phase);
    return out;
}

} // namespace thud

#endif // THUD_SOLVER_H
