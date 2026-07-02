#ifndef THUD_INDEX_H
#define THUD_INDEX_H

#include <cstdint>
#include <utility>

#include "board.h"
#include "moves.h"

namespace thud {

// Enumeration of the occupiable squares (the octagon minus the Thudstone).
int    num_squares();           // == 164
Square nth_square(int i);        // square-index [0,num_squares) -> board Square
int    square_index(Square s);  // board Square -> square-index, or -1

inline constexpr int MAX_K = 16; // largest supported troll count

std::uint64_t binomial(int n, int r); // C(n,r) for 0 <= r <= 16, else 0

// Bijective indexing for the "1 dwarf vs k trolls" material class.
//
// A position is (side-to-move, dwarf square, unordered set of k troll squares).
// rank/unrank are exact inverses over [0, size). No symmetry folding yet.
class EndgameIndex {
public:
    explicit EndgameIndex(int k);

    std::uint64_t size() const     { return 2 * per_side_; } // includes side-to-move
    std::uint64_t per_side() const { return per_side_; }     // codes per side
    std::uint64_t rank(const Board& b, Side stm) const;
    std::pair<Board, Side> unrank(std::uint64_t code) const;

    // Rank directly from compact square-indices (square_index values): the dwarf
    // and `tc` troll indices. Skips the board scan that rank() does; the trolls
    // need not be sorted. Equivalent to rank() on the corresponding board.
    std::uint64_t rank_pieces(int dwarf, const int* trolls, int tc, Side stm) const;

    // Same interface as SymIndex::rank_all: every slot code of the position's
    // class. Without folding that is always exactly one code.
    int rank_all(int dwarf, const int* trolls, int tc, Side stm,
                 std::uint64_t out[2]) const {
        out[0] = rank_pieces(dwarf, trolls, tc, stm);
        return 1;
    }
    int rank_all(const Board& b, Side stm, std::uint64_t out[2]) const {
        out[0] = rank(b, stm);
        return 1;
    }

    int k() const { return k_; }

private:
    int           k_;
    std::uint64_t per_side_; // positions for one side = C(N,k) * (N-k)
};

} // namespace thud

#endif // THUD_INDEX_H
