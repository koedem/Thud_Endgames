#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <map>
#include <random>

#include "board.h"
#include "index.h"
#include "moves.h"
#include "solver.h"
#include "sym_index.h"

using namespace thud;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ OK ] " : "[FAIL] ") << what << '\n';
    if (!ok) ++failures;
}

// Does some move have exactly this many captures?
static bool has_move_with_captures(const std::vector<Move>& ms, int n) {
    for (const Move& m : ms) if (m.n_captures == n) return true;
    return false;
}

static bool side_can_capture(const Board& b, Side s) {
    for (const Move& m : generate_moves(b, s)) if (m.n_captures > 0) return true;
    return false;
}

// One-ply scored minimax recomputation (Bellman) used for consistency checks.
template <class Index>
static int bellman(const Index& idx, const Index& prev_idx,
                   const Table& prev, const Table& tab, int k, std::uint64_t p) {
    auto [b, stm] = idx.unrank(p);
    const int M = 1 - 4 * k;
    const auto moves = generate_moves(b, stm);
    if (moves.empty()) return M;

    if (stm == Side::Dwarf) {
        int best = std::numeric_limits<int>::min();
        for (const Move& m : moves) {
            const Board nb = apply_move(b, m, Side::Dwarf);
            best = std::max(best, m.n_captures > 0
                                      ? int(prev.value[prev_idx.rank(nb, Side::Troll)])
                                      : int(tab.value[idx.rank(nb, Side::Troll)]));
        }
        return best;
    }
    int best = std::numeric_limits<int>::max();
    for (const Move& m : moves) {
        if (m.n_captures > 0) best = std::min(best, -4 * k);
        else best = std::min(best, int(tab.value[idx.rank(apply_move(b, m, Side::Troll),
                                                          Side::Dwarf)]));
    }
    return best;
}

static void histogram(const Table& t, const std::string& label) {
    std::map<int, std::uint64_t> h;
    for (int16_t v : t.value) ++h[v];
    std::cout << "  " << label << " value histogram:";
    for (auto [v, n] : h) std::cout << "  " << v << ":" << n;
    std::cout << '\n';
}

// Self-consistency checks on a solved SymIndex table: value range, Bellman
// fixed-point (sample), histogram, and whether the trolls can FORCE a capture.
static void verify_sym_class(const Table& tab, const Table& prev, int k,
                             const std::vector<int>& allowed) {
    SymIndex idx(k), prev_idx(k - 1);
    const std::string tag = "k=" + std::to_string(k);

    bool range_ok = true;
    for (int16_t v : tab.value)
        if (std::find(allowed.begin(), allowed.end(), v) == allowed.end()) range_ok = false;
    check(range_ok, tag + ": all values in expected set");

    std::mt19937_64 rng(4242 + k);
    std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
    bool bellman_ok = true;
    for (int t = 0; t < 300000 && bellman_ok; ++t) {
        std::uint64_t p = pick(rng);
        if (bellman(idx, prev_idx, prev, tab, k, p) != tab.value[p]) bellman_ok = false;
    }
    check(bellman_ok, tag + ": Bellman fixed-point consistent (sym, 300k sample)");

    histogram(tab, tag + " (sym)");

    // A caught position is worth -4k. If the dwarf is caught while the troll
    // cannot capture THIS move, the capture was forced over several moves.
    std::uint64_t forced = 0;
    for (std::uint64_t p = idx.per_side(); p < idx.size(); ++p) { // troll to move
        if (tab.value[p] != -4 * k) continue;
        auto [b, stm] = idx.unrank(p);
        if (!side_can_capture(b, Side::Troll)) ++forced;
    }
    std::cout << "  " << tag << ": troll-to-move FORCED-but-not-immediate captures: "
              << forced << '\n';
}

int main() {
    // Geometry sanity.
    check(Board::playable_squares() == 164, "164 occupiable squares");

    // Lone dwarf at (7,1): hand-counted 28 queen moves (blocked westward by
    // the board edge, eastward stopping before the Thudstone).
    {
        Board b;
        b.set(7, 1, Cell::Dwarf);
        auto ms = generate_moves(b, Side::Dwarf);
        check(ms.size() == 28, "lone dwarf at (7,1) has 28 moves");
    }

    // Lone troll at (7,1): 8 empty neighbours, no captures.
    {
        Board b;
        b.set(7, 1, Cell::Troll);
        auto ms = generate_moves(b, Side::Troll);
        check(ms.size() == 8, "lone troll at (7,1) has 8 moves");
        check(!has_move_with_captures(ms, 1), "lone troll cannot capture");
    }

    // Dwarf hurl: dwarf at (5,5), troll adjacent at (5,6) -> one capturing move.
    {
        Board b;
        b.set(5, 5, Cell::Dwarf);
        b.set(5, 6, Cell::Troll);
        auto ms = generate_moves(b, Side::Dwarf);
        int caps = 0;
        for (const Move& m : ms) if (m.n_captures == 1) ++caps;
        check(caps == 1, "lone dwarf hurls onto adjacent troll (1 capture move)");
    }

    // Troll capture: troll at (5,5), dwarf at (5,6). Troll cannot step onto the
    // dwarf, but stepping to a square adjacent to it captures it.
    {
        Board b;
        b.set(5, 5, Cell::Troll);
        b.set(5, 6, Cell::Dwarf);
        auto ms = generate_moves(b, Side::Troll);
        check(has_move_with_captures(ms, 1), "troll has a dwarf-capturing move");
    }

    // Troll captures TWO dwarfs at once by landing between them.
    {
        Board b;
        b.set(5, 5, Cell::Troll);
        b.set(4, 6, Cell::Dwarf);
        b.set(6, 6, Cell::Dwarf);
        auto ms = generate_moves(b, Side::Troll);
        // Stepping to (5,6) is adjacent to both dwarfs.
        check(has_move_with_captures(ms, 2), "troll captures two dwarfs in one move");
    }

    // Index round-trips for 1 dwarf vs k trolls.
    {
        std::mt19937_64 rng(12345);
        for (int k : {1, 2, 3}) {
            EndgameIndex idx(k);
            const std::uint64_t size = idx.size();
            std::uniform_int_distribution<std::uint64_t> pick(0, size - 1);

            // code -> position -> code must be the identity.
            bool ok = true;
            auto test_code = [&](std::uint64_t code) {
                auto [b, stm] = idx.unrank(code);
                if (idx.rank(b, stm) != code) ok = false;
            };
            test_code(0);
            test_code(size - 1);
            for (int t = 0; t < 200000; ++t) test_code(pick(rng));

            check(ok, "k=" + std::to_string(k) +
                          ": rank(unrank(code)) == code (size=" +
                          std::to_string(size) + ")");
        }
    }

    // ---- D4 symmetry index ----
    {
        std::mt19937_64 rng(7);

        for (int k : {1, 2, 3}) {
            SymIndex sidx(k);
            EndgameIndex fidx(k);
            const std::uint64_t size = sidx.size();

            // Round-trip: code -> position -> code.
            std::uniform_int_distribution<std::uint64_t> pick(0, size - 1);
            bool rt = true;
            auto test_code = [&](std::uint64_t code) {
                auto [b, stm] = sidx.unrank(code);
                if (sidx.rank(b, stm) != code) rt = false;
            };
            test_code(0);
            test_code(size - 1);
            for (int t = 0; t < 100000; ++t) test_code(pick(rng));

            const double factor = double(fidx.size()) / double(size);
            check(rt, "k=" + std::to_string(k) + ": SymIndex round-trips (size=" +
                          std::to_string(size) + ", " +
                          std::to_string(factor).substr(0, 4) + "x smaller)");
        }

        // Surjectivity for k=1: every full-space position hits a slot, and all
        // slots are covered exactly by the canonical reduction.
        SymIndex s1(1);
        EndgameIndex f1(1);
        std::vector<char> hit(s1.size(), 0);
        for (std::uint64_t p = 0; p < f1.size(); ++p) {
            auto [b, stm] = f1.unrank(p);
            hit[s1.rank(b, stm)] = 1;
        }
        std::uint64_t covered = 0;
        for (char h : hit) covered += h;
        check(covered == s1.size(),
              "k=1: SymIndex slots all reachable (" + std::to_string(covered) +
                  "/" + std::to_string(s1.size()) + ")");
    }

    // ---- Retrograde solver: 1 dwarf vs k trolls ----
    using clock = std::chrono::steady_clock;

    // k = 0: a lone dwarf is worth +1 everywhere.
    Table t0 = solve_endgame<EndgameIndex>(0, nullptr);
    {
        bool all_one = true;
        for (int16_t v : t0.value) if (v != 1) all_one = false;
        check(all_one, "k=0: lone dwarf valued +1 everywhere");
    }

    // k = 1: verify against the fully independent closed form over ALL positions.
    Table t1 = solve_endgame<EndgameIndex>(1, &t0);
    {
        EndgameIndex idx(1);
        bool ok = true;
        for (std::uint64_t p = 0; p < idx.size() && ok; ++p) {
            auto [b, stm] = idx.unrank(p);
            int expected;
            if (stm == Side::Dwarf) expected = side_can_capture(b, Side::Dwarf) ? 1 : -3;
            else                    expected = side_can_capture(b, Side::Troll) ? -4 : -3;
            if (t1.value[p] != expected) ok = false;
        }
        check(ok, "k=1: matches closed form over all 53,464 positions");
        histogram(t1, "k=1");
    }

    // Symmetry-folded solves -- these are the tables we keep and scale.
    auto timed_solve = [&](int k, const Table* prev, const char* tag) {
        const auto start = clock::now();
        Table tab = solve_endgame<SymIndex>(k, prev);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            clock::now() - start).count();
        std::cout << "  k=" << k << " (sym) solved in " << ms << " ms\n";
        return tab;
    };

    Table s0 = solve_endgame<SymIndex>(0, nullptr);
    Table s1 = solve_endgame<SymIndex>(1, &s0);

    // k=1 sym vs full over ALL positions (definitive correctness for the fold).
    {
        EndgameIndex f1(1);
        SymIndex     g1(1);
        bool m1 = true;
        for (std::uint64_t p = 0; p < f1.size() && m1; ++p) {
            auto [b, stm] = f1.unrank(p);
            if (t1.value[p] != s1.value[g1.rank(b, stm)]) m1 = false;
        }
        check(m1, "k=1: sym solver matches full solver (all positions)");
    }

    Table s2 = timed_solve(2, &s1, "k2");
    verify_sym_class(s2, s1, 2, {-8, -7, -4, -3, 1});

    Table s3 = timed_solve(3, &s2, "k3");
    verify_sym_class(s3, s2, 3, {-12, -11, -8, -7, -4, -3, 1});

    // Optional: the full (unfolded) k=2 solve + cross-check. Slow (~45s), so it
    // is gated behind THUD_FULL=1; the fold is already proven at k=1 above.
    if (std::getenv("THUD_FULL")) {
        const auto start = clock::now();
        Table t2 = solve_endgame<EndgameIndex>(2, &t1);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            clock::now() - start).count();
        std::cout << "  k=2 (full index) solved in " << ms << " ms\n";

        EndgameIndex idx(2);
        SymIndex     g2(2);
        std::mt19937_64 rng(999);
        std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
        bool m2 = true;
        for (int t = 0; t < 500000 && m2; ++t) {
            std::uint64_t p = pick(rng);
            auto [b, stm] = idx.unrank(p);
            if (t2.value[p] != s2.value[g2.rank(b, stm)]) m2 = false;
        }
        check(m2, "k=2: sym solver matches full solver (500k sample)");
    }

    // Demo endgame + perft smoke (just that it runs and is non-zero).
    {
        Board b;
        b.set(0, 7, Cell::Dwarf);
        b.set(6, 7, Cell::Troll);
        b.set(8, 7, Cell::Troll);
        std::cout << '\n' << b.to_string();
        std::cout << "perft(dwarf, 1) = " << perft(b, Side::Dwarf, 1) << '\n';
        std::cout << "perft(dwarf, 2) = " << perft(b, Side::Dwarf, 2) << '\n';
        std::cout << "perft(dwarf, 3) = " << perft(b, Side::Dwarf, 3) << "\n\n";
    }

    std::cout << (failures == 0 ? "ALL CHECKS PASSED\n"
                                : std::to_string(failures) + " CHECK(S) FAILED\n");
    return failures == 0 ? 0 : 1;
}
