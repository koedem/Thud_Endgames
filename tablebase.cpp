#include "tablebase.h"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include "sym_index.h"

namespace thud {

namespace {

constexpr char     MAGIC[4] = {'T', 'H', 'U', 'D'};
constexpr uint32_t VERSION  = 2; // v2 stores value[] followed by dtc[]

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
    f.write(reinterpret_cast<const char*>(t.value.data()),
            static_cast<std::streamsize>(t.value.size() * sizeof(std::int16_t)));
    f.write(reinterpret_cast<const char*>(t.dtc.data()),
            static_cast<std::streamsize>(t.dtc.size() * sizeof(std::uint16_t)));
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
    f.read(reinterpret_cast<char*>(t.value.data()),
           static_cast<std::streamsize>(h.size * sizeof(std::int16_t)));
    f.read(reinterpret_cast<char*>(t.dtc.data()),
           static_cast<std::streamsize>(h.size * sizeof(std::uint16_t)));
    if (!f) throw std::runtime_error("truncated tablebase: " + path);
    return t;
}

std::string table_path(const std::string& dir, int k) {
    return dir + "/thud_1vK_" + std::to_string(k) + ".tb";
}

void Tablebase::load(const std::string& dir, int max_k) {
    tables_.assign(max_k + 1, Table{});
    for (int k = 0; k <= max_k; ++k) tables_[k] = load_table(table_path(dir, k));
}

bool Tablebase::has(int troll_count) const {
    return troll_count >= 0 && troll_count < static_cast<int>(tables_.size()) &&
           !tables_[troll_count].value.empty();
}

int Tablebase::probe(const Board& b, Side stm) const {
    const int d = b.count(Cell::Dwarf);
    const int t = b.count(Cell::Troll);
    if (d == 0) return -4 * t; // dwarf already captured (terminal)
    if (t == 0) return 1;      // lone dwarf (no-progress margin)
    if (!has(t))
        throw std::runtime_error("no table loaded for t=" + std::to_string(t));
    SymIndex idx(t);
    return tables_[t].value[idx.rank(b, stm)];
}

int Tablebase::probe_dtc(const Board& b, Side stm) const {
    const int d = b.count(Cell::Dwarf);
    const int t = b.count(Cell::Troll);
    if (d == 0 || t == 0) return 0; // terminal / lone dwarf: no pending capture
    if (!has(t))
        throw std::runtime_error("no table loaded for t=" + std::to_string(t));
    SymIndex idx(t);
    return tables_[t].dtc[idx.rank(b, stm)];
}

} // namespace thud
