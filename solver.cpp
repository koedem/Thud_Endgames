#include "solver.h"

#include <algorithm>
#include <limits>

#include "board.h"
#include "index.h"
#include "moves.h"

namespace thud {

namespace {
constexpr int NEG_INF = std::numeric_limits<int>::min();
constexpr int POS_INF = std::numeric_limits<int>::max();
} // namespace

Table solve_endgame(int k, const Table* prev) {
    EndgameIndex idx(k);
    const std::uint64_t S    = idx.size();
    const std::uint64_t half = idx.per_side();
    const int           M    = 1 - 4 * k; // no-progress margin for this class

    Table out{k, std::vector<int16_t>(S, static_cast<int16_t>(M))};

    if (k == 0) {                          // (1,0): a lone dwarf, margin +1
        std::fill(out.value.begin(), out.value.end(), static_cast<int16_t>(1));
        return out;
    }

    EndgameIndex prev_idx(k - 1);

    // CSR adjacency over quiet (in-class) moves, plus a per-position resolving
    // value: for a dwarf, the best score from hurling a troll (-> table k-1);
    // for a troll, -4k if it has a move capturing the dwarf (-> class (0,k)).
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
                if (m.n_captures > 0) // hurl captured a troll -> class (1,k-1)
                    best = std::max(best, int(prev->value[prev_idx.rank(nb, Side::Troll)]));
                else
                    succ.push_back(static_cast<std::uint32_t>(idx.rank(nb, Side::Troll)));
            }
            resolve[p] = best; // NEG_INF if no hurl available
        } else {
            bool can_capture = false;
            for (const Move& m : moves) {
                if (m.n_captures > 0) {       // captures the dwarf -> (0,k) = -4k
                    can_capture = true;
                } else {
                    const Board nb = apply_move(b, m, Side::Troll);
                    succ.push_back(static_cast<std::uint32_t>(idx.rank(nb, Side::Dwarf)));
                }
            }
            resolve[p] = can_capture ? -4 * k : NEG_INF;
        }
    }
    off[S] = succ.size();

    // Value iteration from M to the fixed point (in-place / Gauss-Seidel).
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::uint64_t p = 0; p < S; ++p) {
            int best;
            if (p < half) { // dwarf to move: maximize
                best = resolve[p];
                for (std::uint64_t e = off[p]; e < off[p + 1]; ++e)
                    best = std::max(best, int(out.value[succ[e]]));
                if (best == NEG_INF) best = M; // no moves at all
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
