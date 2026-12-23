#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "concurrency/cache_line.hpp"

namespace concurrency {

// Bounded, lock-free, wait-free single-producer/single-consumer ring buffer.
//
// Contract: exactly ONE thread ever calls push() and exactly ONE (other)
// thread ever calls pop(). size()/empty() may be called from either. Break
// that contract (two producers, say) and the queue silently corrupts — it
// is not checked at runtime, because checking would cost an atomic RMW on
// the hot path, which is the thing this design exists to avoid.
//
// Design, in the order an interviewer usually asks about it:
//
// 1. Free-running 64-bit counters. head_ counts every pop ever done, tail_
//    every push ever done; neither is wrapped into [0, Capacity). The slot
//    is `counter & kMask`, occupancy is `tail - head`, full is
//    `tail - head == Capacity`. That gives two things the classic
//    "wrapped index + one empty slot" ring does not: all Capacity slots are
//    usable, and empty vs. full are distinguishable without a spare slot.
//    A 64-bit counter at 10^9 ops/s takes ~585 years to wrap, and even then
//    unsigned subtraction stays correct modulo 2^64.
//
// 2. Power-of-two Capacity, so `& kMask` replaces `% Capacity` (no integer
//    divide on the hot path).
//
// 3. Memory ordering — only acquire/release, never seq_cst:
//      producer: write buf_[slot]  -> tail_.store(release)
//      consumer: tail_.load(acquire) -> read buf_[slot]
//    The release store "publishes" every write the producer did before it
//    (the slot contents); the consumer's acquire load that observes the new
//    tail value is guaranteed to also observe those writes. The mirror pair
//    (consumer's head_.store(release) / producer's head_.load(acquire))
//    guarantees the consumer has FINISHED reading a slot before the producer
//    is allowed to overwrite it. Each thread loads its OWN counter with
//    relaxed: it is the only writer, so it can never see a stale value of
//    it. seq_cst would add a single total order across both counters, which
//    nobody here needs (no thread reasons about the order of two counters
//    written by two different threads). Acquire/release is the weakest
//    ordering that is still correct, and it is cheaper where it matters:
//    on x86-64 a release store is a plain MOV while a seq_cst store becomes
//    XCHG (a full barrier); on AArch64 both stores are STLR, but an acquire
//    load may use LDAPR where a seq_cst load must use LDAR (checked with
//    `c++ -O2 -S` on Apple clang 17 for both targets).
//
// 4. Cached opposite index. The expensive part of an SPSC queue is not the
//    atomics themselves, it is the cache line holding the OTHER thread's
//    counter: every time the producer reads head_, that line has to come
//    over from the consumer's core (and vice versa). So each side keeps a
//    private, plain (non-atomic) copy of the last value it saw of the other
//    side's counter and only re-reads the real atomic when the cached value
//    says "full" (producer) or "empty" (consumer). In the steady state, a
//    producer that is ahead of the consumer touches head_'s line once per
//    ~Capacity pushes instead of once per push. The cached copy can only be
//    stale in the safe direction: the real head_ is always >= the cached
//    one, so the producer may think the ring is fuller than it is (and go
//    re-check), never emptier.
//
// 5. False sharing. Fields are grouped by WRITER and each group gets its own
//    cache line (see cache_line.hpp for why 128 bytes):
//      line A: head_ + tail_cache_  (written only by the consumer)
//      line B: tail_ + head_cache_  (written only by the producer)
//      buf_  : starts on its own line, so slot 0 never shares with B.
//    Without this, a producer store to tail_ would invalidate the line the
//    consumer is spinning on even when the consumer only cares about head_.
//
// 6. No ABA. ABA needs a compare-and-swap that can be fooled by a value
//    changing A -> B -> A. This queue has no CAS at all: each counter has
//    exactly one writer and only ever increases, so a value is never reused
//    (see docs/concurrency.md).
//
// Payloads must be trivially copyable: slots are overwritten by plain
// assignment and never destroyed, which is only correct for POD-like types.
template <typename T, std::size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2, "Capacity must be at least 2");
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>,
                  "SpscRing carries POD messages; slots are never destroyed");

public:
    static constexpr std::size_t capacity() { return Capacity; }

    // Producer only. Returns false (and changes nothing) if the ring is full.
    bool push(const T& v) {
        // Relaxed: the producer is the only writer of tail_.
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ == Capacity) {
            // Looks full by our cached view; refresh it. Acquire pairs with
            // the consumer's release store of head_, so once we see a slot as
            // freed, the consumer's read of that slot has already happened
            // and we may overwrite it.
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == Capacity) return false;  // really full
        }
        buf_[tail & kMask] = v;
        // Release: makes the slot write above visible to a consumer that
        // acquire-loads this new tail value.
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false (and leaves `out` untouched) if empty.
    bool pop(T& out) {
        // Relaxed: the consumer is the only writer of head_.
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            // Looks empty by our cached view; refresh it. Acquire pairs with
            // the producer's release store of tail_, making the slot
            // contents written before that store visible here.
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return false;  // really empty
        }
        out = buf_[head & kMask];
        // Release: our read of the slot happens-before the producer's next
        // acquire load of head_ that sees this value, so it can't overwrite
        // the slot while we are still copying out of it.
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Instantaneous occupancy, callable from either thread (used for
    // backpressure monitoring, never on the push/pop fast path). A snapshot
    // of a structure two other threads may be mutating is inherently stale
    // the moment it returns; it is still always within [0, Capacity]:
    // head_ is loaded FIRST, and the counters only grow, so the later tail_
    // load can only be >= the tail at the moment head was read, never less
    // than head. The clamp handles the case where the consumer and producer
    // both moved a lot between the two loads.
    std::size_t size() const {
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        const std::uint64_t n = tail - head;
        return n > Capacity ? Capacity : static_cast<std::size_t>(n);
    }

    bool empty() const { return size() == 0; }

private:
    static constexpr std::uint64_t kMask = Capacity - 1;

    // --- consumer-owned line ---
    alignas(kCacheLineSize) std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_cache_ = 0;  // consumer's last-seen tail_

    // --- producer-owned line ---
    alignas(kCacheLineSize) std::atomic<std::uint64_t> tail_{0};
    std::uint64_t head_cache_ = 0;  // producer's last-seen head_

    // --- slots, on their own line(s) ---
    alignas(kCacheLineSize) std::array<T, Capacity> buf_{};
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "SpscRing needs lock-free 64-bit atomics");

}  // namespace concurrency
