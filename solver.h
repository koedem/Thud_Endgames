#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <cstdint>
#include <vector>

namespace thud {

// A solved tablebase for the "1 dwarf vs k trolls" material class.
// value[code] is the optimal score margin (dwarf POV) for that position,
// indexed by EndgameIndex(k).
struct Table {
    int                  k = 0;
    std::vector<int16_t> value;
};

// Solve class (1 dwarf, k trolls). `prev` must be the solved (k-1) table,
// or nullptr when k == 0.
Table solve_endgame(int k, const Table* prev);

} // namespace thud

#endif // THUD_SOLVER_H
