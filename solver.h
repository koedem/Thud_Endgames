#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "board.h"
#include "moves.h"
#include "parallel.h"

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
    const unsigned             NT = thread_count();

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
    // comparison of resolve[] against M. This is per-position independent, so it
    // runs in parallel: each worker writes only its own slots and accumulates
    // seeds into a thread-local frontier; the frontiers are merged afterwards.
    {
        std::vector<std::vector<std::uint64_t>> seeds(NT);
        parallel_for_blocks(S, NT, 8192,
            [&](unsigned t, std::uint64_t lo, std::uint64_t hi) {
                std::vector<std::uint64_t>& local = seeds[t];
                for (std::uint64_t p = lo; p < hi; ++p) {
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
                            if (best > M) { out.value[p] = resolve[p]; local.push_back(p); }
                        }
                    } else {
                        for (const Move& m : moves)
                            if (m.n_captures > 0) { resolve[p] = static_cast<int16_t>(-4 * k); break; }
                        if (resolve[p] != NO_CAP) { out.value[p] = resolve[p]; local.push_back(p); }
                    }
                }
            });
        std::uint64_t total = 0;
        for (const auto& v : seeds) total += v.size();
        stack.reserve(total);
        for (const auto& v : seeds) {
            for (std::uint64_t p : v) inq[p] = 1;
            stack.insert(stack.end(), v.begin(), v.end());
        }
    }

    report("pass1", t_phase);
    auto push = [&](std::uint64_t q) { if (!inq[q]) { inq[q] = 1; stack.push_back(q); } };

    // Recompute a position's value from current neighbours (regenerating moves).
    auto recompute_value = [&](std::uint64_t q) -> int {
        auto [b, stm] = idx.unrank(q);
        const std::vector<Move> moves = generate_moves(b, stm);
        if (stm == Side::Dwarf) {
            int best = (resolve[q] == NO_CAP) ? NEG_INF : int(resolve[q]);
            for (const Move& m : moves)
                if (m.n_captures == 0)
                    best = std::max(best, int(out.value[idx.rank(
                                       apply_move(b, m, Side::Dwarf), Side::Troll)]));
            return best == NEG_INF ? M : best;
        }
        int best = (resolve[q] == NO_CAP) ? POS_INF : int(resolve[q]);
        for (const Move& m : moves)
            if (m.n_captures == 0)
                best = std::min(best, int(out.value[idx.rank(
                                   apply_move(b, m, Side::Troll), Side::Dwarf)]));
        return best == POS_INF ? M : best;
    };

    // Pass 2: propagate. A position is re-evaluated only when one of its quiet
    // successors changed; we reach those via the quiet predecessors of the node
    // that changed.
    t_phase = now();
    while (!stack.empty()) {
        const std::uint64_t p = stack.back();
        stack.pop_back();
        inq[p] = 0;
        auto [b, stm] = idx.unrank(p);
        const Side mover = other(stm); // the side that moved to reach p
        for (const Board& qb : generate_unmoves(b, mover)) {
            const std::uint64_t q = idx.rank(qb, mover);
            const int nv = recompute_value(q);
            if (nv != int(out.value[q])) { out.value[q] = static_cast<int16_t>(nv); push(q); }
        }
    }

    report("pass2", t_phase);

    // ---- DTC: distance to the next capture along optimal lines ----
    out.dtc.assign(S, DTC_INF);
    auto recompute_dtc = [&](std::uint64_t q) -> std::uint16_t {
        const int v = out.value[q];
        if (v == M) return DTC_INF;
        auto [b, stm] = idx.unrank(q);
        const bool dwarf_to_move = (q < half);
        const bool troll_converts = (v < M);
        const bool converter = dwarf_to_move ? !troll_converts : troll_converts;
        const bool cap_optimal = (resolve[q] != NO_CAP && int(resolve[q]) == v);
        const std::vector<Move> moves = generate_moves(b, stm);

        if (converter) { // minimize distance to the capture
            std::uint32_t best = cap_optimal ? 1u : DTC_INF;
            for (const Move& m : moves)
                if (m.n_captures == 0) {
                    const std::uint64_t c = idx.rank(apply_move(b, m, stm), other(stm));
                    if (out.value[c] == v && out.dtc[c] != DTC_INF)
                        best = std::min(best, std::uint32_t(out.dtc[c]) + 1u);
                }
            return static_cast<std::uint16_t>(std::min<std::uint32_t>(best, DTC_INF));
        }
        std::uint32_t mx = cap_optimal ? 1u : 0u; // defender: maximize delay
        for (const Move& m : moves)
            if (m.n_captures == 0) {
                const std::uint64_t c = idx.rank(apply_move(b, m, stm), other(stm));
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
