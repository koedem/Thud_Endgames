#ifndef THUD_TABLEBASE_H
#define THUD_TABLEBASE_H

#include <memory>
#include <string>
#include <vector>

#include "board.h"
#include "moves.h"
#include "solver.h" // Table

namespace thud {

// On-disk persistence for a SymIndex-indexed "1 dwarf vs k trolls" table in
// the uncompressed v4 format. Nothing produces v4 any more -- solves write
// v5 directly (see write_ctable) -- but the tables solved before the format
// existed are still read through TableMap, and `compress` still converts
// them, so the reader and this in-RAM pair stay.
void  save_table(const Table& t, const std::string& path);
Table load_table(const std::string& path);

namespace detail { struct BlockCache; } // per-thread v5 scratch (tablebase.cpp)

// One stored DTC >= 2 record of a v5 table: an absolute position and its DTC.
// Everything else is derived, so these records are the whole of what the
// format knows about distance -- which makes them the fastest way to answer
// questions about deep positions, since reaching them needs no decompression.
struct DtcException {
    std::uint64_t position;
    Dtc           dtc;
};

// Read-only mapping of a finished table file, v4 or v5 — the format is taken
// from the header, and every consumer probes both the same way.
//
// Neither format is decoded into RAM by default (materialize_values() is the
// opt-in exception, for scattered probing). For v4, `value[i]` unpacks the 2-bit
// region and `dtc[i]` reads the uint8 region in place, so the resident
// footprint is demand-paged, evictable page cache. For v5, `value[i]`
// decompresses the containing block into a per-thread cache (one block, kept
// until another is asked for) and `dtc[i]` derives DTC_INF from the value,
// defaults to 1, and binary-searches the block's exception records for the
// rest. Probes stay subscripts in both cases, so callers — including the
// verifier's templates, which also accept an in-RAM Table — need not care.
//
// This is also how class k-1's values are fed to the class-k solve without
// holding them in anonymous RAM (see value_view(), v4-only for now).
class TableMap {
public:
    explicit TableMap(const std::string& path);
    ~TableMap();
    TableMap(const TableMap&)            = delete;
    TableMap& operator=(const TableMap&) = delete;

    // Subscript proxies. They hold a back-pointer, which is safe because a
    // TableMap is neither copyable nor movable and is always held by pointer.
    class Values {
    public:
        explicit Values(const TableMap* t) : t_(t) {}
        int operator[](std::uint64_t i) const { return t_->value_at(i); }
    private:
        const TableMap* t_;
    };
    class Dtcs {
    public:
        explicit Dtcs(const TableMap* t) : t_(t) {}
        Dtc operator[](std::uint64_t i) const { return t_->dtc_at(i); }
    private:
        const TableMap* t_;
    };

    Values value{this}; // value[i]: decoded optimal margin
    Dtcs   dtc{this};   // dtc[i]:   plies to the next capture, DTC_INF if none

    int           k()          const { return k_; }
    std::uint64_t size()       const { return size_; }
    bool          compressed() const { return compressed_; }

    // Stored DTC >= 2 records; 0 for v4, where nothing is derived. Equal to
    // the solver's `settles` counter, so it doubles as a cross-check.
    std::uint64_t exception_count() const { return exc_n_; }
    std::uint64_t block_count() const { return nblocks_; }

    // The records stored for block b, in index order, replacing `out`. Reads
    // them straight from the mapping: no block is decompressed, so a scan of
    // every deep position in the table costs the records alone rather than
    // the whole value region. Yields nothing for v4, which stores none.
    void block_exceptions(std::uint64_t b, std::vector<DtcException>& out) const;

    // The packed 2-bit region the v5 compressor recompresses verbatim. v4 only.
    const std::uint64_t* packed_values() const;

    // The previous-class input the solver takes, over the mapped region. v4
    // only; a compressed table is fed to a solve through decompress_values().
    ValueView value_view() const;

    // Decompresses the value region once into anonymous RAM and probes it
    // there afterwards, so `value[i]` becomes a single array read and no block
    // is ever decompressed again. `dtc[i]` is unaffected: it keeps deriving
    // DTC_INF from the value and binary-searching the mapped exception
    // records, which were never compressed to begin with.
    //
    // This is what makes a full-sweep verify of a large class possible. The
    // verifier's successor probes scatter across the whole index by nature --
    // that is the point of a Bellman recomputation -- and under block probing
    // each one costs a whole 64 KB decompression (10.5 us measured cold),
    // which is what held the k=6 sweep to 22,292 positions/s against a
    // compute-bound rate three orders of magnitude higher. Materialized, a
    // successor probe costs about what computing its index does.
    //
    // The cost is 2 bits per position of anonymous memory -- 287 GiB at k=6,
    // 10.9 at k=5 -- so it is for machines that have it, not a default. The
    // region is backed by MADV_HUGEPAGE: at k=6 it spans 75 million 4 KiB
    // pages, and random probing into that many is a TLB problem before it is a
    // bandwidth one. No-op for a v4 table, which is already flat, and
    // idempotent. Not thread-safe against concurrent probes -- call it before
    // fanning out.
    void materialize_values(unsigned threads = 0);

    // Decompresses the whole value region into `out` (resized to the packed
    // word count), reproducing exactly the words a v4 file stores, so the
    // result can be read as a plain packed region at full speed.
    //
    // This is how a compressed table feeds a solve. Probing it block by block
    // would be far slower: the solver ranks a k-1 position with the dwarf
    // moved onto the captured troll's square, and the dwarf is the
    // slowest-varying index coordinate, so consecutive sweep positions land in
    // unrelated blocks and each probe would pay a whole decompression. One
    // streaming pass up front costs a couple of seconds and removes the
    // question. Only the value region is decompressed -- the solver never
    // needs a previous class's DTCs -- so this is a fraction of the v4 file it
    // replaces: 11.7 GB against 58.6 GB at k = 5. v4 tables simply copy.
    void decompress_values(std::vector<std::uint64_t>& out, unsigned threads = 0) const;

private:
    int  value_at(std::uint64_t i) const;
    Dtc  dtc_at(std::uint64_t i) const;
    // Decompresses block b into this thread's cache unless it is already there.
    const std::uint64_t* block(std::uint64_t b) const;
    // Shared body of decompress_values() and materialize_values(): writes
    // words_n_ packed words to `out` on a thread gang.
    void decompress_into(std::uint64_t* out, unsigned threads) const;

    std::uint64_t bytes_       = 0; // mapped length (whole file)
    std::uint64_t size_        = 0; // positions
    std::uint64_t words_n_     = 0; // packed value words
    int           k_           = 0;
    int           m_           = 0; // the no-progress margin, 1 - 4k
    char*         map_         = nullptr;
    bool          compressed_  = false;
    // Whether value probes can read words_ directly: true for v4, and for a
    // v5 table once materialize_values() has run. False means block probing.
    bool          vflat_       = false;

    const std::uint64_t* words_ = nullptr; // packed value region, flat
    const Dtc*           dtcb_  = nullptr; // v4: dtc region

    std::uint64_t* vmat_       = nullptr;  // materialized value region, if any
    std::uint64_t  vmat_bytes_ = 0;

    std::uint64_t        exc_n_   = 0;     // v5
    std::uint64_t        nblocks_ = 0;
    const std::uint64_t* dir_     = nullptr;
    const std::uint32_t* exc_     = nullptr;
    const std::uint64_t* edir_    = nullptr;
    mutable std::vector<std::unique_ptr<detail::BlockCache>> slots_;
};

// Conventional path for the k-troll table inside a directory.
std::string table_path(const std::string& dir, int k);

// The table a consumer should open: the compressed one when it exists, the
// v4 file otherwise. Both probe identically, so the choice is purely about
// which fits in memory.
std::string open_table_path(const std::string& dir, int k);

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
