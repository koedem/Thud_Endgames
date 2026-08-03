#ifndef THUD_SOLVER_H
#define THUD_SOLVER_H

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include "board.h"
#include "index.h"   // geometry helpers (square_index) + MAX_K
#include "moves.h"

namespace thud {

// Storage types. MAX_K = 16 keeps every score margin of this family in
// [-64, +1], so values (and the resolve/last-published scratch arrays) fit
// int8. DTC fits uint8 with 0xFF as the infinity sentinel; settle() aborts
// loudly on any layer reaching the sentinel instead of silently aliasing 255
// into infinity (observed max: 21 at k = 4).
using Value = std::int8_t;
using Dtc   = std::uint8_t;

// DTC sentinel: no capture occurs under optimal play (a drawn shuffle).
constexpr Dtc DTC_INF = 0xFF;

// Current / peak resident set size in MB (Linux; zeros elsewhere).
struct RssMb { double cur = 0, peak = 0; };
inline RssMb rss_mb() {
    RssMb r;
#ifdef __linux__
    if (std::FILE* f = std::fopen("/proc/self/status", "r")) {
        char line[128];
        long kb;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, "VmRSS: %ld", &kb) == 1)      r.cur  = kb / 1024.0;
            else if (std::sscanf(line, "VmHWM: %ld", &kb) == 1) r.peak = kb / 1024.0;
        }
        std::fclose(f);
    }
#endif
    return r;
}

// A solved tablebase for "1 dwarf vs k trolls":
//  - value[code]: optimal score margin (dwarf POV)
//  - dtc[code]:   plies to the next capture under optimal, value-preserving
//                 play (the side it favours minimizes, the other maximizes);
//                 DTC_INF when value == the no-progress margin M.
// Either array is empty when the solve wrote it to external storage instead
// (the dtc_ext / value_ext modes of solve_endgame_retro).
struct Table {
    int                       k = 0;
    std::vector<Value>      value;
    std::vector<Dtc> dtc;
};

// The four-value theorem: every (1 dwarf, k trolls) position is worth
// M + one of these offsets, where M = 1-4k is the no-progress margin. The
// 2-bit codes used throughout (working arrays and the v4 file format) index
// this table; value_code() is the inverse and THROWS -- rather than
// mis-encode -- on any value outside the set, which would disprove the
// theorem.
inline constexpr int VAL_DEC[4] = {-1, 0, 3, 4};
inline unsigned value_code(int v, int M) {
    switch (v - M) {
        case -1: return 0u;
        case  0: return 1u;
        case  3: return 2u;
        case  4: return 3u;
    }
    throw std::runtime_error("value outside the four-value set");
}

// Solver thread count: THUD_THREADS override, else physical cores (the
// propagation passes are memory-bandwidth-bound; hyperthreads don't pay).
inline int solver_threads() {
    if (const char* e = std::getenv("THUD_THREADS"))
        return std::max(1, std::atoi(e));
    const unsigned hw = std::thread::hardware_concurrency();
    return hw >= 2 ? int(hw / 2) : 1;
}

// Run fn(lo, hi) over contiguous stripes of [0, n) on the solver gang; each
// index belongs to exactly one stripe, so fn needs no atomics. Used for the
// big fills, merges, and copies. Small jobs run inline: below ~8 MB of words
// the spawn overhead beats the parallelism. This is also the NUMA story: the
// arrays are first-touched striped across the gang instead of by one thread,
// so on multi-socket machines their pages spread over the memory nodes
// rather than all landing on the constructing thread's.
template <class Fn>
inline void par_stripes(std::uint64_t n, Fn&& fn) {
    const int T = n >= (1ULL << 20) ? solver_threads() : 1;
    if (T <= 1) { fn(std::uint64_t(0), n); return; }
    std::vector<std::jthread> pool;
    pool.reserve(std::size_t(T));
    for (int t = 0; t < T; ++t) {
        const std::uint64_t lo = n * std::uint64_t(t) / std::uint64_t(T);
        const std::uint64_t hi = n * std::uint64_t(t + 1) / std::uint64_t(T);
        if (lo < hi) pool.emplace_back([&fn, lo, hi] { fn(lo, hi); });
    }
}

// Fixed-size array of 2-bit codes, 32 per uint64 word. The retrograde solver
// stores every value-like array this way. The trailing pad codes of the last
// word keep their fill value, so equal contents give equal words (the v4 file
// format relies on that for reproducible files).
class Pack2 {
public:
    Pack2() = default;
    // new[] leaves the words uninitialized, so the pages are first touched
    // by the striped parallel fill (see par_stripes for why that matters).
    Pack2(std::uint64_t n, unsigned code)
        : w_(new std::uint64_t[(n + 31) / 32]), nw_((n + 31) / 32) {
        const std::uint64_t v = 0x5555555555555555ULL * code;
        par_stripes(nw_, [&](std::uint64_t lo, std::uint64_t hi) {
            std::fill(w_.get() + lo, w_.get() + hi, v);
        });
    }
    unsigned get(std::uint64_t i) const {
        return unsigned(w_[i >> 5] >> ((i & 31) << 1)) & 3u;
    }
    void set(std::uint64_t i, unsigned code) {
        std::uint64_t&  w  = w_[i >> 5];
        const unsigned  sh = unsigned(i & 31) << 1;
        w = (w & ~(3ULL << sh)) | (std::uint64_t(code) << sh);
    }
    const std::uint64_t* words() const { return w_.get(); }
    std::uint64_t word_count() const { return nw_; }
    void free() { w_.reset(); nw_ = 0; }

    // Atomic variants for the parallel passes: 32 codes share a word, so even
    // a write to an "owned" position races with neighbors. All shared-word
    // updates are monotone (values only drop in pass 2, only rise in the
    // up-pass), which makes the CAS loops ABA-free. VAL_DEC is monotone in
    // the code, so code min/max IS value min/max on the packed words.
    unsigned get_atomic(std::uint64_t i) const {
        std::atomic_ref<std::uint64_t> w(w_[i >> 5]);
        return unsigned(w.load(std::memory_order_acquire) >> ((i & 31) << 1)) & 3u;
    }
    void set_atomic(std::uint64_t i, unsigned code) {
        std::atomic_ref<std::uint64_t> w(w_[i >> 5]);
        const unsigned sh = unsigned(i & 31) << 1;
        std::uint64_t  old = w.load(std::memory_order_relaxed);
        while (!w.compare_exchange_weak(
            old, (old & ~(3ULL << sh)) | (std::uint64_t(code) << sh),
            std::memory_order_release, std::memory_order_relaxed)) {}
    }
    // Lower position i to `code` if that decreases it; true iff it did.
    bool min_atomic(std::uint64_t i, unsigned code) {
        std::atomic_ref<std::uint64_t> w(w_[i >> 5]);
        const unsigned sh = unsigned(i & 31) << 1;
        std::uint64_t  old = w.load(std::memory_order_relaxed);
        while (true) {
            if (((old >> sh) & 3u) <= code) return false;
            if (w.compare_exchange_weak(
                    old, (old & ~(3ULL << sh)) | (std::uint64_t(code) << sh),
                    std::memory_order_release, std::memory_order_relaxed))
                return true;
        }
    }
    // Raise position i to `code` if that increases it; true iff it did.
    bool max_atomic(std::uint64_t i, unsigned code) {
        std::atomic_ref<std::uint64_t> w(w_[i >> 5]);
        const unsigned sh = unsigned(i & 31) << 1;
        std::uint64_t  old = w.load(std::memory_order_relaxed);
        while (true) {
            if (((old >> sh) & 3u) >= code) return false;
            if (w.compare_exchange_weak(
                    old, (old & ~(3ULL << sh)) | (std::uint64_t(code) << sh),
                    std::memory_order_release, std::memory_order_relaxed))
                return true;
        }
    }
private:
    std::unique_ptr<std::uint64_t[]> w_;
    std::uint64_t                    nw_ = 0;
};

// Read-only view of a solved class's values: borrowed from an in-RAM Table
// (int8), from the packed 2-bit value region of a mapped v4 table file (see
// TableMap), or through an opaque probe for sources this header must not know
// about -- a compressed table, whose reader lives above this layer and cannot
// be named here without a cycle. Decoding a packed word is a shift-mask-add;
// a default-constructed (empty) view is only legal for k == 0, which never
// looks anything up.
class ValueView {
public:
    using Probe = int (*)(const void*, std::uint64_t);

    ValueView() = default;
    explicit ValueView(const Table& t) : v8_(t.value.data()) {}
    ValueView(const std::uint64_t* words, int k)
        : pw_(words), m_(1 - 4 * k) {}
    ValueView(Probe fn, const void* ctx) : fn_(fn), ctx_(ctx) {}
    int operator[](std::uint64_t i) const {
        if (v8_) return v8_[i];
        if (fn_) return fn_(ctx_, i);
        return m_ + VAL_DEC[(pw_[i >> 5] >> ((i & 31) << 1)) & 3u];
    }
private:
    const Value*         v8_  = nullptr;
    const std::uint64_t* pw_  = nullptr;
    Probe                fn_  = nullptr;
    const void*          ctx_ = nullptr;
    int                  m_   = 0;
};

// Fixed-size bit set (the propagation frontiers). Like Pack2, construction
// first-touches the pages via the striped parallel fill.
class Bit1 {
public:
    Bit1() = default;
    explicit Bit1(std::uint64_t n)
        : w_(new std::uint64_t[(n + 63) / 64]), nw_((n + 63) / 64) {
        par_stripes(nw_, [&](std::uint64_t lo, std::uint64_t hi) {
            std::fill(w_.get() + lo, w_.get() + hi, 0);
        });
    }
    bool get(std::uint64_t i) const { return (w_[i >> 6] >> (i & 63)) & 1u; }
    void set(std::uint64_t i)       { w_[i >> 6] |=  (1ULL << (i & 63)); }
    // Atomic set for scatter marks from parallel drains; true iff newly set.
    bool set_atomic(std::uint64_t i) {
        std::atomic_ref<std::uint64_t> w(w_[i >> 6]);
        const std::uint64_t m = 1ULL << (i & 63);
        return !(w.fetch_or(m, std::memory_order_relaxed) & m);
    }
    std::uint64_t* raw() { return w_.get(); }
    std::uint64_t  word_count() const { return nw_; }
    void swap(Bit1& o) noexcept { w_.swap(o.w_); std::swap(nw_, o.nw_); }
    // OR the set bits of words [lo, hi) into dst and clear them here
    // (publish-and-reset). Range-based so the gang can stripe it: each word
    // is read-modify-written by exactly one stripe.
    void merge_into(Bit1& dst, std::uint64_t lo, std::uint64_t hi) {
        for (std::uint64_t i = lo; i < hi; ++i) {
            dst.w_[i] |= w_[i];
            w_[i] = 0;
        }
    }
private:
    std::unique_ptr<std::uint64_t[]> w_;
    std::uint64_t                    nw_ = 0;
};

// Per-thread scratch for the parallel drains: the piece/move buffers the
// handlers scribble on, plus operation counters (reduced after the join).
// Cache-line aligned so neighboring threads' buffers don't share lines.
// Two full buffer sets (trolls/tsq and trolls2/tsq2): the DTC rescan lambdas
// scan successors in one set and then call settle, which unranks afresh into
// the other.
struct alignas(64) SweepScratch {
    std::uint64_t                   twin[2];
    std::array<UnMove, MAX_UNMOVES> unmoves{}, moves_buf{};
    std::array<int, MAX_K>          trolls{}, trolls2{};
    std::array<Square, MAX_K>       tsq{}, tsq2{};
    std::uint64_t pops = 0, rescan = 0, rank = 0, upd = 0, mark = 0, raised = 0;
    std::uint32_t max_layer = 0;
    bool          any = false; // pushed into nxt (for scans; drains use the local flag)
};

// Graph-free retrograde solver for class (1 dwarf, k trolls) over the given
// Index type (EndgameIndex or SymIndex). `prev` must view the solved (k-1)
// table for the same Index (default-constructed only for k == 0). It never
// materializes the forward successor graph: forward moves are regenerated on
// demand and changes propagate backwards through quiet predecessors
// (generate_unmoves) -- captures leave the class, so quiet un-moves suffice.
// Correctness is anchored externally: the test suite runs the full-sweep
// verify trio (Bellman + DTC recurrence + playout, over spec code paths)
// on the small classes, and `verify` covers the big ones.
//
// `dtc_ext`, when given, must point to idx.size() bytes prefilled with
// DTC_INF -- typically the dtc region of a mapped output file (see
// TableFileWriter). The DTC pass writes each decided slot exactly once and
// never reads any of them back, so the backing can be a file-backed mapping
// whose dirty pages are evictable page cache instead of anonymous RAM;
// out.dtc then stays empty. `value_ext`, when given, must point to
// (idx.size()+31)/32 uint64 words -- the packed value region of the same
// mapped file: the working 2-bit array is copied there verbatim at the end
// instead of being decoded into out.value, which then also stays empty (the
// next class reads these values back through a ValueView over the mapping).
template <class Index>
Table solve_endgame_retro(int k, ValueView prev, Dtc* dtc_ext = nullptr,
                          std::uint64_t* value_ext = nullptr) {
    Index               idx(k);
    const std::uint64_t S    = idx.size();
    const std::uint64_t half = idx.per_side();
    const int           M    = 1 - 4 * k;

    Table out;
    out.k = k;
    if (k == 0) { // lone dwarf: +1 everywhere = M + 0 = code 1
        if (value_ext) std::fill(value_ext, value_ext + (S + 31) / 32,
                                 0x5555555555555555ULL);
        else out.value.assign(S, static_cast<Value>(1));
        if (!dtc_ext) out.dtc.assign(S, DTC_INF); // external storage is prefilled
        return out;
    }

    Index         prev_idx(k - 1);
    constexpr int NEG_INF = std::numeric_limits<int>::min();
    constexpr int POS_INF = std::numeric_limits<int>::max();

    // 2-bit code <-> value mapping (four-value theorem, see VAL_DEC above).
    auto vdec = [M](unsigned code) -> int { return M + VAL_DEC[code]; };
    auto venc = [M](int v) -> unsigned { return value_code(v, M); };

    // Working value array; decoded into out.value only at the very end.
    Pack2 val(S, venc(M));
    auto vget = [&](std::uint64_t p) -> int { return vdec(val.get(p)); };
    auto vset = [&](std::uint64_t p, int v) { val.set(p, venc(v)); };

    // No resolve[] array: capture information lives in val itself. Pass 1
    // grounds every capture directly (a dwarf capture always beats M, a troll
    // capture is -4k = M-1), so at each pass's start the seeds are exactly
    // the val entries off M -- and the one consumer that needs captures
    // *after* values have propagated (the DTC init) recomputes them on
    // demand from the piece list.

    // Frontier bitmaps instead of an explicit worklist: cur is the generation
    // being swept, nxt collects the positions it changes; sweep alternates
    // until a generation stays empty. Fixed 2 x S bits, where a worklist's
    // spikes grow with the event burst. All passes below are monotone
    // fixpoints, so generation order reaches the same result as any worklist
    // order. A position changed after its slot in the current sweep is
    // processed again next generation with nothing new to broadcast; the
    // published-shadow guards at the top of each handler make that a no-op.
    Bit1 cur(S), nxt(S);
    bool nxt_any = false;

    // Parallel generation sweep: a gang of threads drains word-ranges of cur
    // claimed off an atomic cursor (the verifier's dispenser pattern); the
    // barrier's completion step IS the generation end (swap frontiers, reset
    // the cursor). Same fixpoint as `sweep` -- all passes are monotone and
    // order-independent -- but process(scratch, p, any) may touch shared
    // state ONLY through the atomic Pack2/Bit1 ops: 32 codes / 64 bits share
    // a word, so even "owned" writes race with neighbors. `any` must be set
    // when the handler pushed into nxt. gen_end(lo, hi) runs ON THE WHOLE
    // GANG at every generation boundary (including after the last one),
    // striped over the frontier's word range between two barriers -- the DTC
    // pass distributes its layer merges there; drains have finished when it
    // runs, and the swap happens after. Returns the per-thread scratch for
    // counter reduction and reports the generation count via gens_out.
    // (A theorem-guard throw inside a worker terminates the process: louder
    // than the sequential exception, but still impossible to miss.)
    const int n_threads = solver_threads();
    auto par_sweep = [&](auto&& process, std::uint64_t& gens_out, auto&& gen_end) {
        std::vector<SweepScratch> scratch(n_threads);
        if (!nxt_any) return scratch;
        nxt_any = false;
        cur.swap(nxt);
        std::atomic<bool>                      more{false};
        alignas(64) std::atomic<std::uint64_t> cursor{0};
        std::uint64_t                          gens = 1;
        bool                                   done = false;
        std::barrier mid(n_threads); // drain -> gen_end phase boundary
        std::barrier bar(n_threads, [&]() noexcept {
            if (!more.load(std::memory_order_relaxed)) { done = true; return; }
            more.store(false, std::memory_order_relaxed);
            cur.swap(nxt);
            cursor.store(0, std::memory_order_relaxed);
            ++gens;
        });
        {
            // Chunk size targets ~64 grabs per thread per generation: enough
            // slack for load balance, few enough that the cursor line stays
            // quiet even when the frontier is sparse and chunks are all-zero
            // scans (the 12-thread default was 256 words; at high thread
            // counts a fixed small chunk turns the cursor into a hotspot).
            const std::uint64_t W = cur.word_count();
            const std::uint64_t CHUNK =
                std::max<std::uint64_t>(256, W / (std::uint64_t(n_threads) * 64));
            std::vector<std::jthread> pool;
            pool.reserve(std::size_t(n_threads));
            for (int t = 0; t < n_threads; ++t)
                pool.emplace_back([&, t] {
                    SweepScratch&       s  = scratch[std::size_t(t)];
                    const std::uint64_t lo = W * std::uint64_t(t) / std::uint64_t(n_threads);
                    const std::uint64_t hi = W * std::uint64_t(t + 1) / std::uint64_t(n_threads);
                    while (!done) {
                        bool           any   = false;
                        std::uint64_t* words = cur.raw();
                        for (std::uint64_t c0;
                             (c0 = cursor.fetch_add(CHUNK, std::memory_order_relaxed)) < W;) {
                            const std::uint64_t c1 = std::min(c0 + CHUNK, W);
                            for (std::uint64_t wi = c0; wi < c1; ++wi) {
                                std::uint64_t w = words[wi];
                                if (!w) continue;
                                words[wi] = 0;
                                do {
                                    process(s, (wi << 6) + std::uint64_t(std::countr_zero(w)), any);
                                    w &= w - 1;
                                } while (w);
                            }
                        }
                        if (any) more.store(true, std::memory_order_relaxed);
                        mid.arrive_and_wait(); // all drains done; frontier words final
                        gen_end(lo, hi);
                        bar.arrive_and_wait(); // gen_end done; swap + cursor reset
                    }
                });
        } // jthreads join here
        gens_out = gens;
        return scratch;
    };

    // Parallel scan over [begin, end): threads claim position blocks off an
    // atomic cursor. Blocks are 64-position aligned on ABSOLUTE indices (the
    // cursor starts at begin rounded down; positions below begin are
    // skipped), so a body that writes only its own position's val/bitmap
    // slot shares no words across threads and needs no atomics for those
    // writes. Block size targets ~64 grabs per thread, same reasoning as
    // par_sweep's chunks.
    auto par_scan = [&](std::uint64_t begin, std::uint64_t end, auto&& body) {
        const std::uint64_t base = begin & ~std::uint64_t(63);
        std::uint64_t       block =
            std::max<std::uint64_t>(1ULL << 16,
                                    (end - base) / (std::uint64_t(n_threads) * 64));
        block = (block + 63) & ~std::uint64_t(63);
        alignas(64) std::atomic<std::uint64_t> cursor{base};
        std::vector<SweepScratch>  scratch(n_threads);
        std::vector<std::jthread>  pool;
        pool.reserve(std::size_t(n_threads));
        for (int t = 0; t < n_threads; ++t)
            pool.emplace_back([&, t] {
                SweepScratch& s = scratch[std::size_t(t)];
                for (std::uint64_t b0;
                     (b0 = cursor.fetch_add(block, std::memory_order_relaxed)) < end;) {
                    const std::uint64_t b1 = std::min(b0 + block, end);
                    for (std::uint64_t p = std::max(b0, begin); p < b1; ++p) body(s, p);
                }
            });
        pool.clear(); // join
        return scratch;
    };

    // Optional phase timing (THUD_TIMING=1) to see where the work actually is.
    const bool timing = std::getenv("THUD_TIMING") != nullptr;
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto report = [&](const char* phase, std::chrono::steady_clock::time_point a) {
        if (timing) {
            const RssMb r = rss_mb();
            std::fprintf(stderr, "  [retro k=%d] %-12s %6lld ms | rss %6.0f MB (peak %6.0f MB)\n",
                         k, phase,
                         (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                             now() - a).count(),
                         r.cur, r.peak);
        }
    };
    auto t_phase = now();

    // Pass 1: capture-grounded initial values. Both capture tests are local
    // to the dwarf: a lone dwarf's hurl line has length 1, so it can only
    // hurl onto an adjacent troll; and the trolls can capture iff one of
    // them can step or shove onto a square adjacent to the dwarf. No move
    // lists are built. (The propagation passes below seed their worklists by
    // scanning val for entries off M, so nothing is pushed here.) Every dwarf
    // capture beats M -- the worst case after a hurl is -4(k-1) = M+3 -- so
    // writing the best capture into val loses nothing and marks the node.
    // PARALLEL scan: each position writes only its own val slot, and the
    // aligned blocks keep those writes word-exclusive per thread.
    par_scan(0, S, [&](SweepScratch& s, std::uint64_t p) {
        int dwarf_si = 0;
        const Side stm = idx.unrank_pieces(p, dwarf_si, s.trolls.data());
        const Board b = board_from_pieces(dwarf_si, s.trolls.data(), k);
        const Square dsq = nth_square(dwarf_si);
        if (stm == Side::Dwarf) {
            int best = NEG_INF;
            const int r = row(dsq), c = col(dsq);
            for (const Dir& d : DIRS) { // hurl targets: the adjacent trolls
                const int tr = r + d.dr, tcc = c + d.dc;
                if (!on_board(tr, tcc) || b.at(tr, tcc) != Cell::Troll) continue;
                const int cap = square_index(sq(tr, tcc));
                int n = 0;
                for (int j = 0; j < k; ++j)
                    if (s.trolls[j] != cap) s.trolls2[n++] = s.trolls[j];
                best = std::max(best, prev[
                    prev_idx.rank_pieces(cap, s.trolls2.data(), k - 1, Side::Troll)]);
            }
            if (best != NEG_INF)
                vset(p, best); // > M always; throws if a hurl child ever beat M+4
        } else {
            for (int j = 0; j < k; ++j) s.tsq[j] = nth_square(s.trolls[j]);
            if (troll_can_capture_1d(b, dsq, s.tsq.data(), k))
                vset(p, -4 * k); // -4k = M - 1
        }
    });
    report("pass1", t_phase);

    // Twin rule for every propagation handler below: every event goes to
    // EVERY slot of a predecessor's class (rank_all): a class whose dwarf sits
    // on a mirror axis occupies two slots, and reverse edges from a child's
    // canonical board can land on either twin -- delivering to just one would
    // starve the other of its supporters' events. Predecessors and successors
    // are ranked from piece deltas (a quiet move shifts a single piece); all
    // piece/move buffers live in the per-thread SweepScratch.

    // ---- Upward pass: the dwarf-converts region (values ABOVE M) ----
    // Values > M are grounded in dwarf captures (resolve > M) and propagate
    // monotonically UPWARD from M, the exact mirror of pass 2: a dwarf (max)
    // predecessor takes max(old, value[p]) in O(1); a troll (min) predecessor
    // only rises when its ENTIRE min support has risen. Unlike pass 2 the min
    // side is not counted: a risen dwarf node marks its affected troll preds
    // DIRTY in the next frontier (the dirty-rescan scheme of the DTC pass),
    // and a drained dirty node re-derives its min from the published values.
    // Affordable here precisely because the propagation region beyond the
    // seeds is nearly empty (k=4: ~a dozen marks in 1.5G positions) -- the
    // "was p on q's min" filter below, which needs the lastv_up shadow, is
    // what keeps it that way. Troll nodes with a capture are pinned at -4k
    // and never rise. This region exists from k=4 on (e.g. four trolls
    // enclosing the dwarf on a corner square: no troll capture, yet every
    // troll move concedes a hurl), and it is fully independent of the
    // downward pass: an upward-final node's children never drop, so no
    // downward event can ever match its value.
    std::uint64_t c_up_pops = 0, c_up_rescan = 0, c_up_rank = 0, c_up_max = 0,
                  c_up_mark = 0, c_up_raised = 0, up_gens = 0;
    t_phase = now();
    {
        // lastv_up[c]: dwarf node c's value as of its last broadcast. Dirty
        // rescans read ONLY published values, so a troll node's value never
        // exceeds any child's published value -- which makes the mark filter
        // (old == vget(q), "p sat on q's min") exact, never lossy.
        Pack2 lastv_up(half, venc(M)); // dwarf node c: [c]

        // Seeds: every dwarf node with a capture -- pass 1 grounded those
        // directly in val, and val > M identifies them exactly. PARALLEL
        // scan; nxt is empty and the aligned blocks own their words, so the
        // seed sets are plain writes.
        for (const SweepScratch& s : par_scan(0, half,
                 [&](SweepScratch& sc, std::uint64_t p) {
                     if (vget(p) > M) { nxt.set(p); sc.any = true; }
                 }))
            if (s.any) nxt_any = true;

        // PARALLEL drain, the exact mirror of pass 2's (rises instead of
        // drops, max-rule scatter instead of min-rule): same single-drainer
        // ownership, same monotone CAS updates, same mark-filter argument.
        auto sc = par_sweep([&](SweepScratch& s, std::uint64_t p, bool& any) {
            auto ppush   = [&](std::uint64_t q) { if (nxt.set_atomic(q)) any = true; };
            auto vget_at = [&](std::uint64_t q) -> int { return vdec(val.get_atomic(q)); };
            ++s.pops;
            int p_dwarf = 0;
            const Side stm = idx.unrank_pieces(p, p_dwarf, s.trolls.data());
            const Board  b   = board_from_pieces(p_dwarf, s.trolls.data(), k);
            const Square dsq = nth_square(p_dwarf);
            for (int j = 0; j < k; ++j) s.tsq[j] = nth_square(s.trolls[j]);
            if (stm == Side::Dwarf) { // dwarf node rose: mark troll (min) preds dirty
                const int old = vdec(lastv_up.get_atomic(p));
                if (old == vget_at(p)) return; // re-swept: already broadcast
                lastv_up.set_atomic(p, val.get_atomic(p)); // sole writer of p's slot
                const int nu = quiet_unmoves_1d(b, Side::Troll, dsq, s.tsq.data(), k,
                                                s.unmoves.data());
                for (int u = 0; u < nu; ++u) {
                    const int fr = square_index(s.unmoves[u].from), to = square_index(s.unmoves[u].to);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == to) { s.trolls[j] = fr; break; }
                    const int nq = idx.rank_all(p_dwarf, s.trolls.data(), k, Side::Troll, s.twin);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == fr) { s.trolls[j] = to; break; }
                    for (int i = 0; i < nq; ++i) {
                        const std::uint64_t q = s.twin[i];
                        // (capture-pinned troll nodes sit at -4k and fail
                        // this filter too, since old >= M)
                        if (vget_at(q) != old) continue; // p was not on q's min
                        ppush(q);                        // dirty: rescan next generation
                        ++s.mark;
                    }
                }
            } else { // troll node marked dirty: ground-truth rescan of its min
                ++s.rescan;
                int best = POS_INF;
                const int nm = quiet_moves_1d(b, Side::Troll, dsq, s.tsq.data(), k,
                                              s.moves_buf.data());
                for (int u = 0; u < nm; ++u) {
                    ++s.rank;
                    const int fr = square_index(s.moves_buf[u].from), to = square_index(s.moves_buf[u].to);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == fr) { s.trolls[j] = to; break; }
                    const std::uint64_t c = idx.rank_pieces(p_dwarf, s.trolls.data(), k, Side::Dwarf);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == to) { s.trolls[j] = fr; break; }
                    best = std::min(best, vdec(lastv_up.get_atomic(c)));
                }
                if (best == POS_INF) best = M;   // no quiet moves (and no capture)
                if (best == vget_at(p)) return;  // min unchanged (spurious mark)
                val.set_atomic(p, venc(best));   // sole writer of p; word is shared
                ++s.raised;
                // Broadcast the rise to dwarf (max) preds: O(1) max-rule.
                const int nu = quiet_unmoves_1d(b, Side::Dwarf, dsq, s.tsq.data(), k,
                                                s.unmoves.data());
                for (int u = 0; u < nu; ++u) {
                    const int nq = idx.rank_all(square_index(s.unmoves[u].from),
                                                s.trolls.data(), k, Side::Dwarf, s.twin);
                    for (int i = 0; i < nq; ++i) {
                        const std::uint64_t q = s.twin[i];
                        ++s.upd;
                        if (val.max_atomic(q, venc(best))) {
                            ppush(q);
                            ++s.raised;
                        }
                    }
                }
            }
        }, up_gens, [](std::uint64_t, std::uint64_t) noexcept {});
        for (const SweepScratch& s : sc) {
            c_up_pops += s.pops; c_up_rescan += s.rescan; c_up_rank += s.rank;
            c_up_max += s.upd; c_up_mark += s.mark; c_up_raised += s.raised;
        }
    } // upward scratch freed here
    report("up-pass", t_phase);
    if (timing)
        std::fprintf(stderr,
                     "  [retro k=%d] up ops: pops=%llu rescan=%llu succ_rank=%llu max_upd=%llu mark=%llu raised=%llu gens=%llu\n",
                     k, (unsigned long long)c_up_pops, (unsigned long long)c_up_rescan,
                     (unsigned long long)c_up_rank, (unsigned long long)c_up_max,
                     (unsigned long long)c_up_mark, (unsigned long long)c_up_raised,
                     (unsigned long long)up_gens);

    // Operation counters (gated by THUD_TIMING) to locate the hotspot.
    std::uint64_t c_pops = 0, c_recompute = 0, c_succ_rank = 0, c_min_update = 0,
                  c_mark = 0;

    // lastv[c - half]: the value of troll-to-move node c as of its last pop,
    // i.e. the value its predecessors have last been told about. Dirty
    // rescans read lastv (not value[]), so a dwarf node's value never falls
    // below any child's published value -- which makes the mark filter
    // (old == vget(q), "p sat on q's max") exact, never lossy.
    Pack2 lastv(half, venc(M));

    // Pass 2 (downward): values here are monotonically non-increasing from M.
    // A troll (minimizing) predecessor needs no recompute: its new value is
    // min(old, value[p]). A dwarf (maximizing) predecessor is only affected
    // when the successor drops off its max (old == value[q]); it is then
    // marked DIRTY in the next frontier and re-derives its max from the
    // published values when drained. Dwarf nodes enter the frontier only as
    // dirty candidates; troll nodes only when their value dropped. Upward-
    // final nodes (value > M) are naturally inert: their children never drop,
    // and downward events carry old <= M which cannot match them.
    //
    // PARALLEL drain. Safety rests on monotonicity plus single-ownership:
    //  - a node's frontier bit is drained by exactly one thread per
    //    generation, so dwarf val writes and troll lastv publishes have one
    //    writer each (still CAS: neighbors share the word);
    //  - min-rule scatter is an atomic monotone min, order-irrelevant;
    //  - the mark filter stays exact under races: a dwarf pred q can only sit
    //    BELOW the dropping child's pre-drop value `old` if q's rescan already
    //    read that child's newly published lastv (a stale read of `old` would
    //    have kept the max at >= old), so a skipped mark is never lost work --
    //    any later publish by the child re-marks q.
    // The fixpoint (and the output bytes) are those of the sequential sweep;
    // only the op counters may wobble across runs (spurious-mark timing).
    t_phase = now();
    // Seeds: troll capture nodes (-4k); pass 1 is the only writer below M so
    // far. PARALLEL scan, same word-ownership argument as the up-pass seeds.
    for (const SweepScratch& s : par_scan(half, S,
             [&](SweepScratch& sc, std::uint64_t p) {
                 if (vget(p) < M) { nxt.set(p); sc.any = true; }
             }))
        if (s.any) nxt_any = true;
    std::uint64_t p2_gens = 0;
    {
        auto sc = par_sweep([&](SweepScratch& s, std::uint64_t p, bool& any) {
            auto ppush   = [&](std::uint64_t q) { if (nxt.set_atomic(q)) any = true; };
            auto vget_at = [&](std::uint64_t q) -> int { return vdec(val.get_atomic(q)); };
            ++s.pops;
            int p_dwarf = 0;
            const Side stm = idx.unrank_pieces(p, p_dwarf, s.trolls.data());
            const Board  b   = board_from_pieces(p_dwarf, s.trolls.data(), k);
            const Square dsq = nth_square(p_dwarf);
            for (int j = 0; j < k; ++j) s.tsq[j] = nth_square(s.trolls[j]);
            const int tc = k;
            if (stm == Side::Dwarf) { // dwarf node marked dirty: rescan its max
                ++s.rescan;
                int best = NEG_INF;
                const int r = row(dsq), cl = col(dsq);
                for (const Dir& d : DIRS) { // quiet children: the dwarf's slides
                    int rr = r + d.dr, cc = cl + d.dc;
                    while (on_board(rr, cc) && b.at(rr, cc) == Cell::Empty) {
                        ++s.rank;
                        const std::uint64_t c = idx.rank_pieces(
                            square_index(sq(rr, cc)), s.trolls.data(), tc, Side::Troll);
                        best = std::max(best, vdec(lastv.get_atomic(c - half)));
                        rr += d.dr;
                        cc += d.dc;
                    }
                }
                // No resolve floor: every dwarf capture beats M, so pass 1
                // lifted any cap-holding dwarf node above M -- and dirty marks
                // only ever reach nodes still at M (the mark filter compares
                // against the dropping child's published pre-drop value, which
                // is always M). A rescanned node therefore never has a capture.
                if (best == NEG_INF) best = M;   // no moves at all
                if (best == vget_at(p)) return;  // max unchanged (spurious mark)
                val.set_atomic(p, venc(best));   // sole writer of p; word is shared
                // Broadcast the drop to troll (min) preds: O(1) min-rule.
                const int nu = quiet_unmoves_1d(b, Side::Troll, dsq, s.tsq.data(), tc,
                                                s.unmoves.data());
                for (int u = 0; u < nu; ++u) {
                    const int fr = square_index(s.unmoves[u].from), to = square_index(s.unmoves[u].to);
                    for (int j = 0; j < tc; ++j) if (s.trolls[j] == to) { s.trolls[j] = fr; break; }
                    const int nq = idx.rank_all(p_dwarf, s.trolls.data(), tc, Side::Troll, s.twin);
                    for (int j = 0; j < tc; ++j) if (s.trolls[j] == fr) { s.trolls[j] = to; break; }
                    for (int i = 0; i < nq; ++i) {
                        const std::uint64_t q = s.twin[i];
                        ++s.upd;
                        if (val.min_atomic(q, venc(best))) ppush(q);
                    }
                }
            } else { // troll node dropped: publish to lastv, mark dwarf (max) preds
                const int old = vdec(lastv.get_atomic(p - half));
                if (old == vget_at(p)) return; // re-swept: already broadcast
                lastv.set_atomic(p - half, val.get_atomic(p)); // sole writer of p's slot
                const int nu = quiet_unmoves_1d(b, Side::Dwarf, dsq, s.tsq.data(), tc,
                                                s.unmoves.data());
                for (int u = 0; u < nu; ++u) { // only the dwarf differs from p
                    const int nq = idx.rank_all(square_index(s.unmoves[u].from),
                                                s.trolls.data(), tc, Side::Dwarf, s.twin);
                    for (int i = 0; i < nq; ++i) {
                        const std::uint64_t q = s.twin[i];
                        if (vget_at(q) != old) continue; // p was not a top supporter
                        ppush(q);                        // dirty: rescan next generation
                        ++s.mark;
                    }
                }
            }
        }, p2_gens, [](std::uint64_t, std::uint64_t) noexcept {});
        for (const SweepScratch& s : sc) {
            c_pops += s.pops; c_recompute += s.rescan; c_succ_rank += s.rank;
            c_min_update += s.upd; c_mark += s.mark;
        }
    }

    report("pass2", t_phase);
    if (timing)
        std::fprintf(stderr,
                     "  [retro k=%d] pass2 ops: pops=%llu recompute=%llu succ_rank=%llu min_upd=%llu mark=%llu gens=%llu threads=%d\n",
                     k, (unsigned long long)c_pops, (unsigned long long)c_recompute,
                     (unsigned long long)c_succ_rank, (unsigned long long)c_min_update,
                     (unsigned long long)c_mark, (unsigned long long)p2_gens, n_threads);

    // ---- DTC: distance to the next capture along optimal lines ----
    // Under generation order this pass is exact BFS layering: every finite
    // DTC derives from the immediate-capture seeds (layer 1) by +1 steps, so
    // a node settles in the generation matching its DTC. When a node settles
    // it marks its value-preserving predecessors DIRTY in the next frontier;
    // a drained dirty node re-derives its state from ground truth instead of
    // from per-node counters. A converter (minimizing) settles immediately --
    // dirty means "some vp successor settled last layer", and the first time
    // that happens is the min. A defender (maximizing) settles one layer
    // after the LAST of its vp successors: its rescan walks the children and
    // early-exits on the first unpublished one (it will be re-marked dirty
    // when that child settles). No countdown state survives between
    // generations, which drops the 1-byte-per-position ndsup array; twin
    // over-delivery is harmless by construction (a redundant dirty bit is a
    // no-op). Every slot is still written EXACTLY ONCE and never read back,
    // which is what lets dtc[] leave the heap entirely (see dtc_ext).
    Dtc* dtc = dtc_ext;
    if (!dtc) {
        out.dtc.assign(S, DTC_INF);
        dtc = out.dtc.data();
    }

    // Free the value-pass scratch before allocating the DTC-pass scratch.
    lastv.free();

    std::uint64_t c_dtc_settle = 0, c_dtc_rescan = 0;
    std::uint32_t max_layer = 1; // seeds are layer 1
    {
        // bcast: the node's settlement is visible to rescans. Settles land in
        // newly_settled first and merge into bcast only at GENERATION END: a
        // node settled earlier in the same generation has not broadcast yet,
        // and counting it settled would cut a defender one layer short. bcast
        // also doubles as the "already settled" guard on dirty nodes. Seeds
        // are the exception -- they never queue (their events are the init
        // scans below), so they are published into bcast directly.
        Bit1 bcast(S), newly_settled(S);

        auto is_converter = [&](std::uint64_t q, int v) {
            return (q < half) ? !(v < M) : (v < M);
        };
        // Value of q's best immediate capture, recomputed from the piece
        // list (no resolve[] is stored; by now val is ambiguous -- pass 2
        // spread -4k to capture-less troll nodes and the up-pass may have
        // raised a dwarf node above its capture). NEG_INF when no capture.
        // Only init sweep 1 asks, once per decided converter; the same
        // local tests and prev lookups pass 1 already does. val is FINAL
        // from here on (no writers), so all its reads below are plain.
        auto imm_cap = [&](SweepScratch& s, std::uint64_t q) -> int {
            int dwarf_si = 0;
            const Side stm = idx.unrank_pieces(q, dwarf_si, s.trolls2.data());
            const Board  b   = board_from_pieces(dwarf_si, s.trolls2.data(), k);
            const Square dsq = nth_square(dwarf_si);
            if (stm == Side::Troll) {
                for (int j = 0; j < k; ++j) s.tsq2[j] = nth_square(s.trolls2[j]);
                return troll_can_capture_1d(b, dsq, s.tsq2.data(), k) ? -4 * k
                                                                      : NEG_INF;
            }
            int best = NEG_INF;
            const int r = row(dsq), c = col(dsq);
            for (const Dir& d : DIRS) { // hurl targets: the adjacent trolls
                const int tr = r + d.dr, tcc = c + d.dc;
                if (!on_board(tr, tcc) || b.at(tr, tcc) != Cell::Troll) continue;
                const int cap = square_index(sq(tr, tcc));
                int n = 0;
                for (int j = 0; j < k; ++j)
                    if (s.trolls2[j] != cap) s.trolls[n++] = s.trolls2[j];
                best = std::max(best, prev[
                    prev_idx.rank_pieces(cap, s.trolls.data(), k - 1, Side::Troll)]);
            }
            return best;
        };
        auto cap_optimal = [&](SweepScratch& s, std::uint64_t q, int v) {
            return imm_cap(s, q) == v;
        };
        // Settle q at layer d and mark its value-preserving quiet-unmove
        // predecessors dirty (every twin slot -- under-delivery starves a
        // slot; a redundant mark is a no-op). The vp filter here is what
        // makes converter settling O(1) at drain time: dirty already implies
        // a settled vp successor. settle unranks into s.trolls/s.tsq; the
        // rescan lambdas below own s.trolls2/s.tsq2, so nothing is clobbered
        // when they call settle. dtc[q] and newly_settled stay plain writes:
        // q's frontier word (and its 64-position block in the init scans)
        // has exactly one owner, and dtc bytes are distinct locations.
        auto settle = [&](SweepScratch& s, std::uint64_t q, std::uint32_t d, bool& any) {
            if (d >= std::uint32_t(DTC_INF))
                throw std::runtime_error("DTC overflow: uint8 storage saturated");
            dtc[q] = static_cast<Dtc>(d);
            newly_settled.set(q);
            if (d > s.max_layer) s.max_layer = d;
            ++s.raised; // settles
            const int vq = vget(q);
            int q_dwarf = 0;
            const Side stm = idx.unrank_pieces(q, q_dwarf, s.trolls.data());
            const Board  b   = board_from_pieces(q_dwarf, s.trolls.data(), k);
            const Square dsq = nth_square(q_dwarf);
            for (int j = 0; j < k; ++j) s.tsq[j] = nth_square(s.trolls[j]);
            const Side mover = other(stm);
            const int nu = quiet_unmoves_1d(b, mover, dsq, s.tsq.data(), k, s.unmoves.data());
            for (int u = 0; u < nu; ++u) {
                int nq;
                if (mover == Side::Dwarf) { // only the dwarf differs from q
                    nq = idx.rank_all(square_index(s.unmoves[u].from),
                                      s.trolls.data(), k, Side::Dwarf, s.twin);
                } else {
                    const int fr = square_index(s.unmoves[u].from), to = square_index(s.unmoves[u].to);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == to) { s.trolls[j] = fr; break; }
                    nq = idx.rank_all(q_dwarf, s.trolls.data(), k, Side::Troll, s.twin);
                    for (int j = 0; j < k; ++j) if (s.trolls[j] == fr) { s.trolls[j] = to; break; }
                }
                for (int i = 0; i < nq; ++i) {
                    const std::uint64_t r = s.twin[i];
                    if (vget(r) != vq) continue;    // edge not value-preserving
                    if (nxt.set_atomic(r)) any = true;
                }
            }
        };

        // Ground-truth rescan of a dirty defender: settle at layer d iff
        // EVERY value-preserving successor has published its settlement.
        // Boolean, so no distinct-code dedup (that existed only because
        // counting needs exact arithmetic). The early exit skips the guard
        // legitimately: it doesn't settle. A decided defender with NO
        // value-preserving successor cannot exist in this family (a
        // defender's captures never yield its own value: dwarf hurls beat M
        // while a dwarf defender sits at -4k, and a troll capture is -4k
        // while a troll defender sits above M), so that case is a theorem
        // guard, like venc -- and the settle path always completes the scan,
        // where any_vp is exact.
        auto rescan_defender = [&](SweepScratch& s, std::uint64_t q, std::uint32_t d, bool& any) {
            ++s.rescan;
            const int v = vget(q);
            int dwarf_si = 0;
            const Side stm = idx.unrank_pieces(q, dwarf_si, s.trolls2.data());
            const Board  b   = board_from_pieces(dwarf_si, s.trolls2.data(), k);
            const Square dsq = nth_square(dwarf_si);
            for (int j = 0; j < k; ++j) s.tsq2[j] = nth_square(s.trolls2[j]);
            bool any_vp = false;
            const int nm = quiet_moves_1d(b, stm, dsq, s.tsq2.data(), k, s.moves_buf.data());
            for (int u = 0; u < nm; ++u) {
                std::uint64_t c;
                if (stm == Side::Dwarf)
                    c = idx.rank_pieces(square_index(s.moves_buf[u].to), s.trolls2.data(), k, Side::Troll);
                else {
                    const int fr = square_index(s.moves_buf[u].from), to = square_index(s.moves_buf[u].to);
                    for (int j = 0; j < k; ++j) if (s.trolls2[j] == fr) { s.trolls2[j] = to; break; }
                    c = idx.rank_pieces(dwarf_si, s.trolls2.data(), k, Side::Dwarf);
                    for (int j = 0; j < k; ++j) if (s.trolls2[j] == to) { s.trolls2[j] = fr; break; }
                }
                if (vget(c) != v) continue; // not value-preserving
                any_vp = true;
                if (!bcast.get(c)) return;  // re-marked dirty when c settles
            }
            if (!any_vp)
                throw std::runtime_error("defender with no value-preserving successor");
            settle(s, q, d, any);
        };

        // Init scan for a converter without an immediate capture: it settles
        // at layer 2 iff some value-preserving successor is a seed (seeds are
        // the global minimum, so the first one found is the min).
        auto scan_converter = [&](SweepScratch& s, std::uint64_t q, bool& any) {
            const int v = vget(q);
            int dwarf_si = 0;
            const Side stm = idx.unrank_pieces(q, dwarf_si, s.trolls2.data());
            const Board  b   = board_from_pieces(dwarf_si, s.trolls2.data(), k);
            const Square dsq = nth_square(dwarf_si);
            for (int j = 0; j < k; ++j) s.tsq2[j] = nth_square(s.trolls2[j]);
            const int nm = quiet_moves_1d(b, stm, dsq, s.tsq2.data(), k, s.moves_buf.data());
            for (int u = 0; u < nm; ++u) {
                std::uint64_t c;
                if (stm == Side::Dwarf)
                    c = idx.rank_pieces(square_index(s.moves_buf[u].to), s.trolls2.data(), k, Side::Troll);
                else {
                    const int fr = square_index(s.moves_buf[u].from), to = square_index(s.moves_buf[u].to);
                    for (int j = 0; j < k; ++j) if (s.trolls2[j] == fr) { s.trolls2[j] = to; break; }
                    c = idx.rank_pieces(dwarf_si, s.trolls2.data(), k, Side::Dwarf);
                    for (int j = 0; j < k; ++j) if (s.trolls2[j] == to) { s.trolls2[j] = fr; break; }
                }
                if (vget(c) != v) continue; // not value-preserving
                if (bcast.get(c)) { settle(s, q, 2, any); return; }
            }
        };

        // dtc-init, sweep 1: immediate-capture converters -- layer 1, final
        // by definition (1 is the global minimum). Published WITHOUT
        // queueing: broadcasting millions of seeds would rank every
        // predecessor only for the init scans below to re-derive the same
        // information from the published bits. PARALLEL scan: dtc[p] and
        // bcast bits are own-position writes in aligned blocks.
        t_phase = now();
        // The frontiers are empty here: a finished sweep drains every generation.
        par_scan(0, S, [&](SweepScratch& s, std::uint64_t p) {
            const int v = vget(p);
            if (v == M) return; // drawn shuffle: stays DTC_INF
            if (is_converter(p, v) && cap_optimal(s, p, v)) {
                dtc[p] = 1;
                bcast.set(p);
            }
        });
        // dtc-init, sweep 2: one consistent scan of the rest of the decided
        // region against the published seeds. Converters settle at layer 2
        // when a seed supports them; a defender settles at layer 2 when
        // EVERY vp successor is a seed, and otherwise stores nothing -- its
        // next look happens when a further successor settles and marks it
        // dirty. The rescans here correctly see only seeds as published:
        // sweep-2 settles sit in newly_settled until the merge below (bcast
        // is read-only during the scan, so the parallel blocks stay
        // consistent). The layer-2 settles mark their predecessors dirty, so
        // the BFS below starts with the layer-3 candidates.
        {
            auto sc = par_scan(0, S, [&](SweepScratch& s, std::uint64_t p) {
                const int v = vget(p);
                if (v == M) return;
                if (is_converter(p, v)) {
                    // Sweep 1 published exactly the cap-optimal converters, so
                    // seed-ness is read back from bcast -- no second recompute.
                    if (!bcast.get(p)) scan_converter(s, p, s.any);
                } else {
                    rescan_defender(s, p, 2, s.any);
                }
            });
            for (const SweepScratch& s : sc) {
                c_dtc_settle += s.raised; c_dtc_rescan += s.rescan;
                max_layer = std::max(max_layer, s.max_layer);
                if (s.any) nxt_any = true;
            }
        }
        par_stripes(newly_settled.word_count(), // publish layer 2
                    [&](std::uint64_t lo, std::uint64_t hi) {
                        newly_settled.merge_into(bcast, lo, hi);
                    });
        report("dtc-init", t_phase);

        // BFS over dirty candidates: the frontier drained on iteration g
        // holds the candidates for layer g (preds of layer g-1 settles), so
        // gen counts up from 2 and the loop runs one trailing iteration past
        // the max layer (its settles mark preds that all turn out settled).
        // PARALLEL drain; the layer merge is the gen_end hook, so rescans
        // within a generation see exactly the previous layers -- the BFS
        // layering (and therefore every settle) stays exact.
        t_phase = now();
        std::uint32_t gen = 3; // first drained generation holds layer-3 candidates
        std::uint64_t dtc_gens = 0;
        {
            auto sc = par_sweep([&](SweepScratch& s, std::uint64_t q, bool& any) {
                if (bcast.get(q)) return; // settled and published: stale mark
                if (is_converter(q, vget(q)))
                    settle(s, q, gen, any); // first dirty generation == min + 1 == final
                else
                    rescan_defender(s, q, gen, any);
            }, dtc_gens, [&](std::uint64_t lo, std::uint64_t hi) noexcept {
                newly_settled.merge_into(bcast, lo, hi); // publish this layer
                if (lo == 0) ++gen; // exactly one stripe owns the layer count
            });
            for (const SweepScratch& s : sc) {
                c_dtc_settle += s.raised; c_dtc_rescan += s.rescan;
                max_layer = std::max(max_layer, s.max_layer);
            }
        }
        report("dtc-prop", t_phase);
    } // DTC scratch (bcast + newly_settled) freed here
    if (timing)
        std::fprintf(stderr,
                     "  [retro k=%d] dtc ops: settles=%llu rescans=%llu layers=%u\n",
                     k, (unsigned long long)c_dtc_settle, (unsigned long long)c_dtc_rescan,
                     max_layer);

    // Hand the values over. With external (mapped v4) storage the working
    // array IS the output representation: one sequential word copy, no
    // decode, no staging buffer. Otherwise decode into out.value; the DTC
    // scratch is already released, so the unpack never sets the peak.
    if (value_ext) {
        par_stripes(val.word_count(), [&](std::uint64_t lo, std::uint64_t hi) {
            std::memcpy(value_ext + lo, val.words() + lo,
                        (hi - lo) * sizeof(std::uint64_t));
        });
    } else {
        out.value.resize(S);
        for (std::uint64_t p = 0; p < S; ++p)
            out.value[p] = static_cast<Value>(vget(p));
    }
    return out;
}

} // namespace thud

#endif // THUD_SOLVER_H
