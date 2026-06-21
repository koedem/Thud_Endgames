#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "board.h"
#include "moves.h"

namespace thud {

// A solved tablebase for "1 dwarf vs k trolls": value[code] is the optimal
// score margin (dwarf POV), indexed by the chosen Index type at this k.
struct Table {
    int                  k = 0;
    std::vector<int16_t> value;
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
    if (k == 0) {
        std::fill(out.value.begin(), out.value.end(), static_cast<int16_t>(1));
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
    return out;
}

} // namespace thud

#endif // THUD_SOLVER_H
