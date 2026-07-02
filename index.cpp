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
    std::sort(trolls.begin(), trolls.begin() + tc);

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
        while (binomial(c + 1, i) <= rem) ++c;
        trolls[i - 1] = c;
        rem -= binomial(c, i);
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
    b.set(nth_square(dwarf), Cell::Dwarf);
    for (int j = 0; j < k_; ++j) b.set(nth_square(trolls[j]), Cell::Troll);
    return {b, side};
}

} // namespace thud
