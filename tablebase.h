#ifndef THUD_TABLEBASE_H
#define THUD_TABLEBASE_H

#include <memory>
#include <string>
#include <vector>

#include "board.h"
#include "moves.h"
#include "solver.h" // Table

namespace thud {

// On-disk persistence for a SymIndex-indexed "1 dwarf vs k trolls" table.
void  save_table(const Table& t, const std::string& path);
Table load_table(const std::string& path);

// Creates a table file at its final size up front and maps it writable, so
// the retrograde solver can fill both regions in place (values: one packed
// word copy at the end; dtc: write-once, read-never during the BFS): the
// dirty pages are evictable page cache instead of anonymous RAM. dtc() is
// prefilled with DTC_INF, as solve_endgame_retro's dtc_ext contract requires;
// values() is the packed 2-bit region for its value_ext. finish() stamps the
// header LAST, so an interrupted solve leaves a file without a valid magic
// that load_table refuses. The bytes written are identical to save_table's.
class TableFileWriter {
public:
    TableFileWriter(const std::string& path, int k, std::uint64_t size);
    ~TableFileWriter();
    TableFileWriter(const TableFileWriter&)            = delete;
    TableFileWriter& operator=(const TableFileWriter&) = delete;

    std::uint64_t* values() { return values_; }
    Dtc*           dtc()    { return dtc_; }
    void finish();

private:
    std::uint64_t  size_   = 0; // positions
    std::uint64_t  bytes_  = 0; // total file size
    int            k_      = 0;
    int            fd_     = -1;
    char*          map_    = nullptr;
    std::uint64_t* values_ = nullptr;
    Dtc*           dtc_    = nullptr;
};

// Read-only mapping of a finished v4 table file. Nothing is decoded into
// RAM: `value[i]` reads the packed 2-bit region through a ValueView and
// `dtc[i]` reads the uint8 region in place, so the resident footprint is
// demand-paged, evictable page cache — tables far larger than RAM stay
// probe-able. This is also how class k-1's values are fed to the class-k
// solve without holding them in anonymous RAM.
class TableMap {
public:
    explicit TableMap(const std::string& path);
    ~TableMap();
    TableMap(const TableMap&)            = delete;
    TableMap& operator=(const TableMap&) = delete;

    ValueView  value; // value[i]: decoded optimal margin
    const Dtc* dtc = nullptr;

    int           k()    const { return k_; }
    std::uint64_t size() const { return size_; }

    // The packed 2-bit value region as stored. The v5 compressor recompresses
    // these words verbatim, so it needs them raw rather than through the view.
    const std::uint64_t* packed_values() const { return words_; }

private:
    std::uint64_t        bytes_ = 0; // mapped length (whole file)
    std::uint64_t        size_  = 0; // positions
    int                  k_     = 0;
    char*                map_   = nullptr;
    const std::uint64_t* words_ = nullptr;
};

// Conventional path for the k-troll table inside a directory.
std::string table_path(const std::string& dir, int k);

// A mapped family of "1 dwarf vs t trolls" tables, queryable by position.
class Tablebase {
public:
    void load(const std::string& dir, int max_k);

    int             max_k() const { return static_cast<int>(tables_.size()) - 1; }
    bool            has(int troll_count) const;
    const TableMap& table(int troll_count) const { return *tables_[troll_count]; }

    // Optimal score margin (dwarf POV) for a position with one dwarf and any
    // number of trolls, including the terminal cases (0 dwarfs, 0 trolls).
    int probe(const Board& b, Side stm) const;

    // Plies to the next capture under optimal play (DTC_INF if none). Returns 0
    // for terminal positions (no dwarf, or a lone dwarf with no trolls).
    int probe_dtc(const Board& b, Side stm) const;

private:
    std::vector<std::unique_ptr<TableMap>> tables_; // indexed by troll count
};

} // namespace thud

#endif // THUD_TABLEBASE_H
