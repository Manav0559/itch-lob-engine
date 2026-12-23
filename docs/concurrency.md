# Concurrency module: SPSC ring, object pool, feed → book pipeline

This page covers the code in [`include/concurrency/`](../include/concurrency/)
and how the two-thread replay pipeline uses it. It explains the design, the
memory orderings, false sharing, ABA, what ThreadSanitizer does and doesn't
check, and the measured results. It ends with interview questions.

| File | What it is |
|---|---|
| [`concurrency/spsc_ring.hpp`](../include/concurrency/spsc_ring.hpp) | Bounded lock-free single-producer/single-consumer ring buffer |
| [`concurrency/object_pool.hpp`](../include/concurrency/object_pool.hpp) | Fixed-capacity object pool with an intrusive free list |
| [`concurrency/cache_line.hpp`](../include/concurrency/cache_line.hpp) | The cache-line constant (128 bytes) and why it isn't `std::hardware_destructive_interference_size` |
| [`pipeline/spsc_queue.hpp`](../include/pipeline/spsc_queue.hpp) | `pipeline::SpscQueue` is now an alias of `concurrency::SpscRing`, so the repo has exactly one SPSC implementation |
| [`pipeline/threaded_replay.hpp`](../include/pipeline/threaded_replay.hpp) | The parser-thread → ring → book-thread pipeline (`run_pipeline`) |
| [`bench/bench_concurrency.cpp`](../bench/bench_concurrency.cpp) | Benchmark: ring vs. ring without cached indices vs. `std::mutex` + `std::queue`; pool vs. `new`/`delete` |

## 1. The pipeline

```
 parser thread                                  book thread
 ─────────────                                  ───────────
 itch::parse_stream(bytes)                      loop:
   └─ QueueProducer::on_add(...)                  pop(env) from ring
        └─ push(Envelope{'A', ...})  ──SpscRing──▶   dispatch_to_book(env, BookBuilder)
           (spin-yield while full)                   └─ LadderBook::add/execute/...
 producer_done.store(true, release)             on empty: if producer_done.load(acquire)
                                                           → drain the ring, exit
```

- **Payload.** `pipeline::Envelope` is a 56-byte tagged union of the decoded
  ITCH messages. It is trivially copyable, so a ring slot can be overwritten
  by plain assignment and never needs a destructor.
- **Backpressure.** When the ring is full the parser spins and yields. It
  never drops a message and never blocks on a condition variable.
- **Occupancy is sampled.** `QueueProducer` reads `size()` once every 256
  pushes, not after every push. `size()` does an acquire load of the
  consumer's `head_`, so calling it on every message would pull the
  consumer's cache line across cores each time and cancel out the
  cached-index optimization below. The reported "max occupancy" is
  therefore a sampled maximum, good enough as a backpressure indicator.
- **Shutdown.** The parser sets `producer_done` with a release store *after*
  its last push. The book thread only checks the flag after a pop comes up
  empty. Once it sees `true` (acquire), every push that happened before the
  flag is visible, so one more full drain is guaranteed to be the true end of
  the stream.
- **Single writer per result.** Every field of `RunStats` is written by
  exactly one thread and read only after both `join()`s. Nothing else needs
  synchronizing.

## 2. `SpscRing<T, Capacity>`

### Free-running counters, power-of-two capacity

`head_` counts every pop ever done and `tail_` counts every push ever done.
Neither is wrapped:

| | |
|---|---|
| slot for a counter value `c` | `c & (Capacity - 1)` (a mask, not `%`, which is why Capacity must be a power of two) |
| occupancy | `tail - head` |
| empty | `tail == head` |
| full | `tail - head == Capacity` |

The classic "wrapped index" ring has to keep one slot empty, because
otherwise `head == tail` would mean both empty and full. With free-running
counters, `tail - head` tells 0 apart from `Capacity`, so all Capacity slots
are usable. The counters are 64-bit: at 10⁹ operations per second they take
about 585 years to wrap, and even then unsigned subtraction stays correct
modulo 2⁶⁴.

### Memory orderings

Each thread owns exactly one counter. The only thing that crosses between
threads is "I've written slot *n*" (producer → consumer) and "I've finished
reading slot *n*" (consumer → producer).

| Operation | Ordering | Why |
|---|---|---|
| producer loads its own `tail_` | `relaxed` | It is the only writer, so it can never read a stale value of its own counter |
| producer loads `head_` (only when the cached copy says "full") | `acquire` | Pairs with the consumer's release store of `head_`. Once the producer sees a slot as freed, the consumer's read of that slot has already happened, so the slot is safe to overwrite |
| producer stores `tail_ + 1` | `release` | Publishes the slot write that came before it. A consumer that acquire-loads the new tail is guaranteed to see the slot's full contents |
| consumer loads its own `head_` | `relaxed` | It is the only writer |
| consumer loads `tail_` (only when the cached copy says "empty") | `acquire` | Pairs with the producer's release store, so the slot contents are visible before the consumer reads them |
| consumer stores `head_ + 1` | `release` | The slot read happens-before the producer's later acquire load that sees this value, so the producer can't overwrite the slot while it's still being copied out |

**Why not `seq_cst`?** Sequential consistency adds one total order over all
seq_cst operations on *both* counters. It matters only when some thread
reasons about two different atomics written by two different threads (Dekker
or Peterson style). No thread here does: each side reads one foreign counter
and writes its own. So acquire/release is the weakest ordering that is still
correct, and it is cheaper where it matters. Checked with `c++ -O2 -S`
(Apple clang 17):

| | release store | seq_cst store | acquire load | seq_cst load |
|---|---|---|---|---|
| x86-64 | `mov` | `xchg` (implicit full barrier) | `mov` | `mov` |
| AArch64 (M2) | `stlr` | `stlr` | `ldapr` | `ldar` |

On x86 the difference is the store: `xchg` on every push and pop. On ARMv8.3+
the stores are the same instruction, and the difference is that an acquire
load may use `ldapr`. Unlike `ldar`, `ldapr` doesn't have to wait for an
earlier `stlr` to another address to complete.

**Why not `relaxed` everywhere?** Then the slot write and the counter store
could become visible to the other core in either order. The consumer could
see `tail` advance and read a slot that's still being written: a torn
message. This isn't hypothetical. Section 5's mutation check weakens each of
the four acquire/release operations to relaxed, one at a time, and TSan
reports a data race for every one.

### Cached opposite index

The expensive part of an SPSC queue isn't the atomic instructions. It's the
cache line holding the *other* thread's counter: whenever the producer reads
`head_`, that line has to come over from the consumer's core, and vice versa.
So each side keeps a private, non-atomic copy (`head_cache_` on the producer
side, `tail_cache_` on the consumer side) and re-reads the real atomic only
when the copy says "full" or "empty". When the producer is ahead, it touches
the consumer's line about once per Capacity pushes instead of once per push.

The copy can only be stale in the safe direction. The real `head_` is always
greater than or equal to the cached one, so the producer may think the ring
is *fuller* than it is (and go and re-check), never emptier.

Measured effect (section 6): **83.4 M vs 25.6 M msgs/s** saturated throughput,
with cached indices against the same ring without them, about 3.3×. In the
ping-pong test the two rings are statistically identical, as expected: with
one message in flight the ring is empty on every pop, so the consumer has to
refresh its cache every time anyway. Caching helps throughput under load,
not the latency of an idle queue.

How much it helps depends on the hardware. On CI's Linux x86 runner (4
shared vCPUs, hard-pinned, `--quick` sizes; visible in the job log but not
committed, so not quoted as a result here) the gain from caching was far
smaller than on the M2. A likely reason is that the vCPUs share more of the
cache hierarchy, which makes each cross-core transfer cheaper. Treat the
3.3× as a measurement of this M2, not a general constant. The ring-vs-mutex
gap was large on both machines.

### False sharing and the layout

Fields are grouped by **which thread writes them**, and each group gets its
own cache line:

```
offset   0 ┌───────────────────────────────┐  consumer-written line
           │ head_  (atomic<uint64_t>)     │
           │ tail_cache_ (consumer-only)   │
offset 128 ├───────────────────────────────┤  producer-written line
           │ tail_  (atomic<uint64_t>)     │
           │ head_cache_ (producer-only)   │
offset 256 ├───────────────────────────────┤  slots (start on their own line)
           │ buf_[0 .. Capacity-1]         │
           └───────────────────────────────┘  sizeof is a multiple of 128
```

Without the padding, `head_` and `tail_` would share a line. Every push would
then invalidate the line the consumer is polling, and every pop the line the
producer is polling, even though neither thread ever touches the other's
field. That's *false* sharing: the hardware shares at cache-line granularity,
not at variable granularity. `tests/test_spsc_ring.cpp` checks the layout
with `static_assert`s, so a refactor that drops an `alignas` fails a test
rather than quietly costing throughput.

**Why 128 and not 64?** See
[`cache_line.hpp`](../include/concurrency/cache_line.hpp):

- Apple M-series cores use 128-byte lines. `sysctl hw.cachelinesize` reports
  128 on this machine, while libc++'s `std::hardware_destructive_interference_size`
  reports 64.
- Intel's adjacent-line prefetcher pulls lines in 128-byte pairs.
- GCC raises `-Winterference-size` when the std constant is used in a header,
  because its value can change between compiler versions or flags, which
  makes it an ABI hazard. With `-Werror`, that would break the Linux CI leg.

## 3. `ObjectPool<T>`

- **One allocation, ever.** The constructor allocates `capacity` slots and
  threads a free list through them (0 → 1 → … → nil). Doing that also touches
  every page up front, so no later `acquire()` can take a first-touch page
  fault.
- **Intrusive LIFO free list.** A free slot's bytes hold the index of the
  next free slot, so the list costs no extra memory. `acquire()` pops the top
  index and placement-news a `T`. `release()` runs `~T` and pushes the index
  back. Both are O(1). LIFO is deliberate: the most recently freed slot is
  the one most likely to still be in L1/L2.
- **Exhaustion returns `nullptr`.** The pool never silently grows. The caller
  decides what exhaustion means: reject the order, take a slow path, or fail
  a test.
- **32-bit handles.** `index_of()` and `at()` let a caller store a 4-byte
  index instead of an 8-byte pointer.
- **Exception-safe.** The slot is unlinked only after `T`'s constructor
  succeeds.
- **Single-owner by design.** It isn't thread-safe. See ABA below for why a
  lock-free version is a different, harder data structure.

`tests/test_no_heap_hot_path.cpp` is a separate binary that replaces global
`operator new` with a counting version. It checks that 200 rounds of
1,024 acquire/release pairs, and a 500k-message cross-thread ring run,
perform **zero** heap allocations.

**Not wired into `LadderBook` yet, on purpose.** `LadderBook` stores resting
orders in a `std::unordered_map<uint64_t, Order>`, which allocates one node
per order. Putting the pool behind it would mean replacing that map with a
pool-backed open-addressing table keyed by order ref. That's a change to the
book itself, and the book is checked by the OrderBook-vs-LadderBook
differential fuzzer. It belongs in its own PR with its own fuzz run, not
bundled with the concurrency work. The pool is ready for it: the
`PoolOrder` record in the benchmark is the shape it would hold.

## 4. ABA, and why SPSC avoids it

**ABA** is a failure of compare-and-swap (CAS). A thread reads a shared value
*A*, gets preempted, and meanwhile other threads change it to *B* and back to
*A*. The first thread's `CAS(expected = A)` then succeeds even though the
structure changed underneath it.

The textbook victim is a lock-free free list (a Treiber stack), which is
exactly what a multi-threaded `ObjectPool` would be:

1. Thread 1 reads `head = A` and `A->next = B`, then is preempted before its
   `CAS(head, A → B)`.
2. Thread 2 pops A, pops B (B is now in use), and pushes A back.
   `head = A` again, but `A->next` is now C.
3. Thread 1 resumes. `CAS(head, A → B)` succeeds because head *is* A, and the
   free list now points at B, which is in use. Two owners for one object.

The usual fixes are a tagged pointer or version counter packed next to the
pointer (double-width CAS, or spare pointer bits), hazard pointers, or
epoch-based reclamation. All of them add cost and complexity.

**Why `SpscRing` can't have ABA:** it doesn't use CAS at all. Each counter
has exactly one writer, which only ever does a plain store of `old + 1`.
Counters only increase, so a counter never returns to an earlier value. The
64-bit width makes wraparound a non-issue in practice, and even a wrap
wouldn't matter, because no thread compares-and-swaps on the counter's
identity. **Why `ObjectPool` can't have ABA:** it's owned by one thread, so
there's no concurrent CAS to fool. Splitting the work this way (lock-free
SPSC handoff between threads, single-owner state inside each thread) is the
standard way low-latency systems avoid needing lock-free *multi*-writer
structures at all.

## 5. Correctness

| Test | What it checks |
|---|---|
| `tests/test_spsc_ring.cpp` | Full-capacity use (all N slots), a failed pop leaves its output untouched, capacity-2 cycling, the cache-line layout (`static_assert`s), and a cross-thread **torn-read torture test**: a 40-byte payload whose words are all derived from a sequence number. A torn slot, a reordering or a lost message fails it. Rings of capacity 2 and 64, 200k and 1M messages |
| `tests/test_spsc_queue.cpp` | The original queue tests, now running against `SpscRing` through the alias: FIFO, wraparound, size, and a 5M-integer cross-thread order test |
| `tests/test_object_pool.cpp` | Exhaustion returns `nullptr`, LIFO reuse, values survive churn, `index_of`/`at` round-trip, constructors and destructors run, a throwing constructor leaves the pool unchanged, zero capacity |
| `tests/test_no_heap_hot_path.cpp` | Zero heap allocations after construction (counting `operator new`, separate binary) |
| `tests/test_concurrency_pipeline.cpp` | **Differential test.** 50,000 messages from the benchmark's own generator (`bench/synthetic_session.hpp`: adds, executes, cancels, deletes and replaces over 9 symbols, all against live orders) are replayed single-threaded and through the real `run_pipeline` with ring capacities 4, 64 and 4096, for both `LadderBook` and `OrderBook`. Per-type message counts, unknown refs, and every book's open orders, level counts and best bid/ask must match exactly |
| `tests/test_replay_threaded.cpp` | (existing) The hand-written 9-message session through the threaded path |

### ThreadSanitizer: what it checks, and what it doesn't

TSan instruments every memory access and synchronization operation and keeps
a vector clock per thread. It reports a **data race** when two threads access
the same memory location, at least one access is a write, at least one is
non-atomic, and neither access *happens-before* the other. Happens-before
comes from what the code actually did: release/acquire pairs on atomics,
mutex lock/unlock, thread create/join. That's exactly what matters for the
ring. The slot (`buf_[i]`) is accessed non-atomically, and only the
release/acquire pair on the counters orders those accesses. If the pair is
wrong, TSan sees two unordered accesses to the slot.

TSan does **not**:

- prove anything about interleavings the run never executed (it's dynamic,
  not a model checker);
- catch logic bugs that are race-free, such as a wrong capacity check or an
  off-by-one in a counter;
- model weak-memory hardware reordering in general. It reasons from the C++
  memory-model annotations you wrote, not from what an ARM core would
  actually reorder;
- detect deadlocks, except lock-order inversions on mutexes.

**Proof that the green run means something:**
[`tests/tsan_mutation_check.sh`](../tests/tsan_mutation_check.sh) builds a
small producer/consumer driver against the real header (it must be clean)
and against four mutants, each weakening one acquire or release to relaxed.
Every mutant has to produce a TSan race report. Locally (Apple clang 17,
macOS 26.1):

```
== baseline (unmodified header)
   clean, as required
== mutant 1: push: tail_ store release -> relaxed (slot write not published)
   TSan caught it
== mutant 2: pop: tail_ load acquire -> relaxed (slot read may see stale data)
   TSan caught it
== mutant 3: pop: head_ store release -> relaxed (producer may overwrite a slot still being read)
   TSan caught it
== mutant 4: push: head_ load acquire -> relaxed (producer may overwrite a slot still being read)
   TSan caught it
OK: baseline clean, all 4 mutants detected
```

CI's `sanitize (thread)` job runs every `[concurrency]`-tagged test under
TSan (the new ring torture tests and the pipeline differential test are
tagged) and then runs this mutation check. To reproduce locally:

```bash
cmake --preset tsan && cmake --build --preset tsan -j2
./build-tsan/unit_tests "[concurrency]"
tests/tsan_mutation_check.sh            # CXX=c++ on macOS if clang++ isn't on PATH
```

## 6. Results

**Project rule: no number without a committed, reproducible benchmark.**
Every number below comes from
[`bench/results_concurrency.csv`](../bench/results_concurrency.csv), produced
by one invocation of:

```bash
cmake --preset release && cmake --build --preset release -j2 --target bench_concurrency
./build/bench_concurrency          # from the repo root; writes bench/results_concurrency.csv
```

**Setup.** Apple M2 (4 performance and 4 efficiency cores; 128-byte cache
lines), 8 GB, macOS 26.1, AppleClang 17, CMake `Release` (`-O3`). The payload
is `pipeline::Envelope` (56 B), the ring capacity is 1024, and the
`std::queue` baseline is bounded to the same capacity.

**Method.** Each (benchmark, implementation) pair gets one discarded warm-up
run, then 5 measured runs, each with a fresh queue and fresh threads. Threads
busy-spin with a CPU `yield`/`pause` hint. The CSV keeps every per-run row as
well as the median row, and the table shows the median with the run-to-run
range in brackets.

- **Throughput:** 5M messages pushed as fast as possible.
- **Latency:** ping-pong round trip, 200k timed round trips per run after
  20k untimed ones. Exactly one message is in flight, and both timestamps are
  taken on the same thread.
- **Pool:** 5M free+allocate operations against 4,096 live orders, with the
  victim chosen at random.

| Implementation | Throughput, M msgs/s | Round trip p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| `SpscRing` (cached indices) | **83.4** [77.6 – 86.9] | **125 ns** [125 – 125] | **167 ns** | **209 ns** [208 – 375] |
| same ring, no cached indices | 25.6 [25.1 – 26.0] | 125 ns [125 – 166] | 167 ns | 250 ns [209 – 292] |
| `std::mutex` + `std::queue` | 23.0 [13.4 – 23.8] | 8.7 µs [2.5 – 47.9 µs] | 788 µs | 2.08 ms [0.18 – 9.9 ms] |

| Allocator | ns per (free + allocate) |
|---|---:|
| `ObjectPool` | **1.48** [1.47 – 1.52] |
| `new` / `delete` (macOS libmalloc) | 34.82 [33.88 – 35.41] |

### Reading the results

- **Ring vs. mutex.** The lock-free ring moves about 3.6× more messages per
  second. Its median round trip is about 70× lower and its p99.9 about
  10,000× lower. With both threads hammering the same lock, a contended
  `std::mutex` can park a thread in the kernel and wait for the scheduler to
  wake it, which is the likely source of the microsecond-to-millisecond
  tails. A lock-free ring has no path that sleeps.
- **What index caching buys.** It accounts for most of the throughput gap:
  the ring without it is barely faster than the mutex queue at saturation.
  It makes no difference to idle-queue latency (see section 2).
- **Why the ring's round trip is 125 ns.** That's roughly two cross-core
  cache-line transfers each way. One-way handoff latency is about RTT / 2,
  around 60 ns.

### Noise and honesty notes

1. **The clock is coarse.** On Apple Silicon, `steady_clock` ticks at 24 MHz,
   and the benchmark measured a resolution of 41 ns at startup. Every
   ring-latency percentile is therefore a multiple of about 41.7 ns:
   125 = 3 ticks, 167 = 4, 209 = 5. They are quantized, not precise to the
   nanosecond, and the ring-vs-no-cache latency rows can't be told apart at
   this resolution.
2. **Pinning is only a hint on macOS.** macOS has no public hard-affinity API,
   so `pin_this_thread_to_core` sets an affinity *tag*. The scheduler can
   still put the two threads on any performance or efficiency core, and can
   do so differently between runs. CI's Linux leg runs the same benchmark
   with a real `pthread_setaffinity_np` pin in `--quick` mode
   (informational, not committed).
3. **The machine wasn't idle.** The load average was about 4.5–5.2 during
   this run, from other work on the same machine. The mutex row is the most
   exposed: its p50 ranged from 2.5 µs to 47.9 µs across the five runs
   (bimodal), so its absolute values should be read as "microseconds to
   milliseconds", not as a precise figure. The ring rows were stable across
   runs.
4. **`std::queue`'s numbers include its allocator.** `std::deque` allocates a
   new block every few dozen pushes. That's a real part of what this
   baseline costs, but it means the mutex row isn't *only* lock cost.
5. **This is a micro-benchmark of the handoff, not the end-to-end replay.**
   Whether splitting parsing from book-building onto two threads speeds up a
   full replay is a separate question, tracked in
   [bench/THREADED_PIPELINE_FINDINGS.md](../bench/THREADED_PIPELINE_FINDINGS.md)
   and still open in the README. `bench/results_threaded.csv` predates this
   ring and hasn't been regenerated here.

## 7. Likely interview questions

1. **Why acquire/release and not seq_cst?** Each side writes one counter and
   reads the other's. Acquire/release gives exactly the "slot write
   happens-before slot read" (and "read before overwrite") edges needed.
   seq_cst only adds a global order between the two counters that no thread
   relies on. It also costs more: on x86 a seq_cst store is `xchg` (a full
   barrier) instead of a plain `mov`; on ARM the stores are both `stlr`, but
   seq_cst loads must be `ldar` rather than the cheaper `ldapr`.
2. **Why can each side load its own index with relaxed?** It's the only
   writer of that variable. A thread always sees its own latest write
   (sequenced-before), so there's nothing to synchronize with.
3. **What is false sharing, and how did you avoid it?** Two threads writing
   different variables that sit on the same cache line make the line bounce
   between cores. The fix: group fields by writing thread, put each group on
   its own 128-byte-aligned line, start the buffer on its own line, and
   `static_assert` the layout.
4. **Why 128-byte alignment?** Apple M-series lines are 128 B, and Intel's
   adjacent-line prefetcher pairs 64-B lines. The std constant is wrong on M2
   (it says 64), and GCC warns about it in headers as an ABI hazard.
5. **What do cached indices buy?** The producer reads the consumer's line
   only when it believes the ring is full, and vice versa, so there's far
   less cross-core traffic. Measured on the M2: 83 vs 26 M msgs/s. On a
   shared-vCPU Linux CI runner the gain was much smaller, so the benefit
   depends on how expensive cross-core transfers are on the hardware. It
   doesn't help ping-pong latency, because an empty ring forces a refresh
   on every pop.
6. **How do you tell full from empty?** Free-running 64-bit counters:
   `tail - head` is 0 when empty and Capacity when full, so no slot is
   wasted. Masking needs Capacity to be a power of two.
7. **What is ABA, and why can't this ring hit it?** A CAS succeeds because a
   value went A→B→A. The ring has no CAS, and each counter has a single
   writer that only increases it. A lock-free multi-producer free list (a
   Treiber stack) *would* need tagged pointers, hazard pointers or epochs.
8. **Why an object pool, and why single-threaded?** It gives O(1)
   allocate/free with no malloc, no allocator lock and no first-touch page
   fault on the hot path (measured 1.5 ns vs 35 ns for new/delete), and LIFO
   reuse keeps slots cache-hot. Single-owner because the book thread owns
   order state. Making it multi-threaded turns it into a Treiber stack with
   ABA.
9. **How do you know it's correct?** Unit tests; a torn-read torture test
   with a checksummed multi-word payload; a differential test showing the
   pipelined book ends identical in every observable statistic to the
   single-threaded one across 50k messages; all of it under TSan in CI; and
   a mutation check proving TSan catches each weakened ordering.
10. **What would you change for production?** Hard-pin threads to isolated
    cores on Linux (`isolcpus`/`nohz_full`). Replace `yield()` backpressure
    with a bounded spin plus an alert, because a full ring means the book
    thread can't keep up. Batch pops (read `tail` once, consume many). Wire
    the pool into the book with a pool-backed open-addressing order map.
    Measure with `rdtsc` or `cntvct` instead of `steady_clock` to get below
    the 41 ns quantization.
