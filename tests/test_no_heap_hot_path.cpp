// Proves the "no heap allocation on the hot path" claim for the concurrency
// module instead of just asserting it in a comment: this binary replaces the
// global operator new/delete with counting versions and checks that, once
// constructed, SpscRing push/pop and ObjectPool acquire/release perform
// ZERO heap allocations — including the cross-thread case.
//
// It is a separate executable (not part of unit_tests) because replacing
// global operator new affects every allocation in the program; isolating it
// keeps the rest of the suite on the normal allocator.
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>

#include "concurrency/object_pool.hpp"
#include "concurrency/spsc_ring.hpp"
#include "pipeline/message.hpp"

namespace {
std::atomic<std::uint64_t> g_allocs{0};

void* counted_alloc(std::size_t n, std::size_t align) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
    void* p = nullptr;
    if (align <= alignof(std::max_align_t)) {
        p = std::malloc(n);
    } else if (posix_memalign(&p, align, n) != 0) {
        p = nullptr;
    }
    if (!p) throw std::bad_alloc();
    return p;
}
}  // namespace

void* operator new(std::size_t n) { return counted_alloc(n, alignof(std::max_align_t)); }
void* operator new[](std::size_t n) { return counted_alloc(n, alignof(std::max_align_t)); }
void* operator new(std::size_t n, std::align_val_t a) {
    return counted_alloc(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) {
    return counted_alloc(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {
struct Order {
    std::uint64_t ref;
    std::uint32_t shares;
    std::uint32_t price;
};
}  // namespace

TEST_CASE("the counting allocator actually counts", "[no_alloc]") {
    const std::uint64_t before = g_allocs.load();
    auto p = std::make_unique<int>(7);
    CHECK(g_allocs.load() == before + 1);
}

TEST_CASE("ObjectPool: acquire/release churn performs zero heap allocations", "[no_alloc]") {
    concurrency::ObjectPool<Order> pool(1024);  // the one allocation happens here
    Order* live[1024];
    const std::uint64_t before = g_allocs.load();
    for (int round = 0; round < 200; ++round) {
        for (std::uint32_t i = 0; i < 1024; ++i) live[i] = pool.acquire(Order{i, 100, 5});
        for (std::uint32_t i = 0; i < 1024; ++i) pool.release(live[i]);
    }
    const std::uint64_t after = g_allocs.load();
    CHECK(after == before);
}

TEST_CASE("SpscRing: cross-thread push/pop performs zero heap allocations", "[no_alloc]") {
    auto ring = std::make_unique<concurrency::SpscRing<pipeline::Envelope, 256>>();
    constexpr std::uint64_t kN = 500'000;
    std::atomic<bool> go{false};
    std::uint64_t sum = 0;
    std::uint64_t allocs_during = 0;

    // Threads are created (which allocates) BEFORE the counter is sampled;
    // they then wait on `go`, so only push/pop runs inside the window.
    std::thread consumer([&] {
        while (!go.load(std::memory_order_acquire)) {}
        pipeline::Envelope e;
        for (std::uint64_t got = 0; got < kN;)
            if (ring->pop(e)) {
                sum += e.add.ref;
                ++got;
            }
    });
    std::thread producer([&] {
        while (!go.load(std::memory_order_acquire)) {}
        pipeline::Envelope e{};
        e.type = 'A';
        for (std::uint64_t i = 0; i < kN; ++i) {
            e.add.ref = i;
            while (!ring->push(e)) {}
        }
    });
    const std::uint64_t before = g_allocs.load();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    allocs_during = g_allocs.load() - before;

    CHECK(sum == kN * (kN - 1) / 2);
    CHECK(allocs_during == 0);
}
