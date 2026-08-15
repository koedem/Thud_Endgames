#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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

#include <sys/mman.h> // the cover scan's counter array (see cover_scan)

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

// The `cover` analysis, defined with its command further down; the suite checks
// its streaming scan against a direct probe of every configuration.
static std::vector<std::uint64_t> cover_by_config(const TableMap& t, int k, unsigned nt);
static std::vector<std::uint64_t> cover_reference(const TableMap& t, int k);
// The per-configuration safe bitboards `combine` is built on, histogrammed;
// `scan` picks the streaming builder over the probing one.
static std::vector<std::uint64_t> safe_bits_by_config(const std::string& path, int k,
                                                      unsigned nt, bool scan);
// The k=7 search, defined with its command further down; the suite runs it on
// the largest class it has and rechecks the tree it writes.
static int cmd_prove(const std::string& dir, const std::vector<std::string>& tokens);
static int cmd_provecheck(const std::string& dir, const std::string& path);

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

    // ---- File-backed output: the emitting solve (which writes the table file
    // straight out of the finished solve, chaining prev through the previous
    // file's decompressed value region) must reproduce the in-RAM solve. ----
    const std::string dir = scratch_dir() + "/thud_tb_selftest";
    {
        std::filesystem::create_directories(dir);
        auto file_bytes = [](const std::string& p) {
            std::ifstream f(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        // The emitting solve is the production path: it never builds either
        // dense array, so what it writes has to be checked against the in-RAM
        // solve that does. k=0..2 all go through it -- k=1 is the first class
        // with any decided position at all, and k=2 leaves a family on disk
        // for the persistence checks below.
        std::vector<std::uint64_t> prev; // values reach the solver decompressed
        auto solve_to_ctb = [&](int k, ValueView pv) {
            Table t = solve_endgame_retro<SymIndex>(
                k, pv,
                [&](const std::uint64_t* words, std::uint64_t,
                    const std::vector<std::uint64_t>& recs) {
                    write_ctable(ctable_path(dir, k), k, SymIndex(k).size(), words, recs);
                });
            TableMap(ctable_path(dir, k)).decompress_values(prev);
            return t;
        };
        const Table w0 = solve_to_ctb(0, ValueView{});
        const std::vector<std::uint64_t> prev0 = prev;
        const Table w1 = solve_to_ctb(1, ValueView(prev0.data(), 0));
        const std::vector<std::uint64_t> prev1 = prev;
        solve_to_ctb(2, ValueView(prev1.data(), 1));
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
    }

    // ---- prove / provecheck ----
    // The k=7 result is an artifact the suite cannot recompute, so what is
    // checked is the machinery that produced it, on the largest class the
    // suite has. Two independent things: the search's depth must equal the
    // solved table's DTC on every square (`prove` cross-checks itself against
    // <dir> and returns nonzero on any disagreement), and the compact tree it
    // writes must survive a recheck that shares no code with the search.
    {
        const std::string tree = dir + "/selftest.tree";
        setenv("THUD_PROVE_DTC", "1", 1);
        setenv("THUD_PROVE_MAXN", "3", 1);
        setenv("THUD_PROVE_NODES", "200000", 1);
        std::ostringstream  cap;
        std::streambuf*     old_buf = std::cout.rdbuf(cap.rdbuf());
        int                 rc2 = 1, rc3 = 1, rcv = 1;
        try {
            // Two trolls: small enough that <dir> holds the exact table, so
            // every depth is checked against it.
            rc2 = cmd_prove(dir, {"Tf12", "Th12"});
            // Three: no k=3 table to check against, but this configuration has
            // a DTC-3 square, so the tree is not empty and provecheck has
            // something to verify beyond the immediate captures.
            setenv("THUD_PROVE_TREE", tree.c_str(), 1);
            rc3 = cmd_prove(dir, {"Ti14", "Tc12", "Tf12"});
            rcv = cmd_provecheck(dir, tree);
        } catch (const std::exception& e) {
            std::cout.rdbuf(old_buf);
            std::cout << cap.str() << "prove selftest threw: " << e.what() << '\n';
        }
        std::cout.rdbuf(old_buf);
        unsetenv("THUD_PROVE_DTC");
        unsetenv("THUD_PROVE_MAXN");
        unsetenv("THUD_PROVE_NODES");
        unsetenv("THUD_PROVE_TREE");
        if (rc2 || rc3 || rcv) std::cout << cap.str();
        check(rc2 == 0, "prove: depths agree with the solved k=2 table on every square");
        check(rc3 == 0, "prove: k=3 configuration searches and writes its tree");
        check(rcv == 0, "provecheck: the emitted tree re-verifies through generate_moves");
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

    // Persistence + probe round-trip, over the k=0..2 files written above.
    {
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

    // ---- cover: the streaming scan against the direct probe ----
    // The scan reads each class from a single folded slot and rebuilds all 8
    // images' contributions from its D4 orbit; the reference probes every
    // (configuration, dwarf square) pair outright. k = 1 is where a
    // configuration first has a symmetry to get wrong, k = 2 where two trolls
    // can share one.
    for (int ck = 0; ck <= 2; ++ck) {
        const TableMap ct(ctable_path(dir, ck));
        const std::vector<std::uint64_t> ref = cover_reference(ct, ck);
        check(cover_by_config(ct, ck, 4) == ref,
              "cover k=" + std::to_string(ck) +
                  ": streaming scan matches a direct probe of every configuration");
        // The bitboards `combine` intersects are built by a third route again,
        // and have to agree square for square -- a popcount histogram over all
        // configurations catches any board that is right in count but wrong in
        // content only if some other board compensates, which nothing does.
        check(safe_bits_by_config(ctable_path(dir, ck), ck, 4, false) == ref,
              "combine k=" + std::to_string(ck) +
                  ": probed safe bitboards match the direct probe");
        // The streaming builder reaches the same boards a third way again --
        // one index-ordered pass, delivering each slot's 8 images blind.
        check(safe_bits_by_config(ctable_path(dir, ck), ck, 4, true) == ref,
              "combine k=" + std::to_string(ck) +
                  ": scanned safe bitboards match the direct probe");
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
    // point. The previous class's values are read back from its finished file,
    // decompressed once up front. THUD_REUSE=1 adopts a class that is already
    // on disk instead of solving it; off by default so a plain `solve`
    // regenerates.
    const bool reuse = [] {
        const char* e = std::getenv("THUD_REUSE");
        return e && *e == '1';
    }();

    std::unique_ptr<TableMap>  prev_map;
    std::vector<std::uint64_t> prev_words;
    ValueView                  prev_view;

    // Open a finished class. Mapping it validates its header against the
    // class it claims to be, so this doubles as a read-back of what was just
    // written. The values are then decompressed once, up front, into a flat
    // packed region -- so the solve itself runs at full speed and never
    // touches a compressed block. Only the value region is materialized: the
    // solver never reads a previous class's DTCs.
    //
    // `for_next` is false for the last class, where that pass would be pure
    // cost: 287 GiB and 2 min 10 s at k=6, for a view nothing goes on to read.
    auto adopt = [&](const std::string& path, bool for_next) {
        prev_map = std::make_unique<TableMap>(path);
        if (!for_next) return;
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
        const std::string   have  = ctable_path(dir, k);
        if (reuse && std::filesystem::exists(have)) {
            adopt(have, k < max_k);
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
        adopt(ctable_path(dir, k), k < max_k);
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
    const std::string tab_path = ctable_path(dir, k);
    TableMap prev(ctable_path(dir, k - 1));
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
    // opt-in: 298 GiB at k=6, 11.3 at k=5, 0.35 at k=4.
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
// The table stores exactly the DTC >= 2 positions and derives the rest, so this
// reads those records and nothing else: no block is decompressed, no value is
// looked up, and no move is generated. That is what makes it usable where
// cmd_probe is not -- at k = 6 it is a read of a few GB rather than a sweep of
// 1.23 trillion positions, and it runs on a small machine as happily as on a
// large one.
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

    // A table with no records has its maximum at DTC 1 (k <= 2), which only a
    // position sweep can enumerate; those classes are small, so it just falls
    // through to one.
    const bool via_records = t.exception_count() > 0;
    const std::uint64_t NB = t.block_count();

    std::cout << "scanning " << ctable_path(dir, k) << " ("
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

// ---------------------------------------------------------------------------
// cover: how much of the board k trolls can deny to a lone dwarf
// ---------------------------------------------------------------------------
//
// Fix a troll configuration -- k troll squares, trolls to move -- and every one
// of the other 164-k squares is either SAFE (a dwarf placed there is never
// captured under optimal play) or not. The four-value theorem splits them by
// parity: the dwarf ends up captured exactly at -4k (caught outright) and at
// -4(k-1) (it forces a hurl first and is caught after it), which are the even
// 2-bit codes; M and M+4 leave it alive forever and are the odd ones. So the
// safe set of a configuration is a bitboard, and its popcount measures how
// close those k trolls come to covering the board. The minimum over all
// configurations is the tightest net k trolls can weave; the histogram says how
// rare tight nets are.
//
// The obvious way round -- configuration by configuration, 164-k probes each --
// is exactly the scattered access the block format is worst at, and at k=6 it
// is 3.9e12 probes besides. This runs the other way: ONE index-ordered
// streaming pass over the troll-to-move half, each block decompressed once,
// scattering into a counter per configuration. The counters are the only random
// access and there is exactly one increment per captured position.
//
// What makes it one increment rather than eight is keying on the CANONICAL
// configuration. A folded slot stands for a whole D4 orbit of (dwarf square,
// configuration) pairs, and every pair in it has a configuration in one orbit,
// so all 8 images collapse onto a single counter -- incremented by the number
// of distinct dwarf squares the achieving transforms produce. The counter for a
// canonical configuration then holds its captured-square count directly, and
// its 7 images (fewer if it is symmetric) are known to have the same one.
//
// Cost: a byte per configuration, C(164,k) of them -- 0.9 GB at k=5 and 24.6 GB
// at k=6. `shards` splits the counter range into that many passes over the
// table when the whole array will not fit, trading a re-scan per shard for
// 1/shards of the memory.

namespace {

// Colex rank of an ascending combination c[0..k) over labels [0, n):
// sum C(c[j], j+1). Monotone in colex order, which is what lets configurations
// be canonicalized and compared by rank alone.
inline std::uint64_t comb_rank(const int* c, int k) {
    std::uint64_t r = 0;
    for (int j = 0; j < k; ++j) r += binomial(c[j], j + 1);
    return r;
}

// Inverse of comb_rank: the same binary search over binomial columns the index
// unranks troll sets with.
inline void comb_unrank(std::uint64_t r, int k, int n, int* c) {
    for (int i = k; i >= 1; --i) {
        int lo = i - 1, hi = n - 1;
        while (lo < hi) {
            const int mid = (lo + hi + 1) >> 1;
            if (binomial(mid, i) <= r) lo = mid; else hi = mid - 1;
        }
        r -= binomial(lo, i);
        c[i - 1] = lo;
    }
}

// Colex successor in place; false past the last combination. This is what keeps
// the streaming scan free of unranking: one binary search per 2^18-position
// block, then O(1) amortized per position.
inline bool comb_next(int* c, int k, int n) {
    for (int j = 0; j < k; ++j) {
        const int ceiling = (j + 1 < k) ? c[j + 1] : n;
        if (c[j] + 1 < ceiling) {
            ++c[j];
            for (int i = 0; i < j; ++i) c[i] = i;
            return true;
        }
    }
    return false;
}

// Colex rank of a configuration's image under one D4 permutation. The image is
// sorted on the spot -- k is at most 6, so an insertion sort beats anything
// with structure.
inline std::uint64_t image_rank(const int* p, const int* c, int k) {
    int img[MAX_K];
    for (int j = 0; j < k; ++j) img[j] = p[c[j]];
    for (int i = 1; i < k; ++i) {
        const int v = img[i];
        int       j = i - 1;
        while (j >= 0 && img[j] > v) { img[j + 1] = img[j]; --j; }
        img[j + 1] = v;
    }
    return comb_rank(img, k);
}

struct CoverResult {
    int                        k             = 0;
    int                        dwarf_squares = 0; // 164 - k, the bitboard's width
    std::uint64_t              configs       = 0; // C(164, k)
    std::uint64_t              classes       = 0; // D4 orbits among them
    std::vector<std::uint64_t> by_class;          // safe popcount -> orbits
    std::vector<std::uint64_t> by_config;         // safe popcount -> configurations
    int                        min_safe = 0, max_safe = 0;
    std::vector<std::uint64_t> tightest;          // canonical ranks at min_safe
    std::uint64_t              tightest_classes = 0, tightest_configs = 0;
    // The captured (configuration, dwarf square) pairs, counted twice over: once
    // by the scan from each position class's own orbit size, once by the
    // reduction from the finished counters. They are independent statements
    // about the orbit bookkeeping and must agree.
    std::uint64_t caught_pairs = 0, caught_pairs_scan = 0;
};

// The tightest configurations seen so far, merged across threads and shards.
struct CoverBest {
    int                        safe = -1;
    std::uint64_t              classes = 0, configs = 0;
    std::vector<std::uint64_t> ranks;
};

void take_best(CoverBest& b, int safe, std::uint64_t orbit, std::uint64_t rank,
               std::size_t show_max) {
    if (b.safe >= 0 && safe > b.safe) return;
    if (b.safe < 0 || safe < b.safe) { b = CoverBest{safe, 0, 0, {}}; }
    ++b.classes;
    b.configs += orbit;
    if (b.ranks.size() < show_max) b.ranks.push_back(rank);
}

void merge_best(CoverBest& into, const CoverBest& b, std::size_t show_max) {
    if (b.safe < 0) return;
    if (into.safe < 0 || b.safe < into.safe) { into = b; return; }
    if (b.safe > into.safe) return;
    into.classes += b.classes;
    into.configs += b.configs;
    for (const std::uint64_t r : b.ranks)
        if (into.ranks.size() < show_max) into.ranks.push_back(r);
}

} // namespace

// One streaming pass (per shard) over the troll-to-move half of class k.
static CoverResult cover_scan(const TableMap& t, int k, unsigned nt, int shards,
                              std::size_t show_max, bool verbose) {
    const int           N  = num_squares();
    const int           D  = N - k;              // squares left for the dwarf
    const std::uint64_t NC = binomial(N, k);     // configurations
    const std::uint64_t CB = binomial(N - 1, k); // troll sets per dwarf slice
    const SymIndex      idx(k);
    const std::uint64_t per_side = idx.per_side();
    const std::uint64_t S        = idx.size();
    if (t.size() != S) throw std::runtime_error("table size does not match k");

    // D4 tables, hoisted: the scan touches perm[] once per image of every
    // captured position.
    const int* perm[8];
    for (int u = 0; u < 8; ++u) perm[u] = sym_perm(u);
    const int* canon = sym_canon();

    // The dwarf-slice representatives, in index order, and for each the second
    // transform that fixes it. That transform is the twin-slot rule: a rep on a
    // mirror axis leaves the class of (rep, T) stored at two slots, (rep, T) and
    // (rep, t2.T), and only the lower-ranking one may be counted or the class
    // contributes twice.
    std::vector<int> reps, twin;
    for (int i = 0; i < N; ++i)
        if (canon[i] == i) {
            reps.push_back(i);
            int t2 = -1;
            for (int u = 1; u < 8 && t2 < 0; ++u)
                if (perm[u][i] == i) t2 = u;
            twin.push_back(t2);
        }

    CoverResult res;
    res.k             = k;
    res.dwarf_squares = D;
    res.configs       = NC;
    res.by_class.assign(std::size_t(D) + 1, 0);
    res.by_config.assign(std::size_t(D) + 1, 0);
    CoverBest best;

    const std::uint64_t NB = t.block_count();
    const auto          t0 = sclock::now();

    for (int s = 0; s < shards; ++s) {
        const std::uint64_t rlo  = NC * std::uint64_t(s) / std::uint64_t(shards);
        const std::uint64_t rhi  = NC * std::uint64_t(s + 1) / std::uint64_t(shards);
        const std::uint64_t span = rhi - rlo;

        // One byte per configuration in this shard's rank window: the captured
        // dwarf squares of the canonical configuration ranking there (at most
        // 164-k, so a byte is enough and an overflow would be a bug, checked in
        // the reduction). Anonymous rather than a vector so it is not zeroed
        // twice, and MADV_HUGEPAGE because at k=6 it is 6 million 4 KiB pages
        // taking uniformly scattered writes -- a TLB problem before a bandwidth
        // one, exactly as for the materialized value region.
        void* mem = ::mmap(nullptr, span, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mem == MAP_FAILED)
            throw std::runtime_error("cannot allocate " + std::to_string(span) +
                                     " bytes of cover counters (try more shards)");
#ifdef MADV_HUGEPAGE
        ::madvise(mem, span, MADV_HUGEPAGE);
#endif
        std::uint8_t* cnt = static_cast<std::uint8_t*>(mem);

        // ---- scan: stream the troll-to-move half, scatter into cnt ----
        std::atomic<std::uint64_t> next{0}, done{0}, pairs{0};
        constexpr std::uint64_t    GRAB = 64; // blocks per grab
        const std::uint64_t        b0   = per_side >> CT_BLOCK_SHIFT;

        auto scan_worker = [&](unsigned tid) {
            int           c[MAX_K] = {}, T[MAX_K] = {};
            std::uint64_t rank[8];
            int           dw[8];
            std::uint64_t local_pairs = 0;
            for (;;) {
                const std::uint64_t g = next.fetch_add(GRAB, std::memory_order_relaxed);
                if (b0 + g >= NB) break;
                const std::uint64_t lo = b0 + g, hi = std::min(NB, lo + GRAB);
                for (std::uint64_t b = lo; b < hi; ++b) {
                    const std::uint64_t p0 = std::max(per_side, b << CT_BLOCK_SHIFT);
                    const std::uint64_t p1 = std::min(S, (b + 1) << CT_BLOCK_SHIFT);
                    if (p0 >= p1) continue;
                    const std::uint64_t* words = t.value_block(b);

                    // Where this block starts in the (dwarf slice, troll set)
                    // enumeration: one unrank, then the odometer carries it.
                    std::uint64_t pos = p0 - per_side;
                    std::uint64_t wi  = pos / CB;
                    std::uint64_t r   = pos - wi * CB;
                    int           w   = reps[wi];
                    comb_unrank(r, k, N - 1, c);

                    for (std::uint64_t p = p0; p < p1; ++p) {
                        // Labels skip the dwarf square, monotonically, so the
                        // set stays sorted.
                        for (int j = 0; j < k; ++j) T[j] = c[j] >= w ? c[j] + 1 : c[j];

                        const std::uint64_t o    = p & (CT_BLOCK_POS - 1);
                        const unsigned      code =
                            unsigned(words[o >> 5] >> ((o & 31) << 1)) & 3u;
                        // Even codes are -4k and -4(k-1): the dwarf is captured
                        // in the end, with or without a hurl on the way.
                        if ((code & 1u) == 0) {
                            for (int u = 0; u < 8; ++u) {
                                rank[u] = image_rank(perm[u], T, k);
                                dw[u]   = perm[u][w];
                            }
                            const int tw = twin[wi];
                            if (tw < 0 || rank[tw] >= rank[0]) {
                                std::uint64_t best_r = rank[0];
                                for (int u = 1; u < 8; ++u)
                                    best_r = std::min(best_r, rank[u]);
                                // The distinct dwarf squares the transforms
                                // reaching the canonical configuration produce:
                                // exactly this class's contribution to it.
                                int m = 0, seen[8];
                                for (int u = 0; u < 8; ++u)
                                    if (rank[u] == best_r) {
                                        bool dup = false;
                                        for (int i = 0; i < m; ++i)
                                            if (seen[i] == dw[u]) { dup = true; break; }
                                        if (!dup) seen[m++] = dw[u];
                                    }
                                if (best_r >= rlo && best_r < rhi)
                                    std::atomic_ref<std::uint8_t>(cnt[best_r - rlo])
                                        .fetch_add(std::uint8_t(m),
                                                   std::memory_order_relaxed);
                                if (s == 0) { // the class's whole orbit, counted once
                                    int orb = 0;
                                    for (int u = 0; u < 8; ++u) {
                                        bool dup = false;
                                        for (int v = 0; v < u; ++v)
                                            if (rank[v] == rank[u] && dw[v] == dw[u]) {
                                                dup = true; break;
                                            }
                                        if (!dup) ++orb;
                                    }
                                    local_pairs += std::uint64_t(orb);
                                }
                            }
                        }

                        if (++r == CB) { // next dwarf slice
                            r = 0;
                            if (++wi < reps.size()) {
                                w = reps[wi];
                                for (int j = 0; j < k; ++j) c[j] = j;
                            }
                        } else {
                            comb_next(c, k, N - 1);
                        }
                    }
                }
                const std::uint64_t d =
                    done.fetch_add(hi - lo, std::memory_order_relaxed) + (hi - lo);
                // Every 2%, from whichever thread crosses the mark.
                const std::uint64_t step = std::max<std::uint64_t>(1, (NB - b0) / 50);
                if (verbose && d / step != (d - (hi - lo)) / step)
                    std::cout << "  ... scan " << d << " / " << (NB - b0) << " blocks, "
                              << ms_since(t0) << " ms\n" << std::flush;
            }
            pairs.fetch_add(local_pairs, std::memory_order_relaxed);
        };
        {
            std::vector<std::jthread> pool;
            pool.reserve(nt - 1);
            for (unsigned tid = 1; tid < nt; ++tid) pool.emplace_back(scan_worker, tid);
            scan_worker(0);
        }
        if (s == 0) res.caught_pairs_scan = pairs.load();

        // ---- reduce: read the counters back in configuration order ----
        std::atomic<std::uint64_t> cursor{0};
        constexpr std::uint64_t    RGRAB = 1 << 20; // ranks per grab
        std::vector<CoverBest>     tbest(nt);
        std::vector<std::vector<std::uint64_t>> tclass(nt), tconfig(nt);
        std::vector<std::uint64_t> tclasses(nt, 0), tpairs(nt, 0);
        std::atomic<bool>          overflow{false};

        auto reduce_worker = [&](unsigned tid) {
            tclass[tid].assign(std::size_t(D) + 1, 0);
            tconfig[tid].assign(std::size_t(D) + 1, 0);
            int           c[MAX_K] = {};
            std::uint64_t rank[8];
            for (;;) {
                const std::uint64_t g = cursor.fetch_add(RGRAB, std::memory_order_relaxed);
                if (g >= span) break;
                const std::uint64_t q0 = rlo + g, q1 = rlo + std::min(span, g + RGRAB);
                comb_unrank(q0, k, N, c);
                for (std::uint64_t q = q0; q < q1; ++q) {
                    // Canonical iff no image ranks below it -- and most
                    // configurations fail on the first image or two.
                    bool canonical = true;
                    rank[0]        = q;
                    for (int u = 1; u < 8; ++u) {
                        rank[u] = image_rank(perm[u], c, k);
                        if (rank[u] < q) { canonical = false; break; }
                    }
                    if (canonical) {
                        int orbit = 0; // distinct images = the orbit's size
                        for (int u = 0; u < 8; ++u) {
                            bool dup = false;
                            for (int v = 0; v < u; ++v)
                                if (rank[v] == rank[u]) { dup = true; break; }
                            if (!dup) ++orbit;
                        }
                        const unsigned got = cnt[q - rlo];
                        if (int(got) > D) overflow.store(true, std::memory_order_relaxed);
                        const int safe = D - int(got);
                        if (safe >= 0) {
                            tclass[tid][std::size_t(safe)] += 1;
                            tconfig[tid][std::size_t(safe)] += std::uint64_t(orbit);
                            take_best(tbest[tid], safe, std::uint64_t(orbit), q, show_max);
                        }
                        tclasses[tid] += 1;
                        tpairs[tid] += std::uint64_t(orbit) * got;
                    }
                    comb_next(c, k, N);
                }
            }
        };
        {
            std::vector<std::jthread> pool;
            pool.reserve(nt - 1);
            for (unsigned tid = 1; tid < nt; ++tid) pool.emplace_back(reduce_worker, tid);
            reduce_worker(0);
        }
        if (overflow.load())
            throw std::runtime_error("a configuration counted more captured squares "
                                     "than it has -- the orbit bookkeeping is wrong");
        for (unsigned tid = 0; tid < nt; ++tid) {
            for (std::size_t i = 0; i <= std::size_t(D); ++i) {
                res.by_class[i] += tclass[tid][i];
                res.by_config[i] += tconfig[tid][i];
            }
            res.classes += tclasses[tid];
            res.caught_pairs += tpairs[tid];
            merge_best(best, tbest[tid], show_max);
        }
        ::munmap(mem, span);
        if (verbose && shards > 1)
            std::cout << "  shard " << (s + 1) << " / " << shards << " done, "
                      << ms_since(t0) << " ms\n" << std::flush;
    }

    res.min_safe         = best.safe < 0 ? 0 : best.safe;
    res.tightest         = best.ranks;
    res.tightest_classes = best.classes;
    res.tightest_configs = best.configs;
    for (int i = D; i >= 0; --i)
        if (res.by_class[std::size_t(i)]) { res.max_safe = i; break; }
    std::ranges::sort(res.tightest);
    return res;
}

// The safe squares of one configuration, recomputed independently of the scan:
// board-based ranking through SymIndex, one probe per square. Used to print a
// tightest configuration, and as a check that its popcount is the one the scan
// counted.
static std::vector<Square> safe_squares(const TableMap& t, const SymIndex& idx, int k,
                                        const int* trolls) {
    Board base;
    for (int j = 0; j < k; ++j) base.set(nth_square(trolls[j]), Cell::Troll);
    std::vector<Square> out;
    for (int i = 0; i < num_squares(); ++i) {
        const Square s = nth_square(i);
        if (base.at(s) == Cell::Troll) continue;
        Board b = base;
        b.set(s, Cell::Dwarf);
        // The dwarf survives exactly at the two EVEN offsets from M -- M itself
        // and M+4 -- the odd ones (-1 and +3) being the two ways of ending up
        // captured. (In 2-bit codes that parity is the other way round, since
        // VAL_DEC maps code 0 to offset -1.)
        const int v = t.value[idx.rank(b, Side::Troll)];
        if (((v - (1 - 4 * k)) & 1) == 0) out.push_back(s);
    }
    return out;
}

// Board picture of one configuration: trolls, safe squares, and the squares on
// which the dwarf is hunted down.
static std::string cover_map(const std::vector<Square>& safe, int k, const int* trolls) {
    std::array<char, NUM_CELLS> g{};
    for (int r = 0; r < BOARD_DIM; ++r)
        for (int c = 0; c < BOARD_DIM; ++c)
            g[sq(r, c)] = !on_board(r, c) ? ' ' : is_stone(r, c) ? '#' : 'x';
    for (const Square s : safe) g[s] = '.';
    for (int j = 0; j < k; ++j) g[nth_square(trolls[j])] = 'T';

    std::ostringstream os;
    os << "    ";
    for (int c = 0; c < BOARD_DIM; ++c) os << std::setw(3) << file_char(c);
    os << '\n';
    for (int r = 0; r < BOARD_DIM; ++r) {
        os << std::setw(2) << rank_num(r) << ' ';
        for (int c = 0; c < BOARD_DIM; ++c) os << std::setw(3) << g[sq(r, c)];
        os << '\n';
    }
    return os.str();
}

// The safe-square histogram over configurations, as the streaming scan builds
// it -- the suite's handle on cover_scan.
static std::vector<std::uint64_t> cover_by_config(const TableMap& t, int k, unsigned nt) {
    return cover_scan(t, k, nt, 1, 0, false).by_config;
}

// The same histogram the direct way: every configuration, every dwarf square,
// one board-based probe each, with no symmetry reasoning anywhere. That is the
// point -- the scan sees each position class exactly once, from one folded
// slot, and has to reconstruct all 8 images' contributions from it, so this is
// what says the orbit bookkeeping is right. O(C(164,k) * (164-k)) probes, so
// the suite runs it at k <= 2.
static std::vector<std::uint64_t> cover_reference(const TableMap& t, int k) {
    const int      N = num_squares(), D = N - k;
    const SymIndex idx(k);
    std::vector<std::uint64_t> hist(std::size_t(D) + 1, 0);
    int                        c[MAX_K] = {};
    for (int j = 0; j < k; ++j) c[j] = j;
    do {
        hist[safe_squares(t, idx, k, c).size()] += 1;
    } while (comb_next(c, k, N));
    return hist;
}

// How much of the board k trolls can deny a lone dwarf: the histogram of safe-
// square counts over every troll configuration, and the tightest ones.
static int cmd_cover(const std::string& dir, int k, int shards, std::size_t show_max) {
    const TableMap t(ctable_path(dir, k));
    const SymIndex idx(k);
    const int      N = num_squares(), D = N - k;

    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);

    const std::uint64_t NC   = binomial(N, k);
    const std::uint64_t span = (NC + std::uint64_t(shards) - 1) / std::uint64_t(shards);
    std::cout << "cover k=" << k << ": " << NC << " troll configurations, " << D
              << " dwarf squares each, over " << (idx.size() / 2)
              << " folded troll-to-move positions\n"
              << "  " << span << " counter bytes per shard x " << shards << " shard(s), "
              << nt << " threads\n";

    const auto     t0  = sclock::now();
    const CoverResult r = cover_scan(t, k, nt, shards, show_max, true);
    const long     ms  = ms_since(t0);

    const std::uint64_t pairs = NC * std::uint64_t(D);
    std::cout << "\nscanned in " << ms << " ms\n"
              << "  configurations   " << r.configs << " (" << r.classes
              << " symmetry classes)\n"
              << "  hunted squares   " << r.caught_pairs << " of " << pairs << " ("
              << std::fixed << std::setprecision(2)
              << 100.0 * double(r.caught_pairs) / double(pairs) << "%)\n"
              << std::defaultfloat;
    // Two independent counts of the same quantity: the scan added up each
    // position class's orbit as it went, the reduction multiplied out the
    // finished counters. They disagree only if the orbit bookkeeping is wrong.
    check(r.caught_pairs == r.caught_pairs_scan,
          "cross-check: scan and reduction agree on the hunted-square count");

    // With THUD_FULL, and for a class small enough to afford it, the same
    // histogram again with no symmetry reasoning in it at all (k <= 3: the
    // reference is one probe per (configuration, dwarf square) pair).
    if (std::getenv("THUD_FULL") && NC * std::uint64_t(D) <= (1ULL << 28)) {
        const auto t1 = sclock::now();
        check(cover_reference(t, k) == r.by_config,
              "cover: streaming scan matches a direct probe of every configuration");
        std::cout << "  (direct probe: " << ms_since(t1) << " ms)\n";
    }

    std::cout << "\nsafe squares per configuration (popcount of the safe bitboard):\n"
              << "  safe   symmetry classes        configurations\n";
    for (int i = 0; i <= D; ++i)
        if (r.by_class[std::size_t(i)])
            std::cout << std::setw(6) << i << std::setw(19) << r.by_class[std::size_t(i)]
                      << std::setw(22) << r.by_config[std::size_t(i)] << '\n';
    std::cout << "\nk=" << k << ": minimum " << r.min_safe << " safe square(s) in "
              << r.tightest_configs << " configuration(s) (" << r.tightest_classes
              << " class(es)); maximum " << r.max_safe << '\n';

    int c[MAX_K] = {};
    for (std::size_t i = 0; i < r.tightest.size(); ++i) {
        comb_unrank(r.tightest[i], k, N, c);
        const std::vector<Square> safe = safe_squares(t, idx, k, c);
        std::cout << "\n[" << (i + 1) << "] " << safe.size() << " safe square(s)";
        if (int(safe.size()) != r.min_safe)
            std::cout << "  !! the scan said " << r.min_safe;
        std::cout << ":";
        for (const Square s : safe) std::cout << ' ' << coord_str(s);
        std::cout << "\n" << cover_map(safe, k, c) << "  show " << dir << " t D"
                  << (safe.empty() ? std::string("??") : coord_str(safe[0]));
        for (int j = 0; j < k; ++j) std::cout << " T" << coord_str(nth_square(c[j]));
        std::cout << '\n';
    }
    return failures == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// combine: estimating an unsolved class from two solved ones
// ---------------------------------------------------------------------------
//
// k = 7 is out of reach to solve (~17 TiB), but the question it would settle is
// narrow: do 7 trolls cover the board -- is there a placement with no safe
// square at all? `combine` estimates it without the class. Split a 7-troll
// configuration into two parts A and B that are each a solved class, and take
// the INTERSECTION of their safe sets as an estimate of the union's:
// |A| + |B| - |A n B| = 7, so 3+4 disjoint, 4+4 sharing one troll, 5+5 sharing
// three, and so on -- a shared troll does double duty in both halves.
//
// This is an estimate and not a bound, and it errs in both directions:
//
//  - too LOW (the real safe set is bigger): B's trolls can block the maneuver A
//    would have hunted with, and they add hurl targets, so the dwarf may
//    convert into a drawn smaller class and survive a square the intersection
//    calls hunted;
//  - too HIGH (the real safe set is smaller): cooperation. A u B hunts squares
//    neither half hunts alone, which is the effect that has to dominate for
//    7 trolls to cover anything at all.
//
// Which effect wins is measurable rather than arguable, because the same
// machinery aimed at 5 or 6 trolls lands in a class `cover` knows exactly:
// `combine <dir> 3 3 0` estimates k=6, whose true minimum is on record. Run the
// calibration before reading anything into a k=7 number.
//
// What it cannot do is prove a candidate. A configuration with an estimated
// empty safe set is a candidate for the targeted reachable-subgraph search that
// settles k=7 -- it is not an answer.

namespace {

// A safe set as a bitboard over the 164 square indices (3 words, 192 bits).
struct SafeBits {
    std::uint64_t w[3];
};

inline int and_popcount(const std::uint64_t a[3], const std::uint64_t b[3]) {
    return std::popcount(a[0] & b[0]) + std::popcount(a[1] & b[1]) +
           std::popcount(a[2] & b[2]);
}
inline bool intersects(const std::uint64_t a[3], const std::uint64_t b[3]) {
    return ((a[0] & b[0]) | (a[1] & b[1]) | (a[2] & b[2])) != 0;
}

// One entry of a group's list. The safe board is fetched from the class array;
// `own` is the part's trolls OUTSIDE the shared set, which is all the overlap
// test needs and which the enumeration hands over for free -- the group is
// walked as combinations of the available squares, so the troll set is the loop
// variable and nothing is ever unranked. That is why the per-configuration
// array stays 24 bytes and the masks live only in the buffer that uses them.
struct GroupEntry {
    std::uint64_t safe[3];
    std::uint64_t own[3];
};

// A winning split, keyed on the configuration it builds rather than on itself.
// One target configuration decomposes many ways -- 42 under 6+6 sharing 5, 140
// under 4+4 sharing 1 -- so a raw pair count says almost nothing about how many
// distinct candidates were found. Deduplicating on the CANONICAL rank of the
// union collapses those, and collapses symmetry images with them.
struct BestPair {
    std::uint64_t canon;      // canonical colex rank of A u B: the identity
    std::uint64_t rank_a, rank_b; // the split that found it, in its own frame
};

// Distinct configurations kept per thread. Small on purpose: this is a
// candidate list for a follow-up search, not a census, and the dedup is a
// linear scan. Saturating it is reported rather than hidden.
inline constexpr std::size_t PAIR_KEEP = 256;

struct PairBest {
    int                    score = -1;
    std::uint64_t          count = 0; // pairs, not configurations
    std::vector<BestPair>  hits;
    bool                   saturated = false;
};

// The union of two parts, and the canonical rank that identifies it.
std::uint64_t union_of(std::uint64_t ra, int ka, std::uint64_t rb, int kb,
                       const int* const* perm, int* uni, int& nu) {
    int ca[MAX_K] = {}, cb[MAX_K] = {};
    comb_unrank(ra, ka, num_squares(), ca);
    comb_unrank(rb, kb, num_squares(), cb);
    nu = 0;
    for (int i = 0, j = 0; i < ka || j < kb;) {
        const int v = (j >= kb || (i < ka && ca[i] <= cb[j])) ? ca[i] : cb[j];
        if (i < ka && ca[i] == v) ++i;
        if (j < kb && cb[j] == v) ++j;
        uni[nu++] = v;
    }
    std::uint64_t best = comb_rank(uni, nu);
    for (int u = 1; u < 8; ++u) best = std::min(best, image_rank(perm[u], uni, nu));
    return best;
}

void take_pair(PairBest& b, int score, std::uint64_t ra, std::uint64_t rb,
               int ka, int kb, const int* const* perm) {
    if (b.score >= 0 && score > b.score) return;
    if (b.score < 0 || score < b.score) {
        b.score = score;
        b.count = 0;
        b.hits.clear();
        b.saturated = false;
    }
    ++b.count;
    // Gate the canonicalization on there being room, so a plateau costs at most
    // PAIR_KEEP of them per score level rather than one per tying pair.
    if (b.hits.size() >= PAIR_KEEP) { b.saturated = true; return; }
    int                 uni[MAX_K] = {}, nu = 0;
    const std::uint64_t c = union_of(ra, ka, rb, kb, perm, uni, nu);
    for (const BestPair& h : b.hits)
        if (h.canon == c) return;
    b.hits.push_back({c, ra, rb});
}

void merge_pair(PairBest& into, const PairBest& b) {
    if (b.score < 0) return;
    if (into.score < 0 || b.score < into.score) { into = b; return; }
    if (b.score != into.score) return;
    into.count += b.count;
    into.saturated = into.saturated || b.saturated;
    for (const BestPair& h : b.hits) {
        if (into.hits.size() >= PAIR_KEEP) { into.saturated = true; break; }
        bool dup = false;
        for (const BestPair& e : into.hits)
            if (e.canon == h.canon) { dup = true; break; }
        if (!dup) into.hits.push_back(h);
    }
}

} // namespace

// The safe bitboard of every configuration of class k, indexed by the
// configuration's colex rank over the 164 squares.
//
// Built by direct probing rather than out of `cover`'s streaming scan, on
// purpose: it shares no symmetry reasoning with it, so the two agreeing on the
// popcount histogram is a real check rather than a restatement. The values have
// to be materialized first -- successor-free as this is, the 164 probes of one
// configuration still scatter across the whole index, since the dwarf square is
// the slowest-varying coordinate.
static std::vector<SafeBits> build_safe_bits_probe(TableMap& t, int k, unsigned nt) {
    const int           N  = num_squares();
    const int           M  = 1 - 4 * k;
    const std::uint64_t NC = binomial(N, k);
    const SymIndex      idx(k);
    t.materialize_values(nt);

    std::vector<SafeBits>      out(NC);
    std::atomic<std::uint64_t> cursor{0};
    constexpr std::uint64_t    GRAB = 1 << 14;

    auto worker = [&] {
        int c[MAX_K] = {};
        for (;;) {
            const std::uint64_t g = cursor.fetch_add(GRAB, std::memory_order_relaxed);
            if (g >= NC) break;
            const std::uint64_t q0 = g, q1 = std::min(NC, g + GRAB);
            comb_unrank(q0, k, N, c);
            for (std::uint64_t q = q0; q < q1; ++q) {
                SafeBits b{};
                for (int d = 0, j = 0; d < N; ++d) {
                    if (j < k && c[j] == d) { ++j; continue; } // a troll stands here
                    const int v = t.value[idx.rank_pieces(d, c, k, Side::Troll)];
                    // Even offsets from M are the two values in which the dwarf
                    // is never captured (see safe_squares).
                    if (((v - M) & 1) == 0) b.w[d >> 6] |= 1ULL << (d & 63);
                }
                out[q] = b;
                comb_next(c, k, N);
            }
        }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned i = 1; i < nt; ++i) pool.emplace_back(worker);
        worker();
    }
    return out;
}

// The same bitboards, filled by an index-ordered streaming pass instead: one
// decompression per block, and no materialized value region at all. That is the
// difference between needing the board array and needing the board array plus
// 2 bits per position of the class -- 550 GiB against 838 GiB at k = 6, which
// is what decides whether 6+6 sharing 5 fits a machine.
//
// The fill is far simpler than `cover`'s counter fill, for one reason: setting
// a bit is IDEMPOTENT. Each slot's 8 images are delivered unconditionally, so
// neither of the two traps that make the counter version delicate applies --
// a class stored at two slots (the twin-slot rule) just writes the same bits
// twice, and a configuration with a stabilizer just receives an image more than
// once. There is no multiplicity to get right and nothing to deduplicate.
static std::vector<SafeBits> build_safe_bits_scan(const TableMap& t, int k, unsigned nt) {
    const int           N  = num_squares();
    const std::uint64_t NC = binomial(N, k);
    const std::uint64_t CB = binomial(N - 1, k);
    const SymIndex      idx(k);
    const std::uint64_t per_side = idx.per_side(), S = idx.size();
    if (t.size() != S) throw std::runtime_error("table size does not match k");

    const int* perm[8];
    for (int u = 0; u < 8; ++u) perm[u] = sym_perm(u);
    const int*       canon = sym_canon();
    std::vector<int> reps;
    for (int i = 0; i < N; ++i)
        if (canon[i] == i) reps.push_back(i);

    std::vector<SafeBits> out(NC);
    const std::uint64_t   NB = t.block_count();
    const std::uint64_t   b0 = per_side >> CT_BLOCK_SHIFT;

    std::atomic<std::uint64_t> next{0};
    constexpr std::uint64_t    GRAB = 64; // blocks per grab

    auto worker = [&] {
        int c[MAX_K] = {}, T[MAX_K] = {};
        for (;;) {
            const std::uint64_t g = next.fetch_add(GRAB, std::memory_order_relaxed);
            if (b0 + g >= NB) break;
            const std::uint64_t lo = b0 + g, hi = std::min(NB, lo + GRAB);
            for (std::uint64_t b = lo; b < hi; ++b) {
                const std::uint64_t p0 = std::max(per_side, b << CT_BLOCK_SHIFT);
                const std::uint64_t p1 = std::min(S, (b + 1) << CT_BLOCK_SHIFT);
                if (p0 >= p1) continue;
                const std::uint64_t* words = t.value_block(b);

                std::uint64_t pos = p0 - per_side;
                std::uint64_t wi  = pos / CB;
                std::uint64_t r   = pos - wi * CB;
                int           w   = reps[wi];
                comb_unrank(r, k, N - 1, c);

                for (std::uint64_t p = p0; p < p1; ++p) {
                    for (int j = 0; j < k; ++j) T[j] = c[j] >= w ? c[j] + 1 : c[j];
                    const std::uint64_t o    = p & (CT_BLOCK_POS - 1);
                    const unsigned      code = unsigned(words[o >> 5] >> ((o & 31) << 1)) & 3u;
                    // Odd codes are M and M+4: the dwarf is never captured.
                    if (code & 1u)
                        for (int u = 0; u < 8; ++u) {
                            const std::uint64_t rk = image_rank(perm[u], T, k);
                            const int           d  = perm[u][w];
                            std::atomic_ref<std::uint64_t>(out[rk].w[d >> 6])
                                .fetch_or(1ULL << (d & 63), std::memory_order_relaxed);
                        }

                    if (++r == CB) { // next dwarf slice
                        r = 0;
                        if (++wi < reps.size()) {
                            w = reps[wi];
                            for (int j = 0; j < k; ++j) c[j] = j;
                        }
                    } else {
                        comb_next(c, k, N - 1);
                    }
                }
            }
        }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned i = 1; i < nt; ++i) pool.emplace_back(worker);
        worker();
    }
    return out;
}

// The scan by default: it is both smaller (no materialized values) and less
// work (one pass over the troll-to-move half against 164 probes per
// configuration). THUD_COMBINE_PROBE=1 selects the probing builder, which is
// what the suite checks the scan against.
static std::vector<SafeBits> build_safe_bits(TableMap& t, int k, unsigned nt) {
    if (std::getenv("THUD_COMBINE_PROBE")) return build_safe_bits_probe(t, k, nt);
    return build_safe_bits_scan(t, k, nt);
}

// The popcount histogram of the built bitboards -- the same quantity `cover`
// reports as by_config, reached without a single symmetry argument. The suite
// checks the two against each other.
static std::vector<std::uint64_t> safe_bits_by_config(const std::string& path, int k,
                                                      unsigned nt, bool scan) {
    TableMap                    t(path);
    const std::vector<SafeBits> b =
        scan ? build_safe_bits_scan(t, k, nt) : build_safe_bits_probe(t, k, nt);
    std::vector<std::uint64_t>  hist(std::size_t(num_squares() - k) + 1, 0);
    for (const SafeBits& s : b)
        hist[std::size_t(std::popcount(s.w[0]) + std::popcount(s.w[1]) +
                         std::popcount(s.w[2]))] += 1;
    return hist;
}

// Fill list entries [lo, hi) for one group: combinations of `r` squares drawn
// from `avail` (the N-s squares the shared set leaves), merged with the shared
// set into the full configuration whose board is looked up.
static void build_group_list(const std::vector<SafeBits>& boards, int k, int s,
                             const int* shared, const int* avail, int NR, int r,
                             std::uint64_t lo, std::uint64_t hi, GroupEntry* out,
                             std::uint64_t* ranks) {
    int c[MAX_K] = {}, own[MAX_K] = {}, full[MAX_K] = {};
    comb_unrank(lo, r, NR, c);
    for (std::uint64_t q = lo; q < hi; ++q) {
        for (int j = 0; j < r; ++j) own[j] = avail[c[j]];
        // Both halves are ascending, so the configuration is a plain merge.
        for (int i = 0, a = 0, b = 0; i < k; ++i)
            full[i] = (a < s && (b >= r || shared[a] < own[b])) ? shared[a++] : own[b++];
        const std::uint64_t rk = comb_rank(full, k);
        GroupEntry&         e  = out[q - lo];
        e.safe[0] = boards[rk].w[0];
        e.safe[1] = boards[rk].w[1];
        e.safe[2] = boards[rk].w[2];
        e.own[0] = e.own[1] = e.own[2] = 0;
        for (int j = 0; j < r; ++j) e.own[own[j] >> 6] |= 1ULL << (own[j] & 63);
        ranks[q - lo] = rk;
        comb_next(c, r, NR);
    }
}

// Score every pair (A in [alo, ahi) of list A, B anywhere in list B) whose
// parts meet only in the shared set. A is restricted to configurations that are
// D4-canonical: the transform taking any pair's A to canonical form carries B
// and the shared trolls with it, so every pair is still reached up to symmetry,
// for an eighth of the work.
// The B list is streamed once per A and is tens of MB (34 MB for the 4+4
// groups), which looks like it ought to be bandwidth-bound -- so it was tiled,
// holding 32 A entries in L1 and streaming B once per tile instead of once per
// A. It measured 3% SLOWER (3+3 disjoint on 24 threads: 35.2 s tiled against
// 34.3 s plain): the access is perfectly sequential and the prefetcher already
// covers it, so the loop is on its arithmetic, not on memory. Left plain.
static void score_pairs(const GroupEntry* la, const std::uint64_t* ranks_a,
                        std::uint64_t alo, std::uint64_t ahi, const GroupEntry* lb,
                        const std::uint64_t* ranks_b, std::uint64_t nb,
                        const int* const* perm, int ka, int kb, PairBest& best) {
    int c[MAX_K] = {};
    for (std::uint64_t i = alo; i < ahi; ++i) {
        const std::uint64_t rka = ranks_a[i];
        comb_unrank(rka, ka, num_squares(), c);
        bool canonical = true;
        for (int u = 1; u < 8 && canonical; ++u)
            if (image_rank(perm[u], c, ka) < rka) canonical = false;
        if (!canonical) continue;

        const GroupEntry& a = la[i];
        for (std::uint64_t j = 0; j < nb; ++j) {
            const GroupEntry& b = lb[j];
            if (intersects(a.own, b.own)) continue; // the union would be smaller
            const int score = and_popcount(a.safe, b.safe);
            if (best.score < 0 || score <= best.score)
                take_pair(best, score, rka, ranks_b[j], ka, kb, perm);
        }
    }
}

// Estimate class ka+kb-s by combining two solved classes.
static int cmd_combine(const std::string& dir, int ka, int kb, int s,
                       std::size_t show_max) {
    if (s < 0 || s >= ka || s >= kb)
        throw std::runtime_error("the shared count must be below both part sizes");
    const int target = ka + kb - s;
    const int N      = num_squares();

    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);

    const int           ra = ka - s, rb = kb - s;
    const int           NR = N - s;
    const std::uint64_t NG = binomial(N, s);       // shared sets
    const std::uint64_t na = binomial(NR, ra);     // list sizes per group
    const std::uint64_t nb = binomial(NR, rb);
    const bool          same = (ka == kb);

    std::cout << "combine k=" << ka << " + k=" << kb << " sharing " << s
              << " troll(s) -> an estimate for k=" << target << "\n"
              << "  " << NG << " shared set(s) x " << na
              << (same ? "" : (" x " + std::to_string(nb))) << " part(s), "
              << nt << " threads\n";

    // Each table is scoped to its build. build_safe_bits materializes the value
    // region to probe it, and that region is dead the moment the bitboards
    // exist -- but it lives in the TableMap, so a table left open holds it for
    // the whole search. At k = 6 that is 287 GiB standing next to a 550 GiB
    // board array, and the difference between a 900 GB peak and a 591 GB one.
    const auto            t0 = sclock::now();
    std::vector<SafeBits> boards_a;
    { TableMap ta(ctable_path(dir, ka)); boards_a = build_safe_bits(ta, ka, nt); }
    std::vector<SafeBits> boards_b_store;
    if (!same) {
        TableMap tb(ctable_path(dir, kb));
        boards_b_store = build_safe_bits(tb, kb, nt);
    }
    const std::vector<SafeBits>& boards_b = same ? boards_a : boards_b_store;
    std::cout << "  built " << boards_a.size() << (same ? "" : " + ") << ' '
              << (same ? std::string() : std::to_string(boards_b.size()))
              << " safe bitboards in " << ms_since(t0) << " ms\n" << std::flush;

    const int* perm[8];
    for (int u = 0; u < 8; ++u) perm[u] = sym_perm(u);

    std::vector<PairBest> tbest(nt);
    // Per-thread group buffers pay off only while they are small; past that the
    // group is processed alone with one shared pair of lists, which is also the
    // only workable shape when there are fewer groups than threads (s = 0 has
    // exactly one).
    const std::uint64_t group_bytes = (na + (same ? 0 : nb)) * sizeof(GroupEntry);
    const bool group_parallel = NG >= nt && group_bytes * nt <= (1ULL << 30);
    std::cout << "  " << (group_parallel ? "one group per thread" : "one group at a time")
              << ", " << (group_bytes >> 20) << " MiB of list per group\n" << std::flush;

    auto make_avail = [&](const int* shared, int* avail) {
        for (int i = 0, j = 0, o = 0; i < N; ++i) {
            if (j < s && shared[j] == i) { ++j; continue; }
            avail[o++] = i;
        }
    };

    if (group_parallel) {
        std::atomic<std::uint64_t> next{0}, done{0};
        auto worker = [&](unsigned tid) {
            std::vector<GroupEntry>    la(na), lb(same ? 0 : nb);
            std::vector<std::uint64_t> rka(na), rkb(same ? 0 : nb);
            int                        shared[MAX_K] = {}, avail[192] = {};
            for (;;) {
                const std::uint64_t g = next.fetch_add(1, std::memory_order_relaxed);
                if (g >= NG) break;
                comb_unrank(g, s, N, shared);
                make_avail(shared, avail);
                build_group_list(boards_a, ka, s, shared, avail, NR, ra, 0, na,
                                 la.data(), rka.data());
                if (!same)
                    build_group_list(boards_b, kb, s, shared, avail, NR, rb, 0, nb,
                                     lb.data(), rkb.data());
                score_pairs(la.data(), rka.data(), 0, na,
                            same ? la.data() : lb.data(),
                            same ? rka.data() : rkb.data(), same ? na : nb, perm, ka,
                            kb, tbest[tid]);
                const std::uint64_t d = done.fetch_add(1, std::memory_order_relaxed) + 1;
                const std::uint64_t step = std::max<std::uint64_t>(1, NG / 20);
                // Whichever thread crosses the mark reports it. Testing
                // `tid == 0 && d % step == 0` instead makes an hour-long run
                // silent: `d` is the gang's shared count, so thread 0 sees only
                // its own scattered 1/nt of the values and lands on an exact
                // multiple by luck -- at 930 M groups, essentially never.
                if (d / step != (d - 1) / step)
                    std::cout << "  ... " << d << " / " << NG << " groups, "
                              << ms_since(t0) << " ms\n" << std::flush;
            }
        };
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned i = 1; i < nt; ++i) pool.emplace_back(worker, i);
        worker(0);
    } else {
        std::vector<GroupEntry>    la(na), lb(same ? 0 : nb);
        std::vector<std::uint64_t> rka(na), rkb(same ? 0 : nb);
        int                        shared[MAX_K] = {}, avail[192] = {};
        for (std::uint64_t g = 0; g < NG; ++g) {
            comb_unrank(g, s, N, shared);
            make_avail(shared, avail);
            { // both lists, filled in stripes across the gang
                std::vector<std::jthread> pool;
                pool.reserve(nt - 1);
                auto fill = [&](unsigned i) {
                    const std::uint64_t lo = na * i / nt, hi = na * (i + 1) / nt;
                    if (lo < hi)
                        build_group_list(boards_a, ka, s, shared, avail, NR, ra, lo, hi,
                                         la.data() + lo, rka.data() + lo);
                    if (!same) {
                        const std::uint64_t l2 = nb * i / nt, h2 = nb * (i + 1) / nt;
                        if (l2 < h2)
                            build_group_list(boards_b, kb, s, shared, avail, NR, rb, l2,
                                             h2, lb.data() + l2, rkb.data() + l2);
                    }
                };
                for (unsigned i = 1; i < nt; ++i) pool.emplace_back(fill, i);
                fill(0);
            }
            std::atomic<std::uint64_t> cursor{0};
            // Sized so the gang gets several chunks each even for a short A
            // list: at a fixed 4096 the 13,366-entry list of a 2+4 split came
            // to four chunks, and twenty of the twenty-four threads sat idle
            // (300 s for a third of 3+3's pairs, which took 35 s).
            const std::uint64_t CHUNK =
                std::clamp<std::uint64_t>(na / (nt * 8ULL), 1, 1ULL << 12);
            // With one group the per-group line never fires, which left a
            // shared = 0 search silent for its whole run (36 minutes for 3+4).
            // Report the A list instead, from whichever thread crosses a mark.
            std::atomic<std::uint64_t> adone{0};
            const std::uint64_t        astep = std::max<std::uint64_t>(1, na / 20);
            auto worker = [&](unsigned tid) {
                for (;;) {
                    const std::uint64_t lo =
                        cursor.fetch_add(CHUNK, std::memory_order_relaxed);
                    if (lo >= na) break;
                    const std::uint64_t hi = std::min(na, lo + CHUNK);
                    score_pairs(la.data(), rka.data(), lo, hi,
                                same ? la.data() : lb.data(),
                                same ? rka.data() : rkb.data(), same ? na : nb, perm,
                                ka, kb, tbest[tid]);
                    if (NG == 1) {
                        const std::uint64_t d =
                            adone.fetch_add(hi - lo, std::memory_order_relaxed) + (hi - lo);
                        if (d / astep != (d - (hi - lo)) / astep)
                            std::cout << "  ... " << d << " / " << na << " parts, "
                                      << ms_since(t0) << " ms\n" << std::flush;
                    }
                }
            };
            std::vector<std::jthread> pool;
            pool.reserve(nt - 1);
            for (unsigned i = 1; i < nt; ++i) pool.emplace_back(worker, i);
            worker(0);
            if (NG > 1 && (g + 1) % std::max<std::uint64_t>(1, NG / 20) == 0)
                std::cout << "  ... " << (g + 1) << " / " << NG << " groups, "
                          << ms_since(t0) << " ms\n" << std::flush;
        }
    }

    PairBest best;
    for (const PairBest& b : tbest) merge_pair(best, b);
    std::cout << "\nsearched in " << ms_since(t0) << " ms\n";
    if (best.score < 0) { std::cout << "no admissible pair\n"; return 1; }

    std::cout << "k=" << target << " estimate: minimum " << best.score
              << " safe square(s), from " << best.count << " split(s) of "
              << (best.saturated ? "at least " : "") << best.hits.size()
              << " distinct configuration(s)\n";
    if (best.saturated)
        std::cout << "  (the candidate list is capped at " << PAIR_KEEP << ")\n";

    // Every distinct winning configuration, up to show_max of them: the split
    // that found it, the union, and the safe set the estimate is the size of.
    const std::size_t shown = std::min(show_max, best.hits.size());
    for (std::size_t i = 0; i < shown; ++i) {
        const BestPair& h = best.hits[i];
        int             ca[MAX_K] = {}, cb[MAX_K] = {}, uni[MAX_K] = {}, nu = 0;
        comb_unrank(h.rank_a, ka, N, ca);
        comb_unrank(h.rank_b, kb, N, cb);
        union_of(h.rank_a, ka, h.rank_b, kb, perm, uni, nu);

        const SafeBits&     sa = boards_a[h.rank_a];
        const SafeBits&     sb = boards_b[h.rank_b];
        std::vector<Square> safe;
        for (int q = 0; q < N; ++q)
            if (((sa.w[q >> 6] & sb.w[q >> 6]) >> (q & 63)) & 1u)
                safe.push_back(nth_square(q));

        std::cout << "\n[" << (i + 1) << " of " << best.hits.size() << "] " << nu
                  << " trolls, " << safe.size() << " estimated safe";
        if (int(safe.size()) != best.score)
            std::cout << "  !! the search said " << best.score;
        std::cout << " (parts: " << ka << " trolls with "
                  << (std::popcount(sa.w[0]) + std::popcount(sa.w[1]) +
                      std::popcount(sa.w[2]))
                  << " safe, " << kb << " with "
                  << (std::popcount(sb.w[0]) + std::popcount(sb.w[1]) +
                      std::popcount(sb.w[2]))
                  << "):";
        for (const Square q : safe) std::cout << ' ' << coord_str(q);
        std::cout << '\n' << cover_map(safe, nu, uni) << "  show " << dir << " t D"
                  << (safe.empty() ? std::string("??") : coord_str(safe[0]));
        for (int j = 0; j < nu; ++j) std::cout << " T" << coord_str(nth_square(uni[j]));
        std::cout << "\n  split:";
        for (int j = 0; j < ka; ++j) std::cout << " T" << coord_str(nth_square(ca[j]));
        std::cout << "  |";
        for (int j = 0; j < kb; ++j) std::cout << " T" << coord_str(nth_square(cb[j]));
        std::cout << '\n';
    }
    if (best.hits.size() > shown)
        std::cout << "\n(" << (best.hits.size() - shown)
                  << " further configuration(s) not shown; raise show_max)\n";
    return 0;
}

static void parse_coord(const std::string& s, int& r, int& c); // defined below

// Inspect one candidate configuration of n trolls through the n parts of size
// n-1 that `combine` estimates it from: verify the estimate against the tables
// directly, and show what the trolls are actually doing on each square they
// deny. A square the estimate calls hunted is hunted in both halves of some
// split, but the DEPTH is what says whether that is a one-move kill zone or a
// long cage, so each such square is labelled with the shortest DTC any part
// achieves on it.
//
// One caveat on reading those numbers: DTC counts plies to the next CAPTURE,
// not to the dwarf's death. At the two even offsets the dwarf survives, and at
// M+3 it hurls a troll first and is caught later in the smaller class -- so a
// square labelled 1 whose value is M+3 means "the dwarf takes a troll at once",
// not "the dwarf dies at once". The two are counted separately below.
static int cmd_candidate(const std::string& dir, const std::vector<std::string>& tokens) {
    // Trolls only -- the dwarf is what gets placed on every other square, so
    // parse_pieces' "exactly one dwarf" contract is the wrong one here.
    Board board;
    for (std::string tok : tokens) {
        while (!tok.empty() && (tok.back() == ',' || std::isspace((unsigned char)tok.back())))
            tok.pop_back();
        if (tok.empty()) continue;
        if (std::toupper(static_cast<unsigned char>(tok[0])) != 'T')
            throw std::runtime_error("give troll squares only, e.g. Th13: " + tok);
        int r = 0, c = 0;
        parse_coord(tok.substr(1), r, c);
        if (!on_board(r, c)) throw std::runtime_error("off-board square in " + tok);
        if (is_stone(r, c))
            throw std::runtime_error("the Thudstone cannot be occupied: " + tok);
        if (board.at(r, c) != Cell::Empty)
            throw std::runtime_error("two trolls on the same square: " + tok);
        board.set(r, c, Cell::Troll);
    }
    const int N = num_squares();

    std::vector<int> tr;
    for (int i = 0; i < N; ++i)
        if (board.at(nth_square(i)) == Cell::Troll) tr.push_back(i);
    const int n = static_cast<int>(tr.size());
    if (n < 2) throw std::runtime_error("need at least two trolls");
    const int kp = n - 1; // the part size the estimate is built from

    const TableMap t(ctable_path(dir, kp));
    const SymIndex idx(kp);
    const int      M = 1 - 4 * kp;

    std::cout << "candidate: " << n << " trolls, estimated through the " << n
              << " parts of " << kp << "\n\n";

    // Per part (drop troll i): is each square hunted, and at what DTC.
    std::vector<std::vector<char>> hunted(n, std::vector<char>(N, 0));
    std::vector<std::vector<int>>  depth(n, std::vector<int>(N, 0));
    std::vector<std::vector<char>> converts(n, std::vector<char>(N, 0));
    std::vector<int>               part_safe(n, 0);
    for (int i = 0; i < n; ++i) {
        int part[MAX_K], pc = 0;
        for (int j = 0; j < n; ++j)
            if (j != i) part[pc++] = tr[j];
        for (int d = 0; d < N; ++d) {
            bool on_troll = false;
            for (int j = 0; j < pc; ++j) on_troll = on_troll || part[j] == d;
            if (on_troll) continue;
            const std::uint64_t code = idx.rank_pieces(d, part, pc, Side::Troll);
            const int           v    = t.value[code];
            if (((v - M) & 1) == 0) { ++part_safe[i]; continue; } // dwarf survives
            hunted[i][d]   = 1;
            depth[i][d]    = int(t.dtc[code]);
            converts[i][d] = (v == M + 3); // hurls a troll, then is caught
        }
    }

    // The estimate itself: the smallest intersection over every pair of parts.
    int best = N + 1, bi = 0, bj = 1, ties = 0;
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j) {
            int m = 0;
            for (int d = 0; d < N; ++d)
                if (!hunted[i][d] && !hunted[j][d] && board.at(nth_square(d)) != Cell::Troll)
                    ++m;
            if (m < best) { best = m; bi = i; bj = j; ties = 1; }
            else if (m == best) ++ties;
        }
    std::cout << "estimate = " << best << " safe square(s), from " << ties
              << " of the " << (n * (n - 1) / 2) << " part pairs; best drops T"
              << coord_str(nth_square(tr[bi])) << " / T" << coord_str(nth_square(tr[bj]))
              << " (parts safe: " << part_safe[bi] << " and " << part_safe[bj] << ")\n";
    std::cout << "safe:";
    for (int d = 0; d < N; ++d)
        if (!hunted[bi][d] && !hunted[bj][d] && board.at(nth_square(d)) != Cell::Troll)
            std::cout << ' ' << coord_str(nth_square(d));
    std::cout << "\n\n";

    // The map: '.' where the estimate leaves the dwarf alive, otherwise the
    // shortest DTC any single part achieves on that square.
    std::array<std::string, NUM_CELLS> cell;
    std::map<int, int>                 hist;
    int                                imm = 0, conv = 0, deep = 0;
    for (int r = 0; r < BOARD_DIM; ++r)
        for (int c = 0; c < BOARD_DIM; ++c)
            cell[sq(r, c)] = !on_board(r, c) ? " " : is_stone(r, c) ? "#" : "?";
    for (int d = 0; d < N; ++d) {
        const Square q = nth_square(d);
        if (board.at(q) == Cell::Troll) { cell[q] = "T"; continue; }
        if (!hunted[bi][d] && !hunted[bj][d]) { cell[q] = "."; continue; }
        int bestd = 0, bestp = -1;
        for (int i = 0; i < n; ++i)
            if (hunted[i][d] && (bestp < 0 || depth[i][d] < bestd)) {
                bestd = depth[i][d];
                bestp = i;
            }
        cell[q] = std::to_string(bestd);
        ++hist[bestd];
        if (converts[bestp][d]) ++conv;
        else if (bestd == 1)    ++imm;
        else                    ++deep;
    }

    std::cout << "shortest DTC over the " << n << " parts, on every square the "
                 "estimate denies:\n    ";
    for (int c = 0; c < BOARD_DIM; ++c) std::cout << std::setw(3) << file_char(c);
    std::cout << '\n';
    for (int r = 0; r < BOARD_DIM; ++r) {
        std::cout << std::setw(2) << rank_num(r) << ' ';
        for (int c = 0; c < BOARD_DIM; ++c) std::cout << std::setw(3) << cell[sq(r, c)];
        std::cout << '\n';
    }

    int denied = 0;
    for (const auto& [dd, cnt] : hist) denied += cnt;
    std::cout << "\n" << denied << " denied square(s): " << imm
              << " captured outright in one ply, " << deep
              << " needing a longer hunt, " << conv
              << " where the dwarf hurls a troll first (DTC is to the hurl)\n";
    std::cout << "DTC histogram:";
    for (const auto& [dd, cnt] : hist) std::cout << "  " << dd << ":" << cnt;
    std::cout << '\n';
    return 0;
}

// ============================================================================
// prove: proof-number search for "these k trolls catch a lone dwarf"
// ============================================================================
//
// `cover` and `combine` answer the coverage question by table lookup, which
// stops where the tables do. This is the other way in, and the only one open
// at k = 7: fix the k troll squares of a candidate configuration, put the
// dwarf on each remaining square in turn, and SEARCH for a forced capture
// instead of looking one up. Nothing is folded, indexed, or enumerated over
// the class here -- the state is one position at a time, so the cost is the
// search tree rather than the 17 TiB the class would need.
//
// What is proved is "the trolls force a capture with at most N plies played
// in this class". Two things about that formulation:
//
//  - N is a search device, not part of the claim. A forced capture has some
//    finite depth, so iterating N upward finds it, and the smallest N that
//    proves a square is exactly its DTC -- the same "plies to the next
//    capture" the tables store, since a dwarf's hurl is a capture too. That
//    is what makes the k <= 6 cross-check below an equality and not a
//    one-sided comparison.
//  - the bound counts only plies inside this class. A hurl LEAVES it, landing
//    in a (k-1)-troll position the tables answer exactly, so a hurl is a leaf
//    resolved by one probe rather than a subtree. Depth accounting therefore
//    never has to cross a class boundary, and the tables carry all the
//    material reasoning.
//
// Why PNS and not a solve of some restricted state space: the tree is
// enormously lopsided. At a dwarf node nearly every move walks into a capture
// and dies one ply later, so the effective branching on the AND side is only
// the few moves that do not, and proof-number search spends its nodes exactly
// there. The k = 4 record line is the extreme case -- the dwarf shuttles
// between two squares because its other forty moves all lose at once.
//
// The one thing this cannot do is prove the dwarf SURVIVES. Survival is
// infinite play and has no terminal to bottom out on, so a disproof at N
// means "no capture within N plies", never "safe". The search is one-sided by
// construction, which is fine, because the conjecture it is aimed at says the
// trolls win everywhere.
namespace pns {

constexpr std::uint32_t PN_INF   = 0xFFFFFFFFu;
constexpr int           MAX_TR   = 8;   // trolls in a configuration under test
constexpr int           MAX_PLY  = 254; // fits the uint8 depth field

// One position of the class: square-INDICES (0..163), not board squares, so
// it is 10 bytes and the tree stays affordable.
struct Pos {
    std::uint8_t dwarf = 0;
    std::uint8_t nt    = 0;
    std::uint8_t tr[MAX_TR]{};
};

// How a leaf was resolved. Only the three real ones are proof-bearing; UNKNOWN
// marks an interior or unexpanded node and DEPTH_OUT a node that ran out of
// budget rather than out of moves.
enum class Leaf : std::uint8_t { UNKNOWN, TROLL_CAPTURE, HURL_CAUGHT, HURL_ESCAPE, DEPTH_OUT };

struct Node {
    std::uint32_t pn = 1, dn = 1;
    std::int32_t  parent = -1, child = -1, sibling = -1;
    Pos           pos;
    std::uint8_t  depth = 0;    // plies still available from here
    bool          troll_to_move = false;
    Leaf          leaf = Leaf::UNKNOWN;
    std::uint8_t  mv_from = 0, mv_to = 0; // the move INTO this node, as indices
    bool          imm_refuted = false;    // a dwarf reply was dropped as lost at once
};

// ---- the depth-first refuter's transposition table ----
//
// One entry per position, NOT per (position, depth). "The trolls capture
// within d" is monotone in d -- a strategy winning within d also wins within
// d+1 -- so for each position there is a single threshold D (its DTC) with the
// value true exactly for d >= D. Two bytes bracket it:
//
//     max_no_win  <  D  <=  min_win
//
// and a lookup at depth d answers WIN when d >= min_win, NOT-WIN when
// d <= max_no_win, and "search it" in between. Refuting at 3 therefore never
// claims anything about 5; it only closes the band from below.
//
// Keying on (position, depth) instead would be both larger and weaker: it
// needs an entry per depth, and having proved the win within 7 it still could
// not answer 9, which here follows immediately. Both directions of the
// implication come free from the bracket.
//
// Soundness rests on the value being a pure function of (board, side, d) --
// true because depth is bounded rather than repetition detected, which is also
// why graph-history interaction cannot arise -- and on hurl leaves carrying no
// depth of their own, since the k-1 table states the eventual outcome rather
// than a distance.
//
// The key is `EndgameIndex`, not a Zobrist hash. Ranking a piece list is
// dearer than an incremental XOR, but it is a bijection onto [0, 2*C(164,k)*
// (164-k)) -- 1.75e14 at k = 7 -- so storing the full rank alongside the entry
// makes a slot match EXACT. There is no such thing as a key collision here,
// and therefore no chance of the table returning another position's verdict.
// Nothing about the refuter's correctness has to be argued probabilistically.
//
// (`SymIndex` would fold 8 positions onto one entry, since the value is D4
// invariant, and is a standing upgrade -- but it canonicalizes by ranking all
// eight transforms, which is 8x the work on the hot path.)
struct TTEntry {
    std::uint64_t key = ~0ULL;    // the EndgameIndex rank, or ~0 for empty
    std::uint8_t  min_win = 0xFF; // smallest depth known to win (0xFF: unknown)
    std::uint8_t  max_no_win = 0; // largest depth known not to (0: none)
};

// Outcome of one (root square, N) search.
enum class Res : std::uint8_t { PROVEN, DISPROVEN, BUDGET };

struct Stats {
    std::uint64_t nodes = 0, expansions = 0, probes = 0, distinct = 0;
};

// How many of the tree's nodes are distinct (position, side, remaining depth)
// triples. The search holds a TREE, so a position reached by two move orders
// is searched twice over; this is the measurement that says what a
// transposition table would be worth before one is built. Diagnostic only.
std::uint64_t count_distinct(const std::vector<Node>& v) {
    std::vector<std::uint64_t> key;
    key.reserve(v.size());
    for (const Node& n : v) {
        // The trolls are a SET, so sort before hashing or two orderings of the
        // same position look different.
        std::uint8_t t[MAX_TR];
        std::copy_n(n.pos.tr, n.pos.nt, t);
        std::sort(t, t + n.pos.nt);
        std::uint64_t h = 1469598103934665603ULL;
        auto          mix = [&](std::uint64_t x) { h = (h ^ x) * 1099511628211ULL; };
        mix(n.pos.dwarf);
        for (int i = 0; i < n.pos.nt; ++i) mix(t[i]);
        mix(std::uint64_t(n.depth) << 1 | std::uint64_t(n.troll_to_move));
        key.push_back(h);
    }
    std::sort(key.begin(), key.end());
    return std::uint64_t(std::unique(key.begin(), key.end()) - key.begin());
}

// A search over one root position. The (k-1) table is the oracle for hurls and
// is read-only, so several searches share one and run in parallel.
class Search {
public:
    Search(const TableMap& tb, const SymIndex& idx, int m_prev, std::uint64_t cap)
        : tb_(tb), idx_(idx), M_(m_prev), cap_(cap) {
        // Reserve the whole cap once, per thread, rather than letting the
        // vector double into it: a growth step briefly holds the old block and
        // the new one, so the transient peak is ~3x the live tree and a run
        // sized to fit memory would be killed on the way there. Reserved pages
        // are untouched until used, so this costs address space, not RAM, and
        // it makes the budget mean what it says -- cap x sizeof(Node) a thread.
        nodes_.reserve(cap);
    }

    Res run(const Pos& root, int max_depth);

    // The refutation side, and only that. PNS is best-first, so its tree has
    // to stay resident (36 B a node) -- fine for a proof, which is narrow and
    // shallow, and fatal for a refutation, which has to visit EVERY troll move
    // at every troll node and was OOM-killed at 150 M nodes and 10.4 GB.
    //
    // A refutation cuts nothing on the troll side no matter how it is ordered,
    // so nothing is lost by walking it depth-first instead: the value is one
    // bit, an alpha-beta over one bit is a zero-window search by construction,
    // and it degenerates to a plain AND/OR walk with immediate cutoffs. What
    // is gained is the whole memory model -- O(depth) state, so memory becomes
    // the transposition table's size rather than a budget that kills the run.
    //
    // Returns PROVEN/DISPROVEN, or BUDGET if the node limit ran out first.
    Res refute(const Pos& root, int max_depth);

    // The refuter gets its own, far larger limit: its cost is time, not the
    // resident tree that bounds PNS, so the two budgets are not the same kind
    // of thing and must not share a number.
    void set_dfs_cap(std::uint64_t n) { dfs_cap_ = n; }

    // Emit a proof tree from the depth-first side, at a depth PNS may not be
    // able to build one for. The refuter already establishes the value; this is
    // a second walk over a WARM table, so each node costs a probe rather than a
    // search. Returns false if the position is not a win within `d`.
    //
    // At a troll node it takes the winning move whose child has the smallest
    // min_win, i.e. the one that finishes soonest. PNS picks its move by proof
    // numbers, which is a size heuristic; this is a depth heuristic, and depth
    // is what multiplies -- one dwarf node fewer on a line divides the leaves
    // below it by that node's branching.
    bool extract(std::ostream& os, const Pos& p, bool troll_to_move, int d, int ply);

    void   tt_resize(std::size_t entries);
    double tt_hit_rate() const {
        return tt_probes_ ? double(tt_hits_) / double(tt_probes_) : 0.0;
    }

    const std::vector<Node>& nodes() const { return nodes_; }
    const Stats&             stats() const { return st_; }

    // The proof tree of a PROVEN search, as preorder lines "<ply> <side>
    // <from> <to> [tag]". At a troll node one move is enough (the trolls only
    // need a strategy); at a dwarf node every legal move is listed, which is
    // what makes the dump checkable -- an omitted dwarf move is exactly the
    // hole a wrong proof would have.
    void dump(std::ostream& os, std::int32_t n, int ply) const;

    // Does the proof rest on a hurl anywhere? Only then can its depth be even,
    // which is what the odd-only sweep in cmd_prove needs to know.
    bool proof_has_hurl(std::int32_t n) const;

    // The deepest leaf of the proof, in plies. Every leaf of a proof at N sits
    // at ply <= N, so the proof is equally a proof within THIS number -- which
    // makes it a free upper bound on the true depth, and usually a far tighter
    // one than the N that was searched. A square the trolls take at once comes
    // back as 1 no matter how deep the search was allowed to go.
    int proof_depth(std::int32_t n, int ply = 0) const;

private:
    Board board_of(const Pos& p) const {
        Board b;
        b.set(nth_square(p.dwarf), Cell::Dwarf);
        for (int i = 0; i < p.nt; ++i) b.set(nth_square(p.tr[i]), Cell::Troll);
        return b;
    }

    // Does the dwarf survive the (k-1) position a hurl of the troll on `t_idx`
    // leads to? The dwarf lands on the dead troll's square and the trolls move.
    //
    // The parity is the one `cover` documents and it is easy to invert: the
    // dwarf is caught at M-1 and at M+3, the two ODD offsets from M, so an
    // EVEN offset means it lives. (`cmd_candidate` spells the same test.)
    bool hurl_escapes(const Pos& p, int t_idx);

    void evaluate(Node& n);
    void expand(std::int32_t n);
    void update(std::int32_t n);
    std::int32_t select() const;
    std::int32_t add_child(std::int32_t parent, const Pos& p, bool troll_to_move,
                           int depth, int from, int to);

    // The depth-first boolean walk behind refute(). True iff the trolls force a
    // capture from this position within `d` plies played in the class.
    bool wins_within(const Pos& p, bool troll_to_move, int d);

    const TableMap&   tb_;
    const SymIndex&   idx_;
    int               M_;
    std::uint64_t     cap_;
    std::vector<Node> nodes_;
    Stats             st_;

    EndgameIndex          key_{7};  // rebuilt per root; k comes from the position
    int                   key_k_ = 7;
    std::vector<TTEntry>  tt_;
    std::uint64_t         tt_mask_ = 0, tt_probes_ = 0, tt_hits_ = 0;
    std::uint64_t         dfs_nodes_ = 0, dfs_cap_ = 4'000'000'000ULL;
    bool                  dfs_abort_ = false;
};

void Search::tt_resize(std::size_t entries) {
    std::size_t n = 1;
    while (n < entries) n <<= 1; // power of two so the slot is a mask
    tt_.assign(n, TTEntry{});
    tt_mask_ = n - 1;
}

bool Search::wins_within(const Pos& p, bool troll_to_move, int d) {
    if (d <= 0) return false;
    if (++dfs_nodes_ >= dfs_cap_) { dfs_abort_ = true; return false; }

    // Exact key: a bijective rank, so a slot whose stored key matches IS this
    // position. Probing costs a rank; a wrong answer is impossible.
    int tro[MAX_K];
    for (int i = 0; i < p.nt; ++i) tro[i] = p.tr[i];
    const std::uint64_t key = key_.rank_pieces(p.dwarf, tro, p.nt,
                                               troll_to_move ? Side::Troll : Side::Dwarf);
    // Mix before masking: ranks are highly structured, and the low bits alone
    // would pile the whole search onto a few slots.
    const std::uint64_t slot = (key * 0x9E3779B97F4A7C15ULL) >> 32 & tt_mask_;
    TTEntry&            e    = tt_[slot];
    ++tt_probes_;
    if (e.key == key) {
        if (d >= e.min_win)    { ++tt_hits_; return true; }
        if (d <= e.max_no_win) { ++tt_hits_; return false; }
    }

    bool win;
    const Board b = board_of(p);
    if (troll_to_move) {
        // Captures first, over the WHOLE list, before recursing into anything.
        // Checking them inline as the loop walks the moves means a capture
        // sitting late in generation order is found only after the quiet moves
        // ahead of it have had their subtrees searched -- work under a node that
        // was already won. The result is the same either way; the cost is not.
        win = false;
        const auto tmv = generate_moves(b, Side::Troll);
        for (const auto& m : tmv)
            if (m.n_captures > 0) { win = true; break; }
        for (const auto& m : tmv) {
            if (win) break;
            if (m.n_captures > 0) continue;
            Pos c = p;
            const int from = square_index(m.from), to = square_index(m.to);
            for (int i = 0; i < c.nt; ++i)
                if (c.tr[i] == from) { c.tr[i] = std::uint8_t(to); break; }
            if (wins_within(c, false, d - 1)) { win = true; break; } // first cut
            if (dfs_abort_) return false;
        }
    } else {
        win = true;
        for (const auto& m : generate_moves(b, Side::Dwarf)) {
            Pos       c  = p;
            const int to = square_index(m.to);
            if (m.n_captures > 0) { // a hurl: a leaf the k-1 table decides
                int t_idx = -1;
                for (int i = 0; i < c.nt; ++i)
                    if (c.tr[i] == to) { t_idx = i; break; }
                if (hurl_escapes(c, t_idx)) { win = false; break; } // this reply saves it
                continue;                                          // still caught after it
            }
            c.dwarf = std::uint8_t(to);
            if (!wins_within(c, true, d - 1)) { win = false; break; } // first cut
            if (dfs_abort_) return false;
        }
    }
    if (dfs_abort_) return false;

    // Close the bracket from whichever side this call settled.
    if (e.key != key) e = TTEntry{key, 0xFF, 0};
    if (win) { if (d < e.min_win)    e.min_win    = std::uint8_t(d); }
    else     { if (d > e.max_no_win) e.max_no_win = std::uint8_t(d); }
    return win;
}

// min_win for a position if the table holds it, else 0xFF.
static inline int tt_min_win_of(const std::vector<TTEntry>& tt, std::uint64_t mask,
                                std::uint64_t key) {
    const TTEntry& e = tt[(key * 0x9E3779B97F4A7C15ULL) >> 32 & mask];
    return e.key == key ? e.min_win : 0xFF;
}

bool Search::extract(std::ostream& os, const Pos& p, bool troll_to_move, int d, int ply) {
    if (d <= 0) return false;
    const Board b = board_of(p);
    if (troll_to_move) {
        const auto mv = generate_moves(b, Side::Troll);
        for (const auto& m : mv)
            if (m.n_captures > 0) {
                os << ply << " T " << coord_str(m.from) << ' ' << coord_str(m.to)
                   << " capture\n";
                return true;
            }
        int best_from = -1, best_to = -1, best_key_depth = 0x100;
        Pos best{};
        for (const auto& m : mv) {
            Pos       c    = p;
            const int from = square_index(m.from), to = square_index(m.to);
            for (int i = 0; i < c.nt; ++i)
                if (c.tr[i] == from) { c.tr[i] = std::uint8_t(to); break; }
            if (!wins_within(c, false, d - 1)) continue;
            int tro[MAX_K];
            for (int i = 0; i < c.nt; ++i) tro[i] = c.tr[i];
            const std::uint64_t key = key_.rank_pieces(c.dwarf, tro, c.nt, Side::Dwarf);
            const int           mw  = tt_min_win_of(tt_, tt_mask_, key);
            if (mw < best_key_depth) {
                best_key_depth = mw;
                best_from = from, best_to = to, best = c;
            }
        }
        if (best_from < 0) return false;
        os << ply << " T " << coord_str(nth_square(best_from)) << ' '
           << coord_str(nth_square(best_to)) << '\n';
        return extract(os, best, false, d - 1, ply + 1);
    }
    // Dwarf: only the replies needing a subtree (see Search::dump).
    for (const auto& m : generate_moves(b, Side::Dwarf)) {
        Pos       c  = p;
        const int to = square_index(m.to);
        if (m.n_captures == 0) {
            Pos probe = p;
            probe.dwarf = std::uint8_t(to);
            const Board nb = board_of(probe);
            bool        imm = false;
            for (const auto& t : generate_moves(nb, Side::Troll))
                if (t.n_captures > 0) { imm = true; break; }
            if (imm) continue; // omitted; the checker re-derives it
        }
        os << ply << " D " << coord_str(m.from) << ' ' << coord_str(m.to);
        if (m.n_captures > 0) {
            int t_idx = -1;
            for (int i = 0; i < c.nt; ++i)
                if (c.tr[i] == to) { t_idx = i; break; }
            if (hurl_escapes(c, t_idx)) return false;
            os << " hurl\n";
            continue;
        }
        os << '\n';
        c.dwarf = std::uint8_t(to);
        if (!extract(os, c, true, d - 1, ply + 1)) return false;
    }
    return true;
}

Res Search::refute(const Pos& root, int max_depth) {
    if (key_k_ != root.nt) { key_ = EndgameIndex(root.nt); key_k_ = root.nt; }
    if (tt_.empty()) tt_resize(1u << 22); // 4 M entries if nobody sized it
    dfs_nodes_ = 0;
    dfs_abort_ = false;
    st_        = Stats{};
    const bool w = wins_within(root, true, max_depth);
    st_.nodes  = dfs_nodes_;
    if (dfs_abort_) return Res::BUDGET;
    return w ? Res::PROVEN : Res::DISPROVEN;
}

bool Search::hurl_escapes(const Pos& p, int t_idx) {
    int part[MAX_K], pc = 0;
    for (int i = 0; i < p.nt; ++i)
        if (i != t_idx) part[pc++] = p.tr[i];
    const std::uint64_t code = idx_.rank_pieces(p.tr[t_idx], part, pc, Side::Troll);
    ++st_.probes;
    return ((tb_.value[code] - M_) & 1) == 0; // even offset from M: the dwarf lives
}

// Terminal test and initial bounds for a node that has just been created.
// Children are NOT generated here -- expansion does that, and only for nodes
// the search actually visits.
//
// The unresolved bounds are seeded from mobility rather than from 1/1: a dwarf
// node needs every one of its moves proved, so its pn starts at the move
// count, and a troll node needs every one of its moves refuted, so its dn
// does. It costs one extra move generation per node (expansion regenerates)
// and is the first thing to fold together if this ever needs to be fast.
void Search::evaluate(Node& n) {
    n.leaf = Leaf::UNKNOWN;
    if (n.depth == 0) { // out of plies: no capture in time, which is not "safe"
        n.pn = PN_INF, n.dn = 0, n.leaf = Leaf::DEPTH_OUT;
        return;
    }
    const Board b  = board_of(n.pos);
    const auto  mv = generate_moves(b, n.troll_to_move ? Side::Troll : Side::Dwarf);
    if (n.troll_to_move) {
        for (const auto& m : mv)
            if (m.n_captures > 0) { // a troll lands next to the dwarf: over
                n.pn = 0, n.dn = PN_INF, n.leaf = Leaf::TROLL_CAPTURE;
                return;
            }
        // The trolls must move; with no move at all we cannot claim anything.
        if (mv.empty()) { n.pn = PN_INF, n.dn = 0; return; }
        n.pn = 1, n.dn = std::uint32_t(mv.size());
    } else {
        // A lone dwarf adjacent to a troll can always hurl, and one that is not
        // adjacent to a troll can always slide, so it is never immobile.
        if (mv.empty()) throw std::runtime_error("prove: dwarf with no legal move");
        n.pn = std::uint32_t(mv.size()), n.dn = 1;
    }
}

std::int32_t Search::add_child(std::int32_t parent, const Pos& p, bool troll_to_move,
                               int depth, int from, int to) {
    Node c;
    c.pos           = p;
    c.troll_to_move = troll_to_move;
    c.depth         = std::uint8_t(depth);
    c.parent        = parent;
    c.mv_from       = std::uint8_t(from);
    c.mv_to         = std::uint8_t(to);
    evaluate(c);
    nodes_.push_back(c);
    const std::int32_t id = std::int32_t(nodes_.size()) - 1;
    // Appended, not prepended: the dumped dwarf replies then come out in
    // generation order, so a checker can compare them against generate_moves
    // position by position instead of as a set.
    if (nodes_[parent].child < 0) {
        nodes_[parent].child = id;
    } else {
        std::int32_t t = nodes_[parent].child;
        while (nodes_[t].sibling >= 0) t = nodes_[t].sibling;
        nodes_[t].sibling = id;
    }
    return id;
}

void Search::expand(std::int32_t id) {
    ++st_.expansions;
    const Pos   p = nodes_[id].pos;
    const bool  T = nodes_[id].troll_to_move;
    const int   d = nodes_[id].depth;
    const Board b = board_of(p);
    for (const auto& m : generate_moves(b, T ? Side::Troll : Side::Dwarf)) {
        const int from = square_index(m.from), to = square_index(m.to);
        Pos       c    = p;
        if (T) {
            // Only quiet troll moves reach here: a capturing one would have
            // made this node a TROLL_CAPTURE leaf, which is never expanded.
            for (int i = 0; i < c.nt; ++i)
                if (c.tr[i] == from) { c.tr[i] = std::uint8_t(to); break; }
            add_child(id, c, false, d - 1, from, to);
        } else if (m.n_captures > 0) {
            // A hurl: the dwarf takes the troll on `to` and stands there. The
            // rest of the game is a solved (k-1) position, so this is a leaf.
            int t_idx = -1;
            for (int i = 0; i < c.nt; ++i)
                if (c.tr[i] == to) { t_idx = i; break; }
            const bool escapes = hurl_escapes(c, t_idx);
            c.dwarf            = std::uint8_t(to);
            for (int i = t_idx; i + 1 < c.nt; ++i) c.tr[i] = c.tr[i + 1];
            --c.nt;
            const std::int32_t cid = add_child(id, c, true, d - 1, from, to);
            nodes_[cid].pn   = escapes ? PN_INF : 0;
            nodes_[cid].dn   = escapes ? 0 : PN_INF;
            nodes_[cid].leaf = escapes ? Leaf::HURL_ESCAPE : Leaf::HURL_CAUGHT;
        } else {
            c.dwarf = std::uint8_t(to);
            // A reply the trolls take at once is a PROVED child, and a proved
            // child contributes 0 to an AND node's pn sum and INF to its dn
            // min -- that is, nothing at all -- so it need not be stored. The
            // test is not extra work either: the child's own evaluate() was
            // going to generate the trolls' moves and scan them for a capture
            // anyway, and troll_can_capture_1d answers the same question off
            // the piece list without building a move list. This mirrors the
            // output format, where the same replies are omitted and re-derived
            // by the checker.
            Square tsq[MAX_TR];
            for (int i = 0; i < c.nt; ++i) tsq[i] = nth_square(c.tr[i]);
            const Board cb = board_of(c);
            if (troll_can_capture_1d(cb, nth_square(c.dwarf), tsq, c.nt)) {
                nodes_[id].imm_refuted = true;
                continue;
            }
            add_child(id, c, true, d - 1, from, to);
        }
    }
}

// pn/dn from the children: a troll (OR) node needs one proved child and all
// children refuted; a dwarf (AND) node is the mirror image.
void Search::update(std::int32_t id) {
    while (id >= 0) {
        std::uint64_t sum = 0;
        std::uint32_t mn  = PN_INF;
        const bool    T   = nodes_[id].troll_to_move;
        for (std::int32_t c = nodes_[id].child; c >= 0; c = nodes_[c].sibling) {
            const std::uint32_t p = T ? nodes_[c].pn : nodes_[c].dn;
            const std::uint32_t q = T ? nodes_[c].dn : nodes_[c].pn;
            mn = std::min(mn, p);
            sum += q;
        }
        const std::uint32_t nmin = mn;
        const std::uint32_t nsum = std::uint32_t(std::min<std::uint64_t>(sum, PN_INF));
        const std::uint32_t npn  = T ? nmin : nsum;
        const std::uint32_t ndn  = T ? nsum : nmin;
        if (npn == nodes_[id].pn && ndn == nodes_[id].dn) return; // nothing moved
        nodes_[id].pn = npn;
        nodes_[id].dn = ndn;
        id            = nodes_[id].parent;
    }
}

// The most-proving node: descend by min pn at troll nodes and min dn at dwarf
// nodes. An unsolved node has no solved child on the branch that carries its
// bound, so this always lands on an unexpanded, unresolved leaf.
std::int32_t Search::select() const {
    std::int32_t id = 0;
    while (nodes_[id].child >= 0) {
        const bool    T    = nodes_[id].troll_to_move;
        std::int32_t  best = -1;
        std::uint32_t bv   = PN_INF;
        for (std::int32_t c = nodes_[id].child; c >= 0; c = nodes_[c].sibling) {
            const std::uint32_t v = T ? nodes_[c].pn : nodes_[c].dn;
            if (best < 0 || v < bv) { best = c, bv = v; }
        }
        id = best;
    }
    return id;
}

Res Search::run(const Pos& root, int max_depth) {
    nodes_.clear();
    st_ = Stats{};
    Node r;
    r.pos           = root;
    r.troll_to_move = true;
    r.depth         = std::uint8_t(max_depth);
    evaluate(r);
    nodes_.push_back(r);

    while (nodes_[0].pn != 0 && nodes_[0].dn != 0) {
        if (nodes_.size() >= cap_) { st_.nodes = nodes_.size(); return Res::BUDGET; }
        const std::int32_t mpn = select();
        expand(mpn);
        update(mpn);
    }
    st_.nodes = nodes_.size();
    if (std::getenv("THUD_PROVE_UNIQ")) st_.distinct = count_distinct(nodes_);
    return nodes_[0].pn == 0 ? Res::PROVEN : Res::DISPROVEN;
}

bool Search::proof_has_hurl(std::int32_t id) const {
    const Node& n = nodes_[id];
    if (n.leaf == Leaf::HURL_CAUGHT) return true;
    if (n.leaf == Leaf::TROLL_CAPTURE) return false;
    if (n.troll_to_move) { // one proving child carries the whole strategy
        for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling)
            if (nodes_[c].pn == 0) return proof_has_hurl(c);
        return false;
    }
    for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling)
        if (proof_has_hurl(c)) return true;
    return false;
}

int Search::proof_depth(std::int32_t id, int ply) const {
    const Node& n = nodes_[id];
    if (n.leaf == Leaf::TROLL_CAPTURE) return ply + 1; // the capture is one more ply
    if (n.leaf == Leaf::HURL_CAUGHT) return ply;       // already the move into this node
    if (n.troll_to_move) {
        for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling)
            if (nodes_[c].pn == 0) return proof_depth(c, ply + 1);
        return ply;
    }
    // A dropped reply is still a dwarf move at ply+1 answered by a capture at
    // ply+2, so it sets a floor on the depth even though no node holds it.
    // Without this the descent would claim a depth two shallower than what was
    // proved. The k <= 6 cross-check demands the depth be exact, so the error
    // would fail loudly rather than quietly -- but it would be an error.
    int d = n.imm_refuted ? ply + 2 : ply;
    for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling)
        d = std::max(d, proof_depth(c, ply + 1));
    return d;
}

void Search::dump(std::ostream& os, std::int32_t id, int ply) const {
    const Node& n = nodes_[id];
    if (n.troll_to_move) {
        if (n.leaf == Leaf::TROLL_CAPTURE) {
            // Regenerate to name a capturing move; any one of them ends it.
            for (const auto& m : generate_moves(board_of(n.pos), Side::Troll))
                if (m.n_captures > 0) {
                    os << ply << " T " << coord_str(m.from) << ' ' << coord_str(m.to)
                       << " capture\n";
                    return;
                }
            throw std::runtime_error("prove: capture leaf with no capture");
        }
        for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling)
            if (nodes_[c].pn == 0) { // one proving move is the whole strategy
                os << ply << " T " << coord_str(nth_square(nodes_[c].mv_from)) << ' '
                   << coord_str(nth_square(nodes_[c].mv_to)) << '\n';
                dump(os, c, ply + 1);
                return;
            }
        throw std::runtime_error("prove: proved troll node with no proved child");
    }
    // Dwarf node: only the replies that need a subtree.
    //
    // A reply the trolls answer by capturing at once is omitted, because the
    // checker re-derives it -- it enumerates the legal moves itself and any it
    // does not find listed it must SHOW to lose immediately. Nothing is taken
    // on trust, and the file keeps only the part where the trolls have to play
    // a quiet move. Hurls stay listed: they are refuted by a table probe rather
    // than by an immediate capture, so they are not re-derivable under that
    // rule, and they are also the only places the tablebase is load-bearing.
    for (std::int32_t c = n.child; c >= 0; c = nodes_[c].sibling) {
        if (nodes_[c].pn != 0) throw std::runtime_error("prove: unproved dwarf reply");
        if (nodes_[c].leaf == Leaf::TROLL_CAPTURE) continue; // re-derivable
        os << ply << " D " << coord_str(nth_square(nodes_[c].mv_from)) << ' '
           << coord_str(nth_square(nodes_[c].mv_to));
        if (nodes_[c].leaf == Leaf::HURL_CAUGHT) { os << " hurl\n"; continue; }
        os << '\n';
        dump(os, c, ply + 1);
    }
}

} // namespace pns

// `prove <dir> <troll...>`: put the dwarf on every square the trolls leave and
// search each one. Knobs, all environment because they are tuning rather than
// interface: THUD_PROVE_MAXN (deepest N tried, default 25), THUD_PROVE_NODES
// (per-search node cap), THUD_PROVE_SQ (one square, for drilling into a hard
// one), THUD_PROVE_TREE (write the proof trees there).
//
// With k <= 6 trolls the class this is searching is itself solved, so the run
// is checked against it square by square -- not "does it agree about who wins"
// but "does it agree about the DEPTH", since the smallest N that proves a
// square must be its DTC exactly. That is the calibration: the machinery has
// to reproduce a known class before a k = 7 answer from it means anything.
static int cmd_prove(const std::string& dir, const std::vector<std::string>& tokens) {
    Board board;
    for (std::string tok : tokens) {
        while (!tok.empty() && (tok.back() == ',' || std::isspace((unsigned char)tok.back())))
            tok.pop_back();
        if (tok.empty()) continue;
        if (std::toupper(static_cast<unsigned char>(tok[0])) != 'T')
            throw std::runtime_error("give troll squares only, e.g. Th13: " + tok);
        int r = 0, c = 0;
        parse_coord(tok.substr(1), r, c);
        if (!on_board(r, c)) throw std::runtime_error("off-board square in " + tok);
        if (is_stone(r, c)) throw std::runtime_error("the Thudstone cannot be occupied: " + tok);
        if (board.at(r, c) != Cell::Empty)
            throw std::runtime_error("two trolls on the same square: " + tok);
        board.set(r, c, Cell::Troll);
    }
    const int        N = num_squares();
    std::vector<int> tr;
    for (int i = 0; i < N; ++i)
        if (board.at(nth_square(i)) == Cell::Troll) tr.push_back(i);
    const int k = static_cast<int>(tr.size());
    if (k < 1 || k > pns::MAX_TR) throw std::runtime_error("need 1.." +
        std::to_string(pns::MAX_TR) + " trolls");

    int           minn  = 1;
    int           maxn  = 25;
    std::uint64_t cap   = 20'000'000;
    int           only  = -1;
    if (const char* e = std::getenv("THUD_PROVE_MAXN"))
        maxn = std::clamp(int(std::strtol(e, nullptr, 10)), 1, pns::MAX_PLY);
    maxn -= 1 - (maxn & 1); // the sweep is odd-only, so an even bound is its predecessor
    // Where the sweep STARTS. Sweeping from 1 pays for a failed level below
    // every proof, and failing is much dearer than succeeding, so a run that
    // only wants "do the trolls win" rather than the exact DTC should start
    // high and skip them entirely.
    if (const char* e = std::getenv("THUD_PROVE_MINN"))
        minn = std::clamp(int(std::strtol(e, nullptr, 10)), 1, maxn);
    minn -= 1 - (minn & 1);
    if (minn < 1) minn = 1;
    if (const char* e = std::getenv("THUD_PROVE_NODES"))
        cap = std::max<std::uint64_t>(1024, std::strtoull(e, nullptr, 10));
    if (const char* e = std::getenv("THUD_PROVE_SQ")) {
        int r = 0, c = 0;
        parse_coord(e, r, c);
        only = square_index(sq(r, c));
        if (only < 0) throw std::runtime_error(std::string("not a playable square: ") + e);
    }
    const char* tree_path = std::getenv("THUD_PROVE_TREE");
    const bool  dtc_mode  = std::getenv("THUD_PROVE_DTC") != nullptr;
    // Transposition table for the depth-first refuter, per thread. It is the
    // only place the refuter spends memory, the search itself being O(depth).
    std::size_t tt_mb = 256;
    if (const char* e = std::getenv("THUD_PROVE_TT"))
        tt_mb = std::max<std::size_t>(1, std::strtoull(e, nullptr, 10));
    const bool    force_dfs_tree = std::getenv("THUD_PROVE_DFSTREE") != nullptr;
    std::uint64_t dfs_cap = 4'000'000'000ULL;
    if (const char* e = std::getenv("THUD_PROVE_DFSNODES"))
        dfs_cap = std::max<std::uint64_t>(1024, std::strtoull(e, nullptr, 10));

    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(unsigned(v), 1u, 1024u);

    // The oracle for hurls: the class one troll down, which is always solved
    // when this class is the frontier.
    const TableMap prev(ctable_path(dir, k - 1));
    const SymIndex pidx(k - 1);
    const int      Mprev = 1 - 4 * (k - 1);

    // The exact answers for this class, when it happens to have them.
    const std::string exact_path = ctable_path(dir, k);
    const bool        have_exact = std::filesystem::exists(exact_path);
    std::unique_ptr<TableMap> exact;
    std::unique_ptr<SymIndex> eidx;
    if (have_exact) {
        exact = std::make_unique<TableMap>(exact_path);
        eidx  = std::make_unique<SymIndex>(k);
    }

    std::cout << "prove: " << k << " trolls,";
    for (int i : tr) std::cout << " T" << coord_str(nth_square(i));
    std::cout << "\n  N " << minn << ".." << maxn << ", " << cap << " nodes per search, " << nt
              << " thread(s), hurls answered by k=" << (k - 1) << "\n"
              << (have_exact ? "  cross-checking every square against the solved k="
                             : "  no solved k=")
              << k << " table" << (have_exact ? "\n" : " to check against\n") << '\n';

    struct RootRes {
        int           sq = -1;
        int           depth = -1;     // proved within this many plies
        bool          exact = false;  // ... and NOT within one fewer
        bool          dfs = false;      // the depth-first refuter finished it
        bool          dfs_tree = false; // ... and produced the smaller tree
        int           pns_lines = -1, dfs_lines = -1;
        pns::Res      res = pns::Res::DISPROVEN;
        std::uint64_t nodes = 0, probes = 0, distinct = 0;
        std::string   tree;
    };
    std::vector<int> roots;
    for (int d = 0; d < N; ++d) {
        if (board.at(nth_square(d)) == Cell::Troll) continue;
        if (only >= 0 && d != only) continue;
        roots.push_back(d);
    }
    std::vector<RootRes> out(roots.size());

    const auto             t0 = sclock::now();
    std::atomic<size_t>    next{0};
    std::vector<std::thread> gang;
    for (unsigned t = 0; t < nt; ++t)
        gang.emplace_back([&] {
            pns::Search s(prev, pidx, Mprev, cap);
            s.tt_resize(tt_mb * 1000000 / sizeof(pns::TTEntry));
            s.set_dfs_cap(dfs_cap);
            for (size_t i = next++; i < roots.size(); i = next++) {
                pns::Pos p;
                p.dwarf = std::uint8_t(roots[i]);
                p.nt    = std::uint8_t(k);
                for (int j = 0; j < k; ++j) p.tr[j] = std::uint8_t(tr[j]);

                RootRes r;
                r.sq = roots[i];
                if (dtc_mode) {
                    // The depth map, built from above rather than from below.
                    //
                    // Sweeping N upward pays for a failed level under every
                    // proof, and failing is the expensive direction -- so this
                    // proves the square once at the deepest N allowed and then
                    // walks the bound DOWN. Each step is nearly free: a proof
                    // within N is equally a proof within its own tree's depth,
                    // so the bound tightens without searching anything, and a
                    // square the trolls take at once collapses to 1 on the
                    // first shot however deep the search was allowed to go.
                    // Only the single failure that finally stops the descent is
                    // dear, and that failure is exactly what makes the number
                    // exact rather than an upper bound.
                    pns::Res res = s.run(p, maxn);
                    r.nodes += s.stats().nodes;
                    r.probes += s.stats().probes;
                    r.distinct += s.stats().distinct;
                    r.res = res;
                    if (res == pns::Res::PROVEN) {
                        r.depth   = s.proof_depth(0);
                        bool hurl = s.proof_has_hurl(0);
                        // The deepest bound PNS itself proved. The refuter can
                        // settle depths PNS cannot reach, so r.depth may end up
                        // below anything PNS can produce a tree for -- and the
                        // dump needs a real proving tree, not the minimal one.
                        // A proof at a looser depth is still a valid proof.
                        int tree_depth = r.depth;
                        while (r.depth > 1) {
                            // Down by two: a capture at an even ply has to be a
                            // hurl, and a hurl is a leaf while a quiet reply at
                            // the same node runs a ply longer, so a proof is of
                            // even depth only where the dwarf has no quiet move
                            // at all. Rare enough to be worth checking rather
                            // than assuming, which is what the odd/even pair at
                            // the bottom of the descent does.
                            const int nxt = r.depth - (hurl ? 1 : 2);
                            if (nxt < 1) break;
                            pns::Res d = s.run(p, nxt);
                            r.nodes += s.stats().nodes;
                            r.probes += s.stats().probes;
                            r.distinct += s.stats().distinct;
                            if (d == pns::Res::PROVEN) {
                                r.depth    = s.proof_depth(0);
                                tree_depth = r.depth;
                                hurl       = s.proof_has_hurl(0);
                                continue;
                            }
                            if (d == pns::Res::BUDGET) {
                                // PNS ran out of TREE, which is what happens on
                                // a refutation: it has to visit every troll move
                                // at every troll node, and best-first search has
                                // to hold all of that. Hand this one to the
                                // depth-first walk, which needs O(depth) state
                                // and a transposition table sized to taste.
                                d = s.refute(p, nxt);
                                r.nodes += s.stats().nodes;
                                r.probes += s.stats().probes;
                                r.dfs = true;
                                if (d == pns::Res::PROVEN) { r.depth = nxt; hurl = false; continue; }
                                if (d == pns::Res::BUDGET) break; // bound, not a depth
                            }
                            // Refuted two below, so this depth is it. The even
                            // level in between is NOT searched, and that is the
                            // single most valuable omission in the whole
                            // descent -- it was costing more than everything
                            // else together and it cannot succeed except in one
                            // degenerate case. A capture on an even ply is a
                            // dwarf hurl, and for the trolls to force one, every
                            // legal dwarf move at that node must be a hurl --
                            // i.e. the dwarf has no empty neighbour at all, boxed
                            // in on all eight sides. Then the trolls have no
                            // capture either (no empty square adjacent to land
                            // on), so it is a position where neither side can do
                            // anything but the dwarf must self-destruct. It does
                            // not arise in any configuration examined; if one
                            // ever does, a depth here would read one too high,
                            // never too low, and the coverage claim is untouched
                            // either way.
                            r.exact = true;
                            break;
                        }
                        if (r.depth == 1) r.exact = true;
                        if (tree_path) {
                            // Two ways to a tree, and PNS wins on size whenever
                            // it can produce one at all -- so the refuter's is
                            // built only as a fallback, never as a candidate.
                            //
                            // The temptation is the other way round, since the
                            // refuter can emit at the EXACT depth where PNS may
                            // only manage a looser one. Measured on o10, whose
                            // exact depth is 11 and whose committed tree is at
                            // 15: PNS at 15 is 995 lines, PNS at 11 is 1529, and
                            // the refuter at 11 is 3559. Depth-minimal is not
                            // proof-minimal, and the two are 54% apart here.
                            //
                            // Neither result is an accident. Size against
                            // allowed depth is U-shaped -- 11:1529, 13:not
                            // proved in 60 M, 15:995, 17:1155, 19:1293, 21:1371
                            // -- because a tight budget forces the trolls into
                            // the FASTEST win rather than the most forcing one,
                            // leaving the dwarf more surviving replies at each
                            // node, while a loose one lets the line wander and
                            // adds dwarf nodes. And the refuter is a decision
                            // procedure, not a proof optimiser: it takes the
                            // first move that works, where a proof number is
                            // literally an estimate of how many leaves remain.
                            std::ostringstream pns_os;
                            bool               have_pns = false;
                            if (s.run(p, tree_depth) == pns::Res::PROVEN) {
                                s.dump(pns_os, 0, 0);
                                have_pns = true;
                            }
                            std::ostringstream dfs_os;
                            bool               have_dfs = false;
                            if (!have_pns || force_dfs_tree) {
                                if (s.refute(p, r.depth) == pns::Res::PROVEN)
                                    have_dfs = s.extract(dfs_os, p, true, r.depth, 0);
                            }
                            const auto lines = [](const std::string& t) {
                                return std::count(t.begin(), t.end(), '\n');
                            };
                            const std::string pt = pns_os.str(), dt = dfs_os.str();
                            const bool use_dfs =
                                have_dfs && (!have_pns || lines(dt) < lines(pt));
                            r.pns_lines = have_pns ? int(lines(pt)) : -1;
                            r.dfs_lines = have_dfs ? int(lines(dt)) : -1;
                            // A square the trolls take in one ply carries no
                            // tree at all: the whole proof is "some troll move
                            // captures", which the checker finds for itself. At
                            // candidate 1 that is 142 of the 157 squares.
                            if ((use_dfs || have_pns) && r.depth > 1) {
                                std::ostringstream os;
                                os << "root " << coord_str(nth_square(r.sq)) << " depth "
                                   << (use_dfs ? r.depth : tree_depth) << '\n'
                                   << (use_dfs ? dt : pt) << "end\n";
                                r.tree = os.str();
                                if (use_dfs) r.dfs_tree = true;
                            }
                        }
                    }
                    out[i] = std::move(r);
                    continue;
                }
                // Odd N only. From a troll-to-move root a troll capture always
                // lands on an odd ply and only a hurl can end on an even one,
                // and a proof within an even N is a proof within N+1 anyway --
                // so the odd sweep loses no completeness. It is worth a great
                // deal: the even levels cannot succeed and failing costs far
                // more than succeeding, so on the first configuration measured
                // they were 89% of all nodes (level 6 alone ran 15x the proof
                // at level 7 that followed it).
                for (int n = minn; n <= maxn; n += 2) {
                    pns::Res res = s.run(p, n);
                    r.nodes += s.stats().nodes;
                    r.probes += s.stats().probes;
                    r.distinct += s.stats().distinct;
                    r.res = res;
                    if (res == pns::Res::PROVEN) {
                        r.depth = n;
                        r.exact = (minn == 1);
                        if (tree_path && s.proof_depth(0) > 1) {
                            std::ostringstream os;
                            os << "root " << coord_str(nth_square(r.sq)) << " depth " << r.depth
                               << '\n';
                            s.dump(os, 0, 0);
                            os << "end\n";
                            r.tree = os.str();
                        }
                        break;
                    }
                    if (res == pns::Res::BUDGET) break;
                }
                out[i] = std::move(r);
            }
        });
    for (auto& th : gang) th.join();

    // Report, and hold every square against the exact table where there is one.
    std::array<std::string, NUM_CELLS> cell;
    for (int r = 0; r < BOARD_DIM; ++r)
        for (int c = 0; c < BOARD_DIM; ++c)
            cell[sq(r, c)] = !on_board(r, c) ? " " : is_stone(r, c) ? "#" : "-";
    for (int i : tr) cell[nth_square(i)] = "T";

    int proven = 0, open = 0, budget = 0, mismatch = 0, maxd = 0, exactd = 0;
    std::map<int, int> hist;
    for (const auto& r : out) {
        const Square q = nth_square(r.sq);
        if (r.res == pns::Res::PROVEN) {
            ++proven;
            ++hist[r.depth];
            maxd       = std::max(maxd, r.depth);
            cell[q]    = std::to_string(r.depth) + (r.exact ? "" : "~");
            if (r.exact) ++exactd;
        } else if (r.res == pns::Res::BUDGET) {
            ++budget;
            cell[q] = "?";
        } else {
            ++open;
            cell[q] = ".";
        }
        if (!have_exact) continue;
        int tset[MAX_K];
        for (int j = 0; j < k; ++j) tset[j] = tr[j];
        const std::uint64_t code = eidx->rank_pieces(r.sq, tset, k, Side::Troll);
        const int           v    = exact->value[code];
        const bool          hunted = ((v - (1 - 4 * k)) & 1) != 0;
        const int           edtc   = int(exact->dtc[code]);
        // A search that ran out of nodes has no opinion, so it cannot disagree;
        // only an ANSWER can be wrong. A proof must land on the table's DTC
        // exactly, and finding nothing within N is only consistent with a
        // square that is safe or deeper than N.
        if (r.res == pns::Res::BUDGET) continue;
        // Depth is only claimed when the sweep started at 1, since minimality
        // rests on every shallower level having been tried and failed. Starting
        // higher still proves the SQUARE, which is the part that must agree.
        // An exact depth must equal the table's DTC; a depth that is only an
        // upper bound (the descent ran out of budget, or the sweep started
        // above 1) must merely not undercut it.
        const bool ok = (r.res == pns::Res::PROVEN)
                            ? (hunted && (r.exact ? edtc == r.depth : edtc <= r.depth))
                            : (!hunted || edtc > maxn);
        if (!ok) {
            ++mismatch;
            std::cout << "  MISMATCH " << coord_str(q) << ": search "
                      << (r.res == pns::Res::PROVEN ? "proved at N=" + std::to_string(r.depth)
                          : r.res == pns::Res::BUDGET ? std::string("hit the node cap")
                                                      : "found nothing within N=" + std::to_string(maxn))
                      << ", table says " << (hunted ? "hunted at DTC " + std::to_string(edtc)
                                                    : std::string("safe")) << '\n';
        }
    }

    std::cout << "\nplies to the forced capture, on every square (`~` = upper bound "
                 "only, `.` = no\ncapture found, `?` = out of nodes):\n    ";
    for (int c = 0; c < BOARD_DIM; ++c) std::cout << std::setw(4) << file_char(c);
    std::cout << '\n';
    for (int r = 0; r < BOARD_DIM; ++r) {
        std::cout << std::setw(2) << rank_num(r) << "  ";
        for (int c = 0; c < BOARD_DIM; ++c) std::cout << std::setw(4) << cell[sq(r, c)];
        std::cout << '\n';
    }

    std::uint64_t nodes = 0, probes = 0, distinct = 0;
    for (const auto& r : out) nodes += r.nodes, probes += r.probes, distinct += r.distinct;
    if (distinct)
        std::cout << "  " << distinct << " distinct (position, side, depth) of " << nodes
                  << " nodes -- " << std::fixed << std::setprecision(2)
                  << double(nodes) / double(distinct) << "x repetition\n";
    int dfsn = 0, dfst = 0;
    for (const auto& r : out) dfsn += r.dfs ? 1 : 0, dfst += r.dfs_tree ? 1 : 0;
    if (dfst) std::cout << "  " << dfst << " tree(s) taken from the refuter\n";
    for (const auto& r : out)
        if (r.pns_lines >= 0 && r.dfs_lines >= 0)
            std::cout << "  " << coord_str(nth_square(r.sq)) << ": PNS tree " << r.pns_lines
                      << " lines at depth " << (r.depth > 0 ? r.depth : 0)
                      << "+, refuter tree " << r.dfs_lines << " lines at depth " << r.depth
                      << '\n';
    if (dfsn)
        std::cout << "  " << dfsn
                  << " square(s) needed the depth-first refuter (" << tt_mb
                  << " MB of table per thread)\n";
    std::cout << "\n" << proven << " square(s) proved lost for the dwarf, " << exactd
              << " at an exact depth (deepest " << maxd
              << "), " << open << " with no capture within N=" << maxn;
    if (budget) std::cout << ", " << budget << " undecided at the node cap";
    std::cout << "\n  " << nodes << " nodes, " << probes << " table probes, "
              << ms_since(t0) << " ms\n";
    std::cout << "N histogram:";
    for (const auto& [d, c] : hist) std::cout << "  " << d << ":" << c;
    std::cout << '\n';
    if (have_exact)
        std::cout << (mismatch ? "CROSS-CHECK FAILED: " + std::to_string(mismatch) + " square(s)\n"
                               : "cross-check against the solved table: all squares agree\n");
    if (open || budget)
        std::cout << "\nNote: a square with no capture within N is NOT proved safe -- the search\n"
                     "      is one-sided and only ever proves the trolls win.\n";

    if (tree_path) {
        std::ofstream os(tree_path);
        if (!os) throw std::runtime_error(std::string("cannot write ") + tree_path);
        os << "# thud prove tree\nconfig";
        for (int i : tr) os << " T" << coord_str(nth_square(i));
        os << '\n';
        for (const auto& r : out) os << r.tree;
        std::cout << "proof trees written to " << tree_path << '\n';
    }
    return (have_exact && mismatch) ? 1 : 0;
}

// `provecheck <dir> <tree>`: re-verify a proof tree written by `prove`, with
// no part of the search involved.
//
// This is the same split the project uses everywhere else -- `verify` rechecks
// the solver through `generate_moves` because none of the solver's fast paths
// can validate themselves, and a proof-number search is in exactly that
// position. Everything here goes through the spec move generator and a table
// probe, so a bug in the PNS bookkeeping cannot hide in a proof it produced.
//
// What is actually checked, at each node:
//
//   troll to move -- exactly one move is given (the trolls only owe a
//     strategy), it is legal, and it is quiet unless tagged `capture`, in
//     which case it must really take the dwarf;
//   dwarf to move -- the moves given are EXACTLY the legal ones, in number and
//     in content. This is the load-bearing check: a wrong proof is precisely
//     one that forgot a dwarf reply.
//   `hurl` -- the move takes a troll, and the (k-1) position it lands in is
//     re-probed and must still lose for the dwarf.
namespace {

struct TreeLine {
    int  ply = 0;
    char side = 'T';
    int  from = 0, to = 0; // board squares
    std::string tag;
};

// Do the trolls have a move that takes the dwarf right now? The spec generator
// answers it; this is what every omission in the file is checked against.
bool trolls_can_capture(const Board& b) {
    for (const auto& m : generate_moves(b, Side::Troll))
        if (m.n_captures > 0) return true;
    return false;
}

Square parse_square(const std::string& s) {
    int r = 0, c = 0;
    parse_coord(s, r, c);
    if (!on_board(r, c)) throw std::runtime_error("off-board square: " + s);
    return sq(r, c);
}

// Recursive descent over the preorder dump. `i` is the cursor; every call
// consumes exactly the lines of the subtree rooted at (b, stm).
void check_node(const Board& b, Side stm, int ply, const std::vector<TreeLine>& L,
                size_t& i, const TableMap& prev, const SymIndex& pidx, int Mprev,
                std::uint64_t& leaves) {
    const auto legal = generate_moves(b, stm);
    if (stm == Side::Troll) {
        if (i >= L.size() || L[i].ply != ply || L[i].side != 'T')
            throw std::runtime_error("expected a troll move at ply " + std::to_string(ply));
        const TreeLine ln = L[i++];
        const Move*    m  = nullptr;
        for (const auto& c : legal)
            if (c.from == ln.from && c.to == ln.to) { m = &c; break; }
        if (!m)
            throw std::runtime_error("illegal troll move " + coord_str(ln.from) + "-" +
                                     coord_str(ln.to) + " at ply " + std::to_string(ply));
        if (ln.tag == "capture") {
            bool takes_dwarf = false;
            for (int j = 0; j < m->n_captures; ++j)
                takes_dwarf = takes_dwarf || b.at(m->captures[j]) == Cell::Dwarf;
            if (!takes_dwarf)
                throw std::runtime_error("move tagged capture takes no dwarf at ply " +
                                         std::to_string(ply));
            ++leaves;
            return;
        }
        if (m->n_captures)
            throw std::runtime_error("untagged troll capture at ply " + std::to_string(ply));
        check_node(apply_move(b, *m, stm), Side::Dwarf, ply + 1, L, i, prev, pidx, Mprev, leaves);
        return;
    }

    // Dwarf: consume every child listed at this ply, then account for the rest.
    // The file carries only the replies that need a subtree, so an unlisted one
    // is a CLAIM that the trolls take the dwarf at once -- and it is checked
    // here, by generating the trolls' moves in the resulting position and
    // finding a capture. Omission is therefore not a hole in the proof: a reply
    // that neither appears nor loses immediately fails the check.
    std::vector<char> seen(legal.size(), 0);
    size_t            given = 0;
    while (i < L.size() && L[i].ply == ply && L[i].side == 'D') {
        const TreeLine ln = L[i++];
        int            mi = -1;
        for (size_t j = 0; j < legal.size(); ++j)
            if (legal[j].from == ln.from && legal[j].to == ln.to) { mi = int(j); break; }
        if (mi < 0)
            throw std::runtime_error("illegal dwarf move " + coord_str(ln.from) + "-" +
                                     coord_str(ln.to) + " at ply " + std::to_string(ply));
        if (seen[mi]) throw std::runtime_error("duplicate dwarf move at ply " + std::to_string(ply));
        seen[mi] = 1;
        ++given;
        const Move& m = legal[mi];
        if (ln.tag == "hurl") {
            if (m.n_captures != 1)
                throw std::runtime_error("move tagged hurl takes " +
                                         std::to_string(m.n_captures) + " pieces");
            // Re-probe: after the hurl the dwarf stands on the dead troll's
            // square and the trolls move. Even offset from M means it lives,
            // which would break the proof here.
            const Board nb = apply_move(b, m, Side::Dwarf);
            int         part[MAX_K], pc = 0, dw = -1;
            for (int s = 0; s < num_squares(); ++s) {
                const Cell cc = nb.at(nth_square(s));
                if (cc == Cell::Troll) part[pc++] = s;
                else if (cc == Cell::Dwarf) dw = s;
            }
            const std::uint64_t code = pidx.rank_pieces(dw, part, pc, Side::Troll);
            if (((prev.value[code] - Mprev) & 1) == 0)
                throw std::runtime_error("hurl at ply " + std::to_string(ply) +
                                         " reaches a position the dwarf survives");
            ++leaves;
            continue;
        }
        if (m.n_captures)
            throw std::runtime_error("untagged dwarf hurl at ply " + std::to_string(ply));
        check_node(apply_move(b, m, Side::Dwarf), Side::Troll, ply + 1, L, i, prev, pidx,
                   Mprev, leaves);
    }
    (void)given;
    for (std::size_t j = 0; j < legal.size(); ++j) {
        if (seen[j]) continue;
        if (legal[j].n_captures)
            throw std::runtime_error("unlisted dwarf hurl at ply " + std::to_string(ply) +
                                     " (a hurl is never re-derivable)");
        if (!trolls_can_capture(apply_move(b, legal[j], Side::Dwarf)))
            throw std::runtime_error("dwarf move " + coord_str(legal[j].from) + "-" +
                                     coord_str(legal[j].to) + " at ply " + std::to_string(ply) +
                                     " is neither listed nor lost at once");
        ++leaves;
    }
}

} // namespace

static int cmd_provecheck(const std::string& dir, const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot read " + path);

    std::vector<Square> trolls;
    struct Root { Square sq; int depth; std::vector<TreeLine> lines; };
    std::vector<Root> roots;

    std::string line;
    while (std::getline(in, line)) {
        std::istringstream is(line);
        std::string        tok;
        if (!(is >> tok) || tok[0] == '#') continue;
        if (tok == "config") {
            while (is >> tok) {
                if (std::toupper(static_cast<unsigned char>(tok[0])) != 'T')
                    throw std::runtime_error("bad config entry: " + tok);
                trolls.push_back(parse_square(tok.substr(1)));
            }
        } else if (tok == "root") {
            std::string s, kw;
            int         d = 0;
            is >> s >> kw >> d;
            roots.push_back({parse_square(s), d, {}});
        } else if (tok == "end") {
            continue;
        } else {
            if (roots.empty()) throw std::runtime_error("tree line before any root");
            TreeLine ln;
            ln.ply = std::stoi(tok);
            std::string sd, a, b2;
            is >> sd >> a >> b2 >> ln.tag;
            ln.side = sd[0];
            ln.from = parse_square(a);
            ln.to   = parse_square(b2);
            roots.back().lines.push_back(ln);
        }
    }
    if (trolls.empty()) throw std::runtime_error("no config line");

    const int      k = static_cast<int>(trolls.size());
    const TableMap prev(ctable_path(dir, k - 1));
    const SymIndex pidx(k - 1);
    const int      Mprev = 1 - 4 * (k - 1);

    std::cout << "provecheck " << path << ": " << k << " trolls,";
    for (Square s : trolls) std::cout << " T" << coord_str(s);
    std::cout << "\n  " << roots.size() << " proof tree(s), rechecked through generate_moves\n";

    std::uint64_t leaves = 0;
    int           bad    = 0;
    std::set<Square> proved;
    for (const auto& r : roots) {
        Board b;
        b.set(r.sq, Cell::Dwarf);
        for (Square s : trolls) {
            if (s == r.sq) throw std::runtime_error("root square holds a troll");
            b.set(s, Cell::Troll);
        }
        size_t i = 0;
        try {
            check_node(b, Side::Troll, 0, r.lines, i, prev, pidx, Mprev, leaves);
            if (i != r.lines.size())
                throw std::runtime_error("trailing lines after the tree");
            proved.insert(r.sq);
        } catch (const std::exception& e) {
            std::cout << "  BAD " << coord_str(r.sq) << ": " << e.what() << '\n';
            ++bad;
        }
    }

    // Squares with no tree in the file. Under the compact format that is a
    // claim in itself -- the trolls take the dwarf in one ply -- so each is
    // checked here rather than counted as a gap. Only a square that has neither
    // a tree nor an immediate capture is genuinely unproved.
    int immediate = 0, silent = 0;
    for (int s = 0; s < num_squares(); ++s) {
        const Square q = nth_square(s);
        if (std::find(trolls.begin(), trolls.end(), q) != trolls.end()) continue;
        if (proved.count(q)) continue;
        Board b;
        b.set(q, Cell::Dwarf);
        for (Square t : trolls) b.set(t, Cell::Troll);
        if (trolls_can_capture(b)) { ++immediate; ++leaves; }
        else                       { ++silent; }
    }
    std::cout << "  " << proved.size() << " square(s) verified through a tree, " << immediate
              << " by an immediate capture, " << leaves << " terminal leaves, " << bad
              << " bad tree(s)\n"
              << "  " << silent << " square(s) with no proof in this file\n";
    if (bad) { std::cout << "PROVECHECK FAILED\n"; return 1; }
    std::cout << (silent ? "verified (the configuration is NOT shown to cover the board)\n"
                         : "verified: these trolls catch the dwarf on EVERY square\n");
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

int main(int argc, char** argv) {
    const std::string cmd = (argc >= 2) ? argv[1] : "test";
    try {
        if (cmd == "solve" && argc >= 4)
            return cmd_solve(std::stoi(argv[2]), argv[3]);
        if (cmd == "verify" && argc >= 4)
            return cmd_verify(argv[2], std::stoi(argv[3]),
                              argc >= 5 ? std::stoull(argv[4]) : 5000000ULL);
        if (cmd == "probe" && argc >= 4) return cmd_probe(argv[2], std::stoi(argv[3]));
        if (cmd == "deepest" && argc >= 4)
            return cmd_deepest(argv[2], std::stoi(argv[3]),
                               argc >= 5 ? std::stoull(argv[4]) : 64ULL);
        if (cmd == "cover" && argc >= 4)
            return cmd_cover(argv[2], std::stoi(argv[3]),
                             argc >= 5 ? std::max(1, std::stoi(argv[4])) : 1,
                             argc >= 6 ? std::stoull(argv[5]) : 4ULL);
        if (cmd == "combine" && argc >= 6)
            return cmd_combine(argv[2], std::stoi(argv[3]), std::stoi(argv[4]),
                               std::stoi(argv[5]),
                               argc >= 7 ? std::stoull(argv[6]) : 8ULL);
        if (cmd == "demo"  && argc >= 4) return cmd_demo(argv[2], std::stoi(argv[3]));
        if (cmd == "candidate" && argc >= 4)
            return cmd_candidate(argv[2], std::vector<std::string>(argv + 3, argv + argc));
        if (cmd == "prove" && argc >= 4)
            return cmd_prove(argv[2], std::vector<std::string>(argv + 3, argv + argc));
        if (cmd == "provecheck" && argc >= 4) return cmd_provecheck(argv[2], argv[3]);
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
                 "  " << argv[0] << " probe <dir> <max_k>\n"
                 "  " << argv[0] << " deepest <dir> <k> [show_max]   (max-DTC positions; default shows 64)\n"
                 "  " << argv[0] << " cover <dir> <k> [shards] [show_max]  (safe-square histogram; C(164,k) counter bytes / shards)\n"
                 "  " << argv[0] << " combine <dir> <ka> <kb> <shared> [show_max]  (estimate class ka+kb-shared from two solved ones)\n"
                 "  " << argv[0] << " demo  <dir> <max_k>\n"
                 "  " << argv[0] << " show  <dir> <side> <piece...>   e.g. show tables t Dh15 Tf12 Tf11 Ta10 Tm10\n"
                 "  " << argv[0] << " candidate <dir> <troll...>     check a combine candidate through its n-1 parts\n"
                 "  " << argv[0] << " prove   <dir> <troll...>       search for a forced capture on every dwarf square\n"
                 "  " << argv[0] << " provecheck <dir> <tree>        recheck a prove tree through the spec move generator\n"
                 "                                                 (pieces are D/T plus a file a..o and a rank 1..15)\n";
    return 2;
}
