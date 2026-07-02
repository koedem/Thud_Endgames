#ifndef THUD_BOARD_H
#define THUD_BOARD_H

#include <array>
#include <cstdint>
#include <string>

namespace thud {

constexpr int BOARD_DIM  = 15;                 // 15x15 bounding square
constexpr int NUM_CELLS  = BOARD_DIM * BOARD_DIM; // 225 array slots
constexpr int CORNER_CUT = 5;                  // triangle leg removed at each corner
constexpr int CENTER     = 7;                  // Thudstone row/col

// Contents of a single array slot.
enum class Cell : uint8_t {
    Empty,   // playable, unoccupied
    Dwarf,
    Troll,
    Stone,   // the central Thudstone: blocks movement, never occupiable
    Void     // off-board (a cut corner) — sentinel so move-gen can't wander off
};

// A square is just the flat array index in [0, NUM_CELLS).
using Square = int;

constexpr Square sq(int r, int c)  { return r * BOARD_DIM + c; }
constexpr int    row(Square s)     { return s / BOARD_DIM; }
constexpr int    col(Square s)     { return s % BOARD_DIM; }

// Chess-style coordinates: file letter (column a..o) + rank number, 1-indexed
// with rank 1 at the bottom of the printed board.
constexpr char file_char(int c) { return static_cast<char>('a' + c); }
constexpr int  rank_num(int r)  { return BOARD_DIM - r; }
std::string    coord_str(Square s); // e.g. "g9"

// The eight movement directions as (row delta, col delta).
struct Dir { int dr; int dc; };
inline constexpr std::array<Dir, 8> DIRS = {{
    {-1,-1}, {-1, 0}, {-1, 1},
    { 0,-1},          { 0, 1},
    { 1,-1}, { 1, 0}, { 1, 1},
}};

// Octagon geometry: is (r,c) a real playable square?
constexpr bool on_board(int r, int c) {
    if (r < 0 || r >= BOARD_DIM || c < 0 || c >= BOARD_DIM) return false;
    const int rmax = BOARD_DIM - 1;
    if (r + c                 < CORNER_CUT) return false; // top-left
    if (r + (rmax - c)        < CORNER_CUT) return false; // top-right
    if ((rmax - r) + c        < CORNER_CUT) return false; // bottom-left
    if ((rmax - r) + (rmax-c) < CORNER_CUT) return false; // bottom-right
    return true;
}

constexpr bool is_stone(int r, int c) { return r == CENTER && c == CENTER; }

namespace detail {
// The empty board's cell layout, computed at compile time so Board() is a
// plain 225-byte copy (it is constructed in the solvers' innermost loops).
inline constexpr std::array<Cell, NUM_CELLS> EMPTY_BOARD = [] {
    std::array<Cell, NUM_CELLS> a{};
    for (int r = 0; r < BOARD_DIM; ++r)
        for (int c = 0; c < BOARD_DIM; ++c)
            a[sq(r, c)] = !on_board(r, c) ? Cell::Void
                        : is_stone(r, c)  ? Cell::Stone
                                          : Cell::Empty;
    return a;
}();
} // namespace detail

class Board {
public:
    // Geometry set up: Void corners, central Stone, rest Empty.
    constexpr Board() : cells_(detail::EMPTY_BOARD) {}

    Cell at(Square s)      const { return cells_[s]; }
    Cell at(int r, int c)  const { return cells_[sq(r, c)]; }
    void set(Square s, Cell v)   { cells_[s] = v; }
    void set(int r, int c, Cell v) { cells_[sq(r, c)] = v; }

    int  count(Cell v) const;
    std::string to_string() const;

    bool operator==(const Board& o) const { return cells_ == o.cells_; }
    bool operator!=(const Board& o) const { return cells_ != o.cells_; }

    // Squares a piece could ever stand on (octagon minus the Thudstone).
    static int playable_squares();

private:
    std::array<Cell, NUM_CELLS> cells_{};
};

} // namespace thud

#endif // THUD_BOARD_H