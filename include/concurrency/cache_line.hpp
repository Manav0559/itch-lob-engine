#pragma once
#include <cstddef>

namespace concurrency {

// Alignment used to keep data written by different threads on different
// cache lines (avoiding false sharing).
//
// Why a fixed 128 and not std::hardware_destructive_interference_size:
//
//   * It is not reliable where it matters. On this repo's dev machine (Apple
//     M2) libc++ reports 64, but `sysctl hw.cachelinesize` reports 128 —
//     Apple Silicon really does use 128-byte lines. Trusting the library
//     constant there would put two "separated" fields on the same line.
//   * On x86-64 the line is 64 bytes, but Intel's adjacent-line ("spatial")
//     prefetcher pulls lines in 128-byte pairs, so two hot fields 64 bytes
//     apart can still ping-pong. 128 is what folly and crossbeam pick for
//     the same reason.
//   * GCC (>= 12) warns via -Winterference-size whenever the std constant is
//     used in a header, because its value is allowed to change between
//     compiler versions/flags (an ABI hazard). This repo builds with -Werror
//     on Linux, so using it here would break that CI leg.
//
// The cost of over-padding is only memory (a few hundred bytes per queue);
// the cost of under-padding is cross-core cache-line traffic on every
// operation, so err on the large side.
inline constexpr std::size_t kCacheLineSize = 128;

}  // namespace concurrency
