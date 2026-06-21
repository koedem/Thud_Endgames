#include "sym_index.h"

#include <algorithm>
#include <array>
#include <vector>

namespace thud {

namespace {

constexpr int KMAX = 16;

// The 8 dihedral transforms of the 15x15 board about its centre (7,7).
std::pair<int, int> xf(int t, int r, int c) {
    const int m = BOARD_DIM - 1; // 14
    switch (t) {
        case 0: return {r, c};            // identity
        case 1: return {m - c, r};        // rotate 90
        case 2: return {m - r, m - c};    // rotate 180
        case 3: return {c, m - r};        // rotate 270
        case 4: return {r, m - c};        // flip columns
        case 5: return {m - r, c};        // flip rows
        case 6: return {c, r};            // transpose (main diagonal)
        default:return {m - c, m - r};    // anti-diagonal
    }
}

// Precomputed symmetry data over the occupiable square indices.
struct Sym {
    std::array<std::vector<int>, 8> perm; // perm[t][i] = image of square-index i
    std::vector<int>               canon; // lowest-index image over all transforms
    std::vector<int>               reps;  // orbit representatives (canon[i]==i), sorted
    std::vector<int>               rep_pos; // square-index -> position in reps, or -1

    Sym() {
        const int N = num_squares();
        for (int t = 0; t < 8; ++t) {
            perm[t].resize(N);
            for (int i = 0; i < N; ++i) {
                const Square s = nth_square(i);
                auto [r2, c2] = xf(t, row(s), col(s));
                perm[t][i] = square_index(sq(r2, c2));
            }
        }
        canon.resize(N);
        rep_pos.assign(N, -1);
        for (int i = 0; i < N; ++i) {
            int m = i;
            for (int t = 0; t < 8; ++t) m = std::min(m, perm[t][i]);
            canon[i] = m;
        }
        for (int i = 0; i < N; ++i)
            if (canon[i] == i) { rep_pos[i] = static_cast<int>(reps.size()); reps.push_back(i); }
    }
};

const Sym& sym() {
    static const Sym s;
    return s;
}

} // namespace

Board sym_transform(const Board& b, int t) {
    Board nb;
    const int N = num_squares();
    for (int i = 0; i < N; ++i) {
        const Square s = nth_square(i);
        const Cell cell = b.at(s);
        if (cell == Cell::Dwarf || cell == Cell::Troll) {
            auto [r2, c2] = xf(t, row(s), col(s));
            nb.set(sq(r2, c2), cell);
        }
    }
    return nb;
}

SymIndex::SymIndex(int k) : k_(k) {
    per_side_ = sym().reps.size() * binomial(num_squares() - 1, k_);
}

std::uint64_t SymIndex::rank_pieces(int dwarf, const int* trolls_in, int tc,
                                    Side stm) const {
    const int N = num_squares();

    // Choose the transform that sends the dwarf to its orbit representative.
    const int w = sym().canon[dwarf];
    int tstar = 0;
    for (int t = 0; t < 8; ++t)
        if (sym().perm[t][dwarf] == w) { tstar = t; break; }

    // Map the trolls through that transform and sort.
    std::array<int, KMAX> ct{};
    for (int j = 0; j < tc; ++j) ct[j] = sym().perm[tstar][trolls_in[j]];
    std::sort(ct.begin(), ct.begin() + tc);

    // Rank the troll combination over the N-1 squares other than w.
    std::uint64_t troll_rank = 0;
    for (int j = 0; j < tc; ++j) {
        const int label = (ct[j] > w) ? ct[j] - 1 : ct[j];
        troll_rank += binomial(label, j + 1);
    }

    const std::uint64_t pos =
        static_cast<std::uint64_t>(sym().rep_pos[w]) * binomial(N - 1, k_) + troll_rank;
    return (stm == Side::Troll ? per_side_ : 0) + pos;
}

std::uint64_t SymIndex::rank(const Board& b, Side stm) const {
    const int N = num_squares();

    int dwarf = -1;
    std::array<int, KMAX> trolls{};
    int tc = 0;
    for (int i = 0; i < N; ++i) {
        const Cell cell = b.at(nth_square(i));
        if (cell == Cell::Dwarf)      dwarf = i;
        else if (cell == Cell::Troll) trolls[tc++] = i;
    }
    return rank_pieces(dwarf, trolls.data(), tc, stm);
}

std::pair<Board, Side> SymIndex::unrank(std::uint64_t code) const {
    const int N = num_squares();
    const Side side = (code >= per_side_) ? Side::Troll : Side::Dwarf;
    std::uint64_t pos = code % per_side_;

    const std::uint64_t C  = binomial(N - 1, k_);
    const int           wi = static_cast<int>(pos / C);
    std::uint64_t troll_rank = pos % C;
    const int w = sym().reps[wi];

    // Decode the troll combination over labels [0, N-1).
    std::array<int, KMAX> labels{};
    std::uint64_t rem = troll_rank;
    for (int i = k_; i >= 1; --i) {
        int c = i - 1;
        while (binomial(c + 1, i) <= rem) ++c;
        labels[i - 1] = c;
        rem -= binomial(c, i);
    }

    Board b;
    b.set(nth_square(w), Cell::Dwarf);
    for (int j = 0; j < k_; ++j) {
        const int s = (labels[j] >= w) ? labels[j] + 1 : labels[j]; // skip dwarf square w
        b.set(nth_square(s), Cell::Troll);
    }
    return {b, side};
}

} // namespace thud
