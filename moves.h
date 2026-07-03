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

// A quiet un-move, described as the forward move it reverses: the piece now
// on `to` arrived from `from` (an empty square of `b`). The predecessor
// position is `b` with that piece moved back to `from`.
struct UnMove {
    Square from;
    Square to;
};

// Upper bound on quiet un-moves of one "1 dwarf vs k trolls" position: a
// dwarf reverse-slide covers at most 4 clear lines of <= 14 squares (56);
// each of up to 16 trolls has at most 8 step origins (128).
inline constexpr int MAX_UNMOVES = 128;

// Quiet (non-capturing) predecessors of `b`, assuming `mover` made the last
// move (so in `b` it is other(mover) to move): writes the un-moves into
// out[0..n) and returns n (out needs room for MAX_UNMOVES). The solvers rank
// predecessors straight from these deltas and a piece list, never
// materializing predecessor boards.
//
// Capturing moves (dwarf hurls, troll shoves, and troll steps that take a
// dwarf) are never quiet and are intentionally excluded: in retrograde solving
// they cross material classes and enter as boundary lookups, not as same-class
// predecessors.
int generate_unmoves(const Board& b, Side mover, UnMove* out);

// Board-materializing form of the above (validation and tests).
std::vector<Board> generate_unmoves(const Board& b, Side mover);

// ---- 1-dwarf specializations (retrograde solver fast paths) ----
// These require the board to contain exactly ONE dwarf, at `dwarf_sq`, with
// the trolls listed in troll_sqs[0..tc); they enumerate straight from the
// piece list ("adjacent to a dwarf" collapses to one coordinate comparison,
// and no board scan for pieces is needed). The board is only consulted for
// square emptiness. The general generate_moves/generate_unmoves remain the
// spec; these are validated against them.

// True iff the trolls have a capturing move: some troll can step or shove
// onto an empty square adjacent to the dwarf. Prefilters from the piece
// list: a step capture needs a troll within Chebyshev distance 2 of the
// dwarf, a shove needs two adjacent trolls; most positions decide in a few
// coordinate compares without touching the board.
bool troll_can_capture_1d(const Board& b, Square dwarf_sq,
                          const Square* troll_sqs, int tc);

// Quiet moves of `side` as forward (from,to) deltas: dwarf queen-slides
// (always quiet) or troll steps to empty squares not adjacent to the dwarf
// (landing next to it captures; shoves always capture). out needs room for
// MAX_UNMOVES.
int quiet_moves_1d(const Board& b, Side side, Square dwarf_sq,
                   const Square* troll_sqs, int tc, UnMove* out);

// Piece-list form of generate_unmoves: identical output set, without the
// board scan and adjacency scans.
int quiet_unmoves_1d(const Board& b, Side mover, Square dwarf_sq,
                     const Square* troll_sqs, int tc, UnMove* out);

// Count leaf nodes at exactly `depth`, alternating sides, starting with `side`.
std::uint64_t perft(const Board& b, Side side, int depth);

} // namespace thud

#endif // THUD_MOVES_H
