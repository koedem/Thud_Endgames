#include "ctable.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <zstd.h>

#include "solver.h"    // Dtc, DTC_INF
#include "tablebase.h" // TableMap

namespace thud {

namespace {

// Sequential output that tracks its own offset, so the header can be
// back-patched once the section offsets are known.
class Out {
public:
    explicit Out(const std::string& path) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd_ < 0) throw std::runtime_error("cannot create: " + path);
    }
    ~Out() { if (fd_ >= 0) ::close(fd_); }
    Out(const Out&)            = delete;
    Out& operator=(const Out&) = delete;

    void put(const void* p, std::size_t n) {
        const char* c = static_cast<const char*>(p);
        while (n) {
            const ssize_t w = ::write(fd_, c, n);
            if (w <= 0) throw std::runtime_error("write failed");
            c += w;
            n -= std::size_t(w);
            off_ += std::uint64_t(w);
        }
    }
    void patch(std::uint64_t at, const void* p, std::size_t n) {
        if (::pwrite(fd_, p, n, static_cast<off_t>(at)) != static_cast<ssize_t>(n))
            throw std::runtime_error("header write failed");
    }
    std::uint64_t off() const { return off_; }

private:
    int           fd_  = -1;
    std::uint64_t off_ = 0;
};

unsigned thread_count(unsigned requested) {
    if (requested) return requested;
    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    if (const char* e = std::getenv("THUD_THREADS"))
        if (const long v = std::strtol(e, nullptr, 10); v > 0)
            nt = std::clamp(static_cast<unsigned>(v), 1u, 1024u);
    return nt;
}

// Shared body of the two writers. Everything except where a block's DTC
// records come from is common: `block_exc(b, e)` fills e with block b's
// records, either by scanning a v4 dtc region or by slicing the solver's.
template <class BlockExc>
CompressStats emit_ctable(const std::string& out_path, int k, std::uint64_t S,
                          const std::uint64_t* values, int level, unsigned nt,
                          BlockExc&& block_exc) {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();

    const std::uint64_t TW = (S + 31) / 32; // packed value words
    const std::uint64_t NB = (S + CT_BLOCK_POS - 1) / CT_BLOCK_POS;

    CompressStats st;
    st.positions = S;
    st.nblocks   = NB;
    st.in_bytes  = sizeof(std::uint64_t) * TW + S; // what v4 would have cost

    Out     o(out_path);
    CHeader h{}; // magic stays zeroed until the file is complete
    o.put(&h, sizeof h);

    std::vector<std::uint64_t> dir;
    dir.reserve(NB + 1);
    dir.push_back(o.off());
    std::vector<std::uint32_t> exc;
    std::vector<std::uint64_t> edir;
    edir.reserve(NB + 1);
    edir.push_back(0);

    // Blocks are compressed in waves so the gang stays busy while the file is
    // still written strictly in index order. Per-block buffers hold only the
    // actual compressed size (a few KB), not the bound, so a wave costs a few
    // MB rather than a few hundred.
    const std::uint64_t                     wave = std::uint64_t(nt) * 16;
    std::vector<std::vector<char>>          cbuf(wave);
    std::vector<std::vector<std::uint32_t>> ebuf(wave);

    std::atomic<bool> failed{false};
    std::mutex        errmu;
    std::string       err;
    auto              fail = [&](std::string m) {
        const std::lock_guard lk(errmu);
        if (!failed.exchange(true, std::memory_order_relaxed)) err = std::move(m);
    };

    for (std::uint64_t base = 0; base < NB; base += wave) {
        const std::uint64_t cnt = std::min(wave, NB - base);

        std::atomic<std::uint64_t> next{0};
        auto worker = [&] {
            ZSTD_CCtx* cctx = ZSTD_createCCtx();
            if (!cctx) { fail("cannot create zstd context"); return; }
            std::vector<char> scratch(ZSTD_compressBound(CT_BLOCK_BYTES));
            for (;;) {
                const std::uint64_t j = next.fetch_add(1, std::memory_order_relaxed);
                if (j >= cnt || failed.load(std::memory_order_relaxed)) break;
                const std::uint64_t b = base + j;

                // Values: compress the packed words verbatim, so a decoded
                // block is bit-identical to the v4 region it came from.
                const std::uint64_t w0   = b * CT_BLOCK_WORDS;
                const std::size_t   rawn = std::size_t(std::min(CT_BLOCK_WORDS, TW - w0)) *
                                           sizeof(std::uint64_t);
                const char* raw = reinterpret_cast<const char*>(values + w0);
                const std::size_t c = ZSTD_compressCCtx(cctx, scratch.data(),
                                                        scratch.size(), raw, rawn, level);
                if (ZSTD_isError(c)) {
                    fail(std::string("zstd: ") + ZSTD_getErrorName(c));
                    break;
                }
                // A block that did not shrink is stored verbatim; the reader
                // recognises that by its length matching the raw size, which
                // is why an exactly-raw-sized compressed block is also stored.
                if (c >= rawn) cbuf[j].assign(raw, raw + rawn);
                else           cbuf[j].assign(scratch.data(), scratch.data() + c);

                ebuf[j].clear();
                block_exc(b, ebuf[j], fail);
            }
            ZSTD_freeCCtx(cctx);
        };

        {
            std::vector<std::jthread> pool;
            pool.reserve(nt - 1);
            for (unsigned t = 1; t < nt; ++t) pool.emplace_back(worker);
            worker();
        }
        if (failed.load(std::memory_order_relaxed)) throw std::runtime_error(err);

        for (std::uint64_t j = 0; j < cnt; ++j) {
            const std::uint64_t rawn =
                std::size_t(std::min(CT_BLOCK_WORDS, TW - (base + j) * CT_BLOCK_WORDS)) *
                sizeof(std::uint64_t);
            if (cbuf[j].size() == rawn) ++st.raw_blocks;
            st.max_block = std::max<std::uint64_t>(st.max_block, cbuf[j].size());
            o.put(cbuf[j].data(), cbuf[j].size());
            dir.push_back(o.off());
            exc.insert(exc.end(), ebuf[j].begin(), ebuf[j].end());
            edir.push_back(exc.size());
        }
    }

    st.value_bytes = o.off() - sizeof(CHeader);

    h.dir_off = o.off();
    o.put(dir.data(), dir.size() * sizeof(std::uint64_t));
    h.exc_off = o.off();
    o.put(exc.data(), exc.size() * sizeof(std::uint32_t));
    h.exc_dir_off = o.off();
    o.put(edir.data(), edir.size() * sizeof(std::uint64_t));

    st.exc_count = exc.size();
    st.exc_bytes = exc.size() * sizeof(std::uint32_t);
    st.dir_bytes = (dir.size() + edir.size()) * sizeof(std::uint64_t);
    st.out_bytes = o.off();

    std::memcpy(h.magic, "THUD", 4);
    h.version     = CT_VERSION;
    h.k           = k;
    h.codec       = CT_CODEC_ZSTD;
    h.size        = S;
    h.block_shift = CT_BLOCK_SHIFT;
    h.nblocks     = NB;
    h.exc_count   = exc.size();
    o.patch(0, &h, sizeof h);

    st.ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count());
    return st;
}

} // namespace

std::string ctable_path(const std::string& dir, int k) {
    return dir + "/thud_1vK_" + std::to_string(k) + ".ctb";
}

CompressStats compress_table(const std::string& in_path, const std::string& out_path,
                             int level, unsigned threads) {
    TableMap src(in_path);
    if (src.compressed())
        throw std::runtime_error("already compressed: " + in_path);
    const std::uint64_t S = src.size();
    const int           M = 1 - 4 * src.k();

    // Read the records out of the v4 dtc region, checking as it goes that the
    // region really is reconstructible. Only this path can still make that
    // check position-by-position, because only this path has a stored dtc to
    // compare against; a direct write proves the same partition by counting
    // (see solve_endgame_retro).
    auto from_v4 = [&](std::uint64_t b, std::vector<std::uint32_t>& e, auto&& fail) {
        const std::uint64_t p0 = b * CT_BLOCK_POS;
        const std::uint64_t p1 = std::min(S, p0 + CT_BLOCK_POS);
        for (std::uint64_t p = p0; p < p1; ++p) {
            const Dtc  d   = src.dtc[p];
            const bool inf = (d == DTC_INF);
            if (inf != (src.value[p] == M)) {
                fail("DTC_INF <=> value == M violated at position " + std::to_string(p));
                return;
            }
            if (inf || d == 1) continue;
            e.push_back(static_cast<std::uint32_t>(p - p0) |
                        (static_cast<std::uint32_t>(d) << CT_EXC_DTC_SHIFT));
        }
    };
    return emit_ctable(out_path, src.k(), S, src.packed_values(), level,
                       thread_count(threads), from_v4);
}

CompressStats write_ctable(const std::string& out_path, int k, std::uint64_t S,
                           const std::uint64_t* values,
                           const std::vector<std::uint64_t>& recs,
                           int level, unsigned threads) {
    // The records are sorted by position, so a block's are a contiguous span
    // and the gang can find its own by bisection -- no partitioning pass, and
    // blocks stay independent. dtc_rec(p, 0) is below every real record for p
    // because a stored dtc is at least 2.
    auto from_recs = [&](std::uint64_t b, std::vector<std::uint32_t>& e, auto&&) {
        const std::uint64_t p0 = b * CT_BLOCK_POS;
        const auto lo = std::lower_bound(recs.begin(), recs.end(), dtc_rec(p0, 0));
        const auto hi = std::lower_bound(recs.begin(), recs.end(),
                                         dtc_rec(p0 + CT_BLOCK_POS, 0));
        for (auto it = lo; it != hi; ++it)
            e.push_back(static_cast<std::uint32_t>(dtc_rec_pos(*it) - p0) |
                        (static_cast<std::uint32_t>(dtc_rec_dtc(*it)) << CT_EXC_DTC_SHIFT));
    };
    return emit_ctable(out_path, k, S, values, level, thread_count(threads), from_recs);
}

} // namespace thud
