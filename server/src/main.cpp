// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "common/logger.hpp"
#include "game_data.hpp"
#include "proto/pref.pb.h"
#include "server.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <boost/system.hpp>
#include <docopt/docopt.h>
#include <exec/when_any.hpp>
#include <execpools/asio/asio_thread_pool.hpp>
#include <spdlog/async.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>
#include <sys/resource.h>

#include <algorithm>
#include <cerrno>
#include <coroutine>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <gsl/gsl>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pref {
namespace {

#ifdef PREF_SSL
#define PREF_SSL_OPTS " --cert=<path> --key=<path> --dh=<path>"
#else // PREF_SSL
#define PREF_SSL_OPTS ""
#endif // PREF_SSL

auto handleSignals(net::any_io_executor ex) -> task<>
{
    auto signals = SignalSet{std::move(ex), SIGINT, SIGTERM};
    const auto [result, signal] = co_await signals.async_wait();
    PREF_I("{}, signal: {} ({})", PREF_V(result), signal == SIGINT ? "SIGINT" : "SIGTERM", signal);
}

constexpr auto Usage = R"(
Usage:
    server <address> <port> [<data>] [--max-tables=<n>])" PREF_SSL_OPTS R"(

Options:
    -h --help           Show this screen.
    --max-tables=<n>    The most tables that play at once [default: 1024].
)";

// Argon2 takes ~70 ms and 64 MiB per check. Two threads keep a burst of logins (e.g. after a restart) moving, and cap
// what wrong passwords can cost at 128 MiB and two cores: the thread of the tables keeps its own. Most reconnects use
// the auth token and need no check at all.
constexpr auto PasswordCheckerThreads = 2U;
// One write at a time is all there is: the writes of the database are coalesced, and a second writer would only wait
// for the same file.
constexpr auto WriterThreads = 1U;

// The log is written on a thread of its own: the tables don't wait for the terminal.
// When the queue is full, the oldest lines go.
auto startLogging() -> void
{
    static constexpr auto QueueSize = std::size_t{8192};
    spdlog::init_thread_pool(QueueSize, 1);
    auto logger = std::make_shared<spdlog::async_logger>(
        "server",
        std::make_shared<spdlog::sinks::stdout_color_sink_mt>(),
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S][%^%l%$][%t][%!] %v");
    spdlog::flush_on(spdlog::level::err);
    pref::setLogLevel();
}

auto stopLogging() -> void
{
    if (const auto dropped = spdlog::thread_pool()->overrun_counter(); dropped > 0) {
        PREF_W("dropped log messages: {}", dropped);
    }
    spdlog::shutdown();
}

// Every player holds a socket: the server raises its limit of file descriptors and opens no more tables than fit
[[nodiscard]] auto fitTablesToFileDescriptors(const std::size_t maxTables) -> std::size_t
{
    auto limit = rlimit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        PREF_W("error: getrlimit: {}", std::strerror(errno));
        return maxTables;
    }
    const auto soft = limit.rlim_cur;
    limit.rlim_cur = limit.rlim_max;
    if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) {
        PREF_W("error: setrlimit: {}", std::strerror(errno));
        limit.rlim_cur = soft;
    }
    PREF_I("file descriptors, soft limit: {} (was {}), hard limit: {}", limit.rlim_cur, soft, limit.rlim_max);
    if (limit.rlim_cur == RLIM_INFINITY) { return maxTables; }
    // the listening socket, the database (with its log and index), the log, the connections that haven't taken a seat
    // yet
    static constexpr auto MinReserve = rlim_t{64};
    const auto reserve = std::max(MinReserve, limit.rlim_cur / 10);
    const auto fit = limit.rlim_cur > reserve ? (limit.rlim_cur - reserve) / NumberOfPlayers : 0;
    if (fit < maxTables) {
        PREF_W("the file descriptors are enough for {} tables of {}", fit, maxTables);
        return fit;
    }
    return maxTables;
}

auto runServer(const int argc, const char* const argv[]) -> int
{
    try {
        const auto args = docopt::docopt(Usage, {std::next(argv), std::next(argv, argc)});
        auto const address = net::ip::make_address(args.at("<address>").asString());
        auto const port = gsl::narrow<std::uint16_t>(args.at("<port>").asLong());
        const auto maxTables = fitTablesToFileDescriptors(gsl::narrow<std::size_t>(args.at("--max-tables").asLong()));
        PREF_I("{}", PREF_V(maxTables));
        auto store = GameStore{};
        if (args.contains("<data>") and args.at("<data>").isString()) {
            store = GameStore{args.at("<data>").asString()};
        } else {
            PREF_W("game data is not provided");
        }
        PREF_I("season: {}, lastGameId: {}", currentSeasonId(store.data), store.gameId);
        // The server is declared before the pools to outlive them: the sessions run on the thread of the pool.
        // The password checkers and the writer go first: what they finish is handed back to the pool.
        auto server = std::optional<Server>{};
        auto pool = execpools::asio_thread_pool{1};
        auto passwordCheckers = execpools::asio_thread_pool{PasswordCheckerThreads};
        auto writer = execpools::asio_thread_pool{WriterThreads};
        auto ex = pool.get_executor();
        server.emplace(ex, std::move(store), passwordCheckers.get_executor(), writer.get_executor());
        server->shared.maxTables = maxTables;
#ifdef PREF_SSL
        auto accept = createAcceptor(
            *server,
            loadCertificate(args.at("--cert").asString(), args.at("--key").asString(), args.at("--dh").asString()),
            {address, port});
#else // PREF_SSL
        auto accept = createAcceptor(*server, {address, port});
#endif // PREF_SSL
        auto sch = pool.get_scheduler();
        stdx::sync_wait(
            ex::when_any(
                stdx::starts_on(sch, std::move(accept)), //
                stdx::starts_on(sch, handleSignals(std::move(ex)))));
        PREF_I("shutdown");
        // on the thread of the pool, as everything else that touches the tables
        stdx::sync_wait(stdx::starts_on(sch, server->shutdown()));
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        PREF_DE(error);
    } catch (...) {
        PREF_E("error: unknown");
    }
    return EXIT_FAILURE;
}

} // namespace
} // namespace pref

auto main(const int argc, const char* const argv[]) -> int
{
    pref::startLogging();
    const auto result = pref::runServer(argc, argv);
    pref::stopLogging();
    return result;
}
