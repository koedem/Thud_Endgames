#ifndef THUD_PARALLEL_H
#define THUD_PARALLEL_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

namespace thud {

// Worker-thread count: 12 physical cores by default (hyperthreads tend to add
// memory contention without throughput here), overridable via THUD_THREADS.
inline unsigned thread_count() {
    if (const char* e = std::getenv("THUD_THREADS")) {
        const int n = std::atoi(e);
        if (n > 0) return static_cast<unsigned>(n);
    }
    return 12;
}

// Process [0, n) by calling body(t, lo, hi) over dynamically dispensed blocks,
// where t is the worker index in [0, nthreads). Blocks are handed out via an
// atomic counter so uneven per-item cost self-balances across workers.
template <class Body>
void parallel_for_blocks(std::uint64_t n, unsigned nthreads,
                         std::uint64_t block, Body&& body) {
    if (nthreads <= 1 || n == 0) {
        if (n) body(0u, std::uint64_t(0), n);
        return;
    }
    std::atomic<std::uint64_t> next{0};
    std::vector<std::thread> pool;
    pool.reserve(nthreads);
    for (unsigned t = 0; t < nthreads; ++t) {
        pool.emplace_back([&, t] {
            for (;;) {
                const std::uint64_t lo = next.fetch_add(block, std::memory_order_relaxed);
                if (lo >= n) break;
                body(t, lo, std::min(lo + block, n));
            }
        });
    }
    for (std::thread& th : pool) th.join();
}

} // namespace thud

#endif // THUD_PARALLEL_H
