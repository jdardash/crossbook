// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Josh Dardashti
//
// Staying connected: reconnect backoff and liveness, as pure state machines.
//
// A feed handler is judged on what it does at 03:00 when the socket drops, and
// the two failures that cost the most are opposite in shape:
//
//   1. THE SOCKET CLOSES AND THE PROCESS EXITS. The venue reset the connection,
//      an edge device recycled, a deploy drained a load balancer. Every one of
//      these is routine, and a handler that treats them as fatal has a match
//      rate that measures the network's good behaviour rather than the book's
//      correctness.
//
//   2. THE SOCKET STAYS OPEN AND STOPS DELIVERING. A NAT or firewall silently
//      drops the flow: no FIN, no RST, nothing the kernel will ever report. The
//      read loop blocks forever, the book freezes at whatever it last held, and
//      every health metric derived from it keeps reporting perfect. This is the
//      more dangerous of the two, because the first one is loud.
//
// Both are policy, not protocol, which is why they are not in `WebSocketClient`.
// But both are also *state machines with invariants worth pinning*, and the way
// this repository has repeatedly been burned is by controls that live only
// inside an I/O loop, where nothing can test whether they ever fire. So the
// decisions live here — pure, allocation-free, no clock of their own, no socket
// — and the I/O loop does what they say. The numbers stay with the caller.
//
// Neither class reads a clock. Time is always a parameter, because a state
// machine that calls `now()` internally can only be tested by sleeping, and a
// test that sleeps is a test that is flaky on a loaded machine.

#pragma once

#include <cstdint>
#include <random>
#include <string_view>

namespace crossbook::net {

// ---------------------------------------------------------------------------
// Reconnect backoff
// ---------------------------------------------------------------------------

/// How hard to try, and how politely.
struct BackoffPolicy {
    /// Delay ceiling for the first retry. Doubles per attempt from here.
    std::int64_t base_ns{250'000'000};  // 250 ms
    /// Cap. Without one the doubling reaches hours, and a feed that went down
    /// at 03:00 is still asleep when the desk opens.
    std::int64_t max_ns{30'000'000'000};  // 30 s
    /// 0 means retry forever, which is the right default for a market-data
    /// session: the alternative is a process that gives up during an outage and
    /// is not there when the venue comes back.
    int max_attempts{0};
};

/// Exponential backoff with full jitter.
///
/// The jitter is the part that is easy to leave out and expensive to omit. Every
/// client of a venue loses its connection at the same instant — that is what a
/// venue-side restart *is* — and undelayed or uniformly-delayed clients then
/// retry in lockstep, arriving as a synchronised burst. The venue's defence
/// against a synchronised burst is to throttle the source, so the un-jittered
/// reconnect earns exactly the rate limit it needs not to hit, at exactly the
/// moment it can least afford it. Full jitter — uniform over [0, ceiling] rather
/// than a fixed fraction — is the variant that spreads arrivals most evenly for
/// the same expected delay.
/// See https://aws.amazon.com/builders-library/timeouts-retries-and-backoff-with-jitter/
///
/// The generator is seeded explicitly rather than from a random device so a test
/// can pin the sequence. Jitter that cannot be reproduced cannot be asserted on,
/// and "it looked random" is how an off-by-one in the ceiling survives review.
class Backoff {
public:
    explicit Backoff(BackoffPolicy policy = {}, std::uint64_t seed = 0x9E3779B97F4A7C15ULL) noexcept
        : policy_(policy), rng_(seed) {}

    /// Delay before the next attempt, and consume one attempt.
    ///
    /// Returns a value in [0, ceiling] where ceiling is `base * 2^n` clamped to
    /// `max_ns`. Callers must check `exhausted()` first; calling past the limit
    /// keeps returning the capped delay rather than misbehaving.
    [[nodiscard]] std::int64_t next_delay_ns() noexcept {
        const std::int64_t ceiling = ceiling_ns();
        ++attempts_;
        if (ceiling <= 0) {
            return 0;
        }
        // Uniform over the closed interval: a zero delay is a legitimate draw
        // and is the fastest possible recovery from a one-off blip.
        std::uniform_int_distribution<std::int64_t> jitter(0, ceiling);
        return jitter(rng_);
    }

    /// The un-jittered ceiling the next draw will use. Exposed because a test
    /// asserting "the delay is bounded and grows" needs the bound, and because
    /// an operator reading a log wants to know the window, not one sample.
    [[nodiscard]] std::int64_t ceiling_ns() const noexcept {
        std::int64_t ceiling = policy_.base_ns;
        if (ceiling <= 0) {
            return 0;
        }
        // Shift by multiplication with an overflow guard rather than `<<`: the
        // attempt counter is driven by how long an outage lasts, which is not a
        // bounded input, and a shift past the width of the type is undefined
        // behaviour rather than a large number.
        for (int i = 0; i < attempts_; ++i) {
            if (ceiling > policy_.max_ns / 2) {
                return policy_.max_ns;
            }
            ceiling *= 2;
        }
        return ceiling > policy_.max_ns ? policy_.max_ns : ceiling;
    }

    /// True once `max_attempts` have been consumed. Always false when the policy
    /// says retry forever.
    [[nodiscard]] bool exhausted() const noexcept {
        return policy_.max_attempts > 0 && attempts_ >= policy_.max_attempts;
    }

    /// Call after a successful connect. Not calling it is a real bug: the next
    /// unrelated outage then starts at the capped delay instead of the base one,
    /// so a session that has been up for a week takes 30 s to recover from a
    /// blip that should have cost it 250 ms.
    void reset() noexcept { attempts_ = 0; }

    /// Reset only if the connection lasted long enough to count as working.
    ///
    /// CONNECTING IS NOT THE SAME AS BEING CONNECTED, and resetting on the
    /// former defeats the backoff entirely. A peer that accepts the handshake
    /// and immediately drops — a load balancer draining, a gateway rejecting
    /// after the upgrade, a venue shedding load — completes a connect every
    /// time, so an unconditional reset produces a flat-out reconnect loop with
    /// the backoff never advancing past its first rung.
    ///
    /// Measured, not theorised: against a server that dropped the connection
    /// straight after the handshake, an unconditional reset produced **77
    /// connects in 20 seconds** with a total measured downtime of 75 ms. Four
    /// connects a second is precisely the traffic that earns the rate limit the
    /// jitter above exists to avoid.
    ///
    /// So the attempt counter only clears once the session has demonstrated it
    /// can hold: a flapping peer keeps escalating toward the cap, and a genuine
    /// blip after a healthy session still recovers at the base delay.
    void reset_if_stable(std::int64_t uptime_ns, std::int64_t min_stable_ns) noexcept {
        if (uptime_ns >= min_stable_ns) {
            attempts_ = 0;
        }
    }

    [[nodiscard]] int attempts() const noexcept { return attempts_; }
    [[nodiscard]] const BackoffPolicy& policy() const noexcept { return policy_; }

private:
    BackoffPolicy policy_;
    std::mt19937_64 rng_;
    int attempts_{0};
};

// ---------------------------------------------------------------------------
// Liveness
// ---------------------------------------------------------------------------

/// When to probe a quiet connection, and when to give up on it.
struct LivenessPolicy {
    /// Silence this long means "quiet market, or dead socket, and we cannot
    /// tell". Probe rather than guess.
    ///
    /// The default is deliberately below the 60 s idle timeout common to venue
    /// websocket gateways: the probe should resolve the question while the
    /// connection is still alive to answer it.
    std::int64_t idle_before_ping_ns{15'000'000'000};  // 15 s
    /// An unanswered probe this long after it was sent means the path is gone.
    /// A websocket peer must answer a ping "as soon as practical" (RFC 6455
    /// 5.5.2), so an unanswered one is not slowness, it is absence.
    std::int64_t pong_timeout_ns{10'000'000'000};  // 10 s
};

/// What the I/O loop should do about the connection right now.
enum class LivenessAction : std::uint8_t {
    /// Recently heard from. Carry on.
    kOk,
    /// Quiet for `idle_before_ping_ns`. Send a ping; the answer settles it.
    kSendPing,
    /// A ping went unanswered for `pong_timeout_ns`. The socket is open and the
    /// path is dead. Tear it down and reconnect — waiting longer only extends
    /// the window in which a frozen book is served as current.
    kDeclareDead,
};

[[nodiscard]] constexpr std::string_view to_string(LivenessAction a) noexcept {
    switch (a) {
        case LivenessAction::kOk:
            return "ok";
        case LivenessAction::kSendPing:
            return "send_ping";
        case LivenessAction::kDeclareDead:
            return "declare_dead";
    }
    return "unknown";
}

/// Decides whether a connection that has gone quiet is still there.
///
/// The distinction this class exists to draw is between a quiet market and a
/// dead socket, which are byte-identical from the read loop's point of view: in
/// both cases nothing arrives. Only an application-level probe separates them,
/// and only a deadline on the answer converts the probe into a decision.
///
/// Any inbound traffic counts as proof of life, including the venue's own pings
/// and the pongs answering ours. That is why `on_data` is the broad signal and
/// `on_pong` merely also clears an outstanding probe: a busy feed must never
/// spend a byte on keepalive it does not need.
class LivenessMonitor {
public:
    explicit LivenessMonitor(LivenessPolicy policy = {}) noexcept : policy_(policy) {}

    /// Start (or restart) the clock. Call on connect, so a fresh session is not
    /// immediately judged against a zero timestamp.
    void reset(std::int64_t now_ns) noexcept {
        last_activity_ns_ = now_ns;
        ping_sent_ns_ = 0;
        ping_outstanding_ = false;
    }

    /// Anything at all arrived from the peer.
    void on_data(std::int64_t now_ns) noexcept {
        last_activity_ns_ = now_ns;
        // Inbound data answers the question the probe was asking, so a pong that
        // is still in flight is no longer interesting. Leaving the probe
        // outstanding here would declare a *busy* feed dead the moment a venue
        // chose not to answer pings — which some do under load, precisely when
        // dropping the connection is worst.
        ping_outstanding_ = false;
    }

    /// A pong arrived. Distinct from `on_data` only in intent; both clear the
    /// probe. Kept separate so a caller can count answered probes.
    void on_pong(std::int64_t now_ns) noexcept {
        ++pongs_;
        on_data(now_ns);
    }

    /// Record that the caller actually sent the ping we asked for. Separate from
    /// `poll` returning kSendPing because the send can fail, and a probe that
    /// was never transmitted must not start a timeout that will kill a healthy
    /// connection.
    void on_ping_sent(std::int64_t now_ns) noexcept {
        ping_sent_ns_ = now_ns;
        ping_outstanding_ = true;
        ++pings_;
    }

    /// The decision, given the current time.
    ///
    /// Pure: calling it twice with the same clock yields the same answer and
    /// changes nothing. The state advances on the `on_*` methods only, so a
    /// caller that polls in a spin loop does not accidentally consume anything.
    [[nodiscard]] LivenessAction poll(std::int64_t now_ns) const noexcept {
        if (ping_outstanding_) {
            if (policy_.pong_timeout_ns > 0 && now_ns - ping_sent_ns_ > policy_.pong_timeout_ns) {
                return LivenessAction::kDeclareDead;
            }
            // A probe is already in flight; sending more would not learn
            // anything the first one will not.
            return LivenessAction::kOk;
        }
        if (policy_.idle_before_ping_ns > 0 &&
            now_ns - last_activity_ns_ > policy_.idle_before_ping_ns) {
            return LivenessAction::kSendPing;
        }
        return LivenessAction::kOk;
    }

    /// Nanoseconds since anything was heard from the peer.
    [[nodiscard]] std::int64_t idle_ns(std::int64_t now_ns) const noexcept {
        return now_ns - last_activity_ns_;
    }

    [[nodiscard]] bool ping_outstanding() const noexcept { return ping_outstanding_; }
    [[nodiscard]] std::uint64_t pings_sent() const noexcept { return pings_; }
    [[nodiscard]] std::uint64_t pongs_seen() const noexcept { return pongs_; }
    [[nodiscard]] const LivenessPolicy& policy() const noexcept { return policy_; }

private:
    LivenessPolicy policy_;
    std::int64_t last_activity_ns_{0};
    std::int64_t ping_sent_ns_{0};
    std::uint64_t pings_{0};
    std::uint64_t pongs_{0};
    bool ping_outstanding_{false};
};

// ---------------------------------------------------------------------------
// Session accounting
// ---------------------------------------------------------------------------

/// What the connection did during a run.
///
/// This exists to be printed next to a match rate. A verification run that
/// silently reconnected four times and lost nine seconds of market did not
/// measure what an unqualified "100% of checksums matched" implies, and the
/// difference is invisible unless something counts it. Every field here is a
/// caveat on the headline number, which is why they are reported together.
struct SessionStats {
    /// Successful connects, including the first. `connects - 1` is the number
    /// of times the book had to be thrown away and rebuilt.
    std::uint64_t connects{0};
    /// Connect attempts that failed and were retried.
    std::uint64_t failed_attempts{0};
    /// Sessions ended by the peer closing cleanly.
    std::uint64_t peer_closes{0};
    /// Sessions ended by us, because a probe went unanswered on an open socket.
    /// Non-zero means the wedged-socket case is real on this path and not a
    /// theoretical one.
    std::uint64_t dead_connections{0};
    /// Sessions ended by a transport or protocol error.
    std::uint64_t transport_errors{0};
    std::uint64_t pings_sent{0};
    /// Total nanoseconds spent disconnected, summed over outages. The honest
    /// denominator for "how much of the window was actually observed".
    std::int64_t downtime_ns{0};
    /// Longest single outage, which is what a stale-data alarm would have to
    /// tolerate.
    std::int64_t longest_outage_ns{0};

    void record_outage(std::int64_t ns) noexcept {
        downtime_ns += ns;
        if (ns > longest_outage_ns) {
            longest_outage_ns = ns;
        }
    }
};

}  // namespace crossbook::net
