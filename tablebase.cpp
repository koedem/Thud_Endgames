#include "tablebase.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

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

TableFileWriter::TableFileWriter(const std::string& path, int k, std::uint64_t size)
    : size_(size), k_(k) {
    bytes_ = sizeof(Header) + value_words(size_) * sizeof(std::uint64_t) +
             size_ * sizeof(Dtc);
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd_ < 0) throw std::runtime_error("cannot create: " + path);
    if (::ftruncate(fd_, static_cast<off_t>(bytes_)) != 0) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("cannot size: " + path);
    }
    void* m = ::mmap(nullptr, bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (m == MAP_FAILED) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("cannot mmap: " + path);
    }
    map_    = static_cast<char*>(m);
    values_ = reinterpret_cast<std::uint64_t*>(map_ + sizeof(Header));
    dtc_    = reinterpret_cast<Dtc*>(map_ + sizeof(Header) +
                                     value_words(size_) * sizeof(std::uint64_t));
    std::memset(dtc_, DTC_INF, size_); // undecided slots keep this
}

void TableFileWriter::finish() {
    Header h{};
    std::memcpy(h.magic, MAGIC, 4);
    h.version = VERSION;
    h.k       = k_;
    h.size    = size_;
    std::memcpy(map_, &h, sizeof h);
    ::msync(map_, bytes_, MS_ASYNC);
}

TableFileWriter::~TableFileWriter() {
    if (map_) ::munmap(map_, bytes_);
    if (fd_ >= 0) ::close(fd_);
}

TableMap::TableMap(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("cannot open for read: " + path);
    Header h{};
    if (::read(fd, &h, sizeof h) != static_cast<ssize_t>(sizeof h) ||
        std::memcmp(h.magic, MAGIC, 4) != 0 || h.version != VERSION) {
        ::close(fd);
        throw std::runtime_error("not a v4 Thud tablebase: " + path);
    }
    if (h.size != SymIndex(h.k).size()) {
        ::close(fd);
        throw std::runtime_error("size mismatch for k=" + std::to_string(h.k) +
                                 " in " + path);
    }
    k_     = h.k;
    size_  = h.size;
    bytes_ = sizeof(Header) + value_words(size_) * sizeof(std::uint64_t) +
             size_ * sizeof(Dtc);
    void* m = ::mmap(nullptr, bytes_, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd); // the mapping keeps the file alive
    if (m == MAP_FAILED) throw std::runtime_error("cannot mmap: " + path);
    map_ = static_cast<char*>(m);
    const auto* words = reinterpret_cast<const std::uint64_t*>(map_ + sizeof(Header));
    value = ValueView(words, k_);
    dtc   = reinterpret_cast<const Dtc*>(map_ + sizeof(Header) +
                                         value_words(size_) * sizeof(std::uint64_t));
}

TableMap::~TableMap() {
    if (map_) ::munmap(map_, bytes_);
}

std::string table_path(const std::string& dir, int k) {
    return dir + "/thud_1vK_" + std::to_string(k) + ".tb";
}

void Tablebase::load(const std::string& dir, int max_k) {
    tables_.clear();
    tables_.reserve(max_k + 1);
    for (int k = 0; k <= max_k; ++k)
        tables_.push_back(std::make_unique<TableMap>(table_path(dir, k)));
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
