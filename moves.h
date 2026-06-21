#ifndef THUD_MOVES_H
#define THUD_MOVES_H

#include <array>
#include <cstdint>
#include <vector>

#include "board.h"

namespace thud {

enum class Side : uint8_t { Dwarf, Troll };

constexpr Side other(Side s) {
    return s == Side::Dwarf ? Side::Troll : Side::Dwarf;
}

// A move: the moving piece goes from -> to, and removes `n_captures` pieces
// listed in `captures`. For a dwarf hurl, the single captured troll sits on
// `to`. For a troll move/shove, the captured dwarfs are neighbours of `to`.
struct Move {
    Square from = 0;
    Square to   = 0;
    std::array<Square, 8> captures{};
    uint8_t n_captures = 0;
};

std::vector<Move> generate_moves(const Board& b, Side side);
Board             apply_move(const Board& b, const Move& m, Side side);

// Count leaf nodes at exactly `depth`, alternating sides, starting with `side`.
std::uint64_t perft(const Board& b, Side side, int depth);

} // namespace thud

#endif // THUD_MOVES_H
