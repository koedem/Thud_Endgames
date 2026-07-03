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
int gen_dwarf_unmoves(const Board& b, Square d, UnMove* out) {
    int n = 0;
    const int r = row(d), c = col(d);
    for (const Dir& dir : DIRS) {
        int rr = r + dir.dr, cc = c + dir.dc;
        while (cell_at(b, rr, cc) == Cell::Empty) {
            out[n++] = {sq(rr, cc), d};
            rr += dir.dr;
            cc += dir.dc;
        }
    }
    return n;
}

// Reverse a quiet troll step: a single step that captured nothing. The troll
// at `t` can only have arrived quietly if it has no adjacent dwarf now (else
// its arrival would have captured). Origin is any adjacent empty square.
int gen_troll_unmoves(const Board& b, Square t, UnMove* out) {
    const int r = row(t), c = col(t);
    if (adjacent_to_dwarf(b, r, c)) return 0;
    int n = 0;
    for (const Dir& dir : DIRS) {
        const int ar = r + dir.dr, ac = c + dir.dc;
        if (cell_at(b, ar, ac) != Cell::Empty) continue;
        out[n++] = {sq(ar, ac), t};
    }
    return n;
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

int generate_unmoves(const Board& b, Side mover, UnMove* out) {
    int n = 0;
    const Cell piece = (mover == Side::Dwarf) ? Cell::Dwarf : Cell::Troll;
    for (Square s = 0; s < NUM_CELLS; ++s) {
        if (b.at(s) != piece) continue;
        if (mover == Side::Dwarf) n += gen_dwarf_unmoves(b, s, out + n);
        else                      n += gen_troll_unmoves(b, s, out + n);
    }
    return n;
}

std::vector<Board> generate_unmoves(const Board& b, Side mover) {
    std::array<UnMove, MAX_UNMOVES> buf{};
    const int n = generate_unmoves(b, mover, buf.data());
    const Cell piece = (mover == Side::Dwarf) ? Cell::Dwarf : Cell::Troll;
    std::vector<Board> out;
    out.reserve(n);
    for (int i = 0; i < n; ++i) {
        Board pb = b;
        pb.set(buf[i].to, Cell::Empty);
        pb.set(buf[i].from, piece);
        out.push_back(pb);
    }
    return out;
}

namespace {

// Chebyshev-adjacency (the "next to" of the capture rules).
inline bool adjacent_sq(Square a, Square b) {
    const int dr = row(a) - row(b), dc = col(a) - col(b);
    return dr >= -1 && dr <= 1 && dc >= -1 && dc <= 1;
}

inline int cheb_dist(Square a, Square b) {
    int dr = row(a) - row(b);
    if (dr < 0) dr = -dr;
    int dc = col(a) - col(b);
    if (dc < 0) dc = -dc;
    return dr > dc ? dr : dc;
}

} // namespace

bool troll_can_capture_1d(const Board& b, Square dwarf_sq,
                          const Square* troll_sqs, int tc) {
    // Step captures, driven from the piece list: only a troll within
    // Chebyshev distance 2 of the dwarf can step onto a square next to it.
    for (int i = 0; i < tc; ++i) {
        const Square t = troll_sqs[i];
        if (cheb_dist(t, dwarf_sq) > 2) continue;
        const int r = row(t), c = col(t);
        for (const Dir& d : DIRS) {
            const int rr = r + d.dr, cc = c + d.dc;
            if (!on_board(rr, cc)) continue;
            const Square e = sq(rr, cc);
            if (cheb_dist(e, dwarf_sq) > 1) continue; // would not capture
            if (b.at(e) == Cell::Empty) return true;
        }
    }
    // A shove needs a line of at least two trolls somewhere.
    bool shove_possible = false;
    for (int i = 0; i < tc && !shove_possible; ++i)
        for (int j = i + 1; j < tc; ++j)
            if (adjacent_sq(troll_sqs[i], troll_sqs[j])) { shove_possible = true; break; }
    if (!shove_possible) return false;

    const int r = row(dwarf_sq), c = col(dwarf_sq);
    // Shove: from each candidate landing square e, walk each ray outward over
    // empty squares; a troll met at distance dist >= 2 can be shoved to e iff
    // the consecutive troll line continuing outward has length >= dist.
    for (const Dir& e : DIRS) {
        const int er = r + e.dr, ec = c + e.dc;
        if (!on_board(er, ec) || b.at(er, ec) != Cell::Empty) continue;
        for (const Dir& u : DIRS) {
            int rr = er + u.dr, cc = ec + u.dc, dist = 1;
            while (on_board(rr, cc) && b.at(rr, cc) == Cell::Empty) {
                rr += u.dr;
                cc += u.dc;
                ++dist;
            }
            if (dist < 2 || !on_board(rr, cc) || b.at(rr, cc) != Cell::Troll) continue;
            int L = 0, ar = rr, ac = cc; // troll run from the lead, outward
            while (on_board(ar, ac) && b.at(ar, ac) == Cell::Troll) {
                ++L;
                ar += u.dr;
                ac += u.dc;
            }
            if (L >= dist) return true;
        }
    }
    return false;
}

int quiet_moves_1d(const Board& b, Side side, Square dwarf_sq,
                   const Square* troll_sqs, int tc, UnMove* out) {
    int n = 0;
    if (side == Side::Dwarf) { // queen slides, never capturing
        const int r = row(dwarf_sq), c = col(dwarf_sq);
        for (const Dir& d : DIRS) {
            int rr = r + d.dr, cc = c + d.dc;
            while (on_board(rr, cc) && b.at(rr, cc) == Cell::Empty) {
                out[n++] = {dwarf_sq, sq(rr, cc)};
                rr += d.dr;
                cc += d.dc;
            }
        }
        return n;
    }
    for (int j = 0; j < tc; ++j) { // steps that do not land next to the dwarf
        const Square t = troll_sqs[j];
        const int r = row(t), c = col(t);
        for (const Dir& d : DIRS) {
            const int rr = r + d.dr, cc = c + d.dc;
            if (!on_board(rr, cc) || b.at(rr, cc) != Cell::Empty) continue;
            const Square to = sq(rr, cc);
            if (adjacent_sq(to, dwarf_sq)) continue; // landing would capture
            out[n++] = {t, to};
        }
    }
    return n;
}

int quiet_unmoves_1d(const Board& b, Side mover, Square dwarf_sq,
                     const Square* troll_sqs, int tc, UnMove* out) {
    int n = 0;
    if (mover == Side::Dwarf) { // slide origins = the same empty ray squares
        const int r = row(dwarf_sq), c = col(dwarf_sq);
        for (const Dir& d : DIRS) {
            int rr = r + d.dr, cc = c + d.dc;
            while (on_board(rr, cc) && b.at(rr, cc) == Cell::Empty) {
                out[n++] = {sq(rr, cc), dwarf_sq};
                rr += d.dr;
                cc += d.dc;
            }
        }
        return n;
    }
    for (int j = 0; j < tc; ++j) {
        const Square t = troll_sqs[j];
        if (adjacent_sq(t, dwarf_sq)) continue; // cannot have arrived quietly
        const int r = row(t), c = col(t);
        for (const Dir& d : DIRS) {
            const int rr = r + d.dr, cc = c + d.dc;
            if (on_board(rr, cc) && b.at(rr, cc) == Cell::Empty)
                out[n++] = {sq(rr, cc), t};
        }
    }
    return n;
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
