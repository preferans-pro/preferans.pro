// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/logger.hpp"
#include "table_id.hpp"

#if defined(__GNUC__) && !defined(__clang__)
// Optimized GCC builds report false null dereferences in Boost.Asio, Boost.Beast and stdexec.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnull-dereference"
#endif
#include <asioexec/use_sender.hpp>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <boost/asio/experimental/concurrent_channel.hpp> // IWYU pragma: keep
#include <boost/system.hpp>
#include <exec/repeat_effect_until.hpp>
#include <exec/task.hpp>
#include <exec/variant_sender.hpp>
#include <stdexec/execution.hpp>

#ifdef PREF_SSL
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/beast/websocket/ssl.hpp>
#endif // PREF_SSL

#include <array>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace net = boost::asio;
namespace beast = boost::beast;
namespace web = beast::websocket;
namespace sys = boost::system;
namespace ex = exec;
namespace stdx = stdexec;
namespace netx = asioexec;
using tcp = net::ip::tcp;

namespace boost::system {
// NOLINTNEXTLINE(readability-identifier-naming)
[[maybe_unused]] inline auto format_as(const error_code& error) -> std::string
{ return error.message(); }
} // namespace boost::system

namespace pref {

#ifdef PREF_SSL
using Stream = web::stream<net::ssl::stream<beast::tcp_stream>>;
#else // PREF_SSL
using Stream = netx::use_sender_t::as_default_on_t<web::stream<beast::tcp_stream>>;
#endif // PREF_SSL

// What a table sends to a connection: the table writes it on its strand, the connection reads it on its own
using Channel
    = netx::use_sender_t::as_default_on_t<net::experimental::concurrent_channel<void(sys::error_code, std::string)>>;
using ChannelPtr = std::shared_ptr<Channel>;
using SteadyTimer = net::as_tuple_t<netx::use_sender_t>::as_default_on_t<net::steady_timer>;
using Acceptor = netx::use_sender_t::as_default_on_t<tcp::acceptor>;
using SignalSet = net::as_tuple_t<netx::use_sender_t>::as_default_on_t<net::signal_set>;

template<class T = void>
using task = ex::task<T>; // NOLINT(readability-identifier-naming)

// A strand of the executor: what runs on it runs one at a time, on whatever thread of the pool is free
[[nodiscard]] inline auto makeStrand(const net::any_io_executor& executor) -> net::any_io_executor
{ return net::make_strand(executor); }

// The scheduler of an executor, a strand as a rule. A coroutine comes back to the scheduler it was started on after
// everything it waits for (`stdx::starts_on(scheduler, coroutine)`), and so do the ones it calls: that keeps the
// whole of it on the strand.
class StrandScheduler {
    // shared: the schedulers of stdexec are small and copied without throwing
    using Executor = std::shared_ptr<const net::any_io_executor>;

    template<typename Receiver>
    struct Operation {
        using operation_state_concept = stdx::operation_state_t;

        auto start() noexcept -> void
        {
            try {
                net::post(*executor, [this] { stdx::set_value(std::move(receiver)); });
            } catch (...) {
                stdx::set_error(std::move(receiver), std::current_exception());
            }
        }

        Executor executor;
        Receiver receiver;
    };

    struct Env {
        template<typename Tag>
        [[nodiscard]] auto query(stdx::get_completion_scheduler_t<Tag> /*query*/) const noexcept -> StrandScheduler
        { return StrandScheduler{executor}; }

        Executor executor;
    };

    struct Sender {
        using sender_concept = stdx::sender_t;
        using completion_signatures
            = stdx::completion_signatures<stdx::set_value_t(), stdx::set_error_t(std::exception_ptr)>;

        template<typename Receiver>
        [[nodiscard]] auto connect(Receiver receiver) const -> Operation<Receiver>
        { return {executor, std::move(receiver)}; }

        [[nodiscard]] auto get_env() const noexcept -> Env // NOLINT(readability-identifier-naming)
        { return {executor}; }

        Executor executor;
    };

    explicit StrandScheduler(Executor executor) noexcept
        : m_executor{std::move(executor)}
    {
    }

public:
    using scheduler_concept = stdx::scheduler_t;

    explicit StrandScheduler(net::any_io_executor executor)
        : m_executor{std::make_shared<const net::any_io_executor>(std::move(executor))}
    {
    }

    [[nodiscard]] auto schedule() const noexcept -> Sender
    { return {m_executor}; }

    [[nodiscard]] auto operator==(const StrandScheduler&) const noexcept -> bool = default;

private:
    Executor m_executor;
};

// The completion token of the operations of a stream of Beast: a WebSocket stream, or the TCP stream of the admin API.
// Beast keeps the executor of a completion handler for the idle timer and the keep-alive pings of the stream (and for
// the timeout of a TCP stream), so longer than the operation runs, while the executor of a `use_sender` handler refers
// to the state of its operation. The handlers are bound to the executor of the stream instead, which lives as long as
// the stream does.
template<typename BeastStream>
[[nodiscard]] auto useSender(BeastStream& stream)
{ return net::bind_executor(stream.get_executor(), netx::use_sender); }

// The stop of the server ends a connection (the read), but not what ends it properly: a task that gets a stop it didn't
// ask for unwinds without it. What runs in `unstoppable` runs to its end.
template<stdx::sender Sender>
[[nodiscard]] auto unstoppable(Sender&& sender)
{ return stdx::write_env(std::forward<Sender>(sender), stdx::prop{stdx::get_stop_token, stdx::never_stop_token{}}); }

inline constexpr auto PrintError = [](const std::string_view func, const std::exception_ptr& eptr) {
    const auto shouldSuppress = [](const std::string_view message) {
        static constexpr auto suppressed = std::to_array<std::string_view>(
            {"Connection reset by peer",
             "The WebSocket handshake",
             "bad method",
             "bad target",
             "bad version",
             "end of stream",
             "http request",
             "no shared cipher",
             "packet length too long",
             "ssl/tls alert handshake failure",
             "stream truncated",
             "unexpected body",
             "unexpected message",
             "unexpected record",
             "unknown protocol",
             "unsupported protocol",
             "version too low",
             "wrong version number"});
        return rng::any_of(suppressed, [message](const std::string_view text) { return message.contains(text); });
    };
    const auto logErr = [func, shouldSuppress](const auto& error) {
        if (not shouldSuppress(error)) { PREF_W("[{}] {}", func, PREF_V(error)); };
    };
    if (not eptr) {
        logErr("success");
        return;
    }
    try {
        std::rethrow_exception(eptr);
    } catch (const sys::system_error& error) {
        if (const auto code = error.code(); code == net::experimental::error::channel_cancelled
            or code == net::experimental::error::channel_closed
            or code == web::error::closed
            or code == net::error::operation_aborted) {
            PREF_D("[{}] {}", func, code.message());
            return;
        }
        logErr(error.code().message());
    } catch (const std::exception& error) {
        logErr(error.what());
    } catch (...) {
        logErr("unknown");
    }
};

inline constexpr auto Detached = [](const std::string_view func) {
    return [func](const std::exception_ptr& eptr) { return PrintError(func, eptr); };
};

#ifdef PREF_SSL
[[nodiscard]] inline auto loadCertificate(const fs::path& cert, const fs::path& key, const fs::path& dh)
    -> net::ssl::context
{
    auto ssl = net::ssl::context{net::ssl::context::tlsv12};
    ssl.set_options(
        net::ssl::context::default_workarounds | net::ssl::context::no_sslv2 | net::ssl::context::single_dh_use);
    ssl.use_certificate_chain_file(cert);
    ssl.use_private_key_file(key, net::ssl::context::file_format::pem);
    ssl.use_tmp_dh_file(dh);
    return ssl;
}
#endif // PREF_SSL

template<typename Rep, typename Period>
auto sleepFor(const std::chrono::duration<Rep, Period> duration, net::any_io_executor ex) -> task<>
{ co_await SteadyTimer{ex, duration}.async_wait(); }

// Runs the work on the executor `on` and completes with its result on the executor `back`
template<typename Work>
[[nodiscard]] auto runOn(const net::any_io_executor& on, net::any_io_executor back, Work work)
{
    return net::post(on, netx::use_sender)
        | stdx::then(std::move(work))
        | stdx::let_value([back = std::move(back)](auto& result) {
               return net::post(back, netx::use_sender) | stdx::then([&result] { return std::move(result); });
           });
}

inline auto sendToOne(const ChannelPtr& ch, std::string payload) -> task<>
{
    assert(ch);
    if (const auto [error] = co_await ch->async_send({}, std::move(payload), net::as_tuple); error) {
        if (error == net::experimental::error::channel_closed or error == net::experimental::error::channel_cancelled) {
            PREF_D("{}", error.message());
        } else {
            PREF_DW(error);
        }
    }
}

inline auto sendToMany(const std::span<const ChannelPtr> channels, std::string payload) -> task<>
{
    for (const auto& ch : channels) { co_await sendToOne(ch, payload); }
}

inline constexpr auto AnotherTabConnected = std::string_view{"Another tab connected"};
// The close of a connection whose session an administrator has ended: told why with `SessionEnded` before it
inline constexpr auto SessionEndedReason = std::string_view{"Session ended"};
// The close of the connection of a practice player who has missed a message: the client reconnects at once
inline constexpr auto OutOfSyncReason = std::string_view{"Out of sync"};

// Tells the connection to close its stream, with the reason
inline auto sendClose(const ChannelPtr ch, const std::string_view reason) -> task<>
{ co_await sendToOne(ch, std::string{"\0", 1}.append(reason)); }

// As `sendToOne` and `sendClose`, without waiting: nothing when the channel is full, as the one of a player whose
// connection is gone may be, or closed. Returns whether it is sent.
inline auto trySendToOne(const ChannelPtr& ch, std::string payload) -> bool
{ return ch and ch->try_send(sys::error_code{}, std::move(payload)); }

inline auto trySendClose(const ChannelPtr& ch, const std::string_view reason) -> bool
{ return trySendToOne(ch, std::string{"\0", 1}.append(reason)); }

struct Connection {
    Connection() = default;
    // NOLINTNEXTLINE(modernize-pass-by-value)
    explicit Connection(const ChannelPtr& channel)
        : ch{channel}
    {
    }

    auto closeStream(const TableId tableId) -> task<>
    {
        PREF_DD(tableId);
        assert(ch->is_open());
        co_await sendClose(ch, AnotherTabConnected);
    }

    // The wait for the player to come back, for `timeout` from now on; held from the start while the game is paused
    auto armReconnectTimer(const std::chrono::steady_clock::duration timeout, const bool isHeld) -> void
    {
        assert(reconnectTimer);
        reconnectLeft.reset();
        if (isHeld) {
            reconnectLeft = timeout;
            reconnectTimer->expires_at(std::chrono::steady_clock::time_point::max());
        } else {
            reconnectTimer->expires_after(timeout);
        }
    }

    // A pause of the game keeps what is left of the wait, and a resume (or the end of the game) gives it back. Both
    // wake the wait, which sees the new expiry of the timer and goes on.
    auto holdReconnectTimer() -> void
    {
        if (not reconnectTimer or reconnectLeft) { return; }
        const auto left = reconnectTimer->expiry() - std::chrono::steady_clock::now();
        // no wait, or its time has run out already
        if (left <= std::chrono::steady_clock::duration::zero()) { return; }
        armReconnectTimer(left, true);
    }

    auto resumeReconnectTimer() -> void
    {
        if (reconnectLeft) { armReconnectTimer(*reconnectLeft, false); }
    }

    auto cancelReconnectTimer(const TableId tableId) -> void
    {
        PREF_DD(tableId);
        assert(reconnectTimer);
        reconnectLeft.reset();
        // cancels the wait, and leaves nothing for a pause to hold
        reconnectTimer->expires_at({});
    }

    auto replaceChannel(const TableId tableId, const ChannelPtr& channel) -> void
    {
        PREF_DD(tableId);
        ch = channel;
        outOfSync = false;
    }

    ChannelPtr ch;
    // A message to the player of a practice table didn't fit in the channel: the client has a gap, and the connection
    // is being closed so that it comes back for the whole state (`sendToPracticePlayer`). Changed by the sends.
    mutable bool outOfSync{};
    std::optional<SteadyTimer> reconnectTimer;
    // What is left of the wait while a pause holds it: the timer never expires meanwhile
    std::optional<std::chrono::steady_clock::duration> reconnectLeft;
    std::int64_t disconnectedAt{}; // the clock of the data: since when the seat waits for the player, 0 while connected
};

inline auto sendOrClose(Stream& ws, std::string payload) -> task<bool>
{
    assert(not std::empty(payload));
    if (payload.front() == '\0') {
        if (ws.is_open()) {
            co_await ws.async_close({web::close_code::policy_error, payload.substr(1)}, useSender(ws));
        }
        co_return true;
    }
    // The other side may have closed the stream while the payload waited in the channel (the messages to a seat are
    // sent without waiting, `trySendToOne`): it is dropped, and so are the ones after it
    if (not ws.is_open()) {
        PREF_D("dropped: the stream is closed");
        co_return true;
    }
    co_await ws.async_write(net::buffer(payload), useSender(ws));
    co_return false;
}

inline auto payloadSender(Stream& ws, Channel& ch) -> stdx::sender auto
{
    PREF_D();
    return ex::repeat_effect_until(
        ch.async_receive()
        | stdx::let_value([&ws](std::string payload) { return sendOrClose(ws, std::move(payload)); })
        | stdx::upon_error([](const std::exception_ptr& error) {
              PrintError("payloadSender", error);
              return true;
          }));
}

} // namespace pref
