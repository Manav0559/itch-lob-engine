# End-to-end benchmark: a full NASDAQ ITCH day, decode → book

**Headline: 4.88M msgs/s (205 ns/msg), median of 5 runs [4.81–4.96M].** That is a full
NASDAQ ITCH 5.0 day (12302019, 268,744,780 messages, 8.25 GB uncompressed) decoded and
applied to an order book for every symbol, single-threaded, input through `read()`, on an
8 GB Apple M2 laptop running on battery. The file is read from SSD inside the timed region.

The `replay` binary as shipped reads the file with **mmap**, and on this machine that path
gets **3.64M msgs/s** (275 ns/msg) on the same day. The [input path](#input-path-mmap-vs-read-vs-gzip)
section explains the gap.

Why this file exists: PR #23's **83.4M msgs/s** is a microbenchmark of the SPSC ring alone.
Its producer and consumer pass 56-byte envelopes; nothing is decoded and no book is touched.
It cannot be set next to other engines' "full ITCH day" numbers. This page measures what
those numbers measure.

Every number below comes from `bench/run_e2e.sh` → `bench/bench_e2e_main.cpp`. The raw data
is committed next to it:

| File | Contents |
|---|---|
| [`bench/results_e2e_summary.csv`](../bench/results_e2e_summary.csv) | one row per configuration: median, min, max |
| [`bench/results_e2e_runs.csv`](../bench/results_e2e_runs.csv) | every measured run, with page-cache residency and load average at the start |
| [`bench/results_e2e_latency.csv`](../bench/results_e2e_latency.csv) | per-message book-update latency, overall and per message type |
| [`bench/results_e2e_env.txt`](../bench/results_e2e_env.txt) | hardware, OS, compiler, exact compile command, git SHA |
| [`bench/results_e2e_log.txt`](../bench/results_e2e_log.txt) | full console output |

## Reproduce

```bash
bench/run_e2e.sh            # fetches the day if missing, verifies SHA-256, decompresses,
                            # builds Release, runs the matrix, deletes the 8 GB raw file
RUNS=5 WARMUP=1 PREFIX_BYTES=536870912 bench/run_e2e.sh data bench   # the defaults, spelled out
```

The input is NASDAQ's free public sample `12302019.NASDAQ_ITCH50.gz` (3,524,013,057 bytes,
SHA-256 `ef03df46…c689`), checked before every run. The script needs about 12 GB of free disk
while it runs. CI does not run the full day. CI runs `bench_e2e --selftest` (ctest
`bench_e2e_selftest`): every mode, on the 2.2M-message synthetic session, through the mmap,
`read()` and gzip paths, with cross-checks on frame counts and final book state.

## Method

- **Hardware and build.** Apple M2 (4 performance + 4 efficiency cores), 8 GB RAM, 16 KiB
  pages, macOS 26.1, on battery power. AppleClang 17.0.0 with `-O3 -DNDEBUG -std=c++20`
  (CMake's Release flags; no `-march`/`-mcpu`, no LTO, no PGO). System zlib.
- **Runs.** 1 discarded warm-up, then 5 measured runs per configuration. The tables report
  the median, with [min–max] across the 5 runs.
- **What is timed.** Wall clock from opening the input to the last message applied. That
  covers the mmap page faults, or the `read()` calls, or the zlib inflate. Book teardown and
  reporting are outside the timed region.
- **What the denominator is.** msgs/s = **all** frames in the file (268,744,780: every
  ITCH message type), divided by wall time. 263,241,937 of them (A/F/E/C/X/D/U) change a book.
- **Validation.** The frame count and the book-message count both match exactly the counts
  another engine publishes for this file (see the comparison table). Every measured run must
  produce identical frame counts and final book state, or `bench_e2e` exits non-zero. The
  pipelined and single-threaded runs end in the same state (8,892 books, same
  `unknown_refs`).
- **The machine was not quiet.** 1-minute load average 3–7 throughout (recorded per run in
  the runs CSV). Other user processes were running, including one at 100% of a core. macOS
  cannot pin threads to cores, so placement on performance vs efficiency cores was not
  controlled. Spread across runs was mostly within a few percent (see [min–max]), but these numbers are
  conservative, not best-case.
- **Page cache.** The decompressed day (8.25 GB) is larger than this machine's RAM, so a
  full-day pass can never run from the page cache. `resident_frac_before` in the runs CSV
  shows only 4–14% of the file was cached at the start of each run. **Every full-day
  uncompressed row reads from SSD.** The "hot prefix" rows use the first 512 MiB of the
  same day, which stays cached (residency 0.8–1.0).
  - A 2 GiB prefix was tried first. Only about half of it stayed resident next to the
    books, so it was not a hot-cache measurement, and it was dropped.
  - Cold-cache runs on a file that fits in RAM need `sudo purge`, which was not used.
- **Clock.** `std::chrono::steady_clock`. On Apple silicon it ticks at 24 MHz, every
  41.67 ns, so every latency sample is a multiple of ~41.7 ns. A back-to-back pair of clock
  reads measured p50 0 ns and p99 42 ns.

## Results: full day (268.7M messages)

### Decode only, decode + book, subset (single thread)

| Configuration | Input | Time | M msgs/s [min–max] | ns/msg |
|---|---|---:|---:|---:|
| I/O floor (touch every page, no decode) | mmap | 25.1 s | (0.33 GB/s) | |
| I/O floor (touch every page, no decode) | `read()` | 5.34 s | (1.55 GB/s) | |
| Decode only (all fields into a checksum, no book) | mmap | 27.2 s | 9.88 [9.80–9.95] | 101.2 |
| Decode only | `read()` | 5.96 s | **45.09** [44.26–45.64] | 22.2 |
| Decode only | gzip stream | 13.6 s | 19.74 [19.53–19.76] | 50.7 |
| **Decode + book, all symbols** | **`read()`** | **55.1 s** | **4.88** [4.81–4.96] | **204.9** |
| Decode + book, all symbols (what `replay` does today) | mmap | 73.9 s | 3.64 [3.60–3.68] | 275.0 |
| Decode + book, all symbols | gzip stream | 63.4 s | 4.24 [4.19–4.33] | 235.8 |
| Decode all, book for 14 tickers¹ | mmap | 28.7 s | 9.35 [9.15–9.47] | 106.9 |
| Decode + book, `std::map` `OrderBook` (1 run, reference) | mmap | 80.2 s | 3.35 | 298.5 |

¹ AAPL, MSFT, AMZN, GOOGL, GOOG, FB, TSLA, NVDA, INTC, CSCO, AMD, NFLX, QQQ and SPY were
resolved to locate codes from the day's stock directory in an untimed pre-pass. Every
message is still decoded; 13.8M of them reach a book. This row is I/O-bound like the other
mmap rows. On `read()` it would sit between 45M (decode only) and 4.9M.

The book stage costs about **187 ns per book message**. That figure is derived:
(55.08 s − 5.96 s) / 263.2M, the `read()` book row minus the `read()` decode row. Decoding
costs 9–22 ns. The book, not the parser or the I/O, is what limits end-to-end throughput.

### Single-threaded vs the existing pipelined path

`pipeline` = main's `pipeline::run_pipeline`: parser thread → `pipeline::SpscQueue`
(capacity 65,536) → book thread. This is the same code `replay_threaded` uses.

| Input | Single thread | Pipelined (2 threads) | Pipelined / single |
|---|---:|---:|---:|
| mmap | 3.64M [3.60–3.68] | 4.95M [4.86–5.02] | 1.36× |
| `read()` | 4.88M [4.81–4.96] | 4.98M [4.75–5.04] | 1.02× |
| gzip stream | 4.24M [4.19–4.33] | 4.88M [4.61–5.13] | 1.15× |

Pipelining helps exactly as much as there is input-side work to hide: page faults on mmap,
inflate on gzip. With `read()` there is almost none, so both paths end up limited by the
book thread at about 200 ns/msg. That makes ~5M msgs/s the ceiling for this book on this
machine, whichever path feeds it.

**Re-run the pipelined rows after PR #23 merges.** These rows use main's `SpscQueue`, and
main's `QueueProducer` calls `queue.size()` after every push. That is a cross-core load
which #23 removes, and #23 also replaces the queue with `SpscRing`. The book thread is the
bottleneck, so the effect will probably be small, but no number for the #23 pipeline
ships until `bench/run_e2e.sh` has measured it.

### Input path: mmap vs `read()` vs gzip

On this 8 GB machine, **mmap of a file larger than RAM is the slowest input path.**

- **mmap.** Faulting the file in page by page (16 KiB pages, with `MADV_SEQUENTIAL`) reaches
  0.33 GB/s. Plain `read()` into a reused 8 MiB buffer reaches 1.55 GB/s on the same file
  (I/O-floor rows).
- **gzip.** Streaming gunzip reads only 3.5 GB from disk and inflates 0.61 GB/s of output
  on one core. That beats mmap, but not `read()`.
- **Headline choice.** The headline uses `read()`, because it is the fastest end-to-end path
  measured. The mmap row is shown next to it because it is what `replay` does today.
  Switching `replay` to a `read()` source would be a follow-up change; this PR does not make
  it.
- **Bigger machines.** On a machine whose RAM holds the whole file in the page cache, mmap
  would not pay these faults. Most published numbers are taken that way (see below).

### Hot prefix (first 512 MiB of the day, in page cache)

| Configuration | Time | M msgs/s [min–max] | ns/msg |
|---|---:|---:|---:|
| Touch (I/O floor, cached) | 0.033 s | (16.3 GB/s) | |
| Decode only | 0.149 s | **110.0** [94.0–111.9] | **9.1** |
| Decode + book | 5.55 s | 2.96 [2.41–3.24] | 338.0 |
| Decode + book, pipelined | 5.45 s | 3.01 [2.68–3.10] | 332.2 |

16.4M messages. **Decode from page cache costs ~9 ns/msg, which is 110M msgs/s.**

The prefix book rows are *slower* per message than the full day, so they are not a
steady-state CPU number. The first 512 MiB is the session open: 8,891 ladders get built and
grown in it, over only 16M messages. Ladder allocation and growth dominate, and residency
fell to ~0.8 while the books were allocated.

### Per-message book-update latency (full day, mmap, single thread)

A clock read before and after every `BookBuilder::on_*` call. Decode is outside the window.
The histogram pools all 5 runs (1.32 billion samples).

| Message | Count (5 runs) | p50 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|
| all | 1,316,209,685 | 125 ns | 708 ns | 3,625 ns | 126 ms |
| A+F add | 593,157,280 | 125 | 625 | 3,208 | 126 ms |
| E execute | 28,614,120 | 125 | 667 | 2,084 | 4.3 ms |
| C execute at price | 499,585 | 42 | 666 | 3,541 | 0.5 ms |
| X cancel | 13,938,380 | 42 | 458 | 709 | 0.4 ms |
| D delete | 571,804,985 | 84 | 667 | 3,875 | 54 ms |
| U replace | 108,195,335 | 250 | 916 | 4,583 | 114 ms |

How to read the table:

- **Clock limits.** Values are quantized to the 41.67 ns tick: "42" means one tick, and a
  p50 of 125 ns means three ticks. Clock overhead is p50 0 / p99 42 ns.
- **The max column.** Millisecond maxima are ladder growth (a `vector` reallocate plus copy,
  see `LadderBook::grow_to_include`) and OS preemption on a loaded laptop. They are not
  steady-state costs.
- **Timing overhead.** Timing every message slows the whole pass from 3.64M to 3.34M msgs/s.
  That is why latency has its own pass.

## Correctness caveat: LadderBook drops 0.51% of book messages

On the full day, `LadderBook` reports **1,342,205 `unknown_refs`** out of 263.2M book
messages. The `std::map` `OrderBook` reports **0** on the same file (reference row).

The likely cause is `BookTraits<LadderBook>`'s `kTickSize = 100`, a $0.01 grid. Stocks under
$1 quote in $0.0001 steps, so `LadderBook::add()` rejects those prices as off-grid, and every
later execute, cancel or delete on those orders misses too. Two checks on the 512 MiB prefix
support this:

- 0.82% of add orders have a price that is not a multiple of 100.
- `LadderBook`'s `unknown_refs` there is 0.86% of book messages.

This is also the first real-day check of the window-growth fix in
[the devlog's "Follow-up 1"](devlog-orderbook-vs-ladderbook.md#follow-up-1-landed-ladderbook-now-grows-instead-of-rejecting),
which had only been verified by unit tests. Before that fix, the devlog measured 80,712,122
`unknown_refs` on this same file. It is now 1,342,205. The growth fix works, and what remains
looks like the separate tick-grid problem described above.

Rejected messages are cheap, so this biases `LadderBook`'s throughput slightly *upward*.
It is not fixed here, because this PR only measures. Even with that bias, `LadderBook` beats
`std::map` end to end by only ~9% (3.64M vs 3.35M on mmap). The per-mutation microbenchmark
in `bench/results.csv` shows a much larger gap.

## Comparison with published numbers

Sources were accessed 2026-12-24. Where the methodology matches, the row says so. Where it
does not, it says why.

| Engine and figure | Day / messages | What is timed | Input and cache | Hardware | Number | vs. this repo |
|---|---|---|---|---|---|---|
| **This repo**, decode only | 12302019 / 268.7M | parse every field, no book | `read()` from SSD (file > RAM) | M2, 8 GB, battery | 45.1M msgs/s, 22.2 ns | |
| **This repo**, decode + book | same | parse + per-order book, all symbols, 1 thread | `read()` from SSD | same | 4.88M msgs/s, 205 ns | |
| **This repo**, decode only, cached | first 512 MiB of 12302019 | parse, no book | mmap, in page cache | same | 110M msgs/s, 9.1 ns | |
| [Sernior/itch-orderbook](https://github.com/Sernior/itch-orderbook), "fast book" (README commit a529722, 2026-12-03; setup "quiet", 2026-11-23) | **12302019 / 268,744,780** | parse + book, all symbols, 1 core | mmap + `MAP_POPULATE`, **file already in page cache** | Ryzen 5 7600X, 30 GiB, Ubuntu 24.04, `-O3 -march=native`, isolated core | 28.6–30.2 ns/msg (≈33–35M msgs/s) | **Closest match.** Same file: their message count (268,744,780) and change count (263,241,937) equal ours exactly. **Not directly comparable**, for three reasons. (1) Their file is in the page cache; ours can't be on 8 GB RAM. (2) Their book is market-by-price, aggregated levels with no per-order queue; ours keeps per-order state. (3) Different CPU and OS, and an isolated core. Their book is ~6× faster per message than ours (~30 ns vs ~187 ns book stage). |
| Sernior/itch-orderbook, "reference book" | same | same | same | same | 173 ns/msg (≈5.8M msgs/s) | Same caveats. Same order of magnitude as our ~187 ns book stage. |
| [chronoxor/CppTrader](https://github.com/chronoxor/CppTrader) "NASDAQ ITCH handler" (README commit 3815893, 2026-10-23; the benchmark itself is undated) | 01302017 / 283,238,832 | parse + handler, **no book** | file on stdin; cache state not stated | i7-4790K, 32 GB, Windows 8 | 41.46M msgs/s, 24 ns | **Loosely comparable to our decode-only row** (45.1M from SSD; 110M cached). **Not like-for-like**: a different day (283M messages), different hardware and OS, stdin input, unstated cache state. This is the ~41M figure the peer comparison quoted. It measures parsing only, so it must not be compared with a decode + book number. |
| CppTrader "Market manager" | same | parse + book for all symbols | same | same | 3.23M msgs/s, 309 ns | Comparable *in kind* to our decode + book row (4.88M), not in setup. Same caveats as above. |
| CppTrader "Market manager (optimized)" | same | parse + book, arrays instead of trees | same | same | 8.29M msgs/s, 120 ns | Comparable in kind. Same caveats. |
| CppTrader "Market manager (aggressive)" | same | parse + book, **symbols not maintained, no market handler** | same | same | 9.75M msgs/s, 102 ns | **Not comparable.** It skips work our book does, and its README calls it hard to keep in a real platform. |
| [charles-cooper/itch-order-book](https://github.com/charles-cooper/itch-order-book) (README commit 1e0ce10, 2019-01-18) | not stated | "61ns / tick"; tick not defined | stdin, warm with `cat file > /dev/null` | i7-3820 (2012) | ~16M msgs/s | **Not comparable.** The day, what is timed, and the message count are not stated. |
| This repo, PR #23 `SpscRing` | synthetic | SPSC push/pop of 56-byte envelopes; no decode, no book | in memory | M2 | 83.4M msgs/s | **Not an end-to-end number.** It measures one component; compare it with nothing in this table. |

**Bottom line.**

- **Parser.** It is competitive: 9 ns/msg from cache and 45M msgs/s from SSD on a laptop,
  in line with CppTrader's 41M parse-only figure.
- **Book.** At ~187 ns per book message it is the bottleneck. On the same file it is ~6×
  slower than the fastest published book (Sernior, which is market-by-price with the file in
  page cache), and in the same range as CppTrader's tree-based market manager and Sernior's
  reference book.
- **Ceiling.** End to end, this engine does ~4.9–5.0M msgs/s on a full day, single-threaded
  or pipelined.
