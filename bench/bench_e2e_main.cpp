// End-to-end full-day benchmark: raw ITCH bytes -> decode -> order book, timed
// as one wall-clock pass over a whole NASDAQ day file.
//
// Why this exists alongside bench/bench_main.cpp and bench_threaded_main.cpp:
// those time individual book mutations or the SPSC handoff in isolation, on a
// synthetic in-memory session. Numbers like that (e.g. a ring buffer's
// msgs/s) cannot be set next to other engines' "full ITCH day in N seconds"
// figures. This binary times the whole path instead, with the input source
// (mmap of the decompressed file, or streaming gunzip) inside the timed
// region, so its msgs/s is the number a reader actually gets replaying a day.
//
// Modes (one per invocation; bench/run_e2e.sh drives the full matrix):
//   touch     I/O floor: read one byte per page of the mmap'd file, no decode
//   decode    frame walk + full field decode into a checksum sink, no book
//   book      decode + book update for every symbol (BookBuilder, one thread)
//   subset    decode every message, but update books only for a ticker list
//   pipeline  decode on one thread, book on another, joined by main's
//             pipeline::run_pipeline / SpscQueue (the existing replay_threaded path)
//   latency   same as `book`, plus a clock read around every book update
//             (per-message histogram; a separate pass so it never pollutes
//             the throughput rows)
//
// Every mode does --warmup discarded passes then --runs measured passes and
// reports median with [min, max]. Raw per-run rows go to --csv, one summary
// row per invocation to --summary-csv.
//
//   bench_e2e --selftest     small temporary-file run of every mode, used by ctest
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <zlib.h>

#include "book/ladder_book.hpp"
#include "book/order_book.hpp"
#include "io/gzip_source.hpp"
#include "io/mmap_source.hpp"
#include "itch/parser.hpp"
#include "pipeline/dispatch_to_book.hpp"
#include "pipeline/threaded_replay.hpp"
#include "synthetic_session.hpp"

namespace {

using Clock = std::chrono::steady_clock;
// Same capacity replay_threaded_main.cpp and bench_threaded_main.cpp use.
constexpr std::size_t kQueueCapacity = 1u << 16;

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------

struct Options {
    std::string input;
    std::string mode = "book";
    std::string book = "ladder";  // ladder | map
    int runs = 5;
    int warmup = 1;
    std::size_t prefix_bytes = 0;  // mmap only: replay just the first N bytes (0 = whole file)
    std::string tickers;           // subset: comma-separated symbols, resolved via 'R' messages
    std::string locates;           // subset: comma-separated locate codes (alternative to tickers)
    std::string label;
    std::string csv;
    std::string summary_csv;
    std::string latency_csv;
    bool read_io = false;  // uncompressed input via read() into a reused buffer instead of mmap
    bool selftest = false;
};

[[noreturn]] void usage() {
    std::fprintf(stderr,
                 "usage: bench_e2e --input FILE [--mode touch|decode|book|subset|pipeline|latency]\n"
                 "                 [--book ladder|map] [--runs N] [--warmup N] [--prefix-bytes N]\n"
                 "                 [--tickers A,B,..] [--locates 1,2,..] [--label S]\n"
                 "                 [--csv F] [--summary-csv F] [--latency-csv F] [--io mmap|read]\n"
                 "       bench_e2e --selftest\n"
                 "FILE ending in .gz is streamed through zlib; anything else is mmap'd.\n");
    std::exit(2);
}

Options parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (a == "--input") o.input = next();
        else if (a == "--mode") o.mode = next();
        else if (a == "--book") o.book = next();
        else if (a == "--runs") o.runs = std::atoi(next().c_str());
        else if (a == "--warmup") o.warmup = std::atoi(next().c_str());
        else if (a == "--prefix-bytes") o.prefix_bytes = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--tickers") o.tickers = next();
        else if (a == "--locates") o.locates = next();
        else if (a == "--label") o.label = next();
        else if (a == "--csv") o.csv = next();
        else if (a == "--summary-csv") o.summary_csv = next();
        else if (a == "--latency-csv") o.latency_csv = next();
        else if (a == "--io") {
            const std::string v = next();
            if (v != "mmap" && v != "read") usage();
            o.read_io = v == "read";
        }
        else if (a == "--selftest") o.selftest = true;
        else usage();
    }
    if (!o.selftest && o.input.empty()) usage();
    if (o.runs < 1 || o.warmup < 0) usage();
    return o;
}

bool is_gz(const std::string& path) {
    return path.size() >= 3 && path.compare(path.size() - 3, 3, ".gz") == 0;
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t comma = s.find(',', start);
        const std::size_t end = comma == std::string::npos ? s.size() : comma;
        if (end > start) out.push_back(s.substr(start, end - start));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Environment probes (recorded per run so a reader can judge each number)
// ---------------------------------------------------------------------------

// Fraction of the file's first `len` bytes resident in the page cache right
// now, via mincore() on a throwaway mapping. Recorded before every run: on an
// 8 GB machine a ~8 GB decompressed day can never be fully cached, and this
// column is the evidence for which runs read from RAM and which from SSD.
double resident_fraction(const std::string& path, std::size_t len) {
    io::MmapSource src(path);
    if (src.size() == 0) return 0.0;
    if (len == 0 || len > src.size()) len = src.size();
    const std::size_t page = static_cast<std::size_t>(::getpagesize());
    const std::size_t pages = (len + page - 1) / page;
#if defined(__APPLE__)
    std::vector<char> vec(pages);
#else
    std::vector<unsigned char> vec(pages);
#endif
    // mmap returns page-aligned addresses, which is all mincore requires.
    void* addr = const_cast<std::uint8_t*>(src.data());
#if defined(__APPLE__)
    const int rc = ::mincore(static_cast<char*>(addr), len, vec.data());
#else
    const int rc = ::mincore(addr, len, vec.data());
#endif
    if (rc != 0) return -1.0;
    std::size_t resident = 0;
    for (auto v : vec) resident += (v & 1) ? 1 : 0;
    return static_cast<double>(resident) / static_cast<double>(pages);
}

double load_avg_1m() {
    double l[3] = {0, 0, 0};
    return ::getloadavg(l, 3) > 0 ? l[0] : -1.0;
}

long max_rss_mb() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    return ru.ru_maxrss / (1024 * 1024);  // bytes on macOS
#else
    return ru.ru_maxrss / 1024;  // KiB on Linux
#endif
}

// ---------------------------------------------------------------------------
// Subset resolution: untimed pre-pass over the stock directory
// ---------------------------------------------------------------------------

// The parser routes 'R' (Stock Directory) frames to on_other() without their
// bytes, so ticker -> locate is resolved here instead, by walking frames with
// zlib's gzread (which reads plain files transparently too). NASDAQ sends the
// whole stock directory at the start of the day, before the 'S' system event
// 'Q' (start of market hours), so the walk stops there.
std::bitset<65536> resolve_tickers(const std::string& path, const std::vector<std::string>& tickers,
                                   std::size_t& matched) {
    std::bitset<65536> mask;
    matched = 0;
    gzFile f = ::gzopen(path.c_str(), "rb");
    if (f == nullptr) throw std::runtime_error("gzopen failed: " + path);
    std::uint8_t lenbuf[2];
    std::vector<std::uint8_t> buf(65536);
    while (::gzread(f, lenbuf, 2) == 2) {
        const unsigned len = itch::be16(lenbuf);
        if (len == 0 || ::gzread(f, buf.data(), len) != static_cast<int>(len)) break;
        if (buf[0] == 'S' && len >= 12 && buf[11] == 'Q') break;
        if (buf[0] != 'R' || len < 19) continue;
        std::string stock(reinterpret_cast<const char*>(buf.data() + 11), 8);
        while (!stock.empty() && stock.back() == ' ') stock.pop_back();
        if (std::find(tickers.begin(), tickers.end(), stock) != tickers.end()) {
            mask.set(itch::be16(buf.data() + 1));
            ++matched;
        }
    }
    ::gzclose(f);
    return mask;
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

// Decode-only sink. Every decoded field is folded into `acc`, and acc is
// printed after the timed region, so the compiler cannot delete the be32/be64
// loads and turn "decode" into "frame walk only".
struct DecodeSink {
    std::uint64_t acc = 0;
    std::uint64_t book_msgs = 0;
    void on_add(const itch::AddOrder& m) {
        acc += m.ref ^ m.price ^ m.shares ^ m.hdr.locate ^ m.hdr.timestamp ^
               static_cast<std::uint64_t>(static_cast<unsigned char>(m.stock[0])) ^
               static_cast<std::uint64_t>(static_cast<unsigned char>(m.side));
        ++book_msgs;
    }
    void on_execute(const itch::OrderExecuted& m) {
        acc += m.ref ^ m.shares ^ m.match ^ m.hdr.locate ^ m.hdr.timestamp;
        ++book_msgs;
    }
    void on_execute_price(const itch::OrderExecutedPrice& m) {
        acc += m.ref ^ m.shares ^ m.match ^ m.price ^ m.hdr.locate ^ m.hdr.timestamp;
        ++book_msgs;
    }
    void on_cancel(const itch::OrderCancel& m) {
        acc += m.ref ^ m.canceled ^ m.hdr.locate ^ m.hdr.timestamp;
        ++book_msgs;
    }
    void on_delete(const itch::OrderDelete& m) {
        acc += m.ref ^ m.hdr.locate ^ m.hdr.timestamp;
        ++book_msgs;
    }
    void on_replace(const itch::OrderReplace& m) {
        acc += m.orig_ref ^ m.new_ref ^ m.shares ^ m.price ^ m.hdr.locate ^ m.hdr.timestamp;
        ++book_msgs;
    }
    void on_other(char type, std::size_t len) {
        acc += static_cast<std::uint64_t>(static_cast<unsigned char>(type)) + len;
    }
};

// Full decode, book updates only for locates in `mask`.
template <typename BookType>
struct SubsetBuilder {
    pipeline::BookBuilder<BookType> builder;
    const std::bitset<65536>* mask = nullptr;
    std::uint64_t applied = 0;
    bool in(std::uint16_t loc) const { return (*mask)[loc]; }
    void on_add(const itch::AddOrder& m) {
        if (in(m.hdr.locate)) { builder.on_add(m); ++applied; }
    }
    void on_execute(const itch::OrderExecuted& m) {
        if (in(m.hdr.locate)) { builder.on_execute(m); ++applied; }
    }
    void on_execute_price(const itch::OrderExecutedPrice& m) {
        if (in(m.hdr.locate)) { builder.on_execute_price(m); ++applied; }
    }
    void on_cancel(const itch::OrderCancel& m) {
        if (in(m.hdr.locate)) { builder.on_cancel(m); ++applied; }
    }
    void on_delete(const itch::OrderDelete& m) {
        if (in(m.hdr.locate)) { builder.on_delete(m); ++applied; }
    }
    void on_replace(const itch::OrderReplace& m) {
        if (in(m.hdr.locate)) { builder.on_replace(m); ++applied; }
    }
    void on_other(char type, std::size_t len) { builder.on_other(type, len); }
};

// Per-message book-update latency: a steady_clock read before and after each
// BookBuilder::on_* call (decode is outside the timed window). Histogram with
// 1 ns buckets to 100 us plus an overflow counter, so 268M samples cost 800 KB
// instead of 2 GB of raw samples. On Apple silicon steady_clock is backed by
// a 24 MHz counter (41.67 ns per tick), so every sample is a multiple of
// ~41.7 ns: p50 values like 0 / 41 / 83 ns are clock quantization, not noise.
struct LatencyHist {
    static constexpr std::size_t kBuckets = 100'000;
    std::vector<std::uint64_t> b = std::vector<std::uint64_t>(kBuckets + 1, 0);
    std::uint64_t n = 0;
    std::uint64_t max_ns = 0;
    void add(std::uint64_t ns) {
        ++b[ns < kBuckets ? ns : kBuckets];
        ++n;
        if (ns > max_ns) max_ns = ns;
    }
    void merge(const LatencyHist& o) {
        for (std::size_t i = 0; i <= kBuckets; ++i) b[i] += o.b[i];
        n += o.n;
        max_ns = std::max(max_ns, o.max_ns);
    }
    std::uint64_t pct(double p) const {
        if (n == 0) return 0;
        const auto target = static_cast<std::uint64_t>(p * static_cast<double>(n - 1)) + 1;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i <= kBuckets; ++i) {
            seen += b[i];
            if (seen >= target) return i == kBuckets ? max_ns : i;
        }
        return max_ns;
    }
};

template <typename BookType>
struct TimedBuilder {
    pipeline::BookBuilder<BookType> builder;
    LatencyHist all;
    std::array<LatencyHist, 6> by_type;  // A(+F) E C X D U
    template <typename F>
    void timed(std::size_t slot, F&& f) {
        const auto t0 = Clock::now();
        f();
        const auto t1 = Clock::now();
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        all.add(ns);
        by_type[slot].add(ns);
    }
    void on_add(const itch::AddOrder& m) { timed(0, [&] { builder.on_add(m); }); }
    void on_execute(const itch::OrderExecuted& m) { timed(1, [&] { builder.on_execute(m); }); }
    void on_execute_price(const itch::OrderExecutedPrice& m) {
        timed(2, [&] { builder.on_execute_price(m); });
    }
    void on_cancel(const itch::OrderCancel& m) { timed(3, [&] { builder.on_cancel(m); }); }
    void on_delete(const itch::OrderDelete& m) { timed(4, [&] { builder.on_delete(m); }); }
    void on_replace(const itch::OrderReplace& m) { timed(5, [&] { builder.on_replace(m); }); }
    void on_other(char type, std::size_t len) { builder.on_other(type, len); }
};
constexpr const char* kTypeNames[6] = {"A+F", "E", "C", "X", "D", "U"};

// Overhead of the measurement itself: back-to-back clock reads.
LatencyHist clock_overhead(std::size_t samples) {
    LatencyHist h;
    for (std::size_t i = 0; i < samples; ++i) {
        const auto t0 = Clock::now();
        const auto t1 = Clock::now();
        h.add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    return h;
}

// ---------------------------------------------------------------------------
// One pass
// ---------------------------------------------------------------------------

struct BookState {
    std::size_t books = 0, open_orders = 0, bid_levels = 0, ask_levels = 0;
    std::uint64_t unknown_refs = 0;
    bool operator==(const BookState&) const = default;
};

template <typename BookType>
BookState state_of(const pipeline::BookBuilder<BookType>& h) {
    BookState s;
    s.books = h.books.book_count();
    s.unknown_refs = h.unknown_refs;
    h.books.for_each([&](std::uint16_t, const BookType& b) {
        s.open_orders += b.open_orders();
        s.bid_levels += b.bid_levels();
        s.ask_levels += b.ask_levels();
    });
    return s;
}

struct PassResult {
    std::size_t frames = 0;
    std::size_t bytes = 0;
    double elapsed_s = 0;
    std::uint64_t book_msgs = 0;  // A/F/E/C/X/D/U frames seen, or applied (subset)
    std::uint64_t checksum = 0;   // decode/touch sink, printed so it can't be optimized away
    BookState state;
    LatencyHist lat;
    std::array<LatencyHist, 6> lat_by_type;
};

std::uint64_t book_msg_count(const std::array<std::uint64_t, 256>& c) {
    std::uint64_t n = 0;
    for (char t : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) n += c[static_cast<unsigned char>(t)];
    return n;
}

// Longest prefix of [data, data+len) made of complete frames (same walk as
// io::GzipSource's private helper).
std::size_t frame_boundary(const std::uint8_t* data, std::size_t len) {
    std::size_t off = 0;
    while (off + 2 <= len) {
        const std::uint16_t mlen = itch::be16(data + off);
        if (mlen == 0 || off + 2 + mlen > len) break;
        off += 2 + std::size_t{mlen};
    }
    return off;
}

// Uncompressed input through plain read() calls into one reused 8 MiB buffer
// (frames straddling a chunk edge are carried over, as in io::GzipSource).
// Compared against mmap because on a file larger than RAM the two hit the
// SSD very differently: mmap takes one page fault per 16 KiB page, read()
// asks for 8 MiB at a time and gets the kernel's read-ahead.
// `on_chunk(ptr, complete_len)` consumes each block of whole frames.
template <typename OnChunk>
std::size_t read_stream(const std::string& path, std::size_t limit, OnChunk&& on_chunk) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("open failed: " + path);
    constexpr std::size_t kChunk = 8u << 20;
    std::vector<std::uint8_t> buf(kChunk + 65536 + 2);
    std::size_t have = 0, total = 0;
    while (true) {
        std::size_t want = kChunk;
        if (limit != 0 && total + want > limit) want = limit - total;
        if (want == 0) break;
        const ssize_t n = ::read(fd, buf.data() + have, want);
        if (n < 0) {
            ::close(fd);
            throw std::runtime_error("read failed: " + path);
        }
        if (n == 0) break;
        total += static_cast<std::size_t>(n);
        have += static_cast<std::size_t>(n);
        const std::size_t complete = frame_boundary(buf.data(), have);
        on_chunk(buf.data(), complete);
        std::memmove(buf.data(), buf.data() + complete, have - complete);
        have -= complete;
    }
    ::close(fd);
    return total;
}

// Feeds the whole input to `h` and returns frames consumed. The input source
// (mmap + page faults, or gzip inflate) is deliberately inside the caller's
// timed region: that's the end-to-end cost.
template <typename Handler>
std::size_t feed(const Options& o, Handler& h, std::size_t& bytes) {
    if (is_gz(o.input)) {
        io::GzipSource src(o.input);
        const std::size_t frames = src.run(h);
        bytes = src.bytes_decompressed();
        return frames;
    }
    if (o.read_io) {
        std::size_t frames = 0;
        bytes = read_stream(o.input, o.prefix_bytes, [&](const std::uint8_t* p, std::size_t n) {
            frames += itch::parse_stream(p, n, h);
        });
        return frames;
    }
    io::MmapSource src(o.input);
    std::size_t len = src.size();
    if (o.prefix_bytes != 0 && o.prefix_bytes < len) len = o.prefix_bytes;
    bytes = len;
    return itch::parse_stream(src.data(), len, h);
}

double secs(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
}

template <typename BookType>
PassResult run_pass(const Options& o, const std::bitset<65536>& mask) {
    PassResult r;
    if (o.mode == "touch") {
        if (is_gz(o.input)) throw std::runtime_error("touch mode needs an uncompressed file");
        if (o.read_io) {
            std::uint64_t acc = 0;
            const auto t0 = Clock::now();
            r.bytes = read_stream(o.input, o.prefix_bytes, [&](const std::uint8_t* p, std::size_t n) {
                for (std::size_t off = 0; off < n; off += 4096) acc += p[off];
            });
            const auto t1 = Clock::now();
            r.checksum = acc;
            r.elapsed_s = secs(t0, t1);
            return r;
        }
        const auto t0 = Clock::now();
        io::MmapSource src(o.input);
        std::size_t len = src.size();
        if (o.prefix_bytes != 0 && o.prefix_bytes < len) len = o.prefix_bytes;
        const std::size_t page = static_cast<std::size_t>(::getpagesize());
        std::uint64_t acc = 0;
        for (std::size_t off = 0; off < len; off += page) acc += src.data()[off];
        const auto t1 = Clock::now();
        r.bytes = len;
        r.checksum = acc;
        r.elapsed_s = secs(t0, t1);
        return r;
    }
    if (o.mode == "decode") {
        DecodeSink h;
        const auto t0 = Clock::now();
        r.frames = feed(o, h, r.bytes);
        const auto t1 = Clock::now();
        r.elapsed_s = secs(t0, t1);
        r.book_msgs = h.book_msgs;
        r.checksum = h.acc;
        return r;
    }
    if (o.mode == "book") {
        auto h = std::make_unique<pipeline::BookBuilder<BookType>>();
        const auto t0 = Clock::now();
        r.frames = feed(o, *h, r.bytes);
        const auto t1 = Clock::now();
        r.elapsed_s = secs(t0, t1);
        r.book_msgs = book_msg_count(h->counts);
        r.state = state_of(*h);
        return r;  // book teardown happens here, outside the timed region
    }
    if (o.mode == "subset") {
        auto h = std::make_unique<SubsetBuilder<BookType>>();
        h->mask = &mask;
        const auto t0 = Clock::now();
        r.frames = feed(o, *h, r.bytes);
        const auto t1 = Clock::now();
        r.elapsed_s = secs(t0, t1);
        r.book_msgs = h->applied;
        r.state = state_of(h->builder);
        return r;
    }
    if (o.mode == "pipeline") {
        std::size_t bytes = 0;
        const auto t0 = Clock::now();
        auto stats = pipeline::run_pipeline<kQueueCapacity, BookType>(
            [&](pipeline::QueueProducer<kQueueCapacity>& p) { feed(o, p, bytes); });
        const auto t1 = Clock::now();
        r.elapsed_s = secs(t0, t1);
        r.bytes = bytes;
        r.frames = stats.frames;
        r.book_msgs = book_msg_count(stats.builder.counts);
        r.state = state_of(stats.builder);
        return r;
    }
    if (o.mode == "latency") {
        auto h = std::make_unique<TimedBuilder<BookType>>();
        const auto t0 = Clock::now();
        r.frames = feed(o, *h, r.bytes);
        const auto t1 = Clock::now();
        r.elapsed_s = secs(t0, t1);
        r.book_msgs = book_msg_count(h->builder.counts);
        r.state = state_of(h->builder);
        r.lat = std::move(h->all);
        r.lat_by_type = std::move(h->by_type);
        return r;
    }
    throw std::runtime_error("unknown mode: " + o.mode);
}

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------

struct Summary {
    std::vector<PassResult> runs;
    std::vector<double> resident, load;
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

void append_line(const std::string& path, const std::string& header, const std::string& line) {
    if (path.empty()) return;
    const bool fresh = !std::filesystem::exists(path) || std::filesystem::file_size(path) == 0;
    std::ofstream f(path, std::ios::app);
    if (fresh) f << header << '\n';
    f << line << '\n';
}

std::string fmt(const char* f, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}

std::string source_name(const Options& o) {
    if (is_gz(o.input)) return "gz_stream";
    const std::string base = o.read_io ? "read" : "mmap";
    return o.prefix_bytes ? base + "_prefix" : base;
}

template <typename BookType>
Summary run_all(const Options& o) {
    std::bitset<65536> mask;
    if (o.mode == "subset") {
        if (!o.tickers.empty()) {
            std::size_t matched = 0;
            mask = resolve_tickers(o.input, split(o.tickers), matched);
            std::printf("subset: %zu of %zu tickers resolved via stock directory\n", matched,
                        split(o.tickers).size());
        }
        for (const auto& l : split(o.locates)) mask.set(static_cast<std::size_t>(std::stoul(l)));
        if (mask.none()) throw std::runtime_error("subset mode: no locates selected");
    }

    const bool mmap_input = !is_gz(o.input);
    Summary s;
    for (int i = 0; i < o.warmup + o.runs; ++i) {
        const bool measured = i >= o.warmup;
        const double res = mmap_input ? resident_fraction(o.input, o.prefix_bytes) : -1.0;
        const double load = load_avg_1m();
        PassResult r = run_pass<BookType>(o, mask);
        const double mps = r.frames ? static_cast<double>(r.frames) / r.elapsed_s : 0.0;
        std::printf("[%s %s %s] %s %d: %.3f s  frames=%zu  %.2fM msgs/s  %.2f ns/msg  "
                    "%.2f GB/s  resident=%.0f%%  load=%.2f  check=%llu\n",
                    o.mode.c_str(), source_name(o).c_str(), o.book.c_str(),
                    measured ? "run" : "warmup", measured ? i - o.warmup + 1 : i + 1, r.elapsed_s,
                    r.frames, mps / 1e6, r.frames ? 1e9 / mps : 0.0,
                    static_cast<double>(r.bytes) / r.elapsed_s / 1e9, res * 100.0, load,
                    static_cast<unsigned long long>(r.checksum));
        std::fflush(stdout);
        if (!measured) continue;
        append_line(o.csv,
                    "label,mode,source,book,run,frames,bytes,elapsed_s,msgs_per_s,ns_per_msg,"
                    "book_msgs,books,open_orders,unknown_refs,resident_frac_before,loadavg_1m,"
                    "lat_p50_ns,lat_p99_ns,lat_p999_ns,lat_max_ns",
                    o.label + ',' + o.mode + ',' + source_name(o) + ',' + o.book + ',' +
                        std::to_string(i - o.warmup + 1) + ',' + std::to_string(r.frames) + ',' +
                        std::to_string(r.bytes) + ',' + fmt("%.4f", r.elapsed_s) + ',' +
                        fmt("%.0f", mps) + ',' + fmt("%.3f", r.frames ? 1e9 / mps : 0.0) + ',' +
                        std::to_string(r.book_msgs) + ',' + std::to_string(r.state.books) + ',' +
                        std::to_string(r.state.open_orders) + ',' +
                        std::to_string(r.state.unknown_refs) + ',' + fmt("%.3f", res) + ',' +
                        fmt("%.2f", load) + ',' + std::to_string(r.lat.pct(0.50)) + ',' +
                        std::to_string(r.lat.pct(0.99)) + ',' + std::to_string(r.lat.pct(0.999)) +
                        ',' + std::to_string(r.lat.max_ns));
        s.resident.push_back(res);
        s.load.push_back(load);
        s.runs.push_back(std::move(r));
    }

    // Every measured run must have seen the same input and built the same
    // final books; anything else means the benchmark measured something
    // other than what it claims.
    for (const auto& r : s.runs)
        if (r.frames != s.runs[0].frames || !(r.state == s.runs[0].state))
            throw std::runtime_error("runs disagree on frame count or final book state");

    std::vector<double> el, mps;
    for (const auto& r : s.runs) {
        el.push_back(r.elapsed_s);
        mps.push_back(r.frames ? static_cast<double>(r.frames) / r.elapsed_s : 0.0);
    }
    const double med = median(mps);
    const double lo = *std::min_element(mps.begin(), mps.end());
    const double hi = *std::max_element(mps.begin(), mps.end());
    const PassResult& r0 = s.runs[0];
    std::printf("SUMMARY %s: frames=%zu bytes=%zu median %.3f s [%.3f-%.3f]  %.2fM msgs/s "
                "[%.2f-%.2f]  %.2f ns/msg  book_msgs=%llu books=%zu open_orders=%zu "
                "levels=%zu/%zu unknown_refs=%llu max_rss=%ld MB\n",
                o.label.c_str(), r0.frames, r0.bytes, median(el),
                *std::min_element(el.begin(), el.end()), *std::max_element(el.begin(), el.end()),
                med / 1e6, lo / 1e6, hi / 1e6, med > 0 ? 1e9 / med : 0.0,
                static_cast<unsigned long long>(r0.book_msgs), r0.state.books,
                r0.state.open_orders, r0.state.bid_levels, r0.state.ask_levels,
                static_cast<unsigned long long>(r0.state.unknown_refs), max_rss_mb());

    std::vector<double> p50s, p99s, p999s;
    if (o.mode == "latency") {
        LatencyHist lat;
        std::array<LatencyHist, 6> by_type;
        for (const auto& r : s.runs) {
            lat.merge(r.lat);
            for (std::size_t t = 0; t < 6; ++t) by_type[t].merge(r.lat_by_type[t]);
            p50s.push_back(static_cast<double>(r.lat.pct(0.50)));
            p99s.push_back(static_cast<double>(r.lat.pct(0.99)));
            p999s.push_back(static_cast<double>(r.lat.pct(0.999)));
        }
        const LatencyHist ovh = clock_overhead(2'000'000);
        std::printf("latency (book update only, all runs pooled, n=%llu): p50=%llu p99=%llu "
                    "p99.9=%llu max=%llu ns; clock-read pair overhead p50=%llu p99=%llu ns\n",
                    static_cast<unsigned long long>(lat.n),
                    static_cast<unsigned long long>(lat.pct(0.5)),
                    static_cast<unsigned long long>(lat.pct(0.99)),
                    static_cast<unsigned long long>(lat.pct(0.999)),
                    static_cast<unsigned long long>(lat.max_ns),
                    static_cast<unsigned long long>(ovh.pct(0.5)),
                    static_cast<unsigned long long>(ovh.pct(0.99)));
        const std::string hdr = "label,scope,count,p50_ns,p99_ns,p999_ns,max_ns";
        auto row = [&](const std::string& scope, const LatencyHist& h) {
            append_line(o.latency_csv, hdr,
                        o.label + ',' + scope + ',' + std::to_string(h.n) + ',' +
                            std::to_string(h.pct(0.5)) + ',' + std::to_string(h.pct(0.99)) + ',' +
                            std::to_string(h.pct(0.999)) + ',' + std::to_string(h.max_ns));
        };
        row("all", lat);
        for (std::size_t t = 0; t < 6; ++t) row(kTypeNames[t], by_type[t]);
        row("clock_read_pair_overhead", ovh);
    }

    append_line(o.summary_csv,
                "label,mode,source,book,runs,warmup,frames,bytes,median_elapsed_s,"
                "median_msgs_per_s,min_msgs_per_s,max_msgs_per_s,median_ns_per_msg,book_msgs,"
                "books,open_orders,unknown_refs,median_resident_frac_before,median_loadavg_1m,"
                "median_gb_per_s,max_rss_mb,lat_p50_ns_median,lat_p99_ns_median,lat_p999_ns_median",
                o.label + ',' + o.mode + ',' + source_name(o) + ',' + o.book + ',' +
                    std::to_string(o.runs) + ',' + std::to_string(o.warmup) + ',' +
                    std::to_string(r0.frames) + ',' + std::to_string(r0.bytes) + ',' +
                    fmt("%.4f", median(el)) + ',' + fmt("%.0f", med) + ',' + fmt("%.0f", lo) +
                    ',' + fmt("%.0f", hi) + ',' + fmt("%.3f", med > 0 ? 1e9 / med : 0.0) + ',' +
                    std::to_string(r0.book_msgs) + ',' + std::to_string(r0.state.books) + ',' +
                    std::to_string(r0.state.open_orders) + ',' +
                    std::to_string(r0.state.unknown_refs) + ',' +
                    fmt("%.3f", median(s.resident)) + ',' + fmt("%.2f", median(s.load)) + ',' +
                    fmt("%.3f", static_cast<double>(r0.bytes) / median(el) / 1e9) + ',' +
                    std::to_string(max_rss_mb()) + ',' +
                    (p50s.empty() ? "" : fmt("%.0f", median(p50s))) + ',' +
                    (p99s.empty() ? "" : fmt("%.0f", median(p99s))) + ',' +
                    (p999s.empty() ? "" : fmt("%.0f", median(p999s))));
    return s;
}

Summary run_options(const Options& o) {
    if (o.book == "ladder") return run_all<book::LadderBook>(o);
    if (o.book == "map") return run_all<book::OrderBook>(o);
    usage();
}

// ---------------------------------------------------------------------------
// --selftest: small, CI-safe smoke run of every mode on both input paths
// ---------------------------------------------------------------------------

int selftest() {
    const std::vector<std::uint8_t> raw = bench::generate_synthetic_session();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("bench_e2e_selftest_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const std::string raw_path = (dir / "session.itch").string();
    const std::string gz_path = (dir / "session.itch.gz").string();
    {
        std::ofstream f(raw_path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }
    {
        gzFile g = ::gzopen(gz_path.c_str(), "wb1");
        if (g == nullptr || ::gzwrite(g, raw.data(), static_cast<unsigned>(raw.size())) !=
                                static_cast<int>(raw.size()))
            throw std::runtime_error("selftest: gzwrite failed");
        ::gzclose(g);
    }

    int failures = 0;
    auto check = [&](bool ok, const std::string& what) {
        if (!ok) {
            std::fprintf(stderr, "SELFTEST FAIL: %s\n", what.c_str());
            ++failures;
        }
    };

    BookState expect_state;
    bool have_state = false;
    for (const std::string& input : {raw_path, gz_path}) {
        for (const std::string mode : {"book", "decode", "subset", "pipeline", "latency"}) {
            Options o;
            o.input = input;
            o.mode = mode;
            o.runs = 1;
            o.warmup = 0;
            o.locates = "0,1,2";  // synthetic session uses locates 0..8, no 'R' messages
            o.label = "selftest_" + mode;
            const Summary s = run_options(o);
            const PassResult& r = s.runs.at(0);
            check(r.frames == bench::kTotalMessages, mode + " frame count");
            if (mode == "book") {
                if (!have_state) {
                    expect_state = r.state;
                    have_state = true;
                }
                check(r.state == expect_state, "book state differs between mmap and gz");
                check(r.state.books > 0, "book mode built no books");
            }
            if (mode == "pipeline" || mode == "latency")
                check(r.state == expect_state, mode + " book state != single-threaded book");
            if (mode == "decode") check(r.book_msgs > 0 && r.checksum != 0, "decode sink empty");
            if (mode == "subset")
                check(r.state.books == 3 && r.book_msgs > 0, "subset should build exactly 3 books");
        }
    }
    for (const std::string mode : {"book", "decode", "touch"}) {
        Options o;
        o.input = raw_path;
        o.mode = mode;
        o.read_io = true;
        o.runs = 1;
        o.warmup = 0;
        o.label = "selftest_read_" + mode;
        const Summary s = run_options(o);
        const PassResult& r = s.runs.at(0);
        if (mode != "touch") check(r.frames == bench::kTotalMessages, "read_io " + mode + " frames");
        if (mode == "book") check(r.state == expect_state, "read_io book state != mmap book state");
    }
    {
        Options o;
        o.input = raw_path;
        o.mode = "touch";
        o.runs = 1;
        o.warmup = 0;
        run_options(o);
    }
    std::filesystem::remove_all(dir);
    std::printf("selftest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Options o = parse_args(argc, argv);
        if (o.selftest) return selftest();
        run_options(o);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "bench_e2e: %s\n", e.what());
        return 1;
    }
}
