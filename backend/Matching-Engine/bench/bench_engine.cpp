// Throughput of the matching engine on a fixed, seeded order stream.
//
// What it measures: Book::addLimitOrder / cancelLimitOrder / marketOrder on a
// stream generated before the clock starts, closed loop, one thread. Each
// round builds a fresh Book and replays the same stream, so every round does
// identical work, and the trade digest proves it.
//
// What it does not measure: the Go/CGO layer, the network, or latency under
// load. This is the C++ core on its own.
//
// Before any timing, one untimed pass replays the stream with checks after
// every operation: the book must never be crossed (best bid < best ask), and
// the pass records how much matching the stream actually caused. A number
// with no fill count beside it says nothing about a matching engine.
//
// Usage:
//   matching_engine_bench [--orders N] [--rounds R] [--seed S]
//                         [--aggressive P1,P2,...] [--cancel P]
//   taskset -c 3 ./matching_engine_bench        (Linux, pin to one core)

#include "Book.hpp"
#include "Limit.hpp"

#include <sys/utsname.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace {

enum class Kind : std::uint8_t { Add, Cancel, Market };

struct Op {
    Kind kind;
    bool buy;
    int id;
    int shares;
    int price;
};

// splitmix64: fixed, portable, and identical on every platform and standard
// library, unlike the distributions in <random>.
struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    int below(int n) { return static_cast<int>(next() % static_cast<std::uint64_t>(n)); }
};

constexpr int kMid = 10000;      // price in ticks
constexpr int kPassiveDepth = 50;  // passive orders rest 1..50 ticks from mid
constexpr int kCrossDepth = 5;     // aggressive limits cross by 1..5 ticks
constexpr int kCancelWindow = 4096;  // cancels pick among the last 4096 adds

// The stream: `aggressive_pct` of new orders cross the spread (four in five
// as marketable limits, one in five as market orders), the rest rest on
// their own side. `cancel_pct` of all operations cancel a recent add, which
// may already have filled; that is a real cost too (a hash miss).
std::vector<Op> make_stream(int n, int aggressive_pct, int cancel_pct, std::uint64_t seed) {
    Rng rng{seed};
    std::vector<Op> ops;
    ops.reserve(static_cast<std::size_t>(n));
    std::vector<int> recent;
    recent.reserve(kCancelWindow);
    int next_id = 1;
    for (int i = 0; i < n; ++i) {
        if (!recent.empty() && rng.below(100) < cancel_pct) {
            const int victim = recent[static_cast<std::size_t>(rng.below(static_cast<int>(recent.size())))];
            ops.push_back({Kind::Cancel, false, victim, 0, 0});
            continue;
        }
        const bool buy = (rng.next() & 1) != 0;
        const int shares = 1 + rng.below(100);
        const int id = next_id++;
        if (rng.below(100) < aggressive_pct) {
            if (rng.below(5) == 0) {
                ops.push_back({Kind::Market, buy, id, shares, 0});
                continue;
            }
            const int k = 1 + rng.below(kCrossDepth);
            ops.push_back({Kind::Add, buy, id, shares, buy ? kMid + k : kMid - k});
        } else {
            const int k = 1 + rng.below(kPassiveDepth);
            ops.push_back({Kind::Add, buy, id, shares, buy ? kMid - k : kMid + k});
        }
        if (recent.size() < kCancelWindow) {
            recent.push_back(id);
        } else {
            recent[static_cast<std::size_t>(rng.below(kCancelWindow))] = id;
        }
    }
    return ops;
}

struct Work {
    std::uint64_t fills = 0;
    std::uint64_t filled_shares = 0;
    std::uint64_t digest = 0x84222325cbf29ce4ULL;
};

inline void mix(std::uint64_t& h, std::uint64_t v) {
    h ^= v;
    h *= 0x100000001b3ULL;
}

inline void apply(Book& book, const Op& op, Work& w) {
    switch (op.kind) {
        case Kind::Add:
            book.addLimitOrder(op.id, op.buy, op.shares, op.price);
            break;
        case Kind::Cancel:
            book.cancelLimitOrder(op.id);
            return;  // cancel does not touch lastTrades
        case Kind::Market:
            book.marketOrder(op.id, op.buy, op.shares);
            break;
    }
    for (const TradeInfo& t : book.lastTrades) {
        ++w.fills;
        w.filled_shares += static_cast<std::uint64_t>(t.qty);
        mix(w.digest, static_cast<std::uint64_t>(t.price) << 32 | static_cast<std::uint32_t>(t.qty));
        mix(w.digest, static_cast<std::uint64_t>(t.makerOrderId) << 32 |
                          static_cast<std::uint32_t>(t.takerOrderId));
    }
}

struct Checked {
    Work work;
    std::uint64_t adds = 0, cancels = 0, cancels_hit = 0, markets = 0;
    std::uint64_t resting_at_end = 0;
    bool crossed = false;
    std::size_t crossed_at = 0;
};

// Untimed: same replay, with an invariant check after every operation.
Checked check(const std::vector<Op>& ops) {
    Checked c;
    auto book = std::make_unique<Book>();
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const Op& op = ops[i];
        if (op.kind == Kind::Cancel) {
            ++c.cancels;
            if (book->searchOrderMap(op.id) != nullptr) ++c.cancels_hit;
        } else if (op.kind == Kind::Add) {
            ++c.adds;
        } else {
            ++c.markets;
        }
        apply(*book, op, c.work);
        const Limit* bid = book->getHighestBuy();
        const Limit* ask = book->getLowestSell();
        if (!c.crossed && bid != nullptr && ask != nullptr &&
            bid->getLimitPrice() >= ask->getLimitPrice()) {
            c.crossed = true;
            c.crossed_at = i;
        }
    }
    for (const Op& op : ops) {
        if (op.kind == Kind::Add && book->searchOrderMap(op.id) != nullptr) ++c.resting_at_end;
    }
    return c;
}

struct Round {
    double seconds;
    Work work;
};

Round timed_round(const std::vector<Op>& ops) {
    auto book = std::make_unique<Book>();  // construction is not timed
    Work w;
    const auto t0 = std::chrono::steady_clock::now();
    for (const Op& op : ops) apply(*book, op, w);
    const auto t1 = std::chrono::steady_clock::now();
    return {std::chrono::duration<double>(t1 - t0).count(), w};  // destruction is not timed
}

std::string machine() {
    std::string cpu = "unknown cpu";
#if defined(__APPLE__)
    char buf[256] = {};
    std::size_t len = sizeof buf;
    if (::sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0) cpu = buf;
#elif defined(__linux__)
    if (std::FILE* f = std::fopen("/proc/cpuinfo", "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f) != nullptr) {
            if (std::strncmp(line, "model name", 10) == 0) {
                if (const char* c = std::strchr(line, ':')) {
                    cpu = c + 2;
                    while (!cpu.empty() && (cpu.back() == '\n' || cpu.back() == ' ')) cpu.pop_back();
                }
                break;
            }
        }
        std::fclose(f);
    }
#endif
    struct utsname u {};
    const std::string os = ::uname(&u) == 0 ? std::string(u.sysname) + " " + u.release + " " + u.machine
                                            : "unknown os";
    return cpu + ", " + os;
}

std::string commas(std::uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

std::vector<int> parse_list(const char* s) {
    std::vector<int> out;
    for (const char* p = s; *p != '\0';) {
        out.push_back(std::atoi(p));
        const char* comma = std::strchr(p, ',');
        if (comma == nullptr) break;
        p = comma + 1;
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    int orders = 1'000'000;
    int rounds = 7;
    int cancel_pct = 30;
    std::uint64_t seed = 42;
    std::vector<int> aggressive = {0, 5, 25, 60};
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--orders" && i + 1 < argc) orders = std::atoi(argv[++i]);
        else if (a == "--rounds" && i + 1 < argc) rounds = std::atoi(argv[++i]);
        else if (a == "--cancel" && i + 1 < argc) cancel_pct = std::atoi(argv[++i]);
        else if (a == "--seed" && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--aggressive" && i + 1 < argc) aggressive = parse_list(argv[++i]);
        else {
            std::fprintf(stderr,
                         "usage: %s [--orders N] [--rounds R] [--seed S] [--aggressive P1,P2] [--cancel P]\n",
                         argv[0]);
            return 2;
        }
    }
    if (orders <= 0 || rounds <= 0) return 2;

    std::printf("machine     %s\n", machine().c_str());
#if defined(NDEBUG)
    std::printf("build       release\n");
#else
    std::printf("build       NOT A RELEASE BUILD -- numbers are meaningless\n");
#endif
    std::printf("stream      %s operations per round, %d%% cancels, seed %llu, median of %d rounds\n",
                commas(static_cast<std::uint64_t>(orders)).c_str(), cancel_pct,
                static_cast<unsigned long long>(seed), rounds);
    std::printf("            prices: passive 1-%d ticks off mid, aggressive cross by 1-%d\n\n",
                kPassiveDepth, kCrossDepth);

    std::printf("%-12s %12s %8s %12s %12s %10s %10s %10s %18s\n", "aggressive", "median op/s", "ns/op",
                "slowest", "fastest", "fills", "cxl hit", "resting", "digest");
    std::printf("%s\n", std::string(112, '-').c_str());

    int status = 0;
    for (const int pct : aggressive) {
        const std::vector<Op> ops = make_stream(orders, pct, cancel_pct, seed);
        const Checked c = check(ops);
        if (c.crossed) {
            std::fprintf(stderr, "error: book crossed after operation %zu at %d%% aggressive\n", c.crossed_at,
                         pct);
            status = 1;
            continue;
        }

        timed_round(ops);  // warmup, discarded
        std::vector<double> rates;
        for (int r = 0; r < rounds; ++r) {
            const Round rd = timed_round(ops);
            if (rd.work.digest != c.work.digest || rd.work.fills != c.work.fills) {
                std::fprintf(stderr, "error: round %d did different work from the checked pass\n", r);
                return 1;
            }
            rates.push_back(static_cast<double>(ops.size()) / rd.seconds);
        }
        std::sort(rates.begin(), rates.end());
        const double median = rates[rates.size() / 2];
        std::printf("%10d%%  %12s %8.1f %12s %12s %10s %9.1f%% %10s   %016llx\n", pct,
                    commas(static_cast<std::uint64_t>(median)).c_str(), 1e9 / median,
                    commas(static_cast<std::uint64_t>(rates.front())).c_str(),
                    commas(static_cast<std::uint64_t>(rates.back())).c_str(), commas(c.work.fills).c_str(),
                    c.cancels == 0 ? 0.0 : 100.0 * static_cast<double>(c.cancels_hit) / c.cancels,
                    commas(c.resting_at_end).c_str(), static_cast<unsigned long long>(c.work.digest));
    }
    std::printf("\nop/s counts every operation in the stream: adds, cancels and market orders.\n");
    std::printf("fills = trades the stream caused; cxl hit = cancels that found a resting order.\n");
    std::printf("Every round must reproduce the checked pass's digest, or the run stops.\n");
    return status;
}
