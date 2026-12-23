// Cross-thread handoff benchmark for the concurrency module
// (include/concurrency/) — see docs/concurrency.md for the write-up and the
// committed results table.
//
// Compares three queues carrying the pipeline's real message type
// (pipeline::Envelope, 56 bytes) between two threads:
//
//   spsc_ring       concurrency::SpscRing (production queue)
//   spsc_no_cache   the same ring WITHOUT the cached-index optimization —
//                   every push re-reads head_, every pop re-reads tail_
//                   (an ablation: isolates what index caching buys)
//   mutex_queue     std::mutex + std::queue<Envelope>, bounded at the same
//                   capacity so backpressure behaves the same way
//
// and, separately, concurrency::ObjectPool against plain new/delete.
//
// Two queue measurements, because "latency" and "throughput" of a queue are
// different questions and one experiment cannot answer both:
//
//   throughput  The producer pushes N messages as fast as it can; the
//               consumer pops them. msgs/sec = N / (time until the consumer
//               has popped the last one). Per-message latency here would
//               be dominated by how deep the backlog is, not by the queue
//               mechanism, so none is reported for this mode.
//
//   pingpong    Two queues, one in each direction. Thread A stamps a clock,
//               pushes one message, and spins until thread B has echoed it
//               back on the second queue; then stamps again. Exactly one
//               message is ever in flight, so every sample is the pure
//               handoff cost (cache-line transfers between the two cores),
//               with no queueing. Both timestamps are taken on the SAME
//               thread, so there is no cross-core clock-skew question.
//               Reported as round-trip time (RTT) percentiles; one-way is
//               roughly RTT / 2.
//
// Methodology (same discipline as bench_main/bench_threaded):
//   * 1 discarded warm-up run per (benchmark, impl), then kRuns measured
//     runs; every run is a fresh queue + fresh threads. Per-run rows AND a
//     median-across-runs row are written to the CSV, so run-to-run spread
//     is visible rather than hidden in one number.
//   * Threads busy-spin (with a CPU pause/yield hint) instead of
//     std::this_thread::yield(): yielding to the scheduler costs microseconds
//     and would measure the OS, not the queue.
//   * Pinning: pipeline::pin_this_thread_to_core(0/1). A real hard pin on
//     Linux; on macOS only an affinity-tag HINT (no public hard-pin API), so
//     the scheduler may still place the two threads on a P-core/E-core mix
//     between runs — expect bimodal or noisy macOS numbers.
//   * Clock: std::chrono::steady_clock. Its resolution is measured and
//     printed at startup; on Apple Silicon it is a 24 MHz counter
//     (~41.7 ns ticks), so every ping-pong percentile there is quantized to
//     multiples of ~41.7 ns.
//
// Usage (run from the repo root):
//   ./build/bench_concurrency                 # full run, writes bench/results_concurrency.csv
//   ./build/bench_concurrency --quick         # CI smoke: small sizes, writes nothing
//   ./build/bench_concurrency --out file.csv  # full run, custom output path
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "concurrency/cache_line.hpp"
#include "concurrency/object_pool.hpp"
#include "concurrency/spsc_ring.hpp"
#include "pipeline/message.hpp"
#include "pipeline/thread_affinity.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Msg = pipeline::Envelope;

constexpr std::size_t kCapacity = 1024;
constexpr int kRuns = 5;

struct Sizes {
    std::size_t throughput_msgs;
    std::size_t pingpong_iters;
    std::size_t pingpong_warmup;
    std::size_t pool_ops;
};
constexpr Sizes kFull{5'000'000, 200'000, 20'000, 5'000'000};
constexpr Sizes kQuick{200'000, 10'000, 1'000, 200'000};

inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

// ---------------------------------------------------------------------
// Queues under test. All three expose the same push(const T&)/pop(T&)
// interface so the benchmark bodies are shared templates.
// ---------------------------------------------------------------------

// Ablation: SpscRing minus the cached opposite index. Identical layout and
// memory ordering otherwise, so the difference is attributable to caching.
template <typename T, std::size_t Capacity>
class SpscNoCache {
public:
    bool push(const T& v) {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_.load(std::memory_order_acquire) == Capacity) return false;
        buf_[tail & (Capacity - 1)] = v;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }
    bool pop(T& out) {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_.load(std::memory_order_acquire)) return false;
        out = buf_[head & (Capacity - 1)];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

private:
    alignas(concurrency::kCacheLineSize) std::atomic<std::uint64_t> head_{0};
    alignas(concurrency::kCacheLineSize) std::atomic<std::uint64_t> tail_{0};
    alignas(concurrency::kCacheLineSize) std::array<T, Capacity> buf_{};
};

// Baseline: what most code would write first. Bounded at the same capacity
// as the rings (push fails when full) so both sides see identical
// backpressure; std::queue's default std::deque container still allocates a
// new block every few dozen pushes, which is part of what this baseline
// costs in real life. Polled with try-pop (no condition variable): a
// condvar wake-up costs a syscall and microseconds, which would only make
// the baseline look worse on latency.
template <typename T, std::size_t Capacity>
class MutexQueue {
public:
    bool push(const T& v) {
        std::lock_guard<std::mutex> lock(m_);
        if (q_.size() == Capacity) return false;
        q_.push(v);
        return true;
    }
    bool pop(T& out) {
        std::lock_guard<std::mutex> lock(m_);
        if (q_.empty()) return false;
        out = q_.front();
        q_.pop();
        return true;
    }

private:
    std::mutex m_;
    std::queue<T> q_;
};

// ---------------------------------------------------------------------
// Benchmark bodies
// ---------------------------------------------------------------------

struct Row {
    std::string benchmark;
    std::string impl;
    std::string run;  // "1".."kRuns" or "median"
    std::size_t count = 0;
    double msgs_per_sec = 0;
    double p50_ns = 0, p99_ns = 0, p999_ns = 0, max_ns = 0;
    double ns_per_op = 0;
};

Row make_row(const char* benchmark, const char* impl, std::string run, std::size_t count) {
    Row r;
    r.benchmark = benchmark;
    r.impl = impl;
    r.run = std::move(run);
    r.count = count;
    return r;
}

// Both threads wait here so neither starts its timed work before the other
// exists (thread creation takes tens of microseconds).
struct StartGate {
    std::atomic<int> ready{0};
    void arrive_and_wait(int parties) {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (ready.load(std::memory_order_acquire) < parties) cpu_relax();
    }
};

template <typename Queue>
double run_throughput(std::size_t n, bool pin) {
    auto q = std::make_unique<Queue>();
    StartGate gate;
    Clock::time_point t0, t1;
    std::uint64_t checksum = 0;

    std::thread consumer([&] {
        if (pin) pipeline::pin_this_thread_to_core(1);
        gate.arrive_and_wait(2);
        Msg m;
        for (std::size_t got = 0; got < n;) {
            if (q->pop(m)) {
                checksum += m.add.ref;
                ++got;
            } else {
                cpu_relax();
            }
        }
        t1 = Clock::now();
    });
    std::thread producer([&] {
        if (pin) pipeline::pin_this_thread_to_core(0);
        gate.arrive_and_wait(2);
        t0 = Clock::now();
        Msg m{};
        m.type = 'A';
        for (std::size_t i = 0; i < n; ++i) {
            m.add.ref = i;
            while (!q->push(m)) cpu_relax();
        }
    });
    producer.join();
    consumer.join();

    // Guards against a bug (or the optimizer) silently dropping messages.
    if (checksum != static_cast<std::uint64_t>(n) * (n - 1) / 2) {
        std::fprintf(stderr, "throughput checksum mismatch\n");
        std::exit(1);
    }
    const double s = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(n) / s;
}

double pct(const std::vector<double>& sorted, double p) {
    const std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

template <typename Queue>
std::vector<double> run_pingpong(std::size_t iters, std::size_t warmup, bool pin) {
    auto ping = std::make_unique<Queue>();
    auto pong = std::make_unique<Queue>();
    StartGate gate;
    const std::size_t total = warmup + iters;
    std::vector<double> rtt;
    rtt.reserve(iters);

    std::thread echo([&] {
        if (pin) pipeline::pin_this_thread_to_core(1);
        gate.arrive_and_wait(2);
        Msg m;
        for (std::size_t i = 0; i < total; ++i) {
            while (!ping->pop(m)) cpu_relax();
            while (!pong->push(m)) cpu_relax();
        }
    });
    std::thread driver([&] {
        if (pin) pipeline::pin_this_thread_to_core(0);
        gate.arrive_and_wait(2);
        Msg m{};
        m.type = 'A';
        Msg back;
        for (std::size_t i = 0; i < total; ++i) {
            m.add.ref = i;
            const auto t0 = Clock::now();
            while (!ping->push(m)) cpu_relax();
            while (!pong->pop(back)) cpu_relax();
            const auto t1 = Clock::now();
            if (back.add.ref != i) {
                std::fprintf(stderr, "pingpong sequence mismatch\n");
                std::exit(1);
            }
            if (i >= warmup)
                rtt.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
        }
    });
    driver.join();
    echo.join();
    std::sort(rtt.begin(), rtt.end());
    return rtt;
}

// Order-like record, the payload a book would pool.
struct PoolOrder {
    std::uint64_t ref;
    std::uint32_t shares;
    std::uint32_t price;
    std::uint8_t side;
};

// Steady-state order churn with kLive orders resting: each op frees a
// randomly chosen live order and allocates a replacement (an add following
// a delete — the book's commonest allocation pattern). Random victims
// matter: freeing in LIFO order would flatter the general-purpose
// allocator, which also caches recently-freed blocks. Single-threaded: the
// pool is owned by the book thread.
constexpr std::size_t kLive = 4096;

double run_pool_churn(std::size_t ops, const std::vector<std::uint32_t>& victims) {
    concurrency::ObjectPool<PoolOrder> pool(kLive);
    std::vector<PoolOrder*> live(kLive);
    for (std::size_t i = 0; i < kLive; ++i) live[i] = pool.acquire(PoolOrder{i, 100, 0, 0});
    std::uint64_t sink = 0;
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < ops; ++i) {
        const std::uint32_t v = victims[i % victims.size()];
        sink += live[v]->ref;
        pool.release(live[v]);
        live[v] = pool.acquire(PoolOrder{i, 100, static_cast<std::uint32_t>(i), 1});
    }
    const auto t1 = Clock::now();
    for (PoolOrder* o : live) pool.release(o);
    if (sink == 42) std::puts("");  // keep `sink` observable
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(ops);
}

double run_new_delete_churn(std::size_t ops, const std::vector<std::uint32_t>& victims) {
    std::vector<PoolOrder*> live(kLive);
    for (std::size_t i = 0; i < kLive; ++i) live[i] = new PoolOrder{i, 100, 0, 0};
    std::uint64_t sink = 0;
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < ops; ++i) {
        const std::uint32_t v = victims[i % victims.size()];
        sink += live[v]->ref;
        delete live[v];
        live[v] = new PoolOrder{i, 100, static_cast<std::uint32_t>(i), 1};
    }
    const auto t1 = Clock::now();
    for (PoolOrder* o : live) delete o;
    if (sink == 42) std::puts("");
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(ops);
}

// Smallest non-zero step steady_clock reports on this machine.
double clock_resolution_ns() {
    double best = 1e18;
    for (int i = 0; i < 100'000; ++i) {
        const auto a = Clock::now();
        auto b = Clock::now();
        while (b == a) b = Clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(b - a).count());
    }
    return best;
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

double vmin(const std::vector<double>& v) { return *std::min_element(v.begin(), v.end()); }
double vmax(const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()); }

template <typename Queue>
void bench_queue(const char* impl, const Sizes& sz, bool pin, std::vector<Row>& rows) {
    // --- throughput ---
    run_throughput<Queue>(sz.throughput_msgs, pin);  // warm-up, discarded
    std::vector<double> tps;
    for (int r = 1; r <= kRuns; ++r) {
        Row row = make_row("throughput", impl, std::to_string(r), sz.throughput_msgs);
        row.msgs_per_sec = run_throughput<Queue>(sz.throughput_msgs, pin);
        tps.push_back(row.msgs_per_sec);
        rows.push_back(row);
    }
    Row tm = make_row("throughput", impl, "median", sz.throughput_msgs);
    tm.msgs_per_sec = median(tps);
    rows.push_back(tm);
    std::printf("  %-14s throughput   median %8.2f M msgs/s        (runs: %.2f .. %.2f)\n", impl,
                tm.msgs_per_sec / 1e6, vmin(tps) / 1e6, vmax(tps) / 1e6);

    // --- ping-pong RTT ---
    run_pingpong<Queue>(sz.pingpong_iters, sz.pingpong_warmup, pin);  // warm-up, discarded
    std::vector<double> p50s, p99s, p999s, maxs;
    for (int r = 1; r <= kRuns; ++r) {
        const std::vector<double> s =
            run_pingpong<Queue>(sz.pingpong_iters, sz.pingpong_warmup, pin);
        Row row = make_row("pingpong_rtt", impl, std::to_string(r), s.size());
        row.p50_ns = pct(s, 0.50);
        row.p99_ns = pct(s, 0.99);
        row.p999_ns = pct(s, 0.999);
        row.max_ns = s.back();
        p50s.push_back(row.p50_ns);
        p99s.push_back(row.p99_ns);
        p999s.push_back(row.p999_ns);
        maxs.push_back(row.max_ns);
        rows.push_back(row);
    }
    Row pm = make_row("pingpong_rtt", impl, "median", sz.pingpong_iters);
    pm.p50_ns = median(p50s);
    pm.p99_ns = median(p99s);
    pm.p999_ns = median(p999s);
    pm.max_ns = median(maxs);
    rows.push_back(pm);
    std::printf("  %-14s pingpong RTT p50 %6.0f  p99 %6.0f  p99.9 %7.0f ns  (p50 runs: %.0f .. %.0f,"
                " p99.9 runs: %.0f .. %.0f)\n",
                impl, pm.p50_ns, pm.p99_ns, pm.p999_ns, vmin(p50s), vmax(p50s), vmin(p999s),
                vmax(p999s));
}

template <typename Fn>
void bench_alloc(const char* impl, Fn fn, const Sizes& sz,
                 const std::vector<std::uint32_t>& victims, std::vector<Row>& rows) {
    fn(sz.pool_ops, victims);  // warm-up, discarded
    std::vector<double> v;
    for (int r = 1; r <= kRuns; ++r) {
        Row row = make_row("order_alloc_churn", impl, std::to_string(r), sz.pool_ops);
        row.ns_per_op = fn(sz.pool_ops, victims);
        v.push_back(row.ns_per_op);
        rows.push_back(row);
    }
    Row m = make_row("order_alloc_churn", impl, "median", sz.pool_ops);
    m.ns_per_op = median(v);
    rows.push_back(m);
    std::printf("  %-14s order churn  median %6.2f ns per free+alloc  (runs: %.2f .. %.2f)\n", impl,
                m.ns_per_op, vmin(v), vmax(v));
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    bool pin = true;
    std::string out = "bench/results_concurrency.csv";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--quick") == 0) {
            quick = true;
        } else if (std::strcmp(argv[i], "--no-pin") == 0) {
            pin = false;
        } else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else {
            std::fprintf(stderr, "usage: %s [--quick] [--no-pin] [--out file.csv]\n", argv[0]);
            return 2;
        }
    }
    const Sizes& sz = quick ? kQuick : kFull;

    std::printf("bench_concurrency: payload %zu B (pipeline::Envelope), queue capacity %zu, "
                "%d measured runs + 1 warm-up each\n",
                sizeof(Msg), kCapacity, kRuns);
    std::printf("hardware threads: %u; pinning: %s\n", std::thread::hardware_concurrency(),
                !pin                         ? "off"
                : pipeline::kHasHardAffinity ? "hard (pthread_setaffinity_np)"
                                             : "HINT ONLY (macOS affinity tag, not a real pin)");
    std::printf("steady_clock resolution: %.1f ns\n\n", clock_resolution_ns());

    std::vector<Row> rows;
    bench_queue<concurrency::SpscRing<Msg, kCapacity>>("spsc_ring", sz, pin, rows);
    bench_queue<SpscNoCache<Msg, kCapacity>>("spsc_no_cache", sz, pin, rows);
    bench_queue<MutexQueue<Msg, kCapacity>>("mutex_queue", sz, pin, rows);

    std::mt19937 rng(1'234'567u);
    std::uniform_int_distribution<std::uint32_t> pick(0, kLive - 1);
    std::vector<std::uint32_t> victims(1 << 16);
    for (auto& v : victims) v = pick(rng);
    bench_alloc("object_pool", run_pool_churn, sz, victims, rows);
    bench_alloc("new_delete", run_new_delete_churn, sz, victims, rows);

    if (quick) {
        std::printf("\n--quick: smoke run only, no CSV written\n");
        return 0;
    }
    std::ofstream f(out);
    if (!f) {
        std::fprintf(stderr, "cannot write %s (run from the repo root)\n", out.c_str());
        return 1;
    }
    f << "benchmark,impl,run,count,msgs_per_sec,p50_ns,p99_ns,p999_ns,max_ns,ns_per_op\n";
    for (const Row& r : rows) {
        char line[256];
        std::snprintf(line, sizeof line, "%s,%s,%s,%zu,%.0f,%.1f,%.1f,%.1f,%.1f,%.2f\n",
                      r.benchmark.c_str(), r.impl.c_str(), r.run.c_str(), r.count, r.msgs_per_sec,
                      r.p50_ns, r.p99_ns, r.p999_ns, r.max_ns, r.ns_per_op);
        f << line;
    }
    std::printf("\nwrote %s\n", out.c_str());
    return 0;
}
