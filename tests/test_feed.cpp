// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Josh Dardashti
//
// The recovery state machine.
//
// The property under test throughout is not "does it notice a problem" but
// "does it refuse to keep going after noticing". A feed handler that detects a
// gap and then applies the next update produces a book that looks entirely
// plausible and is wrong in ways nothing downstream can see.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

#include "crossbook/feed.hpp"
#include "crossbook/venues/binance.hpp"
#include "crossbook/venues/kraken.hpp"

using namespace crossbook;
using namespace crossbook::venues;

namespace {

using KrakenFeed = Feed<KrakenBookDecoder, ArrayBook>;
using BinanceFeed = Feed<BinanceDepthDecoder, ArrayBook>;

KrakenFeed make_kraken() {
    return KrakenFeed("kraken", KrakenBookDecoder(InstrumentSpec{"BTC/USD", 1, 8}),
                      SequencePolicy::kStrictIncrement);
}

BinanceFeed make_binance(BinanceMarket market = BinanceMarket::kSpot) {
    BinanceDepthDecoder decoder(InstrumentSpec{"BTCUSDT", 2, 8}, market);
    const SequencePolicy policy = decoder.policy();
    return BinanceFeed("binance", std::move(decoder), policy);
}

/// A Kraken snapshot whose checksum is left for the caller to fill in.
std::string kraken_snapshot(std::uint32_t checksum) {
    return std::string(R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD",)") +
           R"("asks":[{"price":45283.6,"qty":0.30000000}],)" +
           R"("bids":[{"price":45283.5,"qty":0.50000000}],)" + R"("checksum":)" +
           std::to_string(checksum) + R"(,"timestamp":"2026-07-31T12:00:00.000000Z")" + "}]}";
}

/// The checksum Kraken would publish for the book that snapshot produces.
std::uint32_t expected_snapshot_checksum() {
    ArrayBook book(InstrumentSpec{"BTC/USD", 1, 8});
    book.apply(Side::kAsk, Price{452836}, Qty{30'000'000});
    book.apply(Side::kBid, Price{452835}, Qty{50'000'000});
    return kraken_checksum(book);
}

std::string binance_update(std::uint64_t first, std::uint64_t final_id,
                           std::string_view price = "45283.50",
                           std::string_view qty = "0.50000000") {
    return std::string(R"({"e":"depthUpdate","E":1,"s":"BTCUSDT","U":)") + std::to_string(first) +
           R"(,"u":)" + std::to_string(final_id) + R"(,"b":[[")" + std::string(price) + R"(",")" +
           std::string(qty) + R"("]],"a":[]})";
}

}  // namespace

// ---------------------------------------------------------------------------
// The core safety property
// ---------------------------------------------------------------------------

TEST_CASE("a feed serves nothing until it has a snapshot", "[feed]") {
    auto feed = make_binance();
    CHECK_FALSE(feed.synced());
    CHECK(feed.handle(binance_update(1, 2)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());
    CHECK(feed.book().bids().size() == 0);
}

TEST_CASE("a gap stops the feed and keeps it stopped", "[feed]") {
    // The failure that costs money is not the dropped message. It is applying
    // the next one anyway.
    auto feed = make_binance();

    const std::string snapshot =
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})";
    const DecodedMessage& snap = feed.decoder().decode_snapshot(snapshot);
    REQUIRE(snap.ok());
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    REQUIRE(feed.synced());

    REQUIRE(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);

    // Drop update 106: jump straight to 108.
    CHECK(feed.handle(binance_update(108, 110)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());

    // Everything after must also refuse, however well-formed and contiguous
    // with each other those later messages are.
    CHECK(feed.handle(binance_update(111, 112)) == FeedStatus::kNeedsSnapshot);
    CHECK(feed.handle(binance_update(113, 114)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());

    CHECK(feed.divergences().count(DivergenceKind::kSequenceGap) == 1);
    CHECK(feed.stats().resyncs_requested >= 1);
}

TEST_CASE("a fresh snapshot restores service after a gap", "[feed]") {
    auto feed = make_binance();
    const DecodedMessage& first = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(first) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(108, 110)) == FeedStatus::kNeedsSnapshot);

    const DecodedMessage& second = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":200,"bids":[["45283.50","2.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(second) == FeedStatus::kApplied);
    CHECK(feed.synced());
    CHECK(feed.handle(binance_update(198, 205)) == FeedStatus::kApplied);
}

TEST_CASE("a snapshot replaces the book rather than merging into it", "[feed]") {
    // Applying a snapshot onto stale state leaves levels the venue has no
    // reason to ever delete, because it does not know you invented them.
    auto feed = make_binance();
    const DecodedMessage& first = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["100.00","1.00000000"],["99.00","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(first) == FeedStatus::kApplied);
    REQUIRE(feed.book().bids().size() == 2);

    const DecodedMessage& second = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":200,"bids":[["50.00","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(second) == FeedStatus::kApplied);

    CHECK(feed.book().bids().size() == 1);  // Not 3.
    Level best{};
    REQUIRE(feed.book().best(Side::kBid, best));
    CHECK(best.price.ticks == 5000);
}

TEST_CASE("stale duplicates are discarded without breaking sync", "[feed]") {
    // Normal while draining the buffer captured during a snapshot fetch. These
    // must not be mistaken for gaps.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);

    CHECK(feed.handle(binance_update(90, 95)) == FeedStatus::kIgnored);
    CHECK(feed.synced());
    CHECK(feed.divergences().count(DivergenceKind::kSequenceGap) == 0);
    CHECK(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);
}

// ---------------------------------------------------------------------------
// Checksum verification
// ---------------------------------------------------------------------------

TEST_CASE("a correct Kraken checksum verifies", "[feed][kraken]") {
    auto feed = make_kraken();
    const std::uint32_t good = expected_snapshot_checksum();

    CHECK(feed.handle(kraken_snapshot(good)) == FeedStatus::kApplied);
    CHECK(feed.synced());
    CHECK(feed.stats().checksums_verified == 1);
    CHECK(feed.stats().checksum_mismatches == 0);
    CHECK(feed.match_rate() == 1.0);
}

TEST_CASE("a wrong Kraken checksum forces a resnapshot", "[feed][kraken]") {
    // The book disagrees with the exchange's own arithmetic. Continuing to
    // serve it is the one thing that must not happen.
    auto feed = make_kraken();
    CHECK(feed.handle(kraken_snapshot(0xDEADBEEF)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());
    CHECK(feed.stats().checksum_mismatches == 1);
    CHECK(feed.divergences().count(DivergenceKind::kChecksumMismatch) == 1);
}

TEST_CASE("a checksum mismatch records the payload that produced it", "[feed][kraken]") {
    // "expected X, got Y" without the input is not debuggable at 3am.
    auto feed = make_kraken();
    (void)feed.handle(kraken_snapshot(0xDEADBEEF));

    REQUIRE(feed.divergences().entries().size() == 1);
    const Divergence& d = feed.divergences().entries().front();
    CHECK(d.kind == DivergenceKind::kChecksumMismatch);
    CHECK(d.venue == "kraken");
    CHECK(d.expected == 0xDEADBEEFULL);
    CHECK(d.actual == expected_snapshot_checksum());
    CHECK_FALSE(d.detail.empty());  // The checksum payload.
    CHECK(d.detail.find("452836") != std::string::npos);
}

TEST_CASE("match rate reflects verified updates", "[feed][kraken]") {
    auto feed = make_kraken();
    const std::uint32_t good = expected_snapshot_checksum();
    for (int i = 0; i < 4; ++i) {
        REQUIRE(feed.handle(kraken_snapshot(good)) == FeedStatus::kApplied);
    }
    CHECK(feed.divergences().verified() == 4);
    CHECK(feed.match_rate() == 1.0);

    (void)feed.handle(kraken_snapshot(0xBADBAD));
    CHECK(feed.match_rate() < 1.0);
    CHECK(feed.match_rate() > 0.7);
}

TEST_CASE("an empty match rate is not evidence of correctness", "[feed]") {
    // A fresh log reports 1.0 because nothing has failed. Callers must check
    // that something was actually verified before believing it.
    auto feed = make_binance();
    CHECK(feed.match_rate() == 1.0);
    CHECK(feed.divergences().verified() == 0);  // The number that matters.
}

// ---------------------------------------------------------------------------
// Malformed input and staleness
// ---------------------------------------------------------------------------

TEST_CASE("a malformed frame is rejected without disturbing the book", "[feed]") {
    // A garbled frame says nothing about whether the book is still correct, so
    // it must not trigger an unnecessary resync — but it must be recorded.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    const std::uint64_t hash_before = feed.book().state_hash();

    CHECK(feed.handle(R"({"e":"depthUpdate","U":1,"u":2,"b":[[)") == FeedStatus::kRejected);
    CHECK(feed.book().state_hash() == hash_before);
    CHECK(feed.synced());
    CHECK(feed.stats().rejected == 1);
}

TEST_CASE("a precision change is recorded with the offending token", "[feed]") {
    auto feed = make_kraken();
    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);

    // price_scale is 1; this update carries two decimals.
    constexpr std::string_view frame =
        R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",)"
        R"("timestamp":"2026-07-31T12:00:01.000000Z",)"
        R"("bids":[{"price":45283.55,"qty":0.50000000}]}]})";
    CHECK(feed.handle(frame) == FeedStatus::kRejected);
    CHECK(feed.divergences().count(DivergenceKind::kPrecisionLoss) == 1);
    CHECK(feed.divergences().entries().back().detail == "45283.55");
}

TEST_CASE("heartbeats are ignored and do not count as activity", "[feed]") {
    auto feed = make_kraken();
    CHECK(feed.handle(R"({"channel":"heartbeat"})") == FeedStatus::kIgnored);
    CHECK(feed.stats().ignored == 1);
    CHECK_FALSE(feed.synced());
}

TEST_CASE("a silent feed goes stale", "[feed]") {
    // A quiet market and a dead socket look identical from the book alone.
    // Serving a ten-minute-old book as current is its own kind of wrong.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);

    const Timestamp last = feed.book().last_update();
    CHECK_FALSE(feed.check_staleness(last + 1'000'000, 5'000'000'000));  // 1ms later: fine.
    CHECK(feed.check_staleness(last + 60'000'000'000, 5'000'000'000));   // 60s later: stale.
    CHECK_FALSE(feed.synced());
    CHECK(feed.divergences().count(DivergenceKind::kStaleFeed) == 1);
}

TEST_CASE("a silent Kraken feed goes stale", "[feed][kraken][staleness]") {
    // check_staleness was STRUCTURALLY DEAD on Kraken: the decoder never parsed
    // the RFC3339 timestamp, so msg.ts was always 0, so last_ts_ stayed 0, so
    // the `last_ts_ == 0` guard returned false on every call. An hour of silence
    // left synced() true and nothing in the divergence log. The only staleness
    // test used Binance, which does parse its event time, so CI was green.
    auto feed = make_kraken();
    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);

    const Timestamp last = feed.book().last_update();
    REQUIRE(last != 0);  // The precondition the whole check depends on.

    CHECK_FALSE(feed.check_staleness(last + 1'000'000, 5'000'000'000));  // 1ms later: fine.
    CHECK(feed.check_staleness(last + 3'600'000'000'000, 5'000'000'000));  // An hour: stale.
    CHECK_FALSE(feed.synced());
    CHECK(feed.divergences().count(DivergenceKind::kStaleFeed) == 1);
}

TEST_CASE("a venue error is recorded, not counted as a heartbeat", "[feed][error]") {
    // MessageKind::kVenueError existed and was never produced, and the feed
    // lumped it in with kIgnored. A subscription rejected for an unknown pair
    // therefore looked exactly like a quiet market: the feed never synced, and
    // nothing anywhere said why.
    auto feed = make_kraken();
    const std::string frame =
        R"({"error":"Subscription failed: unknown pair","method":"subscribe",)"
        R"("success":false,"req_id":7})";

    CHECK(feed.handle(frame) == FeedStatus::kRejected);
    CHECK(feed.stats().venue_errors == 1);
    CHECK(feed.stats().ignored == 0);  // Not a heartbeat.
    REQUIRE(feed.divergences().count(DivergenceKind::kVenueError) == 1);
    CHECK(feed.divergences().entries().back().detail == "Subscription failed: unknown pair");
    CHECK_FALSE(feed.synced());
}

TEST_CASE("a Binance venue error is recorded too", "[feed][binance][error]") {
    auto feed = make_binance();
    CHECK(feed.handle(R"({"code":-1121,"msg":"Invalid symbol."})") == FeedStatus::kRejected);
    CHECK(feed.stats().venue_errors == 1);
    REQUIRE(feed.divergences().count(DivergenceKind::kVenueError) == 1);
    CHECK(feed.divergences().entries().back().detail == "Invalid symbol.");
}

TEST_CASE("a foreign symbol never reaches the book", "[feed][symbol]") {
    // End to end over the routing fix: the frame from the audit, fed to a
    // BTCUSDT feed. It used to be applied, leaving a 3000.00 bid that the venue
    // has no reason to ever delete.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    const std::uint64_t hash_before = feed.book().state_hash();

    const std::string foreign =
        R"({"stream":"ethusdt@depth","data":{"e":"depthUpdate","E":1,"s":"ETHUSDT",)"
        R"("U":98,"u":105,"b":[["3000.00","7.00000000"]],"a":[]}})";
    CHECK(feed.handle(foreign) == FeedStatus::kIgnored);
    CHECK(feed.book().state_hash() == hash_before);
    CHECK(feed.book().bids().size() == 1);
    CHECK(feed.synced());

    // And the matching symbol still applies, so routing did not just mute the
    // feed entirely.
    CHECK(feed.handle(binance_update(101, 105)) == FeedStatus::kApplied);
}

TEST_CASE("match rate measures agreement with the exchange, not frame quality", "[feed]") {
    // match_rate() divided verified_ by (verified_ + EVERY divergence kind),
    // so malformed frames and stale-feed markers counted as the exchange
    // disagreeing with us. One verified snapshot then nine junk frames reported
    // 0.10 with zero checksum mismatches: 90% claimed disagreement, when
    // everything actually compared agreed.
    auto feed = make_kraken();
    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);
    REQUIRE(feed.divergences().verified() == 1);

    for (int i = 0; i < 9; ++i) {
        CHECK(feed.handle(R"({"channel":"book","type":"update","data":[[)") ==
              FeedStatus::kRejected);
    }

    CHECK(feed.stats().checksum_mismatches == 0);
    CHECK(feed.divergences().count(DivergenceKind::kMalformedMessage) == 9);
    CHECK(feed.match_rate() == 1.0);  // Nothing compared, disagreed.

    // The junk is not swept under the rug — it is counted and listed, which is
    // where a caller looks for it.
    CHECK(feed.divergences().total_recorded() == 9);
    CHECK(feed.divergences().entries().size() == 9);

    // And a real disagreement still moves the number.
    (void)feed.handle(kraken_snapshot(0xBADBAD));
    CHECK(feed.stats().checksum_mismatches == 1);
    CHECK(feed.match_rate() == 0.5);  // One matched, one did not.
}

TEST_CASE("invalidate forces recovery on reconnect", "[feed]") {
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);

    feed.invalidate();
    CHECK_FALSE(feed.synced());
    CHECK(feed.handle(binance_update(106, 110)) == FeedStatus::kNeedsSnapshot);
}

TEST_CASE("futures and spot feeds disagree on the same frame", "[feed][binance]") {
    // End-to-end confirmation that the continuity contracts really are
    // different, carried all the way from the decoder into the feed.
    const std::string frame =
        R"({"e":"depthUpdate","E":1,"s":"BTCUSDT","U":999,"u":110,"pu":105,)"
        R"("b":[["45283.50","1.00000000"]],"a":[]})";
    const std::string snapshot =
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})";

    auto spot = make_binance(BinanceMarket::kSpot);
    const DecodedMessage& s1 = spot.decoder().decode_snapshot(snapshot);
    REQUIRE(spot.apply_snapshot(s1) == FeedStatus::kApplied);
    REQUIRE(spot.handle(binance_update(98, 105)) == FeedStatus::kApplied);
    // Spot requires U == 106; it is 999.
    CHECK(spot.handle(frame) == FeedStatus::kNeedsSnapshot);

    auto futures = make_binance(BinanceMarket::kFutures);
    const DecodedMessage& s2 = futures.decoder().decode_snapshot(snapshot);
    REQUIRE(futures.apply_snapshot(s2) == FeedStatus::kApplied);
    REQUIRE(futures.handle(
                R"({"e":"depthUpdate","E":1,"s":"BTCUSDT","U":98,"u":105,"pu":97,)"
                R"("b":[["45283.50","1.00000000"]],"a":[]})") == FeedStatus::kApplied);
    // Futures only requires pu == 105, which holds.
    CHECK(futures.handle(frame) == FeedStatus::kApplied);
}

TEST_CASE("stats account for every frame", "[feed]") {
    auto feed = make_kraken();
    (void)feed.handle(R"({"channel":"heartbeat"})");
    (void)feed.handle(kraken_snapshot(expected_snapshot_checksum()));
    (void)feed.handle(R"(not json at all)");

    const FeedStats& s = feed.stats();
    CHECK(s.frames == 3);
    CHECK(s.ignored == 1);
    CHECK(s.applied == 1);
    CHECK(s.rejected == 1);
    CHECK(s.snapshots_applied == 1);
}

// ---------------------------------------------------------------------------
// Snapshot decode failure
// ---------------------------------------------------------------------------

TEST_CASE("a snapshot that failed to decode is refused, not applied as empty",
          "[feed][snapshot]") {
    // apply_snapshot never consulted msg.ok(). A truncated REST body therefore
    // cleared the book, applied nothing, and set synced_ = true: an empty book
    // reporting itself as current. Everything downstream — best bid, executable
    // size, the consolidated view — then reads a book that says the market is
    // empty and says it with confidence.
    auto feed = make_binance();
    const DecodedMessage& good = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(good) == FeedStatus::kApplied);
    REQUIRE(feed.book().bids().size() == 1);

    const DecodedMessage& truncated =
        feed.decoder().decode_snapshot(R"({"lastUpdateId":200,"bids":[["45283.50",)");
    REQUIRE_FALSE(truncated.ok());

    CHECK(feed.apply_snapshot(truncated) == FeedStatus::kRejected);
    CHECK(feed.book().bids().size() == 1);  // Untouched, not cleared.
    CHECK(feed.stats().rejected >= 1);
    CHECK(feed.divergences().count(DivergenceKind::kMalformedMessage) >= 1);
}

TEST_CASE("a spot feed recovers from a resync instead of looping", "[feed][spot]") {
    // End to end over the sequence anchor: after a gap the buffer is dropped
    // and the stream necessarily resumes at lastUpdateId + 1. Under a
    // futures-shaped anchor that read as a fresh gap, so every recovery
    // demanded another snapshot and the feed never came back.
    auto feed = make_binance();
    const DecodedMessage& first = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(first) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(101, 105)) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(108, 110)) == FeedStatus::kNeedsSnapshot);

    const DecodedMessage& second = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":200,"bids":[["45283.50","2.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(second) == FeedStatus::kApplied);

    // The realistic resumption, not a hand-picked straddling event.
    CHECK(feed.handle(binance_update(201, 205)) == FeedStatus::kApplied);
    CHECK(feed.handle(binance_update(206, 210)) == FeedStatus::kApplied);
    CHECK(feed.synced());
    CHECK(feed.divergences().count(DivergenceKind::kSequenceGap) == 1);
}

TEST_CASE("a level the book refuses is counted and logged, not evaporated",
          "[feed][reject]") {
    // BasicL2Book::apply rejects a negative quantity because the checksum takes
    // the magnitude and therefore cannot catch a sign flip: -5 and +5 produce
    // byte-identical CRC32. That rejection used to return into nothing - the
    // level vanished, no counter moved, and the book silently lacked something
    // the venue had told it about. The feed is the only layer that can say so.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    REQUIRE(feed.stats().levels_rejected == 0);
    const std::uint64_t before = feed.book().state_hash();

    // A negative quantity on the wire. parse_fixed accepts the sign, so this
    // reaches the book exactly as a decoder sign bug would.
    const auto status = feed.handle(
        R"({"e":"depthUpdate","E":1,"s":"BTCUSDT","U":101,"u":105,)"
        R"("b":[["45283.00","-5.00000000"]],"a":[]})");
    INFO("status=" << to_string(status));

    CHECK(feed.stats().levels_rejected == 1);
    CHECK(feed.book().state_hash() == before);  // Refused, not stored.
    CHECK(feed.divergences().count(DivergenceKind::kMalformedMessage) >= 1);
}

// ---------------------------------------------------------------------------
// Transport outages
// ---------------------------------------------------------------------------

TEST_CASE("a reconnect discards the book and demands a snapshot", "[feed][transport]") {
    // The venue kept publishing while we were away. A level deleted during the
    // outage will never be deleted again, so anything carried across the gap is
    // a phantom that no later message can clear and nothing downstream can see.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);
    REQUIRE(feed.synced());

    feed.on_transport_reset();

    CHECK_FALSE(feed.synced());
    // And it stays stopped: the next update is refused rather than applied on
    // top of state that predates the gap.
    CHECK(feed.handle(binance_update(106, 110)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());
}

TEST_CASE("a reconnect is not counted as the venue disagreeing", "[feed][transport]") {
    // THE DISTINCTION THIS API EXISTS FOR. crossbook_verify exits non-zero when
    // resyncs_requested is non-zero, because a resync means the book was found
    // to be wrong. An outage does not mean that. Routing reconnects through
    // invalidate() would make a 24-hour run's exit status report the network's
    // behaviour rather than the book's, and an operator then learns to ignore
    // the one signal the tool exists to produce.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(98, 105)) == FeedStatus::kApplied);

    feed.on_transport_reset();

    CHECK(feed.stats().transport_resets == 1);
    CHECK(feed.stats().resyncs_requested == 0);
    CHECK(feed.divergences().count(DivergenceKind::kTransportReset) == 1);
    CHECK(feed.divergences().count(DivergenceKind::kStaleFeed) == 0);
    CHECK(feed.divergences().count(DivergenceKind::kSequenceGap) == 0);
}

TEST_CASE("an outage does not move the match rate", "[feed][transport][kraken]") {
    // The match rate's denominator is updates actually compared against the
    // exchange. An outage compares nothing, so it must not appear in either
    // term — otherwise a flaky network reads as a book that disagrees with the
    // venue, which is precisely the claim this library is about.
    auto feed = make_kraken();
    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);
    REQUIRE(feed.stats().checksums_verified == 1);
    const double before = feed.match_rate();

    feed.on_transport_reset();

    CHECK(feed.match_rate() == before);
    CHECK(feed.stats().checksum_mismatches == 0);
    CHECK(feed.stats().checksums_verified == 1);
}

TEST_CASE("a resubscribe snapshot brings the book back after an outage",
          "[feed][transport][kraken]") {
    // Recovery has to actually complete, not merely be demanded. Kraken answers
    // a fresh subscribe with a snapshot, which is what makes reconnect-and-
    // resubscribe a working recovery on this venue.
    auto feed = make_kraken();
    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);

    feed.on_transport_reset();
    REQUIRE_FALSE(feed.synced());

    REQUIRE(feed.handle(kraken_snapshot(expected_snapshot_checksum())) == FeedStatus::kApplied);
    CHECK(feed.synced());
    CHECK(feed.stats().checksum_mismatches == 0);
    CHECK(feed.stats().snapshots_applied == 2);
}

TEST_CASE("a reset before any snapshot is harmless", "[feed][transport]") {
    // A connection that drops during the opening handshake resets a feed that
    // never synced. It must not pretend a book was lost.
    auto feed = make_binance();
    REQUIRE_FALSE(feed.synced());
    feed.on_transport_reset();
    CHECK_FALSE(feed.synced());
    CHECK(feed.stats().transport_resets == 1);
    CHECK(feed.stats().resyncs_requested == 0);
}

// ---------------------------------------------------------------------------
// The Binance snapshot procedure
// ---------------------------------------------------------------------------

TEST_CASE("the event straddling lastUpdateId must survive the snapshot fetch",
          "[feed][binance][snapshot]") {
    // THE ORDERING BUG THE LIVE RUNNER IS BUILT TO AVOID, pinned offline.
    //
    // Binance's documented procedure says open the stream first and buffer,
    // then fetch the REST snapshot. The reason is this event: the one whose
    // [U, u] range contains lastUpdateId + 1. It is normally in flight while the
    // HTTP request is, and it is the only event that can bridge the snapshot to
    // the live stream.
    //
    // Here it is delivered after the snapshot is applied — which is exactly what
    // happens when frames queue in the kernel receive buffer during the fetch —
    // and it must be accepted.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);

    // Queued during the fetch, entirely below the snapshot: dropped in silence.
    CHECK(feed.handle(binance_update(95, 99)) == FeedStatus::kIgnored);
    // The straddling event: U=100 <= 101 <= u=103.
    CHECK(feed.handle(binance_update(100, 103)) == FeedStatus::kApplied);
    // And the stream continues from there.
    CHECK(feed.handle(binance_update(104, 108)) == FeedStatus::kApplied);
    CHECK(feed.synced());
    CHECK(feed.sequence().stats().gaps_detected == 0);
}

TEST_CASE("dropping the straddling event costs the book, not one update",
          "[feed][binance][snapshot]") {
    // The failure mode of fetching the snapshot BEFORE opening the stream, or of
    // discarding frames that arrive while the fetch is in flight. Losing the
    // bridging event is not a missing update — the next event cannot straddle
    // either, so the feed demands another snapshot and the same race repeats.
    // A resync loop on a stream with no gap in it.
    auto feed = make_binance();
    const DecodedMessage& snap = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(snap) == FeedStatus::kApplied);

    // The straddling event (100..103) never arrives. The next one begins past
    // the anchor and cannot bridge the gap.
    CHECK(feed.handle(binance_update(104, 108)) == FeedStatus::kNeedsSnapshot);
    CHECK_FALSE(feed.synced());
    CHECK(feed.sequence().stats().gaps_detected == 1);
}

TEST_CASE("a refetched snapshot recovers the book after a gap", "[feed][binance][snapshot]") {
    // What the live runner does on kNeedsSnapshot: fetch again, apply, resume.
    // Worth asserting because the spot anchor is `lastUpdateId + 1` and the
    // first event after any resync starts exactly there — the case a
    // futures-shaped anchor rejects, which is how the original resync loop got
    // in.
    auto feed = make_binance();
    const DecodedMessage& first = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":100,"bids":[["45283.50","1.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(first) == FeedStatus::kApplied);
    REQUIRE(feed.handle(binance_update(104, 108)) == FeedStatus::kNeedsSnapshot);

    const DecodedMessage& second = feed.decoder().decode_snapshot(
        R"({"lastUpdateId":200,"bids":[["45283.50","2.00000000"]],"asks":[]})");
    REQUIRE(feed.apply_snapshot(second) == FeedStatus::kApplied);

    // The modal shape after a resync: the stream resumes at exactly anchor.
    CHECK(feed.handle(binance_update(201, 205)) == FeedStatus::kApplied);
    CHECK(feed.synced());
}
