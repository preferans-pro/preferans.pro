// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "auth.hpp"
#include "bot_turn.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "harness.hpp"
#include "lobby.hpp"
#include "server.hpp"
#include "table_id.hpp"
#include "transport.hpp"

#include <catch2/catch_all.hpp>
#include <exec/async_scope.hpp>
#include <exec/scope.hpp>
#include <execpools/asio/asio_thread_pool.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <range/v3/all.hpp>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace pref {
namespace {

inline constexpr auto SeasonGames = std::int32_t{10}; // the games of a season the tests play, any number would do

// The log of the tests has the pattern of the server (with the function), not the default one of spdlog
struct LogPattern : Catch::EventListenerBase {
    using EventListenerBase::EventListenerBase;
    void testRunStarting(const Catch::TestRunInfo&) override
    { spdlog::set_pattern("[%Y-%m-%d %H:%M:%S][%^%l%$][%t][%!] %v"); }
};
CATCH_REGISTER_LISTENER(LogPattern)

} // namespace

TEST_CASE("lobby directory")
{
    auto lobbies = InMemoryLobbyDirectory{};
    const auto first = lobbies.create();
    const auto second = lobbies.create();
    REQUIRE(first != second);
    REQUIRE(lobbies.size() == 2);

    SECTION("a lobby takes four players at most")
    {
        REQUIRE(lobbies.seat(first, "a"));
        REQUIRE(lobbies.seat(first, "b"));
        REQUIRE_FALSE(lobbies.find(first)->isFull());
        REQUIRE(lobbies.seat(first, "c"));
        REQUIRE_FALSE(lobbies.find(first)->isFull());
        REQUIRE(lobbies.seat(first, "d"));
        REQUIRE(lobbies.find(first)->isFull());
        REQUIRE_FALSE(lobbies.seat(first, "e"));
        REQUIRE(lobbies.find(first)->players == std::vector<PlayerId>{"a", "b", "c", "d"});
        REQUIRE_FALSE(lobbies.findByPlayer("e"));
        REQUIRE(lobbies.seat(second, "e"));
    }

    SECTION("a player sits in one lobby")
    {
        REQUIRE(lobbies.seat(first, "a"));
        REQUIRE_FALSE(lobbies.seat(first, "a"));
        REQUIRE_FALSE(lobbies.seat(second, "a"));
        REQUIRE(lobbies.findByPlayer("a") == first);
        REQUIRE(std::empty(lobbies.find(second)->players));
    }

    SECTION("a player who leaves frees the seat")
    {
        for (const auto* id : {"a", "b", "c"}) { REQUIRE(lobbies.seat(first, id)); }
        lobbies.unseat("b");
        lobbies.unseat("unknown");
        REQUIRE_FALSE(lobbies.findByPlayer("b"));
        REQUIRE(lobbies.find(first)->players == std::vector<PlayerId>{"a", "c"});
        REQUIRE(lobbies.seat(first, "d"));
        REQUIRE(lobbies.seat(second, "b"));
    }

    SECTION("a removed lobby is gone with its players")
    {
        REQUIRE(lobbies.seat(first, "a"));
        lobbies.remove(first);
        REQUIRE(lobbies.size() == 1);
        REQUIRE_FALSE(lobbies.find(first));
        REQUIRE_FALSE(lobbies.findByPlayer("a"));
        REQUIRE_FALSE(lobbies.seat(first, "b"));
        REQUIRE(lobbies.create() != first);
    }
}

TEST_CASE("the matches of the lobby directory")
{
    auto lobbies = InMemoryLobbyDirectory{};
    const auto lobbyOf = [&](const PartyKind kind, const std::initializer_list<std::string_view> ids) {
        const auto id = lobbies.create();
        lobbies.setKind(id, kind);
        for (const auto playerId : ids) { REQUIRE(lobbies.seat(id, playerId)); }
        return id;
    };

    SECTION("a lobby is a party until it is made a match")
    {
        const auto id = lobbies.create();
        REQUIRE(lobbies.find(id)->kind == PartyKind::PARTY);
        REQUIRE_FALSE(lobbies.findOpenMatch());
        lobbies.setKind(id, PartyKind::MATCH);
        REQUIRE(lobbies.find(id)->kind == PartyKind::MATCH);
        REQUIRE(lobbies.findOpenMatch() == id);
        lobbies.setKind(id, PartyKind::PARTY);
        REQUIRE_FALSE(lobbies.findOpenMatch());
    }

    SECTION("a party is never a match to join, however many seats it has")
    {
        lobbyOf(PartyKind::PARTY, {"a"});
        lobbyOf(PartyKind::PARTY, {"b", "c"});
        REQUIRE_FALSE(lobbies.findOpenMatch());
    }

    SECTION("the match with two players goes first, then the one with one, then an empty one")
    {
        const auto empty = lobbyOf(PartyKind::MATCH, {});
        REQUIRE(lobbies.findOpenMatch() == empty);
        const auto one = lobbyOf(PartyKind::MATCH, {"a"});
        REQUIRE(lobbies.findOpenMatch() == one);
        const auto two = lobbyOf(PartyKind::MATCH, {"b", "c"});
        REQUIRE(lobbies.findOpenMatch() == two);
        REQUIRE(lobbies.seat(two, "d")); // full
        REQUIRE(lobbies.findOpenMatch() == one);
        lobbies.unseat("d"); // has a free seat again
        REQUIRE(lobbies.findOpenMatch() == two);
        lobbies.remove(two);
        lobbies.remove(one);
        REQUIRE(lobbies.findOpenMatch() == empty);
    }

    SECTION("of the matches with as many players the oldest goes first")
    {
        const auto older = lobbyOf(PartyKind::MATCH, {"a"});
        lobbyOf(PartyKind::MATCH, {"b"});
        REQUIRE(lobbies.findOpenMatch() == older);
    }
}

TEST_CASE("lobbies")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "elena", "fedor", "greta"}) { addUser(data, name); }

    const auto authResponseOf = [&](const Client& client) {
        const auto responses = received<AuthResponse>(client);
        REQUIRE(std::size(responses) == 1);
        REQUIRE(std::empty(responses.front().error()));
        return responses.front();
    };
    const auto idsIn
        = [](const auto& message) { return toSet(message.players() | rv::transform(&PPlayer::player_id)); };
    const auto joinedTo = [&](const Client& client) {
        const auto joined = received<PlayerJoined>(client);
        return toSet(joined | rv::transform(&PlayerJoined::player_id));
    };
    const auto lobbyOf = [&](const std::string_view name) {
        const auto lobby = server.shared.lobbies->find(test.tableOf(name)->id);
        REQUIRE(lobby);
        return *lobby;
    };
    // the table and the lobby lookup say the same
    const auto requireKind = [&](const std::string_view name, const PartyKind kind) {
        REQUIRE(lobbyOf(name).kind == kind);
        REQUIRE(test.tableOf(name)->kind == kind);
    };

    SECTION("everyone starts solo, friends too")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        const auto clients = test.authAll({"anna", "boris", "clara", "dmitri"});
        REQUIRE(std::size(server.shared.tables) == 4);
        for (const auto* client : clients) {
            const auto table = tableByPlayer(server, client->id);
            REQUIRE(seatedIds(*table) == std::set{client->id});
            REQUIRE(table->phase() == TablePhase::Lobby);
            REQUIRE(client->session.tableId == table->id);
            const auto response = authResponseOf(*client);
            REQUIRE(idsIn(response) == std::set{client->id});
            REQUIRE(response.kind() == PartyKind::PARTY);
            REQUIRE(std::empty(received<PlayerJoined>(*client)));
            requireKind(client->name, PartyKind::PARTY);
        }
    }

    SECTION("party messages follow the table from the lobby into the game")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        auto& dmitri = test.auth("dmitri");
        const auto tableId = authResponseOf(anna).table_id();
        const auto oldTable = authResponseOf(boris).table_id();
        test.join(anna, boris);
        REQUIRE(tableId != oldTable);
        REQUIRE(received<PartyState>(boris).back().table_id() == tableId);

        auto message = makeFrom<PartyMessage>(boris.id);
        message.set_table_id(tableId);
        message.set_text("Привіт, Ґанку! Let’s play — давай ещё.");
        test.send(boris, message);
        for (const auto* player : {&anna, &boris}) {
            const auto inbox = received<PartyMessage>(*player);
            REQUIRE(inbox.size() == 1);
            CHECK(inbox.front().player_id() == boris.id);
            CHECK(inbox.front().text() == message.text());
        }
        test.join(anna, clara);
        CHECK(received<PartyMessage>(clara).empty());
        test.readyCheck({&anna, &boris, &clara});
        test.run(server.deals.on_empty());
        REQUIRE(test.tableOf("anna")->phase() == TablePhase::Game);

        message.set_table_id(oldTable);
        test.send(boris, message); // delayed from before the move
        message.set_table_id(tableId);
        test.send(anna, message); // names another player of this table
        for (const auto* text : {"", "   ", "a\nb", "hello 🙂", "1️⃣"}) {
            message.set_text(text);
            test.send(boris, message);
        }
        auto longest = std::string{};
        for (auto i = 0uz; i < MaxPartyMessageLength; ++i) { longest += "Ї"; }
        message.set_text(longest + "a");
        test.send(boris, message);
        message.set_text(longest);
        test.send(boris, message);
        CHECK(received<PartyMessage>(anna).size() == 2);
        CHECK(received<PartyMessage>(boris).size() == 2);
        const auto inbox = received<PartyMessage>(clara);
        REQUIRE(inbox.size() == 1);
        CHECK(inbox.front().text() == longest);
        CHECK(received<PartyMessage>(dmitri).empty());
    }

    SECTION("the players of a match write to each other once its game has started")
    {
        const auto players = test.match({"anna", "boris", "clara"});
        auto& anna = *players[0];
        auto& boris = *players[1];
        const auto table = test.tableOf("anna");
        REQUIRE(table->kind == PartyKind::MATCH);
        const auto write = [&](const std::string_view text) {
            auto typing = makeFrom<PartyTyping>(anna.id);
            typing.set_table_id(table->id);
            typing.set_active(true);
            test.send(anna, typing);
            auto message = makeFrom<PartyMessage>(anna.id);
            message.set_table_id(table->id);
            message.set_text(text);
            test.send(anna, message);
        };
        write("strangers wait");
        for (const auto* player : players) {
            CHECK(received<PartyMessage>(*player).empty());
            CHECK(received<PartyTyping>(*player).empty());
        }
        for (auto* player : players) { test.send(*player, makeReadyCheck(player->id, ReadyCheckState::ACCEPTED)); }
        test.run(server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        write("good luck");
        for (const auto* player : players) {
            REQUIRE(received<PartyMessage>(*player).size() == 1);
            CHECK(received<PartyMessage>(*player).back().text() == "good luck");
        }
        CHECK(received<PartyTyping>(boris).size() == 1);
    }

    SECTION("party typing and receipts stay within the original seats")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        auto& dmitri = test.auth("dmitri");
        const auto tableId = authResponseOf(anna).table_id();
        const auto otherTable = authResponseOf(dmitri).table_id();
        test.join(anna, boris);
        test.join(anna, clara);

        auto typing = makeFrom<PartyTyping>(boris.id);
        typing.set_table_id(tableId);
        typing.set_active(true);
        test.send(boris, typing);
        REQUIRE(received<PartyTyping>(anna).size() == 1);
        CHECK(received<PartyTyping>(anna).back().active());
        CHECK(received<PartyTyping>(boris).empty());
        CHECK(received<PartyTyping>(clara).size() == 1);
        typing.set_active(false);
        test.send(boris, typing);
        CHECK_FALSE(received<PartyTyping>(anna).back().active());
        test.send(anna, typing); // spoofed
        typing.set_table_id(otherTable);
        test.send(boris, typing);
        CHECK(received<PartyTyping>(anna).size() == 2);
        CHECK(received<PartyTyping>(dmitri).empty());

        auto message = makeFrom<PartyMessage>(anna.id);
        message.set_table_id(tableId);
        message.set_text("hello");
        test.send(anna, message);
        const auto id = received<PartyMessage>(anna).back().message_id();
        auto receipt = makeFrom<PartyReceipt>(boris.id);
        receipt.set_table_id(tableId);
        receipt.set_message_id(id);
        test.send(clara, receipt); // spoofed
        receipt.set_table_id(otherTable);
        test.send(boris, receipt);
        receipt.set_table_id(tableId);
        receipt.set_message_id(id + 1);
        test.send(boris, receipt);
        CHECK(received<PartyReceipt>(anna).empty());
        receipt.set_message_id(id);
        receipt.set_read(true); // partial read also acknowledges delivery
        test.send(boris, receipt);
        test.send(boris, receipt);
        receipt.set_read(false);
        test.send(boris, receipt);
        auto inbox = received<PartyReceipt>(anna);
        REQUIRE(inbox.size() == 1);
        CHECK(inbox[0].player_id() == anna.id);
        CHECK(inbox[0].message_id() == id);
        CHECK(inbox[0].table_id() == tableId);
        CHECK_FALSE(inbox[0].read());
        receipt.set_player_id(clara.id);
        test.send(clara, receipt);
        receipt.set_read(true);
        test.send(clara, receipt);
        test.send(clara, receipt);
        inbox = received<PartyReceipt>(anna);
        REQUIRE(inbox.size() == 2);
        CHECK(inbox[1].read());
        CHECK(received<PartyReceipt>(boris).empty());
        CHECK(received<PartyReceipt>(clara).empty());
        CHECK(received<PartyReceipt>(dmitri).empty());

        test.send(anna, message);
        const auto oldId = received<PartyMessage>(anna).back().message_id();
        test.leaveParty(clara);
        test.join(anna, clara);
        receipt.set_message_id(oldId);
        test.send(clara, receipt); // rejoining does not restore the original seat
        CHECK(received<PartyReceipt>(anna).size() == 2);
        for (auto i = 0uz; i < MaxPartyHistory; ++i) { test.send(anna, message); }
        receipt.set_player_id(boris.id);
        test.send(boris, receipt); // evicted metadata
        CHECK(received<PartyReceipt>(anna).size() == 2);
    }

    SECTION("party reactions refer to messages and their original recipients")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        auto& dmitri = test.auth("dmitri");
        const auto tableId = authResponseOf(anna).table_id();
        const auto otherTable = authResponseOf(dmitri).table_id();
        test.join(anna, boris);

        auto message = makeFrom<PartyMessage>(boris.id);
        message.set_table_id(tableId);
        message.set_text("the same text");
        message.set_message_id(std::numeric_limits<std::uint64_t>::max());
        test.send(boris, message);
        test.send(boris, message);
        const auto annaMessages = received<PartyMessage>(anna);
        const auto borisMessages = received<PartyMessage>(boris);
        REQUIRE(annaMessages.size() == 2);
        REQUIRE(borisMessages.size() == 2);
        const auto firstId = annaMessages[0].message_id();
        const auto secondId = annaMessages[1].message_id();
        REQUIRE(firstId != 0);
        REQUIRE(secondId != 0);
        CHECK(firstId != message.message_id());
        CHECK(secondId != message.message_id());
        REQUIRE(firstId != secondId);
        for (auto i = 0uz; i < 2; ++i) {
            CHECK(annaMessages[i].text() == message.text());
            CHECK(annaMessages[i].player_id() == boris.id);
            CHECK(annaMessages[i].table_id() == tableId);
            CHECK(borisMessages[i].message_id() == annaMessages[i].message_id());
        }

        test.join(anna, clara); // Clara did not receive either message
        CHECK(received<PartyMessage>(clara).empty());
        auto reaction = makeFrom<PartyReaction>(boris.id);
        reaction.set_table_id(tableId);
        reaction.set_message_id(firstId);
        const auto emoji = std::string{PartyReactionEmojis.front().emoji};
        reaction.set_emoji(emoji);
        reaction.set_active(true);
        test.send(boris, reaction); // reacting to one's own message is allowed
        reaction.set_active(false);
        test.send(boris, reaction);
        for (const auto* player : {&anna, &boris}) {
            const auto inbox = received<PartyReaction>(*player);
            REQUIRE(inbox.size() == 2);
            for (auto i = 0uz; i < 2; ++i) {
                CHECK(inbox[i].player_id() == boris.id);
                CHECK(inbox[i].table_id() == tableId);
                CHECK(inbox[i].message_id() == firstId);
                CHECK(inbox[i].emoji() == emoji);
                CHECK(inbox[i].active() == (i == 0));
            }
        }
        CHECK(received<PartyReaction>(clara).empty());
        CHECK(received<PartyReaction>(dmitri).empty());

        reaction.set_active(true);
        test.send(anna, reaction); // forged player
        reaction.set_table_id(otherTable);
        test.send(boris, reaction);
        reaction.set_table_id(tableId);
        reaction.clear_emoji();
        test.send(boris, reaction);
        reaction.set_emoji("🙂"); // not one of the reactions
        test.send(boris, reaction);
        reaction.set_emoji(emoji + emoji);
        test.send(boris, reaction);
        reaction.set_emoji(emoji);
        reaction.set_player_id(clara.id);
        test.send(clara, reaction); // late joiner cannot react to an old message
        reaction.set_player_id(boris.id);
        reaction.set_message_id(std::numeric_limits<std::uint64_t>::max());
        test.send(boris, reaction); // unknown message
        CHECK(received<PartyReaction>(anna).size() == 2);
        CHECK(received<PartyReaction>(boris).size() == 2);
        CHECK(received<PartyReaction>(clara).empty());
        CHECK(received<PartyReaction>(dmitri).empty());

        test.leaveParty(boris);
        reaction.set_player_id(anna.id);
        reaction.set_message_id(secondId);
        const auto other = std::string{PartyReactionEmojis.back().emoji};
        reaction.set_emoji(other); // any reaction of the list is relayed as it is
        test.send(anna, reaction);
        REQUIRE(received<PartyReaction>(anna).size() == 3);
        CHECK(received<PartyReaction>(anna).back().emoji() == other);
        CHECK(received<PartyReaction>(boris).size() == 2); // original recipient has left
        CHECK(received<PartyReaction>(clara).empty()); // still not an original recipient

        message.set_player_id(anna.id);
        for (auto i = 1uz; i < MaxPartyHistory; ++i) { test.send(anna, message); } // only the oldest is evicted
        reaction.set_message_id(firstId);
        test.send(anna, reaction);
        CHECK(received<PartyReaction>(anna).size() == 3);
        reaction.set_message_id(secondId);
        test.send(anna, reaction); // the next oldest is still in the 100-message history
        REQUIRE(received<PartyReaction>(anna).size() == 4);
        CHECK(received<PartyReaction>(anna).back().message_id() == secondId);
        CHECK(received<PartyReaction>(boris).size() == 2);
        CHECK(received<PartyReaction>(clara).empty());
        CHECK(received<PartyReaction>(dmitri).empty());
    }

    SECTION("a player who comes back to the lobby or a party gets the games of the season")
    {
        befriend(data, {"anna", "boris"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        REQUIRE(std::size(received<UserGames>(anna)) == 1);
        REQUIRE(std::size(received<UserGames>(boris)) == 1);
        // the seat is kept: a new tab of the player in the lobby (no game, nobody to wait for)
        REQUIRE(std::size(received<UserGames>(test.auth("anna"))) == 1);
        REQUIRE(test.tableOf("anna")->phase() == TablePhase::Lobby);
        test.join(test.clientOf(idOf("anna")), boris);
        REQUIRE(seatedIds(*test.tableOf("boris")) == idsOf({"anna", "boris"}));
        // and in a party that hasn't started a game
        REQUIRE(std::size(received<UserGames>(test.auth("boris"))) == 1);
    }

    SECTION("parties get separate tables")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        // the parties are made in turns
        const auto clients = test.authAll({"anna", "dmitri", "boris", "elena", "clara", "fedor", "greta"});
        const auto client = [&](const std::string_view name) -> Client& { return test.clientOf(idOf(name)); };
        test.join(client("anna"), client("boris"));
        test.join(client("dmitri"), client("elena"));
        test.join(client("anna"), client("clara"));
        test.join(client("dmitri"), client("fedor"));
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        const auto thirdTable = test.tableOf("greta");

        REQUIRE(std::size(server.shared.tables) == 3);
        REQUIRE(server.shared.lobbies->size() == 3);
        REQUIRE(firstTable != secondTable);
        REQUIRE(seatedIds(*firstTable) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(seatedIds(*secondTable) == idsOf({"dmitri", "elena", "fedor"}));
        REQUIRE(seatedIds(*thirdTable) == idsOf({"greta"})); // nobody to play with
        REQUIRE(firstTable->phase() == TablePhase::Seated);
        REQUIRE(secondTable->phase() == TablePhase::Seated);
        REQUIRE(thirdTable->phase() == TablePhase::Lobby);
        for (const auto* c : clients) {
            REQUIRE(c->session.id != 0);
            REQUIRE(c->session.tableId == tableByPlayer(server, c->id)->id);
        }

        // a player is told about the players of the party they join, and about those who join it afterwards
        const auto partyOf = [&](const std::string_view name) {
            const auto states = received<PartyState>(client(name));
            REQUIRE(std::size(states) == 1);
            REQUIRE(std::empty(states.front().error()));
            REQUIRE(states.front().kind() == PartyKind::PARTY);
            return idsIn(states.front());
        };
        REQUIRE(std::empty(received<PartyState>(client("anna"))));
        REQUIRE(partyOf("boris") == idsOf({"anna", "boris"}));
        REQUIRE(partyOf("clara") == idsOf({"anna", "boris", "clara"}));
        REQUIRE(partyOf("fedor") == idsOf({"dmitri", "elena", "fedor"}));
        REQUIRE(joinedTo(client("anna")) == idsOf({"boris", "clara"}));
        REQUIRE(joinedTo(client("dmitri")) == idsOf({"elena", "fedor"}));
        REQUIRE(joinedTo(client("boris")) == idsOf({"clara"}));
        REQUIRE(std::empty(joinedTo(client("clara"))));
        REQUIRE(std::empty(joinedTo(client("greta"))));

        // nothing about a party reaches the players of another one
        for (const auto* c : clients) {
            for (const auto* other : clients) {
                if (tableByPlayer(server, c->id) == tableByPlayer(server, other->id)) { continue; }
                INFO(c->name << " is told about " << other->name);
                REQUIRE_FALSE(mentions(*c, *other));
            }
        }
    }

    SECTION("a player logs in with the password, solo")
    {
        befriend(data, {"anna", "boris"});
        userByPlayerId(data, idOf("boris"))->get().set_password(hashPassword("secret"));
        test.auth("anna");
        auto& boris = test.connect("boris");

        test.send(boris, makeLoginRequest(boris, "wrong"));
        REQUIRE(boris.session.id == 0);
        REQUIRE_FALSE(std::empty(received<LoginResponse>(boris).back().error()));
        REQUIRE(std::empty(received<LoginResponse>(boris).back().players()));
        REQUIRE_FALSE(server.shared.lobbies->findByPlayer(boris.id));

        test.send(boris, makeLoginRequest(boris, "secret"));
        const auto response = received<LoginResponse>(boris).back();
        REQUIRE(std::empty(response.error()));
        REQUIRE(response.player_id() == boris.id);
        REQUIRE_FALSE(std::empty(response.auth_token()));
        REQUIRE(idsIn(response) == idsOf({"boris"}));
        REQUIRE(response.kind() == PartyKind::PARTY);
        REQUIRE(boris.session.tableId == test.tableOf("boris")->id);
        REQUIRE(test.tableOf("boris") != test.tableOf("anna"));
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna"}));
    }

    SECTION("a user who hasn't accepted the terms of use is logged in only when they accept them")
    {
        auto& user = userByPlayerId(data, idOf("boris"))->get();
        user.set_password(hashPassword("secret"));
        user.set_terms_accepted(false);
        const auto termsRequired = [&](const auto& response) {
            REQUIRE(response.terms_required());
            REQUIRE(response.error() == TermsNotAccepted);
            REQUIRE(std::empty(response.players()));
            REQUIRE_FALSE(server.shared.lobbies->findByPlayer(idOf("boris")));
            REQUIRE_FALSE(user.terms_accepted());
        };

        // a wrong password is told as it is, before the terms
        auto& boris = test.connect("boris");
        test.send(boris, makeLoginRequest(boris, "wrong"));
        REQUIRE_FALSE(received<LoginResponse>(boris).back().terms_required());

        // the password: asked to accept them, not logged in
        test.send(boris, makeLoginRequest(boris, "secret"));
        REQUIRE(boris.session.id == 0);
        termsRequired(received<LoginResponse>(boris).back());

        // a token: the same
        auto& withToken = test.auth("boris");
        REQUIRE(withToken.session.id == 0);
        termsRequired(received<AuthResponse>(withToken).back());

        // accepted, with the token: logged in, and not asked again
        auto request = makeAuthRequest(withToken);
        request.set_accept_terms(true);
        test.send(withToken, request);
        REQUIRE(std::empty(received<AuthResponse>(withToken).back().error()));
        REQUIRE(withToken.session.id != 0);
        REQUIRE(user.terms_accepted());
        test.send(withToken, makeFrom<Logout>(withToken.id));
        test.send(boris, makeLoginRequest(boris, "secret"));
        REQUIRE(std::empty(received<LoginResponse>(boris).back().error()));
        REQUIRE(boris.session.id != 0);
    }

    SECTION("a user accepts the terms of use with the password")
    {
        auto& user = userByPlayerId(data, idOf("boris"))->get();
        user.set_password(hashPassword("secret"));
        user.set_terms_accepted(false);
        auto& boris = test.connect("boris");
        auto request = makeLoginRequest(boris, "secret");
        request.set_accept_terms(true);
        test.send(boris, request);
        const auto response = received<LoginResponse>(boris).back();
        REQUIRE(std::empty(response.error()));
        REQUIRE_FALSE(response.terms_required());
        REQUIRE(boris.session.id != 0);
        REQUIRE(user.terms_accepted());
    }

    SECTION("the friends of a player, with who is online")
    {
        befriend(data, {"anna", "boris"});
        befriend(data, {"anna", "clara"});
        befriend(data, {"anna", "elena"});
        const auto age = std::chrono::seconds{std::chrono::hours{34}}.count();
        const auto lastSeen = nowInSec() - age;
        userByPlayerId(data, idOf("boris"))->get().set_last_seen(lastSeen);
        auto& anna = test.auth("anna");
        test.auth("clara");
        auto& dmitri = test.auth("dmitri");
        const auto friendsOf = [&](Client& client) {
            test.send(client, makeFrom<FriendsRequest>(client.id));
            auto result = std::map<PlayerId, Friend>{};
            for (const auto& f : received<Friends>(client).back().friends()) { result.emplace(f.player_id(), f); }
            return result;
        };
        const auto initial = friendsOf(anna);
        REQUIRE(std::size(initial) == 3);
        REQUIRE(initial.at(idOf("clara")).player_name() == "clara");
        REQUIRE(initial.at(idOf("clara")).status() == FriendStatus::ONLINE);
        REQUIRE_FALSE(initial.at(idOf("clara")).has_last_seen_ago_seconds());
        REQUIRE(initial.at(idOf("elena")).status() == FriendStatus::OFFLINE);
        REQUIRE_FALSE(initial.at(idOf("elena")).has_last_seen_ago_seconds());

        const auto& offline = initial.at(idOf("boris"));
        REQUIRE(offline.player_name() == "boris");
        REQUIRE(offline.status() == FriendStatus::OFFLINE);
        REQUIRE(offline.has_last_seen_ago_seconds());
        REQUIRE(offline.last_seen_ago_seconds() >= age);
        REQUIRE(offline.last_seen_ago_seconds() <= nowInSec() - lastSeen);
        REQUIRE(std::empty(friendsOf(dmitri)));
        auto& boris = test.auth("boris");
        const auto online = friendsOf(anna).at(idOf("boris"));
        REQUIRE(online.status() == FriendStatus::ONLINE);
        REQUIRE_FALSE(online.has_last_seen_ago_seconds());
        test.send(boris, makeFrom<Logout>(boris.id));
        const auto loggedOut = friendsOf(anna).at(idOf("boris"));
        REQUIRE(loggedOut.status() == FriendStatus::OFFLINE);
        REQUIRE(loggedOut.has_last_seen_ago_seconds());
        REQUIRE(loggedOut.last_seen_ago_seconds() < offline.last_seen_ago_seconds());
        // nobody asks for the friends of somebody else
        const auto size = std::size(dmitri.inbox);
        test.send(dmitri, makeFrom<FriendsRequest>(anna.id));
        REQUIRE(std::size(dmitri.inbox) == size);
    }

    SECTION("two friends write to each other")
    {
        befriend(data, {"anna", "boris"});
        befriend(data, {"boris", "clara"}); // anna and clara don't know each other
        userByPlayerId(data, idOf("elena"))->get().add_friends(idOf("anna")); // not on both sides
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        auto& elena = test.auth("elena");
        const auto everyone = {&anna, &boris, &clara, &elena};
        for (auto* player : everyone) { test.send(*player, makeFrom<FriendsRequest>(player->id)); }
        const auto write = [&](Client& client, const Client& to, const std::string_view text) {
            auto message = makeFrom<FriendMessage>(client.id);
            message.set_to_player_id(to.id);
            message.set_text(text);
            message.set_message_id(1); // the server gives it one
            test.send(client, message);
        };
        // who has got how many of them
        using Counts = std::map<std::string, std::size_t>;
        const auto counts = [&]<typename Method>(std::type_identity<Method>) {
            auto result = Counts{};
            for (const auto* player : everyone) {
                if (const auto count = received<Method>(*player).size(); count != 0) {
                    result.emplace(player->name, count);
                }
            }
            return result;
        };
        const auto messages = [&] { return counts(std::type_identity<FriendMessage>{}); };
        const auto startPractice = [&](Client& client) {
            test.send(client, makeFrom<StartPractice>(client.id));
            test.run(server.deals.on_empty());
            REQUIRE(test.tableOf(client.name)->phase() == TablePhase::Game);
        };
        const auto unfriend = [&](Client& client, const Client& other) {
            auto remove = makeFrom<RemoveFriend>(client.id);
            remove.set_friend_id(other.id);
            test.send(client, remove);
        };

        SECTION("nobody else gets their messages")
        {
            write(clara, boris, "Привіт!");
            CHECK(messages() == Counts{{"boris", 1}, {"clara", 1}});
            write(boris, clara, "hello"); // anna, a friend of boris too, doesn't see half of a conversation
            CHECK(messages() == Counts{{"boris", 2}, {"clara", 2}});
            const auto first = received<FriendMessage>(boris).front();
            const auto second = received<FriendMessage>(clara).back();
            CHECK(first.player_id() == clara.id);
            CHECK(first.to_player_id() == boris.id);
            CHECK(first.text() == "Привіт!");
            CHECK(second.player_id() == boris.id);
            CHECK(second.to_player_id() == clara.id);
            CHECK(first.message_id() > 1);
            CHECK(second.message_id() > first.message_id());
            CHECK(received<FriendMessage>(clara).front().message_id() == first.message_id());

            write(clara, anna, "a stranger");
            write(elena, anna, "not on both sides");
            write(anna, elena, "not on both sides");
            write(anna, anna, "to myself");
            auto spoofed = makeFrom<FriendMessage>(boris.id);
            spoofed.set_to_player_id(anna.id);
            spoofed.set_text("spoofed");
            test.send(clara, spoofed);
            for (const auto* text : {"", "   ", "a\nb", "hello 🙂"}) { write(clara, boris, text); }
            const auto longest = std::string(MaxPartyMessageLength, 'a');
            write(clara, boris, longest + "b");
            CHECK(messages() == Counts{{"boris", 2}, {"clara", 2}});
            write(clara, boris, longest);
            CHECK(messages() == Counts{{"boris", 3}, {"clara", 3}});
            unfriend(clara, boris);
            write(clara, boris, "a friend no more");
            write(boris, clara, "a friend no more");
            CHECK(messages() == Counts{{"boris", 3}, {"clara", 3}});
        }

        SECTION("in a party and looking for a match too")
        {
            test.join(anna, boris);
            test.findMatch(clara);
            write(boris, clara, "from the party");
            write(clara, boris, "from the match");
            CHECK(messages() == Counts{{"boris", 2}, {"clara", 2}});
            CHECK(received<PartyMessage>(anna).empty());
        }

        SECTION("to and from a player in a game too")
        {
            startPractice(boris);
            write(anna, boris, "to the game");
            CHECK(messages() == Counts{{"anna", 1}, {"boris", 1}});
            write(boris, anna, "from the game");
            CHECK(messages() == Counts{{"anna", 2}, {"boris", 2}});
            startPractice(anna);
            write(anna, boris, "from another game");
            CHECK(messages() == Counts{{"anna", 3}, {"boris", 3}});
            test.leaveParty(boris);
            write(anna, boris, "after the game");
            CHECK(messages() == Counts{{"anna", 4}, {"boris", 4}});
            test.send(boris, makeFrom<Logout>(boris.id));
            write(anna, boris, "to nobody"); // the player sees it without a receipt
            CHECK(messages() == Counts{{"anna", 5}, {"boris", 4}});
        }

        SECTION("the friend sees who writes")
        {
            const auto type = [&](Client& client, const PlayerIdView id, const Client& to, const bool isActive) {
                auto typing = makeFrom<FriendTyping>(id);
                typing.set_to_player_id(to.id);
                typing.set_active(isActive);
                test.send(client, typing);
            };
            const auto typings = [&] { return counts(std::type_identity<FriendTyping>{}); };
            type(boris, boris.id, anna, true);
            CHECK(typings() == Counts{{"anna", 1}});
            CHECK(received<FriendTyping>(anna).back().player_id() == boris.id);
            CHECK(received<FriendTyping>(anna).back().active());
            type(boris, boris.id, anna, false);
            CHECK_FALSE(received<FriendTyping>(anna).back().active());
            type(clara, boris.id, anna, true); // spoofed
            type(clara, clara.id, anna, true); // a stranger
            CHECK(typings() == Counts{{"anna", 2}});
            startPractice(boris);
            type(anna, anna.id, boris, true);
            type(boris, boris.id, anna, true);
            CHECK(typings() == Counts{{"anna", 3}, {"boris", 1}});
        }

        SECTION("the author learns that the message has come and is read, also in a game")
        {
            const auto acknowledge = [&](Client& client, const PlayerIdView id, const Client& to, const bool isRead) {
                auto receipt = makeFrom<FriendReceipt>(id);
                receipt.set_to_player_id(to.id);
                receipt.set_message_id(42);
                receipt.set_read(isRead);
                test.send(client, receipt);
            };
            const auto receipts = [&] { return counts(std::type_identity<FriendReceipt>{}); };
            acknowledge(boris, boris.id, anna, false);
            CHECK(receipts() == Counts{{"anna", 1}});
            const auto receipt = received<FriendReceipt>(anna).back();
            CHECK(receipt.player_id() == boris.id);
            CHECK(receipt.message_id() == 42);
            CHECK_FALSE(receipt.read());
            acknowledge(clara, boris.id, anna, true); // spoofed
            acknowledge(clara, clara.id, anna, true); // a stranger
            CHECK(receipts() == Counts{{"anna", 1}});
            startPractice(anna);
            acknowledge(boris, boris.id, anna, true);
            CHECK(receipts() == Counts{{"anna", 2}});
            CHECK(received<FriendReceipt>(anna).back().read());
        }

        SECTION("both see a reaction, and nobody else does")
        {
            const auto emoji = std::string{PartyReactionEmojis.front().emoji};
            const auto react
                = [&](Client& client, const PlayerIdView id, const Client& to, const std::string_view with) {
                      auto reaction = makeFrom<FriendReaction>(id);
                      reaction.set_to_player_id(to.id);
                      reaction.set_message_id(42);
                      reaction.set_emoji(with);
                      reaction.set_active(true);
                      test.send(client, reaction);
                  };
            const auto reactions = [&] { return counts(std::type_identity<FriendReaction>{}); };
            react(boris, boris.id, anna, emoji);
            CHECK(reactions() == Counts{{"anna", 1}, {"boris", 1}});
            const auto reaction = received<FriendReaction>(anna).back();
            CHECK(reaction.player_id() == boris.id);
            CHECK(reaction.message_id() == 42);
            CHECK(reaction.emoji() == emoji);
            CHECK(reaction.active());
            react(boris, boris.id, anna, "🙂"); // not one of the reactions
            react(clara, boris.id, anna, emoji); // spoofed
            react(clara, clara.id, anna, emoji); // a stranger
            CHECK(reactions() == Counts{{"anna", 1}, {"boris", 1}});
            startPractice(anna); // from a game too
            react(anna, anna.id, boris, emoji);
            CHECK(reactions() == Counts{{"anna", 2}, {"boris", 2}});
            react(boris, boris.id, anna, emoji);
            CHECK(reactions() == Counts{{"anna", 3}, {"boris", 3}});
        }
    }

    SECTION("a friend is invited to the party")
    {
        befriend(data, {"anna", "boris"});
        befriend(data, {"boris", "clara"}); // clara isn't a friend of anna
        befriend(data, {"anna", "dmitri"});
        befriend(data, {"anna", "elena"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        const auto annasTable = test.tableOf("anna");
        const auto borissTable = test.tableOf("boris");
        const auto failureOf = [&](const Client& client) {
            const auto replies = received<PartyInviteReply>(client);
            REQUIRE_FALSE(std::empty(replies));
            REQUIRE(replies.back().state() == PartyInviteState::INVITE_FAILED);
            return std::string{replies.back().error()};
        };
        const auto errorOf = [&](const Client& client) {
            const auto states = received<PartyState>(client);
            REQUIRE_FALSE(std::empty(states));
            return std::string{states.back().error()};
        };

        SECTION("the friend is asked, and nothing changes until they answer")
        {
            test.invite(anna, boris);
            const auto invites = received<PartyInvite>(boris);
            REQUIRE(std::size(invites) == 1);
            REQUIRE(invites.front().from_player_id() == anna.id);
            REQUIRE(invites.front().from_player_name() == "anna");
            REQUIRE(invites.front().to_player_id() == boris.id);
            REQUIRE(std::empty(received<PartyInviteReply>(anna)));
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna"}));
            REQUIRE(seatedIds(*borissTable) == idsOf({"boris"}));
        }

        SECTION("a direct invitation can be withdrawn")
        {
            test.invite(anna, boris);
            auto cancel = CancelPartyInvite{};
            cancel.set_from_player_id(anna.id);
            cancel.set_to_player_id(boris.id);
            test.send(boris, cancel); // another player cannot withdraw it
            REQUIRE(std::empty(received<CancelPartyInvite>(boris)));
            test.send(anna, cancel);
            const auto withdrawals = received<CancelPartyInvite>(boris);
            REQUIRE(std::size(withdrawals) == 1);
            REQUIRE(withdrawals.front().from_player_id() == anna.id);
            REQUIRE(withdrawals.front().to_player_id() == boris.id);
            test.send(anna, cancel);
            REQUIRE(std::size(received<CancelPartyInvite>(boris)) == 1);
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(errorOf(boris) == InvitationExpired);
            REQUIRE(test.tableOf("boris") == borissTable);
        }

        SECTION("a join acceptance is not withdrawn as a direct invitation")
        {
            test.send(boris, makePartyInvite(boris.id, anna.id, PartyInviteKind::JOIN_REQUEST));
            test.send(anna, makePartyInvite(anna.id, boris.id, PartyInviteKind::JOIN_ACCEPTED));
            auto cancel = CancelPartyInvite{};
            cancel.set_from_player_id(anna.id);
            cancel.set_to_player_id(boris.id);
            test.send(anna, cancel);
            REQUIRE(std::empty(received<CancelPartyInvite>(boris)));
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(test.tableOf("boris") == annasTable);
        }

        SECTION("withdrawing one invitation preserves another from the same party")
        {
            befriend(data, {"anna", "clara"});
            auto& clara = test.auth("clara");
            test.join(anna, boris);
            test.invite(anna, clara);
            test.invite(boris, clara);
            auto cancel = CancelPartyInvite{};
            cancel.set_from_player_id(anna.id);
            cancel.set_to_player_id(clara.id);
            test.send(anna, cancel);
            REQUIRE(std::size(received<CancelPartyInvite>(clara)) == 1);
            test.answer(boris, clara, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(test.tableOf("clara") == annasTable);
        }

        SECTION("an accepted invitation cannot be withdrawn")
        {
            test.join(anna, boris);
            auto cancel = CancelPartyInvite{};
            cancel.set_from_player_id(anna.id);
            cancel.set_to_player_id(boris.id);
            test.send(anna, cancel);
            REQUIRE(std::empty(received<CancelPartyInvite>(boris)));
            REQUIRE(test.tableOf("boris") == annasTable);
        }

        SECTION("the friend accepts and is in the party")
        {
            test.join(anna, boris);
            REQUIRE(test.tableOf("boris") == annasTable);
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna", "boris"}));
            REQUIRE(lobbyOf("anna").players == std::vector{idOf("anna"), idOf("boris")});
            REQUIRE(boris.session.tableId == annasTable->id);
            REQUIRE(boris.session.id == annasTable->player(boris.id).sessionId);
            REQUIRE(annasTable->phase() == TablePhase::Lobby); // two don't play
            requireKind("anna", PartyKind::PARTY);
            // the table the friend was alone at is closed
            REQUIRE(borissTable->phase() == TablePhase::Closed);
            REQUIRE(std::empty(borissTable->players));
            REQUIRE(std::size(server.shared.tables) == 1);
            const auto states = received<PartyState>(boris);
            REQUIRE(std::size(states) == 1);
            REQUIRE(idsIn(states.front()) == idsOf({"anna", "boris"}));
            REQUIRE(joinedTo(anna) == idsOf({"boris"}));
            REQUIRE(std::empty(received<PartyInviteReply>(anna)));
            // the messages of the friend go to the party from now on
            test.send(boris, makeFrom<SpeechBubble>(boris.id));
            REQUIRE(std::size(received<SpeechBubble>(anna)) == 1);

            SECTION("an invitation is answered once")
            {
                test.leaveParty(boris);
                REQUIRE(test.tableOf("boris") != annasTable);
                test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
                REQUIRE(errorOf(boris) == InvitationExpired);
                REQUIRE(seatedIds(*annasTable) == idsOf({"anna"}));
            }

            SECTION("who is in the party isn't invited to it")
            {
                test.invite(anna, boris);
                REQUIRE(failureOf(anna) == PlayerIsBusy);
                REQUIRE(std::size(received<PartyInvite>(boris)) == 1);
            }
        }

        SECTION("the friend declines and stays where they are")
        {
            test.invite(anna, boris);
            test.answer(anna, boris, PartyInviteState::INVITE_DECLINED);
            const auto replies = received<PartyInviteReply>(anna);
            REQUIRE(std::size(replies) == 1);
            REQUIRE(replies.front().state() == PartyInviteState::INVITE_DECLINED);
            REQUIRE(replies.front().from_player_id() == anna.id);
            REQUIRE(replies.front().to_player_id() == boris.id);
            REQUIRE(test.tableOf("boris") == borissTable);
            REQUIRE(std::empty(received<PartyState>(boris)));
            // the invitation is gone
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(errorOf(boris) == InvitationExpired);
            REQUIRE(test.tableOf("boris") == borissTable);
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna"}));
        }

        SECTION("nobody joins a party they weren't invited to")
        {
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(errorOf(boris) == InvitationExpired);
            REQUIRE(test.tableOf("boris") == borissTable);
            REQUIRE(boris.session.tableId == borissTable->id);
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna"}));
            REQUIRE(std::empty(joinedTo(anna)));
        }

        SECTION("only a friend is invited")
        {
            auto& clara = test.auth("clara");
            test.invite(anna, clara);
            REQUIRE(failureOf(anna) == NotFriends);
            REQUIRE(std::empty(received<PartyInvite>(clara)));
            // friendship is mutual
            userByPlayerId(data, idOf("anna"))->get().add_friends(idOf("clara"));
            test.invite(anna, clara);
            REQUIRE(failureOf(anna) == NotFriends);
            test.invite(clara, anna);
            REQUIRE(failureOf(clara) == NotFriends);
            REQUIRE(std::empty(received<PartyInvite>(clara)));
            REQUIRE(std::empty(received<PartyInvite>(anna)));
        }

        SECTION("a friend who isn't there isn't invited")
        {
            auto& dmitri = test.connect("dmitri");
            test.invite(anna, dmitri);
            REQUIRE(failureOf(anna) == PlayerIsOffline);
        }

        SECTION("nobody invites in the name of somebody else")
        {
            test.send(boris, makePartyInvite(anna.id, boris.id));
            auto& dmitri = test.auth("dmitri");
            test.send(boris, makePartyInvite(anna.id, dmitri.id));
            REQUIRE(std::empty(received<PartyInvite>(dmitri)));
            REQUIRE(std::empty(received<PartyInvite>(boris)));
            // nor answers
            test.invite(anna, dmitri);
            test.answer(anna, dmitri, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(test.tableOf("dmitri") == annasTable);
            test.send(dmitri, makePartyInviteReply(anna.id, boris.id, PartyInviteState::INVITE_ACCEPTED));
            REQUIRE(test.tableOf("boris") == borissTable);
        }

        SECTION("whoever is in the party invites their own friends")
        {
            auto& clara = test.auth("clara");
            test.join(anna, boris);
            test.join(boris, clara); // clara isn't a friend of anna
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(annasTable->phase() == TablePhase::Seated);
            REQUIRE(joinedTo(anna) == idsOf({"boris", "clara"}));
            REQUIRE(std::size(server.shared.tables) == 1);
            // and the game of the party starts by the ready check
            test.readyCheck({&anna, &boris, &clara});
            REQUIRE(annasTable->phase() == TablePhase::Game);
        }

        SECTION("a party takes four players at most")
        {
            befriend(data, {"anna", "fedor"});
            auto& dmitri = test.auth("dmitri");
            auto& elena = test.auth("elena");
            auto& fedor = test.auth("fedor");
            test.join(anna, boris);
            test.join(anna, fedor);
            test.invite(anna, dmitri);
            test.invite(anna, elena); // while there is a seat
            REQUIRE(std::size(received<PartyInvite>(elena)) == 1);
            test.answer(anna, dmitri, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(seatedIds(*annasTable) == idsOf({"anna", "boris", "dmitri", "fedor"}));
            const auto sizes = std::array{
                std::size(anna.inbox), std::size(boris.inbox), std::size(dmitri.inbox), std::size(fedor.inbox)};

            // the one who was invited in time
            const auto elenasTable = test.tableOf("elena");
            test.answer(anna, elena, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(errorOf(elena) == PartyIsFull);
            REQUIRE(test.tableOf("elena") == elenasTable);
            REQUIRE(elena.session.tableId == elenasTable->id);
            // and nobody else is invited
            test.leaveParty(elena); // nothing to leave
            test.invite(anna, elena);
            REQUIRE(failureOf(anna) == PartyIsFull);
            REQUIRE(std::size(received<PartyInvite>(elena)) == 1);

            REQUIRE(seatedIds(*annasTable) == idsOf({"anna", "boris", "dmitri", "fedor"}));
            REQUIRE(lobbyOf("anna").players == std::vector{idOf("anna"), idOf("boris"), idOf("fedor"), idOf("dmitri")});
            // the players of the party are told about the failed invitation only
            REQUIRE(std::size(anna.inbox) == sizes[0] + 1);
            REQUIRE(std::size(boris.inbox) == sizes[1]);
            REQUIRE(std::size(dmitri.inbox) == sizes[2]);
            REQUIRE(std::size(fedor.inbox) == sizes[3]);

            SECTION("the seat of a player who left is free")
            {
                test.leaveParty(boris);
                test.join(anna, elena);
                REQUIRE(seatedIds(*annasTable) == idsOf({"anna", "dmitri", "elena", "fedor"}));
                REQUIRE(annasTable->phase() == TablePhase::Seated);
            }
        }

        SECTION("a friend who plays is busy")
        {
            befriend(data, {"dmitri", "elena", "fedor"});
            const auto players = test.party({"dmitri", "elena", "fedor"});
            test.readyCheck(players);
            REQUIRE(test.tableOf("dmitri")->phase() == TablePhase::Game);
            const auto size = std::size(players[0]->inbox);
            test.invite(anna, *players[0]);
            REQUIRE(failureOf(anna) == PlayerIsBusy);
            REQUIRE(std::size(players[0]->inbox) == size);
            REQUIRE(std::empty(server.shared.invites));
            REQUIRE(std::empty(server.shared.invitesByTable));
        }

        SECTION("an invitation is to the party, which the one who invited may have left before it is answered")
        {
            auto& dmitri = test.auth("dmitri");
            auto& elena = test.auth("elena");
            test.invite(anna, dmitri);
            test.invite(anna, elena);
            test.answer(anna, dmitri, PartyInviteState::INVITE_ACCEPTED);
            test.leaveParty(anna); // dmitri stays in the party, elena is still invited to it
            REQUIRE(test.tableOf("anna") != annasTable);
            REQUIRE(std::size(server.shared.invites) == 1);

            SECTION("accepted, it takes the player to the party")
            {
                test.answer(anna, elena, PartyInviteState::INVITE_ACCEPTED);
                REQUIRE(seatedIds(*annasTable) == idsOf({"dmitri", "elena"}));
            }

            SECTION("declined, the one who invited is told where they are now")
            {
                const auto replies = std::size(received<PartyInviteReply>(anna));
                test.answer(anna, elena, PartyInviteState::INVITE_DECLINED);
                REQUIRE(std::size(received<PartyInviteReply>(anna)) == replies + 1);
                REQUIRE(seatedIds(*annasTable) == idsOf({"dmitri"}));
            }

            SECTION("the friendship ended, it is gone")
            {
                auto request = makeFrom<RemoveFriend>(anna.id);
                request.set_friend_id(elena.id);
                test.send(anna, request);
            }

            // answered, it is gone
            REQUIRE(std::empty(server.shared.invites));
            REQUIRE(std::empty(server.shared.invitesByTable));
        }

        SECTION("an invitation is gone with the party and with the invited player")
        {
            auto& dmitri = test.auth("dmitri");
            test.invite(anna, boris);
            test.invite(anna, dmitri);
            REQUIRE(std::size(server.shared.invites) == 2);
            const auto logout = [&](Client& client) {
                auto request = makeFrom<Logout>(client.id);
                request.set_auth_token(client.authToken);
                test.send(client, request);
            };
            logout(dmitri);
            REQUIRE(std::size(server.shared.invites) == 1);
            logout(anna);
            REQUIRE(std::empty(server.shared.invites));
            REQUIRE(std::empty(server.shared.invitesByTable));
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(errorOf(boris) == InvitationExpired);
            REQUIRE(test.tableOf("boris") == borissTable);
        }
    }

    SECTION("a player asks to be let into the party of a friend")
    {
        befriend(data, {"anna", "boris", "clara"}); // the party of boris and clara, both friends of anna
        befriend(data, {"dmitri", "boris"}); // dmitri knows boris only
        befriend(data, {"boris", "elena"});
        const auto party = test.party({"boris", "clara"});
        auto& boris = *party[0];
        auto& clara = *party[1];
        auto& anna = test.auth("anna");
        auto& dmitri = test.auth("dmitri");
        const auto table = test.tableOf("boris");
        const auto ask = [&](Client& from, const Client& to) {
            test.send(from, makePartyInvite(from.id, to.id, PartyInviteKind::JOIN_REQUEST));
        };
        // the friend lets the player in by an invitation that answers the request
        const auto letIn = [&](Client& from, const Client& to) {
            test.send(from, makePartyInvite(from.id, to.id, PartyInviteKind::JOIN_ACCEPTED));
        };
        const auto failureOf = [&](const Client& client) {
            const auto replies = received<PartyInviteReply>(client);
            REQUIRE_FALSE(std::empty(replies));
            REQUIRE(replies.back().state() == PartyInviteState::INVITE_FAILED);
            return std::string{replies.back().error()};
        };
        const auto partySizes = [&](Client& client) {
            test.send(client, makeFrom<FriendsRequest>(client.id));
            auto result = std::map<PlayerId, int>{};
            for (const auto& f : received<Friends>(client).back().friends()) {
                result.emplace(f.player_id(), f.party_size());
            }
            return result;
        };
        const auto partyErrorOf = [&](const Client& client) {
            const auto states = received<PartyState>(client);
            REQUIRE_FALSE(std::empty(states));
            return std::string{states.back().error()};
        };

        SECTION("who sees that the friend is in a party, with whomever")
        {
            REQUIRE(partySizes(anna) == std::map<PlayerId, int>{{idOf("boris"), 2}, {idOf("clara"), 2}});
            REQUIRE(partySizes(dmitri) == std::map<PlayerId, int>{{idOf("boris"), 2}}); // with somebody
            // a solo friend is a party of one, one who looks for a match or is away is none
            REQUIRE(partySizes(boris).at(anna.id) == 1);
            test.findMatch(anna);
            REQUIRE(partySizes(boris).at(anna.id) == 0);
            REQUIRE(partySizes(boris).at(idOf("elena")) == 0);
        }

        SECTION("friends snapshot identifies the viewer's table")
        {
            test.send(boris, makeFrom<FriendsRequest>(boris.id));
            const auto snapshot = received<Friends>(boris).back();
            REQUIRE(snapshot.viewer_table_id() != 0);
            const auto claraFriend = std::ranges::find(snapshot.friends(), clara.id, &Friend::player_id);
            REQUIRE(claraFriend != snapshot.friends().end());
            REQUIRE(claraFriend->party_id() == snapshot.viewer_table_id());
            test.leaveParty(clara);
            test.send(boris, makeFrom<FriendsRequest>(boris.id));
            const auto after = received<Friends>(boris).back();
            const auto departed = std::ranges::find(after.friends(), clara.id, &Friend::player_id);
            REQUIRE(departed != after.friends().end());
            REQUIRE(departed->party_id() != after.viewer_table_id());
        }

        SECTION("friends outside the party are prompted to refresh when its members change")
        {
            // Dmitri knows Boris but not Clara, so changes to Clara still affect what he sees of Boris.
            test.send(dmitri, makeFrom<FriendsRequest>(dmitri.id));
            auto count = std::size(received<FriendsRequest>(dmitri));
            test.leaveParty(clara);
            REQUIRE(std::size(received<FriendsRequest>(dmitri)) > count);
            REQUIRE(partySizes(dmitri).at(boris.id) == 1);
            count = std::size(received<FriendsRequest>(dmitri));
            test.join(boris, clara);
            REQUIRE(std::size(received<FriendsRequest>(dmitri)) > count);
            REQUIRE(partySizes(dmitri).at(boris.id) == 2);
        }

        SECTION("friends identify shared parties, separate parties and changes of party")
        {
            befriend(data, {"anna", "dmitri", "elena", "fedor", "greta"});
            befriend(data, {"dmitri", "elena", "fedor"});
            auto& elena = test.auth("elena");
            auto& fedor = test.auth("fedor");
            test.join(dmitri, elena);
            test.join(dmitri, fedor);
            const auto partyIds = [&](Client& client) {
                test.send(client, makeFrom<FriendsRequest>(client.id));
                auto result = std::map<PlayerId, std::uint64_t>{};
                for (const auto& f : received<Friends>(client).back().friends()) {
                    result.emplace(f.player_id(), f.party_id());
                }
                return result;
            };
            const auto ids = partyIds(anna);
            REQUIRE(ids.at(boris.id) != 0);
            REQUIRE(ids.at(boris.id) == ids.at(clara.id));
            REQUIRE(ids.at(dmitri.id) != 0);
            REQUIRE(ids.at(dmitri.id) != ids.at(boris.id));
            REQUIRE(ids.at(dmitri.id) == ids.at(elena.id));
            REQUIRE(ids.at(dmitri.id) == ids.at(fedor.id));
            REQUIRE(ids.at(idOf("greta")) == 0); // offline
            test.leaveParty(clara);
            REQUIRE(partyIds(anna).at(clara.id) != ids.at(boris.id));
            test.findMatch(clara);
            REQUIRE(partyIds(anna).at(clara.id) == 0);
        }

        SECTION("the friend is asked, and nothing changes until they answer")
        {
            ask(dmitri, boris);
            const auto requests = received<PartyInvite>(boris);
            REQUIRE(std::size(requests) == 1);
            REQUIRE(requests.front().kind() == PartyInviteKind::JOIN_REQUEST);
            REQUIRE(requests.front().from_player_id() == dmitri.id);
            REQUIRE(requests.front().from_player_name() == "dmitri");
            // only the friend who was asked: the other one has the invitation that brought them to the party
            REQUIRE(std::size(received<PartyInvite>(clara)) == 1);
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
            REQUIRE(seatedIds(*test.tableOf("dmitri")) == idsOf({"dmitri"}));
            REQUIRE(std::empty(server.shared.invites)); // a request isn't an invitation
            // the one who asks can't let themselves in
            test.answer(boris, dmitri, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(received<PartyState>(dmitri).back().error() == InvitationExpired);
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
        }

        SECTION("the friend lets them in: they join the party, the others of which they may not know")
        {
            ask(dmitri, boris);
            letIn(boris, dmitri);
            const auto invites = received<PartyInvite>(dmitri);
            REQUIRE(std::size(invites) == 1);
            REQUIRE(invites.front().kind() == PartyInviteKind::JOIN_ACCEPTED);
            REQUIRE(invites.front().from_player_id() == boris.id);
            test.answer(boris, dmitri, PartyInviteState::INVITE_ACCEPTED); // what the client does by itself
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara", "dmitri"}));
            REQUIRE(dmitri.session.tableId == table->id);
            REQUIRE(table->phase() == TablePhase::Seated);
            REQUIRE(received<PlayerJoined>(clara).back().player_id() == dmitri.id);
        }

        SECTION("a join request is withdrawn and an old acceptance cannot answer a new one")
        {
            const auto request = [&](const std::uint64_t id) {
                auto message = makePartyInvite(dmitri.id, boris.id, PartyInviteKind::JOIN_REQUEST);
                message.set_join_request_id(id);
                test.send(dmitri, message);
            };
            const auto accept = [&](const std::uint64_t id) {
                auto message = makePartyInvite(boris.id, dmitri.id, PartyInviteKind::JOIN_ACCEPTED);
                message.set_join_request_id(id);
                test.send(boris, message);
            };
            auto cancel = CancelPartyInvite{};
            cancel.set_from_player_id(dmitri.id);
            cancel.set_to_player_id(boris.id);
            cancel.set_kind(PartyInviteKind::JOIN_REQUEST);
            cancel.set_join_request_id(11);
            request(11);
            REQUIRE(received<PartyInvite>(boris).back().join_request_id() == 11);
            test.send(boris, cancel); // not the sender
            REQUIRE(std::empty(received<CancelPartyInvite>(boris)));
            auto wrong = cancel;
            wrong.set_join_request_id(12);
            test.send(dmitri, wrong);
            REQUIRE(std::empty(received<CancelPartyInvite>(boris)));
            test.send(dmitri, cancel);
            REQUIRE(received<CancelPartyInvite>(boris).size() == 1);
            REQUIRE(received<CancelPartyInvite>(boris).back().kind() == PartyInviteKind::JOIN_REQUEST);
            accept(11);
            REQUIRE(partyErrorOf(boris) == InvitationExpired);
            request(12);
            accept(11);
            REQUIRE(partyErrorOf(boris) == InvitationExpired);
            test.send(dmitri, cancel);
            REQUIRE(received<CancelPartyInvite>(boris).size() == 1);
            accept(12);
            REQUIRE(received<PartyInvite>(dmitri).back().join_request_id() == 12);
            test.answer(boris, dmitri, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara", "dmitri"}));
        }

        SECTION("a decline only consumes the matching join request")
        {
            auto request = makePartyInvite(dmitri.id, boris.id, PartyInviteKind::JOIN_REQUEST);
            request.set_join_request_id(42);
            test.send(dmitri, request);
            auto decline = makePartyInviteReply(dmitri.id, boris.id, PartyInviteState::INVITE_DECLINED);
            decline.set_join_request_id(41);
            test.send(boris, decline);
            REQUIRE(std::empty(received<PartyInviteReply>(dmitri)));
            decline.set_join_request_id(42);
            test.send(boris, decline);
            REQUIRE(received<PartyInviteReply>(dmitri).back().join_request_id() == 42);
            auto acceptance = makePartyInvite(boris.id, dmitri.id, PartyInviteKind::JOIN_ACCEPTED);
            acceptance.set_join_request_id(42);
            test.send(boris, acceptance);
            REQUIRE(partyErrorOf(boris) == InvitationExpired);
        }

        SECTION("any friend in the party is asked, and any of them invites as well")
        {
            ask(anna, clara);
            REQUIRE(received<PartyInvite>(clara).back().kind() == PartyInviteKind::JOIN_REQUEST);
            REQUIRE(std::empty(received<PartyInvite>(boris)));
            // meanwhile the other friend invites
            test.join(boris, anna);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            // the party is full by the time the friend who was asked answers
            const auto size = std::size(anna.inbox);
            letIn(clara, anna);
            REQUIRE(partyErrorOf(clara) == InvitationExpired);
            REQUIRE(std::size(anna.inbox) == size);
        }

        SECTION("the friend declines: the one who asked is told and stays")
        {
            ask(dmitri, boris);
            test.answer(dmitri, boris, PartyInviteState::INVITE_DECLINED);
            const auto replies = received<PartyInviteReply>(dmitri);
            REQUIRE(std::size(replies) == 1);
            REQUIRE(replies.front().state() == PartyInviteState::INVITE_DECLINED);
            REQUIRE(replies.front().from_player_id() == dmitri.id);
            REQUIRE(replies.front().to_player_id() == boris.id);
            REQUIRE(seatedIds(*test.tableOf("dmitri")) == idsOf({"dmitri"}));
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
            // only a friend is told anything
            const auto size = std::size(dmitri.inbox);
            test.answer(dmitri, clara, PartyInviteState::INVITE_DECLINED);
            REQUIRE(std::size(dmitri.inbox) == size);
        }

        SECTION("only a friend is asked, and only by a solo player, while the party has a seat")
        {
            ask(dmitri, clara); // not a friend
            REQUIRE(failureOf(dmitri) == NotFriends);
            REQUIRE(std::size(received<PartyInvite>(clara)) == 1); // the one that brought them to the party

            auto& elena = test.connect("elena"); // not there
            ask(boris, elena);
            REQUIRE(failureOf(boris) == NotSolo); // has a party to invite to
            auto& elenaIn = test.auth("elena");
            ask(elenaIn, boris);
            REQUIRE(std::size(received<PartyInvite>(boris)) == 1);

            test.findMatch(dmitri); // looks for a match
            ask(dmitri, boris);
            REQUIRE(failureOf(dmitri) == NotSolo);
            befriend(data, {"anna", "dmitri"});
            ask(anna, dmitri); // nor is one who looks for a match asked
            REQUIRE(failureOf(anna) == PlayerIsBusy);

            befriend(data, {"boris", "fedor"});
            auto& fedor = test.auth("fedor");
            test.join(boris, anna);
            test.join(boris, fedor); // full (4)
            ask(elenaIn, boris);
            REQUIRE(failureOf(elenaIn) == PartyIsFull);
            REQUIRE(std::size(received<PartyInvite>(boris)) == 1);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara", "fedor"}));
        }

        SECTION("a solo friend is asked too: the one who asks comes to them")
        {
            ask(dmitri, boris);
            auto& elena = test.auth("elena");
            ask(boris, elena); // boris has a party
            ask(anna, elena);
            REQUIRE(failureOf(anna) == NotFriends);
            test.leaveParty(boris);
            ask(boris, elena);
            REQUIRE(received<PartyInvite>(elena).back().kind() == PartyInviteKind::JOIN_REQUEST);
            letIn(elena, boris);
            test.answer(elena, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(seatedIds(*test.tableOf("elena")) == idsOf({"boris", "elena"}));
        }
    }

    SECTION("two players neither start a game nor look for a match")
    {
        befriend(data, {"anna", "boris"});
        const auto clients = test.party({"anna", "boris"});
        auto& anna = *clients[0];
        auto& boris = *clients[1];
        const auto table = test.tableOf("anna");
        const auto sizes = std::array{std::size(anna.inbox), std::size(boris.inbox)};

        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        REQUIRE(table->phase() == TablePhase::Lobby);
        REQUIRE(table->player(anna.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
        REQUIRE(table->player(boris.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
        REQUIRE(std::empty(received<ReadyCheck>(boris)));
        REQUIRE(std::empty(received<ReadyCheck>(anna)));

        test.findMatch(anna);
        REQUIRE(received<PartyState>(anna).back().error() == NotSolo);
        REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));
        requireKind("anna", PartyKind::PARTY);
        REQUIRE_FALSE(server.shared.lobbies->findOpenMatch());
        REQUIRE(std::size(anna.inbox) == sizes[0] + 1);

        // nor does a third one who looks for a match get to them
        auto& greta = test.auth("greta");
        test.findMatch(greta);
        REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));
        REQUIRE(seatedIds(*test.tableOf("greta")) == idsOf({"greta"}));
        REQUIRE(joinedTo(anna) == idsOf({"boris"}));
    }

    SECTION("a player leaves the party")
    {
        befriend(data, {"anna", "boris", "clara"});
        const auto clients = test.party({"anna", "boris", "clara"});
        auto& boris = *clients[1];
        const auto table = test.tableOf("anna");

        SECTION("and is solo again")
        {
            test.leaveParty(boris);
            const auto borissTable = test.tableOf("boris");
            REQUIRE(borissTable != table);
            REQUIRE(seatedIds(*borissTable) == idsOf({"boris"}));
            REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
            REQUIRE(boris.session.tableId == borissTable->id);
            REQUIRE(table->phase() == TablePhase::Lobby);
            requireKind("boris", PartyKind::PARTY);
            const auto state = received<PartyState>(boris).back();
            REQUIRE(std::empty(state.error()));
            REQUIRE(idsIn(state) == idsOf({"boris"}));
            for (const auto* client : {clients[0], clients[2]}) {
                REQUIRE(received<PlayerLeft>(*client).back().player_id() == boris.id);
            }
            // nothing of the player reaches the party anymore
            const auto size = std::size(clients[0]->inbox);
            test.send(boris, makeFrom<SpeechBubble>(boris.id));
            REQUIRE(std::size(clients[0]->inbox) == size);
            // and they are invited again
            test.join(*clients[2], boris);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(borissTable->phase() == TablePhase::Closed);
        }

        SECTION("during the ready check, which is over then")
        {
            test.send(*clients[0], makeReadyCheck(clients[0]->id, ReadyCheckState::REQUESTED));
            test.leaveParty(boris);
            REQUIRE(table->player(clients[0]->id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
            test.send(*clients[2], makeReadyCheck(clients[2]->id, ReadyCheckState::ACCEPTED));
            REQUIRE(table->phase() == TablePhase::Lobby);
        }

        SECTION("during the game, which is over for everyone")
        {
            test.readyCheck(clients);
            REQUIRE(table->phase() == TablePhase::Game);
            const auto loginId = boris.session.login.id;
            const auto token = hashToken(hex2bytes(boris.authToken));
            REQUIRE(loginId != 0);
            test.leaveParty(boris);
            REQUIRE(table->phase() == TablePhase::Lobby);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
            REQUIRE(seatedIds(*test.tableOf("boris")) == idsOf({"boris"}));
            for (const auto* client : {clients[0], clients[2]}) {
                REQUIRE(received<DealFinished>(*client).back().is_game_over());
            }
            // the one who left is told where they are now instead
            REQUIRE(std::empty(received<DealFinished>(boris)));
            REQUIRE(idsIn(received<PartyState>(boris).back()) == idsOf({"boris"}));
            REQUIRE(boris.session.login.id == loginId);
            REQUIRE(verifyPlayerIdAndAuthToken(data, boris.id, token));

            // Only logging out from the lobby ends the login and revokes its token.
            auto logout = makeFrom<Logout>(boris.id);
            logout.set_auth_token(boris.authToken);
            test.send(boris, logout);
            REQUIRE(boris.session.login.id == 0);
            REQUIRE_FALSE(verifyPlayerIdAndAuthToken(data, boris.id, token));
            REQUIRE_FALSE(server.shared.lobbies->findByPlayer(boris.id));
        }

        SECTION("but not for a table the server has no room for")
        {
            server.shared.maxTables = 1;
            test.leaveParty(boris);
            REQUIRE(received<PartyState>(boris).back().error() == ServerIsFull);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(boris.session.tableId == table->id);
            REQUIRE(std::empty(received<PlayerLeft>(*clients[0])));
        }
    }

    SECTION("leaving a friends party game does not change anyone's game record")
    {
        befriend(data, {"anna", "boris", "clara"});
        const auto clients = test.party({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        REQUIRE(table->kind == PartyKind::PARTY);
        test.readyCheck(clients);
        REQUIRE(table->phase() == TablePhase::Game);
        const auto gameId = table->gameId;
        auto before = std::vector<UserGame>{};
        for (const auto* client : clients) {
            before.push_back(*server.shared.store.currentSeasonGame(client->id, gameId));
        }
        const auto borisUpdates = std::size(received<UserGames>(*clients[1]));
        const auto claraUpdates = std::size(received<UserGames>(*clients[2]));

        SECTION("explicitly leaving")
        { test.leaveParty(*clients[0]); }
        SECTION("the reconnect time expires")
        {
            table->reconnectTimeout = 0s;
            test.run(connectionClosed(server, clients[0]->session));
            stdx::sync_wait(server.reconnects.on_empty());
            TestServer::drain(*clients[1]);
            TestServer::drain(*clients[2]);
        }
        REQUIRE(table->phase() == TablePhase::Lobby);
        REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
        for (const auto& [client, previousUpdates] :
             {std::pair{clients[1], borisUpdates}, std::pair{clients[2], claraUpdates}}) {
            const auto updates = received<UserGames>(*client);
            REQUIRE(std::size(updates) == previousUpdates + 1);
            const auto& games = updates.back().games();
            const auto game = rng::find_if(games, [&](const UserGame& row) { return row.id() == gameId; });
            REQUIRE(game != rng::end(games));
            REQUIRE(
                game->SerializeAsString()
                == server.shared.store.currentSeasonGame(client->id, gameId)->SerializeAsString());
        }
        for (auto i = std::size_t{0}; i < std::size(clients); ++i) {
            REQUIRE(
                server.shared.store.currentSeasonGame(clients[i]->id, gameId)->SerializeAsString()
                == before[i].SerializeAsString());
        }
    }

    SECTION("a solo player who leaves the party stays where they are")
    {
        auto& anna = test.auth("anna");
        const auto table = test.tableOf("anna");
        test.leaveParty(anna);
        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(std::size(server.shared.tables) == 1);
        const auto state = received<PartyState>(anna).back();
        REQUIRE(std::empty(state.error()));
        REQUIRE(state.kind() == PartyKind::PARTY);
        REQUIRE(idsIn(state) == idsOf({"anna"}));
    }

    SECTION("solo players are matched")
    {
        // nobody is a friend of anybody
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        const auto table = test.tableOf("anna");
        // whom the server has asked whether they are ready
        const auto askedTimes = [&](const Client& client) {
            return rng::count_if(received<ReadyCheck>(client), [](const ReadyCheck& check) {
                return std::empty(check.player_id()) and check.state() == ReadyCheckState::REQUESTED;
            });
        };

        SECTION("the first one waits at their table")
        {
            test.findMatch(anna);
            REQUIRE(test.tableOf("anna") == table);
            requireKind("anna", PartyKind::MATCH);
            REQUIRE(std::size(server.shared.tables) == 3);
            const auto state = received<PartyState>(anna).back();
            REQUIRE(state.kind() == PartyKind::MATCH);
            REQUIRE(idsIn(state) == idsOf({"anna"}));

            SECTION("until they stop looking")
            {
                test.leaveParty(anna);
                REQUIRE(test.tableOf("anna") == table);
                requireKind("anna", PartyKind::PARTY);
                REQUIRE(received<PartyState>(anna).back().kind() == PartyKind::PARTY);
                REQUIRE_FALSE(server.shared.lobbies->findOpenMatch());
                test.findMatch(boris);
                REQUIRE(seatedIds(*table) == idsOf({"anna"}));
            }

            SECTION("they aren't found twice")
            {
                test.findMatch(anna);
                REQUIRE(received<PartyState>(anna).back().error() == NotSolo);
                requireKind("anna", PartyKind::MATCH);
            }
        }

        SECTION("the others come to the table, and the server asks all three whether they are ready")
        {
            test.findMatch(anna);
            test.findMatch(boris);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));
            REQUIRE(boris.session.tableId == table->id);
            REQUIRE(std::size(server.shared.tables) == 2);
            REQUIRE(table->phase() == TablePhase::Lobby);
            REQUIRE(received<PartyState>(boris).back().kind() == PartyKind::MATCH);
            REQUIRE(idsIn(received<PartyState>(boris).back()) == idsOf({"anna", "boris"}));
            REQUIRE(joinedTo(anna) == idsOf({"boris"}));
            REQUIRE(askedTimes(anna) == 0);

            test.findMatch(clara);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(std::size(server.shared.tables) == 1);
            REQUIRE(table->phase() == TablePhase::Seated);
            requireKind("anna", PartyKind::MATCH);
            REQUIRE_FALSE(server.shared.lobbies->findOpenMatch());
            for (const auto* client : {&anna, &boris, &clara}) { REQUIRE(askedTimes(*client) == 1); }
            // the players the last one is told about come before the question
            REQUIRE(clara.inbox.back().method() == "ReadyCheck");

            SECTION("the game starts when all three are")
            {
                for (auto* client : {&anna, &boris}) {
                    test.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED));
                }
                REQUIRE(table->phase() == TablePhase::Seated);
                test.send(clara, makeReadyCheck(clara.id, ReadyCheckState::ACCEPTED));
                REQUIRE(table->phase() == TablePhase::Game);
                // nobody new is found for a full table, nor during the game
                auto& dmitri = test.auth("dmitri");
                test.findMatch(dmitri);
                const auto dmitrisTable = test.tableOf("dmitri");
                REQUIRE(seatedIds(*dmitrisTable) == idsOf({"dmitri"}));
                REQUIRE(table->isMatchPlayed);
                REQUIRE(lobbyOf("anna").isPlayed);
                // how many times the server has told the player to leave the match
                const auto toldToLeave = [](const Client& client) { return std::size(received<LeaveParty>(client)); };
                // the client leaves when told: the player is alone at a table that is theirs, and looks for nothing
                const auto requireSolo = [&](const Client& client) {
                    INFO(client.name);
                    const auto own = test.tableOf(client.name);
                    REQUIRE(seatedIds(*own) == std::set{client.id});
                    REQUIRE(client.session.tableId == own->id);
                    requireKind(client.name, PartyKind::PARTY);
                    REQUIRE_FALSE(own->isMatchPlayed);
                    REQUIRE_FALSE(lobbyOf(client.name).isPlayed);
                    const auto state = received<PartyState>(client).back();
                    REQUIRE(state.kind() == PartyKind::PARTY);
                    REQUIRE(idsIn(state) == std::set{client.id});
                };

                SECTION("a player who leaves the game ends the match: the others are told to leave it too")
                {
                    const auto gameId = table->gameId;
                    const auto gameOf = [&](const Client& client) {
                        return *server.shared.store.currentSeasonGame(client.id, gameId);
                    };
                    const auto annaBefore = gameOf(anna);
                    const auto borisBefore = gameOf(boris);
                    const auto claraBefore = gameOf(clara);
                    auto forged = makeFrom<Logout>(boris.id);
                    forged.set_auth_token(boris.authToken);
                    test.send(anna, forged);
                    REQUIRE(table->phase() == TablePhase::Game);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
                    REQUIRE(gameOf(anna).SerializeAsString() == annaBefore.SerializeAsString());
                    REQUIRE(gameOf(boris).SerializeAsString() == borisBefore.SerializeAsString());
                    REQUIRE(gameOf(clara).SerializeAsString() == claraBefore.SerializeAsString());
                    const auto borisUpdates = std::size(received<UserGames>(boris));
                    const auto claraUpdates = std::size(received<UserGames>(clara));
                    test.leaveParty(anna);
                    // the penalty goes to the others, half each: the game stays zero-sum
                    const auto changed = [](UserGame game, const std::int32_t by) {
                        game.set_mmr(game.mmr() + by);
                        return game.SerializeAsString();
                    };
                    REQUIRE(gameOf(anna).SerializeAsString() == changed(annaBefore, -AbandonmentPenalty));
                    REQUIRE(gameOf(boris).SerializeAsString() == changed(borisBefore, AbandonmentPenalty / 2));
                    REQUIRE(gameOf(clara).SerializeAsString() == changed(claraBefore, AbandonmentPenalty / 2));
                    const auto annaGames = received<UserGames>(anna);
                    REQUIRE_FALSE(std::empty(annaGames));
                    const auto& annaRows = annaGames.back().games();
                    const auto annaGame
                        = rng::find_if(annaRows, [&](const UserGame& row) { return row.id() == gameId; });
                    REQUIRE(annaGame != rng::end(annaRows));
                    REQUIRE(annaGame->SerializeAsString() == gameOf(anna).SerializeAsString());
                    for (const auto& [client, previousUpdates] :
                         {std::pair{&boris, borisUpdates}, std::pair{&clara, claraUpdates}}) {
                        const auto updates = received<UserGames>(*client);
                        REQUIRE(std::size(updates) == previousUpdates + 1);
                        const auto& games = updates.back().games();
                        const auto game = rng::find_if(games, [&](const UserGame& row) { return row.id() == gameId; });
                        REQUIRE(game != rng::end(games));
                        REQUIRE(game->SerializeAsString() == gameOf(*client).SerializeAsString());
                    }
                    REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
                    REQUIRE(table->phase() == TablePhase::Lobby);
                    requireSolo(anna);
                    REQUIRE(toldToLeave(anna) == 0);
                    // the one who left is told, as the others are, that they left and what it costs them
                    for (const auto* client : {&anna, &boris, &clara}) {
                        const auto left = received<PlayerLeft>(*client);
                        REQUIRE_FALSE(std::empty(left));
                        REQUIRE(left.back().player_id() == anna.id);
                        REQUIRE(left.back().mmr_penalty() == AbandonmentPenalty);
                        REQUIRE(left.back().mmr_bonus() == AbandonmentPenalty / 2);
                    }
                    for (const auto* client : {&boris, &clara}) {
                        REQUIRE(received<DealFinished>(*client).back().is_game_over());
                        REQUIRE(toldToLeave(*client) == 1);
                        REQUIRE(std::empty(received<FindMatch>(*client)));
                    }
                    // the free seat isn't for anyone: nobody who waits is told about it, nobody who looks gets it
                    REQUIRE(std::empty(received<FindMatch>(dmitri)));
                    REQUIRE(server.shared.lobbies->findOpenMatch() == dmitrisTable->id);
                    auto& elena = test.auth("elena");
                    test.findMatch(elena);
                    REQUIRE(seatedIds(*dmitrisTable) == idsOf({"dmitri", "elena"}));
                    REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
                    // nor do its players go to another match by a late retry
                    test.retryFindMatch(boris);
                    REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));

                    // what their clients do when told
                    test.leaveParty(boris);
                    requireSolo(boris);
                    REQUIRE(test.tableOf("boris") != table);
                    REQUIRE(toldToLeave(clara) == 1); // once: the game was over already
                    test.leaveParty(clara);
                    requireSolo(clara);
                    REQUIRE(test.tableOf("clara") == table);
                    REQUIRE(gameOf(anna).SerializeAsString() == changed(annaBefore, -AbandonmentPenalty));
                    REQUIRE(gameOf(boris).SerializeAsString() == changed(borisBefore, AbandonmentPenalty / 2));
                    REQUIRE(gameOf(clara).SerializeAsString() == changed(claraBefore, AbandonmentPenalty / 2));
                    // a player who looks for a match again is found as anyone else
                    test.findMatch(clara);
                    REQUIRE(seatedIds(*dmitrisTable) == idsOf({"dmitri", "elena", "clara"}));
                }

                SECTION("a disconnected player who does not return is penalized once")
                {
                    const auto gameId = table->gameId;
                    const auto gameOf = [&](const Client& client) {
                        return *server.shared.store.currentSeasonGame(client.id, gameId);
                    };
                    auto annaExpected = gameOf(anna);
                    auto borisExpected = gameOf(boris);
                    auto claraExpected = gameOf(clara);
                    // the others get the penalty, half each
                    annaExpected.set_mmr(annaExpected.mmr() - AbandonmentPenalty);
                    borisExpected.set_mmr(borisExpected.mmr() + AbandonmentPenalty / 2);
                    claraExpected.set_mmr(claraExpected.mmr() + AbandonmentPenalty / 2);
                    table->reconnectTimeout = 0s;
                    test.run(connectionClosed(server, anna.session));
                    stdx::sync_wait(server.reconnects.on_empty());
                    REQUIRE(table->phase() == TablePhase::Lobby);
                    REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
                    REQUIRE(gameOf(anna).SerializeAsString() == annaExpected.SerializeAsString());
                    REQUIRE(gameOf(boris).SerializeAsString() == borisExpected.SerializeAsString());
                    REQUIRE(gameOf(clara).SerializeAsString() == claraExpected.SerializeAsString());
                    test.leaveParty(boris);
                    test.leaveParty(clara);
                    REQUIRE(gameOf(anna).SerializeAsString() == annaExpected.SerializeAsString());
                    REQUIRE(gameOf(boris).SerializeAsString() == borisExpected.SerializeAsString());
                    REQUIRE(gameOf(clara).SerializeAsString() == claraExpected.SerializeAsString());
                }

                SECTION("a disconnected player who returns in time is not penalized")
                {
                    const auto gameId = table->gameId;
                    const auto gameOf = [&](const Client& client) {
                        return *server.shared.store.currentSeasonGame(client.id, gameId);
                    };
                    const auto annaBefore = gameOf(anna);
                    const auto borisBefore = gameOf(boris);
                    const auto claraBefore = gameOf(clara);
                    table->reconnectTimeout = 5s;
                    test.run(connectionClosed(server, anna.session));
                    const auto waitForDisconnect = [&]() -> task<> {
                        for (auto i = 0; i < 100 and not table->player(anna.id).conn.reconnectTimer; ++i) {
                            co_await sleepFor(1ms, server.ex);
                        }
                    };
                    test.run(waitForDisconnect());
                    REQUIRE(table->player(anna.id).conn.reconnectTimer.has_value());
                    auto& annaAgain = test.auth("anna");
                    stdx::sync_wait(server.reconnects.on_empty());
                    REQUIRE(table->phase() == TablePhase::Game);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
                    REQUIRE(annaAgain.session.tableId == table->id);
                    REQUIRE(gameOf(anna).SerializeAsString() == annaBefore.SerializeAsString());
                    REQUIRE(gameOf(boris).SerializeAsString() == borisBefore.SerializeAsString());
                    REQUIRE(gameOf(clara).SerializeAsString() == claraBefore.SerializeAsString());
                }

                SECTION("the game is over when all the pools are full, and its players don't play another one")
                {
                    for (const auto* client : {&anna, &boris, &clara}) {
                        table->scoreSheet[client->id].pool = {ScoreTarget};
                    }
                    test.playSixOfSpades(*table);
                    for (auto i = 0; i < 30 and table->stage != GameStage::UNKNOWN; ++i) { test.playCard(*table); }
                    REQUIRE(table->stage == GameStage::UNKNOWN);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
                    for (const auto* client : {&anna, &boris, &clara}) {
                        REQUIRE(received<DealFinished>(*client).back().is_game_over());
                        REQUIRE(toldToLeave(*client) == 1);
                        REQUIRE(askedTimes(*client) == 1);
                    }
                    // no other game starts at the table
                    test.readyCheck({&anna, &boris, &clara});
                    REQUIRE(table->phase() == TablePhase::Seated);
                    REQUIRE(std::size(received<TableOrder>(anna)) == 1);
                    // a player who comes back is told again
                    auto& borisAgain = test.auth("boris");
                    REQUIRE(toldToLeave(borisAgain) == 1);
                    REQUIRE(askedTimes(borisAgain) == 0);
                    // each one goes back alone
                    for (auto* client : {&anna, &borisAgain, &clara}) { test.leaveParty(*client); }
                    for (const auto* client : {&anna, &borisAgain, &clara}) { requireSolo(*client); }
                    REQUIRE(tableById(server, table->id) == table); // the last one stays at it
                    for (const auto* client : {&anna, &boris, &clara}) { REQUIRE(toldToLeave(*client) == 1); }
                }
            }

            SECTION("the one who isn't ready is solo again, the others go on looking")
            {
                test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::ACCEPTED));
                test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::DECLINED));
                const auto borissTable = test.tableOf("boris");
                REQUIRE(borissTable != table);
                REQUIRE(seatedIds(*borissTable) == idsOf({"boris"}));
                requireKind("boris", PartyKind::PARTY);
                REQUIRE(boris.session.tableId == borissTable->id);
                REQUIRE(received<PartyState>(boris).back().kind() == PartyKind::PARTY);
                REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
                requireKind("anna", PartyKind::MATCH);
                REQUIRE(server.shared.lobbies->findOpenMatch() == table->id);
                // the others have seen the answer, and that the player has left
                for (const auto* client : {&anna, &clara}) {
                    REQUIRE(received<ReadyCheck>(*client).back().state() == ReadyCheckState::DECLINED);
                    REQUIRE(received<PlayerLeft>(*client).back().player_id() == boris.id);
                }
                REQUIRE(table->player(anna.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);

                // the next one takes the seat, and everyone is asked again
                auto& dmitri = test.auth("dmitri");
                test.findMatch(dmitri);
                REQUIRE(seatedIds(*table) == idsOf({"anna", "clara", "dmitri"}));
                REQUIRE(askedTimes(anna) == 2);
                REQUIRE(askedTimes(dmitri) == 1);
                REQUIRE(askedTimes(boris) == 1);
                for (auto* client : {&anna, &clara, &dmitri}) {
                    test.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED));
                }
                REQUIRE(table->phase() == TablePhase::Game);
            }

            SECTION("a player who waits in another match takes the seat of the one who isn't ready")
            {
                // the match is full: the next ones wait in matches of their own
                auto& dmitri = test.auth("dmitri");
                test.findMatch(dmitri);
                const auto dmitrisTable = test.tableOf("dmitri");
                REQUIRE(dmitrisTable != table);
                requireKind("dmitri", PartyKind::MATCH);
                REQUIRE(std::empty(received<FindMatch>(dmitri)));

                test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::DECLINED));
                REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
                // the one who waits is told to look again, the ones of the match with the seat aren't
                REQUIRE(std::size(received<FindMatch>(dmitri)) == 1);
                for (const auto* client : {&anna, &boris, &clara}) {
                    REQUIRE(std::empty(received<FindMatch>(*client)));
                }
                // the server moves nobody by itself
                REQUIRE(test.tableOf("dmitri") == dmitrisTable);

                SECTION("when their client looks again, and everyone is asked")
                {
                    test.retryFindMatch(dmitri);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "clara", "dmitri"}));
                    REQUIRE(dmitri.session.tableId == table->id);
                    REQUIRE(tableById(server, dmitrisTable->id) == nullptr);
                    REQUIRE(idsIn(received<PartyState>(dmitri).back()) == idsOf({"anna", "clara", "dmitri"}));
                    REQUIRE(askedTimes(anna) == 2);
                    REQUIRE(askedTimes(dmitri) == 1);
                    for (auto* client : {&anna, &clara, &dmitri}) {
                        test.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED));
                    }
                    REQUIRE(table->phase() == TablePhase::Game);
                }

                SECTION("unless they have stopped looking meanwhile: nothing starts the search again")
                {
                    test.leaveParty(dmitri);
                    requireKind("dmitri", PartyKind::PARTY);
                    const auto states = std::size(received<PartyState>(dmitri));
                    test.retryFindMatch(dmitri);
                    REQUIRE(test.tableOf("dmitri") == dmitrisTable);
                    requireKind("dmitri", PartyKind::PARTY);
                    REQUIRE(dmitrisTable->kind == PartyKind::PARTY);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
                    REQUIRE(std::size(received<PartyState>(dmitri)) == states); // and nobody is told anything
                }

                SECTION("the first of them to look again gets it")
                {
                    test.retryFindMatch(dmitri);
                    // a late answer of a player who is in the fullest match already changes nothing
                    test.retryFindMatch(anna);
                    test.retryFindMatch(dmitri);
                    REQUIRE(seatedIds(*table) == idsOf({"anna", "clara", "dmitri"}));
                    REQUIRE(std::size(server.shared.tables) == 2); // with the one of boris
                }
            }

            SECTION("two matches with a free seat each become a full one")
            {
                // while the match is full, two more players find each other
                auto& dmitri = test.auth("dmitri");
                auto& elena = test.auth("elena");
                test.findMatch(dmitri);
                test.findMatch(elena);
                const auto other = test.tableOf("dmitri");
                REQUIRE(seatedIds(*other) == idsOf({"dmitri", "elena"}));

                test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::DECLINED));
                // both have two players: the ones of the younger are told
                REQUIRE(std::size(received<FindMatch>(dmitri)) == 1);
                REQUIRE(std::size(received<FindMatch>(elena)) == 1);
                REQUIRE(std::empty(received<FindMatch>(anna)));

                test.retryFindMatch(dmitri);
                REQUIRE(seatedIds(*table) == idsOf({"anna", "clara", "dmitri"}));
                REQUIRE(askedTimes(dmitri) == 1);
                // the other one stays and waits: there is no seat to go to
                test.retryFindMatch(elena);
                REQUIRE(seatedIds(*other) == idsOf({"elena"}));
                requireKind("elena", PartyKind::MATCH);
                REQUIRE(server.shared.lobbies->findOpenMatch() == other->id);
            }

            SECTION("a player who comes back is asked, if they haven't answered")
            {
                test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::ACCEPTED));
                const auto& claraAgain = test.auth("clara");
                REQUIRE(received<AuthResponse>(claraAgain).front().kind() == PartyKind::MATCH);
                REQUIRE(askedTimes(claraAgain) == 1);
                const auto& annaAgain = test.auth("anna");
                REQUIRE(askedTimes(annaAgain) == 0);
            }
        }

        SECTION("a player who stops looking leaves the others at the table")
        {
            test.findMatch(anna);
            test.findMatch(boris);
            test.leaveParty(anna); // the one whose table it was
            REQUIRE(seatedIds(*table) == idsOf({"boris"}));
            requireKind("boris", PartyKind::MATCH);
            REQUIRE(test.tableOf("anna") != table);
            requireKind("anna", PartyKind::PARTY);
            REQUIRE(received<PlayerLeft>(boris).back().player_id() == anna.id);
            test.findMatch(clara);
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
        }

        SECTION("the table with two players is filled first, then the one with one, then a new one")
        {
            auto& dmitri = test.auth("dmitri");
            auto& elena = test.auth("elena");
            auto& fedor = test.auth("fedor");
            auto& greta = test.auth("greta");
            for (auto* client : {&anna, &boris, &clara}) { test.findMatch(*client); }
            test.findMatch(dmitri); // the first table is full
            const auto second = test.tableOf("dmitri");
            REQUIRE(second != table);
            REQUIRE(seatedIds(*second) == idsOf({"dmitri"}));
            test.leaveParty(clara); // two at the older table, one at the newer
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));

            test.findMatch(elena);
            REQUIRE(test.tableOf("elena") == table);
            test.findMatch(fedor);
            REQUIRE(test.tableOf("fedor") == second);
            test.findMatch(greta);
            REQUIRE(test.tableOf("greta") == second);
            test.findMatch(clara);
            REQUIRE(seatedIds(*test.tableOf("clara")) == idsOf({"clara"}));
            requireKind("clara", PartyKind::MATCH);
            REQUIRE(std::size(server.shared.tables) == 3);
        }

        SECTION("friends who look for a match at the same time may get to one table")
        {
            befriend(data, {"anna", "boris"});
            test.findMatch(anna);
            test.findMatch(boris);
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));
        }

        SECTION("who looks for a match has no party to invite to, but is invited to one")
        {
            befriend(data, {"anna", "boris"});
            test.invite(boris, anna);
            test.findMatch(anna);
            test.invite(anna, boris);
            REQUIRE(received<PartyInviteReply>(anna).back().error() == NotSolo);
            REQUIRE(std::empty(received<PartyInvite>(boris)));
            // the invitation they got before stays
            test.answer(boris, anna, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(seatedIds(*test.tableOf("boris")) == idsOf({"anna", "boris"}));
            REQUIRE(table->phase() == TablePhase::Closed);
            REQUIRE_FALSE(server.shared.lobbies->findOpenMatch());
        }

        SECTION("an invitation to a table that has become a match is gone")
        {
            befriend(data, {"anna", "boris"});
            test.invite(anna, boris);
            test.findMatch(anna);
            test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
            REQUIRE(received<PartyState>(boris).back().error() == InvitationExpired);
            REQUIRE(seatedIds(*table) == idsOf({"anna"}));
        }
    }

    SECTION("a table is opened for its first player and closed when the last one leaves")
    {
        befriend(data, {"anna", "boris", "clara"});
        REQUIRE(std::empty(server.shared.tables));
        const auto clients = test.party({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        REQUIRE(table->phase() == TablePhase::Seated);
        test.readyCheck(clients);
        REQUIRE(table->phase() == TablePhase::Game);

        const auto logout = [&](Client& client) {
            auto request = makeFrom<Logout>(client.id);
            request.set_auth_token(client.authToken);
            test.send(client, request);
        };

        // the game is over for those who stay
        logout(*clients[0]);
        REQUIRE(table->phase() == TablePhase::Lobby);
        REQUIRE(seatedIds(*table) == idsOf({"boris", "clara"}));
        REQUIRE_FALSE(server.shared.lobbies->findByPlayer(clients[0]->id));
        for (const auto* client : {clients[1], clients[2]}) {
            REQUIRE(received<PlayerLeft>(*client).back().player_id() == clients[0]->id);
            REQUIRE(received<DealFinished>(*client).back().is_game_over());
            // friends stay in their party: only the players of a match are told to leave it
            REQUIRE(std::empty(received<LeaveParty>(*client)));
        }
        // nothing reaches the table from a connection that has left it
        const auto sizes = std::array{std::size(clients[1]->inbox), std::size(clients[2]->inbox)};
        test.send(*clients[0], makeReadyCheck(clients[0]->id, ReadyCheckState::REQUESTED));
        REQUIRE(std::array{std::size(clients[1]->inbox), std::size(clients[2]->inbox)} == sizes);

        logout(*clients[1]);
        REQUIRE(tableById(server, table->id) == table);
        logout(*clients[2]);
        REQUIRE(table->phase() == TablePhase::Closed);
        REQUIRE(std::empty(server.shared.tables));
        REQUIRE(server.shared.lobbies->size() == 0);

        // a new lobby is another table
        test.auth("anna");
        REQUIRE(test.tableOf("anna") != table);
        REQUIRE(test.tableOf("anna")->id != table->id);
        REQUIRE(test.tableOf("anna")->phase() == TablePhase::Lobby);
    }

    SECTION("games run in parallel without interfering")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        // the deals go to the database only: the server doesn't keep them
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-lobbies-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        server.shared.store.path = dir / "game.db";
        server.shared.saveDelay = 0ms;
        REQUIRE(storeGameData(server.shared.store.path, data));
        const auto firstClients = test.party({"anna", "boris", "clara"});
        const auto secondClients = test.party({"dmitri", "elena", "fedor"});
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        auto& first = *firstTable;
        auto& second = *secondTable;
        const auto firstIds = idsOf({"anna", "boris", "clara"});
        const auto secondIds = idsOf({"dmitri", "elena", "fedor"});
        const auto requireNoLeaks = [&] {
            for (const auto* client : firstClients) {
                for (const auto* other : secondClients) {
                    INFO(client->name << " and " << other->name);
                    REQUIRE_FALSE(mentions(*client, *other));
                    REQUIRE_FALSE(mentions(*other, *client));
                }
            }
        };

        // the ready checks of the tables overlap, each table starts when its own players are ready
        test.send(*firstClients[0], makeReadyCheck(firstClients[0]->id, ReadyCheckState::REQUESTED));
        test.send(*secondClients[0], makeReadyCheck(secondClients[0]->id, ReadyCheckState::REQUESTED));
        test.send(*firstClients[1], makeReadyCheck(firstClients[1]->id, ReadyCheckState::ACCEPTED));
        test.readyCheck(secondClients, 1);
        REQUIRE(first.phase() == TablePhase::Seated);
        REQUIRE(second.phase() == TablePhase::Game);
        test.readyCheck(firstClients, 2);
        REQUIRE(first.phase() == TablePhase::Game);

        // each game has its own ID, seating and deck
        REQUIRE(second.gameId == 1);
        REQUIRE(first.gameId == 2);
        REQUIRE(toSet(first.tableOrder) == firstIds);
        REQUIRE(toSet(second.tableOrder) == secondIds);
        const auto requireOwnDeal = [&](const Table& table, const std::vector<Client*>& clients) {
            auto deck = std::set<CardName>{std::cbegin(table.talon.cards), std::cend(table.talon.cards)};
            for (const auto* client : clients) {
                const auto tableOrders = received<TableOrder>(*client);
                REQUIRE(std::size(tableOrders) == 1);
                REQUIRE(rng::equal(tableOrders.front().player_id(), table.tableOrder));
                const auto deals = received<DealCards>(*client);
                REQUIRE(std::size(deals) == 1); // only the own hand
                REQUIRE(deals.front().player_id() == client->id);
                REQUIRE(toSet(deals.front().cards()) == table.player(client->id).hand);
                REQUIRE(std::size(deals.front().cards()) == 10);
                deck.insert(std::cbegin(deals.front().cards()), std::cend(deals.front().cards()));
                REQUIRE(received<Forehand>(*client).front().player_id() == table.forehandId);
                REQUIRE(received<PlayerTurn>(*client).back().player_id() == table.whoseTurnId());
            }
            REQUIRE(std::size(deck) == 32);
        };
        requireOwnDeal(first, firstClients);
        requireOwnDeal(second, secondClients);

        // the first table passes the deal out while the second one is bidding
        test.bid(first, PREF_PASS);
        test.bid(second, PREF_PASS);
        test.bid(first, PREF_PASS);
        test.bid(first, PREF_PASS);
        REQUIRE(first.stage == GameStage::PLAYING);
        REQUIRE(first.passGame.now);
        REQUIRE(second.stage == GameStage::BIDDING);
        REQUIRE_FALSE(second.passGame.now);
        REQUIRE(std::empty(second.talon.current));

        // the second table plays six of spades, the first card of the first table is already on the table
        test.playCard(first);
        const auto declarerId = test.playSixOfSpades(second);
        REQUIRE(second.trump == PREF_SPADES);
        REQUIRE(std::empty(first.trump));
        REQUIRE(std::size(first.trick) == 1);
        REQUIRE(std::empty(second.trick));

        // the cards of the tables go in turns until both deals are over
        for (auto i = 0; i < 2 * 30 and (first.dealId == 1 or second.dealId == 1); ++i) {
            if (first.dealId == 1) { test.playCard(first); }
            if (second.dealId == 1) { test.playCard(second); }
        }
        REQUIRE(first.dealId == 2);
        REQUIRE(second.dealId == 2);
        REQUIRE(first.stage == GameStage::BIDDING);
        REQUIRE(second.stage == GameStage::BIDDING);

        // each table has its own score
        REQUIRE(toSet(first.scoreSheet | rv::keys) == firstIds);
        REQUIRE(toSet(second.scoreSheet | rv::keys) == secondIds);
        for (const auto& [clients, ids] : {std::pair{firstClients, firstIds}, std::pair{secondClients, secondIds}}) {
            for (const auto* client : clients) {
                REQUIRE(std::size(received<PlayCard>(*client)) == 30);
                const auto dealsFinished = received<DealFinished>(*client);
                REQUIRE(std::size(dealsFinished) == 1);
                REQUIRE_FALSE(dealsFinished.front().is_game_over());
                REQUIRE(toSet(dealsFinished.front().score_sheet() | rv::keys) == ids);
                REQUIRE(std::size(received<DealCards>(*client)) == 2);
            }
        }

        // each game is stored for its own players
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty()));
        REQUIRE(std::empty(data.games()));
        const auto stored = loadGameData(server.shared.store.path);
        REQUIRE(std::size(stored.games()) == 2);
        const auto requireStored = [&](const Table& table, const std::set<PlayerId>& ids, const PlayerId& declarer) {
            const auto game = loadGame(server.shared.store.path, table.gameId);
            REQUIRE(game);
            REQUIRE(std::size(game->deals()) == 1);
            const auto& deal = game->deals().Get(0);
            REQUIRE(toSet(deal.hands() | rv::keys) == ids);
            REQUIRE(toSet(deal.tricks() | rv::keys) == ids);
            REQUIRE(sum(deal.tricks() | rv::values) == 10);
            REQUIRE(std::size(deal.trick_history()) == 10);
            REQUIRE(deal.declarer_id() == declarer);
            // every card was played; the six of spades has both defenders whist without being asked
            CHECK(deal.end() == DealEnd::DEAL_END_PLAYED);
            CHECK(toSet(deal.table_order()) == ids);
            CHECK(ids.contains(PlayerId{deal.forehand_id()}));
            CHECK(deal.bids_size() >= 3);
            if (declarer.empty()) {
                CHECK(deal.whisting().empty());
            } else {
                REQUIRE(deal.whisting_size() == 2);
                for (const auto& whist : deal.whisting()) {
                    CHECK(whist.player_id() != declarer);
                    CHECK(whist.choice() == PREF_WHIST);
                }
            }
            for (const auto& id : ids) {
                const auto& games = userByPlayerId(std::as_const(data), id)->get().games();
                REQUIRE(std::size(games) == 1);
                REQUIRE(games.Get(0).id() == table.gameId);
            }
        };
        requireStored(first, firstIds, {});
        requireStored(second, secondIds, declarerId);

        requireNoLeaks();
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
    }

    SECTION("voice is between the players with a subscription")
    {
        befriend(data, {"anna", "boris", "clara"});
        subscribe(data, {"anna", "boris"});
        const auto clients = test.party({"anna", "boris", "clara"});
        auto& anna = *clients[0];
        auto& boris = *clients[1];
        auto& clara = *clients[2];

        // everyone knows who has one: of the players at the table, and of the one who joins
        for (const auto* client : clients) {
            const auto responses = received<AuthResponse>(*client);
            REQUIRE(std::size(responses) == 1);
            for (const auto& player : responses.front().players()) {
                REQUIRE(player.subscription() == (player.player_id() != clara.id));
            }
        }
        const auto states = received<PartyState>(clara);
        REQUIRE_FALSE(std::empty(states));
        REQUIRE(std::size(states.back().players()) == 3);
        for (const auto& player : states.back().players()) {
            REQUIRE(player.subscription() == (player.player_id() != clara.id));
        }
        const auto joined = received<PlayerJoined>(anna);
        REQUIRE(std::size(joined) == 2);
        for (const auto& player : joined) { REQUIRE(player.subscription() == (player.player_id() != clara.id)); }
        REQUIRE(test.tableOf("anna")->player(anna.id).subscription);
        REQUIRE_FALSE(test.tableOf("anna")->player(clara.id).subscription);

        const auto signalsTo = [](const Client& client) { return std::size(received<AudioSignal>(client)); };
        test.send(anna, makeAudioSignal(anna.id, boris.id));
        test.send(boris, makeAudioSignal(boris.id, anna.id));
        REQUIRE(signalsTo(anna) == 1);
        REQUIRE(signalsTo(boris) == 1);

        // not to or from a player without one
        test.send(anna, makeAudioSignal(anna.id, clara.id));
        test.send(clara, makeAudioSignal(clara.id, anna.id));
        // nor in the name of another player
        test.send(clara, makeAudioSignal(boris.id, anna.id));
        REQUIRE(signalsTo(anna) == 1);
        REQUIRE(signalsTo(boris) == 1);
        REQUIRE(signalsTo(clara) == 0);
    }

    SECTION("a message of a table doesn't reach or change another table")
    {
        befriend(data, {"anna", "boris", "clara"});
        subscribe(data, {"anna", "boris", "clara", "dmitri", "elena", "fedor"});
        befriend(data, {"dmitri", "elena", "fedor"});
        const auto firstClients = test.party({"anna", "boris", "clara"});
        const auto secondClients = test.party({"dmitri", "elena", "fedor"});
        test.readyCheck(firstClients);
        test.readyCheck(secondClients);
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        auto& anna = *firstClients[0];
        const auto& victim = test.clientOf(secondTable->whoseTurnId());
        const auto inboxSizes = [&](const std::vector<Client*>& clients) {
            return clients
                | rv::transform([](const Client* client) { return std::size(client->inbox); })
                | rng::to_vector;
        };
        const auto firstSizes = inboxSizes(firstClients);
        const auto secondSizes = inboxSizes(secondClients);
        const auto victimHand = secondTable->player(victim.id).hand;

        // a player of the first table acts for a player of the second one
        test.send(anna, makeBidding(victim.id, PREF_PASS));
        test.send(anna, makePlayCard(victim.id, *std::begin(victimHand)));
        test.send(anna, makeReadyCheck(victim.id, ReadyCheckState::DECLINED));
        test.send(anna, makeAudioSignal(anna.id, victim.id));
        test.send(anna, makeAudioSignal(victim.id, anna.id));
        test.send(anna, makeFrom<SpeechBubble>(victim.id));
        test.send(anna, makeFrom<Logout>(victim.id));

        REQUIRE(inboxSizes(firstClients) == firstSizes);
        REQUIRE(inboxSizes(secondClients) == secondSizes);
        REQUIRE(seatedIds(*secondTable) == idsOf({"dmitri", "elena", "fedor"}));
        REQUIRE(secondTable->phase() == TablePhase::Game);
        REQUIRE(secondTable->whoseTurnId() == victim.id);
        REQUIRE(std::empty(secondTable->player(victim.id).bid));
        REQUIRE(secondTable->player(victim.id).hand == victimHand);
        REQUIRE(firstTable->phase() == TablePhase::Game);
        REQUIRE(rng::all_of(firstTable->players | rv::values, &std::string::empty, &Player::bid));

        // while the messages of the own table go to its players only
        test.send(anna, makeFrom<SpeechBubble>(anna.id));
        test.send(anna, makeAudioSignal(anna.id, firstClients[1]->id));
        REQUIRE(std::size(firstClients[1]->inbox) == firstSizes[1] + 2);
        REQUIRE(std::size(firstClients[2]->inbox) == firstSizes[2] + 1);
        REQUIRE(inboxSizes(secondClients) == secondSizes);
    }

    SECTION("the game starts once when the players are ready at the same moment")
    {
        befriend(data, {"anna", "boris", "clara"});
        const auto clients = test.party({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");

        SECTION("a player alone in a lobby can't start a game")
        {
            auto& greta = test.auth("greta");
            test.send(greta, makeReadyCheck(greta.id, ReadyCheckState::REQUESTED));
            REQUIRE(test.tableOf("greta")->phase() == TablePhase::Lobby);
            REQUIRE(server.shared.store.gameId == 0);
        }

        SECTION("all the answers arrive together")
        {
            using enum ReadyCheckState;
            test.run(
                test.dispatch(*clients[0], makeReadyCheck(clients[0]->id, REQUESTED)),
                test.dispatch(*clients[1], makeReadyCheck(clients[1]->id, ACCEPTED)),
                test.dispatch(*clients[2], makeReadyCheck(clients[2]->id, ACCEPTED)));
            REQUIRE(table->phase() == TablePhase::Game);
            REQUIRE(table->gameId == 1);
            REQUIRE(server.shared.store.gameId == 1);
            REQUIRE(table->dealId == 1);
            for (const auto* client : clients) {
                REQUIRE(std::size(received<TableOrder>(*client)) == 1);
                REQUIRE(std::size(received<DealCards>(*client)) == 1);
                REQUIRE(std::size(received<PlayerTurn>(*client)) == 1);
                REQUIRE(std::size(userByPlayerId(std::as_const(data), client->id)->get().games()) == 1);
            }
        }
    }

    SECTION("a player leaves during the pause between the deals")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        server.dealPause = 300ms;
        const auto clients = test.party({"anna", "boris", "clara"});
        const auto otherClients = test.party({"dmitri", "elena", "fedor"});
        test.readyCheck(clients);
        test.readyCheck(otherClients);
        const auto tablePtr = test.tableOf("anna");
        auto& table = *tablePtr;
        const auto& otherTable = *test.tableOf("dmitri");
        for (auto i = 0; i < 3; ++i) { test.bid(table, PREF_PASS); }
        for (auto i = 0; i < 29; ++i) { test.playCard(table); }

        // the last card of the deal, and a logout as soon as the deal is finished
        auto& last = test.clientOf(table.whoseTurnId());
        auto& leaver = *rng::find_if(clients, [&](const Client* client) { return client != &last; });
        const auto leave = [&]() -> task<> {
            while (not std::empty(table.talon.cards)) { co_await sleepFor(1ms, server.ex); }
            auto logout = makeFrom<Logout>(leaver->id);
            logout.set_auth_token(leaver->authToken);
            co_await test.dispatch(*leaver, logout);
        };
        test.run(test.dispatch(last, makePlayCard(last.id, *std::begin(table.player(last.id).hand))), leave());
        stdx::sync_wait(server.deals.on_empty()); // the wait for the next deal ends with the game

        // the game is over, no new deal is dealt to those who stay
        REQUIRE(table.phase() == TablePhase::Lobby);
        REQUIRE(std::size(table.players) == 2);
        REQUIRE(table.dealId == 0);
        for (const auto* client : clients) {
            if (client == leaver) { continue; }
            REQUIRE(std::size(received<DealCards>(*client)) == 1);
            REQUIRE(received<PlayerLeft>(*client).back().player_id() == leaver->id);
            REQUIRE(client->inbox.back().method() == "DealFinished");
        }
        // the other table plays on
        REQUIRE(otherTable.phase() == TablePhase::Game);
        REQUIRE(otherTable.dealId == 1);
        REQUIRE(std::size(otherTable.players) == 3);
    }

    SECTION("the log says which table every line is about")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        const auto firstClients = test.party({"anna", "boris", "clara"});
        const auto secondClients = test.party({"dmitri", "elena", "fedor"});
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        auto& first = *firstTable;
        auto& second = *secondTable;
        // from now on: the players were alone at tables of their own before
        const auto log = LogCapture{};

        // two different deals, a card of one table after a card of the other; one of the deals is played to the end
        test.readyCheck(firstClients);
        test.readyCheck(secondClients);
        for (auto i = 0; i < 3; ++i) { test.bid(first, PREF_PASS); }
        test.bid(second, PREF_PASS);
        test.playSixOfSpades(second);
        for (auto i = 0; i < 30 and first.dealId == 1; ++i) {
            test.playCard(first);
            if (std::size(second.trickHistory) < 2) { test.playCard(second); }
        }
        REQUIRE(first.dealId == 2);
        // a player comes back, the players talk, a player leaves
        auto& anna = test.connect("anna");
        anna.authToken = firstClients[0]->authToken;
        test.send(anna, makeAuthRequest(anna));
        test.send(anna, makeFrom<SpeechBubble>(anna.id));
        test.send(*secondClients[0], makeAudioSignal(secondClients[0]->id, secondClients[1]->id));
        test.send(*secondClients[0], makeBidding(anna.id, PREF_PASS)); // not a player of that table
        auto logout = makeFrom<Logout>(secondClients[2]->id);
        logout.set_auth_token(secondClients[2]->authToken);
        test.send(*secondClients[2], logout);

        REQUIRE(loggedTableId("tableId: 7") == TableId{7});
        REQUIRE(loggedTableId("table.id: 7, playerId: id-anna") == TableId{7});
        REQUIRE(loggedTableId("session.tableId: 12, [client] hi") == TableId{12});
        REQUIRE_FALSE(loggedTableId("playerId: id-anna, tableId: 7"));
        REQUIRE_FALSE(loggedTableId("tableId: 7x"));
        REQUIRE_FALSE(loggedTableId("tableId: , playerId: id-anna"));

        // the store knows nothing about the tables, the rest of the server always works for one
        const auto firstIds = idsOf({"anna", "boris", "clara"});
        const auto secondIds = idsOf({"dmitri", "elena", "fedor"});
        const auto mentionsAny = [](const std::string_view message, const std::set<PlayerId>& ids) {
            return rng::any_of(ids, [&](const PlayerId& id) { return message.contains(id); });
        };
        auto linesOf = std::map<TableId, int>{};
        for (const auto& [file, message] : log.lines()) {
            if (file == "game_data.hpp") { continue; }
            INFO(file << ": " << message);
            const auto tableId = loggedTableId(message);
            REQUIRE(tableId);
            REQUIRE((tableId == first.id or tableId == second.id));
            REQUIRE_FALSE(mentionsAny(message, tableId == first.id ? secondIds : firstIds));
            ++linesOf[*tableId];
        }
#ifdef NDEBUG
        // Optimized builds omit debug and trace logs. Both tables still produce info logs.
        REQUIRE(linesOf[first.id] > 0);
        REQUIRE(linesOf[second.id] > 0);
#else
        REQUIRE(linesOf[first.id] > 150);
        REQUIRE(linesOf[second.id] > 50);
#endif
    }

    SECTION("a player who comes back to the lobby gets the ladder, which has the leagues of the players")
    {
        befriend(data, {"anna", "boris", "clara"});
        const auto clients = test.party({"anna", "boris", "clara"});
        auto& anna = test.connect("anna");
        anna.authToken = clients[0]->authToken;
        test.send(anna, makeAuthRequest(anna));

        REQUIRE(received<AuthResponse>(anna).front().stage() == GameStage::UNKNOWN);
        const auto ladders = received<Ladder>(anna);
        REQUIRE(std::size(ladders) == 1);
        REQUIRE(toSet(ladders.front().mmr() | rv::keys) == idsOf({"anna", "boris", "clara"}));
    }

    SECTION("a player comes back to their table")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        const auto firstClients = test.party({"anna", "boris", "clara"});
        const auto secondClients = test.party({"dmitri", "elena", "fedor"});
        test.readyCheck(firstClients);
        const auto table = test.tableOf("anna");
        auto& stale = *firstClients[0];
        const auto secondSize = std::size(secondClients[0]->inbox);

        auto& anna = test.connect("anna");
        anna.authToken = stale.authToken;
        test.send(anna, makeAuthRequest(anna));

        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(std::size(server.shared.tables) == 2);
        REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(anna.session.tableId == table->id);
        REQUIRE(anna.session.id != stale.session.id);
        REQUIRE(stale.closeReason == "Another tab connected");
        // the game is replayed to the new connection
        const auto response = received<AuthResponse>(anna).front();
        REQUIRE(std::empty(response.error()));
        REQUIRE(response.stage() == GameStage::BIDDING);
        REQUIRE(toSet(response.players() | rv::transform(&PPlayer::player_id)) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(toSet(received<DealCards>(anna).front().cards()) == table->player(anna.id).hand);
        REQUIRE(rng::equal(received<TableOrder>(anna).front().player_id(), table->tableOrder));
        REQUIRE(std::size(secondClients[0]->inbox) == secondSize);

        // the table listens to the new connection only
        const auto& boris = *firstClients[1];
        const auto size = std::size(boris.inbox);
        test.send(stale, makeFrom<SpeechBubble>(anna.id));
        REQUIRE(std::size(boris.inbox) == size);
        test.send(anna, makeFrom<SpeechBubble>(anna.id));
        REQUIRE(std::size(boris.inbox) == size + 1);
    }

    SECTION("scoreboard games follow the requested scope")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-scoreboard-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        auto shutdown = ex::scope_guard{
            [&] noexcept { stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown())); }};
        auto& store = server.shared.store;
        server.shared.saveDelay = 1h;
        store.path = dir / "game.db";
        REQUIRE(storeGameData(store.path, data));

        const auto annaId = idOf("anna");
        // Season 1 ranked games flushed to disk before season 2 starts.
        store.gameId = 2;
        store.recordUserGame(annaId, makeUserGame(1, 120, 10, 4, 20, 35));
        store.recordUserGame(annaId, makeUserGame(2, 180, 12, 6, 30, -15));
        REQUIRE(store.startSeason(1000).has_value());
        // Season 2 ranked games (3 and 5) and practice game (4) flushed to disk.
        store.gameId = 5;
        store.recordUserGame(annaId, makeUserGame(3, 90, 8, 2, 10, 20));
        auto practice1 = makeUserGame(4, GameType::PRACTICE_GAME, 1001);
        practice1.set_mmr(14);
        store.recordPracticeUserGame(annaId, practice1);
        store.recordUserGame(annaId, makeUserGame(5, 75, 5, 1, 6, -9));
        REQUIRE(store.flush());

        // Unflushed pending changes: a third season-2 game (6), pending void of flushed game 5,
        // an unrecorded odds game ID (7), and a second pending practice game (8).
        store.gameId = 8;
        store.recordUserGame(annaId, makeUserGame(6, 60, 4, 0, 8, 12));
        REQUIRE(store.voidGame(5) == std::vector<PlayerId>{annaId});
        auto practice2 = makeUserGame(8, GameType::PRACTICE_GAME, 1002);
        practice2.set_mmr(-8);
        store.recordPracticeUserGame(annaId, practice2);

        auto& anna = test.auth("anna");
        TestServer::drain(anna);
        const auto requestScope = [&](const UserGamesScope scope) {
            anna.inbox.clear();
            auto req = makeFrom<UserGamesRequest>(anna.id);
            req.set_scope(scope);
            test.send(anna, req);
            const auto replies = received<UserGames>(anna);
            REQUIRE(std::size(replies) == 1);
            return replies.front();
        };

        const auto currentSeason = requestScope(UserGamesScope::USER_GAMES_CURRENT_SEASON);
        CHECK(currentSeason.scope() == UserGamesScope::USER_GAMES_CURRENT_SEASON);
        CHECK(rng::equal(currentSeason.games() | rv::transform(&UserGame::id), std::array{3, 6}));

        const auto allSeasons = requestScope(UserGamesScope::USER_GAMES_ALL_SEASONS);
        CHECK(allSeasons.scope() == UserGamesScope::USER_GAMES_ALL_SEASONS);
        CHECK(rng::equal(allSeasons.games() | rv::transform(&UserGame::id), std::array{1, 2, 3, 6}));

        const auto practice = requestScope(UserGamesScope::USER_GAMES_PRACTICE);
        CHECK(practice.scope() == UserGamesScope::USER_GAMES_PRACTICE);
        CHECK(rng::equal(practice.games() | rv::transform(&UserGame::id), std::array{4, 8}));
    }
}

TEST_CASE("unranked practice with two bots", "[practice]")
{
    auto test = TestServer{};
    auto& shared = test.server.shared;
    test.server.clockRules.turn = 1min;
    test.server.dealPause = 10ms;
    addUser(shared.store.data, "anna");
    addUser(shared.store.data, "boris");
    // a game with the odds shown (to a subscriber) isn't recorded
    const auto withOdds = GENERATE(false, true);
    if (withOdds) { subscribe(shared.store.data, {"anna"}); }
    // a practice game goes to the disk, for Prefbuff only
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-practice-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    shared.store.path = dir / "game.db";
    shared.saveDelay = 0ms;
    REQUIRE(storeGameData(shared.store.path, shared.store.data));
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    test.send(anna, makeFrom<StartPractice>(idOf("boris")));
    REQUIRE(table->kind == PartyKind::PARTY);
    test.run(shared.setMaintenance(true, {}, anna.id));
    test.send(anna, makeFrom<StartPractice>(anna.id));
    REQUIRE(received<PartyState>(anna).back().error() == UnderMaintenance);
    test.run(shared.setMaintenance(false, {}, anna.id));
    const auto started = shared.counters.gamesStarted.load();
    const auto deals = shared.counters.deals.load();

    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    REQUIRE(table->phase() == TablePhase::Game);
    const auto practice = received<PartyState>(anna).back();
    REQUIRE(practice.kind() == PartyKind::PRACTICE);
    REQUIRE(practice.players_size() == 3);
    REQUIRE(rng::count_if(practice.players(), &PPlayer::bot) == 2);
    REQUIRE_FALSE(shared.lobbies->findOpenMatch());
    REQUIRE(received<ReadyCheck>(anna).empty());
    REQUIRE(received<TurnClock>(anna).empty());
    REQUIRE(received<DecisionOdds>(anna).empty() != withOdds);

    auto partyMessage = makeFrom<PartyMessage>(anna.id);
    partyMessage.set_table_id(table->id);
    partyMessage.set_text("practice");
    test.send(anna, partyMessage);
    auto partyReceipt = makeFrom<PartyReceipt>(anna.id);
    partyReceipt.set_table_id(table->id);
    partyReceipt.set_message_id(received<PartyMessage>(anna).back().message_id());
    partyReceipt.set_read(true);
    test.send(anna, partyReceipt); // the author and bots are not recipients
    CHECK(received<PartyReceipt>(anna).empty());
    auto partyTyping = makeFrom<PartyTyping>(anna.id);
    partyTyping.set_table_id(table->id);
    partyTyping.set_active(true);
    test.send(anna, partyTyping);
    CHECK(received<PartyTyping>(anna).empty());

    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    REQUIRE(table->isPaused());
    const auto turnBeforePause = PlayerId{table->whoseTurnId()};
    test.send(anna, makeBidding(anna.id, PREF_PASS));
    REQUIRE(table->whoseTurnId() == turnBeforePause);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    test.send(anna, pause);
    settle();
    REQUIRE_FALSE(table->isPaused());

    const auto targetDeal = table->dealId + 3;
    auto humanCardsPlayed = 0;
    for (auto action = 0; action < 120 and table->dealId < targetDeal; ++action) {
        if (table->practiceOffer) {
            auto response = makeFrom<MakeOffer>(anna.id);
            response.set_offer(Offer::OFFER_DECLINED);
            response.set_proposal_id(table->practiceOffer->request.proposal_id());
            test.send(anna, response);
            settle();
            continue;
        }
        const auto turn = PlayerId{table->whoseTurnId()};
        const auto phase = table->stage;
        using enum GameStage;
        if (phase != PLAYING) { REQUIRE(turn == anna.id); }
        switch (phase) {
        case BIDDING: {
            // A forged decision for a computer seat must not advance this turn.
            test.send(anna, makeBidding("bot-1", PREF_PASS));
            REQUIRE(table->whoseTurnId() == anna.id);
            const auto refused = received<GamePauseState>(anna).back();
            REQUIRE(refused.pause_id() == 0);
            REQUIRE(refused.blocked_method() == "Bidding");
            test.send(anna, makeBidding(anna.id, PREF_PASS));
            break;
        }
        case WHISTING: {
            auto move = makeFrom<Whisting>(anna.id);
            move.set_choice(PREF_WHIST);
            test.send(anna, move);
            break;
        }
        case HOW_TO_PLAY: {
            auto move = makeFrom<HowToPlay>(anna.id);
            move.set_choice("Closed");
            test.send(anna, move);
            break;
        }
        case PLAYING: {
            const auto& hand = table->player(turn).hand;
            REQUIRE_FALSE(hand.empty());
            const auto lead = not table->talon.current.empty() ? cardSuit(table->talon.current)
                : not table->trick.empty()                     ? cardSuit(table->trick.front().name)
                                                               : std::string{};
            const auto suitCard = [&](std::string_view suit) {
                return rng::find_if(hand, [&](const auto& c) { return cardSuit(c) == suit; });
            };
            const auto follow = lead.empty() ? hand.end() : suitCard(lead);
            const auto trump = lead.empty() ? hand.end() : suitCard(table->trump);
            const auto card = follow != hand.end() ? *follow : trump != hand.end() ? *trump : *hand.begin();
            if (humanCardsPlayed == 0) {
                test.send(anna, makePlayCard(turn, "not-a-card"));
                REQUIRE(table->whoseTurnId() == turn);
                REQUIRE(received<GamePauseState>(anna).back().blocked_method() == "PlayCard");
            }
            test.send(anna, makePlayCard(turn, card));
            ++humanCardsPlayed;
            break;
        }
        case UNKNOWN:
        case TALON_PICKING:
        case WITHOUT_TALON:
        case GameStage_INT_MIN_SENTINEL_DO_NOT_USE_:
        case GameStage_INT_MAX_SENTINEL_DO_NOT_USE_: FAIL("Unexpected practice turn");
        }
        settle();
    }
    REQUIRE(table->dealId == targetDeal);
    // a bot that surely takes the rest of an all-pass deal concedes it, so not every deal is played to its end
    REQUIRE(humanCardsPlayed >= 10);
    const auto finished = received<DealFinished>(anna);
    REQUIRE(finished.size() == 3);
    REQUIRE(finished.front().score_sheet_size() == 3);
    REQUIRE(finished.front().last_deal_score_sheet_size() == 3);
    for (const auto& [id, score] : finished.front().score_sheet()) {
        const auto& last = finished.front().last_deal_score_sheet().at(id);
        CHECK(rng::equal(score.dump().values(), last.dump().values()));
        CHECK(rng::equal(score.pool().values(), last.pool().values()));
        REQUIRE(score.whists_size() == last.whists_size());
        for (const auto& [target, whists] : score.whists()) {
            CHECK(rng::equal(whists.values(), last.whists().at(target).values()));
        }
    }
    REQUIRE(finished.front().last_deal_mmr().empty());
    REQUIRE(shared.counters.gamesStarted == started);
    REQUIRE(shared.counters.deals == deals);
    REQUIRE(shared.store.currentSeasonGames(anna.id).games().empty());
    if (withOdds) {
        // it takes a game ID, and nothing goes to the disk
        const auto practiceGameId = table->gameId;
        REQUIRE(practiceGameId > 0);
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), shared.saves.on_empty()));
        const auto stored = loadGameData(shared.store.path);
        CHECK(std::empty(userByPlayerId(std::as_const(stored), anna.id)->get().games()));
        CHECK_FALSE(loadGame(shared.store.path, practiceGameId));
    } else {
        // the game is stored as a practice game of the human, with its deals (and the bots in them), and counts for
        // no season: the server doesn't keep it, and doesn't read it back
        const auto practiceGameId = table->gameId;
        REQUIRE(practiceGameId > 0);
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), shared.saves.on_empty()));
        const auto stored = loadGameData(shared.store.path);
        const auto& games = userByPlayerId(std::as_const(stored), anna.id)->get().games();
        REQUIRE(std::size(games) == 1);
        const auto& game = games.Get(0);
        CHECK(game.id() == practiceGameId);
        CHECK(game.game_type() == GameType::PRACTICE_GAME);
        CHECK(game.timestamp() > 0);
        CHECK(std::empty(userByPlayerId(std::as_const(stored), idOf("boris"))->get().games()));
        const auto storedGame = loadGame(shared.store.path, practiceGameId);
        REQUIRE(storedGame);
        REQUIRE(std::ssize(storedGame->deals()) == std::ssize(finished));
        auto mmr = 0;
        auto pool = 0;
        for (const auto& deal : storedGame->deals()) {
            CHECK(toSet(deal.hands() | rv::keys) == std::set<PlayerId>{anna.id, "bot-1", "bot-2"});
            CHECK(toSet(deal.scores() | rv::keys) == std::set<PlayerId>{anna.id, "bot-1", "bot-2"});
            mmr += deal.scores().at(anna.id).mmr();
            pool += deal.scores().at(anna.id).pool();
        }
        CHECK(game.mmr() == mmr);
        CHECK(game.pool() == pool);
        CHECK(seasonMmr(stored, anna.id, FirstSeasonId) == 0);
        CHECK(std::empty(seasonStandings(stored, FirstSeasonId)));
        auto message = Message{};
        REQUIRE(message.ParseFromString(makeUserGames(stored, anna.id)));
        const auto shown = makeMethod<UserGames>(message);
        REQUIRE(shown);
        CHECK(shown->games().empty());
        auto reloaded = GameStore{shared.store.path};
        CHECK(std::empty(userByPlayerId(std::as_const(reloaded), anna.id)->get().games()));
        CHECK(reloaded.currentSeasonGames(anna.id).games().empty());
        CHECK(reloaded.nextGameId() > practiceGameId);
    }

    auto& reconnected = test.auth("anna");
    settle();
    // the score so far comes back with the table: a practice client clears it when it reconnects
    const auto scores = received<ScoreSheetState>(reconnected);
    REQUIRE(scores.size() == 1);
    CHECK(scores.back().score_sheet_size() == 3);
    CHECK(scores.back().last_deal_score_sheet_size() == 3);
    CHECK(scores.back().last_deal_mmr().empty());
    const auto snapshot = received<AuthResponse>(reconnected).back();
    REQUIRE(snapshot.kind() == PartyKind::PRACTICE);
    REQUIRE(rng::count_if(snapshot.players(), &PPlayer::bot) == 2);
    REQUIRE(received<TurnClock>(reconnected).empty());
    REQUIRE_FALSE(received<DealCards>(reconnected).empty());
    test.leaveParty(reconnected);
    settle();
    REQUIRE(table->phase() == TablePhase::Lobby);
    REQUIRE(table->players.size() == 1);
    REQUIRE(received<PartyState>(reconnected).back().kind() == PartyKind::PARTY);
    test.send(reconnected, makeFrom<StartPractice>(reconnected.id));
    settle();
    REQUIRE(table->gameId > 0);
    REQUIRE(table->phase() == TablePhase::Game);
    test.leaveParty(reconnected);
    settle();
    test.findMatch(reconnected);
    REQUIRE(table->kind == PartyKind::MATCH);
}

namespace {
// The proposals of a turn are counted per player: a test that sets a position up again starts the turn afresh
auto clearOfferedThisTurn(Table& table) -> void
{
    for (auto& player : table.players | rv::values) { player.offeredThisTurn = false; }
}

// How many proposals the server has refused to this client: it tells the sender only, as a pause refuses a move
[[nodiscard]] auto refusedOffers(const Client& client) -> std::size_t
{
    return static_cast<std::size_t>(rng::count_if(received<GamePauseState>(client), [](const GamePauseState& state) {
        return state.blocked_method() == "MakeOffer";
    }));
}

// The latest proposal that the client was told of (the answers after it are not)
[[nodiscard]] auto lastOfferRequest(const Client& client) -> MakeOffer
{
    const auto offers = received<MakeOffer>(client);
    for (auto it = offers.rbegin(); it != offers.rend(); ++it) {
        if (it->offer() == Offer::OFFER_REQUESTED) { return *it; }
    }
    FAIL("no proposal was told to " << client.name);
    return {};
}

// The turn goes to the player, as if the cards had gone round to them
auto giveTurn(TestServer& test, Table& table, const PlayerId& id) -> void
{
    test.run(stdx::starts_on(table.sch, [&]() -> task<> {
        table.whoseTurnPlayerId = id;
        co_return;
    }()));
}

// The player plays the first card they may
auto playLegalCard(TestServer& test, Client& client, Table& table, const PlayerId& id) -> void
{
    const auto lead = table.trick.empty() ? std::string{} : cardSuit(table.trick.front().name);
    const auto legal = bot::legalCards(table.player(id).hand | rng::to_vector, lead, table.trump);
    REQUIRE_FALSE(legal.empty());
    test.send(client, makePlayCard(id, legal.front()));
}

// Three friends at a table, who play the card play of a deal: `fh` is the forehand, `p1` follows them
struct ThreeFriends {
    TablePtr table;
    Client* anna{};
    Client* boris{};
    Client* clara{};
    PlayerId fh;
    PlayerId p1;
    PlayerId p2;

    [[nodiscard]] auto byId(const PlayerId& id) const -> Client&
    {
        for (auto* client : {anna, boris, clara}) {
            if (client->id == id) { return *client; }
        }
        FAIL("unknown player id " << id);
        return *anna;
    }
};

[[nodiscard]] auto seatThreeFriends(TestServer& test) -> ThreeFriends
{
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.join(anna, boris);
    test.join(anna, clara);
    const auto table = test.tableOf("anna");
    test.readyCheck({&anna, &boris, &clara});
    const auto& order = table->tableOrder;
    REQUIRE(order.size() == 3);
    const auto fh = table->forehandId;
    const auto fhIndex = static_cast<std::size_t>(rng::find(order, fh) - order.begin());
    return {table, &anna, &boris, &clara, fh, order[(fhIndex + 1) % 3], order[(fhIndex + 2) % 3]};
}

// The forehand takes the contract, discarding two cards; the others whist as `whistsOf` says: whisting choices of `p1`
// and `p2`, then the choice of how to play, if `p1` whists alone
auto startPlay(
    TestServer& test,
    const ThreeFriends& t,
    const std::string& bid,
    const std::string& p1Choice,
    const std::string& p2Choice) -> void
{
    test.send(t.byId(t.fh), makeBidding(t.fh, bid));
    test.send(t.byId(t.p1), makeBidding(t.p1, PREF_PASS));
    test.send(t.byId(t.p2), makeBidding(t.p2, PREF_PASS));
    auto it = t.table->player(t.fh).hand.begin();
    const auto c0 = *it++;
    const auto c1 = *it++;
    auto discard = makeFrom<DiscardTalon>(t.fh);
    discard.add_cards(c0);
    discard.add_cards(c1);
    discard.set_bid(bid);
    test.send(t.byId(t.fh), discard);
    auto w1 = makeFrom<Whisting>(t.p1);
    w1.set_choice(p1Choice);
    test.send(t.byId(t.p1), w1);
    auto w2 = makeFrom<Whisting>(t.p2);
    w2.set_choice(p2Choice);
    test.send(t.byId(t.p2), w2);
}

// 7♠, which the second whists openly and the third passes
auto startOpenWhist(TestServer& test, const ThreeFriends& t) -> void
{
    startPlay(test, t, "7♠", PREF_WHIST, PREF_PASS);
    auto howToPlay = makeFrom<HowToPlay>(t.p1);
    howToPlay.set_choice(PREF_OPENLY);
    test.send(t.byId(t.p1), howToPlay);
    REQUIRE(t.table->stage == GameStage::PLAYING);
}
} // namespace

TEST_CASE("practice all-pass concession", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());

    // Fix the auction's outcome on the table strand rather than depend on the bots' bids.
    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->whoseTurnPlayerId = anna.id;
        table->passGame.update();
        for (auto& player : table->players | rv::values) {
            player.bid = PREF_PASS;
            player.tricksTaken = player.id == anna.id ? 1 : 0;
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));
    const auto deal = table->dealId;
    auto offer = makeFrom<MakeOffer>(anna.id);
    offer.set_offer(Offer::OFFER_REQUESTED);

    // Neither an offer naming a bot nor one made while paused may finish the deal.
    const auto bot = rng::find_if(table->players | rv::values, [&](const auto& p) { return p.id != anna.id; })->id;
    auto forged = makeFrom<MakeOffer>(bot);
    forged.set_offer(Offer::OFFER_REQUESTED);
    test.send(anna, forged);
    REQUIRE(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
    REQUIRE(table->dealId == deal);
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    REQUIRE(table->isPaused());
    test.send(anna, offer);
    REQUIRE(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
    REQUIRE(table->dealId == deal);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    test.send(anna, pause);
    REQUIRE_FALSE(table->isPaused());

    const auto before = anna.inbox.size();
    test.send(anna, offer);
    test.run(test.server.deals.on_empty());
    REQUIRE(table->dealId == deal + 1);
    auto offerAt = anna.inbox.size();
    auto stateAt = anna.inbox.size();
    auto finishedAt = anna.inbox.size();
    for (auto i = before; i < anna.inbox.size(); ++i) {
        if (anna.inbox[i].method() == "MakeOffer" and offerAt == anna.inbox.size()) { offerAt = i; }
        if (anna.inbox[i].method() == "GameState" and stateAt == anna.inbox.size()) { stateAt = i; }
        if (anna.inbox[i].method() == "DealFinished" and finishedAt == anna.inbox.size()) { finishedAt = i; }
    }
    REQUIRE(offerAt < stateAt);
    REQUIRE(stateAt < finishedAt);
    REQUIRE(finishedAt < anna.inbox.size());
    const auto echoed = received<MakeOffer>(anna).back();
    REQUIRE(echoed.player_id() == anna.id);
    REQUIRE(echoed.offer() == Offer::OFFER_REQUESTED);
    const auto states = received<GameState>(anna);
    REQUIRE_FALSE(states.empty());
    const auto& state = states.back();
    const auto taken = rng::find_if(state.taken_tricks(), [&](const auto& t) { return t.player_id() == anna.id; });
    REQUIRE(taken != state.taken_tricks().end());
    REQUIRE(taken->taken() == 10);
}

TEST_CASE("practice last-trick contract offers", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());

    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    const auto prepare = [&](const PlayerId turn) -> task<> {
        table->stage = GameStage::PLAYING;
        table->whoseTurnPlayerId = turn;
        table->passGame.clear();
        table->trump.clear();
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"7_of_spades", "8_of_spades"};
        table->isDeclarerFirstMiserTurn = false;
        auto& declarer = table->player(anna.id);
        declarer.bid = PREF_TEN;
        declarer.hand = {"queen_of_spades"};
        declarer.tricksTaken = 0;
        auto& ace = table->player(bots[0]);
        ace.bid = PREF_PASS;
        ace.whistingChoice = PREF_WHIST;
        ace.hand = {"ace_of_spades"};
        ace.tricksTaken = 5;
        auto& king = table->player(bots[1]);
        king.bid = PREF_PASS;
        king.whistingChoice = PREF_WHIST;
        king.hand = {"king_of_spades"};
        king.tricksTaken = 4;

        // The other 27 cards have been played. Both exposed defenders see each
        // other's last card; even if the declarer's unknown card is either
        // discarded low spade, the ace wins.
        auto past = std::vector<CardName>{"9_of_spades", "10_of_spades", "jack_of_spades"};
        for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS}) {
            for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                past.push_back(fmt::format("{}_of_{}", rank, suit));
            }
        }
        for (auto trick = 0uz; trick < 9; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) {
                entry.plays.push_back({table->tableOrder[seat], past[(trick * 3) + seat]});
            }
            entry.winnerPlayerId = bots[trick < 5 ? 0 : 1];
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare(anna.id)));
    const auto deal = table->dealId;
    auto offer = makeFrom<MakeOffer>(anna.id);
    offer.set_offer(Offer::OFFER_REQUESTED);

    SECTION("wrong declarer offer is countered and a second initial offer on the same turn is rejected")
    {
        offer.set_tricks(1); // incorrectly claims the declarer takes the last trick
        const auto beforeWrong = received<MakeOffer>(anna).size();
        test.send(anna, offer);
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() == beforeWrong + 3);
        CHECK(offers[beforeWrong].player_id() == anna.id);
        CHECK(offers[beforeWrong].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[beforeWrong + 1].offer() == Offer::OFFER_COUNTERED);
        CHECK(offers[beforeWrong + 1].tricks() == 0);
        CHECK(offers.back().offer() == Offer::OFFER_ACCEPTED);
        REQUIRE(table->practiceOffer);
        REQUIRE(table->dealId == deal);
        REQUIRE(received<DealFinished>(anna).empty());

        auto decline = makeFrom<MakeOffer>(anna.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_proposal_id(table->practiceOffer->request.proposal_id());
        test.send(anna, decline);
        REQUIRE_FALSE(table->practiceOffer);
        offer.set_tricks(0);
        const auto offersBeforeRepeat = received<MakeOffer>(anna).size();
        const auto refusals = received<GamePauseState>(anna).size();
        test.send(anna, offer);
        REQUIRE(received<MakeOffer>(anna).size() == offersBeforeRepeat);
        REQUIRE(received<GamePauseState>(anna).size() == refusals + 1);
        REQUIRE(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
        REQUIRE(table->dealId == deal);
        REQUIRE(received<DealFinished>(anna).empty());
    }

    SECTION("correct declarer offer settles the deal")
    {
        offer.set_tricks(0);
        const auto before = anna.inbox.size();
        const auto beforeCorrect = received<MakeOffer>(anna).size();
        test.send(anna, offer);
        test.run(test.server.deals.on_empty());
        const auto accepted = received<MakeOffer>(anna);
        REQUIRE(accepted.size() == beforeCorrect + 3);
        REQUIRE(accepted[beforeCorrect].player_id() == anna.id);
        REQUIRE(accepted[beforeCorrect].offer() == Offer::OFFER_REQUESTED);
        REQUIRE(accepted[beforeCorrect + 1].offer() == Offer::OFFER_ACCEPTED);
        REQUIRE(accepted[beforeCorrect + 2].offer() == Offer::OFFER_ACCEPTED);
        REQUIRE(accepted[beforeCorrect + 1].player_id() != accepted[beforeCorrect + 2].player_id());
        auto stateAt = anna.inbox.size();
        auto finishedAt = anna.inbox.size();
        for (auto i = before; i < anna.inbox.size(); ++i) {
            if (anna.inbox[i].method() == "GameState" and stateAt == anna.inbox.size()) { stateAt = i; }
            if (anna.inbox[i].method() == "DealFinished" and finishedAt == anna.inbox.size()) { finishedAt = i; }
        }
        REQUIRE(stateAt < finishedAt);
        REQUIRE(finishedAt < anna.inbox.size());
        const auto states = received<GameState>(anna);
        REQUIRE_FALSE(states.empty());
        const auto& state = states.back();
        const auto winner = rng::find_if(state.taken_tricks(), [&](const auto& t) { return t.player_id() == bots[0]; });
        REQUIRE(winner != state.taken_tricks().end());
        REQUIRE(winner->taken() == 6);
        REQUIRE(table->dealId == deal + 1);
    }

    // Resume on a defender's turn to exercise a bot proposal. A new connection gets that same pending offer.
    test.run(stdx::starts_on(table->sch, prepare(bots[0])));
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    const auto beforeBotOffer = anna.inbox.size();
    test.send(anna, pause);
    test.run(test.server.deals.on_empty());
    REQUIRE(table->practiceOffer);
    // the other defending bot answers it at once, the declaring human is the one who is waited for
    CHECK(lastOfferRequest(anna).player_id() == bots[0]);
    CHECK(lastOfferRequest(anna).tricks() == 0);
    CHECK(table->practiceOffer->waiting == std::vector<Player::Id>{anna.id});
    auto revealAt = anna.inbox.size();
    auto offerAt = anna.inbox.size();
    for (auto i = beforeBotOffer; i < anna.inbox.size(); ++i) {
        if (anna.inbox[i].method() == "DealCards" and revealAt == anna.inbox.size()) { revealAt = i; }
        if (anna.inbox[i].method() == "MakeOffer" and offerAt == anna.inbox.size()) { offerAt = i; }
    }
    REQUIRE(revealAt < offerAt);
    REQUIRE(received<DealCards>(anna).back().player_id() == bots[0]);
    REQUIRE(received<DealCards>(anna).back().cards(0) == "ace_of_spades");
    auto& reconnected = test.auth("anna");
    test.run(test.server.deals.on_empty());
    REQUIRE(table->practiceOffer);
    // the request and the answers that were given are told again
    CHECK(lastOfferRequest(reconnected).player_id() == bots[0]);
    CHECK(received<MakeOffer>(reconnected).back().player_id() == bots[1]);
    CHECK(received<MakeOffer>(reconnected).back().offer() == Offer::OFFER_ACCEPTED);
    const auto reconnectCards = received<DealCards>(reconnected);
    CHECK(rng::any_of(reconnectCards, [&](const DealCards& cards) {
        return cards.player_id() == bots[0] and cards.cards_size() == 1 and cards.cards(0) == "ace_of_spades";
    }));
    SECTION("regular decline plays a card")
    {
        auto decline = makeFrom<MakeOffer>(reconnected.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(reconnected, decline);
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->defenderOffersBlocked);
        CHECK_FALSE(received<PlayCard>(reconnected).empty());
        // the bot who proposed played its card; the other defender has its own turn to propose in, on which it does
        if (table->practiceOffer) { CHECK(table->practiceOffer->request.player_id() == bots[1]); }
        const auto answers = received<MakeOffer>(reconnected);
        CHECK(rng::any_of(answers, [](const MakeOffer& answer) { return answer.offer() == Offer::OFFER_DECLINED; }));
    }

    SECTION("declaring human can decline defender offers for the deal")
    {
        auto invalidAccept = makeFrom<MakeOffer>(reconnected.id);
        invalidAccept.set_offer(Offer::OFFER_ACCEPTED);
        invalidAccept.set_decline_for_deal(true);
        test.send(reconnected, invalidAccept);
        REQUIRE(table->practiceOffer);
        CHECK_FALSE(table->defenderOffersBlocked);

        const auto currentDeal = table->dealId;
        auto decline = makeFrom<MakeOffer>(reconnected.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_decline_for_deal(true);
        test.send(reconnected, decline);
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(table->practiceOffer);
        REQUIRE(table->defenderOffersBlocked);
        CHECK_FALSE(table->declarerOffersBlocked);
        CHECK(received<MakeOffer>(reconnected).back().offer() == Offer::OFFER_DECLINED);
        CHECK(received<MakeOffer>(reconnected).back().decline_for_deal());

        auto& reconnectedAgain = test.auth("anna");
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(received<GameState>(reconnectedAgain).empty());
        CHECK(received<GameState>(reconnectedAgain).back().defender_offers_blocked());
        CHECK_FALSE(received<GameState>(reconnectedAgain).back().declarer_offers_blocked());

        // Even without the once-a-turn guard, defenderOffersBlocked keeps the defending bot from offering.
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepare(bots[0]);
            clearOfferedThisTurn(*table);
            table->defenderOffersBlocked = true;
        }()));
        auto repause = GamePauseRequest{};
        repause.set_pause(true);
        test.send(reconnectedAgain, repause);
        repause.set_pause(false);
        repause.set_pause_id(table->pause.id);
        const auto offersBeforeResume = received<MakeOffer>(reconnectedAgain).size();
        const auto playsBeforeResume = received<PlayCard>(reconnectedAgain).size();
        test.send(reconnectedAgain, repause);
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->practiceOffer);
        CHECK(received<MakeOffer>(reconnectedAgain).size() == offersBeforeResume);
        CHECK(received<PlayCard>(reconnectedAgain).size() > playsBeforeResume);

        for (auto step = 0; step < 3 and table->dealId == currentDeal; ++step) {
            if (table->stage == GameStage::PLAYING and table->whoseTurnId() == anna.id) {
                test.send(reconnectedAgain, makePlayCard(anna.id, *table->player(anna.id).hand.begin()));
                test.run(test.server.deals.on_empty());
            }
        }
        REQUIRE(table->dealId == currentDeal + 1);
        CHECK_FALSE(table->defenderOffersBlocked);
    }
}

TEST_CASE("practice bot declarer offers a proved two-trick split", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(humanId));
    test.run(test.server.deals.on_empty());

    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != humanId) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    const auto declarerId = bots[0];
    const auto passiveId = bots[1];
    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->whoseTurnPlayerId = declarerId;
        table->passGame.clear();
        table->trump = PREF_SPADES;
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"7_of_diamonds", "8_of_diamonds"};
        table->isDeclarerFirstMiserTurn = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();

        auto& declarer = table->player(declarerId);
        declarer.bid = PREF_SEVEN PREF_SPADE;
        declarer.whistingChoice.clear();
        declarer.howToPlayChoice.clear();
        declarer.hand = {"ace_of_spades", "king_of_spades"};
        declarer.tricksTaken = 5;
        auto& human = table->player(humanId);
        human.bid = PREF_PASS;
        human.whistingChoice = PREF_WHIST;
        human.howToPlayChoice = PREF_OPENLY;
        human.hand = {"queen_of_spades", "jack_of_spades"};
        human.tricksTaken = 2;
        auto& passive = table->player(passiveId);
        passive.bid = PREF_PASS;
        passive.whistingChoice = PREF_PASS;
        passive.howToPlayChoice.clear();
        passive.hand = {"10_of_spades", "9_of_spades"};
        passive.tricksTaken = 1;

        auto past = std::vector<CardName>{"7_of_spades", "8_of_spades"};
        for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS}) {
            for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                if (std::string_view{suit} == PREF_DIAMONDS
                    and (std::string_view{rank} == "7" or std::string_view{rank} == "8")) {
                    continue;
                }
                past.push_back(fmt::format("{}_of_{}", rank, suit));
            }
        }
        for (auto trick = 0uz; trick < 8; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) {
                entry.plays.push_back({table->tableOrder[seat], past[(trick * 3) + seat]});
            }
            entry.winnerPlayerId = trick < 5 ? declarerId : trick < 7 ? humanId : passiveId;
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    const auto before = anna.inbox.size();
    test.send(anna, pause);
    test.run(test.server.deals.on_empty());

    REQUIRE(table->practiceOffer);
    REQUIRE(table->practiceOffer->request.player_id() == declarerId);
    REQUIRE(table->practiceOffer->request.tricks() == 2);
    REQUIRE(table->practiceRevealedPlayer == declarerId);
    auto revealAt = anna.inbox.size();
    auto offerAt = anna.inbox.size();
    for (auto i = before; i < anna.inbox.size(); ++i) {
        if (anna.inbox[i].method() == "DealCards" and revealAt == anna.inbox.size()) { revealAt = i; }
        if (anna.inbox[i].method() == "MakeOffer" and offerAt == anna.inbox.size()) { offerAt = i; }
    }
    REQUIRE(revealAt < offerAt);
    const auto reveal = received<DealCards>(anna).back();
    REQUIRE(reveal.player_id() == declarerId);
    REQUIRE(reveal.cards_size() == 2);

    SECTION("accept settles the exact distribution")
    {
        const auto deal = table->dealId;
        auto accept = makeFrom<MakeOffer>(humanId);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, accept);
        test.run(test.server.deals.on_empty());
        const auto states = received<GameState>(anna);
        REQUIRE_FALSE(states.empty());
        const auto taken = [&](const PlayerId& id) {
            const auto& entries = states.back().taken_tricks();
            const auto it = rng::find_if(entries, [&](const auto& entry) { return entry.player_id() == id; });
            REQUIRE(it != entries.end());
            return it->taken();
        };
        CHECK(taken(declarerId) == 7);
        CHECK(taken(humanId) == 2);
        CHECK(taken(passiveId) == 1);
        CHECK(table->dealId == deal + 1);
    }
    SECTION("decline leaves the declarer's remaining hand open on reconnect")
    {
        auto decline = makeFrom<MakeOffer>(humanId);
        decline.set_offer(Offer::OFFER_DECLINED);
        const auto offersBefore = received<MakeOffer>(anna).size();
        test.send(anna, decline);
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(table->practiceOffer);
        // The bot has proposed in this turn: it plays its card, a second proposal waits for its next turn.
        const auto offersAfter = received<MakeOffer>(anna);
        REQUIRE(offersAfter.size() == offersBefore + 1);
        CHECK(offersAfter.back().offer() == Offer::OFFER_DECLINED);
        CHECK(table->player(declarerId).hand.size() == 1);
        CHECK_FALSE(table->player(declarerId).offeredThisTurn);
        REQUIRE(table->practiceRevealedPlayer == declarerId);
        const auto remaining = table->player(declarerId).hand | rng::to_vector;
        REQUIRE_FALSE(remaining.empty());
        auto& reconnected = test.auth("anna");
        test.run(test.server.deals.on_empty());
        const auto cards = received<DealCards>(reconnected);
        const auto found = rng::find_if(cards, [&](const DealCards& hand) {
            return hand.player_id() == declarerId
                and std::size_t(hand.cards_size()) == remaining.size()
                and rng::all_of(remaining, [&](const auto& card) { return rng::contains(hand.cards(), card); });
        });
        CHECK(found != cards.end());
        CHECK_FALSE(table->practiceOffer);
    }
    SECTION("a declined bot proposes once in a turn and again in its next")
    {
        auto decline = makeFrom<MakeOffer>(humanId);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(anna, decline);
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->practiceOffer);
        // it played its ace instead of proposing a second time, and its proposals are counted from the next turn
        CHECK(table->player(declarerId).hand.size() == 1);
        CHECK_FALSE(table->player(declarerId).offeredThisTurn);
        // the others play, the declarer wins the trick and leads: that is its next turn
        for (auto step = 0; step < 4 and not table->practiceOffer; ++step) {
            const auto turn = PlayerId{table->whoseTurnId()};
            REQUIRE(turn != declarerId);
            test.send(anna, makePlayCard(turn, *table->player(turn).hand.begin()));
            test.run(test.server.deals.on_empty());
        }
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == declarerId);
        CHECK(table->practiceOffer->request.tricks() == 1);
        CHECK(table->player(declarerId).offeredThisTurn);
        // and not again in it: the human who declines sees the bot play
        const auto hand = table->player(declarerId).hand.size();
        test.send(anna, decline);
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->practiceOffer);
        CHECK(table->player(declarerId).hand.size() == hand - 1);
    }
}

// The user's rule: a bot offers only when it can't take more, however the cards it can't see lie and whoever helps it
TEST_CASE("practice bot doesn't offer what it could better", "[practice]")
{
    auto test = TestServer{};
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(humanId));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    const auto declarerId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    const auto passiveId
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != humanId and id != declarerId; });
    // Eight spades and two low diamonds against the four top diamonds, played open: the declarer surely takes eight,
    // and ten if the defenders discard their diamonds on the spades. It plays on.
    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::HOW_TO_PLAY;
        table->tableOrder = {humanId, declarerId, passiveId};
        table->whoseTurnPlayerId = humanId;
        table->forehandId = declarerId;
        table->passGame.clear();
        table->trump = PREF_SPADES;
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"9_of_diamonds", "10_of_diamonds"};
        table->isDeclarerFirstMiserTurn = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();
        auto& declarer = table->player(declarerId);
        declarer.bid = PREF_SEVEN PREF_SPADE;
        declarer.whistingChoice.clear();
        declarer.howToPlayChoice.clear();
        declarer.hand = {"7_of_diamonds", "8_of_diamonds"};
        declarer.tricksTaken = 0;
        auto& human = table->player(humanId);
        human.bid = PREF_PASS;
        human.whistingChoice = PREF_WHIST;
        human.howToPlayChoice.clear();
        human.hand = {"ace_of_diamonds", "king_of_diamonds"};
        human.tricksTaken = 0;
        auto& passive = table->player(passiveId);
        passive.bid = PREF_PASS;
        passive.whistingChoice = PREF_PASS;
        passive.howToPlayChoice.clear();
        passive.hand = {"queen_of_diamonds", "jack_of_diamonds"};
        passive.tricksTaken = 0;
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            declarer.hand.insert(fmt::format("{}_of_spades", rank));
            human.hand.insert(fmt::format("{}_of_clubs", rank));
            passive.hand.insert(fmt::format("{}_of_hearts", rank));
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));
    const auto offers = received<MakeOffer>(anna).size();
    auto howToPlay = makeFrom<HowToPlay>(humanId);
    howToPlay.set_choice(PREF_OPENLY);
    test.send(anna, howToPlay);
    test.run(test.server.deals.on_empty());
    CHECK_FALSE(table->practiceOffer);
    CHECK(received<MakeOffer>(anna).size() == offers);
    CHECK(table->trick.size() == 1); // the declarer led
}

TEST_CASE("practice bots settle an open deal that only they play at once", "[practice][offer]")
{
    auto test = TestServer{};
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(humanId));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    const auto declarerId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    const auto whisterId
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != humanId and id != declarerId; });
    // The deal of "practice bot doesn't offer what it could better", with the human passing and the other bot
    // whisting openly: the declarer takes eight against the best defence and ten against the worst. The human only
    // watches, so the bots agree on eight before a card is played.
    const auto dealId = table->dealId;
    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->tableOrder = {humanId, declarerId, whisterId};
        table->whoseTurnPlayerId = declarerId;
        table->forehandId = declarerId;
        table->passGame.clear();
        table->trump = PREF_SPADES;
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"9_of_diamonds", "10_of_diamonds"};
        table->isDeclarerFirstMiserTurn = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();
        auto& declarer = table->player(declarerId);
        declarer.bid = PREF_SEVEN PREF_SPADE;
        declarer.whistingChoice.clear();
        declarer.howToPlayChoice.clear();
        declarer.hand = {"7_of_diamonds", "8_of_diamonds"};
        declarer.tricksTaken = 0;
        auto& whister = table->player(whisterId);
        whister.bid = PREF_PASS;
        whister.whistingChoice = PREF_WHIST;
        whister.howToPlayChoice = PREF_OPENLY;
        whister.hand = {"ace_of_diamonds", "king_of_diamonds"};
        whister.tricksTaken = 0;
        auto& human = table->player(humanId);
        human.bid = PREF_PASS;
        human.whistingChoice = PREF_PASS;
        human.howToPlayChoice.clear();
        human.hand = {"queen_of_diamonds", "jack_of_diamonds"};
        human.tricksTaken = 0;
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            declarer.hand.insert(fmt::format("{}_of_spades", rank));
            whister.hand.insert(fmt::format("{}_of_clubs", rank));
            human.hand.insert(fmt::format("{}_of_hearts", rank));
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));
    const auto before = received<MakeOffer>(anna).size();
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    test.send(anna, pause);
    test.run(test.server.deals.on_empty());
    const auto offers = received<MakeOffer>(anna);
    REQUIRE(offers.size() >= before + 2);
    CHECK(offers[before].player_id() == declarerId);
    CHECK(offers[before].offer() == Offer::OFFER_REQUESTED);
    CHECK(offers[before].tricks() == 8);
    CHECK(offers[before + 1].player_id() == whisterId);
    CHECK(offers[before + 1].offer() == Offer::OFFER_ACCEPTED);
    CHECK_FALSE(table->practiceOffer);
    CHECK(table->dealId != dealId); // the deal is over, no card played
}

TEST_CASE("practice bot offers the exact open deal only on its turn", "[practice]")
{
    const auto withFriend = GENERATE(false, true);
    const auto botLeads = GENERATE(false, true);
    CAPTURE(withFriend, botLeads);
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    if (withFriend) {
        addUser(data, "boris");
        befriend(data, {"anna", "boris"});
    }
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    auto* friendClient = static_cast<Client*>(nullptr);
    if (withFriend) {
        friendClient = &test.auth("boris");
        test.join(anna, *friendClient);
        test.send(anna, makeFrom<AddBot>(humanId));
        test.send(anna, makeReadyCheck(humanId, ReadyCheckState::REQUESTED));
        test.send(*friendClient, makeReadyCheck(friendClient->id, ReadyCheckState::ACCEPTED));
    } else {
        test.send(anna, makeFrom<StartPractice>(humanId));
    }
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    REQUIRE(table->tableOrder.size() == 3);
    const auto bot = rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    REQUIRE(bot != table->tableOrder.end());
    const auto declarerId = *bot;
    const auto passiveId
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != humanId and id != declarerId; });
    if (withFriend) { REQUIRE(passiveId == friendClient->id); }
    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::HOW_TO_PLAY;
        table->tableOrder = {humanId, declarerId, passiveId};
        table->whoseTurnPlayerId = humanId;
        table->forehandId = botLeads ? declarerId : humanId;
        table->passGame.clear();
        table->trump = PREF_SPADES;
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"7_of_diamonds", "8_of_diamonds"};
        table->isDeclarerFirstMiserTurn = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();

        auto& declarer = table->player(declarerId);
        declarer.bid = PREF_SEVEN PREF_SPADE;
        declarer.whistingChoice.clear();
        declarer.howToPlayChoice.clear();
        declarer.hand = {"ace_of_diamonds", "king_of_diamonds"};
        declarer.tricksTaken = 0;
        auto& human = table->player(humanId);
        human.bid = PREF_PASS;
        human.whistingChoice = PREF_WHIST;
        human.howToPlayChoice.clear();
        human.hand = {"queen_of_diamonds", "jack_of_diamonds"};
        human.tricksTaken = 0;
        auto& passive = table->player(passiveId);
        passive.bid = PREF_PASS;
        passive.whistingChoice = PREF_PASS;
        passive.howToPlayChoice.clear();
        passive.hand = {"10_of_diamonds", "9_of_diamonds"};
        passive.tricksTaken = 0;
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            declarer.hand.insert(fmt::format("{}_of_spades", rank));
            human.hand.insert(fmt::format("{}_of_clubs", rank));
            passive.hand.insert(fmt::format("{}_of_hearts", rank));
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));
    auto howToPlay = makeFrom<HowToPlay>(humanId);
    howToPlay.set_choice(PREF_OPENLY);
    test.send(anna, howToPlay);
    test.run(test.server.deals.on_empty());

    if (botLeads) {
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == declarerId);
        CHECK(table->practiceOffer->request.tricks() == 10);
        CHECK(table->trick.empty());
        CHECK(table->whoseTurnId() == declarerId);
        return;
    }
    REQUIRE_FALSE(table->practiceOffer);
    CHECK(table->whoseTurnId() == humanId);
    CHECK(table->trick.empty());
    const auto offersBeforeLead = received<MakeOffer>(anna).size();
    test.send(anna, makePlayCard(humanId, "queen_of_diamonds"));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->practiceOffer);
    CHECK(received<MakeOffer>(anna).size() == offersBeforeLead + 1);
    CHECK(table->practiceOffer->request.player_id() == declarerId);
    CHECK(table->practiceOffer->request.tricks() == 10);
    CHECK(table->trick.size() == 1);
    CHECK(table->trickHistory.empty());
    CHECK(table->whoseTurnId() == declarerId);
    CHECK(table->player(declarerId).hand.size() == 10);

    if (withFriend) {
        friendClient = &test.auth("boris");
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(*friendClient);
        REQUIRE_FALSE(offers.empty());
        CHECK(offers.back().player_id() == declarerId);
        CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
        CHECK(offers.back().tricks() == 10);
        const auto revealed = received<DealCards>(*friendClient);
        CHECK(rng::any_of(revealed, [&](const DealCards& hand) {
            return hand.player_id() == declarerId and hand.cards_size() == 10;
        }));
        for (const auto action : {Offer::OFFER_ACCEPTED, Offer::OFFER_DECLINED}) {
            auto notTheirReply = makeFrom<MakeOffer>(passiveId);
            notTheirReply.set_offer(action);
            notTheirReply.set_decline_for_deal(true);
            test.send(*friendClient, notTheirReply);
            REQUIRE(table->practiceOffer);
            CHECK_FALSE(table->declarerOffersBlocked);
            CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_REQUESTED);
        }
    }
    auto response = makeFrom<MakeOffer>(humanId);
    SECTION("declining plays a card and the next declarer turn offers again")
    {
        const auto played = received<PlayCard>(anna).size();
        response.set_offer(Offer::OFFER_DECLINED);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->practiceOffer);
        CHECK(received<PlayCard>(anna).size() == played + 1);
        CHECK(table->player(declarerId).hand.size() == 9);
        if (withFriend) { CHECK(received<MakeOffer>(*friendClient).back().offer() == Offer::OFFER_DECLINED); }

        test.send(anna, makePlayCard(passiveId, "10_of_diamonds"));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.tricks() == 9);
        CHECK(table->trickHistory.size() == 1);
    }
    SECTION("declining for the deal prevents the bot from offering on its next turn")
    {
        response.set_offer(Offer::OFFER_DECLINED);
        response.set_decline_for_deal(true);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(table->practiceOffer);
        REQUIRE(table->declarerOffersBlocked);

        auto& reconnected = test.auth("anna");
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(received<GameState>(reconnected).empty());
        CHECK(received<GameState>(reconnected).back().declarer_offers_blocked());

        const auto offers = received<MakeOffer>(reconnected).size();
        test.send(reconnected, makePlayCard(passiveId, "10_of_diamonds"));
        test.run(test.server.deals.on_empty());
        CHECK(table->trickHistory.size() == 1);
        CHECK_FALSE(table->practiceOffer);
        CHECK(received<MakeOffer>(reconnected).size() == offers);
    }
    SECTION("accepting during a trick settles all ten tricks, including the current one")
    {
        const auto deal = table->dealId;
        response.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        for (const auto* client : {&anna, friendClient}) {
            if (client == nullptr) { continue; }
            CHECK(received<MakeOffer>(*client).back().offer() == Offer::OFFER_ACCEPTED);
            const auto states = received<GameState>(*client);
            REQUIRE_FALSE(states.empty());
            const auto& taken = states.back().taken_tricks();
            const auto declarer
                = rng::find_if(taken, [&](const auto& entry) { return entry.player_id() == declarerId; });
            REQUIRE(declarer != taken.end());
            CHECK(declarer->taken() == 10);
            CHECK(sum(taken | rv::transform([](const auto& entry) { return entry.taken(); })) == 10);
        }
    }
}

TEST_CASE("practice defending bot offers the exact open deal only on its turn", "[practice]")
{
    const auto withFriend = GENERATE(false, true);
    const auto botLeads = GENERATE(false, true);
    CAPTURE(withFriend, botLeads);
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    if (withFriend) {
        addUser(data, "boris");
        befriend(data, {"anna", "boris"});
    }
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    auto* friendClient = static_cast<Client*>(nullptr);
    if (withFriend) {
        friendClient = &test.auth("boris");
        test.join(anna, *friendClient);
        test.send(anna, makeFrom<AddBot>(humanId));
        test.send(anna, makeReadyCheck(humanId, ReadyCheckState::REQUESTED));
        test.send(*friendClient, makeReadyCheck(friendClient->id, ReadyCheckState::ACCEPTED));
    } else {
        test.send(anna, makeFrom<StartPractice>(humanId));
    }
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    REQUIRE(table->tableOrder.size() == 3);
    const auto bot = rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    REQUIRE(bot != table->tableOrder.end());
    const auto defenderId = *bot;
    const auto passiveId
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != humanId and id != defenderId; });
    if (withFriend) { REQUIRE(passiveId == friendClient->id); }

    const auto prepare = [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->tableOrder = {humanId, defenderId, passiveId};
        table->forehandId = botLeads ? defenderId : humanId;
        table->whoseTurnPlayerId = table->forehandId;
        table->passGame.clear();
        table->trump = PREF_SPADES;
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->talon.discardedCards = {"7_of_clubs", "8_of_clubs"};
        table->isDeclarerFirstMiserTurn = false;
        table->declarerOffersBlocked = false;
        table->defenderOffersBlocked = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();

        auto& declarer = table->player(humanId);
        declarer.bid = PREF_SEVEN PREF_SPADE;
        declarer.whistingChoice.clear();
        declarer.howToPlayChoice.clear();
        declarer.hand = {"7_of_diamonds", "8_of_diamonds", "9_of_diamonds"};
        declarer.tricksTaken = 6;
        auto& defender = table->player(defenderId);
        defender.bid = PREF_PASS;
        defender.whistingChoice = PREF_WHIST;
        defender.howToPlayChoice = PREF_OPENLY;
        defender.hand = {"ace_of_spades", "king_of_spades", "ace_of_diamonds"};
        defender.tricksTaken = 1;
        auto& passive = table->player(passiveId);
        passive.bid = PREF_PASS;
        passive.whistingChoice = PREF_PASS;
        passive.howToPlayChoice.clear();
        passive.hand = {"7_of_hearts", "8_of_hearts", "9_of_hearts"};
        passive.tricksTaken = 0;

        auto past = std::vector<CardName>{
            "7_of_spades", "8_of_spades", "9_of_spades", "10_of_spades", "jack_of_spades", "queen_of_spades"};
        for (const auto* rank : {"9", "10", "jack", "queen", "king", "ace"}) {
            past.push_back(fmt::format("{}_of_clubs", rank));
        }
        for (const auto* rank : {"10", "jack", "queen", "king", "ace"}) {
            past.push_back(fmt::format("{}_of_hearts", rank));
        }
        for (const auto* rank : {"10", "jack", "queen", "king"}) {
            past.push_back(fmt::format("{}_of_diamonds", rank));
        }
        for (auto trick = 0uz; trick < 7; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) {
                entry.plays.push_back({table->tableOrder[seat], past[(trick * 3) + seat]});
            }
            entry.winnerPlayerId = trick < 6 ? humanId : defenderId;
        }
        co_return;
    };
    test.run(stdx::starts_on(table->sch, prepare()));

    if (botLeads) {
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(anna, pause);
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(anna, pause);
        test.run(test.server.deals.on_empty());
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == defenderId);
        CHECK(table->practiceOffer->request.tricks() == 0);
        CHECK(table->trick.empty());
        CHECK(table->whoseTurnId() == defenderId);
        return;
    }

    REQUIRE_FALSE(table->practiceOffer);
    CHECK(table->whoseTurnId() == humanId);
    const auto offersBeforeLead = received<MakeOffer>(anna).size();
    test.send(anna, makePlayCard(humanId, "7_of_diamonds"));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->practiceOffer);
    CHECK(received<MakeOffer>(anna).size() == offersBeforeLead + 1);
    CHECK(table->practiceOffer->request.player_id() == defenderId);
    CHECK(table->practiceOffer->request.tricks() == 0);
    CHECK(table->trick.size() == 1);
    CHECK(table->trickHistory.size() == 7);
    CHECK(table->whoseTurnId() == defenderId);

    if (withFriend) {
        friendClient = &test.auth("boris");
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(*friendClient);
        REQUIRE_FALSE(offers.empty());
        CHECK(offers.back().player_id() == defenderId);
        CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
        CHECK(offers.back().tricks() == 0);
        for (const auto action : {Offer::OFFER_ACCEPTED, Offer::OFFER_DECLINED}) {
            auto notTheirReply = makeFrom<MakeOffer>(passiveId);
            notTheirReply.set_offer(action);
            notTheirReply.set_decline_for_deal(true);
            test.send(*friendClient, notTheirReply);
            REQUIRE(table->practiceOffer);
            CHECK_FALSE(table->defenderOffersBlocked);
            CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_REQUESTED);
        }
    }

    auto response = makeFrom<MakeOffer>(humanId);
    SECTION("regular decline waits for the declarer to play before offering again")
    {
        const auto played = received<PlayCard>(anna).size();
        response.set_offer(Offer::OFFER_DECLINED);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        // The decline ends the proposals of that turn only: the defender plays its card, and proposes again in each of
        // its next turns (it plays the passive hand's too), once in each, until it is anna's turn.
        auto declines = 1;
        while (table->practiceOffer and declines < 8) {
            CHECK(table->practiceOffer->request.player_id() == defenderId);
            test.send(anna, response);
            test.run(test.server.deals.on_empty());
            ++declines;
        }
        CHECK(declines == 4);
        CHECK(received<PlayCard>(anna).size() > played);
        CHECK_FALSE(table->practiceOffer);
        CHECK(table->trickHistory.size() == 8);
        CHECK(table->whoseTurnId() == humanId);
        CHECK(table->trick.size() == 2uz);
        if (withFriend) { CHECK(received<MakeOffer>(*friendClient).back().offer() == Offer::OFFER_DECLINED); }
        const auto annaCard = *table->player(humanId).hand.begin();
        test.send(anna, makePlayCard(humanId, annaCard));
        test.run(test.server.deals.on_empty());
        // If trick 8 finished and defender won, defender leads trick 9 and offers.
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == defenderId);
        CHECK(table->practiceOffer->request.tricks() == 0);
    }
    SECTION("declining for the deal prevents defending bots from offering again")
    {
        response.set_offer(Offer::OFFER_DECLINED);
        response.set_decline_for_deal(true);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(table->practiceOffer);
        REQUIRE(table->defenderOffersBlocked);

        auto& reconnected = test.auth("anna");
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(received<GameState>(reconnected).empty());
        CHECK(received<GameState>(reconnected).back().defender_offers_blocked());

        const auto offers = received<MakeOffer>(reconnected).size();
        REQUIRE(table->whoseTurnId() == humanId);
        test.send(reconnected, makePlayCard(humanId, *table->player(humanId).hand.begin()));
        test.run(test.server.deals.on_empty());
        CHECK_FALSE(table->practiceOffer);
        CHECK(received<MakeOffer>(reconnected).size() == offers);
    }
    SECTION("accepting during a trick settles all ten tricks, including the current one")
    {
        const auto deal = table->dealId;
        response.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, response);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        for (const auto* client : {&anna, friendClient}) {
            if (client == nullptr) { continue; }
            CHECK(received<MakeOffer>(*client).back().offer() == Offer::OFFER_ACCEPTED);
            const auto states = received<GameState>(*client);
            REQUIRE_FALSE(states.empty());
            const auto& taken = states.back().taken_tricks();
            const auto declarer = rng::find_if(taken, [&](const auto& entry) { return entry.player_id() == humanId; });
            REQUIRE(declarer != taken.end());
            CHECK(declarer->taken() == 6);
            CHECK(sum(taken | rv::transform([](const auto& entry) { return entry.taken(); })) == 10);
        }
    }
}

namespace {

// The tricks a player has taken by the last state the client was sent
[[nodiscard]] auto takenIn(const Client& client, const PlayerId& id) -> int
{
    const auto states = received<GameState>(client);
    REQUIRE_FALSE(states.empty());
    const auto it
        = rng::find_if(states.back().taken_tricks(), [&](const auto& entry) { return entry.player_id() == id; });
    REQUIRE(it != states.back().taken_tricks().end());
    return it->taken();
}

} // namespace

TEST_CASE("practice defending bot offers on misere and waits for both humans in two-defender play", "[practice]")
{
    SECTION("defending bot offers when catching a misere, and a misere nothing can stop")
    {
        auto test = TestServer{};
        addUser(test.server.shared.store.data, "anna");
        auto& anna = test.auth("anna");
        const auto table = test.tableOf("anna");
        test.send(anna, makeFrom<StartPractice>(anna.id));
        test.run(test.server.deals.on_empty());

        auto bots = std::vector<PlayerId>{};
        for (const auto& id : table->tableOrder) {
            if (id != anna.id) { bots.push_back(id); }
        }
        REQUIRE(bots.size() == 2);

        const auto prepareMiser = [&](const bool caught) -> task<> {
            table->stage = GameStage::PLAYING;
            table->tableOrder = {anna.id, bots[0], bots[1]};
            table->whoseTurnPlayerId = bots[0];
            table->forehandId = bots[0];
            table->passGame.clear();
            table->trump.clear();
            table->trick.clear();
            table->trickHistory.clear();
            table->talon.clear();
            table->talon.discardedCards
                = caught ? CardsNames{"queen_of_spades", "jack_of_spades"} : CardsNames{"8_of_spades", "8_of_hearts"};
            table->isDeclarerFirstMiserTurn = false;
            table->declarerOffersBlocked = false;
            table->defenderOffersBlocked = false;
            table->practiceOffer.reset();
            clearOfferedThisTurn(*table);
            table->practiceRevealedPlayer.clear();

            auto& declarer = table->player(anna.id);
            declarer.bid = PREF_MISER;
            declarer.whistingChoice.clear();
            declarer.howToPlayChoice.clear();
            declarer.hand = caught ? Hand{"ace_of_spades", "king_of_spades"} : Hand{"7_of_spades", "7_of_hearts"};
            declarer.tricksTaken = 0;

            auto& bot0 = table->player(bots[0]);
            bot0.bid = PREF_PASS;
            bot0.whistingChoice = PREF_WHIST;
            bot0.howToPlayChoice.clear();
            bot0.hand = caught ? Hand{"7_of_spades", "7_of_hearts"} : Hand{"ace_of_spades", "ace_of_hearts"};
            bot0.tricksTaken = 4;

            auto& bot1 = table->player(bots[1]);
            bot1.bid = PREF_PASS;
            bot1.whistingChoice = PREF_WHIST;
            bot1.howToPlayChoice.clear();
            bot1.hand = caught ? Hand{"8_of_spades", "8_of_hearts"} : Hand{"king_of_spades", "king_of_hearts"};
            bot1.tricksTaken = 4;

            auto past = caught
                ? std::vector<CardName>{"9_of_spades", "10_of_spades"}
                : std::vector<CardName>{"9_of_spades", "10_of_spades", "jack_of_spades", "queen_of_spades"};
            for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS}) {
                for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                    past.push_back(fmt::format("{}_of_{}", rank, suit));
                }
            }
            for (const auto* rank : {"9", "10", "jack", "queen", "king", "ace"}) {
                if (std::size(past) < 24) { past.push_back(fmt::format("{}_of_hearts", rank)); }
            }
            REQUIRE(std::size(past) == 24);
            for (auto trick = 0uz; trick < 8; ++trick) {
                auto& entry = table->trickHistory.emplace_back();
                for (auto seat = 0uz; seat < 3; ++seat) {
                    entry.plays.push_back({table->tableOrder[seat], past[(trick * 3) + seat]});
                }
                entry.winnerPlayerId = trick < 4 ? bots[0] : bots[1];
            }
            co_return;
        };

        test.run(stdx::starts_on(table->sch, prepareMiser(true)));
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(anna, pause);
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(anna, pause);
        test.run(test.server.deals.on_empty());
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == bots[0]);
        CHECK(table->practiceOffer->request.tricks() == 2);

        // The declarer holds the lowest cards and makes the misere whatever anyone plays: the defending bot offers
        // the made misere, though it doesn't meet the defence's goal, since nothing can change it.
        test.run(stdx::starts_on(table->sch, prepareMiser(false)));
        pause.set_pause(true);
        test.send(anna, pause);
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(anna, pause);
        test.run(test.server.deals.on_empty());
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == bots[0]);
        CHECK(table->practiceOffer->request.tricks() == 0);
    }

    SECTION("defending bot offer waits for both human declarer and human co-defender")
    {
        auto test = TestServer{};
        test.server.dealPause = 10ms;
        auto& data = test.server.shared.store.data;
        addUser(data, "anna");
        addUser(data, "boris");
        befriend(data, {"anna", "boris"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        const auto table = test.tableOf("anna");
        test.join(anna, boris);
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());

        const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
        const auto prepare = [&]() -> task<> {
            table->stage = GameStage::PLAYING;
            table->tableOrder = {anna.id, botId, boris.id};
            table->whoseTurnPlayerId = botId;
            table->forehandId = botId;
            table->passGame.clear();
            table->trump.clear();
            table->trick.clear();
            table->trickHistory.clear();
            table->talon.clear();
            table->talon.discardedCards = {"7_of_diamonds", "8_of_diamonds"};
            table->isDeclarerFirstMiserTurn = false;
            table->declarerOffersBlocked = false;
            table->defenderOffersBlocked = false;
            table->practiceOffer.reset();
            clearOfferedThisTurn(*table);
            table->practiceRevealedPlayer.clear();

            auto& declarer = table->player(anna.id);
            declarer.bid = PREF_TEN;
            declarer.whistingChoice.clear();
            declarer.howToPlayChoice.clear();
            declarer.hand = {"queen_of_spades"};
            declarer.tricksTaken = 9;

            auto& bot = table->player(botId);
            bot.bid = PREF_PASS;
            bot.whistingChoice = PREF_WHIST;
            bot.howToPlayChoice.clear();
            bot.hand = {"ace_of_spades"};
            bot.tricksTaken = 0;

            auto& humanPartner = table->player(boris.id);
            humanPartner.bid = PREF_PASS;
            humanPartner.whistingChoice = PREF_WHIST;
            humanPartner.howToPlayChoice.clear();
            humanPartner.hand = {"king_of_spades"};
            humanPartner.tricksTaken = 0;

            auto past
                = std::vector<CardName>{"7_of_spades", "8_of_spades", "9_of_spades", "10_of_spades", "jack_of_spades"};
            for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS}) {
                for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                    if (std::string_view{suit} == PREF_DIAMONDS
                        and (std::string_view{rank} == "7" or std::string_view{rank} == "8")) {
                        continue;
                    }
                    past.push_back(fmt::format("{}_of_{}", rank, suit));
                }
            }
            for (auto trick = 0uz; trick < 9; ++trick) {
                auto& entry = table->trickHistory.emplace_back();
                for (auto seat = 0uz; seat < 3; ++seat) {
                    entry.plays.push_back({table->tableOrder[seat], past[(trick * 3) + seat]});
                }
                entry.winnerPlayerId = anna.id;
            }
            co_return;
        };
        const auto resumeBotTurn = [&] {
            auto pause = GamePauseRequest{};
            pause.set_pause(true);
            test.send(anna, pause);
            pause.set_pause(false);
            pause.set_pause_id(table->pause.id);
            test.send(anna, pause);
            test.run(test.server.deals.on_empty());
        };
        const auto deal = table->dealId;
        test.run(stdx::starts_on(table->sch, prepare()));
        resumeBotTurn();
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == botId);
        CHECK(table->practiceOffer->request.tricks() == 0);
        CHECK(table->dealId == deal);

        SECTION("a human counters the bot's offer while the bot is on turn")
        {
            const auto initial = table->practiceOffer->request;
            auto counter = makeFrom<MakeOffer>(anna.id);
            counter.set_offer(Offer::OFFER_COUNTERED);
            counter.set_proposal_id(initial.proposal_id());
            counter.set_tricks(1);
            const auto before = received<MakeOffer>(anna).size();
            test.send(anna, counter);
            test.run(test.server.deals.on_empty());
            const auto offers = received<MakeOffer>(anna);
            REQUIRE(offers.size() >= before + 2);
            CHECK(offers[before].offer() == Offer::OFFER_COUNTERED);
            CHECK(offers[before].player_id() == anna.id);
            CHECK(offers[before].offered_tricks_mask() == 3U);
            // The bot can guarantee that the declarer gets zero, but zero is already used.
            CHECK(offers[before + 1].offer() == Offer::OFFER_DECLINED);
            CHECK(offers[before + 1].player_id() == botId);
        }

        SECTION("human responses and reconnect")
        {
            // Co-defender cannot block defender offers for the deal.
            auto coDefenderBlock = makeFrom<MakeOffer>(boris.id);
            coDefenderBlock.set_offer(Offer::OFFER_DECLINED);
            coDefenderBlock.set_decline_for_deal(true);
            const auto borisRefusals = received<GamePauseState>(boris).size();
            test.send(boris, coDefenderBlock);
            REQUIRE(received<GamePauseState>(boris).size() == borisRefusals + 1);
            CHECK(received<GamePauseState>(boris).back().blocked_method() == "MakeOffer");
            REQUIRE(table->practiceOffer);

            // Declarer accepts, but the offer still waits for the human co-defender.
            auto annaAccept = makeFrom<MakeOffer>(anna.id);
            annaAccept.set_offer(Offer::OFFER_ACCEPTED);
            test.send(anna, annaAccept);
            REQUIRE(table->practiceOffer);
            CHECK(table->dealId == deal);
            CHECK(received<MakeOffer>(boris).back().player_id() == anna.id);
            CHECK(received<MakeOffer>(boris).back().offer() == Offer::OFFER_ACCEPTED);
            CHECK_FALSE(received<MakeOffer>(boris).back().reconnect_snapshot());

            // Duplicate accept from the declarer is rejected.
            const auto annaRefusals = received<GamePauseState>(anna).size();
            test.send(anna, annaAccept);
            REQUIRE(received<GamePauseState>(anna).size() == annaRefusals + 1);
            CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");

            // Reconnect replays the pending request and anna's accept.
            auto& borisReconnected = test.auth("boris");
            test.run(test.server.deals.on_empty());
            const auto replayed = received<MakeOffer>(borisReconnected);
            REQUIRE(replayed.size() >= 2);
            CHECK(replayed[replayed.size() - 2].player_id() == botId);
            CHECK(replayed[replayed.size() - 2].offer() == Offer::OFFER_REQUESTED);
            CHECK(replayed[replayed.size() - 2].reconnect_snapshot());
            CHECK(replayed.back().player_id() == anna.id);
            CHECK(replayed.back().offer() == Offer::OFFER_ACCEPTED);
            CHECK(replayed.back().reconnect_snapshot());

            // Co-defender accepts and settles the deal.
            auto borisAccept = makeFrom<MakeOffer>(borisReconnected.id);
            borisAccept.set_offer(Offer::OFFER_ACCEPTED);
            test.send(borisReconnected, borisAccept);
            test.run(test.server.deals.on_empty());
            CHECK(table->dealId == deal + 1);
            CHECK(takenIn(anna, anna.id) == 9);
        }
    }
}

namespace {

// Ten spades with three low diamonds left, played open, on the declarer's turn. Whatever the bots can't see is a low
// diamond, so the declarer takes no more tricks in any deal they imagine: `aces` holds the top diamonds and takes
// all three, `hearts` holds three low hearts. With `midTrick` the player of `aces` has led the queen.
auto prepareTenAgainstTwo(Table& table, PlayerId declarer, PlayerId aces, PlayerId hearts, const bool midTrick)
    -> task<>
{
    table.stage = GameStage::PLAYING;
    table.tableOrder
        = midTrick ? std::vector<PlayerId>{aces, declarer, hearts} : std::vector<PlayerId>{declarer, hearts, aces};
    table.forehandId = midTrick ? aces : declarer;
    table.whoseTurnPlayerId = declarer;
    table.passGame.clear();
    table.trump = PREF_SPADES;
    table.trick.clear();
    if (midTrick) { table.trick.push_back({aces, "queen_of_diamonds"}); }
    table.talon.clear();
    table.talon.discardedCards = {"7_of_diamonds", "8_of_diamonds"};
    table.isDeclarerFirstMiserTurn = false;
    table.declarerOffersBlocked = table.defenderOffersBlocked = false;
    table.practiceOffer.reset();
    clearOfferedThisTurn(table);
    table.practiceRevealedPlayer.clear();
    table.player(declarer).bid = PREF_TEN;
    table.player(declarer).hand = {"9_of_diamonds", "10_of_diamonds", "jack_of_diamonds"};
    table.player(aces).hand = midTrick ? Hand{"king_of_diamonds", "ace_of_diamonds"}
                                       : Hand{"queen_of_diamonds", "king_of_diamonds", "ace_of_diamonds"};
    table.player(hearts).hand = {"7_of_hearts", "8_of_hearts", "9_of_hearts"};
    for (const auto& id : {aces, hearts}) {
        table.player(id).bid = PREF_PASS;
        table.player(id).whistingChoice = PREF_WHIST;
    }

    // The other 21 cards were played in 7 tricks: 3 of the declarer's, 2 of `aces` and 2 of `hearts`.
    auto live = std::vector<CardName>{};
    for (const auto& player : table.players | rv::values) { rng::copy(player.hand, std::back_inserter(live)); }
    rng::copy(table.talon.discardedCards, std::back_inserter(live));
    for (const auto& play : table.trick) { live.push_back(play.name); }
    auto past = std::vector<CardName>{};
    for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS, PREF_SPADES}) {
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            if (auto card = fmt::format("{}_of_{}", rank, suit); not rng::contains(live, card)) {
                past.push_back(std::move(card));
            }
        }
    }
    REQUIRE(std::size(past) == 21);
    table.trickHistory.clear();
    for (auto& player : table.players | rv::values) {
        player.tricksTaken = 0;
        player.offeredThisTurn = false;
    }
    for (auto trick = 0uz; trick < 7; ++trick) {
        auto& entry = table.trickHistory.emplace_back();
        for (auto seat = 0uz; seat < 3; ++seat) {
            entry.plays.push_back({table.tableOrder[seat], past[(trick * 3) + seat]});
        }
        entry.winnerPlayerId = trick < 3 ? declarer : trick < 5 ? aces : hearts;
        ++table.player(entry.winnerPlayerId).tricksTaken;
    }
    co_return;
}

[[nodiscard]] auto makeProposal(const PlayerId& id, const int tricks) -> MakeOffer
{
    auto offer = makeFrom<MakeOffer>(id);
    offer.set_offer(Offer::OFFER_REQUESTED);
    offer.set_tricks(tricks);
    return offer;
}

} // namespace

TEST_CASE("practice bots respond to the game 116 deal 20 ten offer", "[practice][offer]")
{
    const auto defendingAce = GENERATE(false, true);
    CAPTURE(defendingAce);
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-offer-record-{}", ::getpid());
    fs::create_directories(dir);
    auto removeDir = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    test.server.shared.store.path = dir / "game.db";
    test.server.shared.saveDelay = 0ms;
    addUser(test.server.shared.store.data, "anna");
    REQUIRE(storeGameData(test.server.shared.store.path, test.server.shared.store.data));
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, bots[0], bots[1], false);
        table->tableOrder = {anna.id, bots[0], bots[1]};
        table->forehandId = anna.id;
        table->whoseTurnPlayerId = anna.id;
        table->trump.clear();
        table->trickHistory.clear();
        table->talon.cards = {"king_of_clubs", "king_of_spades"};
        table->talon.discardedCards = {"8_of_hearts", "king_of_spades"};
        table->player(anna.id).hand
            = {"10_of_clubs",
               "7_of_clubs",
               "8_of_diamonds",
               defendingAce ? "ace_of_spades" : "ace_of_clubs",
               "ace_of_diamonds",
               "jack_of_diamonds",
               "king_of_diamonds",
               "queen_of_clubs",
               "queen_of_diamonds",
               "king_of_clubs"};
        table->player(bots[0]).hand
            = {"10_of_diamonds",
               "10_of_spades",
               "7_of_hearts",
               "8_of_spades",
               "9_of_diamonds",
               "9_of_spades",
               defendingAce ? "ace_of_clubs" : "ace_of_spades",
               "jack_of_clubs",
               "jack_of_hearts",
               "jack_of_spades"};
        table->player(bots[1]).hand
            = {"10_of_hearts",
               "7_of_diamonds",
               "7_of_spades",
               "8_of_clubs",
               "9_of_clubs",
               "9_of_hearts",
               "ace_of_hearts",
               "king_of_hearts",
               "queen_of_hearts",
               "queen_of_spades"};
        table->player(bots[0]).whistingChoice = PREF_WHIST;
        table->player(bots[0]).howToPlayChoice = PREF_OPENLY;
        table->player(bots[1]).whistingChoice = PREF_PASS;
        for (auto& player : table->players | rv::values) { player.tricksTaken = 0; }
    }()));
    const auto deal = table->dealId;
    const auto before = received<MakeOffer>(anna).size();
    const auto plays = received<PlayCard>(anna).size();
    test.send(anna, makeProposal(anna.id, 10));
    test.run(test.server.deals.on_empty());
    const auto offers = received<MakeOffer>(anna);
    REQUIRE(offers.size() >= before + 2);
    CHECK(offers[before].offer() == Offer::OFFER_REQUESTED);
    CHECK(received<PlayCard>(anna).size() == plays);
    if (defendingAce) {
        // The whister holds the club ace and a club, while the declarer has four clubs:
        // the defense must take a trick, regardless of which suit the declarer leads.
        CHECK(rng::any_of(offers | rv::drop(before + 1), [](const MakeOffer& offer) {
            return offer.offer() == Offer::OFFER_DECLINED or offer.offer() == Offer::OFFER_COUNTERED;
        }));
        CHECK(table->dealId == deal);
        CHECK(table->whoseTurnId() == anna.id);
    } else {
        REQUIRE(offers.size() == before + 2);
        CHECK(offers[before + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(offers[before + 1].player_id() == bots[0]);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 10);
        CHECK(takenIn(anna, bots[0]) == 0);
        CHECK(takenIn(anna, bots[1]) == 0);
        // the recorded deal says that an offer ended it, whose, for how many tricks, and that the bot played openly
        test.run(test.server.shared.flush());
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        REQUIRE(game->deals_size() >= 1);
        const auto& stored = game->deals(game->deals_size() - 1);
        CHECK(stored.end() == DealEnd::DEAL_END_OFFER);
        CHECK(stored.offer_player_id() == anna.id);
        CHECK(stored.offer_tricks() == 10);
        CHECK(stored.how_to_play().at(bots[0]) == PREF_OPENLY);
        CHECK(stored.forehand_id() == anna.id);
        CHECK(std::vector<PlayerId>{stored.table_order().begin(), stored.table_order().end()} == table->tableOrder);
    }
}

TEST_CASE("practice human declarer proposes the exact remaining tricks to defending bots", "[practice]")
{
    const auto midTrick = GENERATE(false, true);
    CAPTURE(midTrick);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    test.run(stdx::starts_on(table->sch, prepareTenAgainstTwo(*table, anna.id, bots[0], bots[1], midTrick)));
    REQUIRE(table->whoseTurnId() == anna.id);
    const auto deal = table->dealId;
    const auto offersBefore = received<MakeOffer>(anna).size();
    const auto cardsBefore = received<DealCards>(anna).size();

    SECTION("both bots accept the exact count and the deal is settled, with 3 tricks left")
    {
        test.send(anna, makeProposal(anna.id, 0));
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() == offersBefore + 3);
        CHECK(offers[offersBefore].player_id() == anna.id);
        CHECK(offers[offersBefore].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[offersBefore + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(offers[offersBefore + 2].offer() == Offer::OFFER_ACCEPTED);
        CHECK(offers[offersBefore + 1].player_id() != offers[offersBefore + 2].player_id());
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 3);
        CHECK(takenIn(anna, bots[0]) == 5);
        CHECK(takenIn(anna, bots[1]) == 2);
    }
    SECTION("a wrong count is countered without showing a hand, and declining resumes play")
    {
        test.send(anna, makeProposal(anna.id, 1));
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() >= offersBefore + 2);
        CHECK(offers[offersBefore].player_id() == anna.id);
        REQUIRE(table->practiceOffer);
        const auto& counter = table->practiceOffer->request;
        CHECK(counter.offer() == Offer::OFFER_COUNTERED);
        CHECK(counter.tricks() == 0);
        CHECK(rng::contains(bots, PlayerId{counter.player_id()}));
        CHECK(received<DealCards>(anna).size() == cardsBefore);
        CHECK(table->dealId == deal);
        CHECK(table->whoseTurnId() == anna.id);

        auto decline = makeFrom<MakeOffer>(anna.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_proposal_id(counter.proposal_id());
        test.send(anna, decline);
        REQUIRE_FALSE(table->practiceOffer);
        test.send(anna, makePlayCard(anna.id, "jack_of_diamonds"));
        test.run(test.server.deals.on_empty());
        CHECK(table->player(anna.id).hand.size() == 2);
    }
}

TEST_CASE("practice declarer offer settles the actual defensive winner", "[practice]")
{
    const auto spade = GENERATE(false, true);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, bots[0], bots[1], false);
        table->tableOrder = {anna.id, bots[0], bots[1]};
        table->forehandId = anna.id;
        table->whoseTurnPlayerId = anna.id;
        table->trump = PREF_CLUBS;
        table->player(anna.id).hand = {spade ? "7_of_spades" : "7_of_hearts"};
        table->player(bots[0]).hand = {"king_of_spades"};
        table->player(bots[1]).hand = {"ace_of_hearts"};
        table->talon.discardedCards = {spade ? "7_of_hearts" : "7_of_spades", "8_of_spades"};
        table->player(anna.id).tricksTaken = 3;
        table->player(bots[0]).tricksTaken = 3;
        table->player(bots[1]).tricksTaken = 3;

        // The declarer leads each recorded trick, so neither possible remaining suit is ruled out by a void.
        auto past = std::vector<CardName>{};
        for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS, PREF_SPADES}) {
            for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                auto card = fmt::format("{}_of_{}", rank, suit);
                if (card != "7_of_spades"
                    and card != "7_of_hearts"
                    and card != "8_of_spades"
                    and card != "king_of_spades"
                    and card != "ace_of_hearts") {
                    past.push_back(std::move(card));
                }
            }
        }
        REQUIRE(past.size() == 27);
        table->trickHistory.clear();
        for (auto trick = 0uz; trick < 9; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) {
                entry.plays.push_back({table->tableOrder[seat], past[trick * 3 + seat]});
            }
            entry.winnerPlayerId = table->tableOrder[trick % 3];
        }
    }()));
    const auto deal = table->dealId;
    const auto before = received<MakeOffer>(anna).size();
    test.send(anna, makeProposal(anna.id, 0));
    test.run(test.server.deals.on_empty());
    const auto offers = received<MakeOffer>(anna);
    REQUIRE(offers.size() == before + 3);
    CHECK(offers[before].offer() == Offer::OFFER_REQUESTED);
    CHECK(offers[before + 1].offer() == Offer::OFFER_ACCEPTED);
    CHECK(offers[before + 2].offer() == Offer::OFFER_ACCEPTED);
    CHECK(offers[before + 1].player_id() != offers[before + 2].player_id());
    CHECK(table->dealId == deal + 1);
    CHECK(takenIn(anna, anna.id) == 3);
    CHECK(takenIn(anna, bots[0]) == (spade ? 4 : 3));
    CHECK(takenIn(anna, bots[1]) == (spade ? 3 : 4));
}

TEST_CASE("practice defenders accept a proved favorable offer", "[practice][offer]")
{
    const auto miser = GENERATE(false, true);
    CAPTURE(miser);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, bots[0], bots[1], false);
        table->practiceRevealedPlayer = anna.id;
        if (miser) {
            table->player(anna.id).bid = PREF_MISER;
            table->trump.clear();
        } else {
            std::swap(table->player(anna.id).hand, table->player(bots[0]).hand);
        }
    }()));
    const auto deal = table->dealId;
    const auto before = received<MakeOffer>(anna).size();

    SECTION("equal count is accepted and settles the deal")
    {
        // The declarer can take all three in the ordinary contract, and none in misère.
        const auto exact = miser ? 0 : 3;
        test.send(anna, makeProposal(anna.id, exact));
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() == before + 3);
        CHECK(offers[before + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(offers[before + 2].offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 3 + exact);
    }

    SECTION("favorable count is accepted and settles the deal")
    {
        // Conceding one trick favors the defense in both ordinary play and misère.
        const auto favorable = miser ? 1 : 2;
        test.send(anna, makeProposal(anna.id, favorable));
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() == before + 3);
        CHECK(offers[before + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(offers[before + 2].offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 3 + favorable);
    }
}

TEST_CASE("practice defenders counter an unfavorable offer with a proved count", "[practice][offer][counteroffer]")
{
    const auto miser = GENERATE(false, true);
    CAPTURE(miser);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, bots[0], bots[1], false);
        table->practiceRevealedPlayer = anna.id;
        if (miser) {
            table->player(anna.id).bid = PREF_MISER;
            table->trump.clear();
            // Swap hands so anna holds the ace/king/queen of diamonds and must take tricks.
            std::swap(table->player(anna.id).hand, table->player(bots[0]).hand);
        }
    }()));
    const auto deal = table->dealId;
    const auto before = received<MakeOffer>(anna).size();
    // Ordinary: anna takes 0, proposes 1 (worse for defense). Misère: anna takes 3, proposes 0 (worse for defense).
    const auto worse = miser ? 0 : 1;
    test.send(anna, makeProposal(anna.id, worse));
    test.run(test.server.deals.on_empty());
    const auto offers = received<MakeOffer>(anna);
    REQUIRE(offers.size() >= before + 2);
    const auto counter = rng::find_if(
        std::next(offers.begin(), static_cast<std::ptrdiff_t>(before)), offers.end(), [](const MakeOffer& offer) {
            return offer.offer() == Offer::OFFER_COUNTERED;
        });
    REQUIRE(counter != offers.end());
    const auto expected = miser ? 3 : 0;
    CHECK(counter->tricks() == expected);
    CHECK(counter->offered_tricks_mask() == ((1U << worse) | (1U << expected)));
    CHECK(counter->proposal_id() > offers[before].proposal_id());
    CHECK(rng::contains(bots, PlayerId{counter->player_id()}));
    CHECK(table->dealId == deal);
    CHECK(table->whoseTurnId() == anna.id);
    REQUIRE(table->practiceOffer);

    auto decline = makeFrom<MakeOffer>(anna.id);
    decline.set_offer(Offer::OFFER_DECLINED);
    decline.set_proposal_id(table->practiceOffer->request.proposal_id());
    test.send(anna, decline);
    CHECK_FALSE(table->practiceOffer);
    CHECK_FALSE(table->defenderOffersBlocked);
    // After declining the counter, a second original proposal before playing a card is still blocked.
    const auto offersAfterDecline = received<MakeOffer>(anna).size();
    const auto refusals = received<GamePauseState>(anna).size();
    test.send(anna, makeProposal(anna.id, miser ? 3 : 0));
    test.run(test.server.deals.on_empty());
    CHECK(received<MakeOffer>(anna).size() == offersAfterDecline);
    REQUIRE(received<GamePauseState>(anna).size() == refusals + 1);
    CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
}

TEST_CASE("practice human defender proposes to a bot declarer once per turn", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    // The bot declares a misère and anna leads with the top diamonds: the declarer takes none of the 3 tricks left,
    // so one more is worse than it hopes for and is declined.
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, bots[0], anna.id, bots[1], false);
        table->player(bots[0]).bid = PREF_MISER;
        table->player(bots[1]).whistingChoice = PREF_PASS;
        table->declarerOffersBlocked = true;
        table->trump.clear();
        table->tableOrder = {anna.id, bots[0], bots[1]};
        table->forehandId = anna.id;
        table->whoseTurnPlayerId = anna.id;
    }()));
    REQUIRE(table->whoseTurnId() == anna.id);

    test.send(anna, makeProposal(anna.id, 1));
    test.run(test.server.deals.on_empty());
    REQUIRE(received<MakeOffer>(anna).size() >= 2);
    CHECK(received<MakeOffer>(anna).back().player_id() == bots[0]);
    CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_DECLINED);

    // A second request before a card is played is refused without a word to the table.
    const auto offers = received<MakeOffer>(anna).size();
    const auto refusals = received<GamePauseState>(anna).size();
    test.send(anna, makeProposal(anna.id, 0));
    test.run(test.server.deals.on_empty());
    CHECK(received<MakeOffer>(anna).size() == offers);
    REQUIRE(received<GamePauseState>(anna).size() == refusals + 1);
    CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");

    // The next turn, after a card of the play, allows one more.
    test.send(anna, makePlayCard(anna.id, "queen_of_diamonds"));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->whoseTurnId() == bots[1]);
    test.send(anna, makePlayCard(bots[1], "7_of_hearts"));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->whoseTurnId() == anna.id);
    REQUIRE(table->player(anna.id).hand.size() == 2);
    test.send(anna, makeProposal(anna.id, 1));
    test.run(test.server.deals.on_empty());
    CHECK(received<MakeOffer>(anna).size() > offers);
    CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_DECLINED);
    CHECK(received<GamePauseState>(anna).size() == refusals + 1);
}

TEST_CASE("practice bot declarer judges a human proposal against what it can take", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    // Ten spades, 3 tricks left, anna leads. The bot declarer holds the low diamonds and can take none of them.
    const auto twoDefenders = GENERATE(false, true);
    CAPTURE(twoDefenders);
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, bots[0], anna.id, bots[1], false);
        table->tableOrder = {anna.id, bots[0], bots[1]};
        table->forehandId = anna.id;
        table->whoseTurnPlayerId = anna.id;
        // The other bot defends too, and then has to agree as well, or it passes and is not asked.
        if (not twoDefenders) { table->player(bots[1]).whistingChoice = PREF_PASS; }
        co_return;
    }()));
    const auto deal = table->dealId;
    const auto swapHands = [&] {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            std::swap(table->player(bots[0]).hand, table->player(anna.id).hand);
            co_return;
        }()));
    };
    // the answer of the bot declarer: the other bot, if it is asked, answers after it
    const auto propose = [&](const int tricks) {
        test.send(anna, makeProposal(anna.id, tricks));
        test.run(test.server.deals.on_empty());
        const auto offers = received<MakeOffer>(anna);
        for (auto it = offers.rbegin(); it != offers.rend(); ++it) {
            if (it->player_id() == bots[0] and it->offer() != Offer::OFFER_REQUESTED) { return *it; }
        }
        FAIL("the bot declarer didn't answer");
        return MakeOffer{};
    };

    SECTION("one more trick than the bot expects is accepted and settled as proposed")
    {
        const auto answer = propose(1);
        CHECK(answer.player_id() == bots[0]);
        CHECK(answer.offer() == Offer::OFFER_ACCEPTED);
        if (not twoDefenders) {
            CHECK(table->dealId == deal + 1);
            CHECK(takenIn(anna, bots[0]) == 3 + 1);
            return;
        }
        // The other defending bot won't give the declarer a trick it can't take and counters with zero.
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == bots[1]);
        CHECK(table->practiceOffer->request.offer() == Offer::OFFER_COUNTERED);
        CHECK(table->practiceOffer->request.tricks() == 0);
        CHECK(table->dealId == deal);
    }
    SECTION("fewer tricks than the bot can take are rejected")
    {
        swapHands(); // now the bot holds the top diamonds and takes all 3
        const auto answer = propose(2);
        if (twoDefenders) {
            CHECK(answer.offer() == Offer::OFFER_COUNTERED);
            CHECK(answer.tricks() == 3);
        } else {
            CHECK(answer.offer() == Offer::OFFER_DECLINED);
        }
        CHECK(table->dealId == deal);
    }
    SECTION("a losing non-sweep is declined, and countered with what the declarer surely takes")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            auto& human = table->player(anna.id).hand;
            auto& declarer = table->player(bots[0]).hand;
            human.erase("ace_of_diamonds");
            declarer.erase("9_of_diamonds");
            human.insert("9_of_diamonds");
            declarer.insert("ace_of_diamonds");
            co_return;
        }()));
        // The declarer can take two of the remaining three tricks, but ten is already out of reach.
        const auto cards = received<DealCards>(anna);
        const auto revealedBefore
            = rng::count_if(cards, [&](const DealCards& message) { return message.player_id() == bots[0]; });
        const auto offersBefore = received<MakeOffer>(anna).size();
        const auto answer = propose(0);
        CHECK(table->dealId == deal);
        if (twoDefenders) {
            // Each of the two more tricks lessens the declarer's loss, and no play gives it a third: it counters with
            // them, as an offer of its own could be
            CHECK(answer.offer() == Offer::OFFER_COUNTERED);
            CHECK(answer.tricks() == 2);
            return;
        }
        // with no other bot to answer a counter, the declarer only declines, and shows nothing
        CHECK(answer.offer() == Offer::OFFER_DECLINED);
        const auto offers = received<MakeOffer>(anna);
        CHECK(rng::none_of(offers | rv::drop(offersBefore), [](const MakeOffer& offer) {
            return offer.offer() == Offer::OFFER_COUNTERED;
        }));
        const auto cardsAfter = received<DealCards>(anna);
        CHECK(
            rng::count_if(cardsAfter, [&](const DealCards& message) { return message.player_id() == bots[0]; })
            == revealedBefore);
        CHECK(table->whoseTurnId() == anna.id);
        CHECK_FALSE(table->practiceOffer);
    }
    SECTION("all the remaining tricks are the best the bot can ask and are accepted")
    {
        swapHands();
        CHECK(propose(3).offer() == Offer::OFFER_ACCEPTED);
        if (not twoDefenders) {
            CHECK(table->dealId == deal + 1);
            CHECK(takenIn(anna, bots[0]) == 3 + 3);
            return;
        }
        // the other defending bot, who can't see the declarer's cards, can't tell that they are the top ones
        CHECK(received<MakeOffer>(anna).back().player_id() == bots[1]);
        CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_DECLINED);
        CHECK(table->dealId == deal);
    }
    SECTION("what the defenders surely take is accepted by every bot that is asked")
    {
        const auto answer = propose(0);
        CHECK(answer.offer() == Offer::OFFER_ACCEPTED);
        const auto answers = received<MakeOffer>(anna);
        CHECK(
            rng::count_if(answers, [](const MakeOffer& offer) { return offer.offer() == Offer::OFFER_ACCEPTED; })
            == (twoDefenders ? 2 : 1));
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, bots[0]) == 3);
    }
}

TEST_CASE("practice bots propose to each other in open play", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    const auto declarer = bots[0];
    const auto whister = bots[1];
    // Ten spades, 3 tricks left, on the bots' turn. Declarer on the move holds the top diamonds with 7 tricks taken
    // and sweeps; otherwise the whister holds them and leads, and the contract fails. Anna may only watch.
    const auto resume = [&](const bool declarerLeads, const bool annaWhists) {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, declarer, whister, anna.id, false);
            table->player(anna.id).whistingChoice = annaWhists ? PREF_WHIST : PREF_PASS;
            if (declarerLeads) {
                std::swap(table->player(declarer).hand, table->player(whister).hand);
                table->player(declarer).tricksTaken = 7;
                table->player(whister).tricksTaken = 0;
                table->player(anna.id).tricksTaken = 0;
            } else {
                table->forehandId = whister;
                table->whoseTurnPlayerId = whister;
            }
        }()));
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(anna, pause);
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(anna, pause);
        test.run(test.server.deals.on_empty());
    };
    const auto deal = table->dealId;
    const auto offersBefore = received<MakeOffer>(anna).size();

    SECTION("the declaring bot offers its sweep and the defending bot accepts")
    {
        resume(true, false);
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() >= offersBefore + 2);
        CHECK(offers[offersBefore].player_id() == declarer);
        CHECK(offers[offersBefore].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[offersBefore].tricks() == 3);
        CHECK(offers[offersBefore + 1].player_id() == whister);
        CHECK(offers[offersBefore + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, declarer) == 10);
    }
    SECTION("the defending bot offers the failed contract and the declaring bot accepts")
    {
        resume(false, false);
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() >= offersBefore + 2);
        CHECK(offers[offersBefore].player_id() == whister);
        CHECK(offers[offersBefore].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[offersBefore].tricks() == 0);
        CHECK(offers[offersBefore + 1].player_id() == declarer);
        CHECK(offers[offersBefore + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, declarer) == 3);
    }
    SECTION("a human who also whists must agree before a bot offer settles")
    {
        resume(true, true);
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() > offersBefore);
        CHECK(offers[offersBefore].player_id() == declarer);
        CHECK(offers[offersBefore].offer() == Offer::OFFER_REQUESTED);
        CHECK(table->dealId == deal);
        auto accept = makeFrom<MakeOffer>(anna.id);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, accept);
        test.run(test.server.deals.on_empty());
        CHECK(received<MakeOffer>(anna).back().offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, declarer) == 10);
    }
    SECTION("a human co-whister can decline the defending bot's offer and the bot plays on")
    {
        resume(false, true);
        const auto offers = received<MakeOffer>(anna);
        REQUIRE(offers.size() >= offersBefore + 2);
        CHECK(offers[offersBefore].player_id() == whister);
        CHECK(offers[offersBefore].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[offersBefore + 1].player_id() == declarer);
        CHECK(offers[offersBefore + 1].offer() == Offer::OFFER_ACCEPTED);
        CHECK(table->dealId == deal);
        const auto played = received<PlayCard>(anna).size();
        const auto answered = received<MakeOffer>(anna).size();
        auto decline = makeFrom<MakeOffer>(anna.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(anna, decline);
        test.run(test.server.deals.on_empty());
        const auto after = received<MakeOffer>(anna);
        REQUIRE(after.size() > answered);
        CHECK(after[answered].offer() == Offer::OFFER_DECLINED);
        CHECK(received<PlayCard>(anna).size() > played);
        CHECK(table->dealId == deal);
        // Nothing can change the result anymore, so the declaring bot, on its turn, offers it (the failed contract)
        // even though it doesn't meet its goal; anna, who declined only once, is asked again.
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == declarer);
        CHECK(table->practiceOffer->request.tricks() == 0);
    }
}

TEST_CASE("practice proposal needs the active human defender too", "[practice]")
{
    const auto midTrick = GENERATE(false, true);
    CAPTURE(midTrick);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    test.run(stdx::starts_on(table->sch, prepareTenAgainstTwo(*table, anna.id, botId, boris.id, midTrick)));
    const auto deal = table->dealId;
    const auto offersBefore = received<MakeOffer>(boris).size();

    test.send(anna, makeProposal(anna.id, 0));
    test.run(test.server.deals.on_empty());
    for (const auto* client : {&anna, &boris}) {
        const auto offers = received<MakeOffer>(*client);
        REQUIRE(offers.size() >= offersBefore + 2);
        CHECK(offers.back().player_id() == botId);
        CHECK(offers.back().offer() == Offer::OFFER_ACCEPTED);
    }
    // The bot agrees, but the human who also defends hasn't yet.
    CHECK(table->dealId == deal);

    CHECK(table->dealId == deal);
    auto accept = makeFrom<MakeOffer>(boris.id);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    test.send(boris, accept);
    test.run(test.server.deals.on_empty());
    CHECK(table->dealId == deal + 1);
    for (const auto* client : {&anna, &boris}) {
        CHECK(takenIn(*client, anna.id) == 3);
        CHECK(takenIn(*client, botId) == 5);
        CHECK(takenIn(*client, boris.id) == 2);
    }
}

TEST_CASE("practice all-pass concession in one-bot two-human game", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->tableOrder = {anna.id, boris.id, botId};
        table->whoseTurnPlayerId = anna.id;
        table->forehandId = anna.id;
        table->passGame.now = true;
        table->passGame.round = 1;
        table->passGame.update();
        table->trump.clear();
        table->trick.clear();
        table->practiceOffer.reset();
        for (auto& player : table->players | rv::values) {
            player.bid = PREF_PASS;
            player.tricksTaken = player.id == anna.id ? 1 : 0;
        }
        co_return;
    }()));
    const auto deal = table->dealId;

    // Non-turn player and non-zero tricks are rejected.
    const auto borisRefusals = received<GamePauseState>(boris).size();
    test.send(boris, makeProposal(boris.id, 0));
    REQUIRE(received<GamePauseState>(boris).size() == borisRefusals + 1);
    CHECK(received<GamePauseState>(boris).back().blocked_method() == "MakeOffer");
    const auto annaRefusals = received<GamePauseState>(anna).size();
    test.send(anna, makeProposal(anna.id, 1));
    REQUIRE(received<GamePauseState>(anna).size() == annaRefusals + 1);
    CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
    CHECK(table->dealId == deal);

    const auto annaOffersBefore = received<MakeOffer>(anna).size();
    const auto borisOffersBefore = received<MakeOffer>(boris).size();
    test.send(anna, makeProposal(anna.id, 0));
    test.run(test.server.deals.on_empty());
    CHECK(table->dealId == deal + 1);
    for (const auto* client : {&anna, &boris}) {
        const auto offers = received<MakeOffer>(*client);
        REQUIRE(offers.size() == (client == &anna ? annaOffersBefore : borisOffersBefore) + 1);
        CHECK(offers.back().player_id() == anna.id);
        CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
        CHECK(takenIn(*client, anna.id) == 10);
    }
}

TEST_CASE("practice open 6-9 contract offers between two humans with passive bot", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    const auto setupOpenSeven = [&](const PlayerId& turn) -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, boris.id, botId, false);
        table->player(anna.id).bid = "7♠";
        table->player(anna.id).tricksTaken = 0;
        table->player(boris.id).tricksTaken = 0;
        table->player(botId).tricksTaken = 0;
        table->player(botId).whistingChoice = PREF_PASS;
        table->player(boris.id).howToPlayChoice = PREF_OPENLY;
        table->whoseTurnPlayerId = turn;
        co_return;
    };

    SECTION("human declarer reveals hand to human whister and settles on accept")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await setupOpenSeven(anna.id);
            table->player(anna.id).hand = {"9_of_diamonds", "10_of_diamonds", "ace_of_diamonds"};
            table->player(boris.id).hand = {"jack_of_diamonds", "queen_of_diamonds", "king_of_diamonds"};
            co_return;
        }()));
        const auto deal = table->dealId;
        const auto annaCardsBefore = received<DealCards>(anna).size();
        const auto borisInboxBefore = boris.inbox.size();

        test.send(anna, makeProposal(anna.id, 7));
        REQUIRE(table->practiceOffer);
        CHECK(table->practiceRevealedPlayer == anna.id);
        CHECK(received<DealCards>(anna).size() == annaCardsBefore);
        auto borisDealAt = boris.inbox.size();
        auto borisOfferAt = boris.inbox.size();
        for (auto i = borisInboxBefore; i < boris.inbox.size(); ++i) {
            if (boris.inbox[i].method() == "DealCards" and borisDealAt == boris.inbox.size()) { borisDealAt = i; }
            if (boris.inbox[i].method() == "MakeOffer" and borisOfferAt == boris.inbox.size()) { borisOfferAt = i; }
        }
        REQUIRE(borisDealAt < borisOfferAt);
        CHECK(received<DealCards>(boris).back().player_id() == anna.id);

        auto decline = makeFrom<MakeOffer>(boris.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(boris, decline);
        CHECK_FALSE(table->practiceOffer);
        CHECK(table->dealId == deal);

        // A second offer on the same turn is rejected.
        const auto annaRefusals = received<GamePauseState>(anna).size();
        test.send(anna, makeProposal(anna.id, 7));
        CHECK_FALSE(table->practiceOffer);
        REQUIRE(received<GamePauseState>(anna).size() == annaRefusals + 1);
        CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");

        // Complete one trick so anna leads again; she can offer without re-sending DealCards.
        test.send(anna, makePlayCard(anna.id, "ace_of_diamonds"));
        test.send(boris, makePlayCard(botId, "7_of_hearts"));
        test.send(boris, makePlayCard(boris.id, "jack_of_diamonds"));
        REQUIRE(table->whoseTurnId() == anna.id);

        const auto borisCardsBeforeSecond = received<DealCards>(boris).size();
        test.send(anna, makeProposal(anna.id, 6));
        REQUIRE(table->practiceOffer);
        CHECK(received<DealCards>(boris).size() == borisCardsBeforeSecond);

        auto accept = makeFrom<MakeOffer>(boris.id);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(boris, accept);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 7);
        CHECK(takenIn(boris, boris.id) == 3);
    }

    SECTION("human whister can propose on passive bot turn and re-propose on next turn")
    {
        test.run(stdx::starts_on(table->sch, setupOpenSeven(botId)));
        const auto deal = table->dealId;

        test.send(boris, makeProposal(boris.id, 6));
        REQUIRE(table->practiceOffer);
        auto decline = makeFrom<MakeOffer>(anna.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(anna, decline);
        CHECK_FALSE(table->practiceOffer);
        CHECK(table->dealId == deal);

        // A second offer on the same turn is rejected.
        const auto borisRefusals = received<GamePauseState>(boris).size();
        test.send(boris, makeProposal(boris.id, 7));
        CHECK_FALSE(table->practiceOffer);
        REQUIRE(received<GamePauseState>(boris).size() == borisRefusals + 1);
        CHECK(received<GamePauseState>(boris).back().blocked_method() == "MakeOffer");

        // Playing a card resets the turn limit.
        test.send(boris, makePlayCard(botId, "7_of_hearts"));
        REQUIRE(table->whoseTurnId() == boris.id);

        test.send(boris, makeProposal(boris.id, 7));
        REQUIRE(table->practiceOffer);
        decline.set_decline_for_deal(true);
        test.send(anna, decline);
        CHECK(table->defenderOffersBlocked);
        test.send(boris, makeProposal(boris.id, 7));
        REQUIRE(received<GamePauseState>(boris).size() == borisRefusals + 2);
        CHECK(received<GamePauseState>(boris).back().blocked_method() == "MakeOffer");
    }
}

TEST_CASE("practice misere offers in one-bot two-human game", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });

    SECTION("one human whister allows declarer offer on first misere turn")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, anna.id, boris.id, botId, false);
            table->player(anna.id).bid = PREF_MISER;
            table->player(anna.id).tricksTaken = 0;
            table->player(boris.id).tricksTaken = 0;
            table->player(botId).tricksTaken = 0;
            table->player(botId).whistingChoice = PREF_PASS;
            table->trump.clear();
            table->isDeclarerFirstMiserTurn = true;
            table->whoseTurnPlayerId = anna.id;
            co_return;
        }()));
        const auto deal = table->dealId;
        const auto miserBefore = received<MiserCards>(boris).size();
        test.send(anna, makeProposal(anna.id, 0));
        REQUIRE(table->practiceOffer);
        CHECK(received<DealCards>(boris).back().player_id() == anna.id);
        CHECK(received<MiserCards>(boris).size() == miserBefore + 1);

        auto accept = makeFrom<MakeOffer>(boris.id);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(boris, accept);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 0);
        CHECK(takenIn(boris, boris.id) == 10);
    }

    SECTION("a reconnecting player is told that the declarer's hand is shown")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, anna.id, boris.id, botId, false);
            table->player(anna.id).bid = PREF_MISER;
            table->player(anna.id).tricksTaken = 0;
            table->player(boris.id).tricksTaken = 0;
            table->player(botId).tricksTaken = 0;
            table->player(botId).whistingChoice = PREF_PASS;
            table->trump.clear();
            table->isDeclarerFirstMiserTurn = true;
            table->whoseTurnPlayerId = anna.id;
            co_return;
        }()));
        test.send(anna, makeProposal(anna.id, 0));
        REQUIRE(table->practiceOffer);
        auto& annaBack = test.auth("anna");
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(received<GameState>(annaBack).empty());
        CHECK(received<GameState>(annaBack).back().has_hand_revealed());
        CHECK(received<GameState>(annaBack).back().hand_revealed());
        auto& borisBack = test.auth("boris");
        test.run(test.server.deals.on_empty());
        REQUIRE_FALSE(received<GameState>(borisBack).empty());
        CHECK(received<GameState>(borisBack).back().has_hand_revealed());
        CHECK_FALSE(received<GameState>(borisBack).back().hand_revealed());
        CHECK(rng::any_of(received<DealCards>(borisBack), [&](const DealCards& cards) {
            return cards.player_id() == anna.id and cards.cards_size() > 0;
        }));
    }

    SECTION("human defender proposes in two-whister misere with human declarer")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, anna.id, boris.id, botId, false);
            table->player(anna.id).bid = PREF_MISER;
            table->player(anna.id).tricksTaken = 0;
            table->player(boris.id).tricksTaken = 4;
            table->player(botId).tricksTaken = 3;
            table->trump.clear();
            table->isDeclarerFirstMiserTurn = false;
            table->whoseTurnPlayerId = boris.id;
            co_return;
        }()));
        const auto deal = table->dealId;
        test.send(boris, makeProposal(boris.id, 0));
        REQUIRE(table->practiceOffer);
        // the defending bot is asked too and has agreed; the declarer's answer is what the deal waits for
        CHECK(table->practiceOffer->waiting == std::vector<Player::Id>{anna.id});
        const auto botAnswers = received<MakeOffer>(boris);
        REQUIRE(botAnswers.size() >= 2);
        CHECK(botAnswers.back().player_id() == botId);
        CHECK(botAnswers.back().offer() == Offer::OFFER_ACCEPTED);
        auto accept = makeFrom<MakeOffer>(anna.id);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, accept);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, anna.id) == 0);
        // boris holds the top diamonds, which the others can't beat or trump: the three tricks left are his
        CHECK(takenIn(anna, boris.id) == 4 + 3);
        CHECK(takenIn(anna, botId) == 3);
    }
}

TEST_CASE("practice two-whister ten-game with bot declarer and two humans", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });

    SECTION("bot declarer offer waits for both humans")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, botId, anna.id, boris.id, false);
            std::swap(table->player(botId).hand, table->player(anna.id).hand);
            table->player(botId).tricksTaken = 7;
            table->player(anna.id).tricksTaken = 0;
            table->player(boris.id).tricksTaken = 0;
            table->whoseTurnPlayerId = botId;
            co_return;
        }()));
        const auto deal = table->dealId;
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(anna, pause);
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(anna, pause);
        test.run(test.server.deals.on_empty());

        REQUIRE(table->practiceOffer);
        CHECK(table->practiceOffer->request.player_id() == botId);
        CHECK(table->practiceOffer->request.tricks() == 3);
        CHECK(received<DealCards>(anna).back().player_id() == botId);
        CHECK(received<DealCards>(boris).back().player_id() == botId);

        auto accept = makeFrom<MakeOffer>(anna.id);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(anna, accept);
        REQUIRE(table->practiceOffer);
        CHECK(table->dealId == deal);

        auto borisAccept = makeFrom<MakeOffer>(boris.id);
        borisAccept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(boris, borisAccept);
        test.run(test.server.deals.on_empty());
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(anna, botId) == 10);
    }

    SECTION("human defender offer to bot declarer requires human co-defender and keeps turn cap")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, botId, anna.id, boris.id, false);
            table->tableOrder = {anna.id, botId, boris.id};
            table->forehandId = anna.id;
            table->whoseTurnPlayerId = anna.id;
            co_return;
        }()));
        const auto deal = table->dealId;
        const auto offersBefore = received<MakeOffer>(boris).size();
        test.send(anna, makeProposal(anna.id, 0));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->practiceOffer);
        CHECK(table->dealId == deal);
        const auto borisOffers = received<MakeOffer>(boris);
        REQUIRE(borisOffers.size() >= offersBefore + 2);
        CHECK(borisOffers.back().player_id() == botId);
        CHECK(borisOffers.back().offer() == Offer::OFFER_ACCEPTED);

        auto decline = makeFrom<MakeOffer>(boris.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(boris, decline);
        CHECK_FALSE(table->practiceOffer);

        const auto annaRefusals = received<GamePauseState>(anna).size();
        test.send(anna, makeProposal(anna.id, 0));
        REQUIRE(received<GamePauseState>(anna).size() == annaRefusals + 1);
        CHECK(received<GamePauseState>(anna).back().blocked_method() == "MakeOffer");
    }
}

TEST_CASE("practice human declarer proposes against bot whister and passive human", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto botId = *rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(*table, anna.id, botId, boris.id, false);
        table->player(anna.id).bid = "7♠";
        table->player(boris.id).whistingChoice = PREF_PASS;
        table->player(botId).howToPlayChoice = PREF_OPENLY;
        co_return;
    }()));
    const auto deal = table->dealId;
    const auto borisCardsBefore = received<DealCards>(boris).size();
    test.send(anna, makeProposal(anna.id, 0));
    test.run(test.server.deals.on_empty());
    const auto borisCards = received<DealCards>(boris);
    CHECK(
        rng::any_of(borisCards | rv::drop(borisCardsBefore), [&](const auto& d) { return d.player_id() == anna.id; }));
    CHECK(received<MakeOffer>(boris).back().player_id() == botId);
    CHECK(received<MakeOffer>(boris).back().offer() == Offer::OFFER_ACCEPTED);
    CHECK(table->dealId == deal + 1);
    CHECK(takenIn(anna, anna.id) == 3);
    CHECK(takenIn(boris, botId) == 5);
}

namespace {

// The solo player of a practice table makes a legal decision of theirs, on behalf of the hand whose turn it is: they
// pass, whist and play closed, and play the first card that follows the rules
auto practiceMove(TestServer& test, Client& client, const Table& table) -> void
{
    if (table.practiceOffer) {
        auto response = makeFrom<MakeOffer>(client.id);
        response.set_offer(Offer::OFFER_DECLINED);
        response.set_proposal_id(table.practiceOffer->request.proposal_id());
        test.send(client, response);
        return;
    }
    using enum GameStage;
    const auto turn = PlayerId{table.whoseTurnId()};
    switch (table.stage) {
    case BIDDING: test.send(client, makeBidding(turn, PREF_PASS)); return;
    case WHISTING: {
        auto move = makeFrom<Whisting>(turn);
        move.set_choice(PREF_WHIST);
        test.send(client, move);
        return;
    }
    case HOW_TO_PLAY: {
        auto move = makeFrom<HowToPlay>(turn);
        move.set_choice("Closed");
        test.send(client, move);
        return;
    }
    case PLAYING: {
        const auto& hand = table.player(turn).hand;
        REQUIRE_FALSE(hand.empty());
        const auto lead = not table.talon.current.empty() ? cardSuit(table.talon.current)
            : not table.trick.empty()                     ? cardSuit(table.trick.front().name)
                                                          : std::string{};
        const auto legal = bot::legalCards(hand | rng::to_vector, lead, table.trump);
        REQUIRE_FALSE(legal.empty());
        test.send(client, makePlayCard(turn, legal.front()));
        return;
    }
    case UNKNOWN:
    case TALON_PICKING:
    case WITHOUT_TALON:
    case GameStage_INT_MIN_SENTINEL_DO_NOT_USE_:
    case GameStage_INT_MAX_SENTINEL_DO_NOT_USE_: FAIL("not a decision of the player: " << GameStage_Name(table.stage));
    }
}

// What a move changes: the bots have moved when this is the same, but for the player's turn
[[nodiscard]] auto practiceProgress(const Table& table)
{
    auto cards = 0uz;
    auto offered = 0uz;
    for (const auto& player : table.players | rv::values) {
        cards += std::size(player.hand);
        offered += static_cast<std::size_t>(player.offeredThisTurn);
    }
    return std::tuple{
        table.dealId,
        table.stage,
        PlayerId{table.whoseTurnId()},
        std::size(table.trick),
        cards,
        table.practiceOffer.has_value(),
        offered};
}

// The player of a practice game with two bots takes the talon: ten without trumps outbids the bots, in this deal or
// in one of the next
auto takeTalonInPractice(TestServer& test, Client& client, const Table& table) -> void
{
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    const auto isTalonOfPlayer
        = [&] { return table.stage == GameStage::TALON_PICKING and table.whoseTurnId() == client.id; };
    for (auto round = 0; round < 200; ++round) {
        settle();
        REQUIRE(table.stage != GameStage::UNKNOWN);
        if (isTalonOfPlayer()) { break; }
        if (table.stage == GameStage::BIDDING and not table.practiceOffer) {
            test.send(client, makeBidding(client.id, PREF_TEN));
            settle();
            if (table.stage == GameStage::BIDDING and table.whoseTurnId() == client.id) {
                test.send(client, makeBidding(client.id, PREF_PASS));
            }
            continue;
        }
        practiceMove(test, client, table);
    }
    settle();
    REQUIRE(isTalonOfPlayer());
}

// Odds of the discard: the cards of a request in any order, or none
[[nodiscard]] auto discardOf(const DecisionOdds& odds) -> std::vector<CardName>
{
    auto result = std::vector<CardName>(odds.discard_cards().begin(), odds.discard_cards().end());
    rng::sort(result);
    return result;
}

[[nodiscard]] auto requestDecisionOdds(const std::vector<CardName>& cards) -> RequestDecisionOdds
{
    auto result = RequestDecisionOdds{};
    for (const auto& card : cards) { result.add_discard_cards(card); }
    return result;
}

} // namespace

TEST_CASE("decision odds are sent only in two-bot games", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    subscribe(data, {"anna"});
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    // 1-bot practice (2 humans + 1 bot): no DecisionOdds
    test.send(anna, makePartyInvite(anna.id, boris.id));
    test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    settle();
    const auto table1 = test.tableOf("anna");
    REQUIRE(table1->phase() == TablePhase::Game);
    CHECK(received<DecisionOdds>(anna).empty());
    CHECK(received<DecisionOdds>(boris).empty());

    // 2-bot practice (1 human + 2 bots): DecisionOdds sent and RequestDecisionOdds works in TALON_PICKING
    test.send(anna, makeFrom<LeaveParty>(anna.id));
    settle();
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    const auto table2 = test.tableOf("anna");
    REQUIRE(table2->phase() == TablePhase::Game);
    REQUIRE_FALSE(received<DecisionOdds>(anna).empty());
    CHECK(received<DecisionOdds>(anna).back().stage() == GameStage::BIDDING);

    takeTalonInPractice(test, anna, *table2);
    const auto hand = std::vector<CardName>(table2->player(anna.id).hand.begin(), table2->player(anna.id).hand.end());
    REQUIRE(std::size(hand) == 12U);
    test.send(anna, requestDecisionOdds({hand[0], hand[1]}));
    settle();
    const auto allOdds = received<DecisionOdds>(anna);
    REQUIRE_FALSE(allOdds.empty());
    CHECK(allOdds.back().stage() == GameStage::TALON_PICKING);
    auto expected = std::vector<CardName>{hand[0], hand[1]};
    rng::sort(expected);
    CHECK(discardOf(allOdds.back()) == expected);
    const auto& options = allOdds.back().options();
    REQUIRE(std::ranges::any_of(options, &DecisionOddsOption::best));
    for (const auto& option : options) {
        CHECK(option.has_reason() == option.best());
        CHECK(option.reason() == (option.best() ? ODDS_REASON_EXPECTED_SCORE : ODDS_REASON_NONE));
    }
}

TEST_CASE("decision odds require a subscription on login", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    const auto table = test.tableOf("anna");
    REQUIRE(table->phase() == TablePhase::Game);
    CHECK_FALSE(table->isDecisionOddsActive());
    REQUIRE_FALSE(received<PartyState>(anna).empty());
    CHECK_FALSE(received<PartyState>(anna).back().decision_odds_enabled());
    takeTalonInPractice(test, anna, *table);
    const auto hand = std::vector<CardName>(table->player(anna.id).hand.begin(), table->player(anna.id).hand.end());
    REQUIRE(hand.size() == 12U);
    test.send(anna, requestDecisionOdds({}));
    test.send(anna, requestDecisionOdds({hand[0], hand[1]}));
    settle();
    CHECK(table->oddsJobs == 0);
    CHECK(received<DecisionOdds>(anna).empty());

    test.run(test.server.shared.setUserFlag(anna.id, UserFlag::FLAG_SUBSCRIPTION, true, anna.id));
    auto& subscribed = test.auth("anna");
    settle();
    CHECK(table->player(anna.id).subscription);
    // the game started without the odds and is recorded: it doesn't get them
    CHECK_FALSE(table->isDecisionOddsActive());
    REQUIRE_FALSE(received<GameState>(subscribed).empty());
    CHECK_FALSE(received<GameState>(subscribed).back().decision_odds_enabled());
    CHECK(received<DecisionOdds>(subscribed).empty());
}

TEST_CASE("decision odds end with the subscription on login", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    const auto table = test.tableOf("anna");
    REQUIRE(table->phase() == TablePhase::Game);
    CHECK(table->isDecisionOddsActive());
    REQUIRE_FALSE(received<DecisionOdds>(anna).empty());
    takeTalonInPractice(test, anna, *table);
    const auto hand = std::vector<CardName>(table->player(anna.id).hand.begin(), table->player(anna.id).hand.end());
    REQUIRE(hand.size() == 12U);

    test.run(test.server.shared.setUserFlag(anna.id, UserFlag::FLAG_SUBSCRIPTION, false, anna.id));
    CHECK(table->isDecisionOddsActive()); // changes take effect on the next login
    auto& unsubscribed = test.auth("anna");
    settle();
    CHECK_FALSE(table->player(anna.id).subscription);
    CHECK_FALSE(table->isDecisionOddsActive());
    REQUIRE_FALSE(received<GameState>(unsubscribed).empty());
    CHECK_FALSE(received<GameState>(unsubscribed).back().decision_odds_enabled());
    const auto jobs = table->oddsJobs;
    test.send(unsubscribed, requestDecisionOdds({}));
    test.send(unsubscribed, requestDecisionOdds({hand[0], hand[1]}));
    settle();
    CHECK(table->oddsJobs == jobs);
    CHECK(received<DecisionOdds>(unsubscribed).empty());
}

TEST_CASE("unavailable decision odds finish the accepted request", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    const auto table = test.tableOf("anna");
    takeTalonInPractice(test, anna, *table);
    const auto hand = std::vector<CardName>(table->player(anna.id).hand.begin(), table->player(anna.id).hand.end());
    REQUIRE(hand.size() == 12U);

    for (const auto& [result, index] :
         {std::pair{Table::OddsTestResult::Throw, 1uz}, std::pair{Table::OddsTestResult::Empty, 2uz}}) {
        table->oddsTestResult = result;
        const auto cards = std::vector<CardName>{hand[0], hand[index]};
        auto expected = cards;
        rng::sort(expected);
        const auto before = received<DecisionOdds>(anna).size();
        test.send(anna, requestDecisionOdds(cards));
        settle();
        const auto sent = received<DecisionOdds>(anna);
        REQUIRE(sent.size() == before + 1);
        CHECK(sent.back().player_id() == anna.id);
        CHECK(sent.back().stage() == GameStage::TALON_PICKING);
        CHECK(sent.back().options_size() == 0);
        CHECK(sent.back().recommended_discard_size() == 0);
        CHECK(discardOf(sent.back()) == expected);
        CHECK_FALSE(table->isOddsRunning);
        CHECK(test.server.oddsRunning == 0);
        const auto jobs = table->oddsJobs;
        test.send(anna, requestDecisionOdds(cards));
        settle();
        CHECK(table->oddsJobs == jobs);
        CHECK(received<DecisionOdds>(anna).size() == sent.size());
    }
}

TEST_CASE("decision odds of a discard are worked out one at a time", "[practice][odds]")
{
    using namespace std::chrono;
    auto test = TestServer{};
    test.server.botSamples = 8;
    test.server.oddsSpacing = 500ms;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    const auto table = test.tableOf("anna");
    REQUIRE(table != nullptr);
    REQUIRE(table->isDecisionOddsActive());
    takeTalonInPractice(test, anna, *table);

    const auto hand = std::vector<CardName>(table->player(anna.id).hand.begin(), table->player(anna.id).hand.end());
    REQUIRE(std::size(hand) == 12U);
    const auto sorted = [](std::vector<CardName> cards) {
        rng::sort(cards);
        return cards;
    };
    const auto discardOdds = [&] {
        auto result = std::vector<DecisionOdds>{};
        for (auto& odds : received<DecisionOdds>(anna)) {
            if (odds.stage() == GameStage::TALON_PICKING and odds.discard_cards_size() != 0) {
                result.push_back(std::move(odds));
            }
        }
        return result;
    };

    // The largest request that can be right fits the limit of the server
    CHECK(requestDecisionOdds({"queen_of_diamonds", "queen_of_spades"}).ByteSizeLong() <= 64U);

    // Changes of the selection in a row: the first starts, the latest waits for it and for the spacing, and the ones
    // in between are never worked out. The odds of the turn itself, worked out as it began, are spaced apart too.
    std::this_thread::sleep_until(table->oddsNotBefore);
    auto jobs = table->oddsJobs;
    const auto start = steady_clock::now();
    test.run(
        test.dispatch(anna, requestDecisionOdds({hand[0], hand[1]})),
        test.dispatch(anna, requestDecisionOdds({hand[0], hand[2]})),
        test.dispatch(anna, requestDecisionOdds({hand[1], hand[2]})),
        test.dispatch(anna, requestDecisionOdds({hand[2], hand[3]})));
    settle();
    CHECK(steady_clock::now() - start >= test.server.oddsSpacing);
    CHECK(table->oddsNotBefore >= table->oddsStartedAt + test.server.oddsSpacing);
    CHECK(table->oddsJobs == jobs + 2);
    CHECK_FALSE(table->isOddsRunning);
    auto sent = discardOdds();
    REQUIRE_FALSE(sent.empty());
    CHECK(std::size(sent) <= 2U); // the first, if it was done before the next request came
    CHECK(discardOf(sent.back()) == sorted({hand[2], hand[3]}));
    REQUIRE(table->stage == GameStage::TALON_PICKING);

    // The same selection again, and requests that aren't right, start nothing
    auto notInHand = CardName{};
    for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS, PREF_SPADES}) {
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            if (auto card = fmt::format("{}_of_{}", rank, suit); not rng::contains(hand, card)) { notInHand = card; }
        }
    }
    jobs = table->oddsJobs;
    const auto sentBefore = std::size(sent);
    test.send(anna, requestDecisionOdds({hand[2], hand[3]}));
    test.send(anna, requestDecisionOdds({hand[3], hand[2]}));
    test.send(anna, requestDecisionOdds({hand[0], hand[1], hand[2]}));
    test.send(anna, requestDecisionOdds({hand[0]}));
    test.send(anna, requestDecisionOdds({hand[0], hand[0]}));
    test.send(anna, requestDecisionOdds({hand[0], notInHand}));
    test.send(anna, requestDecisionOdds({hand[0], "joker"}));
    auto oversized = std::vector<CardName>{};
    for (auto i = 0; i < 1000; ++i) { oversized.push_back(hand[static_cast<std::size_t>(i % 2)]); }
    test.send(anna, requestDecisionOdds(oversized));
    settle();
    CHECK(table->oddsJobs == jobs);
    CHECK(std::size(discardOdds()) == sentBefore);

    // Another selection is worked out, the spacing being over
    std::this_thread::sleep_until(table->oddsNotBefore);
    test.send(anna, requestDecisionOdds({hand[4], hand[5]}));
    settle();
    CHECK(table->oddsJobs == jobs + 1);
    sent = discardOdds();
    REQUIRE(std::size(sent) == sentBefore + 1);
    CHECK(discardOf(sent.back()) == sorted({hand[4], hand[5]}));

    // Reconnections in a row work the same turn out again, each no sooner than the spacing after the one before:
    // one longer than a reconnection takes here
    table->oddsSpacing = 2500ms;
    jobs = table->oddsJobs;
    auto* last = &test.auth("anna");
    settle();
    REQUIRE(table->oddsJobs == jobs + 1);
    const auto firstStart = table->oddsStartedAt;
    last = &test.auth("anna");
    settle();
    CHECK(table->oddsJobs == jobs + 2);
    CHECK(table->oddsStartedAt - firstStart >= table->oddsSpacing);
    CHECK_FALSE(table->isOddsRunning);
    const auto afterReconnect = received<DecisionOdds>(*last);
    REQUIRE_FALSE(afterReconnect.empty());
    CHECK(afterReconnect.back().stage() == GameStage::TALON_PICKING);
}

TEST_CASE("decision odds of new practice games are spaced apart", "[practice][odds]")
{
    using namespace std::chrono;
    auto test = TestServer{};
    test.server.botSamples = 8;
    test.server.oddsSpacing = 300ms;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    const auto table = test.tableOf("anna");
    REQUIRE(table != nullptr);
    REQUIRE(table->oddsJobs == 1U); // the player acts in every deal, the first one included

    // Leaving and starting again makes new turns without a move: each game's odds wait as the same turn's would
    for (auto i = 0; i < 3; ++i) {
        const auto notBefore = table->oddsNotBefore;
        const auto jobs = table->oddsJobs;
        test.send(anna, makeFrom<LeaveParty>(anna.id));
        test.send(anna, makeFrom<StartPractice>(anna.id));
        settle();
        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(table->oddsJobs == jobs + 1);
        CHECK(table->oddsStartedAt >= notBefore);
        CHECK_FALSE(table->isOddsRunning);
    }
}

TEST_CASE("decision odds of all the tables take a share of the bot workers", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    test.server.maxOddsRunning = 1;
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    subscribe(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.run(
        test.dispatch(anna, makeFrom<StartPractice>(anna.id)),
        test.dispatch(boris, makeFrom<StartPractice>(boris.id)),
        test.dispatch(clara, makeFrom<StartPractice>(clara.id)));
    for (auto* client : {&anna, &boris, &clara}) { takeTalonInPractice(test, *client, *test.tableOf(client->name)); }
    CHECK(test.server.oddsRunningPeak == 1);
    CHECK(test.server.oddsRunning == 0);
    for (const auto* client : {&anna, &boris, &clara}) {
        INFO(client->name);
        CHECK_FALSE(received<DecisionOdds>(*client).empty());
        CHECK_FALSE(test.tableOf(client->name)->isOddsRunning);
    }
}

TEST_CASE("decision odds can be disabled for a two-bot practice game", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeFrom<AddBot>(anna.id));
    auto rc = makeReadyCheck(anna.id, ReadyCheckState::REQUESTED);
    rc.set_disable_decision_odds(true);
    test.send(anna, rc);
    settle();

    const auto table = test.tableOf("anna");
    REQUIRE(table != nullptr);
    REQUIRE(table->phase() == TablePhase::Game);
    CHECK_FALSE(table->isDecisionOddsActive());
    const auto partyStates = received<PartyState>(anna);
    REQUIRE_FALSE(partyStates.empty());
    CHECK(partyStates.back().kind() == PartyKind::PRACTICE);
    CHECK_FALSE(partyStates.back().decision_odds_enabled());
    CHECK(received<DecisionOdds>(anna).empty());

    takeTalonInPractice(test, anna, *table);
    const auto jobs = table->oddsJobs;
    const auto& hand = table->player(anna.id).hand;
    test.send(anna, requestDecisionOdds({*hand.begin(), *std::next(hand.begin())}));
    settle();
    CHECK(received<DecisionOdds>(anna).empty());
    CHECK(table->oddsJobs == jobs);

    // Leave to a fresh party and start again with odds enabled (default)
    test.send(anna, makeFrom<LeaveParty>(anna.id));
    settle();
    const auto table2 = test.tableOf("anna");
    REQUIRE(table2 != nullptr);
    REQUIRE(table2->kind == PartyKind::PARTY);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    settle();

    REQUIRE(table2->phase() == TablePhase::Game);
    CHECK(table2->isDecisionOddsActive());
    const auto enabledPartyStates = received<PartyState>(anna);
    REQUIRE_FALSE(enabledPartyStates.empty());
    CHECK(enabledPartyStates.back().kind() == PartyKind::PRACTICE);
    CHECK(enabledPartyStates.back().decision_odds_enabled());
    REQUIRE_FALSE(received<DecisionOdds>(anna).empty());
}

TEST_CASE("a practice reconnect restores the decision odds setting before odds", "[practice][odds]")
{
    for (const auto enabled : {false, true}) {
        auto test = TestServer{};
        test.server.botSamples = 8;
        addUser(test.server.shared.store.data, "anna");
        subscribe(test.server.shared.store.data, {"anna"});
        auto& anna = test.auth("anna");
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.send(anna, makeFrom<AddBot>(anna.id));
        auto ready = makeReadyCheck(anna.id, ReadyCheckState::REQUESTED);
        ready.set_disable_decision_odds(not enabled);
        test.send(anna, ready);
        test.run(test.server.deals.on_empty());

        auto& again = test.auth("anna");
        test.run(test.server.deals.on_empty());
        const auto states = received<GameState>(again);
        REQUIRE_FALSE(states.empty());
        CHECK(states.back().decision_odds_enabled() == enabled);
        const auto findMethod = [&](const std::string_view name) {
            return std::ranges::find_if(again.inbox, [&](const Message& msg) { return msg.method() == name; });
        };
        const auto state = findMethod(methodName<GameState>());
        const auto turn = findMethod(methodName<PlayerTurn>());
        REQUIRE(state != again.inbox.end());
        REQUIRE(turn != again.inbox.end());
        CHECK(turn < state);
        const auto odds = findMethod(methodName<DecisionOdds>());
        if (enabled) {
            REQUIRE(odds != again.inbox.end());
            CHECK(state < odds);
        } else {
            CHECK(odds == again.inbox.end());
        }
    }
}

TEST_CASE("bots join a forming party", "[practice][bot-party]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    const auto table = test.tableOf("anna");

    const auto friendOfAnna = [&] {
        test.send(clara, makeFrom<FriendsRequest>(clara.id));
        const auto snapshots = received<Friends>(clara);
        REQUIRE_FALSE(snapshots.empty());
        const auto& friends = snapshots.back();
        const auto it = std::ranges::find(friends.friends(), anna.id, &Friend::player_id);
        REQUIRE(it != friends.friends().end());
        return *it;
    };
    const auto addBot = [&] { test.send(anna, makeFrom<AddBot>(anna.id)); };

    SECTION("one bot waits for a third seat, and the next fills it")
    {
        addBot();
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(table->players.size() == 2);
        CHECK(friendOfAnna().party_size() == 2);
        CHECK(friendOfAnna().party_bot_count() == 1);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);

        auto& again = test.auth("anna");
        REQUIRE_FALSE(received<AuthResponse>(again).empty());
        const auto snapshot = received<AuthResponse>(again).back();
        REQUIRE(snapshot.kind() == PartyKind::PARTY);
        REQUIRE(snapshot.players_size() == 2);
        const auto firstBot = std::ranges::find_if(snapshot.players(), &PPlayer::bot);
        REQUIRE(firstBot != snapshot.players().end());
        CHECK(firstBot->player_name() == "Dealina");

        test.send(again, makeFrom<AddBot>(again.id));
        REQUIRE(table->players.size() == 3);
        CHECK(friendOfAnna().party_size() == 3);
        CHECK(friendOfAnna().party_bot_count() == 2);
        test.send(again, makeFrom<AddBot>(again.id)); // capacity
        REQUIRE(table->players.size() == 3);
        auto& full = test.auth("anna");
        REQUIRE_FALSE(received<AuthResponse>(full).empty());
        const auto fullSnapshot = received<AuthResponse>(full).back();
        REQUIRE(fullSnapshot.kind() == PartyKind::PARTY);
        REQUIRE(rng::count_if(fullSnapshot.players(), &PPlayer::bot) == 2);
        CHECK(rng::any_of(fullSnapshot.players(), [](const PPlayer& p) {
            return p.bot() and p.player_name() == "Vistera";
        }));
        test.send(full, makeReadyCheck(full.id, ReadyCheckState::REQUESTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->kind == PartyKind::PRACTICE);
    }

    SECTION("a friend asks to join a party that already has a bot")
    {
        addBot();
        test.send(boris, makePartyInvite(boris.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        const auto requests = received<PartyInvite>(anna);
        REQUIRE_FALSE(requests.empty());
        REQUIRE(requests.back().kind() == PartyInviteKind::JOIN_REQUEST);
        REQUIRE(requests.back().join_request_id() == 0); // legacy clients omit this ID
        test.send(anna, makePartyInvite(anna.id, boris.id, PartyInviteKind::JOIN_ACCEPTED));
        const auto invitations = received<PartyInvite>(boris);
        REQUIRE_FALSE(invitations.empty());
        REQUIRE(invitations.back().kind() == PartyInviteKind::JOIN_ACCEPTED);
        REQUIRE(invitations.back().join_request_id() == 0);
        test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
        REQUIRE(test.tableOf("boris") == table);
        REQUIRE(table->players.size() == 3);
        REQUIRE(table->kind == PartyKind::PARTY);
        CHECK(friendOfAnna().party_size() == 3);
        CHECK(friendOfAnna().party_bot_count() == 1);
    }

    // what the party of anna is, once boris has come to it in place of her second bot
    const auto checkPartyWithOneBot = [&](const Client& newcomer) {
        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(test.tableOf("boris") == table);
        REQUIRE(table->kind == PartyKind::PARTY);
        CHECK(
            rng::to<std::vector>(
                table->players | rv::keys | rv::filter([](const auto& id) { return id.starts_with("bot-"); }))
            == std::vector<PlayerId>{"bot-1"});
        CHECK(table->players.size() == 3);
        CHECK(friendOfAnna().party_size() == 3);
        CHECK(friendOfAnna().party_bot_count() == 1);
        const auto state = received<PartyState>(newcomer).back();
        CHECK(state.players_size() == 3);
        CHECK(rng::count_if(state.players(), &PPlayer::bot) == 1);
        // the two play with the bot that is left, once both are ready
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        CHECK(table->kind == PartyKind::PRACTICE);
    };
    const auto askAnna = [&] {
        test.send(boris, makePartyInvite(boris.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        REQUIRE(received<PartyInvite>(anna).back().kind() == PartyInviteKind::JOIN_REQUEST);
        test.send(anna, makePartyInvite(anna.id, boris.id, PartyInviteKind::JOIN_ACCEPTED));
        REQUIRE(received<PartyInvite>(boris).back().kind() == PartyInviteKind::JOIN_ACCEPTED);
        test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
    };

    SECTION("a friend who asks to join a party with two bots takes the place of the second one")
    {
        addBot();
        addBot();
        REQUIRE(table->players.size() == 3);
        const auto before = anna.inbox.size();
        askAnna();
        // the bot is gone before the friend comes
        auto told = std::vector<std::string>{};
        for (const auto& msg : anna.inbox | rv::drop(before)) {
            if (msg.method() == methodName<PlayerLeft>()) {
                told.push_back("left " + std::string{makeMethod<PlayerLeft>(msg)->player_id()});
            } else if (msg.method() == methodName<PlayerJoined>()) {
                told.push_back("joined " + std::string{makeMethod<PlayerJoined>(msg)->player_id()});
            }
        }
        CHECK(told == std::vector<std::string>{"left bot-2", "joined " + boris.id});
        CHECK(received<PlayerLeft>(boris).empty());
        checkPartyWithOneBot(boris);
    }

    SECTION("a friend invited to a party with two bots takes the place of the second one")
    {
        addBot();
        addBot();
        test.invite(anna, boris);
        test.invite(anna, clara); // only one of them comes
        CHECK(received<PartyInviteReply>(anna).empty());
        test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
        test.answer(anna, clara, PartyInviteState::INVITE_ACCEPTED);
        CHECK(received<PartyState>(clara).back().error() == PartyIsFull);
        REQUIRE(test.tableOf("clara") != table);
        checkPartyWithOneBot(boris);
    }

    SECTION("a friend with a bot leaves their party for the one of the other")
    {
        const auto borisTable = test.tableOf("boris");
        addBot();
        test.send(boris, makeFrom<AddBot>(boris.id));
        REQUIRE(borisTable->players.size() == 2);

        SECTION("invited")
        { test.join(anna, boris); }
        SECTION("having asked")
        { askAnna(); }
        SECTION("with two bots each")
        {
            addBot();
            test.send(boris, makeFrom<AddBot>(boris.id));
            askAnna();
        }
        CHECK(borisTable->phase() == TablePhase::Closed);
        checkPartyWithOneBot(boris);
    }

    SECTION("a player with another player at the table doesn't ask to join, and the third seat of two takes nobody")
    {
        test.join(boris, clara);
        test.send(boris, makeFrom<AddBot>(boris.id));
        addBot();
        test.send(boris, makePartyInvite(boris.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        CHECK(received<PartyInviteReply>(boris).back().error() == NotSolo);
        test.send(anna, makePartyInvite(anna.id, boris.id, PartyInviteKind::JOIN_REQUEST));
        CHECK(received<PartyInviteReply>(anna).back().error() == PartyIsFull);
        CHECK(table->players.size() == 2);
    }

    SECTION("a party with bots whose game has started takes nobody")
    {
        addBot();
        addBot();
        test.invite(anna, boris);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
        CHECK(received<PartyState>(boris).back().error() == InvitationExpired);
        CHECK(rng::count_if(table->players | rv::values, &Player::isBot) == 2);
        CHECK(test.tableOf("boris") != table);
    }

    SECTION("a human reconnects during a mixed ready check")
    {
        test.join(anna, boris);
        addBot();
        REQUIRE(table->players.size() == 3);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);

        auto& again = test.auth("boris");
        REQUIRE(test.tableOf("boris") == table);
        const auto checks = received<ReadyCheck>(again);
        REQUIRE(rng::any_of(checks, [](const ReadyCheck& check) {
            return check.player_id().empty() and check.state() == ReadyCheckState::REQUESTED;
        }));
        REQUIRE(rng::any_of(checks, [&](const ReadyCheck& check) {
            return check.player_id() == anna.id and check.state() == ReadyCheckState::ACCEPTED;
        }));
        auto botId = PlayerId{};
        for (const auto& player : table->players | rv::values) {
            if (player.isBot) { botId = player.id; }
        }
        REQUIRE_FALSE(botId.empty());
        REQUIRE(rng::any_of(checks, [&](const ReadyCheck& check) {
            return check.player_id() == botId and check.state() == ReadyCheckState::ACCEPTED;
        }));
        test.send(again, makeReadyCheck(again.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->kind == PartyKind::PRACTICE);
    }

    SECTION("abandoning mixed practice clears the game state")
    {
        test.join(anna, boris);
        addBot();
        test.readyCheck({&anna, &boris});
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        const auto prepare = [&]() -> task<> {
            table->passGame.update();
            table->scoreSheet[anna.id].dump = {7};
            co_return;
        };
        test.run(stdx::starts_on(table->sch, prepare()));
        test.leaveParty(boris);
        test.run(test.server.deals.on_empty());
        REQUIRE(table->kind == PartyKind::PARTY);
        CHECK(table->passGame.round == 0);
        CHECK_FALSE(table->passGame.now);
        CHECK(table->scoreSheet.empty());
        CHECK(table->lastDealScoreSheet.empty());
        CHECK(table->lastDealMmr.empty());
        addBot();
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        CHECK(table->passGame.round == 0);
        for (const auto& score : table->scoreSheet | rv::values) {
            CHECK(score.dump.empty());
            CHECK(score.pool.empty());
            CHECK(score.whists.empty());
        }
    }

    SECTION("a finished mixed practice returns to the same party")
    {
        test.join(anna, boris);
        addBot();
        test.readyCheck({&anna, &boris});
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        const auto prepare = [&]() -> task<> {
            for (const auto& id : table->players | rv::keys) { table->scoreSheet[id].pool = {ScoreTarget}; }
            co_return;
        };
        test.run(stdx::starts_on(table->sch, prepare()));
        const auto annaStates = received<PartyState>(anna).size();
        const auto borisStates = received<PartyState>(boris).size();
        for (auto move = 0; move < 120 and table->stage != GameStage::UNKNOWN; ++move) {
            auto& player = table->whoseTurnId() == boris.id ? boris : anna;
            practiceMove(test, player, *table);
            test.run(test.server.deals.on_empty());
        }
        REQUIRE(table->stage == GameStage::UNKNOWN);
        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        REQUIRE(finished.back().is_game_over());
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(test.tableOf("boris") == table);
        REQUIRE(table->players.size() == 3);
        for (const auto& [client, count] : {std::pair{&anna, annaStates}, std::pair{&boris, borisStates}}) {
            const auto states = received<PartyState>(*client);
            REQUIRE(states.size() > count);
            REQUIRE(states.back().kind() == PartyKind::PARTY);
            REQUIRE(states.back().players_size() == 3);
            CHECK(rng::count_if(states.back().players(), &PPlayer::bot) == 1);
        }
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->kind == PartyKind::PRACTICE);
    }

    SECTION("a bot joins two friends and both humans must confirm")
    {
        test.join(anna, boris);
        REQUIRE(table->players.size() == 2);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);
        CHECK(friendOfAnna().party_bot_count() == 0);
        addBot();
        REQUIRE(table->players.size() == 3);
        REQUIRE(table->kind == PartyKind::PARTY);
        CHECK(friendOfAnna().party_size() == 3);
        CHECK(friendOfAnna().party_bot_count() == 1);
        const auto started = test.server.shared.counters.gamesStarted.load();
        const auto deals = test.server.shared.counters.deals.load();
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-practice-party-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        test.server.shared.store.path = dir / "game.db";
        test.server.shared.saveDelay = 0ms;
        REQUIRE(storeGameData(test.server.shared.store.path, data));
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->phase() != TablePhase::Game);
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->kind == PartyKind::PRACTICE);
        CHECK(friendOfAnna().party_size() == 3);
        CHECK(friendOfAnna().party_bot_count() == 1);

        {
            auto annaBubble = makeFrom<SpeechBubble>(anna.id);
            annaBubble.set_text("hello");
            test.send(anna, annaBubble);
            const auto borisBubbles = received<SpeechBubble>(boris);
            REQUIRE(borisBubbles.size() == 1);
            CHECK(borisBubbles.back().player_id() == anna.id);
            CHECK(borisBubbles.back().text() == "hello");

            auto borisBubble = makeFrom<SpeechBubble>(boris.id);
            borisBubble.set_text("hi");
            test.send(boris, borisBubble);
            const auto annaBubbles = received<SpeechBubble>(anna);
            REQUIRE(annaBubbles.size() == 1);
            CHECK(annaBubbles.back().player_id() == boris.id);
            CHECK(annaBubbles.back().text() == "hi");
        }

        // Before either human acts, no hand other than the recipient's is sent.
        for (const auto* client : {&anna, &boris}) {
            const auto hands = received<DealCards>(*client);
            REQUIRE(hands.size() == 1);
            CHECK(hands.front().player_id() == client->id);
            CHECK(hands.front().cards_size() == 10);
            CHECK(toSet(hands.front().cards()) == table->player(client->id).hand);
        }

        // Finish a deal, not just the ready check, before checking unranked accounting.
        const auto targetDeal = table->dealId + 1;
        for (auto move = 0; move < 120 and table->dealId < targetDeal; ++move) {
            auto& player = table->whoseTurnId() == boris.id ? boris : anna;
            practiceMove(test, player, *table);
            test.run(test.server.deals.on_empty());
        }
        REQUIRE(table->dealId >= targetDeal);
        REQUIRE_FALSE(received<DealFinished>(anna).empty());
        CHECK(received<DealFinished>(anna).back().last_deal_mmr().empty());
        CHECK(test.server.shared.counters.gamesStarted == started);
        CHECK(test.server.shared.counters.deals == deals);
        CHECK(test.server.shared.store.currentSeasonGames(anna.id).games().empty());
        CHECK(test.server.shared.store.currentSeasonGames(boris.id).games().empty());
        // both humans have the game as practice, the bot has none, and it is in no season
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), test.server.shared.saves.on_empty()));
        const auto stored = loadGameData(test.server.shared.store.path);
        for (const auto& id : {anna.id, boris.id}) {
            const auto& games = userByPlayerId(std::as_const(stored), id)->get().games();
            REQUIRE(std::size(games) == 1);
            CHECK(games.Get(0).id() == table->gameId);
            CHECK(games.Get(0).game_type() == GameType::PRACTICE_GAME);
            CHECK(seasonMmr(stored, id, FirstSeasonId) == 0);
        }
        CHECK(std::empty(userByPlayerId(std::as_const(stored), clara.id)->get().games()));
        CHECK(std::size(stored.users()) == 3);
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        CHECK_FALSE(std::empty(game->deals()));

        const auto annaStates = received<PartyState>(anna).size();
        const auto borisStates = received<PartyState>(boris).size();
        const auto annaInboxBefore = anna.inbox.size();
        test.leaveParty(boris);
        test.run(test.server.deals.on_empty());
        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(test.tableOf("boris") != table);
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(table->players.size() == 2);
        std::optional<std::size_t> playerLeftIdx;
        std::optional<std::size_t> dealFinishedIdx;
        std::optional<std::size_t> partyStateIdx;
        for (auto i = annaInboxBefore; i < anna.inbox.size(); ++i) {
            const auto& msg = anna.inbox[i];
            if (msg.method() == methodName<PlayerLeft>()) {
                const auto left = makeMethod<PlayerLeft>(msg);
                REQUIRE(left);
                CHECK(left->player_id() == boris.id);
                playerLeftIdx = i;
            } else if (msg.method() == methodName<DealFinished>()) {
                const auto finished = makeMethod<DealFinished>(msg);
                REQUIRE(finished);
                CHECK(finished->is_game_over());
                dealFinishedIdx = i;
            } else if (msg.method() == methodName<PartyState>()) {
                partyStateIdx = i;
            }
        }
        REQUIRE(playerLeftIdx);
        REQUIRE(dealFinishedIdx);
        REQUIRE(partyStateIdx);
        CHECK(*playerLeftIdx < *dealFinishedIdx);
        CHECK(*dealFinishedIdx < *partyStateIdx);
        const auto annaAfter = received<PartyState>(anna);
        REQUIRE(annaAfter.size() > annaStates);
        REQUIRE(annaAfter.back().kind() == PartyKind::PARTY);
        REQUIRE(annaAfter.back().players_size() == 2);
        CHECK(rng::count_if(annaAfter.back().players(), &PPlayer::bot) == 1);
        CHECK(friendOfAnna().party_size() == 2);
        CHECK(friendOfAnna().party_bot_count() == 1);
        const auto borisAfter = received<PartyState>(boris);
        REQUIRE(borisAfter.size() > borisStates);
        REQUIRE(borisAfter.back().kind() == PartyKind::PARTY);
        REQUIRE(borisAfter.back().players_size() == 1);
        CHECK(borisAfter.back().players(0).player_id() == boris.id);
        CHECK_FALSE(borisAfter.back().players(0).bot());
    }
}

TEST_CASE("a friend invites a player out of a practice game", "[practice][bot-party]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    const auto clarasTable = test.tableOf("clara");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    const auto friendOf = [&](Client& viewer, const Client& other) {
        test.send(viewer, makeFrom<FriendsRequest>(viewer.id));
        const auto snapshots = received<Friends>(viewer);
        REQUIRE_FALSE(snapshots.empty());
        const auto& friends = snapshots.back().friends();
        const auto it = rng::find(friends, other.id, &Friend::player_id);
        REQUIRE(it != friends.end());
        return *it;
    };
    const auto lastState = [](const Client& client) {
        const auto states = received<PartyState>(client);
        REQUIRE_FALSE(states.empty());
        return states.back();
    };

    SECTION("alone against two bots")
    {
        const auto practice = test.tableOf("anna");
        test.send(anna, makeFrom<StartPractice>(anna.id));
        settle();
        REQUIRE(practice->phase() == TablePhase::Game);
        CHECK(friendOf(clara, anna).in_practice());
        CHECK_FALSE(friendOf(anna, clara).in_practice());

        SECTION("only an invitation reaches the game")
        {
            test.send(clara, makePartyInvite(clara.id, anna.id, PartyInviteKind::JOIN_REQUEST));
            REQUIRE(received<PartyInvite>(anna).empty());
            const auto replies = received<PartyInviteReply>(clara);
            REQUIRE_FALSE(replies.empty());
            REQUIRE(replies.back().state() == PartyInviteState::INVITE_FAILED);
        }

        SECTION("accepting it ends the game")
        {
            test.invite(clara, anna);
            const auto invitations = received<PartyInvite>(anna);
            REQUIRE(std::size(invitations) == 1);
            REQUIRE(invitations.front().kind() == PartyInviteKind::INVITE);
            REQUIRE(received<PartyInviteReply>(clara).empty());
            test.answer(clara, anna, PartyInviteState::INVITE_ACCEPTED);
            settle();
            REQUIRE(test.tableOf("anna") == clarasTable);
            REQUIRE(seatedIds(*clarasTable) == idsOf({"anna", "clara"}));
            REQUIRE(clarasTable->kind == PartyKind::PARTY);
            REQUIRE(practice->phase() == TablePhase::Closed);
            const auto state = lastState(anna);
            REQUIRE(std::empty(state.error()));
            REQUIRE(state.kind() == PartyKind::PARTY);
            CHECK_FALSE(friendOf(boris, anna).in_practice());
        }

        SECTION("declining it leaves the game on")
        {
            test.invite(clara, anna);
            test.answer(clara, anna, PartyInviteState::INVITE_DECLINED);
            settle();
            REQUIRE(test.tableOf("anna") == practice);
            REQUIRE(practice->phase() == TablePhase::Game);
            const auto replies = received<PartyInviteReply>(clara);
            REQUIRE(std::size(replies) == 1);
            REQUIRE(replies.front().state() == PartyInviteState::INVITE_DECLINED);
        }
    }

    SECTION("with a friend and a bot")
    {
        test.join(anna, boris);
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.readyCheck({&anna, &boris});
        settle();
        const auto practice = test.tableOf("anna");
        REQUIRE(practice->phase() == TablePhase::Game);
        REQUIRE(practice->kind == PartyKind::PRACTICE);
        CHECK(friendOf(clara, boris).in_practice());

        const auto invitations = std::size(received<PartyInvite>(boris)); // the one of anna's party
        test.invite(clara, boris);
        REQUIRE(std::size(received<PartyInvite>(boris)) == invitations + 1);
        test.answer(clara, boris, PartyInviteState::INVITE_ACCEPTED);
        settle();
        REQUIRE(test.tableOf("boris") == clarasTable);
        REQUIRE(seatedIds(*clarasTable) == idsOf({"boris", "clara"}));
        // the one who stays is back in the lobby with the bot
        REQUIRE(test.tableOf("anna") == practice);
        REQUIRE(practice->phase() == TablePhase::Lobby);
        REQUIRE(practice->kind == PartyKind::PARTY);
        REQUIRE(std::size(practice->players) == 2);
        REQUIRE(lastState(anna).kind() == PartyKind::PARTY);
        CHECK_FALSE(friendOf(clara, anna).in_practice());
    }
}

TEST_CASE("practice goes on whatever the player does while a bot decides", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 5ms;
    addUser(test.server.shared.store.data, "anna");
    test.auth("anna");
    const auto table = test.tableOf("anna");
    const auto anna = [&] -> Client& { return test.clientOf(idOf("anna")); };
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna(), makeFrom<StartPractice>(idOf("anna")));
    auto restarts = 0;
    auto reconnects = 0;
    auto pauses = 0;
    auto deals = 0; // finished, of all the games
    auto lastDeal = std::int32_t{};
    const auto countDeals = [&] {
        deals += table->dealId >= lastDeal ? table->dealId - lastDeal : table->dealId;
        lastDeal = table->dealId;
    };
    for (auto round = 0; round < 200; ++round) {
        settle();
        INFO("round " << round);
        countDeals();
        // Nothing runs now: the bots have moved, so it is the turn of the player, or no game is on: the game is over,
        // and the player goes back to the lobby and starts another, as the client does
        if (table->stage == GameStage::UNKNOWN) {
            test.leaveParty(anna());
            test.send(anna(), makeFrom<StartPractice>(idOf("anna")));
            lastDeal = 0;
            continue;
        }
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(table->practiceBootstraps == 0);
        const auto before = practiceProgress(*table);
        practiceMove(test, anna(), *table);
        // the bots decide now, and the player doesn't wait for them
        switch (round % 4) {
        case 0: {
            auto pause = GamePauseRequest{};
            pause.set_pause(true);
            test.send(anna(), pause);
            pause.set_pause(false);
            pause.set_pause_id(received<GamePauseState>(anna()).back().pause_id());
            test.send(anna(), pause);
            ++pauses;
            break;
        }
        case 1:
            test.auth("anna");
            ++reconnects;
            break;
        case 2:
            if (round == 22) { // once: a game takes more moves than are left after a restart
                test.leaveParty(anna());
                test.send(anna(), makeFrom<StartPractice>(idOf("anna")));
                lastDeal = 0;
                ++restarts;
            }
            break;
        default: break;
        }
        settle();
        // the move of the player was taken, unless the game it was of is gone
        if (round != 22) { REQUIRE(practiceProgress(*table) != before); }
    }
    settle();
    countDeals();
    REQUIRE(table->kind == PartyKind::PRACTICE);
    REQUIRE(deals >= 4);
    REQUIRE(pauses > 0);
    REQUIRE(reconnects > 0);
    REQUIRE(restarts > 0);
    REQUIRE(test.server.shared.store.currentSeasonGames(idOf("anna")).games().empty());
}

// A bot's turn starts on the strand of the table after it is asked for, and the player may leave in between, taking
// the bots with them, as when the result of the shared state's move comes back first (the bots are erased and the game
// cleared at once, `leaveTable`): the turn reads nothing of the table that is gone
TEST_CASE("a bot's turn asked for before the player leaves drops out", "[practice]")
{
    auto test = TestServer{};
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->stage != GameStage::UNKNOWN);
    const auto serial = table->botTurnSerial.load();
    const auto leave = [&]() -> task<> {
        const auto bot = rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
        REQUIRE(bot != std::end(table->tableOrder));
        table->whoseTurnPlayerId = *bot;
        scheduleBotTurn(*table);
        std::erase_if(table->players, [](const auto& entry) { return entry.second.isBot; });
        clearGameState(*table);
        co_return;
    };
    test.run(stdx::starts_on(table->sch, leave()));
    test.run(test.server.deals.on_empty());
    CHECK(table->botTurnSerial > serial);
    CHECK(table->players.size() == 1);
    CHECK(table->stage == GameStage::UNKNOWN);
}

TEST_CASE("a deferred close keeps its original channel", "[practice]")
{
    auto test = TestServer{};
    const auto original = std::make_shared<Channel>(test.server.ex, 1);
    const auto replacement = std::make_shared<Channel>(test.server.ex, 1);
    auto channel = original;
    auto close = sendClose(channel, OutOfSyncReason);
    channel = replacement;
    test.run(std::move(close));

    auto payload = std::string{};
    const auto receive = [&](const sys::error_code& error, std::string value) {
        CHECK_FALSE(error);
        payload = std::move(value);
    };
    REQUIRE(original->try_receive(receive));
    const auto expected = std::string{"\0", 1}.append(OutOfSyncReason);
    CHECK(payload == expected);
    CHECK_FALSE(replacement->try_receive(receive));
    CHECK_FALSE(original->try_receive(receive));
}

TEST_CASE("a practice player who misses a message comes back for the whole state", "[practice]")
{
    auto test = TestServer{};
    test.server.dealPause = 5ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->stage != GameStage::UNKNOWN);
    // the client doesn't read: its channel is full when its move is answered
    const auto filler = makeMessage(PingPong{}).SerializeAsString();
    while (anna.ch->try_send(sys::error_code{}, filler)) { }
    practiceMove(test, anna, *table);
    test.run(test.server.deals.on_empty());
    TestServer::drain(anna);
    CHECK(anna.closeReason == OutOfSyncReason);
    // it reconnects, and is sent the deal again
    auto& again = test.auth("anna");
    test.run(test.server.deals.on_empty());
    CHECK_FALSE(table->player(anna.id).conn.outOfSync);
    CHECK_FALSE(received<DealCards>(again).empty());
    CHECK_FALSE(received<GameState>(again).empty());
    REQUIRE(table->stage != GameStage::UNKNOWN);
    const auto before = again.inbox.size();
    practiceMove(test, again, *table);
    test.run(test.server.deals.on_empty());
    CHECK(again.inbox.size() > before); // and the game goes on
}

TEST_CASE("a practice game played to its end", "[practice]")
{
    auto test = TestServer{};
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    // every pool is full: the deal being played is the last one
    for (const auto& id : table->players | rv::keys) { table->scoreSheet[id].pool = {ScoreTarget}; }
    for (auto move = 0; move < 60 and table->stage != GameStage::UNKNOWN; ++move) {
        practiceMove(test, anna, *table);
        settle();
    }
    REQUIRE(table->stage == GameStage::UNKNOWN);
    REQUIRE(received<DealFinished>(anna).back().is_game_over());
    REQUIRE(received<DealFinished>(anna).back().last_deal_mmr().empty());
    REQUIRE_FALSE(received<LeaveParty>(anna).empty()); // the client goes back to the lobby
    REQUIRE(table->players.size() == 3); // until it does
    test.leaveParty(anna);
    settle();
    REQUIRE(table->players.size() == 1);
    REQUIRE(table->kind == PartyKind::PARTY);
    REQUIRE(test.server.shared.store.currentSeasonGames(anna.id).games().empty());
    // and a new practice starts from there
    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    REQUIRE(table->phase() == TablePhase::Game);
}

TEST_CASE("the limit of tables")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    server.shared.maxTables = 2;
    for (const auto* name : {"anna", "boris", "clara", "dmitri"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    const auto table = test.tableOf("anna");

    // a player who comes needs a table: they are rejected, no table is opened
    const auto& dmitri = test.auth("dmitri");
    REQUIRE(received<AuthResponse>(dmitri).front().error() == "server is full");
    REQUIRE(dmitri.session.id == 0);
    REQUIRE(std::size(server.shared.tables) == 2);
    REQUIRE_FALSE(server.shared.lobbies->findByPlayer(idOf("dmitri")));

    // a friend still joins the party, a player comes back to their seat, and a solo player looks for a match
    test.join(anna, boris);
    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));
    REQUIRE(std::size(server.shared.tables) == 1);
    auto& annaAgain = test.connect("anna");
    annaAgain.authToken = anna.authToken;
    test.send(annaAgain, makeAuthRequest(annaAgain));
    REQUIRE(std::empty(received<AuthResponse>(annaAgain).front().error()));
    REQUIRE(annaAgain.session.tableId == table->id);

    // the closed table of the friend has freed its place
    auto& dmitriAgain = test.auth("dmitri");
    REQUIRE(std::empty(received<AuthResponse>(dmitriAgain).front().error()));
    REQUIRE(seatedIds(*test.tableOf("dmitri")) == idsOf({"dmitri"}));
    test.findMatch(dmitriAgain);
    REQUIRE(test.tableOf("dmitri")->kind == PartyKind::MATCH);
    REQUIRE(std::size(server.shared.tables) == 2);
    // but nobody leaves a party for a table of their own
    test.leaveParty(boris);
    REQUIRE(received<PartyState>(boris).back().error() == "server is full");
    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris"}));

    for (auto* client : {&annaAgain, &boris, &dmitriAgain}) {
        auto logout = makeFrom<Logout>(client->id);
        logout.set_auth_token(client->authToken);
        test.send(*client, logout);
    }
    REQUIRE(std::empty(server.shared.tables));
    REQUIRE(server.shared.lobbies->size() == 0);
}

TEST_CASE("the database")
{
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-data-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    const auto path = dir / "game.db";
    auto walPath = path;
    walPath += "-wal"; // the write-ahead log of the database
    auto data = GameData{};
    for (const auto* name : {"anna", "boris"}) { addUser(data, name); }
    REQUIRE(storeGameData(path, data));
    const auto hasToken
        = [](const GameData& gameData) { return verifyPlayerIdAndAuthToken(gameData, idOf("anna"), "token"); };
    // The same bytes for the same data, whatever the order of the maps. A column of the database has a value, be it
    // zero or empty, where a field of a message may be not set at all: every field that is a column is set here.
    const auto bytesOf = [](GameData gameData) {
        for (auto& user : *gameData.mutable_users()) {
            user.set_player_id(std::string{user.player_id()});
            user.set_player_name(std::string{user.player_name()});
            user.set_password(std::string{user.password()});
            user.set_version(user.version());
            user.set_subscription(user.subscription());
            user.set_terms_accepted(user.terms_accepted());
            user.set_avatar_version(user.avatar_version());
            user.set_admin(user.admin());
            user.set_created(user.created());
            user.set_last_seen(user.last_seen());
            user.set_banned(user.banned());
            user.set_banned_until(user.banned_until());
            user.set_ban_reason(std::string{user.ban_reason()});
            user.set_hidden_from_ladder(user.hidden_from_ladder());
            for (auto& game : *user.mutable_games()) {
                game.set_id(game.id());
                game.set_game_type(game.game_type());
                game.set_timestamp(game.timestamp());
                game.set_duration(game.duration());
                game.set_pool(game.pool());
                game.set_dump(game.dump());
                game.set_whists(game.whists());
                game.set_mmr(game.mmr());
            }
        }
        for (auto& season : *gameData.mutable_seasons()) {
            season.set_id(season.id());
            season.set_started(season.started());
            season.set_first_game_id(season.first_game_id());
        }
        for (auto& game : *gameData.mutable_games()) { game.set_id(game.id()); }
        auto result = std::string{};
        {
            auto out = google::protobuf::io::StringOutputStream{&result};
            auto coded = google::protobuf::io::CodedOutputStream{&out};
            coded.SetSerializationDeterministic(true);
            REQUIRE(gameData.SerializeToCodedStream(&coded));
        }
        return result;
    };
    const auto countOf = [&](const std::string_view table) {
        auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
        return db.execAndGet(fmt::format("SELECT count(*) FROM {}", table)).getInt();
    };
    // everything the data can have, with the games out of the order of their IDs
    const auto fill = [](GameData& gameData) {
        addUser(gameData, "clara").set_password("hash");
        befriend(gameData, {"anna", "boris", "clara"});
        for (const auto gameId : {3, 1, 2}) {
            for (const auto* name : {"clara", "anna"}) {
                auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId);
                game.MergeFrom(makeUserGame(gameId, 60 * gameId, gameId, -gameId, 10 * gameId, name[0] - gameId));
                addOrUpdateUserGame(gameData, idOf(name), game);
            }
            auto& storedGame = *gameData.add_games();
            storedGame.set_id(gameId);
            for (const auto dealId : {1, 2}) {
                auto& deal = *storedGame.add_deals();
                deal.set_id(dealId);
                deal.set_declarer_id(idOf("anna"));
                deal.set_contract(fmt::format("{}S", 5 + dealId));
                deal.add_talon("7S");
                (*deal.mutable_tricks())[idOf("anna")] = gameId;
                (*deal.mutable_tricks())[idOf("clara")] = dealId;
                (*deal.mutable_hands())[idOf("boris")].add_cards("8H");
                deal.add_trick_history()->set_winner_player_id(idOf("clara"));
            }
        }
        startNewSeason(gameData, 5000);
        addAuthToken(gameData, idOf("clara"), "second");
        addAuthToken(gameData, idOf("clara"), "first");
        addAuthToken(gameData, idOf("anna"), "token");
    };

    SECTION("the data is read as it was stored")
    {
        fill(data);
        REQUIRE(std::size(data.seasons()) == 2);
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));
        REQUIRE(rng::equal(loadGameData(path).games() | rv::transform(&Game::id), std::array{3, 1, 2}));

        // stored again, the data replaces what was there
        data.mutable_users()->DeleteSubrange(0, 1);
        data.mutable_games()->DeleteSubrange(1, 2);
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));
        REQUIRE(countOf("users") == 2);
        REQUIRE(countOf("deals") == 2);
    }

    SECTION("a subscription is stored, and a database of version 1 has none")
    {
        subscribe(data, {"boris"});
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));
        REQUIRE(userByPlayerId(GameStore{path}, idOf("boris"))->get().subscription());
        REQUIRE_FALSE(userByPlayerId(GameStore{path}, idOf("anna"))->get().subscription());

        // version 1, as it was made: no column of the subscriptions, nor of the terms of use
        {
            auto db = openDatabase(path);
            db.exec("ALTER TABLE users DROP COLUMN subscription");
            db.exec("ALTER TABLE users DROP COLUMN terms_accepted");
            db.exec("PRAGMA user_version = 1");
        }
        auto withoutSubscriptions = data;
        for (auto& user : *withoutSubscriptions.mutable_users()) {
            user.set_subscription(false);
            user.set_terms_accepted(false);
        }
        // read as it is
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(withoutSubscriptions));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == 1);
        // and upgraded by whoever writes
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(withoutSubscriptions));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == DatabaseVersion);
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));
    }

    SECTION("the terms of use accepted are stored, and nobody has accepted them in a database of version 2")
    {
        userByPlayerId(data, idOf("boris"))->get().set_terms_accepted(false);
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));

        // accepted at a login: a change of the store, written as the others are
        {
            auto store = GameStore{path};
            REQUIRE_FALSE(userByPlayerId(store, idOf("boris"))->get().terms_accepted());
            store.acceptTerms(idOf("boris"));
            REQUIRE(userByPlayerId(store, idOf("boris"))->get().terms_accepted());
            REQUIRE(store.flush());
        }
        REQUIRE(userByPlayerId(GameStore{path}, idOf("boris"))->get().terms_accepted());
        // accepted again, nothing changes
        {
            auto store = GameStore{path};
            store.acceptTerms(idOf("boris"));
            REQUIRE(std::empty(store.pendingChanges));
        }

        // version 2, as it was made: no column of the terms of use
        {
            auto db = openDatabase(path);
            db.exec("ALTER TABLE users DROP COLUMN terms_accepted");
            db.exec("PRAGMA user_version = 2");
        }
        auto withoutTerms = data;
        for (auto& user : *withoutTerms.mutable_users()) { user.set_terms_accepted(false); }
        // read as it is
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(withoutTerms));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == 2);
        // and upgraded by whoever writes: everybody is asked to accept them
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(withoutTerms));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == DatabaseVersion);
    }

    SECTION("the versions of the pictures are read, and a database of version 4 has none")
    {
        auto version = AvatarVersion{};
        {
            auto store = GameStore{path};
            version = store.setAvatar(idOf("boris"), std::string{"\x89PNG"}).value_or(0);
            REQUIRE(store.flush());
        }
        REQUIRE(version > 0);
        userByPlayerId(data, idOf("boris"))->get().set_avatar_version(version);
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data));
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(data));

        // version 4, as it was made: no pictures
        {
            auto db = openDatabase(path);
            db.exec("DROP TABLE avatars");
            db.exec("PRAGMA user_version = 4");
        }
        auto withoutPictures = data;
        for (auto& user : *withoutPictures.mutable_users()) { user.set_avatar_version(0); }
        // read as it is
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(withoutPictures));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == 4);
        // and upgraded by whoever writes
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(withoutPictures));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == DatabaseVersion);
        REQUIRE(countOf("avatars") == 0);
    }

    SECTION("the games are read and written only when asked for")
    {
        fill(data);
        REQUIRE(storeGameData(path, data));
        auto withoutGames = data;
        withoutGames.clear_games();

        // the server has neither the games nor what the users played in the finished season (all of it here), and
        // gives the next game the next ID
        {
            const auto store = GameStore{path};
            REQUIRE(std::empty(store.data.games()));
            auto currentSeasonOnly = withoutGames;
            for (auto& user : *currentSeasonOnly.mutable_users()) { user.clear_games(); }
            REQUIRE(bytesOf(store.data) == bytesOf(currentSeasonOnly));
            REQUIRE(store.gameId == 3);
        }
        REQUIRE(bytesOf(loadGameData(path, Games::None)) == bytesOf(withoutGames));

        // one game, with its deals in the order they were added
        const auto game = loadGame(path, 1);
        REQUIRE(game);
        REQUIRE(game->id() == 1);
        const auto dataOf = [](const Game& one) {
            auto result = GameData{};
            *result.add_games() = one;
            return result;
        };
        REQUIRE(bytesOf(dataOf(*game)) == bytesOf(dataOf(data.games(1))));
        REQUIRE(rng::equal(game->deals() | rv::transform(&Deal::id), std::array{1, 2}));
        REQUIRE_FALSE(loadGame(path, 4));
        REQUIRE_FALSE(loadGame(dir / "missing.db", 1));

        // the data stored without the games, as pref-cli does: the games of the database stay
        withoutGames.mutable_users()->DeleteSubrange(1, 1); // boris
        startNewSeason(withoutGames, 6000);
        REQUIRE(storeGameData(path, withoutGames, Games::None));
        REQUIRE(countOf("users") == 2);
        REQUIRE(countOf("seasons") == 3);
        REQUIRE(countOf("games") == 3);
        REQUIRE(countOf("deals") == 6);
        auto expected = withoutGames;
        *expected.mutable_games() = data.games();
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(expected));

        // a game that no user has any more is still the latest one: its ID is not given out again
        for (auto& user : *withoutGames.mutable_users()) { user.clear_games(); }
        withoutGames.clear_seasons();
        REQUIRE(storeGameData(path, withoutGames, Games::None));
        REQUIRE(countOf("user_games") == 0);
        REQUIRE(GameStore{path}.gameId == 3);
        // a game without deals as well
        openDatabase(path).exec("INSERT INTO games (id) VALUES (9)");
        REQUIRE(GameStore{path}.gameId == 9);
        REQUIRE(loadGame(path, 9));
        REQUIRE(std::empty(loadGame(path, 9)->deals()));
    }

    SECTION("the server has the current season only, and the awards of the finished ones")
    {
        addUser(data, "clara");
        addUser(data, "dmitri"); // plays in no season
        const auto played = [&](const char* name, const std::int32_t gameId, const std::int32_t mmr) {
            auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId);
            game.MergeFrom(makeUserGame(gameId, 60, 1, 2, 3, mmr));
            addOrUpdateUserGame(data, idOf(name), game);
        };
        // games at zero, as many as a season needs for the players to be ranked
        const auto fillSeason
            = [&](const std::vector<const char*>& names, const std::int32_t firstId, const std::int32_t already) {
                  for (auto gameId = firstId; gameId < firstId + SeasonGames - already; ++gameId) {
                      for (const auto* name : names) { played(name, gameId, 0); }
                  }
              };
        // season #1 (games 1-10): anna wins, boris and clara share the second place
        played("anna", 1, 10);
        played("boris", 1, -5);
        played("clara", 1, -5);
        played("anna", 2, 4);
        played("boris", 2, 1);
        played("clara", 2, 1);
        fillSeason({"anna", "boris", "clara"}, 3, 2);
        startNewSeason(data, 5000);
        // season #2 (games 11-20): everyone is level, all are in Bronze
        fillSeason({"anna", "boris"}, 11, 0);
        startNewSeason(data, 6000);
        // season #3 (games 21-30): clara wins, anna is second
        played("clara", 21, 7);
        played("anna", 21, 2);
        played("boris", 21, -9);
        fillSeason({"anna", "boris", "clara"}, 22, 1);
        startNewSeason(data, 7000);
        // season #4, the current one, with the games out of the order of their IDs
        played("boris", 32, 3);
        played("anna", 32, -3);
        played("boris", 31, 8);
        played("clara", 31, -8);
        REQUIRE(std::size(data.seasons()) == 4);
        REQUIRE(storeGameData(path, data));

        auto store = GameStore{path};
        // the games of the users: the ones of the current season, as they are in the database
        auto expected = data;
        for (auto& user : *expected.mutable_users()) {
            auto& games = *user.mutable_games();
            games.erase(rng::remove_if(games, [](const UserGame& game) { return game.id() < 31; }), rng::end(games));
        }
        REQUIRE(bytesOf(store.data) == bytesOf(expected));
        REQUIRE(
            rng::equal(
                userByPlayerId(std::as_const(store), idOf("boris"))->get().games() | rv::transform(&UserGame::id),
                std::array{32, 31}));
        REQUIRE(store.gameId == 32);

        // what is told of the seasons is what the whole data tells
        const auto awardsOf = [](const std::map<PlayerId, SeasonAwards>& awards) {
            auto result = std::map<PlayerId, std::vector<std::tuple<std::int32_t, std::int32_t, League>>>{};
            for (const auto& [playerId, playerAwards] : awards) {
                for (const auto& award : playerAwards.awards()) {
                    result[playerId].emplace_back(award.season(), award.place(), award.league());
                }
            }
            return result;
        };
        const auto whole = awardsOf(seasonAwardsByPlayerId(data));
        REQUIRE(std::size(whole) == 3);
        using Award = std::tuple<std::int32_t, std::int32_t, League>;
        REQUIRE(
            whole.at(idOf("anna"))
            == std::vector{Award{1, 1, LEAGUE_CHAMPION}, Award{2, 1, LEAGUE_BRONZE}, Award{3, 2, LEAGUE_GOLD}});
        REQUIRE(
            whole.at(idOf("boris"))
            == std::vector{Award{1, 2, LEAGUE_GOLD}, Award{2, 1, LEAGUE_BRONZE}, Award{3, 3, LEAGUE_BRONZE}});
        REQUIRE(whole.at(idOf("clara")) == std::vector{Award{1, 2, LEAGUE_GOLD}, Award{3, 1, LEAGUE_CHAMPION}});
        REQUIRE(awardsOf(store.finishedSeasonAwards()) == whole);
        for (const auto* name : {"anna", "boris", "clara", "dmitri"}) {
            INFO(name);
            REQUIRE(store.currentSeasonMmr(idOf(name)) == seasonMmr(data, idOf(name), 4));
            auto games = UserGames{};
            for (const auto& game : userByPlayerId(std::as_const(data), idOf(name))->get().games()) {
                if (seasonIdByGameId(data, game.id()) == 4) { *games.add_games() = game; }
            }
            REQUIRE(store.currentSeasonGames(idOf(name)).SerializeAsString() == games.SerializeAsString());
        }

        // the game a player is in is found, the other ones are not looked for
        REQUIRE(store.currentSeasonGame(idOf("boris"), 31)->mmr() == 8);
        REQUIRE(store.currentSeasonGame(idOf("boris"), 32)->mmr() == 3);
        REQUIRE_FALSE(store.currentSeasonGame(idOf("boris"), 21)); // of a finished season: not in the memory
        REQUIRE_FALSE(store.currentSeasonGame(idOf("clara"), 32));
        REQUIRE_FALSE(store.currentSeasonGame(idOf("nobody"), 32));

        // a game played now goes on from what the season has, in the memory and in the database
        store.recordUserGame(idOf("clara"), makeUserGame(store.nextGameId(), GameType::RANKED_GAME, 8000));
        store.recordUserGame(idOf("clara"), makeUserGame(33, 60, 1, 2, 3, 5));
        REQUIRE(store.currentSeasonGame(idOf("clara"), 33)->mmr() == 5);
        REQUIRE(store.currentSeasonMmr(idOf("clara")) == -3);
        REQUIRE(store.flush());
        played("clara", 33, 5);
        data.mutable_users(2)->mutable_games()->rbegin()->set_timestamp(8000);
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data)); // the finished seasons are as they were
        auto restarted = GameStore{path};
        REQUIRE(restarted.gameId == 33);
        REQUIRE(restarted.currentSeasonMmr(idOf("clara")) == -3);
        REQUIRE(awardsOf(restarted.finishedSeasonAwards()) == whole);

        // one season, or none at all: everything is of the current season
        data.mutable_seasons()->DeleteSubrange(1, 3);
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(data));
        REQUIRE(std::empty(GameStore{path}.finishedSeasonAwards()));
        data.clear_seasons();
        REQUIRE(storeGameData(path, data));
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(data));

        // a database made before the index of the games gets it when it is opened to be written
        const auto hasIndex = [&] {
            auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
            return db.execAndGet("SELECT count(*) FROM sqlite_master WHERE name = 'user_games_by_game'").getInt() == 1;
        };
        REQUIRE(hasIndex());
        openDatabase(path).exec("DROP INDEX user_games_by_game");
        REQUIRE_FALSE(hasIndex());
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(data)); // read without it
        REQUIRE_FALSE(hasIndex());
        REQUIRE(bytesOf(GameStore{path}.data) == bytesOf(data));
        REQUIRE(hasIndex());
    }

    SECTION("the changes are written in the background")
    {
        auto writer = execpools::asio_thread_pool{1};
        auto test = TestServer{{}, writer.get_executor()};
        auto& server = test.server;
        server.shared.store.path = path;
        server.shared.store.data = loadGameData(path);
        server.shared.saveDelay = 0ms;
        const auto onServer = [&](auto work) {
            stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), stdx::just() | stdx::then(std::move(work))));
        };
        const auto waitForSaves
            = [&] { stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty())); };
        auto isSaving = false;
        auto isWrittenAtOnce = true;
        onServer([&] {
            server.shared.store.addAuthToken(idOf("anna"), "token");
            server.shared.store.save();
            server.shared.store.save();
            isSaving = server.shared.isSaving;
            isWrittenAtOnce = hasToken(loadGameData(path));
        });
        REQUIRE(isSaving);
        REQUIRE_FALSE(isWrittenAtOnce); // not by the thread of the tables
        waitForSaves();
        REQUIRE_FALSE(server.shared.isSaving);
        REQUIRE_FALSE(server.shared.store.isDirty);
        REQUIRE(std::empty(server.shared.store.pendingChanges));
        REQUIRE_FALSE(server.shared.store.writing);
        REQUIRE(hasToken(loadGameData(path)));
        REQUIRE(countOf("auth_tokens") == 1);

        // the next changes follow it
        onServer([&] {
            server.shared.store.revokeAuthToken(idOf("anna"), "token");
            server.shared.store.addAuthToken(idOf("boris"), "another");
            server.shared.store.save();
        });
        waitForSaves();
        REQUIRE(countOf("auth_tokens") == 1);
        REQUIRE_FALSE(hasToken(loadGameData(path)));
        REQUIRE(verifyPlayerIdAndAuthToken(loadGameData(path), idOf("boris"), "another"));

        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(server.shared.store.data));

        // a change that comes too late for the background is written by the shutdown, which empties the log
        server.shared.saveDelay = 1h;
        onServer([&] {
            server.shared.store.addAuthToken(idOf("boris"), "token");
            server.shared.store.save();
        });
        REQUIRE(fs::file_size(walPath) > 0);
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        REQUIRE(verifyPlayerIdAndAuthToken(loadGameData(path), idOf("boris"), "token"));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(server.shared.store.data));
        REQUIRE(fs::file_size(walPath) == 0);
    }

    SECTION("a game is in the database, its deals only there")
    {
        auto test = TestServer{};
        auto& server = test.server;
        for (const auto* name : {"clara"}) { addUser(data, name); }
        befriend(data, {"anna", "boris", "clara"});
        REQUIRE(storeGameData(path, data));
        server.shared.store.path = path;
        server.shared.store.data = loadGameData(path);
        server.shared.saveDelay = 0ms;
        const auto clients = test.match({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        REQUIRE(table->kind == PartyKind::MATCH);
        for (auto* client : clients) { test.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED)); }
        REQUIRE(table->dealId == 1);
        test.playSixOfSpades(*table);
        for (auto i = 0; i < 30 and table->dealId == 1; ++i) { test.playCard(*table); }
        REQUIRE(table->dealId == 2);
        const auto gameId = table->gameId;
        auto expectedGames = std::vector<UserGame>{};
        for (const auto* client : clients) {
            expectedGames.push_back(*server.shared.store.currentSeasonGame(client->id, gameId));
        }
        expectedGames[0].set_mmr(expectedGames[0].mmr() + 50);
        expectedGames[1].set_mmr(expectedGames[1].mmr() + 50);
        expectedGames[2].set_mmr(expectedGames[2].mmr() - 100);
        auto logout = makeFrom<Logout>(idOf("clara"));
        logout.set_auth_token(clients[2]->authToken);
        test.send(*clients[2], logout);
        // the others are told what the one who abandoned the match loses, and what they get of it
        for (auto* client : {clients[0], clients[1]}) {
            const auto left = received<PlayerLeft>(*client);
            REQUIRE_FALSE(std::empty(left));
            REQUIRE(left.back().player_id() == idOf("clara"));
            REQUIRE(left.back().mmr_penalty() == AbandonmentPenalty);
            REQUIRE(left.back().mmr_bonus() == AbandonmentPenalty / 2);
        }
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty()));

        // the deal is in the database only: the server doesn't keep the deals
        const auto& kept = server.shared.store.data;
        REQUIRE(std::empty(kept.games()));
        REQUIRE(std::size(userByPlayerId(kept, idOf("anna"))->get().games()) == 1);
        REQUIRE(std::size(userByPlayerId(kept, idOf("anna"))->get().auth_tokens()) == 1);
        REQUIRE(std::empty(userByPlayerId(kept, idOf("clara"))->get().auth_tokens()));
        const auto expected = bytesOf(kept);
        REQUIRE(bytesOf(loadGameData(path, Games::None)) == expected);
        const auto stored = loadGameData(path);
        for (auto i = std::size_t{0}; i < std::size(clients); ++i) {
            const auto& games = userByPlayerId(stored, clients[i]->id)->get().games();
            REQUIRE(std::size(games) == 1);
            REQUIRE(games[0].SerializeAsString() == expectedGames[i].SerializeAsString());
        }
        REQUIRE(std::size(stored.games()) == 1);
        REQUIRE(stored.games(0).id() == table->gameId);
        REQUIRE(std::size(stored.games(0).deals()) == 1);
        REQUIRE(stored.games(0).deals(0).id() == 1);
        REQUIRE(std::size(stored.games(0).deals(0).hands()) == 3);
        REQUIRE(std::size(stored.games(0).deals(0).trick_history()) == 10);
        // a deal is written when it is over, the game of a user when it starts and after every deal: one row each
        REQUIRE(countOf("games") == 1);
        REQUIRE(countOf("deals") == 1);
        REQUIRE(countOf("user_games") == 3);
        REQUIRE(countOf("auth_tokens") == 2);

        // a server that starts again, after a crash as well, has the data
        auto restarted = GameStore{path};
        REQUIRE(bytesOf(restarted.data) == expected);
        REQUIRE(restarted.gameId == table->gameId);
        REQUIRE(restarted.currentSeasonMmr(idOf("anna")) == server.shared.store.currentSeasonMmr(idOf("anna")));
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
    }

    SECTION("a failed write is retried")
    {
        auto store = GameStore{path};
        const auto write = [&] {
            const auto changes = store.takeChanges();
            const auto isWritten = writeStoreChanges(path, *store.db, *changes);
            store.onWritten();
            return isWritten;
        };
        store.addAuthToken(idOf("anna"), "token");
        REQUIRE(store.isDirty);
        // another process holds the database for longer than the write waits: none of the write is there
        store.db->setBusyTimeout(0ms);
        auto other = openDatabase(path);
        other.exec("BEGIN IMMEDIATE");
        REQUIRE_FALSE(write());
        REQUIRE(store.isDirty);
        REQUIRE_FALSE(hasToken(loadGameData(path)));
        store.addAuthToken(idOf("boris"), "token"); // goes after the one that is retried
        REQUIRE(std::size(store.pendingChanges) == 2);
        REQUIRE(std::get<AuthTokenAdded>(store.pendingChanges.front()).playerId == idOf("anna"));
        other.exec("ROLLBACK");
        REQUIRE(write());
        REQUIRE_FALSE(store.isDirty);
        REQUIRE(std::empty(store.pendingChanges));
        REQUIRE(hasToken(loadGameData(path)));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(store.data));

        // a write that never ran, as when the stop of the server cuts it off, is made by the next one
        store.revokeAuthToken(idOf("anna"), "token");
        std::ignore = store.takeChanges();
        REQUIRE_FALSE(store.isDirty);
        REQUIRE(store.flush());
        REQUIRE_FALSE(hasToken(loadGameData(path)));
        REQUIRE(fs::file_size(walPath) == 0); // the log is emptied into the database file

        // and one that ran, with only its result cut off, is not made again
        store.addAuthToken(idOf("anna"), "one more");
        REQUIRE(writeStoreChanges(path, *store.db, *store.takeChanges()));
        REQUIRE(store.flush());
        REQUIRE(std::empty(store.pendingChanges));
        REQUIRE(bytesOf(loadGameData(path)) == bytesOf(store.data));

        // the changes written again change nothing
        auto deal = Deal{};
        deal.set_id(1);
        deal.set_contract("6S");
        const auto changes = std::vector<StoreChange>{
            AuthTokenAdded{.playerId = idOf("anna"), .authToken = "one more"},
            AuthTokenRevoked{.playerId = idOf("boris"), .authToken = "token"},
            UserGameChange{.playerId = idOf("anna"), .game = makeUserGame(7, GameType::RANKED_GAME, 1)},
            DealChange{.gameId = 7, .dealId = 1, .deal = deal.SerializeAsString()},
        };
        REQUIRE(store.db->write(path, changes));
        const auto once = bytesOf(loadGameData(path));
        REQUIRE(once != bytesOf(store.data));
        REQUIRE(store.db->write(path, changes));
        REQUIRE(bytesOf(loadGameData(path)) == once);
        REQUIRE(countOf("deals") == 1);
        REQUIRE(loadGame(path, 7)->deals(0).contract() == "6S");
    }

    SECTION("a file that can't be read isn't taken for empty data")
    {
        // a serialized message, not a database
        {
            auto out = std::ofstream{path, std::ios::binary | std::ios::trunc};
            REQUIRE(data.SerializeToOstream(&out));
        }
        REQUIRE_THROWS(GameStore{path});
        REQUIRE_THROWS(loadGameData(path));
        REQUIRE_FALSE(storeGameData(path, data));
        {
            auto out = std::ofstream{path, std::ios::binary | std::ios::trunc};
            out << "\x0f\x0f\x0f";
        }
        REQUIRE_THROWS(GameStore{path});
        REQUIRE_THROWS(loadGameData(path));

        // a missing file is no data yet, and an empty one is empty data
        fs::remove(path);
        REQUIRE(std::empty(loadGameData(path).users()));
        REQUIRE_FALSE(fs::exists(path)); // only read
        REQUIRE(std::empty(GameStore{path}.data.users()));
        fs::remove(path);
        std::ofstream{path}.close();
        REQUIRE(std::empty(loadGameData(path).users()));
        REQUIRE(std::empty(GameStore{path}.data.users()));
        REQUIRE(storeGameData(path, data));
        REQUIRE(std::size(GameStore{path}.data.users()) == 2);

        // a database of another version
        openDatabase(path).exec(fmt::format("PRAGMA user_version = {}", DatabaseVersion + 1));
        REQUIRE_THROWS(GameStore{path});
        REQUIRE_THROWS(loadGameData(path));
        REQUIRE_FALSE(storeGameData(path, data));
    }
}

constexpr auto SignUpPassword = "secretsecret"sv;

// The administrators, the bans, the dates of the users, their sessions and the events of the accounts (version 6)
TEST_CASE("the administrators and the activity in the database")
{
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-admin-data-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    const auto path = dir / "game.db";
    auto data = GameData{};
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    REQUIRE(storeGameData(path, data));
    const auto query = [&](const std::string& sql) {
        auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
        return db.execAndGet(sql).getInt64();
    };
    const auto userOf = [](const GameData& gameData, const std::string_view name) -> const User& {
        const auto user = userByPlayerId(gameData, idOf(name));
        REQUIRE(user);
        return user->get();
    };
    const auto version = [&] { return query("PRAGMA user_version"); };

    SECTION("the flags of the users are changes of the store, and pref-cli keeps them")
    {
        {
            auto store = GameStore{path};
            REQUIRE(store.setAdmin(idOf("anna"), true));
            REQUIRE(store.setSubscription(idOf("boris"), true));
            REQUIRE(store.setTermsAccepted(idOf("clara"), false));
            REQUIRE(store.setBan(idOf("boris"), true, 4'000'000'000, "spam"));
            REQUIRE_FALSE(store.setAdmin(idOf("nobody"), true));
            store.setLastSeen(idOf("anna"), 1234);
            REQUIRE(store.flush());
        }
        const auto check = [&](const GameData& stored) {
            REQUIRE(userOf(stored, "anna").admin());
            REQUIRE(userOf(stored, "anna").last_seen() == 1234);
            REQUIRE_FALSE(userOf(stored, "boris").admin());
            REQUIRE(userOf(stored, "boris").subscription());
            REQUIRE(userOf(stored, "boris").banned());
            REQUIRE(userOf(stored, "boris").banned_until() == 4'000'000'000);
            REQUIRE(userOf(stored, "boris").ban_reason() == "spam");
            REQUIRE(isBanned(userOf(stored, "boris"), nowInSec()));
            REQUIRE_FALSE(isBanned(userOf(stored, "boris"), 4'000'000'000)); // it has ended then
            REQUIRE_FALSE(userOf(stored, "clara").terms_accepted());
        };
        auto stored = loadGameData(path, Games::None);
        check(stored);
        // the same again: nothing changes
        {
            auto store = GameStore{path};
            REQUIRE(store.setAdmin(idOf("anna"), true));
            REQUIRE(store.setBan(idOf("boris"), true, 4'000'000'000, "spam"));
            store.setLastSeen(idOf("anna"), 1234);
            REQUIRE(std::empty(store.pendingChanges));
        }
        // pref-cli writes all the users anew: the flags stay
        REQUIRE(storeGameData(path, stored, Games::None));
        check(loadGameData(path, Games::None));
        // unbanned: the time and the reason go with the ban
        {
            auto store = GameStore{path};
            REQUIRE(store.setBan(idOf("boris"), false, 5, "whatever"));
            REQUIRE(store.flush());
        }
        stored = loadGameData(path, Games::None);
        REQUIRE_FALSE(userOf(stored, "boris").banned());
        REQUIRE(userOf(stored, "boris").banned_until() == 0);
        REQUIRE(std::empty(userOf(stored, "boris").ban_reason()));
        // a ban for good
        {
            auto store = GameStore{path};
            REQUIRE(store.setBan(idOf("clara"), true));
            REQUIRE(store.flush());
        }
        REQUIRE(isBanned(userOf(loadGameData(path, Games::None), "clara"), std::numeric_limits<std::int64_t>::max()));
    }

    SECTION("a password set by an administrator, the tokens revoked")
    {
        {
            auto store = GameStore{path};
            store.addAuthToken(idOf("anna"), "first");
            store.addAuthToken(idOf("anna"), "second");
            store.addAuthToken(idOf("boris"), "third");
            REQUIRE(store.flush());
            REQUIRE(query("SELECT count(*) FROM auth_tokens") == 3);
            REQUIRE(store.revokeAuthTokens(idOf("anna")));
            REQUIRE(store.setPassword(idOf("boris"), "new-hash"));
            REQUIRE(std::empty(userByPlayerId(store, idOf("boris"))->get().auth_tokens()));
            REQUIRE(store.flush());
        }
        REQUIRE(query("SELECT count(*) FROM auth_tokens") == 0);
        REQUIRE(query("SELECT count(*) FROM users WHERE password = 'new-hash'") == 1);
    }

    SECTION("a user made by an administrator has the time it was made, and is asked to accept the terms")
    {
        auto store = GameStore{path};
        const auto before = nowInSec();
        const auto id = store.addUser("dmitri", "hash", false);
        REQUIRE(id);
        REQUIRE(store.makeFriends(*id, idOf("anna")));
        REQUIRE_FALSE(store.makeFriends(*id, *id));
        REQUIRE_FALSE(store.makeFriends(*id, idOf("nobody")));
        REQUIRE(store.flush());
        const auto stored = loadGameData(path, Games::None);
        const auto& user = userByPlayerId(stored, *id)->get();
        REQUIRE_FALSE(user.terms_accepted());
        REQUIRE(user.created() >= before);
        REQUIRE(areFriends(stored, *id, idOf("anna")));
        REQUIRE(areFriends(stored, idOf("anna"), *id));
        // one who signs up has accepted them
        const auto signedUp = store.addUser("elena", "hash");
        REQUIRE(signedUp);
        REQUIRE(store.flush());
        REQUIRE(userByPlayerId(loadGameData(path, Games::None), *signedUp)->get().terms_accepted());
    }

    SECTION("the sessions and the events are written, and go with the account, but for what administrators did")
    {
        auto store = GameStore{path};
        const auto first = store.startLogin(idOf("anna"), "password", "web", "1.0");
        const auto second = store.startLogin(idOf("boris"), "token", "native", "1.1");
        REQUIRE(second == first + 1);
        store.endLogin(first, idOf("anna"), 42);
        REQUIRE(store.recordEvent(makeEvent(event_kind::Rename, idOf("anna"), idOf("anna"), "ann", "anna")) == 1);
        REQUIRE(store.recordEvent(makeEvent(event_kind::Ban, idOf("anna"), idOf("boris"), {}, "spam")) == 2);
        REQUIRE(store.recordEvent(makeEvent(event_kind::ServerStart)) == 3);
        REQUIRE(store.flush());
        REQUIRE(query(fmt::format("SELECT duration FROM logins WHERE id = {}", first)) == 42);
        REQUIRE(query(fmt::format("SELECT duration FROM logins WHERE id = {}", second)) == -1);
        REQUIRE(
            query("SELECT client = 'native' AND client_version = '1.1' AND kind = 'token' FROM logins WHERE id = 2"));
        REQUIRE(query("SELECT last_seen FROM users WHERE player_id = 'id-anna'") > 0);
        REQUIRE(query("SELECT count(*) FROM events") == 3);
        REQUIRE(query("SELECT time FROM events WHERE id = 3") > 0);
        // written again, nothing changes
        {
            auto db = StoreDatabase{};
            auto event = makeEvent("x");
            event.id = 3;
            event.time = 1;
            const auto again = std::vector<StoreChange>{
                LoginStarted{
                    .id = first,
                    .playerId = idOf("anna"),
                    .started = 1,
                    .kind = "x",
                    .client = "x",
                    .clientVersion = "x"},
                LoginEnded{.id = first, .duration = 42},
                std::move(event)};
            REQUIRE(db.write(path, again));
        }
        REQUIRE(query("SELECT count(*) FROM logins") == 2);
        REQUIRE(query("SELECT count(*) FROM events") == 3);
        REQUIRE(query("SELECT kind = 'server-start' FROM events WHERE id = 3"));
        // the IDs go on after a restart
        auto restarted = GameStore{path};
        REQUIRE(restarted.startLogin(idOf("clara"), "sign-up", "web", "1.0") == second + 1);
        REQUIRE(restarted.recordEvent(makeEvent(event_kind::ServerStop)) == 4);
        // the account deleted: its sessions and what anna did go, what boris did to it stays
        REQUIRE(restarted.removeUser(idOf("anna")));
        REQUIRE(restarted.flush());
        REQUIRE(query("SELECT count(*) FROM logins WHERE player_id = 'id-anna'") == 0);
        REQUIRE(query("SELECT count(*) FROM events WHERE player_id = 'id-anna'") == 1);
        REQUIRE(query("SELECT count(*) FROM events WHERE kind = 'ban'") == 1);
        // the same when pref-cli removes a user
        auto stored = loadGameData(path, Games::None);
        auto& users = *stored.mutable_users();
        users.erase(rng::find(users, idOf("boris"), &User::player_id));
        REQUIRE(storeGameData(path, stored, Games::None));
        REQUIRE(query("SELECT count(*) FROM logins WHERE player_id = 'id-boris'") == 0);
        REQUIRE(query("SELECT count(*) FROM logins") == 1);
        REQUIRE(query("SELECT count(*) FROM events") == 3);
    }

    SECTION("a database of version 5 has none of it, and is upgraded")
    {
        {
            auto store = GameStore{path};
            REQUIRE(store.setAdmin(idOf("anna"), true));
            REQUIRE(store.setBan(idOf("boris"), true));
            std::ignore = store.startLogin(idOf("anna"), "password", "web", "1.0");
            REQUIRE(store.flush());
        }
        // version 5, as it was made
        {
            auto db = openDatabase(path);
            for (const auto& [column, _] : UserColumnsOfVersion6) {
                db.exec(fmt::format("ALTER TABLE users DROP COLUMN {}", column));
            }
            db.exec("DROP TABLE logins");
            db.exec("DROP TABLE events");
            db.exec("PRAGMA user_version = 5");
        }
        // read as it is: nobody is an administrator or banned there
        const auto stored = loadGameData(path, Games::None);
        REQUIRE(version() == 5);
        REQUIRE_FALSE(userOf(stored, "anna").admin());
        REQUIRE_FALSE(userOf(stored, "boris").banned());
        // and upgraded by whoever writes
        auto store = GameStore{path};
        REQUIRE(version() == DatabaseVersion);
        REQUIRE_FALSE(userOf(store.data, "anna").admin());
        REQUIRE(store.startLogin(idOf("anna"), "password", "web", "1.0") == 1);
        REQUIRE(store.flush());
        REQUIRE(query("SELECT count(*) FROM logins") == 1);
    }

    SECTION("who is hidden from the ladder is kept; a database of version 6 has nobody hidden, and is upgraded")
    {
        {
            auto store = GameStore{path};
            REQUIRE(store.setHiddenFromLadder(idOf("anna"), true));
            REQUIRE_FALSE(store.setHiddenFromLadder("nobody", true));
            REQUIRE(store.flush());
        }
        REQUIRE(userOf(loadGameData(path, Games::None), "anna").hidden_from_ladder());
        REQUIRE_FALSE(userOf(loadGameData(path, Games::None), "boris").hidden_from_ladder());
        // version 6, as it was made
        {
            auto db = openDatabase(path);
            db.exec("ALTER TABLE users DROP COLUMN hidden_from_ladder");
            db.exec("PRAGMA user_version = 6");
        }
        const auto stored = loadGameData(path, Games::None);
        REQUIRE(version() == 6);
        REQUIRE_FALSE(userOf(stored, "anna").hidden_from_ladder());
        auto store = GameStore{path};
        REQUIRE(version() == DatabaseVersion);
        REQUIRE(store.setHiddenFromLadder(idOf("boris"), true));
        REQUIRE(store.flush());
        REQUIRE(query("SELECT count(*) FROM users WHERE hidden_from_ladder = 1") == 1);
    }

    SECTION("a game voided and a season started live are as a restart has them")
    {
        auto store = GameStore{path};
        const auto mmrOf = std::map<std::string_view, std::int32_t>{{"anna", 10}, {"boris", -5}, {"clara", -5}};
        for (auto game = 1; game <= SeasonGames + 1; ++game) {
            const auto gameId = store.nextGameId();
            REQUIRE(gameId == game);
            for (const auto& [name, mmr] : mmrOf) {
                store.recordUserGame(idOf(name), makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId));
                store.recordUserGame(idOf(name), makeUserGame(gameId, 60, 1, 0, 0, mmr));
            }
        }
        REQUIRE(store.currentSeasonMmr(idOf("anna")) == 10 * (SeasonGames + 1));
        REQUIRE(toSet(store.voidGame(2)) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(std::empty(store.voidGame(2)));
        REQUIRE(store.currentSeasonMmr(idOf("anna")) == 10 * SeasonGames);
        REQUIRE(store.currentSeasonGames(idOf("boris")).games_size() == SeasonGames);
        REQUIRE(store.flush());
        REQUIRE(query("SELECT count(*) FROM user_games WHERE game_id = 2") == 0);
        REQUIRE(query("SELECT count(*) FROM user_games") == 3 * SeasonGames);
        REQUIRE(GameStore{path}.currentSeasonMmr(idOf("anna")) == 10 * SeasonGames);

        // anna wins the season, boris and clara share the second place
        const auto season = store.startSeason(5000);
        REQUIRE(season);
        REQUIRE(season->id() == 2);
        REQUIRE(season->first_game_id() == SeasonGames + 2);
        REQUIRE(store.currentSeasonMmr(idOf("anna")) == 0);
        REQUIRE(std::empty(userOf(store.data, "anna").games())); // the games of the finished season go
        REQUIRE_FALSE(store.startSeason(6000)); // the new one has no games yet
        const auto awardsOf = [](GameStore& gameStore) {
            auto result = std::map<PlayerId, std::string>{};
            for (const auto& [playerId, awards] : gameStore.finishedSeasonAwards()) {
                result.emplace(playerId, awards.SerializeAsString());
            }
            return result;
        };
        const auto awards = awardsOf(store);
        REQUIRE(std::size(awards) == 3);
        const auto& annaAwards = store.finishedSeasonAwards().at(idOf("anna"));
        REQUIRE(annaAwards.awards_size() == 1);
        REQUIRE(annaAwards.awards(0).season() == 1);
        REQUIRE(annaAwards.awards(0).place() == 1);
        REQUIRE(annaAwards.awards(0).league() == LEAGUE_CHAMPION);
        REQUIRE(store.finishedSeasonAwards().at(idOf("clara")).awards(0).place() == 2);
        REQUIRE(store.finishedSeasonAwards().at(idOf("clara")).awards(0).league() == LEAGUE_GOLD);
        REQUIRE(store.flush());
        REQUIRE(query("SELECT count(*) FROM seasons") == 2);
        REQUIRE(query("SELECT first_game_id FROM seasons WHERE id = 2") == SeasonGames + 2);

        // as a restart has it
        auto restarted = GameStore{path};
        REQUIRE(awardsOf(restarted) == awards);
        REQUIRE(restarted.data.seasons_size() == 2);
        REQUIRE(restarted.currentSeasonMmr(idOf("anna")) == 0);
        REQUIRE(std::empty(userOf(restarted.data, "anna").games()));
        REQUIRE(restarted.nextGameId() == SeasonGames + 2);
        REQUIRE(seasonIdByGameId(restarted.data, SeasonGames + 2) == 2);
        // a game of a finished season isn't voided live: the server doesn't have it
        REQUIRE(std::empty(restarted.voidGame(1)));
    }
}

TEST_CASE("sign-up")
{
    static constexpr auto password = SignUpPassword;

    SECTION("the names and the passwords a player may choose")
    {
        for (const auto name :
             {"Max", "max", "Max K", "a b c d e", "abcdefghij", "max1", "Max_K", "Max-K", "j.doe", "a1b2", "M 2"}) {
            INFO(name);
            REQUIRE(isValidPlayerName(name));
        }
        for (const auto name :
             {"",
              "ab",
              "abcdefghijk",
              "1max",
              "_max",
              ".max",
              " max",
              "max ",
              "max_",
              "max.",
              "ma  x",
              "ma_-x",
              "ma..x",
              "a\tb",
              "max!",
              "max@k",
              "Макс"}) {
            INFO(name);
            REQUIRE_FALSE(isValidPlayerName(name));
        }
        for (const auto valid :
             {"abcdefgh",
              "ABCDEFGHIJKLMnopqrstuvwxyz",
              "abcdefghi1",
              "abcde fghij",
              "abcdefghi!",
              "12345678",
              "        ",
              "~!@#$%^&*()_+`-=[]{}|;':\",./<>?",
              "abcdefghijklmnopqrstuvwxyz012345"}) {
            INFO(valid);
            REQUIRE(isValidPassword(valid));
        }
        for (const auto invalid :
             {"",
              "abcdefg",
              "abcdefghijklmnopqrstuvwxyz0123456",
              "abcdefg\t",
              "abcdefg\n",
              "пароль12",
              "abcdefg\x7f"}) {
            INFO(invalid);
            REQUIRE_FALSE(isValidPassword(invalid));
        }
    }

    SECTION("the password isn't the name")
    {
        REQUIRE(isPasswordTheName("Alexandra", "Alexandra"));
        // only as it is written
        for (const auto pass : {"alexandra", "ALEXANDRA", "Alexandr", "Alexandras", "Alexandry", ""}) {
            INFO(pass);
            REQUIRE_FALSE(isPasswordTheName("Alexandra", pass));
        }
        REQUIRE_FALSE(isPasswordTheName("", ""));
    }

    SECTION("the server")
    {
        auto test = TestServer{};
        auto& server = test.server;
        auto& data = server.shared.store.data;
        addUser(data, "anna");
        const auto signUp = [&](const std::string_view name, const std::string_view pass = SignUpPassword) -> Client& {
            auto& client = test.connect(name);
            test.send(client, makeSignUpRequest(name, pass));
            return client;
        };
        const auto errorOf = [](const Client& client) {
            REQUIRE(client.session.id == 0);
            REQUIRE(std::empty(received<LoginResponse>(client)));
            const auto responses = received<SignUpResponse>(client);
            REQUIRE(std::size(responses) == 1);
            return responses.front().error();
        };
        // the player is logged in: returns their ID
        const auto signedUp = [&](const Client& client) {
            REQUIRE(std::empty(received<SignUpResponse>(client)));
            const auto responses = received<LoginResponse>(client);
            REQUIRE(std::size(responses) == 1);
            const auto& response = responses.front();
            REQUIRE(std::empty(response.error()));
            REQUIRE_FALSE(std::empty(response.auth_token()));
            REQUIRE(response.kind() == PartyKind::PARTY);
            REQUIRE(std::size(response.players()) == 1);
            REQUIRE(response.players(0).player_id() == response.player_id());
            REQUIRE(response.players(0).player_name() == client.name);
            REQUIRE(client.session.id != 0);
            const auto table = tableByPlayer(server, response.player_id());
            REQUIRE(table);
            REQUIRE(client.session.tableId == table->id);
            return PlayerId{response.player_id()};
        };

        SECTION("a new user is made and logged in")
        {
            auto& max = signUp("Max K");
            const auto id = signedUp(max);
            REQUIRE(std::size(data.users()) == 2);
            const auto& user = data.users(1);
            REQUIRE(user.player_id() == id);
            REQUIRE(user.player_name() == "Max K");
            REQUIRE(verifyPassword(password, user.password()));
            REQUIRE(std::size(user.auth_tokens()) == 1);
            // the sign-up has shown the terms of use first
            REQUIRE(user.terms_accepted());
            // the current season knows the user without being made again
            REQUIRE(server.shared.store.season);
            REQUIRE(server.shared.store.season->players.contains(id));
            REQUIRE(server.shared.store.season->usersCount == 2);
            REQUIRE(std::empty(received<UserGames>(max).back().games()));

            // and logs in with the password later
            test.send(max, makeFrom<Logout>(id));
            REQUIRE_FALSE(tableByPlayer(server, id));
            auto& again = test.connect("Max K");
            test.send(again, makeLoginRequest(again, "wrongsecret"));
            REQUIRE(again.session.id == 0);
            test.send(again, makeLoginRequest(again, password));
            const auto responses = received<LoginResponse>(again);
            REQUIRE(std::empty(responses.back().error()));
            REQUIRE(responses.back().player_id() == id);
        }

        SECTION("a password may be the name in another case")
        {
            signedUp(signUp("Alexandra", "alexandra"));
            REQUIRE(std::size(data.users()) == 2);
        }

        SECTION("a name is of one user, in any case")
        {
            for (const auto name : {"anna", "Anna", "ANNA", "aNNa"}) {
                INFO(name);
                REQUIRE(errorOf(signUp(name)) == SignUpError::SIGN_UP_NAME_TAKEN);
            }
            REQUIRE(std::size(data.users()) == 1);
            const auto max = signedUp(signUp("Max_K"));
            REQUIRE(errorOf(signUp("max_k")) == SignUpError::SIGN_UP_NAME_TAKEN);
            REQUIRE(errorOf(signUp("MAX_K")) == SignUpError::SIGN_UP_NAME_TAKEN);
            REQUIRE(std::size(data.users()) == 2);
            // the name is kept as it was written, and the login takes it as it is written
            REQUIRE(data.users(1).player_name() == "Max_K");
            REQUIRE(server.shared.store.findUserByName("Max_K") == std::optional{1});
            REQUIRE_FALSE(server.shared.store.findUserByName("max_k"));
            REQUIRE(tableByPlayer(server, max));
            // users made with pref-cli may differ only in the case: the name is taken still
            addUser(data, "Bob");
            addUser(data, "bob");
            REQUIRE(errorOf(signUp("BOB")) == SignUpError::SIGN_UP_NAME_TAKEN);
        }

        SECTION("a name or a password that isn't allowed makes no user")
        {
            using enum SignUpError;
            for (const auto name :
                 {"", "ab", "abcdefghijk", "1max", " max", "max ", "max.", "ma  x", "ma-_x", "max!"}) {
                INFO(name);
                REQUIRE(errorOf(signUp(name)) == SIGN_UP_INVALID_NAME);
            }
            for (const auto pass : {"", "abcdefg", "abcdefghijklmnopqrstuvwxyz0123456", "abcdefg\t", "пароль12"}) {
                INFO(pass);
                REQUIRE(errorOf(signUp("max", pass)) == SIGN_UP_INVALID_PASSWORD);
            }
            REQUIRE(errorOf(signUp("Alexandra", "Alexandra")) == SIGN_UP_PASSWORD_IS_NAME);
            REQUIRE(std::size(data.users()) == 1);
            REQUIRE(std::empty(server.shared.tables));
        }
    }

    SECTION("of those who sign up with a name at once, one gets it")
    {
        auto passwordChecker = net::io_context{}; // runs only when the test runs it
        auto test = TestServer{passwordChecker.get_executor()};
        auto& data = test.server.shared.store.data;
        auto& first = test.connect("max");
        auto& second = test.connect("max");
        auto scope = ex::async_scope{};
        for (auto* client : {&first, &second}) {
            scope.spawn(
                stdx::starts_on(test.pool.get_scheduler(), test.dispatch(*client, makeSignUpRequest("max", password))));
        }
        // the one game thread takes the pieces in turns: after these, both have found the name free and wait for the
        // hash of their password
        for (auto i = 0; i < 16; ++i) {
            test.run([]() -> task<> { co_return; }());
        }
        REQUIRE(std::empty(data.users()));
        REQUIRE(std::empty(first.inbox));
        REQUIRE(std::empty(second.inbox));
        REQUIRE(passwordChecker.run() == 2);
        // the hashes are handed back to the game thread, where the users are made
        stdx::sync_wait(scope.on_empty());
        TestServer::drain(first);
        TestServer::drain(second);
        REQUIRE(std::size(data.users()) == 1);
        REQUIRE((first.session.id != 0) != (second.session.id != 0));
        const auto& winner = first.session.id != 0 ? first : second;
        const auto& loser = first.session.id != 0 ? second : first;
        REQUIRE(std::size(received<LoginResponse>(winner)) == 1);
        REQUIRE(received<LoginResponse>(winner).front().player_id() == data.users(0).player_id());
        REQUIRE(std::size(loser.inbox) == 1);
        REQUIRE(received<SignUpResponse>(loser).front().error() == SignUpError::SIGN_UP_NAME_TAKEN);
    }

    SECTION("the user is in the database")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-sign-up-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        const auto path = dir / "game.db";
        auto data = GameData{};
        addUser(data, "anna");
        REQUIRE(storeGameData(path, data));

        auto store = GameStore{path};
        REQUIRE_FALSE(store.addUser("anna", "hash"));
        REQUIRE_FALSE(store.isDirty);
        const auto id = store.addUser("Max K", "hash");
        REQUIRE(id);
        store.addAuthToken(*id, "token");
        REQUIRE(store.isDirty);
        // written twice, as a write that is retried: one user
        const auto write = store.takeChanges();
        REQUIRE(std::holds_alternative<UserAdded>(write->changes.front()));
        REQUIRE(writeStoreChanges(path, *store.db, *write));
        REQUIRE(writeStoreChanges(path, *store.db, *write));
        store.onWritten();
        REQUIRE_FALSE(store.isDirty);

        const auto stored = loadGameData(path);
        REQUIRE(std::size(stored.users()) == 2);
        REQUIRE(stored.users(0).player_name() == "anna");
        REQUIRE(stored.users(1).player_id() == *id);
        REQUIRE(stored.users(1).player_name() == "Max K");
        REQUIRE(stored.users(1).password() == "hash");
        REQUIRE(verifyPlayerIdAndAuthToken(stored, *id, "token"));
        // the server that starts again knows the user
        const auto restarted = GameStore{path};
        REQUIRE(restarted.findUserByName("Max K") == std::optional{1});
        REQUIRE(restarted.findUser(*id) == std::optional{1});
    }
}

TEST_CASE("a player deletes their account")
{
    static constexpr auto password = "secretsecret"sv;
    const auto makeDeleteAccount = [](const Client& client, const std::string_view pass) {
        auto result = DeleteAccount{};
        result.set_player_id(client.id);
        result.set_password(std::string{pass});
        return result;
    };
    const auto answerOf = [](const Client& client) {
        const auto responses = received<DeleteAccountResponse>(client);
        REQUIRE(std::size(responses) == 1);
        return responses.front().error();
    };

    SECTION("the server")
    {
        auto test = TestServer{};
        auto& server = test.server;
        auto& store = server.shared.store;
        auto& data = store.data;
        for (const auto* name : {"anna", "boris", "clara"}) {
            addUser(data, name).set_password(hashPassword(password));
        }
        befriend(data, {"anna", "boris", "clara"});
        const auto clients = test.party({"anna", "boris", "clara"});
        auto& anna = *clients[0];
        auto& boris = *clients[1];

        SECTION("with a wrong password nothing changes")
        {
            test.send(boris, makeDeleteAccount(boris, "wrongpassword"));
            REQUIRE(answerOf(boris) == DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD);
            REQUIRE(store.findUser(boris.id));
            REQUIRE(boris.session.id != 0);
            REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "boris", "clara"}));
        }

        SECTION("not during a game")
        {
            test.readyCheck(clients);
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
            test.send(boris, makeDeleteAccount(boris, password));
            REQUIRE(answerOf(boris) == DeleteAccountError::DELETE_ACCOUNT_IN_GAME);
            REQUIRE(store.findUser(boris.id));
            REQUIRE(test.tableOf("boris") == test.tableOf("anna"));
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
        }

        SECTION("the user, their friendships and their tokens are gone")
        {
            test.send(boris, makeDeleteAccount(boris, password));
            REQUIRE(answerOf(boris) == DeleteAccountError::DELETE_ACCOUNT_OK);
            REQUIRE(boris.session.id == 0);
            REQUIRE_FALSE(store.findUser(boris.id));
            REQUIRE_FALSE(store.findUserByName("boris"));
            REQUIRE_FALSE(tableByPlayer(server, boris.id));
            REQUIRE(std::size(data.users()) == 2);
            REQUIRE(not rng::contains(userByPlayerId(store, anna.id)->get().friends(), boris.id));
            REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "clara"}));
            REQUIRE(rng::any_of(received<PlayerLeft>(anna), [&](const auto& left) {
                return left.player_id() == boris.id;
            }));
            // the others are found as before: the index is made again
            REQUIRE(userByPlayerId(store, idOf("clara"))->get().player_name() == "clara");
            REQUIRE(store.currentSeasonGames(idOf("clara")).games_size() == 0);
            REQUIRE(store.season);
            REQUIRE(store.season->players.size() == 2);
            REQUIRE_FALSE(store.season->players.contains(boris.id));

            // what the connection sends afterwards counts for nothing
            test.send(boris, makeDeleteAccount(boris, password));
            REQUIRE(std::size(received<DeleteAccountResponse>(boris)) == 1);

            // the token and the password don't log in anymore, the name is free
            auto& token = test.connect("boris");
            token.authToken = boris.authToken;
            test.send(token, makeAuthRequest(token));
            REQUIRE(token.session.id == 0);
            auto& login = test.connect("boris");
            test.send(login, makeLoginRequest(login, password));
            REQUIRE(login.session.id == 0);
            auto& again = test.connect("boris");
            test.send(again, makeSignUpRequest("boris", password));
            REQUIRE(again.session.id != 0);
            REQUIRE(received<LoginResponse>(again).back().player_id() != boris.id);
        }

        SECTION("the friends who look at the list get it again")
        {
            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            const auto before = std::size(received<FriendsRequest>(anna));
            test.send(boris, makeDeleteAccount(boris, password));
            REQUIRE(answerOf(boris) == DeleteAccountError::DELETE_ACCOUNT_OK);
            REQUIRE(std::size(received<FriendsRequest>(anna)) > before);
            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            const auto friends = received<Friends>(anna).back().friends();
            REQUIRE(rng::none_of(friends, [&](const auto& f) { return f.player_id() == boris.id; }));
        }
    }

    SECTION("the database")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-delete-account-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        const auto path = dir / "game.db";
        auto data = GameData{};
        for (const auto* name : {"anna", "boris"}) { addUser(data, name); }
        befriend(data, {"anna", "boris"});
        addAuthToken(data, idOf("boris"), "token");
        auto game = UserGame{};
        game.set_id(1);
        game.set_mmr(5);
        for (const auto* name : {"anna", "boris"}) { *userByPlayerId(data, idOf(name))->get().add_games() = game; }
        REQUIRE(storeGameData(path, data));

        auto store = GameStore{path};
        REQUIRE_FALSE(store.removeUser("id-nobody"));
        REQUIRE_FALSE(store.isDirty);
        REQUIRE(store.removeUser(idOf("boris")));
        // written twice, as a write that is retried
        const auto write = store.takeChanges();
        REQUIRE(std::holds_alternative<UserRemoved>(write->changes.front()));
        REQUIRE(writeStoreChanges(path, *store.db, *write));
        REQUIRE(writeStoreChanges(path, *store.db, *write));
        store.onWritten();

        const auto stored = loadGameData(path);
        REQUIRE(std::size(stored.users()) == 1);
        const auto& anna = stored.users(0);
        REQUIRE(anna.player_name() == "anna");
        REQUIRE(std::empty(anna.friends()));
        REQUIRE(std::size(anna.games()) == 1);
        REQUIRE_FALSE(verifyPlayerIdAndAuthToken(stored, idOf("boris"), "token"));
        auto db = SQLite::Database{path.string()};
        for (const auto* table : {"users", "auth_tokens", "friends", "user_games"}) {
            INFO(table);
            const auto count
                = db.execAndGet(fmt::format("SELECT COUNT(*) FROM {} WHERE player_id = '{}'", table, idOf("boris")));
            REQUIRE(count.getInt() == 0);
        }
        REQUIRE(
            db.execAndGet(fmt::format("SELECT COUNT(*) FROM friends WHERE friend_id = '{}'", idOf("boris"))).getInt()
            == 0);
    }
}

namespace {

[[nodiscard]] auto makeFriendRequest(const Client& from, const Player::IdView toId) -> FriendRequest
{
    auto result = makeFrom<FriendRequest>(from.id);
    result.set_to_player_id(std::string{toId});
    return result;
}

[[nodiscard]] auto makeFriendRequestReply(const Client& client, const Player::IdView fromId, const bool accept)
    -> FriendRequestReply
{
    auto result = makeFrom<FriendRequestReply>(client.id);
    result.set_from_player_id(std::string{fromId});
    result.set_accept(accept);
    return result;
}

[[nodiscard]] auto makeCancelFriendRequest(const Client& client, const Player::IdView toId) -> CancelFriendRequest
{
    auto result = makeFrom<CancelFriendRequest>(client.id);
    result.set_to_player_id(std::string{toId});
    return result;
}

[[nodiscard]] auto makeRemoveFriend(const Client& client, const Player::IdView friendId) -> RemoveFriend
{
    auto result = makeFrom<RemoveFriend>(client.id);
    result.set_friend_id(std::string{friendId});
    return result;
}

[[nodiscard]] auto makeSearchUsers(const Client& client, const std::string_view query) -> SearchUsers
{
    auto result = makeFrom<SearchUsers>(client.id);
    result.set_query(std::string{query});
    return result;
}

} // namespace

TEST_CASE("friend requests")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& store = server.shared.store;
    auto& data = store.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "Annette", "Johanna"}) { addUser(data, name); }
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");

    const auto request = [&](Client& from, const Client& to) {
        test.send(from, makeFriendRequest(from, to.id));
        const auto responses = received<FriendRequestResponse>(from);
        REQUIRE_FALSE(std::empty(responses));
        REQUIRE(responses.back().to_player_id() == to.id);
        return responses.back().error();
    };
    const auto reply = [&](Client& client, const Client& from, const bool accept) {
        test.send(client, makeFriendRequestReply(client, from.id, accept));
    };
    const auto friendsOf = [&](Client& client) {
        test.send(client, makeFrom<FriendsRequest>(client.id));
        return received<Friends>(client).back();
    };
    const auto namesOf = [](const auto& entries) {
        auto result = std::set<PlayerName>{};
        for (const auto& entry : entries) { result.emplace(entry.player_name()); }
        return result;
    };
    // what the client sees: the friends, the requests it has got, the ones it has sent
    const auto listOf = [&](Client& client) {
        const auto friends = friendsOf(client);
        return std::tuple{namesOf(friends.friends()), namesOf(friends.incoming()), namesOf(friends.outgoing())};
    };
    using Names = std::set<PlayerName>;
    const auto areFriendsBothWays = [&](const Client& lhs, const Client& rhs) {
        return areFriends(store, lhs.id, rhs.id) and areFriends(store, rhs.id, lhs.id);
    };
    const auto search = [&](Client& client, const std::string_view query) {
        test.send(client, makeSearchUsers(client, query));
        const auto result = received<SearchUsersResult>(client).back();
        REQUIRE(result.query() == query);
        auto found = std::vector<std::pair<PlayerName, UserRelation>>{};
        for (const auto& user : result.users()) { found.emplace_back(user.player_name(), user.relation()); }
        return found;
    };
    using Found = std::vector<std::pair<PlayerName, UserRelation>>;
    using enum UserRelation;
    using enum FriendRequestError;

    SECTION("users are found by ID with at least eight characters")
    {
        addUser(data, "ExamplePlayer").set_player_id("4e37950d-27aa-47d1-94ca-a7914952d1b5");
        const auto example = Found{{"ExamplePlayer", RELATION_NONE}};
        REQUIRE(search(boris, "4e37950d") == example);
        REQUIRE(search(boris, " 4E37950D-27AA ") == example);
        REQUIRE(search(boris, "4e37950d-27aa-47d1-94ca-a7914952d1b5") == example);
        REQUIRE(search(boris, "4e37950").empty());
        REQUIRE(search(boris, "ExamplePlayer").empty());
        REQUIRE(search(boris, boris.id).empty());
        const auto size = std::size(boris.inbox);
        test.send(boris, makeSearchUsers(anna, "4e37950d"));
        REQUIRE(std::size(boris.inbox) == size);
    }

    SECTION("at most 20 users are found, in ID order")
    {
        for (auto i = 24; i >= 0; --i) {
            addUser(data, fmt::format("zed{:02}", i)).set_player_id(fmt::format("4e37950d-27aa-47d1-94ca-{:012}", i));
        }
        const auto found = search(anna, "4E37950D");
        REQUIRE(std::size(found) == MaxFoundUsers);
        for (auto i = 0uz; i < std::size(found); ++i) { REQUIRE(found[i].first == fmt::format("zed{:02}", i)); }
    }

    SECTION("what a found user is to the one who looks")
    {
        befriend(data, {"anna", "dmitri"});
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        REQUIRE(request(clara, anna) == FRIEND_REQUEST_OK);
        const auto relationOf = [&](Client& client, const std::string_view name) {
            const auto found = search(client, idOf(name));
            REQUIRE(std::size(found) == 1);
            return found.front().second;
        };
        REQUIRE(relationOf(anna, "dmitri") == RELATION_FRIEND);
        REQUIRE(relationOf(anna, "boris") == RELATION_REQUEST_SENT);
        REQUIRE(relationOf(anna, "clara") == RELATION_REQUEST_RECEIVED);
        REQUIRE(relationOf(anna, "Johanna") == RELATION_NONE);
    }

    SECTION("a request is no friendship until the other one accepts it")
    {
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        REQUIRE_FALSE(areFriends(store, anna.id, boris.id));
        REQUIRE_FALSE(areFriends(store, boris.id, anna.id));
        REQUIRE(listOf(anna) == std::tuple{Names{}, Names{}, Names{"boris"}});
        REQUIRE(listOf(boris) == std::tuple{Names{}, Names{"anna"}, Names{}});
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_ALREADY_SENT);
        // nobody is invited by one who has only asked, nor asked to let them in
        test.invite(anna, boris);
        REQUIRE(received<PartyInviteReply>(anna).back().error() == NotFriends);
        test.send(anna, makePartyInvite(anna.id, boris.id, PartyInviteKind::JOIN_REQUEST));
        REQUIRE(received<PartyInviteReply>(anna).back().error() == NotFriends);
        REQUIRE(std::empty(received<PartyInvite>(boris)));

        reply(boris, anna, true);
        REQUIRE(areFriendsBothWays(anna, boris));
        REQUIRE(listOf(anna) == std::tuple{Names{"boris"}, Names{}, Names{}});
        REQUIRE(listOf(boris) == std::tuple{Names{"anna"}, Names{}, Names{}});
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_ALREADY_FRIENDS);
        REQUIRE(request(boris, anna) == FRIEND_REQUEST_ALREADY_FRIENDS);
        // friends now: invited
        test.join(anna, boris);
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "boris"}));
        // accepted again, nothing changes
        reply(boris, anna, true);
        REQUIRE(std::size(userByPlayerId(store, anna.id)->get().friends()) == 1);
    }

    SECTION("nobody asks themselves, nor a user who isn't there, nor in the name of somebody else")
    {
        REQUIRE(request(anna, anna) == FRIEND_REQUEST_SELF);
        auto& nobody = test.connect("nobody");
        REQUIRE(request(anna, nobody) == FRIEND_REQUEST_NOT_FOUND);
        const auto size = std::size(boris.inbox);
        test.send(boris, makeFriendRequest(anna, clara.id));
        REQUIRE(std::size(boris.inbox) == size);
        REQUIRE(listOf(clara) == std::tuple{Names{}, Names{}, Names{}});
        // nor answers a request that isn't there: no friendship comes of it
        reply(clara, boris, true);
        REQUIRE_FALSE(areFriends(store, clara.id, boris.id));
        REQUIRE_FALSE(areFriends(store, boris.id, clara.id));
    }

    SECTION("a declined request is gone, so is a withdrawn one")
    {
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        reply(boris, anna, false);
        REQUIRE_FALSE(areFriends(store, anna.id, boris.id));
        REQUIRE_FALSE(areFriends(store, boris.id, anna.id));
        REQUIRE(listOf(anna) == std::tuple{Names{}, Names{}, Names{}});
        REQUIRE(listOf(boris) == std::tuple{Names{}, Names{}, Names{}});
        // asked again
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        test.send(anna, makeCancelFriendRequest(anna, boris.id));
        REQUIRE(listOf(anna) == std::tuple{Names{}, Names{}, Names{}});
        REQUIRE(listOf(boris) == std::tuple{Names{}, Names{}, Names{}});
        REQUIRE(std::empty(store.incomingFriendRequests(boris.id)));
        // the one who was asked doesn't withdraw it
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        test.send(boris, makeCancelFriendRequest(boris, anna.id));
        REQUIRE(listOf(boris) == std::tuple{Names{}, Names{"anna"}, Names{}});
    }

    SECTION("two players who ask each other are friends")
    {
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        REQUIRE(request(boris, anna) == FRIEND_REQUEST_ACCEPTED);
        REQUIRE(areFriendsBothWays(anna, boris));
        REQUIRE(listOf(anna) == std::tuple{Names{"boris"}, Names{}, Names{}});
        REQUIRE(listOf(boris) == std::tuple{Names{"anna"}, Names{}, Names{}});
    }

    SECTION("the requests that wait for an answer are limited")
    {
        auto others = std::vector<Client*>{};
        for (auto i = 0uz; i <= MaxPendingFriendRequests; ++i) {
            addUser(data, fmt::format("p{}", i));
            others.push_back(&test.connect(fmt::format("p{}", i)));
        }
        for (auto i = 0uz; i < MaxPendingFriendRequests; ++i) {
            REQUIRE(request(anna, *others[i]) == FRIEND_REQUEST_OK);
        }
        REQUIRE(request(anna, *others.back()) == FRIEND_REQUEST_TOO_MANY);
        REQUIRE(
            static_cast<std::size_t>(userByPlayerId(store, anna.id)->get().friend_requests_size())
            == MaxPendingFriendRequests);
        // the ones asked of the player aren't limited by it, an answer frees a place
        REQUIRE(request(boris, anna) == FRIEND_REQUEST_OK);
        test.send(anna, makeCancelFriendRequest(anna, others.front()->id));
        REQUIRE(request(anna, *others.back()) == FRIEND_REQUEST_OK);
    }

    SECTION("a friend is removed on both sides at once, and the invitations between them are gone")
    {
        befriend(data, {"anna", "boris", "clara"});
        test.invite(anna, boris);
        REQUIRE(std::size(received<PartyInvite>(boris)) == 1);
        REQUIRE_FALSE(std::empty(server.shared.invites));
        test.send(anna, makeRemoveFriend(anna, boris.id));
        REQUIRE_FALSE(areFriends(store, anna.id, boris.id));
        REQUIRE_FALSE(areFriends(store, boris.id, anna.id));
        REQUIRE(areFriendsBothWays(anna, clara));
        REQUIRE(listOf(anna) == std::tuple{Names{"clara"}, Names{}, Names{}});
        REQUIRE(listOf(boris) == std::tuple{Names{"clara"}, Names{}, Names{}});
        REQUIRE(std::empty(server.shared.invites));
        REQUIRE(std::empty(server.shared.invitesByTable));
        // the invitation that came before doesn't bring them together
        test.answer(anna, boris, PartyInviteState::INVITE_ACCEPTED);
        REQUIRE(received<PartyState>(boris).back().error() == InvitationExpired);
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna"}));
        REQUIRE(seatedIds(*test.tableOf("boris")) == idsOf({"boris"}));
        // nor are they asked anymore, either way
        test.invite(boris, anna);
        REQUIRE(received<PartyInviteReply>(boris).back().error() == NotFriends);
        // removed again, or by somebody else, nothing changes
        test.send(boris, makeRemoveFriend(boris, anna.id));
        test.send(boris, makeRemoveFriend(anna, clara.id));
        REQUIRE(areFriendsBothWays(anna, clara));
        // and they may ask each other again
        REQUIRE(request(boris, anna) == FRIEND_REQUEST_OK);
    }

    SECTION("friends at the same table cannot remove each other until one leaves")
    {
        befriend(data, {"anna", "boris"});
        test.join(anna, boris);
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "boris"}));
        const auto annaBefore = std::size(received<FriendsRequest>(anna));
        const auto borisBefore = std::size(received<FriendsRequest>(boris));
        test.send(anna, makeRemoveFriend(anna, boris.id));
        test.send(boris, makeRemoveFriend(boris, anna.id));
        REQUIRE(areFriendsBothWays(anna, boris));
        REQUIRE(std::size(received<FriendsRequest>(anna)) == annaBefore);
        REQUIRE(std::size(received<FriendsRequest>(boris)) == borisBefore);
        test.leaveParty(boris);
        REQUIRE(test.tableOf("anna") != test.tableOf("boris"));
        test.send(anna, makeRemoveFriend(anna, boris.id));
        REQUIRE_FALSE(areFriends(store, anna.id, boris.id));
        REQUIRE_FALSE(areFriends(store, boris.id, anna.id));
    }

    SECTION("both are told to get the list of their friends again, and so are the friends of who logs in")
    {
        befriend(data, {"anna", "dmitri"});
        std::ignore = friendsOf(anna);
        std::ignore = friendsOf(boris);
        std::ignore = friendsOf(clara);
        const auto pushesTo = [](const Client& client) { return std::size(received<FriendsRequest>(client)); };
        const auto requireBothTold = [&](const auto& change) {
            const auto annaBefore = pushesTo(anna);
            const auto borisBefore = pushesTo(boris);
            const auto claraBefore = pushesTo(clara);
            change();
            REQUIRE(pushesTo(anna) > annaBefore);
            REQUIRE(pushesTo(boris) > borisBefore);
            REQUIRE(pushesTo(clara) == claraBefore); // nothing of hers has changed
        };
        requireBothTold([&] { REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK); });
        requireBothTold([&] { reply(boris, anna, false); });
        requireBothTold([&] { REQUIRE(request(boris, anna) == FRIEND_REQUEST_OK); });
        requireBothTold([&] { test.send(boris, makeCancelFriendRequest(boris, anna.id)); });
        requireBothTold([&] { REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK); });
        requireBothTold([&] { reply(boris, anna, true); });
        requireBothTold([&] { test.send(boris, makeRemoveFriend(boris, anna.id)); });
        // nothing changes, nobody is told
        const auto before = pushesTo(anna);
        test.send(boris, makeRemoveFriend(boris, anna.id));
        REQUIRE(pushesTo(anna) == before);
        // a friend logs in: shown online at once
        test.auth("dmitri");
        REQUIRE(pushesTo(anna) > before);
        REQUIRE(friendsOf(anna).friends(0).status() == FriendStatus::ONLINE);
    }

    SECTION("the requests of a user who is gone are gone with them")
    {
        REQUIRE(request(anna, boris) == FRIEND_REQUEST_OK);
        REQUIRE(request(clara, anna) == FRIEND_REQUEST_OK);
        REQUIRE(request(clara, boris) == FRIEND_REQUEST_OK);
        REQUIRE(store.incomingFriendRequests(boris.id) == std::vector<PlayerId>{anna.id, clara.id});
        test.send(anna, makeFrom<Logout>(anna.id));
        REQUIRE_FALSE(tableByPlayer(server, anna.id));
        const auto removed
            = stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.removeUser(anna.id)));
        REQUIRE(removed);
        REQUIRE(std::get<0>(*removed));
        REQUIRE(store.incomingFriendRequests(boris.id) == std::vector<PlayerId>{clara.id});
        REQUIRE(std::empty(store.incomingFriendRequests(anna.id)));
        const auto& claraRequests = userByPlayerId(store, clara.id)->get().friend_requests();
        REQUIRE(std::vector<PlayerId>(std::begin(claraRequests), std::end(claraRequests)) == std::vector{boris.id});
        REQUIRE(listOf(boris) == std::tuple{Names{}, Names{"clara"}, Names{}});
        REQUIRE(listOf(clara) == std::tuple{Names{}, Names{}, Names{"boris"}});
    }
}

TEST_CASE("the friend requests in the database")
{
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-friend-requests-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    const auto path = dir / "game.db";
    auto data = GameData{};
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    REQUIRE(storeGameData(path, data));
    const auto count = [&](const std::string_view sql) {
        auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
        return db.execAndGet(std::string{sql}).getInt();
    };
    const auto requestsOf = [](const GameData& gameData, const std::string_view name) {
        const auto& requests = userByPlayerId(gameData, idOf(name))->get().friend_requests();
        return std::vector<PlayerId>(std::begin(requests), std::end(requests));
    };
    const auto friendsOf = [](const GameData& gameData, const std::string_view name) {
        const auto& friends = userByPlayerId(gameData, idOf(name))->get().friends();
        return std::vector<PlayerId>(std::begin(friends), std::end(friends));
    };
    // what the store has changed goes to the disk, written twice as a write that is retried
    const auto write = [&](GameStore& store) {
        const auto changes = store.takeChanges();
        REQUIRE(writeStoreChanges(path, *store.db, *changes));
        REQUIRE(writeStoreChanges(path, *store.db, *changes));
        store.onWritten();
    };
    using enum FriendRequestError;

    SECTION("the requests and the friendships are written as they change")
    {
        {
            auto store = GameStore{path};
            REQUIRE(store.requestFriend(idOf("anna"), idOf("boris")) == FRIEND_REQUEST_OK);
            REQUIRE(store.requestFriend(idOf("clara"), idOf("boris")) == FRIEND_REQUEST_OK);
            REQUIRE(store.requestFriend(idOf("anna"), idOf("clara")) == FRIEND_REQUEST_OK);
            REQUIRE(std::holds_alternative<FriendRequestAdded>(store.pendingChanges.front()));
            write(store);
        }
        auto stored = loadGameData(path);
        REQUIRE(requestsOf(stored, "anna") == std::vector{idOf("boris"), idOf("clara")});
        REQUIRE(requestsOf(stored, "clara") == std::vector{idOf("boris")});
        REQUIRE(incomingFriendRequests(stored, idOf("boris")) == std::vector{idOf("anna"), idOf("clara")});
        {
            // the server finds them as it starts
            auto store = GameStore{path};
            REQUIRE(store.incomingFriendRequests(idOf("boris")) == std::vector{idOf("anna"), idOf("clara")});
            REQUIRE(store.answerFriendRequest(idOf("boris"), idOf("anna"), true));
            REQUIRE(store.answerFriendRequest(idOf("boris"), idOf("clara"), false));
            REQUIRE_FALSE(store.answerFriendRequest(idOf("boris"), idOf("clara"), true)); // answered already
            // asked of each other, the second request makes them friends
            REQUIRE(store.requestFriend(idOf("clara"), idOf("anna")) == FRIEND_REQUEST_ACCEPTED);
            write(store);
        }
        stored = loadGameData(path);
        REQUIRE(friendsOf(stored, "anna") == std::vector{idOf("boris"), idOf("clara")});
        REQUIRE(friendsOf(stored, "boris") == std::vector{idOf("anna")});
        REQUIRE(friendsOf(stored, "clara") == std::vector{idOf("anna")});
        REQUIRE(count("SELECT count(*) FROM friend_requests") == 0);
        {
            auto store = GameStore{path};
            REQUIRE(store.removeFriendship(idOf("boris"), idOf("anna")));
            REQUIRE_FALSE(store.removeFriendship(idOf("boris"), idOf("anna")));
            REQUIRE(store.requestFriend(idOf("boris"), idOf("clara")) == FRIEND_REQUEST_OK);
            REQUIRE(store.requestFriend(idOf("anna"), idOf("boris")) == FRIEND_REQUEST_OK);
            REQUIRE(store.cancelFriendRequest(idOf("anna"), idOf("boris")));
            write(store);
        }
        stored = loadGameData(path);
        REQUIRE(friendsOf(stored, "anna") == std::vector{idOf("clara")});
        REQUIRE(std::empty(friendsOf(stored, "boris")));
        REQUIRE(requestsOf(stored, "boris") == std::vector{idOf("clara")});
        REQUIRE(std::empty(requestsOf(stored, "anna")));
        REQUIRE(count("SELECT count(*) FROM friends") == 2);
        {
            // a user who is gone takes their requests with them, the ones they have sent and got
            auto store = GameStore{path};
            REQUIRE(store.requestFriend(idOf("clara"), idOf("boris")) == FRIEND_REQUEST_ACCEPTED);
            REQUIRE(store.requestFriend(idOf("anna"), idOf("boris")) == FRIEND_REQUEST_OK);
            REQUIRE(store.requestFriend(idOf("boris"), idOf("clara")) == FRIEND_REQUEST_ALREADY_FRIENDS);
            write(store);
            REQUIRE(count("SELECT count(*) FROM friend_requests") == 1);
            REQUIRE(store.removeUser(idOf("boris")));
            write(store);
        }
        REQUIRE(count("SELECT count(*) FROM friend_requests") == 0);
        REQUIRE(count("SELECT count(*) FROM friends") == 2); // anna and clara
    }

    SECTION("pref-cli keeps the requests, and makes friends of who asked at once")
    {
        REQUIRE(addFriends(data, idOf("anna"), idOf("boris")));
        userByPlayerId(data, idOf("clara"))->get().add_friend_requests(idOf("anna"));
        userByPlayerId(data, idOf("clara"))->get().add_friend_requests(idOf("boris"));
        REQUIRE(storeGameData(path, data, Games::None));
        auto stored = loadGameData(path, Games::None);
        REQUIRE(requestsOf(stored, "clara") == std::vector{idOf("anna"), idOf("boris")});
        REQUIRE(addFriends(stored, idOf("anna"), idOf("clara")));
        REQUIRE(storeGameData(path, stored, Games::None));
        stored = loadGameData(path, Games::None);
        REQUIRE(requestsOf(stored, "clara") == std::vector{idOf("boris")});
        REQUIRE(friendsOf(stored, "clara") == std::vector{idOf("anna")});
    }

    SECTION("a database of version 3 has no friend requests, and is upgraded")
    {
        userByPlayerId(data, idOf("anna"))->get().add_friend_requests(idOf("boris"));
        REQUIRE(storeGameData(path, data));
        REQUIRE(requestsOf(loadGameData(path), "anna") == std::vector{idOf("boris")});
        // version 3, as it was made: no table of the requests, nor of the pictures
        {
            auto db = openDatabase(path);
            db.exec("DROP TABLE friend_requests");
            db.exec("DROP TABLE avatars");
            db.exec("PRAGMA user_version = 3");
        }
        // read as it is
        REQUIRE(std::empty(requestsOf(loadGameData(path), "anna")));
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == 3);
        // and upgraded by whoever writes, with the index of whom they ask
        {
            auto store = GameStore{path};
            REQUIRE(std::empty(store.incomingFriendRequests(idOf("boris"))));
            REQUIRE(store.requestFriend(idOf("anna"), idOf("boris")) == FRIEND_REQUEST_OK);
            write(store);
        }
        REQUIRE(SQLite::Database{path.string()}.execAndGet("PRAGMA user_version").getInt() == DatabaseVersion);
        REQUIRE(count("SELECT count(*) FROM sqlite_master WHERE name = 'friend_requests_by_to'") == 1);
        REQUIRE(count("SELECT count(*) FROM sqlite_master WHERE name = 'avatars'") == 1);
        REQUIRE(requestsOf(loadGameData(path), "anna") == std::vector{idOf("boris")});
    }
}

namespace {

// A picture as the server checks it: the signature of a PNG and its header, of `size` bytes in all. The rest isn't
// looked at, the server doesn't decode it.
[[nodiscard]] auto makePng(const std::uint32_t width, const std::uint32_t height, const std::size_t size = 200)
    -> std::string
{
    auto result = std::string{"\x89PNG\r\n\x1a\n", 8};
    const auto put = [&](const std::uint32_t value) {
        for (auto shift = 24; shift >= 0; shift -= 8) {
            result.push_back(static_cast<char>((value >> static_cast<unsigned>(shift)) & 0xffu));
        }
    };
    put(13);
    result += "IHDR";
    put(width);
    put(height);
    result += std::string{"\x08\x06\x00\x00\x00", 5}; // 8 bits, RGBA
    put(0); // the CRC, not checked either
    result.resize(std::max(size, std::size(result)), 'x');
    return result;
}

[[nodiscard]] auto makeAvatarPng(const char fill = 'x') -> std::string
{
    auto result = makePng(AvatarSize, AvatarSize);
    result.back() = fill; // the pictures differ
    return result;
}

[[nodiscard]] auto makeChangeName(const Client& client, const std::string_view name) -> ChangeName
{
    auto result = ChangeName{};
    result.set_player_id(client.id);
    result.set_new_name(std::string{name});
    return result;
}

[[nodiscard]] auto makeChangePassword(
    const Client& client, const std::string_view password, const std::string_view newPassword) -> ChangePassword
{
    auto result = ChangePassword{};
    result.set_player_id(client.id);
    result.set_password(std::string{password});
    result.set_new_password(std::string{newPassword});
    return result;
}

[[nodiscard]] auto makeSetAvatar(const Client& client, std::string image) -> SetAvatar
{
    auto result = SetAvatar{};
    result.set_player_id(client.id);
    result.set_image(std::move(image));
    return result;
}

[[nodiscard]] auto makeAvatarRequest(const Client& client, const std::initializer_list<std::string_view> playerIds)
    -> AvatarRequest
{
    auto result = AvatarRequest{};
    result.set_player_id(client.id);
    for (const auto id : playerIds) { result.add_player_ids(std::string{id}); }
    return result;
}

// The latest answer of the kind the client has got
template<typename Method>
[[nodiscard]] auto lastReceived(const Client& client) -> Method
{
    const auto all = received<Method>(client);
    REQUIRE_FALSE(std::empty(all));
    return all.back();
}

} // namespace

TEST_CASE("the index of the users after a rename")
{
    auto store = GameStore{};
    for (const auto* name : {"anna", "boris", "Max", "max"}) { addUser(store.data, name); }
    REQUIRE(store.findUserByName("boris") == 1); // the index is made
    REQUIRE(store.renameUser(idOf("boris"), "Bob"));
    REQUIRE(store.findUserByName("Bob") == 1);
    REQUIRE_FALSE(store.findUserByName("boris"));
    REQUIRE(store.isNameTaken("BOB"));
    REQUIRE_FALSE(store.isNameTaken("Boris"));
    REQUIRE(userByPlayerId(store, idOf("boris"))->get().player_name() == "Bob");
    REQUIRE(userByPlayerName(store, "anna")->get().player_id() == idOf("anna"));
    // the own name in another case
    REQUIRE(store.renameUser(idOf("boris"), "BOB"));
    REQUIRE(store.findUserByName("BOB") == 1);
    REQUIRE_FALSE(store.findUserByName("Bob"));
    // the name of another user, in any case
    REQUIRE_FALSE(store.renameUser(idOf("boris"), "ANNA"));
    REQUIRE(store.findUserByName("BOB") == 1);
    // users made with pref-cli may differ in the case only: neither takes the name of the other
    REQUIRE_FALSE(store.renameUser(idOf("max"), "MAX"));
    REQUIRE_FALSE(store.renameUser(idOf("Max"), "mAx"));
    REQUIRE(store.renameUser(idOf("Max"), "Maxim"));
    REQUIRE(store.renameUser(idOf("max"), "MAX"));
    REQUIRE(store.findUserByName("MAX") == 3);
    REQUIRE_FALSE(store.renameUser("id-nobody", "Nobody"));
    REQUIRE(std::empty(store.pendingChanges)); // a store without a database records nothing
}

TEST_CASE("a player edits their profile")
{
    static constexpr auto password = "secret12"sv; // a name too: one can't take it as the name
    static constexpr auto newPassword = "another password"sv;
    const auto passwordHash = hashPassword(password); // once: Argon2 takes its time
    const auto setUp = [&](GameData& data) {
        for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name).set_password(passwordHash); }
        befriend(data, {"anna", "boris", "clara"});
    };

    SECTION("the server")
    {
        auto test = TestServer{};
        auto& server = test.server;
        auto& store = server.shared.store;
        setUp(store.data);
        const auto clients = test.party({"anna", "boris", "clara"});
        auto& anna = *clients[0];
        auto& boris = *clients[1];

        SECTION("an authenticated player renames without sending a password")
        {
            const auto rename = [&](const std::string_view name) {
                test.send(boris, makeChangeName(boris, name));
                return lastReceived<ChangeNameResponse>(boris).error();
            };
            using enum ChangeNameError;
            REQUIRE(rename("b") == CHANGE_NAME_INVALID_NAME);
            REQUIRE(rename("1boris") == CHANGE_NAME_INVALID_NAME);
            REQUIRE(rename("boris  b") == CHANGE_NAME_INVALID_NAME);
            REQUIRE(rename(password) == CHANGE_NAME_PASSWORD_IS_NAME);
            REQUIRE(rename("clara") == CHANGE_NAME_NAME_TAKEN);
            REQUIRE(rename("CLARA") == CHANGE_NAME_NAME_TAKEN);
            REQUIRE(lastReceived<ChangeNameResponse>(boris).player_name() == "boris");
            REQUIRE(userByPlayerId(store, boris.id)->get().player_name() == "boris");
            REQUIRE(std::empty(received<PlayerUpdated>(anna)));
            // the own name in another case
            REQUIRE(rename("Boris") == CHANGE_NAME_OK);
            REQUIRE(userByPlayerId(store, boris.id)->get().player_name() == "Boris");
        }

        SECTION("the new name is the one of the login, at the table and of the friends")
        {
            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            const auto refreshes = std::size(received<FriendsRequest>(anna));
            test.send(boris, makeChangeName(boris, "Bob"));
            const auto response = lastReceived<ChangeNameResponse>(boris);
            REQUIRE(response.error() == ChangeNameError::CHANGE_NAME_OK);
            REQUIRE(response.player_name() == "Bob");
            REQUIRE(boris.session.playerName == "Bob");
            REQUIRE(test.tableOf("boris")->player(boris.id).name == "Bob");
            for (const auto* client : clients) {
                const auto updated = lastReceived<PlayerUpdated>(*client);
                REQUIRE(updated.player_id() == boris.id);
                REQUIRE(updated.player_name() == "Bob");
            }
            REQUIRE(std::size(received<FriendsRequest>(anna)) > refreshes);
            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            const auto friends = lastReceived<Friends>(anna).friends();
            REQUIRE(rng::any_of(friends, [&](const Friend& f) {
                return f.player_id() == boris.id and f.player_name() == "Bob";
            }));
            // the name is free, the new one taken
            REQUIRE_FALSE(store.isNameTaken("boris"));
            REQUIRE(store.isNameTaken("bob"));
            REQUIRE(store.findUserByName("Bob"));
            // whoever comes to the table later sees the new name
            test.leaveParty(boris);
            test.join(anna, boris);
            REQUIRE(lastReceived<PlayerJoined>(anna).player_name() == "Bob");
            // the old name doesn't log in anymore, the new one does
            auto& old = test.connect("boris");
            test.send(old, makeLoginRequest(old, password));
            REQUIRE(old.session.id == 0);
            auto& login = test.connect("Bob");
            test.send(login, makeLoginRequest(login, password));
            REQUIRE(login.session.id != 0);
            REQUIRE(login.session.playerId == boris.id);
            REQUIRE(login.session.playerName == "Bob");
        }

        SECTION("not during a game")
        {
            test.readyCheck(clients);
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
            test.send(boris, makeChangeName(boris, "Bob"));
            REQUIRE(lastReceived<ChangeNameResponse>(boris).error() == ChangeNameError::CHANGE_NAME_IN_GAME);
            REQUIRE(userByPlayerId(store, boris.id)->get().player_name() == "boris");
            REQUIRE(test.tableOf("anna")->player(boris.id).name == "boris");
        }

        SECTION("a new password, with the current one: the other tokens are revoked")
        {
            const auto change = [&](const std::string_view pass, const std::string_view newPass) {
                test.send(boris, makeChangePassword(boris, pass, newPass));
                return lastReceived<ChangePasswordResponse>(boris);
            };
            using enum ChangePasswordError;
            REQUIRE(change("wrongpassword", newPassword).error() == CHANGE_PASSWORD_WRONG_PASSWORD);
            REQUIRE(change(password, "short").error() == CHANGE_PASSWORD_INVALID_PASSWORD);
            REQUIRE(
                change(password, std::string(MaxPasswordLength + 1, 'a')).error() == CHANGE_PASSWORD_INVALID_PASSWORD);
            REQUIRE(change(password, "secret\t12").error() == CHANGE_PASSWORD_INVALID_PASSWORD);
            REQUIRE(userByPlayerId(store, boris.id)->get().password() == passwordHash);
            // a token of another device
            auto& other = test.auth("boris");
            REQUIRE(other.session.id != 0);
            // allowed during a game
            test.readyCheck({&anna, &other, clients[2]});
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
            test.send(other, makeChangePassword(other, password, newPassword));
            const auto response = lastReceived<ChangePasswordResponse>(other);
            REQUIRE(response.error() == CHANGE_PASSWORD_OK);
            REQUIRE_FALSE(std::empty(response.auth_token()));
            const auto& user = userByPlayerId(store, boris.id)->get();
            REQUIRE(user.auth_tokens_size() == 1);
            REQUIRE(user.auth_tokens(0) == hashToken(hex2bytes(response.auth_token())));
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
            // the old tokens don't log in anymore, the new one does
            auto& oldToken = test.connect("boris");
            oldToken.authToken = boris.authToken;
            test.send(oldToken, makeAuthRequest(oldToken));
            REQUIRE(oldToken.session.id == 0);
            auto& newToken = test.connect("boris");
            newToken.authToken = response.auth_token();
            test.send(newToken, makeAuthRequest(newToken));
            REQUIRE(newToken.session.id != 0);
            // nor does the old password, the new one does
            auto& oldPassword = test.connect("boris");
            test.send(oldPassword, makeLoginRequest(oldPassword, password));
            REQUIRE(oldPassword.session.id == 0);
            auto& login = test.connect("boris");
            test.send(login, makeLoginRequest(login, newPassword));
            REQUIRE(login.session.id != 0);
        }

        SECTION("the password isn't the name")
        {
            test.send(boris, makeChangeName(boris, "Borislav"));
            REQUIRE(lastReceived<ChangeNameResponse>(boris).error() == ChangeNameError::CHANGE_NAME_OK);
            test.send(boris, makeChangePassword(boris, password, "Borislav"));
            REQUIRE(
                lastReceived<ChangePasswordResponse>(boris).error()
                == ChangePasswordError::CHANGE_PASSWORD_PASSWORD_IS_NAME);
            test.send(boris, makeChangePassword(boris, password, "borislav"));
            REQUIRE(lastReceived<ChangePasswordResponse>(boris).error() == ChangePasswordError::CHANGE_PASSWORD_OK);
        }

        SECTION("a picture: checked, told to the table and to the friends, asked for by its version")
        {
            const auto setAvatar = [&](std::string image) {
                test.send(boris, makeSetAvatar(boris, std::move(image)));
                return lastReceived<SetAvatarResponse>(boris);
            };
            using enum SetAvatarError;
            REQUIRE(setAvatar("not a picture").error() == SET_AVATAR_INVALID_IMAGE);
            auto notPng = makeAvatarPng();
            notPng[1] = 'J';
            REQUIRE(setAvatar(notPng).error() == SET_AVATAR_INVALID_IMAGE);
            REQUIRE(setAvatar(makePng(64, 64)).error() == SET_AVATAR_INVALID_IMAGE);
            REQUIRE(setAvatar(makePng(AvatarSize, AvatarSize + 1)).error() == SET_AVATAR_INVALID_IMAGE);
            REQUIRE(setAvatar(makePng(AvatarSize, AvatarSize, MaxAvatarBytes + 1)).error() == SET_AVATAR_INVALID_IMAGE);
            REQUIRE(setAvatar(makePng(AvatarSize, AvatarSize, 33)).error() == SET_AVATAR_OK); // the smallest
            REQUIRE(setAvatar(makePng(AvatarSize, AvatarSize, MaxAvatarBytes)).error() == SET_AVATAR_OK);
            REQUIRE(isValidAvatarPng(makePng(AvatarSize, AvatarSize, 33)));
            REQUIRE_FALSE(isValidAvatarPng(makePng(AvatarSize, AvatarSize, 33).substr(0, 32)));

            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            const auto refreshes = std::size(received<FriendsRequest>(anna));
            const auto image = makeAvatarPng('a');
            const auto first = setAvatar(image);
            REQUIRE(first.error() == SET_AVATAR_OK);
            REQUIRE(first.avatar_version() > 0);
            REQUIRE(boris.session.avatarVersion == first.avatar_version());
            REQUIRE(userByPlayerId(store, boris.id)->get().avatar_version() == first.avatar_version());
            REQUIRE(test.tableOf("anna")->player(boris.id).avatarVersion == first.avatar_version());
            for (const auto* client : clients) {
                const auto updated = lastReceived<PlayerUpdated>(*client);
                REQUIRE(updated.player_id() == boris.id);
                REQUIRE(updated.player_name() == "boris");
                REQUIRE(updated.avatar_version() == first.avatar_version());
            }
            REQUIRE(std::size(received<FriendsRequest>(anna)) > refreshes);
            test.send(anna, makeFrom<FriendsRequest>(anna.id));
            REQUIRE(rng::any_of(lastReceived<Friends>(anna).friends(), [&](const Friend& f) {
                return f.player_id() == boris.id and f.avatar_version() == first.avatar_version();
            }));

            // the picture, by whoever asks; nothing of a player who has none or isn't a user
            test.send(anna, makeAvatarRequest(anna, {boris.id, anna.id, "id-nobody", boris.id}));
            const auto avatars = lastReceived<Avatars>(anna).avatars();
            REQUIRE(std::size(avatars) == 3);
            REQUIRE(avatars[0].player_id() == boris.id);
            REQUIRE(avatars[0].version() == first.avatar_version());
            REQUIRE(avatars[0].image() == image);
            for (const auto& none : avatars | rv::drop(1)) {
                REQUIRE(none.version() == 0);
                REQUIRE(std::empty(none.image()));
            }
            // at most so many at once
            auto many = makeAvatarRequest(anna, {});
            for (auto i = 0uz; i < MaxAvatarsPerRequest * 2; ++i) { many.add_player_ids(fmt::format("id-{}", i)); }
            test.send(anna, many);
            REQUIRE(std::size(lastReceived<Avatars>(anna).avatars()) == MaxAvatarsPerRequest);

            // whoever comes to the table later has the version
            test.leaveParty(*clients[2]);
            test.join(anna, *clients[2]);
            const auto state = lastReceived<PartyState>(*clients[2]);
            REQUIRE(rng::any_of(state.players(), [&](const PPlayer& p) {
                return p.player_id() == boris.id and p.avatar_version() == first.avatar_version();
            }));
            auto& again = test.auth("boris");
            REQUIRE(rng::any_of(lastReceived<AuthResponse>(again).players(), [&](const PPlayer& p) {
                return p.player_id() == boris.id and p.avatar_version() == first.avatar_version();
            }));

            // a new one has a new version, allowed during a game
            test.readyCheck({&anna, &again, clients[2]});
            REQUIRE(test.tableOf("anna")->stage == GameStage::BIDDING);
            test.send(again, makeSetAvatar(again, makeAvatarPng('b')));
            const auto second = lastReceived<SetAvatarResponse>(again);
            REQUIRE(second.error() == SET_AVATAR_OK);
            REQUIRE(second.avatar_version() > first.avatar_version());
            REQUIRE(lastReceived<PlayerUpdated>(anna).avatar_version() == second.avatar_version());
            test.send(anna, makeAvatarRequest(anna, {boris.id}));
            REQUIRE(lastReceived<Avatars>(anna).avatars(0).image() == makeAvatarPng('b'));

            // removed
            test.send(again, makeSetAvatar(again, {}));
            REQUIRE(lastReceived<SetAvatarResponse>(again).error() == SET_AVATAR_OK);
            REQUIRE(lastReceived<SetAvatarResponse>(again).avatar_version() == 0);
            REQUIRE(lastReceived<PlayerUpdated>(anna).avatar_version() == 0);
            REQUIRE(userByPlayerId(store, boris.id)->get().avatar_version() == 0);
            test.send(anna, makeAvatarRequest(anna, {boris.id}));
            REQUIRE(lastReceived<Avatars>(anna).avatars(0).version() == 0);
            REQUIRE(std::empty(lastReceived<Avatars>(anna).avatars(0).image()));
            // and a new one again: never the version of one before
            test.send(again, makeSetAvatar(again, makeAvatarPng('c')));
            REQUIRE(lastReceived<SetAvatarResponse>(again).avatar_version() > second.avatar_version());
        }

        SECTION("the picture goes with the account")
        {
            test.send(boris, makeSetAvatar(boris, makeAvatarPng()));
            REQUIRE(lastReceived<SetAvatarResponse>(boris).error() == SetAvatarError::SET_AVATAR_OK);
            REQUIRE(store.avatarImages.contains(boris.id));
            auto deleteAccount = DeleteAccount{};
            deleteAccount.set_player_id(boris.id);
            deleteAccount.set_password(std::string{password});
            test.send(boris, deleteAccount);
            REQUIRE(lastReceived<DeleteAccountResponse>(boris).error() == DeleteAccountError::DELETE_ACCOUNT_OK);
            REQUIRE_FALSE(store.avatarImages.contains(boris.id));
            test.send(anna, makeAvatarRequest(anna, {boris.id}));
            REQUIRE(lastReceived<Avatars>(anna).avatars(0).version() == 0);
        }

        SECTION("only of the player of the connection")
        {
            test.send(anna, makeChangeName(boris, "Bob"));
            test.send(anna, makeChangePassword(boris, password, newPassword));
            test.send(anna, makeSetAvatar(boris, makeAvatarPng()));
            REQUIRE(std::empty(received<ChangeNameResponse>(anna)));
            REQUIRE(std::empty(received<ChangePasswordResponse>(anna)));
            REQUIRE(std::empty(received<SetAvatarResponse>(anna)));
            const auto& user = userByPlayerId(store, boris.id)->get();
            REQUIRE(user.player_name() == "boris");
            REQUIRE(user.password() == passwordHash);
            REQUIRE(user.avatar_version() == 0);
        }
    }

    SECTION("the database")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-test-profile-{}", ::getpid());
        fs::create_directories(dir);
        auto _ = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        const auto path = dir / "game.db";
        auto data = GameData{};
        setUp(data);
        addAuthToken(data, idOf("boris"), "token");
        REQUIRE(storeGameData(path, data));
        const auto avatarRows = [&] {
            auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
            return db.execAndGet("SELECT count(*) FROM avatars").getInt();
        };

        SECTION("a name, a password, a picture: changes written as the others")
        {
            auto store = GameStore{path};
            REQUIRE(store.renameUser(idOf("boris"), "Bob"));
            REQUIRE(store.changePassword(idOf("boris"), passwordHash, "new hash", "new token"));
            REQUIRE_FALSE(store.changePassword(idOf("boris"), passwordHash, "newer hash", "newer token"));
            const auto version = store.setAvatar(idOf("boris"), makeAvatarPng('a'));
            REQUIRE(version > 0);
            // not written yet: the memory has it
            REQUIRE(store.pendingAvatar(idOf("boris"))->image() == makeAvatarPng('a'));
            REQUIRE_FALSE(store.pendingAvatar(idOf("anna")));
            // written twice, as a write that is retried
            const auto write = store.takeChanges();
            REQUIRE(std::size(write->changes) == 3);
            REQUIRE(std::holds_alternative<UserRenamed>(write->changes[0]));
            REQUIRE(std::holds_alternative<PasswordChanged>(write->changes[1]));
            REQUIRE(std::holds_alternative<AvatarChanged>(write->changes[2]));
            // on its way: the memory has it still
            REQUIRE(store.pendingAvatar(idOf("boris"))->version() == version);
            REQUIRE(writeStoreChanges(path, *store.db, *write));
            REQUIRE(writeStoreChanges(path, *store.db, *write));
            store.onWritten();
            // written: read of the database
            REQUIRE_FALSE(store.pendingAvatar(idOf("boris")));
            const auto ids = std::vector<PlayerId>{idOf("anna"), idOf("boris")};
            const auto read = store.db->readAvatars(path, ids);
            REQUIRE(std::size(read) == 1);
            REQUIRE(read[0].player_id() == idOf("boris"));
            REQUIRE(read[0].version() == version);
            REQUIRE(read[0].image() == makeAvatarPng('a'));

            const auto stored = loadGameData(path);
            const auto& boris = userByPlayerId(stored, idOf("boris"))->get();
            REQUIRE(boris.player_name() == "Bob");
            REQUIRE(boris.password() == "new hash");
            REQUIRE(rng::equal(boris.auth_tokens(), std::array{"new token"sv}));
            REQUIRE(boris.avatar_version() == version);
            REQUIRE(userByPlayerId(stored, idOf("anna"))->get().avatar_version() == 0);
            auto restarted = GameStore{path};
            REQUIRE(restarted.findUserByName("Bob"));
            REQUIRE_FALSE(restarted.findUserByName("boris"));
            REQUIRE(restarted.lastAvatarVersion == version);

            // pref-cli writes the data, without the pictures: the ones of the users who are there stay
            REQUIRE(storeGameData(path, stored, Games::None));
            REQUIRE(avatarRows() == 1);
            REQUIRE(userByPlayerId(loadGameData(path), idOf("boris"))->get().avatar_version() == version);

            // removed
            REQUIRE(restarted.setAvatar(idOf("boris"), {}) == 0);
            REQUIRE(restarted.pendingAvatar(idOf("boris"))->version() == 0);
            REQUIRE(restarted.flush());
            REQUIRE(avatarRows() == 0);
            REQUIRE(userByPlayerId(loadGameData(path), idOf("boris"))->get().avatar_version() == 0);
            // there is none to remove: nothing changes
            REQUIRE(restarted.setAvatar(idOf("boris"), {}) == 0);
            REQUIRE(std::empty(restarted.pendingChanges));
        }

        SECTION("the picture goes with the user")
        {
            {
                auto store = GameStore{path};
                REQUIRE(store.setAvatar(idOf("boris"), makeAvatarPng()));
                REQUIRE(store.setAvatar(idOf("anna"), makeAvatarPng()));
                REQUIRE(store.flush());
            }
            REQUIRE(avatarRows() == 2);
            {
                auto store = GameStore{path};
                REQUIRE(store.removeUser(idOf("boris")));
                REQUIRE(store.pendingAvatar(idOf("boris"))->version() == 0);
                REQUIRE(store.flush());
            }
            REQUIRE(avatarRows() == 1);
            // as with pref-cli
            auto stored = loadGameData(path, Games::None);
            stored.mutable_users()->DeleteSubrange(0, 1); // anna
            REQUIRE(storeGameData(path, stored, Games::None));
            REQUIRE(avatarRows() == 0);
        }

        SECTION("the picture is read of the database when it is asked for")
        {
            auto writer = execpools::asio_thread_pool{1};
            auto test = TestServer{{}, writer.get_executor()};
            auto& server = test.server;
            server.shared.store.path = path;
            server.shared.store.load();
            server.shared.saveDelay = 0ms;
            const auto clients = test.party({"anna", "boris"});
            auto& anna = *clients[0];
            auto& boris = *clients[1];
            test.send(boris, makeSetAvatar(boris, makeAvatarPng('a')));
            const auto version = lastReceived<SetAvatarResponse>(boris).avatar_version();
            REQUIRE(version > 0);
            // whether or not it is written yet
            test.send(anna, makeAvatarRequest(anna, {boris.id}));
            REQUIRE(lastReceived<Avatars>(anna).avatars(0).image() == makeAvatarPng('a'));
            stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty()));
            REQUIRE(std::empty(server.shared.store.pendingChanges));
            REQUIRE_FALSE(server.shared.store.writing);
            REQUIRE(avatarRows() == 1);
            // written: the server doesn't have it, it reads it
            REQUIRE_FALSE(server.shared.store.pendingAvatar(boris.id));
            test.send(anna, makeAvatarRequest(anna, {boris.id, anna.id}));
            const auto avatars = lastReceived<Avatars>(anna).avatars();
            REQUIRE(std::size(avatars) == 2);
            REQUIRE(avatars[0].version() == version);
            REQUIRE(avatars[0].image() == makeAvatarPng('a'));
            REQUIRE(avatars[1].version() == 0);
            stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        }
    }
}

TEST_CASE("the password is checked off the thread of the tables")
{
    auto passwordChecker = net::io_context{}; // runs only when the test runs it
    auto test = TestServer{passwordChecker.get_executor()};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    userByPlayerId(data, idOf("dmitri"))->get().set_password(hashPassword("secret"));
    const auto clients = test.party({"anna", "boris", "clara"});
    test.readyCheck(clients);
    const auto table = test.tableOf("anna");
    REQUIRE(table->stage == GameStage::BIDDING);
    auto& dmitri = test.connect("dmitri");

    auto scope = ex::async_scope{};
    scope.spawn(stdx::starts_on(test.pool.get_scheduler(), test.dispatch(dmitri, makeLoginRequest(dmitri, "secret"))));
    // the login waits for its password check, the game goes on meanwhile
    auto& bidder = test.clientOf(table->whoseTurnId());
    // the others are told of the bid, whoever bids first
    const auto& observer = &bidder == clients[0] ? *clients[1] : *clients[0];
    const auto bids = std::size(received<Bidding>(observer));
    test.bid(*table, PREF_PASS);
    REQUIRE(table->player(bidder.id).bid == PREF_PASS);
    REQUIRE(std::size(received<Bidding>(observer)) == bids + 1);
    REQUIRE(dmitri.session.id == 0);
    REQUIRE(std::empty(dmitri.inbox));

    REQUIRE(passwordChecker.run() > 0); // checks the password
    stdx::sync_wait(scope.on_empty());
    TestServer::drain(dmitri);
    REQUIRE(dmitri.session.id != 0);
    const auto responses = received<LoginResponse>(dmitri);
    REQUIRE(std::size(responses) == 1);
    REQUIRE(std::empty(responses.front().error()));
    REQUIRE(seatedIds(*test.tableOf("dmitri")) == idsOf({"dmitri"}));
}

namespace {

// As many game threads as the machine runs at once, two at least: what shares a strand still takes turns then, and
// the rest really runs at once
[[nodiscard]] auto manyThreads() -> std::uint32_t
{ return std::max(2U, std::thread::hardware_concurrency()); }

[[nodiscard]] auto isOnStrand(const net::any_io_executor& executor) -> bool
{
    const auto* const strand = executor.target<net::strand<net::any_io_executor>>();
    return strand != nullptr and strand->running_in_this_thread();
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

// The directory, the tables and the sessions say the same. Read while the server idles.
auto requireConsistent(const Server& server) -> void
{
    const auto& shared = server.shared;
    REQUIRE(shared.lobbies->size() == std::size(shared.tables));
    auto seated = 0uz;
    for (const auto& [tableId, table] : shared.tables) {
        INFO("table " << tableId);
        REQUIRE_FALSE(table->isClosed);
        const auto lobby = shared.lobbies->find(tableId);
        REQUIRE(lobby);
        REQUIRE(toSet(lobby->players) == seatedIds(*table));
        REQUIRE(lobby->kind == table->kind);
        for (const auto& [playerId, player] : table->players) {
            INFO("player " << playerId);
            REQUIRE(shared.sessions.contains(playerId));
            REQUIRE(shared.sessions.at(playerId) == player.sessionId);
        }
        seated += std::size(table->players);
    }
    REQUIRE(std::size(shared.sessions) == seated);
}

// A new connection of the user with a token of its own, not sent to the server yet
auto connectWithToken(TestServer& test, const std::string_view name) -> Client&
{
    auto& client = test.connect(name);
    client.authToken = bytes2hex(generateToken());
    addAuthToken(test.server.shared.store, client.id, hashToken(hex2bytes(client.authToken)));
    return client;
}

} // namespace

// The server on many game threads: a table, a connection and the shared state run on a strand each, so the tables
// run at once while the steps of one table take turns
TEST_CASE("the ladder")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& store = server.shared.store;
    auto& data = store.data;
    // season 1, games 1-10, is finished: p00 won it, p01 was second; season 2, the current one, starts with game 100
    for (const auto& [id, firstGameId] : {std::pair{1, 1}, std::pair{2, 100}}) {
        auto* season = data.add_seasons();
        season->set_id(id);
        season->set_first_game_id(firstGameId);
    }
    const auto play = [](User& user, const std::int32_t firstGameId, const std::int32_t count, const std::int32_t mmr) {
        for (auto gameId = firstGameId; gameId < firstGameId + count; ++gameId) {
            auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId);
            game.set_mmr(gameId == firstGameId ? mmr : 0);
            *user.add_games() = game;
        }
    };
    // 59 players are ranked in season 2, one by 10 MMR behind the other; p59 hasn't played in it
    static constexpr auto Players = 60;
    const auto nameOf = [](const int i) { return fmt::format("p{:02}", i); };
    auto ids = std::vector<std::string>{};
    for (auto i = 0; i < Players; ++i) {
        auto& user = addUser(data, nameOf(i));
        ids.emplace_back(user.player_id());
        if (i < 2) { play(user, 1, SeasonGames, i == 0 ? 5 : -5); }
        if (i < Players - 1) { play(user, 100, SeasonGames, 600 - (10 * i)); }
    }
    auto& player = test.auth("p55");
    const auto idOf = [&](const int i) { return ids.at(static_cast<std::size_t>(i)); };
    const auto ask = [&](Client& client, const std::vector<std::string>& others) {
        auto request = makeFrom<LadderStandingsRequest>(client.id);
        for (const auto& other : others) { request.add_player_ids(other); }
        test.send(client, request);
        const auto result = received<LadderStandings>(client);
        REQUIRE_FALSE(std::empty(result));
        return result.back();
    };

    SECTION("the top, the rows of the player and of the ones they ask for, and the leagues")
    {
        const auto board = ask(player, {idOf(59), "nobody", player.id, idOf(3), idOf(4)});
        REQUIRE(board.season() == 2);
        REQUIRE(board.ranked() == Players - 1);
        REQUIRE(board.top_size() == MaxLadderTop);
        for (auto i = 0; i < MaxLadderTop; ++i) {
            const auto& entry = board.top(i);
            REQUIRE(entry.player_name() == nameOf(i));
            REQUIRE(entry.place() == i + 1);
            REQUIRE(entry.mmr() == 600 - (10 * i));
            REQUIRE(entry.games() == SeasonGames);
        }
        // the bands of 59 players: the champion, Diamond to the place ceil(2% * 59) = 2, Platinum to 6, Gold to 21,
        // Silver to 36, Bronze
        const auto leagueAt = [&](const int place) { return board.top(place - 1).league(); };
        REQUIRE(leagueAt(1) == LEAGUE_CHAMPION);
        REQUIRE(leagueAt(2) == LEAGUE_DIAMOND);
        REQUIRE((leagueAt(3) == LEAGUE_PLATINUM and leagueAt(6) == LEAGUE_PLATINUM));
        REQUIRE((leagueAt(7) == LEAGUE_GOLD and leagueAt(21) == LEAGUE_GOLD));
        REQUIRE((leagueAt(22) == LEAGUE_SILVER and leagueAt(36) == LEAGUE_SILVER));
        REQUIRE(leagueAt(37) == LEAGUE_BRONZE);
        REQUIRE(board.top(0).awards().awards_size() == 1);
        REQUIRE(board.top(0).awards().awards(0).league() == LEAGUE_CHAMPION);
        REQUIRE(board.top(1).awards().awards(0).league() == LEAGUE_SILVER); // the second of two is in the first 60%
        REQUIRE(board.top(2).awards().awards_size() == 0);

        const auto cutoffs = board.cutoffs()
            | rv::transform([](const LeagueCutoff& c) { return std::tuple{c.league(), c.place(), c.mmr()}; })
            | rng::to_vector;
        REQUIRE(
            cutoffs
            == std::vector<std::tuple<League, std::int32_t, std::int32_t>>{
                {LEAGUE_SILVER, 36, 250},
                {LEAGUE_GOLD, 21, 400},
                {LEAGUE_PLATINUM, 6, 550},
                {LEAGUE_DIAMOND, 2, 590},
                {LEAGUE_CHAMPION, 1, 600}});

        // the player first, out of the top, then the ones asked for who are users, two at most
        REQUIRE(board.players_size() == 2);
        const auto& own = board.players(0);
        REQUIRE(own.player_id() == player.id);
        REQUIRE(own.place() == 56);
        REQUIRE(own.league() == LEAGUE_BRONZE);
        REQUIRE(own.mmr() == 50);
        const auto& unranked = board.players(1);
        REQUIRE(unranked.player_name() == nameOf(59));
        REQUIRE(unranked.place() == 0);
        REQUIRE(unranked.league() == LEAGUE_NONE);
        REQUIRE(unranked.games() == 0);
        REQUIRE(unranked.mmr() == 0);
    }

    SECTION("a game played moves the player in the standings")
    {
        store.recordUserGame(player.id, makeUserGame(200, 60, 1, 2, 3, 1000));
        const auto board = ask(player, {});
        REQUIRE(board.top(0).player_id() == player.id);
        REQUIRE(board.top(0).league() == LEAGUE_CHAMPION);
        REQUIRE(board.top(0).mmr() == 1050);
        REQUIRE(board.top(1).player_name() == nameOf(0));
        REQUIRE(board.players(0).place() == 1);
    }

    SECTION("the standings are made again only after a while")
    {
        server.shared.standingsRefresh = 1h;
        REQUIRE(ask(player, {}).players(0).place() == 56);
        store.recordUserGame(player.id, makeUserGame(200, 60, 1, 2, 3, 1000));
        REQUIRE(ask(player, {}).players(0).place() == 56);
        // a new season can't wait
        store.data.add_seasons()->set_id(3);
        store.data.mutable_seasons()->rbegin()->set_first_game_id(300);
        const auto board = ask(player, {});
        REQUIRE(board.season() == 3);
        REQUIRE(board.ranked() == 0);
        REQUIRE(board.top_size() == 0);
        REQUIRE(board.cutoffs_size() == 0);
        REQUIRE(board.players(0).place() == 0);
    }

    SECTION("a request is of the player of the connection only")
    {
        auto& other = test.auth("p10");
        test.send(other, makeFrom<LadderStandingsRequest>(player.id));
        REQUIRE(std::empty(received<LadderStandings>(other)));
    }

    SECTION("a player who hides is left out of the ladder of the others, and sees their own row")
    {
        auto& hiding = test.auth("p01");
        const auto visibility = [&](Client& client) {
            const auto answers = received<LadderVisibility>(client);
            REQUIRE_FALSE(std::empty(answers));
            return answers.back().hidden();
        };
        // shown by default
        test.send(hiding, makeFrom<LadderVisibilityRequest>(hiding.id));
        REQUIRE_FALSE(visibility(hiding));

        auto hide = makeFrom<SetLadderVisibility>(hiding.id);
        hide.set_hidden(true);
        test.send(hiding, hide);
        REQUIRE(visibility(hiding));
        REQUIRE(store.data.users(1).hidden_from_ladder());
        test.send(hiding, makeFrom<LadderVisibilityRequest>(hiding.id));
        REQUIRE(visibility(hiding));

        // the others: the top goes on without them, everyone keeps their place; asked for, they aren't there either
        const auto board = ask(player, {hiding.id});
        REQUIRE(board.top_size() == MaxLadderTop);
        REQUIRE(rng::none_of(board.top(), [&](const LadderEntry& entry) { return entry.player_id() == hiding.id; }));
        REQUIRE(board.top(0).place() == 1);
        REQUIRE(board.top(1).player_name() == nameOf(2));
        REQUIRE(board.top(1).place() == 3);
        REQUIRE(board.top(MaxLadderTop - 1).place() == MaxLadderTop + 1);
        REQUIRE(board.players_size() == 1);
        REQUIRE(board.players(0).place() == 56);
        // the one who hides
        const auto own = ask(hiding, {});
        REQUIRE(own.top(1).player_id() == hiding.id);
        REQUIRE(own.players(0).place() == 2);

        // back in the ladder
        hide.set_hidden(false);
        test.send(hiding, hide);
        REQUIRE_FALSE(visibility(hiding));
        REQUIRE(ask(player, {}).top(1).player_id() == hiding.id);
    }

    SECTION("the visibility is of the player of the connection only")
    {
        auto& other = test.auth("p10");
        auto hide = makeFrom<SetLadderVisibility>(player.id);
        hide.set_hidden(true);
        test.send(other, hide);
        REQUIRE(std::empty(received<LadderVisibility>(other)));
        REQUIRE_FALSE(store.data.users(55).hidden_from_ladder());
    }
}

TEST_CASE("the strands")
{
    static constexpr auto Tables = 64uz;
    // more threads than the machine runs at once: a step is put aside in the middle for another one
    const auto threads = GENERATE(manyThreads(), 2 * manyThreads());
    INFO("threads: " << threads);
    auto test = TestServer{{}, {}, threads};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    const auto nameOf
        = [](const std::size_t table, const std::size_t seat) { return fmt::format("u{}-{}", table, seat); };
    // friends by the table: the indexes of the store are made when it is loaded, the data is scanned here
    for (auto t = 0uz; t < Tables; ++t) {
        for (auto i = 0uz; i < NumberOfPlayers; ++i) { addUser(data, nameOf(t, i)); }
    }
    const auto befriendTables = [&] {
        for (auto t = 0uz; t < Tables; ++t) {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                for (auto j = 0uz; j < NumberOfPlayers; ++j) {
                    if (i != j) {
                        data.mutable_users(static_cast<int>((t * NumberOfPlayers) + i))
                            ->add_friends(idOf(nameOf(t, j)));
                    }
                }
            }
        }
    };
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-strands-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    // the data goes through the database, as in the server: the store has its indexes then
    const auto loadStore = [&] {
        server.shared.store.path = dir / "game.db";
        REQUIRE(storeGameData(server.shared.store.path, data));
        server.shared.store.load();
        server.shared.saveDelay = 0ms;
    };
    auto failures = std::atomic_size_t{}; // of the pieces that run off the thread of the test
    // the server is stopped before it goes: a write of the data may be on its way
    auto stop = ex::scope_guard{[&] noexcept {
        if (not server.shared.isStopping) {
            stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        }
    }};

    SECTION("a step stays on its strand, the shared state on its own")
    {
        loadStore();
        auto& client = connectWithToken(test, nameOf(0, 0));
        test.send(client, makeAuthRequest(client));
        const auto table = tableById(server, client.session.tableId);
        REQUIRE(table);
        const auto step = [&]() -> task<> {
            for (auto i = 0; i < 1000; ++i) {
                if (not isOnStrand(table->ex)) { ++failures; }
                if (co_await server.shared.findTable(table->id) != table) { ++failures; }
                if (not isOnStrand(table->ex) or isOnStrand(server.shared.ex)) { ++failures; }
                co_await sleepFor(0ms, server.ex); // whatever it waits for, on whatever thread
                if (not isOnStrand(table->ex)) { ++failures; }
            }
        };
        const auto shared = [&]() -> task<> {
            co_await exec::reschedule_coroutine_on(server.shared.sch);
            for (auto i = 0; i < 1000; ++i) {
                co_await sleepFor(0ms, server.ex);
                if (not isOnStrand(server.shared.ex) or isOnStrand(table->ex)) { ++failures; }
            }
        };
        stdx::sync_wait(stdx::when_all(stdx::starts_on(table->sch, step()), stdx::starts_on(table->sch, shared())));
        REQUIRE(failures == 0);
    }

    SECTION("the tables play at once")
    {
        befriendTables();
        loadStore();
        auto clients = std::vector<Client*>{};
        for (auto t = 0uz; t < Tables; ++t) {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) { clients.push_back(&connectWithToken(test, nameOf(t, i))); }
        }
        // what the player to move at the table does next: read on the strand of the table
        struct Move {
            PlayerId playerId;
            CardName card;
        };
        const auto nextMove = [](const TablePtr table) -> task<Move> {
            const auto playerId = PlayerId{table->whoseTurnId()};
            const auto& hand = table->player(playerId).hand;
            co_return Move{.playerId = playerId, .card = std::empty(hand) ? CardName{} : *std::begin(hand)};
        };
        // a table from the logins to the end of its first deal, which everyone passes
        const auto play = [&](const std::size_t t) -> task<> {
            const auto clientAt = [&](const std::size_t i) -> Client& { return *clients[(t * NumberOfPlayers) + i]; };
            const auto send = [&](Client& client, const auto& method) -> task<> {
                co_await test.dispatch(client, method);
                for (auto i = 0uz; i < NumberOfPlayers; ++i) { drainQuietly(clientAt(i)); }
            };
            for (auto i = 0uz; i < NumberOfPlayers; ++i) { co_await send(clientAt(i), makeAuthRequest(clientAt(i))); }
            // the first one invites the others, who leave the tables they were alone at
            for (auto i = 1uz; i < NumberOfPlayers; ++i) {
                co_await send(clientAt(0), makePartyInvite(clientAt(0).id, clientAt(i).id));
                co_await send(
                    clientAt(i),
                    makePartyInviteReply(clientAt(0).id, clientAt(i).id, PartyInviteState::INVITE_ACCEPTED));
            }
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                using enum ReadyCheckState;
                co_await send(clientAt(i), makeReadyCheck(clientAt(i).id, i == 0 ? REQUESTED : ACCEPTED));
            }
            const auto table = co_await server.shared.findTable(clientAt(0).session.tableId);
            if (not table) {
                ++failures;
                co_return;
            }
            for (auto move = 0; move < 3 + 30; ++move) {
                const auto [playerId, card] = co_await stdx::starts_on(table->sch, nextMove(table));
                auto* mover = static_cast<Client*>(nullptr);
                for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                    if (clientAt(i).id == playerId) { mover = &clientAt(i); }
                }
                if (mover == nullptr or (move >= 3 and std::empty(card))) {
                    ++failures;
                    co_return;
                }
                if (move < 3) {
                    co_await send(*mover, makeBidding(playerId, PREF_PASS));
                } else {
                    co_await send(*mover, makePlayCard(playerId, card));
                }
                // the standings of everyone, while the deals of the tables change them
                auto request = makeFrom<LadderStandingsRequest>(mover->id);
                for (auto i = 0uz; i < NumberOfPlayers; ++i) { request.add_player_ids(clientAt(i).id); }
                co_await send(*mover, request);
            }
        };
        auto work = std::vector<task<>>{};
        for (auto t = 0uz; t < Tables; ++t) { work.push_back(play(t)); }
        test.runAll(std::move(work));

        REQUIRE(failures == 0);
        requireConsistent(server);
        REQUIRE(std::size(server.shared.tables) == Tables);
        auto gameIds = std::set<std::int32_t>{};
        for (const auto& [tableId, table] : server.shared.tables) {
            INFO("table " << tableId);
            REQUIRE(table->phase() == TablePhase::Game);
            REQUIRE(table->stage == GameStage::BIDDING);
            REQUIRE(table->dealId == 2);
            gameIds.insert(table->gameId);
        }
        // every game has its own ID, none is skipped
        REQUIRE(std::size(gameIds) == Tables);
        REQUIRE(*std::begin(gameIds) == 1);
        REQUIRE(*std::rbegin(gameIds) == static_cast<std::int32_t>(Tables));
        for (const auto* client : clients) {
            INFO(client->name);
            REQUIRE(std::empty(client->closeReason));
            REQUIRE(std::size(received<TableOrder>(*client)) == 1);
            REQUIRE(std::size(received<PlayCard>(*client)) == 30);
            REQUIRE(std::size(received<DealFinished>(*client)) == 1);
            REQUIRE(std::size(received<DealCards>(*client)) == 2);
        }
        // one game each ranks everyone who played
        auto& asking = *clients.front();
        test.send(asking, makeFrom<LadderStandingsRequest>(asking.id));
        const auto standings = received<LadderStandings>(asking).back();
        REQUIRE(standings.ranked() == static_cast<std::int32_t>(std::size(clients)));
        REQUIRE(standings.top_size() == MaxLadderTop);
        REQUIRE(standings.players(0).games() == 1);
        REQUIRE(standings.players(0).place() > 0);
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        const auto stored = loadGameData(server.shared.store.path);
        REQUIRE(std::size(stored.games()) == Tables);
        for (const auto& game : stored.games()) { REQUIRE(std::size(game.deals()) == 1); }
        for (const auto& user : stored.users()) { REQUIRE(std::size(user.games()) == 1); }
    }

    SECTION("a table starts one game, however many answers to the ready check come at once")
    {
        befriendTables();
        loadStore();
        auto clients = std::vector<Client*>{};
        for (auto t = 0uz; t < Tables; ++t) {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                clients.push_back(&connectWithToken(test, nameOf(t, i)));
                test.send(*clients.back(), makeAuthRequest(*clients.back()));
                if (i != 0) { test.join(*clients[t * NumberOfPlayers], *clients.back()); }
            }
        }
        REQUIRE(std::size(server.shared.tables) == Tables);
        // every player answers twice, and a connection sends one message at a time
        const auto answer = [&](Client& client) -> task<> {
            for (auto i = 0; i < 2; ++i) {
                co_await test.dispatch(client, makeReadyCheck(client.id, ReadyCheckState::ACCEPTED));
            }
        };
        auto work = std::vector<task<>>{};
        for (auto* client : clients) { work.push_back(answer(*client)); }
        test.runAll(std::move(work));
        for (auto* client : clients) { TestServer::drain(*client); }

        requireConsistent(server);
        REQUIRE(server.shared.store.gameId == static_cast<std::int32_t>(Tables));
        for (const auto& [tableId, table] : server.shared.tables) {
            INFO("table " << tableId);
            REQUIRE(table->phase() == TablePhase::Game);
            REQUIRE(table->dealId == 1);
            REQUIRE_FALSE(table->isGameStarting);
        }
        for (const auto* client : clients) {
            INFO(client->name);
            REQUIRE(std::size(received<TableOrder>(*client)) == 1);
            REQUIRE(std::size(received<DealCards>(*client)) == 1);
            REQUIRE(std::size(server.shared.store.currentSeasonGames(client->id).games()) == 1);
        }
    }

    SECTION("solo players look for a match at once: every table is filled")
    {
        loadStore(); // nobody has friends
        auto clients = std::vector<Client*>{};
        for (auto p = 0uz; p < Tables * NumberOfPlayers; ++p) {
            clients.push_back(&connectWithToken(test, nameOf(p / NumberOfPlayers, p % NumberOfPlayers)));
            test.send(*clients.back(), makeAuthRequest(*clients.back()));
        }
        REQUIRE(std::size(server.shared.tables) == Tables * NumberOfPlayers);
        auto work = std::vector<task<>>{};
        for (auto* client : clients) { work.push_back(test.dispatch(*client, makeFrom<FindMatch>(client->id))); }
        test.runAll(std::move(work));
        for (auto* client : clients) { TestServer::drain(*client); }

        // whoever came first to a table: nobody waits while there are three to play
        requireConsistent(server);
        REQUIRE(std::size(server.shared.tables) == Tables);
        REQUIRE_FALSE(server.shared.lobbies->findOpenMatch());
        for (const auto& [tableId, table] : server.shared.tables) {
            INFO("table " << tableId);
            REQUIRE(table->kind == PartyKind::MATCH);
            REQUIRE(table->phase() == TablePhase::Seated);
        }
        for (const auto* client : clients) {
            INFO(client->name);
            REQUIRE(std::empty(client->closeReason));
            const auto table = tableByPlayer(server, client->id);
            REQUIRE(table);
            REQUIRE(table->id == client->session.tableId);
            REQUIRE(table->isSeated(client->session));
            REQUIRE(table->player(client->id).conn.ch == client->ch);
            // the server has asked everyone once whether they are ready, after the last one came
            const auto checks = received<ReadyCheck>(*client);
            REQUIRE(std::size(checks) == 1);
            REQUIRE(std::empty(checks.front().player_id()));
            // and everyone knows the two others
            const auto states = received<PartyState>(*client);
            REQUIRE_FALSE(std::empty(states));
            const auto joined = received<PlayerJoined>(*client);
            auto known = toSet(states.back().players() | rv::transform(&PPlayer::player_id));
            for (const auto& other : joined) { known.insert(PlayerId{other.player_id()}); }
            REQUIRE(known == seatedIds(*table));
        }
        // they all are: a game per table
        work.clear();
        for (auto* client : clients) {
            work.push_back(test.dispatch(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED)));
        }
        test.runAll(std::move(work));
        for (auto* client : clients) { TestServer::drain(*client); }
        requireConsistent(server);
        REQUIRE(server.shared.store.gameId == static_cast<std::int32_t>(Tables));
        for (const auto& [tableId, table] : server.shared.tables) {
            INFO("table " << tableId);
            REQUIRE(table->phase() == TablePhase::Game);
        }
    }

    SECTION("players come to parties and leave them at once")
    {
        befriendTables();
        loadStore();
        auto clients = std::vector<Client*>{};
        for (auto p = 0uz; p < Tables * NumberOfPlayers; ++p) {
            clients.push_back(&connectWithToken(test, nameOf(p / NumberOfPlayers, p % NumberOfPlayers)));
            test.send(*clients.back(), makeAuthRequest(*clients.back()));
        }
        // the first of the friends invites the two others, who answer while the first one leaves and comes back:
        // an invitation is to the table, so whoever accepts gets to it or stays
        const auto clientAt
            = [&](const std::size_t t, const std::size_t i) -> Client& { return *clients[(t * NumberOfPlayers) + i]; };
        for (auto t = 0uz; t < Tables; ++t) {
            for (auto i = 1uz; i < NumberOfPlayers; ++i) { test.invite(clientAt(t, 0), clientAt(t, i)); }
        }
        const auto accept = [&](const std::size_t t, const std::size_t i) -> task<> {
            auto& client = clientAt(t, i);
            co_await test.dispatch(
                client, makePartyInviteReply(clientAt(t, 0).id, client.id, PartyInviteState::INVITE_ACCEPTED));
            co_await test.dispatch(client, makeFrom<LeaveParty>(client.id));
        };
        const auto wander = [&](const std::size_t t) -> task<> {
            auto& client = clientAt(t, 0);
            co_await test.dispatch(client, makeFrom<FindMatch>(client.id));
            co_await test.dispatch(client, makeFrom<LeaveParty>(client.id));
        };
        auto work = std::vector<task<>>{};
        for (auto t = 0uz; t < Tables; ++t) {
            work.push_back(wander(t));
            for (auto i = 1uz; i < NumberOfPlayers; ++i) { work.push_back(accept(t, i)); }
        }
        test.runAll(std::move(work));
        for (auto* client : clients) { TestServer::drain(*client); }

        // everyone is solo again, at a table of their own, with the connection they had
        requireConsistent(server);
        REQUIRE(std::size(server.shared.tables) == Tables * NumberOfPlayers);
        REQUIRE(std::empty(server.shared.invites));
        REQUIRE(std::empty(server.shared.invitesByTable));
        for (const auto* client : clients) {
            INFO(client->name);
            REQUIRE(std::empty(client->closeReason));
            const auto table = tableByPlayer(server, client->id);
            REQUIRE(table);
            REQUIRE(table->kind == PartyKind::PARTY);
            REQUIRE(seatedIds(*table) == std::set<PlayerId>{client->id});
            REQUIRE(table->id == client->session.tableId);
            REQUIRE(table->isSeated(client->session));
            REQUIRE(table->player(client->id).conn.ch == client->ch);
        }
    }

    SECTION("a player changes the table while another connection of theirs comes: the latest one keeps the seat")
    {
        loadStore(); // nobody has friends
        static constexpr auto Players = Tables;
        auto before = std::vector<Client*>{};
        auto after = std::vector<Client*>{};
        for (auto p = 0uz; p < Players; ++p) {
            before.push_back(&connectWithToken(test, nameOf(p, 0)));
            test.send(*before.back(), makeAuthRequest(*before.back()));
        }
        auto work = std::vector<task<>>{};
        for (auto p = 0uz; p < Players; ++p) {
            work.push_back(test.dispatch(*before[p], makeFrom<FindMatch>(before[p]->id)));
            after.push_back(&connectWithToken(test, nameOf(p, 0)));
            work.push_back(test.dispatch(*after.back(), makeAuthRequest(*after.back())));
        }
        test.runAll(std::move(work));
        for (auto* client : before) { TestServer::drain(*client); }
        for (auto* client : after) { TestServer::drain(*client); }

        // wherever the player is now, they sit there once, with the new connection
        requireConsistent(server);
        for (auto p = 0uz; p < Players; ++p) {
            INFO(after[p]->name);
            REQUIRE(after[p]->session.id != 0);
            REQUIRE(std::empty(after[p]->closeReason));
            const auto table = tableByPlayer(server, after[p]->id);
            REQUIRE(table);
            REQUIRE(table->id == after[p]->session.tableId);
            REQUIRE(table->isSeated(after[p]->session));
            REQUIRE(table->player(after[p]->id).conn.ch == after[p]->ch);
            REQUIRE(before[p]->closeReason == AnotherTabConnected);
            REQUIRE_FALSE(table->isSeated(before[p]->session));
        }
    }

    SECTION("two connections of a player get to the table at once: the latest one keeps the seat")
    {
        loadStore(); // nobody has friends: a table per player
        static constexpr auto Players = Tables;
        auto clients = std::vector<std::array<Client*, 2>>{};
        auto work = std::vector<task<>>{};
        for (auto p = 0uz; p < Players; ++p) {
            auto& pair = clients.emplace_back();
            for (auto*& client : pair) {
                client = &connectWithToken(test, nameOf(p, 0));
                work.push_back(test.dispatch(*client, makeAuthRequest(*client)));
            }
        }
        test.runAll(std::move(work));
        for (const auto& pair : clients) {
            for (auto* client : pair) { TestServer::drain(*client); }
        }

        requireConsistent(server);
        REQUIRE(std::size(server.shared.tables) == Players);
        for (const auto& pair : clients) {
            INFO(pair[0]->name);
            const auto table = tableByPlayer(server, pair[0]->id);
            REQUIRE(table);
            REQUIRE(seatedIds(*table) == std::set<PlayerId>{pair[0]->id});
            const auto isSeated = [&](const Client* client) { return table->isSeated(client->session); };
            REQUIRE(rng::count_if(pair, isSeated) == 1);
            const auto& winner = isSeated(pair[0]) ? *pair[0] : *pair[1];
            const auto& loser = isSeated(pair[0]) ? *pair[1] : *pair[0];
            REQUIRE(table->player(winner.id).conn.ch == winner.ch);
            REQUIRE(std::empty(winner.closeReason));
            REQUIRE(std::size(received<AuthResponse>(winner)) == 1);
            REQUIRE(loser.closeReason == AnotherTabConnected);
        }
    }

    SECTION("two players who ask each other to be friends at once are friends, once")
    {
        loadStore(); // nobody has friends
        auto pairs = std::vector<std::array<Client*, 2>>{};
        for (auto t = 0uz; t < Tables; ++t) {
            auto& pair = pairs.emplace_back();
            for (auto i = 0uz; i < std::size(pair); ++i) {
                pair[i] = &connectWithToken(test, nameOf(t, i));
                test.send(*pair[i], makeAuthRequest(*pair[i]));
                REQUIRE(pair[i]->session.id != 0);
            }
        }
        auto work = std::vector<task<>>{};
        for (const auto& [lhs, rhs] : pairs) {
            work.push_back(test.dispatch(*lhs, makeFriendRequest(*lhs, rhs->id)));
            work.push_back(test.dispatch(*rhs, makeFriendRequest(*rhs, lhs->id)));
        }
        test.runAll(std::move(work));
        const auto& store = server.shared.store;
        for (const auto& pair : pairs) {
            for (auto* client : pair) { TestServer::drain(*client); }
            const auto& [lhs, rhs] = pair;
            INFO(lhs->name);
            for (const auto& [self, other] : {std::pair{lhs, rhs}, std::pair{rhs, lhs}}) {
                const auto& user = userByPlayerId(store, self->id)->get();
                REQUIRE(rng::count(user.friends(), other->id) == 1);
                REQUIRE(std::empty(user.friend_requests()));
                REQUIRE(std::empty(store.incomingFriendRequests(self->id)));
            }
            // one of them has asked, the other one has made them friends
            const auto answers = std::multiset{
                received<FriendRequestResponse>(*lhs).back().error(),
                received<FriendRequestResponse>(*rhs).back().error()};
            REQUIRE(
                answers
                == std::multiset{FriendRequestError::FRIEND_REQUEST_OK, FriendRequestError::FRIEND_REQUEST_ACCEPTED});
        }
        // the database has them once, as the memory of the server does
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
        auto db = SQLite::Database{server.shared.store.path.string(), SQLite::OPEN_READONLY};
        REQUIRE(db.execAndGet("SELECT count(*) FROM friends").getInt() == static_cast<int>(Tables * 2));
        REQUIRE(db.execAndGet("SELECT count(*) FROM friend_requests").getInt() == 0);
    }

    SECTION("a player comes back while they log out with the previous connection: they stay")
    {
        loadStore(); // nobody has friends: a table per player
        static constexpr auto Players = Tables;
        auto before = std::vector<Client*>{};
        auto after = std::vector<Client*>{};
        for (auto p = 0uz; p < Players; ++p) {
            before.push_back(&connectWithToken(test, nameOf(p, 0)));
            test.send(*before.back(), makeAuthRequest(*before.back()));
            REQUIRE(before.back()->session.id != 0);
        }
        auto work = std::vector<task<>>{};
        for (auto p = 0uz; p < Players; ++p) {
            auto logout = makeFrom<Logout>(before[p]->id);
            logout.set_auth_token(before[p]->authToken);
            work.push_back(test.dispatch(*before[p], logout));
            after.push_back(&connectWithToken(test, nameOf(p, 0)));
            work.push_back(test.dispatch(*after.back(), makeAuthRequest(*after.back())));
        }
        test.runAll(std::move(work));
        for (auto* client : after) { TestServer::drain(*client); }

        // whichever came first, the player sits at one table with the new connection, and the directory knows it
        requireConsistent(server);
        REQUIRE(std::size(server.shared.tables) == Players);
        for (const auto* client : after) {
            INFO(client->name);
            REQUIRE(client->session.id != 0);
            REQUIRE(std::empty(client->closeReason));
            const auto table = tableByPlayer(server, client->id);
            REQUIRE(table);
            REQUIRE(table->id == client->session.tableId);
            REQUIRE(table->isSeated(client->session));
            REQUIRE(table->player(client->id).conn.ch == client->ch);
        }
    }
}

namespace {

// How late a 1 ms timer on the game threads fires: the longest stretches all of them were busy with something else
class StallProbe {
public:
    explicit StallProbe(TestServer& test)
        : m_ex{test.server.ex}
    { m_scope.spawn(stdx::starts_on(test.pool.get_scheduler(), run())); }
    StallProbe(const StallProbe&) = delete;
    StallProbe(StallProbe&&) = delete;
    auto operator=(const StallProbe&) -> StallProbe& = delete;
    auto operator=(StallProbe&&) -> StallProbe& = delete;
    ~StallProbe()
    { stop(); }

    auto stop() -> void
    {
        m_isStopped = true;
        stdx::sync_wait(m_scope.on_empty());
    }

    [[nodiscard]] auto report() const -> std::string
    {
        auto sorted = m_lateness;
        rng::sort(sorted);
        const auto at = [&](const double q) {
            return std::empty(sorted)
                ? 0.
                : sorted[static_cast<std::size_t>(q * static_cast<double>(std::size(sorted) - 1))];
        };
        const auto over
            = [&](const double ms) { return rng::count_if(sorted, [ms](const double v) { return v > ms; }); };
        return fmt::format(
            "ticks: {}, late p50: {:.2f} ms, p99: {:.2f} ms, p99.9: {:.2f} ms, max: {:.2f} ms, >10 ms: {}, >50 ms: {}",
            std::size(sorted),
            at(0.5),
            at(0.99),
            at(0.999),
            std::empty(sorted) ? 0. : sorted.back(),
            over(10.),
            over(50.));
    }

private:
    auto run() -> task<>
    {
        while (not m_isStopped) {
            const auto start = std::chrono::steady_clock::now();
            co_await sleepFor(1ms, m_ex);
            const auto late = std::chrono::steady_clock::now() - start - 1ms;
            m_lateness.push_back(std::chrono::duration<double, std::milli>{late}.count());
        }
    }

    net::any_io_executor m_ex;
    ex::async_scope m_scope;
    std::atomic_bool m_isStopped;
    std::vector<double> m_lateness; // by the probe only, read once it is stopped
};

// The CPU time the process has spent so far, on all its threads
[[nodiscard]] auto processCpuTime() -> std::chrono::duration<double>
{
    auto ts = timespec{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return std::chrono::duration<double>{static_cast<double>(ts.tv_sec) + (static_cast<double>(ts.tv_nsec) / 1e9)};
}

// A count of the benchmark, from the environment: a positive integer
[[nodiscard]] auto benchCount(const char* const variable, const std::int32_t byDefault) -> std::int32_t
{
    const auto* const text = std::getenv(variable); // NOLINT(concurrency-mt-unsafe)
    if (text == nullptr) { return byDefault; }
    const auto value = std::string_view{text};
    auto result = std::int32_t{};
    const auto [end, error] = std::from_chars(std::data(value), std::data(value) + std::size(value), result);
    if (error != std::errc{} or end != std::data(value) + std::size(value) or result <= 0) {
        FAIL(
            variable
            << " must be a positive integer, up to "
            << std::numeric_limits<std::int32_t>::max()
            << ", not \""
            << value
            << "\"");
    }
    return result;
}

// The history of a server that has been running for a while: finished seasons, games with their deals. The games
// are in the data only to be stored: the server doesn't have them.
// Through the store, by its indexes: with a scan per game the history would take the square of its size to make.
auto addHistory(GameStore& store, const std::vector<PlayerId>& ids, const std::int32_t games) -> void
{
    auto& data = store.data;
    for (const auto& [id, firstGameId] :
         {std::pair{1, 1}, std::pair{2, (games / 3) + 1}, std::pair{3, (2 * games / 3) + 1}}) {
        auto& season = *data.add_seasons();
        season.set_id(id);
        season.set_started(1'700'000'000 + (id * 1'000'000));
        season.set_first_game_id(firstGameId);
    }
    auto deck = std::vector<CardName>{};
    for (const auto* suit : {PREF_SPADES, PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS}) {
        for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
            deck.push_back(fmt::format("{}_of_{}", rank, suit));
        }
    }
    for (auto gameId = 1; gameId <= games; ++gameId) {
        const auto first = static_cast<std::size_t>(gameId * 7) % std::size(ids);
        const auto players
            = std::array{ids[first], ids[(first + 1) % std::size(ids)], ids[(first + 2) % std::size(ids)]};
        auto hands = std::vector<std::pair<PlayerId, std::vector<CardName>>>{};
        auto trickHistory = std::vector<DealTrickEntry>{};
        for (auto i = 0uz; i < std::size(players); ++i) {
            hands.emplace_back(
                players[i],
                std::vector(
                    std::next(std::begin(deck), static_cast<std::ptrdiff_t>(i * 10)),
                    std::next(std::begin(deck), static_cast<std::ptrdiff_t>((i + 1) * 10))));
        }
        for (auto trick = 0uz; trick < 10; ++trick) {
            auto& entry = trickHistory.emplace_back();
            for (auto i = 0uz; i < std::size(players); ++i) {
                entry.plays.push_back({players[i], hands[i].second[trick]});
            }
            entry.winnerPlayerId = players[trick % 3];
        }
        const auto talon = std::vector{deck[30], deck[31]};
        auto scores = std::vector<std::pair<PlayerId, DealPlayerScore>>{};
        auto tricks = std::vector<std::pair<PlayerId, int>>{};
        auto choices = std::vector<std::pair<PlayerId, std::string>>{};
        for (auto i = 0uz; i < std::size(players); ++i) {
            auto& score = scores.emplace_back(players[i], DealPlayerScore{}).second;
            const auto mmr = ((gameId + static_cast<std::int32_t>(i)) % 21) - 10;
            score.set_mmr(mmr);
            tricks.emplace_back(players[i], i == 0 ? 6 : 2);
            choices.emplace_back(players[i], i == 0 ? std::string{PREF_SIX PREF_SPADE} : std::string{PREF_PASS});
            auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1'700'000'000 + gameId);
            game.set_mmr(mmr);
            game.set_duration(600);
            addOrUpdateUserGame(store, players[i], game);
        }
        auto& game = *data.add_games();
        game.set_id(gameId);
        *game.add_deals()
            = makeDeal(1, hands, talon, talon, players[0], PREF_SIX PREF_SPADE, choices, tricks, scores, trickHistory);
    }
}

// The server with a production-sized database and as many tables of three clients as PREF_BENCH_TABLES says (1024 by
// default), the games of the history as many as PREF_BENCH_HISTORY_GAMES (1000), the game threads as many as
// PREF_BENCH_THREADS (as the machine has): Catch2 passes no options to a test case.
// The log goes to a file in the temporary directory, as a server's log goes to a file or a journal.
// The tables act at once, as their players do: a message of every table, then the next ones.
// Nothing here may take the square of the number of tables: 32768 of them are 98304 clients.
struct BenchServer {
    using Clock = std::chrono::steady_clock;
    static constexpr auto PasswordLoginEvery = 32uz; // the first player of every 32nd table logs in with a password

    BenchServer()
        : Tables{static_cast<std::size_t>(benchCount("PREF_BENCH_TABLES", 1024))}
        , HistoryGames{benchCount("PREF_BENCH_HISTORY_GAMES", 1000)}
        , Threads{static_cast<std::uint32_t>(benchCount(
              "PREF_BENCH_THREADS", static_cast<std::int32_t>(std::max(1U, std::thread::hardware_concurrency()))))}
        , dir{makeDirectory()}
        , previousLogger{spdlog::default_logger()}
        , logger{installLogger(dir)}
        // as in the server: Argon2 on the password checkers, the database written by the writer
        , passwordCheckers{2}
        , writer{1}
        , test{passwordCheckers.get_executor(), writer.get_executor(), Threads}
        , server{test.server}
    {
        // as `--max-tables` of the server: a player is alone at a table until the party is made
        server.shared.maxTables = std::max(server.shared.maxTables, Tables * NumberOfPlayers);
        auto& data = server.shared.store.data;
        for (auto i = 0uz; i < Tables * NumberOfPlayers; ++i) {
            names.push_back(fmt::format("u{:04}", i));
            ids.emplace_back(addUser(data, names.back()).player_id());
        }
        // the users are where they were added: `addFriends` and `userByPlayerId` of the data scan them all
        const auto userAt = [&](const std::size_t i) -> User& { return *data.mutable_users(static_cast<int>(i)); };
        for (auto t = 0uz; t < Tables; ++t) {
            const auto base = t * NumberOfPlayers;
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                for (auto j = 0uz; j < NumberOfPlayers; ++j) {
                    if (i != j) { userAt(base + i).add_friends(ids[base + j]); }
                }
            }
        }
        addHistory(server.shared.store, ids, HistoryGames);
        password = "secret";
        const auto passwordHash = hashPassword(password); // once: Argon2 takes its time
        for (auto t = 0uz; t < Tables; t += PasswordLoginEvery) {
            userAt(t * NumberOfPlayers).set_password(passwordHash);
        }
        server.shared.store.path = dir / "game.db";
        REQUIRE(storeGameData(server.shared.store.path, data));
        initialSize = fs::file_size(server.shared.store.path);
        // The server starts with this history: it has neither the games nor what the users played in the finished
        // seasons. What the start costs is measured.
        const auto usersCount = data.users_size();
        data = GameData{}; // the history as it was made here is freed now, not as a part of the start
        const auto loadStart = Clock::now();
        server.shared.store.load();
        loadWall = std::chrono::duration<double>{Clock::now() - loadStart};
        REQUIRE(std::empty(data.games()));
        REQUIRE(data.users_size() == usersCount);
        REQUIRE(server.shared.store.gameId == HistoryGames);
        const auto userGamesOf = [](const GameData& gameData) {
            return rng::accumulate(gameData.users(), 0uz, std::plus{}, [](const User& user) {
                return static_cast<std::size_t>(user.games_size());
            });
        };
        // the third season of the history is the current one
        const auto currentSeasonGames = static_cast<std::size_t>(HistoryGames - (2 * HistoryGames / 3));
        REQUIRE(userGamesOf(data) == currentSeasonGames * NumberOfPlayers);

        for (auto i = 0uz; i < std::size(ids); ++i) { clients.push_back(&test.connect(names[i])); }
        probe.emplace(test);
        totalStart = Clock::now();
    }

    BenchServer(const BenchServer&) = delete;
    auto operator=(const BenchServer&) -> BenchServer& = delete;
    BenchServer(BenchServer&&) = delete;
    auto operator=(BenchServer&&) -> BenchServer& = delete;
    ~BenchServer()
    {
        spdlog::set_default_logger(previousLogger);
        auto error = std::error_code{};
        fs::remove_all(dir, error); // the log is open still, which a file system allows
    }

    [[nodiscard]] auto clientAt(const std::size_t t, const std::size_t i) const -> Client&
    { return *clients[(t * NumberOfPlayers) + i]; }

    // The client of the player to move at the table
    [[nodiscard]] auto clientToMove(const std::size_t t) const -> Client&
    {
        const auto& table = *tables[t];
        for (auto i = 0uz; i < NumberOfPlayers; ++i) {
            if (clientAt(t, i).id == table.whoseTurnId()) { return clientAt(t, i); }
        }
        FAIL("nobody to move");
        throw;
    }

    // A message of every table of `only` (all of them by default), all at once; `messageOf` gives the one of a table
    template<typename MessageOf>
    auto round(const MessageOf& messageOf, const std::vector<std::size_t>& only = {}) -> void
    {
        auto work = std::vector<task<>>{};
        if (std::empty(only)) {
            work.reserve(Tables);
            for (auto t = 0uz; t < Tables; ++t) { work.push_back(messageOf(t)); }
        } else {
            work.reserve(std::size(only));
            for (const auto t : only) { work.push_back(messageOf(t)); }
        }
        test.runAll(std::move(work));
        for (auto* client : clients) {
            TestServer::drain(*client);
            client->inbox.clear();
        }
    }

    template<typename Work>
    auto measure(const std::string_view phase, Work&& work) -> void
    {
        const auto cpu = processCpuTime();
        const auto start = Clock::now();
        work();
        const auto wall = std::chrono::duration<double>{Clock::now() - start};
        results.push_back(
            fmt::format(
                "{:>7}: wall {:7.3f} s, process CPU {:7.3f} s", phase, wall.count(), (processCpuTime() - cpu).count()));
    }

    // All the players log in, the first of some of the tables with the password
    auto seat() -> void
    {
        measure("seat", [&] {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                const auto withPassword = [&](const std::size_t t) { return i == 0 and t % PasswordLoginEvery == 0; };
                for (auto t = 0uz; t < Tables; ++t) {
                    if (withPassword(t)) { continue; }
                    auto& client = clientAt(t, i);
                    client.authToken = bytes2hex(generateToken());
                    // by the index of the store: not a scan of the users per login
                    addAuthToken(server.shared.store, client.id, hashToken(hex2bytes(client.authToken)));
                }
                round([&](const std::size_t t) {
                    auto& client = clientAt(t, i);
                    return withPassword(t) ? test.dispatch(client, makeLoginRequest(client, password))
                                           : test.dispatch(client, makeAuthRequest(client));
                });
            }
        });
        REQUIRE(rng::all_of(clients, [](const Client* client) { return client->session.id != 0; }));
        // The first of the friends invites the two others, who accept: a party per table
        measure("party", [&] {
            for (auto i = 1uz; i < NumberOfPlayers; ++i) {
                round([&](const std::size_t t) {
                    return test.dispatch(clientAt(t, 0), makePartyInvite(clientAt(t, 0).id, clientAt(t, i).id));
                });
                round([&](const std::size_t t) {
                    return test.dispatch(
                        clientAt(t, i),
                        makePartyInviteReply(clientAt(t, 0).id, clientAt(t, i).id, PartyInviteState::INVITE_ACCEPTED));
                });
            }
        });
        REQUIRE(rng::all_of(clients, [](const Client* client) { return client->session.id != 0; }));
        REQUIRE(std::size(server.shared.tables) == Tables);
        for (auto t = 0uz; t < Tables; ++t) { tables.push_back(tableById(server, clientAt(t, 0).session.tableId)); }
    }

    // One of the players requests the ready check, the others accept it: the game starts at every table
    auto ready(const std::string_view phase = "ready") -> void
    {
        measure(phase, [&] {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                round([&](const std::size_t t) {
                    using enum ReadyCheckState;
                    auto& client = clientAt(t, i);
                    return test.dispatch(client, makeReadyCheck(client.id, i == 0 ? REQUESTED : ACCEPTED));
                });
            }
        });
        REQUIRE(rng::all_of(tables, [](const TablePtr& table) { return table->phase() == TablePhase::Game; }));
    }

    // Stops the probe and the server (the final write), and returns the stalls of the game threads
    auto finish() -> std::string
    {
        totalWall = std::chrono::duration<double>{Clock::now() - totalStart};
        probe->stop();
        auto stalls = probe->report();
        probe.reset();
        stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown())); // the final write
        return stalls;
    }

    auto print(const std::string_view title, const std::string_view extra, const std::string_view stalls) const -> void
    {
        fmt::println(
            stderr,
            "\n{} tables {}, {} game threads, {} games of history\n"
            "database: {:.2f} MB -> {:.2f} MB, loaded in {:.3f} s\n{}\n{}{:>7}: wall {:7.3f} s\n"
            "stalls of the game threads: {}\n",
            Tables,
            title,
            Threads,
            HistoryGames,
            static_cast<double>(initialSize) / 1e6,
            static_cast<double>(fs::file_size(server.shared.store.path)) / 1e6,
            loadWall.count(),
            fmt::join(results, "\n"),
            extra,
            "total",
            totalWall.count(),
            stalls);
    }

    std::size_t Tables;
    std::int32_t HistoryGames;
    std::uint32_t Threads;

private:
    [[nodiscard]] static auto makeDirectory() -> fs::path
    {
        auto result = fs::temp_directory_path() / fmt::format("pref-bench-{}", ::getpid());
        fs::create_directories(result);
        return result;
    }

    static auto installLogger(const fs::path& dir) -> std::shared_ptr<spdlog::logger>
    {
        auto result = std::make_shared<spdlog::logger>(
            "bench", std::make_shared<spdlog::sinks::basic_file_sink_mt>((dir / "server.log").string()));
        result->set_pattern("[%Y-%m-%d %H:%M:%S][%^%l%$][%t][%!] %v");
        spdlog::set_default_logger(result);
        return result;
    }

    fs::path dir;
    std::shared_ptr<spdlog::logger> previousLogger;
    std::shared_ptr<spdlog::logger> logger;
    execpools::asio_thread_pool passwordCheckers;
    execpools::asio_thread_pool writer;

public:
    TestServer test;
    Server& server;
    std::vector<std::string> names;
    std::vector<PlayerId> ids;
    std::string password;
    std::vector<Client*> clients;
    std::vector<TablePtr> tables;
    std::vector<std::string> results;
    std::optional<StallProbe> probe;
    std::uintmax_t initialSize{};
    std::chrono::duration<double> loadWall{};
    Clock::time_point totalStart;
    std::chrono::duration<double> totalWall{};
};

// A deal of the benchmark is scripted, so that a game ends after a known number of deals, and not when the
// random cards say: the player to move holds all the spades, takes the contract of six of spades and wins
// most of the tricks. The server doesn't check the rules of the trick.
// The cards are dealt anew here, while the table idles: the recorded deal is the one that is played.
auto rigDeal(Table& table) -> void
{
    auto cards = std::vector<CardName>{};
    for (const auto& playerId : table.tableOrder) {
        const auto& hand = table.player(playerId).hand;
        cards.insert(std::end(cards), std::begin(hand), std::end(hand));
    }
    cards.insert(std::end(cards), std::begin(table.talon.cards), std::end(table.talon.cards));
    REQUIRE(std::size(cards) == 32);
    const auto isSpade = [](const CardName& card) { return card.ends_with("_of_" PREF_SPADES); };
    auto spades = std::vector<CardName>{};
    auto others = std::vector<CardName>{};
    rng::partition_copy(cards, std::back_inserter(spades), std::back_inserter(others), isSpade);
    REQUIRE(std::size(spades) == 8);
    const auto declarerId = PlayerId{table.whoseTurnId()};
    auto next = std::begin(others);
    const auto take = [&](const std::ptrdiff_t count) {
        auto result = std::vector(next, std::next(next, count));
        next = std::next(next, count);
        return result;
    };
    auto declarerHand = spades;
    rng::copy(take(2), std::back_inserter(declarerHand));
    table.talon.cards = take(2);
    for (const auto& playerId : table.tableOrder) {
        auto& hand = table.player(playerId).hand;
        hand.clear();
        if (playerId == declarerId) {
            hand.insert(std::begin(declarerHand), std::end(declarerHand));
        } else {
            const auto mine = take(10);
            hand.insert(std::begin(mine), std::end(mine));
        }
    }
    table.pendingDealHands = table.tableOrder
        | rv::transform([&](const auto& playerId) { return std::pair{playerId, table.player(playerId).hand}; })
        | rng::to_vector;
    table.pendingDealTalon = table.talon.cards;
}

} // namespace

TEST_CASE("ranked full game persists exact scores", "[ranked][persistence]")
{
    const auto four = GENERATE(false, true);
    const auto dir = fs::temp_directory_path() / fmt::format("pref-ranked-full-{}", ::getpid());
    fs::create_directories(dir);
    auto cleanup = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    const auto path = dir / "game.db";
    auto data = GameData{};
    for (const auto* name : {"anna", "boris", "vera", "dima"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "vera", "dima"});
    REQUIRE(storeGameData(path, data));

    auto elapsed = std::atomic<std::int64_t>{}; // seconds
    const auto start = std::chrono::steady_clock::now();
    auto test = TestServer{};
    auto& server = test.server;
    server.pauseRules.now = [&] { return start + std::chrono::seconds{elapsed.load()}; };
    server.shared.store.path = path;
    server.shared.store.data = loadGameData(path);
    server.shared.saveDelay = 0ms;
    const auto clients = four ? test.party({"anna", "boris", "vera", "dima"}) : test.party({"anna", "boris", "vera"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    const auto order = table->tableOrder;
    REQUIRE(order.size() == clients.size());
    REQUIRE(table->forehandId == order[0]);
    const auto gameId = table->gameId;

    // Play for 15 minutes, pause for 20, then play for another 25.
    auto& pauser = test.clientOf(order[0]);
    elapsed = 15 * 60;
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(pauser, pause);
    REQUIRE(table->isPaused());
    elapsed = 35 * 60;
    auto resume = GamePauseRequest{};
    resume.set_pause_id(table->pause.id);
    test.send(pauser, resume);
    REQUIRE_FALSE(table->isPaused());
    elapsed = 60 * 60;

    // Assign a complete deck, retaining the hands and talon that will be recorded.
    const auto rig = [&](const std::vector<std::vector<CardName>>& wanted, const std::vector<CardName>& talon) {
        test.run(stdx::starts_on(table->sch, stdx::just() | stdx::then([&] {
                                                 auto available = std::set<CardName>{};
                                                 for (const auto& id : order) {
                                                     const auto& hand = table->player(id).hand;
                                                     available.insert(hand.begin(), hand.end());
                                                 }
                                                 available.insert(table->talon.cards.begin(), table->talon.cards.end());
                                                 REQUIRE(available.size() == 32);
                                                 for (const auto& card : talon) { REQUIRE(available.erase(card) == 1); }
                                                 const auto forehand = static_cast<std::size_t>(
                                                     rng::find(order, table->forehandId) - order.begin());
                                                 auto active = std::vector<PlayerId>{};
                                                 for (auto i = 0uz; i < 3; ++i) {
                                                     active.push_back(order[(forehand + i) % order.size()]);
                                                 }
                                                 for (const auto& hand : wanted) {
                                                     for (const auto& card : hand) {
                                                         REQUIRE(available.erase(card) == 1);
                                                     }
                                                 }
                                                 for (const auto& id : order) { table->player(id).hand.clear(); }
                                                 for (auto i = 0uz; i < 3; ++i) {
                                                     auto& hand = table->player(active[i]).hand;
                                                     hand.insert(wanted[i].begin(), wanted[i].end());
                                                     while (hand.size() < 10) {
                                                         REQUIRE_FALSE(available.empty());
                                                         hand.insert(*available.begin());
                                                         available.erase(available.begin());
                                                     }
                                                 }
                                                 REQUIRE(available.empty());
                                                 table->talon.cards = talon;
                                                 table->pendingDealHands
                                                     = active
                                                     | rv::transform([&](const auto& id) {
                                                           return std::pair{id, table->player(id).hand};
                                                       })
                                                     | rng::to_vector;
                                                 table->pendingDealTalon = talon;
                                             })));
    };
    const auto sendCard = [&](const PlayerId& id, const CardName& card) {
        REQUIRE(table->whoseTurnId() == id);
        const auto& hand = table->player(id).hand;
        REQUIRE(hand.contains(card));
        const auto lead = not table->talon.current.empty() ? cardSuit(table->talon.current)
            : not table->trick.empty()                     ? cardSuit(table->trick.front().name)
                                                           : std::string{};
        const auto legal = bot::legalCards(hand | rng::to_vector, lead, table->trump);
        REQUIRE(rng::contains(legal, card));
        test.send(test.clientOf(id), makePlayCard(id, card));
    };

    // Two spades are in the talon. Forehand wins six spade tricks; the retained
    // hearts then give the next player three tricks, and the last club goes to
    // the third. Everybody takes a trick, so no zero-trick pool is awarded.
    const auto retained = std::vector<std::vector<CardName>>{
        {"9_of_spades",
         "10_of_spades",
         "jack_of_spades",
         "queen_of_spades",
         "king_of_spades",
         "ace_of_spades",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_clubs"},
        {"ace_of_hearts", "king_of_hearts", "queen_of_hearts", "8_of_clubs"},
        {"7_of_diamonds", "8_of_diamonds", "9_of_diamonds", "ace_of_clubs"}};
    rig(retained, {"7_of_spades", "8_of_spades"});
    for (auto i = 0; i < 3; ++i) { test.bid(*table, PREF_PASS); }
    REQUIRE(table->passGame.now);
    for (auto trick = 0; trick < 10; ++trick) {
        for (auto play = 0; play < 3; ++play) {
            const auto id = PlayerId{table->whoseTurnId()};
            const auto seat = static_cast<std::size_t>(rng::find(order, id) - order.begin());
            REQUIRE(seat < 3);
            const auto& hand = table->player(id).hand;
            auto card = hand.end();
            if (trick < 6 and seat != 0) {
                card = rng::find_if(hand, [&](const auto& c) { return not rng::contains(retained[seat], c); });
            } else if (trick < 6) {
                card = rng::find_if(hand, [](const auto& c) { return c.ends_with("_of_spades"); });
            } else if (trick < 9) {
                const auto suit = seat == 2 ? "_of_diamonds" : "_of_hearts";
                card = rng::find_if(hand, [&](const auto& c) { return c.ends_with(suit); });
            } else {
                card = hand.begin();
            }
            REQUIRE(card != hand.end());
            sendCard(id, *card);
        }
        if (trick == 0) { CHECK(rng::contains(table->lastTrick, "7_of_spades"sv)); }
        if (trick == 1) { CHECK(rng::contains(table->lastTrick, "8_of_spades"sv)); }
    }
    REQUIRE(table->dealId == 2);
    const auto first = received<DealFinished>(*clients.front()).back();
    for (auto i = 0uz; i < order.size(); ++i) {
        const auto expected = four ? std::array{6, 3, 1, 0}[i] : std::array{5, 2, 0, 0}[i];
        REQUIRE(first.last_deal_score_sheet().at(order[i]).dump().values(0) == expected);
    }
    if (four) { REQUIRE(first.last_deal_score_sheet().at(order[3]).pool().values(0) == 1); }

    // Every forehand makes a ten with eight trumps and the two top hearts.
    // In a four-player game, order[3] already has 1 in the pool from deal 0, so
    // deal 3 sends 1 point of American aid to order[0] (+10 whists) and deal 4
    // subtracts 1 excess point from order[0]'s dump.
    for (auto deal = 0uz; deal < order.size(); ++deal) {
        REQUIRE(table->stage == GameStage::BIDDING);
        rig({{"7_of_spades",
              "8_of_spades",
              "9_of_spades",
              "10_of_spades",
              "jack_of_spades",
              "queen_of_spades",
              "king_of_spades",
              "ace_of_spades",
              "ace_of_hearts",
              "king_of_hearts"},
             {},
             {}},
            {"7_of_diamonds", "8_of_diamonds"});
        const auto declarer = PlayerId{table->whoseTurnId()};
        test.bid(*table, PREF_TEN PREF_SPADE);
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        auto discard = makeFrom<DiscardTalon>(declarer);
        discard.set_bid(PREF_TEN PREF_SPADE);
        discard.add_cards("7_of_diamonds");
        discard.add_cards("8_of_diamonds");
        test.send(test.clientOf(declarer), discard);
        for (auto i = 0; i < 2; ++i) {
            REQUIRE(table->stage == GameStage::WHISTING);
            const auto id = PlayerId{table->whoseTurnId()};
            auto whist = makeFrom<Whisting>(id);
            whist.set_choice(PREF_WHIST);
            test.send(test.clientOf(id), whist);
        }
        for (auto trick = 0; trick < 10; ++trick) {
            for (auto play = 0; play < 3; ++play) {
                const auto id = PlayerId{table->whoseTurnId()};
                const auto& hand = table->player(id).hand;
                REQUIRE_FALSE(hand.empty());
                auto card = hand.begin();
                if (id != declarer) {
                    const auto lead = not table->talon.current.empty() ? cardSuit(table->talon.current)
                        : not table->trick.empty()                     ? cardSuit(table->trick.front().name)
                                                                       : std::string{};
                    const auto legal = bot::legalCards(hand | rng::to_vector, lead, table->trump);
                    REQUIRE_FALSE(legal.empty());
                    sendCard(id, legal.front());
                    continue;
                } else if (trick < 8) {
                    card = rng::find_if(hand, [](const auto& c) { return c.ends_with("_of_spades"); });
                }
                REQUIRE(card != hand.end());
                sendCard(id, *card);
            }
        }
    }
    REQUIRE(table->phase() == TablePhase::Seated);
    const auto finished = received<DealFinished>(*clients.front());
    REQUIRE(finished.size() == order.size() + 1);
    REQUIRE(finished.back().is_game_over());
    REQUIRE(finished.back().score_sheet().size() == order.size());
    stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shared.saves.on_empty()));
    const auto stored = loadGameData(path);
    REQUIRE(stored.games_size() == 1);
    const auto& game = stored.games(0);
    REQUIRE(game.id() == gameId);
    REQUIRE(game.deals_size() == static_cast<int>(order.size() + 1));
    for (auto i = 0; i < game.deals_size(); ++i) {
        const auto& deal = game.deals(i);
        REQUIRE(deal.id() == i + 1);
        REQUIRE(deal.hands_size() == 3);
        REQUIRE(deal.tricks_size() == (four and i == 0 ? 4 : 3));
        REQUIRE(deal.scores_size() == static_cast<int>(order.size()));
        REQUIRE(deal.trick_history_size() == 10);
        if (four) {
            const auto& dealer = order[(static_cast<std::size_t>(i) + 3) % 4];
            REQUIRE_FALSE(deal.hands().contains(dealer));
            if (i == 0) {
                REQUIRE(deal.tricks().contains(dealer));
                REQUIRE(deal.tricks().at(dealer) == 0);
            } else {
                REQUIRE_FALSE(deal.tricks().contains(dealer));
            }
            REQUIRE(deal.scores().contains(dealer));
            const auto& dealerScore = deal.scores().at(dealer);
            REQUIRE(dealerScore.pool() == (i == 0 ? 1 : 0));
            REQUIRE(dealerScore.dump() == 0);
            REQUIRE(dealerScore.whists() == 0);
        }
    }
    REQUIRE(game.deals(0).tricks().at(order[0]) == 6);
    REQUIRE(game.deals(0).tricks().at(order[1]) == 3);
    REQUIRE(game.deals(0).tricks().at(order[2]) == 1);
    if (four) { REQUIRE(game.deals(0).tricks().at(order[3]) == 0); }
    // With equal pools and no whists, dump 5 and 2 distribute 17 and 7
    // against each opponent for three players; for four players, dumps [5, 3, 1, 0]
    // plus 10 aid whists from order[3] on order[0] settle to [-38, -8, 12, 34].
    const auto expected = four ? std::vector<int>{-38, -8, 12, 34} : std::vector<int>{-27, 3, 24};
    const auto expectedDump = four ? std::array{5, 3, 1, 0} : std::array{5, 2, 0, 0};
    const auto expectedWhists = four ? std::array{0, 0, 0, 10} : std::array{0, 0, 0, 0};
    for (auto i = 0uz; i < order.size(); ++i) {
        const auto user = userByPlayerId(stored, order[i]);
        REQUIRE(user.has_value());
        REQUIRE(user->get().games_size() == 1);
        const auto& result = user->get().games(0);
        REQUIRE(result.id() == gameId);
        REQUIRE(result.game_type() == GameType::RANKED_GAME);
        REQUIRE(result.duration() == 40 * 60);
        REQUIRE(result.pool() == 10);
        REQUIRE(result.dump() == expectedDump[i]);
        REQUIRE(result.whists() == expectedWhists[i]);
        REQUIRE(result.mmr() == expected[i]);
    }
    stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
}

// Every table seated, ready-checked and playing a deal.
// Hidden: `test_server "[.benchmark]"`.
TEST_CASE("many tables", "[.benchmark]")
{
    auto bench = BenchServer{};
    auto& test = bench.test;
    auto& tables = bench.tables;
    bench.seat();
    bench.ready();
    // the deals go in turns: a move at every table, then the next move. The move is picked here, between the
    // rounds, while the tables idle.
    bench.measure("play", [&] {
        for (auto move = 0; move < 3 + 30; ++move) {
            auto movers = std::vector<Client*>{};
            for (auto t = 0uz; t < bench.Tables; ++t) { movers.push_back(&bench.clientToMove(t)); }
            bench.round([&](const std::size_t t) {
                auto& client = *movers[t];
                return move < 3
                    ? test.dispatch(client, makeBidding(client.id, PREF_PASS))
                    : test.dispatch(client, makePlayCard(client.id, *std::begin(tables[t]->player(client.id).hand)));
            });
        }
    });
    REQUIRE(rng::all_of(tables, [](const TablePtr& table) { return table->dealId == 2; }));
    const auto stalls = bench.finish();

    REQUIRE(std::empty(bench.server.shared.store.data.games())); // the deals played are in the database only
    {
        auto db = SQLite::Database{bench.server.shared.store.path.string(), SQLite::OPEN_READONLY};
        const auto storedGames = db.execAndGet("SELECT count(*) FROM games").getInt64();
        REQUIRE(static_cast<std::size_t>(storedGames) == static_cast<std::size_t>(bench.HistoryGames) + bench.Tables);
        const auto storedDeals = db.execAndGet("SELECT count(*) FROM deals").getInt64();
        REQUIRE(static_cast<std::size_t>(storedDeals) == static_cast<std::size_t>(bench.HistoryGames) + bench.Tables);
    }
    bench.print("benchmark", "", stalls);
}

// Whole games: what a deal adds when it is not the first (the recording of the deal, the MMR, the games of the
// players and the ladder sent after every deal), the end of a game and the start of the next one.
// PREF_BENCH_GAMES (2) is the games every table plays, the first of them after the seating, the others after the
// ready check again.
TEST_CASE("many full games", "[.benchmark]")
{
    static constexpr auto MaxDeals = 40; // a game takes about 15 of the scripted deals: more is a surprise
    const auto Games = benchCount("PREF_BENCH_GAMES", 2);
    auto bench = BenchServer{};
    auto& test = bench.test;
    auto& tables = bench.tables;
    const auto tablesCount = bench.Tables;
    bench.seat();

    auto dealsOfTable = std::vector<std::int32_t>(tablesCount); // of the game being played
    auto totalDeals = std::size_t{};
    auto gameIds = std::vector<std::int32_t>{}; // of every table, the last game
    auto gameOfTable = std::vector<std::vector<std::int32_t>>(tablesCount);
    auto dealsOfGame = std::vector<std::int32_t>{}; // per game: the same at all the tables
    auto extra = std::string{};
    for (auto game = 1; game <= Games; ++game) {
        bench.ready(fmt::format("ready {}", game));
        for (auto t = 0uz; t < tablesCount; ++t) {
            REQUIRE(tables[t]->gameId > (game == 1 ? 0 : gameOfTable[t].back()));
            gameOfTable[t].push_back(tables[t]->gameId);
        }
        std::ranges::fill(dealsOfTable, 0);
        bench.measure(fmt::format("play {}", game), [&] {
            auto active = std::vector<std::size_t>(tablesCount);
            std::iota(std::begin(active), std::end(active), 0uz);
            auto declarers = std::vector<PlayerId>(tablesCount);
            while (not std::empty(active)) {
                REQUIRE(*rng::max_element(dealsOfTable) < MaxDeals);
                for (const auto t : active) {
                    REQUIRE(tables[t]->stage == GameStage::BIDDING);
                    rigDeal(*tables[t]);
                    declarers[t] = PlayerId{tables[t]->whoseTurnId()};
                }
                // the contract: the player to move bids six of spades, the others pass
                for (auto move = 0; move < 3; ++move) {
                    auto movers = std::vector<Client*>(tablesCount);
                    for (const auto t : active) { movers[t] = &bench.clientToMove(t); }
                    bench.round(
                        [&](const std::size_t t) {
                            auto& client = *movers[t];
                            return test.dispatch(
                                client, makeBidding(client.id, move == 0 ? PREF_SIX PREF_SPADE : PREF_PASS));
                        },
                        active);
                }
                // the declarer discards two cards that aren't spades: Stalingrad starts at once
                bench.round(
                    [&](const std::size_t t) {
                        REQUIRE(tables[t]->stage == GameStage::TALON_PICKING);
                        REQUIRE(tables[t]->whoseTurnId() == declarers[t]);
                        auto& client = bench.clientToMove(t);
                        auto discardTalon = makeFrom<DiscardTalon>(client.id);
                        discardTalon.set_bid(PREF_SIX PREF_SPADE);
                        for (const auto& card : tables[t]->player(client.id).hand) {
                            if (std::size(discardTalon.cards()) == 2) { break; }
                            if (not card.ends_with("_of_" PREF_SPADES)) { discardTalon.add_cards(card); }
                        }
                        return test.dispatch(client, discardTalon);
                    },
                    active);
                // the tricks: the declarer leads with a spade of theirs, the others with their first card
                for (auto move = 0; move < 30; ++move) {
                    auto cards = std::vector<std::pair<Client*, CardName>>(tablesCount);
                    for (const auto t : active) {
                        REQUIRE(tables[t]->stage == GameStage::PLAYING);
                        auto& client = bench.clientToMove(t);
                        const auto& hand = tables[t]->player(client.id).hand;
                        const auto spade = rng::find_if(
                            hand, [](const CardName& card) { return card.ends_with("_of_" PREF_SPADES); });
                        cards[t]
                            = {&client,
                               client.id == declarers[t] and spade != std::end(hand) ? *spade : *std::begin(hand)};
                    }
                    bench.round(
                        [&](const std::size_t t) {
                            const auto& [client, card] = cards[t];
                            return test.dispatch(*client, makePlayCard(client->id, card));
                        },
                        active);
                }
                for (const auto t : active) { ++dealsOfTable[t]; }
                totalDeals += std::size(active);
                std::erase_if(active, [&](const std::size_t t) { return tables[t]->stage == GameStage::UNKNOWN; });
            }
        });
        REQUIRE(rng::all_of(tables, [](const TablePtr& table) { return table->phase() == TablePhase::Seated; }));
        REQUIRE(rng::all_of(dealsOfTable, [&](const std::int32_t deals) { return deals == dealsOfTable.front(); }));
        dealsOfGame.push_back(dealsOfTable.front());
    }
    const auto stalls = bench.finish();

    // what was played is in the database only, and all of it
    REQUIRE(std::empty(bench.server.shared.store.data.games()));
    {
        auto db = SQLite::Database{bench.server.shared.store.path.string(), SQLite::OPEN_READONLY};
        const auto history = static_cast<std::int64_t>(bench.HistoryGames);
        const auto played = static_cast<std::int64_t>(tablesCount) * Games;
        REQUIRE(db.execAndGet("SELECT count(*) FROM games").getInt64() == history + played);
        const auto dealsPlayed = static_cast<std::int64_t>(tablesCount) * rng::accumulate(dealsOfGame, 0);
        REQUIRE(db.execAndGet("SELECT count(*) FROM deals").getInt64() == history + dealsPlayed);
        REQUIRE(
            db.execAndGet(fmt::format("SELECT count(*) FROM user_games WHERE game_id > {}", history)).getInt64()
            == played * static_cast<std::int64_t>(NumberOfPlayers));
        // the MMR of the last game of every player is the one they have in memory
        auto stored = SQLite::Statement{db, "SELECT mmr FROM user_games WHERE player_id = ? AND game_id = ?"};
        for (auto t = 0uz; t < tablesCount; ++t) {
            for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                const auto& id = bench.clientAt(t, i).id;
                const auto user = userByPlayerId(bench.server.shared.store, id);
                REQUIRE(user.has_value());
                const auto lastGameId = gameOfTable[t].back();
                const auto game
                    = rng::find_if(user->get().games(), [&](const UserGame& g) { return g.id() == lastGameId; });
                REQUIRE(game != std::end(user->get().games()));
                stored.reset();
                stored.bind(1, id);
                stored.bind(2, lastGameId);
                REQUIRE(stored.executeStep());
                REQUIRE(stored.getColumn(0).getInt() == game->mmr());
            }
        }
    }
    for (auto game = 0uz; game < std::size(dealsOfGame); ++game) {
        extra += fmt::format("{:>7}: {} deals per table\n", fmt::format("game {}", game + 1), dealsOfGame[game]);
    }
    const auto seconds = bench.totalWall.count();
    extra += fmt::format(
        "{:>7}: {:.1f} games/s, {:.1f} deals/s\n",
        "rate",
        static_cast<double>(tablesCount * static_cast<std::size_t>(Games)) / seconds,
        static_cast<double>(totalDeals) / seconds);
    bench.print(fmt::format("full games ({} per table)", Games), extra, stalls);
}

namespace {

// Whether `isTrue`, asked on the game thread, becomes true within `limit`
auto waitUntil(TestServer& test, const auto& isTrue, const std::chrono::milliseconds limit = 5s) -> bool
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    auto result = false;
    const auto poll = [&]() -> task<> {
        while (not(result = isTrue()) and std::chrono::steady_clock::now() < deadline) {
            co_await sleepFor(1ms, test.server.ex);
        }
    };
    test.run(poll());
    return result;
}

// The connection of the client is gone, and the table waits for the player
auto disconnectSeat(TestServer& test, const Table& table, Client& client) -> void
{
    test.run(connectionClosed(test.server, client.session));
    REQUIRE(waitUntil(test, [&] { return table.player(client.id).conn.disconnectedAt != 0; }));
}

// Shuts the server down when the test is left, by a failed assertion too: no wait that a pause holds outlives it
auto shutdownAtExit(TestServer& test)
{
    return ex::scope_guard{
        [&test] noexcept { stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), test.server.shutdown())); }};
}

} // namespace

// The pause of a game (as in Dota 2): at once, a quota per player and game, a lockout for the opponents of the one
// who paused, no cooldown after a resume, and nothing that moves the game is accepted meanwhile. The lockout is counted
// by a clock of the test (`PauseRules::now`).
TEST_CASE("the pause of a game")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto elapsed = std::atomic<std::int64_t>{}; // ms
    const auto start = std::chrono::steady_clock::now();
    server.pauseRules.now = [&] { return start + std::chrono::milliseconds{elapsed.load()}; };
    constexpr auto lockoutMs = 30'000u;
    REQUIRE(server.pauseRules.lockout == std::chrono::milliseconds{lockoutMs});
    REQUIRE(server.pauseRules.pausesPerGame == 3);

    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients[0];
    auto& boris = *clients[1];
    auto& clara = *clients[2];
    const auto table = test.tableOf("anna");
    const auto makePause = [](const bool pause, const std::uint64_t id = 0) {
        auto result = GamePauseRequest{};
        result.set_pause(pause);
        result.set_pause_id(id);
        return result;
    };
    const auto latest = [](const Client& client) {
        const auto states = received<GamePauseState>(client);
        REQUIRE_FALSE(std::empty(states));
        return states.back();
    };
    const auto count = [](const Client& client) { return std::size(received<GamePauseState>(client)); };

    SECTION("there is nothing to pause before the game")
    {
        test.send(anna, makePause(true));
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(latest(anna).pause_id() == 0);
        REQUIRE(std::empty(latest(anna).blocked_method()));
    }

    test.readyCheck(clients);
    REQUIRE(table->phase() == TablePhase::Game);
    REQUIRE(table->stage == GameStage::BIDDING);

    SECTION("every player is told at the start that the game runs, with the whole quota")
    {
        for (const auto* client : clients) {
            const auto states = received<GamePauseState>(*client);
            REQUIRE(std::size(states) == 1);
            REQUIRE(states.front().pause_id() == 0);
            REQUIRE(std::empty(states.front().paused_by()));
            REQUIRE(states.front().pauses_left() == 3);
            REQUIRE(states.front().resume_after_ms() == 0);
            REQUIRE(states.front().lockout_left_ms() == 0);
            REQUIRE(states.front().game_time_ms() == 0);
            REQUIRE(std::empty(states.front().blocked_method()));
        }
    }

    SECTION("the time of the game counts while it runs and stands still while it is paused")
    {
        elapsed = 5'000;
        test.send(boris, makePause(true));
        const auto pauseId = table->pause.id;
        for (const auto* client : clients) { REQUIRE(latest(*client).game_time_ms() == 5'000); }
        // a refused resume is answered with the time of the pause
        elapsed = 20'000;
        test.send(anna, makePause(false, pauseId));
        REQUIRE(table->isPaused());
        REQUIRE(latest(anna).game_time_ms() == 5'000);
        elapsed = 65'000;
        test.send(boris, makePause(false, pauseId));
        REQUIRE_FALSE(table->isPaused());
        for (const auto* client : clients) { REQUIRE(latest(*client).game_time_ms() == 5'000); }
        elapsed = 70'000;
        test.send(anna, makePause(true));
        for (const auto* client : clients) { REQUIRE(latest(*client).game_time_ms() == 10'000); }
    }

    SECTION("a pause stops the game at once for everyone and tells who paused, the quota and the lockout")
    {
        test.send(boris, makePause(true));
        REQUIRE(table->isPaused());
        const auto pauseId = table->pause.id;
        REQUIRE(pauseId != 0);
        REQUIRE((pauseId >> 32) == static_cast<std::uint64_t>(table->gameId));
        for (const auto* client : clients) {
            const auto state = latest(*client);
            REQUIRE(state.pause_id() == pauseId);
            REQUIRE(state.paused_by() == boris.id);
            REQUIRE(std::empty(state.blocked_method()));
            // the one who paused is told the lockout of the others too
            REQUIRE(state.lockout_left_ms() == lockoutMs);
            if (client == &boris) {
                REQUIRE(state.pauses_left() == 2);
                REQUIRE(state.resume_after_ms() == 0);
            } else {
                REQUIRE(state.pauses_left() == 3);
                REQUIRE(state.resume_after_ms() == lockoutMs);
            }
        }

        SECTION("what moves the game is refused and not kept, and the sender is told")
        {
            auto& mover = test.clientOf(table->whoseTurnId());
            const auto moverId = PlayerId{mover.id};
            const auto hand = table->player(moverId).hand;
            const auto turns = std::size(received<PlayerTurn>(clara));
            const auto bids = std::size(received<Bidding>(anna))
                + std::size(received<Bidding>(boris))
                + std::size(received<Bidding>(clara));
            const auto before = std::size(mover.inbox);
            test.send(mover, makeBidding(moverId, PREF_SIX PREF_SPADE));
            auto discard = makeFrom<DiscardTalon>(moverId);
            discard.set_bid(PREF_PASS);
            test.send(mover, discard);
            auto whisting = makeFrom<Whisting>(moverId);
            whisting.set_choice(PREF_WHIST);
            test.send(mover, whisting);
            auto howToPlay = makeFrom<HowToPlay>(moverId);
            howToPlay.set_choice(PREF_OPENLY);
            test.send(mover, howToPlay);
            auto offer = makeFrom<MakeOffer>(moverId);
            offer.set_offer(Offer::OFFER_REQUESTED);
            test.send(mover, offer);
            test.send(mover, makePlayCard(moverId, *std::begin(hand)));
            REQUIRE(table->whoseTurnId() == moverId);
            REQUIRE(table->stage == GameStage::BIDDING);
            REQUIRE(std::empty(table->player(moverId).bid));
            REQUIRE(table->player(moverId).hand == hand);
            REQUIRE(std::empty(table->trick));
            REQUIRE(received<PlayerTurn>(clara).size() == turns);
            REQUIRE(
                received<Bidding>(anna).size() + received<Bidding>(boris).size() + received<Bidding>(clara).size()
                == bids);
            // each refusal is answered to the sender only, with the state and the method refused
            const auto states = received<GamePauseState>(mover);
            REQUIRE(std::size(mover.inbox) > before);
            auto refused = std::vector<std::string>{};
            for (const auto& state : states) {
                if (std::empty(state.blocked_method())) { continue; }
                REQUIRE(state.pause_id() == pauseId);
                REQUIRE(state.paused_by() == boris.id);
                refused.emplace_back(state.blocked_method());
            }
            REQUIRE(
                refused
                == std::vector<std::string>{
                    "Bidding", "DiscardTalon", "Whisting", "HowToPlay", "MakeOffer", "PlayCard"});
            for (const auto* other : clients) {
                if (other == &mover) { continue; }
                for (const auto& state : received<GamePauseState>(*other)) {
                    REQUIRE(std::empty(state.blocked_method()));
                }
            }
            // after the resume the player's next move is taken, as nothing was kept
            test.send(boris, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
            REQUIRE(table->whoseTurnId() == moverId);
            REQUIRE(std::empty(table->player(moverId).bid));
            test.bid(*table, PREF_PASS);
            REQUIRE(table->player(moverId).bid == PREF_PASS);
        }

        SECTION("the controls around the game still work")
        {
            const auto bubbles = std::size(received<SpeechBubble>(anna));
            auto bubble = makeFrom<SpeechBubble>(boris.id);
            test.send(boris, bubble);
            REQUIRE(std::size(received<SpeechBubble>(anna)) == bubbles + 1);
            REQUIRE(table->isPaused());
        }

        SECTION("opponents can resume only when the lockout is over, the one who paused at once")
        {
            const auto before = count(clara);
            test.send(clara, makePause(false, pauseId));
            REQUIRE(table->isPaused());
            // refused: answered to the sender with the time left, without a method
            REQUIRE(count(clara) == before + 1);
            REQUIRE(latest(clara).pause_id() == pauseId);
            REQUIRE(latest(clara).resume_after_ms() == lockoutMs);
            REQUIRE(std::empty(latest(clara).blocked_method()));
            REQUIRE(count(anna) == count(boris)); // the others are not bothered

            elapsed = 10'000;
            test.send(anna, makePause(false, pauseId));
            REQUIRE(table->isPaused());
            REQUIRE(latest(anna).resume_after_ms() == lockoutMs - 10'000);
            REQUIRE(latest(anna).lockout_left_ms() == lockoutMs - 10'000);

            elapsed = lockoutMs - 1;
            test.send(anna, makePause(false, pauseId));
            REQUIRE(table->isPaused());
            REQUIRE(latest(anna).resume_after_ms() == 1);

            // the expiry resumes nothing by itself
            elapsed = lockoutMs + 5'000;
            REQUIRE(table->isPaused());

            test.send(clara, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
            for (const auto* client : clients) {
                const auto state = latest(*client);
                REQUIRE(state.pause_id() == 0);
                REQUIRE(std::empty(state.paused_by()));
                REQUIRE(state.resume_after_ms() == 0);
                REQUIRE(state.lockout_left_ms() == 0);
            }
            // no cooldown: the game goes on at once, and the same player can pause again at once
            test.bid(*table, PREF_PASS);
            test.send(clara, makePause(true));
            REQUIRE(table->isPaused());
            REQUIRE(latest(clara).paused_by() == clara.id);
            REQUIRE(latest(clara).pauses_left() == 2);
        }

        SECTION("the one who paused resumes at once")
        {
            test.send(boris, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
            test.bid(*table, PREF_PASS);
            REQUIRE(table->player(PlayerId{boris.id}).bid.empty() == (table->whoseTurnId() == boris.id));
        }

        SECTION("a request to pause while paused, or a stale or foreign resume, changes nothing")
        {
            test.send(anna, makePause(true));
            REQUIRE(table->pause.id == pauseId);
            REQUIRE(table->pause.by == boris.id);
            REQUIRE(latest(anna).pauses_left() == 3);
            test.send(boris, makePause(false, pauseId + 1));
            test.send(boris, makePause(false, 0));
            test.send(boris, makePause(false, 1)); // the number of an earlier game's pause
            REQUIRE(table->pause.id == pauseId);

            elapsed = lockoutMs;
            test.send(boris, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
            // a resume of a pause that is over, or of none
            test.send(boris, makePause(false, pauseId));
            test.send(anna, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
            REQUIRE(latest(anna).pause_id() == 0);
            // a new pause has a new ID, and the earlier one's can't resume it
            test.send(boris, makePause(true));
            REQUIRE(table->isPaused());
            REQUIRE(table->pause.id != pauseId);
            test.send(boris, makePause(false, pauseId));
            REQUIRE(table->isPaused());
            test.send(boris, makePause(false, table->pause.id));
            REQUIRE_FALSE(table->isPaused());
        }
    }

    SECTION("each player pauses three times in a game, and then is told they can't")
    {
        for (auto i = 1u; i <= 3; ++i) {
            test.send(anna, makePause(true));
            REQUIRE(table->isPaused());
            const auto pauseId = table->pause.id;
            REQUIRE(latest(anna).pauses_left() == 3 - i);
            REQUIRE(latest(boris).pauses_left() == 3);
            elapsed += lockoutMs;
            // the opponents resume the first two, the owner the last
            test.send(i < 3 ? boris : anna, makePause(false, pauseId));
            REQUIRE_FALSE(table->isPaused());
        }
        const auto pausesBefore = count(anna);
        test.send(anna, makePause(true));
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(count(anna) == pausesBefore + 1);
        REQUIRE(latest(anna).pause_id() == 0);
        REQUIRE(latest(anna).pauses_left() == 0);
        REQUIRE(count(boris) == pausesBefore); // nobody else is told
        // the others' quotas are their own
        test.send(boris, makePause(true));
        REQUIRE(table->isPaused());
        REQUIRE(latest(boris).pauses_left() == 2);
        REQUIRE(latest(anna).pauses_left() == 0);
        // the quota survives the deals and the reconnects: the table's, not the deal's
        REQUIRE(table->pause.used.at(anna.id) == 3);
    }

    SECTION("a player who reconnects learns the state, a disconnected pauser resumes at once")
    {
        test.send(anna, makePause(true));
        const auto pauseId = table->pause.id;
        elapsed = 12'000;
        disconnectSeat(test, *table, boris);
        // the seat waits, its time held by the pause
        REQUIRE(table->player(boris.id).conn.reconnectTimer.has_value());
        auto& borisAgain = test.auth("boris");
        REQUIRE_FALSE(received<PlayerConnectionChanged>(clara).back().disconnected());
        const auto states = received<GamePauseState>(borisAgain);
        REQUIRE(std::size(states) == 1);
        REQUIRE(states.front().pause_id() == pauseId);
        REQUIRE(states.front().paused_by() == anna.id);
        REQUIRE(states.front().pauses_left() == 3);
        REQUIRE(states.front().resume_after_ms() == lockoutMs - 12'000);
        REQUIRE(table->isPaused());

        disconnectSeat(test, *table, anna);
        auto& annaAgain = test.auth("anna");
        const auto annaStates = received<GamePauseState>(annaAgain);
        REQUIRE(std::size(annaStates) == 1);
        REQUIRE(annaStates.front().pause_id() == pauseId);
        REQUIRE(annaStates.front().pauses_left() == 2);
        REQUIRE(annaStates.front().resume_after_ms() == 0);
        REQUIRE(annaStates.front().lockout_left_ms() == lockoutMs - 12'000);
        test.send(annaAgain, makePause(false, pauseId));
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(latest(borisAgain).pause_id() == 0);
        REQUIRE(latest(clara).pause_id() == 0);
    }

    SECTION("a game that ends during a pause leaves no pause behind")
    {
        test.send(anna, makePause(true));
        REQUIRE(table->isPaused());
        auto logout = makeFrom<Logout>(boris.id);
        logout.set_auth_token(boris.authToken);
        test.send(boris, logout);
        REQUIRE(table->phase() == TablePhase::Lobby);
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(table->pause.id == 0);
        REQUIRE(std::empty(table->pause.used));
    }

    SECTION("a new game has the whole quota again and its own pause IDs")
    {
        test.send(anna, makePause(true));
        const auto firstGamePause = table->pause.id;
        auto logout = makeFrom<Logout>(boris.id);
        logout.set_auth_token(boris.authToken);
        test.send(boris, logout);
        REQUIRE(table->phase() == TablePhase::Lobby);
        // boris comes back and the friends play another game
        auto& borisAgain = test.auth("boris");
        const auto again = std::vector<Client*>{&anna, &borisAgain, &clara};
        test.join(anna, borisAgain);
        test.readyCheck(again);
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->pause.used.empty());
        REQUIRE_FALSE(table->isPaused());
        REQUIRE(latest(anna).pauses_left() == 3);
        test.send(anna, makePause(true));
        REQUIRE(table->pause.id != firstGamePause);
        // the pause of the first game doesn't resume the second's
        test.send(anna, makePause(false, firstGamePause));
        REQUIRE(table->isPaused());
    }
}

// The same friends at one table go through the seatings one after another, one per game, from the one their first
// game ID picks, with a new forehand every time, whatever games the rest of the server starts between theirs.
TEST_CASE("consecutive games of one group rotate the seating")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& data = test.server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "elena", "fedor"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    befriend(data, {"dmitri", "elena", "fedor"});
    auto clients = test.party({"anna", "boris", "clara"});
    const auto other = test.party({"dmitri", "elena", "fedor"});
    const auto table = test.tableOf("anna");
    const auto otherTable = test.tableOf("dmitri");
    const auto sortedIds = [](std::vector<PlayerId> ids) {
        rng::sort(ids);
        return ids;
    };
    const auto sorted = sortedIds({idOf("anna"), idOf("boris"), idOf("clara")});
    const auto otherSorted = sortedIds({idOf("dmitri"), idOf("elena"), idOf("fedor")});
    const auto seated = [](const std::vector<PlayerId>& ids, const std::size_t index) {
        auto order = std::vector<PlayerId>{};
        for (const auto i : threePlayerTablePermutation(index)) { order.push_back(ids[i]); }
        return order;
    };
    const auto cycle = std::size(ThreePlayerTablePermutations);

    auto start = std::size_t{};
    auto forehands = std::vector<PlayerId>{};
    for (auto game = 0uz; game < 2 * cycle; ++game) {
        if (game == 1) { // a game at the other table takes a game ID in between
            test.readyCheck(other);
            REQUIRE(otherTable->phase() == TablePhase::Game);
            // its group has its own first game ID, so it starts at another permutation
            REQUIRE(static_cast<std::size_t>(otherTable->gameId) != start);
            REQUIRE(otherTable->tableOrder == seated(otherSorted, static_cast<std::size_t>(otherTable->gameId)));
            REQUIRE(static_cast<std::size_t>(otherTable->gameId) % cycle != start % cycle);
        }
        test.readyCheck(clients);
        REQUIRE(table->phase() == TablePhase::Game);
        INFO("game " << game);
        if (game == 0) { start = static_cast<std::size_t>(table->gameId); }
        const auto order = seated(sorted, start + game);
        REQUIRE(table->tableOrder == order);
        REQUIRE(table->forehandId == order.front());
        forehands.push_back(table->forehandId);
        if (game > 0) { REQUIRE(forehands[game] != forehands[game - 1]); }
        // the game ends when boris leaves, and the friends play another one
        auto logout = makeFrom<Logout>(clients[1]->id);
        logout.set_auth_token(clients[1]->authToken);
        test.send(*clients[1], logout);
        REQUIRE(table->phase() == TablePhase::Lobby);
        auto& borisAgain = test.auth("boris");
        clients[1] = &borisAgain;
        test.join(*clients[0], borisAgain);
    }
}

// A pause holds the wait for the seat of a player whose connection is gone, and a resume gives back what was left of
// it. The timeouts are real ones, in whole seconds.
TEST_CASE("the pause holds the wait for a seat")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& data = test.server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients[0];
    auto& boris = *clients[1];
    auto& clara = *clients[2];
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);

    const auto setPause = [&](const bool isOn) {
        auto request = GamePauseRequest{};
        request.set_pause(isOn);
        request.set_pause_id(table->pause.id);
        test.send(anna, request);
        REQUIRE(table->isPaused() == isOn);
    };
    const auto told = [&] { return std::size(received<PlayerConnectionChanged>(clara)); };
    // what clara was told last about the connection of boris: gone, with this much time left
    const auto timeLeft = [&] {
        const auto change = received<PlayerConnectionChanged>(clara).back();
        REQUIRE(change.player_id() == boris.id);
        REQUIRE(change.disconnected());
        return change.reconnect_left_sec();
    };
    const auto isGameOver = [&] { return table->phase() == TablePhase::Lobby; };

    SECTION("disconnected before the pause: what was left is kept, not reset")
    {
        table->reconnectTimeout = 3s;
        disconnectSeat(test, *table, boris);
        std::this_thread::sleep_for(1100ms);
        auto before = told();
        setPause(true);
        // the state of the pause, then the connection with its time
        REQUIRE(told() == before + 1);
        REQUIRE(clara.inbox.back().method() == "PlayerConnectionChanged");
        const auto left = timeLeft();
        REQUIRE(left < 3u);
        REQUIRE_FALSE(waitUntil(test, isGameOver, 3100ms)); // longer than the whole timeout
        before = told();
        setPause(false);
        REQUIRE(told() == before + 1);
        REQUIRE(timeLeft() == left);
        REQUIRE_FALSE(isGameOver());
        REQUIRE(waitUntil(test, isGameOver));
        REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
    }

    SECTION("disconnected during the pause: the time doesn't run until the resume")
    {
        table->reconnectTimeout = 1s;
        setPause(true);
        disconnectSeat(test, *table, boris);
        REQUIRE(timeLeft() == 1);
        REQUIRE_FALSE(waitUntil(test, isGameOver, 1500ms));
        setPause(false);
        REQUIRE_FALSE(isGameOver());
        REQUIRE(waitUntil(test, isGameOver));
        REQUIRE(seatedIds(*table) == idsOf({"anna", "clara"}));
    }

    SECTION("a player who comes back while the wait is held keeps the seat")
    {
        table->reconnectTimeout = 1s;
        setPause(true);
        disconnectSeat(test, *table, boris);
        test.auth("boris");
        REQUIRE_FALSE(received<PlayerConnectionChanged>(clara).back().disconnected());
        setPause(false);
        REQUIRE_FALSE(waitUntil(test, isGameOver, 1500ms));
        REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
    }

    SECTION("a game that ends during the pause lets the held wait go on")
    {
        table->reconnectTimeout = 1s;
        setPause(true);
        disconnectSeat(test, *table, boris);
        auto logout = makeFrom<Logout>(anna.id);
        logout.set_auth_token(anna.authToken);
        test.send(anna, logout);
        REQUIRE(isGameOver());
        // a party has no penalty for leaving
        REQUIRE(received<PlayerLeft>(clara).back().player_id() == anna.id);
        REQUIRE(received<PlayerLeft>(clara).back().mmr_penalty() == 0);
        REQUIRE(received<PlayerLeft>(clara).back().mmr_bonus() == 0);
        REQUIRE(waitUntil(test, [&] { return seatedIds(*table) == idsOf({"clara"}); }));
    }
}

namespace {

// What the test reads of a table while its clock runs: the clock may end the game on a game thread at any time, so the
// table is read on its strand, as the server reads it
template<typename Read>
[[nodiscard]] auto onStrand(const TablePtr& table, Read read)
{
    auto [value] = *stdx::sync_wait(stdx::starts_on(table->sch, stdx::just() | stdx::then(std::move(read))));
    return value;
}

} // namespace

// The time control of a game: a time of its own for every turn, then the bonus of the player for the whole game, and
// the game is lost on time (for everyone, with a penalty for the one who ran out) when both are over
TEST_CASE("the clock of the turn")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.clockRules = TurnClockRules{.turn = 300ms, .bonus = 600ms, .penalty = 100};
    const auto clients = test.party({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    REQUIRE(onStrand(table, [&] { return table->stage; }) == GameStage::BIDDING);
    const auto gameId = table->gameId;
    const auto lastClock = [&](Client& client) {
        TestServer::drain(client);
        const auto clocks = received<TurnClock>(client);
        REQUIRE_FALSE(std::empty(clocks));
        return clocks.back();
    };
    const auto isGameOver = [&] { return table->stage == GameStage::UNKNOWN; };
    // the time runs out, and the game is over once its wait is done, with all it tells the players
    const auto waitForLoss = [&] {
        stdx::sync_wait(server.turnClocks.on_empty());
        REQUIRE(isGameOver());
    };

    SECTION("every turn starts with the whole time of a turn, and every player has the whole bonus")
    {
        const auto first = PlayerId{table->whoseTurnId()};
        for (auto* client : clients) {
            const auto clock = lastClock(*client);
            REQUIRE(clock.player_id() == first);
            REQUIRE(clock.running());
            REQUIRE(clock.turn_ms() == 300);
            REQUIRE(clock.bonus_ms() == 600);
            REQUIRE(clock.turn_left_ms() == 300);
            REQUIRE(std::size(clock.bonus_left_ms()) == 3);
            for (const auto& [_, bonus] : clock.bonus_left_ms()) { REQUIRE(bonus == 600); }
        }
        // a quick move takes nothing off the bonus; the next player's turn starts from the whole time again
        test.bid(*table, PREF_SIX PREF_SPADE);
        const auto clock = lastClock(*clients[0]);
        REQUIRE(clock.player_id() == table->whoseTurnId());
        REQUIRE(clock.player_id() != first);
        REQUIRE(clock.turn_left_ms() == 300);
        REQUIRE(clock.bonus_left_ms().at(first) == 600);
    }

    SECTION("the time over the turn comes off the bonus, which isn't refilled")
    {
        const auto first = PlayerId{table->whoseTurnId()};
        std::this_thread::sleep_for(450ms);
        test.bid(*table, PREF_SIX PREF_SPADE);
        const auto bonus = lastClock(*clients[0]).bonus_left_ms().at(first);
        REQUIRE(bonus < 500);
        REQUIRE(bonus > 300);
        REQUIRE(table->turnClock.bonusOf(first) == std::chrono::milliseconds{bonus});
        // the next turns of the player start from what is left
        while (table->whoseTurnId() != first) { test.bid(*table, PREF_PASS); }
        REQUIRE(lastClock(*clients[0]).bonus_left_ms().at(first) <= bonus);
        REQUIRE(lastClock(*clients[0]).turn_left_ms() == 300);
    }

    SECTION("the player who runs out of time loses the game, without a penalty in a party")
    {
        const auto loser = onStrand(table, [&] { return PlayerId{table->whoseTurnId()}; });
        waitForLoss();
        // everyone stays at the table, between the games
        REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(table->phase() == TablePhase::Seated);
        for (auto* client : clients) {
            TestServer::drain(*client);
            const auto lost = received<LostOnTime>(*client);
            REQUIRE(std::size(lost) == 1);
            REQUIRE(lost[0].player_id() == loser);
            REQUIRE(lost[0].mmr_penalty() == 0);
            REQUIRE(lost[0].mmr_bonus() == 0);
            const auto finished = received<DealFinished>(*client);
            REQUIRE_FALSE(std::empty(finished));
            REQUIRE(finished.back().is_game_over());
            // the penalty comes before the end of the game
            auto lostAt = std::size_t{};
            auto overAt = std::size_t{};
            for (auto i = std::size_t{}; i < std::size(client->inbox); ++i) {
                if (client->inbox[i].method() == "LostOnTime") { lostAt = i; }
                if (client->inbox[i].method() == "DealFinished") { overAt = i; }
            }
            REQUIRE(lostAt < overAt);
        }
        // no deal is over, and a party has no penalty: nobody has anything
        test.run([&]() -> task<> {
            co_await exec::reschedule_coroutine_on(server.shared.sch);
            for (const auto* client : clients) {
                const auto* game = server.shared.store.currentSeasonGame(client->id, gameId);
                REQUIRE(game != nullptr);
                REQUIRE(game->mmr() == 0);
            }
        }());
        // and the next game starts with the whole bonus for everyone
        test.readyCheck(clients);
        REQUIRE(table->stage == GameStage::BIDDING);
        for (const auto& [_, bonus] : lastClock(*clients[0]).bonus_left_ms()) { REQUIRE(bonus == 600); }
    }

    SECTION("a pause holds the clock, and a resume lets it run from what it had left")
    {
        auto& anna = *clients[0];
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(anna, pause);
        REQUIRE(table->isPaused());
        const auto held = lastClock(anna);
        REQUIRE_FALSE(held.running());
        REQUIRE(held.player_id() == onStrand(table, [&] { return PlayerId{table->whoseTurnId()}; }));
        // longer than the turn and the bonus together
        REQUIRE_FALSE(waitUntil(test, isGameOver, 1200ms));
        REQUIRE(lastClock(anna).turn_left_ms() == held.turn_left_ms());
        auto resume = GamePauseRequest{};
        resume.set_pause(false);
        resume.set_pause_id(table->pause.id);
        test.send(anna, resume);
        REQUIRE(lastClock(anna).running());
        waitForLoss();
    }

    SECTION("a player who reconnects is told the clock, which isn't started again")
    {
        std::this_thread::sleep_for(100ms);
        auto& again = test.auth("boris");
        const auto clock = lastClock(again);
        REQUIRE(clock.player_id() == onStrand(table, [&] { return PlayerId{table->whoseTurnId()}; }));
        REQUIRE(clock.turn_left_ms() < 300);
    }

    SECTION("the clock stops between the deals")
    {
        test.playSixOfSpades(*table);
        for (auto i = 0; i < 30 and table->dealId == 1; ++i) { test.playCard(*table); }
        REQUIRE(table->dealId == 2);
        // the last turn of the deal was charged, and the next one runs
        REQUIRE(lastClock(*clients[0]).player_id() == table->whoseTurnId());
        auto stops = 0;
        for (const auto& clock : received<TurnClock>(*clients[0])) { stops += clock.player_id().empty() ? 1 : 0; }
        REQUIRE(stops == 1);
    }
}

// Losing on time ends a match too: its players leave it, and the one who ran out has the penalty on top of the deals
TEST_CASE("a match lost on time")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    server.clockRules = TurnClockRules{.turn = 100ms, .bonus = 100ms, .penalty = 100};
    const auto clients = test.match({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    REQUIRE(table->kind == PartyKind::MATCH);
    for (auto* client : clients) { test.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED)); }
    REQUIRE(onStrand(table, [&] { return table->dealId; }) == 1);
    const auto gameId = table->gameId;
    const auto loser = onStrand(table, [&] { return PlayerId{table->whoseTurnId()}; });
    stdx::sync_wait(server.turnClocks.on_empty());
    REQUIRE(table->stage == GameStage::UNKNOWN);
    for (auto* client : clients) {
        TestServer::drain(*client);
        const auto lost = received<LostOnTime>(*client);
        REQUIRE(std::size(lost) == 1);
        REQUIRE(lost[0].player_id() == loser);
        REQUIRE(lost[0].mmr_penalty() == 100);
        REQUIRE(lost[0].mmr_bonus() == 50);
        REQUIRE_FALSE(std::empty(received<LeaveParty>(*client)));
    }
    // the others share the penalty: the game stays zero-sum
    test.run([&]() -> task<> {
        co_await exec::reschedule_coroutine_on(server.shared.sch);
        for (const auto* client : clients) {
            const auto mmr = server.shared.store.currentSeasonGame(client->id, gameId)->mmr();
            REQUIRE(mmr == (client->id == loser ? -100 : 50));
        }
    }());
}

TEST_CASE("reconnect after defenders pass during the between-deal wait", "[reconnect]")
{
    const auto four = GENERATE(false, true);
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara", "dima"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara", "dima"});
    server.dealPause = 1s;
    const auto clients = four ? test.party({"anna", "boris", "clara", "dima"}) : test.party({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    const auto declarer = PlayerId{table->whoseTurnId()};
    test.bid(*table, "6♣");
    test.bid(*table, PREF_PASS);
    test.bid(*table, PREF_PASS);
    REQUIRE(table->stage == GameStage::TALON_PICKING);
    auto discard = makeFrom<DiscardTalon>(declarer);
    discard.set_bid("6♣");
    const auto& hand = table->player(declarer).hand;
    discard.add_cards(*hand.begin());
    discard.add_cards(*std::next(hand.begin()));
    test.send(test.clientOf(declarer), discard);
    for (auto i = 0; i < 2; ++i) {
        REQUIRE(table->stage == GameStage::WHISTING);
        const auto id = PlayerId{table->whoseTurnId()};
        auto whist = makeFrom<Whisting>(id);
        whist.set_choice(PREF_PASS);
        test.send(test.clientOf(id), whist);
    }
    REQUIRE(waitUntil(test, [&] { return table->isDealDelayed.load(); }));
    REQUIRE(table->betweenDeals);
    REQUIRE(table->dealId == 1);
    auto& again = test.auth("anna");
    REQUIRE(table->betweenDeals);
    const auto snapshot = received<DealCards>(again);
    REQUIRE(snapshot.size() == 1);
    CHECK(snapshot.front().player_id() == again.id);
    CHECK(snapshot.front().reconnect_snapshot());
    CHECK(snapshot.front().cards().empty());
    const auto turns = received<PlayerTurn>(again);
    REQUIRE_FALSE(turns.empty());
    REQUIRE(turns.back().stage() == GameStage::UNKNOWN);
    REQUIRE_FALSE(received<ScoreSheetState>(again).empty());

    stdx::sync_wait(server.deals.on_empty());
    TestServer::drain(again);
    REQUIRE(table->dealId == 2);
    REQUIRE(table->stage == GameStage::BIDDING);
    const auto cards = received<DealCards>(again);
    REQUIRE(cards.size() == 2);
    CHECK_FALSE(cards.back().reconnect_snapshot());
    REQUIRE(received<PlayerTurn>(again).back().stage() == GameStage::BIDDING);
}

// A pause holds the wait between the deals and keeps what was left of it; the next deal doesn't start during the pause
TEST_CASE("the pause holds the wait between the deals")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.dealPause = 600ms;
    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients[0];
    auto& boris = *clients[1];
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    REQUIRE(table->stage == GameStage::BIDDING);
    test.playSixOfSpades(*table);

    const auto sumOfHands = [&] {
        auto result = std::size_t{};
        for (const auto& [id, player] : table->players) { result += std::size(player.hand); }
        return result;
    };
    // the cards but the last go one by one; the step of the last one is over at once, the wait for the next deal
    // doesn't hold the connection of the player who played it
    while (sumOfHands() > 1) { test.playCard(*table); }
    auto& last = test.clientOf(table->whoseTurnId());
    const auto lastCard = *std::begin(table->player(last.id).hand);
    test.send(last, makePlayCard(last.id, lastCard));
    for (auto i = 0; i < 2000 and not table->isDealDelayed; ++i) { std::this_thread::sleep_for(1ms); }
    REQUIRE(table->isDealDelayed);
    REQUIRE(table->dealId == 1);

    // the last player can pause, as anyone, and do the other things around the game, while the deal is waited for
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(last, pause);
    REQUIRE(table->isPaused());
    REQUIRE(table->pause.by == last.id);
    const auto& other = anna.id == last.id ? boris : anna;
    const auto bubbles = std::size(received<SpeechBubble>(other));
    test.send(last, makeFrom<SpeechBubble>(last.id));
    REQUIRE(std::size(received<SpeechBubble>(other)) == bubbles + 1);
    const auto left = table->dealDelayLeft.load();
    REQUIRE(left > 0ms);
    REQUIRE(left <= 600ms);

    // longer than the wait: the deal is held, and the rest of the wait is kept
    std::this_thread::sleep_for(900ms);
    REQUIRE(table->dealDelayLeft.load() == left);
    REQUIRE(table->isDealDelayed);
    REQUIRE(table->dealId == 1);
    for (auto* client : clients) {
        TestServer::drain(*client);
        REQUIRE(std::size(received<DealCards>(*client)) == 1);
    }
    test.send(last, makeFrom<SpeechBubble>(last.id)); // still, after the time of the wait has passed

    // a resume gives the rest of the wait back, and then the deal comes, without anyone's input
    auto resume = GamePauseRequest{};
    resume.set_pause(false);
    resume.set_pause_id(table->pause.id);
    test.send(last, resume);
    stdx::sync_wait(server.deals.on_empty());
    REQUIRE_FALSE(table->isPaused());
    REQUIRE(table->dealId == 2);
    REQUIRE(table->stage == GameStage::BIDDING);
    for (auto* client : clients) {
        TestServer::drain(*client);
        REQUIRE(std::size(received<DealCards>(*client)) == 2);
        REQUIRE(received<PlayerTurn>(*client).back().stage() == GameStage::BIDDING);
    }
    REQUIRE(boris.session.tableId == table->id);
}

// A wait between the deals that starts during a pause (the pause came while the deal was being recorded) is held, and a
// resume with another pause handled before the wait wakes must keep what was left of the wait, not the sentinel's
// expiry
TEST_CASE("a pause, a resume and a pause again hold the wait between the deals")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.dealPause = 300ms;
    auto elapsed = std::atomic<std::int64_t>{}; // ms
    const auto start = std::chrono::steady_clock::now();
    server.pauseRules.now = [&] { return start + std::chrono::milliseconds{elapsed.load()}; };
    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients[0];
    auto& boris = *clients[1];
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    REQUIRE(table->stage == GameStage::BIDDING);
    const auto gameId = table->gameId;

    // anna's pause is in place when the wait starts, as if it had come while the deal was recorded
    table->pause.count = 1;
    table->pause.used[anna.id] = 1;
    table->pause.id = (static_cast<std::uint64_t>(gameId) << 32) | 1;
    table->pause.by = anna.id;
    table->pause.opponentsMayResumeAt = server.pauseRules.now() + server.pauseRules.lockout;
    const auto firstPause = table->pause.id;
    auto isDone = std::atomic<bool>{};
    auto isGameOn = std::atomic<bool>{};
    auto scope = ex::async_scope{};
    const auto wait = [&]() -> task<> {
        isGameOn = co_await waitBetweenDeals(*table, gameId);
        isDone = true;
    };
    scope.spawn(stdx::starts_on(table->sch, wait()));
    for (auto i = 0; i < 2000 and not table->isDealDelayed; ++i) { std::this_thread::sleep_for(1ms); }
    REQUIRE(table->isDealDelayed);
    std::this_thread::sleep_for(50ms); // the wait is on its sentinel
    REQUIRE(table->dealDelayLeft.load() == 300ms);

    auto request = [](const bool pause, const std::uint64_t id = 0) {
        auto result = GamePauseRequest{};
        result.set_pause(pause);
        result.set_pause_id(id);
        return result;
    };
    // the resume and the next pause of another player are on the strand together: the wait wakes after both
    test.run(test.dispatch(anna, request(false, firstPause)), test.dispatch(boris, request(true)));
    REQUIRE(table->isPaused());
    REQUIRE(table->pause.by == boris.id);
    REQUIRE(table->pause.id != firstPause);
    // what is left is the 300 ms, not the distance to the sentinel
    REQUIRE(table->dealDelayLeft.load() == 300ms);

    std::this_thread::sleep_for(500ms);
    REQUIRE_FALSE(isDone); // held: longer than the wait has passed
    REQUIRE(table->dealDelayLeft.load() == 300ms);

    test.send(boris, request(false, table->pause.id));
    stdx::sync_wait(scope.on_empty());
    REQUIRE(isDone);
    REQUIRE(isGameOn);
    REQUIRE_FALSE(table->isPaused());
}

// A wait between the deals that doesn't start in a game that is on is not waited for
TEST_CASE("the wait between the deals is not started for a game that is gone")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.dealPause = 300ms;
    const auto clients = test.party({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    const auto gameId = table->gameId;
    auto result = std::atomic<int>{-1};
    const auto wait = [&](const std::int32_t id) -> task<> { result = co_await waitBetweenDeals(*table, id) ? 1 : 0; };
    SECTION("another game's")
    {
        stdx::sync_wait(stdx::starts_on(table->sch, wait(gameId + 1)));
        REQUIRE(result == 0);
    }
    SECTION("a closed table")
    {
        table->isClosed = true;
        stdx::sync_wait(stdx::starts_on(table->sch, wait(gameId)));
        REQUIRE(result == 0);
        table->isClosed = false;
    }
    REQUIRE_FALSE(table->isDealDelayed);
    REQUIRE_FALSE(table->dealTimer.has_value()); // the timer wasn't touched
}

// The pause comes while the last card of a deal is being recorded, before the wait for the next deal begins (the wait
// between the deals is zero here, so the branch decides: a game that is paused has its next deal held, one that is
// not gets it at once). The last player's connection is free, and the deal follows the resume.
TEST_CASE("a pause that lands while the last deal is recorded holds the next deal")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    REQUIRE(server.dealPause == 0ms);
    auto elapsed = std::atomic<std::int64_t>{}; // ms
    const auto start = std::chrono::steady_clock::now();
    server.pauseRules.now = [&] { return start + std::chrono::milliseconds{elapsed.load()}; };
    const auto clients = test.party({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    test.playSixOfSpades(*table);
    const auto sumOfHands = [&] {
        auto result = std::size_t{};
        for (const auto& [id, player] : table->players) { result += std::size(player.hand); }
        return result;
    };
    while (sumOfHands() > 1) { test.playCard(*table); }
    auto& last = test.clientOf(table->whoseTurnId());
    auto& pauser = **rng::find_if(clients, [&](const Client* client) { return client != &last; });
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    // The step of the last card is stopped where the card is sent to the players: the channel of the last one (clara,
    // they are served in the order of their IDs) is full, so the step waits for her to read, after the card is taken
    // and sent to the first ones. The pause comes in then, which is while the deal is being recorded, and the step goes
    // on to the branch of `finishDeal` only when clara's channel is read: the order is the one of the steps, not of
    // the threads.
    auto& clara = *clients[2];
    auto& observer = *clients[0]; // served before clara
    REQUIRE(clara.name == "clara");
    const auto filler = makeMessage(PingPong{}).SerializeAsString();
    while (clara.ch->try_send(sys::error_code{}, filler)) { }
    const auto cardsSeen = std::size(received<PlayCard>(observer));
    auto scope = ex::async_scope{};
    scope.spawn(
        stdx::starts_on(
            test.pool.get_scheduler(),
            test.dispatch(last, makePlayCard(last.id, *std::begin(table->player(last.id).hand)))));
    for (auto i = 0; i < 5000 and std::size(received<PlayCard>(observer)) == cardsSeen; ++i) {
        TestServer::drain(observer);
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(std::size(received<PlayCard>(observer)) == cardsSeen + 1); // taken, and waiting for clara
    REQUIRE(std::size(received<DealFinished>(observer)) == 0);
    test.send(pauser, pause); // the run reads clara's channel when the pause is in
    stdx::sync_wait(scope.on_empty()); // the step of the card is over, without the deal being waited for
    REQUIRE(table->isPaused());
    REQUIRE(table->pause.by == pauser.id);
    // the wait is held on its sentinel: the deal was not dealt, though the wait is zero
    for (auto i = 0; i < 2000 and not table->isDealDelayed; ++i) { std::this_thread::sleep_for(1ms); }
    REQUIRE(table->isDealDelayed);
    std::this_thread::sleep_for(100ms);
    REQUIRE(table->dealId == 1);
    for (auto* client : clients) {
        TestServer::drain(*client);
        REQUIRE(std::size(received<DealCards>(*client)) == 1);
        REQUIRE(std::size(received<DealFinished>(*client)) == 1);
    }

    // the last player, whose card it was, is not held: they hear from the table, and the early resume is refused
    const auto bubbles = std::size(received<SpeechBubble>(pauser));
    test.send(last, makeFrom<SpeechBubble>(last.id));
    REQUIRE(std::size(received<SpeechBubble>(pauser)) == bubbles + 1);
    auto resume = GamePauseRequest{};
    resume.set_pause(false);
    resume.set_pause_id(table->pause.id);
    test.send(last, resume);
    REQUIRE(table->isPaused());
    REQUIRE(received<GamePauseState>(last).back().resume_after_ms() > 0);
    REQUIRE(table->dealId == 1);

    // after the lockout they resume, and the next deal follows with no more input
    elapsed = server.pauseRules.lockout.count();
    test.send(last, resume);
    stdx::sync_wait(server.deals.on_empty());
    REQUIRE_FALSE(table->isPaused());
    REQUIRE(table->dealId == 2);
    REQUIRE(table->stage == GameStage::BIDDING);
    for (auto* client : clients) {
        TestServer::drain(*client);
        REQUIRE(std::size(received<DealCards>(*client)) == 2);
        REQUIRE(received<PlayerTurn>(*client).back().stage() == GameStage::BIDDING);
        REQUIRE(received<GamePauseState>(*client).back().pause_id() == 0);
    }
}

// The game ends while a pause holds the wait between the deals (a player logs out), or right after its resume (the wait
// for the seat of one whose connection is gone, held by the pause too, runs out): the held wait between the deals is
// over with the game, the pause and the quota go with it, and the friends play another game at the same table, whose
// next deal is dealt.
TEST_CASE("a game that ends during a pause between the deals")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.dealPause = 300ms;
    const auto clients = test.party({"anna", "boris", "clara"});
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    const auto firstGameId = table->gameId;
    test.playSixOfSpades(*table);
    const auto sumOfHands = [&] {
        auto result = std::size_t{};
        for (const auto& [id, player] : table->players) { result += std::size(player.hand); }
        return result;
    };
    while (sumOfHands() > 1) { test.playCard(*table); }
    auto& last = test.clientOf(table->whoseTurnId());
    test.send(last, makePlayCard(last.id, *std::begin(table->player(last.id).hand)));
    for (auto i = 0; i < 2000 and not table->isDealDelayed; ++i) { std::this_thread::sleep_for(1ms); }
    REQUIRE(table->isDealDelayed);
    // the last player pauses, and the wait is held (what is left of it is kept)
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(last, pause);
    REQUIRE(table->isPaused());
    std::this_thread::sleep_for(450ms);
    REQUIRE(table->isDealDelayed);
    REQUIRE(table->dealId == 1);

    auto& leaver = **rng::find_if(clients, [&](const Client* client) { return client != &last; });
    SECTION("a player logs out")
    {
        auto logout = makeFrom<Logout>(leaver.id);
        logout.set_auth_token(leaver.authToken);
        test.send(leaver, logout);
    }
    SECTION("the wait for the seat of a player whose connection is gone runs out after the resume")
    {
        table->reconnectTimeout = 0s;
        disconnectSeat(test, *table, leaver);
        // the pause holds the seat's wait, even one with nothing left
        REQUIRE_FALSE(waitUntil(test, [&] { return table->phase() != TablePhase::Game; }, 100ms));
        REQUIRE(table->isPaused());
        auto resume = GamePauseRequest{};
        resume.set_pause(false);
        resume.set_pause_id(table->pause.id);
        test.send(last, resume); // the one who paused: at once
        REQUIRE(waitUntil(test, [&] { return std::size(table->players) == 2; }));
    }
    stdx::sync_wait(server.deals.on_empty()); // the held wait is over
    REQUIRE(table->phase() == TablePhase::Lobby);
    REQUIRE(std::size(table->players) == 2);
    REQUIRE_FALSE(table->isPaused());
    REQUIRE(table->pause.id == 0);
    REQUIRE(std::empty(table->pause.used));
    REQUIRE_FALSE(table->isDealDelayed);
    REQUIRE(table->dealId == 0);
    for (auto* client : clients) {
        if (client == &leaver) { continue; }
        TestServer::drain(*client);
        REQUIRE(std::size(received<DealCards>(*client)) == 1); // no deal was dealt to them after the deal that ended
    }

    // the player comes back and the friends play on, at the same table
    auto& again = test.auth(leaver.name);
    auto& stayer = last;
    test.join(stayer, again);
    REQUIRE(test.tableOf(stayer.name) == table);
    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
    auto* const bystander
        = *rng::find_if(clients, [&](const Client* client) { return client != &stayer and client != &leaver; });
    const auto second = std::vector<Client*>{&stayer, &again, bystander};
    test.readyCheck(second);
    REQUIRE(table->phase() == TablePhase::Game);
    REQUIRE(table->gameId != firstGameId);
    REQUIRE_FALSE(table->isPaused());
    REQUIRE(std::empty(table->pause.used));
    for (const auto* client : second) {
        REQUIRE(received<GamePauseState>(*client).back().pause_id() == 0);
        REQUIRE(received<GamePauseState>(*client).back().pauses_left() == 3);
    }
    // a pause of the new game has the whole quota, and its resume lets the game go on
    test.send(stayer, pause);
    REQUIRE(table->isPaused());
    REQUIRE(received<GamePauseState>(stayer).back().pauses_left() == 2);
    auto resume = GamePauseRequest{};
    resume.set_pause(false);
    resume.set_pause_id(table->pause.id);
    test.send(stayer, resume);
    REQUIRE_FALSE(table->isPaused());
    // its first deal is played to the end (the 30 cards, none read after the last send), through the real 300 ms wait,
    // and its next deal is dealt once the wait has finished
    test.playSixOfSpades(*table);
    auto dealsBefore = std::vector<std::size_t>{};
    for (const auto* client : second) { dealsBefore.push_back(std::size(received<DealCards>(*client))); }
    for (auto i = 0; i < 30; ++i) { test.playCard(*table); }
    stdx::sync_wait(server.deals.on_empty());
    REQUIRE_FALSE(table->isDealDelayed);
    REQUIRE_FALSE(table->isPaused());
    REQUIRE(table->dealId == 2);
    REQUIRE(table->stage == GameStage::BIDDING);
    // what the continuation sent after the last step is collected now: each player was dealt the next deal
    for (auto i = std::size_t{}; i < std::size(second); ++i) {
        auto& client = *second[i];
        TestServer::drain(client);
        REQUIRE(std::size(received<DealCards>(client)) == dealsBefore[i] + 1);
        REQUIRE(received<PlayerTurn>(client).back().stage() == GameStage::BIDDING);
    }
}

// The server stops while a pause holds the wait between the deals: nothing is left waiting
TEST_CASE("the server stops during a pause between the deals")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    server.dealPause = 300ms;
    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients[0];
    const auto table = test.tableOf("anna");
    test.readyCheck(clients);
    test.playSixOfSpades(*table);
    auto hands = std::size_t{};
    const auto sumOfHands = [&] {
        hands = 0;
        for (const auto& [id, player] : table->players) { hands += std::size(player.hand); }
        return hands;
    };
    while (sumOfHands() > 1) { test.playCard(*table); }
    auto& last = test.clientOf(table->whoseTurnId());
    test.send(last, makePlayCard(last.id, *std::begin(table->player(last.id).hand)));
    for (auto i = 0; i < 2000 and not table->isDealDelayed; ++i) { std::this_thread::sleep_for(1ms); }
    REQUIRE(table->isDealDelayed);
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    REQUIRE(table->isPaused());
    std::this_thread::sleep_for(450ms); // the wait is on its sentinel

    stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), server.shutdown()));
    stdx::sync_wait(server.deals.on_empty());
    REQUIRE_FALSE(table->isDealDelayed);
    REQUIRE(table->dealId == 1); // no deal was dealt
}

#ifndef PREF_SSL
// The server stopped with players connected over real sockets used to crash: the connections outlived the server
TEST_CASE("the server stops with players connected")
{
    auto probe = net::io_context{};
    auto port = std::uint16_t{};
    {
        auto acceptor = tcp::acceptor{probe, {net::ip::address_v4::loopback(), 0}};
        port = acceptor.local_endpoint().port();
    }
    const auto endpoint = tcp::endpoint{net::ip::address_v4::loopback(), port};
    auto test = std::make_unique<TestServer>(net::any_io_executor{}, net::any_io_executor{}, 2U);
    addUser(test->server.shared.store.data, "anna").set_password(hashPassword("secret"));
    // the data goes through the database, as in the server: the store has its indexes then
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-stop-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    test->server.shared.store.path = dir / "game.db";
    REQUIRE(storeGameData(test->server.shared.store.path, test->server.shared.store.data));
    test->server.shared.store.load();
    auto accepting = ex::async_scope{};
    accepting.spawn(
        stdx::starts_on(
            test->pool.get_scheduler(), acceptConnections(test->server, Acceptor{test->server.ex, endpoint})));

    auto io = net::io_context{};
    auto ws = web::stream<beast::tcp_stream>{io};
    for (auto attempt = 0; attempt < 100; ++attempt) {
        auto error = sys::error_code{};
        ws.next_layer().socket().connect(endpoint, error);
        if (not error) { break; }
        std::this_thread::sleep_for(50ms);
    }
    ws.binary(true);
    ws.handshake("localhost", "/");
    auto login = LoginRequest{};
    login.set_player_name("anna");
    login.set_password("secret");
    ws.write(net::buffer(makeMessage(login).SerializeAsString()));
    auto buf = beast::flat_buffer{};
    ws.read(buf); // seated: the connection has a session
    REQUIRE(buf.size() > 0);

    // what main does at a signal: the acceptor stops, the server shuts down, the pool stops, the server goes
    accepting.request_stop();
    stdx::sync_wait(accepting.on_empty());
    stdx::sync_wait(stdx::starts_on(test->pool.get_scheduler(), test->server.shutdown()));
    // a blocking read never times out: wait for the socket to be readable (data or the end) for a while instead,
    // so that a connection left open fails the test and doesn't hang it
    auto error = sys::error_code{};
    auto timedOut = false;
    while (not timedOut and not error) {
        auto isReadable = false;
        ws.next_layer().socket().async_wait(tcp::socket::wait_read, [&](const sys::error_code&) { isReadable = true; });
        io.restart();
        io.run_for(5s);
        if (not isReadable) {
            timedOut = true;
            ws.next_layer().socket().cancel();
            io.restart();
            io.poll();
        } else {
            ws.read(buf, error);
        }
    }
    CHECK_FALSE(timedOut); // the server has ended the connection, it doesn't wait for the pool to be stopped
    auto& gameThreads = net::query(test->pool.get_executor(), net::execution::context);
    gameThreads.stop();
    gameThreads.join();
    test.reset();
    SUCCEED();
}
#endif // PREF_SSL

TEST_CASE("four-player party capacity and restrictions")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "vera", "dima", "egor"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "vera", "dima", "egor"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& vera = test.auth("vera");
    auto& dima = test.auth("dima");
    auto& egor = test.auth("egor");
    const auto table = test.tableOf("anna");
    const auto rosterOf = [](std::initializer_list<Client*> clients) {
        auto roster = std::vector<PlayerId>{};
        for (const auto* client : clients) { roster.push_back(client->id); }
        rng::sort(roster);
        return roster;
    };
    const auto fourRoster = rosterOf({&anna, &boris, &vera, &dima});

    SECTION("game start rejects stale and mismatched directory players")
    {
        test.join(anna, boris);
        test.join(anna, vera);
        test.join(anna, dima);
        const auto stale = std::vector<PlayerId>{anna.id, boris.id, vera.id};
        const auto duplicate = std::vector<PlayerId>{anna.id, boris.id, vera.id, vera.id};
        const auto reordered = std::vector<PlayerId>{dima.id, vera.id, boris.id, anna.id};
        test.run([&]() -> task<> {
            auto& shared = test.server.shared;
            const auto staleResult = co_await shared.startGame(table->id, stale, 1);
            REQUIRE_FALSE(staleResult);
            CHECK(staleResult.error() == PlayerIsBusy);
            const auto duplicateResult = co_await shared.startGame(table->id, duplicate, 1);
            REQUIRE_FALSE(duplicateResult);
            CHECK(duplicateResult.error() == PlayerIsBusy);
            co_await exec::reschedule_coroutine_on(shared.sch);
            const auto lobby = shared.lobbies->find(table->id);
            REQUIRE(lobby);
            CHECK_FALSE(lobby->inGame);
            CHECK(shared.counters.gamesStarted == 0);
            const auto started = co_await shared.startGame(table->id, reordered, 1);
            REQUIRE(started);
            CHECK(*started > 0);
        }());
    }

    SECTION("four humans can join a party; fifth is rejected; AddBot is rejected at 3 or 4")
    {
        test.join(anna, boris);
        test.join(anna, vera);
        REQUIRE(table->players.size() == 3);

        // AddBot is rejected when 3 humans are in the party
        test.send(anna, makeFrom<AddBot>(anna.id));
        REQUIRE(table->players.size() == 3);
        REQUIRE_FALSE(received<PartyState>(anna).empty());
        CHECK(received<PartyState>(anna).back().error() == PartyIsFull);

        // 4th human joins via invite
        test.join(anna, dima);
        REQUIRE(test.tableOf("dima") == table);
        REQUIRE(table->players.size() == 4);

        // AddBot is also rejected at 4 humans
        test.send(anna, makeFrom<AddBot>(anna.id));
        REQUIRE(table->players.size() == 4);

        // 5th human is rejected
        test.invite(anna, egor);
        const auto replies = received<PartyInviteReply>(anna);
        REQUIRE_FALSE(replies.empty());
        CHECK(replies.back().state() == PartyInviteState::INVITE_FAILED);
        CHECK(replies.back().error() == PartyIsFull);
        REQUIRE(test.tableOf("egor") != table);
    }

    SECTION("fourth human can join via join request")
    {
        test.join(anna, boris);
        test.join(anna, vera);
        test.send(dima, makePartyInvite(dima.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        REQUIRE_FALSE(received<PartyInvite>(anna).empty());
        test.send(anna, makePartyInvite(anna.id, dima.id, PartyInviteKind::JOIN_ACCEPTED));
        REQUIRE_FALSE(received<PartyInvite>(dima).empty());
        test.answer(anna, dima, PartyInviteState::INVITE_ACCEPTED);
        REQUIRE(test.tableOf("dima") == table);
        REQUIRE(table->players.size() == 4);
    }

    SECTION("party with a bot caps at 3 players")
    {
        test.send(anna, makeFrom<AddBot>(anna.id));
        REQUIRE(table->players.size() == 2);
        test.join(anna, boris);
        REQUIRE(table->players.size() == 3);

        // 4th human cannot be invited when a bot is in the party
        test.invite(anna, vera);
        const auto replies = received<PartyInviteReply>(anna);
        REQUIRE_FALSE(replies.empty());
        CHECK(replies.back().state() == PartyInviteState::INVITE_FAILED);
        CHECK(replies.back().error() == PartyIsFull);

        // 4th human cannot request to join either
        test.send(vera, makePartyInvite(vera.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        const auto joinReplies = received<PartyInviteReply>(vera);
        REQUIRE_FALSE(joinReplies.empty());
        CHECK(joinReplies.back().state() == PartyInviteState::INVITE_FAILED);
        CHECK(joinReplies.back().error() == PartyIsFull);
    }

    SECTION("matchmaking only seats 3 players")
    {
        test.send(anna, makeFrom<FindMatch>(anna.id));
        test.send(boris, makeFrom<FindMatch>(boris.id));
        test.send(vera, makeFrom<FindMatch>(vera.id));
        REQUIRE(test.tableOf("boris") == table);
        REQUIRE(test.tableOf("vera") == table);
        REQUIRE(table->players.size() == 3);

        // 4th solo player opens a new match instead of joining the 3-player match
        test.send(dima, makeFrom<FindMatch>(dima.id));
        const auto dimaTable = test.tableOf("dima");
        REQUIRE(dimaTable != table);
        REQUIRE(dimaTable->kind == PartyKind::MATCH);
        REQUIRE(dimaTable->players.size() == 1);
    }

    SECTION("fourth player joining during ready check resets ready check states")
    {
        test.join(anna, boris);
        test.join(anna, vera);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        REQUIRE(table->player(anna.id).readyCheckState == ReadyCheckState::ACCEPTED);

        test.join(anna, dima);
        REQUIRE(table->players.size() == 4);
        CHECK(table->player(anna.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
        CHECK(table->player(boris.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
        CHECK(table->player(vera.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
        CHECK(table->player(dima.id).readyCheckState == ReadyCheckState::NOT_REQUESTED);
    }

    SECTION("ready answers belong to the four-player round")
    {
        using enum ReadyCheckState;
        test.join(anna, boris);
        test.join(anna, vera);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED));
        test.join(anna, dima);
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED)); // delayed three-seat answer
        CHECK(table->player(boris.id).readyCheckState == NOT_REQUESTED);

        // A request in flight from the old three-seat view cannot start a round.
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, rosterOf({&anna, &boris, &vera})));
        test.send(anna, makeReadyCheck(anna.id, REQUESTED)); // old client, no roster
        auto duplicate = fourRoster;
        duplicate.back() = duplicate.front();
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, duplicate));
        CHECK(table->readyRoundId == 0);
        for (auto* client : {&anna, &boris, &vera, &dima}) {
            CHECK(table->player(client->id).readyCheckState == NOT_REQUESTED);
        }
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, fourRoster));
        const auto first = table->readyRoundId;
        REQUIRE(first != 0);
        for (auto* client : {&anna, &boris, &vera, &dima}) {
            const auto checks = received<ReadyCheck>(*client);
            REQUIRE_FALSE(checks.empty());
            CHECK(checks.back().state() == REQUESTED);
            CHECK(checks.back().round_id() == first);
        }
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED)); // delayed legacy answer
        CHECK(table->player(boris.id).readyCheckState == NOT_REQUESTED);
        test.send(boris, makeReadyCheck(boris.id, DECLINED, first));
        CHECK(table->readyRoundId == 0);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, fourRoster));
        const auto second = table->readyRoundId;
        REQUIRE(second != 0);
        REQUIRE(second != first);
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED, first));
        test.send(vera, makeReadyCheck(vera.id, DECLINED, first));
        CHECK(table->readyRoundId == second);
        CHECK(table->player(boris.id).readyCheckState == NOT_REQUESTED);
        CHECK(table->player(vera.id).readyCheckState == NOT_REQUESTED);

        auto& again = test.auth("boris");
        const auto checks = received<ReadyCheck>(again);
        CHECK(rng::any_of(checks, [&](const ReadyCheck& check) {
            return check.player_id().empty() and check.state() == REQUESTED and check.round_id() == second;
        }));
        CHECK(rng::any_of(checks, [&](const ReadyCheck& check) {
            return check.player_id() == anna.id and check.state() == ACCEPTED and check.round_id() == second;
        }));
        test.send(again, makeReadyCheck(again.id, ACCEPTED, second));
        test.send(vera, makeReadyCheck(vera.id, ACCEPTED, second));
        CHECK(table->phase() != TablePhase::Game);
        test.send(dima, makeReadyCheck(dima.id, ACCEPTED, second));
        CHECK(table->phase() == TablePhase::Game);
    }

    SECTION("four-player answers cannot approve a later legacy check")
    {
        using enum ReadyCheckState;
        test.join(anna, boris);
        test.join(anna, vera);
        test.join(anna, dima);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, fourRoster));
        const auto old = table->readyRoundId;
        REQUIRE(old != 0);
        test.leaveParty(dima);
        REQUIRE(table->players.size() == 3);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, fourRoster));
        CHECK(table->player(anna.id).readyCheckState == NOT_REQUESTED);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED, old));
        CHECK(table->player(boris.id).readyCheckState == NOT_REQUESTED);
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED));
        CHECK(table->player(boris.id).readyCheckState == ACCEPTED);
    }

    SECTION("four-player startup refusal identifies the ready round")
    {
        using enum ReadyCheckState;
        test.join(anna, boris);
        test.join(anna, vera);
        test.join(anna, dima);
        test.run(test.server.shared.setMaintenance(true, {}, anna.id));
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, fourRoster));
        const auto round = table->readyRoundId;
        REQUIRE(round != 0);
        for (auto* client : {&boris, &vera, &dima}) { test.send(*client, makeReadyCheck(client->id, ACCEPTED, round)); }
        CHECK(table->readyRoundId == 0);
        for (auto* client : {&anna, &boris, &vera, &dima}) {
            const auto checks = received<ReadyCheck>(*client);
            REQUIRE_FALSE(checks.empty());
            CHECK(checks.back().state() == DECLINED);
            CHECK(checks.back().round_id() == round);
        }
    }

    SECTION("three-player requests reject a mismatched supplied roster")
    {
        using enum ReadyCheckState;
        test.join(anna, boris);
        test.join(anna, vera);
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, rosterOf({&anna, &boris, &dima})));
        for (auto* client : {&anna, &boris, &vera}) {
            CHECK(table->player(client->id).readyCheckState == NOT_REQUESTED);
        }
        test.send(anna, makeReadyCheck(anna.id, REQUESTED, 0, rosterOf({&anna, &boris, &vera})));
        CHECK(table->player(anna.id).readyCheckState == ACCEPTED);
        test.send(boris, makeReadyCheck(boris.id, ACCEPTED));
        test.send(vera, makeReadyCheck(vera.id, ACCEPTED));
        CHECK(table->phase() == TablePhase::Game);
    }

    SECTION("party in a game rejects invites and join requests")
    {
        test.join(anna, boris);
        test.join(anna, vera);
        test.readyCheck({&anna, &boris, &vera});
        REQUIRE(table->phase() == TablePhase::Game);

        test.invite(anna, dima);
        const auto replies = received<PartyInviteReply>(anna);
        REQUIRE_FALSE(replies.empty());
        CHECK(replies.back().state() == PartyInviteState::INVITE_FAILED);
        CHECK(replies.back().error() == GameIsOn);

        test.send(dima, makePartyInvite(dima.id, anna.id, PartyInviteKind::JOIN_REQUEST));
        const auto joinReplies = received<PartyInviteReply>(dima);
        REQUIRE_FALSE(joinReplies.empty());
        CHECK(joinReplies.back().state() == PartyInviteState::INVITE_FAILED);
        CHECK(joinReplies.back().error() == PlayerIsBusy);
    }
}

TEST_CASE("four-player gameplay: sitting on the talon")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "vera", "dima"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "vera", "dima"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& vera = test.auth("vera");
    auto& dima = test.auth("dima");
    test.join(anna, boris);
    test.join(anna, vera);
    test.join(anna, dima);
    const auto table = test.tableOf("anna");
    REQUIRE(table->players.size() == 4);

    auto byId = [&](const PlayerId& id) -> Client& {
        for (auto* c : {&anna, &boris, &vera, &dima}) {
            if (c->id == id) { return *c; }
        }
        FAIL("unknown player id " << id);
        return anna;
    };

    const auto playActiveDeal = [&](const std::string& declarerChoice, const std::string& whistChoice) {
        const auto& order = table->tableOrder;
        REQUIRE(order.size() == 4);
        const auto fh = table->forehandId;
        const auto fhIdx = static_cast<std::size_t>(rng::find(order, fh) - order.begin());
        const auto dealer = order[(fhIdx + 3) % 4];
        const auto p1 = order[(fhIdx + 1) % 4];
        const auto p2 = order[(fhIdx + 2) % 4];

        // Dealer has 0 cards; the 3 active players have 10 each
        REQUIRE(table->player(dealer).hand.empty());
        REQUIRE(table->player(fh).hand.size() == 10);
        REQUIRE(table->player(p1).hand.size() == 10);
        REQUIRE(table->player(p2).hand.size() == 10);

        if (declarerChoice == PREF_PASS) {
            test.send(byId(fh), makeBidding(fh, PREF_PASS));
            test.send(byId(p1), makeBidding(p1, PREF_PASS));
            test.send(byId(p2), makeBidding(p2, PREF_PASS));
            REQUIRE(table->passGame.now);
        } else {
            test.send(byId(fh), makeBidding(fh, declarerChoice));
            test.send(byId(p1), makeBidding(p1, PREF_PASS));
            test.send(byId(p2), makeBidding(p2, PREF_PASS));
            REQUIRE(table->stage == GameStage::TALON_PICKING);
            const auto& hand = table->player(fh).hand;
            auto it = hand.begin();
            const auto c0 = *it++;
            const auto c1 = *it++;
            auto discard = makeFrom<DiscardTalon>(fh);
            discard.add_cards(c0);
            discard.add_cards(c1);
            discard.set_bid(declarerChoice);
            test.send(byId(fh), discard);
            if (table->stage == GameStage::WHISTING) {
                auto w1 = makeFrom<Whisting>(p1);
                w1.set_choice(whistChoice);
                test.send(byId(p1), w1);
                auto w2 = makeFrom<Whisting>(p2);
                w2.set_choice(whistChoice);
                test.send(byId(p2), w2);
                if (table->stage == GameStage::HOW_TO_PLAY) {
                    auto htp = makeFrom<HowToPlay>(p1);
                    htp.set_choice(PREF_OPENLY);
                    test.send(byId(p1), htp);
                }
            }
        }
        REQUIRE(table->stage == GameStage::PLAYING);

        // Play all 10 tricks; dealer is never asked to play
        for (auto trick = 0; trick < 10; ++trick) {
            for (auto play = 0; play < 3; ++play) {
                const auto turn = PlayerId{table->whoseTurnId()};
                REQUIRE(turn != dealer);
                const auto& hand = table->player(turn).hand;
                const auto lead = not table->talon.current.empty() ? cardSuit(table->talon.current)
                    : not table->trick.empty()                     ? cardSuit(table->trick.front().name)
                                                                   : std::string{};
                const auto legal = bot::legalCards(hand | rng::to_vector, lead, table->trump);
                REQUIRE_FALSE(legal.empty());
                test.send(byId(turn), makePlayCard(turn, legal.front()));
            }
        }
    };

    SECTION("the fourth pool prevents game end and all four receive zero-sum MMR")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->tableOrder.size() == 4);

        // Deal 1: forehand = order[0], dealer = order[3]
        REQUIRE(table->forehandId == table->tableOrder[0]);
        REQUIRE(received<DealCards>(byId(table->tableOrder[3])).back().cards().empty());

        // The dealer's pool alone is below target, by more than one deal can award.
        const auto setPools = [&]() -> task<> {
            for (const auto& id : table->tableOrder) { table->scoreSheet[id].pool = {ScoreTarget}; }
            table->scoreSheet[table->tableOrder[3]].pool = {0};
            co_return;
        };
        test.run(stdx::starts_on(table->sch, setPools()));

        playActiveDeal("6♠", PREF_WHIST);
        REQUIRE(table->stage == GameStage::BIDDING);
        REQUIRE(table->scoreSheet.at(table->tableOrder[3]).pool.back() < ScoreTarget);
        REQUIRE(table->forehandId == table->tableOrder[1]);
        REQUIRE(received<DealCards>(byId(table->tableOrder[0])).back().cards().empty());
        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        CHECK_FALSE(finished.back().is_game_over());
        REQUIRE(finished.back().score_sheet().size() == 4);
        for (const auto& id : table->tableOrder) { CHECK(finished.back().score_sheet().contains(id)); }

        // Keep the fourth pool below target while the remaining forehands rotate.
        test.run(stdx::starts_on(table->sch, setPools()));
        playActiveDeal("6♠", PREF_WHIST);
        REQUIRE(table->stage == GameStage::BIDDING);
        REQUIRE(table->forehandId == table->tableOrder[2]);
        REQUIRE(received<DealCards>(byId(table->tableOrder[1])).back().cards().empty());

        test.run(stdx::starts_on(table->sch, setPools()));
        playActiveDeal("6♠", PREF_WHIST);
        REQUIRE(table->stage == GameStage::BIDDING);
        REQUIRE(table->forehandId == table->tableOrder[3]);
        REQUIRE(received<DealCards>(byId(table->tableOrder[2])).back().cards().empty());

        // The fourth deal ends the game regardless of its random cards.
        const auto finishPools = [&]() -> task<> {
            for (const auto& id : table->tableOrder) { table->scoreSheet[id].pool = {ScoreTarget}; }
            co_return;
        };
        test.run(stdx::starts_on(table->sch, finishPools()));
        playActiveDeal("6♠", PREF_WHIST);
        REQUIRE(table->stage == GameStage::UNKNOWN);
        REQUIRE(table->phase() == TablePhase::Seated);

        // All 4 players have UserGame recorded and MMR sums to 0
        test.run([&]() -> task<> {
            co_await exec::reschedule_coroutine_on(test.server.shared.sch);
            auto sumMmr = 0;
            for (const auto& id : {anna.id, boris.id, vera.id, dima.id}) {
                const auto* game = test.server.shared.store.currentSeasonGame(id, 1);
                REQUIRE(game != nullptr);
                sumMmr += game->mmr();
            }
            CHECK(sumMmr == 0);
            const auto lobby = test.server.shared.lobbies->find(table->id);
            REQUIRE(lobby);
            CHECK_FALSE(lobby->inGame);
        }());
    }

    SECTION("four-player American aid reaches the dealer's pool")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        REQUIRE(order.size() == 4);
        const auto& declarer = order[0];
        const auto& dealer = order[3];
        const auto setPools = [&]() -> task<> {
            for (const auto& id : order) { table->scoreSheet[id].pool = {ScoreTarget}; }
            table->scoreSheet[dealer].pool = {ScoreTarget - 2};
            co_return;
        };
        test.run(stdx::starts_on(table->sch, setPools()));

        // Six spades is Stalingrad and goes straight to play, without whisting.
        test.send(byId(declarer), makeBidding(declarer, "6♣"));
        test.send(byId(order[1]), makeBidding(order[1], PREF_PASS));
        test.send(byId(order[2]), makeBidding(order[2], PREF_PASS));
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        auto it = table->player(declarer).hand.begin();
        const auto c0 = *it++;
        const auto c1 = *it++;
        auto discard = makeFrom<DiscardTalon>(declarer);
        discard.add_cards(c0);
        discard.add_cards(c1);
        discard.set_bid("6♣");
        test.send(byId(declarer), discard);
        REQUIRE(table->stage == GameStage::WHISTING);
        for (auto i = 0; i < 3 and table->stage == GameStage::WHISTING; ++i) {
            const auto turn = PlayerId{table->whoseTurnId()};
            auto whist = makeFrom<Whisting>(turn);
            whist.set_choice(PREF_PASS);
            test.send(byId(turn), whist);
        }

        REQUIRE(table->phase() == TablePhase::Seated);
        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        const auto& result = finished.back();
        REQUIRE(result.is_game_over());
        const auto& last = result.last_deal_score_sheet();
        REQUIRE(last.size() == 4);
        REQUIRE(last.at(dealer).pool().values_size() == 1);
        CHECK(last.at(dealer).pool().values(0) == 2);
        const auto& aidWhists = last.at(declarer).whists().at(dealer);
        REQUIRE(aidWhists.values_size() == 1);
        CHECK(aidWhists.values(0) == 20);
        REQUIRE(result.last_deal_mmr().size() == 4);
        CHECK(result.last_deal_mmr().at(declarer) == 20);
        CHECK(result.last_deal_mmr().at(dealer) == -20);
        CHECK(result.last_deal_mmr().at(order[1]) == 0);
        CHECK(result.last_deal_mmr().at(order[2]) == 0);
    }

    SECTION("four-player passing round talon plays for dealer and counts for amnesty")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-four-pass-{}", ::getpid());
        fs::create_directories(dir);
        auto cleanup = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        test.server.shared.store.path = dir / "game.db";
        test.server.shared.saveDelay = 0ms;
        REQUIRE(storeGameData(test.server.shared.store.path, data));

        using Cards = std::vector<CardName>;
        const auto runScriptedPassGame = [&](const Cards& fhHand,
                                             const Cards& p1Hand,
                                             const Cards& p2Hand,
                                             const Cards& talonCards,
                                             const std::vector<std::array<CardName, 3>>& tricks,
                                             const std::function<void(const std::vector<PlayerId>&)>& beforeBid = {}) {
            test.readyCheck({&anna, &boris, &vera, &dima});
            const auto order = table->tableOrder;
            REQUIRE(order.size() == 4);
            const auto& fh = order[0];
            const auto& p1 = order[1];
            const auto& p2 = order[2];
            const auto& dealer = order[3];

            test.run(stdx::starts_on(table->sch, [&]() -> task<> {
                table->player(fh).hand = Hand{fhHand.begin(), fhHand.end()};
                table->player(p1).hand = Hand{p1Hand.begin(), p1Hand.end()};
                table->player(p2).hand = Hand{p2Hand.begin(), p2Hand.end()};
                table->talon.cards = talonCards;
                if (beforeBid) { beforeBid(order); }
                co_return;
            }()));

            test.send(byId(fh), makeBidding(fh, PREF_PASS));
            test.send(byId(p1), makeBidding(p1, PREF_PASS));
            test.send(byId(p2), makeBidding(p2, PREF_PASS));
            REQUIRE(table->passGame.now);
            REQUIRE(table->stage == GameStage::PLAYING);

            for (auto i = 0uz; i < tricks.size(); ++i) {
                if (i < 3) { REQUIRE(table->whoseTurnId() == fh); }
                for (const auto& card : tricks[i]) {
                    const auto turn = PlayerId{table->whoseTurnId()};
                    REQUIRE(turn != dealer);
                    REQUIRE(table->player(turn).hand.contains(card));
                    test.send(byId(turn), makePlayCard(turn, card));
                }
            }
            return order;
        };

        const auto fetchLastDeal = [&]() {
            test.run(test.server.shared.flush());
            const auto game = loadGame(test.server.shared.store.path, table->gameId);
            REQUIRE(game);
            REQUIRE_FALSE(game->deals().empty());
            return game->deals(game->deals_size() - 1);
        };

        const auto checkZeroSumLastDealMmr = [&]() {
            const auto finished = received<DealFinished>(anna);
            REQUIRE_FALSE(finished.empty());
            const auto& lastMmr = finished.back().last_deal_mmr();
            REQUIRE(lastMmr.size() == 4);
            auto total = 0;
            for (const auto& [_, mmr] : lastMmr) { total += mmr; }
            CHECK(total == 0);
        };

        // Case 1: dealer takes 0 tricks -> amnesty = 0; dealer earns +1 pool
        SECTION("dealer takes 0 tricks: no amnesty and dealer gets pool point")
        {
            const auto order = runScriptedPassGame(
                {"ace_of_spades",
                 "king_of_spades",
                 "queen_of_spades",
                 "jack_of_spades",
                 "9_of_hearts",
                 "8_of_hearts",
                 "7_of_hearts",
                 "9_of_diamonds",
                 "8_of_diamonds",
                 "7_of_diamonds"},
                {"ace_of_clubs",
                 "king_of_clubs",
                 "queen_of_clubs",
                 "queen_of_hearts",
                 "jack_of_hearts",
                 "10_of_hearts",
                 "ace_of_diamonds",
                 "king_of_diamonds",
                 "queen_of_diamonds",
                 "jack_of_diamonds"},
                {"10_of_spades",
                 "9_of_spades",
                 "8_of_spades",
                 "jack_of_clubs",
                 "10_of_clubs",
                 "9_of_clubs",
                 "8_of_clubs",
                 "ace_of_hearts",
                 "king_of_hearts",
                 "10_of_diamonds"},
                {"7_of_spades", "7_of_clubs"},
                {
                    {"ace_of_spades", "queen_of_clubs", "10_of_spades"}, // fh (1)
                    {"7_of_hearts", "ace_of_clubs", "jack_of_clubs"}, // p1 (1)
                    {"king_of_spades", "10_of_hearts", "9_of_spades"}, // fh (2)
                    {"queen_of_spades", "jack_of_hearts", "8_of_spades"}, // fh (3)
                    {"jack_of_spades", "queen_of_hearts", "8_of_clubs"}, // fh (4)
                    {"8_of_hearts", "king_of_clubs", "ace_of_hearts"}, // p2 (1)
                    {"king_of_hearts", "9_of_hearts", "queen_of_diamonds"}, // p2 (2)
                    {"10_of_clubs", "7_of_diamonds", "jack_of_diamonds"}, // p2 (3)
                    {"10_of_diamonds", "8_of_diamonds", "king_of_diamonds"}, // p1 (2)
                    {"ace_of_diamonds", "9_of_clubs", "9_of_diamonds"}, // p1 (3)
                });
            const auto& [fh, p1, p2, dealer] = std::tie(order[0], order[1], order[2], order[3]);
            CHECK(sum(table->scoreSheet.at(fh).dump) == 4);
            CHECK(sum(table->scoreSheet.at(fh).pool) == 0);
            CHECK(sum(table->scoreSheet.at(p1).dump) == 3);
            CHECK(sum(table->scoreSheet.at(p1).pool) == 0);
            CHECK(sum(table->scoreSheet.at(p2).dump) == 3);
            CHECK(sum(table->scoreSheet.at(p2).pool) == 0);
            CHECK(sum(table->scoreSheet.at(dealer).dump) == 0);
            CHECK(sum(table->scoreSheet.at(dealer).pool) == 1);

            const auto deal = fetchLastDeal();
            REQUIRE(deal.tricks().size() == 4);
            CHECK(deal.tricks().at(fh) == 4);
            CHECK(deal.tricks().at(p1) == 3);
            CHECK(deal.tricks().at(p2) == 3);
            CHECK(deal.tricks().at(dealer) == 0);
            CHECK(deal.tricks().at(fh) + deal.tricks().at(p1) + deal.tricks().at(p2) + deal.tricks().at(dealer) == 10);
            REQUIRE(deal.trick_history_size() == 10);
            CHECK(deal.trick_history(0).plays(0).player_id() == dealer);
            CHECK(deal.trick_history(0).plays(0).card() == "7_of_spades");
            CHECK(deal.trick_history(0).winner_player_id() == fh);
            checkZeroSumLastDealMmr();
        }

        // Case 2: dealer takes 1 trick -> amnesty = 1; dealer gets 0 dump and 0 pool
        SECTION("dealer takes 1 trick: amnesty is 1 and trick history credits dealer")
        {
            const auto order = runScriptedPassGame(
                {"7_of_spades",
                 "king_of_spades",
                 "queen_of_spades",
                 "jack_of_spades",
                 "9_of_hearts",
                 "8_of_hearts",
                 "7_of_hearts",
                 "9_of_diamonds",
                 "8_of_diamonds",
                 "7_of_diamonds"},
                {"ace_of_clubs",
                 "king_of_clubs",
                 "queen_of_clubs",
                 "queen_of_hearts",
                 "jack_of_hearts",
                 "10_of_hearts",
                 "ace_of_diamonds",
                 "king_of_diamonds",
                 "queen_of_diamonds",
                 "jack_of_diamonds"},
                {"10_of_spades",
                 "9_of_spades",
                 "8_of_spades",
                 "jack_of_clubs",
                 "10_of_clubs",
                 "9_of_clubs",
                 "8_of_clubs",
                 "ace_of_hearts",
                 "king_of_hearts",
                 "10_of_diamonds"},
                {"ace_of_spades", "7_of_clubs"},
                {
                    {"7_of_spades", "queen_of_clubs", "10_of_spades"}, // dealer (1)
                    {"7_of_hearts", "ace_of_clubs", "jack_of_clubs"}, // p1 (1)
                    {"king_of_spades", "10_of_hearts", "9_of_spades"}, // fh (1)
                    {"queen_of_spades", "jack_of_hearts", "8_of_spades"}, // fh (2)
                    {"jack_of_spades", "queen_of_hearts", "8_of_clubs"}, // fh (3)
                    {"8_of_hearts", "king_of_clubs", "ace_of_hearts"}, // p2 (1)
                    {"king_of_hearts", "9_of_hearts", "queen_of_diamonds"}, // p2 (2)
                    {"10_of_clubs", "7_of_diamonds", "jack_of_diamonds"}, // p2 (3)
                    {"10_of_diamonds", "8_of_diamonds", "king_of_diamonds"}, // p1 (2)
                    {"ace_of_diamonds", "9_of_clubs", "9_of_diamonds"}, // p1 (3)
                });
            const auto& [fh, p1, p2, dealer] = std::tie(order[0], order[1], order[2], order[3]);
            // Trick counts: fh=3, p1=3, p2=3, dealer=1 -> amnesty=1
            CHECK(sum(table->scoreSheet.at(fh).dump) == 2);
            CHECK(sum(table->scoreSheet.at(p1).dump) == 2);
            CHECK(sum(table->scoreSheet.at(p2).dump) == 2);
            CHECK(sum(table->scoreSheet.at(dealer).dump) == 0);
            CHECK(sum(table->scoreSheet.at(dealer).pool) == 0);

            const auto tf = received<TrickFinished>(byId(dealer));
            REQUIRE_FALSE(tf.empty());
            auto dealerTricksAfterT1 = -1;
            for (const auto& entry : tf.front().tricks()) {
                if (entry.player_id() == dealer) { dealerTricksAfterT1 = entry.taken(); }
            }
            CHECK(dealerTricksAfterT1 == 1);

            const auto deal = fetchLastDeal();
            REQUIRE(deal.tricks().size() == 4);
            CHECK(deal.tricks().at(dealer) == 1);
            CHECK(deal.trick_history(0).plays(0).player_id() == dealer);
            CHECK(deal.trick_history(0).plays(0).card() == "ace_of_spades");
            CHECK(deal.trick_history(0).winner_player_id() == dealer);
            CHECK(deal.trick_history(1).plays(0).player_id() == dealer);
            CHECK(deal.trick_history(1).winner_player_id() == p1);
            checkZeroSumLastDealMmr();
        }

        // Case 3: dealer takes 2 tricks, min active = 1 -> amnesty = 1; dealer writes (2-1)*1 = 1
        SECTION("dealer takes 2 tricks with active min 1: dealer writes 1 to dump")
        {
            const auto order = runScriptedPassGame(
                {"7_of_spades",
                 "king_of_spades",
                 "queen_of_spades",
                 "jack_of_spades",
                 "9_of_hearts",
                 "8_of_hearts",
                 "7_of_hearts",
                 "9_of_diamonds",
                 "8_of_diamonds",
                 "7_of_diamonds"},
                {"7_of_clubs",
                 "king_of_clubs",
                 "queen_of_clubs",
                 "queen_of_hearts",
                 "jack_of_hearts",
                 "10_of_hearts",
                 "ace_of_diamonds",
                 "king_of_diamonds",
                 "queen_of_diamonds",
                 "jack_of_diamonds"},
                {"10_of_spades",
                 "9_of_spades",
                 "8_of_spades",
                 "jack_of_clubs",
                 "10_of_clubs",
                 "9_of_clubs",
                 "8_of_clubs",
                 "ace_of_hearts",
                 "king_of_hearts",
                 "10_of_diamonds"},
                {"ace_of_spades", "ace_of_clubs"},
                {
                    {"7_of_spades", "7_of_clubs", "10_of_spades"}, // dealer (1)
                    {"7_of_hearts", "king_of_clubs", "jack_of_clubs"}, // dealer (2)
                    {"king_of_spades", "10_of_hearts", "9_of_spades"}, // fh (1)
                    {"queen_of_spades", "jack_of_hearts", "8_of_spades"}, // fh (2)
                    {"jack_of_spades", "queen_of_hearts", "8_of_clubs"}, // fh (3)
                    {"8_of_hearts", "queen_of_clubs", "ace_of_hearts"}, // p2 (1)
                    {"king_of_hearts", "9_of_hearts", "queen_of_diamonds"}, // p2 (2)
                    {"10_of_clubs", "7_of_diamonds", "jack_of_diamonds"}, // p2 (3)
                    {"9_of_clubs", "8_of_diamonds", "king_of_diamonds"}, // p2 (4)
                    {"10_of_diamonds", "9_of_diamonds", "ace_of_diamonds"}, // p1 (1)
                });
            const auto& [fh, p1, p2, dealer] = std::tie(order[0], order[1], order[2], order[3]);
            // Trick counts: fh=3, p1=1, p2=4, dealer=2 -> amnesty=1
            CHECK(sum(table->scoreSheet.at(fh).dump) == 2);
            CHECK(sum(table->scoreSheet.at(p1).dump) == 0);
            CHECK(sum(table->scoreSheet.at(p1).pool) == 0);
            CHECK(sum(table->scoreSheet.at(p2).dump) == 3);
            CHECK(sum(table->scoreSheet.at(dealer).dump) == 1);
            CHECK(sum(table->scoreSheet.at(dealer).pool) == 0);
            checkZeroSumLastDealMmr();
        }

        // Case 4: dealer takes 2 tricks, active player takes 0 -> amnesty = 0; dealer writes 2, active gets +1 pool
        SECTION("dealer takes 2 tricks with active taking 0: amnesty is 0")
        {
            const auto order = runScriptedPassGame(
                {"7_of_spades",
                 "king_of_spades",
                 "queen_of_spades",
                 "jack_of_spades",
                 "9_of_hearts",
                 "8_of_hearts",
                 "7_of_hearts",
                 "9_of_diamonds",
                 "8_of_diamonds",
                 "7_of_diamonds"},
                {"7_of_clubs",
                 "king_of_clubs",
                 "queen_of_clubs",
                 "queen_of_hearts",
                 "jack_of_hearts",
                 "10_of_hearts",
                 "10_of_diamonds",
                 "jack_of_diamonds",
                 "queen_of_diamonds",
                 "king_of_diamonds"},
                {"10_of_spades",
                 "9_of_spades",
                 "8_of_spades",
                 "jack_of_clubs",
                 "10_of_clubs",
                 "9_of_clubs",
                 "8_of_clubs",
                 "ace_of_hearts",
                 "king_of_hearts",
                 "ace_of_diamonds"},
                {"ace_of_spades", "ace_of_clubs"},
                {
                    {"7_of_spades", "7_of_clubs", "10_of_spades"}, // dealer (1)
                    {"7_of_hearts", "king_of_clubs", "jack_of_clubs"}, // dealer (2)
                    {"king_of_spades", "10_of_hearts", "9_of_spades"}, // fh (1)
                    {"queen_of_spades", "jack_of_hearts", "8_of_spades"}, // fh (2)
                    {"jack_of_spades", "queen_of_hearts", "8_of_clubs"}, // fh (3)
                    {"8_of_hearts", "queen_of_clubs", "ace_of_hearts"}, // p2 (1)
                    {"king_of_hearts", "9_of_hearts", "10_of_diamonds"}, // p2 (2)
                    {"ace_of_diamonds", "9_of_diamonds", "king_of_diamonds"}, // p2 (3)
                    {"10_of_clubs", "8_of_diamonds", "queen_of_diamonds"}, // p2 (4)
                    {"9_of_clubs", "7_of_diamonds", "jack_of_diamonds"}, // p2 (5)
                });
            const auto& [fh, p1, p2, dealer] = std::tie(order[0], order[1], order[2], order[3]);
            // Trick counts: fh=3, p1=0, p2=5, dealer=2 -> amnesty=0
            CHECK(sum(table->scoreSheet.at(fh).dump) == 3);
            CHECK(sum(table->scoreSheet.at(p1).dump) == 0);
            CHECK(sum(table->scoreSheet.at(p1).pool) == 1);
            CHECK(sum(table->scoreSheet.at(p2).dump) == 5);
            CHECK(sum(table->scoreSheet.at(dealer).dump) == 2);
            CHECK(sum(table->scoreSheet.at(dealer).pool) == 0);
            checkZeroSumLastDealMmr();
        }

        // Case 5: dealer takes 0 tricks with full pool -> American aid flows to fullest open pool
        SECTION("dealer takes 0 tricks with full pool: American aid goes to fullest open pool")
        {
            const auto order = runScriptedPassGame(
                {"ace_of_spades",
                 "king_of_spades",
                 "queen_of_spades",
                 "jack_of_spades",
                 "9_of_hearts",
                 "8_of_hearts",
                 "7_of_hearts",
                 "9_of_diamonds",
                 "8_of_diamonds",
                 "7_of_diamonds"},
                {"ace_of_clubs",
                 "king_of_clubs",
                 "queen_of_clubs",
                 "queen_of_hearts",
                 "jack_of_hearts",
                 "10_of_hearts",
                 "ace_of_diamonds",
                 "king_of_diamonds",
                 "queen_of_diamonds",
                 "jack_of_diamonds"},
                {"10_of_spades",
                 "9_of_spades",
                 "8_of_spades",
                 "jack_of_clubs",
                 "10_of_clubs",
                 "9_of_clubs",
                 "8_of_clubs",
                 "ace_of_hearts",
                 "king_of_hearts",
                 "10_of_diamonds"},
                {"7_of_spades", "7_of_clubs"},
                {
                    {"ace_of_spades", "queen_of_clubs", "10_of_spades"}, // fh (1)
                    {"7_of_hearts", "ace_of_clubs", "jack_of_clubs"}, // p1 (1)
                    {"king_of_spades", "10_of_hearts", "9_of_spades"}, // fh (2)
                    {"queen_of_spades", "jack_of_hearts", "8_of_spades"}, // fh (3)
                    {"jack_of_spades", "queen_of_hearts", "8_of_clubs"}, // fh (4)
                    {"8_of_hearts", "king_of_clubs", "ace_of_hearts"}, // p2 (1)
                    {"king_of_hearts", "9_of_hearts", "queen_of_diamonds"}, // p2 (2)
                    {"10_of_clubs", "7_of_diamonds", "jack_of_diamonds"}, // p2 (3)
                    {"10_of_diamonds", "8_of_diamonds", "king_of_diamonds"}, // p1 (2)
                    {"ace_of_diamonds", "9_of_clubs", "9_of_diamonds"}, // p1 (3)
                },
                [&](const std::vector<PlayerId>& o) {
                    table->scoreSheet[o[3]].pool = {ScoreTarget};
                    table->scoreSheet[o[0]].pool = {ScoreTarget - 2};
                    table->scoreSheet[o[1]].pool = {ScoreTarget - 5};
                    table->scoreSheet[o[2]].pool = {ScoreTarget - 7};
                });
            const auto& [fh, p1, p2, dealer] = std::tie(order[0], order[1], order[2], order[3]);
            CHECK(table->scoreSheet.at(fh).pool.back() == 1);
            CHECK(sum(table->scoreSheet.at(fh).pool) == ScoreTarget - 1);
            CHECK(sum(table->scoreSheet.at(dealer).whists.at(fh)) == 10);
            CHECK(sum(table->scoreSheet.at(dealer).dump) == 0);
            checkZeroSumLastDealMmr();
        }
    }

    SECTION("four-player open whist and dealer cannot make offer")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        const auto fh = order[0];
        const auto p1 = order[1];
        const auto p2 = order[2];
        const auto dealer = order[3];

        test.send(byId(fh), makeBidding(fh, "7♠"));
        test.send(byId(p1), makeBidding(p1, PREF_PASS));
        test.send(byId(p2), makeBidding(p2, PREF_PASS));
        auto it = table->player(fh).hand.begin();
        const auto c0 = *it++;
        const auto c1 = *it++;
        auto discard = makeFrom<DiscardTalon>(fh);
        discard.add_cards(c0);
        discard.add_cards(c1);
        discard.set_bid("7♠");
        test.send(byId(fh), discard);
        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(byId(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_PASS);
        test.send(byId(p2), w2);
        auto htp = makeFrom<HowToPlay>(p1);
        htp.set_choice(PREF_OPENLY);
        test.send(byId(p1), htp);
        REQUIRE(table->stage == GameStage::PLAYING);

        // Dealer receives OpenWhistPlay and cannot make an offer
        REQUIRE_FALSE(received<OpenWhistPlay>(byId(dealer)).empty());
        auto offer = makeFrom<MakeOffer>(dealer);
        offer.set_offer(Offer::OFFER_REQUESTED);
        offer.set_tricks(0);
        test.send(byId(dealer), offer);
        REQUIRE(table->player(dealer).offer == Offer::NO_OFFER);

        auto declarerOffer = makeFrom<MakeOffer>(fh);
        declarerOffer.set_offer(Offer::OFFER_REQUESTED);
        declarerOffer.set_tricks(7);
        test.send(byId(fh), declarerOffer);
        REQUIRE(table->player(fh).offer == Offer::OFFER_REQUESTED);

        auto simpleDecline = makeFrom<MakeOffer>(p1);
        simpleDecline.set_offer(Offer::OFFER_DECLINED);
        test.send(byId(p1), simpleDecline);
        REQUIRE(table->player(fh).offer == Offer::NO_OFFER);
        CHECK_FALSE(table->declarerOffersBlocked);

        // A second offer from the declarer on the same turn is refused, to them only, until a card is played.
        const auto whisterOffersBeforeRepeat = received<MakeOffer>(byId(p1)).size();
        const auto declarerRefusals = refusedOffers(byId(fh));
        test.send(byId(fh), declarerOffer);
        CHECK(table->player(fh).offer == Offer::NO_OFFER);
        CHECK(received<MakeOffer>(byId(p1)).size() == whisterOffersBeforeRepeat);
        CHECK(refusedOffers(byId(fh)) == declarerRefusals + 1);

        test.send(byId(fh), makePlayCard(fh, *table->player(fh).hand.begin()));
        // The turn has gone to the defender: the declarer's offer is out of turn until it comes round again.
        test.send(byId(fh), declarerOffer);
        CHECK(table->player(fh).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(byId(fh)) == declarerRefusals + 2);
        giveTurn(test, *table, fh);
        test.send(byId(fh), declarerOffer);
        REQUIRE(table->player(fh).offer == Offer::OFFER_REQUESTED);

        auto decline = makeFrom<MakeOffer>(p2);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_decline_for_deal(true);
        test.send(byId(p2), decline);
        CHECK_FALSE(table->declarerOffersBlocked);
        auto dealerDecline = makeFrom<MakeOffer>(dealer);
        dealerDecline.set_offer(Offer::OFFER_DECLINED);
        dealerDecline.set_decline_for_deal(true);
        test.send(byId(dealer), dealerDecline);
        CHECK_FALSE(table->declarerOffersBlocked);
        auto forged = makeFrom<MakeOffer>(p1);
        forged.set_offer(Offer::OFFER_DECLINED);
        forged.set_decline_for_deal(true);
        test.send(byId(p2), forged);
        CHECK_FALSE(table->declarerOffersBlocked);

        const auto declarerReplies = received<MakeOffer>(byId(fh)).size();
        const auto whisterReplies = received<MakeOffer>(byId(p1)).size();
        const auto passiveReplies = received<MakeOffer>(byId(p2)).size();
        test.send(byId(p1), forged);
        REQUIRE(table->declarerOffersBlocked);
        for (const auto& [client, before] :
             {std::pair{&byId(fh), declarerReplies},
              std::pair{&byId(p1), whisterReplies},
              std::pair{&byId(p2), passiveReplies}}) {
            const auto replies = received<MakeOffer>(*client);
            REQUIRE(replies.size() == before + 1);
            CHECK(replies.back().player_id() == p1);
            CHECK(replies.back().offer() == Offer::OFFER_DECLINED);
            CHECK(replies.back().decline_for_deal());
        }
        auto& reconnected = test.auth(byId(fh).name);
        REQUIRE_FALSE(received<GameState>(reconnected).empty());
        CHECK(received<GameState>(reconnected).back().declarer_offers_blocked());

        const auto offers = received<MakeOffer>(byId(p1)).size();
        const auto cards = received<DealCards>(byId(p1)).size();
        test.send(reconnected, declarerOffer);
        CHECK(received<MakeOffer>(byId(p1)).size() == offers);
        CHECK(received<DealCards>(byId(p1)).size() == cards);

        // The defender can still propose a settlement, ending this deal without playing the cards.
        const auto deal = table->dealId;
        auto defenderOffer = makeFrom<MakeOffer>(p1);
        defenderOffer.set_offer(Offer::OFFER_REQUESTED);
        defenderOffer.set_tricks(7);
        giveTurn(test, *table, p1);
        test.send(byId(p1), defenderOffer);
        REQUIRE(table->player(p1).offer == Offer::OFFER_REQUESTED);
        auto accept = makeFrom<MakeOffer>(fh);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(reconnected, accept);
        REQUIRE(table->dealId == deal + 1);
        REQUIRE(table->stage == GameStage::BIDDING);
        // the declarer has the 7 tricks proposed, the active whister the other 3; the passive hand and the dealer none
        CHECK(takenIn(byId(p1), fh) == 7);
        CHECK(takenIn(byId(p1), p1) == 3);
        CHECK(takenIn(byId(p1), p2) == 0);
        CHECK(takenIn(byId(p1), dealer) == 0);
        CHECK_FALSE(table->declarerOffersBlocked);
        auto& nextDealConnection = test.auth(byId(fh).name);
        REQUIRE_FALSE(received<GameState>(nextDealConnection).empty());
        CHECK_FALSE(received<GameState>(nextDealConnection).back().declarer_offers_blocked());
    }

    SECTION("four-player open whist declarer blocks defender offers for the deal")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        const auto fh = order[0];
        const auto p1 = order[1];
        const auto p2 = order[2];
        const auto dealer = order[3];

        test.send(byId(fh), makeBidding(fh, "7♠"));
        test.send(byId(p1), makeBidding(p1, PREF_PASS));
        test.send(byId(p2), makeBidding(p2, PREF_PASS));
        auto it = table->player(fh).hand.begin();
        const auto c0 = *it++;
        const auto c1 = *it++;
        auto discard = makeFrom<DiscardTalon>(fh);
        discard.add_cards(c0);
        discard.add_cards(c1);
        discard.set_bid("7♠");
        test.send(byId(fh), discard);
        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(byId(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_PASS);
        test.send(byId(p2), w2);
        auto htp = makeFrom<HowToPlay>(p1);
        htp.set_choice(PREF_OPENLY);
        test.send(byId(p1), htp);
        REQUIRE(table->stage == GameStage::PLAYING);

        auto defenderOffer = makeFrom<MakeOffer>(p1);
        defenderOffer.set_offer(Offer::OFFER_REQUESTED);
        defenderOffer.set_tricks(7);
        giveTurn(test, *table, p1);
        test.send(byId(p1), defenderOffer);
        REQUIRE(table->player(p1).offer == Offer::OFFER_REQUESTED);

        auto passiveDecline = makeFrom<MakeOffer>(p2);
        passiveDecline.set_offer(Offer::OFFER_DECLINED);
        passiveDecline.set_decline_for_deal(true);
        test.send(byId(p2), passiveDecline);
        CHECK_FALSE(table->defenderOffersBlocked);

        auto dealerDecline = makeFrom<MakeOffer>(dealer);
        dealerDecline.set_offer(Offer::OFFER_DECLINED);
        dealerDecline.set_decline_for_deal(true);
        test.send(byId(dealer), dealerDecline);
        CHECK_FALSE(table->defenderOffersBlocked);

        auto forged = makeFrom<MakeOffer>(fh);
        forged.set_offer(Offer::OFFER_DECLINED);
        forged.set_decline_for_deal(true);
        test.send(byId(p2), forged);
        CHECK_FALSE(table->defenderOffersBlocked);

        auto invalidAccept = makeFrom<MakeOffer>(fh);
        invalidAccept.set_offer(Offer::OFFER_ACCEPTED);
        invalidAccept.set_decline_for_deal(true);
        test.send(byId(fh), invalidAccept);
        CHECK_FALSE(table->defenderOffersBlocked);

        auto selfDecline = makeFrom<MakeOffer>(p1);
        selfDecline.set_offer(Offer::OFFER_DECLINED);
        selfDecline.set_decline_for_deal(true);
        test.send(byId(p1), selfDecline);
        CHECK_FALSE(table->defenderOffersBlocked);
        REQUIRE(table->player(p1).offer == Offer::OFFER_REQUESTED);

        const auto declarerReplies = received<MakeOffer>(byId(fh)).size();
        const auto whisterReplies = received<MakeOffer>(byId(p1)).size();
        const auto passiveReplies = received<MakeOffer>(byId(p2)).size();
        test.send(byId(fh), forged);
        REQUIRE(table->defenderOffersBlocked);
        CHECK_FALSE(table->declarerOffersBlocked);
        for (const auto& [client, before] :
             {std::pair{&byId(fh), declarerReplies},
              std::pair{&byId(p1), whisterReplies},
              std::pair{&byId(p2), passiveReplies}}) {
            const auto replies = received<MakeOffer>(*client);
            REQUIRE(replies.size() == before + 1);
            CHECK(replies.back().player_id() == fh);
            CHECK(replies.back().offer() == Offer::OFFER_DECLINED);
            CHECK(replies.back().decline_for_deal());
        }

        auto& reconnected = test.auth(byId(p1).name);
        REQUIRE_FALSE(received<GameState>(reconnected).empty());
        CHECK(received<GameState>(reconnected).back().defender_offers_blocked());
        CHECK_FALSE(received<GameState>(reconnected).back().declarer_offers_blocked());

        const auto offers = received<MakeOffer>(byId(fh)).size();
        test.send(reconnected, defenderOffer);
        CHECK(table->player(p1).offer == Offer::NO_OFFER);
        CHECK(received<MakeOffer>(byId(fh)).size() == offers);

        // The declarer can still propose a settlement, ending this deal without playing the cards.
        const auto deal = table->dealId;
        auto declarerOffer = makeFrom<MakeOffer>(fh);
        declarerOffer.set_offer(Offer::OFFER_REQUESTED);
        declarerOffer.set_tricks(7);
        giveTurn(test, *table, fh);
        test.send(byId(fh), declarerOffer);
        REQUIRE(table->player(fh).offer == Offer::OFFER_REQUESTED);

        auto simpleDecline = makeFrom<MakeOffer>(p1);
        simpleDecline.set_offer(Offer::OFFER_DECLINED);
        test.send(reconnected, simpleDecline);
        REQUIRE(table->player(fh).offer == Offer::NO_OFFER);
        CHECK_FALSE(table->declarerOffersBlocked);

        // A second offer from the declarer on the same turn is refused until a card is played.
        const auto whisterOffersBeforeRepeat = received<MakeOffer>(reconnected).size();
        test.send(byId(fh), declarerOffer);
        CHECK(table->player(fh).offer == Offer::NO_OFFER);
        CHECK(received<MakeOffer>(reconnected).size() == whisterOffersBeforeRepeat);

        test.send(byId(fh), makePlayCard(fh, *table->player(fh).hand.begin()));
        giveTurn(test, *table, fh);
        test.send(byId(fh), declarerOffer);
        REQUIRE(table->player(fh).offer == Offer::OFFER_REQUESTED);
        auto accept = makeFrom<MakeOffer>(p1);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(reconnected, accept);
        REQUIRE(table->dealId == deal + 1);
        REQUIRE(table->stage == GameStage::BIDDING);
        CHECK(takenIn(byId(fh), fh) == 7);
        CHECK(takenIn(byId(fh), p1) == 3);
        CHECK(takenIn(byId(fh), p2) == 0);
        CHECK(takenIn(byId(fh), dealer) == 0);
        CHECK_FALSE(table->defenderOffersBlocked);
        auto& nextDealConnection = test.auth(byId(p1).name);
        REQUIRE_FALSE(received<GameState>(nextDealConnection).empty());
        CHECK_FALSE(received<GameState>(nextDealConnection).back().defender_offers_blocked());
    }

    SECTION("two-defender open play declarer blocks defender offers for the deal")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        const auto fh = order[0];
        const auto p1 = order[1];
        const auto p2 = order[2];

        test.send(byId(fh), makeBidding(fh, "10♠"));
        test.send(byId(p1), makeBidding(p1, PREF_PASS));
        test.send(byId(p2), makeBidding(p2, PREF_PASS));
        auto it = table->player(fh).hand.begin();
        const auto c0 = *it++;
        const auto c1 = *it++;
        auto discard = makeFrom<DiscardTalon>(fh);
        discard.add_cards(c0);
        discard.add_cards(c1);
        discard.set_bid("10♠");
        test.send(byId(fh), discard);
        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(byId(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_WHIST);
        test.send(byId(p2), w2);
        REQUIRE(table->stage == GameStage::PLAYING);

        auto defenderOffer = makeFrom<MakeOffer>(p1);
        defenderOffer.set_offer(Offer::OFFER_REQUESTED);
        defenderOffer.set_tricks(9);
        giveTurn(test, *table, p1);
        test.send(byId(p1), defenderOffer);
        REQUIRE(table->player(p1).offer == Offer::OFFER_REQUESTED);

        // Another defender cannot block defender offers for the deal.
        auto otherDefenderDecline = makeFrom<MakeOffer>(p2);
        otherDefenderDecline.set_offer(Offer::OFFER_DECLINED);
        otherDefenderDecline.set_decline_for_deal(true);
        test.send(byId(p2), otherDefenderDecline);
        CHECK_FALSE(table->defenderOffersBlocked);
        REQUIRE(table->player(p1).offer == Offer::OFFER_REQUESTED);

        auto p2Accept = makeFrom<MakeOffer>(p2);
        p2Accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(byId(p2), p2Accept);
        REQUIRE(table->player(p2).offer == Offer::OFFER_ACCEPTED);

        auto declarerDecline = makeFrom<MakeOffer>(fh);
        declarerDecline.set_offer(Offer::OFFER_DECLINED);
        declarerDecline.set_decline_for_deal(true);
        test.send(byId(fh), declarerDecline);
        REQUIRE(table->defenderOffersBlocked);
        CHECK_FALSE(table->declarerOffersBlocked);
        for (const auto& id : {fh, p1, p2}) { CHECK(table->player(id).offer == Offer::NO_OFFER); }

        const auto offersForDeclarer = received<MakeOffer>(byId(fh)).size();
        test.send(byId(p1), defenderOffer);
        auto p2Offer = makeFrom<MakeOffer>(p2);
        p2Offer.set_offer(Offer::OFFER_REQUESTED);
        p2Offer.set_tricks(9);
        giveTurn(test, *table, p2);
        test.send(byId(p2), p2Offer);
        CHECK(table->player(p1).offer == Offer::NO_OFFER);
        CHECK(table->player(p2).offer == Offer::NO_OFFER);
        CHECK(received<MakeOffer>(byId(fh)).size() == offersForDeclarer);
    }

    SECTION("four-player reconnect for active player and dealer")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto dealer = table->tableOrder[3];
        const auto active = table->tableOrder[0];
        CHECK_FALSE(received<DealCards>(byId(dealer)).back().reconnect_snapshot());
        CHECK_FALSE(received<DealCards>(byId(active)).back().reconnect_snapshot());
        auto& dealerReconnected = test.auth(byId(dealer).name);
        REQUIRE_FALSE(received<AuthResponse>(dealerReconnected).empty());
        const auto dealerCards = received<DealCards>(dealerReconnected);
        REQUIRE_FALSE(dealerCards.empty());
        CHECK(dealerCards.back().player_id() == dealer);
        CHECK(dealerCards.back().cards().empty());
        CHECK(dealerCards.back().reconnect_snapshot());
        auto& activeReconnected = test.auth(byId(active).name);
        REQUIRE_FALSE(received<DealCards>(activeReconnected).empty());
        CHECK(received<DealCards>(activeReconnected).back().player_id() == active);
        CHECK(received<DealCards>(activeReconnected).back().cards().size() == 10);
        CHECK(received<DealCards>(activeReconnected).back().reconnect_snapshot());
    }

    SECTION("four-player abandonment ends game with 0 MMR penalty")
    {
        test.readyCheck({&anna, &boris, &vera, &dima});
        test.leaveParty(dima);
        REQUIRE(table->stage == GameStage::UNKNOWN);
        REQUIRE(table->players.size() == 3);
        const auto left = received<PlayerLeft>(anna);
        REQUIRE_FALSE(left.empty());
        CHECK(left.back().mmr_penalty() == 0);
        CHECK(left.back().mmr_bonus() == 0);
    }

    SECTION("dealer cannot pause or resume the game")
    {
        const auto start = std::chrono::steady_clock::now();
        auto elapsed = std::int64_t{0};
        table->pauseRules.now = [&] { return start + std::chrono::milliseconds{elapsed}; };

        const auto makePause = [](const bool pause, const std::uint64_t id = 0) {
            auto request = GamePauseRequest{};
            request.set_pause(pause);
            request.set_pause_id(id);
            return request;
        };

        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        REQUIRE(order.size() == 4);
        const auto active0 = order[0];
        const auto active1 = order[1];
        const auto dealer = order[3];

        // Dealer cannot pause; refusal tells only the dealer and leaves the quota untouched
        const auto active0PauseCount = std::size(received<GamePauseState>(byId(active0)));
        const auto dealerPauseCount = std::size(received<GamePauseState>(byId(dealer)));
        test.send(byId(dealer), makePause(true));
        REQUIRE_FALSE(table->isPaused());
        const auto dealerStates = received<GamePauseState>(byId(dealer));
        REQUIRE(std::size(dealerStates) == dealerPauseCount + 1);
        CHECK(dealerStates.back().pause_id() == 0);
        CHECK(dealerStates.back().pauses_left() == 3);
        CHECK(dealerStates.back().blocked_method().empty());
        CHECK(std::size(received<GamePauseState>(byId(active0))) == active0PauseCount);

        // An active player pauses the game
        test.send(byId(active0), makePause(true));
        REQUIRE(table->isPaused());
        const auto pauseId = table->pause.id;
        REQUIRE(table->pause.by == active0);

        // Even after the lockout expires, the dealer cannot resume
        elapsed += table->pauseRules.lockout.count();
        const auto dealerStatesBeforeResume = std::size(received<GamePauseState>(byId(dealer)));
        test.send(byId(dealer), makePause(false, pauseId));
        REQUIRE(table->isPaused());
        const auto dealerResumeRefusal = received<GamePauseState>(byId(dealer));
        REQUIRE(std::size(dealerResumeRefusal) == dealerStatesBeforeResume + 1);
        CHECK(dealerResumeRefusal.back().pause_id() == pauseId);

        // Another active player can resume once the lockout is over
        test.send(byId(active1), makePause(false, pauseId));
        REQUIRE_FALSE(table->isPaused());

        // Finish deal 1 so the dealer rotates to order[0]; the former dealer (order[3]) can now pause
        playActiveDeal(PREF_PASS, PREF_PASS);
        const auto newDealer = order[0];
        test.send(byId(newDealer), makePause(true));
        REQUIRE_FALSE(table->isPaused());
        CHECK(received<GamePauseState>(byId(newDealer)).back().pauses_left() == 2);

        test.send(byId(dealer), makePause(true));
        REQUIRE(table->isPaused());
        CHECK(received<GamePauseState>(byId(dealer)).back().pauses_left() == 2);
        test.send(byId(dealer), makePause(false, table->pause.id));
        REQUIRE_FALSE(table->isPaused());
    }

    SECTION("four-player failed contract gives consolation to sitting-out dealer")
    {
        const auto dir = fs::temp_directory_path() / fmt::format("pref-four-consolation-{}", ::getpid());
        fs::create_directories(dir);
        auto cleanup = ex::scope_guard{[&] noexcept {
            auto error = std::error_code{};
            fs::remove_all(dir, error);
        }};
        test.server.shared.store.path = dir / "game.db";
        test.server.shared.saveDelay = 0ms;
        REQUIRE(storeGameData(test.server.shared.store.path, data));

        test.readyCheck({&anna, &boris, &vera, &dima});
        const auto order = table->tableOrder;
        REQUIRE(order.size() == 4);
        const auto& fh = order[0];
        const auto& p1 = order[1];
        const auto& p2 = order[2];
        const auto& dealer = order[3];

        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            table->player(fh).hand
                = {"ace_of_spades",
                   "king_of_spades",
                   "queen_of_spades",
                   "jack_of_spades",
                   "10_of_spades",
                   "9_of_hearts",
                   "8_of_hearts",
                   "7_of_hearts",
                   "9_of_clubs",
                   "8_of_clubs"};
            table->player(p1).hand
                = {"9_of_spades",
                   "8_of_spades",
                   "7_of_spades",
                   "ace_of_hearts",
                   "king_of_hearts",
                   "queen_of_hearts",
                   "ace_of_clubs",
                   "king_of_clubs",
                   "queen_of_clubs",
                   "ace_of_diamonds"};
            table->player(p2).hand
                = {"jack_of_hearts",
                   "10_of_hearts",
                   "jack_of_clubs",
                   "10_of_clubs",
                   "7_of_clubs",
                   "king_of_diamonds",
                   "queen_of_diamonds",
                   "jack_of_diamonds",
                   "10_of_diamonds",
                   "9_of_diamonds"};
            table->talon.cards = {"7_of_diamonds", "8_of_diamonds"};
            co_return;
        }()));

        test.send(byId(fh), makeBidding(fh, PREF_SIX PREF_SPADE));
        test.send(byId(p1), makeBidding(p1, PREF_PASS));
        test.send(byId(p2), makeBidding(p2, PREF_PASS));
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        auto discard = makeFrom<DiscardTalon>(fh);
        discard.add_cards("7_of_diamonds");
        discard.add_cards("8_of_diamonds");
        discard.set_bid(PREF_SIX PREF_SPADE);
        test.send(byId(fh), discard);
        REQUIRE(table->stage == GameStage::PLAYING);

        const auto tricks = std::vector<std::array<CardName, 3>>{
            {"ace_of_spades", "7_of_spades", "jack_of_hearts"},
            {"king_of_spades", "8_of_spades", "10_of_hearts"},
            {"queen_of_spades", "9_of_spades", "7_of_clubs"},
            {"jack_of_spades", "ace_of_diamonds", "9_of_diamonds"},
            {"10_of_spades", "queen_of_clubs", "10_of_diamonds"},
            {"7_of_hearts", "ace_of_hearts", "10_of_clubs"},
            {"king_of_hearts", "jack_of_clubs", "8_of_hearts"},
            {"queen_of_hearts", "jack_of_diamonds", "9_of_hearts"},
            {"ace_of_clubs", "queen_of_diamonds", "8_of_clubs"},
            {"king_of_clubs", "king_of_diamonds", "9_of_clubs"},
        };
        for (const auto& trick : tricks) {
            for (const auto& card : trick) {
                const auto turn = PlayerId{table->whoseTurnId()};
                REQUIRE(turn != dealer);
                REQUIRE(table->player(turn).hand.contains(card));
                test.send(byId(turn), makePlayCard(turn, card));
            }
        }

        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        const auto& last = finished.back().last_deal_score_sheet();
        const auto& dealerSheet = last.at(dealer);
        REQUIRE(dealerSheet.dump().values_size() == 1);
        CHECK(dealerSheet.dump().values(0) == 0);
        REQUIRE(dealerSheet.pool().values_size() == 1);
        CHECK(dealerSheet.pool().values(0) == 0);
        REQUIRE(dealerSheet.whists().contains(fh));
        REQUIRE(dealerSheet.whists().at(fh).values_size() == 1);
        CHECK(dealerSheet.whists().at(fh).values(0) == 2);
        CHECK(last.at(p1).whists().at(fh).values(0) == 12);
        CHECK(last.at(p2).whists().at(fh).values(0) == 2);

        const auto& lastMmr = finished.back().last_deal_mmr();
        REQUIRE(lastMmr.size() == 4);
        CHECK(lastMmr.at(fh) == -31);
        CHECK(lastMmr.at(p1) == 17);
        CHECK(lastMmr.at(p2) == 7);
        CHECK(lastMmr.at(dealer) == 7);
        CHECK(lastMmr.at(fh) + lastMmr.at(p1) + lastMmr.at(p2) + lastMmr.at(dealer) == 0);

        test.run(test.server.shared.flush());
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        REQUIRE(game->deals_size() == 1);
        const auto& dealerPersisted = game->deals(0).scores().at(dealer);
        CHECK(dealerPersisted.dump() == 0);
        CHECK(dealerPersisted.pool() == 0);
        CHECK(dealerPersisted.whists() == 2);
        CHECK(dealerPersisted.mmr() == 7);
    }
}

TEST_CASE("both-whist penalty rules in live deals", "[lobby]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});

    const auto dir = fs::temp_directory_path() / fmt::format("pref-both-whist-rules-{}", ::getpid());
    fs::create_directories(dir);
    auto cleanup = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    test.server.shared.store.path = dir / "game.db";
    test.server.shared.saveDelay = 0ms;
    REQUIRE(storeGameData(test.server.shared.store.path, data));

    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.join(anna, boris);
    test.join(anna, clara);
    const auto table = test.tableOf("anna");
    test.readyCheck({&anna, &boris, &clara});

    auto byId = [&](const PlayerId& id) -> Client& {
        for (auto* c : {&anna, &boris, &clara}) {
            if (c->id == id) { return *c; }
        }
        FAIL("unknown player id " << id);
        return anna;
    };

    const auto order = table->tableOrder;
    REQUIRE(order.size() == 3);

    SECTION("six-trick both-whist 7-3-0 charges 2 dump to zero-trick defender")
    {
        const auto fh = table->forehandId;
        const auto fhIdx = static_cast<std::size_t>(rng::find(order, fh) - order.begin());
        const auto& p1 = order[(fhIdx + 1) % 3];
        const auto& p2 = order[(fhIdx + 2) % 3];

        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            table->player(fh).hand
                = {"ace_of_spades",
                   "king_of_spades",
                   "queen_of_spades",
                   "jack_of_spades",
                   "10_of_spades",
                   "ace_of_hearts",
                   "king_of_hearts",
                   "7_of_diamonds",
                   "8_of_diamonds",
                   "9_of_diamonds"};
            table->player(p1).hand
                = {"9_of_spades",
                   "8_of_spades",
                   "7_of_spades",
                   "queen_of_hearts",
                   "jack_of_hearts",
                   "ace_of_diamonds",
                   "king_of_diamonds",
                   "queen_of_diamonds",
                   "ace_of_clubs",
                   "king_of_clubs"};
            table->player(p2).hand
                = {"10_of_hearts",
                   "9_of_hearts",
                   "8_of_hearts",
                   "7_of_hearts",
                   "jack_of_diamonds",
                   "10_of_diamonds",
                   "queen_of_clubs",
                   "jack_of_clubs",
                   "10_of_clubs",
                   "9_of_clubs"};
            table->talon.cards = {"8_of_clubs", "7_of_clubs"};
            co_return;
        }()));

        test.send(byId(fh), makeBidding(fh, PREF_SIX PREF_SPADE));
        test.send(byId(p1), makeBidding(p1, PREF_PASS));
        test.send(byId(p2), makeBidding(p2, PREF_PASS));
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        auto discard = makeFrom<DiscardTalon>(fh);
        discard.add_cards("8_of_clubs");
        discard.add_cards("7_of_clubs");
        discard.set_bid(PREF_SIX PREF_SPADE);
        test.send(byId(fh), discard);
        REQUIRE(table->stage == GameStage::PLAYING);

        const auto tricks = std::vector<std::array<CardName, 3>>{
            {"ace_of_spades", "7_of_spades", "9_of_clubs"},
            {"king_of_spades", "8_of_spades", "10_of_clubs"},
            {"queen_of_spades", "9_of_spades", "jack_of_clubs"},
            {"jack_of_spades", "king_of_clubs", "queen_of_clubs"},
            {"10_of_spades", "ace_of_clubs", "7_of_hearts"},
            {"ace_of_hearts", "jack_of_hearts", "8_of_hearts"},
            {"king_of_hearts", "queen_of_hearts", "9_of_hearts"},
            {"7_of_diamonds", "ace_of_diamonds", "10_of_diamonds"},
            {"king_of_diamonds", "jack_of_diamonds", "8_of_diamonds"},
            {"queen_of_diamonds", "10_of_hearts", "9_of_diamonds"},
        };
        for (const auto& trick : tricks) {
            for (const auto& card : trick) {
                const auto turn = PlayerId{table->whoseTurnId()};
                REQUIRE(table->player(turn).hand.contains(card));
                test.send(byId(turn), makePlayCard(turn, card));
            }
        }

        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        const auto& last = finished.back().last_deal_score_sheet();
        CHECK(last.at(fh).pool().values(0) == 2);
        CHECK(last.at(fh).dump().values(0) == 0);
        CHECK(last.at(p1).dump().values(0) == 0);
        CHECK(last.at(p1).whists().at(fh).values(0) == 6);
        CHECK(last.at(p2).dump().values(0) == 2);
        CHECK_FALSE(last.at(p2).whists().contains(fh));

        const auto& lastMmr = finished.back().last_deal_mmr();
        CHECK(lastMmr.at(fh) == 15);
        CHECK(lastMmr.at(p1) == 6);
        CHECK(lastMmr.at(p2) == -21);

        test.run(test.server.shared.flush());
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        REQUIRE(game->deals_size() == 1);
        const auto& scores = game->deals(0).scores();
        CHECK(scores.at(fh).pool() == 2);
        CHECK(scores.at(fh).mmr() == 15);
        CHECK(scores.at(p1).dump() == 0);
        CHECK(scores.at(p1).whists() == 6);
        CHECK(scores.at(p1).mmr() == 6);
        CHECK(scores.at(p2).dump() == 2);
        CHECK(scores.at(p2).mmr() == -21);
    }

    SECTION("eight-trick both-whist 10-0-0 penalizes only second whister in clockwise order")
    {
        // Pick declarer so the clockwise first whister has a lexicographically larger ID than the second whister,
        // proving `updateScoreSheetForDeal` passes clockwise whister order rather than `std::map` key order.
        auto declIdx = 0uz;
        while (declIdx < 3 and order[(declIdx + 1) % 3] <= order[(declIdx + 2) % 3]) { ++declIdx; }
        REQUIRE(declIdx < 3);

        const auto& decl = order[declIdx];
        const auto& firstWhister = order[(declIdx + 1) % 3];
        const auto& secondWhister = order[(declIdx + 2) % 3];
        REQUIRE(firstWhister > secondWhister);

        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            table->player(decl).hand
                = {"ace_of_spades",
                   "king_of_spades",
                   "queen_of_spades",
                   "jack_of_spades",
                   "10_of_spades",
                   "9_of_spades",
                   "8_of_spades",
                   "7_of_spades",
                   "ace_of_hearts",
                   "ace_of_diamonds"};
            table->player(firstWhister).hand
                = {"king_of_hearts",
                   "queen_of_hearts",
                   "jack_of_hearts",
                   "10_of_hearts",
                   "9_of_hearts",
                   "8_of_hearts",
                   "king_of_diamonds",
                   "queen_of_diamonds",
                   "jack_of_diamonds",
                   "10_of_diamonds"};
            table->player(secondWhister).hand
                = {"7_of_hearts",
                   "9_of_diamonds",
                   "8_of_diamonds",
                   "ace_of_clubs",
                   "king_of_clubs",
                   "queen_of_clubs",
                   "jack_of_clubs",
                   "10_of_clubs",
                   "9_of_clubs",
                   "8_of_clubs"};
            table->talon.cards = {"7_of_diamonds", "7_of_clubs"};
            co_return;
        }()));

        for (auto step = 0; step < 3; ++step) {
            const auto turn = PlayerId{table->whoseTurnId()};
            test.send(
                byId(turn),
                makeBidding(turn, turn == decl ? std::string{PREF_EIGHT PREF_SPADE} : std::string{PREF_PASS}));
        }
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        auto discard = makeFrom<DiscardTalon>(decl);
        discard.add_cards("7_of_diamonds");
        discard.add_cards("7_of_clubs");
        discard.set_bid(PREF_EIGHT PREF_SPADE);
        test.send(byId(decl), discard);

        REQUIRE(table->stage == GameStage::WHISTING);
        REQUIRE(table->whoseTurnId() == firstWhister);
        auto w1 = makeFrom<Whisting>(firstWhister);
        w1.set_choice(PREF_WHIST);
        test.send(byId(firstWhister), w1);
        REQUIRE(table->whoseTurnId() == secondWhister);
        auto w2 = makeFrom<Whisting>(secondWhister);
        w2.set_choice(PREF_WHIST);
        test.send(byId(secondWhister), w2);
        REQUIRE(table->stage == GameStage::PLAYING);

        const auto cardForTrick = [&](const PlayerId& id, const int trickIdx) -> CardName {
            static const auto declCards = std::array<CardName, 10>{
                "ace_of_hearts",
                "ace_of_spades",
                "king_of_spades",
                "queen_of_spades",
                "jack_of_spades",
                "10_of_spades",
                "9_of_spades",
                "8_of_spades",
                "7_of_spades",
                "ace_of_diamonds"};
            static const auto w1Cards = std::array<CardName, 10>{
                "8_of_hearts",
                "king_of_hearts",
                "queen_of_hearts",
                "jack_of_hearts",
                "10_of_hearts",
                "9_of_hearts",
                "king_of_diamonds",
                "queen_of_diamonds",
                "jack_of_diamonds",
                "10_of_diamonds"};
            static const auto w2Cards = std::array<CardName, 10>{
                "7_of_hearts",
                "9_of_diamonds",
                "8_of_diamonds",
                "ace_of_clubs",
                "king_of_clubs",
                "queen_of_clubs",
                "jack_of_clubs",
                "10_of_clubs",
                "9_of_clubs",
                "8_of_clubs"};
            const auto i = static_cast<std::size_t>(trickIdx);
            if (id == decl) { return declCards[i]; }
            if (id == firstWhister) { return w1Cards[i]; }
            REQUIRE(id == secondWhister);
            return w2Cards[i];
        };

        for (auto trickIdx = 0; trickIdx < 10; ++trickIdx) {
            for (auto playIdx = 0; playIdx < 3; ++playIdx) {
                const auto turn = PlayerId{table->whoseTurnId()};
                const auto card = cardForTrick(turn, trickIdx);
                REQUIRE(table->player(turn).hand.contains(card));
                test.send(byId(turn), makePlayCard(turn, card));
            }
        }

        const auto finished = received<DealFinished>(anna);
        REQUIRE_FALSE(finished.empty());
        const auto& last = finished.back().last_deal_score_sheet();
        CHECK(last.at(decl).pool().values(0) == 6);
        CHECK(last.at(decl).dump().values(0) == 0);
        CHECK(last.at(firstWhister).dump().values(0) == 0);
        CHECK(last.at(secondWhister).dump().values(0) == 6);

        const auto& lastMmr = finished.back().last_deal_mmr();
        CHECK(lastMmr.at(decl) == 60);
        CHECK(lastMmr.at(firstWhister) == 0);
        CHECK(lastMmr.at(secondWhister) == -60);

        test.run(test.server.shared.flush());
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        REQUIRE(game->deals_size() == 1);
        const auto& scores = game->deals(0).scores();
        CHECK(scores.at(decl).pool() == 6);
        CHECK(scores.at(firstWhister).dump() == 0);
        CHECK(scores.at(firstWhister).mmr() == 0);
        CHECK(scores.at(secondWhister).dump() == 6);
        CHECK(scores.at(secondWhister).mmr() == -60);
    }
}

TEST_CASE("closed play rejects offers", "[lobby]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.join(anna, boris);
    test.join(anna, clara);
    const auto table = test.tableOf("anna");
    test.readyCheck({&anna, &boris, &clara});

    auto byId = [&](const PlayerId& id) -> Client& {
        for (auto* c : {&anna, &boris, &clara}) {
            if (c->id == id) { return *c; }
        }
        FAIL("unknown player id " << id);
        return anna;
    };

    const auto& order = table->tableOrder;
    REQUIRE(order.size() == 3);
    const auto fh = table->forehandId;
    const auto fhIdx = static_cast<std::size_t>(rng::find(order, fh) - order.begin());
    const auto p1 = order[(fhIdx + 1) % 3];
    const auto p2 = order[(fhIdx + 2) % 3];

    test.send(byId(fh), makeBidding(fh, "7♠"));
    test.send(byId(p1), makeBidding(p1, PREF_PASS));
    test.send(byId(p2), makeBidding(p2, PREF_PASS));
    auto it = table->player(fh).hand.begin();
    const auto c0 = *it++;
    const auto c1 = *it++;
    auto discard = makeFrom<DiscardTalon>(fh);
    discard.add_cards(c0);
    discard.add_cards(c1);
    discard.set_bid("7♠");
    test.send(byId(fh), discard);

    SECTION("single whister choosing closed")
    {
        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(byId(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_PASS);
        test.send(byId(p2), w2);
        auto htp = makeFrom<HowToPlay>(p1);
        htp.set_choice("Closed");
        test.send(byId(p1), htp);
    }

    SECTION("two whisters on a non-ten contract")
    {
        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(byId(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_WHIST);
        test.send(byId(p2), w2);
    }

    REQUIRE(table->stage == GameStage::PLAYING);

    const auto fhOffers = received<MakeOffer>(byId(fh)).size();
    const auto p1Offers = received<MakeOffer>(byId(p1)).size();
    const auto p2Offers = received<MakeOffer>(byId(p2)).size();
    const auto p1Cards = received<DealCards>(byId(p1)).size();
    const auto p2Cards = received<DealCards>(byId(p2)).size();

    auto declarerOffer = makeFrom<MakeOffer>(fh);
    declarerOffer.set_offer(Offer::OFFER_REQUESTED);
    declarerOffer.set_tricks(7);
    test.send(byId(fh), declarerOffer);
    CHECK(table->player(fh).offer == Offer::NO_OFFER);
    CHECK(received<MakeOffer>(byId(fh)).size() == fhOffers);
    CHECK(received<MakeOffer>(byId(p1)).size() == p1Offers);
    CHECK(received<MakeOffer>(byId(p2)).size() == p2Offers);
    CHECK(received<DealCards>(byId(p1)).size() == p1Cards);
    CHECK(received<DealCards>(byId(p2)).size() == p2Cards);

    auto whisterOffer = makeFrom<MakeOffer>(p1);
    whisterOffer.set_offer(Offer::OFFER_REQUESTED);
    whisterOffer.set_tricks(6);
    test.send(byId(p1), whisterOffer);
    CHECK(table->player(p1).offer == Offer::NO_OFFER);
    CHECK(received<MakeOffer>(byId(fh)).size() == fhOffers);
    CHECK(received<MakeOffer>(byId(p1)).size() == p1Offers);
    CHECK(received<MakeOffer>(byId(p2)).size() == p2Offers);
}

TEST_CASE("offers and counteroffers have their own turn clocks", "[lobby][offer][clock]")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    test.server.clockRules = TurnClockRules{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    auto& declarer = t.byId(t.fh);
    auto& whister = t.byId(t.p1);
    const auto lastClock = [&](Client& client) {
        TestServer::drain(client);
        const auto clocks = received<TurnClock>(client);
        REQUIRE_FALSE(clocks.empty());
        return clocks.back();
    };
    const auto elapse = [&](const std::chrono::seconds elapsed) {
        std::ignore = onStrand(table, [&] {
            table->turnClock.since -= elapsed;
            return true;
        });
    };
    const auto counter = [&](Client& client, const int tricks) {
        auto reply = makeFrom<MakeOffer>(client.id);
        reply.set_offer(Offer::OFFER_COUNTERED);
        reply.set_proposal_id(table->pendingOfferId);
        reply.set_tricks(tricks);
        test.send(client, reply);
    };

    // The proposal spends only the proposer's elapsed time; waiting for its answer never spends their bonus.
    elapse(61s);
    test.send(declarer, makeProposal(t.fh, 7));
    REQUIRE(lastClock(whister).player_id() == t.p1);
    REQUIRE(lastClock(whister).turn_left_ms() == 60000);
    REQUIRE(table->whoseTurnId() == t.fh);
    const auto declarerBonus = lastClock(whister).bonus_left_ms().at(t.fh);
    REQUIRE(declarerBonus <= 299000);
    REQUIRE(declarerBonus > 298000);

    SECTION("each counter gives the recipient the full turn without refilling bonus")
    {
        elapse(61s);
        counter(whister, 6);
        auto clock = lastClock(declarer);
        CHECK(clock.player_id() == t.fh);
        CHECK(clock.turn_left_ms() == 60000);
        CHECK(clock.bonus_left_ms().at(t.fh) == declarerBonus);
        CHECK(clock.bonus_left_ms().at(t.p1) <= 299000);
        const auto whisterBonus = clock.bonus_left_ms().at(t.p1);
        elapse(10s);
        counter(declarer, 5);
        clock = lastClock(whister);
        CHECK(clock.player_id() == t.p1);
        CHECK(clock.turn_left_ms() == 60000);
        CHECK(clock.bonus_left_ms().at(t.fh) == declarerBonus);
        CHECK(clock.bonus_left_ms().at(t.p1) == whisterBonus);
        CHECK(table->whoseTurnId() == t.fh);
    }

    SECTION("declining an initial or counteroffer starts a full card-play turn")
    {
        const auto countered = GENERATE(false, true);
        const auto block = GENERATE(false, true);
        if (countered) { counter(whister, 6); }
        elapse(10s);
        auto& responder = countered ? declarer : whister;
        auto decline = makeFrom<MakeOffer>(responder.id);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_proposal_id(table->pendingOfferId);
        decline.set_decline_for_deal(block);
        test.send(responder, decline);
        const auto clock = lastClock(declarer);
        CHECK(clock.player_id() == t.fh);
        CHECK(clock.turn_left_ms() == 60000);
        CHECK(clock.bonus_left_ms().at(t.fh) == declarerBonus);
        CHECK(table->pendingOfferId == 0);
        CHECK(table->whoseTurnId() == t.fh);
        CHECK((countered ? table->defenderOffersBlocked : table->declarerOffersBlocked) == block);
    }

    SECTION("invalid replies and repeated initial offers do not reset the clock")
    {
        elapse(10s);
        const auto serial = table->turnClock.serial;
        const auto since = table->turnClock.since;
        counter(whister, 7); // this count has already been proposed
        counter(t.byId(t.p2), 6); // passive defender is not a responder
        test.send(declarer, makeProposal(t.fh, 8));
        auto stale = makeFrom<MakeOffer>(t.p1);
        stale.set_offer(Offer::OFFER_COUNTERED);
        stale.set_tricks(6);
        stale.set_proposal_id(table->pendingOfferId + 1);
        test.send(whister, stale);
        CHECK(table->turnClock.serial == serial);
        CHECK(table->turnClock.since == since);
        CHECK(table->turnClock.playerId == t.p1);
        CHECK(lastClock(declarer).bonus_left_ms().at(t.fh) == declarerBonus);
    }

    SECTION("reconnecting retains the reply timer instead of starting it again")
    {
        elapse(10s);
        const auto serial = table->turnClock.serial;
        const auto since = table->turnClock.since;
        auto& back = test.auth(whister.name);
        const auto clock = lastClock(back);
        CHECK(clock.player_id() == t.p1);
        CHECK(clock.running());
        CHECK(clock.turn_left_ms() <= 50000);
        CHECK(clock.turn_left_ms() > 49000);
        CHECK(clock.bonus_left_ms().at(t.fh) == declarerBonus);
        CHECK(table->turnClock.serial == serial);
        CHECK(table->turnClock.since == since);
    }

    SECTION("a pause holds the reply timer and refuses counters without resetting it")
    {
        elapse(10s);
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(whister, pause);
        const auto clock = lastClock(whister);
        REQUIRE_FALSE(clock.running());
        REQUIRE(clock.player_id() == t.p1);
        const auto serial = table->turnClock.serial;
        counter(whister, 6);
        CHECK(table->turnClock.serial == serial);
        CHECK(table->turnClock.playerId == t.p1);
        CHECK(table->turnClock.turnLeft.count() == clock.turn_left_ms());
        pause.set_pause(false);
        pause.set_pause_id(table->pause.id);
        test.send(whister, pause);
        CHECK(lastClock(whister).running());
        CHECK(lastClock(whister).turn_left_ms() <= clock.turn_left_ms());
    }

    SECTION("the responder, not the waiting proposer, loses on time")
    {
        // Shorten only the next reply turn, after setup and the initial proposal have completed.
        std::ignore = onStrand(table, [&] {
            table->clockRules.turn = 100ms;
            table->turnClock.bonusLeft[t.fh] = 0ms;
            return true;
        });
        counter(whister, 6);
        REQUIRE(lastClock(declarer).player_id() == t.fh);
        stdx::sync_wait(test.server.turnClocks.on_empty());
        REQUIRE(table->stage == GameStage::UNKNOWN);
        TestServer::drain(whister);
        const auto lost = received<LostOnTime>(whister);
        REQUIRE(lost.size() == 1);
        CHECK(lost.back().player_id() == t.fh);
    }
}

TEST_CASE("each unanswered offer responder gets a turn clock", "[lobby][offer][clock]")
{
    const auto outOfOrder = GENERATE(false, true);
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    test.server.clockRules = TurnClockRules{};
    test.server.dealPause = 1s;
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startPlay(test, t, "10♠", PREF_WHIST, PREF_WHIST);
    test.send(t.byId(t.fh), makeProposal(t.fh, 7));
    const auto first = table->turnClock.playerId;
    REQUIRE((first == t.p1 or first == t.p2));
    const auto second = first == t.p1 ? t.p2 : t.p1;
    std::ignore = onStrand(table, [&] {
        table->turnClock.since -= 10s;
        return true;
    });
    const auto serial = table->turnClock.serial;
    const auto since = table->turnClock.since;
    auto accept = makeFrom<MakeOffer>(outOfOrder ? second : first);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    accept.set_proposal_id(table->pendingOfferId);
    test.send(t.byId(PlayerId{accept.player_id()}), accept);
    CHECK(table->turnClock.playerId == (outOfOrder ? first : second));
    if (outOfOrder) {
        CHECK(table->turnClock.serial == serial);
        CHECK(table->turnClock.since == since);
    } else {
        const auto clocks = received<TurnClock>(t.byId(t.fh));
        REQUIRE_FALSE(clocks.empty());
        CHECK(clocks.back().turn_left_ms() == 60000);
        CHECK(table->turnClock.serial != serial);
    }
    accept.set_player_id(outOfOrder ? first : second);
    test.send(t.byId(PlayerId{accept.player_id()}), accept);
    CHECK(table->turnClock.playerId.empty());
    CHECK_FALSE(table->turnClock.isRunning());
    const auto clocks = received<TurnClock>(t.byId(t.fh));
    REQUIRE_FALSE(clocks.empty());
    CHECK(clocks.back().player_id().empty());
    CHECK_FALSE(clocks.back().running());
}

TEST_CASE("a counteroffer clocks the previous requester before other responders", "[lobby][offer][clock]")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    test.server.clockRules = TurnClockRules{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startPlay(test, t, "10♠", PREF_WHIST, PREF_WHIST);
    const auto requester = table->tableOrder.back();
    giveTurn(test, *table, requester);
    test.send(t.byId(requester), makeProposal(requester, 7));
    const auto responder = table->turnClock.playerId;
    REQUIRE(responder != requester);
    auto counter = makeFrom<MakeOffer>(responder);
    counter.set_offer(Offer::OFFER_COUNTERED);
    counter.set_proposal_id(table->pendingOfferId);
    counter.set_tricks(6);
    test.send(t.byId(responder), counter);
    REQUIRE(table->turnClock.playerId == requester);
    const auto clocks = received<TurnClock>(t.byId(requester));
    REQUIRE_FALSE(clocks.empty());
    CHECK(clocks.back().turn_left_ms() == 60000);
    std::ignore = onStrand(table, [&] {
        table->turnClock.since -= 10s;
        return true;
    });
    const auto serial = table->turnClock.serial;
    const auto since = table->turnClock.since;
    const auto other
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != requester and id != responder; });
    // If both must answer, the other responder may accept first without disturbing the requester's fresh turn.
    auto accept = makeFrom<MakeOffer>(other);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    accept.set_proposal_id(table->pendingOfferId);
    test.send(t.byId(other), accept);
    CHECK(table->turnClock.serial == serial);
    CHECK(table->turnClock.since == since);
    CHECK(table->turnClock.playerId == requester);
}

TEST_CASE("offer replies do not enable disabled time control", "[lobby][offer][clock]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    startOpenWhist(test, t);
    test.send(t.byId(t.fh), makeProposal(t.fh, 7));
    auto counter = makeFrom<MakeOffer>(t.p1);
    counter.set_offer(Offer::OFFER_COUNTERED);
    counter.set_proposal_id(t.table->pendingOfferId);
    counter.set_tricks(6);
    test.send(t.byId(t.p1), counter);
    CHECK(t.table->turnClock.playerId.empty());
    CHECK(received<TurnClock>(t.byId(t.fh)).empty());
}

TEST_CASE("a proposal is made on the requester's own turn", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    REQUIRE(table->whoseTurnId() == t.fh);

    SECTION("out of turn it is refused to the sender only")
    {
        const auto refused = refusedOffers(t.byId(t.p1));
        const auto fhRefused = refusedOffers(t.byId(t.fh));
        const auto fhOffers = received<MakeOffer>(t.byId(t.fh)).size();
        const auto fhCards = received<DealCards>(t.byId(t.fh)).size();
        test.send(t.byId(t.p1), makeProposal(t.p1, 3));
        CHECK(table->player(t.p1).offer == Offer::NO_OFFER);
        CHECK_FALSE(table->player(t.p1).offeredThisTurn);
        CHECK(refusedOffers(t.byId(t.p1)) == refused + 1);
        CHECK(refusedOffers(t.byId(t.fh)) == fhRefused);
        CHECK(received<MakeOffer>(t.byId(t.fh)).size() == fhOffers);
        CHECK(received<DealCards>(t.byId(t.fh)).size() == fhCards);
        // the refusal is the state of a game that runs
        CHECK(received<GamePauseState>(t.byId(t.p1)).back().pause_id() == 0);

        // the declarer's turn is over once they have played; it isn't theirs again until the cards go round
        test.send(t.byId(t.fh), makePlayCard(t.fh, *table->player(t.fh).hand.begin()));
        const auto declarerRefused = refusedOffers(t.byId(t.fh));
        test.send(t.byId(t.fh), makeProposal(t.fh, 7));
        CHECK(table->player(t.fh).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(t.byId(t.fh)) == declarerRefused + 1);
        CHECK(table->stage == GameStage::PLAYING);
    }

    SECTION("the passive hand never proposes, its active whister does on its turn")
    {
        giveTurn(test, *table, t.p2);
        const auto refused = refusedOffers(t.byId(t.p2));
        test.send(t.byId(t.p2), makeProposal(t.p2, 3));
        CHECK(table->player(t.p2).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(t.byId(t.p2)) == refused + 1);

        test.send(t.byId(t.p1), makeProposal(t.p1, 3));
        CHECK(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        CHECK(table->player(t.p1).offeredThisTurn);
        CHECK(received<MakeOffer>(t.byId(t.fh)).back().player_id() == t.p1);
    }

    SECTION("a second proposal in the same turn is refused, the next turn's is not")
    {
        test.send(t.byId(t.fh), makePlayCard(t.fh, *table->player(t.fh).hand.begin()));
        REQUIRE(table->whoseTurnId() == t.p1);
        test.send(t.byId(t.p1), makeProposal(t.p1, 3));
        REQUIRE(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        auto decline = makeFrom<MakeOffer>(t.fh);
        decline.set_offer(Offer::OFFER_DECLINED);
        test.send(t.byId(t.fh), decline);
        CHECK(table->player(t.p1).offer == Offer::NO_OFFER);
        CHECK_FALSE(table->defenderOffersBlocked);

        const auto refused = refusedOffers(t.byId(t.p1));
        const auto fhOffers = received<MakeOffer>(t.byId(t.fh)).size();
        test.send(t.byId(t.p1), makeProposal(t.p1, 3));
        CHECK(table->player(t.p1).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(t.byId(t.p1)) == refused + 1);
        CHECK(received<MakeOffer>(t.byId(t.fh)).size() == fhOffers);

        // their next turn: a card was played meanwhile
        playLegalCard(test, t.byId(t.p1), *table, t.p1);
        CHECK_FALSE(table->player(t.p1).offeredThisTurn);
        giveTurn(test, *table, t.p1);
        test.send(t.byId(t.p1), makeProposal(t.p1, 3));
        CHECK(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        CHECK(refusedOffers(t.byId(t.p1)) == refused + 1);
    }

    SECTION("not after \"Don't ask again\"")
    {
        test.send(t.byId(t.fh), makeProposal(t.fh, 7));
        auto decline = makeFrom<MakeOffer>(t.p1);
        decline.set_offer(Offer::OFFER_DECLINED);
        decline.set_decline_for_deal(true);
        test.send(t.byId(t.p1), decline);
        REQUIRE(table->declarerOffersBlocked);
        test.send(t.byId(t.fh), makePlayCard(t.fh, *table->player(t.fh).hand.begin()));
        giveTurn(test, *table, t.fh);
        const auto refused = refusedOffers(t.byId(t.fh));
        test.send(t.byId(t.fh), makeProposal(t.fh, 7));
        CHECK(table->player(t.fh).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(t.byId(t.fh)) == refused + 1);
    }
}

TEST_CASE("a reconnecting player gets back whether they proposed in this turn", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    test.send(t.byId(t.fh), makeProposal(t.fh, 7));
    auto decline = makeFrom<MakeOffer>(t.p1);
    decline.set_offer(Offer::OFFER_DECLINED);
    test.send(t.byId(t.p1), decline);
    REQUIRE(table->player(t.fh).offer == Offer::NO_OFFER);

    {
        auto& back = test.auth(t.byId(t.fh).name);
        const auto states = received<GameState>(back);
        REQUIRE_FALSE(states.empty());
        CHECK(states.back().has_offered_this_turn());
        CHECK(states.back().offered_this_turn());
        // the proposal has shown the declarer's hand, which the client of a returning declarer has to know
        CHECK(states.back().has_hand_revealed());
        CHECK(states.back().hand_revealed());
        // the client knows, and so does the server
        const auto refused = refusedOffers(back);
        test.send(back, makeProposal(t.fh, 7));
        CHECK(table->player(t.fh).offer == Offer::NO_OFFER);
        CHECK(refusedOffers(back) == refused + 1);
    }
    {
        // the one who hasn't proposed is told so
        auto& back = test.auth(t.byId(t.p1).name);
        const auto states = received<GameState>(back);
        REQUIRE_FALSE(states.empty());
        CHECK(states.back().has_offered_this_turn());
        CHECK_FALSE(states.back().offered_this_turn());
        CHECK_FALSE(states.back().hand_revealed());
    }
    {
        // a card played ends the turn
        test.send(test.clientOf(t.fh), makePlayCard(t.fh, *table->player(t.fh).hand.begin()));
        auto& back = test.auth(t.byId(t.fh).name);
        const auto states = received<GameState>(back);
        REQUIRE_FALSE(states.empty());
        CHECK(states.back().has_offered_this_turn());
        CHECK_FALSE(states.back().offered_this_turn());
        // the hand that was shown stays shown for the deal
        CHECK(states.back().hand_revealed());
    }
}

TEST_CASE("a defender who reconnects gets the hands that were shown", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    test.send(t.byId(t.fh), makeProposal(t.fh, 7));
    auto decline = makeFrom<MakeOffer>(t.p1);
    decline.set_offer(Offer::OFFER_DECLINED);
    decline.set_decline_for_deal(true);
    test.send(t.byId(t.p1), decline);
    REQUIRE(table->declarerOffersBlocked);
    REQUIRE(table->player(t.fh).offer == Offer::NO_OFFER); // nothing is pending: only the shown hand is left to tell
    REQUIRE(table->player(t.fh).handRevealed);

    // the cards of the declarer, who played one meanwhile, as they are now
    test.send(t.byId(t.fh), makePlayCard(t.fh, *table->player(t.fh).hand.begin()));
    auto& back = test.auth(t.byId(t.p1).name);
    const auto shown = received<DealCards>(back);
    const auto hand = table->player(t.fh).hand;
    const auto found = rng::find_if(shown, [&](const DealCards& cards) {
        return cards.player_id() == t.fh
            and static_cast<std::size_t>(cards.cards_size()) == hand.size()
            and rng::all_of(hand, [&](const auto& card) { return rng::contains(cards.cards(), card); });
    });
    CHECK(found != shown.end());
    // with no proposal pending there is nothing to replay but the shown hand
    CHECK(received<MakeOffer>(back).empty());
    CHECK(
        rng::count_if(
            shown, [&](const DealCards& cards) { return cards.player_id() == t.fh and not cards.reconnect_snapshot(); })
        == 1);
}

TEST_CASE("a responder who reconnects gets the pending proposal and the answers so far", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;

    SECTION("one whister")
    {
        startOpenWhist(test, t);
        test.send(t.byId(t.fh), makeProposal(t.fh, 7));
        REQUIRE(table->player(t.fh).offer == Offer::OFFER_REQUESTED);

        auto& back = test.auth(t.byId(t.p1).name);
        const auto offers = received<MakeOffer>(back);
        REQUIRE(offers.size() == 1);
        CHECK(offers.back().player_id() == t.fh);
        CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
        CHECK(offers.back().tricks() == 7);
        // the declarer's hand, which the proposal shows, is among what the reconnection sends
        const auto hands = received<DealCards>(back);
        CHECK(rng::any_of(hands, [&](const DealCards& cards) {
            return cards.player_id() == t.fh
                and static_cast<std::size_t>(cards.cards_size()) == table->player(t.fh).hand.size();
        }));
        // and once: the shown hand and the pending proposal don't send it twice
        CHECK(
            rng::count_if(
                hands,
                [&](const DealCards& cards) { return cards.player_id() == t.fh and not cards.reconnect_snapshot(); })
            == 1);

        const auto deal = table->dealId;
        auto accept = makeFrom<MakeOffer>(t.p1);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(back, accept);
        CHECK(table->dealId == deal + 1);
    }

    SECTION("two whisters")
    {
        startPlay(test, t, "10♠", PREF_WHIST, PREF_WHIST);
        REQUIRE(table->stage == GameStage::PLAYING);
        giveTurn(test, *table, t.p1);
        test.send(t.byId(t.p1), makeProposal(t.p1, 5));
        REQUIRE(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        auto accept = makeFrom<MakeOffer>(t.p2);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(t.byId(t.p2), accept);
        REQUIRE(table->player(t.p2).offer == Offer::OFFER_ACCEPTED);

        {
            // who answered already gets their answer back with the request, the request first
            auto& back = test.auth(t.byId(t.p2).name);
            const auto offers = received<MakeOffer>(back);
            REQUIRE(offers.size() == 2);
            CHECK(offers[0].player_id() == t.p1);
            CHECK(offers[0].offer() == Offer::OFFER_REQUESTED);
            CHECK(offers[0].tricks() == 5);
            CHECK(offers[1].player_id() == t.p2);
            CHECK(offers[1].offer() == Offer::OFFER_ACCEPTED);
        }
        auto& declarer = test.auth(t.byId(t.fh).name);
        const auto offers = received<MakeOffer>(declarer);
        REQUIRE(offers.size() == 2);
        CHECK(offers[0].offer() == Offer::OFFER_REQUESTED);
        CHECK(offers[1].offer() == Offer::OFFER_ACCEPTED);

        const auto deal = table->dealId;
        auto last = makeFrom<MakeOffer>(t.fh);
        last.set_offer(Offer::OFFER_ACCEPTED);
        test.send(declarer, last);
        REQUIRE(table->dealId == deal + 1);
        // 5 for the declarer; the other 5 go 3 and 2 to the defenders in the order of the table, the same as in
        // practice
        const auto& order = table->tableOrder;
        const auto first = rng::find(order, t.p1) < rng::find(order, t.p2) ? t.p1 : t.p2;
        const auto second = first == t.p1 ? t.p2 : t.p1;
        const auto states = received<GameState>(test.clientOf(t.p1));
        REQUIRE_FALSE(states.empty());
        const auto taken = [&](const PlayerId& id) {
            const auto& entries = states.back().taken_tricks();
            const auto it = rng::find_if(entries, [&](const auto& entry) { return entry.player_id() == id; });
            REQUIRE(it != entries.end());
            return it->taken();
        };
        CHECK(taken(t.fh) == 5);
        CHECK(taken(first) == 3);
        CHECK(taken(second) == 2);
    }
}

TEST_CASE("a requester who reconnects with the proposal pending", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    test.send(t.byId(t.fh), makeProposal(t.fh, 7));
    REQUIRE(table->player(t.fh).offer == Offer::OFFER_REQUESTED);
    const auto whisterOffers = received<MakeOffer>(t.byId(t.p1)).size();

    auto& back = test.auth(t.byId(t.fh).name);
    // the client is told that it has proposed in this turn, that its hand is shown, and what is waiting for an answer
    const auto states = received<GameState>(back);
    REQUIRE_FALSE(states.empty());
    CHECK(states.back().offered_this_turn());
    CHECK(states.back().hand_revealed());
    const auto offers = received<MakeOffer>(back);
    REQUIRE(offers.size() == 1);
    CHECK(offers.back().player_id() == t.fh);
    CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
    CHECK(offers.back().tricks() == 7);

    // a second proposal is refused, and not told to the others
    const auto refused = refusedOffers(back);
    test.send(back, makeProposal(t.fh, 7));
    CHECK(refusedOffers(back) == refused + 1);
    CHECK(received<MakeOffer>(t.byId(t.p1)).size() == whisterOffers);
    CHECK(table->player(t.fh).offer == Offer::OFFER_REQUESTED);

    // the answer of the responder still settles the deal
    const auto deal = table->dealId;
    auto accept = makeFrom<MakeOffer>(t.p1);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    test.send(t.byId(t.p1), accept);
    REQUIRE(table->dealId == deal + 1);
    CHECK(takenIn(t.byId(t.p1), t.fh) == 7);
    CHECK(takenIn(t.byId(t.p1), t.p1) == 3);
    CHECK(takenIn(t.byId(t.p1), t.p2) == 0);
}

TEST_CASE("a proposal is answered only by those it asks, once", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    const auto answer = [&](const PlayerId& id, const Offer offer) {
        auto reply = makeFrom<MakeOffer>(id);
        reply.set_offer(offer);
        const auto before = refusedOffers(t.byId(id));
        test.send(t.byId(id), reply);
        return refusedOffers(t.byId(id)) == before + 1;
    };

    SECTION("the requester and the passive passer can't answer")
    {
        startOpenWhist(test, t);
        test.send(t.byId(t.fh), makeProposal(t.fh, 7));
        REQUIRE(table->player(t.fh).offer == Offer::OFFER_REQUESTED);
        const auto deal = table->dealId;
        CHECK(answer(t.fh, Offer::OFFER_ACCEPTED));
        CHECK(answer(t.p2, Offer::OFFER_ACCEPTED));
        CHECK(answer(t.p2, Offer::OFFER_DECLINED));
        CHECK(table->dealId == deal);
        CHECK(table->player(t.fh).offer == Offer::OFFER_REQUESTED);
        CHECK(table->player(t.p2).offer == Offer::NO_OFFER);
        CHECK(table->player(t.p1).offer == Offer::NO_OFFER);
        // the answer of the one who is asked ends the deal
        CHECK_FALSE(answer(t.p1, Offer::OFFER_ACCEPTED));
        CHECK(table->dealId == deal + 1);
        // an answer to nothing is refused
        CHECK(answer(t.p1, Offer::OFFER_ACCEPTED));
    }

    SECTION("two whisters: one answer counts once")
    {
        startPlay(test, t, "10♠", PREF_WHIST, PREF_WHIST);
        REQUIRE(table->stage == GameStage::PLAYING);
        giveTurn(test, *table, t.p1);
        test.send(t.byId(t.p1), makeProposal(t.p1, 5));
        REQUIRE(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        const auto deal = table->dealId;
        CHECK(answer(t.p1, Offer::OFFER_ACCEPTED));
        CHECK_FALSE(answer(t.fh, Offer::OFFER_ACCEPTED));
        CHECK(table->dealId == deal);
        // the same answer again is refused and doesn't stand for the other one's; nor can a decline take it back
        CHECK(answer(t.fh, Offer::OFFER_ACCEPTED));
        CHECK(answer(t.fh, Offer::OFFER_DECLINED));
        CHECK(table->player(t.fh).offer == Offer::OFFER_ACCEPTED);
        CHECK(table->player(t.p1).offer == Offer::OFFER_REQUESTED);
        CHECK(table->dealId == deal);
        CHECK_FALSE(answer(t.p2, Offer::OFFER_ACCEPTED));
        CHECK(table->dealId == deal + 1);
    }
}

TEST_CASE("counteroffers replace the pending proposal without waiting for a turn", "[lobby][offer][counteroffer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    startOpenWhist(test, t);
    REQUIRE(table->whoseTurnId() == t.fh);

    auto& declarer = t.byId(t.fh);
    auto& whister = t.byId(t.p1);
    auto& passer = t.byId(t.p2);
    test.send(declarer, makeProposal(t.fh, 7));
    const auto initial = lastOfferRequest(whister);
    REQUIRE(initial.proposal_id() != 0);
    CHECK(initial.offered_tricks_mask() == (1U << 7));

    const auto counter = [&](Client& client, const std::uint64_t proposalId, const int tricks) {
        auto reply = makeFrom<MakeOffer>(client.id);
        reply.set_offer(Offer::OFFER_COUNTERED);
        reply.set_proposal_id(proposalId);
        reply.set_tricks(tricks);
        test.send(client, reply);
    };
    const auto passerRefusals = refusedOffers(passer);
    counter(passer, initial.proposal_id(), 6);
    CHECK(refusedOffers(passer) == passerRefusals + 1);
    const auto whisterRefusals = refusedOffers(whister);
    counter(whister, initial.proposal_id(), 7);
    counter(whister, initial.proposal_id(), 11);
    CHECK(refusedOffers(whister) == whisterRefusals + 2);

    const auto declarerMessages = received<MakeOffer>(declarer).size();
    counter(whister, initial.proposal_id(), 6);
    const auto counters = received<MakeOffer>(declarer);
    REQUIRE(counters.size() == declarerMessages + 1);
    const auto replacement = counters.back();
    CHECK(replacement.offer() == Offer::OFFER_COUNTERED);
    CHECK(replacement.player_id() == t.p1);
    CHECK(replacement.tricks() == 6);
    CHECK(replacement.proposal_id() > initial.proposal_id());
    CHECK(replacement.offered_tricks_mask() == ((1U << 7) | (1U << 6)));
    CHECK(table->whoseTurnId() == t.fh);
    CHECK_FALSE(table->player(t.p1).offeredThisTurn);

    const auto declarerRefusals = refusedOffers(declarer);
    auto reply = makeFrom<MakeOffer>(t.fh);
    reply.set_offer(Offer::OFFER_ACCEPTED);
    reply.set_proposal_id(initial.proposal_id());
    test.send(declarer, reply);
    counter(declarer, replacement.proposal_id(), 7);
    CHECK(refusedOffers(declarer) == declarerRefusals + 2);

    SECTION("reconnect retains the new proposal, and accepting it settles that count")
    {
        auto& back = test.auth(declarer.name);
        const auto replay = received<MakeOffer>(back);
        REQUIRE(replay.size() == 1);
        CHECK(replay.back().reconnect_snapshot());
        CHECK(replay.back().offer() == Offer::OFFER_COUNTERED);
        CHECK(replay.back().proposal_id() == replacement.proposal_id());
        CHECK(replay.back().offered_tricks_mask() == replacement.offered_tricks_mask());
        const auto deal = table->dealId;
        reply.set_proposal_id(replacement.proposal_id());
        test.send(back, reply);
        CHECK(table->dealId == deal + 1);
        CHECK(takenIn(back, t.fh) == 6);
    }

    SECTION("plain decline lets the next turn start a fresh exchange")
    {
        reply.set_offer(Offer::OFFER_DECLINED);
        reply.set_proposal_id(replacement.proposal_id());
        test.send(declarer, reply);
        CHECK_FALSE(table->defenderOffersBlocked);
        playLegalCard(test, declarer, *table, t.fh);
        REQUIRE(table->whoseTurnId() == t.p1);
        test.send(whister, makeProposal(t.p1, 7));
        const auto next = lastOfferRequest(declarer);
        CHECK(next.player_id() == t.p1);
        CHECK(next.proposal_id() > replacement.proposal_id());
        CHECK(next.offered_tricks_mask() == (1U << 7));
    }
}

TEST_CASE("the declarer's counteroffer reveals their hand and needs fresh answers", "[lobby][offer][counteroffer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    startPlay(test, t, "10♠", PREF_WHIST, PREF_WHIST);
    const auto table = t.table;
    giveTurn(test, *table, t.p1);
    auto& declarer = t.byId(t.fh);
    auto& whister = t.byId(t.p1);
    auto& other = t.byId(t.p2);
    const auto handsBefore = received<DealCards>(whister).size();
    test.send(whister, makeProposal(t.p1, 7));
    const auto initial = lastOfferRequest(declarer);
    CHECK(received<DealCards>(whister).size() == handsBefore);

    auto accept = makeFrom<MakeOffer>(t.p2);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    accept.set_proposal_id(initial.proposal_id());
    test.send(other, accept);
    REQUIRE(table->player(t.p2).offer == Offer::OFFER_ACCEPTED);

    auto counter = makeFrom<MakeOffer>(t.fh);
    counter.set_offer(Offer::OFFER_COUNTERED);
    counter.set_proposal_id(initial.proposal_id());
    counter.set_tricks(8);
    test.send(declarer, counter);
    CHECK(table->player(t.p2).offer == Offer::NO_OFFER);
    const auto replacement = received<MakeOffer>(whister).back();
    REQUIRE(replacement.offer() == Offer::OFFER_COUNTERED);
    const auto hands = received<DealCards>(whister);
    REQUIRE(hands.size() == handsBefore + 1);
    CHECK(hands.back().player_id() == t.fh);
    CHECK(hands.back().cards_size() == 10);

    const auto cards = table->player(t.p1).hand.size();
    playLegalCard(test, whister, *table, t.p1);
    CHECK(table->player(t.p1).hand.size() == cards);

    const auto deal = table->dealId;
    auto whisterAccept = makeFrom<MakeOffer>(t.p1);
    whisterAccept.set_offer(Offer::OFFER_ACCEPTED);
    whisterAccept.set_proposal_id(replacement.proposal_id());
    test.send(whister, whisterAccept);
    CHECK(table->dealId == deal);
    accept.set_proposal_id(replacement.proposal_id());
    test.send(other, accept);
    CHECK(table->dealId == deal + 1);
    CHECK(takenIn(whister, t.fh) == 8);
}

TEST_CASE("a first-lead misere counteroffer opens both defenders' hands", "[lobby][offer][counteroffer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    startPlay(test, t, PREF_MISER, PREF_WHIST, PREF_WHIST);
    const auto table = t.table;
    REQUIRE(table->isDeclarerFirstMiserTurn);
    REQUIRE(table->whoseTurnId() == t.fh);
    auto& declarer = t.byId(t.fh);
    auto& whister = t.byId(t.p1);
    const auto handsBefore = received<DealCards>(declarer).size();
    test.send(declarer, makeProposal(t.fh, 0));
    const auto initial = lastOfferRequest(whister);
    REQUIRE(received<DealCards>(declarer).size() == handsBefore);

    auto reply = makeFrom<MakeOffer>(t.p1);
    reply.set_offer(Offer::OFFER_COUNTERED);
    reply.set_proposal_id(initial.proposal_id());
    reply.set_tricks(1);
    test.send(whister, reply);
    REQUIRE(received<MakeOffer>(declarer).back().offer() == Offer::OFFER_COUNTERED);
    const auto hands = received<DealCards>(declarer);
    const auto shown = [&](const PlayerId& id) {
        return rng::any_of(hands | rv::drop(handsBefore), [&](const DealCards& cards) {
            return cards.player_id() == id and cards.cards_size() == 10;
        });
    };
    CHECK(shown(t.p1));
    CHECK(shown(t.p2));
    CHECK(table->whoseTurnId() == t.fh);
}

TEST_CASE("an all-pass concession between friends", "[lobby][offer]")
{
    auto test = TestServer{};
    const auto t = seatThreeFriends(test);
    const auto table = t.table;
    test.send(t.byId(t.fh), makeBidding(t.fh, PREF_PASS));
    test.send(t.byId(t.p1), makeBidding(t.p1, PREF_PASS));
    test.send(t.byId(t.p2), makeBidding(t.p2, PREF_PASS));
    REQUIRE(table->passGame.now);
    REQUIRE(table->stage == GameStage::PLAYING);
    REQUIRE(table->whoseTurnId() == t.fh);
    const auto deal = table->dealId;

    // out of turn, or for tricks, it is refused
    const auto refused = refusedOffers(t.byId(t.p1));
    test.send(t.byId(t.p1), makeProposal(t.p1, 0));
    CHECK(refusedOffers(t.byId(t.p1)) == refused + 1);
    CHECK(table->dealId == deal);
    const auto fhRefused = refusedOffers(t.byId(t.fh));
    test.send(t.byId(t.fh), makeProposal(t.fh, 3));
    CHECK(refusedOffers(t.byId(t.fh)) == fhRefused + 1);
    CHECK(table->dealId == deal);

    // on their turn the player takes the rest, and the others are told of it before the deal ends
    const auto told = received<MakeOffer>(t.byId(t.p1)).size();
    test.send(t.byId(t.fh), makeProposal(t.fh, 0));
    CHECK(table->dealId == deal + 1);
    for (const auto& id : {t.p1, t.p2}) {
        const auto offers = received<MakeOffer>(t.byId(id));
        REQUIRE(offers.size() == (id == t.p1 ? told : 0) + 1);
        CHECK(offers.back().player_id() == t.fh);
        CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
        CHECK(offers.back().tricks() == 0);
    }
    CHECK(received<MakeOffer>(t.byId(t.fh)).empty());
    const auto states = received<GameState>(t.byId(t.p1));
    REQUIRE_FALSE(states.empty());
    const auto it
        = rng::find_if(states.back().taken_tricks(), [&](const auto& entry) { return entry.player_id() == t.fh; });
    REQUIRE(it != states.back().taken_tricks().end());
    CHECK(it->taken() == 10);
}

TEST_CASE("practice closed play and the first misère lead refuse proposals", "[practice][offer]")
{
    const auto withFriend = GENERATE(false, true);
    CAPTURE(withFriend);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    if (withFriend) {
        addUser(data, "boris");
        befriend(data, {"anna", "boris"});
    }
    auto& anna = test.auth("anna");
    auto* boris = static_cast<Client*>(nullptr);
    const auto table = test.tableOf("anna");
    if (withFriend) {
        boris = &test.auth("boris");
        test.join(anna, *boris);
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(*boris, makeReadyCheck(boris->id, ReadyCheckState::ACCEPTED));
    } else {
        test.send(anna, makeFrom<StartPractice>(anna.id));
    }
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    auto others = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { others.push_back(id); }
    }
    REQUIRE(others.size() == 2);
    // With a friend the one who whists is the friend, otherwise a bot
    const auto whisterId = withFriend ? boris->id : others[0];
    const auto passiveId
        = withFriend ? *rng::find_if(others, [&](const auto& id) { return id != boris->id; }) : others[1];
    const auto setUp = [&](const std::string_view bid, const std::string_view howToPlay, const bool firstMiserTurn) {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            table->stage = GameStage::PLAYING;
            table->tableOrder = {anna.id, whisterId, passiveId};
            table->forehandId = anna.id;
            table->whoseTurnPlayerId = anna.id;
            table->passGame.clear();
            table->trump = bid == PREF_MISER ? std::string{} : std::string{PREF_SPADES};
            table->trick.clear();
            table->trickHistory.clear();
            table->talon.clear();
            table->talon.discardedCards = {"7_of_diamonds", "8_of_diamonds"};
            table->isDeclarerFirstMiserTurn = firstMiserTurn;
            table->declarerOffersBlocked = table->defenderOffersBlocked = false;
            table->practiceOffer.reset();
            clearOfferedThisTurn(*table);
            table->practiceRevealedPlayer.clear();
            auto& declarer = table->player(anna.id);
            declarer.bid = std::string{bid};
            declarer.whistingChoice.clear();
            declarer.howToPlayChoice.clear();
            declarer.hand = {"ace_of_spades", "king_of_spades", "queen_of_spades"};
            declarer.tricksTaken = 0;
            auto& whister = table->player(whisterId);
            whister.bid = PREF_PASS;
            whister.whistingChoice = PREF_WHIST;
            whister.howToPlayChoice = std::string{howToPlay};
            whister.hand = {"7_of_hearts", "8_of_hearts", "9_of_hearts"};
            whister.tricksTaken = 0;
            auto& passive = table->player(passiveId);
            passive.bid = PREF_PASS;
            passive.whistingChoice = bid == PREF_MISER ? std::string{PREF_WHIST} : std::string{PREF_PASS};
            passive.howToPlayChoice.clear();
            passive.hand = {"7_of_clubs", "8_of_clubs", "9_of_clubs"};
            passive.tricksTaken = 0;
            co_return;
        }()));
    };
    const auto expectRefused = [&](Client& client, const PlayerId& id) {
        const auto deal = table->dealId;
        const auto offers = received<MakeOffer>(client).size();
        const auto refusals = refusedOffers(client);
        test.send(client, makeProposal(id, 0));
        test.run(test.server.deals.on_empty());
        CHECK(refusedOffers(client) == refusals + 1);
        CHECK(received<MakeOffer>(client).size() == offers);
        CHECK_FALSE(table->practiceOffer);
        CHECK(table->dealId == deal);
        CHECK(table->player(id).offer == Offer::NO_OFFER);
    };

    SECTION("a closed contract")
    {
        setUp(PREF_SEVEN PREF_SPADE, "Closed", false);
        expectRefused(anna, anna.id);
        if (withFriend) {
            giveTurn(test, *table, boris->id);
            expectRefused(*boris, boris->id);
        }
    }

    SECTION("the first lead of a misère, while a bot has to answer")
    {
        setUp(PREF_MISER, "", true);
        const auto declarerHand = table->player(anna.id).hand;
        expectRefused(anna, anna.id);
        CHECK(table->player(anna.id).hand == declarerHand);
        CHECK(table->practiceRevealedPlayer.empty());
    }
}

TEST_CASE("practice bot concedes an all-pass deal it surely takes", "[practice][offer]")
{
    const auto losingCard = GENERATE(false, true);
    CAPTURE(losingCard);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    const auto botId = bots[0];
    const auto otherId = bots[1];
    // Eight tricks are played, two of them with a talon card; two cards are left in each hand and the bot leads.
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->tableOrder = {anna.id, botId, otherId};
        table->forehandId = botId;
        table->whoseTurnPlayerId = botId;
        table->passGame.clear();
        table->passGame.update();
        table->trump.clear();
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->isDeclarerFirstMiserTurn = false;
        table->declarerOffersBlocked = table->defenderOffersBlocked = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();
        for (auto& player : table->players | rv::values) {
            player.bid = PREF_PASS;
            player.whistingChoice.clear();
            player.howToPlayChoice.clear();
        }
        table->player(botId).hand
            = losingCard ? Hand{"ace_of_spades", "7_of_hearts"} : Hand{"ace_of_spades", "ace_of_hearts"};
        table->player(anna.id).hand = {"king_of_spades", "king_of_hearts"};
        table->player(otherId).hand = {"queen_of_spades", "queen_of_hearts"};
        table->player(anna.id).tricksTaken = 3;
        table->player(botId).tricksTaken = 3;
        table->player(otherId).tricksTaken = 2;
        auto live = std::vector<CardName>{};
        for (const auto& player : table->players | rv::values) { rng::copy(player.hand, std::back_inserter(live)); }
        auto past = std::vector<CardName>{};
        for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS, PREF_SPADES}) {
            for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                if (auto card = fmt::format("{}_of_{}", rank, suit); not rng::contains(live, card)) {
                    past.push_back(std::move(card));
                }
            }
        }
        REQUIRE(std::size(past) == 26);
        auto next = 0uz;
        for (auto trick = 0uz; trick < 8; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) { entry.plays.push_back({table->tableOrder[seat], past[next++]}); }
            if (trick < 2) {
                entry.plays.push_back({{}, past[next]});
                table->talon.cards.push_back(past[next++]);
            }
            entry.winnerPlayerId = trick < 3 ? anna.id : trick < 6 ? botId : otherId;
        }
        table->talon.open = 2;
        co_return;
    }()));
    const auto deal = table->dealId;
    const auto played = received<PlayCard>(anna).size();
    const auto offers = received<MakeOffer>(anna).size();
    // resuming from a pause lets the bot, on turn, decide
    auto pause = GamePauseRequest{};
    pause.set_pause(true);
    test.send(anna, pause);
    pause.set_pause(false);
    pause.set_pause_id(table->pause.id);
    test.send(anna, pause);
    test.run(test.server.deals.on_empty());

    if (losingCard) {
        // a card of the bot's, 7♥, may lose to a higher heart that it can't see out of the others' hands
        CHECK(received<MakeOffer>(anna).size() == offers);
        // it leads, and the next hand follows
        CHECK(table->player(botId).hand.size() == 1);
        CHECK(received<PlayCard>(anna).size() > played);
        CHECK(table->dealId == deal);
        return;
    }
    CHECK(table->dealId == deal + 1);
    CHECK(received<PlayCard>(anna).size() == played);
    const auto offersNow = received<MakeOffer>(anna);
    REQUIRE(offersNow.size() == offers + 1);
    CHECK(offersNow.back().player_id() == botId);
    CHECK(offersNow.back().offer() == Offer::OFFER_REQUESTED);
    CHECK(offersNow.back().tricks() == 0);
    const auto states = received<GameState>(anna);
    REQUIRE_FALSE(states.empty());
    const auto taken
        = rng::find_if(states.back().taken_tricks(), [&](const auto& t) { return t.player_id() == botId; });
    REQUIRE(taken != states.back().taken_tricks().end());
    CHECK(taken->taken() == 5);
}

TEST_CASE("practice bot concedes an all-pass deal it must win with a trick under way", "[practice][offer]")
{
    const auto losingCard = GENERATE(false, true);
    CAPTURE(losingCard);
    auto test = TestServer{};
    test.server.dealPause = 10ms;
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    const auto table = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    auto bots = std::vector<PlayerId>{};
    for (const auto& id : table->tableOrder) {
        if (id != anna.id) { bots.push_back(id); }
    }
    REQUIRE(bots.size() == 2);
    const auto botId = bots[0];
    const auto otherId = bots[1];
    // Eight tricks are played, two of them with a talon card; two cards are left in each hand and anna leads, so that
    // the bot follows with a trick under way.
    test.run(stdx::starts_on(table->sch, [&]() -> task<> {
        table->stage = GameStage::PLAYING;
        table->tableOrder = {anna.id, botId, otherId};
        table->forehandId = botId;
        table->whoseTurnPlayerId = anna.id;
        table->passGame.clear();
        table->passGame.update();
        table->trump.clear();
        table->trick.clear();
        table->trickHistory.clear();
        table->talon.clear();
        table->isDeclarerFirstMiserTurn = false;
        table->declarerOffersBlocked = table->defenderOffersBlocked = false;
        table->practiceOffer.reset();
        clearOfferedThisTurn(*table);
        table->practiceRevealedPlayer.clear();
        for (auto& player : table->players | rv::values) {
            player.bid = PREF_PASS;
            player.whistingChoice.clear();
            player.howToPlayChoice.clear();
        }
        table->player(botId).hand
            = losingCard ? Hand{"ace_of_spades", "7_of_hearts"} : Hand{"ace_of_spades", "ace_of_hearts"};
        table->player(anna.id).hand = {"king_of_spades", "king_of_hearts"};
        table->player(otherId).hand = {"queen_of_spades", "queen_of_hearts"};
        table->player(anna.id).tricksTaken = 3;
        table->player(botId).tricksTaken = 3;
        table->player(otherId).tricksTaken = 2;
        auto live = std::vector<CardName>{};
        for (const auto& player : table->players | rv::values) { rng::copy(player.hand, std::back_inserter(live)); }
        auto past = std::vector<CardName>{};
        for (const auto* suit : {PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS, PREF_SPADES}) {
            for (const auto* rank : {"7", "8", "9", "10", "jack", "queen", "king", "ace"}) {
                if (auto card = fmt::format("{}_of_{}", rank, suit); not rng::contains(live, card)) {
                    past.push_back(std::move(card));
                }
            }
        }
        REQUIRE(std::size(past) == 26);
        auto next = 0uz;
        for (auto trick = 0uz; trick < 8; ++trick) {
            auto& entry = table->trickHistory.emplace_back();
            for (auto seat = 0uz; seat < 3; ++seat) { entry.plays.push_back({table->tableOrder[seat], past[next++]}); }
            if (trick < 2) {
                entry.plays.push_back({{}, past[next]});
                table->talon.cards.push_back(past[next++]);
            }
            entry.winnerPlayerId = trick < 3 ? anna.id : trick < 6 ? botId : otherId;
        }
        table->talon.open = 2;
        co_return;
    }()));
    const auto deal = table->dealId;
    const auto offers = received<MakeOffer>(anna).size();
    test.send(anna, makePlayCard(anna.id, "king_of_spades"));
    test.run(test.server.deals.on_empty());

    if (losingCard) {
        // 7♥ may lose to a higher heart that the bot can't see out of the others' hands: it follows, and offers nothing
        CHECK(received<MakeOffer>(anna).size() == offers);
        CHECK(rng::any_of(received<PlayCard>(anna), [&](const PlayCard& play) {
            return play.player_id() == botId and play.card() == "ace_of_spades";
        }));
        CHECK(table->dealId == deal);
        return;
    }
    // the ace of spades wins the trick over the king and the queen that may follow; the ace of hearts takes the next
    CHECK(table->dealId == deal + 1);
    const auto offersNow = received<MakeOffer>(anna);
    REQUIRE(offersNow.size() == offers + 1);
    CHECK(offersNow.back().player_id() == botId);
    CHECK(offersNow.back().offer() == Offer::OFFER_REQUESTED);
    CHECK(offersNow.back().tricks() == 0);
    CHECK(takenIn(anna, botId) == 5);
    // it concedes at once, with the trick under way: it doesn't play the ace of spades first and concede the last trick
    CHECK_FALSE(rng::any_of(received<PlayCard>(anna), [&](const PlayCard& play) { return play.player_id() == botId; }));
}

TEST_CASE("forehand can match the previous bid in practice", "[practice]")
{
    const auto withFriend = GENERATE(false, true);
    CAPTURE(withFriend);
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    if (withFriend) {
        addUser(data, "boris");
        befriend(data, {"anna", "boris"});
    }
    auto& anna = test.auth("anna");
    const auto humanId = anna.id;
    const auto table = test.tableOf("anna");
    auto* friendClient = static_cast<Client*>(nullptr);
    if (withFriend) {
        friendClient = &test.auth("boris");
        test.join(anna, *friendClient);
        test.send(anna, makeFrom<AddBot>(humanId));
        test.send(anna, makeReadyCheck(humanId, ReadyCheckState::REQUESTED));
        test.send(*friendClient, makeReadyCheck(friendClient->id, ReadyCheckState::ACCEPTED));
    } else {
        test.send(anna, makeFrom<StartPractice>(humanId));
    }
    test.run(test.server.deals.on_empty());
    REQUIRE(table->kind == PartyKind::PRACTICE);
    REQUIRE(table->tableOrder.size() == 3);
    const auto botIt = rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    REQUIRE(botIt != table->tableOrder.end());
    const auto botId = *botIt;
    const auto otherId
        = *rng::find_if(table->tableOrder, [&](const auto& id) { return id != humanId and id != botId; });
    if (withFriend) { REQUIRE(otherId == friendClient->id); }

    const auto prepareBidding = [&](const PlayerId& fh,
                                    const std::string& humanBid,
                                    const std::string& botBid,
                                    const std::string& otherBid,
                                    const int passRound = 0) {
        const auto fn = [&]() -> task<> {
            ++table->botTurnSerial;
            table->stage = GameStage::BIDDING;
            table->tableOrder = {humanId, botId, otherId};
            table->forehandId = fh;
            table->whoseTurnPlayerId = humanId;
            table->passGame.clear();
            table->passGame.round = passRound;
            table->trick.clear();
            table->trickHistory.clear();
            table->talon.clear();
            table->talon.cards = {"8_of_hearts", "king_of_diamonds"};
            table->practiceOffer.reset();

            auto& human = table->player(humanId);
            human.bid = humanBid;
            human.hand
                = {"ace_of_hearts",
                   "king_of_hearts",
                   "queen_of_hearts",
                   "jack_of_hearts",
                   "10_of_hearts",
                   "9_of_hearts",
                   "ace_of_spades",
                   "king_of_spades",
                   "ace_of_clubs",
                   "ace_of_diamonds"};
            auto& bot = table->player(botId);
            bot.bid = botBid;
            bot.hand
                = {"7_of_spades",
                   "8_of_spades",
                   "7_of_clubs",
                   "8_of_clubs",
                   "9_of_clubs",
                   "10_of_clubs",
                   "7_of_diamonds",
                   "8_of_diamonds",
                   "9_of_diamonds",
                   "7_of_hearts"};
            auto& other = table->player(otherId);
            other.bid = otherBid;
            other.hand
                = {"9_of_spades",
                   "10_of_spades",
                   "jack_of_spades",
                   "queen_of_spades",
                   "jack_of_clubs",
                   "queen_of_clubs",
                   "king_of_clubs",
                   "10_of_diamonds",
                   "jack_of_diamonds",
                   "queen_of_diamonds"};
            co_return;
        };
        test.run(stdx::starts_on(table->sch, fn()));
    };

    SECTION("forehand human matches bot's previous highest bid")
    {
        prepareBidding(humanId, PREF_SIX PREF_SPADE, PREF_SIX PREF_HEART, PREF_PASS);
        const auto pausesBefore = received<GamePauseState>(anna).size();
        test.send(anna, makeBidding(humanId, PREF_SIX PREF_HEART));
        test.run(test.server.deals.on_empty());

        const auto pauses = received<GamePauseState>(anna);
        CHECK(std::none_of(pauses.begin() + static_cast<std::ptrdiff_t>(pausesBefore), pauses.end(), [](const auto& p) {
            return p.blocked_method() == "Bidding";
        }));
        CHECK(table->player(humanId).bid == PREF_SIX PREF_HEART);
        CHECK(table->stage == GameStage::TALON_PICKING);
        CHECK(table->whoseTurnId() == humanId);
    }

    SECTION("non-forehand human cannot match an opponent's highest bid")
    {
        prepareBidding(botId, PREF_SIX PREF_SPADE, PREF_SIX PREF_HEART, PREF_PASS);
        const auto pausesBefore = received<GamePauseState>(anna).size();
        test.send(anna, makeBidding(humanId, PREF_SIX PREF_HEART));
        test.run(test.server.deals.on_empty());

        const auto pauses = received<GamePauseState>(anna);
        REQUIRE(pauses.size() > pausesBefore);
        CHECK(pauses.back().blocked_method() == "Bidding");
        CHECK(table->whoseTurnId() == humanId);
        CHECK(table->player(humanId).bid == PREF_SIX PREF_SPADE);
    }

    SECTION("forehand respects seven minimum bid after all-pass and can match seven")
    {
        prepareBidding(humanId, "", "", "", 1);
        const auto pausesBefore = received<GamePauseState>(anna).size();
        test.send(anna, makeBidding(humanId, PREF_SIX));
        test.run(test.server.deals.on_empty());
        const auto pauses = received<GamePauseState>(anna);
        REQUIRE(pauses.size() > pausesBefore);
        CHECK(pauses.back().blocked_method() == "Bidding");
        CHECK(table->whoseTurnId() == humanId);

        prepareBidding(humanId, PREF_SEVEN PREF_SPADE, PREF_SEVEN PREF_HEART, PREF_PASS, 1);
        const auto pausesAfter = received<GamePauseState>(anna).size();
        test.send(anna, makeBidding(humanId, PREF_SEVEN PREF_HEART));
        test.run(test.server.deals.on_empty());
        const auto newPauses = received<GamePauseState>(anna);
        CHECK(
            std::none_of(
                newPauses.begin() + static_cast<std::ptrdiff_t>(pausesAfter), newPauses.end(), [](const auto& p) {
                    return p.blocked_method() == "Bidding";
                }));
        CHECK(table->player(humanId).bid == PREF_SEVEN PREF_HEART);
        CHECK(table->stage == GameStage::TALON_PICKING);
    }
}

TEST_CASE("forehand can match the previous bid in a human party", "[lobby]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    addUser(data, "clara");
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.join(anna, boris);
    test.join(anna, clara);
    const auto table = test.tableOf("anna");
    test.readyCheck({&anna, &boris, &clara});

    auto byId = [&](const PlayerId& id) -> Client& {
        for (auto* c : {&anna, &boris, &clara}) {
            if (c->id == id) { return *c; }
        }
        FAIL("unknown player id " << id);
        return anna;
    };

    const auto& order = table->tableOrder;
    REQUIRE(order.size() == 3);
    const auto fh = table->forehandId;
    const auto fhIdx = static_cast<std::size_t>(rng::find(order, fh) - order.begin());
    const auto p1 = order[(fhIdx + 1) % 3];
    const auto p2 = order[(fhIdx + 2) % 3];

    test.send(byId(fh), makeBidding(fh, PREF_SIX PREF_SPADE));
    test.send(byId(p1), makeBidding(p1, PREF_SIX PREF_HEART));
    test.send(byId(p2), makeBidding(p2, PREF_PASS));
    test.send(byId(fh), makeBidding(fh, PREF_SIX PREF_HEART));
    test.send(byId(p1), makeBidding(p1, PREF_PASS));

    CHECK(table->stage == GameStage::TALON_PICKING);
    CHECK(table->whoseTurnId() == fh);
    CHECK(table->player(fh).bid == PREF_SIX PREF_HEART);
}

TEST_CASE("the server doesn't read the practice games of the database, and doesn't reuse their IDs", "[database]")
{
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-practice-load-{}", ::getpid());
    fs::create_directories(dir);
    auto _ = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};
    const auto path = dir / "game.db";
    auto data = GameData{};
    addUser(data, "anna");
    {
        auto game = makeUserGame(3, GameType::RANKED_GAME, 1000);
        game.set_mmr(20);
        addOrUpdateUserGame(data, idOf("anna"), game);
        game = makeUserGame(9, GameType::PRACTICE_GAME, 2000); // no deal: the ID is known to user_games only
        game.set_mmr(300);
        addOrUpdateUserGame(data, idOf("anna"), game);
    }
    REQUIRE(storeGameData(path, data, Games::None));
    // pref-cli and the tests read all of it
    const auto everything = loadGameData(path);
    REQUIRE(std::size(userByPlayerId(everything, idOf("anna"))->get().games()) == 2);
    auto store = GameStore{path};
    const auto& games = userByPlayerId(std::as_const(store), idOf("anna"))->get().games();
    REQUIRE(std::size(games) == 1);
    CHECK(games.Get(0).id() == 3);
    CHECK(store.currentSeasonMmr(idOf("anna")) == 20);
    CHECK(store.nextGameId() == 10);
}

TEST_CASE("declarer can go down three with or without discarded cards in a party", "[lobby]")
{
    const auto dir = fs::temp_directory_path() / fmt::format("pref-down-three-{}", ::getpid());
    fs::create_directories(dir);
    auto cleanup = ex::scope_guard{[&] noexcept {
        auto error = std::error_code{};
        fs::remove_all(dir, error);
    }};

    auto test = TestServer{};
    test.server.shared.store.path = dir / "game.db";
    test.server.shared.saveDelay = 0ms;
    auto& data = test.server.shared.store.data;
    for (const auto* name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    REQUIRE(storeGameData(test.server.shared.store.path, data));
    // the version that the recorded deals name, which `main` sets
    dealServerVersion = "test-version";
    auto restoreVersion = ex::scope_guard{[&] noexcept { dealServerVersion.clear(); }};

    const auto clients = test.party({"anna", "boris", "clara"});
    auto& anna = *clients.front();
    const auto table = test.tableOf("anna");
    REQUIRE(table != nullptr);
    test.readyCheck(clients);

    const auto checkDownThree = [&](const bool includeCards) {
        const auto declarer = PlayerId{table->whoseTurnId()};
        test.bid(*table, "6♣");
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        REQUIRE(table->whoseTurnId() == declarer);

        auto discard = makeFrom<DiscardTalon>(declarer);
        discard.set_bid(PREF_PASS);
        if (includeCards) {
            const auto& hand = table->player(declarer).hand;
            REQUIRE(hand.size() == 12U);
            discard.add_cards(*hand.begin());
            discard.add_cards(*std::next(hand.begin()));
        }
        const auto finishedBefore = received<DealFinished>(anna).size();
        test.send(test.clientOf(declarer), discard);

        for (const auto* client : clients) {
            const auto finished = received<DealFinished>(*client);
            REQUIRE(finished.size() == finishedBefore + 1);
            CHECK(finished.back().down_three_player_id() == declarer);
        }
        const auto finished = received<DealFinished>(anna);
        const auto& last = finished.back().last_deal_score_sheet();
        REQUIRE(last.size() == 3);
        for (const auto& [id, sheet] : last) {
            REQUIRE(sheet.dump().values_size() == 1);
            REQUIRE(sheet.pool().values_size() == 1);
            CHECK(sheet.pool().values(0) == 0);
            CHECK(sheet.whists().empty());
            CHECK(sheet.dump().values(0) == (id == declarer ? 6 : 0));
        }

        test.run(test.server.shared.flush());
        const auto game = loadGame(test.server.shared.store.path, table->gameId);
        REQUIRE(game);
        REQUIRE(game->deals_size() == 1);
        const auto& deal = game->deals(0);
        CHECK(deal.discarded_cards().empty());
        CHECK(deal.contract() == "6♣");
        CHECK(deal.declarer_id() == declarer);
        CHECK(deal.tricks().at(declarer) == 3);
        CHECK(deal.end() == DealEnd::DEAL_END_DOWN_THREE);
        CHECK(deal.server_version() == "test-version");
        CHECK(deal.forehand_id() == declarer);
        CHECK(deal.table_order_size() == 3);
        REQUIRE(deal.bids_size() == 3);
        CHECK(deal.bids(0).player_id() == declarer);
        CHECK(deal.bids(0).choice() == "6♣");
        CHECK(deal.bids(1).choice() == PREF_PASS);
        CHECK(deal.bids(2).choice() == PREF_PASS);
        CHECK(deal.whisting().empty());
        CHECK(deal.how_to_play().empty());
        CHECK(deal.offer_player_id().empty());
        CHECK(table->dealId == 2);
        CHECK(table->stage == GameStage::BIDDING);
    };

    SECTION("without discarded cards")
    { checkDownThree(false); }

    SECTION("with two discarded cards")
    { checkDownThree(true); }

    SECTION("normal deal leaves down_three_player_id empty")
    {
        const auto declarer = PlayerId{table->whoseTurnId()};
        test.bid(*table, "6♣");
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        REQUIRE(table->stage == GameStage::TALON_PICKING);

        auto discard = makeFrom<DiscardTalon>(declarer);
        discard.set_bid("6♣");
        const auto& hand = table->player(declarer).hand;
        discard.add_cards(*hand.begin());
        discard.add_cards(*std::next(hand.begin()));
        test.send(test.clientOf(declarer), discard);
        for (auto i = 0; i < 2; ++i) {
            REQUIRE(table->stage == GameStage::WHISTING);
            const auto id = PlayerId{table->whoseTurnId()};
            auto whist = makeFrom<Whisting>(id);
            whist.set_choice(PREF_PASS);
            test.send(test.clientOf(id), whist);
        }
        for (const auto* client : clients) {
            const auto finished = received<DealFinished>(*client);
            REQUIRE(finished.size() == 1U);
            CHECK(finished.back().down_three_player_id().empty());
        }
        CHECK(table->dealId == 2);
    }

    SECTION("invalid down-three requests are ignored")
    {
        const auto sendDownThree = [&](const PlayerId& declarer) {
            auto discard = makeFrom<DiscardTalon>(declarer);
            discard.set_bid(PREF_PASS);
            const auto finishedBefore = received<DealFinished>(anna).size();
            test.send(test.clientOf(declarer), discard);
            CHECK(received<DealFinished>(anna).size() == finishedBefore);
            CHECK(table->dealId == 1);
        };

        SECTION("on miser")
        {
            const auto declarer = PlayerId{table->whoseTurnId()};
            test.bid(*table, PREF_MISER);
            test.bid(*table, PREF_PASS);
            test.bid(*table, PREF_PASS);
            REQUIRE(table->stage == GameStage::TALON_PICKING);
            sendDownThree(declarer);
            CHECK(table->stage == GameStage::TALON_PICKING);
        }

        SECTION("without talon")
        {
            const auto declarer = PlayerId{table->whoseTurnId()};
            test.bid(*table, PREF_NINE_WT);
            test.bid(*table, PREF_PASS);
            test.bid(*table, PREF_PASS);
            REQUIRE(table->stage == GameStage::WITHOUT_TALON);
            sendDownThree(declarer);
            CHECK(table->stage == GameStage::WITHOUT_TALON);
        }

        SECTION("after declaring a contract")
        {
            const auto declarer = PlayerId{table->whoseTurnId()};
            test.bid(*table, "6♣");
            test.bid(*table, PREF_PASS);
            test.bid(*table, PREF_PASS);
            REQUIRE(table->stage == GameStage::TALON_PICKING);
            auto discard = makeFrom<DiscardTalon>(declarer);
            discard.set_bid("6♣");
            const auto& hand = table->player(declarer).hand;
            discard.add_cards(*hand.begin());
            discard.add_cards(*std::next(hand.begin()));
            test.send(test.clientOf(declarer), discard);
            REQUIRE(table->stage == GameStage::WHISTING);
            sendDownThree(declarer);
            CHECK(table->stage == GameStage::WHISTING);
        }
    }
}

TEST_CASE("practice player can go down three after requesting discard odds", "[practice][odds]")
{
    auto test = TestServer{};
    test.server.botSamples = 8;
    addUser(test.server.shared.store.data, "anna");
    subscribe(test.server.shared.store.data, {"anna"});
    auto& anna = test.auth("anna");
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    test.send(anna, makeFrom<StartPractice>(anna.id));
    settle();
    const auto table = test.tableOf("anna");
    REQUIRE(table != nullptr);
    REQUIRE(table->isDecisionOddsActive());
    takeTalonInPractice(test, anna, *table);

    const auto dealBefore = table->dealId;
    const auto hand = std::vector<CardName>(table->player(anna.id).hand.begin(), table->player(anna.id).hand.end());
    REQUIRE(hand.size() == 12U);

    auto downThree = makeFrom<DiscardTalon>(anna.id);
    downThree.set_bid(PREF_PASS);

    SECTION("after receiving discard odds")
    {
        test.send(anna, requestDecisionOdds({hand[0], hand[1]}));
        settle();
        const auto allOdds = received<DecisionOdds>(anna);
        REQUIRE_FALSE(allOdds.empty());
        CHECK(allOdds.back().stage() == GameStage::TALON_PICKING);
        CHECK(allOdds.back().discard_cards_size() == 2);

        const auto finishedBefore = received<DealFinished>(anna).size();
        test.send(anna, downThree);
        settle();

        const auto finished = received<DealFinished>(anna);
        REQUIRE(finished.size() == finishedBefore + 1);
        CHECK(finished.back().down_three_player_id() == anna.id);
        const auto& last = finished.back().last_deal_score_sheet();
        REQUIRE(last.contains(anna.id));
        REQUIRE(last.at(anna.id).dump().values_size() == 1);
        CHECK(last.at(anna.id).dump().values(0) == 30);
        CHECK(table->dealId == dealBefore + 1);
        CHECK(table->stage == GameStage::BIDDING);
    }

    SECTION("with pending discard odds and deal pause")
    {
        table->dealPause = 200ms;
        table->oddsSpacing = 2500ms;
        test.send(anna, requestDecisionOdds({hand[0], hand[1]}));
        settle();
        REQUIRE(table->oddsNotBefore > std::chrono::steady_clock::now());

        const auto oddsBefore = received<DecisionOdds>(anna).size();
        const auto finishedBefore = received<DealFinished>(anna).size();
        test.send(anna, requestDecisionOdds({hand[0], hand[2]}));
        test.send(anna, downThree);

        REQUIRE(received<DealFinished>(anna).size() == finishedBefore + 1);
        REQUIRE(table->betweenDeals);
        const auto jobsDuringPause = table->oddsJobs;
        test.send(anna, requestDecisionOdds({hand[1], hand[2]}));
        CHECK(table->oddsJobs == jobsDuringPause);

        settle();
        const auto allOdds = received<DecisionOdds>(anna);
        for (auto i = oddsBefore; i < allOdds.size(); ++i) { CHECK(allOdds[i].stage() != GameStage::TALON_PICKING); }
        CHECK(table->dealId == dealBefore + 1);
        CHECK_FALSE(table->isOddsRunning);
    }
}

TEST_CASE("deal-ending notices reach all other seated players including sitting-out dealer", "[lobby][offer]")
{
    auto setupFour = [](TestServer& test) {
        auto& data = test.server.shared.store.data;
        for (const auto* name : {"anna", "boris", "clara", "dima"}) { addUser(data, name); }
        befriend(data, {"anna", "boris", "clara", "dima"});
        auto clients = test.party({"anna", "boris", "clara", "dima"});
        const auto table = test.tableOf("anna");
        REQUIRE(table != nullptr);
        test.readyCheck(clients);
        const auto& order = table->tableOrder;
        REQUIRE(order.size() == 4U);
        return std::tuple{std::move(clients), table, order[0], order[1], order[2], order[3]};
    };

    const auto findPos = [](const Client& client, const std::size_t from, const std::string_view method) {
        for (auto i = from; i < client.inbox.size(); ++i) {
            if (client.inbox[i].method() == method) { return std::optional{i}; }
        }
        return std::optional<std::size_t>{};
    };

    SECTION("four-player party down three reaches all four seats")
    {
        auto test = TestServer{};
        const auto [clients, table, fh, p1, p2, dealer] = setupFour(test);
        test.bid(*table, "6♣");
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        REQUIRE(table->whoseTurnId() == fh);

        auto discard = makeFrom<DiscardTalon>(fh);
        discard.set_bid(PREF_PASS);
        test.send(test.clientOf(fh), discard);

        for (const auto* client : clients) {
            const auto finished = received<DealFinished>(*client);
            REQUIRE(finished.size() == 1U);
            CHECK(finished.back().down_three_player_id() == fh);
        }
    }

    SECTION("all-pass concession delivers MakeOffer before GameState and DealFinished to all other seats")
    {
        auto test = TestServer{};
        const auto [clients, table, fh, p1, p2, dealer] = setupFour(test);
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        REQUIRE(table->passGame.now);
        REQUIRE(table->stage == GameStage::PLAYING);

        auto inboxBefore = std::map<PlayerId, std::size_t>{};
        for (const auto* client : clients) { inboxBefore[client->id] = client->inbox.size(); }

        test.send(test.clientOf(fh), makeProposal(fh, 0));

        for (const auto& id : {p1, p2, dealer}) {
            const auto& client = test.clientOf(id);
            const auto from = inboxBefore.at(id);
            const auto makeOfferPos = findPos(client, from, "MakeOffer");
            const auto gameStatePos = findPos(client, from, "GameState");
            const auto finishedPos = findPos(client, from, "DealFinished");
            REQUIRE(makeOfferPos);
            REQUIRE(gameStatePos);
            REQUIRE(finishedPos);
            CHECK(*makeOfferPos < *gameStatePos);
            CHECK(*gameStatePos < *finishedPos);

            const auto offers = received<MakeOffer>(client);
            REQUIRE_FALSE(offers.empty());
            CHECK(offers.back().player_id() == fh);
            CHECK(offers.back().offer() == Offer::OFFER_REQUESTED);
            const auto finished = received<DealFinished>(client);
            REQUIRE_FALSE(finished.empty());
            CHECK(finished.back().down_three_player_id().empty());
        }
        CHECK(received<MakeOffer>(test.clientOf(fh)).empty());
    }

    SECTION("open-game offer acceptance delivers MakeOffer before GameState and DealFinished")
    {
        auto test = TestServer{};
        const auto [clients, table, fh, p1, p2, dealer] = setupFour(test);
        test.bid(*table, "7♠");
        test.bid(*table, PREF_PASS);
        test.bid(*table, PREF_PASS);
        auto discard = makeFrom<DiscardTalon>(fh);
        const auto& hand = table->player(fh).hand;
        discard.add_cards(*hand.begin());
        discard.add_cards(*std::next(hand.begin()));
        discard.set_bid("7♠");
        test.send(test.clientOf(fh), discard);

        auto w1 = makeFrom<Whisting>(p1);
        w1.set_choice(PREF_WHIST);
        test.send(test.clientOf(p1), w1);
        auto w2 = makeFrom<Whisting>(p2);
        w2.set_choice(PREF_PASS);
        test.send(test.clientOf(p2), w2);
        auto htp = makeFrom<HowToPlay>(p1);
        htp.set_choice(PREF_OPENLY);
        test.send(test.clientOf(p1), htp);
        REQUIRE(table->stage == GameStage::PLAYING);

        test.send(test.clientOf(fh), makeProposal(fh, 7));

        auto inboxBefore = std::map<PlayerId, std::size_t>{};
        for (const auto* client : clients) { inboxBefore[client->id] = client->inbox.size(); }

        auto accept = makeFrom<MakeOffer>(p1);
        accept.set_offer(Offer::OFFER_ACCEPTED);
        test.send(test.clientOf(p1), accept);

        for (const auto& id : {fh, p2, dealer}) {
            const auto& client = test.clientOf(id);
            const auto from = inboxBefore.at(id);
            const auto makeOfferPos = findPos(client, from, "MakeOffer");
            const auto gameStatePos = findPos(client, from, "GameState");
            const auto finishedPos = findPos(client, from, "DealFinished");
            REQUIRE(makeOfferPos);
            REQUIRE(gameStatePos);
            REQUIRE(finishedPos);
            CHECK(*makeOfferPos < *gameStatePos);
            CHECK(*gameStatePos < *finishedPos);

            const auto offers = received<MakeOffer>(client);
            REQUIRE_FALSE(offers.empty());
            CHECK(offers.back().player_id() == p1);
            CHECK(offers.back().offer() == Offer::OFFER_ACCEPTED);
            const auto finished = received<DealFinished>(client);
            REQUIRE_FALSE(finished.empty());
            CHECK(finished.back().down_three_player_id().empty());
        }
    }
}

TEST_CASE("practice pause limits", "[practice]")
{
    auto test = TestServer{};
    const auto guard = shutdownAtExit(test);
    auto& data = test.server.shared.store.data;
    addUser(data, "anna");
    addUser(data, "boris");
    befriend(data, {"anna", "boris"});

    const auto pauseAndResume = [&](Client& client) {
        auto req = GamePauseRequest{};
        req.set_pause(true);
        test.send(client, req);
        const auto paused = received<GamePauseState>(client);
        REQUIRE_FALSE(std::empty(paused));
        const auto pauseId = paused.back().pause_id();
        REQUIRE(pauseId != 0);

        req.set_pause(false);
        req.set_pause_id(pauseId);
        test.send(client, req);
        test.run(test.server.deals.on_empty());
        return paused.back().pauses_left();
    };

    SECTION("a solo player practicing with two bots has unlimited pauses")
    {
        auto& anna = test.auth("anna");
        test.send(anna, makeFrom<StartPractice>(anna.id));
        test.run(test.server.deals.on_empty());
        const auto table = test.tableOf("anna");
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE(table->hasUnlimitedPauses());

        for (auto i = 0; i < 5; ++i) { CHECK(pauseAndResume(anna) == test.server.pauseRules.pausesPerGame); }
    }

    SECTION("a practice party with two humans and one bot keeps the pause limit")
    {
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        test.join(anna, boris);
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.run(test.server.deals.on_empty());
        const auto table = test.tableOf("anna");
        REQUIRE(table->phase() == TablePhase::Game);
        REQUIRE_FALSE(table->hasUnlimitedPauses());

        for (auto i = 0; i < 3; ++i) { CHECK(pauseAndResume(anna) == static_cast<std::uint32_t>(2 - i)); }

        auto req = GamePauseRequest{};
        req.set_pause(true);
        test.send(anna, req);
        const auto states = received<GamePauseState>(anna);
        REQUIRE_FALSE(std::empty(states));
        CHECK(states.back().pause_id() == 0);
        CHECK(states.back().pauses_left() == 0);
        CHECK_FALSE(table->isPaused());
    }
}

namespace {

// What the viewer has got of the watched table, unwrapped: `received` reads it as the inbox of a client. The first
// `from` updates are left out.
[[nodiscard]] auto watchedBy(const Client& viewer, const TableId tableId, const std::size_t from = 0) -> Client
{
    auto result = Client{};
    const auto updates = received<SpectatorUpdate>(viewer);
    for (const auto& update : updates | rv::drop(static_cast<std::ptrdiff_t>(from))) {
        REQUIRE(update.table_id() == tableId);
        result.inbox.push_back(update.message());
    }
    return result;
}

auto spectate(TestServer& test, Client& viewer, const Client& player, const TableId tableId) -> void
{
    auto request = SpectateRequest{};
    request.set_friend_id(player.id);
    request.set_table_id(tableId);
    test.send(viewer, request);
}

auto requireRefused(TestServer& test, Client& viewer, Client& player, const TableId tableId) -> void
{
    const auto states = std::size(received<SpectateState>(viewer));
    const auto updates = std::size(received<SpectatorUpdate>(viewer));
    const auto rosters = std::size(received<SpectatorList>(player));
    spectate(test, viewer, player, tableId);
    const auto after = received<SpectateState>(viewer);
    REQUIRE(std::size(after) == states + 1);
    CHECK_FALSE(after.back().error().empty());
    CHECK(after.back().table_id() == 0);
    CHECK(std::size(received<SpectatorUpdate>(viewer)) == updates);
    CHECK(std::size(received<SpectatorList>(player)) == rosters);
}

[[nodiscard]] auto canSpectate(TestServer& test, Client& viewer, const Client& player) -> bool
{
    test.send(viewer, makeFrom<FriendsRequest>(viewer.id));
    const auto snapshots = received<Friends>(viewer);
    REQUIRE_FALSE(snapshots.empty());
    const auto& friends = snapshots.back().friends();
    const auto it = rng::find(friends, player.id, &Friend::player_id);
    REQUIRE(it != friends.end());
    return it->can_spectate();
}

// Anna plays a practice game against two bots. Boris and clara are anna's friends, dmitri is a friend of clara only.
struct PracticeAudience {
    Client* anna{};
    Client* boris{};
    Client* clara{};
    Client* dmitri{};
    TablePtr practice;
};

[[nodiscard]] auto startWatchedPractice(TestServer& test, const bool annaSupportsSpectators = true) -> PracticeAudience
{
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara", "dmitri"}) { addUser(data, name); }
    befriend(data, {"anna", "boris", "clara"});
    befriend(data, {"clara", "dmitri"});
    auto& anna = test.auth("anna", annaSupportsSpectators);
    auto& boris = test.auth("boris", true);
    auto& clara = test.auth("clara", true);
    auto& dmitri = test.auth("dmitri", true);
    const auto practice = test.tableOf("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    REQUIRE(practice->phase() == TablePhase::Game);
    REQUIRE(practice->stage == GameStage::BIDDING);
    REQUIRE(practice->whoseTurnId() == anna.id);
    return {&anna, &boris, &clara, &dmitri, practice};
}

} // namespace

TEST_CASE("a friend watches a practice game", "[practice][spectators]")
{
    auto test = TestServer{};
    const auto shutdown = shutdownAtExit(test);
    const auto audience = startWatchedPractice(test);
    auto& anna = *audience.anna;
    auto& clara = *audience.clara;
    const auto practice = audience.practice;
    const auto tableId = practice->id;
    const auto clarasTable = test.tableOf("clara");
    const auto annaDeals = received<DealCards>(anna);
    const auto annaDeal = rng::find(annaDeals, anna.id, &DealCards::player_id);
    REQUIRE(annaDeal != std::end(annaDeals));
    REQUIRE_FALSE(annaDeal->cards().empty());
    CHECK(canSpectate(test, clara, anna));
    const auto claraStates = std::size(received<PartyState>(clara));
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    spectate(test, clara, anna, tableId);
    settle();

    const auto states = received<SpectateState>(clara);
    REQUIRE(std::size(states) == 1);
    REQUIRE(states.front().error().empty());
    REQUIRE(states.front().table_id() == tableId);
    REQUIRE(states.front().friend_id() == anna.id);
    // the state comes first: the client knows what the updates are of
    const auto firstOf = [&](const std::string_view method) {
        return rng::find(clara.inbox, method, [](const Message& msg) { return std::string_view{msg.method()}; })
            - std::begin(clara.inbox);
    };
    CHECK(firstOf(methodName<SpectateState>()) < firstOf(methodName<SpectatorUpdate>()));
    for (const auto* client : {&anna, &clara}) {
        const auto rosters = received<SpectatorList>(*client);
        REQUIRE_FALSE(rosters.empty());
        CHECK(rosters.back().table_id() == tableId);
        REQUIRE(rosters.back().viewers_size() == 1);
        CHECK(rosters.back().viewers(0).player_id() == clara.id);
        CHECK(rosters.back().viewers(0).player_name() == clara.name);
    }
    // the viewer takes no seat
    CHECK(test.tableOf("clara") == clarasTable);
    CHECK(seatedIds(*clarasTable) == idsOf({"clara"}));
    CHECK_FALSE(practice->players.contains(clara.id));
    CHECK(std::size(practice->players) == 3);

    const auto snapshot = watchedBy(clara, tableId);
    const auto party = received<PartyState>(snapshot);
    REQUIRE_FALSE(party.empty());
    CHECK(party.back().kind() == PartyKind::PRACTICE);
    CHECK(party.back().table_id() == tableId);
    CHECK(toSet(party.back().players() | rv::transform(&PPlayer::player_id)) == seatedIds(*practice));
    const auto deals = received<DealCards>(snapshot);
    const auto shown = rng::find(deals, anna.id, &DealCards::player_id);
    REQUIRE(shown != std::end(deals));
    CHECK(shown->reconnect_snapshot());
    CHECK(toSet(shown->cards()) == toSet(annaDeal->cards()));
    for (const auto& deal : deals) {
        if (deal.player_id() != anna.id) { CHECK(deal.cards().empty()); }
    }
    // and nothing of the watched table comes as the viewer's own
    CHECK(received<DealCards>(clara).empty());
    CHECK(std::size(received<PartyState>(clara)) == claraStates);

    SECTION("a friend in the lobby and who watches write to each other")
    {
        const auto write = [&](Client& client, const Client& to) {
            auto message = makeFrom<FriendMessage>(client.id);
            message.set_to_player_id(to.id);
            message.set_text("hello");
            test.send(client, message);
        };
        auto& dmitri = *audience.dmitri; // a friend of clara, in the lobby
        for (auto* client : {&clara, &dmitri}) { test.send(*client, makeFrom<FriendsRequest>(client->id)); }
        write(clara, dmitri);
        write(dmitri, clara);
        CHECK(std::size(received<FriendMessage>(clara)) == 2);
        CHECK(std::size(received<FriendMessage>(dmitri)) == 2);
        CHECK(received<FriendMessage>(anna).empty());
    }

    SECTION("the viewer follows the game and can't take part in it")
    {
        const auto progress = practiceProgress(*practice);
        const auto annaInbox = std::size(anna.inbox);
        const auto claraUpdates = std::size(received<SpectatorUpdate>(clara));
        for (const auto& id : {anna.id, clara.id}) {
            test.send(clara, makeBidding(id, PREF_PASS));
            test.send(clara, makePlayCard(id, annaDeal->cards(0)));
            auto phrase = makeFrom<SpeechBubble>(id);
            phrase.set_text("phrase");
            test.send(clara, phrase);
        }
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        test.send(clara, pause);
        settle();
        CHECK(practiceProgress(*practice) == progress);
        CHECK_FALSE(practice->isPaused());
        CHECK(std::size(anna.inbox) == annaInbox);
        CHECK(std::size(received<SpectatorUpdate>(clara)) == claraUpdates);

        const auto annaBids = std::size(received<Bidding>(anna));
        const auto annaTurns = std::size(received<PlayerTurn>(anna));
        const auto claraBids = std::size(received<Bidding>(watchedBy(clara, tableId)));
        const auto claraTurns = std::size(received<PlayerTurn>(watchedBy(clara, tableId)));
        practiceMove(test, anna, *practice);
        settle();
        const auto view = watchedBy(clara, tableId);
        const auto bids = received<Bidding>(view);
        REQUIRE(std::size(bids) > claraBids);
        // the player isn't told of their own bid, the viewer is
        CHECK(bids[claraBids].player_id() == anna.id);
        CHECK(bids[claraBids].bid() == PREF_PASS);
        const auto serialized = [](const auto& messages, const std::size_t from) {
            return messages
                | rv::drop(static_cast<std::ptrdiff_t>(from))
                | rv::transform([](const auto& msg) { return msg.SerializeAsString(); })
                | rng::to_vector;
        };
        CHECK(serialized(bids, claraBids + 1) == serialized(received<Bidding>(anna), annaBids));
        const auto turns = serialized(received<PlayerTurn>(view), claraTurns);
        CHECK_FALSE(turns.empty());
        CHECK(turns == serialized(received<PlayerTurn>(anna), annaTurns));
    }

    SECTION("watching ends")
    {
        const auto ending = GENERATE(as<std::string>{}, "leave", "player left", "unfriended", "disconnected");
        CAPTURE(ending);
        const auto stopped = [&] {
            const auto after = received<SpectateState>(clara);
            return std::size(after) == 2 and after.back().table_id() == 0;
        };
        const auto rosterEmpty = [&] {
            const auto rosters = received<SpectatorList>(anna);
            return not rosters.empty() and rosters.back().viewers().empty();
        };
        if (ending == "leave") {
            test.send(clara, SpectateRequest{});
        } else if (ending == "player left") {
            test.leaveParty(anna);
        } else if (ending == "unfriended") {
            auto request = makeFrom<RemoveFriend>(anna.id);
            request.set_friend_id(clara.id);
            test.send(anna, request);
        } else {
            test.run(connectionClosed(test.server, clara.session));
        }
        // whether the viewer is cleaned up with the request or right after it
        REQUIRE(waitUntil(test, [&] {
            TestServer::drain(anna);
            TestServer::drain(clara);
            if (ending == "player left") { return stopped(); }
            return rosterEmpty() and (ending == "disconnected" or stopped());
        }));
        settle();
        if (ending != "disconnected") { CHECK(received<SpectateState>(clara).back().error().empty()); }

        const auto updates = std::size(received<SpectatorUpdate>(clara));
        if (ending != "player left") {
            practiceMove(test, anna, *practice);
            settle();
        }
        CHECK(std::size(received<SpectatorUpdate>(clara)) == updates);
    }
}

TEST_CASE("who may watch a game", "[practice][spectators]")
{
    auto test = TestServer{};

    SECTION("a practice game, by an idle friend of the player")
    {
        const auto audience = startWatchedPractice(test);
        auto& anna = *audience.anna;
        auto& boris = *audience.boris;
        auto& clara = *audience.clara;
        auto& dmitri = *audience.dmitri;
        const auto tableId = audience.practice->id;

        requireRefused(test, dmitri, anna, tableId); // not a friend
        requireRefused(test, clara, boris, test.tableOf("boris")->id); // no game on
        requireRefused(test, clara, anna, test.tableOf("clara")->id); // not anna's table
        CHECK_FALSE(canSpectate(test, clara, boris));
        test.join(clara, dmitri);
        requireRefused(test, clara, anna, tableId); // the viewer has company
    }

    SECTION("not a player whose client can't show who watches")
    {
        const auto audience = startWatchedPractice(test, false);
        requireRefused(test, *audience.clara, *audience.anna, audience.practice->id);
    }

    SECTION("not a game of friends")
    {
        auto& data = test.server.shared.store.data;
        for (const auto name : {"anna", "boris", "clara", "dmitri"}) { addUser(data, name); }
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        auto& anna = test.auth("anna", true);
        auto& boris = test.auth("boris", true);
        auto& clara = test.auth("clara", true);
        auto& dmitri = test.auth("dmitri", true);
        test.join(anna, boris);
        test.join(anna, clara);
        test.readyCheck({&anna, &boris, &clara});
        const auto table = test.tableOf("anna");
        REQUIRE(table->phase() == TablePhase::Game);
        CHECK_FALSE(canSpectate(test, dmitri, anna));
        requireRefused(test, dmitri, anna, table->id);
    }
}

namespace {

using ShownHands = std::vector<std::pair<PlayerId, std::set<PlayerId>>>;

// The hands that the inbox was shown, in the order they came
[[nodiscard]] auto shownHands(const Client& client) -> ShownHands
{
    auto result = ShownHands{};
    for (const auto& deal : received<DealCards>(client)) {
        if (not deal.cards().empty()) { result.emplace_back(std::string{deal.player_id()}, toSet(deal.cards())); }
    }
    return result;
}

// The hand of each player as the inbox has it now, as the client keeps it: the latest one dealt to it, without the
// cards played since. A player who isn't here was never shown a hand: a card played alone shows none. In a snapshot the
// card on the table is played after a hand that is without it already.
[[nodiscard]] auto latestHands(const Client& client) -> std::map<PlayerId, std::set<PlayerId>>
{
    auto result = std::map<PlayerId, std::set<PlayerId>>{};
    for (const auto& msg : client.inbox) {
        if (msg.method() == methodName<DealCards>()) {
            const auto deal = makeMethod<DealCards>(msg);
            REQUIRE(deal);
            if (not deal->cards().empty()) {
                result.insert_or_assign(std::string{deal->player_id()}, toSet(deal->cards()));
            }
        } else if (msg.method() == methodName<PlayCard>()) {
            const auto played = makeMethod<PlayCard>(msg);
            REQUIRE(played);
            const auto it = result.find(std::string{played->player_id()});
            if (it != std::end(result)) { it->second.erase(std::string{played->card()}); }
        }
    }
    return result;
}

[[nodiscard]] auto hasPlayed(const Client& client, const Player::IdView playerId, const CardNameView card) -> bool
{
    return rng::any_of(received<PlayCard>(client), [&](const PlayCard& played) {
        return played.player_id() == playerId and played.card() == card;
    });
}

// Anna and boris play a practice game against a bot, and clara may watch: a friend of anna's, and of boris's only if
// `knowsBoris`
struct MixedPractice {
    Client* anna{};
    Client* boris{};
    Client* clara{};
    TablePtr table;
    PlayerId botId;
};

[[nodiscard]] auto startMixedPractice(TestServer& test, const bool knowsBoris) -> MixedPractice
{
    test.server.dealPause = 10ms;
    auto& data = test.server.shared.store.data;
    for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
    befriend(data, {"anna", "boris"});
    befriend(data, {"anna", "clara"});
    if (knowsBoris) { befriend(data, {"boris", "clara"}); }
    auto& anna = test.auth("anna", true);
    auto& boris = test.auth("boris", true);
    auto& clara = test.auth("clara", true);
    const auto table = test.tableOf("anna");
    test.join(anna, boris);
    test.send(anna, makeFrom<AddBot>(anna.id));
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    REQUIRE(table->phase() == TablePhase::Game);
    REQUIRE(table->kind == PartyKind::PRACTICE);
    const auto bot = rng::find_if(table->tableOrder, [&](const auto& id) { return table->player(id).isBot; });
    REQUIRE(bot != std::end(table->tableOrder));
    return {&anna, &boris, &clara, table, *bot};
}

// Anna proposes the rest of an open seven to boris, who accepts: the deal is over and the next one is dealt
auto playToNextDeal(TestServer& test, const MixedPractice& game) -> void
{
    auto& table = *game.table;
    auto& anna = *game.anna;
    auto& boris = *game.boris;
    test.run(stdx::starts_on(table.sch, [&]() -> task<> {
        co_await prepareTenAgainstTwo(table, anna.id, boris.id, game.botId, false);
        table.player(anna.id).bid = "7♠";
        for (auto& player : table.players | rv::values) { player.tricksTaken = 0; }
        table.player(game.botId).whistingChoice = PREF_PASS;
        table.player(boris.id).howToPlayChoice = PREF_OPENLY;
        table.player(anna.id).hand = {"9_of_diamonds", "10_of_diamonds", "ace_of_diamonds"};
        table.player(boris.id).hand = {"jack_of_diamonds", "queen_of_diamonds", "king_of_diamonds"};
        table.whoseTurnPlayerId = anna.id;
        co_return;
    }()));
    const auto deal = table.dealId;
    test.send(anna, makeProposal(anna.id, 7));
    REQUIRE(table.practiceOffer);
    auto accept = makeFrom<MakeOffer>(boris.id);
    accept.set_offer(Offer::OFFER_ACCEPTED);
    test.send(boris, accept);
    test.run(test.server.deals.on_empty());
    REQUIRE(table.dealId == deal + 1);
}

// Clara stops watching and watches the player: returns what is shown from then on
[[nodiscard]] auto watchAgain(TestServer& test, const MixedPractice& game, const Client& player) -> Client
{
    auto& clara = *game.clara;
    test.send(clara, SpectateRequest{});
    const auto from = std::size(received<SpectatorUpdate>(clara));
    spectate(test, clara, player, game.table->id);
    test.run(test.server.deals.on_empty());
    REQUIRE(received<SpectateState>(clara).back().table_id() == game.table->id);
    return watchedBy(clara, game.table->id, from);
}

} // namespace

TEST_CASE("a viewer is shown the hand of the watched friend only", "[practice][spectators][spectator-hands]")
{
    auto test = TestServer{};
    const auto game = startMixedPractice(test, true);
    auto& clara = *game.clara;
    const auto isOfAnna = GENERATE(true, false);
    auto& primary = isOfAnna ? *game.anna : *game.boris;
    auto& secondary = isOfAnna ? *game.boris : *game.anna;
    const auto tableId = game.table->id;
    const auto handOf
        = [&](const Client& player) { return std::pair{player.id, toSet(game.table->player(player.id).hand)}; };

    spectate(test, clara, primary, tableId);
    test.run(test.server.deals.on_empty());

    CHECK(shownHands(watchedBy(clara, tableId)) == ShownHands{handOf(primary)});
    CHECK(received<DealCards>(clara).empty());

    const auto from = std::size(received<SpectatorUpdate>(clara));
    playToNextDeal(test, game);
    const auto shown = shownHands(watchedBy(clara, tableId, from));
    REQUIRE_FALSE(shown.empty());
    CHECK(shown.back() == handOf(primary));
    // the other one is a friend of the viewer too, and proposes or is proposed to: their hand is never shown
    CHECK_FALSE(latestHands(watchedBy(clara, tableId)).contains(secondary.id));
    CHECK_FALSE(latestHands(watchedBy(clara, tableId)).contains(game.botId));
}

TEST_CASE("a viewer sees no cards of the other human player", "[practice][spectators][spectator-hands]")
{
    auto test = TestServer{};
    const auto knowsBoris = GENERATE(false, true);
    CAPTURE(knowsBoris);
    const auto game = startMixedPractice(test, knowsBoris);
    auto& anna = *game.anna;
    auto& boris = *game.boris;
    auto& clara = *game.clara;
    const auto table = game.table;
    const auto botId = game.botId;
    const auto tableId = table->id;
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };
    const auto handOf = [&](const PlayerId& id) { return toSet(table->player(id).hand); };
    // boris's hand is never shown to who watches anna, to a friend of boris's neither
    const auto checkBoris = [&](const Client& view) { CHECK_FALSE(latestHands(view).contains(boris.id)); };
    // boris leads and anna follows: no bot has a move before a human
    const auto leadBoris = [&] {
        table->tableOrder = {boris.id, anna.id, botId};
        table->forehandId = boris.id;
        table->whoseTurnPlayerId = boris.id;
        table->trick.clear();
    };

    spectate(test, clara, anna, tableId);
    settle();
    REQUIRE(received<SpectateState>(clara).back().table_id() == tableId);
    CHECK(latestHands(watchedBy(clara, tableId))[anna.id] == handOf(anna.id));
    CHECK_FALSE(latestHands(watchedBy(clara, tableId)).contains(botId));
    checkBoris(watchedBy(clara, tableId));

    SECTION("the talon and the discard of the other player")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            table->player(anna.id).bid = PREF_PASS;
            table->player(botId).bid = PREF_PASS;
            table->player(boris.id).bid.clear();
            table->whoseTurnPlayerId = boris.id;
            co_return;
        }()));
        test.send(boris, makeBidding(boris.id, PREF_SIX PREF_SPADE));
        settle();
        REQUIRE(table->stage == GameStage::TALON_PICKING);
        REQUIRE(table->whoseTurnId() == boris.id);
        REQUIRE(std::size(table->player(boris.id).hand) == 12);
        // the two cards of the talon are among those that boris holds now: not told to who watches anna
        const auto checkTalon = [&](const Client& view) {
            const auto turns = received<PlayerTurn>(view);
            REQUIRE_FALSE(turns.empty());
            REQUIRE(turns.back().player_id() == boris.id);
            REQUIRE(turns.back().stage() == GameStage::TALON_PICKING);
            CHECK(turns.back().talon_size() == 0);
        };
        checkTalon(watchedBy(clara, tableId));
        checkBoris(watchedBy(clara, tableId));
        // who watches the declarer is told them
        if (knowsBoris) {
            const auto ofBoris = watchAgain(test, game, boris);
            const auto turns = received<PlayerTurn>(ofBoris);
            REQUIRE_FALSE(turns.empty());
            CHECK(turns.back().talon_size() == 2);
            CHECK(latestHands(ofBoris)[boris.id] == handOf(boris.id));
        }
        const auto from = std::size(received<SpectatorUpdate>(clara));
        const auto again = watchAgain(test, game, anna);
        checkTalon(again);
        checkBoris(again);

        auto discard = makeFrom<DiscardTalon>(boris.id);
        discard.set_bid(PREF_SIX PREF_SPADE);
        discard.add_cards(*std::begin(table->player(boris.id).hand));
        discard.add_cards(*std::next(std::begin(table->player(boris.id).hand)));
        test.send(boris, discard);
        settle();
        REQUIRE(std::size(table->player(boris.id).hand) == 10);
        const auto view = watchedBy(clara, tableId, from);
        checkBoris(view);
        // what a player discards is their own secret
        CHECK(received<DiscardTalon>(view).empty());
    }

    SECTION("the next deal")
    {
        const auto from = std::size(received<SpectatorUpdate>(clara));
        playToNextDeal(test, game);
        const auto view = watchedBy(clara, tableId, from);
        CHECK(latestHands(view)[anna.id] == handOf(anna.id));
        CHECK_FALSE(latestHands(view).contains(botId));
        checkBoris(view);
    }

    SECTION("open whist shows the player the other hand")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            leadBoris();
            table->stage = GameStage::HOW_TO_PLAY;
            table->trump = PREF_SPADES;
            table->player(botId).bid = "7♠";
            table->player(anna.id).bid = PREF_PASS;
            table->player(anna.id).whistingChoice = PREF_WHIST;
            table->player(boris.id).bid = PREF_PASS;
            table->player(boris.id).whistingChoice = PREF_PASS;
            table->whoseTurnPlayerId = anna.id;
            co_return;
        }()));
        auto howToPlay = makeFrom<HowToPlay>(anna.id);
        howToPlay.set_choice(PREF_OPENLY);
        test.send(anna, howToPlay);
        settle();
        REQUIRE(table->stage == GameStage::PLAYING);
        REQUIRE(latestHands(anna)[boris.id] == handOf(boris.id)); // anna sees it
        CHECK_FALSE(received<OpenWhistPlay>(watchedBy(clara, tableId)).empty());
        checkBoris(watchedBy(clara, tableId));

        // anna plays the card for boris: what is on the table is for everyone to see
        const auto card = CardName{*std::begin(table->player(boris.id).hand)};
        test.send(anna, makePlayCard(boris.id, card));
        settle();
        REQUIRE_FALSE(table->player(boris.id).hand.contains(card));
        CHECK(hasPlayed(watchedBy(clara, tableId), boris.id, card));
        checkBoris(watchedBy(clara, tableId));

        const auto again = watchAgain(test, game, anna);
        CHECK(latestHands(again)[anna.id] == handOf(anna.id));
        CHECK_FALSE(latestHands(again).contains(botId));
        CHECK(hasPlayed(again, boris.id, card));
        checkBoris(again);
    }

    SECTION("a proposal shows the player the hand of the declarer")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            co_await prepareTenAgainstTwo(*table, boris.id, anna.id, botId, false);
            table->player(boris.id).bid = "7♠";
            for (auto& player : table->players | rv::values) { player.tricksTaken = 0; }
            table->player(botId).whistingChoice = PREF_PASS;
            table->player(anna.id).howToPlayChoice = PREF_OPENLY;
            co_return;
        }()));
        test.send(boris, makeProposal(boris.id, 7));
        REQUIRE(table->practiceOffer);
        REQUIRE(latestHands(anna)[boris.id] == handOf(boris.id)); // anna sees it
        checkBoris(watchedBy(clara, tableId));

        // the bot's hand is shown as the player of the viewer sees it
        const auto again = watchAgain(test, game, anna);
        CHECK(latestHands(again)[anna.id] == handOf(anna.id));
        CHECK(latestHands(again)[botId] == handOf(botId));
        checkBoris(again);
    }

    SECTION("the cards of a misère")
    {
        test.run(stdx::starts_on(table->sch, [&]() -> task<> {
            leadBoris();
            table->stage = GameStage::PLAYING;
            table->trump.clear();
            table->isDeclarerFirstMiserTurn = false;
            table->player(boris.id).bid = PREF_MISER;
            for (const auto& id : {anna.id, botId}) {
                table->player(id).bid = PREF_PASS;
                table->player(id).whistingChoice = PREF_WHIST;
            }
            co_return;
        }()));
        const auto card = CardName{*std::begin(table->player(boris.id).hand)};
        test.send(boris, makePlayCard(boris.id, card));
        settle();
        REQUIRE_FALSE(received<MiserCards>(anna).empty()); // anna is told them
        const auto view = watchedBy(clara, tableId);
        CHECK(hasPlayed(view, boris.id, card));
        CHECK(received<MiserCards>(view).empty());
        checkBoris(view);

        const auto again = watchAgain(test, game, anna);
        CHECK(hasPlayed(again, boris.id, card));
        CHECK(received<MiserCards>(again).empty());
        checkBoris(again);

        // who watches the declarer is told them, and not the hand of anna, which the misère opens to boris
        if (knowsBoris) {
            const auto ofBoris = watchAgain(test, game, boris);
            CHECK_FALSE(received<MiserCards>(ofBoris).empty());
            CHECK(latestHands(ofBoris)[boris.id] == handOf(boris.id));
            CHECK(latestHands(ofBoris)[botId] == handOf(botId));
            CHECK_FALSE(latestHands(ofBoris).contains(anna.id));
        }
    }
}

TEST_CASE("who watches a game writes to the friends one by one", "[practice][spectators]")
{
    auto test = TestServer{};
    const auto shutdown = shutdownAtExit(test);
    const auto knowsBoris = GENERATE(false, true);
    CAPTURE(knowsBoris);
    const auto game = startMixedPractice(test, knowsBoris);
    auto& data = test.server.shared.store.data;
    addUser(data, "dmitri");
    addUser(data, "elena");
    befriend(data, {"anna", "dmitri"});
    befriend(data, {"clara", "dmitri"});
    befriend(data, {"anna", "elena"});
    auto& anna = *game.anna;
    auto& boris = *game.boris;
    auto& clara = *game.clara;
    auto& dmitri = test.auth("dmitri", true);
    auto& elena = test.auth("elena", true); // a friend of anna's who stays in the lobby
    const auto everyone = {&anna, &boris, &clara, &dmitri, &elena};
    for (auto* client : everyone) { test.send(*client, makeFrom<FriendsRequest>(client->id)); }
    const auto tableId = game.table->id;
    const auto settle = [&] { test.run(test.server.deals.on_empty()); };

    using Counts = std::map<std::string, std::size_t>;
    const auto counts = [&]<typename Method>(std::type_identity<Method>) {
        auto result = Counts{};
        for (const auto* client : everyone) {
            if (const auto count = received<Method>(*client).size(); count != 0) {
                result.emplace(client->name, count);
            }
        }
        return result;
    };
    const auto write = [&](Client& client, const Client& to, const std::string_view text) {
        auto message = makeFrom<FriendMessage>(client.id);
        message.set_to_player_id(to.id);
        message.set_text(text);
        test.send(client, message);
    };
    const auto writeToTable = [&](Client& client, const std::string_view text) {
        auto message = makeFrom<PartyMessage>(client.id);
        message.set_table_id(tableId);
        message.set_text(text);
        test.send(client, message);
        settle();
    };
    const auto messages = [&] { return counts(std::type_identity<FriendMessage>{}); };

    spectate(test, clara, anna, tableId);
    spectate(test, dmitri, anna, tableId);
    settle();
    REQUIRE(received<SpectatorList>(anna).back().viewers_size() == 2);

    SECTION("the messages")
    {
        write(clara, anna, "from clara");
        CHECK(messages() == Counts{{"anna", 1}, {"clara", 1}});
        CHECK(received<FriendMessage>(anna).back().player_id() == clara.id);
        CHECK(received<FriendMessage>(anna).back().text() == "from clara");
        write(anna, clara, "to clara");
        CHECK(messages() == Counts{{"anna", 2}, {"clara", 2}});
        CHECK(received<FriendMessage>(clara).back().text() == "to clara");
        // the other viewer has a conversation of their own
        write(dmitri, anna, "from dmitri");
        write(anna, dmitri, "to dmitri");
        CHECK(messages() == Counts{{"anna", 4}, {"clara", 2}, {"dmitri", 2}});
        write(clara, dmitri, "between the viewers");
        CHECK(messages() == Counts{{"anna", 4}, {"clara", 3}, {"dmitri", 3}});
        write(anna, elena, "to the lobby");
        write(elena, anna, "from the lobby");
        CHECK(messages() == Counts{{"anna", 6}, {"clara", 3}, {"dmitri", 3}, {"elena", 2}});
        write(anna, boris, "between the players");
        CHECK(messages() == Counts{{"anna", 7}, {"boris", 1}, {"clara", 3}, {"dmitri", 3}, {"elena", 2}});
        // the other player only when they are friends
        const auto before = messages();
        write(clara, boris, "to the other player");
        CHECK((messages() == before) != knowsBoris);
        CHECK(counts(std::type_identity<PartyMessage>{}).empty());
    }

    SECTION("nobody who watches writes to the table, or gets what is written there")
    {
        writeToTable(clara, "to everyone");
        CHECK(counts(std::type_identity<PartyMessage>{}).empty());
        const auto updates = counts(std::type_identity<SpectatorUpdate>{});
        writeToTable(anna, "from the watched one");
        writeToTable(boris, "from the other one");
        auto typing = makeFrom<PartyTyping>(anna.id);
        typing.set_table_id(tableId);
        typing.set_active(true);
        test.send(anna, typing);
        auto reaction = makeFrom<PartyReaction>(anna.id);
        reaction.set_table_id(tableId);
        reaction.set_message_id(received<PartyMessage>(anna).back().message_id());
        reaction.set_emoji(std::string{PartyReactionEmojis.front().emoji});
        reaction.set_active(true);
        test.send(anna, reaction);
        settle();
        CHECK(counts(std::type_identity<PartyMessage>{}) == Counts{{"anna", 2}, {"boris", 2}});
        CHECK(counts(std::type_identity<PartyTyping>{}) == Counts{{"boris", 1}});
        CHECK(counts(std::type_identity<PartyReaction>{}) == Counts{{"anna", 1}, {"boris", 1}});
        CHECK(counts(std::type_identity<SpectatorUpdate>{}) == updates);
        // a phrase is said at the table
        auto phrase = makeFrom<SpeechBubble>(anna.id);
        phrase.set_text("phrase");
        test.send(anna, phrase);
        settle();
        CHECK(received<SpeechBubble>(watchedBy(clara, tableId)).size() == 1);
        CHECK(received<SpeechBubble>(watchedBy(dmitri, tableId)).size() == 1);
    }

    SECTION("who types, what is read and the reactions")
    {
        const auto type = [&](Client& client, const Client& to) {
            auto typing = makeFrom<FriendTyping>(client.id);
            typing.set_to_player_id(to.id);
            typing.set_active(true);
            test.send(client, typing);
        };
        type(clara, anna);
        CHECK(counts(std::type_identity<FriendTyping>{}) == Counts{{"anna", 1}});
        type(anna, dmitri);
        CHECK(counts(std::type_identity<FriendTyping>{}) == Counts{{"anna", 1}, {"dmitri", 1}});
        type(elena, anna);
        CHECK(counts(std::type_identity<FriendTyping>{}) == Counts{{"anna", 2}, {"dmitri", 1}});

        auto receipt = makeFrom<FriendReceipt>(anna.id);
        receipt.set_to_player_id(clara.id);
        receipt.set_message_id(42);
        receipt.set_read(true);
        test.send(anna, receipt);
        CHECK(counts(std::type_identity<FriendReceipt>{}) == Counts{{"clara", 1}});

        const auto react = [&](Client& client, const Client& to) {
            auto reaction = makeFrom<FriendReaction>(client.id);
            reaction.set_to_player_id(to.id);
            reaction.set_message_id(42);
            reaction.set_emoji(std::string{PartyReactionEmojis.front().emoji});
            reaction.set_active(true);
            test.send(client, reaction);
        };
        react(clara, anna);
        CHECK(counts(std::type_identity<FriendReaction>{}) == Counts{{"anna", 1}, {"clara", 1}});
        react(anna, clara);
        CHECK(counts(std::type_identity<FriendReaction>{}) == Counts{{"anna", 2}, {"clara", 2}});
    }
}

TEST_CASE("a viewer stops watching when unfriending the watched player", "[practice][spectators][spectator-hands]")
{
    auto test = TestServer{};
    const auto game = startMixedPractice(test, true);
    auto& anna = *game.anna;
    auto& boris = *game.boris;
    auto& clara = *game.clara;
    const auto tableId = game.table->id;
    spectate(test, clara, anna, tableId);
    test.run(test.server.deals.on_empty());
    REQUIRE(received<SpectateState>(clara).back().table_id() == tableId);

    const auto isByViewer = GENERATE(false, true);
    auto& remover = isByViewer ? clara : anna;
    auto& removed = isByViewer ? anna : clara;
    auto request = makeFrom<RemoveFriend>(remover.id);
    request.set_friend_id(removed.id);
    test.send(remover, request);
    REQUIRE(waitUntil(test, [&] {
        TestServer::drain(anna);
        TestServer::drain(clara);
        const auto rosters = received<SpectatorList>(anna);
        return received<SpectateState>(clara).back().table_id() == 0
            and not rosters.empty()
            and rosters.back().viewers().empty();
    }));
    CHECK(received<SpectateState>(clara).back().error().empty());

    const auto updates = std::size(received<SpectatorUpdate>(clara));
    auto phrase = makeFrom<SpeechBubble>(anna.id);
    phrase.set_text("still there?");
    test.send(anna, phrase);
    test.run(test.server.deals.on_empty());
    CHECK(std::size(received<SpectatorUpdate>(clara)) == updates);
    requireRefused(test, clara, anna, tableId);

    // boris is a friend still: watching them shows nothing of anna's cards
    const auto ofBoris = watchAgain(test, game, boris);
    CHECK(latestHands(ofBoris)[boris.id] == toSet(game.table->player(boris.id).hand));
    CHECK_FALSE(latestHands(ofBoris).contains(anna.id));
}

TEST_CASE("a viewer goes on watching when unfriending the other player", "[practice][spectators][spectator-hands]")
{
    auto test = TestServer{};
    const auto game = startMixedPractice(test, true);
    auto& anna = *game.anna;
    auto& boris = *game.boris;
    auto& clara = *game.clara;
    const auto tableId = game.table->id;
    spectate(test, clara, anna, tableId);
    test.run(test.server.deals.on_empty());
    REQUIRE(received<SpectateState>(clara).back().table_id() == tableId);
    const auto states = std::size(received<SpectateState>(clara));

    const auto isByViewer = GENERATE(false, true);
    auto& remover = isByViewer ? clara : boris;
    auto& removed = isByViewer ? boris : clara;
    auto request = makeFrom<RemoveFriend>(remover.id);
    request.set_friend_id(removed.id);
    test.send(remover, request);
    test.send(clara, makeFrom<FriendsRequest>(clara.id));
    const auto snapshots = received<Friends>(clara);
    REQUIRE_FALSE(snapshots.empty());
    const auto& friends = snapshots.back().friends();
    REQUIRE(rng::find(friends, boris.id, &Friend::player_id) == friends.end()); // they are friends no more

    const auto from = std::size(received<SpectatorUpdate>(clara));
    playToNextDeal(test, game);
    CHECK(std::size(received<SpectateState>(clara)) == states);
    const auto rosters = received<SpectatorList>(anna);
    REQUIRE_FALSE(rosters.empty());
    REQUIRE(rosters.back().viewers_size() == 1);
    CHECK(rosters.back().viewers(0).player_id() == clara.id);
    CHECK(latestHands(watchedBy(clara, tableId, from))[anna.id] == toSet(game.table->player(anna.id).hand));
    CHECK_FALSE(latestHands(watchedBy(clara, tableId)).contains(boris.id));
}

TEST_CASE("outdated client build reload handshake")
{
    auto test = TestServer{};
    test.server.buildId = "newbuild";
    addUser(test.server.shared.store.data, "anna").set_password(hashPassword("secret"));
    const auto token = bytes2hex(generateToken());
    test.run(test.server.shared.addAuthToken(idOf("anna"), hashToken(hex2bytes(token))));

    const auto makeClient = [&] {
        auto& client = test.connect("anna");
        client.authToken = token;
        return &client;
    };

    SECTION("outdated AuthRequest gets reload without seating or counting refused login")
    {
        auto& client = *makeClient();
        auto req = makeAuthRequest(client);
        req.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
        req.mutable_client()->set_build("oldbuild");
        test.send(client, req);

        const auto responses = received<AuthResponse>(client);
        REQUIRE(std::size(responses) == 1);
        CHECK(responses.front().reload());
        CHECK(responses.front().server_build() == "newbuild");
        CHECK(client.session.id == 0);
        CHECK(test.server.shared.counters.refusedLogins.load() == 0);
        CHECK_FALSE(test.tableOf("anna"));
    }

    SECTION("client that already reloaded for server build is seated")
    {
        auto& client = *makeClient();
        auto req = makeAuthRequest(client);
        req.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
        req.mutable_client()->set_build("oldbuild");
        req.mutable_client()->set_reloaded_for("newbuild");
        test.send(client, req);

        const auto responses = received<AuthResponse>(client);
        REQUIRE(std::size(responses) == 1);
        CHECK_FALSE(responses.front().reload());
        CHECK(responses.front().server_build() == "newbuild");
        CHECK(client.session.id != 0);
        CHECK(test.tableOf("anna"));
    }

    SECTION("matching or empty build is seated with server build")
    {
        for (const auto build : {std::string_view{"newbuild"}, std::string_view{}}) {
            auto& client = *makeClient();
            auto req = makeAuthRequest(client);
            req.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
            if (not std::empty(build)) { req.mutable_client()->set_build(build); }
            test.send(client, req);

            const auto responses = received<AuthResponse>(client);
            REQUIRE(std::size(responses) == 1);
            CHECK_FALSE(responses.front().reload());
            CHECK(responses.front().server_build() == "newbuild");
            CHECK(client.session.id != 0);
        }
    }

    SECTION("outdated LoginRequest still logs in and returns server build")
    {
        auto& client = test.connect("anna");
        auto req = makeLoginRequest(client, "secret");
        req.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
        req.mutable_client()->set_build("oldbuild");
        test.send(client, req);

        const auto responses = received<LoginResponse>(client);
        REQUIRE(std::size(responses) == 1);
        CHECK(std::empty(responses.front().error()));
        CHECK(responses.front().server_build() == "newbuild");
        CHECK(client.session.id != 0);
    }
}

} // namespace pref
