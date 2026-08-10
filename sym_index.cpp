#include "sym_index.h"

#include <algorithm>
#include <array>
#include <vector>

namespace thud {

namespace {

constexpr int KMAX = MAX_K;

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

} // namespace

namespace detail {

// Precomputed symmetry data over the occupiable square indices.
struct SymData {
    std::array<std::vector<int>, 8> perm; // perm[t][i] = image of square-index i
    std::vector<int>               canon; // lowest-index image over all transforms
    std::vector<int>               reps;  // orbit representatives (canon[i]==i), sorted
    std::vector<int>               rep_pos; // square-index -> position in reps, or -1
    std::vector<int>               tstar;  // first transform with perm[t][i]==canon[i]
    std::vector<int>               t2;     // second such transform, or -1 (generic square)

    SymData() {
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
        // Stabilizer data: squares on a mirror axis/diagonal reach their orbit
        // representative by two transforms (only the excluded centre has more).
        tstar.assign(N, 0);
        t2.assign(N, -1);
        for (int i = 0; i < N; ++i) {
            int first = -1, second = -1;
            for (int t = 0; t < 8; ++t)
                if (perm[t][i] == canon[i]) {
                    if (first < 0) first = t;
                    else if (second < 0) second = t;
                }
            tstar[i] = first;
            t2[i]    = second;
        }
    }
};

} // namespace detail

namespace {

const detail::SymData& sym() {
    static const detail::SymData s;
    return s;
}

} // namespace

const int* sym_perm(int t)  { return sym().perm[t].data(); }
const int* sym_canon()      { return sym().canon.data(); }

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

SymIndex::SymIndex(int k) : k_(k), s_(&sym()) {
    per_side_ = s_->reps.size() * binomial(num_squares() - 1, k_);
}

namespace {

// Rank the position (dwarf at rep w after transform t; trolls mapped by t)
// within the dwarf side of the table.
std::uint64_t rank_via(const detail::SymData& s, int t, int w, const int* trolls_in, int tc,
                       std::uint64_t half_stride) {
    std::array<int, KMAX> ct{};
    for (int j = 0; j < tc; ++j) ct[j] = s.perm[t][trolls_in[j]];
    for (int i = 1; i < tc; ++i) { // insertion sort: tc is tiny
        const int v = ct[i];
        int j = i - 1;
        while (j >= 0 && ct[j] > v) { ct[j + 1] = ct[j]; --j; }
        ct[j + 1] = v;
    }

    // Rank the troll combination over the N-1 squares other than w.
    std::uint64_t troll_rank = 0;
    for (int j = 0; j < tc; ++j) {
        const int label = (ct[j] > w) ? ct[j] - 1 : ct[j];
        troll_rank += binomial(label, j + 1);
    }
    return static_cast<std::uint64_t>(s.rep_pos[w]) * half_stride + troll_rank;
}

} // namespace

std::uint64_t SymIndex::rank_pieces(int dwarf, const int* trolls_in, int tc,
                                    Side stm) const {
    const detail::SymData& s = *s_;
    const int              w = s.canon[dwarf];
    const std::uint64_t pos =
        rank_via(s, s.tstar[dwarf], w, trolls_in, tc, binomial(num_squares() - 1, k_));
    return (stm == Side::Troll ? per_side_ : 0) + pos;
}

int SymIndex::rank_all(int dwarf, const int* trolls_in, int tc, Side stm,
                       std::uint64_t out[2]) const {
    const detail::SymData& s = *s_;
    const int              w = s.canon[dwarf];
    const std::uint64_t half_stride = binomial(num_squares() - 1, k_);
    const std::uint64_t off = (stm == Side::Troll ? per_side_ : 0);
    out[0] = off + rank_via(s, s.tstar[dwarf], w, trolls_in, tc, half_stride);
    if (s.t2[dwarf] < 0) return 1;
    out[1] = off + rank_via(s, s.t2[dwarf], w, trolls_in, tc, half_stride);
    return out[1] == out[0] ? 1 : 2;
}

int SymIndex::rank_all(const Board& b, Side stm, std::uint64_t out[2]) const {
    const int N = num_squares();
    int dwarf = -1, tc = 0;
    std::array<int, KMAX> trolls{};
    for (int i = 0; i < N; ++i) {
        const Cell cell = b.at(nth_square(i));
        if (cell == Cell::Dwarf)      dwarf = i;
        else if (cell == Cell::Troll) trolls[tc++] = i;
    }
    return rank_all(dwarf, trolls.data(), tc, stm, out);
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

Side SymIndex::unrank_pieces(std::uint64_t code, int& dwarf, int* trolls) const {
    const int N = num_squares();
    const Side side = (code >= per_side_) ? Side::Troll : Side::Dwarf;
    std::uint64_t pos = code % per_side_;

    const std::uint64_t C  = binomial(N - 1, k_);
    const int           wi = static_cast<int>(pos / C);
    const int           w  = s_->reps[wi];

    // Decode the troll combination over labels [0, N-1): the largest c with
    // binomial(c, i) <= rem, by binary search; then skip the dwarf square w.
    std::uint64_t rem = pos % C;
    for (int i = k_; i >= 1; --i) {
        int lo = i - 1, hi = N - 2;
        while (lo < hi) {
            const int mid = (lo + hi + 1) >> 1;
            if (binomial(mid, i) <= rem) lo = mid; else hi = mid - 1;
        }
        rem -= binomial(lo, i);
        trolls[i - 1] = (lo >= w) ? lo + 1 : lo;
    }
    dwarf = w;
    return side;
}

std::pair<Board, Side> SymIndex::unrank(std::uint64_t code) const {
    int dwarf = 0;
    std::array<int, KMAX> trolls{};
    const Side side = unrank_pieces(code, dwarf, trolls.data());
    return {board_from_pieces(dwarf, trolls.data(), k_), side};
}

} // namespace thud
