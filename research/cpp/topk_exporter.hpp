#pragma once
// Top-K book snapshot exporter for the OFI research module (research/).
//
// Replays an ITCH stream, builds an OrderBook ONLY for a pre-registered set
// of symbols (everything else is dropped at the first byte we can identify
// it by), and after every message that touches a tracked book emits one
// fixed-size record -- but only if the top-K state (prices and sizes of the
// best K levels on each side) actually changed. Unchanged events contribute
// exactly zero to order-flow imbalance at levels 1..K, so dropping them is
// lossless for every feature research/ofi computes.
//
// Why OrderBook and not the production-default LadderBook: this is offline
// analysis, not the hot path. std::map ladders make the top-K walk trivial
// and have no price-window/tick-grid acceptance rules that could silently
// drop a real level (see docs/devlog-orderbook-vs-ladderbook.md).
//
// Record layout (little-endian, 96 bytes, mirrored by research/ofi/io.py):
//   int64  ts_ns              ns since midnight (ITCH 48-bit timestamp)
//   uint32 bid_px[K]          ITCH price units (1/10000 $); 0 = empty level
//   uint32 bid_sz[K]          shares (saturated at 2^32-1)
//   uint32 ask_px[K]
//   uint32 ask_sz[K]
//   int32  signed_exec        +shares if a resting SELL was executed (buyer-
//                             initiated trade), -shares if a resting BUY was
//                             executed; 0 for non-execution events
//   char   msg_type           ITCH type of the event that produced the row
//   char   pad[3]
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "book/order_book.hpp"
#include "itch/messages.hpp"

namespace research {

inline constexpr std::size_t kLevels = 5;

#pragma pack(push, 1)
struct TopKRecord {
    std::int64_t ts_ns;
    std::uint32_t bid_px[kLevels];
    std::uint32_t bid_sz[kLevels];
    std::uint32_t ask_px[kLevels];
    std::uint32_t ask_sz[kLevels];
    std::int32_t signed_exec;
    char msg_type;
    char pad[3];
};
#pragma pack(pop)
static_assert(sizeof(TopKRecord) == 96, "record layout is part of the file format");

// Book state that decides whether a row is emitted (everything but ts/type/exec).
inline bool same_book(const TopKRecord& a, const TopKRecord& b) {
    return std::memcmp(a.bid_px, b.bid_px, sizeof a.bid_px) == 0 &&
           std::memcmp(a.bid_sz, b.bid_sz, sizeof a.bid_sz) == 0 &&
           std::memcmp(a.ask_px, b.ask_px, sizeof a.ask_px) == 0 &&
           std::memcmp(a.ask_sz, b.ask_sz, sizeof a.ask_sz) == 0;
}

// Sink receives (symbol index, record). Templated so the selftest can
// collect rows in memory while the real binary streams them to files.
template <typename Sink>
class TopKExporter {
public:
    TopKExporter(std::vector<std::string> symbols, Sink& sink)
        : symbols_(std::move(symbols)), sink_(sink), books_(symbols_.size()),
          last_(symbols_.size()), rows_(symbols_.size(), 0), msgs_(symbols_.size(), 0),
          unknown_refs_(symbols_.size(), 0) {
        slot_.fill(kUnseen);
    }

    void on_add(const itch::AddOrder& m) {
        const int s = classify(m.hdr.locate, m.stock);
        if (s < 0) return;
        if (!books_[s].add(m.ref, m.side, m.shares, m.price)) ++unknown_refs_[s];
        emit(s, m.hdr.timestamp, 'A', 0);
    }
    void on_execute(const itch::OrderExecuted& m) {
        exec(m.hdr, m.ref, m.shares, 'E');
    }
    void on_execute_price(const itch::OrderExecutedPrice& m) {
        exec(m.hdr, m.ref, m.shares, 'C');
    }
    void on_cancel(const itch::OrderCancel& m) {
        const int s = tracked(m.hdr.locate);
        if (s < 0) return;
        if (!books_[s].cancel(m.ref, m.canceled)) ++unknown_refs_[s];
        emit(s, m.hdr.timestamp, 'X', 0);
    }
    void on_delete(const itch::OrderDelete& m) {
        const int s = tracked(m.hdr.locate);
        if (s < 0) return;
        if (!books_[s].remove(m.ref)) ++unknown_refs_[s];
        emit(s, m.hdr.timestamp, 'D', 0);
    }
    void on_replace(const itch::OrderReplace& m) {
        const int s = tracked(m.hdr.locate);
        if (s < 0) return;
        if (!books_[s].replace(m.orig_ref, m.new_ref, m.shares, m.price)) ++unknown_refs_[s];
        emit(s, m.hdr.timestamp, 'U', 0);
    }
    void on_other(char, std::size_t) {}

    const std::vector<std::string>& symbols() const { return symbols_; }
    std::uint64_t rows(std::size_t s) const { return rows_[s]; }
    std::uint64_t messages(std::size_t s) const { return msgs_[s]; }
    std::uint64_t unknown_refs(std::size_t s) const { return unknown_refs_[s]; }
    const book::OrderBook& book(std::size_t s) const { return books_[s]; }

private:
    static constexpr std::int16_t kUnseen = -1;
    static constexpr std::int16_t kIgnored = -2;

    // First add for a locate decides whether we track it; the locate code is
    // stable for the whole day, so every later message is a single array load.
    int classify(std::uint16_t locate, const char* stock) {
        std::int16_t& v = slot_[locate];
        if (v == kUnseen) {
            v = kIgnored;
            for (std::size_t i = 0; i < symbols_.size(); ++i)
                if (symbols_[i] == stock) v = static_cast<std::int16_t>(i);
        }
        return v;
    }
    int tracked(std::uint16_t locate) const {
        const std::int16_t v = slot_[locate];
        return v >= 0 ? v : -1;
    }

    void exec(const itch::Header& h, std::uint64_t ref, std::uint32_t shares, char type) {
        const int s = tracked(h.locate);
        if (s < 0) return;
        // Aggressor side = opposite of the resting order's side. OrderBook
        // doesn't expose an order's side by ref, so diff the top-K before and
        // after: whichever side lost displayed shares held the resting order.
        // (Executions hit the inside, so they are always within the top K.)
        const TopKRecord before = snapshot(s, 0, type, 0);
        if (!books_[s].execute(ref, shares)) ++unknown_refs_[s];
        const TopKRecord after = snapshot(s, 0, type, 0);
        std::int64_t bid_before = 0, bid_after = 0, ask_before = 0, ask_after = 0;
        for (std::size_t i = 0; i < kLevels; ++i) {
            bid_before += before.bid_sz[i];
            bid_after += after.bid_sz[i];
            ask_before += before.ask_sz[i];
            ask_after += after.ask_sz[i];
        }
        std::int32_t signed_exec = 0;
        const auto clamp = [](std::int64_t x) {
            return static_cast<std::int32_t>(std::min<std::int64_t>(x, std::numeric_limits<std::int32_t>::max()));
        };
        if (ask_after < ask_before || after.ask_px[0] != before.ask_px[0])
            signed_exec = clamp(shares);   // resting sell hit by a buyer
        else if (bid_after < bid_before || after.bid_px[0] != before.bid_px[0])
            signed_exec = -clamp(shares);  // resting buy hit by a seller
        emit(s, h.timestamp, type, signed_exec);
    }

    TopKRecord snapshot(int s, std::uint64_t ts, char type, std::int32_t signed_exec) const {
        TopKRecord r{};
        r.ts_ns = static_cast<std::int64_t>(ts);
        r.signed_exec = signed_exec;
        r.msg_type = type;
        const auto sat = [](std::uint64_t x) {
            return static_cast<std::uint32_t>(std::min<std::uint64_t>(x, std::numeric_limits<std::uint32_t>::max()));
        };
        std::size_t i = 0;
        books_[s].for_each_level(itch::Side::Buy, kLevels, [&](std::uint32_t px, const book::Level& l) {
            r.bid_px[i] = px;
            r.bid_sz[i] = sat(l.shares);
            ++i;
        });
        i = 0;
        books_[s].for_each_level(itch::Side::Sell, kLevels, [&](std::uint32_t px, const book::Level& l) {
            r.ask_px[i] = px;
            r.ask_sz[i] = sat(l.shares);
            ++i;
        });
        return r;
    }

    void emit(int s, std::uint64_t ts, char type, std::int32_t signed_exec) {
        ++msgs_[s];
        const TopKRecord r = snapshot(s, ts, type, signed_exec);
        // Executions are always emitted when they changed the book, which
        // they do by construction; the same_book check only suppresses
        // events deeper than level K (or rejected mutations).
        if (last_[s] && same_book(*last_[s], r)) return;
        last_[s] = r;
        ++rows_[s];
        sink_(static_cast<std::size_t>(s), r);
    }

    std::vector<std::string> symbols_;
    Sink& sink_;
    std::vector<book::OrderBook> books_;
    std::vector<std::optional<TopKRecord>> last_;
    std::vector<std::uint64_t> rows_, msgs_, unknown_refs_;
    std::array<std::int16_t, 65536> slot_{};
};

}  // namespace research
