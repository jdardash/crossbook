// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Josh Dardashti
//
// The point of these tests is that they exist at all.
//
// Reconnect and keepalive normally live inside an I/O loop, where the only way
// to exercise them is to unplug a cable, and so they are the parts of a feed
// handler most likely to be wrong in a way nobody discovers until the night they
// matter. `session.hpp` takes the clock and the socket out of both decisions
// specifically so the decisions can be asserted here, at full speed, with no
// sleeping and no network.

#include <catch2/catch_test_macros.hpp>

#include <set>
#include <vector>

#include "crossbook/net/session.hpp"

using namespace crossbook::net;

namespace {

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kSec = 1'000'000'000;

}  // namespace

// ---------------------------------------------------------------------------
// Backoff
// ---------------------------------------------------------------------------

TEST_CASE("the backoff ceiling doubles and then stops", "[session][backoff]") {
    Backoff b(BackoffPolicy{100 * kMs, 3'200 * kMs, 0});

    CHECK(b.ceiling_ns() == 100 * kMs);
    (void)b.next_delay_ns();
    CHECK(b.ceiling_ns() == 200 * kMs);
    (void)b.next_delay_ns();
    CHECK(b.ceiling_ns() == 400 * kMs);
    (void)b.next_delay_ns();
    CHECK(b.ceiling_ns() == 800 * kMs);
    (void)b.next_delay_ns();
    CHECK(b.ceiling_ns() == 1'600 * kMs);
    (void)b.next_delay_ns();
    CHECK(b.ceiling_ns() == 3'200 * kMs);

    // And from here it is pinned to the cap rather than continuing to double.
    for (int i = 0; i < 8; ++i) {
        (void)b.next_delay_ns();
        CHECK(b.ceiling_ns() == 3'200 * kMs);
    }
}

TEST_CASE("a long outage never overflows the ceiling", "[session][backoff]") {
    // The attempt counter is driven by how long the venue stays down, which is
    // not a bounded input. Computing the ceiling with a shift would be undefined
    // behaviour past the width of the type, and the symptom — a negative or tiny
    // delay after a long outage — is a reconnect storm at the worst moment.
    Backoff b(BackoffPolicy{kSec, 30 * kSec, 0});
    for (int i = 0; i < 10'000; ++i) {
        const std::int64_t ceiling = b.ceiling_ns();
        CHECK(ceiling > 0);
        CHECK(ceiling <= 30 * kSec);
        const std::int64_t delay = b.next_delay_ns();
        CHECK(delay >= 0);
        CHECK(delay <= 30 * kSec);
    }
}

TEST_CASE("every delay lies within its own ceiling", "[session][backoff]") {
    Backoff b(BackoffPolicy{100 * kMs, 10 * kSec, 0});
    for (int i = 0; i < 200; ++i) {
        const std::int64_t ceiling = b.ceiling_ns();
        const std::int64_t delay = b.next_delay_ns();
        CHECK(delay >= 0);
        CHECK(delay <= ceiling);
    }
}

TEST_CASE("jitter actually spreads the retries", "[session][backoff]") {
    // The property that matters is not "a random number appeared" but that two
    // clients backing off from the same outage do not arrive together. Without
    // jitter every draw at a given attempt is identical, so the distinct-value
    // count collapses to one and this test fails — which is the regression it
    // is here to catch.
    std::set<std::int64_t> seen;
    for (std::uint64_t seed = 0; seed < 64; ++seed) {
        Backoff b(BackoffPolicy{kSec, 30 * kSec, 0}, seed);
        (void)b.next_delay_ns();  // Advance to a ceiling wide enough to spread.
        (void)b.next_delay_ns();
        seen.insert(b.next_delay_ns());
    }
    CHECK(seen.size() > 32);
}

TEST_CASE("a seeded backoff is reproducible", "[session][backoff]") {
    // Jitter that cannot be replayed cannot be asserted on, and an off-by-one in
    // the ceiling then survives review because every run looks different.
    Backoff a(BackoffPolicy{kSec, 30 * kSec, 0}, 12345);
    Backoff b(BackoffPolicy{kSec, 30 * kSec, 0}, 12345);
    for (int i = 0; i < 20; ++i) {
        CHECK(a.next_delay_ns() == b.next_delay_ns());
    }
}

TEST_CASE("retrying forever is the default", "[session][backoff]") {
    // A market-data session that gives up during an outage is not there when the
    // venue comes back, which is the one moment it had to be.
    Backoff b;
    for (int i = 0; i < 1'000; ++i) {
        CHECK_FALSE(b.exhausted());
        (void)b.next_delay_ns();
    }
}

TEST_CASE("a bounded policy does stop", "[session][backoff]") {
    Backoff b(BackoffPolicy{kMs, kSec, 3});
    CHECK_FALSE(b.exhausted());
    (void)b.next_delay_ns();
    (void)b.next_delay_ns();
    CHECK_FALSE(b.exhausted());
    (void)b.next_delay_ns();
    CHECK(b.exhausted());
}

TEST_CASE("reset returns to the base delay", "[session][backoff]") {
    // Forgetting this is a real bug with a delayed symptom: a session up for a
    // week recovers from a 250 ms blip in 30 s, because the counter still holds
    // the last outage.
    Backoff b(BackoffPolicy{100 * kMs, 10 * kSec, 0});
    for (int i = 0; i < 10; ++i) {
        (void)b.next_delay_ns();
    }
    CHECK(b.ceiling_ns() == 10 * kSec);
    b.reset();
    CHECK(b.ceiling_ns() == 100 * kMs);
    CHECK(b.attempts() == 0);
}

// ---------------------------------------------------------------------------
// Liveness
// ---------------------------------------------------------------------------

TEST_CASE("a busy feed is never probed", "[session][liveness]") {
    // Keepalive on a feed that is already delivering is pure waste, and worse,
    // it puts a timeout on a connection that had no question hanging over it.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);
    for (std::int64_t t = 0; t < 600 * kSec; t += kSec) {
        m.on_data(t);
        CHECK(m.poll(t) == LivenessAction::kOk);
    }
    CHECK(m.pings_sent() == 0);
}

TEST_CASE("silence past the idle window asks for a ping", "[session][liveness]") {
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);

    CHECK(m.poll(9 * kSec) == LivenessAction::kOk);
    CHECK(m.poll(10 * kSec) == LivenessAction::kOk);  // Boundary is exclusive.
    CHECK(m.poll(10 * kSec + 1) == LivenessAction::kSendPing);
}

TEST_CASE("an open socket that stopped delivering is declared dead", "[session][liveness]") {
    // THE CASE THIS FILE EXISTS FOR. No FIN, no RST, nothing the kernel will
    // ever report: a middlebox dropped the flow and both ends still believe the
    // connection is up. Read timeouts do not fire, `connected()` stays true, and
    // the book freezes while every metric derived from it reports perfect
    // health. Only an unanswered application-level probe distinguishes this from
    // a quiet market.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);

    const std::int64_t probe_at = 11 * kSec;
    REQUIRE(m.poll(probe_at) == LivenessAction::kSendPing);
    m.on_ping_sent(probe_at);

    // While the probe is in flight we do not pile on more of them.
    CHECK(m.poll(probe_at + kSec) == LivenessAction::kOk);
    CHECK(m.poll(probe_at + 5 * kSec) == LivenessAction::kOk);
    CHECK(m.ping_outstanding());

    // Past the pong deadline, the verdict.
    CHECK(m.poll(probe_at + 5 * kSec + 1) == LivenessAction::kDeclareDead);

    // And it stays dead: this is a decision, not a transient.
    CHECK(m.poll(probe_at + 60 * kSec) == LivenessAction::kDeclareDead);
}

TEST_CASE("a pong clears the probe and the connection lives", "[session][liveness]") {
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);

    REQUIRE(m.poll(11 * kSec) == LivenessAction::kSendPing);
    m.on_ping_sent(11 * kSec);
    m.on_pong(12 * kSec);

    CHECK_FALSE(m.ping_outstanding());
    CHECK(m.pongs_seen() == 1);
    // The deadline the probe would have hit passes without incident.
    CHECK(m.poll(17 * kSec) == LivenessAction::kOk);
    // And the idle clock restarted from the pong, not from the last message.
    CHECK(m.poll(22 * kSec) == LivenessAction::kOk);
    CHECK(m.poll(22 * kSec + 1) == LivenessAction::kSendPing);
}

TEST_CASE("data answers the probe even when the venue ignores pings", "[session][liveness]") {
    // Some venues deprioritise or drop pings under load — exactly when dropping
    // a healthy connection is most expensive. Market data arriving is stronger
    // evidence of liveness than a pong, so it must clear the outstanding probe.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);

    REQUIRE(m.poll(11 * kSec) == LivenessAction::kSendPing);
    m.on_ping_sent(11 * kSec);
    m.on_data(13 * kSec);  // A book update, no pong in sight.

    CHECK_FALSE(m.ping_outstanding());
    CHECK(m.poll(17 * kSec) == LivenessAction::kOk);
    CHECK(m.pongs_seen() == 0);
}

TEST_CASE("a ping that failed to send starts no deadline", "[session][liveness]") {
    // `poll` asking for a probe and the probe actually reaching the wire are
    // different events. Collapsing them kills a healthy connection whenever the
    // send fails, which is why on_ping_sent is separate from the decision.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);

    REQUIRE(m.poll(11 * kSec) == LivenessAction::kSendPing);
    // Caller tried, the write failed, on_ping_sent is never called.
    CHECK_FALSE(m.ping_outstanding());
    CHECK(m.poll(100 * kSec) == LivenessAction::kSendPing);  // Still asking, not killing.
}

TEST_CASE("polling is pure", "[session][liveness]") {
    // A busy-polling caller hits this thousands of times per second. If poll
    // advanced any state, the decision would depend on how fast the loop runs
    // rather than on what the peer did.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);
    for (int i = 0; i < 1'000; ++i) {
        CHECK(m.poll(11 * kSec) == LivenessAction::kSendPing);
    }
    CHECK(m.pings_sent() == 0);
    CHECK_FALSE(m.ping_outstanding());
}

TEST_CASE("reset makes a reconnected session fresh", "[session][liveness]") {
    // A monitor carried across a reconnect without a reset judges the new
    // connection by the old one's last activity and kills it immediately.
    LivenessMonitor m(LivenessPolicy{10 * kSec, 5 * kSec});
    m.reset(0);
    REQUIRE(m.poll(11 * kSec) == LivenessAction::kSendPing);
    m.on_ping_sent(11 * kSec);
    REQUIRE(m.poll(20 * kSec) == LivenessAction::kDeclareDead);

    m.reset(20 * kSec);
    CHECK_FALSE(m.ping_outstanding());
    CHECK(m.poll(20 * kSec) == LivenessAction::kOk);
    CHECK(m.idle_ns(25 * kSec) == 5 * kSec);
}

TEST_CASE("a zeroed policy disables the probe rather than firing constantly",
          "[session][liveness]") {
    // Zero is the natural way to spell "off" for a timeout, and the failure mode
    // of getting it wrong is a ping every iteration of a busy-poll loop.
    LivenessMonitor m(LivenessPolicy{0, 0});
    m.reset(0);
    CHECK(m.poll(3'600 * kSec) == LivenessAction::kOk);

    LivenessMonitor no_deadline(LivenessPolicy{10 * kSec, 0});
    no_deadline.reset(0);
    REQUIRE(no_deadline.poll(11 * kSec) == LivenessAction::kSendPing);
    no_deadline.on_ping_sent(11 * kSec);
    CHECK(no_deadline.poll(3'600 * kSec) == LivenessAction::kOk);
}

// ---------------------------------------------------------------------------
// Accounting
// ---------------------------------------------------------------------------

TEST_CASE("outages accumulate and the longest is kept", "[session][stats]") {
    // These are the caveats on a published match rate. A run that lost nine
    // seconds of market did not observe the window an unqualified "100%
    // matched" implies, and nothing else in the process knows that.
    SessionStats s;
    s.record_outage(3 * kSec);
    s.record_outage(9 * kSec);
    s.record_outage(kSec);

    CHECK(s.downtime_ns == 13 * kSec);
    CHECK(s.longest_outage_ns == 9 * kSec);
}

TEST_CASE("a flapping peer does not reset the backoff", "[session][backoff]") {
    // MEASURED REGRESSION. Resetting on every successful connect looks right and
    // is wrong: a peer that accepts the handshake and immediately drops
    // completes a connect every time, so the counter never advances and the
    // reconnect loop runs flat out. Against a server doing exactly that, the
    // unconditional version produced 77 connects in 20 seconds.
    Backoff b(BackoffPolicy{100 * kMs, 10 * kSec, 0});

    for (int i = 0; i < 12; ++i) {
        (void)b.next_delay_ns();
        // The connection came up and died 50 ms later, far short of stable.
        b.reset_if_stable(50 * kMs, 10 * kSec);
    }
    // Escalated to the cap rather than sitting at the base delay.
    CHECK(b.ceiling_ns() == 10 * kSec);
    CHECK(b.attempts() == 12);
}

TEST_CASE("a session that held is forgiven", "[session][backoff]") {
    // The other half: a genuine blip after a healthy session must recover at the
    // base delay, not at whatever the last outage escalated to. Gating on
    // stability must not turn into never resetting.
    Backoff b(BackoffPolicy{100 * kMs, 10 * kSec, 0});
    for (int i = 0; i < 12; ++i) {
        (void)b.next_delay_ns();
    }
    REQUIRE(b.ceiling_ns() == 10 * kSec);

    b.reset_if_stable(6 * 3600 * kSec, 10 * kSec);  // Up for six hours.

    CHECK(b.ceiling_ns() == 100 * kMs);
    CHECK(b.attempts() == 0);
}

TEST_CASE("the stability boundary is inclusive", "[session][backoff]") {
    Backoff b(BackoffPolicy{100 * kMs, 10 * kSec, 0});
    (void)b.next_delay_ns();
    b.reset_if_stable(10 * kSec - 1, 10 * kSec);
    CHECK(b.attempts() == 1);
    b.reset_if_stable(10 * kSec, 10 * kSec);
    CHECK(b.attempts() == 0);
}
