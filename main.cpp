#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "board.h"
#include "ctable.h"
#include "index.h"
#include "moves.h"
#include "solver.h"
#include "sym_index.h"
#include "tablebase.h"

using sclock = std::chrono::steady_clock;
static long ms_since(sclock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(sclock::now() - t).count();
}

using namespace thud;

static int failures = 0;

// Where the selftests may write table files ($TMPDIR overrides /tmp).
static std::string scratch_dir() {
    const char* t = std::getenv("TMPDIR");
    return t && *t ? t : "/tmp";
}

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
// Tab is anything with value[p]/dtc[p] access: an in-RAM Table or a TableMap.
template <class Index, class Tab>
static int bellman(const Index& idx, const Index& prev_idx,
                   const Tab& prev, const Tab& tab, int k, std::uint64_t p) {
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

template <class Tab>
static void histogram(const Tab& t, std::uint64_t n, const std::string& label) {
    std::map<int, std::uint64_t> h;
    for (std::uint64_t p = 0; p < n; ++p) ++h[t.value[p]];
    std::cout << "  " << label << " value histogram:";
    for (auto [v, cnt] : h) std::cout << "  " << v << ":" << cnt;
    std::cout << '\n';
}

// Recompute DTC at p from neighbours (independent of how it was stored).
template <class Index, class Tab>
static Dtc dtc_recompute(const Index& idx, const Index& prev_idx,
                         const Tab& prev, const Tab& tab, int k,
                         std::uint64_t p) {
    const int v = tab.value[p];
    const int M = 1 - 4 * k;
    if (v == M) return DTC_INF;

    const auto pos = idx.unrank(p);
    const Board b = pos.first;
    const Side stm = pos.second;
    const Side converter = (v < M) ? Side::Troll : Side::Dwarf;
    const auto moves = generate_moves(b, stm);

    auto yielded = [&](const Move& m) -> int {
        if (m.n_captures == 0)
            return tab.value[idx.rank(apply_move(b, m, stm), other(stm))];
        return (stm == Side::Dwarf)
                   ? int(prev.value[prev_idx.rank(apply_move(b, m, Side::Dwarf), Side::Troll)])
                   : -4 * k;
    };

    if (stm == converter) { // minimize distance to the capture
        std::uint32_t best = DTC_INF;
        for (const Move& m : moves) {
            if (yielded(m) != v) continue;
            if (m.n_captures > 0) { best = std::min<std::uint32_t>(best, 1u); continue; }
            const Dtc cq = tab.dtc[idx.rank(apply_move(b, m, stm), other(stm))];
            if (cq != DTC_INF) best = std::min(best, std::uint32_t(cq) + 1u);
        }
        return static_cast<Dtc>(best);
    }
    std::uint32_t mx = 0; // defender: maximize delay
    for (const Move& m : moves) {
        if (yielded(m) != v) continue;
        if (m.n_captures > 0) { mx = std::max<std::uint32_t>(mx, 1u); continue; }
        const std::uint16_t cq = tab.dtc[idx.rank(apply_move(b, m, stm), other(stm))];
        if (cq == DTC_INF) return DTC_INF;
        mx = std::max(mx, std::uint32_t(cq) + 1u);
    }
    return static_cast<Dtc>(mx == 0 ? DTC_INF : mx);
}

// Follow one optimal value-preserving line and confirm a capture lands at
// exactly DTC plies (behavioural check, independent of the DTC retrograde).
template <class Index, class Tab>
static bool dtc_simulate(const Index& idx, const Index& prev_idx,
                         const Tab& prev, const Tab& tab, int k,
                         std::uint64_t p) {
    const int M = 1 - 4 * k;
    const int v = tab.value[p];
    Dtc rem = tab.dtc[p];
    if (v == M) return rem == DTC_INF;
    if (rem == DTC_INF) return false;

    auto [b, stm] = idx.unrank(p);
    while (true) {
        const auto moves = generate_moves(b, stm);
        if (rem == 1) { // a value-optimal capture must be available now
            for (const Move& m : moves) {
                if (m.n_captures == 0) continue;
                const int yv = (stm == Side::Dwarf)
                    ? int(prev.value[prev_idx.rank(apply_move(b, m, Side::Dwarf), Side::Troll)])
                    : -4 * k;
                if (yv == v) return true;
            }
            return false;
        }
        bool moved = false;
        for (const Move& m : moves) { // step to a child with DTC == rem-1
            if (m.n_captures > 0) continue;
            const Board nb = apply_move(b, m, stm);
            const Side ns = other(stm);
            const std::uint64_t q = idx.rank(nb, ns);
            if (tab.value[q] == v && tab.dtc[q] == rem - 1) {
                b = nb; stm = ns; --rem; moved = true; break;
            }
        }
        if (!moved) return false;
    }
}

static void verify_dtc(const Table& tab, const Table& prev, int k) {
    SymIndex idx(k), prev_idx(k - 1);
    const int M = 1 - 4 * k;
    const std::string tag = "k=" + std::to_string(k);

    bool fin_ok = true;
    for (std::uint64_t p = 0; p < idx.size() && fin_ok; ++p)
        if ((tab.dtc[p] != DTC_INF) != (tab.value[p] != M)) fin_ok = false;
    check(fin_ok, tag + ": DTC finite iff value != M");

    // Full sweep: together with the full-sweep Bellman check this is the
    // correctness certificate for the solver (a Bellman-consistent table can
    // still be wrong -- draw cycles admit phantom fixpoints -- but not with a
    // capture-grounded DTC layering and behavioural playouts on top).
    bool rec_ok = true, sim_ok = true;
    for (std::uint64_t p = 0; p < idx.size() && (rec_ok || sim_ok); ++p) {
        if (rec_ok && dtc_recompute(idx, prev_idx, prev, tab, k, p) != tab.dtc[p]) rec_ok = false;
        if (sim_ok && !dtc_simulate(idx, prev_idx, prev, tab, k, p)) sim_ok = false;
    }
    check(rec_ok, tag + ": DTC recurrence consistent (sym, full sweep)");
    check(sim_ok, tag + ": DTC reaches a capture in exactly DTC plies (sym, full sweep)");

    std::map<int, std::uint64_t> h;
    int mx = 0;
    for (Dtc d : tab.dtc) if (d != DTC_INF) { ++h[d]; mx = std::max(mx, int(d)); }
    std::cout << "  " << tag << " DTC (finite) histogram:";
    for (auto [d, n] : h) std::cout << " " << d << ":" << n;
    std::cout << "\n  " << tag << " max DTC = " << mx << "\n";
}

// Self-consistency checks on a solved SymIndex table: value range, Bellman
// fixed-point (full sweep), histogram, and whether the trolls can FORCE a
// capture. Uses only spec code paths (generate_moves + board ranking).
static void verify_sym_class(const Table& tab, const Table& prev, int k,
                             const std::vector<int>& allowed) {
    SymIndex idx(k), prev_idx(k - 1);
    const std::string tag = "k=" + std::to_string(k);

    bool range_ok = true;
    for (Value v : tab.value)
        if (std::ranges::find(allowed, v) == allowed.end()) range_ok = false;
    check(range_ok, tag + ": all values in expected set");

    bool bellman_ok = true;
    for (std::uint64_t p = 0; p < idx.size() && bellman_ok; ++p)
        if (bellman(idx, prev_idx, prev, tab, k, p) != tab.value[p]) bellman_ok = false;
    check(bellman_ok, tag + ": Bellman fixed-point consistent (sym, full sweep)");

    histogram(tab, tab.value.size(), tag + " (sym)");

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

static int run_tests() {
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

    // ---- rank_pieces matches rank (both indices, incl. unsorted troll input) ----
    {
        std::mt19937_64 rng(2024);
        auto check_rp = [&](auto& idx, int kk, const char* tag) {
            std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
            bool ok = true;
            for (int t = 0; t < 100000 && ok; ++t) {
                auto [b, stm] = idx.unrank(pick(rng));
                std::array<int, 16> trolls{};
                int tc = 0, dwarf = -1;
                for (Square s = 0; s < NUM_CELLS; ++s) {
                    const Cell c = b.at(s);
                    if (c == Cell::Troll)      trolls[tc++] = square_index(s);
                    else if (c == Cell::Dwarf) dwarf = square_index(s);
                }
                std::shuffle(trolls.begin(), trolls.begin() + tc, rng); // exercise the sort
                if (idx.rank_pieces(dwarf, trolls.data(), tc, stm) != idx.rank(b, stm)) ok = false;
            }
            check(ok, "k=" + std::to_string(kk) + ": " + tag + " rank_pieces == rank (100k)");
        };
        for (int k : {1, 2, 3}) {
            EndgameIndex e(k); check_rp(e, k, "full");
            SymIndex     g(k); check_rp(g, k, "sym");
        }
    }

    // ---- rank_all returns exactly the class's slot codes ----
    // The slot set of a position class is {rank(g(B)) : g in D4}: one code for
    // a generic dwarf square, two (twins) when the dwarf is on a mirror axis.
    {
        std::mt19937_64 rng(31337);
        bool ok = true, saw_twin = false;
        for (int kk : {1, 2, 3}) {
            SymIndex idx(kk);
            std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
            for (int t = 0; t < 20000 && ok; ++t) {
                auto [b, stm] = idx.unrank(pick(rng));
                std::set<std::uint64_t> brute;
                for (int g = 0; g < 8; ++g) brute.insert(idx.rank(sym_transform(b, g), stm));
                std::uint64_t twin[2];
                const int n = idx.rank_all(b, stm, twin);
                std::set<std::uint64_t> got(twin, twin + n);
                if (got != brute) ok = false;
                if (n == 2) saw_twin = true;
            }
        }
        check(ok && saw_twin, "rank_all == {rank(g(B))} incl. axis twins (k=1..3, 20k each)");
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

    // ---- Un-move (predecessor) generator ----
    // generate_unmoves(b, mover) must return exactly the quiet predecessors of
    // b over `mover`'s moves: sound (each emitted board really has a quiet move
    // to b) and complete (every quiet move into b is emitted).
    {
        auto contains = [](const std::vector<Board>& v, const Board& b) {
            for (const Board& x : v) if (x == b) return true;
            return false;
        };
        auto check_unmoves = [&](const EndgameIndex& idx, std::uint64_t code,
                                 bool& sound, bool& complete) {
            auto [b, stm] = idx.unrank(code);
            for (Side mover : {Side::Dwarf, Side::Troll}) {
                // sound: each predecessor has a quiet forward move back to b.
                for (const Board& qb : generate_unmoves(b, mover)) {
                    bool ok = false;
                    for (const Move& m : generate_moves(qb, mover))
                        if (m.n_captures == 0 && apply_move(qb, m, mover) == b) { ok = true; break; }
                    if (!ok) sound = false;
                }
                // complete: every quiet move from b is reversible back to b.
                for (const Move& m : generate_moves(b, mover)) {
                    if (m.n_captures != 0) continue;
                    if (!contains(generate_unmoves(apply_move(b, m, mover), mover), b))
                        complete = false;
                }
            }
        };

        EndgameIndex i1(1);
        bool s1ok = true, c1ok = true;
        for (std::uint64_t p = 0; p < i1.size(); ++p) check_unmoves(i1, p, s1ok, c1ok);
        check(s1ok, "k=1: un-moves sound (all positions)");
        check(c1ok, "k=1: un-moves complete (all positions)");

        EndgameIndex i2(2);
        std::mt19937_64 rng(99);
        std::uniform_int_distribution<std::uint64_t> pick(0, i2.size() - 1);
        bool s2ok = true, c2ok = true;
        for (int t = 0; t < 100000; ++t) check_unmoves(i2, pick(rng), s2ok, c2ok);
        check(s2ok, "k=2: un-moves sound (100k sample)");
        check(c2ok, "k=2: un-moves complete (100k sample)");
    }

    // ---- 1-dwarf fast paths match the general generators ----
    {
        using FT = std::pair<Square, Square>;
        std::mt19937_64 rng(555);
        bool ok_m = true, ok_u = true, ok_c = true, ok_h = true;
        auto check_1d = [&](const Board& b, Side stm) {
            Square dwarf_sq = -1;
            std::array<Square, 16> tsq{};
            int tc = 0;
            for (Square s = 0; s < NUM_CELLS; ++s) {
                if (b.at(s) == Cell::Dwarf)      dwarf_sq = s;
                else if (b.at(s) == Cell::Troll) tsq[tc++] = s;
            }
            std::array<UnMove, MAX_UNMOVES> buf{};
            // quiet moves == quiet subset of generate_moves
            std::set<FT> ref, got;
            for (const Move& m : generate_moves(b, stm))
                if (m.n_captures == 0) ref.insert({m.from, m.to});
            int n = quiet_moves_1d(b, stm, dwarf_sq, tsq.data(), tc, buf.data());
            for (int i = 0; i < n; ++i) got.insert({buf[i].from, buf[i].to});
            if (got != ref) ok_m = false;
            // quiet un-moves == generate_unmoves deltas
            for (Side mover : {Side::Dwarf, Side::Troll}) {
                ref.clear(); got.clear();
                n = generate_unmoves(b, mover, buf.data());
                for (int i = 0; i < n; ++i) ref.insert({buf[i].from, buf[i].to});
                n = quiet_unmoves_1d(b, mover, dwarf_sq, tsq.data(), tc, buf.data());
                for (int i = 0; i < n; ++i) got.insert({buf[i].from, buf[i].to});
                if (got != ref) ok_u = false;
            }
            // troll capture existence; dwarf captures == adjacent trolls
            bool ref_cap = false;
            for (const Move& m : generate_moves(b, Side::Troll))
                if (m.n_captures > 0) { ref_cap = true; break; }
            if (troll_can_capture_1d(b, dwarf_sq, tsq.data(), tc) != ref_cap) ok_c = false;
            std::set<Square> hurls, adj;
            for (const Move& m : generate_moves(b, Side::Dwarf))
                if (m.n_captures > 0) hurls.insert(m.to);
            for (int j = 0; j < tc; ++j) {
                const int dr = row(tsq[j]) - row(dwarf_sq), dc = col(tsq[j]) - col(dwarf_sq);
                if (dr >= -1 && dr <= 1 && dc >= -1 && dc <= 1) adj.insert(tsq[j]);
            }
            if (hurls != adj) ok_h = false;
        };
        for (int kk : {1, 2, 3}) {
            SymIndex idx(kk);
            std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
            for (int t = 0; t < 20000; ++t) {
                auto [b, stm] = idx.unrank(pick(rng));
                check_1d(b, stm);
            }
        }
        // Handcrafted shove-capture positions (rare under random sampling):
        // three trolls in a row aimed one short of the dwarf's neighbourhood.
        {
            Board b; // trolls h8..? use g9,g10,g11 line pointing down at dwarf g6's neighbour g8? build explicitly
            b.set(sq(4, 6), Cell::Troll);  // g11
            b.set(sq(5, 6), Cell::Troll);  // g10
            b.set(sq(6, 6), Cell::Troll);  // g9  (lead), shove to g8/g7 possible
            b.set(sq(9, 6), Cell::Dwarf);  // g6: g7 = sq(8,6) adjacent, dist 2 from lead
            const std::array<Square, 3> line = {sq(4, 6), sq(5, 6), sq(6, 6)};
            check_1d(b, Side::Troll);
            if (!troll_can_capture_1d(b, sq(9, 6), line.data(), 3)) ok_c = false;
            Board b2; // same but line too short for the distance: single troll
            b2.set(sq(6, 6), Cell::Troll); // g9: step reaches g8 (not adjacent to g6)...
            b2.set(sq(9, 6), Cell::Dwarf); // g6; troll can step g8? g8 adjacent to g7 not g6 -> no capture
            check_1d(b2, Side::Troll);
            if (troll_can_capture_1d(b2, sq(9, 6), line.data(), 1)) ok_c = false;
        }
        check(ok_m, "1d quiet moves == general generator (k=1..3, 20k each)");
        check(ok_u, "1d quiet un-moves == general generator");
        check(ok_c, "1d troll-capture test == general generator (+shove cases)");
        check(ok_h, "1d dwarf hurls == adjacent trolls");
    }

    // ---- Retrograde solver: 1 dwarf vs k trolls ----
    // Correctness is anchored without a second solver: the k=1 closed form
    // (independent), the k=1 full-vs-sym fold comparison, and the full-sweep
    // verify trio (Bellman + DTC recurrence + behavioural playout) at k<=2,
    // all through spec code paths only.
    using clock = std::chrono::steady_clock;

    // k = 0: a lone dwarf is worth +1 everywhere.
    Table t0 = solve_endgame_retro<EndgameIndex>(0, ValueView{});
    {
        bool all_one = true;
        for (Value v : t0.value) if (v != 1) all_one = false;
        check(all_one, "k=0: lone dwarf valued +1 everywhere");
    }

    // k = 1: verify against the fully independent closed form over ALL positions.
    Table t1 = solve_endgame_retro<EndgameIndex>(1, ValueView(t0));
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
        histogram(t1, t1.value.size(), "k=1");
    }

    // Symmetry-folded solves -- these are the tables we keep and scale.
    auto timed_solve = [&](int k, const Table& prev) {
        const auto start = clock::now();
        Table tab = solve_endgame_retro<SymIndex>(k, ValueView(prev));
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            clock::now() - start).count();
        std::cout << "  k=" << k << " (sym) solved in " << ms << " ms\n";
        return tab;
    };

    Table s0 = solve_endgame_retro<SymIndex>(0, ValueView{});
    Table s1 = solve_endgame_retro<SymIndex>(1, ValueView(s0));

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

    Table s2 = timed_solve(2, s1);
    verify_sym_class(s2, s1, 2, {-8, -7, -4, -3, 1});

    verify_dtc(s1, s0, 1);
    verify_dtc(s2, s1, 2);

    // ---- File-backed output: the writer path (solve straight into a mapped
    // v4 table file, chaining prev through the previous file's packed value
    // region) must produce byte-for-byte what save_table writes. ----
    {
        const std::string dir = scratch_dir() + "/thud_tb_selftest";
        std::filesystem::create_directories(dir);
        auto file_bytes = [](const std::string& p) {
            std::ifstream f(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        // The emitting solve is the production path: it never builds either
        // dense array, so what it writes has to be checked against the in-RAM
        // solve that does. Both classes go through it, k=1 because it is the
        // first with any decided position at all.
        Table w0, w1;
        auto solve_to_ctb = [&](int k, ValueView prev) {
            return solve_endgame_retro<SymIndex>(
                k, prev,
                [&](const std::uint64_t* words, std::uint64_t,
                    const std::vector<std::uint64_t>& recs) {
                    write_ctable(ctable_path(dir, k), k, SymIndex(k).size(), words, recs);
                });
        };
        w0 = solve_to_ctb(0, ValueView{});
        std::vector<std::uint64_t> prev0; // v5 values reach the solver decompressed
        {
            TableMap pm(ctable_path(dir, 0));
            pm.decompress_values(prev0);
        }
        w1 = solve_to_ctb(1, ValueView(prev0.data(), 0));
        check(w0.value.empty() && w0.dtc.empty() &&
              w1.value.empty() && w1.dtc.empty(),
              "emitting solve keeps Table storage external");
        {
            TableMap c1(ctable_path(dir, 1));
            bool     same = c1.size() == s1.value.size();
            for (std::uint64_t p = 0; same && p < c1.size(); ++p)
                same = c1.value[p] == s1.value[p] && c1.dtc[p] == s1.dtc[p];
            check(same, "emitted .ctb decodes to the in-RAM solve (k=1)");
        }
        // Determinism: the records are sorted, so the file is a function of
        // the class alone -- not of how the gang happened to interleave.
        const std::string ref1 = file_bytes(ctable_path(dir, 1));
        solve_to_ctb(1, ValueView(prev0.data(), 0));
        check(!ref1.empty() && ref1 == file_bytes(ctable_path(dir, 1)),
              "re-solving writes a byte-identical .ctb (k=1)");
        save_table(s1, table_path(dir, 1));
        Table l1 = load_table(table_path(dir, 1));
        check(l1.value == s1.value && l1.dtc == s1.dtc,
              "v4 pack/unpack round-trips through load_table (k=1)");
    }

    // Optional: the full (unfolded) k=2 solve + fold cross-check at k=2.
    // Gated behind THUD_FULL=1; the fold is already proven at k=1 above.
    if (std::getenv("THUD_FULL")) {
        const auto start = clock::now();
        Table t2 = solve_endgame_retro<EndgameIndex>(2, ValueView(t1));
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

    // Persistence + probe round-trip.
    {
        const std::string dir = scratch_dir() + "/thud_tb_selftest";
        std::filesystem::create_directories(dir);
        save_table(s0, table_path(dir, 0));
        save_table(s1, table_path(dir, 1));
        save_table(s2, table_path(dir, 2));

        Tablebase tb;
        tb.load(dir, 2);
        bool map_ok = tb.table(2).size() == s2.value.size();
        for (std::uint64_t p = 0; map_ok && p < s2.value.size(); ++p)
            if (tb.table(2).value[p] != s2.value[p] ||
                tb.table(2).dtc[p] != s2.dtc[p]) map_ok = false;
        check(map_ok, "persistence: mapped k=2 table is identical (value+DTC)");

        SymIndex idx(2);
        std::mt19937_64 rng(5);
        std::uniform_int_distribution<std::uint64_t> pick(0, idx.size() - 1);
        bool probe_ok = true;
        for (int i = 0; i < 100000 && probe_ok; ++i) {
            std::uint64_t p = pick(rng);
            auto [b, stm] = idx.unrank(p);
            if (tb.probe(b, stm) != s2.value[p]) probe_ok = false;
        }
        check(probe_ok, "persistence: probe matches table (100k sample)");

        Board lone;
        lone.set(7, 2, Cell::Dwarf);
        check(tb.probe(lone, Side::Dwarf) == 1, "probe: lone dwarf = +1");
        Board caught;
        caught.set(6, 6, Cell::Troll);
        caught.set(8, 8, Cell::Troll);
        check(tb.probe(caught, Side::Troll) == -8, "probe: 0 dwarfs vs 2 trolls = -8");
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

// Solve classes k = 0..max_k on the folded index and write them to `dir`.
static int cmd_solve(int max_k, const std::string& dir) {
    std::filesystem::create_directories(dir);
    // Each class is compressed straight out of the finished solve: the writer
    // reads the working value array where it lies and takes the DTC records
    // the pass emitted, so nothing is copied and no dtc region exists at any
    // point. The previous class's values are read back through a read-only
    // mapping of its finished file (demand-paged, evictable), decompressed
    // once up front. THUD_REUSE=1 adopts a class that is already on disk
    // instead of solving it; off by default so a plain `solve` regenerates.
    const bool reuse = [] {
        const char* e = std::getenv("THUD_REUSE");
        return e && *e == '1';
    }();

    std::unique_ptr<TableMap>  prev_map;
    std::vector<std::uint64_t> prev_words; // only when the previous class is compressed
    ValueView                  prev_view;

    // A compressed previous class is decompressed once, up front, into the
    // same packed layout a v4 mapping would have handed over -- so the solve
    // itself runs at full speed and never touches a compressed block. Only the
    // value region is materialized (the solver never reads a previous class's
    // DTCs), which is a fraction of the v4 file it stands in for.
    auto adopt = [&](const std::string& path) {
        prev_map = std::make_unique<TableMap>(path);
        if (!prev_map->compressed()) {
            prev_words.clear();
            prev_words.shrink_to_fit();
            prev_view = prev_map->value_view();
            return;
        }
        const auto t = sclock::now();
        prev_map->decompress_values(prev_words);
        prev_view = ValueView(prev_words.data(), prev_map->k());
        std::cout << "  decompressed " << prev_words.size() * sizeof(std::uint64_t)
                  << " bytes of k=" << prev_map->k() << " values in " << ms_since(t)
                  << " ms\n";
    };

    for (int k = 0; k <= max_k; ++k) {
        const auto          start = sclock::now();
        const std::uint64_t S     = SymIndex(k).size();
        // Prefer the uncompressed file when both exist: it needs no
        // decompression pass and its pages are evictable page cache rather
        // than anonymous memory.
        const std::string have = std::filesystem::exists(table_path(dir, k))
                                     ? table_path(dir, k)
                                     : ctable_path(dir, k);
        if (reuse && std::filesystem::exists(have)) {
            adopt(have);
            if (prev_map->k() != k || prev_map->size() != S)
                throw std::runtime_error("existing table does not match k=" +
                                         std::to_string(k) + ": " + have);
            std::cout << "k=" << k << ": reusing " << have << '\n';
            continue;
        }
        CompressStats st;
        solve_endgame_retro<SymIndex>(
            k, k == 0 ? ValueView{} : prev_view,
            [&](const std::uint64_t* words, std::uint64_t,
                const std::vector<std::uint64_t>& recs) {
                st = write_ctable(ctable_path(dir, k), k, S, words, recs);
            });
        adopt(ctable_path(dir, k));
        std::cout << "k=" << k << ": " << S << " entries, " << ms_since(start)
                  << " ms -> " << ctable_path(dir, k) << " (" << st.out_bytes
                  << " bytes, " << st.exc_count << " dtc records, "
                  << st.ms << " ms to write)\n";
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Full-sweep verify checkpointing.
//
// A k=6 sweep is a multi-day run, so its progress is written out periodically
// and picked up again on the next start. Nothing about that makes the verify
// faster; it makes a reboot on day six cost minutes instead of six days.
//
// Progress is a WATERMARK over chunks, not the hand-out cursor: chunks are
// taken from an atomic and retire out of order, so the only thing safe to skip
// on resume is the longest completed prefix. At most one chunk per thread is
// ever in flight, so the out-of-order set holds at most `threads` entries.
//
// A checkpoint is only adopted if its stamp matches -- the table file (size and
// mtime) AND the verifier binary itself. The binary is in there deliberately:
// the verifier is the artifact being trusted, so a rebuilt one has to re-earn
// its result rather than inherit a prefix that some earlier code signed off on.
struct VerifyCkpt {
    std::uint64_t chunks     = 0; // completed prefix, in chunks of BLOCK
    std::uint64_t bell       = 0, drec = 0, sim = 0, twin = 0;
    std::uint64_t first_bell = ~0ULL, first_drec = ~0ULL,
                  first_sim  = ~0ULL, first_twin = ~0ULL;
    bool          scans_done = false; // the full-scan invariants already ran
    bool          range_ok = true, below_ok = true, fin_ok = true;
};

static std::string verify_ckpt_path(const std::string& dir, int k) {
    if (const char* e = std::getenv("THUD_VERIFY_CKPT")) return e;
    return dir + "/verify_k" + std::to_string(k) + ".ckpt";
}

// size:mtime of a file, or "?" if it cannot be stated.
static std::string file_stamp(const std::string& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) return "?";
    const auto tm = std::filesystem::last_write_time(path, ec);
    if (ec) return "?";
    return std::to_string(sz) + ":" +
           std::to_string(tm.time_since_epoch().count());
}

static std::string verify_stamp(const std::string& table_path, int k,
                                std::uint64_t S, std::uint64_t block) {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return "k" + std::to_string(k) + " S" + std::to_string(S) +
           " B" + std::to_string(block) + " t" + file_stamp(table_path) +
           " v" + (ec ? std::string("?") : file_stamp(self.string()));
}

// Rewrites the checkpoint atomically: a torn file read back as a valid prefix
// would be the one way this could turn a crash into a wrong answer.
static void verify_ckpt_save(const std::string& path, const std::string& stamp,
                             const VerifyCkpt& c) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return; // a checkpoint we cannot write is not worth aborting for
        f << "version 1\n" << "stamp " << stamp << "\n"
          << "chunks " << c.chunks << "\n"
          << "scans " << int(c.scans_done) << " " << int(c.range_ok) << " "
          << int(c.below_ok) << " " << int(c.fin_ok) << "\n"
          << "bell " << c.bell << " " << c.first_bell << "\n"
          << "drec " << c.drec << " " << c.first_drec << "\n"
          << "sim "  << c.sim  << " " << c.first_sim  << "\n"
          << "twin " << c.twin << " " << c.first_twin << "\n";
        if (!f) return;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
}

// Reads a checkpoint back, returning false unless it is complete and its stamp
// matches -- in which case the sweep simply starts from zero.
static bool verify_ckpt_load(const std::string& path, const std::string& stamp,
                             VerifyCkpt& c) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line, key;
    bool ok_stamp = false, ok_chunks = false;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        in >> key;
        if (key == "version") { int v = 0; in >> v; if (v != 1) return false; }
        else if (key == "stamp") {
            std::string rest;
            std::getline(in, rest);
            if (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
            if (rest != stamp) return false;
            ok_stamp = true;
        }
        else if (key == "chunks") { in >> c.chunks; ok_chunks = true; }
        else if (key == "scans") {
            int s = 0, r = 0, b = 0, fi = 0;
            in >> s >> r >> b >> fi;
            c.scans_done = s; c.range_ok = r; c.below_ok = b; c.fin_ok = fi;
        }
        else if (key == "bell") in >> c.bell >> c.first_bell;
        else if (key == "drec") in >> c.drec >> c.first_drec;
        else if (key == "sim")  in >> c.sim  >> c.first_sim;
        else if (key == "twin") in >> c.twin >> c.first_twin;
        if (!in && key != "stamp") return false;
    }
    return ok_stamp && ok_chunks;
}

// "3 d 4 h" / "2 h 11 min" / "48 s" -- a duration a multi-day ETA can be read
// off at a glance.
static std::string human_secs(double s) {
    if (!(s >= 0) || s > 1e12) return "?";
    const long t = static_cast<long>(s);
    if (t >= 86400) return std::to_string(t / 86400) + " d " +
                           std::to_string((t % 86400) / 3600) + " h";
    if (t >= 3600)  return std::to_string(t / 3600) + " h " +
                           std::to_string((t % 3600) / 60) + " min";
    if (t >= 60)    return std::to_string(t / 60) + " min " +
                           std::to_string(t % 60) + " s";
    return std::to_string(t) + " s";
}

// One mismatch class: a count and the lowest position that showed it.
struct Mismatch {
    std::atomic<std::uint64_t> n{0};
    std::atomic<std::uint64_t> first{~0ULL};
    void hit(std::uint64_t p) {
        n.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t cur = first.load(std::memory_order_relaxed);
        while (p < cur &&
               !first.compare_exchange_weak(cur, p, std::memory_order_relaxed)) {}
    }
    void seed(std::uint64_t count, std::uint64_t at) {
        n.store(count, std::memory_order_relaxed);
        first.store(at, std::memory_order_relaxed);
    }
};

// Independent verification of solved tables on disk. This is the trust anchor
// for k >= 4, where no reference solve fits in memory: full-scan structural
// invariants, (sampled or full) Bellman and DTC recurrences, behavioural DTC
// playouts, twin-slot consistency across all 8 transforms, and the k=4
// corner-enclosure witnesses. Everything goes through the general move
// generator and board-based canonical ranking (the spec paths), not the
// solver's piece-list fast paths.
static int cmd_verify(const std::string& dir, int k, std::uint64_t samples) {
    if (k < 1) { std::cerr << "verify: need k >= 1\n"; return 2; }
    // Mapped, not loaded: nothing is decoded into RAM, so tables far larger
    // than memory verify fine (the working set is evictable page cache).
    const std::string tab_path = open_table_path(dir, k);
    TableMap prev(open_table_path(dir, k - 1));
    TableMap tab(tab_path);
    SymIndex idx(k), prev_idx(k - 1);
    const std::uint64_t S = idx.size();
    const int M = 1 - 4 * k;
    if (tab.k() != k || prev.k() != k - 1)
        throw std::runtime_error("table k does not match its file name");
    std::cout << "verifying " << tab_path << " (" << S << " positions)\n";

    // The per-position checks probe successors that scatter across the whole
    // index, which is the one access pattern block probing is worst at -- a
    // 64 KB decompression per cold probe. Where the decompressed values fit in
    // RAM, paying for them once up front turns every one of those into an
    // array read. It costs 2 bits per position of BOTH classes, so it is
    // opt-in: 287 GiB at k=6, 10.9 at k=5, 0.37 at k=4.
    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);
    if (const char* e = std::getenv("THUD_MATERIALIZE");
        e && std::strtol(e, nullptr, 10) > 0) {
        const auto t = sclock::now();
        const std::uint64_t bytes = S / 4 + prev.size() / 4; // 2 bits per position
        std::cout << "  materializing both value regions ("
                  << std::llround(double(bytes) / (1024.0 * 1024 * 102.4)) / 10.0
                  << " GiB) ...\n" << std::flush;
        tab.materialize_values(nt);
        prev.materialize_values(nt); // only prev.value is ever read, never prev.dtc
        std::cout << "  materialized in " << ms_since(t) << " ms\n";
    }

    const std::string ck_path  = verify_ckpt_path(dir, k);
    constexpr std::uint64_t BLOCK = 1 << 18;
    const std::string ck_stamp = verify_stamp(tab_path, k, S, BLOCK);
    VerifyCkpt ck;
    const bool resumed = (samples == 0) && verify_ckpt_load(ck_path, ck_stamp, ck) &&
                         ck.chunks > 0;
    if (resumed)
        std::cout << "  resuming from " << ck_path << ": " << ck.chunks * BLOCK
                  << " / " << S << " positions already swept\n";
    else
        ck = VerifyCkpt{};

    int bad = 0;
    auto require = [&](bool ok, const std::string& what) {
        std::cout << (ok ? "[ OK ] " : "[FAIL] ") << what << '\n';
        if (!ok) ++bad;
    };

    // Full-scan pass: the structural invariants and both histograms, fused
    // into one parallel sweep. As three separate single-threaded loops this
    // measured 17.0 s at k=4, and k=6 is 837x the positions -- ~4 hours before
    // the per-position sweep even starts, with every other thread idle. Both
    // value and dtc are uint8-wide, so the histograms are flat arrays rather
    // than a map lookup per position. A resumed run inherits the verdict.
    if (!ck.scans_done) {
        struct Scan {
            bool range_ok = true, below_ok = true, fin_ok = true;
            std::array<std::uint64_t, 256> vh{}; // by value + 128
            std::array<std::uint64_t, 256> dh{}; // by raw dtc; [DTC_INF] is the draws
        };
        std::vector<Scan>          sc(nt);
        std::atomic<std::uint64_t> at{0};
        constexpr std::uint64_t    SBLOCK = 1 << 22;
        const auto ts = sclock::now();
        auto scan = [&](unsigned tid) {
            Scan& s = sc[tid];
            for (;;) {
                const std::uint64_t lo = at.fetch_add(SBLOCK, std::memory_order_relaxed);
                if (lo >= S) break;
                const std::uint64_t hi = std::min(S, lo + SBLOCK);
                for (std::uint64_t p = lo; p < hi; ++p) {
                    const int v = tab.value[p];
                    const Dtc d = tab.dtc[p];
                    if (v < -4 * k || v > 1) s.range_ok = false;
                    if (v < M && v != -4 * k) s.below_ok = false; // no partial credit below M
                    if ((d != DTC_INF) != (v != M)) s.fin_ok = false;
                    ++s.vh[unsigned(v + 128) & 255u];
                    ++s.dh[d];
                }
            }
        };
        {
            std::vector<std::jthread> pool;
            pool.reserve(nt - 1);
            for (unsigned tid = 1; tid < nt; ++tid) pool.emplace_back(scan, tid);
            scan(0);
        }
        std::array<std::uint64_t, 256> vh{}, dh{};
        for (const Scan& s : sc) {
            ck.range_ok = ck.range_ok && s.range_ok;
            ck.below_ok = ck.below_ok && s.below_ok;
            ck.fin_ok   = ck.fin_ok && s.fin_ok;
            for (int i = 0; i < 256; ++i) { vh[i] += s.vh[i]; dh[i] += s.dh[i]; }
        }
        ck.scans_done = true;
        // Banked before the sweep starts: the first sweep checkpoint is a
        // minute away, and at k=6 this pass is not a minute's work.
        if (samples == 0) verify_ckpt_save(ck_path, ck_stamp, ck);

        std::cout << "  full scan in " << ms_since(ts) << " ms (" << nt
                  << " threads)\n  k=" << k << " value histogram:";
        for (int i = 0; i < 256; ++i)
            if (vh[i]) std::cout << "  " << i - 128 << ":" << vh[i];
        std::cout << "\n  DTC (finite) histogram:";
        int mx = 0;
        for (int d = 0; d < DTC_INF; ++d)
            if (dh[d]) { std::cout << " " << d << ":" << dh[d]; mx = d; }
        std::cout << "\n  max DTC = " << mx << '\n';
    }
    const std::string scanned = resumed ? " (from checkpoint)" : "";
    require(ck.range_ok, "values in [-4k, +1]" + scanned);
    require(ck.below_ok, "every value below M is exactly -4k" + scanned);
    require(ck.fin_ok, "DTC finite iff value != M" + scanned);

    // Corner-enclosure witnesses: dwarf on a square with exactly four
    // neighbours, all four occupied by trolls, troll to move. The trolls have
    // no capture, yet every move concedes a hurl, so the true value is above
    // M (and at least -4(k-1)). These are the smallest members of the upward
    // region -- the class of position the k<=3 validation cannot contain and
    // the pre-upward-pass solver got wrong.
    if (k == 4) {
        bool wit_ok = true;
        int  nw     = 0;
        for (int i = 0; i < num_squares(); ++i) {
            const Square s = nth_square(i);
            std::array<Square, 8> nbs{};
            int cnt = 0;
            for (const Dir& d : DIRS) {
                const int r = row(s) + d.dr, c = col(s) + d.dc;
                if (on_board(r, c)) { if (cnt < 8) nbs[cnt] = sq(r, c); ++cnt; }
            }
            if (cnt != 4) continue;
            Board b;
            b.set(s, Cell::Dwarf);
            for (int j = 0; j < 4; ++j) b.set(nbs[j], Cell::Troll);
            const std::uint64_t p = idx.rank(b, Side::Troll);
            const int v = tab.value[p];
            ++nw;
            if (!(v > M && v >= -4 * (k - 1))) wit_ok = false;
        }
        require(wit_ok && nw > 0, "corner-enclosure witnesses valued above M (" +
                                      std::to_string(nw) + " boards)");
    }

    // Local checks per position: one-ply Bellman recomputation, the DTC
    // recurrence, a behavioural playout (walk an optimal value-preserving
    // line and confirm the capture lands at exactly DTC plies), and twin
    // consistency (all 8 transforms rank to slots with identical data).
    //
    // Every check only reads the (const) tables, so the loop fans out over
    // threads: blocks are handed out from an atomic cursor, each thread keeps
    // private tallies (merged afterwards), and sampled mode gives each thread
    // its own RNG stream. THUD_THREADS overrides the thread count.
    const bool          full = (samples == 0);
    const std::uint64_t n    = full ? S : samples;

    Mismatch bell_m, drec_m, sim_m, twin_m;
    bell_m.seed(ck.bell, ck.first_bell);
    drec_m.seed(ck.drec, ck.first_drec);
    sim_m.seed(ck.sim, ck.first_sim);
    twin_m.seed(ck.twin, ck.first_twin);

    const std::uint64_t nchunks = (n + BLOCK - 1) / BLOCK;
    // Only a full sweep is resumable: in sampled mode a chunk index says
    // nothing about which positions were looked at.
    // A completed sweep deletes its checkpoint, so a prefix that covers the
    // whole class is a corrupt one; redo the work rather than pass on it.
    const std::uint64_t start_chunk =
        (full && ck.chunks < nchunks) ? ck.chunks : 0;
    std::atomic<std::uint64_t> cursor{start_chunk};

    // Retirement bookkeeping: `wm` is the completed prefix, `retired` the
    // chunks finished ahead of it. Both live under one mutex, taken once per
    // 262,144 positions, so the contention is nil.
    std::mutex              ck_mu;
    std::set<std::uint64_t> retired;
    std::uint64_t           wm = start_chunk;
    constexpr long          REPORT_MS = 60'000;
    long                    next_report = 10'000; // then every REPORT_MS
    const auto t0 = sclock::now();

    auto report = [&](long elapsed_ms) { // call with ck_mu held
        const std::uint64_t done = std::min(n, wm * BLOCK);
        const std::uint64_t fresh = done - std::min(done, start_chunk * BLOCK);
        const double rate = fresh * 1000.0 / std::max(1L, elapsed_ms);
        std::cout << "  ... " << done << " / " << n << " checked ("
                  << std::llround(100.0 * double(done) / double(n)) << "%), "
                  << std::llround(rate) << " pos/s on " << nt << " threads, ETA "
                  << (rate > 0 ? human_secs(double(n - done) / rate) : "?") << '\n'
                  << std::flush;
        if (!full) return;
        ck.chunks = wm;
        ck.bell = bell_m.n.load(); ck.first_bell = bell_m.first.load();
        ck.drec = drec_m.n.load(); ck.first_drec = drec_m.first.load();
        ck.sim  = sim_m.n.load();  ck.first_sim  = sim_m.first.load();
        ck.twin = twin_m.n.load(); ck.first_twin = twin_m.first.load();
        verify_ckpt_save(ck_path, ck_stamp, ck);
    };

    auto worker = [&](unsigned tid) {
        std::mt19937_64 rng((0xBE11 + k) * 0x9E3779B97F4A7C15ULL + tid);
        std::uniform_int_distribution<std::uint64_t> pick(0, S - 1);
        for (;;) {
            const std::uint64_t c = cursor.fetch_add(1, std::memory_order_relaxed);
            if (c >= nchunks) break;
            const std::uint64_t lo = c * BLOCK, hi = std::min(n, lo + BLOCK);
            for (std::uint64_t i = lo; i < hi; ++i) {
                const std::uint64_t p = full ? i : pick(rng);
                if (bellman(idx, prev_idx, prev, tab, k, p) != tab.value[p])
                    bell_m.hit(p);
                if (dtc_recompute(idx, prev_idx, prev, tab, k, p) != tab.dtc[p])
                    drec_m.hit(p);
                if (!dtc_simulate(idx, prev_idx, prev, tab, k, p))
                    sim_m.hit(p);
                const auto pos = idx.unrank(p);
                for (int t = 0; t < 8; ++t) {
                    const std::uint64_t q = idx.rank(sym_transform(pos.first, t), pos.second);
                    if (tab.value[q] != tab.value[p] || tab.dtc[q] != tab.dtc[p]) {
                        twin_m.hit(p);
                        break;
                    }
                }
            }
            const std::lock_guard lk(ck_mu);
            retired.insert(c);
            while (!retired.empty() && *retired.begin() == wm) {
                retired.erase(retired.begin());
                ++wm;
            }
            if (const long el = ms_since(t0); el >= next_report) {
                next_report = el + REPORT_MS;
                report(el);
            }
        }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned tid = 1; tid < nt; ++tid) pool.emplace_back(worker, tid);
        worker(0);
    }

    const std::uint64_t bell_bad = bell_m.n.load(), bell_at = bell_m.first.load();
    const std::uint64_t drec_bad = drec_m.n.load(), drec_at = drec_m.first.load();
    const std::uint64_t sim_bad  = sim_m.n.load(),  sim_at  = sim_m.first.load();
    const std::uint64_t twin_bad = twin_m.n.load(), twin_at = twin_m.first.load();
    if (bell_bad) std::cout << "  Bellman mismatch e.g. at code "  << bell_at << '\n';
    if (drec_bad) std::cout << "  DTC mismatch e.g. at code "      << drec_at << '\n';
    if (sim_bad)  std::cout << "  playout failure e.g. at code "   << sim_at  << '\n';
    if (twin_bad) std::cout << "  twin mismatch e.g. at code "     << twin_at << '\n';
    // Say so when the sweep spanned more than this process: the result covers
    // every position, but not every position was looked at just now.
    const std::string scope = full ? (start_chunk ? "full sweep, resumed"
                                                  : "full sweep")
                                   : std::to_string(n) + " samples";
    require(bell_bad == 0, "Bellman fixed point (" + scope + ")");
    require(drec_bad == 0, "DTC recurrence (" + scope + ")");
    require(sim_bad == 0, "DTC playout lands a capture at exactly DTC plies (" + scope + ")");
    require(twin_bad == 0, "all 8 transforms share value+DTC (" + scope + ")");

    // The sweep ran to the end, so the checkpoint has nothing left to offer --
    // and leaving it behind would let a later run inherit a finished prefix.
    if (full) {
        std::error_code ec;
        std::filesystem::remove(ck_path, ec);
    }

    std::cout << (bad == 0 ? "VERIFY PASSED\n" : "VERIFY FAILED\n");
    return bad == 0 ? 0 : 1;
}

// Load tables from `dir` and report the forced (non-immediate) captures for the
// highest class -- the positions where the trolls hunt the dwarf down.
static int cmd_probe(const std::string& dir, int max_k) {
    Tablebase tb;
    tb.load(dir, max_k);
    std::cout << "loaded tables k=0.." << max_k << " from " << dir << "\n\n";

    const int k = max_k;
    SymIndex idx(k);
    const TableMap& t = tb.table(k);

    std::map<int, std::uint64_t> vh, dh;
    for (std::uint64_t p = 0; p < idx.size(); ++p) {
        ++vh[t.value[p]];
        ++dh[t.dtc[p] == DTC_INF ? -1 : int(t.dtc[p])];
    }
    std::cout << "value histogram:";
    for (auto [v, n] : vh) std::cout << "  " << v << ":" << n;
    std::cout << "\nDTC histogram (-1 = no capture / draw):";
    for (auto [d, n] : dh) std::cout << "  " << d << ":" << n;
    std::cout << "\n\n";

    int           deepest = 0;
    std::uint64_t deepest_p = 0;
    for (std::uint64_t p = 0; p < idx.size(); ++p)
        if (t.dtc[p] != DTC_INF && t.dtc[p] > deepest) { deepest = t.dtc[p]; deepest_p = p; }

    std::uint64_t forced = 0, shown = 0;
    for (std::uint64_t p = idx.per_side(); p < idx.size(); ++p) { // troll to move
        if (t.value[p] != -4 * k) continue;
        auto [b, stm] = idx.unrank(p);
        if (side_can_capture(b, Side::Troll)) continue; // immediate, not forced
        ++forced;
        if (shown < 3) {
            std::cout << "Forced capture #" << forced << " (troll to move, value "
                      << -4 * k << ", DTC " << t.dtc[p] << "):\n" << b.to_string() << '\n';
            ++shown;
        }
    }
    std::cout << "k=" << k << ": " << forced
              << " folded troll-to-move positions where capture is forced but "
                 "not immediate.\n";

    auto [db, dstm] = idx.unrank(deepest_p);
    std::cout << "\nDeepest position: DTC = " << deepest << ", "
              << (dstm == Side::Dwarf ? "dwarf" : "troll") << " to move, value "
              << t.value[deepest_p] << ":\n" << db.to_string();
    return 0;
}

// The argument list that would reproduce a position via `show`.
static std::string show_args(const Board& b, Side stm) {
    std::string s = (stm == Side::Dwarf ? "d" : "t");
    for (Square q = 0; q < NUM_CELLS; ++q) {
        if (b.at(q) == Cell::Dwarf)      s += " D" + coord_str(q);
        else if (b.at(q) == Cell::Troll) s += " T" + coord_str(q);
    }
    return s;
}

// Report the deepest positions of class k -- those with the largest finite DTC,
// the hardest wins in the class.
//
// This streams the mapped dtc region and nothing else: no value lookups, no
// unranking, no move generation inside the scan. So it costs one sequential
// pass over k's dtc bytes and holds only an evictable page-cache window, which
// is what makes it usable where cmd_probe is not -- k = 6's dtc region is
// 1.23 TB, far past any RAM, but the scan stays bounded by read bandwidth and
// runs on a small machine as happily as on a large one.
//
// Positions at the maximum are counted exhaustively, but only the first
// `show_max` are kept and printed: for k <= 2 the deepest DTC is 1 and is
// shared by billions of positions.
static int cmd_deepest(const std::string& dir, int k, std::size_t show_max) {
    Tablebase tb;
    tb.load(dir, k);
    SymIndex            idx(k);
    const TableMap&     t = tb.table(k);
    const std::uint64_t S = idx.size();

    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);

    // A compressed table stores exactly the DTC >= 2 positions and derives the
    // rest, so the deepest ones are found by reading those records -- no block
    // is decompressed and nothing else is looked at. At k=6 that turns a
    // 1.23 TB sweep of the dtc region into a read of a few GB of records.
    // A table with no records has its maximum at DTC 1 (k <= 2), which only
    // the position sweep can enumerate; those classes are small, so it just
    // falls through to it.
    const bool via_records = t.compressed() && t.exception_count() > 0;
    const std::uint64_t NB = t.block_count();

    std::cout << "scanning " << open_table_path(dir, k) << " ("
              << (via_records ? std::to_string(t.exception_count()) + " stored DTC>=2 records"
                              : std::to_string(S) + " positions")
              << ")\n";

    struct Best {
        int                        dtc   = 0;
        std::uint64_t              count = 0;
        std::vector<std::uint64_t> pos;
    };
    std::vector<Best>          best(nt);
    std::atomic<std::uint64_t> cursor{0}, scanned{0};
    constexpr std::uint64_t    BLOCK  = 1 << 22; // positions per grab
    constexpr std::uint64_t    BBLOCK = 1 << 12; // blocks per grab
    const auto t0 = sclock::now();

    auto take = [&](Best& bs, std::uint64_t p, int d) {
        if (d < bs.dtc) return;
        if (d > bs.dtc) { bs.dtc = d; bs.count = 0; bs.pos.clear(); }
        ++bs.count;
        if (bs.pos.size() < show_max) bs.pos.push_back(p);
    };
    auto progress = [&](unsigned tid, std::uint64_t done, std::uint64_t total,
                        const char* unit) {
        if (tid == 0)
            std::cout << "  ... " << done << " / " << total << ' ' << unit << ", "
                      << ms_since(t0) << " ms (" << nt << " threads)\n" << std::flush;
    };

    auto record_worker = [&](unsigned tid) {
        Best&                     bs = best[tid];
        std::vector<DtcException> buf;
        for (;;) {
            const std::uint64_t lo = cursor.fetch_add(BBLOCK, std::memory_order_relaxed);
            if (lo >= NB) break;
            const std::uint64_t hi = std::min(NB, lo + BBLOCK);
            for (std::uint64_t b = lo; b < hi; ++b) {
                t.block_exceptions(b, buf);
                for (const DtcException& e : buf) take(bs, e.position, e.dtc);
            }
            progress(tid, scanned.fetch_add(hi - lo, std::memory_order_relaxed) + (hi - lo),
                     NB, "blocks");
        }
    };
    auto sweep_worker = [&](unsigned tid) {
        Best& bs = best[tid];
        for (;;) {
            const std::uint64_t lo = cursor.fetch_add(BLOCK, std::memory_order_relaxed);
            if (lo >= S) break;
            const std::uint64_t hi = std::min(S, lo + BLOCK);
            for (std::uint64_t p = lo; p < hi; ++p) {
                const Dtc d = t.dtc[p];
                if (d != DTC_INF) take(bs, p, d);
            }
            progress(tid, scanned.fetch_add(hi - lo, std::memory_order_relaxed) + (hi - lo),
                     S, "scanned");
        }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        auto worker = [&](unsigned tid) {
            if (via_records) record_worker(tid);
            else             sweep_worker(tid);
        };
        for (unsigned tid = 1; tid < nt; ++tid) pool.emplace_back(worker, tid);
        worker(0);
    }

    Best top;
    for (const Best& bs : best) {
        if (bs.count == 0) continue;
        if (bs.dtc > top.dtc) { top = bs; continue; }
        if (bs.dtc == top.dtc) {
            top.count += bs.count;
            for (const std::uint64_t p : bs.pos)
                if (top.pos.size() < show_max) top.pos.push_back(p);
        }
    }
    // Threads finish in arbitrary order, so sort for a reproducible listing.
    std::ranges::sort(top.pos);

    std::cout << "\nscanned "
              << (via_records ? std::to_string(t.exception_count()) + " records"
                              : std::to_string(S) + " positions")
              << " in " << ms_since(t0) << " ms (" << nt << " threads)\n";
    if (top.count == 0) { // k = 0: no trolls, so no capture is ever possible
        std::cout << "k=" << k << ": no position has a finite DTC.\n";
        return 0;
    }
    std::cout << "k=" << k << ": max DTC = " << top.dtc << ", reached by "
              << top.count << " folded position(s)";
    if (top.count > top.pos.size())
        std::cout << "; showing the first " << top.pos.size();
    std::cout << "\n";

    for (std::size_t i = 0; i < top.pos.size(); ++i) {
        const std::uint64_t p        = top.pos[i];
        auto [b, stm]                = idx.unrank(p);
        std::cout << "\n[" << (i + 1) << "] code " << p << ", "
                  << (stm == Side::Dwarf ? "dwarf" : "troll") << " to move, value "
                  << t.value[p] << ", DTC " << int(t.dtc[p]) << ":\n"
                  << b.to_string() << "  show <dir> " << show_args(b, stm) << '\n';
    }
    return 0;
}

// Walk the optimal value-preserving line from a concrete position, printing
// each ply until the capture. Uses probes so the displayed boards are exactly
// the ones played (no symmetry canonicalization of what is shown).
static void print_line(const Tablebase& tb, Board b, Side stm) {
    const int v   = tb.probe(b, stm);
    const int rem0 = tb.probe_dtc(b, stm);
    std::cout << (stm == Side::Dwarf ? "dwarf" : "troll") << " to move | value " << v;
    if (rem0 == DTC_INF) std::cout << " | DTC inf (no forced capture)";
    else                 std::cout << " | DTC " << rem0;
    std::cout << "\n\n" << b.to_string() << '\n';
    if (rem0 == DTC_INF || rem0 == 0) return;

    int rem = rem0;
    for (int ply = 1;; ++ply) {
        const auto moves = generate_moves(b, stm);
        Move chosen{};
        bool found = false, capture = false;

        if (rem == 1) { // a value-optimal capture is available now
            for (const Move& m : moves) {
                if (m.n_captures == 0) continue;
                const int yv = (stm == Side::Dwarf)
                                   ? tb.probe(apply_move(b, m, Side::Dwarf), Side::Troll)
                                   : -4 * b.count(Cell::Troll);
                if (yv == v) { chosen = m; found = capture = true; break; }
            }
        } else { // step to a value-optimal child with DTC == rem-1
            for (const Move& m : moves) {
                if (m.n_captures > 0) continue;
                const Board nb = apply_move(b, m, stm);
                if (tb.probe(nb, other(stm)) == v &&
                    tb.probe_dtc(nb, other(stm)) == rem - 1) { chosen = m; found = true; break; }
            }
        }
        if (!found) { std::cout << "(no optimal continuation found)\n"; return; }

        const char* who = (stm == Side::Dwarf) ? "Dwarf" : "Troll";
        b = apply_move(b, chosen, stm);
        std::cout << "ply " << ply << ": " << who << ' ' << coord_str(chosen.from)
                  << " -> " << coord_str(chosen.to);
        if (capture) {
            std::cout << "  captures dwarf at " << coord_str(chosen.captures[0]) << "\n\n"
                      << b.to_string()
                      << "Dwarf captured -- final margin (dwarf POV) = "
                      << tb.probe(b, other(stm)) << '\n';
            return;
        }
        std::cout << "\n\n" << b.to_string() << '\n';
        stm = other(stm);
        --rem;
    }
}

static Side parse_side(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(c));
    if (s == "d" || s == "dwarf") return Side::Dwarf;
    if (s == "t" || s == "troll") return Side::Troll;
    throw std::runtime_error("side must be 'd'/'dwarf' or 't'/'troll', got: " + s);
}

// Parse a chess-style coordinate after the piece letter: a file letter
// (a..o, column) followed by a 1-indexed rank number (1 at the bottom), e.g.
// "g9" or "a15".
static void parse_coord(const std::string& s, int& r, int& c) {
    const char last_file = static_cast<char>('a' + BOARD_DIM - 1);
    if (s.size() < 2)
        throw std::runtime_error("coordinate needs a file letter and rank: '" + s + "'");
    const char f = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
    if (f < 'a' || f > last_file)
        throw std::runtime_error(std::string("file must be a..") + last_file + ", got: " + s);
    for (std::size_t i = 1; i < s.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(s[i])))
            throw std::runtime_error("rank must be a number, got: " + s);
    const int rank = std::stoi(s.substr(1));
    if (rank < 1 || rank > BOARD_DIM)
        throw std::runtime_error("rank must be 1.." + std::to_string(BOARD_DIM) + ", got: " + s);
    c = f - 'a';
    r = BOARD_DIM - rank;
}

// Build a board from chess-style tokens like "Dg9", "Ta5", "Th12".
static Board parse_pieces(const std::vector<std::string>& tokens) {
    Board b;
    int dwarfs = 0, trolls = 0;
    for (std::string tok : tokens) {
        while (!tok.empty() && (tok.back() == ',' || std::isspace((unsigned char)tok.back())))
            tok.pop_back();
        if (tok.empty()) continue;
        const char tc = static_cast<char>(std::toupper(tok[0]));
        Cell type;
        if (tc == 'D') { type = Cell::Dwarf; ++dwarfs; }
        else if (tc == 'T') { type = Cell::Troll; ++trolls; }
        else throw std::runtime_error("piece must start with D or T, got: " + tok);

        int r, c;
        parse_coord(tok.substr(1), r, c);
        if (!on_board(r, c)) throw std::runtime_error("off-board square in " + tok);
        if (is_stone(r, c)) throw std::runtime_error("the Thudstone cannot be occupied: " + tok);
        if (b.at(r, c) != Cell::Empty) throw std::runtime_error("two pieces on the same square: " + tok);
        b.set(r, c, type);
    }
    if (dwarfs != 1) throw std::runtime_error("need exactly one dwarf");
    if (trolls < 1) throw std::runtime_error("need at least one troll");
    return b;
}

// show <dir> <side> <pieces...>: play the optimal line from a given position.
static int cmd_show(const std::string& dir, const std::vector<std::string>& tokens) {
    const Side stm = parse_side(tokens[0]);
    const Board b = parse_pieces({tokens.begin() + 1, tokens.end()});
    const int k = b.count(Cell::Troll);

    Tablebase tb;
    tb.load(dir, k);
    print_line(tb, b, stm);
    return 0;
}

// demo <dir> <max_k>: auto-pick a DTC-3 forced-capture example and play it out.
static int cmd_demo(const std::string& dir, int max_k) {
    Tablebase tb;
    tb.load(dir, max_k);
    const int k = max_k;
    SymIndex idx(k);
    const TableMap& t = tb.table(k);

    std::uint64_t p = idx.size();
    for (std::uint64_t i = 0; i < idx.size(); ++i)
        if (t.dtc[i] == 3) { p = i; break; }
    if (p == idx.size()) { std::cout << "no DTC-3 position for k=" << k << '\n'; return 0; }

    std::cout << "Forced capture (DTC 3), 1 dwarf vs " << k << " trolls:\n\n";
    auto [b, stm] = idx.unrank(p);
    print_line(tb, b, stm);
    return 0;
}

// Convert a solved v4 table to the v5 compressed format. The v4 file is left
// alone: it stays the byte-exact reference every solver change is gated on.
static int cmd_compress(const std::string& dir, int k, int level) {
    const std::string in  = table_path(dir, k);
    const std::string out = ctable_path(dir, k);
    std::cout << "compressing " << in << " -> " << out << " (level " << level << ")\n";

    const CompressStats s = compress_table(in, out, level);

    auto pct = [&](std::uint64_t b) { return 100.0 * double(b) / double(s.out_bytes); };
    auto bpp = [&](std::uint64_t b) { return 8.0 * double(b) / double(s.positions); };

    std::cout << "\n  positions   " << s.positions << " in " << s.nblocks << " blocks\n"
              << "  v4 payload  " << s.in_bytes << " bytes\n"
              << "  v5 total    " << s.out_bytes << " bytes  ("
              << double(s.in_bytes) / double(s.out_bytes) << "x, " << bpp(s.out_bytes)
              << " bits/position)\n"
              << "    values    " << s.value_bytes << " bytes  (" << pct(s.value_bytes)
              << "%, " << bpp(s.value_bytes) << " bits/pos, largest block "
              << s.max_block << " B, " << s.raw_blocks << " stored raw)\n"
              << "    dtc       " << s.exc_bytes << " bytes  (" << pct(s.exc_bytes)
              << "%, " << s.exc_count << " exceptions = "
              << 100.0 * double(s.exc_count) / double(s.positions) << "% of positions)\n"
              << "    directory " << s.dir_bytes << " bytes  (" << pct(s.dir_bytes) << "%)\n"
              << "\n  " << s.ms << " ms\n";
    return 0;
}

// Content-identity gate for the compressed format: every position must decode
// through TableMap to exactly what the v4 file holds. This is what licenses
// deleting a .tb -- and since a deleted .tb can never be compared again, it is
// afterwards the only ongoing evidence that the reader is right for the class
// whose reference is gone. Keep the small tables so it stays runnable, and
// re-run it after any change to the writer, the reader, or the codec.
//
// The sweep is index-ordered, so each compressed block is decompressed once
// rather than per probe; a full comparison costs a streaming read, not the
// random-access price the same positions would pay in any other order.
static int cmd_compare(const std::string& dir, int k, std::uint64_t samples) {
    const std::string p4 = table_path(dir, k);
    const std::string p5 = ctable_path(dir, k);
    if (!std::filesystem::exists(p4) || !std::filesystem::exists(p5))
        throw std::runtime_error("compare needs both " + p4 + " and " + p5);

    const TableMap a(p4), b(p5);
    if (a.compressed() || !b.compressed())
        throw std::runtime_error("compare expects a v4 file and a v5 file");
    if (a.k() != k || b.k() != k || a.size() != b.size())
        throw std::runtime_error("the two files disagree on k or size");

    const std::uint64_t S = a.size();
    // Sampling strides rather than picking at random so the scan stays
    // sequential: scattered probes would decompress a block apiece.
    const std::uint64_t stride =
        samples ? std::max<std::uint64_t>(1, S / std::max<std::uint64_t>(1, samples)) : 1;

    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);

    std::cout << "comparing " << p4 << "\n      vs. " << p5 << "\n  " << S
              << " positions, "
              << (stride > 1 ? "every " + std::to_string(stride) + "th" : "all")
              << ", " << nt << " threads\n";

    std::atomic<std::uint64_t> cursor{0}, checked{0}, vbad{0}, dbad{0}, deep{0};
    std::mutex                 mu;
    std::vector<std::string>   firsts;
    constexpr std::uint64_t    CHUNK = 1u << 22;
    const auto                 t0    = sclock::now();

    // A corrupt block makes the reader throw. That is a comparison result, not
    // a crash, so it is caught here and reported rather than left to escape a
    // worker and terminate the process.
    std::atomic<bool> threw{false};
    auto worker = [&] {
      try {
        for (;;) {
            const std::uint64_t lo = cursor.fetch_add(CHUNK, std::memory_order_relaxed);
            if (lo >= S) break;
            const std::uint64_t hi = std::min(S, lo + CHUNK);
            std::uint64_t n = 0, nv = 0, nd = 0, ndeep = 0;
            for (std::uint64_t p = (lo + stride - 1) / stride * stride; p < hi;
                 p += stride) {
                ++n;
                const int va = a.value[p], vb = b.value[p];
                const Dtc da = a.dtc[p], db = b.dtc[p];
                if (va != vb || da != db) {
                    if (va != vb) ++nv;
                    if (da != db) ++nd;
                    const std::lock_guard lk(mu);
                    if (firsts.size() < 10)
                        firsts.push_back("    position " + std::to_string(p) +
                                         ": v4 value " + std::to_string(va) + " dtc " +
                                         std::to_string(int(da)) + " | v5 value " +
                                         std::to_string(vb) + " dtc " +
                                         std::to_string(int(db)));
                }
                if (da != DTC_INF && da >= 2) ++ndeep;
            }
            checked.fetch_add(n, std::memory_order_relaxed);
            vbad.fetch_add(nv, std::memory_order_relaxed);
            dbad.fetch_add(nd, std::memory_order_relaxed);
            deep.fetch_add(ndeep, std::memory_order_relaxed);
        }
      } catch (const std::exception& e) {
        threw.store(true, std::memory_order_relaxed);
        const std::lock_guard lk(mu);
        if (firsts.size() < 10) firsts.push_back(std::string("    read failed: ") + e.what());
        cursor.store(S, std::memory_order_relaxed); // stop the other workers
      }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned t = 1; t < nt; ++t) pool.emplace_back(worker);
        worker();
    }

    std::cout << "  checked " << checked.load() << " positions in " << ms_since(t0)
              << " ms\n";
    for (const std::string& s : firsts) std::cout << s << '\n';
    // The counts below cover only what was reached, so say so when a read
    // failure cut the sweep short rather than reporting OK on an empty result.
    if (threw.load())
        std::cout << "[FAIL] table decodes end to end (sweep stopped early)\n";
    const bool ok = vbad.load() == 0 && dbad.load() == 0;
    std::cout << (vbad.load() == 0 ? "[ OK ] " : "[FAIL] ") << "values identical over "
              << checked.load() << " positions (" << vbad.load() << " mismatches)\n"
              << (dbad.load() == 0 ? "[ OK ] " : "[FAIL] ") << "DTCs identical over "
              << checked.load() << " positions (" << dbad.load() << " mismatches)\n";

    // Only a full sweep sees every stored record, so the count cross-check --
    // against a number the solver printed before either file existed -- is
    // meaningful there alone.
    bool exc_ok = true;
    if (stride == 1 && !threw.load()) {
        exc_ok = (deep.load() == b.exception_count());
        std::cout << (exc_ok ? "[ OK ] " : "[FAIL] ") << "stored DTC>=2 records "
                  << b.exception_count() << " == positions with DTC>=2 "
                  << deep.load() << "  (the solver's settles counter)\n";
    }

    const bool pass = ok && exc_ok && !threw.load();
    std::cout << (pass ? "COMPARE PASSED\n" : "COMPARE FAILED\n");
    return pass ? 0 : 1;
}

int main(int argc, char** argv) {
    const std::string cmd = (argc >= 2) ? argv[1] : "test";
    try {
        if (cmd == "solve" && argc >= 4)
            return cmd_solve(std::stoi(argv[2]), argv[3]);
        if (cmd == "verify" && argc >= 4)
            return cmd_verify(argv[2], std::stoi(argv[3]),
                              argc >= 5 ? std::stoull(argv[4]) : 5000000ULL);
        if (cmd == "compress" && argc >= 4)
            return cmd_compress(argv[2], std::stoi(argv[3]),
                                argc >= 5 ? std::stoi(argv[4]) : 19);
        if (cmd == "compare" && argc >= 4)
            return cmd_compare(argv[2], std::stoi(argv[3]),
                               argc >= 5 ? std::stoull(argv[4]) : 0ULL);
        if (cmd == "probe" && argc >= 4) return cmd_probe(argv[2], std::stoi(argv[3]));
        if (cmd == "deepest" && argc >= 4)
            return cmd_deepest(argv[2], std::stoi(argv[3]),
                               argc >= 5 ? std::stoull(argv[4]) : 64ULL);
        if (cmd == "demo"  && argc >= 4) return cmd_demo(argv[2], std::stoi(argv[3]));
        if (cmd == "show"  && argc >= 5)
            return cmd_show(argv[2], std::vector<std::string>(argv + 3, argv + argc));
        if (cmd == "test") return run_tests();
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    std::cerr << "usage:\n"
                 "  " << argv[0] << " test\n"
                 "  " << argv[0] << " solve <max_k> <dir>\n"
                 "  " << argv[0] << " verify <dir> <k> [samples]     (samples 0 = full sweep; default 5M)\n"
                 "  " << argv[0] << " compress <dir> <k> [level]     (v4 -> v5 compressed; default level 19)\n"
                 "  " << argv[0] << " compare  <dir> <k> [samples]   (v5 vs v4 content identity; default full sweep)\n"
                 "  " << argv[0] << " probe <dir> <max_k>\n"
                 "  " << argv[0] << " deepest <dir> <k> [show_max]   (max-DTC positions; default shows 64)\n"
                 "  " << argv[0] << " demo  <dir> <max_k>\n"
                 "  " << argv[0] << " show  <dir> <side> <piece...>   e.g. show /tmp/thud_tb t D05 T18 T32 T35\n";
    return 2;
}
