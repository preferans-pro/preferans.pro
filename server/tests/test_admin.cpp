// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// What the administrators see and do: the activity of the players in the data (their sessions and the events of their
// accounts) and the admin API of the server

#include "admin.hpp"
#include "auth.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "harness.hpp"
#include "live_state.hpp"
#include "server.hpp"

#include <SQLiteCpp/SQLiteCpp.h>
#include <catch2/catch_all.hpp>
#include <exec/scope.hpp>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace pref {
namespace {

using Row = std::vector<std::string>;

// The rows of a query of the database, every column as text
[[nodiscard]] auto rowsOf(const fs::path& path, const std::string& sql) -> std::vector<Row>
{
    auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
    auto query = SQLite::Statement{db, sql};
    auto result = std::vector<Row>{};
    while (query.executeStep()) {
        auto& row = result.emplace_back();
        for (auto column = 0; column < query.getColumnCount(); ++column) {
            row.push_back(query.getColumn(column).getString());
        }
    }
    return result;
}

// A test server whose store writes a database of its own, in a directory that goes with it
struct DatabaseTest {
    explicit DatabaseTest(const std::string_view name)
        : dir{fs::temp_directory_path() / fmt::format("pref-test-{}-{}", name, ::getpid())}
    {
        fs::create_directories(dir);
        path = dir / "game.db";
    }
    DatabaseTest(const DatabaseTest&) = delete;
    DatabaseTest(DatabaseTest&&) = delete;
    auto operator=(const DatabaseTest&) -> DatabaseTest& = delete;
    auto operator=(DatabaseTest&&) -> DatabaseTest& = delete;
    ~DatabaseTest()
    {
        if (not server.shared.isStopping) {
            stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        }
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }

    // The data of the store goes to the database, and from now on its changes
    auto useDatabase() -> void
    {
        server.shared.store.path = path;
        server.shared.saveDelay = 0ms;
        REQUIRE(storeGameData(path, data));
    }

    // What is changed is in the database: the writes on their way are over, and what is left is written
    auto written() -> void
    {
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty()));
        REQUIRE(server.shared.store.flush());
    }

    [[nodiscard]] auto rows(const std::string& sql) const -> std::vector<Row>
    { return rowsOf(path, sql); }

    fs::path dir;
    fs::path path;
    TestServer test;
    Server& server = test.server;
    GameData& data = server.shared.store.data;
};

// What the admin API answers a request, run on the server of the test: on its thread, as the connections run
[[nodiscard]] auto ask(TestServer& test, AdminContext& admin, AdminRequest request) -> AdminResponse
{
    auto result = AdminResponse{};
    test.run([&](AdminRequest r) -> task<> {
        result = co_await handleAdminRequest(test.server, admin, std::move(r));
    }(std::move(request)));
    return result;
}

[[nodiscard]] auto adminLogin(const std::string_view name, const std::string_view password) -> AdminRequest
{
    auto result = AdminRequest{};
    result.mutable_login()->set_player_name(std::string{name});
    result.mutable_login()->set_password(std::string{password});
    return result;
}

// A request of the administrator of the session
[[nodiscard]] auto asAdmin(const AdminSession& session) -> AdminRequest
{
    auto result = AdminRequest{};
    result.set_player_id(session.player_id());
    result.set_auth_token(session.auth_token());
    return result;
}

// Collects what the server has sent to the client, off the thread of the test: Catch2 checks nothing there
auto drainQuietly(Client& client) -> void
{
    const auto onPayload = [&](const sys::error_code&, std::string payload) {
        if (payload.starts_with('\0')) {
            client.closeReason = payload.substr(1);
            return;
        }
        if (auto msg = Message{}; msg.ParseFromString(payload)) { client.inbox.push_back(std::move(msg)); }
    };
    while (client.ch->try_receive(onPayload)) { }
}

// A new connection of the user with a token of its own, not sent to the server yet: the token goes through the shared
// state, a write of the store may be on its way
auto connectWithToken(TestServer& test, const std::string_view name) -> Client&
{
    auto& client = test.connect(name);
    client.authToken = bytes2hex(generateToken());
    test.run(test.server.shared.addAuthToken(client.id, hashToken(hex2bytes(client.authToken))));
    return client;
}

} // namespace

TEST_CASE("the activity of the players")
{
    auto db = DatabaseTest{"activity"};
    auto& test = db.test;
    auto& server = db.server;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(db.data, name); }
    befriend(db.data, {"anna", "boris", "clara"});
    userByPlayerId(db.data, idOf("anna"))->get().set_password(hashPassword("secret"));
    db.useDatabase();
    const auto logins = [&] {
        return db.rows("SELECT player_id, kind, client, client_version, duration >= 0 FROM logins ORDER BY id");
    };
    const auto lastSeen = [&](const std::string_view name) {
        return std::stoll(db.rows(fmt::format("SELECT last_seen FROM users WHERE player_id = '{}'", idOf(name)))[0][0]);
    };

    SECTION("a session per connection that logs in, with how and with what client, until it ends")
    {
        auto& anna = test.connect("anna");
        test.send(anna, makeLoginRequest(anna, "wrong"));
        REQUIRE(anna.session.id == 0);
        db.written();
        REQUIRE(std::empty(logins())); // a login that fails is no session

        auto request = makeLoginRequest(anna, "secret");
        request.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
        request.mutable_client()->set_version("1.2.3");
        test.send(anna, request);
        REQUIRE(anna.session.id != 0);
        REQUIRE(anna.session.login.id != 0);
        auto& boris = test.auth("boris"); // an older client says nothing of itself
        const auto borisLogin = boris.session.login.id;
        REQUIRE(borisLogin == anna.session.login.id + 1);
        db.written();
        REQUIRE(
            logins()
            == std::vector<Row>{
                {idOf("anna"), "password", "web", "1.2.3", "0"}, {idOf("boris"), "token", "unknown", "unknown", "0"}});

        // a change of the table is the same session
        test.join(anna, boris);
        REQUIRE(test.tableOf("boris") == test.tableOf("anna"));
        REQUIRE(boris.session.login.id == borisLogin);
        test.leaveParty(boris);
        REQUIRE(boris.session.login.id == borisLogin);

        // a player who names another one doesn't log out
        test.send(boris, makeFrom<Logout>(anna.id));
        REQUIRE(boris.session.login.id == borisLogin);
        // the player logs out: the session ends, they were last seen now
        test.send(anna, makeFrom<Logout>(anna.id));
        REQUIRE(anna.session.login.id == 0);
        // the connection of the other one ends: the same
        test.run(connectionClosed(server, boris.session));
        db.written();
        REQUIRE(
            logins()
            == std::vector<Row>{
                {idOf("anna"), "password", "web", "1.2.3", "1"}, {idOf("boris"), "token", "unknown", "unknown", "1"}});
        REQUIRE(lastSeen("anna") > 0);
        REQUIRE(lastSeen("boris") > 0);
        REQUIRE(lastSeen("clara") == 0);
    }

    SECTION("a new connection of the player is a new session, the old one ends with its connection")
    {
        auto& first = test.auth("clara");
        auto& second = test.auth("clara");
        REQUIRE(first.closeReason == "Another tab connected");
        REQUIRE(second.session.login.id == first.session.login.id + 1);
        test.run(connectionClosed(server, first.session));
        db.written();
        REQUIRE(db.rows("SELECT duration >= 0 FROM logins ORDER BY id") == std::vector<Row>{{"1"}, {"0"}});
        // the same connection logged in anew: the session it had ends
        auto request = makeAuthRequest(second);
        test.send(second, request);
        db.written();
        REQUIRE(db.rows("SELECT duration >= 0 FROM logins ORDER BY id") == std::vector<Row>{{"1"}, {"1"}, {"0"}});
    }

    SECTION("a version of a client that isn't printable or is too long is unknown")
    {
        for (const auto& version : {std::string(MaxClientVersionLength + 1, 'x'), std::string{"1.0\n"}}) {
            auto& client = test.connect("boris");
            client.authToken = bytes2hex(generateToken());
            test.run(server.shared.addAuthToken(client.id, hashToken(hex2bytes(client.authToken))));
            auto request = makeAuthRequest(client);
            request.mutable_client()->set_kind(ClientKind::CLIENT_NATIVE);
            request.mutable_client()->set_version(version);
            test.send(client, request);
            REQUIRE(client.session.id != 0);
        }
        db.written();
        REQUIRE(
            db.rows("SELECT client, client_version FROM logins")
            == std::vector<Row>{{"native", "unknown"}, {"native", "unknown"}});
    }

    SECTION("a sign-up is a session and an event")
    {
        auto& elena = test.connect("elena");
        test.send(elena, makeSignUpRequest("elena", "a password"));
        REQUIRE(elena.session.id != 0);
        db.written();
        const auto id = elena.session.playerId;
        REQUIRE(db.rows("SELECT player_id, kind FROM logins") == std::vector<Row>{{id, "sign-up"}});
        REQUIRE(
            db.rows("SELECT kind, player_id, actor_id, new_value FROM events")
            == std::vector<Row>{{"sign-up", id, id, "elena"}});
        REQUIRE(std::stoll(db.rows("SELECT created FROM users WHERE player_name = 'elena'")[0][0]) > 0);
    }

    SECTION("what the players do to their accounts are events, which go with the account")
    {
        auto& shared = server.shared;
        // what the shared state answers, checked on the thread of the test (Catch2 isn't thread-safe)
        auto renamed = std::vector<ChangeNameError>{};
        auto isPasswordChanged = false;
        auto avatars = std::vector<std::optional<AvatarVersion>>{};
        test.run([&] -> task<> {
            renamed.push_back(co_await shared.renameUser(idOf("boris"), "boreas"));
            renamed.push_back(co_await shared.renameUser(idOf("boris"), "boreas")); // the same: nothing happens
            const auto hash = co_await shared.passwordHash(idOf("boris"));
            isPasswordChanged = co_await shared.changePassword(idOf("boris"), hash.value_or(""), "new hash", "token");
            avatars.push_back(co_await shared.setAvatar(idOf("boris"), "picture"));
            avatars.push_back(co_await shared.setAvatar(idOf("boris"), ""));
            avatars.push_back(co_await shared.setAvatar(idOf("boris"), "")); // none already: nothing happens
            co_await shared.acceptTerms(idOf("clara")); // accepted already: nothing happens
        }());
        REQUIRE(renamed == std::vector{ChangeNameError::CHANGE_NAME_OK, ChangeNameError::CHANGE_NAME_OK});
        REQUIRE(isPasswordChanged);
        REQUIRE(std::size(avatars) == 3);
        REQUIRE(avatars[0].value_or(0) > 0);
        userByPlayerId(db.data, idOf("clara"))->get().set_terms_accepted(false);
        test.run(shared.acceptTerms(idOf("clara")));
        db.written();
        REQUIRE(
            db.rows("SELECT kind, player_id, actor_id, old_value, new_value, number > 0 FROM events ORDER BY id")
            == std::vector<Row>{
                {"rename", idOf("boris"), idOf("boris"), "boris", "boreas", "0"},
                {"password-changed", idOf("boris"), idOf("boris"), "", "", "0"},
                {"avatar-changed", idOf("boris"), idOf("boris"), "", "", "1"},
                {"avatar-changed", idOf("boris"), idOf("boris"), "", "", "0"},
                {"terms-accepted", idOf("clara"), idOf("clara"), "", "", "0"}});

        // the account deleted: the events of the player go, that it was deleted stays, of nobody and without the name
        auto isRemoved = false;
        test.run([&] -> task<> { isRemoved = co_await shared.removeUser(idOf("boris")); }());
        REQUIRE(isRemoved);
        db.written();
        REQUIRE(
            db.rows("SELECT kind, player_id, actor_id, old_value FROM events WHERE player_id = 'id-boris'")
            == std::vector<Row>{{"account-deleted", idOf("boris"), "", ""}});
        REQUIRE(std::size(db.rows("SELECT * FROM events")) == 2);
    }

    SECTION("the start and the stop of the server are events")
    {
        test.run(server.shutdown());
        REQUIRE(db.rows("SELECT kind, player_id, actor_id FROM events") == std::vector<Row>{{"server-stop", "", ""}});
    }
}

TEST_CASE("the admin API")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    const auto names = {"anna", "boris", "clara", "dmitri", "elena", "fedor", "greta", "hanna"};
    for (const auto* name : names) { addUser(data, name); }
    for (const auto* name : names) {
        for (const auto* other : names) {
            if (std::string_view{name} < std::string_view{other}) {
                REQUIRE(addFriends(data, idOf(name), idOf(other)));
            }
        }
    }
    for (const auto* name : {"anna", "boris"}) {
        userByPlayerId(data, idOf(name))->get().set_password(hashPassword("secret"));
    }
    userByPlayerId(data, idOf("anna"))->get().set_admin(true);
    auto admin = AdminContext{server.ex};

    SECTION("only an administrator with the token of their login")
    {
        REQUIRE(ask(test, admin, adminLogin("anna", "wrong")).error() == AdminError::ADMIN_UNAUTHORIZED);
        REQUIRE(ask(test, admin, adminLogin("nobody", "secret")).error() == AdminError::ADMIN_UNAUTHORIZED);
        // a player who isn't one is told the same, with the right password
        REQUIRE(ask(test, admin, adminLogin("boris", "secret")).error() == AdminError::ADMIN_UNAUTHORIZED);
        const auto login = ask(test, admin, adminLogin("anna", "secret"));
        REQUIRE(login.error() == AdminError::ADMIN_OK);
        const auto session = login.session();
        REQUIRE(session.player_id() == idOf("anna"));
        REQUIRE(session.player_name() == "anna");
        REQUIRE(std::size(session.auth_token()) == 64);
        REQUIRE(std::size(userByPlayerId(data, idOf("anna"))->get().auth_tokens()) == 1);
        REQUIRE(server.shared.counters.refusedLogins == 3);

        auto whoAmI = asAdmin(session);
        whoAmI.mutable_who_am_i();
        REQUIRE(ask(test, admin, whoAmI).session().player_name() == "anna");
        // a request without the token, with another one or with what isn't one
        for (const auto* token :
             {"", "00", "not hex", "0000000000000000000000000000000000000000000000000000000000000000"}) {
            auto request = whoAmI;
            request.set_auth_token(token);
            REQUIRE(ask(test, admin, request).error() == AdminError::ADMIN_UNAUTHORIZED);
        }
        // the token of a player who isn't an administrator, of the game
        auto& boris = test.auth("boris");
        auto request = whoAmI;
        request.set_player_id(boris.id);
        request.set_auth_token(boris.authToken);
        REQUIRE(ask(test, admin, request).error() == AdminError::ADMIN_UNAUTHORIZED);
        // an administrator who is banned, or isn't one anymore
        userByPlayerId(data, idOf("anna"))->get().set_banned(true);
        REQUIRE(ask(test, admin, whoAmI).error() == AdminError::ADMIN_UNAUTHORIZED);
        userByPlayerId(data, idOf("anna"))->get().set_banned(false);
        REQUIRE(ask(test, admin, whoAmI).error() == AdminError::ADMIN_OK);
        // logged out: the token is gone
        auto logout = asAdmin(session);
        logout.mutable_logout();
        REQUIRE(ask(test, admin, logout).error() == AdminError::ADMIN_OK);
        REQUIRE(ask(test, admin, whoAmI).error() == AdminError::ADMIN_UNAUTHORIZED);
        REQUIRE(std::empty(userByPlayerId(data, idOf("anna"))->get().auth_tokens()));
    }

    SECTION("what the server is: the players, the tables, the store, the process")
    {
        auto stop = ex::scope_guard{
            [&] noexcept { stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown())); }};
        const auto session = ask(test, admin, adminLogin("anna", "secret")).session();
        auto request = asAdmin(session);
        request.mutable_stats()->set_tables(true);
        // a solo player, a party of two, two who look for a match, a game of three, one of whom has lost the connection
        auto& anna = test.auth("anna");
        std::ignore = test.party({"boris", "clara"});
        std::ignore = test.match({"dmitri", "elena"});
        const auto players = test.party({"fedor", "greta", "hanna"});
        test.readyCheck(players);
        REQUIRE(test.tableOf("fedor")->phase() == TablePhase::Game);
        test.run(connectionClosed(server, players[2]->session));
        const auto stats = ask(test, admin, request).stats();
        REQUIRE(stats.users() == 8);
        REQUIRE(stats.seated() == 8);
        REQUIRE(stats.connected() == 7);
        REQUIRE(stats.reconnecting() == 1);
        REQUIRE(stats.in_lobby() == 3);
        REQUIRE(stats.searching() == 2);
        REQUIRE(stats.ready_check() == 0);
        REQUIRE(stats.in_game() == 3);
        REQUIRE(stats.tables() == 4);
        REQUIRE(stats.tables_lobby() == 3);
        REQUIRE(stats.tables_game() == 1);
        REQUIRE(stats.parties() == 2);
        REQUIRE(stats.matches() == 1);
        REQUIRE(stats.open_match_seats() == 1);
        REQUIRE(stats.counters().logins_token() == 8);
        REQUIRE(stats.counters().games_started() == 1);
        REQUIRE(stats.last_game_id() == 1);
        REQUIRE(stats.max_tables() == static_cast<std::int32_t>(DefaultMaxTables));
        REQUIRE_FALSE(stats.store().has_database());
        REQUIRE(stats.process().rss_bytes() > 0);
        REQUIRE(stats.process().open_files() > 0);
        REQUIRE(stats.uptime_sec() >= 0);
        REQUIRE(stats.tables_info_size() == 4);
        const auto& game = *rng::find(stats.tables_info(), TablePhaseInfo::PHASE_GAME, &TableInfo::phase);
        REQUIRE(game.game_id() == 1);
        REQUIRE(game.deal_id() == 1);
        REQUIRE(game.stage() == GameStage::BIDDING);
        REQUIRE(game.seats_size() == 3);
        REQUIRE(rng::count_if(game.seats(), &SeatInfo::is_turn) == 1);
        const auto& gone = *rng::find(game.seats(), players[2]->id, &SeatInfo::player_id);
        REQUIRE_FALSE(gone.connected());
        REQUIRE(gone.disconnected_at() > 0);
        REQUIRE(gone.reconnect_left_sec() > 0);
        const auto& match = *rng::find(stats.tables_info(), PartyKind::MATCH, &TableInfo::kind);
        REQUIRE(match.seats_size() == 2);
        REQUIRE(match.kind_since() > 0);
        REQUIRE(match.seats(0).seated_since() > 0);
        // without the tables: the numbers only
        request.mutable_stats()->set_tables(false);
        REQUIRE(ask(test, admin, request).stats().tables_info_size() == 0);
        REQUIRE(ask(test, admin, request).stats().in_game() == 3);
        std::ignore = anna;
    }

    SECTION("the server stops when it is asked to")
    {
        const auto session = ask(test, admin, adminLogin("anna", "secret")).session();
        auto request = asAdmin(session);
        request.mutable_stop();
        auto response = AdminResponse{};
        // the admin API runs, samples what the server is, and completes once it is asked to stop
        test.run(runAdmin(server, admin, std::nullopt), [&] -> task<> {
            response = co_await handleAdminRequest(server, admin, request);
        }());
        REQUIRE(response.error() == AdminError::ADMIN_OK);
        REQUIRE(admin.isStopRequested);
        REQUIRE(std::size(admin.samples) == 1);
    }
}

TEST_CASE("the moderation of the admin API")
{
    auto db = DatabaseTest{"moderation"};
    auto& test = db.test;
    auto& server = db.server;
    auto& data = db.data;
    const auto names = {"anna", "boris", "clara", "dmitri", "elena"};
    for (const auto* name : names) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara", "dmitri", "elena"});
    for (const auto* name : {"anna", "boris"}) {
        userByPlayerId(data, idOf(name))->get().set_password(hashPassword("secret password"));
    }
    userByPlayerId(data, idOf("anna"))->get().set_admin(true);
    db.useDatabase();
    auto admin = AdminContext{server.ex};
    const auto session = ask(test, admin, adminLogin("anna", "secret password")).session();
    const auto act = [&](const auto& fill) {
        auto request = asAdmin(session);
        fill(request);
        return ask(test, admin, std::move(request));
    };
    const auto errorOf = [&](const auto& fill) { return act(fill).error(); };
    const auto events = [&](const std::string_view kind) {
        db.written();
        return db.rows(
            fmt::format("SELECT player_id, actor_id, new_value, number FROM events WHERE kind = '{}'", kind));
    };
    const auto sessionEndedOf = [](const Client& client) {
        const auto ended = received<SessionEnded>(client);
        REQUIRE(std::size(ended) == 1);
        REQUIRE(client.closeReason == SessionEndedReason);
        return ended.front();
    };

    SECTION("a kick: the player leaves the table and the game, told why")
    {
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Game);
        const auto kick = [&](const std::string_view name, const std::string_view reason) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_kick()->set_player_id(idOf(name));
                r.mutable_kick()->set_reason(std::string{reason});
            });
        };
        REQUIRE(kick("clara", "be nice") == AdminError::ADMIN_OK);
        const auto notice = sessionEndedOf(*players[1]);
        REQUIRE(notice.reason() == SessionEndReason::SESSION_KICKED);
        REQUIRE(notice.text() == "be nice");
        REQUIRE(seatedIds(*table) == idsOf({"boris", "dmitri"}));
        REQUIRE(table->phase() == TablePhase::Lobby); // the game is over for the others
        REQUIRE(not std::empty(received<PlayerLeft>(*players[0])));
        REQUIRE(kick("clara", "") == AdminError::ADMIN_NOT_ONLINE);
        REQUIRE(kick("nobody", "") == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(events("kick") == std::vector<Row>{{idOf("clara"), idOf("anna"), "be nice", "0"}});
        // the player may come back: a kick isn't a ban
        auto& clara = test.auth("clara");
        REQUIRE(clara.session.id != 0);
    }

    SECTION("an action that has begun ends before a stop freezes the tables")
    {
        // A stop of the server freezes the tables, which refuse every step from then on, the kick of a ban among
        // them. A ban that was between the data and the table left the banned player seated in what the stop saved.
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        REQUIRE(test.tableOf("boris")->phase() == TablePhase::Game);
        auto request = asAdmin(session);
        request.mutable_ban()->set_player_id(idOf("clara"));
        request.mutable_ban()->set_reason("cheating");
        auto answer = AdminResponse{};
        auto snapshot = std::optional<LiveState>{};
        const auto ban = [&]() -> task<> { answer = co_await handleAdminRequest(server, admin, request); };
        const auto freeze = [&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); };
        // the ban begins, and the stop before it is over
        test.run(ban(), freeze());
        REQUIRE(answer.error() == AdminError::ADMIN_OK);
        REQUIRE(sessionEndedOf(*players[1]).reason() == SessionEndReason::SESSION_BANNED);
        // what the stop saves is the table as the ban left it: the two others, their game over
        REQUIRE(snapshot);
        REQUIRE(snapshot->tables_size() == 1);
        auto saved = std::vector<PlayerId>{};
        for (const auto& player : snapshot->tables(0).players()) { saved.emplace_back(player.id()); }
        rng::sort(saved);
        auto left = std::vector<PlayerId>{idOf("boris"), idOf("dmitri")};
        rng::sort(left);
        REQUIRE(saved == left);
        REQUIRE(snapshot->tables(0).stage() == GameStage::UNKNOWN);
        // and a request that comes after the stop has begun changes nothing
        REQUIRE(
            errorOf([&](AdminRequest& r) { r.mutable_ban()->set_player_id(idOf("boris")); })
            == AdminError::ADMIN_FAILED);
        REQUIRE_FALSE(isBanned(userByPlayerId(data, idOf("boris"))->get(), nowInSec()));
    }

    SECTION("no request is taken while a stop waits for an action")
    {
        // The stop waits for the action that has begun and takes no other one meanwhile: one after another, they
        // would keep it waiting, and each would find the tables a moment nearer to their freeze
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Game);
        // for as long as the password takes, whatever the machine is busy with
        server.requestWaitTimeout = 2min;
        auto passwords = HeldPasswords{server};
        auto scope = ex::async_scope{};
        auto request = asAdmin(session);
        request.mutable_reset_password()->set_player_id(idOf("clara"));
        request.mutable_reset_password()->set_password("a new password");
        auto late = asAdmin(session);
        late.mutable_ban()->set_player_id(idOf("boris"));
        auto answer = AdminResponse{};
        auto lateAnswer = AdminResponse{};
        auto snapshot = std::optional<LiveState>{};
        const auto reset = [&]() -> task<> { answer = co_await handleAdminRequest(server, admin, request); };
        const auto ban = [&]() -> task<> { lateAnswer = co_await handleAdminRequest(server, admin, late); };
        const auto freeze = [&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); };
        // (checks, not requirements, from here to the end of both: a scope isn't left with its pieces)
        test.begin(scope, reset());
        CHECK(server.adminInFlight.load() == 1);
        test.begin(scope, freeze());
        CHECK(server.isStopping.load());
        CHECK_FALSE(server.isFreezing.load());
        test.run(ban());
        CHECK(lateAnswer.error() == AdminError::ADMIN_FAILED);
        CHECK(lateAnswer.detail() == "server is stopping");
        CHECK(server.adminInFlight.load() == 1);
        CHECK(passwords.checkOne());
        test.end(scope);
        // the one that had begun is done, at the table too, and the stop has the table as it left it
        CHECK(answer.error() == AdminError::ADMIN_OK);
        CHECK_FALSE(server.isCutByFreeze.load());
        CHECK(seatedIds(*table) == idsOf({"boris", "dmitri"}));
        CHECK(snapshot);
        if (snapshot) {
            CHECK(snapshot->tables_size() == 1);
            if (snapshot->tables_size() == 1) { CHECK(snapshot->tables(0).players_size() == 2); }
        }
        CHECK_FALSE(isBanned(userByPlayerId(data, idOf("boris"))->get(), nowInSec()));
    }

    SECTION("an action that a stop doesn't wait out is told")
    {
        // The stop waits for an action only for so long (`requestWaitTimeout`: here not at all) and then freezes the
        // tables under it: what the action changes in the data is changed, and its step at the table is refused (a
        // banned player stays seated in what the stop has, and the next start drops that table). The log names the
        // action as it begins and as the one that was cut, for whoever looks why.
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Game);
        server.requestWaitTimeout = 0ms;
        // A new password is hashed before it is set and the player is taken from the table: the action waits for
        // that for as long as the test has it
        auto passwords = HeldPasswords{server};
        auto scope = ex::async_scope{};
        auto request = asAdmin(session);
        request.mutable_reset_password()->set_player_id(idOf("clara"));
        request.mutable_reset_password()->set_password("a new password");
        auto answer = AdminResponse{};
        const auto reset = [&]() -> task<> { answer = co_await handleAdminRequest(server, admin, request); };
        const auto log = LogCapture{};
        // (checks, not requirements, from here to the end of both: a scope isn't left with its pieces)
        test.begin(scope, reset());
        CHECK(server.adminInFlight.load() == 1);
        // The stop begins, freezes the tables and is over, the action still on its way. The table is in what the
        // next server gets, the three of them at it: the stop doesn't wait once more for an action that only waits
        // for the hash of a password (it used to, and gave the snapshot up when the hash took that long too).
        auto snapshot = std::optional<LiveState>{};
        test.run([&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); }());
        CHECK(snapshot);
        if (snapshot) {
            CHECK(snapshot->tables_size() == 1);
            if (snapshot->tables_size() == 1) { CHECK(snapshot->tables(0).players_size() == 3); }
        }
        CHECK(server.isCutByFreeze.load());
        CHECK(server.adminInFlight.load() == 1);
        CHECK(server.passwordsInFlight.load() == 1);
        CHECK(passwords.checkOne());
        test.end(scope);
        // the password is set, and the player is at the table still: the table refused the step
        CHECK(answer.error() == AdminError::ADMIN_OK);
        CHECK(seatedIds(*table) == idsOf({"boris", "clara", "dmitri"}));
        // told as it begins, as the stop goes on without it, and as it ends
        const auto lines = log.lines();
        const auto lineOf = [&](const std::string_view text) {
            const auto it
                = rng::find_if(lines, [&](const LogCapture::Line& line) { return line.message.contains(text); });
            return rng::distance(std::begin(lines), it);
        };
        const auto none = rng::distance(lines);
        const auto cut = lineOf("1 action(s) of administrators and 0 login(s) haven't ended");
        CHECK(lineOf("reset password begins") < none);
        CHECK(cut < none);
        CHECK(lineOf("reset password ended after the tables were frozen") < none);
        CHECK(cut < lineOf("reset password ended after the tables were frozen"));
    }

    SECTION("a rename that a stop doesn't wait out renames nobody")
    {
        // An administrator doesn't rename a player during a game: the table tells whether one is on. A table that a
        // stop has frozen refuses the step whatever goes on at it, which the action took for a player who isn't
        // seated: it renamed the user in the data, in the middle of a game that the stop had saved with the name.
        // (The name is checked against the password of the player first, and the stop doesn't wait for that.)
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Game);
        server.requestWaitTimeout = 0ms;
        auto passwords = HeldPasswords{server};
        auto scope = ex::async_scope{};
        auto request = asAdmin(session);
        request.mutable_rename()->set_player_id(idOf("boris"));
        request.mutable_rename()->set_name("Borya");
        auto answer = AdminResponse{};
        const auto rename = [&]() -> task<> { answer = co_await handleAdminRequest(server, admin, request); };
        // (checks, not requirements, from here to the end of both: a scope isn't left with its pieces)
        test.begin(scope, rename());
        CHECK(server.adminInFlight.load() == 1);
        auto snapshot = std::optional<LiveState>{};
        test.run([&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); }());
        CHECK(snapshot);
        CHECK(server.passwordsInFlight.load() == 1);
        CHECK(passwords.checkOne());
        test.end(scope);
        CHECK(answer.error() == AdminError::ADMIN_FAILED);
        CHECK(answer.detail() == "server is stopping");
        CHECK(userByPlayerId(data, idOf("boris"))->get().player_name() == "boris");
        CHECK(table->player(idOf("boris")).name == "boris");
    }

    SECTION("an action that ends once the tables are saved leaves them for the next start")
    {
        // The stop takes the tables without waiting for an action that waits for the hash of a password, and then
        // waits for the connections: the one of the administrator runs the action to its end (`serveAdmin`). What
        // the action records then, the reset of the password, comes before the stop in the data: the snapshot names
        // the stop as the last event, and the next start takes it only when nothing comes after. (Were the stop
        // recorded before the connections have ended, a reset at the wrong moment would cost every game.)
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        REQUIRE(test.tableOf("boris")->phase() == TablePhase::Game);
        server.requestWaitTimeout = 0ms;
        auto passwords = HeldPasswords{server};
        auto request = asAdmin(session);
        // of someone who isn't seated: the action has no step at a table
        request.mutable_reset_password()->set_player_id(idOf("elena"));
        request.mutable_reset_password()->set_password("a new password");
        auto answer = AdminResponse{};
        auto isSaved = false;
        auto stopping = ex::async_scope{};
        const auto reset = [&]() -> task<> { answer = co_await handleAdminRequest(server, admin, request); };
        const auto stop = [&]() -> task<> { isSaved = co_await server.shutdown(); };
        // (checks, not requirements, from here to the end of both: a scope isn't left with its pieces)
        // as the connection of an administrator runs it: among the connections, and to its end
        server.sessions.spawn(
            stdx::starts_on(test.pool.get_scheduler(), unstoppable(reset()))
            | stdx::upon_error([](const std::exception_ptr& e) { PrintError("reset", e); }));
        test.run([]() -> task<> { co_return; }());
        CHECK(server.adminInFlight.load() == 1);
        test.begin(stopping, stop());
        // the stop has taken the tables once it asks the connections to end, and waits for the action from then on
        const auto connections = server.sessions.get_stop_token();
        for (auto waited = 0ms; not connections.stop_requested() and waited < 1min; waited += 1ms) {
            std::this_thread::sleep_for(1ms);
        }
        CHECK(connections.stop_requested());
        CHECK(server.passwordsInFlight.load() == 1);
        CHECK(passwords.checkOne());
        test.end(stopping);
        CHECK(isSaved);
        CHECK(answer.error() == AdminError::ADMIN_OK);
        // what the next start finds: the reset, then the stop, which the snapshot names
        const auto next = GameStore{db.path};
        const auto raw = next.loadedLiveState;
        REQUIRE(raw);
        auto state = LiveState{};
        REQUIRE(state.ParseFromString(*raw));
        CHECK(state.tables_size() == 1);
        CHECK(state.stop_event_id() == next.eventId);
        CHECK(
            db.rows("SELECT kind FROM events ORDER BY id DESC LIMIT 2")
            == std::vector<Row>{{"server-stop"}, {"password-reset"}});
    }

    SECTION("a ban: no login until it ends, with the reason; the player online is kicked")
    {
        auto& boris = test.connect("boris");
        test.send(boris, makeLoginRequest(boris, "secret password"));
        REQUIRE(boris.session.id != 0);
        const auto until = nowInSec() + 3600;
        const auto ban = [&](const std::string_view name, const std::int64_t time) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_ban()->set_player_id(idOf(name));
                r.mutable_ban()->set_until(time);
                r.mutable_ban()->set_reason("cheating");
            });
        };
        REQUIRE(ban("anna", until) == AdminError::ADMIN_SELF);
        REQUIRE(ban("boris", nowInSec() - 1) == AdminError::ADMIN_BAD_REQUEST);
        REQUIRE(ban("nobody", until) == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(ban("boris", until) == AdminError::ADMIN_OK);
        const auto notice = sessionEndedOf(boris);
        REQUIRE(notice.reason() == SessionEndReason::SESSION_BANNED);
        REQUIRE(notice.ban().until() == until);
        REQUIRE(notice.ban().reason() == "cheating");
        REQUIRE_FALSE(test.tableOf("boris"));
        // with the password: told so, with the right password only
        auto& again = test.connect("boris");
        test.send(again, makeLoginRequest(again, "secret password"));
        REQUIRE(again.session.id == 0);
        const auto refused = received<LoginResponse>(again);
        REQUIRE(std::size(refused) == 1);
        REQUIRE(refused.front().error() == Banned);
        REQUIRE(refused.front().ban().until() == until);
        REQUIRE(refused.front().ban().reason() == "cheating");
        auto& wrong = test.connect("boris");
        test.send(wrong, makeLoginRequest(wrong, "wrong password"));
        REQUIRE_FALSE(received<LoginResponse>(wrong).front().has_ban());
        // with a token, which stays
        auto& withToken = test.auth("boris");
        REQUIRE(withToken.session.id == 0);
        REQUIRE(received<AuthResponse>(withToken).front().ban().reason() == "cheating");
        REQUIRE(verifyPlayerIdAndAuthToken(data, idOf("boris"), hashToken(hex2bytes(withToken.authToken))));
        REQUIRE(events("ban") == std::vector<Row>{{idOf("boris"), idOf("anna"), "cheating", std::to_string(until)}});
        // lifted: the token works again
        REQUIRE(
            errorOf([&](AdminRequest& r) { r.mutable_unban()->set_player_id(idOf("boris")); }) == AdminError::ADMIN_OK);
        auto request = makeAuthRequest(withToken);
        test.send(withToken, request);
        REQUIRE(withToken.session.id != 0);
        REQUIRE(std::size(events("unban")) == 1);
        // a ban that has ended is none
        userByPlayerId(data, idOf("clara"))->get().set_banned(true);
        userByPlayerId(data, idOf("clara"))->get().set_banned_until(1000);
        REQUIRE(test.auth("clara").session.id != 0);
    }

    SECTION("the tokens revoked, a new password: logged out everywhere")
    {
        auto& boris = test.auth("boris");
        REQUIRE(
            errorOf([&](AdminRequest& r) { r.mutable_revoke_tokens()->set_player_id(idOf("boris")); })
            == AdminError::ADMIN_OK);
        REQUIRE(sessionEndedOf(boris).reason() == SessionEndReason::SESSION_LOGGED_OUT);
        REQUIRE(std::empty(userByPlayerId(data, idOf("boris"))->get().auth_tokens()));
        auto request = makeAuthRequest(boris);
        test.send(boris, request);
        REQUIRE(boris.session.id == 0);

        const auto reset = [&](const std::string_view password) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_reset_password()->set_player_id(idOf("boris"));
                r.mutable_reset_password()->set_password(std::string{password});
            });
        };
        REQUIRE(reset("short") == AdminError::ADMIN_INVALID_PASSWORD);
        REQUIRE(reset("boris") == AdminError::ADMIN_INVALID_PASSWORD);
        auto& online = test.auth("boris");
        REQUIRE(reset("a new password") == AdminError::ADMIN_OK);
        REQUIRE(sessionEndedOf(online).reason() == SessionEndReason::SESSION_LOGGED_OUT);
        auto& withOld = test.connect("boris");
        test.send(withOld, makeLoginRequest(withOld, "secret password"));
        REQUIRE(withOld.session.id == 0);
        auto& withNew = test.connect("boris");
        test.send(withNew, makeLoginRequest(withNew, "a new password"));
        REQUIRE(withNew.session.id != 0);
        REQUIRE(std::size(events("password-reset")) == 1);
        REQUIRE(std::size(events("tokens-revoked")) == 1);
    }

    SECTION("a new name: told to the table, the one to log in with, carried to another table")
    {
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        const auto rename = [&](const std::string_view name, const std::string_view newName) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_rename()->set_player_id(idOf(name));
                r.mutable_rename()->set_name(std::string{newName});
            });
        };
        REQUIRE(rename("boris", "x") == AdminError::ADMIN_INVALID_NAME);
        REQUIRE(rename("boris", "Secret password") == AdminError::ADMIN_INVALID_NAME); // the rules of the name
        REQUIRE(rename("boris", "Clara") == AdminError::ADMIN_NAME_TAKEN);
        REQUIRE(rename("boris", "Bob") == AdminError::ADMIN_OK);
        REQUIRE(received<PlayerUpdated>(boris).back().player_name() == "Bob");
        REQUIRE(userByPlayerId(data, idOf("boris"))->get().player_name() == "Bob");
        // to another table with the new name, though the connection logged in with the old one
        test.join(clara, boris);
        REQUIRE(test.tableOf("boris")->player(idOf("boris")).name == "Bob");
        REQUIRE(received<PlayerJoined>(clara).back().player_name() == "Bob");
        // not during a game
        auto& dmitri = test.auth("dmitri");
        test.join(clara, dmitri);
        test.readyCheck({&clara, &boris, &dmitri});
        REQUIRE(test.tableOf("boris")->phase() == TablePhase::Game);
        REQUIRE(rename("boris", "Boreas") == AdminError::ADMIN_IN_GAME);
        // offline: the user only
        REQUIRE(rename("elena", "Helen") == AdminError::ADMIN_OK);
        REQUIRE(
            events("rename")
            == std::vector<Row>{
                {idOf("boris"), idOf("anna"), "Bob", "0"}, {idOf("elena"), idOf("anna"), "Helen", "0"}});
        auto& bob = test.connect("Bob");
        test.send(bob, makeLoginRequest(bob, "secret password"));
        REQUIRE(bob.session.id != 0);
    }

    SECTION("the flags: an administrator, a subscription, the terms to accept again")
    {
        const auto flag = [&](const std::string_view name, const UserFlag userFlag, const bool value) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_set_flag()->set_player_id(idOf(name));
                r.mutable_set_flag()->set_flag(userFlag);
                r.mutable_set_flag()->set_value(value);
            });
        };
        REQUIRE(flag("anna", UserFlag::FLAG_ADMIN, false) == AdminError::ADMIN_LAST_ADMIN);
        REQUIRE(flag("boris", UserFlag::FLAG_ADMIN, true) == AdminError::ADMIN_OK);
        REQUIRE(userByPlayerId(data, idOf("boris"))->get().admin());
        REQUIRE(flag("anna", UserFlag::FLAG_ADMIN, false) == AdminError::ADMIN_OK);
        REQUIRE_FALSE(userByPlayerId(data, idOf("anna"))->get().admin());
        // the administrator isn't one anymore: their token doesn't work for the admin API
        REQUIRE(flag("boris", UserFlag::FLAG_SUBSCRIPTION, true) == AdminError::ADMIN_UNAUTHORIZED);
        userByPlayerId(data, idOf("anna"))->get().set_admin(true);
        REQUIRE(flag("boris", UserFlag::FLAG_SUBSCRIPTION, true) == AdminError::ADMIN_OK);
        REQUIRE(userByPlayerId(data, idOf("boris"))->get().subscription());
        REQUIRE(flag("clara", UserFlag::FLAG_TERMS_ACCEPTED, false) == AdminError::ADMIN_OK);
        auto& clara = test.auth("clara");
        REQUIRE(clara.session.id == 0);
        REQUIRE(received<AuthResponse>(clara).front().terms_required());
        REQUIRE(flag("nobody", UserFlag::FLAG_SUBSCRIPTION, true) == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(std::size(events("admin")) == 2);
        REQUIRE(events("terms-reset") == std::vector<Row>{{idOf("clara"), idOf("anna"), "", "0"}});
    }

    SECTION("the picture removed, told to the table")
    {
        auto& boris = test.auth("boris");
        userByPlayerId(data, idOf("boris"))->get().set_avatar_version(7);
        test.tableOf("boris")->player(idOf("boris")).avatarVersion = 7;
        REQUIRE(
            errorOf([&](AdminRequest& r) { r.mutable_remove_avatar()->set_player_id(idOf("boris")); })
            == AdminError::ADMIN_OK);
        REQUIRE(userByPlayerId(data, idOf("boris"))->get().avatar_version() == 0);
        REQUIRE(received<PlayerUpdated>(boris).back().avatar_version() == 0);
        REQUIRE(std::size(events("avatar-removed")) == 1);
    }

    SECTION("an account deleted: not of oneself, not during a game unless by force")
    {
        const auto remove = [&](const std::string_view name, const bool force) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_delete_user()->set_player_id(idOf(name));
                r.mutable_delete_user()->set_force(force);
            });
        };
        REQUIRE(remove("anna", false) == AdminError::ADMIN_SELF);
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        REQUIRE(remove("boris", false) == AdminError::ADMIN_IN_GAME);
        REQUIRE(userByPlayerId(data, idOf("boris")));
        REQUIRE(remove("boris", true) == AdminError::ADMIN_OK);
        REQUIRE(sessionEndedOf(*players[0]).reason() == SessionEndReason::SESSION_ACCOUNT_DELETED);
        REQUIRE_FALSE(userByPlayerId(data, idOf("boris")));
        REQUIRE(remove("elena", false) == AdminError::ADMIN_OK);
        REQUIRE(remove("elena", false) == AdminError::ADMIN_NOT_FOUND);
        // what the administrator did stays, as the moderation record
        REQUIRE(
            events("account-deleted")
            == std::vector<Row>{{idOf("boris"), idOf("anna"), "", "0"}, {idOf("elena"), idOf("anna"), "", "0"}});
    }

    SECTION("a user made by an administrator accepts the terms at the first login")
    {
        const auto create = [&](const std::string_view name, const std::string_view password) {
            return act([&](AdminRequest& r) {
                r.mutable_create_user()->set_player_name(std::string{name});
                r.mutable_create_user()->set_password(std::string{password});
            });
        };
        REQUIRE(create("x", "a good password").error() == AdminError::ADMIN_INVALID_NAME);
        REQUIRE(create("Fedor", "short").error() == AdminError::ADMIN_INVALID_PASSWORD);
        REQUIRE(create("Clara", "a good password").error() == AdminError::ADMIN_NAME_TAKEN);
        const auto created = create("Fedor", "a good password");
        REQUIRE(created.error() == AdminError::ADMIN_OK);
        const auto id = std::string{created.created_user().player_id()};
        REQUIRE_FALSE(userByPlayerId(data, id)->get().terms_accepted());
        auto& fedor = test.connect("Fedor");
        test.send(fedor, makeLoginRequest(fedor, "a good password"));
        REQUIRE(received<LoginResponse>(fedor).front().terms_required());
        REQUIRE(events("user-created") == std::vector<Row>{{id, idOf("anna"), "Fedor", "0"}});
    }

    SECTION("a message, a warning: to the player who is online")
    {
        auto& boris = test.auth("boris");
        const auto notify = [&](const std::string_view name, const std::string_view text, const bool isWarning) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_notify()->set_player_id(idOf(name));
                r.mutable_notify()->set_text(std::string{text});
                r.mutable_notify()->set_is_warning(isWarning);
            });
        };
        REQUIRE(notify("boris", "", false) == AdminError::ADMIN_BAD_REQUEST);
        REQUIRE(notify("clara", "hi", false) == AdminError::ADMIN_NOT_ONLINE);
        REQUIRE(notify("boris", "mind the language", true) == AdminError::ADMIN_OK);
        const auto got = received<Announcement>(boris);
        REQUIRE(std::size(got) == 1);
        REQUIRE(got.front().kind() == AnnouncementKind::ANNOUNCEMENT_WARNING);
        REQUIRE(got.front().text() == "mind the language");
        REQUIRE(got.front().id() > 0);
        REQUIRE(events("message") == std::vector<Row>{{idOf("boris"), idOf("anna"), "mind the language", "1"}});
    }

    SECTION("friends made and parted, a request dropped; a table closed")
    {
        const auto friendship = [&](const std::string_view a, const std::string_view b, const bool on) {
            return errorOf([&](AdminRequest& r) {
                r.mutable_set_friendship()->set_player_id(idOf(a));
                r.mutable_set_friendship()->set_friend_id(idOf(b));
                r.mutable_set_friendship()->set_on(on);
            });
        };
        REQUIRE(friendship("boris", "clara", false) == AdminError::ADMIN_OK);
        REQUIRE_FALSE(areFriends(data, idOf("boris"), idOf("clara")));
        REQUIRE(friendship("boris", "clara", false) == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(friendship("boris", "clara", true) == AdminError::ADMIN_OK);
        REQUIRE(areFriends(data, idOf("clara"), idOf("boris")));
        REQUIRE(friendship("boris", "boris", true) == AdminError::ADMIN_NOT_FOUND);
        std::ignore = friendship("boris", "clara", false);
        test.run([&] -> task<> { std::ignore = co_await server.shared.requestFriend(idOf("boris"), idOf("clara")); }());
        const auto drop = [&] {
            return errorOf([&](AdminRequest& r) {
                r.mutable_drop_friend_request()->set_from_id(idOf("boris"));
                r.mutable_drop_friend_request()->set_to_id(idOf("clara"));
            });
        };
        REQUIRE(drop() == AdminError::ADMIN_OK);
        REQUIRE(drop() == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(std::size(events("friendship")) == 3);

        // boris and clara aren't friends anymore: boris makes a party with the others
        const auto players = test.party({"boris", "dmitri", "elena"});
        REQUIRE(std::size(test.tableOf("boris")->players) == 3);
        const auto tableId = test.tableOf("boris")->id;
        REQUIRE(
            errorOf([&](AdminRequest& r) {
                r.mutable_close_table()->set_table_id(tableId);
                r.mutable_close_table()->set_reason("closed");
            })
            == AdminError::ADMIN_OK);
        for (const auto* client : players) { REQUIRE(sessionEndedOf(*client).text() == "closed"); }
        REQUIRE_FALSE(tableById(server, tableId));
        REQUIRE(
            errorOf([&](AdminRequest& r) { r.mutable_close_table()->set_table_id(tableId); })
            == AdminError::ADMIN_NOT_FOUND);
    }

    SECTION("a game voided: not while it is played, then gone from the results of its players")
    {
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        const auto gameId = table->gameId;
        const auto voidGame = [&](const std::int32_t id) {
            return errorOf([&](AdminRequest& r) { r.mutable_void_game()->set_game_id(id); });
        };
        REQUIRE(voidGame(gameId) == AdminError::ADMIN_IN_GAME);
        test.leaveParty(*players[2]); // the game is over
        REQUIRE(table->phase() != TablePhase::Game);
        const auto gamesBefore = std::size(received<UserGames>(*players[0]));
        REQUIRE(voidGame(gameId) == AdminError::ADMIN_OK);
        REQUIRE(voidGame(gameId) == AdminError::ADMIN_NOT_FOUND);
        REQUIRE(std::empty(userByPlayerId(data, idOf("boris"))->get().games()));
        REQUIRE(std::size(received<UserGames>(*players[0])) == gamesBefore + 1);
        REQUIRE(events("game-voided") == std::vector<Row>{{"", idOf("anna"), "", std::to_string(gameId)}});
        REQUIRE(
            db.rows(fmt::format("SELECT count(*) FROM user_games WHERE game_id = {}", gameId))
            == std::vector<Row>{{"0"}});
    }
}

// The admin API on many game threads, while the players come and go at once
TEST_CASE("the admin API on the strands")
{
    static constexpr auto Players = 48uz;
    const auto threads = std::max(2U, std::thread::hardware_concurrency());
    // more threads than one: what shares a strand takes turns, the rest runs at once
    auto threaded = TestServer{{}, {}, threads};
    auto& server = threaded.server;
    auto& data = server.shared.store.data;
    const auto nameOf = [](const std::size_t i) { return fmt::format("p{}", i); };
    addUser(data, "admin").set_admin(true);
    for (auto i = 0uz; i < Players; ++i) { addUser(data, nameOf(i)); }
    auto admin = AdminContext{server.ex};
    // a token of the administrator, of the game
    const auto token = bytes2hex(generateToken());
    addAuthToken(server.shared.store, idOf("admin"), hashToken(hex2bytes(token)));
    const auto asTheAdmin = [&] {
        auto request = AdminRequest{};
        request.set_player_id(idOf("admin"));
        request.set_auth_token(token);
        return request;
    };
    // a new connection of a player, with a token of its own, not sent yet
    const auto newConnection = [&](const std::string_view name) -> Client& {
        auto& client = threaded.connect(name);
        client.authToken = bytes2hex(generateToken());
        addAuthToken(server.shared.store, client.id, hashToken(hex2bytes(client.authToken)));
        return client;
    };
    auto failures = std::atomic_size_t{}; // of the pieces that run off the thread of the test
    auto stop = ex::scope_guard{[&] noexcept {
        if (not server.shared.isStopping) {
            stdx::sync_wait(stdx::starts_on(threaded.pool.get_scheduler(), server.shutdown()));
        }
    }};
    // the directory, the tables and the sessions say the same, read while the server idles
    const auto requireConsistent = [&] {
        const auto& shared = server.shared;
        REQUIRE(shared.lobbies->size() == std::size(shared.tables));
        auto seated = 0uz;
        for (const auto& [tableId, table] : shared.tables) {
            for (const auto& [playerId, player] : table->players) {
                REQUIRE(shared.sessions.contains(playerId));
                REQUIRE(shared.sessions.at(playerId) == player.sessionId);
            }
            seated += std::size(table->players);
        }
        REQUIRE(std::size(shared.sessions) == seated);
    };

    SECTION("a ban races a login: the banned player isn't seated")
    {
        auto work = std::vector<task<>>{};
        for (auto i = 0uz; i < Players; ++i) {
            auto& client = newConnection(nameOf(i));
            work.push_back(threaded.dispatch(client, makeAuthRequest(client)));
            auto request = asTheAdmin();
            request.mutable_ban()->set_player_id(idOf(nameOf(i)));
            request.mutable_ban()->set_reason("race");
            work.push_back([](Server& s, AdminContext& a, AdminRequest r, std::atomic_size_t& f) -> task<> {
                if ((co_await handleAdminRequest(s, a, std::move(r))).error() != AdminError::ADMIN_OK) { ++f; }
            }(server, admin, std::move(request), failures));
        }
        threaded.runAll(std::move(work));
        REQUIRE(failures == 0);
        requireConsistent();
        REQUIRE(std::empty(server.shared.sessions));
        REQUIRE(std::empty(server.shared.tables));
        // a token added for a login that didn't happen is revoked: only the ones of the connections are left
        for (auto i = 0uz; i < Players; ++i) {
            REQUIRE(std::size(userByPlayerId(data, idOf(nameOf(i)))->get().auth_tokens()) == 1);
        }
    }

    SECTION("a kick races a comeback: the seat is of one session, or of none")
    {
        auto first = std::vector<Client*>{};
        for (auto i = 0uz; i < Players; ++i) {
            auto& client = newConnection(nameOf(i));
            threaded.send(client, makeAuthRequest(client));
            first.push_back(&client);
        }
        REQUIRE(std::size(server.shared.sessions) == Players);
        auto work = std::vector<task<>>{};
        for (auto i = 0uz; i < Players; ++i) {
            auto& again = newConnection(nameOf(i));
            work.push_back(threaded.dispatch(again, makeAuthRequest(again)));
            auto request = asTheAdmin();
            request.mutable_kick()->set_player_id(idOf(nameOf(i)));
            work.push_back([](Server& s, AdminContext& a, AdminRequest r) -> task<> {
                std::ignore = co_await handleAdminRequest(s, a, std::move(r));
            }(server, admin, std::move(request)));
        }
        threaded.runAll(std::move(work));
        requireConsistent();
        for (auto* client : first) { drainQuietly(*client); }
        // the first connection of everyone is gone: taken over, or kicked
        for (const auto* client : first) { REQUIRE_FALSE(std::empty(client->closeReason)); }
        REQUIRE(std::size(server.shared.sessions) <= Players);
    }

    SECTION("the stats are taken while the players look for a match and leave it")
    {
        auto clients = std::vector<Client*>{};
        for (auto i = 0uz; i < Players; ++i) {
            auto& client = newConnection(nameOf(i));
            threaded.send(client, makeAuthRequest(client));
            clients.push_back(&client);
        }
        auto work = std::vector<task<>>{};
        for (auto* client : clients) {
            work.push_back(threaded.dispatch(*client, makeFrom<FindMatch>(client->id)));
            work.push_back(threaded.dispatch(*client, makeFrom<LeaveParty>(client->id)));
        }
        for (auto i = 0; i < 16; ++i) {
            auto request = asTheAdmin();
            request.mutable_stats()->set_tables(true);
            work.push_back([](Server& s, AdminContext& a, AdminRequest r, std::atomic_size_t& f) -> task<> {
                const auto stats = (co_await handleAdminRequest(s, a, std::move(r))).stats();
                // whatever moves meanwhile, nobody is counted twice
                if (stats.connected() + stats.reconnecting() > static_cast<std::int32_t>(Players)) { ++f; }
            }(server, admin, std::move(request), failures));
        }
        threaded.runAll(std::move(work));
        REQUIRE(failures == 0);
        requireConsistent();
        auto request = asTheAdmin();
        request.mutable_stats();
        auto stats = ServerStats{};
        threaded.run([&] -> task<> { stats = (co_await handleAdminRequest(server, admin, request)).stats(); }());
        REQUIRE(stats.seated() == static_cast<std::int32_t>(Players));
        REQUIRE(stats.in_lobby() + stats.searching() + stats.ready_check() + stats.in_game() == stats.seated());
    }
}

// A text of the administrators, told apart by its language
[[nodiscard]] auto inEveryLanguage(const std::string_view text) -> LocalizedText
{
    auto result = LocalizedText{};
    result.set_en(fmt::format("{} (en)", text));
    result.set_ua(fmt::format("{} (ua)", text));
    result.set_ru(fmt::format("{} (ru)", text));
    return result;
}

TEST_CASE("the announcements and the maintenance of the admin API")
{
    auto db = DatabaseTest{"maintenance"};
    auto& test = db.test;
    auto& server = db.server;
    auto& data = db.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "elena", "fedor"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara", "dmitri", "elena", "fedor"});
    for (const auto* name : {"anna", "fedor"}) {
        userByPlayerId(data, idOf(name))->get().set_password(hashPassword("secret password"));
    }
    userByPlayerId(data, idOf("anna"))->get().set_admin(true);
    db.useDatabase();
    auto admin = AdminContext{server.ex};
    admin.idleCheckPeriod = 10ms;
    const auto session = ask(test, admin, adminLogin("anna", "secret password")).session();
    const auto act = [&](const auto& fill) {
        auto request = asAdmin(session);
        fill(request);
        return ask(test, admin, std::move(request));
    };
    const auto maintenance = [&](const bool on, const std::string_view message) {
        return act([&](AdminRequest& r) {
                   r.mutable_set_maintenance()->set_on(on);
                   if (not std::empty(message)) {
                       *r.mutable_set_maintenance()->mutable_message() = inEveryLanguage(message);
                   }
               })
            .error();
    };

    SECTION("an announcement to everyone online and to whoever comes while it lasts")
    {
        auto& boris = test.auth("boris");
        const auto players = test.party({"clara", "dmitri"});
        const auto announce = [&](const std::string_view text, const std::int32_t minutes) {
            return act([&](AdminRequest& r) {
                if (not std::empty(text)) { *r.mutable_announce()->mutable_text() = inEveryLanguage(text); }
                r.mutable_announce()->set_minutes(minutes);
            });
        };
        REQUIRE(announce(std::string(MaxAnnouncementLength + 1, 'x'), 0).error() == AdminError::ADMIN_BAD_REQUEST);
        // a letter of Cyrillic is a character of two bytes
        auto letters = std::string{};
        for (auto i = std::string_view{" (en)"}.size(); i < MaxAnnouncementLength; ++i) { letters += "ї"; }
        REQUIRE(announce(letters, 0).error() == AdminError::ADMIN_OK);
        REQUIRE(announce("", 0).error() == AdminError::ADMIN_OK);
        // a text that isn't in every language is refused, whichever is missing
        for (const auto missing : {0, 1, 2}) {
            const auto response = act([&](AdminRequest& r) {
                auto& text = *r.mutable_announce()->mutable_text();
                text = inEveryLanguage("a restart at noon");
                if (missing == 0) { text.clear_en(); }
                if (missing == 1) { text.clear_ua(); }
                if (missing == 2) { text.clear_ru(); }
            });
            REQUIRE(response.error() == AdminError::ADMIN_BAD_REQUEST);
        }
        for (auto* client : {&boris, players[0], players[1]}) { client->inbox.clear(); }
        REQUIRE(announce("a restart at noon", 30).error() == AdminError::ADMIN_OK);
        for (const auto* client : {&boris, players[0], players[1]}) {
            const auto got = received<Announcement>(*client);
            REQUIRE(std::size(got) == 1);
            REQUIRE(got.front().text() == "a restart at noon (en)"); // for the clients that know one language only
            REQUIRE(got.front().localized_text().en() == "a restart at noon (en)");
            REQUIRE(got.front().localized_text().ua() == "a restart at noon (ua)");
            REQUIRE(got.front().localized_text().ru() == "a restart at noon (ru)");
            REQUIRE(got.front().kind() == AnnouncementKind::ANNOUNCEMENT_ALL);
            REQUIRE(got.front().seconds_left() > 29 * 60);
        }
        const auto id = received<Announcement>(boris).front().id();
        auto& elena = test.auth("elena");
        REQUIRE(received<Announcement>(elena).front().id() == id);
        auto stats = asAdmin(session);
        stats.mutable_stats();
        REQUIRE(ask(test, admin, stats).stats().announcement().localized_text().ua() == "a restart at noon (ua)");
        // taken away: whoever has it is told, whoever comes isn't
        REQUIRE(announce("", 0).error() == AdminError::ADMIN_OK);
        REQUIRE(received<Announcement>(boris).back().id() == id);
        REQUIRE(std::empty(received<Announcement>(boris).back().text()));
        REQUIRE_FALSE(received<Announcement>(boris).back().has_localized_text());
        REQUIRE(std::empty(received<Announcement>(test.auth("fedor"))));
        REQUIRE_FALSE(ask(test, admin, stats).stats().has_announcement());
        db.written();
        REQUIRE(
            db.rows("SELECT new_value, number > 0 FROM events WHERE kind = 'announcement' ORDER BY id")
            == std::vector<Row>{{letters + " (en)", "1"}, {"", "0"}, {"a restart at noon (en)", "1"}, {"", "0"}});
    }

    SECTION("the maintenance: nobody new comes in, no game starts, the games on go on")
    {
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Game);
        auto& elena = test.auth("elena");
        // the message is in every language, or there is none
        REQUIRE(
            act([](AdminRequest& r) {
                r.mutable_set_maintenance()->set_on(true);
                r.mutable_set_maintenance()->mutable_message()->set_en("back at noon");
            }).error()
            == AdminError::ADMIN_BAD_REQUEST);
        REQUIRE(maintenance(true, "back at noon") == AdminError::ADMIN_OK);
        // a new login, with the password or a token, and a sign-up
        auto& fedor = test.connect("fedor");
        test.send(fedor, makeLoginRequest(fedor, "secret password"));
        REQUIRE(fedor.session.id == 0);
        REQUIRE(received<LoginResponse>(fedor).front().error() == Maintenance);
        REQUIRE(received<LoginResponse>(fedor).front().maintenance_text().ru() == "back at noon (ru)");
        REQUIRE(received<LoginResponse>(fedor).front().maintenance() == "back at noon (en)");
        REQUIRE(std::empty(userByPlayerId(data, idOf("fedor"))->get().auth_tokens())); // the token of the login goes
        auto& withToken = connectWithToken(test, "fedor");
        test.send(withToken, makeAuthRequest(withToken));
        REQUIRE(withToken.session.id == 0);
        REQUIRE(received<AuthResponse>(withToken).front().maintenance_text().ru() == "back at noon (ru)");
        auto& newcomer = test.connect("greta");
        test.send(newcomer, makeSignUpRequest("greta", "a password"));
        REQUIRE(received<SignUpResponse>(newcomer).front().error() == SignUpError::SIGN_UP_MAINTENANCE);
        // a player who sits at a table comes back, an administrator comes in
        auto& again = connectWithToken(test, "boris");
        test.send(again, makeAuthRequest(again));
        REQUIRE(again.session.id != 0);
        auto& anna = connectWithToken(test, "anna");
        test.send(anna, makeAuthRequest(anna));
        REQUIRE(anna.session.id != 0);
        // nobody looks for a match, nobody asks whether the others are ready
        test.findMatch(elena);
        REQUIRE(received<PartyState>(elena).back().error() == UnderMaintenance);
        REQUIRE(received<PartyState>(elena).back().maintenance_text().ru() == "back at noon (ru)");
        test.send(elena, makeFrom<StartPractice>(elena.id));
        REQUIRE(received<PartyState>(elena).back().error() == UnderMaintenance);
        REQUIRE(received<PartyState>(elena).back().maintenance_text().ru() == "back at noon (ru)");
        REQUIRE(test.tableOf("elena")->kind == PartyKind::PARTY);
        // the game on goes on
        REQUIRE(table->phase() == TablePhase::Game);
        // a player who leaves it ends it for the others, and gets a table of their own: they are seated already
        test.leaveParty(*players[2]);
        REQUIRE(table->phase() != TablePhase::Game);
        REQUIRE(test.tableOf("dmitri"));
        // off: everyone comes in again
        REQUIRE(maintenance(false, "") == AdminError::ADMIN_OK);
        auto& later = connectWithToken(test, "fedor");
        test.send(later, makeAuthRequest(later));
        REQUIRE(later.session.id != 0);
        db.written();
        REQUIRE(
            db.rows("SELECT new_value, number FROM events WHERE kind = 'maintenance' ORDER BY id")
            == std::vector<Row>{{"back at noon (en)", "1"}, {"", "0"}});
    }

    SECTION("a ready check during the maintenance is told that no game starts")
    {
        const auto players = test.party({"boris", "clara", "dmitri"});
        REQUIRE(maintenance(true, "back at noon") == AdminError::ADMIN_OK);
        // the shared state refuses the game once everyone is ready: a check of its own would be a step the answers of
        // the others could get between
        test.readyCheck(players);
        for (const auto* client : players) {
            const auto state = received<PartyState>(*client).back();
            REQUIRE(state.error() == UnderMaintenance);
            REQUIRE(state.maintenance_text().ru() == "back at noon (ru)");
            const auto checks = received<ReadyCheck>(*client);
            REQUIRE(checks.back().state() == ReadyCheckState::DECLINED);
            REQUIRE(checks.back().player_id() == client->id);
        }
        REQUIRE(maintenance(true, "") == AdminError::ADMIN_OK);
        test.readyCheck(players);
        for (const auto* client : players) {
            const auto state = received<PartyState>(*client).back();
            REQUIRE(state.error() == UnderMaintenance);
            REQUIRE(std::empty(state.maintenance()));
            REQUIRE_FALSE(state.has_maintenance_text());
        }
        const auto table = test.tableOf("boris");
        REQUIRE(table->phase() == TablePhase::Seated);
        REQUIRE(
            rng::all_of(
                table->players | rv::values, equalTo(ReadyCheckState::NOT_REQUESTED), &Player::readyCheckState));
        REQUIRE(server.shared.store.gameId == 0);
        // off: the next ready check starts the game
        REQUIRE(maintenance(false, "") == AdminError::ADMIN_OK);
        test.readyCheck(players);
        REQUIRE(table->phase() == TablePhase::Game);
    }

    SECTION("a stop when no game is on: with the maintenance, after the last game")
    {
        auto stop = asAdmin(session);
        stop.mutable_stop()->set_when_idle(true);
        REQUIRE(ask(test, admin, stop).error() == AdminError::ADMIN_NEEDS_MAINTENANCE);
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        REQUIRE(maintenance(true, "") == AdminError::ADMIN_OK);
        auto gameOver = std::chrono::steady_clock::time_point{};
        auto stopped = std::chrono::steady_clock::time_point{};
        auto response = AdminResponse{};
        // the admin API runs, and completes once the server is to stop: not before the game is over
        test.run(
            [&] -> task<> {
                co_await runAdmin(server, admin, std::nullopt);
                stopped = std::chrono::steady_clock::now();
            }(),
            [&] -> task<> {
                response = co_await handleAdminRequest(server, admin, stop);
                co_await sleepFor(100ms, server.ex);
                gameOver = std::chrono::steady_clock::now();
                co_await test.dispatch(*players[2], makeFrom<LeaveParty>(players[2]->id));
            }());
        REQUIRE(response.error() == AdminError::ADMIN_OK);
        REQUIRE(admin.isStopRequested);
        REQUIRE(stopped > gameOver);
    }

    SECTION("a new season: with the maintenance and no game on")
    {
        auto start = asAdmin(session);
        start.mutable_start_season();
        REQUIRE(ask(test, admin, start).error() == AdminError::ADMIN_NEEDS_MAINTENANCE);
        const auto players = test.party({"boris", "clara", "dmitri"});
        test.readyCheck(players);
        REQUIRE(maintenance(true, "") == AdminError::ADMIN_OK);
        REQUIRE(ask(test, admin, start).error() == AdminError::ADMIN_NOT_IDLE);
        test.leaveParty(*players[2]);
        const auto ladders = std::size(received<Ladder>(*players[0]));
        REQUIRE(ask(test, admin, start).error() == AdminError::ADMIN_OK);
        REQUIRE(currentSeasonId(data) == 2);
        REQUIRE(std::size(received<Ladder>(*players[0])) == ladders + 1);
        REQUIRE(received<Ladder>(*players[0]).back().season() == 2);
        REQUIRE(std::empty(received<UserGames>(*players[0]).back().games()));
        REQUIRE(ask(test, admin, start).error() == AdminError::ADMIN_NO_GAMES);
        db.written();
        REQUIRE(db.rows("SELECT id FROM seasons ORDER BY id") == std::vector<Row>{{"1"}, {"2"}});
        REQUIRE(db.rows("SELECT number FROM events WHERE kind = 'season-started'") == std::vector<Row>{{"2"}});
    }
}

TEST_CASE("the log of the admin API")
{
    auto ring = std::make_shared<LogRing>(5);
    auto logger = spdlog::logger{"ring", ring};
    logger.set_level(spdlog::level::debug);
    logger.info("table.id: 3, one");
    logger.debug("table.id: 31, two");
    logger.warn("tableId: 3, three");
    logger.error("session.tableId: 33, four");
    logger.info("five");
    logger.info("six");
    const auto textsOf = [&](LogRequest request) {
        auto result = std::vector<std::string>{};
        for (const auto& line : ring->lines(request).lines()) { result.emplace_back(line.text()); }
        return result;
    };
    // the latest five, the oldest one is gone
    REQUIRE(
        textsOf({})
        == std::vector<std::string>{
            "table.id: 31, two", "tableId: 3, three", "session.tableId: 33, four", "five", "six"});
    REQUIRE(ring->lines({}).last() == 6);
    auto request = LogRequest{};
    request.set_min_level("warning");
    REQUIRE(textsOf(request) == std::vector<std::string>{"tableId: 3, three", "session.tableId: 33, four"});
    request = LogRequest{};
    request.set_table_id(3);
    REQUIRE(textsOf(request) == std::vector<std::string>{"tableId: 3, three"});
    request.set_table_id(33);
    REQUIRE(textsOf(request) == std::vector<std::string>{"session.tableId: 33, four"});
    request = LogRequest{};
    request.set_after(4);
    REQUIRE(textsOf(request) == std::vector<std::string>{"five", "six"});
    request.set_max_lines(1);
    REQUIRE(textsOf(request) == std::vector<std::string>{"six"});
    request = LogRequest{};
    request.set_contains("ive");
    REQUIRE(textsOf(request) == std::vector<std::string>{"five"});
    REQUIRE(ring->lines({}).lines(0).level() == "debug");
    REQUIRE(ring->lines({}).lines(0).time() > 0);
}

} // namespace pref
