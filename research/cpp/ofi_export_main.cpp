// ofi_export: replay one ITCH 5.0 day file and write a top-5 book snapshot
// stream per pre-registered symbol, for research/ofi (Python) to turn into
// order-flow-imbalance features. See topk_exporter.hpp for the record format.
//
//   ofi_export <day.NASDAQ_ITCH50[.gz]> <out_dir> SYM [SYM...]
//   ofi_export --selftest      (no data file needed; run by ctest)
//
// Memory: books are built only for the listed symbols and the input is
// streamed (gzip) or mmapped, so peak RSS is a few hundred MB even for a
// full 268M-frame day -- safe on an 8 GB laptop.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

#include "io/gzip_source.hpp"
#include "io/mmap_source.hpp"
#include "itch/encode.hpp"
#include "itch/parser.hpp"
#include "topk_exporter.hpp"

namespace {

using research::TopKRecord;

struct FileSink {
    std::vector<std::FILE*> files;
    void operator()(std::size_t s, const TopKRecord& r) {
        if (std::fwrite(&r, sizeof r, 1, files[s]) != 1) throw std::runtime_error("short write");
    }
};

bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

int run(const std::string& in, const std::string& out_dir, const std::vector<std::string>& syms) {
    FileSink sink;
    std::vector<std::vector<char>> bufs(syms.size(), std::vector<char>(1 << 20));
    for (std::size_t i = 0; i < syms.size(); ++i) {
        const std::string path = out_dir + "/" + syms[i] + ".bin";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) throw std::runtime_error("cannot open " + path);
        std::setvbuf(f, bufs[i].data(), _IOFBF, bufs[i].size());
        sink.files.push_back(f);
    }
    research::TopKExporter<FileSink> ex(syms, sink);
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t frames = 0;
    if (ends_with(in, ".gz")) {
        io::GzipSource src(in);
        frames = src.run(ex);
    } else {
        io::MmapSource src(in);
        frames = itch::parse_stream(src.data(), src.size(), ex);
    }
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    for (std::FILE* f : sink.files) std::fclose(f);

    const std::string mpath = out_dir + "/manifest.json";
    std::FILE* m = std::fopen(mpath.c_str(), "w");
    if (m == nullptr) throw std::runtime_error("cannot open " + mpath);
    std::fprintf(m, "{\n  \"source\": \"%s\",\n  \"frames\": %zu,\n  \"elapsed_s\": %.1f,\n"
                    "  \"levels\": %zu,\n  \"record_bytes\": %zu,\n  \"symbols\": [\n",
                 in.substr(in.find_last_of('/') + 1).c_str(), frames, secs, research::kLevels,
                 sizeof(TopKRecord));
    for (std::size_t i = 0; i < syms.size(); ++i) {
        std::fprintf(m,
                     "    {\"symbol\": \"%s\", \"messages\": %llu, \"rows\": %llu, "
                     "\"unknown_refs\": %llu}%s\n",
                     syms[i].c_str(), static_cast<unsigned long long>(ex.messages(i)),
                     static_cast<unsigned long long>(ex.rows(i)),
                     static_cast<unsigned long long>(ex.unknown_refs(i)),
                     i + 1 < syms.size() ? "," : "");
        std::printf("%-6s messages %10llu  rows %10llu  unknown_refs %llu\n", syms[i].c_str(),
                    static_cast<unsigned long long>(ex.messages(i)),
                    static_cast<unsigned long long>(ex.rows(i)),
                    static_cast<unsigned long long>(ex.unknown_refs(i)));
    }
    std::fprintf(m, "  ]\n}\n");
    std::fclose(m);
    std::printf("frames %zu in %.1f s\n", frames, secs);
    return 0;
}

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "selftest FAILED at line %d: %s\n", __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

// Hand-built 2-symbol stream: checks symbol filtering, top-K ordering,
// change-only emission, and the aggressor sign of executions.
int selftest() {
    using namespace itch::encode;
    const auto buf = stream({
        add_order(7, 100, 1, itch::Side::Buy, 100, "AAA", 100000),   // bid 10.00 x100
        add_order(9, 110, 2, itch::Side::Buy, 500, "ZZZ", 200000),   // untracked symbol
        add_order(7, 120, 3, itch::Side::Sell, 200, "AAA", 100100),  // ask 10.01 x200
        add_order(7, 130, 4, itch::Side::Buy, 50, "AAA", 99900),     // bid L2 9.99 x50
        executed(7, 140, 3, 60, 1),                                  // buyer lifts 60 of ask
        executed(7, 150, 1, 100, 2),                                 // seller hits whole bid L1
        cancel(7, 160, 99, 10),                                      // unknown ref: no row
    });
    std::vector<std::pair<std::size_t, TopKRecord>> rows;
    auto sink = [&](std::size_t s, const TopKRecord& r) { rows.emplace_back(s, r); };
    research::TopKExporter<decltype(sink)> ex({"AAA"}, sink);
    itch::parse_stream(buf.data(), buf.size(), ex);

    CHECK(rows.size() == 5);
    CHECK(rows[0].second.bid_px[0] == 100000 && rows[0].second.bid_sz[0] == 100);
    CHECK(rows[1].second.ask_px[0] == 100100 && rows[1].second.ask_sz[0] == 200);
    CHECK(rows[2].second.bid_px[1] == 99900 && rows[2].second.bid_sz[1] == 50);
    CHECK(rows[3].second.ts_ns == 140 && rows[3].second.ask_sz[0] == 140);
    CHECK(rows[3].second.signed_exec == 60 && rows[3].second.msg_type == 'E');
    CHECK(rows[4].second.signed_exec == -100);
    CHECK(rows[4].second.bid_px[0] == 99900 && rows[4].second.bid_sz[0] == 50);
    CHECK(rows[4].second.bid_px[1] == 0);
    CHECK(ex.unknown_refs(0) == 1);
    CHECK(ex.messages(0) == 6);
    std::printf("ofi_export selftest OK (%zu rows)\n", rows.size());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--selftest") return selftest();
        if (argc < 4) {
            std::fprintf(stderr, "usage: %s <day.NASDAQ_ITCH50[.gz]> <out_dir> SYM [SYM...]\n"
                                 "       %s --selftest\n", argv[0], argv[0]);
            return 2;
        }
        std::vector<std::string> syms(argv + 3, argv + argc);
        return run(argv[1], argv[2], syms);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
