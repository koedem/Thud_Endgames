#ifndef THUD_INDEX_H
#define THUD_INDEX_H

#include <cstdint>
#include <utility>

#include "board.h"
#include "moves.h"

namespace thud {

inline constexpr int MAX_K = 16; // largest supported troll count

namespace detail {

// Compile-time geometry enumeration and binomial table. The accessors below
// are the innermost operations of the solvers; as compile-time data with
// inline accessors they reduce to plain array loads (as out-of-line functions
// behind static-init guards they dominated the retro profile).
struct Geo {
    std::array<Square, 164>    squares{}; // exactly the occupiable squares
    std::array<int, NUM_CELLS> to_idx{};
    int                        n = 0;
    constexpr Geo() {
        for (auto& x : to_idx) x = -1;
        for (int r = 0; r < BOARD_DIM; ++r)
            for (int c = 0; c < BOARD_DIM; ++c)
                if (on_board(r, c) && !is_stone(r, c)) {
                    to_idx[sq(r, c)] = n;
                    squares[n++]     = sq(r, c);
                }
    }
};
inline constexpr Geo GEO{};

// C(n, r) for n <= 164, r <= MAX_K. The large-r middle of Pascal's triangle
// is never built, so nothing overflows uint64.
struct Binom {
    std::array<std::array<std::uint64_t, MAX_K + 1>, 165> c{};
    constexpr Binom() {
        for (int i = 0; i < 165; ++i) {
            c[i][0] = 1;
            for (int j = 1; j <= MAX_K; ++j)
                c[i][j] = i ? c[i - 1][j - 1] + c[i - 1][j] : 0;
        }
    }
};
inline constexpr Binom BINOM{};

} // namespace detail

// Enumeration of the occupiable squares (the octagon minus the Thudstone).
constexpr int    num_squares()          { return detail::GEO.n; } // == 164
constexpr Square nth_square(int i)      { return detail::GEO.squares[i]; }
constexpr int    square_index(Square s) { return detail::GEO.to_idx[s]; }

// C(n,r) for 0 <= r <= MAX_K, else 0.
constexpr std::uint64_t binomial(int n, int r) {
    return (n < 0 || r < 0 || r > MAX_K || r > n) ? 0 : detail::BINOM.c[n][r];
}

// Build the board for a decoded piece list (square-indices).
inline Board board_from_pieces(int dwarf, const int* trolls, int tc) {
    Board b;
    b.set(nth_square(dwarf), Cell::Dwarf);
    for (int j = 0; j < tc; ++j) b.set(nth_square(trolls[j]), Cell::Troll);
    return b;
}

// The inverse: read a board back into a piece list, in square-index order (so
// the troll list comes out sorted, which every ranking below assumes). Returns
// the troll count and sets `dwarf`, which stays -1 on a board without one.
//
// This is the entry to every board-based rank -- the spec path -- and the only
// place a Board is scanned for pieces; the solver's fast paths carry the piece
// list around instead and never come through here.
inline int pieces_from_board(const Board& b, int& dwarf, int* trolls) {
    const int N = num_squares();
    int       tc = 0;
    dwarf        = -1;
    for (int i = 0; i < N; ++i) {
        const Cell cell = b.at(nth_square(i));
        if (cell == Cell::Dwarf)      dwarf = i;
        else if (cell == Cell::Troll) trolls[tc++] = i;
    }
    return tc;
}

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

    // Decode straight to the piece list: the dwarf square-index and k troll
    // square-indices (ascending) into trolls[0..k). Returns the side to move.
    // unrank() is this plus board_from_pieces().
    Side unrank_pieces(std::uint64_t code, int& dwarf, int* trolls) const;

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
