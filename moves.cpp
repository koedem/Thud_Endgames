#include "moves.h"

namespace thud {

namespace {

// Cell at (r,c), treating anything off the octagon as a blocking Void.
inline Cell cell_at(const Board& b, int r, int c) {
    return on_board(r, c) ? b.at(r, c) : Cell::Void;
}

// Fill `caps` with every dwarf adjacent to square `to`; return how many.
uint8_t adjacent_dwarfs(const Board& b, Square to, std::array<Square, 8>& caps) {
    const int r = row(to), c = col(to);
    uint8_t n = 0;
    for (const Dir& d : DIRS) {
        const int nr = r + d.dr, nc = c + d.dc;
        if (cell_at(b, nr, nc) == Cell::Dwarf) caps[n++] = sq(nr, nc);
    }
    return n;
}

void gen_dwarf_moves(const Board& b, Square s, std::vector<Move>& out) {
    const int r = row(s), c = col(s);

    for (const Dir& d : DIRS) {
        // Slides: walk over empty squares (no capture).
        int rr = r + d.dr, cc = c + d.dc;
        while (cell_at(b, rr, cc) == Cell::Empty) {
            out.push_back(Move{s, sq(rr, cc), {}, 0});
            rr += d.dr;
            cc += d.dc;
        }

        // Hurl: line length L = consecutive dwarfs starting at s going back (-d).
        int L = 0, br = r, bc = c;
        while (cell_at(b, br, bc) == Cell::Dwarf) {
            ++L;
            br -= d.dr;
            bc -= d.dc;
        }
        // Throw the lead dwarf 1..L squares forward; must land on a troll.
        for (int dist = 1; dist <= L; ++dist) {
            const int tr = r + dist * d.dr, tc = c + dist * d.dc;
            const Cell t = cell_at(b, tr, tc);
            if (t == Cell::Troll) {
                Move m{s, sq(tr, tc), {}, 1};
                m.captures[0] = sq(tr, tc);
                out.push_back(m);
                break;                  // cannot throw past a troll
            }
            if (t != Cell::Empty) break; // blocked by stone/dwarf/edge
        }
    }
}

void gen_troll_moves(const Board& b, Square s, std::vector<Move>& out) {
    const int r = row(s), c = col(s);

    for (const Dir& d : DIRS) {
        // Single step to an empty square; captures all adjacent dwarfs.
        const int nr = r + d.dr, nc = c + d.dc;
        if (cell_at(b, nr, nc) == Cell::Empty) {
            Move m{s, sq(nr, nc), {}, 0};
            m.n_captures = adjacent_dwarfs(b, m.to, m.captures);
            out.push_back(m);
        }

        // Shove: line length L = consecutive trolls starting at s going back (-d).
        int L = 0, br = r, bc = c;
        while (cell_at(b, br, bc) == Cell::Troll) {
            ++L;
            br -= d.dr;
            bc -= d.dc;
        }
        // Throw the lead troll forward over empty squares; a shove (dist>=2) is
        // legal only when it lands adjacent to at least one dwarf.
        for (int dist = 1; dist <= L; ++dist) {
            const int tr = r + dist * d.dr, tc = c + dist * d.dc;
            if (cell_at(b, tr, tc) != Cell::Empty) break; // path/landing must be clear
            if (dist >= 2) {
                Move m{s, sq(tr, tc), {}, 0};
                m.n_captures = adjacent_dwarfs(b, m.to, m.captures);
                if (m.n_captures > 0) out.push_back(m);
            }
        }
    }
}

bool adjacent_to_dwarf(const Board& b, int r, int c) {
    for (const Dir& d : DIRS)
        if (cell_at(b, r + d.dr, c + d.dc) == Cell::Dwarf) return true;
    return false;
}

// Reverse a dwarf slide: the dwarf at `d` could have arrived from any square
// along a clear queen-ray. Walk outward over empty squares in each direction.
void gen_dwarf_unmoves(const Board& b, Square d, std::vector<Board>& out) {
    const int r = row(d), c = col(d);
    for (const Dir& dir : DIRS) {
        int rr = r + dir.dr, cc = c + dir.dc;
        while (cell_at(b, rr, cc) == Cell::Empty) {
            Board pb = b;
            pb.set(d, Cell::Empty);
            pb.set(sq(rr, cc), Cell::Dwarf);
            out.push_back(pb);
            rr += dir.dr;
            cc += dir.dc;
        }
    }
}

// Reverse a quiet troll step: a single step that captured nothing. The troll
// at `t` can only have arrived quietly if it has no adjacent dwarf now (else
// its arrival would have captured). Origin is any adjacent empty square.
void gen_troll_unmoves(const Board& b, Square t, std::vector<Board>& out) {
    const int r = row(t), c = col(t);
    if (adjacent_to_dwarf(b, r, c)) return;
    for (const Dir& dir : DIRS) {
        const int ar = r + dir.dr, ac = c + dir.dc;
        if (cell_at(b, ar, ac) != Cell::Empty) continue;
        Board pb = b;
        pb.set(t, Cell::Empty);
        pb.set(sq(ar, ac), Cell::Troll);
        out.push_back(pb);
    }
}

} // namespace

std::vector<Move> generate_moves(const Board& b, Side side) {
    std::vector<Move> out;
    const Cell mover = (side == Side::Dwarf) ? Cell::Dwarf : Cell::Troll;
    for (Square s = 0; s < NUM_CELLS; ++s) {
        if (b.at(s) != mover) continue;
        if (side == Side::Dwarf) gen_dwarf_moves(b, s, out);
        else                     gen_troll_moves(b, s, out);
    }
    return out;
}

std::vector<Board> generate_unmoves(const Board& b, Side mover) {
    std::vector<Board> out;
    const Cell piece = (mover == Side::Dwarf) ? Cell::Dwarf : Cell::Troll;
    for (Square s = 0; s < NUM_CELLS; ++s) {
        if (b.at(s) != piece) continue;
        if (mover == Side::Dwarf) gen_dwarf_unmoves(b, s, out);
        else                      gen_troll_unmoves(b, s, out);
    }
    return out;
}

Board apply_move(const Board& b, const Move& m, Side side) {
    Board nb = b;
    const Cell piece = (side == Side::Dwarf) ? Cell::Dwarf : Cell::Troll;
    nb.set(m.from, Cell::Empty);
    for (uint8_t i = 0; i < m.n_captures; ++i) nb.set(m.captures[i], Cell::Empty);
    nb.set(m.to, piece); // placed last (for a hurl, `to` == captured square)
    return nb;
}

std::uint64_t perft(const Board& b, Side side, int depth) {
    if (depth == 0) return 1;
    const std::vector<Move> moves = generate_moves(b, side);
    if (depth == 1) return moves.size();
    std::uint64_t nodes = 0;
    for (const Move& m : moves)
        nodes += perft(apply_move(b, m, side), other(side), depth - 1);
    return nodes;
}

} // namespace thud
