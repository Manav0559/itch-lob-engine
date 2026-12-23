#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "concurrency/cache_line.hpp"
#include "concurrency/spsc_ring.hpp"

// Unit tests for concurrency::SpscRing itself. tests/test_spsc_queue.cpp
// covers the same type through its pipeline::SpscQueue alias (FIFO order,
// wraparound, the original 5M-int stress test); this file covers what is
// specific to the ring's design: full-capacity use, size() bounds, the
// false-sharing layout, and a torn-read torture test with a multi-word
// payload.

using concurrency::SpscRing;

TEST_CASE("SpscRing: all Capacity slots are usable", "[spsc_ring]") {
    SpscRing<std::uint32_t, 8> q;
    STATIC_REQUIRE(SpscRing<std::uint32_t, 8>::capacity() == 8);
    for (std::uint32_t i = 0; i < 8; ++i) REQUIRE(q.push(i));
    CHECK(q.size() == 8);
    CHECK_FALSE(q.push(99));

    std::uint32_t v = 0;
    REQUIRE(q.pop(v));
    CHECK(v == 0);
    // One slot freed -> exactly one push fits again.
    REQUIRE(q.push(8));
    CHECK_FALSE(q.push(100));
    for (std::uint32_t want = 1; want <= 8; ++want) {
        REQUIRE(q.pop(v));
        CHECK(v == want);
    }
    CHECK(q.empty());
    CHECK_FALSE(q.pop(v));
}

TEST_CASE("SpscRing: failed pop leaves the output untouched", "[spsc_ring]") {
    SpscRing<int, 2> q;
    int v = 1234;
    CHECK_FALSE(q.pop(v));
    CHECK(v == 1234);
}

TEST_CASE("SpscRing: smallest legal capacity (2) cycles correctly", "[spsc_ring]") {
    SpscRing<int, 2> q;
    int v = 0;
    for (int i = 0; i < 1000; i += 2) {
        REQUIRE(q.push(i));
        REQUIRE(q.push(i + 1));
        REQUIRE_FALSE(q.push(-1));
        REQUIRE(q.pop(v));
        REQUIRE(v == i);
        REQUIRE(q.pop(v));
        REQUIRE(v == i + 1);
    }
    CHECK(q.empty());
}

TEST_CASE("SpscRing: producer- and consumer-written fields sit on separate cache lines",
          "[spsc_ring]") {
    // Layout is the whole point of the alignas() annotations; pin it down so
    // a refactor that drops one is caught here, not in a benchmark.
    using Ring = SpscRing<std::uint64_t, 16>;
    STATIC_REQUIRE(alignof(Ring) >= concurrency::kCacheLineSize);
    STATIC_REQUIRE(sizeof(Ring) % concurrency::kCacheLineSize == 0);
    // consumer line + producer line + 16 * 8 bytes of slots (one line).
    STATIC_REQUIRE(sizeof(Ring) == 3 * concurrency::kCacheLineSize);
}

namespace {

// A payload wider than any single atomic store: if the acquire/release
// pairing were wrong, the consumer could observe a slot half-written (some
// words from message n, some from n - Capacity). Every word is derived from
// the sequence number, so any tear shows up as an inconsistent message.
struct Wide {
    std::uint64_t seq;
    std::uint64_t a;
    std::uint64_t b;
    std::uint64_t c;
    std::uint64_t checksum;
};

Wide make_wide(std::uint64_t seq) {
    Wide w{seq, seq * 0x9E3779B97F4A7C15ull, ~seq, seq ^ 0xDEADBEEFCAFEF00Dull, 0};
    w.checksum = w.seq ^ w.a ^ w.b ^ w.c;
    return w;
}

bool consistent(const Wide& w) {
    const Wide expect = make_wide(w.seq);
    return w.a == expect.a && w.b == expect.b && w.c == expect.c &&
           w.checksum == expect.checksum;
}

// yield() on full/empty rather than a pure busy-spin: CI runners can have as
// few as 2 vCPUs, and a spinning thread that starves its peer of a core just
// slows the test down without adding interleavings TSan wouldn't see anyway.
template <std::size_t Cap>
void run_torture(std::uint64_t count) {
    SpscRing<Wide, Cap> q;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count; ++i) {
            const Wide w = make_wide(i);
            while (!q.push(w)) std::this_thread::yield();
        }
    });

    std::uint64_t next = 0;
    std::uint64_t torn = 0;
    std::uint64_t out_of_order = 0;
    std::size_t max_size_seen = 0;
    std::thread consumer([&] {
        Wide w{};
        while (next < count) {
            const std::size_t s = q.size();
            if (s > max_size_seen) max_size_seen = s;
            if (!q.pop(w)) {
                std::this_thread::yield();
                continue;
            }
            if (!consistent(w)) ++torn;
            if (w.seq != next) ++out_of_order;
            next = w.seq + 1;
        }
    });
    producer.join();
    consumer.join();

    CHECK(torn == 0);
    CHECK(out_of_order == 0);
    CHECK(next == count);
    CHECK(max_size_seen <= Cap);  // size() never reports more than Capacity
    CHECK(q.empty());
}

}  // namespace

TEST_CASE("SpscRing: cross-thread torture, wide payload, tiny ring", "[concurrency][spsc_ring]") {
    // Capacity 2 maximizes full/empty transitions (and so cached-index
    // refreshes) per message: the producer and consumer are touching
    // adjacent slots almost all the time.
    run_torture<2>(200'000);
}

TEST_CASE("SpscRing: cross-thread torture, wide payload, medium ring",
          "[concurrency][spsc_ring]") {
    run_torture<64>(1'000'000);
}
