#include "board.h"

#include <iomanip>
#include <sstream>

namespace thud {

Board::Board() {
    for (int r = 0; r < BOARD_DIM; ++r) {
        for (int c = 0; c < BOARD_DIM; ++c) {
            Cell v;
            if (!on_board(r, c))      v = Cell::Void;
            else if (is_stone(r, c))  v = Cell::Stone;
            else                      v = Cell::Empty;
            cells_[sq(r, c)] = v;
        }
    }
}

int Board::count(Cell v) const {
    int n = 0;
    for (Cell c : cells_) if (c == v) ++n;
    return n;
}

std::string coord_str(Square s) {
    return std::string(1, file_char(col(s))) + std::to_string(rank_num(row(s)));
}

int Board::playable_squares() {
    int n = 0;
    for (int r = 0; r < BOARD_DIM; ++r)
        for (int c = 0; c < BOARD_DIM; ++c)
            if (on_board(r, c) && !is_stone(r, c)) ++n;
    return n;
}

std::string Board::to_string() const {
    // Index matches the Cell enum order: Empty, Dwarf, Troll, Stone, Void.
    static constexpr char glyph[] = {'.', 'D', 'T', '#', ' '};
    std::ostringstream os;

    os << "    ";                                  // corner above the row labels
    for (int c = 0; c < BOARD_DIM; ++c) os << std::setw(3) << file_char(c);
    os << '\n';

    for (int r = 0; r < BOARD_DIM; ++r) {
        os << std::setw(2) << rank_num(r) << ' ';  // rank label (1 at bottom)
        for (int c = 0; c < BOARD_DIM; ++c)
            os << std::setw(3) << glyph[static_cast<int>(cells_[sq(r, c)])];
        os << '\n';
    }
    return os.str();
}

} // namespace thud