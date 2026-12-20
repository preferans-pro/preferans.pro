// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "admin.hpp"

#include "auth.hpp"
#include "common/admin_proto.hpp"
#include "common/common.hpp"
#include "common/logger.hpp"
#include "common/time.hpp"
#include "game_data.hpp"
#include "server.hpp"
#include "shared_state.hpp"
#include "transport.hpp"

#include <boost/beast/http.hpp>
#include <exec/scope.hpp>
#include <exec/when_any.hpp>
#include <spdlog/async.h>
#include <spdlog/spdlog.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pref {

namespace http = beast::http;

LogRing::LogRing(const std::size_t capacity)
    : m_capacity{capacity}
{
}

namespace {

// Whether the line is of the table: it starts with its ID, as the lines of a table do (`table.id: N`, `tableId: N`,
// `session.tableId: N`)
[[nodiscard]] auto isOfTable(const std::string_view text, const TableId tableId) -> bool
{
    for (const auto label : {std::string_view{"table.id: "}, std::string_view{"tableId: "}}) {
        for (auto at = text.find(label); at != std::string_view::npos; at = text.find(label, at + 1)) {
            auto id = TableId{};
            const auto* const first = std::next(std::data(text), static_cast<std::ptrdiff_t>(at + std::size(label)));
            const auto* const last = std::next(std::data(text), std::ssize(text));
            const auto [end, error] = std::from_chars(first, last, id);
            if (error == std::errc{} and id == tableId and (end == last or *end < '0' or *end > '9')) { return true; }
        }
    }
    return false;
}

} // namespace

auto LogRing::lines(const LogRequest& request) -> LogLines
{
    const auto minLevel = std::empty(request.min_level()) ? spdlog::level::trace
                                                          : spdlog::level::from_str(std::string{request.min_level()});
    const auto maxLines = request.max_lines() > 0 ? static_cast<std::size_t>(request.max_lines()) : m_capacity;
    auto result = LogLines{};
    const auto lock = std::scoped_lock{mutex_};
    result.set_last(m_last);
    auto picked = std::vector<const LogLine*>{};
    for (const auto& line : m_lines) {
        if (line.sequence() <= request.after()) { continue; }
        if (spdlog::level::from_str(std::string{line.level()}) < minLevel) { continue; }
        if (request.table_id() != 0 and not isOfTable(line.text(), request.table_id())) { continue; }
        if (not std::empty(request.contains()) and not line.text().contains(request.contains())) { continue; }
        picked.push_back(&line);
    }
    const auto skip = std::size(picked) > maxLines ? std::size(picked) - maxLines : 0;
    for (const auto* line : picked | rv::drop(skip)) { *result.add_lines() = *line; }
    if (const auto& pool = spdlog::thread_pool()) {
        result.set_dropped(static_cast<std::int64_t>(pool->overrun_counter()));
    }
    return result;
}

auto LogRing::sink_it_(const spdlog::details::log_msg& msg) -> void
{
    auto line = LogLine{};
    line.set_sequence(++m_last);
    line.set_time(std::chrono::duration_cast<std::chrono::milliseconds>(msg.time.time_since_epoch()).count());
    const auto level = spdlog::level::to_string_view(msg.level);
    line.set_level(std::string{std::data(level), std::size(level)});
    const auto payload = std::string_view{std::data(msg.payload), std::size(msg.payload)};
    line.set_text(
        msg.source.funcname != nullptr ? fmt::format("[{}] {}", msg.source.funcname, payload) : std::string{payload});
    m_lines.push_back(std::move(line));
    while (std::size(m_lines) > m_capacity) { m_lines.pop_front(); }
}

AdminContext::AdminContext(const net::any_io_executor& executor)
    : ex{makeStrand(executor)}
    , sch{ex}
    , stopTimer{ex}
{ stopTimer.expires_at(std::chrono::steady_clock::time_point::max()); }

auto requestStop(AdminContext& admin) -> void
{
    net::post(admin.ex, [&admin] {
        admin.isStopRequested = true;
        admin.stopTimer.cancel();
    });
}

namespace {

// Who asks: an administrator, checked
struct Actor {
    PlayerId id;
    PlayerName name;
};

[[nodiscard]] auto failure(const AdminError error, std::string detail) -> AdminResponse
{
    auto result = AdminResponse{};
    result.set_error(error);
    result.set_detail(std::move(detail));
    return result;
}

// The token of the client as the server keeps it, nothing when it isn't one
[[nodiscard]] auto serverTokenOf(const std::string_view authToken) -> std::optional<std::string>
{
    if (std::empty(authToken)) { return std::nullopt; }
    try {
        return hashToken(hex2bytes(authToken));
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// The fields of a line of a file of /proc, by their numbers
[[nodiscard]] auto procFields(const std::string& path) -> std::vector<std::string>
{
    auto in = std::ifstream{path};
    auto text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    // the name of the command, in the parentheses, may have spaces: the fields after it are counted from it
    if (const auto close = text.rfind(')'); path.ends_with("/stat") and close != std::string::npos) {
        text = "pid comm" + text.substr(close + 1);
    }
    auto fields = std::vector<std::string>{};
    auto stream = std::istringstream{text};
    for (auto field = std::string{}; stream >> field;) { fields.push_back(std::move(field)); }
    return fields;
}

[[nodiscard]] auto toNumber(const std::vector<std::string>& fields, const std::size_t index) -> std::int64_t
{
    if (index >= std::size(fields)) { return 0; }
    auto value = std::int64_t{};
    const auto& field = fields[index];
    std::from_chars(std::data(field), std::next(std::data(field), std::ssize(field)), value);
    return value;
}

// What the process of the server uses: of /proc, nothing where it can't be read
[[nodiscard]] auto processStats(const std::uint32_t gameThreads) -> ProcessStats
{
    auto result = ProcessStats{};
    const auto pageSize = ::sysconf(_SC_PAGESIZE);
    const auto ticks = ::sysconf(_SC_CLK_TCK);
    result.set_rss_bytes(toNumber(procFields("/proc/self/statm"), 1) * pageSize);
    // utime is the 14th field, stime the 15th, the threads the 20th
    const auto stat = procFields("/proc/self/stat");
    if (ticks > 0) {
        result.set_cpu_user_ms(toNumber(stat, 13) * 1000 / ticks);
        result.set_cpu_system_ms(toNumber(stat, 14) * 1000 / ticks);
    }
    result.set_threads(static_cast<std::int32_t>(toNumber(stat, 19)));
    auto error = std::error_code{};
    auto files = 0;
    for (auto it = fs::directory_iterator{"/proc/self/fd", error}; not error and it != fs::directory_iterator{};
         it.increment(error)) {
        ++files;
    }
    result.set_open_files(files);
    auto limit = rlimit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 and limit.rlim_cur != RLIM_INFINITY) {
        result.set_files_limit(static_cast<std::int64_t>(limit.rlim_cur));
    }
    result.set_game_threads(static_cast<std::int32_t>(gameThreads));
    if (const auto& pool = spdlog::thread_pool()) {
        result.set_log_dropped(static_cast<std::int64_t>(pool->overrun_counter()));
    }
    return result;
}

// What the server was since its start, on the strand of the context
auto copySamples(AdminContext& admin) -> task<std::vector<StatsSample>>
{
    co_await exec::reschedule_coroutine_on(admin.sch);
    co_return std::vector<StatsSample>{std::begin(admin.samples), std::end(admin.samples)};
}

auto addSample(AdminContext& admin, StatsSample sample) -> task<>
{
    co_await exec::reschedule_coroutine_on(admin.sch);
    admin.samples.push_back(std::move(sample));
    while (std::size(admin.samples) > MaxStatsSamples) { admin.samples.pop_front(); }
}

// The counters of the shared state, which are atomic
[[nodiscard]] auto countersOf(const ServerCountersData& data) -> ServerCounters
{
    auto result = ServerCounters{};
    result.set_logins_password(data.loginsPassword);
    result.set_logins_token(data.loginsToken);
    result.set_sign_ups(data.signUps);
    result.set_refused_logins(data.refusedLogins);
    result.set_games_started(data.gamesStarted);
    result.set_deals(data.deals);
    result.set_kicks(data.kicks);
    result.set_admin_actions(data.adminActions);
    return result;
}

// An administrator logs in, with the password of their user: the check takes the password checkers, as a login of
// the game does. A wrong name, a wrong password, a user who isn't an administrator or is banned: told the same.
auto adminLogin(Server& server, const AdminLogin request) -> task<AdminResponse>
{
    auto& shared = server.shared;
    const auto login = co_await shared.findLogin(request.player_name());
    auto isValid = false;
    if (login) {
        isValid = co_await onPasswordCheckers(server, [password = request.password(), hash = login->passwordHash] {
            return verifyPassword(password, hash);
        });
    }
    if (not isValid or not login->admin or login->banned) { // NOLINT(bugprone-unchecked-optional-access)
        ++shared.counters.refusedLogins;
        PREF_W("admin login refused: {}", PREF_V(request.player_name()));
        co_return failure(AdminError::ADMIN_UNAUTHORIZED, "unknown name, wrong password, or not an administrator");
    }
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    auto token = bytes2hex(generateToken());
    co_await shared.addAuthToken(login->playerId, hashToken(hex2bytes(token)));
    std::ignore = co_await shared.recordEvent(makeEvent(event_kind::AdminLogin, login->playerId, login->playerId));
    PREF_I("admin login: {}, {}", PREF_V(request.player_name()), PREF_V(login->playerId));
    auto result = AdminResponse{};
    auto& session = *result.mutable_session();
    session.set_player_id(login->playerId);
    session.set_player_name(request.player_name());
    session.set_auth_token(std::move(token));
    co_return result;
    // NOLINTEND(bugprone-unchecked-optional-access)
}

auto setStopWhenIdle(AdminContext& admin, const bool value) -> task<>
{
    co_await exec::reschedule_coroutine_on(admin.sch);
    admin.stopWhenIdle = value;
}

auto isStopWhenIdle(AdminContext& admin) -> task<bool>
{
    co_await exec::reschedule_coroutine_on(admin.sch);
    co_return admin.stopWhenIdle;
}

// The server stops now, or once no game is on: the maintenance keeps new games from starting meanwhile, so it is
// asked for then
auto stopServer(Server& server, AdminContext& admin, const Actor& actor, const Stop request) -> task<AdminResponse>
{
    if (request.when_idle() and not(co_await server.shared.maintenanceState()).on) {
        co_return failure(AdminError::ADMIN_NEEDS_MAINTENANCE, "turn the maintenance on first: games would start");
    }
    ++server.shared.counters.adminActions;
    std::ignore = co_await server.shared.recordEvent(
        makeEvent(event_kind::Stop, {}, actor.id, {}, {}, request.when_idle() ? 1 : 0));
    PREF_I("admin stop: {}, {}, when idle: {}", PREF_V(actor.name), PREF_V(actor.id), request.when_idle());
    if (request.when_idle()) {
        co_await setStopWhenIdle(admin, true);
    } else {
        requestStop(admin);
    }
    co_return AdminResponse{};
}

// What a session that an administrator ends is told
[[nodiscard]] auto sessionEnded(const SessionEndReason reason, std::string text = {}) -> SessionEnded
{
    auto result = SessionEnded{};
    result.set_reason(reason);
    result.set_text(std::move(text));
    return result;
}

// How many times a kick looks for the player again: one who came back on another connection meanwhile may be on the
// way to a seat
inline constexpr auto MaxKickAttempts = 3;

// The player is taken from their table, wherever it is, and their connection is told why and closed. Returns whether
// they were seated.
auto kickPlayer(Server& server, const PlayerIdView playerId, const SessionEnded notice) -> task<bool>
{
    auto isKicked = false;
    for (auto attempt = 0; attempt < MaxKickAttempts; ++attempt) {
        auto table = co_await server.shared.tableOfPlayer(playerId);
        if (not table) { break; }
        const auto sch = table->sch;
        isKicked = co_await stdx::starts_on(sch, kickAtTable(std::move(table), PlayerId{playerId}, notice)) or isKicked;
    }
    if (isKicked) { ++server.shared.counters.kicks; }
    co_return isKicked;
}

// Whether a game is on at the table, or starting
auto isGameOn(const TablePtr& table) -> task<bool>
{
    const auto sch = table->sch;
    const auto info = co_await stdx::starts_on(sch, describeTable(table));
    co_return info.phase() == TablePhaseInfo::PHASE_GAME or info.is_game_starting();
}

// Whether a game is on, or starting, at any table
auto isAnyGameOn(Server& server) -> task<bool>
{
    const auto snapshot = co_await server.shared.adminSnapshot();
    for (const auto& table : snapshot.tables) {
        if (co_await isGameOn(table)) { co_return true; }
    }
    co_return false;
}

// The hash of the password, of the password checkers: Argon2 takes them, not the game threads
auto hashOnCheckers(Server& server, std::string password) -> task<std::string>
{
    co_return co_await onPasswordCheckers(server, [password = std::move(password)] { return hashPassword(password); });
}

// Whether the text is the password of the player, of the password checkers
auto isPasswordOf(Server& server, const PlayerIdView playerId, std::string text) -> task<bool>
{
    const auto hash = co_await server.shared.passwordHash(playerId);
    if (not hash) { co_return false; }
    co_return co_await onPasswordCheckers(
        server, [text = std::move(text), hash = *hash] { return verifyPassword(text, hash); });
}

auto recordAdminEvent(
    Server& server,
    const std::string_view kind,
    const PlayerIdView playerId,
    const Actor& actor,
    const std::string_view newValue = {},
    const std::int64_t number = 0) -> task<std::int64_t>
{
    co_return co_await server.shared.recordEvent(
        makeEvent(kind, playerId, actor.id, {}, std::string{newValue}, number));
}

constexpr auto NotInEveryLanguage = "the text isn't in every language";

// In characters, as the fields of Prefadmin count them: a letter of Cyrillic is two bytes
[[nodiscard]] auto isTooLong(const std::string_view text, const std::size_t maxLength) -> bool
{
    const auto isCharacterStart = [](const char ch) { return (static_cast<unsigned char>(ch) & 0xC0U) != 0x80U; };
    return static_cast<std::size_t>(rng::count_if(text, isCharacterStart)) > maxLength;
}

[[nodiscard]] auto isTooLong(const LocalizedText& text, const std::size_t maxLength) -> bool
{ return isTooLong(text.en(), maxLength) or isTooLong(text.ua(), maxLength) or isTooLong(text.ru(), maxLength); }

auto kick(Server& server, const Actor& actor, const Kick request) -> task<AdminResponse>
{
    if (isTooLong(request.reason(), MaxReasonLength)) { co_return failure(AdminError::ADMIN_BAD_REQUEST, "too long"); }
    if (not co_await server.shared.userName(request.player_id())) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    const auto notice = sessionEnded(SessionEndReason::SESSION_KICKED, std::string{request.reason()});
    if (not co_await kickPlayer(server, request.player_id(), notice)) {
        co_return failure(AdminError::ADMIN_NOT_ONLINE, "the player isn't online");
    }
    std::ignore = co_await recordAdminEvent(server, event_kind::Kick, request.player_id(), actor, request.reason());
    PREF_I("admin {}: kick {}", PREF_V(actor.name), PREF_V(request.player_id()));
    co_return AdminResponse{};
}

auto ban(Server& server, const Actor& actor, const Ban request) -> task<AdminResponse>
{
    const auto& playerId = request.player_id();
    if (playerId == actor.id) { co_return failure(AdminError::ADMIN_SELF, "not oneself"); }
    if (request.until() != 0 and request.until() <= nowInSec()) {
        co_return failure(AdminError::ADMIN_BAD_REQUEST, "the ban would be over already");
    }
    if (isTooLong(request.reason(), MaxReasonLength)) { co_return failure(AdminError::ADMIN_BAD_REQUEST, "too long"); }
    if (not co_await server.shared.setBan(playerId, true, request.until(), std::string{request.reason()}, actor.id)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    // the ban is in the shared state first: a connection that comes meanwhile isn't seated
    auto notice = sessionEnded(SessionEndReason::SESSION_BANNED, std::string{request.reason()});
    notice.mutable_ban()->set_until(request.until());
    notice.mutable_ban()->set_reason(std::string{request.reason()});
    std::ignore = co_await kickPlayer(server, playerId, std::move(notice));
    PREF_I("admin {}: ban {}, until: {}", PREF_V(actor.name), PREF_V(playerId), request.until());
    co_return AdminResponse{};
}

auto unban(Server& server, const Actor& actor, const Unban request) -> task<AdminResponse>
{
    if (not co_await server.shared.setBan(request.player_id(), false, 0, {}, actor.id)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    PREF_I("admin {}: unban {}", PREF_V(actor.name), PREF_V(request.player_id()));
    co_return AdminResponse{};
}

auto revokeTokens(Server& server, const Actor& actor, const RevokeTokens request) -> task<AdminResponse>
{
    if (not co_await server.shared.revokeAuthTokens(request.player_id(), actor.id)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    std::ignore = co_await kickPlayer(server, request.player_id(), sessionEnded(SessionEndReason::SESSION_LOGGED_OUT));
    PREF_I("admin {}: tokens revoked of {}", PREF_V(actor.name), PREF_V(request.player_id()));
    co_return AdminResponse{};
}

auto resetPassword(Server& server, const Actor& actor, const ResetPassword request) -> task<AdminResponse>
{
    const auto name = co_await server.shared.userName(request.player_id());
    if (not name) { co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player"); }
    if (not isValidPassword(request.password()) or isPasswordTheName(*name, request.password())) {
        co_return failure(AdminError::ADMIN_INVALID_PASSWORD, "not a password of the rules of a sign-up");
    }
    auto hash = co_await hashOnCheckers(server, std::string{request.password()});
    if (not co_await server.shared.setPassword(request.player_id(), std::move(hash), actor.id)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    std::ignore = co_await kickPlayer(server, request.player_id(), sessionEnded(SessionEndReason::SESSION_LOGGED_OUT));
    PREF_I("admin {}: password reset of {}", PREF_V(actor.name), PREF_V(request.player_id()));
    co_return AdminResponse{};
}

auto rename(Server& server, const Actor& actor, const Rename request) -> task<AdminResponse>
{
    const auto& playerId = request.player_id();
    const auto newName = PlayerName{request.name()};
    if (not co_await server.shared.userName(playerId)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    if (not isValidPlayerName(newName)) {
        co_return failure(AdminError::ADMIN_INVALID_NAME, "not a name of the rules of a sign-up");
    }
    if (co_await isPasswordOf(server, playerId, newName)) {
        co_return failure(AdminError::ADMIN_INVALID_NAME, "the name is the password of the player");
    }
    auto error = ChangeNameError::CHANGE_NAME_FAILED;
    if (auto table = co_await server.shared.tableOfPlayer(playerId)) {
        const auto sch = table->sch;
        error = co_await stdx::starts_on(
            sch, renameAtTableAsAdmin(std::move(table), PlayerId{playerId}, newName, actor.id));
        // A table that a stop of the server has frozen refuses the step whatever the player does at it, in a game
        // too (the stop didn't wait for this action: the check of the name took longer). Nobody is renamed then:
        // the table is saved with the name, and a player isn't renamed during a game.
        if (error == ChangeNameError::CHANGE_NAME_FAILED and server.isFreezing.load(std::memory_order_seq_cst)) {
            co_return failure(AdminError::ADMIN_FAILED, "server is stopping");
        }
    }
    // not seated, or gone from the table meanwhile: the user only
    if (error == ChangeNameError::CHANGE_NAME_FAILED) {
        error = co_await server.shared.renameUser(playerId, newName, actor.id);
    }
    if (error == ChangeNameError::CHANGE_NAME_IN_GAME) {
        co_return failure(AdminError::ADMIN_IN_GAME, "the player plays: after the game");
    }
    if (error == ChangeNameError::CHANGE_NAME_NAME_TAKEN) {
        co_return failure(AdminError::ADMIN_NAME_TAKEN, "another user has the name");
    }
    if (error != ChangeNameError::CHANGE_NAME_OK) { co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player"); }
    PREF_I("admin {}: rename {} to {}", PREF_V(actor.name), PREF_V(playerId), newName);
    co_return AdminResponse{};
}

auto removeAvatar(Server& server, const Actor& actor, const RemoveAvatar request) -> task<AdminResponse>
{
    const auto& playerId = request.player_id();
    if (not co_await server.shared.removeAvatar(playerId, actor.id)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    if (auto table = co_await server.shared.tableOfPlayer(playerId)) {
        const auto sch = table->sch;
        co_await stdx::starts_on(
            sch, updateAtTable(std::move(table), PlayerId{playerId}, std::nullopt, AvatarVersion{}));
    }
    PREF_I("admin {}: avatar removed of {}", PREF_V(actor.name), PREF_V(playerId));
    co_return AdminResponse{};
}

auto setFlag(Server& server, const Actor& actor, const SetUserFlag request) -> task<AdminResponse>
{
    const auto error
        = co_await server.shared.setUserFlag(request.player_id(), request.flag(), request.value(), actor.id);
    if (error == AdminError::ADMIN_NOT_FOUND) { co_return failure(error, "no such player"); }
    if (error == AdminError::ADMIN_LAST_ADMIN) { co_return failure(error, "the last administrator stays one"); }
    PREF_I(
        "admin {}: {} of {}: {}",
        PREF_V(actor.name),
        UserFlag_Name(request.flag()),
        PREF_V(request.player_id()),
        request.value());
    co_return AdminResponse{};
}

auto deleteUser(Server& server, const Actor& actor, const DeleteUser request) -> task<AdminResponse>
{
    const auto& playerId = request.player_id();
    if (playerId == actor.id) { co_return failure(AdminError::ADMIN_SELF, "not oneself"); }
    if (not co_await server.shared.userName(playerId)) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such player");
    }
    if (const auto table = co_await server.shared.tableOfPlayer(playerId);
        table and not request.force() and co_await isGameOn(table)) {
        co_return failure(AdminError::ADMIN_IN_GAME, "the player plays: after the game, or by force");
    }
    std::ignore = co_await kickPlayer(server, playerId, sessionEnded(SessionEndReason::SESSION_ACCOUNT_DELETED));
    if (not co_await server.shared.removeUser(playerId, actor.id)) {
        co_return failure(AdminError::ADMIN_FAILED, "the player has come back meanwhile");
    }
    PREF_I("admin {}: account deleted: {}", PREF_V(actor.name), PREF_V(playerId));
    co_return AdminResponse{};
}

auto createUser(Server& server, const Actor& actor, const CreateUser request) -> task<AdminResponse>
{
    const auto name = PlayerName{request.player_name()};
    if (not isValidPlayerName(name)) {
        co_return failure(AdminError::ADMIN_INVALID_NAME, "not a name of the rules of a sign-up");
    }
    if (not isValidPassword(request.password()) or isPasswordTheName(name, request.password())) {
        co_return failure(AdminError::ADMIN_INVALID_PASSWORD, "not a password of the rules of a sign-up");
    }
    // no password is hashed for a name that is taken
    if (co_await server.shared.isNameTaken(name)) {
        co_return failure(AdminError::ADMIN_NAME_TAKEN, "the name is taken");
    }
    auto hash = co_await hashOnCheckers(server, std::string{request.password()});
    const auto playerId = co_await server.shared.createUser(name, std::move(hash), actor.id);
    if (not playerId) { co_return failure(AdminError::ADMIN_NAME_TAKEN, "the name is taken"); }
    PREF_I("admin {}: user created: {}, {}", PREF_V(actor.name), name, PREF_V(*playerId));
    auto result = AdminResponse{};
    result.mutable_created_user()->set_player_id(*playerId);
    co_return result;
}

auto notify(Server& server, const Actor& actor, const Notify request) -> task<AdminResponse>
{
    const auto& playerId = request.player_id();
    if (std::empty(request.text()) or isTooLong(request.text(), MaxAnnouncementLength)) {
        co_return failure(AdminError::ADMIN_BAD_REQUEST, "an empty or too long text");
    }
    auto table = co_await server.shared.tableOfPlayer(playerId);
    if (not table) { co_return failure(AdminError::ADMIN_NOT_ONLINE, "the player isn't online"); }
    // the event gives the message its ID, which the client shows it once by
    const auto id = co_await recordAdminEvent(
        server, event_kind::Message, playerId, actor, request.text(), request.is_warning() ? 1 : 0);
    auto announcement = Announcement{};
    announcement.set_id(id);
    announcement.set_text(std::string{request.text()});
    announcement.set_kind(
        request.is_warning() ? AnnouncementKind::ANNOUNCEMENT_WARNING : AnnouncementKind::ANNOUNCEMENT_MESSAGE);
    const auto sch = table->sch;
    const auto delivered
        = co_await stdx::starts_on(sch, announceAtTable(std::move(table), std::move(announcement), PlayerId{playerId}));
    PREF_I("admin {}: {} to {}", PREF_V(actor.name), request.is_warning() ? "warning" : "message", PREF_V(playerId));
    if (delivered == 0) { co_return failure(AdminError::ADMIN_NOT_ONLINE, "the connection of the player is gone"); }
    co_return AdminResponse{};
}

auto setFriendship(Server& server, const Actor& actor, const SetFriendship request) -> task<AdminResponse>
{
    auto& shared = server.shared;
    if (request.on()) {
        if (not co_await shared.makeFriends(request.player_id(), request.friend_id(), actor.id)) {
            co_return failure(AdminError::ADMIN_NOT_FOUND, "no such players, or the same one");
        }
    } else {
        if (not co_await shared.removeFriend(request.player_id(), request.friend_id())) {
            co_return failure(AdminError::ADMIN_NOT_FOUND, "they aren't friends");
        }
        std::ignore = co_await recordAdminEvent(
            server, event_kind::Friendship, request.player_id(), actor, request.friend_id(), 0);
    }
    PREF_I(
        "admin {}: friendship of {} and {}: {}",
        PREF_V(actor.name),
        PREF_V(request.player_id()),
        PREF_V(request.friend_id()),
        request.on());
    co_return AdminResponse{};
}

auto dropFriendRequest(Server& server, const Actor& actor, const DropFriendRequest request) -> task<AdminResponse>
{
    if (not co_await server.shared.cancelFriendRequest(request.from_id(), request.to_id())) {
        co_return failure(AdminError::ADMIN_NOT_FOUND, "no such request");
    }
    std::ignore = co_await recordAdminEvent(
        server, event_kind::FriendRequestDropped, request.from_id(), actor, request.to_id());
    PREF_I(
        "admin {}: friend request of {} to {} dropped",
        PREF_V(actor.name),
        PREF_V(request.from_id()),
        PREF_V(request.to_id()));
    co_return AdminResponse{};
}

auto closeTable(Server& server, const Actor& actor, const CloseTable request) -> task<AdminResponse>
{
    auto table = co_await server.shared.findTable(request.table_id());
    if (not table) { co_return failure(AdminError::ADMIN_NOT_FOUND, "no such table"); }
    const auto sch = table->sch;
    const auto info = co_await stdx::starts_on(sch, describeTable(table));
    const auto notice = sessionEnded(SessionEndReason::SESSION_KICKED, std::string{request.reason()});
    for (const auto& seat : info.seats()) { std::ignore = co_await kickPlayer(server, seat.player_id(), notice); }
    std::ignore = co_await recordAdminEvent(
        server, event_kind::TableClosed, {}, actor, request.reason(), static_cast<std::int64_t>(request.table_id()));
    PREF_I("admin {}: table closed, {}", PREF_V(actor.name), PREF_V(request.table_id()));
    co_return AdminResponse{};
}

auto voidGame(Server& server, const Actor& actor, const VoidGame request) -> task<AdminResponse>
{
    const auto gameId = request.game_id();
    auto snapshot = co_await server.shared.adminSnapshot();
    for (const auto& table : snapshot.tables) {
        const auto sch = table->sch;
        const auto info = co_await stdx::starts_on(sch, describeTable(table));
        if (info.game_id() == gameId and (info.phase() == TablePhaseInfo::PHASE_GAME or info.is_game_starting())) {
            co_return failure(AdminError::ADMIN_IN_GAME, "the game is being played");
        }
    }
    const auto players = co_await server.shared.voidGame(gameId, actor.id);
    if (std::empty(players)) { co_return failure(AdminError::ADMIN_NOT_FOUND, "no such game in the current season"); }
    // the players who are online see their games and the ladder without it
    auto refreshed = std::vector<TablePtr>{};
    for (const auto& playerId : players) {
        auto table = co_await server.shared.tableOfPlayer(playerId);
        if (not table or rng::contains(refreshed, table)) { continue; }
        refreshed.push_back(table);
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, refreshStandingsAtTable(std::move(table)));
    }
    PREF_I("admin {}: game voided, {}", PREF_V(actor.name), PREF_V(gameId));
    co_return AdminResponse{};
}

// Every table is told, without waiting
auto announceToAll(Server& server, const Announcement& announcement) -> task<std::int32_t>
{
    auto delivered = std::int32_t{};
    const auto snapshot = co_await server.shared.adminSnapshot();
    for (const auto& table : snapshot.tables) {
        const auto sch = table->sch;
        delivered += co_await stdx::starts_on(sch, announceAtTable(table, announcement, std::nullopt));
    }
    co_return delivered;
}

auto announce(Server& server, const Actor& actor, const Announce request) -> task<AdminResponse>
{
    if (isTooLong(request.text(), MaxAnnouncementLength)) {
        co_return failure(AdminError::ADMIN_BAD_REQUEST, "too long");
    }
    if (not isBlank(request.text()) and not isInEveryLanguage(request.text())) {
        co_return failure(AdminError::ADMIN_BAD_REQUEST, NotInEveryLanguage);
    }
    const auto minutes = request.minutes() > 0 ? request.minutes() : DefaultAnnouncementMinutes;
    if (minutes > MaxAnnouncementMinutes) { co_return failure(AdminError::ADMIN_BAD_REQUEST, "too long a time"); }
    const auto until = nowInSec() + std::int64_t{minutes} * 60;
    const auto announcement = co_await server.shared.announce(request.text(), until, actor.id);
    // the one there is is taken away from whoever has it, a new one is shown to everyone online
    const auto delivered = announcement ? co_await announceToAll(server, *announcement) : 0;
    PREF_I("admin {}: announcement to {} players: {}", PREF_V(actor.name), delivered, request.text().en());
    auto result = AdminResponse{};
    result.set_detail(fmt::format("{} players", delivered));
    co_return result;
}

auto setMaintenance(Server& server, AdminContext& admin, const Actor& actor, const SetMaintenance request)
    -> task<AdminResponse>
{
    if (isTooLong(request.message(), MaxReasonLength)) { co_return failure(AdminError::ADMIN_BAD_REQUEST, "too long"); }
    if (not isBlank(request.message()) and not isInEveryLanguage(request.message())) {
        co_return failure(AdminError::ADMIN_BAD_REQUEST, NotInEveryLanguage);
    }
    co_await server.shared.setMaintenance(request.on(), request.message(), actor.id);
    // without the maintenance new games start: the server waits for no idle moment then
    if (not request.on()) { co_await setStopWhenIdle(admin, false); }
    PREF_I("admin {}: maintenance: {}, {}", PREF_V(actor.name), request.on(), request.message().en());
    co_return AdminResponse{};
}

auto startSeason(Server& server, const Actor& actor) -> task<AdminResponse>
{
    if (not(co_await server.shared.maintenanceState()).on) {
        co_return failure(AdminError::ADMIN_NEEDS_MAINTENANCE, "turn the maintenance on first: games would start");
    }
    // the maintenance keeps a game from starting: once none is on, none is until the season has started
    if (co_await isAnyGameOn(server)) { co_return failure(AdminError::ADMIN_NOT_IDLE, "a game is on"); }
    const auto season = co_await server.shared.startSeason(actor.id);
    if (not season) { co_return failure(AdminError::ADMIN_NO_GAMES, "the season has no games"); }
    // everyone online sees the new season: their games of it (none) and the ladder
    const auto snapshot = co_await server.shared.adminSnapshot();
    for (const auto& table : snapshot.tables) {
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, refreshStandingsAtTable(table));
    }
    PREF_I("admin {}: season {} started", PREF_V(actor.name), season->id());
    co_return AdminResponse{};
}

// One of the actions of an administrator: what it changes, as the players' requests change it
auto handleAction(Server& server, const Actor& actor, const AdminRequest& request) -> task<AdminResponse>
{ // clang-format off
    ++server.shared.counters.adminActions;
    // An action tells its end itself; here it is told as it begins, and at its end when a stop of the server didn't
    // wait for it (`Server::freezeAndSnapshot`): the tables were frozen under it then, and refused its steps.
    const auto run = [&](const std::string_view name, task<AdminResponse> action) -> task<AdminResponse> {
        PREF_I("admin {}: {} begins", PREF_V(actor.name), name);
        auto response = co_await std::move(action);
        if (server.isCutByFreeze.load(std::memory_order_seq_cst)) {
            PREF_E(
                "admin {}: {} ended after the tables were frozen: what it changes at a table may not be changed",
                PREF_V(actor.name),
                name);
        }
        co_return response;
    };
    if (request.has_kick()) { co_return co_await run("kick", kick(server, actor, request.kick())); }
    if (request.has_ban()) { co_return co_await run("ban", ban(server, actor, request.ban())); }
    if (request.has_unban()) { co_return co_await run("unban", unban(server, actor, request.unban())); }
    if (request.has_revoke_tokens()) { co_return co_await run("revoke tokens", revokeTokens(server, actor, request.revoke_tokens())); }
    if (request.has_reset_password()) { co_return co_await run("reset password", resetPassword(server, actor, request.reset_password())); }
    if (request.has_rename()) { co_return co_await run("rename", rename(server, actor, request.rename())); }
    if (request.has_remove_avatar()) { co_return co_await run("remove avatar", removeAvatar(server, actor, request.remove_avatar())); }
    if (request.has_set_flag()) { co_return co_await run("set flag", setFlag(server, actor, request.set_flag())); }
    if (request.has_delete_user()) { co_return co_await run("delete user", deleteUser(server, actor, request.delete_user())); }
    if (request.has_create_user()) { co_return co_await run("create user", createUser(server, actor, request.create_user())); }
    if (request.has_notify()) { co_return co_await run("notify", notify(server, actor, request.notify())); }
    if (request.has_set_friendship()) { co_return co_await run("set friendship", setFriendship(server, actor, request.set_friendship())); }
    if (request.has_drop_friend_request()) { co_return co_await run("drop friend request", dropFriendRequest(server, actor, request.drop_friend_request())); }
    if (request.has_close_table()) { co_return co_await run("close table", closeTable(server, actor, request.close_table())); }
    if (request.has_void_game()) { co_return co_await run("void game", voidGame(server, actor, request.void_game())); }
    if (request.has_announce()) { co_return co_await run("announce", announce(server, actor, request.announce())); }
    if (request.has_start_season()) { co_return co_await run("start season", startSeason(server, actor)); }
    --server.shared.counters.adminActions;
    co_return failure(AdminError::ADMIN_BAD_REQUEST, "not supported");
} // clang-format on

// Serves one request of the admin API on the connection, and closes it
auto serveAdmin(Server& server, AdminContext& admin, beast::tcp_stream stream) -> task<>
{
    ++server.adminConnections;
    auto _ = ex::scope_guard{[&] noexcept { --server.adminConnections; }};
    stream.expires_after(AdminRequestTimeout);
    auto buffer = beast::flat_buffer{};
    auto parser = http::request_parser<http::string_body>{};
    static constexpr auto MaxHeaderBytes = 8U * 1024U;
    parser.header_limit(MaxHeaderBytes);
    parser.body_limit(MaxAdminRequestBytes);
    co_await http::async_read(stream, buffer, parser, useSender(stream));
    const auto& request = parser.get();
    auto response = http::response<http::string_body>{http::status::ok, request.version()};
    response.set(http::field::server, "preferans-server");
    if (request.method() != http::verb::post) {
        response.result(http::status::method_not_allowed);
    } else if (request.target() != "/admin") {
        response.result(http::status::not_found);
    } else if (auto adminRequest = AdminRequest{}; not adminRequest.ParseFromString(request.body())) {
        response.result(http::status::bad_request);
    } else {
        // to its end: a stop of the server doesn't cut an action off between the shared state and a table
        const auto answer = co_await unstoppable(handleAdminRequest(server, admin, std::move(adminRequest)));
        response.set(http::field::content_type, "application/x-protobuf");
        response.body() = answer.SerializeAsString();
    }
    response.keep_alive(false);
    response.prepare_payload();
    stream.expires_after(AdminRequestTimeout);
    co_await http::async_write(stream, response, useSender(stream));
    auto error = sys::error_code{};
    std::ignore = stream.socket().shutdown(tcp::socket::shutdown_send, error);
}

auto acceptAdmin(Server& server, AdminContext& admin, Acceptor acceptor) -> task<>
{
    PREF_I("admin API: listens on {}", acceptor.local_endpoint().address().to_string());
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        auto error = sys::error_code{};
        try {
            auto socket = co_await acceptor.async_accept(makeStrand(server.ex));
            if (server.adminConnections >= MaxAdminConnections) {
                PREF_W("admin API: too many connections, one is closed");
                std::ignore = socket.close(error);
                continue;
            }
            auto stream = beast::tcp_stream{std::move(socket)};
            const auto sch = StrandScheduler{stream.get_executor()};
            server.sessions.spawn(
                stdx::starts_on(sch, serveAdmin(server, admin, std::move(stream)))
                | stdx::upon_error([](const std::exception_ptr& e) { PrintError("serveAdmin", e); }));
            continue;
        } catch (const sys::system_error& systemError) {
            error = systemError.code();
        }
        PREF_W("admin API, error: {}", error.message());
        co_await sleepFor(std::chrono::milliseconds{100}, server.ex);
    }
}

// What the server is, every `StatsSamplePeriod`: from the start, so a chart has something at once. A timer that is
// cancelled completes as any other (`as_tuple`): the stop is asked for.
auto sampleStats(Server& server, AdminContext& admin) -> task<>
{
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        const auto stats = co_await collectStats(server, admin, StatsRequest{});
        auto sample = StatsSample{};
        sample.set_time(stats.now());
        sample.set_connections(stats.connections());
        sample.set_seated(stats.seated());
        sample.set_connected(stats.connected());
        sample.set_searching(stats.searching());
        sample.set_in_game(stats.in_game());
        sample.set_tables(stats.tables());
        sample.set_rss_bytes(stats.process().rss_bytes());
        co_await addSample(admin, std::move(sample));
        co_await sleepFor(StatsSamplePeriod, admin.ex);
    }
}

// Once the server is to stop when no game is on, it looks at the tables every `IdleCheckPeriod`: the maintenance keeps
// new games from starting, so the moment comes
auto watchIdle(Server& server, AdminContext& admin) -> task<>
{
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        co_await sleepFor(admin.idleCheckPeriod, admin.ex);
        if (not co_await isStopWhenIdle(admin)) { continue; }
        if (not(co_await server.shared.maintenanceState()).on) { continue; }
        if (co_await isAnyGameOn(server)) { continue; }
        PREF_I("no game is on: the server stops");
        requestStop(admin);
        co_return;
    }
}

auto waitForStop(AdminContext& admin) -> task<>
{
    while (not admin.isStopRequested and not(co_await stdx::get_stop_token()).stop_requested()) {
        std::ignore = co_await admin.stopTimer.async_wait();
    }
}

} // namespace

auto collectStats(Server& server, AdminContext& admin, const StatsRequest request) -> task<ServerStats>
{
    auto [stats, tables] = co_await server.shared.adminSnapshot();
    const auto now = nowInSec();
    stats.set_now(now);
    stats.set_started(server.started);
    stats.set_uptime_sec(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - server.startedSteady)
            .count());
    for (const auto& line : admin.configuration) { stats.add_configuration(line); }
    stats.set_connections(server.openConnections);
    *stats.mutable_counters() = countersOf(server.shared.counters);
    *stats.mutable_process() = processStats(admin.gameThreads);
    auto byPhase = std::array<std::int32_t, 4>{};
    auto connected = 0;
    auto reconnecting = 0;
    auto inLobby = 0;
    auto searching = 0;
    auto readyCheck = 0;
    auto inGame = 0;
    for (const auto& table : tables) {
        const auto sch = table->sch;
        auto info = co_await stdx::starts_on(sch, describeTable(table));
        const auto seats = info.seats_size();
        ++byPhase.at(static_cast<std::size_t>(info.phase()));
        for (const auto& seat : info.seats()) { ++(seat.connected() ? connected : reconnecting); }
        if (info.phase() == TablePhaseInfo::PHASE_GAME) {
            inGame += seats;
        } else if (info.phase() == TablePhaseInfo::PHASE_SEATED) {
            readyCheck += seats;
        } else if (info.phase() == TablePhaseInfo::PHASE_LOBBY) {
            (info.kind() == PartyKind::MATCH ? searching : inLobby) += seats;
        }
        if (request.tables()) { *stats.add_tables_info() = std::move(info); }
    }
    stats.set_tables_lobby(byPhase[TablePhaseInfo::PHASE_LOBBY]);
    stats.set_tables_seated(byPhase[TablePhaseInfo::PHASE_SEATED]);
    stats.set_tables_game(byPhase[TablePhaseInfo::PHASE_GAME]);
    stats.set_connected(connected);
    stats.set_reconnecting(reconnecting);
    stats.set_in_lobby(inLobby);
    stats.set_searching(searching);
    stats.set_ready_check(readyCheck);
    stats.set_in_game(inGame);
    if (request.samples()) {
        for (auto& sample : co_await copySamples(admin)) { *stats.add_samples() = std::move(sample); }
    }
    co_return stats;
}

auto handleAdminRequest(Server& server, AdminContext& admin, AdminRequest request) -> task<AdminResponse>
{
    // Counted before the stop is looked at, which is set before the counters are looked at: a request either sees
    // the stop and is refused, or is seen by it and runs to its end with the tables as they are
    server.inFlight.fetch_add(1, std::memory_order_seq_cst);
    server.adminInFlight.fetch_add(1, std::memory_order_seq_cst);
    auto inFlightGuard = ex::scope_guard{[&server]() noexcept {
        server.adminInFlight.fetch_sub(1, std::memory_order_seq_cst);
        server.inFlight.fetch_sub(1, std::memory_order_seq_cst);
    }};
    if (server.isStopping.load(std::memory_order_seq_cst)) {
        co_return failure(AdminError::ADMIN_FAILED, "server is stopping");
    }
    if (request.has_login()) { co_return co_await adminLogin(server, request.login()); }
    auto& shared = server.shared;
    const auto token = serverTokenOf(request.auth_token());
    const auto name = token ? co_await shared.authenticateAdmin(request.player_id(), *token) : std::nullopt;
    if (not name) {
        PREF_W("admin API, unauthorized: {}", PREF_V(request.player_id()));
        co_return failure(AdminError::ADMIN_UNAUTHORIZED, "not an administrator");
    }
    const auto actor = Actor{.id = PlayerId{request.player_id()}, .name = *name};
    auto result = AdminResponse{};
    if (request.has_who_am_i()) {
        result.mutable_session()->set_player_id(actor.id);
        result.mutable_session()->set_player_name(actor.name);
        co_return result;
    }
    if (request.has_logout()) {
        co_await shared.revokeAuthToken(actor.id, *token); // NOLINT(bugprone-unchecked-optional-access)
        co_return result;
    }
    if (request.has_stats()) {
        *result.mutable_stats() = co_await collectStats(server, admin, request.stats());
        result.mutable_stats()->mutable_maintenance()->set_stop_when_idle(co_await isStopWhenIdle(admin));
        co_return result;
    }
    if (request.has_log()) {
        if (admin.log) { *result.mutable_log() = admin.log->lines(request.log()); }
        co_return result;
    }
    if (request.has_stop()) { co_return co_await stopServer(server, admin, actor, request.stop()); }
    if (request.has_set_maintenance()) {
        co_return co_await setMaintenance(server, admin, actor, request.set_maintenance());
    }
    co_return co_await handleAction(server, actor, request);
}

auto runAdmin(Server& server, AdminContext& admin, std::optional<Acceptor> acceptor) -> task<>
{
    if (acceptor) {
        co_await ex::when_any(
            stdx::starts_on(admin.sch, acceptAdmin(server, admin, std::move(*acceptor))),
            stdx::starts_on(admin.sch, sampleStats(server, admin)),
            stdx::starts_on(admin.sch, watchIdle(server, admin)),
            stdx::starts_on(admin.sch, waitForStop(admin)));
    } else {
        co_await ex::when_any(
            stdx::starts_on(admin.sch, sampleStats(server, admin)),
            stdx::starts_on(admin.sch, watchIdle(server, admin)),
            stdx::starts_on(admin.sch, waitForStop(admin)));
    }
}

} // namespace pref
