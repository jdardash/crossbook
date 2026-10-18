// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Josh Dardashti
//
// Shared plumbing for the command-line tools.
//
// Deliberately not part of the library: this is operational policy — how long
// to wait, how many times to try — and policy belongs to the program making the
// decision, not to the protocol implementation underneath it.
//
// The *decisions* underneath that policy do live in the library, in
// `net/session.hpp`, because they are state machines with invariants and this
// file is not testable. What is here is the I/O loop that obeys them.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "crossbook/net/session.hpp"
#include "crossbook/net/websocket.hpp"

namespace crossbook::tools {

[[nodiscard]] inline std::int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Sleep for `delay_ns`, waking early for Ctrl-C or the run deadline.
///
/// Sliced rather than one long sleep: a 30 s backoff that ignores SIGINT makes
/// the process feel hung, and a run with a deadline must honour it during a
/// wait as much as during a read.
inline void interruptible_wait(std::int64_t delay_ns, const std::atomic<bool>* stop,
                               std::int64_t deadline_ns) {
    const std::int64_t wake_at = steady_now_ns() + delay_ns;
    while (steady_now_ns() < wake_at) {
        if (stop != nullptr && stop->load(std::memory_order_relaxed)) {
            return;
        }
        if (deadline_ns != 0 && steady_now_ns() >= deadline_ns) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

/// Connect, retrying with exponential backoff and jitter.
///
/// Not defensive padding. Venues throttle repeated connections from one address
/// — reconnecting in a tight loop after a disconnect is the behaviour that earns
/// the throttle in the first place — and a stall during the opening handshake is
/// what that throttling looks like from the client side. Backing off is the
/// documented way to behave, and a verifier that gives up on the first refused
/// connection cannot be pointed at a long run.
///
/// `stop` makes the wait interruptible: a Ctrl-C during a 30 s backoff should
/// end the process now, not half a minute from now.
///
/// `deadline_ns` bounds the whole thing, and it is not optional in practice.
/// Retrying forever is the right policy for a session that is meant to outlive
/// any single outage, but a run told to last 30 seconds must last 30 seconds
/// even when the venue is unreachable — otherwise `--seconds` silently stops
/// meaning anything and a CI job pointed at a blocked endpoint hangs rather
/// than failing. Measured the hard way against a geo-blocked venue: the first
/// version of this loop had no deadline and ran until it was killed.
[[nodiscard]] inline bool connect_with_backoff(net::WebSocketClient& client, const std::string& url,
                                               net::Backoff& backoff, net::SessionStats& stats,
                                               const std::atomic<bool>* stop = nullptr,
                                               bool quiet = false, std::int64_t deadline_ns = 0) {
    auto expired = [&] { return deadline_ns != 0 && steady_now_ns() >= deadline_ns; };
    for (;;) {
        if (stop != nullptr && stop->load(std::memory_order_relaxed)) {
            return false;
        }
        if (expired()) {
            return false;
        }
        if (client.connect(url)) {
            // Deliberately NOT resetting the backoff here. Completing a
            // handshake is not evidence the connection works; see
            // Backoff::reset_if_stable, which the session calls once the
            // session has actually held.
            ++stats.connects;
            return true;
        }
        ++stats.failed_attempts;
        if (backoff.exhausted()) {
            return false;
        }
        const std::int64_t delay_ns = backoff.next_delay_ns();
        if (!quiet) {
            std::fprintf(stderr, "connect attempt %d failed (%s); retrying in %.1fs\n",
                         backoff.attempts(), client.last_error().c_str(),
                         static_cast<double>(delay_ns) / 1e9);
        }
        interruptible_wait(delay_ns, stop, deadline_ns);
    }
}

/// A websocket session that survives the network.
///
/// Wraps `WebSocketClient` with the two things a long-running feed needs and the
/// raw client deliberately does not provide: reconnect-and-resubscribe after any
/// disconnect, and an application-level probe that notices a socket which is
/// still open and no longer delivering.
///
/// The contract that matters is `Outcome::kReconnected`. A book must never be
/// carried across an outage — the venue kept publishing while we were away, so
/// every level is now suspect and no later delete will ever arrive for a level
/// that was removed during the gap. The caller is required to invalidate and
/// re-snapshot when it sees that outcome, and it is a distinct return value
/// rather than a flag precisely so it cannot be ignored by accident.
class LiveSession {
public:
    struct Config {
        std::string url;
        /// Sent verbatim after every connect, including reconnects. A resubscribe
        /// that only happens on the first connect produces a socket that is open,
        /// healthy, and silent.
        std::string subscribe;
        net::BackoffPolicy backoff{};
        net::LivenessPolicy liveness{};
        bool busy_poll{false};
        bool quiet{false};
        /// How long a connection must hold before the backoff is forgiven. A
        /// peer that accepts and immediately drops otherwise resets the backoff
        /// on every attempt, and the reconnect loop runs flat out.
        std::int64_t stability_ns{10'000'000'000};  // 10 s
        /// Absolute steady-clock deadline for the whole run, or 0 for none.
        /// Bounds reconnect attempts as well as reads, so a `--seconds N` run
        /// against an unreachable venue ends at N seconds instead of retrying
        /// until someone kills it.
        std::int64_t deadline_ns{0};
    };

    enum class Outcome : std::uint8_t {
        /// `out` holds an application message.
        kMessage,
        /// Nothing arrived within the read timeout. Not an error; the caller's
        /// chance to check deadlines and print progress.
        kIdle,
        /// A new session was established after an outage. THE BOOK IS STALE:
        /// invalidate it and re-snapshot before reading it again.
        kReconnected,
        /// Could not reconnect within the policy, or the caller asked to stop.
        kStopped,
    };

    explicit LiveSession(Config config, const std::atomic<bool>* stop = nullptr)
        : config_(std::move(config)),
          stop_(stop),
          backoff_(config_.backoff),
          liveness_(config_.liveness) {}

    /// First connect and subscribe. False means it never came up at all, which
    /// is a different thing from an outage mid-run and is reported as such.
    [[nodiscard]] bool start() {
        if (!connect_with_backoff(client_, config_.url, backoff_, stats_, stop_, config_.quiet,
                                  config_.deadline_ns)) {
            return false;
        }
        return after_connect();
    }

    [[nodiscard]] Outcome poll(net::Event& out) {
        if (stop_ != nullptr && stop_->load(std::memory_order_relaxed)) {
            return Outcome::kStopped;
        }
        if (!connected_) {
            return reconnect();
        }

        const net::ReadStatus status = client_.poll(out);
        const std::int64_t now = steady_now_ns();
        note_inbound(now);

        switch (status) {
            case net::ReadStatus::kMessage:
                return Outcome::kMessage;

            case net::ReadStatus::kClose:
                if (!config_.quiet) {
                    std::fprintf(stderr, "\npeer closed (code %u); reconnecting\n",
                                 static_cast<unsigned>(out.close_code));
                }
                ++stats_.peer_closes;
                drop(now);
                return Outcome::kIdle;

            case net::ReadStatus::kNeedMore:
                return check_liveness(now);

            default:
                // kProtocolError, kMessageTooLarge, or a transport failure. The
                // connection is already down; this is an outage like any other,
                // not a reason to end a run that may have hours left in it.
                if (!config_.quiet) {
                    std::fprintf(stderr, "\ntransport error (%s); reconnecting\n",
                                 client_.last_error().c_str());
                }
                ++stats_.transport_errors;
                drop(now);
                return Outcome::kIdle;
        }
    }

    void close() {
        if (connected_) {
            client_.close();
            connected_ = false;
        }
    }

    [[nodiscard]] net::WebSocketClient& client() noexcept { return client_; }
    [[nodiscard]] const net::SessionStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool connected() const noexcept { return connected_; }

    /// Outages, printed next to whatever the run is claiming. See SessionStats:
    /// a match rate over a window that included four reconnects is a different
    /// statement from one over a window that did not.
    void print_summary() const {
        std::printf("connects             %llu (%llu reconnect%s)\n",
                    static_cast<unsigned long long>(stats_.connects),
                    static_cast<unsigned long long>(stats_.connects > 0 ? stats_.connects - 1 : 0),
                    stats_.connects == 2 ? "" : "s");
        if (stats_.failed_attempts != 0) {
            std::printf("failed attempts      %llu\n",
                        static_cast<unsigned long long>(stats_.failed_attempts));
        }
        if (stats_.connects > 1) {
            std::printf("downtime             %.3f s (longest outage %.3f s)\n",
                        static_cast<double>(stats_.downtime_ns) / 1e9,
                        static_cast<double>(stats_.longest_outage_ns) / 1e9);
        }
        std::printf("peer closes          %llu\n",
                    static_cast<unsigned long long>(stats_.peer_closes));
        std::printf("dead connections     %llu%s\n",
                    static_cast<unsigned long long>(stats_.dead_connections),
                    stats_.dead_connections != 0 ? "  (open socket, no data, no pong)" : "");
        if (stats_.transport_errors != 0) {
            std::printf("transport errors     %llu\n",
                        static_cast<unsigned long long>(stats_.transport_errors));
        }
        std::printf("keepalive pings      %llu sent, %llu answered\n",
                    static_cast<unsigned long long>(stats_.pings_sent),
                    static_cast<unsigned long long>(client_.stats().pongs_received));
    }

private:
    /// Any inbound byte is proof of life, which is stronger evidence than a pong
    /// and is why this watches the byte counter rather than the message counter.
    /// A venue that only sends heartbeats during a quiet market is alive, and a
    /// monitor keyed on application messages would kill it.
    void note_inbound(std::int64_t now) {
        const net::WebSocketStats& ws = client_.stats();
        if (ws.pongs_received != pongs_seen_) {
            pongs_seen_ = ws.pongs_received;
            liveness_.on_pong(now);
        }
        if (ws.bytes_received != bytes_seen_) {
            bytes_seen_ = ws.bytes_received;
            liveness_.on_data(now);
        }
    }

    [[nodiscard]] Outcome check_liveness(std::int64_t now) {
        switch (liveness_.poll(now)) {
            case net::LivenessAction::kSendPing:
                if (client_.send_ping()) {
                    liveness_.on_ping_sent(now);
                    ++stats_.pings_sent;
                }
                // A failed send leaves no probe outstanding on purpose: the next
                // poll asks again rather than starting a deadline on a ping that
                // never reached the wire.
                return Outcome::kIdle;

            case net::LivenessAction::kDeclareDead:
                // The socket is open, the kernel is content, and nothing has
                // arrived. Every metric downstream of the book is currently
                // reporting perfect health over frozen state, so the useful
                // thing to do is stop trusting the connection.
                if (!config_.quiet) {
                    std::fprintf(stderr,
                                 "\nconnection is open but dead (%.1fs silent, ping unanswered);"
                                 " reconnecting\n",
                                 static_cast<double>(liveness_.idle_ns(now)) / 1e9);
                }
                ++stats_.dead_connections;
                drop(now);
                return Outcome::kIdle;

            case net::LivenessAction::kOk:
                break;
        }
        return Outcome::kIdle;
    }

    void drop(std::int64_t now) {
        // Did this session last long enough to show the endpoint works?
        //
        // The distinction drives the throttle below, and it is NOT the same
        // question connect_with_backoff answers. In the flapping case the
        // connect succeeds every single time — the peer accepts the handshake
        // and then drops — so the backoff inside the connect loop never
        // advances and the reconnect runs flat out. Measured: 96 connects in
        // 25 seconds against a server doing exactly that. The delay therefore
        // has to be applied to the reconnect itself, not to a retry of a failed
        // connect.
        const std::int64_t uptime = now - connected_at_ns_;
        throttle_next_ = uptime < config_.stability_ns;
        backoff_.reset_if_stable(uptime, config_.stability_ns);
        client_.close();
        connected_ = false;
        disconnected_at_ns_ = now;
    }

    [[nodiscard]] Outcome reconnect() {
        if (throttle_next_) {
            // The last session did not hold. Back off before dialling again,
            // whether or not the dial itself would succeed.
            throttle_next_ = false;
            const std::int64_t delay_ns = backoff_.next_delay_ns();
            if (!config_.quiet && delay_ns > 0) {
                std::fprintf(stderr, "connection did not hold; waiting %.1fs before retrying\n",
                             static_cast<double>(delay_ns) / 1e9);
            }
            interruptible_wait(delay_ns, stop_, config_.deadline_ns);
            if (stop_ != nullptr && stop_->load(std::memory_order_relaxed)) {
                return Outcome::kStopped;
            }
            if (config_.deadline_ns != 0 && steady_now_ns() >= config_.deadline_ns) {
                return Outcome::kStopped;
            }
        }
        if (!connect_with_backoff(client_, config_.url, backoff_, stats_, stop_, config_.quiet,
                                  config_.deadline_ns)) {
            return Outcome::kStopped;
        }
        const std::int64_t now = steady_now_ns();
        if (disconnected_at_ns_ != 0) {
            stats_.record_outage(now - disconnected_at_ns_);
            disconnected_at_ns_ = 0;
        }
        if (!after_connect()) {
            // Subscribing failed on a socket that had just come up. Treat it as
            // another outage rather than a fatal error: the usual cause is a
            // venue still refusing traffic, and the backoff exists for exactly
            // that.
            ++stats_.transport_errors;
            drop(now);
            return Outcome::kIdle;
        }
        if (!config_.quiet) {
            std::fprintf(stderr, "reconnected; the book is stale and will be rebuilt\n");
        }
        return Outcome::kReconnected;
    }

    /// Subscribe and arm the liveness clock. Shared by the first connect and
    /// every reconnect, so the two cannot drift apart in what they set up.
    [[nodiscard]] bool after_connect() {
        if (!config_.subscribe.empty() && !client_.send_text(config_.subscribe)) {
            return false;
        }
        if (config_.busy_poll) {
            // After the subscribe: the handshake wants its generous timeout, the
            // steady state wants no kernel sleep at all.
            client_.set_read_timeout(0);
        }
        connected_ = true;
        connected_at_ns_ = steady_now_ns();
        // The counters live in the client and reset with it, so the deltas this
        // session watches must reset too. Without this the first poll after a
        // reconnect sees a decrease and never re-arms.
        bytes_seen_ = client_.stats().bytes_received;
        pongs_seen_ = client_.stats().pongs_received;
        liveness_.reset(steady_now_ns());
        return true;
    }

    Config config_;
    const std::atomic<bool>* stop_{nullptr};
    net::WebSocketClient client_;
    net::Backoff backoff_;
    net::LivenessMonitor liveness_;
    net::SessionStats stats_{};
    std::uint64_t bytes_seen_{0};
    std::uint64_t pongs_seen_{0};
    std::int64_t disconnected_at_ns_{0};
    std::int64_t connected_at_ns_{0};
    bool throttle_next_{false};
    bool connected_{false};
};

}  // namespace crossbook::tools
