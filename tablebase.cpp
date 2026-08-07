#include "tablebase.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <zstd.h>

#include "ctable.h"
#include "sym_index.h"

namespace thud {

namespace {

constexpr char     MAGIC[4] = {'T', 'H', 'U', 'D'};
constexpr uint32_t VERSION  = 4; // v4: packed 2-bit value codes ((size+31)/32
                                 // uint64 words, code c = M + {-1,0,3,4}[c],
                                 // pad codes = 1) then uint8 dtc[]. Older
                                 // versions are not readable; regenerate (or
                                 // resurrect the loaders from git history).

// Packed value words for one table (the v4 on-disk layout; identical to the
// solver's working Pack2 representation, including the pad-code fill).
std::uint64_t value_words(std::uint64_t size) { return (size + 31) / 32; }

struct Header {
    char          magic[4];
    std::uint32_t version;
    std::int32_t  k;
    std::uint64_t size;
};

} // namespace

void save_table(const Table& t, const std::string& path) {
    std::ofstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open for write: " + path);

    Header h{};
    std::memcpy(h.magic, MAGIC, 4);
    h.version = VERSION;
    h.k       = t.k;
    h.size    = t.value.size();
    f.write(reinterpret_cast<const char*>(&h), sizeof(h));

    // Pack the values to the 2-bit code layout (value_code throws on any
    // value outside the four-value set, so a bad table cannot be saved).
    const int M = 1 - 4 * t.k;
    std::vector<std::uint64_t> words(value_words(h.size),
                                     0x5555555555555555ULL); // pad codes = 1
    for (std::uint64_t i = 0; i < h.size; ++i) {
        const unsigned sh = unsigned(i & 31) << 1;
        std::uint64_t& w  = words[i >> 5];
        w = (w & ~(3ULL << sh)) |
            (std::uint64_t(value_code(t.value[i], M)) << sh);
    }
    f.write(reinterpret_cast<const char*>(words.data()),
            static_cast<std::streamsize>(words.size() * sizeof(std::uint64_t)));
    f.write(reinterpret_cast<const char*>(t.dtc.data()),
            static_cast<std::streamsize>(t.dtc.size() * sizeof(Dtc)));
    if (!f) throw std::runtime_error("write failed: " + path);
}

Table load_table(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open for read: " + path);

    Header h{};
    f.read(reinterpret_cast<char*>(&h), sizeof(h));
    if (!f || std::memcmp(h.magic, MAGIC, 4) != 0)
        throw std::runtime_error("not a Thud tablebase: " + path);
    if (h.version != VERSION)
        throw std::runtime_error("unsupported tablebase version: " + path);

    const std::uint64_t expected = SymIndex(h.k).size();
    if (h.size != expected)
        throw std::runtime_error("size mismatch for k=" + std::to_string(h.k) +
                                 " in " + path);

    Table t;
    t.k = h.k;
    t.value.resize(h.size);
    t.dtc.resize(h.size);
    // Decode the packed value codes in chunks, then the flat dtc bytes.
    const int M = 1 - 4 * h.k;
    constexpr std::uint64_t CHUNKW = 1u << 17; // words per read (4M codes)
    std::vector<std::uint64_t> wbuf(std::min(value_words(h.size), CHUNKW));
    std::uint64_t at = 0;
    for (std::uint64_t w0 = 0; w0 < value_words(h.size); w0 += CHUNKW) {
        const std::uint64_t n = std::min(CHUNKW, value_words(h.size) - w0);
        f.read(reinterpret_cast<char*>(wbuf.data()),
               static_cast<std::streamsize>(n * sizeof(std::uint64_t)));
        for (std::uint64_t i = 0; i < n; ++i)
            for (unsigned sh = 0; sh < 64 && at < h.size; sh += 2)
                t.value[at++] =
                    static_cast<Value>(M + VAL_DEC[(wbuf[i] >> sh) & 3u]);
    }
    f.read(reinterpret_cast<char*>(t.dtc.data()),
           static_cast<std::streamsize>(h.size * sizeof(Dtc)));
    if (!f) throw std::runtime_error("truncated tablebase: " + path);
    return t;
}

namespace detail {

// One decompressed v5 block, owned by one thread. Slots are handed out by a
// process-wide counter and never shared, so the probe path needs no locking.
struct BlockCache {
    // A single cached block is not enough: a Bellman recomputation probes
    // successors that scatter across the index, and with one way every one of
    // them evicts the last, which measured 21x slower than v4 at k=2. An LRU
    // set absorbs that -- the sweep's own block stays resident while the
    // successor probes cycle through the rest -- but only while the working
    // set fits, so the way count is tunable (THUD_CACHE_BLOCKS) against the
    // 64 KB per way per thread it costs.
    explicit BlockCache(unsigned ways)
        : ids(ways, ~std::uint64_t(0)), stamps(ways, 0), words(ways),
          dctx(ZSTD_createDCtx()) {
        for (auto& w : words) w.resize(CT_BLOCK_WORDS);
    }
    ~BlockCache() { if (dctx) ZSTD_freeDCtx(dctx); }
    BlockCache(const BlockCache&)            = delete;
    BlockCache& operator=(const BlockCache&) = delete;

    std::vector<std::uint64_t>              ids;
    std::vector<std::uint64_t>              stamps;
    std::vector<std::vector<std::uint64_t>> words;
    std::uint64_t                           clock = 0;
    unsigned                                mru   = 0;
    ZSTD_DCtx*                              dctx;
};

} // namespace detail

namespace {

constexpr unsigned    MAX_SLOTS = 4096;
std::atomic<unsigned> g_next_slot{0};

unsigned my_slot() {
    static thread_local const unsigned id =
        g_next_slot.fetch_add(1, std::memory_order_relaxed);
    return id;
}

// Ways per thread per compressed table, 64 KB each.
unsigned cache_ways() {
    static const unsigned n = [] {
        unsigned v = 64;
        if (const char* e = std::getenv("THUD_CACHE_BLOCKS"))
            if (const long t = std::strtol(e, nullptr, 10); t > 0)
                v = std::clamp(static_cast<unsigned>(t), 1u, 65536u);
        return v;
    }();
    return n;
}

} // namespace

TableMap::TableMap(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("cannot open for read: " + path);

    // Both formats open with the same magic followed by a version, so one
    // read decides which header to trust.
    struct { char magic[4]; std::uint32_t version; } tag{};
    if (::read(fd, &tag, sizeof tag) != static_cast<ssize_t>(sizeof tag) ||
        std::memcmp(tag.magic, MAGIC, 4) != 0) {
        ::close(fd);
        throw std::runtime_error("not a Thud tablebase: " + path);
    }

    if (tag.version == VERSION) {
        Header h{};
        if (::pread(fd, &h, sizeof h, 0) != static_cast<ssize_t>(sizeof h)) {
            ::close(fd);
            throw std::runtime_error("truncated tablebase: " + path);
        }
        if (h.size != SymIndex(h.k).size()) {
            ::close(fd);
            throw std::runtime_error("size mismatch for k=" + std::to_string(h.k) +
                                     " in " + path);
        }
        k_       = h.k;
        m_       = 1 - 4 * k_;
        size_    = h.size;
        words_n_ = value_words(size_);
        bytes_   = sizeof(Header) + words_n_ * sizeof(std::uint64_t) +
                   size_ * sizeof(Dtc);
        void* m = ::mmap(nullptr, bytes_, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd); // the mapping keeps the file alive
        if (m == MAP_FAILED) throw std::runtime_error("cannot mmap: " + path);
        map_   = static_cast<char*>(m);
        vflat_ = true; // v4 stores the packed region flat; probes read it in place
        words_ = reinterpret_cast<const std::uint64_t*>(map_ + sizeof(Header));
        dtcb_  = reinterpret_cast<const Dtc*>(map_ + sizeof(Header) +
                                              words_n_ * sizeof(std::uint64_t));
        return;
    }

    if (tag.version != CT_VERSION) {
        ::close(fd);
        throw std::runtime_error("unsupported tablebase version: " + path);
    }

    CHeader     h{};
    struct stat st{};
    if (::pread(fd, &h, sizeof h, 0) != static_cast<ssize_t>(sizeof h) ||
        ::fstat(fd, &st) != 0) {
        ::close(fd);
        throw std::runtime_error("truncated tablebase: " + path);
    }
    if (h.codec != CT_CODEC_ZSTD || h.block_shift != CT_BLOCK_SHIFT) {
        ::close(fd);
        throw std::runtime_error("unsupported v5 codec or block size: " + path);
    }
    if (h.size != SymIndex(h.k).size()) {
        ::close(fd);
        throw std::runtime_error("size mismatch for k=" + std::to_string(h.k) +
                                 " in " + path);
    }
    k_          = h.k;
    m_          = 1 - 4 * k_;
    size_       = h.size;
    words_n_    = value_words(size_);
    nblocks_    = h.nblocks;
    exc_n_      = h.exc_count;
    compressed_ = true;
    bytes_      = static_cast<std::uint64_t>(st.st_size);
    void* m = ::mmap(nullptr, bytes_, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (m == MAP_FAILED) throw std::runtime_error("cannot mmap: " + path);
    map_  = static_cast<char*>(m);
    dir_  = reinterpret_cast<const std::uint64_t*>(map_ + h.dir_off);
    exc_  = reinterpret_cast<const std::uint32_t*>(map_ + h.exc_off);
    edir_ = reinterpret_cast<const std::uint64_t*>(map_ + h.exc_dir_off);
    slots_.resize(MAX_SLOTS);
}

TableMap::~TableMap() {
    if (map_) ::munmap(map_, bytes_);
    if (vmat_) ::munmap(vmat_, vmat_bytes_);
}

const std::uint64_t* TableMap::packed_values() const {
    if (compressed_)
        throw std::runtime_error("packed_values() needs an uncompressed (v4) table");
    return words_;
}

ValueView TableMap::value_view() const {
    if (compressed_)
        throw std::runtime_error("value_view() needs an uncompressed (v4) table; "
                                 "use decompress_values() for a compressed one");
    return ValueView(words_, k_);
}

void TableMap::decompress_values(std::vector<std::uint64_t>& out, unsigned threads) const {
    out.resize(words_n_);
    decompress_into(out.data(), threads);
}

void TableMap::materialize_values(unsigned threads) {
    if (vflat_) return; // v4, or already materialized

    const std::uint64_t bytes = words_n_ * sizeof(std::uint64_t);
    // Anonymous rather than a vector: the vector would zero the whole region
    // before the decompression overwrote it, and at k=6 that is a wasted
    // 287 GiB pass. MAP_NORESERVE because every byte is written immediately
    // anyway, so the commit accounting buys nothing.
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        throw std::runtime_error("cannot allocate " + std::to_string(bytes) +
                                 " bytes for the decompressed value region");
#ifdef MADV_HUGEPAGE
    ::madvise(p, bytes, MADV_HUGEPAGE);
#endif
    try {
        decompress_into(static_cast<std::uint64_t*>(p), threads);
    } catch (...) {
        ::munmap(p, bytes);
        throw;
    }

    vmat_       = static_cast<std::uint64_t*>(p);
    vmat_bytes_ = bytes;
    words_      = vmat_;
    vflat_      = true;
    // block() is unreachable now, so the per-thread LRU sets are dead weight:
    // 64 ways x 64 KB per thread is 512 MB across 128 threads.
    slots_.clear();
    slots_.shrink_to_fit();
}

void TableMap::decompress_into(std::uint64_t* out, unsigned threads) const {
    if (vflat_ || !compressed_) {
        std::memcpy(out, words_, words_n_ * sizeof(std::uint64_t));
        return;
    }

    unsigned nt = threads ? threads : std::max(1u, std::thread::hardware_concurrency());
    if (!threads)
        if (const char* e = std::getenv("THUD_THREADS"))
            if (const long v = std::strtol(e, nullptr, 10); v > 0)
                nt = std::clamp(static_cast<unsigned>(v), 1u, 1024u);
    nt = static_cast<unsigned>(std::min<std::uint64_t>(nt, std::max<std::uint64_t>(1, nblocks_)));

    // Blocks are independent and land at fixed offsets, so this is an
    // embarrassingly parallel scatter straight into the destination -- no
    // per-thread staging and no block cache involved.
    std::atomic<std::uint64_t> next{0};
    std::atomic<bool>          failed{false};
    std::mutex                 errmu;
    std::string                err;

    auto worker = [&] {
        ZSTD_DCtx* d = ZSTD_createDCtx();
        for (;;) {
            const std::uint64_t b = next.fetch_add(1, std::memory_order_relaxed);
            if (b >= nblocks_ || failed.load(std::memory_order_relaxed)) break;
            const std::uint64_t w0   = b * CT_BLOCK_WORDS;
            const std::size_t   rawn = static_cast<std::size_t>(
                                           std::min(CT_BLOCK_WORDS, words_n_ - w0)) *
                                       sizeof(std::uint64_t);
            const std::uint64_t len = dir_[b + 1] - dir_[b];
            const char*         src = map_ + dir_[b];
            std::uint64_t*      dst = out + w0;
            if (len == rawn) {
                std::memcpy(dst, src, rawn);
            } else if (const std::size_t got = ZSTD_decompressDCtx(d, dst, rawn, src, len);
                       ZSTD_isError(got) || got != rawn) {
                const std::lock_guard lk(errmu);
                if (!failed.exchange(true, std::memory_order_relaxed))
                    err = "corrupt compressed block " + std::to_string(b);
                break;
            }
        }
        ZSTD_freeDCtx(d);
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(nt - 1);
        for (unsigned t = 1; t < nt; ++t) pool.emplace_back(worker);
        worker();
    }
    if (failed.load()) throw std::runtime_error(err);
}

void TableMap::block_exceptions(std::uint64_t b, std::vector<DtcException>& out) const {
    out.clear();
    if (!compressed_ || b >= nblocks_) return;
    constexpr std::uint32_t OFF_MASK = (1u << CT_EXC_DTC_SHIFT) - 1;
    const std::uint64_t     p0       = b << CT_BLOCK_SHIFT;
    out.reserve(edir_[b + 1] - edir_[b]);
    for (std::uint64_t i = edir_[b]; i < edir_[b + 1]; ++i) {
        const std::uint32_t r = exc_[i];
        out.push_back({p0 + (r & OFF_MASK),
                       static_cast<Dtc>((r >> CT_EXC_DTC_SHIFT) & CT_EXC_DTC_MASK)});
    }
}

const std::uint64_t* TableMap::block(std::uint64_t b) const {
    const unsigned id = my_slot();
    if (id >= slots_.size())
        throw std::runtime_error("too many threads have probed a compressed table");
    std::unique_ptr<detail::BlockCache>& p = slots_[id];
    if (!p) p = std::make_unique<detail::BlockCache>(cache_ways());
    detail::BlockCache& c    = *p;
    const unsigned      ways = static_cast<unsigned>(c.ids.size());

    // Most probes repeat the block the sweep is already standing in, so try
    // that one before scanning: the scan is what makes a large way count cost
    // more than it saves.
    if (c.ids[c.mru] == b) {
        c.stamps[c.mru] = ++c.clock;
        return c.words[c.mru].data();
    }
    for (unsigned w = 0; w < ways; ++w)
        if (c.ids[w] == b) {
            c.stamps[w] = ++c.clock;
            c.mru       = w;
            return c.words[w].data();
        }
    unsigned victim = 0;
    for (unsigned w = 1; w < ways; ++w)
        if (c.stamps[w] < c.stamps[victim]) victim = w;

    const std::uint64_t w0   = b * CT_BLOCK_WORDS;
    const std::size_t   rawn = static_cast<std::size_t>(
                                   std::min(CT_BLOCK_WORDS, words_n_ - w0)) *
                               sizeof(std::uint64_t);
    const std::uint64_t len = dir_[b + 1] - dir_[b];
    const char*         src = map_ + dir_[b];
    std::uint64_t*      dst = c.words[victim].data();
    // A block whose stored length equals its raw size did not compress and is
    // held verbatim; the writer keeps the two cases from colliding.
    if (len == rawn) {
        std::memcpy(dst, src, rawn);
    } else {
        const std::size_t got = ZSTD_decompressDCtx(c.dctx, dst, rawn, src, len);
        if (ZSTD_isError(got) || got != rawn)
            throw std::runtime_error("corrupt compressed block " + std::to_string(b));
    }
    c.ids[victim]    = b;
    c.stamps[victim] = ++c.clock;
    c.mru            = victim;
    return dst;
}

int TableMap::value_at(std::uint64_t i) const {
    if (vflat_) // v4, or a v5 table whose values have been materialized
        return m_ + VAL_DEC[(words_[i >> 5] >> ((i & 31) << 1)) & 3u];
    const std::uint64_t* w = block(i >> CT_BLOCK_SHIFT);
    const std::uint64_t  j = i & (CT_BLOCK_POS - 1);
    return m_ + VAL_DEC[(w[j >> 5] >> ((j & 31) << 1)) & 3u];
}

Dtc TableMap::dtc_at(std::uint64_t i) const {
    if (!compressed_) return dtcb_[i];
    // Everything the value region already implies is derived rather than
    // stored: a no-progress position has no capture at all, and of the rest
    // all but a few in ten thousand capture immediately.
    if (value_at(i) == m_) return DTC_INF;

    constexpr std::uint32_t OFF_MASK = (1u << CT_EXC_DTC_SHIFT) - 1;
    const std::uint64_t     b   = i >> CT_BLOCK_SHIFT;
    const auto              off = static_cast<std::uint32_t>(i & (CT_BLOCK_POS - 1));
    const std::uint32_t*    lo  = exc_ + edir_[b];
    const std::uint32_t*    hi  = exc_ + edir_[b + 1];
    // Records are fixed-width and sorted by offset, so this is a plain binary
    // search over the block's slice -- typically a handful of entries.
    const std::uint32_t* it = std::lower_bound(
        lo, hi, off,
        [](std::uint32_t rec, std::uint32_t o) { return (rec & OFF_MASK) < o; });
    if (it != hi && (*it & OFF_MASK) == off)
        return static_cast<Dtc>((*it >> CT_EXC_DTC_SHIFT) & CT_EXC_DTC_MASK);
    return 1;
}

std::string table_path(const std::string& dir, int k) {
    return dir + "/thud_1vK_" + std::to_string(k) + ".tb";
}

std::string open_table_path(const std::string& dir, int k) {
    const std::string c = ctable_path(dir, k);
    return std::filesystem::exists(c) ? c : table_path(dir, k);
}

void Tablebase::load(const std::string& dir, int max_k) {
    tables_.clear();
    tables_.reserve(max_k + 1);
    for (int k = 0; k <= max_k; ++k)
        tables_.push_back(std::make_unique<TableMap>(open_table_path(dir, k)));
}

bool Tablebase::has(int troll_count) const {
    return troll_count >= 0 && troll_count < static_cast<int>(tables_.size()) &&
           tables_[troll_count] != nullptr;
}

int Tablebase::probe(const Board& b, Side stm) const {
    const int d = b.count(Cell::Dwarf);
    const int t = b.count(Cell::Troll);
    if (d == 0) return -4 * t; // dwarf already captured (terminal)
    if (t == 0) return 1;      // lone dwarf (no-progress margin)
    if (!has(t))
        throw std::runtime_error("no table loaded for t=" + std::to_string(t));
    SymIndex idx(t);
    return tables_[t]->value[idx.rank(b, stm)];
}

int Tablebase::probe_dtc(const Board& b, Side stm) const {
    const int d = b.count(Cell::Dwarf);
    const int t = b.count(Cell::Troll);
    if (d == 0 || t == 0) return 0; // terminal / lone dwarf: no pending capture
    if (!has(t))
        throw std::runtime_error("no table loaded for t=" + std::to_string(t));
    SymIndex idx(t);
    return tables_[t]->dtc[idx.rank(b, stm)];
}

} // namespace thud
