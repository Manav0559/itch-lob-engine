// Driver for tests/tsan_mutation_check.sh: a minimal producer/consumer over
// concurrency::SpscRing with a multi-word payload. Built against the real
// header (must be TSan-clean) and against copies with one memory ordering
// deliberately weakened (each must make TSan report a data race).
#include <cstdint>
#include <cstdio>
#include <thread>

#include "concurrency/spsc_ring.hpp"

struct Payload {
    std::uint64_t w[4];
};

int main() {
    concurrency::SpscRing<Payload, 4> q;
    constexpr std::uint64_t kN = 200'000;
    std::uint64_t sum = 0;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kN; ++i) {
            const Payload p{{i, i, i, i}};
            while (!q.push(p)) {}
        }
    });
    std::thread consumer([&] {
        Payload p{};
        for (std::uint64_t got = 0; got < kN;)
            if (q.pop(p)) {
                sum += p.w[0] + p.w[3];
                ++got;
            }
    });
    producer.join();
    consumer.join();
    std::printf("sum=%llu\n", static_cast<unsigned long long>(sum));
    return 0;
}
