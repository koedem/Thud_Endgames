#include "index.h"

#include <algorithm>
#include <array>
#include <vector>

namespace thud {

namespace {

constexpr int KMAX = 16; // supported troll count (also bounds binomials we touch)

// Fixed enumeration of occupiable squares, in row-major order.
struct Geometry {
    std::vector<Square>          squares;  // index -> board Square
    std::array<int, NUM_CELLS>   to_idx;   // board Square -> index, -1 if none
    Geometry() {
        to_idx.fill(-1);
        for (int r = 0; r < BOARD_DIM; ++r)
            for (int c = 0; c < BOARD_DIM; ++c)
                if (on_board(r, c) && !is_stone(r, c)) {
                    to_idx[sq(r, c)] = static_cast<int>(squares.size());
                    squares.push_back(sq(r, c));
                }
    }
};

const Geometry& geo() {
    static const Geometry g;
    return g;
}

// Binomial coefficients C(n, r) for n <= 164 and r <= KMAX (the only column
// range the combinatorial number system needs here). Large-r middle of
// Pascal's triangle is never built, so nothing overflows uint64.
std::uint64_t binom(int n, int r) {
    static const auto table = [] {
        std::array<std::array<std::uint64_t, KMAX + 1>, 165> C{};
        for (int i = 0; i < 165; ++i) {
            C[i][0] = 1;
            for (int j = 1; j <= KMAX; ++j)
                C[i][j] = i ? C[i - 1][j - 1] + C[i - 1][j] : 0;
        }
        return C;
    }();
    if (n < 0 || r < 0 || r > KMAX || r > n) return 0;
    return table[n][r];
}

} // namespace

std::uint64_t binomial(int n, int r) { return binom(n, r); }

int    num_squares()          { return static_cast<int>(geo().squares.size()); }
Square nth_square(int i)       { return geo().squares[i]; }
int    square_index(Square s)  { return geo().to_idx[s]; }

EndgameIndex::EndgameIndex(int k) : k_(k) {
    const int N = num_squares();
    per_side_ = binom(N, k_) * static_cast<std::uint64_t>(N - k_);
}

std::uint64_t EndgameIndex::rank_pieces(int dwarf, const int* trolls_in, int tc,
                                        Side stm) const {
    const int N = num_squares();

    std::array<int, KMAX> trolls{}; // combinatorial number system needs ascending
    for (int i = 0; i < tc; ++i) trolls[i] = trolls_in[i];
    std::sort(trolls.begin(), trolls.begin() + tc);

    // Rank the unordered troll set (combinatorial number system).
    std::uint64_t troll_rank = 0;
    for (int i = 0; i < tc; ++i) troll_rank += binom(trolls[i], i + 1);

    // Dwarf's position among the (N-k) non-troll squares.
    int before = 0;
    for (int i = 0; i < tc; ++i) before += (trolls[i] < dwarf);
    const std::uint64_t dwarf_order = static_cast<std::uint64_t>(dwarf - before);

    const std::uint64_t pos = troll_rank * (N - k_) + dwarf_order;
    return (stm == Side::Troll ? per_side_ : 0) + pos;
}

std::uint64_t EndgameIndex::rank(const Board& b, Side stm) const {
    const int N = num_squares();

    int dwarf = -1;
    std::array<int, KMAX> trolls{};
    int tc = 0;
    for (int i = 0; i < N; ++i) {
        const Cell cell = b.at(geo().squares[i]);
        if (cell == Cell::Dwarf)      dwarf = i;
        else if (cell == Cell::Troll) trolls[tc++] = i;
    }
    return rank_pieces(dwarf, trolls.data(), tc, stm);
}

std::pair<Board, Side> EndgameIndex::unrank(std::uint64_t code) const {
    const int N = num_squares();

    const Side side = (code >= per_side_) ? Side::Troll : Side::Dwarf;
    std::uint64_t pos = code % per_side_;

    const std::uint64_t troll_rank  = pos / (N - k_);
    const std::uint64_t dwarf_order = pos % (N - k_);

    // Decode the troll combination (ascending square indices).
    std::array<int, KMAX> trolls{};
    std::uint64_t rem = troll_rank;
    for (int i = k_; i >= 1; --i) {
        int c = i - 1;
        while (binom(c + 1, i) <= rem) ++c;
        trolls[i - 1] = c;
        rem -= binom(c, i);
    }

    // The dwarf is the dwarf_order-th square index not occupied by a troll.
    int dwarf = -1, seen = 0;
    for (int idx = 0; idx < N; ++idx) {
        bool is_troll = false;
        for (int j = 0; j < k_; ++j)
            if (trolls[j] == idx) { is_troll = true; break; }
        if (is_troll) continue;
        if (seen == static_cast<int>(dwarf_order)) { dwarf = idx; break; }
        ++seen;
    }

    Board b;
    b.set(geo().squares[dwarf], Cell::Dwarf);
    for (int j = 0; j < k_; ++j) b.set(geo().squares[trolls[j]], Cell::Troll);
    return {b, side};
}

} // namespace thud
