#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "book/ladder_book.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "pipeline/dispatch_to_book.hpp"
#include "pipeline/threaded_replay.hpp"
#include "synthetic_session.hpp"

// Differential test: the production two-thread pipeline
// (pipeline::run_pipeline: parser thread -> SpscRing -> book thread) must
// leave every book in EXACTLY the state the single-threaded replay does, on
// the same input. Unlike tests/test_replay_threaded.cpp (9 hand-written
// messages, a test-local copy of the consumer loop), this drives the real
// run_pipeline/QueueProducer/consume code on tens of thousands of messages
// from the benchmark's own generator — adds, executes, cancels, deletes and
// replaces across 9 symbols, all referencing live orders — through rings
// small enough that the producer hits "full" constantly. Any lost,
// duplicated or reordered message changes some book's open-order count,
// level count or best bid/ask, and is caught here; run under TSan (CI's
// sanitize (thread) job runs [concurrency]) it also checks the handoff is
// data-race free.
namespace {

// Small enough to run in seconds under TSan and the -O0 coverage build;
// large enough to wrap a 4-slot ring ~12,000 times.
constexpr std::size_t kMessages = 50'000;

template <typename BookType>
void check_identical(const pipeline::BookBuilder<BookType>& single,
                     const pipeline::BookBuilder<BookType>& piped) {
    for (int t = 0; t < 256; ++t)
        REQUIRE(single.counts[static_cast<std::size_t>(t)] ==
                piped.counts[static_cast<std::size_t>(t)]);
    REQUIRE(single.unknown_refs == piped.unknown_refs);
    REQUIRE(single.books.book_count() == piped.books.book_count());

    single.books.for_each([&](std::uint16_t locate, const BookType& a) {
        INFO("locate " << locate);
        const BookType* bp = piped.books.find(locate);
        REQUIRE(bp != nullptr);
        const BookType& b = *bp;
        CHECK(a.open_orders() == b.open_orders());
        CHECK(a.bid_levels() == b.bid_levels());
        CHECK(a.ask_levels() == b.ask_levels());
        REQUIRE(a.best_bid().has_value() == b.best_bid().has_value());
        if (a.best_bid()) {
            CHECK(a.best_bid()->price == b.best_bid()->price);
            CHECK(a.best_bid()->shares == b.best_bid()->shares);
        }
        REQUIRE(a.best_ask().has_value() == b.best_ask().has_value());
        if (a.best_ask()) {
            CHECK(a.best_ask()->price == b.best_ask()->price);
            CHECK(a.best_ask()->shares == b.best_ask()->shares);
        }
    });
}

template <std::size_t Cap, typename BookType>
void run_differential(const std::vector<std::uint8_t>& buf,
                      const pipeline::BookBuilder<BookType>& single, std::size_t frames) {
    auto stats = pipeline::run_pipeline<Cap, BookType>(
        [&](pipeline::QueueProducer<Cap>& p) { itch::parse_stream(buf.data(), buf.size(), p); });
    CHECK(stats.frames == frames);
    CHECK(stats.max_occupancy <= Cap);
    check_identical(single, stats.builder);
}

// Plain TEST_CASEs over a function template rather than TEMPLATE_TEST_CASE:
// gcov attributes TEMPLATE_TEST_CASE's per-type registration functions to
// inconsistent source lines, which makes CI's lcov capture (coverage job)
// fail with an "inconsistent end line" error.
template <typename BookType>
void check_pipeline_matches_single_threaded() {
    const std::vector<std::uint8_t> buf = bench::generate_synthetic_session(kMessages);

    pipeline::BookBuilder<BookType> single;
    const std::size_t frames = itch::parse_stream(buf.data(), buf.size(), single);
    REQUIRE(frames == kMessages);
    // Sanity: the session really exercises the book and every non-add
    // references a live order.
    REQUIRE(single.unknown_refs == 0);
    REQUIRE(single.counts[static_cast<unsigned char>('U')] > 0);

    run_differential<4>(buf, single, frames);     // constant backpressure
    run_differential<64>(buf, single, frames);
    run_differential<4096>(buf, single, frames);  // production-like, rarely full
}

}  // namespace

TEST_CASE("pipelined LadderBook ends identical to single-threaded (generated session)",
          "[concurrency][pipeline]") {
    check_pipeline_matches_single_threaded<book::LadderBook>();
}

TEST_CASE("pipelined OrderBook ends identical to single-threaded (generated session)",
          "[concurrency][pipeline]") {
    check_pipeline_matches_single_threaded<book::OrderBook>();
}
