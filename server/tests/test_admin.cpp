// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// What the administrators see and do: the activity of the players in the data (their sessions and the events of their
// accounts) and the admin API of the server

#include "auth.hpp"
#include "common/common.hpp"
#include "game_data.hpp"
#include "harness.hpp"
#include "proto/pref.pb.h"
#include "server.hpp"

#include <SQLiteCpp/SQLiteCpp.h>
#include <catch2/catch_all.hpp>
#include <exec/scope.hpp>
#include <stdexec/execution.hpp>
#include <unistd.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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

} // namespace pref
