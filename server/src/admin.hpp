// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The admin API of the server, which Prefadmin (tools/prefadmin) asks: an HTTP POST of an `AdminRequest` (protobuf,
// proto/admin.proto) to /admin on the admin port, on the loopback only, answered with an `AdminResponse`. Every request
// but `AdminLogin` names an administrator and their token, checked on the strand of the shared state; what it changes
// goes through the shared state and the tables, on their strands, as the requests of the players do.

#pragma once

#include "proto/admin.pb.h"
#include "server.hpp"
#include "transport.hpp"

#include <spdlog/details/log_msg.h>
#include <spdlog/sinks/base_sink.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pref {

inline constexpr auto MaxLogLines = 2000uz; // the latest lines of the log the admin API has
inline constexpr auto StatsSamplePeriod = std::chrono::seconds{30};
inline constexpr auto MaxStatsSamples = 2880uz; // a day of them
inline constexpr auto MaxAdminConnections = 16; // at once: more are closed at once
inline constexpr auto MaxAdminRequestBytes = 1024uz * 1024; // the body of a request
inline constexpr auto AdminRequestTimeout = std::chrono::seconds{10}; // to read a request and to write its answer
inline constexpr auto MaxAnnouncementLength = 1000uz;
inline constexpr auto DefaultAnnouncementMinutes = 60;
inline constexpr auto MaxAnnouncementMinutes = 7 * 24 * 60;
inline constexpr auto IdleCheckPeriod = std::chrono::seconds{5}; // how often a stop when idle looks at the tables
inline constexpr auto MaxReasonLength = 500uz; // of a ban, a kick, a message

// The latest lines of the log, numbered, for the admin API: a sink of the logger of the server (see `main.cpp`), which
// writes to it on its thread
class LogRing final : public spdlog::sinks::base_sink<std::mutex> {
public:
    explicit LogRing(std::size_t capacity = MaxLogLines);

    // The lines after `request.after`, as the request filters them, the latest `max_lines` of them
    [[nodiscard]] auto lines(const LogRequest& request) -> LogLines;

protected:
    auto sink_it_(const spdlog::details::log_msg& msg) -> void override;
    auto flush_() -> void override { }

private:
    std::size_t m_capacity;
    std::deque<LogLine> m_lines;
    std::int64_t m_last{};
};

// What the admin API has besides the server: the log, what the server runs with, what it was since its start, and the
// stop it may be asked for. Its samples and the stop are on a strand of their own (`ex`).
struct AdminContext {
    explicit AdminContext(const net::any_io_executor& executor);

    std::shared_ptr<LogRing> log; // none without the logger of the server (the tests)
    std::vector<std::string> configuration; // the `configuration:` lines of the log
    std::uint32_t gameThreads{};
    net::any_io_executor ex;
    StrandScheduler sch;
    std::deque<StatsSample> samples; // on `ex`
    SteadyTimer stopTimer; // cancelled when the server is asked to stop
    bool isStopRequested{}; // on `ex`
    bool stopWhenIdle{}; // on `ex`: the server stops once no game is on
    std::chrono::milliseconds idleCheckPeriod = IdleCheckPeriod; // shorter in the tests
};

// Handles a request of the admin API: where it is called, as `dispatchMessage` does
auto handleAdminRequest(Server& server, AdminContext& admin, AdminRequest request) -> task<AdminResponse>;

// What the server is now: what the shared state knows, and every table, asked on its strand
auto collectStats(Server& server, AdminContext& admin, StatsRequest request) -> task<ServerStats>;

// Serves the admin API on the acceptor, when there is one, samples what the server is every `StatsSamplePeriod`, and
// completes when the server is asked to stop (`requestStop`): then the server stops, as on a signal
auto runAdmin(Server& server, AdminContext& admin, std::optional<Acceptor> acceptor) -> task<>;

// The server stops: `runAdmin` completes
auto requestStop(AdminContext& admin) -> void;

} // namespace pref
