#ifndef THUD_TABLEBASE_H
#define THUD_TABLEBASE_H

#include <string>
#include <vector>

#include "board.h"
#include "moves.h"
#include "solver.h" // Table

namespace thud {

// On-disk persistence for a SymIndex-indexed "1 dwarf vs k trolls" table.
void  save_table(const Table& t, const std::string& path);
Table load_table(const std::string& path);

// Conventional path for the k-troll table inside a directory.
std::string table_path(const std::string& dir, int k);

// A loaded family of "1 dwarf vs t trolls" tables, queryable by position.
class Tablebase {
public:
    void load(const std::string& dir, int max_k);

    int          max_k() const { return static_cast<int>(tables_.size()) - 1; }
    bool         has(int troll_count) const;
    const Table& table(int troll_count) const { return tables_[troll_count]; }

    // Optimal score margin (dwarf POV) for a position with one dwarf and any
    // number of trolls, including the terminal cases (0 dwarfs, 0 trolls).
    int probe(const Board& b, Side stm) const;

    // Plies to the next capture under optimal play (DTC_INF if none). Returns 0
    // for terminal positions (no dwarf, or a lone dwarf with no trolls).
    int probe_dtc(const Board& b, Side stm) const;

private:
    std::vector<Table> tables_; // indexed by troll count
};

} // namespace thud

#endif // THUD_TABLEBASE_H
