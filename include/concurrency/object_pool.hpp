#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace concurrency {

// Fixed-capacity object pool with an intrusive free list.
//
// All memory is allocated ONCE, in the constructor. After that, acquire()
// and release() are O(1), never call malloc/new, never take a lock and never
// fail except by returning nullptr when the pool is exhausted — which is the
// property a hot path needs: no allocator lock, no page fault on a fresh
// page, no unbounded latency tail from the general-purpose heap.
//
// How the free list works: storage is an array of Slots. A free slot's bytes
// are reused to hold the index of the next free slot (that is what
// "intrusive" means — the list costs no memory beyond the slots themselves).
// free_head_ is the top of a LIFO stack of free indices:
//   acquire: pop the top index, placement-new a T into that slot
//   release: run ~T, push the slot's index back on top
// LIFO is deliberate: the slot released most recently is the one most likely
// still to be in L1/L2, so it is the best one to hand out next.
//
// Threading: this pool is NOT thread-safe, by design. In this codebase it is
// owned by exactly one thread (the book thread). A lock-free multi-threaded
// version of the same LIFO free list is the classic Treiber stack, which is
// the textbook victim of the ABA problem (see docs/concurrency.md): thread 1
// reads head=A, next=B; thread 2 pops A, pops B, pushes A back; thread 1's
// CAS(head, A -> B) now succeeds and installs B, which is no longer free.
// Keeping the pool single-owner sidesteps that entire problem class; the
// cross-thread handoff is done by SpscRing instead, which has no CAS.
//
// Indices are 32-bit, so capacity is capped at 2^32 - 1 slots.
template <typename T>
class ObjectPool {
public:
    using Index = std::uint32_t;
    static constexpr Index kNil = std::numeric_limits<Index>::max();

    explicit ObjectPool(std::size_t capacity)
        : capacity_(checked_capacity(capacity)), slots_(new Slot[capacity_]) {
        // Thread the free list through every slot: 0 -> 1 -> ... -> nil.
        // This also touches every page of the arena up front, so the first
        // acquire() of a given slot can't take a page fault on the hot path.
        for (std::size_t i = 0; i < capacity_; ++i)
            slots_[i].next = (i + 1 < capacity_) ? static_cast<Index>(i + 1) : kNil;
        free_head_ = capacity_ > 0 ? 0 : kNil;
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    // Live objects are the caller's responsibility: the pool does not track
    // WHICH slots are live (that would cost memory or time), so it cannot run
    // their destructors. For trivially destructible T (e.g. an order record)
    // that is harmless; for anything else it is a leak, caught in debug.
    ~ObjectPool() {
        if constexpr (!std::is_trivially_destructible_v<T>) assert(in_use_ == 0);
    }

    // Constructs a T in a free slot. Returns nullptr if the pool is full —
    // the caller decides what exhaustion means (reject the order, fall back
    // to a slow path, crash in a test) rather than the pool silently
    // allocating more.
    template <typename... Args>
    [[nodiscard]] T* acquire(Args&&... args) {
        if (free_head_ == kNil) return nullptr;
        Slot& s = slots_[free_head_];
        const Index next = s.next;
        T* obj = ::new (static_cast<void*>(s.storage)) T(std::forward<Args>(args)...);
        // Only unlink the slot once construction succeeded: if T's
        // constructor throws, the pool is unchanged.
        free_head_ = next;
        ++in_use_;
        return obj;
    }

    // Destroys *obj and returns its slot to the pool. obj must have come
    // from THIS pool's acquire() and not have been released already.
    void release(T* obj) noexcept {
        assert(owns(obj));
        assert(in_use_ > 0);
        obj->~T();
        Slot* s = reinterpret_cast<Slot*>(obj);  // storage is Slot's first byte
        s->next = free_head_;
        free_head_ = static_cast<Index>(s - slots_.get());
        --in_use_;
    }

    // Stable handle <-> pointer conversion: lets callers store a 4-byte
    // index instead of an 8-byte pointer (denser hash-map values, and an
    // index survives serialization/relocation where a pointer would not).
    Index index_of(const T* obj) const {
        assert(owns(obj));
        return static_cast<Index>(reinterpret_cast<const Slot*>(obj) - slots_.get());
    }
    T* at(Index i) { return std::launder(reinterpret_cast<T*>(slots_[i].storage)); }

    bool owns(const T* obj) const {
        const auto* p = reinterpret_cast<const Slot*>(obj);
        return p >= slots_.get() && p < slots_.get() + capacity_;
    }

    std::size_t capacity() const { return capacity_; }
    std::size_t in_use() const { return in_use_; }
    std::size_t available() const { return capacity_ - in_use_; }

private:
    // A slot is either a live T or a free-list link, never both, so they can
    // share bytes. Raw storage + placement new (not a union member of type
    // T) keeps this valid for T without a default constructor.
    union Slot {
        Index next;
        alignas(T) unsigned char storage[sizeof(T)];
    };

    static std::size_t checked_capacity(std::size_t n) {
        if (n >= static_cast<std::size_t>(kNil))
            throw std::length_error("ObjectPool capacity must be < 2^32 - 1");
        return n;
    }

    std::size_t capacity_;
    std::unique_ptr<Slot[]> slots_;
    Index free_head_ = kNil;
    std::size_t in_use_ = 0;
};

}  // namespace concurrency
