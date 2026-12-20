// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "admin.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "live_state.hpp"
#include "server.hpp"
#include "server_version.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <boost/system.hpp>
#include <docopt/docopt.h>
#include <exec/scope.hpp>
#include <exec/when_any.hpp>
#include <execpools/asio/asio_thread_pool.hpp>
#include <fcntl.h>
#include <spdlog/async.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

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
#include <fstream>
#include <gsl/gsl>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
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

auto handleSignals(SignalSet& signals) -> task<>
{
    const auto [result, signal] = co_await signals.async_wait();
    PREF_I("{}, signal: {} ({})", PREF_V(result), signal == SIGINT ? "SIGINT" : "SIGTERM", signal);
}

// SIGINT and SIGTERM stay handled until the process is gone. Asio puts the default action of a signal back when the
// last signal set that has it is destroyed, and the server's own goes before its threads and the database do: a
// second signal that came then (the SIGTERM of run.sh after Ctrl+C) killed a server that had saved its tables and
// was about to exit with 0. This set is never destroyed and never waited on, so such a signal does nothing.
auto keepSignalsHandled() -> void
{
    static auto* const context = new net::io_context{};
    static auto* const signals = new net::signal_set{*context, SIGINT, SIGTERM};
    std::ignore = signals;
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

// The snapshot of the tables is taken out of the data before the tables are back in the memory (see `runServer`). For
// that while a copy of it is next to the data, `<data>.live-state-restoring`, made before the snapshot is taken out
// and for its owner only: it has the cards of the games that go on. It goes once every table is back. Otherwise it
// stays, as `<data>.live-state-not-restored` (one file: the latest takes the place of the one before, which the log
// tells), and is what tells why a game is lost: of a snapshot that was discarded or restored in part, and of a start
// that ended while it was restoring (the next start finds the copy).
[[nodiscard]] auto restoringPath(const std::string& dataPath) -> std::string
{ return dataPath + ".live-state-restoring"; }

[[nodiscard]] auto notRestoredPath(const std::string& dataPath) -> std::string
{ return dataPath + ".live-state-not-restored"; }

// Returns whether the copy is there, whole: a part of one is taken away again
[[nodiscard]] auto writeLiveStateCopy(const std::string& path, std::string_view liveState) -> bool
{
    static constexpr auto OwnerOnly = mode_t{S_IRUSR | S_IWUSR};
    // told before anything else is called: with the error as it is
    const auto tell = [&path](const std::string_view what) {
        PREF_E("restore: no copy of the live-state snapshot in {}, {}: {}", path, what, std::strerror(errno));
    };
    const auto fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, OwnerOnly);
    if (fd < 0) {
        tell("open");
        return false;
    }
    // a file that was there already has the mode it had
    auto isWritten = ::fchmod(fd, OwnerOnly) == 0;
    if (not isWritten) { tell("chmod"); }
    while (isWritten and not std::empty(liveState)) {
        const auto written = ::write(fd, std::data(liveState), std::size(liveState));
        if (written < 0 and errno == EINTR) { continue; }
        if (written < 0) {
            tell("write");
            isWritten = false;
        } else {
            liveState.remove_prefix(gsl::narrow_cast<std::size_t>(written));
        }
    }
    // on the disk before the snapshot is taken out of the data, which is written through at once
    if (isWritten and ::fsync(fd) != 0) {
        tell("fsync");
        isWritten = false;
    }
    if (::close(fd) != 0 and isWritten) {
        tell("close");
        isWritten = false;
    }
    if (not isWritten) {
        // (the next start takes a part that stays for the copy of a start that ended early)
        if (::unlink(path.c_str()) != 0 and errno != ENOENT) {
            PREF_W("restore: a part of the copy stays in {}: {}", path, std::strerror(errno));
        }
        return false;
    }
    // And its name, which is the directory's to keep. A directory that can't be asked for that (not every file system
    // lets it) leaves a copy that a kill of the server doesn't take, and a power cut may.
    const auto directory = std::filesystem::path{path}.parent_path();
    const auto dirFd = ::open(std::empty(directory) ? "." : directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0 or ::fsync(dirFd) != 0) {
        PREF_W("restore: the name of {} may not be on the disk yet: {}", path, std::strerror(errno));
    }
    if (dirFd >= 0) { ::close(dirFd); }
    return true;
}

// `told` is how the snapshot came to be kept. Returns whether the copy has the name it is kept by: one that can't be
// given it stays where it was made, in the place of the copy of the next start.
[[nodiscard]] auto keepLiveStateCopy(const std::string& dataPath, const std::string_view told) -> bool
{
    const auto from = restoringPath(dataPath);
    const auto to = notRestoredPath(dataPath);
    auto error = std::error_code{};
    const auto isReplaced = std::filesystem::exists(to, error);
    if (::rename(from.c_str(), to.c_str()) == 0) {
        PREF_E(
            "restore: {}the live-state snapshot is kept in {}{}",
            told,
            to,
            isReplaced ? ", in place of the one that was kept there before" : "");
        return true;
    }
    PREF_E(
        "restore: {}the live-state snapshot is kept in {} ({} can't be its name: {})",
        told,
        from,
        to,
        std::strerror(errno));
    return false;
}

auto removeLiveStateCopy(const std::string& dataPath) -> void
{
    const auto path = restoringPath(dataPath);
    if (::unlink(path.c_str()) != 0) {
        PREF_W("restore: the copy of the live-state snapshot stays in {}: {}", path, std::strerror(errno));
    }
}

// What the file has, or nothing when it can't be read
[[nodiscard]] auto readFile(const std::string& path) -> std::optional<std::string>
{
    auto file = std::ifstream{path, std::ios::binary};
    if (not file) { return std::nullopt; }
    // (a stream takes nothing put into it for a failure: an empty file is looked for first)
    if (file.peek() == std::ifstream::traits_type::eof()) {
        return file.bad() ? std::nullopt : std::optional{std::string{}};
    }
    auto contents = std::ostringstream{};
    contents << file.rdbuf();
    if (file.bad() or not contents.good()) { return std::nullopt; }
    return std::move(contents).str();
}

// A copy that is there when the server starts is of a start that ended while it was restoring the tables: the server
// was killed, or it died of what the snapshot had. With no snapshot in the data the tables are lost, and the copy
// tells which. With the very snapshot of the copy still in the data, that start ended before it took it out (with a
// part of it there, while it was making the copy): nothing is lost, and the copy made of it now takes the place of
// the one that is there. With another snapshot in the data, that start stopped of an error and saved the tables it
// had restored by then (`stopOnError` in `runServer`): the others are lost, and the copy, which has them all, is kept
// as well. Returns whether the place of the copy is free for the one of this start: a copy that is kept and can't be
// given its name stays where it is (it used to be written over, after the log had said that it was kept).
[[nodiscard]] auto keepLeftLiveStateCopy(const std::string& dataPath, const std::optional<std::string>& liveState)
    -> bool
{
    const auto path = restoringPath(dataPath);
    auto error = std::error_code{};
    if (not std::filesystem::exists(path, error)) {
        if (not error) { return true; }
        // not known to be free
        PREF_W("restore: {} can't be looked for: {}", path, error.message());
        return false;
    }
    // (a start before this one, not the one before: a copy that couldn't be given its name is found again)
    auto told = std::string_view{"a start before this one ended while it was restoring the tables: "};
    if (liveState) {
        const auto copy = readFile(path);
        if (copy and liveState->starts_with(*copy)) { return true; }
        // a copy that can't be read isn't known to be the snapshot: it is kept
        if (not copy) { told = "a start before this one left a copy that can't be read: "; }
    }
    return keepLiveStateCopy(dataPath, told);
}

// The exit status of a server that has stopped as it was told to, with not everything saved (`Server::shutdown`).
// It isn't the one of a server that failed: the unit of the deployment starts a server again that failed, and leaves
// one alone that was stopped (`RestartPreventExitStatus` in `scripts/deploy.sh`: keep the two the same). An
// administrator who stops the server to work on its data doesn't find it running again.
constexpr auto ExitNotSaved = 3;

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
        // The sockets first. A server that can't listen (a port is taken, the certificate can't be read) stops here
        // with an error, and has changed nothing: the tables the run before saved are in the data for the next start.
        // On the loopback only: the administrators log in with their password, which goes in the clear.
        const auto adminPort = args.at("--admin-port").isString()
            ? std::optional{gsl::narrow<std::uint16_t>(args.at("--admin-port").asLong())}
            : std::nullopt;
        auto adminAcceptor = std::optional<Acceptor>{};
        if (adminPort) {
            adminAcceptor.emplace(server->ex, tcp::endpoint{net::ip::address_v4::loopback(), *adminPort});
        }
#ifdef PREF_SSL
        auto ssl
            = loadCertificate(args.at("--cert").asString(), args.at("--key").asString(), args.at("--dh").asString());
#endif // PREF_SSL
        auto acceptor = Acceptor{server->ex, tcp::endpoint{address, port}};
        // The signals next, before the saved tables are taken out of the data: one that comes from here on is kept
        // for `handleSignals`, and the server then stops as it always does, with the tables saved again. (Until
        // here a signal ends the process at once, which has changed nothing yet.)
        auto signals = SignalSet{ex, SIGINT, SIGTERM};
        keepSignalsHandled();
        // the start of every run is in the data: a session still open from the run before ended by it at the latest
        const auto loadedLastEventId = server->shared.store.eventId;
        const auto rawLiveState = std::exchange(server->shared.store.loadedLiveState, std::nullopt);
        server->shared.store.recordEvent(makeEvent(event_kind::ServerStart, {}, {}, {}, std::string{BuildType}));
        const auto dataPath = server->shared.store.path.string();
        const auto isPlaceFree = std::empty(dataPath) or keepLeftLiveStateCopy(dataPath, rawLiveState);
        if (rawLiveState and not isPlaceFree) {
            PREF_E(
                "restore: no copy of the live-state snapshot is made: {} has the one of a start before this one",
                restoringPath(dataPath));
        }
        // Out of the data and not yet in the memory, the saved tables would be nowhere: a copy of them is next to
        // the data first, until they are back. Without one the server goes on all the same: the tables are restored
        // from what it has read.
        const auto isCopied
            = rawLiveState and isPlaceFree and writeLiveStateCopy(restoringPath(dataPath), *rawLiveState);
        // At most once: the saved tables are gone from the data before they are back in the memory, so a server that
        // dies with them never brings them back again, on top of the deals played since. If that can't be written,
        // the server doesn't start, rather than go on without the tables and delete them with its next write: they
        // stay in the data, for a start that can.
        if (rawLiveState) {
            server->shared.store.clearLiveState();
            if (not server->shared.store.flush()) {
                PREF_E("restore: the data can't be written; the live-state snapshot is kept for the next start");
                if (isCopied) { removeLiveStateCopy(dataPath); }
                return EXIT_FAILURE;
            }
        }
        auto sch = pool.get_scheduler();
        // The server has waits of its own from here on (for the players of the restored tables to come back, for
        // one). Whatever fails, it stops as it does at a signal: its waits end and its tables are saved again.
        // Destroyed with work still in its scopes, it would abort the process.
        auto isStopped = false;
        // returns whether everything is saved: see `Server::shutdown`
        const auto stop = [&] {
            isStopped = true;
            const auto isSaved = stdx::sync_wait(stdx::starts_on(sch, server->shutdown()));
            return isSaved and std::get<0>(*isSaved);
        };
        auto stopOnError = ex::scope_guard{[&]() noexcept {
            if (isStopped) { return; }
            try {
                PREF_W("the server stops because of an error");
                std::ignore = stop();
            } catch (const std::exception& error) {
                PREF_DC(error);
            } catch (...) {
                PREF_C("error: unknown");
            }
        }};
        auto restored = Server::RestoreResult{};
        if (rawLiveState) {
            auto liveState = LiveState{};
            // A snapshot that isn't taken is every game and party of the run before lost: errors, for whoever
            // started the server to see
            auto isAllRestored = false;
            if (not liveState.ParseFromString(*rawLiveState)) {
                PREF_E("restore: discarding unparseable live-state snapshot");
            } else if (liveState.format() != LiveStateFormat) {
                PREF_E("restore: discarding live-state snapshot with unknown format {}", liveState.format());
            } else if (liveState.stop_event_id() != loadedLastEventId) {
                PREF_E(
                    "restore: discarding live-state snapshot with stop_event_id {} != last event id {}: the data was "
                    "changed after the server stopped",
                    liveState.stop_event_id(),
                    loadedLastEventId);
            } else if (liveState.saved_at() <= 0 or (nowInSec() - liveState.saved_at()) > LiveStateMaxAgeSec) {
                PREF_E(
                    "restore: discarding stale live-state snapshot ({} table(s), saved_at: {}, max age: {}s)",
                    liveState.tables_size(),
                    liveState.saved_at(),
                    LiveStateMaxAgeSec);
            } else {
                restored = std::get<0>(*stdx::sync_wait(stdx::starts_on(sch, server->restoreLiveState(liveState))));
                isAllRestored = restored.dropped == 0;
                if (not isAllRestored) {
                    PREF_E(
                        "restore: {} table(s) of the snapshot are not restored, see the errors above",
                        restored.dropped);
                }
            }
            // without a copy there is nothing to keep: that was told when it couldn't be made
            if (isCopied and isAllRestored) { removeLiveStateCopy(dataPath); }
            if (isCopied and not isAllRestored) { std::ignore = keepLiveStateCopy(dataPath, ""); }
        }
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
                "restored tables: {}, games: {}, dropped: {}", restored.tables, restored.games, restored.dropped));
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
        configure(adminPort ? fmt::format("admin API: on 127.0.0.1:{}", *adminPort) : "admin API: none (--admin-port)");
        // The start is written now, not with the first change that comes, which may be hours later: Prefnotify tells it
        // when it is in the data. (With a snapshot it was written above, and there may be nothing left to write.)
        stdx::sync_wait(
            stdx::schedule(server->shared.sch) | stdx::then([&shared = server->shared] { shared.store.save(); }));
#ifdef PREF_SSL
        auto accept = acceptConnections(*server, std::move(ssl), std::move(acceptor));
#else // PREF_SSL
        auto accept = acceptConnections(*server, std::move(acceptor));
#endif // PREF_SSL

        // a signal, or the admin API that is asked to stop the server, stops the acceptors
        stdx::sync_wait(
            ex::when_any(
                stdx::starts_on(sch, std::move(accept)),
                stdx::starts_on(sch, handleSignals(signals)),
                stdx::starts_on(sch, runAdmin(*server, admin, std::move(adminAcceptor)))));
        PREF_I("shutdown");
        // On the pool, as everything else that touches the tables. A stop that couldn't save everything is an
        // error of the process too, for whoever stopped it to see (`scripts/deploy.sh` tells it).
        if (not stop()) {
            PREF_E("the server has stopped, but not everything is saved");
            return ExitNotSaved;
        }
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
