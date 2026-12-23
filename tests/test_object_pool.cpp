#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <vector>

#include "concurrency/object_pool.hpp"
#include "itch/messages.hpp"

using concurrency::ObjectPool;

namespace {

// The kind of record a book keeps per resting order.
struct PooledOrder {
    std::uint64_t ref;
    std::uint32_t shares;
    std::uint32_t price;
    itch::Side side;
};

// Non-trivial type, to check acquire/release really run ctor/dtor.
struct Tracked {
    static inline int live = 0;
    int value;
    explicit Tracked(int v) : value(v) { ++live; }
    ~Tracked() { --live; }
};

struct ThrowsOnConstruct {
    explicit ThrowsOnConstruct(bool do_throw) {
        if (do_throw) throw std::runtime_error("boom");
    }
};

}  // namespace

TEST_CASE("ObjectPool: acquire hands out distinct objects up to capacity", "[object_pool]") {
    ObjectPool<PooledOrder> pool(4);
    CHECK(pool.capacity() == 4);
    CHECK(pool.available() == 4);

    std::vector<PooledOrder*> got;
    for (std::uint64_t i = 0; i < 4; ++i) {
        PooledOrder* o = pool.acquire(PooledOrder{i, 100, 1'500'000, itch::Side::Buy});
        REQUIRE(o != nullptr);
        CHECK(o->ref == i);
        got.push_back(o);
    }
    CHECK(std::set<PooledOrder*>(got.begin(), got.end()).size() == 4);
    CHECK(pool.in_use() == 4);
    CHECK(pool.available() == 0);
    CHECK(pool.acquire(PooledOrder{}) == nullptr);  // exhausted: no hidden growth

    for (PooledOrder* o : got) pool.release(o);
    CHECK(pool.in_use() == 0);
}

TEST_CASE("ObjectPool: release is LIFO, so the hottest slot is reused first", "[object_pool]") {
    ObjectPool<PooledOrder> pool(8);
    PooledOrder* a = pool.acquire();
    PooledOrder* b = pool.acquire();
    pool.release(a);
    pool.release(b);
    CHECK(pool.acquire() == b);
    CHECK(pool.acquire() == a);
}

TEST_CASE("ObjectPool: values survive unrelated churn", "[object_pool]") {
    ObjectPool<PooledOrder> pool(64);
    std::vector<PooledOrder*> keep;
    for (std::uint64_t i = 0; i < 32; ++i)
        keep.push_back(pool.acquire(PooledOrder{i, static_cast<std::uint32_t>(i), 0, itch::Side::Sell}));
    // Churn the other half many times; the kept objects must not be touched.
    for (int round = 0; round < 1000; ++round) {
        std::vector<PooledOrder*> tmp;
        while (PooledOrder* o = pool.acquire(PooledOrder{999, 0, 0, itch::Side::Buy})) tmp.push_back(o);
        CHECK(tmp.size() == 32);
        for (PooledOrder* o : tmp) pool.release(o);
    }
    for (std::uint64_t i = 0; i < 32; ++i) {
        CHECK(keep[i]->ref == i);
        CHECK(keep[i]->shares == i);
    }
}

TEST_CASE("ObjectPool: index_of/at round-trip", "[object_pool]") {
    ObjectPool<PooledOrder> pool(16);
    PooledOrder* o = pool.acquire(PooledOrder{42, 1, 2, itch::Side::Buy});
    const auto idx = pool.index_of(o);
    CHECK(idx < 16);
    CHECK(pool.at(idx) == o);
    CHECK(pool.owns(o));
    PooledOrder outside{};
    CHECK_FALSE(pool.owns(&outside));
}

TEST_CASE("ObjectPool: constructors and destructors run", "[object_pool]") {
    Tracked::live = 0;
    {
        ObjectPool<Tracked> pool(3);
        Tracked* a = pool.acquire(1);
        Tracked* b = pool.acquire(2);
        CHECK(Tracked::live == 2);
        CHECK(a->value == 1);
        CHECK(b->value == 2);
        pool.release(a);
        CHECK(Tracked::live == 1);
        pool.release(b);
        CHECK(Tracked::live == 0);
    }
}

TEST_CASE("ObjectPool: a throwing constructor leaves the pool unchanged", "[object_pool]") {
    ObjectPool<ThrowsOnConstruct> pool(2);
    CHECK_THROWS_AS(pool.acquire(true), std::runtime_error);
    CHECK(pool.in_use() == 0);
    CHECK(pool.available() == 2);
    ThrowsOnConstruct* ok = pool.acquire(false);
    REQUIRE(ok != nullptr);
    pool.release(ok);
}

TEST_CASE("ObjectPool: zero capacity is legal and always exhausted", "[object_pool]") {
    ObjectPool<PooledOrder> pool(0);
    CHECK(pool.acquire() == nullptr);
}
