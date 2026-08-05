#ifndef THUD_CTABLE_H
#define THUD_CTABLE_H

#include <cstdint>
#include <string>
#include <vector>

namespace thud {

// The v5 compressed table format.
//
// Two measured properties of a solved 1-vs-k table drive the layout:
//
//  - The packed 2-bit value region is dominated by LONG-RANGE repetition --
//    whole troll-rank stretches recur across dwarf slots -- rather than by
//    runs. Runs average 9.6 positions at k=4, so run-length coding wins only
//    2.2x, while zstd over independent 64 KB blocks wins 39x. Blocks are
//    therefore compressed whole and independently: the block holding
//    position i is i >> CT_BLOCK_SHIFT, with no search and no cross-block
//    state, at the price of decompressing a whole block per cold probe.
//
//  - The uint8 dtc region is almost entirely derivable and is not stored.
//    DTC == DTC_INF exactly when the value is M (the four-value theorem's
//    no-progress case), which the value region already records; of the rest,
//    99.9% are DTC 1. Only DTC >= 2 is written out, as a per-block list.
//    At k=4 that is 43,277 records standing in for 1.47 billion dtc bytes.
//
// Together these take k=4 from 1.84 GB to ~9.6 MB. The solver writes this
// format directly (write_ctable): its DTC pass emits the records themselves,
// so no dtc region is ever built to be thrown away -- at k=6 that is 1.23 TB
// neither written nor read back. `compress` remains for converting the v4
// tables that were solved before the format existed.
//
// File layout (all little-endian, offsets absolute):
//
//   CHeader                     magic stamped LAST, as v4 does, so an
//                               interrupted run leaves an unreadable file
//   compressed value blocks     concatenated, in block order
//   block directory             nblocks+1 u64 file offsets; block b spans
//                               [dir[b], dir[b+1]), and a length equal to the
//                               block's raw size means it is stored verbatim
//   exception records           exc_count u32, in block then offset order
//   exception directory         nblocks+1 u64 prefix-summed record counts

// A block is 2^18 positions = 8192 packed words = exactly 64 KB raw. This is
// the size the ratio was measured at, and it is stable across k there
// (k=3 42.0x, k=4 38.9x); larger blocks measured better but not consistently
// so, and they cost proportionally more per cold probe.
inline constexpr unsigned      CT_BLOCK_SHIFT = 18;
inline constexpr std::uint64_t CT_BLOCK_POS   = std::uint64_t(1) << CT_BLOCK_SHIFT;
inline constexpr std::uint64_t CT_BLOCK_WORDS = CT_BLOCK_POS / 32;
inline constexpr std::size_t   CT_BLOCK_BYTES = std::size_t(CT_BLOCK_WORDS) * 8;

// One exception record, u32: the position's offset within its block in bits
// [0, CT_BLOCK_SHIFT), then the raw uint8 dtc. Fixed width so a block's
// records can be binary-searched in place. A packed 3-byte record (18 bits
// of offset + 6 of dtc) would save ~0.5 GB at k=6, but 6 bits caps dtc at 65
// against an observed maximum of 61 -- too tight to build a format on.
inline constexpr unsigned CT_EXC_DTC_SHIFT = CT_BLOCK_SHIFT;
inline constexpr unsigned CT_EXC_DTC_MASK  = 0xFFu;

inline constexpr std::uint32_t CT_VERSION   = 5;
inline constexpr std::uint32_t CT_CODEC_ZSTD = 1;

// Header of a v5 file. Fixed 72 bytes, no padding.
struct CHeader {
    char          magic[4];     // "THUD"; zeroed until the file is complete
    std::uint32_t version;      // CT_VERSION
    std::int32_t  k;
    std::uint32_t codec;        // CT_CODEC_ZSTD
    std::uint64_t size;         // positions
    std::uint32_t block_shift;  // CT_BLOCK_SHIFT
    std::uint32_t reserved;
    std::uint64_t nblocks;
    std::uint64_t dir_off;
    std::uint64_t exc_off;
    std::uint64_t exc_dir_off;
    std::uint64_t exc_count;
};
static_assert(sizeof(CHeader) == 72, "v5 header must be exactly 72 bytes");

struct CompressStats {
    std::uint64_t positions   = 0;
    std::uint64_t in_bytes    = 0;
    std::uint64_t out_bytes   = 0;
    std::uint64_t value_bytes = 0; // compressed blocks only
    std::uint64_t dir_bytes   = 0; // both directories
    std::uint64_t exc_bytes   = 0;
    std::uint64_t exc_count   = 0;
    std::uint64_t nblocks     = 0;
    std::uint64_t max_block   = 0; // largest compressed block, bytes
    std::uint64_t raw_blocks  = 0; // blocks that did not compress
    std::uint64_t ms          = 0;
};

// Write a v5 file from a finished solve: `values` is the packed 2-bit region
// exactly as the solver left it, `recs` its DTC >= 2 exceptions, dtc_rec-packed
// and ascending (solve_endgame_retro's exc_out). Blocks are compressed on a
// thread gang (THUD_THREADS overrides) and written in index order.
CompressStats write_ctable(const std::string& out_path, int k, std::uint64_t S,
                           const std::uint64_t* values,
                           const std::vector<std::uint64_t>& recs,
                           int level = 19, unsigned threads = 0);

// Convert a v4 table to v5, for the tables that predate the format. Also the
// one place the derived-dtc contract can still be checked position by
// position rather than by counting: every position is tested for
// `dtc == DTC_INF <=> value == M`, and a violation throws instead of
// producing a table whose dtc cannot be reconstructed.
CompressStats compress_table(const std::string& in_path, const std::string& out_path,
                             int level = 19, unsigned threads = 0);

// Conventional path for the compressed k-troll table inside a directory.
// Distinct from table_path()'s .tb so both formats can share a directory.
std::string ctable_path(const std::string& dir, int k);

} // namespace thud

#endif // THUD_CTABLE_H
