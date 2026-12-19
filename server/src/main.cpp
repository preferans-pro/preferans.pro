// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "admin.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "server.hpp"
#include "server_version.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <boost/system.hpp>
#include <docopt/docopt.h>
#include <exec/scope.hpp>
#include <exec/when_any.hpp>
#include <execpools/asio/asio_thread_pool.hpp>
#include <spdlog/async.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>
#include <sys/resource.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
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
#include <thread>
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
    server <address> <port> [<data>] [--max-tables=<n>] [--threads=<n>] [--admin-port=<n>])" PREF_SSL_OPTS R"(

Options:
    -h --help           Show this screen.
    --max-tables=<n>    The most tables that play at once [default: 1024].
    --threads=<n>       The game threads, which the tables run on (default: as many as the machine has, 4 at most).
    --admin-port=<n>    The port of the admin API (Prefadmin), on the loopback only (default: none, no admin API).
)";

// More game threads than this make the server no faster, as measured (the benchmark, `test_server "[.benchmark]"`,
// with PREF_BENCH_THREADS of 1, 2, 4, 8 and 16 on 8 cores, 1024 and 32768 tables): a deal of every table takes half
// the time on 4 threads, the same on 8 for 1.7 times the CPU, and longer on 16. The steps of a table are short, and
// beyond 4 threads they mostly wait for the one queue of the pool. Measure again when the pool or the steps change.
constexpr auto MaxDefaultThreads = 4U;

// The game threads are as many as the machine runs at once, up to `MaxDefaultThreads`, unless `--threads` says
// otherwise. The other threads aren't taken off that: they mostly wait (for the disk, for the lines of the log, for
// the server to stop), and the password checkers work only while somebody logs in with a password.
[[nodiscard]] auto defaultThreads() -> std::uint32_t
{ return std::clamp(std::thread::hardware_concurrency(), 1U, MaxDefaultThreads); }

#ifdef NDEBUG
constexpr auto BuildType = std::string_view{"release"};
#else // NDEBUG
constexpr auto BuildType = std::string_view{"debug (with assertions)"};
#endif // NDEBUG

// Argon2 takes ~70 ms and 64 MiB per check. Two threads keep a burst of logins (e.g. after a restart) moving, and cap
// what wrong passwords can cost at 128 MiB and two cores, which the game threads share with them meanwhile. Most
// reconnects use the auth token and need no check at all.
constexpr auto PasswordCheckerThreads = 2U;
// One write at a time is all there is: the writes of the database are coalesced, and a second writer would only wait
// for the same file.
constexpr auto WriterThreads = 1U;
constexpr auto LogThreads = 1UZ;

// The log is written on a thread of its own: the tables don't wait for the terminal.
// When the queue is full, the oldest lines go. The latest lines, of the level info and above, are kept for the admin
// API as well (the ring that is returned).
auto startLogging() -> std::shared_ptr<LogRing>
{
    static constexpr auto QueueSize = std::size_t{8192};
    spdlog::init_thread_pool(QueueSize, LogThreads);
    auto ring = std::make_shared<LogRing>();
    ring->set_level(spdlog::level::info);
    const auto sinks = std::vector<spdlog::sink_ptr>{std::make_shared<spdlog::sinks::stdout_color_sink_mt>(), ring};
    auto logger = std::make_shared<spdlog::async_logger>(
        "server",
        std::begin(sinks),
        std::end(sinks),
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S][%^%l%$][%t][%!] %v");
    spdlog::flush_on(spdlog::level::err);
    pref::setLogLevel();
    return ring;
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
    const auto fit = limit.rlim_cur > reserve ? (limit.rlim_cur - reserve) / MaxPlayers : 0;
    if (fit < maxTables) {
        PREF_W("the file descriptors are enough for {} tables of {}", fit, maxTables);
        return fit;
    }
    return maxTables;
}

// "5m" for whole minutes, "3s" for whole seconds, "1500ms" otherwise
[[nodiscard]] auto formatTime(const std::chrono::milliseconds time) -> std::string
{
    if (const auto minutes = std::chrono::duration_cast<std::chrono::minutes>(time); minutes == time and time > 0ms) {
        return fmt::format("{}m", minutes.count());
    }
    if (const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(time); seconds == time) {
        return fmt::format("{}s", seconds.count());
    }
    return fmt::format("{}ms", time.count());
}

auto runServer(const int argc, const char* const argv[], std::shared_ptr<LogRing> logRing) -> int
{
    try {
        const auto args = docopt::docopt(Usage, {std::next(argv), std::next(argv, argc)});
        auto const address = net::ip::make_address(args.at("<address>").asString());
        auto const port = gsl::narrow<std::uint16_t>(args.at("<port>").asLong());
        const auto requestedMaxTables = gsl::narrow<std::size_t>(args.at("--max-tables").asLong());
        const auto maxTables = fitTablesToFileDescriptors(requestedMaxTables);
        const auto isThreadsSet = args.at("--threads").isString();
        const auto threads
            = isThreadsSet ? std::max(1U, gsl::narrow<std::uint32_t>(args.at("--threads").asLong())) : defaultThreads();
        auto store = GameStore{};
        if (args.contains("<data>") and args.at("<data>").isString()) {
            store = GameStore{args.at("<data>").asString()};
        } else {
            PREF_W("game data is not provided");
        }
        PREF_I("season: {}, lastGameId: {}", currentSeasonId(store.data), store.gameId);
        // The pool of the game threads is declared before the server to outlive it: the strands of the server, of
        // its tables and of the connections are made of the pool. The game threads are stopped before anything else
        // goes, the server first of all: the sessions that run on them work with it. What the password checkers and
        // the writer finish after that is dropped.
        auto pool = execpools::asio_thread_pool{threads};
        auto server = std::optional<Server>{};
        auto passwordCheckers = execpools::asio_thread_pool{PasswordCheckerThreads};
        auto writer = execpools::asio_thread_pool{WriterThreads};
        auto ex = pool.get_executor();
        auto stopGameThreads = ex::scope_guard{[ex]() noexcept {
            auto& gameThreads = net::query(ex, net::execution::context);
            gameThreads.stop();
            gameThreads.join();
        }};
        server.emplace(ex, std::move(store), passwordCheckers.get_executor(), writer.get_executor());
        server->shared.maxTables = maxTables;
        auto admin = AdminContext{ex};
        admin.log = std::move(logRing);
        admin.gameThreads = threads;
        // logged, and kept for the admin API
        const auto configure = [&admin](std::string line) {
            PREF_I("configuration: {}", line);
            admin.configuration.push_back(std::move(line));
        };
        dealServerVersion = std::string{ServerVersion};
        // the start of every run is in the data: a session still open from the run before ended by it at the latest
        server->shared.store.recordEvent(makeEvent(event_kind::ServerStart, {}, {}, {}, std::string{BuildType}));
        // What this run of the server works with: decided here, at startup, on the machine it runs on, not where it
        // was built
#ifdef PREF_SSL
        constexpr auto Ssl = "on";
#else // PREF_SSL
        constexpr auto Ssl = "off";
#endif // PREF_SSL
        configure(
            fmt::format(
                "listens on {}:{}, SSL: {}, build: {}, version: {}",
                address.to_string(),
                port,
                Ssl,
                BuildType,
                ServerVersion));
        configure(
            fmt::format(
                "data: {}",
                std::empty(server->shared.store.path) ? "none, nothing is stored"
                                                      : server->shared.store.path.string()));
        configure(
            fmt::format(
                "game threads: {} ({}), the machine runs {} at once",
                threads,
                isThreadsSet ? "--threads" : fmt::format("by default, {} at most", MaxDefaultThreads),
                std::thread::hardware_concurrency()));
        configure(
            fmt::format(
                "password checker threads: {}, writer threads: {}, log threads: {}",
                PasswordCheckerThreads,
                WriterThreads,
                LogThreads));
        configure(
            fmt::format(
                "max tables: {} (--max-tables: {}), players at most: {}",
                maxTables,
                requestedMaxTables,
                maxTables * MaxPlayers));
        configure(
            fmt::format(
                "pause between the deals: {}, time to reconnect: {}, the data is written {} after a change",
                formatTime(server->dealPause),
                formatTime(server->reconnectTimeout),
                formatTime(server->shared.saveDelay)));
        configure(
            fmt::format(
                "time of a turn: {}, bonus time per game: {}, losing on time: -{} MMR",
                formatTime(server->clockRules.turn),
                formatTime(server->clockRules.bonus),
                server->clockRules.penalty));
        // on the loopback only: the administrators log in with their password, which goes in the clear
        auto adminAcceptor = std::optional<Acceptor>{};
        if (args.at("--admin-port").isString()) {
            const auto adminPort = gsl::narrow<std::uint16_t>(args.at("--admin-port").asLong());
            adminAcceptor.emplace(server->ex, tcp::endpoint{net::ip::address_v4::loopback(), adminPort});
            configure(fmt::format("admin API: on 127.0.0.1:{}", adminPort));
        } else {
            configure("admin API: none (--admin-port)");
        }
#ifdef PREF_SSL
        auto accept = createAcceptor(
            *server,
            loadCertificate(args.at("--cert").asString(), args.at("--key").asString(), args.at("--dh").asString()),
            {address, port});
#else // PREF_SSL
        auto accept = createAcceptor(*server, {address, port});
#endif // PREF_SSL
        auto sch = pool.get_scheduler();
        // a signal, or the admin API that is asked to stop the server, stops the acceptors
        stdx::sync_wait(
            ex::when_any(
                stdx::starts_on(sch, std::move(accept)),
                stdx::starts_on(sch, handleSignals(ex)),
                stdx::starts_on(sch, runAdmin(*server, admin, std::move(adminAcceptor)))));
        PREF_I("shutdown");
        // on the pool, as everything else that touches the tables
        stdx::sync_wait(stdx::starts_on(sch, server->shutdown()));
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        PREF_DC(error);
    } catch (...) {
        PREF_C("error: unknown");
    }
    return EXIT_FAILURE;
}

} // namespace
} // namespace pref

auto main(const int argc, const char* const argv[]) -> int
{
    auto logRing = pref::startLogging();
    const auto result = pref::runServer(argc, argv, std::move(logRing));
    pref::stopLogging();
    return result;
}
