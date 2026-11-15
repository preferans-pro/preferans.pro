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
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>

#include <coroutine>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <gsl/gsl>
#include <iterator>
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
    server <address> <port> [<data>])" PREF_SSL_OPTS R"(

Options:
    -h --help     Show this screen.
)";

} // namespace
} // namespace pref

auto main(const int argc, const char* const argv[]) -> int
{
    try {
        const auto args = docopt::docopt(pref::Usage, {std::next(argv), std::next(argv, argc)});
        auto const address = net::ip::make_address(args.at("<address>").asString());
        auto const port = gsl::narrow<std::uint16_t>(args.at("<port>").asLong());
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S][%^%l%$][%t][%!] %v");
        auto store = pref::GameStore{};
        if (args.contains("<data>") and args.at("<data>").isString()) {
            store = pref::GameStore{args.at("<data>").asString()};
        } else {
            PREF_W("game data is not provided");
        }
        PREF_I("season: {}, lastGameId: {}", pref::currentSeasonId(store.data), store.gameId);
        // The server is declared before the pool to outlive it: the sessions run on the thread of the pool
        auto server = std::optional<pref::Server>{};
        auto pool = execpools::asio_thread_pool{1};
        auto ex = pool.get_executor();
        server.emplace(ex, std::move(store));
#ifdef PREF_SSL
        auto accept = pref::createAcceptor(
            *server,
            pref::loadCertificate(
                args.at("--cert").asString(), args.at("--key").asString(), args.at("--dh").asString()),
            {address, port});
#else // PREF_SSL
        auto accept = pref::createAcceptor(*server, {address, port});
#endif // PREF_SSL
        auto sch = pool.get_scheduler();
        stdx::sync_wait(
            ex::when_any(
                stdx::starts_on(sch, std::move(accept)), //
                stdx::starts_on(sch, pref::handleSignals(std::move(ex)))));
        PREF_I("shutdown");
        // on the thread of the pool, as everything else that touches the tables
        stdx::sync_wait(stdx::starts_on(sch, stdx::just() | stdx::then([&] { server->shutdown(); })));
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        PREF_DE(error);
    } catch (...) {
        PREF_E("error: unknown");
    }
    return EXIT_FAILURE;
}
