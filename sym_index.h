#ifndef THUD_SYM_INDEX_H
#define THUD_SYM_INDEX_H

#include <cstdint>
#include <utility>

#include "board.h"
#include "index.h"
#include "moves.h"

namespace thud {

// Apply one of the 8 dihedral (D4) board transforms (t in [0,8)) to a board.
// t = 0 is the identity. Used for validating symmetry invariance.
Board sym_transform(const Board& b, int t);

namespace detail { struct SymData; } // precomputed D4 tables (sym_index.cpp)

// The same D4 tables SymIndex ranks through, exposed for analyses that work on
// square-index sets directly instead of on boards: sym_perm(t)[i] is the image
// of square-index i under transform t (t = 0 the identity), and sym_canon()[i]
// is i's orbit representative, the lowest-index image over all 8. Both point at
// the one precomputed copy, so a hot loop should hoist the pointer.
const int* sym_perm(int t);
const int* sym_canon();

// Symmetry-folded indexing for "1 dwarf vs k trolls".
//
// The dwarf is anchored to a fundamental-domain representative (the lowest-index
// square of its D4 orbit); the troll set is ranked over the remaining squares.
// rank() canonicalizes its argument, so all 8 transforms of a position share a
// code. This is a bijection over the slot space (axis-symmetric dwarf squares
// keep a small amount of redundancy), giving a ~7-8x reduction over EndgameIndex.
class SymIndex {
public:
    explicit SymIndex(int k);

    std::uint64_t size() const     { return 2 * per_side_; } // includes side-to-move
    std::uint64_t per_side() const { return per_side_; }
    std::uint64_t rank(const Board& b, Side stm) const;      // canonicalizes internally
    std::pair<Board, Side> unrank(std::uint64_t code) const; // a canonical representative

    // Decode straight to the piece list: the dwarf square-index (an orbit
    // representative) and k troll square-indices (ascending) into trolls.
    // Returns the side to move. unrank() is this plus board_from_pieces().
    Side unrank_pieces(std::uint64_t code, int& dwarf, int* trolls) const;

    // Rank directly from compact square-indices (square_index values), skipping
    // the board scan rank() does; the trolls need not be sorted. Equivalent to
    // rank() on the corresponding board (canonicalizes internally).
    std::uint64_t rank_pieces(int dwarf, const int* trolls, int tc, Side stm) const;

    // All slot codes of the position's symmetry class, written to out[0..n).
    // Returns n = 1 for a generic dwarf square; n = 2 when the dwarf sits on a
    // mirror axis or diagonal, where the residual reflection is deliberately
    // not deduped and the class occupies two slots (out[0] == rank()'s code).
    // Retrograde propagation must deliver events to every slot of a class.
    int rank_all(int dwarf, const int* trolls, int tc, Side stm,
                 std::uint64_t out[2]) const;
    int rank_all(const Board& b, Side stm, std::uint64_t out[2]) const;

    int k() const { return k_; }

private:
    int                    k_;
    std::uint64_t          per_side_; // = |orbit reps| * C(num_squares-1, k)
    const detail::SymData* s_;        // cached: avoids the static-init guard per call
};

} // namespace thud

#endif // THUD_SYM_INDEX_H
