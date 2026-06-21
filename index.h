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

    int k() const { return k_; }

private:
    int           k_;
    std::uint64_t per_side_; // positions for one side = C(N,k) * (N-k)
};

} // namespace thud

#endif // THUD_INDEX_H
