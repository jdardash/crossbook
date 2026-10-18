// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Josh Dardashti
//
// crossbook_verify — rebuild a book from a live venue and check it against the
// venue's own arithmetic, continuously, with a number at the end.
//
// This is the claim in the README made executable. It connects with no API key,
// reconstructs the book from the feed, recomputes Kraken's CRC32 over local
// state on every single update, and reports the match rate together with an
// enumerated list of every disagreement. A match rate without that list is
// marketing; the list is what makes the number checkable.
//
// The same binary replays a capture file offline and must produce the same
// answer, byte for byte, on any platform. That is what CI runs, and it is why
// the number in the README is a regression test rather than an anecdote.
//
// EXIT STATUS IS THE POINT. Any checksum mismatch, sequence gap, or decode
// failure exits non-zero. A verifier that reports problems and then exits
// successfully is a verifier nobody will wire into anything.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Platform headers live HERE, in the tool, not in the library. Pinning a core
// and raising priority are the difference between measuring a feed handler and
// measuring the OS scheduler, but they are an application's business: the
// library stays header-only and free of <windows.h>.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#include "crossbook/capture.hpp"
#include "crossbook/feed.hpp"
#include "crossbook/json.hpp"
#include "crossbook/net/transport.hpp"
#include "crossbook/net/websocket.hpp"
#include "crossbook/replay.hpp"
#include "crossbook/venues/binance.hpp"
#include "crossbook/venues/kraken.hpp"
#include "tool_common.hpp"

namespace {

std::atomic<bool> g_stop{false};

extern "C" void on_signal(int) { g_stop.store(true, std::memory_order_relaxed); }

[[nodiscard]] std::int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] std::int64_t unix_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct Options {
    std::string venue{"kraken"};
    std::string symbol{"BTC/USD"};
    std::string replay_path;
    std::string capture_path;
    int seconds{30};
    int depth{10};
    int price_scale{-1};  ///< -1 means infer from the venue's own spelling.
    int qty_scale{-1};
    double speed{0.0};  ///< >0 enables open-loop paced replay at this multiple.
    int pin_core{-1};   ///< >=0 pins the replay thread to that core.
    bool realtime{false};
    bool quiet{false};
    bool sweep{false};  ///< Replay across a ladder of rates; report the curve.
    std::uint64_t sweep_bound_ns{100'000};  ///< p99 bound defining the knee.
    /// Declare the book stale if the venue's own timestamps stop advancing for
    /// this long. Zero disables it.
    ///
    /// Separate from the transport-level probe in LiveSession, and both are
    /// needed: that one answers "is the socket alive", this one answers "is the
    /// venue still publishing *this instrument*". A connection delivering
    /// heartbeats for a channel that has gone silent is healthy by every
    /// transport measure and is still serving a frozen book.
    int stale_seconds{60};
};

/// Pin this thread to one core.
///
/// Without it the scheduler may migrate the replay mid-run, and the cold caches
/// on the new core land in the histogram as latency the book never caused.
/// Returns false when unsupported, so the caller reports the real conditions
/// rather than silently claiming ones it did not get.
[[nodiscard]] bool pin_to_core(int core) {
#if defined(_WIN32)
    const DWORD_PTR mask = static_cast<DWORD_PTR>(1) << core;
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(core), &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    (void)core;
    return false;  // macOS exposes only advisory affinity hints.
#endif
}

/// Raise scheduling priority for the measurement.
///
/// This does not make the code faster. It reduces the chance that an unrelated
/// process preempts the replay and drops a multi-millisecond outlier into the
/// tail — an outlier that is real, but describes the machine rather than the
/// library.
[[nodiscard]] bool raise_priority() {
#if defined(_WIN32)
    // HIGH rather than REALTIME on purpose: real-time priority on Windows can
    // starve input handling and the kernel, which is a hostile thing for a
    // benchmark to do to the machine running it.
    const bool process_ok = SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS) != 0;
    const bool thread_ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != 0;
    return process_ok && thread_ok;
#elif defined(__linux__)
    sched_param param{};
    param.sched_priority = 10;
    // Needs CAP_SYS_NICE; failing is normal unprivileged and is reported, not fatal.
    return sched_setscheduler(0, SCHED_FIFO, &param) == 0;
#else
    return false;
#endif
}

/// The measurement-conditions block, shared by every path that prints latency
/// figures so the paths cannot drift apart in what they disclose. A pinning
/// call that silently failed would make the stated conditions a lie rather
/// than merely absent, which is why each line reports what actually applied.
void report_conditions(const Options& options) {
    if (options.pin_core >= 0) {
        std::printf("  core               %s %d\n",
                    pin_to_core(options.pin_core) ? "pinned to" : "PIN FAILED for",
                    options.pin_core);
    } else {
        std::puts("  core               not pinned (pass --pin N)");
    }
    if (options.realtime) {
        std::printf("  priority           %s\n",
                    raise_priority() ? "raised" : "RAISE FAILED, normal");
    } else {
        std::puts("  priority           normal (pass --realtime)");
    }
}

// ---------------------------------------------------------------------------
// Scale inference
// ---------------------------------------------------------------------------

/// Decimal places in a numeric token, as the venue spelled it.
[[nodiscard]] int decimals_in(std::string_view token) {
    const std::size_t dot = token.find('.');
    if (dot == std::string_view::npos) {
        return 0;
    }
    return static_cast<int>(token.size() - dot - 1);
}

/// Infer an instrument's price and quantity scales from a snapshot frame.
///
/// Not a shortcut around configuration — it is reading the venue's own answer.
/// The checksum identity in fixed.hpp rests on the precondition that values are
/// spelled canonically at the instrument's scale, trailing zeros included, and
/// Kraken's documented example ("0.00100000") shows that it does. Given that,
/// the widest decimal count in a snapshot *is* the scale.
///
/// Getting this wrong produces a book that is numerically correct and fails
/// every checksum, so inferring it beats a hard-coded table that silently rots
/// when a venue changes precision.
[[nodiscard]] bool infer_scales(std::string_view frame, std::string_view price_key,
                                std::string_view qty_key, bool levels_are_arrays,
                                int& price_scale, int& qty_scale, int* depth_out = nullptr) {
    using namespace crossbook;

    int price_max = -1;
    int qty_max = -1;
    int side_levels = 0;
    int max_side_levels = 0;

    auto scan_level = [&](const JsonValue& level) {
        ++side_levels;
        if (levels_are_arrays) {
            // Binance: ["price","qty"].
            int seen = 0;
            (void)json::for_each(level.raw, [&](const JsonValue& field) {
                const std::string_view token = json::number_token(field);
                if (seen == 0) {
                    price_max = (std::max)(price_max, decimals_in(token));
                } else if (seen == 1) {
                    qty_max = (std::max)(qty_max, decimals_in(token));
                }
                ++seen;
                return seen < 2;
            });
        } else {
            // Kraken: {"price":...,"qty":...}.
            price_max = (std::max)(price_max,
                                   decimals_in(json::number_token(json::find(level.raw, price_key))));
            qty_max =
                (std::max)(qty_max, decimals_in(json::number_token(json::find(level.raw, qty_key))));
        }
        return true;
    };

    auto scan_side = [&](std::string_view container, std::string_view key) {
        const JsonValue array = json::find(container, key);
        if (array && array.type == JsonType::kArray) {
            side_levels = 0;
            (void)json::for_each(array.raw, scan_level);
            max_side_levels = (std::max)(max_side_levels, side_levels);
        }
    };

    // Kraken wraps the levels in data[0]; Binance puts them at the top level.
    std::string_view container = frame;
    const JsonValue data = json::find(frame, "data");
    if (data && data.type == JsonType::kArray) {
        (void)json::for_each(data.raw, [&](const JsonValue& entry) {
            container = entry.raw;
            return false;  // First entry only.
        });
    }

    if (levels_are_arrays) {
        scan_side(container, "bids");
        scan_side(container, "asks");
        scan_side(container, "b");
        scan_side(container, "a");
    } else {
        scan_side(container, "bids");
        scan_side(container, "asks");
    }

    if (price_max < 0 || qty_max < 0) {
        return false;
    }
    price_scale = price_max;
    qty_scale = qty_max;
    if (depth_out != nullptr) {
        // A snapshot of a depth-N subscription carries exactly N levels per
        // side, so the capture describes its own depth and a replay needs no
        // extra argument to reproduce the live run.
        *depth_out = max_side_levels;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Reporting
// ---------------------------------------------------------------------------

template <typename FeedT>
void print_report(const FeedT& feed, const Options& options, double elapsed_s) {
    using namespace crossbook;

    const auto& stats = feed.stats();
    const auto& log = feed.divergences();

    std::printf("\n");
    std::printf("venue                %s  %s\n", options.venue.c_str(), options.symbol.c_str());
    std::printf("scales               price 10^-%d   qty 10^-%d\n", options.price_scale,
                options.qty_scale);
    std::printf("elapsed              %.2f s\n", elapsed_s);
    std::printf("frames               %llu\n", static_cast<unsigned long long>(stats.frames));
    std::printf("  applied            %llu\n", static_cast<unsigned long long>(stats.applied));
    std::printf("  ignored            %llu\n", static_cast<unsigned long long>(stats.ignored));
    std::printf("  rejected           %llu\n", static_cast<unsigned long long>(stats.rejected));
    std::printf("snapshots            %llu\n",
                static_cast<unsigned long long>(stats.snapshots_applied));
    std::printf("resyncs requested    %llu\n",
                static_cast<unsigned long long>(stats.resyncs_requested));
    // Reported next to the resyncs it is deliberately not counted among. A run
    // that rebuilt its book four times because the socket dropped observed less
    // of the market than the elapsed time suggests, and that is a caveat on the
    // match rate below — but it is not the venue disagreeing, so it does not
    // fail the run. See DivergenceKind::kTransportReset.
    std::printf("transport resets     %llu%s\n",
                static_cast<unsigned long long>(stats.transport_resets),
                stats.transport_resets != 0 ? "  (outage; book rebuilt, not a disagreement)" : "");
    // Surfaced because zero trims on a depth-limited feed means the depth was
    // never configured, and that is exactly the misconfiguration that produces
    // a book which looks right for minutes and then fails its checksums.
    std::printf("depth / trimmed      %d levels / %llu dropped\n", options.depth,
                static_cast<unsigned long long>(stats.levels_trimmed));

    std::printf("\n");
    std::printf("checksums verified   %llu\n",
                static_cast<unsigned long long>(stats.checksums_verified));
    std::printf("checksum mismatches  %llu\n",
                static_cast<unsigned long long>(stats.checksum_mismatches));

    if (stats.checksums_verified == 0) {
        // Zero verified is not a perfect score. Saying so plainly matters more
        // than the match rate, because 100% of nothing reads identically to
        // 100% of everything on a dashboard.
        std::printf("match rate           n/a - NOTHING WAS VERIFIED\n");
    } else {
        std::printf("match rate           %.6f%%  (%llu of %llu)\n", log.match_rate() * 100.0,
                    static_cast<unsigned long long>(log.verified()),
                    static_cast<unsigned long long>(log.verified() + log.total_recorded()));
    }

    if (!log.entries().empty()) {
        std::printf("\ndivergences (%llu recorded, %llu dropped past the log's capacity)\n",
                    static_cast<unsigned long long>(log.total_recorded()),
                    static_cast<unsigned long long>(log.dropped()));
        // Every one, up to a readable limit. A summarised remainder is exactly
        // the thing this tool refuses to produce.
        std::size_t shown = 0;
        for (const Divergence& d : log.entries()) {
            if (shown++ >= 20) {
                std::printf("  ... and %zu more\n", log.entries().size() - 20);
                break;
            }
            std::printf("  [%s] seq=%llu expected=%llu actual=%llu\n",
                        std::string(to_string(d.kind)).c_str(),
                        static_cast<unsigned long long>(d.sequence),
                        static_cast<unsigned long long>(d.expected),
                        static_cast<unsigned long long>(d.actual));
            if (!d.detail.empty()) {
                std::printf("        %.200s\n", d.detail.c_str());
            }
        }
    }

    Level bid{};
    Level ask{};
    const bool have_bid = feed.book().best(Side::kBid, bid);
    const bool have_ask = feed.book().best(Side::kAsk, ask);
    std::printf("\n");
    std::printf("synced               %s\n", feed.synced() ? "yes" : "NO");
    if (have_bid && have_ask) {
        std::printf("top of book          %s x %s   /   %s x %s\n",
                    format_fixed(bid.price.ticks, static_cast<Scale>(options.price_scale)).c_str(),
                    format_fixed(bid.qty.units, static_cast<Scale>(options.qty_scale)).c_str(),
                    format_fixed(ask.price.ticks, static_cast<Scale>(options.price_scale)).c_str(),
                    format_fixed(ask.qty.units, static_cast<Scale>(options.qty_scale)).c_str());
    }
    std::printf("levels               %zu bid / %zu ask\n", feed.book().bids().size(),
                feed.book().asks().size());
    // The determinism gate: replaying the same capture must reproduce this
    // exact value on every platform and every build.
    std::printf("state hash           %016llx\n",
                static_cast<unsigned long long>(feed.book().state_hash()));
}

/// Non-zero when anything at all disagreed. See the file header.
template <typename FeedT>
[[nodiscard]] int verdict(const FeedT& feed) {
    const auto& stats = feed.stats();
    if (stats.checksums_verified == 0 && stats.applied == 0) {
        std::fprintf(stderr, "\nFAIL: nothing was applied\n");
        return 1;
    }
    if (stats.checksum_mismatches != 0 || stats.rejected != 0 || stats.resyncs_requested != 0) {
        std::fprintf(stderr, "\nFAIL: the book disagreed with the venue\n");
        return 1;
    }
    if (stats.checksums_verified == 0) {
        std::fprintf(stderr, "\nFAIL: no checksum was ever verified\n");
        return 1;
    }
    std::printf("\nPASS: every checked update matched the exchange\n");
    return 0;
}

/// The one-line progress display, shared by every path that prints it so a quiet
/// market and a busy one report the same fields.
template <typename FeedT>
void report_progress(const FeedT& feed, std::int64_t start_ns, std::int64_t now_ns) {
    const double elapsed = static_cast<double>(now_ns - start_ns) / 1e9;
    std::printf("\r%6.1fs  %7llu verified  %llu mismatched  %.4f%%  %s   ", elapsed,
                static_cast<unsigned long long>(feed.stats().checksums_verified),
                static_cast<unsigned long long>(feed.stats().checksum_mismatches),
                feed.match_rate() * 100.0, feed.synced() ? "synced" : "UNSYNCED");
    (void)std::fflush(stdout);
}

// ---------------------------------------------------------------------------
// Live
// ---------------------------------------------------------------------------

[[nodiscard]] std::string kraken_subscribe(const std::string& symbol, int depth, bool subscribe);

/// Ask the feed whether the venue has stopped publishing this instrument, and
/// re-subscribe if it has. Returns true when the book was invalidated.
///
/// THE CLOCK DOMAINS HERE ARE DELIBERATE. `Feed::check_staleness` compares the
/// venue's own timestamp on the last applied message against the value passed
/// in, so what it wants is wall-clock — `unix_ns()`, not the steady clock used
/// for elapsed time everywhere else in this file. Passing the steady clock
/// compares nanoseconds-since-boot against nanoseconds-since-1970 and yields a
/// number so large that the feed is declared stale on the first call.
///
/// It does mean the threshold absorbs any offset between this host's clock and
/// the venue's, which is the reason the default is tens of seconds rather than
/// hundreds of milliseconds: NTP-level skew must be far inside it.
template <typename FeedT>
[[nodiscard]] bool check_and_recover_staleness(FeedT& feed, const Options& options,
                                               crossbook::tools::LiveSession& session) {
    if (options.stale_seconds <= 0) {
        return false;
    }
    const crossbook::Timestamp max_gap =
        static_cast<crossbook::Timestamp>(options.stale_seconds) * 1'000'000'000LL;
    if (!feed.check_staleness(unix_ns(), max_gap)) {
        return false;
    }
    std::fprintf(stderr, "\nno update for %ds; the book is stale, resubscribing\n",
                 options.stale_seconds);
    (void)session.client().send_text(kraken_subscribe(options.symbol, options.depth, false));
    (void)session.client().send_text(kraken_subscribe(options.symbol, options.depth, true));
    return true;
}

[[nodiscard]] std::string kraken_subscribe(const std::string& symbol, int depth, bool subscribe) {
    return std::string(R"({"method":")") + (subscribe ? "subscribe" : "unsubscribe") +
           R"(","params":{"channel":"book","symbol":[")" + symbol + R"("],"depth":)" +
           std::to_string(depth) + "}}";
}

int run_kraken_live(Options& options) {
    using namespace crossbook;

    const std::string url = "wss://ws.kraken.com/v2";
    tools::LiveSession::Config config;
    config.url = url;
    // Sent again after every reconnect. Kraken answers a subscribe with a fresh
    // snapshot, which is what re-syncs the book; a session that only subscribed
    // once would come back from an outage with an open socket and silence.
    config.subscribe = kraken_subscribe(options.symbol, options.depth, true);
    config.quiet = options.quiet;
    // `--seconds N` has to bound the connect attempts too, not just the read
    // loop, or a run against an unreachable venue never ends.
    config.deadline_ns =
        options.seconds > 0
            ? steady_ns() + static_cast<std::int64_t>(options.seconds) * 1'000'000'000LL
            : 0;
    tools::LiveSession session(std::move(config), &g_stop);

    std::printf("connecting to %s\n", url.c_str());
    if (!session.start()) {
        std::fprintf(stderr, "error: %s\n", session.client().last_error().c_str());
        return 1;
    }
    std::printf("subscribed to book %s depth %d\n", options.symbol.c_str(), options.depth);

    CaptureWriter writer;
    if (!options.capture_path.empty() &&
        !writer.open(options.capture_path, "kraken", options.symbol, unix_ns())) {
        std::fprintf(stderr, "error: cannot write %s\n", options.capture_path.c_str());
        return 1;
    }

    // The feed is constructed only once the scales are known, because the
    // decoder needs them and a wrong scale fails every checksum.
    std::unique_ptr<Feed<venues::KrakenBookDecoder>> feed;

    const std::int64_t start = steady_ns();
    const std::int64_t deadline =
        options.seconds > 0 ? start + static_cast<std::int64_t>(options.seconds) * 1'000'000'000LL
                            : 0;
    std::int64_t next_report = start + 1'000'000'000LL;

    for (;;) {
        if (deadline != 0 && steady_ns() >= deadline) {
            break;
        }

        net::Event event;
        const tools::LiveSession::Outcome outcome = session.poll(event);

        if (outcome == tools::LiveSession::Outcome::kStopped) {
            if (g_stop.load(std::memory_order_relaxed)) {
                std::printf("\ninterrupted\n");
            } else {
                std::fprintf(stderr, "\nerror: could not reconnect: %s\n",
                             session.client().last_error().c_str());
            }
            break;
        }
        if (outcome == tools::LiveSession::Outcome::kReconnected) {
            // The venue kept publishing while we were away. Whatever the book
            // holds is now unverifiable, and the resubscribe above will bring a
            // snapshot that replaces it.
            if (feed) {
                feed->on_transport_reset();
            }
            continue;
        }
        if (outcome == tools::LiveSession::Outcome::kIdle) {
            // Nothing arrived; still the right moment to print progress, so a
            // silent market does not look like a hung process.
            const std::int64_t idle_now = steady_ns();
            if (feed && check_and_recover_staleness(*feed, options, session)) {
                continue;
            }
            if (!options.quiet && feed && idle_now >= next_report) {
                report_progress(*feed, start, idle_now);
                next_report = idle_now + 1'000'000'000LL;
            }
            continue;
        }

        if (writer.is_open() && !writer.write(steady_ns(), event.payload)) {
            std::fprintf(stderr, "error: capture write failed\n");
            return 1;
        }

        if (!feed) {
            // Wait for the book snapshot, which is the only frame carrying
            // enough levels to read the instrument's precision off the wire.
            //
            // Matched structurally rather than by searching for "snapshot" in
            // the text: the subscribe acknowledgement says `"snapshot":true`
            // and carries no levels at all, so a substring test picks the wrong
            // frame and then fails on it.
            if (json::string_body(json::find(event.payload, "channel")) != "book" ||
                json::string_body(json::find(event.payload, "type")) != "snapshot") {
                continue;
            }
            int price_scale = options.price_scale;
            int qty_scale = options.qty_scale;
            if (price_scale < 0 || qty_scale < 0) {
                int inferred_price = 0;
                int inferred_qty = 0;
                if (!infer_scales(event.payload, "price", "qty", false, inferred_price,
                                  inferred_qty)) {
                    continue;  // Not a frame with levels after all; keep waiting.
                }
                if (price_scale < 0) {
                    price_scale = inferred_price;
                }
                if (qty_scale < 0) {
                    qty_scale = inferred_qty;
                }
                std::printf("inferred scales: price 10^-%d, qty 10^-%d\n", price_scale, qty_scale);
            }
            options.price_scale = price_scale;
            options.qty_scale = qty_scale;

            feed = std::make_unique<Feed<venues::KrakenBookDecoder>>(
                "kraken",
                venues::KrakenBookDecoder(InstrumentSpec{options.symbol,
                                                         static_cast<Scale>(price_scale),
                                                         static_cast<Scale>(qty_scale)}),
                SequencePolicy::kStrictIncrement, static_cast<std::size_t>(options.depth));
        }

        const FeedStatus fed = feed->handle(event.payload);
        if (fed == FeedStatus::kNeedsSnapshot) {
            // The book is known to be wrong. Kraken has no resnapshot request,
            // so the recovery is to drop the subscription and take a new one.
            std::printf("\nresyncing after a divergence\n");
            (void)session.client().send_text(
                kraken_subscribe(options.symbol, options.depth, false));
            (void)session.client().send_text(kraken_subscribe(options.symbol, options.depth, true));
        }

        const std::int64_t now = steady_ns();
        if (!options.quiet && now >= next_report) {
            report_progress(*feed, start, now);
            next_report = now + 1'000'000'000LL;
        }
    }

    session.close();
    writer.close();

    if (!feed) {
        std::fprintf(stderr, "\nerror: no snapshot arrived; nothing was verified\n");
        return 1;
    }

    print_report(*feed, options, static_cast<double>(steady_ns() - start) / 1e9);
    std::printf("\n");
    session.print_summary();
    if (writer.frames() > 0) {
        std::printf("capture              %s (%llu frames)\n", options.capture_path.c_str(),
                    static_cast<unsigned long long>(writer.frames()));
    }
    return verdict(*feed);
}

// ---------------------------------------------------------------------------
// Binance live: the other half of the venue's contract
// ---------------------------------------------------------------------------
//
// Binance publishes no checksum, so there is no external oracle here and this
// path deliberately does not print a match rate. What it does prove is the
// other claim the README makes about the venue — that continuity is verifiable
// from `U`/`u` bounds reconciled against a REST snapshot — and that claim had
// never been executed against the live venue. `https_get` was written for this
// procedure, documented as "the other half of the venue's contract", and had no
// call site anywhere in the repository; `SequenceTracker`'s straddle rule was
// exhaustively unit-tested and had never seen a real stream.
//
// THE ORDERING IS THE WHOLE PROCEDURE, and getting it wrong produces a resync
// loop that never converges:
//
//   1. Open the websocket FIRST and leave it open.
//   2. Then fetch the REST snapshot. Frames arriving during the fetch queue in
//      the kernel receive buffer — that is the buffering Binance's documented
//      procedure asks for, and it is why no explicit buffer appears below.
//      Fetching first instead loses the event that straddles `lastUpdateId`,
//      after which every subsequent event fails the straddle test and demands
//      another snapshot, forever.
//   3. Apply the snapshot, then drain. `SequenceTracker` discards the events
//      below the anchor and applies from the straddling one onward.

/// Lower-case a symbol and drop separators: "BTC/USDT" becomes "btcusdt".
[[nodiscard]] std::string binance_stream_symbol(std::string_view symbol) {
    std::string out;
    out.reserve(symbol.size());
    for (const char c : symbol) {
        if (c == '/' || c == '-' || c == '_') {
            continue;
        }
        out.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    // The REST API wants the upper-case form; the stream path wants lower.
    return out;
}

/// Fetch a depth snapshot and hand it to the feed.
///
/// Returns false when the snapshot could not be fetched or decoded, which is a
/// retryable condition rather than a fatal one: the caller waits and asks again.
template <typename FeedT>
[[nodiscard]] bool fetch_and_apply_snapshot(FeedT& feed, const std::string& rest_host,
                                            const std::string& symbol, int limit, Options& options,
                                            bool quiet) {
    using namespace crossbook;

    const std::string path = "/api/v3/depth?symbol=" + symbol + "&limit=" + std::to_string(limit);
    std::string body;
    std::string error;
    if (!net::https_get(rest_host, path, body, error)) {
        std::fprintf(stderr, "\nsnapshot fetch failed: %s\n", error.c_str());
        return false;
    }

    // A REST snapshot is the only Binance message with enough levels to read the
    // instrument's precision off the wire, and the decoder must already hold the
    // right scales to parse it. So the scales are inferred from the body before
    // it is decoded, and the feed is only built once.
    if (options.price_scale < 0 || options.qty_scale < 0) {
        int price = 0;
        int qty = 0;
        if (!infer_scales(body, "price", "qty", true, price, qty)) {
            std::fprintf(stderr, "\nsnapshot carried no levels; cannot infer scales\n");
            return false;
        }
        if (options.price_scale < 0) {
            options.price_scale = price;
        }
        if (options.qty_scale < 0) {
            options.qty_scale = qty;
        }
        if (!quiet) {
            std::printf("inferred scales: price 10^-%d, qty 10^-%d\n", options.price_scale,
                        options.qty_scale);
        }
    }

    const DecodedMessage& snapshot = feed.decoder().decode_snapshot(body);
    if (feed.apply_snapshot(snapshot) != FeedStatus::kApplied) {
        std::fprintf(stderr, "\nsnapshot rejected: %s\n",
                     std::string(to_string(snapshot.error)).c_str());
        return false;
    }
    if (!quiet) {
        std::printf("snapshot applied: lastUpdateId %llu, %zu levels\n",
                    static_cast<unsigned long long>(snapshot.ids.final_id), snapshot.levels.size());
    }
    return true;
}

int run_binance_live(Options& options) {
    using namespace crossbook;

    const bool futures = options.venue == "binance-futures";
    if (futures) {
        std::fprintf(stderr,
                     "error: --venue binance-futures has no live path yet; its REST snapshot\n"
                     "       lives on a different host and endpoint. Use --venue binance.\n");
        return 2;
    }

    const std::string rest_symbol = binance_stream_symbol(options.symbol);
    std::string stream_symbol = rest_symbol;
    for (char& c : stream_symbol) {
        c = static_cast<char>(c - 'A' + 'a');
    }

    const std::string url = "wss://stream.binance.com:9443/ws/" + stream_symbol + "@depth@100ms";
    const std::string rest_host = "api.binance.com";
    // 1000 is the deepest snapshot the public endpoint serves, and depth matters
    // here for a reason the checksum venues hide: with no oracle, a level that
    // fell outside a shallow snapshot is never noticed.
    const int snapshot_limit = 1000;

    tools::LiveSession::Config config;
    config.url = url;
    config.quiet = options.quiet;
    config.deadline_ns =
        options.seconds > 0
            ? steady_ns() + static_cast<std::int64_t>(options.seconds) * 1'000'000'000LL
            : 0;
    tools::LiveSession session(std::move(config), &g_stop);

    std::printf("connecting to %s\n", url.c_str());
    if (!session.start()) {
        std::fprintf(stderr, "error: %s\n", session.client().last_error().c_str());
        return 1;
    }

    CaptureWriter writer;
    if (!options.capture_path.empty() &&
        !writer.open(options.capture_path, "binance", options.symbol, unix_ns())) {
        std::fprintf(stderr, "error: cannot write %s\n", options.capture_path.c_str());
        return 1;
    }

    // Scales are unknown until the snapshot arrives, but the decoder needs them
    // to parse it. Built with a placeholder and rebuilt once inference has run —
    // the alternative, guessing, is the misconfiguration that produces a book
    // which looks right and is wrong at the eighth decimal.
    std::unique_ptr<Feed<venues::BinanceDepthDecoder>> feed;

    const std::int64_t start = steady_ns();
    const std::int64_t deadline =
        options.seconds > 0 ? start + static_cast<std::int64_t>(options.seconds) * 1'000'000'000LL
                            : 0;
    std::int64_t next_report = start + 1'000'000'000LL;
    // Never refetch in a tight loop: the depth endpoint costs 250 request weight
    // at limit=1000, and a resync storm is how an IP earns a 418.
    std::int64_t snapshot_not_before = 0;
    bool want_snapshot = true;
    std::uint64_t snapshot_fetches = 0;
    // A REST endpoint that is refusing us is not a transient. Binance answers
    // 451 to a blocked jurisdiction and will answer it forever, and retrying on
    // a timer until the run's deadline reports "nothing was applied" without
    // ever saying why. Give up after a few and print the reason.
    int consecutive_snapshot_failures = 0;
    constexpr int kMaxSnapshotFailures = 4;

    auto build_feed = [&]() {
        const InstrumentSpec spec{options.symbol, static_cast<Scale>(options.price_scale),
                                  static_cast<Scale>(options.qty_scale)};
        venues::BinanceDepthDecoder decoder(spec, venues::BinanceMarket::kSpot);
        const SequencePolicy policy = decoder.policy();
        // Diff streams are diffs over a full book, not a top-N view: nothing to
        // trim, and trimming would delete levels the venue still tracks.
        feed = std::make_unique<Feed<venues::BinanceDepthDecoder>>("binance", std::move(decoder),
                                                                   policy);
    };

    for (;;) {
        if (deadline != 0 && steady_ns() >= deadline) {
            break;
        }

        if (want_snapshot && steady_ns() >= snapshot_not_before) {
            if (!feed) {
                // First pass: scales are inferred inside the fetch, so the feed
                // is built against a provisional spec and replaced if inference
                // changed it. Cheap, and it happens once.
                if (options.price_scale < 0 || options.qty_scale < 0) {
                    std::string body;
                    std::string error;
                    if (net::https_get(rest_host,
                                       "/api/v3/depth?symbol=" + rest_symbol + "&limit=5", body,
                                       error)) {
                        int price = 0;
                        int qty = 0;
                        if (infer_scales(body, "price", "qty", true, price, qty)) {
                            if (options.price_scale < 0) {
                                options.price_scale = price;
                            }
                            if (options.qty_scale < 0) {
                                options.qty_scale = qty;
                            }
                        }
                    }
                }
                if (options.price_scale < 0 || options.qty_scale < 0) {
                    std::fprintf(stderr, "\ncannot determine scales; retrying\n");
                    snapshot_not_before = steady_ns() + 2'000'000'000LL;
                    continue;
                }
                build_feed();
            }
            ++snapshot_fetches;
            if (fetch_and_apply_snapshot(*feed, rest_host, rest_symbol, snapshot_limit, options,
                                         options.quiet)) {
                want_snapshot = false;
                consecutive_snapshot_failures = 0;
            } else if (++consecutive_snapshot_failures >= kMaxSnapshotFailures) {
                std::fprintf(stderr,
                             "\nerror: the depth snapshot failed %d times in a row.\n"
                             "       Binance answers HTTP 451 to a blocked jurisdiction; without\n"
                             "       a snapshot the diff stream cannot start a book at all.\n",
                             consecutive_snapshot_failures);
                session.close();
                writer.close();
                return 1;
            } else {
                snapshot_not_before = steady_ns() + 2'000'000'000LL;
            }
        }

        net::Event event;
        const tools::LiveSession::Outcome outcome = session.poll(event);

        if (outcome == tools::LiveSession::Outcome::kStopped) {
            if (g_stop.load(std::memory_order_relaxed)) {
                std::printf("\ninterrupted\n");
            } else {
                std::fprintf(stderr, "\nerror: could not reconnect: %s\n",
                             session.client().last_error().c_str());
            }
            break;
        }
        if (outcome == tools::LiveSession::Outcome::kReconnected) {
            if (feed) {
                feed->on_transport_reset();
            }
            // Unlike Kraken, no snapshot arrives on the stream. Recovery is a
            // REST fetch, and until it lands nothing may be applied.
            want_snapshot = true;
            snapshot_not_before = steady_ns();
            continue;
        }
        if (outcome == tools::LiveSession::Outcome::kIdle) {
            const std::int64_t idle_now = steady_ns();
            if (!options.quiet && feed && idle_now >= next_report) {
                report_progress(*feed, start, idle_now);
                next_report = idle_now + 1'000'000'000LL;
            }
            continue;
        }

        if (writer.is_open() && !writer.write(steady_ns(), event.payload)) {
            std::fprintf(stderr, "error: capture write failed\n");
            return 1;
        }
        if (!feed) {
            continue;  // Still waiting on the first snapshot; the tracker would
                       // reject these anyway.
        }

        if (feed->handle(event.payload) == FeedStatus::kNeedsSnapshot && !want_snapshot) {
            // Continuity broke. On a venue with no checksum this is the only
            // signal there is, which is why it must never be swallowed.
            std::fprintf(stderr, "\nsequence gap; refetching the snapshot\n");
            want_snapshot = true;
            snapshot_not_before = steady_ns() + 1'000'000'000LL;
        }

        const std::int64_t now = steady_ns();
        if (!options.quiet && now >= next_report) {
            report_progress(*feed, start, now);
            next_report = now + 1'000'000'000LL;
        }
    }

    session.close();
    writer.close();

    if (!feed) {
        std::fprintf(stderr, "\nerror: no snapshot was ever applied; nothing was checked\n");
        return 1;
    }

    print_report(*feed, options, static_cast<double>(steady_ns() - start) / 1e9);
    std::printf("snapshot fetches     %llu\n", static_cast<unsigned long long>(snapshot_fetches));
    std::printf("\n");
    session.print_summary();
    if (writer.frames() > 0) {
        std::printf("capture              %s (%llu frames)\n", options.capture_path.c_str(),
                    static_cast<unsigned long long>(writer.frames()));
    }

    // Deliberately NOT `verdict()`. That function requires a verified checksum
    // and Binance publishes none, so reusing it would report FAIL on a run that
    // proved exactly what this venue makes provable. The claim here is narrower
    // and is stated as such: continuity held, or it did not.
    const auto& stats = feed->stats();
    const auto& seq = feed->sequence().stats();
    if (stats.applied == 0) {
        std::fprintf(stderr, "\nFAIL: nothing was applied\n");
        return 1;
    }
    if (seq.gaps_detected != 0 || stats.rejected != 0) {
        std::fprintf(stderr, "\nFAIL: %llu sequence gap(s), %llu rejected frame(s)\n",
                     static_cast<unsigned long long>(seq.gaps_detected),
                     static_cast<unsigned long long>(stats.rejected));
        return 1;
    }
    std::printf(
        "\nPASS: %llu updates applied with unbroken U/u continuity from the snapshot\n"
        "      (no checksum exists on this venue; this is continuity, not an\n"
        "       external check of the book's contents)\n",
        static_cast<unsigned long long>(seq.applied));
    return 0;
}

// ---------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------

template <typename FeedT>
int run_replay_with(FeedT& feed, const crossbook::Capture& capture, Options& options) {
    using namespace crossbook;

    const std::int64_t start = steady_ns();

    if (options.sweep) {
        // The rate-vs-latency curve: replay the capture at each rung of a
        // ladder of speed multipliers and report latency against offered
        // rate. Latency stays flat while there is headroom and diverges near
        // saturation; the artifact is the curve plus the knee — the highest
        // rate that kept pace with p99 under the stated bound. A single-rate
        // run cannot show either.
        std::vector<ReplayEvent> events;
        events.reserve(capture.frames().size());
        for (const CapturedFrame& frame : capture.frames()) {
            events.push_back(ReplayEvent{frame.ts_recv, frame.payload});
        }

        std::puts("\nrate-vs-latency sweep (open-loop per rate, default ladder up to 1000x)");
        report_conditions(options);

        SweepOptions sweep_options;
        sweep_options.p99_bound_ns = options.sweep_bound_ns;
        // Cold caches are not tail latency; same warm-up policy as --speed.
        sweep_options.warmup_events = (std::min<std::size_t>)(events.size() / 20, 500);

        std::printf(
            "  knee bound p99 <= %llu ns; sample target %llu per rate; budget %.1f s per rate\n",
            static_cast<unsigned long long>(sweep_options.p99_bound_ns),
            static_cast<unsigned long long>(sweep_options.min_samples),
            static_cast<double>(sweep_options.budget_ns_per_rate) / 1e9);

        // One feed across the whole ladder: each tiled copy of the capture
        // begins with the capture's snapshot, which re-syncs the book the
        // same way reconnecting to the venue would.
        const SweepResult sweep = replay_sweep(
            events, [&](const ReplayEvent& event) { (void)feed.handle(event.frame); },
            sweep_options);

        if (sweep.points.empty()) {
            std::puts("\n  capture too short to sweep: a rate needs at least two frames");
        } else {
            std::puts(
                "\n   speed  offered(msg/s)  achieved(msg/s)     p50(ns)     p99(ns)"
                "   p99.9(ns)     max(ns)         n  kept_pace");
            bool any_thin_tail = false;
            for (const SweepPoint& p : sweep.points) {
                std::printf("  %5.0fx %15.0f %16.0f %11llu %11llu %11llu %11llu %9llu  %s%s\n",
                            p.speed, p.offered_rate, p.achieved_rate,
                            static_cast<unsigned long long>(p.result.latency.p50),
                            static_cast<unsigned long long>(p.result.latency.p99),
                            static_cast<unsigned long long>(p.result.latency.p999),
                            static_cast<unsigned long long>(p.result.latency.max),
                            static_cast<unsigned long long>(p.result.events),
                            p.result.kept_pace() ? "yes" : "no",
                            p.tail_honest() ? "" : "  *");
                if (!p.tail_honest()) {
                    any_thin_tail = true;
                }
            }
            if (any_thin_tail) {
                std::printf(
                    "\n  * n < %llu: too few samples to resolve a p99.9 at this rate;"
                    " read p50/p99 only.\n",
                    static_cast<unsigned long long>(kHonestTailSamples));
            }
            if (sweep.stopped_early) {
                std::puts(
                    "  ladder stopped early: the consumer had fallen behind hard, and faster"
                    " rungs would only measure a deeper backlog of the same failure.");
            }

            // The one-line conclusion. Every branch states the p99 bound the
            // verdict was judged against, because "sustained X msg/s" is only
            // a claim when its condition travels with it.
            if (sweep.has_knee()) {
                const SweepPoint& k = sweep.points[sweep.knee];
                if (sweep.knee + 1 < sweep.points.size()) {
                    std::printf(
                        "\n  sustained %.0f msg/s with p99 = %.1f us; knee between %.0f and"
                        " %.0f msg/s\n",
                        k.offered_rate,
                        static_cast<double>(k.result.latency.p99) / 1000.0,
                        k.offered_rate, sweep.points[sweep.knee + 1].offered_rate);
                } else {
                    std::printf(
                        "\n  sustained %.0f msg/s with p99 = %.1f us; no knee inside the swept"
                        " range, every rung kept pace\n",
                        k.offered_rate,
                        static_cast<double>(k.result.latency.p99) / 1000.0);
                }
            } else {
                std::printf(
                    "\n  did not sustain even %.0f msg/s, the lowest swept rate, with p99 <="
                    " %llu ns\n",
                    sweep.points.front().offered_rate,
                    static_cast<unsigned long long>(sweep.p99_bound_ns));
            }
        }
    } else if (options.speed > 0.0) {
        // Open-loop: paced at the recorded inter-arrival times, so the latency
        // figures include queueing delay rather than measuring service time.
        std::vector<ReplayEvent> events;
        events.reserve(capture.frames().size());
        for (const CapturedFrame& frame : capture.frames()) {
            events.push_back(ReplayEvent{frame.ts_recv, frame.payload});
        }

        // Report the conditions next to the numbers. A latency figure whose
        // measurement conditions are unstated is not a measurement, and a
        // pinning call that silently failed would make the stated conditions a
        // lie rather than merely absent.
        std::printf("\nopen-loop replay at %.1fx\n", options.speed);
        report_conditions(options);

        ReplayOptions replay_options;
        replay_options.speed = options.speed;
        const ReplayResult result = replay_open_loop(
            events, [&](const ReplayEvent& event) { (void)feed.handle(event.frame); },
            replay_options);

        std::printf("  events             %llu\n",
                    static_cast<unsigned long long>(result.events));
        std::printf("  kept pace          %s\n", result.kept_pace() ? "yes" : "NO");
        std::printf("  latency p50/p99    %llu ns / %llu ns\n",
                    static_cast<unsigned long long>(result.latency.p50),
                    static_cast<unsigned long long>(result.latency.p99));
        std::printf("  latency p99.9/max  %llu ns / %llu ns\n",
                    static_cast<unsigned long long>(result.latency.p999),
                    static_cast<unsigned long long>(result.latency.max));
    } else {
        for (const CapturedFrame& frame : capture.frames()) {
            (void)feed.handle(frame.payload);
        }
    }

    print_report(feed, options, static_cast<double>(steady_ns() - start) / 1e9);
    return verdict(feed);
}

int run_replay(Options& options) {
    using namespace crossbook;

    Capture capture;
    std::string error;
    if (!capture.load(options.replay_path, error)) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    if (capture.empty()) {
        std::fprintf(stderr, "error: capture contains no frames\n");
        return 1;
    }

    options.venue = capture.venue();
    options.symbol = capture.symbol();
    std::printf("replaying %s: %s %s, %zu frames, median gap %.2f ms\n",
                options.replay_path.c_str(), capture.venue().c_str(), capture.symbol().c_str(),
                capture.frames().size(), static_cast<double>(capture.median_gap_ns()) / 1e6);

    const bool binance = capture.venue().starts_with("binance");

    // Read the scales off the capture's own snapshot, so a capture is
    // self-describing and a replay needs no arguments beyond the file.
    int price_scale = options.price_scale;
    int qty_scale = options.qty_scale;
    int inferred_depth = 0;
    {
        bool found = false;
        for (const CapturedFrame& frame : capture.frames()) {
            int inferred_price = 0;
            int inferred_qty = 0;
            int depth = 0;
            if (infer_scales(frame.payload, "price", "qty", binance, inferred_price, inferred_qty,
                             &depth)) {
                if (price_scale < 0) {
                    price_scale = inferred_price;
                }
                if (qty_scale < 0) {
                    qty_scale = inferred_qty;
                }
                inferred_depth = depth;
                found = true;
                break;
            }
        }
        if (!found) {
            std::fprintf(stderr, "error: no frame in the capture carries price levels\n");
            return 1;
        }
        std::printf("inferred scales: price 10^-%d, qty 10^-%d, depth %d\n", price_scale,
                    qty_scale, inferred_depth);
    }
    options.price_scale = price_scale;
    options.qty_scale = qty_scale;

    const InstrumentSpec spec{options.symbol, static_cast<Scale>(price_scale),
                              static_cast<Scale>(qty_scale)};

    if (binance) {
        const venues::BinanceMarket market = capture.venue() == "binance-futures"
                                                 ? venues::BinanceMarket::kFutures
                                                 : venues::BinanceMarket::kSpot;
        venues::BinanceDepthDecoder decoder(spec, market);
        const SequencePolicy policy = decoder.policy();
        // Binance depth streams are diffs over a full book, not a top-N view,
        // so there is nothing to trim.
        Feed<venues::BinanceDepthDecoder> feed(capture.venue(), std::move(decoder), policy);
        return run_replay_with(feed, capture, options);
    }

    Feed<venues::KrakenBookDecoder> feed("kraken", venues::KrakenBookDecoder(spec),
                                         SequencePolicy::kStrictIncrement,
                                         static_cast<std::size_t>(inferred_depth));
    options.depth = inferred_depth;
    return run_replay_with(feed, capture, options);
}

void print_usage() {
    std::printf(
        "crossbook_verify - rebuild a book live and check it against the venue's own checksum\n"
        "\n"
        "Usage:\n"
        "  crossbook_verify [--venue kraken] [--symbol BTC/USD] [--seconds 30] [--capture f]\n"
        "  crossbook_verify --replay <capture> [--speed 1.0]\n"
        "\n"
        "Options:\n"
        "  --venue <name>     kraken | binance\n"
        "                     kraken verifies the book against the venue's CRC32.\n"
        "                     binance has no checksum: it fetches a REST snapshot,\n"
        "                     reconciles it with the diff stream, and verifies U/u\n"
        "                     continuity only. The verdict says which one you got.\n"
        "  --symbol <sym>     instrument, in the venue's own spelling (default: BTC/USD)\n"
        "  --depth <n>        book depth to subscribe to (default: 10)\n"
        "  --seconds <n>      run for n seconds; 0 runs until Ctrl-C (default: 30)\n"
        "  --capture <path>   also record the raw feed, for later replay\n"
        "  --replay <path>    verify a recorded capture instead of connecting\n"
        "  --speed <x>        replay open-loop at x times the recorded rate, and\n"
        "                     report latency percentiles measured against the schedule\n"
        "  --sweep            replay across a ladder of rates and report the\n"
        "                     rate-vs-latency curve and its saturation knee\n"
        "  --sweep-bound <ns> p99 bound in ns that defines the knee (default 100000)\n"
        "  --pin <n>          pin the replay to one CPU core, so migration is not\n"
        "                     read as latency\n"
        "  --realtime         raise priority for the measurement\n"
        "  --price-scale <n>  override the inferred price precision\n"
        "  --qty-scale <n>    override the inferred quantity precision\n"
        "  --stale-after <s>  invalidate the book if the venue's timestamps stop\n"
        "                     advancing for s seconds; 0 disables (default: 60)\n"
        "  --quiet            suppress the progress line\n"
        "\n"
        "Live runs reconnect on their own: a dropped socket, a peer close, or a\n"
        "connection that stays open and stops delivering are all outages, not\n"
        "reasons to stop. Each one discards the book and rebuilds it from a fresh\n"
        "snapshot, and the count and total downtime are reported at the end.\n"
        "\n"
        "Exits non-zero if any checksum mismatched, any frame failed to decode, or\n"
        "nothing was verified at all. A reconnect on its own is not a failure --\n"
        "it is a gap in observation, reported separately as a transport reset.\n");
}

}  // namespace

int main(int argc, char** argv) {
    Options options;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto value = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--venue") {
            options.venue = value("--venue");
        } else if (arg == "--symbol") {
            options.symbol = value("--symbol");
        } else if (arg == "--replay") {
            options.replay_path = value("--replay");
        } else if (arg == "--capture") {
            options.capture_path = value("--capture");
        } else if (arg == "--seconds") {
            options.seconds = std::atoi(value("--seconds"));
        } else if (arg == "--depth") {
            options.depth = std::atoi(value("--depth"));
        } else if (arg == "--price-scale") {
            options.price_scale = std::atoi(value("--price-scale"));
        } else if (arg == "--qty-scale") {
            options.qty_scale = std::atoi(value("--qty-scale"));
        } else if (arg == "--speed") {
            options.speed = std::atof(value("--speed"));
        } else if (arg == "--sweep") {
            options.sweep = true;
        } else if (arg == "--sweep-bound") {
            options.sweep_bound_ns = static_cast<std::uint64_t>(std::atoll(value("--sweep-bound")));
        } else if (arg == "--pin") {
            options.pin_core = std::atoi(value("--pin"));
        } else if (arg == "--stale-after") {
            options.stale_seconds = std::atoi(value("--stale-after"));
        } else if (arg == "--realtime") {
            options.realtime = true;
        } else if (arg == "--quiet") {
            options.quiet = true;
        } else {
            std::fprintf(stderr, "error: unknown option %.*s\n", static_cast<int>(arg.size()),
                         arg.data());
            print_usage();
            return 2;
        }
    }

    (void)std::signal(SIGINT, on_signal);
#ifdef SIGTERM
    (void)std::signal(SIGTERM, on_signal);
#endif

    if (!options.replay_path.empty()) {
        return run_replay(options);
    }
    if (options.venue == "kraken") {
        return run_kraken_live(options);
    }
    if (options.venue == "binance" || options.venue == "binance-futures") {
        // Binance publishes no checksum, so this path verifies continuity rather
        // than contents and says so in its own verdict. That is a weaker claim
        // than Kraken's and is reported as one — but it is the claim the venue
        // makes available, and leaving it unrunnable meant the REST-snapshot
        // half of the venue's contract had never executed at all.
        return run_binance_live(options);
    }
    std::fprintf(stderr, "error: unknown venue '%s'; try kraken or binance\n",
                 options.venue.c_str());
    return 2;
}
