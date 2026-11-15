// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "auth.hpp"
#include "common/common.hpp"
#include "game_data.hpp"
#include "lobby.hpp"
#include "proto/pref.pb.h"
#include "server.hpp"
#include "table_id.hpp"
#include "transport.hpp"

#include <catch2/catch_all.hpp>
#include <execpools/asio/asio_thread_pool.hpp>
#include <range/v3/all.hpp>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pref {
namespace {

// A user is known by the name: "anna" has the ID "id-anna"
[[nodiscard]] auto idOf(const std::string_view name) -> PlayerId
{ return fmt::format("id-{}", name); }

auto addUser(GameData& data, const std::string_view name) -> User&
{
    auto& user = *data.add_users();
    user.set_player_id(idOf(name));
    user.set_player_name(std::string{name});
    return user;
}

// Everyone with everyone
auto befriend(GameData& data, const std::initializer_list<std::string_view> names) -> void
{
    for (const auto lhs : names) {
        for (const auto rhs : names) {
            if (lhs < rhs) { REQUIRE(addFriends(data, idOf(lhs), idOf(rhs))); }
        }
    }
}

[[nodiscard]] auto idsOf(const std::initializer_list<std::string_view> names) -> std::set<PlayerId>
{ return names | rv::transform(idOf) | rng::to<std::set<PlayerId>>; }

template<typename Range>
[[nodiscard]] auto toSet(const Range& ids) -> std::set<PlayerId>
{
    return ids | rv::transform([](const auto& id) { return PlayerId{id}; }) | rng::to<std::set<PlayerId>>;
}

// A connection as the server sees it: the channel it writes to and the session of the connection
struct Client {
    PlayerName name;
    PlayerId id;
    std::string authToken;
    ChannelPtr ch;
    PlayerSession session;
    std::vector<Message> inbox; // everything the server has sent
    std::string closeReason; // set when the server has closed the connection
};

template<typename Method>
[[nodiscard]] auto received(const Client& client) -> std::vector<Method>
{
    auto result = std::vector<Method>{};
    for (const auto& msg : client.inbox) {
        if (msg.method() != methodName<Method>()) { continue; }
        auto method = makeMethod<Method>(msg);
        REQUIRE(method);
        result.push_back(std::move(*method));
    }
    return result;
}

// Whether anything sent to the client mentions the player
[[nodiscard]] auto mentions(const Client& client, const Client& player) -> bool
{
    return rng::any_of(client.inbox, [&](const Message& msg) {
        return std::string_view{msg.payload()}.contains(std::string_view{player.name});
    });
}

[[nodiscard]] auto makeAuthRequest(const Client& client) -> AuthRequest
{
    auto result = AuthRequest{};
    result.set_player_id(client.id);
    result.set_auth_token(client.authToken);
    return result;
}

[[nodiscard]] auto makeLoginRequest(const Client& client, const std::string_view password) -> LoginRequest
{
    auto result = LoginRequest{};
    result.set_player_name(client.name);
    result.set_password(std::string{password});
    return result;
}

template<typename Method>
[[nodiscard]] auto makeFrom(const Player::IdView playerId) -> Method
{
    auto result = Method{};
    result.set_player_id(std::string{playerId});
    return result;
}

[[nodiscard]] auto makeReadyCheck(const Player::IdView playerId, const ReadyCheckState state) -> ReadyCheck
{
    auto result = makeFrom<ReadyCheck>(playerId);
    result.set_state(state);
    return result;
}

[[nodiscard]] auto makeBidding(const Player::IdView playerId, const std::string_view bid) -> Bidding
{
    auto result = makeFrom<Bidding>(playerId);
    result.set_bid(std::string{bid});
    return result;
}

[[nodiscard]] auto makePlayCard(const Player::IdView playerId, const CardNameView card) -> PlayCard
{
    auto result = makeFrom<PlayCard>(playerId);
    result.set_card(std::string{card});
    return result;
}

[[nodiscard]] auto makeAudioSignal(const Player::IdView fromPlayerId, const Player::IdView toPlayerId) -> AudioSignal
{
    auto result = AudioSignal{};
    result.set_from_player_id(std::string{fromPlayerId});
    result.set_to_player_id(std::string{toPlayerId});
    result.set_kind("offer");
    return result;
}

// Collects the log while it is alive: the file and the message of every line
class LogCapture {
public:
    LogCapture()
    {
        auto logger = std::make_shared<spdlog::logger>("test", std::make_shared<spdlog::sinks::ostream_sink_mt>(m_out));
        logger->set_pattern("%s|%v");
        spdlog::set_default_logger(std::move(logger));
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture(LogCapture&&) = delete;
    auto operator=(const LogCapture&) -> LogCapture& = delete;
    auto operator=(LogCapture&&) -> LogCapture& = delete;
    ~LogCapture()
    { spdlog::set_default_logger(m_previous); }

    struct Line {
        std::string file;
        std::string message;
    };

    [[nodiscard]] auto lines() const -> std::vector<Line>
    {
        auto result = std::vector<Line>{};
        auto in = std::istringstream{m_out.str()};
        for (auto line = std::string{}; std::getline(in, line);) {
            const auto separator = line.find('|');
            REQUIRE(separator != std::string::npos);
            result.push_back({.file = line.substr(0, separator), .message = line.substr(separator + 1)});
        }
        return result;
    }

private:
    std::shared_ptr<spdlog::logger> m_previous = spdlog::default_logger();
    std::ostringstream m_out;
};

// The table a line of the log is about. Such a line starts with the ID of the table, labelled the way the code
// spells it: `tableId`, `table.id` or `session.tableId`.
[[nodiscard]] auto loggedTableId(std::string_view message) -> std::optional<TableId>
{
    static constexpr auto labels = std::array<std::string_view, 3>{"tableId: ", "table.id: ", "session.tableId: "};
    const auto label = rng::find_if(labels, [&](const std::string_view prefix) { return message.starts_with(prefix); });
    if (label == std::end(labels)) { return {}; }
    message.remove_prefix(std::size(*label));
    auto id = TableId{};
    const auto* const last = std::data(message) + std::size(message);
    const auto [end, error] = std::from_chars(std::data(message), last, id);
    if (error != std::errc{}) { return {}; }
    const auto rest = std::string_view{end, last};
    return std::empty(rest) or rest.starts_with(", ") ? std::optional{id} : std::nullopt;
}

// Joins the first lobby whoever sits in it
class FirstLobbyJoinPolicy final : public JoinPolicy {
public:
    [[nodiscard]] auto decide(const PlayerIdView /*playerId*/, const LobbyDirectory& lobbies) const
        -> JoinDecision override
    {
        if (lobbies.find(1)) { return JoinLobby{1}; }
        return CreateLobby{};
    }
};

// The server without the sockets: the messages go straight to the dispatcher, on the thread of the server
struct TestServer {
    TestServer()
    { server.dealPause = 0ms; }

    // Runs pieces of the server to the end and collects what it has sent to the clients.
    // Several pieces run as the messages of different connections do: they take turns where they wait.
    template<typename... Tasks>
    auto run(Tasks... work) -> void
    {
        stdx::sync_wait(stdx::when_all(stdx::starts_on(pool.get_scheduler(), std::move(work))...));
        for (auto& client : clients) {
            const auto onPayload = [&](const sys::error_code&, std::string payload) {
                if (payload.starts_with('\0')) {
                    client.closeReason = payload.substr(1);
                    return;
                }
                auto msg = Message{};
                REQUIRE(msg.ParseFromString(payload));
                client.inbox.push_back(std::move(msg));
            };
            while (client.ch->try_receive(onPayload)) { }
        }
    }

    template<typename Method>
    [[nodiscard]] auto dispatch(Client& client, const Method& method) -> task<>
    { return dispatchMessage(server, client.ch, client.session, makeMessage(method)); }

    template<typename Method>
    auto send(Client& client, const Method& method) -> void
    { run(dispatch(client, method)); }

    [[nodiscard]] auto connect(const std::string_view name) -> Client&
    {
        auto& client = clients.emplace_back();
        client.name = name;
        client.id = idOf(name);
        client.ch = std::make_shared<Channel>(server.ex, 128);
        return client;
    }

    // A new connection of the user that presents a valid auth token
    auto auth(const std::string_view name) -> Client&
    {
        auto& client = connect(name);
        client.authToken = bytes2hex(generateToken());
        addAuthToken(server.store.data, client.id, hashToken(hex2bytes(client.authToken)));
        send(client, makeAuthRequest(client));
        return client;
    }

    auto authAll(const std::initializer_list<std::string_view> names) -> std::vector<Client*>
    {
        auto result = std::vector<Client*>{};
        for (const auto name : names) { result.push_back(&auth(name)); }
        return result;
    }

    [[nodiscard]] auto clientOf(const Player::IdView playerId) -> Client&
    {
        // the latest connection of the player
        const auto it = std::find_if(
            std::rbegin(clients), std::rend(clients), [&](const Client& client) { return client.id == playerId; });
        REQUIRE(it != std::rend(clients));
        return *it;
    }

    [[nodiscard]] auto tableOf(const std::string_view name) const -> TablePtr
    { return server.findTableByPlayer(idOf(name)); }

    // All the players are in: one requests the ready check, the others accept it
    auto readyCheck(const std::vector<Client*>& players, const std::size_t from = 0) -> void
    {
        for (auto i = from; i < std::size(players); ++i) {
            using enum ReadyCheckState;
            send(*players[i], makeReadyCheck(players[i]->id, i == 0 ? REQUESTED : ACCEPTED));
        }
    }

    auto bid(Table& table, const std::string_view bid) -> void
    {
        auto& client = clientOf(table.whoseTurnId());
        send(client, makeBidding(client.id, bid));
    }

    // The table is bidding: the player to move takes the contract of six of spades, which is played at once
    auto playSixOfSpades(Table& table) -> PlayerId
    {
        const auto declarerId = PlayerId{table.whoseTurnId()};
        bid(table, PREF_SIX PREF_SPADE);
        while (table.stage == GameStage::BIDDING) { bid(table, PREF_PASS); }
        REQUIRE(table.stage == GameStage::TALON_PICKING);
        REQUIRE(table.whoseTurnId() == declarerId);
        const auto& hand = table.player(declarerId).hand;
        REQUIRE(std::size(hand) == 12);
        auto discardTalon = makeFrom<DiscardTalon>(declarerId);
        discardTalon.set_bid(PREF_SIX PREF_SPADE);
        discardTalon.add_cards(*std::begin(hand));
        discardTalon.add_cards(*std::next(std::begin(hand)));
        send(clientOf(declarerId), discardTalon);
        REQUIRE(table.stage == GameStage::PLAYING);
        return declarerId;
    }

    // The player to move plays a card, the server doesn't check the rules of the trick
    auto playCard(Table& table) -> void
    {
        auto& client = clientOf(table.whoseTurnId());
        const auto& hand = table.player(client.id).hand;
        REQUIRE_FALSE(std::empty(hand));
        send(client, makePlayCard(client.id, *std::begin(hand)));
    }

    execpools::asio_thread_pool pool{1};
    Server server{pool.get_executor(), GameStore{}};
    std::deque<Client> clients;
};

[[nodiscard]] auto seatedIds(const Table& table) -> std::set<PlayerId>
{ return toSet(table.players | rv::keys); }

} // namespace

TEST_CASE("lobby directory")
{
    auto lobbies = InMemoryLobbyDirectory{};
    const auto first = lobbies.create();
    const auto second = lobbies.create();
    REQUIRE(first != second);
    REQUIRE(lobbies.size() == 2);

    SECTION("a lobby takes three players at most")
    {
        REQUIRE(lobbies.seat(first, "a"));
        REQUIRE(lobbies.seat(first, "b"));
        REQUIRE_FALSE(lobbies.find(first)->isFull());
        REQUIRE(lobbies.seat(first, "c"));
        REQUIRE(lobbies.find(first)->isFull());
        REQUIRE_FALSE(lobbies.seat(first, "d"));
        REQUIRE(lobbies.find(first)->players == std::vector<PlayerId>{"a", "b", "c"});
        REQUIRE_FALSE(lobbies.findByPlayer("d"));
        REQUIRE(lobbies.seat(second, "d"));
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

TEST_CASE("friends-only join policy")
{
    auto data = GameData{};
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "elena"}) { addUser(data, name); }
    auto lobbies = InMemoryLobbyDirectory{};
    const auto policy = FriendsOnlyJoinPolicy{data};
    const auto decide = [&](const std::string_view name) { return policy.decide(idOf(name), lobbies); };
    const auto lobbyOf = [&](const std::initializer_list<std::string_view> names) {
        const auto id = lobbies.create();
        for (const auto name : names) { REQUIRE(lobbies.seat(id, idOf(name))); }
        return id;
    };

    SECTION("a player whose friends aren't in a lobby waits in a new one")
    {
        befriend(data, {"anna", "boris"});
        REQUIRE(decide("anna") == JoinDecision{CreateLobby{}});
        lobbyOf({"clara"});
        REQUIRE(decide("anna") == JoinDecision{CreateLobby{}});
        REQUIRE(decide("unknown") == JoinDecision{CreateLobby{}});
    }

    SECTION("a player joins the lobby of the friends")
    {
        befriend(data, {"anna", "boris", "clara"});
        lobbyOf({"dmitri"});
        const auto id = lobbyOf({"anna"});
        REQUIRE(decide("boris") == JoinDecision{JoinLobby{id}});
        REQUIRE(lobbies.seat(id, idOf("boris")));
        REQUIRE(decide("clara") == JoinDecision{JoinLobby{id}});
    }

    SECTION("a player must be friends with everyone in the lobby")
    {
        befriend(data, {"anna", "boris"});
        befriend(data, {"anna", "clara"});
        lobbyOf({"anna", "boris"});
        REQUIRE(decide("clara") == JoinDecision{CreateLobby{}});
    }

    SECTION("friendship is mutual")
    {
        userByPlayerId(data, idOf("boris"))->get().add_friends(idOf("anna"));
        lobbyOf({"anna"});
        REQUIRE(decide("boris") == JoinDecision{CreateLobby{}});
        lobbyOf({"boris"});
        REQUIRE(decide("anna") == JoinDecision{CreateLobby{}});
    }

    SECTION("the fullest lobby of the friends goes first, then the oldest one")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri", "elena"});
        const auto oldest = lobbyOf({"boris"});
        const auto fullest = lobbyOf({"clara", "dmitri"});
        REQUIRE(decide("anna") == JoinDecision{JoinLobby{fullest}});
        REQUIRE(lobbies.seat(oldest, idOf("elena")));
        REQUIRE(decide("anna") == JoinDecision{JoinLobby{oldest}});
    }

    SECTION("a player is rejected when the lobby of the friends is full")
    {
        befriend(data, {"anna", "boris", "clara", "dmitri", "elena"});
        lobbyOf({"anna", "boris", "clara"});
        REQUIRE(decide("dmitri") == JoinDecision{RejectJoin{"party is full"}});
        const auto id = lobbyOf({"elena"});
        REQUIRE(decide("dmitri") == JoinDecision{JoinLobby{id}});
    }
}

TEST_CASE("lobbies")
{
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.store.data;
    for (const auto* name : {"anna", "boris", "clara", "dmitri", "elena", "fedor", "greta"}) { addUser(data, name); }

    SECTION("friend groups get separate lobbies")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        // the groups come in turns
        const auto clients = test.authAll({"anna", "dmitri", "boris", "elena", "clara", "fedor", "greta"});
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        const auto thirdTable = test.tableOf("greta");

        REQUIRE(std::size(server.tables) == 3);
        REQUIRE(server.lobbies->size() == 3);
        REQUIRE(firstTable != secondTable);
        REQUIRE(seatedIds(*firstTable) == idsOf({"anna", "boris", "clara"}));
        REQUIRE(seatedIds(*secondTable) == idsOf({"dmitri", "elena", "fedor"}));
        REQUIRE(seatedIds(*thirdTable) == idsOf({"greta"})); // nobody to play with
        REQUIRE(firstTable->phase() == TablePhase::Seated);
        REQUIRE(secondTable->phase() == TablePhase::Seated);
        REQUIRE(thirdTable->phase() == TablePhase::Lobby);
        for (const auto* client : clients) {
            REQUIRE(client->session.id != 0);
            REQUIRE(client->session.tableId == server.findTableByPlayer(client->id)->id);
        }

        // a player is told about the players of the lobby they join, and about those who join it afterwards
        const auto playersOf = [&](const std::string_view name) {
            const auto responses = received<AuthResponse>(test.clientOf(idOf(name)));
            REQUIRE(std::size(responses) == 1);
            REQUIRE(std::empty(responses.front().error()));
            return toSet(responses.front().players() | rv::transform(&PPlayer::player_id));
        };
        const auto joinedTo = [&](const std::string_view name) {
            const auto joined = received<PlayerJoined>(test.clientOf(idOf(name)));
            return toSet(joined | rv::transform(&PlayerJoined::player_id));
        };
        REQUIRE(playersOf("anna") == idsOf({"anna"}));
        REQUIRE(playersOf("boris") == idsOf({"anna", "boris"}));
        REQUIRE(playersOf("clara") == idsOf({"anna", "boris", "clara"}));
        REQUIRE(playersOf("fedor") == idsOf({"dmitri", "elena", "fedor"}));
        REQUIRE(playersOf("greta") == idsOf({"greta"}));
        REQUIRE(joinedTo("anna") == idsOf({"boris", "clara"}));
        REQUIRE(joinedTo("dmitri") == idsOf({"elena", "fedor"}));
        REQUIRE(std::empty(joinedTo("clara")));
        REQUIRE(std::empty(joinedTo("greta")));

        // nothing about a lobby reaches the players of another one
        for (const auto* client : clients) {
            for (const auto* other : clients) {
                if (server.findTableByPlayer(client->id) == server.findTableByPlayer(other->id)) { continue; }
                INFO(client->name << " is told about " << other->name);
                REQUIRE_FALSE(mentions(*client, *other));
            }
        }
    }

    SECTION("a player joins only a lobby of their friends")
    {
        befriend(data, {"anna", "boris"});
        befriend(data, {"anna", "clara"}); // clara isn't a friend of boris
        test.authAll({"anna", "boris", "clara"});
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "boris"}));
        REQUIRE(seatedIds(*test.tableOf("clara")) == idsOf({"clara"}));
        REQUIRE(std::empty(received<PlayerJoined>(test.clientOf(idOf("clara")))));
    }

    SECTION("a player logs in with the password into the lobby of the friends")
    {
        befriend(data, {"anna", "boris"});
        userByPlayerId(data, idOf("boris"))->get().set_password(hashPassword("secret"));
        test.auth("anna");
        auto& boris = test.connect("boris");

        test.send(boris, makeLoginRequest(boris, "wrong"));
        REQUIRE(boris.session.id == 0);
        REQUIRE_FALSE(std::empty(received<LoginResponse>(boris).back().error()));
        REQUIRE(std::empty(received<LoginResponse>(boris).back().players()));
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna"}));

        test.send(boris, makeLoginRequest(boris, "secret"));
        const auto response = received<LoginResponse>(boris).back();
        REQUIRE(std::empty(response.error()));
        REQUIRE(response.player_id() == boris.id);
        REQUIRE_FALSE(std::empty(response.auth_token()));
        REQUIRE(toSet(response.players() | rv::transform(&PPlayer::player_id)) == idsOf({"anna", "boris"}));
        REQUIRE(boris.session.tableId == test.tableOf("anna")->id);
        REQUIRE(seatedIds(*test.tableOf("anna")) == idsOf({"anna", "boris"}));
    }

    SECTION("a lobby takes three players at most")
    {
        befriend(data, {"anna", "boris", "clara", "greta"});
        userByPlayerId(data, idOf("greta"))->get().set_password(hashPassword("secret"));
        const auto clients = test.authAll({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        const auto inboxSizes = [&] {
            return clients
                | rv::transform([](const Client* client) { return std::size(client->inbox); })
                | rng::to_vector;
        };
        const auto sizes = inboxSizes();
        const auto requireUntouched = [&] {
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(
                server.lobbies->find(table->id)->players == std::vector{idOf("anna"), idOf("boris"), idOf("clara")});
            REQUIRE_FALSE(server.lobbies->findByPlayer(idOf("greta")));
            REQUIRE(std::size(server.tables) == 1);
            REQUIRE(inboxSizes() == sizes); // nobody is told about the fourth player
        };

        SECTION("the fourth player is rejected by the token")
        {
            const auto& greta = test.auth("greta");
            const auto responses = received<AuthResponse>(greta);
            REQUIRE(std::size(responses) == 1);
            REQUIRE(responses.front().error() == "party is full");
            REQUIRE(std::empty(responses.front().players()));
            REQUIRE(greta.session.id == 0);
            requireUntouched();
        }

        SECTION("the fourth player is rejected by the password")
        {
            auto& greta = test.connect("greta");
            test.send(greta, makeLoginRequest(greta, "secret"));
            const auto responses = received<LoginResponse>(greta);
            REQUIRE(std::size(responses) == 1);
            REQUIRE(responses.front().error() == "party is full");
            REQUIRE(std::empty(responses.front().player_id()));
            REQUIRE(std::empty(responses.front().auth_token()));
            REQUIRE(std::empty(responses.front().players()));
            REQUIRE(greta.session.id == 0);
            requireUntouched();
        }

        SECTION("the fourth player is rejected during the game as well")
        {
            test.readyCheck(clients);
            REQUIRE(table->phase() == TablePhase::Game);
            const auto gameSizes = inboxSizes();
            const auto& greta = test.auth("greta");
            REQUIRE(received<AuthResponse>(greta).front().error() == "party is full");
            REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
            REQUIRE(inboxSizes() == gameSizes);
        }

        SECTION("the seat of a player who left is free")
        {
            auto logout = makeFrom<Logout>(clients[0]->id);
            logout.set_auth_token(clients[0]->authToken);
            test.send(*clients[0], logout);
            REQUIRE(table->phase() == TablePhase::Lobby);
            const auto& greta = test.auth("greta");
            REQUIRE(std::empty(received<AuthResponse>(greta).front().error()));
            REQUIRE(seatedIds(*table) == idsOf({"boris", "clara", "greta"}));
            REQUIRE(table->phase() == TablePhase::Seated);
        }
    }

    SECTION("the limit of a lobby doesn't depend on the join policy")
    {
        // nobody is a friend of anybody: the policy alone decides who plays together
        server.joinPolicy = std::make_unique<FirstLobbyJoinPolicy>();
        test.authAll({"anna", "dmitri", "greta"});
        const auto table = test.tableOf("anna");
        REQUIRE(seatedIds(*table) == idsOf({"anna", "dmitri", "greta"}));

        const auto& boris = test.auth("boris");
        REQUIRE(received<AuthResponse>(boris).front().error() == "party is full");
        REQUIRE(boris.session.id == 0);
        REQUIRE(seatedIds(*table) == idsOf({"anna", "dmitri", "greta"}));
        REQUIRE(std::size(server.tables) == 1);
    }

    SECTION("a table is opened for its first player and closed when the last one leaves")
    {
        befriend(data, {"anna", "boris", "clara"});
        REQUIRE(std::empty(server.tables));
        const auto clients = test.authAll({"anna", "boris", "clara"});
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
        REQUIRE_FALSE(server.lobbies->findByPlayer(clients[0]->id));
        for (const auto* client : {clients[1], clients[2]}) {
            REQUIRE(received<PlayerLeft>(*client).back().player_id() == clients[0]->id);
            REQUIRE(received<DealFinished>(*client).back().is_game_over());
        }
        // nothing reaches the table from a connection that has left it
        const auto sizes = std::array{std::size(clients[1]->inbox), std::size(clients[2]->inbox)};
        test.send(*clients[0], makeReadyCheck(clients[0]->id, ReadyCheckState::REQUESTED));
        REQUIRE(std::array{std::size(clients[1]->inbox), std::size(clients[2]->inbox)} == sizes);

        logout(*clients[1]);
        REQUIRE(server.findTable(table->id) == table);
        logout(*clients[2]);
        REQUIRE(table->phase() == TablePhase::Closed);
        REQUIRE(std::empty(server.tables));
        REQUIRE(server.lobbies->size() == 0);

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
        const auto firstClients = test.authAll({"anna", "boris", "clara"});
        const auto secondClients = test.authAll({"dmitri", "elena", "fedor"});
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
        REQUIRE(std::size(data.games()) == 2);
        const auto requireStored = [&](const Table& table, const std::set<PlayerId>& ids, const PlayerId& declarer) {
            const auto game = pref::find(data.games(), table.gameId, &Game::id);
            REQUIRE(game);
            REQUIRE(std::size(game->get().deals()) == 1);
            const auto& deal = game->get().deals().Get(0);
            REQUIRE(toSet(deal.hands() | rv::keys) == ids);
            REQUIRE(toSet(deal.tricks() | rv::keys) == ids);
            REQUIRE(sum(deal.tricks() | rv::values) == 10);
            REQUIRE(std::size(deal.trick_history()) == 10);
            REQUIRE(deal.declarer_id() == declarer);
            for (const auto& id : ids) {
                const auto& games = userByPlayerId(std::as_const(data), id)->get().games();
                REQUIRE(std::size(games) == 1);
                REQUIRE(games.Get(0).id() == table.gameId);
            }
        };
        requireStored(first, firstIds, {});
        requireStored(second, secondIds, declarerId);

        requireNoLeaks();
    }

    SECTION("a message of a table doesn't reach or change another table")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        const auto firstClients = test.authAll({"anna", "boris", "clara"});
        const auto secondClients = test.authAll({"dmitri", "elena", "fedor"});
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
        const auto clients = test.authAll({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");

        SECTION("a player alone in a lobby can't start a game")
        {
            auto& greta = test.auth("greta");
            test.send(greta, makeReadyCheck(greta.id, ReadyCheckState::REQUESTED));
            REQUIRE(test.tableOf("greta")->phase() == TablePhase::Lobby);
            REQUIRE(server.store.gameId == 0);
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
            REQUIRE(server.store.gameId == 1);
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
        const auto clients = test.authAll({"anna", "boris", "clara"});
        const auto otherClients = test.authAll({"dmitri", "elena", "fedor"});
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
        const auto log = LogCapture{};
        const auto firstClients = test.authAll({"anna", "boris", "clara"});
        const auto secondClients = test.authAll({"dmitri", "elena", "fedor"});
        const auto firstTable = test.tableOf("anna");
        const auto secondTable = test.tableOf("dmitri");
        auto& first = *firstTable;
        auto& second = *secondTable;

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
        REQUIRE(linesOf[first.id] > 150);
        REQUIRE(linesOf[second.id] > 50);
    }

    SECTION("a player comes back to their table")
    {
        befriend(data, {"anna", "boris", "clara"});
        befriend(data, {"dmitri", "elena", "fedor"});
        const auto firstClients = test.authAll({"anna", "boris", "clara"});
        const auto secondClients = test.authAll({"dmitri", "elena", "fedor"});
        test.readyCheck(firstClients);
        const auto table = test.tableOf("anna");
        auto& stale = *firstClients[0];
        const auto secondSize = std::size(secondClients[0]->inbox);

        auto& anna = test.connect("anna");
        anna.authToken = stale.authToken;
        test.send(anna, makeAuthRequest(anna));

        REQUIRE(test.tableOf("anna") == table);
        REQUIRE(std::size(server.tables) == 2);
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
}

} // namespace pref
