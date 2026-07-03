#include "index.h"

#include <algorithm>
#include <array>
#include <vector>

namespace thud {

namespace {

constexpr int KMAX = MAX_K;

} // namespace

EndgameIndex::EndgameIndex(int k) : k_(k) {
    const int N = num_squares();
    per_side_ = binomial(N, k_) * static_cast<std::uint64_t>(N - k_);
}

std::uint64_t EndgameIndex::rank_pieces(int dwarf, const int* trolls_in, int tc,
                                        Side stm) const {
    const int N = num_squares();

    std::array<int, KMAX> trolls{}; // combinatorial number system needs ascending
    for (int i = 0; i < tc; ++i) trolls[i] = trolls_in[i];
    for (int i = 1; i < tc; ++i) { // insertion sort: tc is tiny (and often sorted)
        const int v = trolls[i];
        int j = i - 1;
        while (j >= 0 && trolls[j] > v) { trolls[j + 1] = trolls[j]; --j; }
        trolls[j + 1] = v;
    }

    // Rank the unordered troll set (combinatorial number system).
    std::uint64_t troll_rank = 0;
    for (int i = 0; i < tc; ++i) troll_rank += binomial(trolls[i], i + 1);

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
        const Cell cell = b.at(nth_square(i));
        if (cell == Cell::Dwarf)      dwarf = i;
        else if (cell == Cell::Troll) trolls[tc++] = i;
    }
    return rank_pieces(dwarf, trolls.data(), tc, stm);
}

Side EndgameIndex::unrank_pieces(std::uint64_t code, int& dwarf, int* trolls) const {
    const int N = num_squares();

    const Side side = (code >= per_side_) ? Side::Troll : Side::Dwarf;
    std::uint64_t pos = code % per_side_;

    const std::uint64_t troll_rank  = pos / (N - k_);
    const std::uint64_t dwarf_order = pos % (N - k_);

    // Decode the troll combination (ascending square indices): the largest c
    // with binomial(c, i) <= rem, found by binary search over the column.
    std::uint64_t rem = troll_rank;
    for (int i = k_; i >= 1; --i) {
        int lo = i - 1, hi = N - 1;
        while (lo < hi) {
            const int mid = (lo + hi + 1) >> 1;
            if (binomial(mid, i) <= rem) lo = mid; else hi = mid - 1;
        }
        trolls[i - 1] = lo;
        rem -= binomial(lo, i);
    }

    // The dwarf is the dwarf_order-th free square index: bump it past each
    // troll it does not precede (trolls ascending).
    int d = static_cast<int>(dwarf_order);
    for (int j = 0; j < k_; ++j)
        if (trolls[j] <= d) ++d;
    dwarf = d;
    return side;
}

std::pair<Board, Side> EndgameIndex::unrank(std::uint64_t code) const {
    int dwarf = 0;
    std::array<int, KMAX> trolls{};
    const Side side = unrank_pieces(code, dwarf, trolls.data());
    return {board_from_pieces(dwarf, trolls.data(), k_), side};
}

} // namespace thud
