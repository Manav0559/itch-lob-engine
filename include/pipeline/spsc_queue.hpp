#pragma once
#include <cstddef>

#include "concurrency/spsc_ring.hpp"

namespace pipeline {

// The parser-thread -> book-thread queue used by replay_threaded,
// bench_threaded and pipeline::run_pipeline. It is the concurrency module's
// SpscRing; this alias exists so the pipeline code keeps its own vocabulary
// and there is exactly ONE SPSC implementation in the repo (two copies would
// drift). See include/concurrency/spsc_ring.hpp for the design and the
// memory-ordering argument, and docs/concurrency.md for the write-up.
//
// Semantics note: the previous pipeline-local queue wrapped its indices and
// reserved one empty slot (a Capacity-4 queue held 3 elements). SpscRing
// uses free-running counters, so a Capacity-N queue now holds all N.
template <typename T, std::size_t Capacity>
using SpscQueue = concurrency::SpscRing<T, Capacity>;

}  // namespace pipeline
