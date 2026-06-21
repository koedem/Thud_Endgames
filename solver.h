#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "board.h"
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

} // namespace thud

#endif // THUD_SOLVER_H
