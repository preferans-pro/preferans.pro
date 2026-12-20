// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The server driven in-process, as the tests do it: connections are in-memory channels, the messages go through
// `dispatchMessage`, and whatever the server sends is collected per client (`TestServer`, `Client`)

#pragma once

#include "auth.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "lobby.hpp"
#include "server.hpp"
#include "table_id.hpp"
#include "transport.hpp"

#include <catch2/catch_all.hpp>
#include <exec/async_scope.hpp>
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

// A user is known by the name: "anna" has the ID "id-anna"
[[nodiscard]] inline auto idOf(const std::string_view name) -> PlayerId
{ return fmt::format("id-{}", name); }

// A user who has accepted the terms of use, as the players of the tests have, unless a test says otherwise
inline auto addUser(GameData& data, const std::string_view name) -> User&
{
    auto& user = *data.add_users();
    user.set_player_id(idOf(name));
    user.set_player_name(std::string{name});
    user.set_terms_accepted(true);
    return user;
}

// The users get a subscription (voice chat)
inline auto subscribe(GameData& data, const std::initializer_list<std::string_view> names) -> void
{
    for (const auto name : names) {
        auto user = userByPlayerId(data, idOf(name));
        REQUIRE(user);
        user->get().set_subscription(true);
    }
}

// Everyone with everyone
inline auto befriend(GameData& data, const std::initializer_list<std::string_view> names) -> void
{
    for (const auto lhs : names) {
        for (const auto rhs : names) {
            if (lhs < rhs) { REQUIRE(addFriends(data, idOf(lhs), idOf(rhs))); }
        }
    }
}

[[nodiscard]] inline auto idsOf(const std::initializer_list<std::string_view> names) -> std::set<PlayerId>
{ return names | rv::transform(idOf) | rng::to<std::set<PlayerId>>; }

template<typename Range>
[[nodiscard]] inline auto toSet(const Range& ids) -> std::set<PlayerId>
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
[[nodiscard]] inline auto received(const Client& client) -> std::vector<Method>
{
    // the name of the message is the name of its type, the one the client looks for: not only the one the server and
    // the tests agree on
    const auto typeName = std::string{Method{}.GetTypeName()};
    REQUIRE(methodName<Method>() == std::string_view{typeName}.substr(typeName.rfind('.') + 1));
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
[[nodiscard]] inline auto mentions(const Client& client, const Client& player) -> bool
{
    return rng::any_of(client.inbox, [&](const Message& msg) {
        return std::string_view{msg.payload()}.contains(std::string_view{player.name});
    });
}

[[nodiscard]] inline auto makeAuthRequest(const Client& client) -> AuthRequest
{
    auto result = AuthRequest{};
    result.set_player_id(client.id);
    result.set_auth_token(client.authToken);
    return result;
}

[[nodiscard]] inline auto makeLoginRequest(const Client& client, const std::string_view password) -> LoginRequest
{
    auto result = LoginRequest{};
    result.set_player_name(client.name);
    result.set_password(std::string{password});
    return result;
}

[[nodiscard]] inline auto makeSignUpRequest(const std::string_view name, const std::string_view password)
    -> SignUpRequest
{
    auto result = SignUpRequest{};
    result.set_player_name(std::string{name});
    result.set_password(std::string{password});
    return result;
}

template<typename Method>
[[nodiscard]] inline auto makeFrom(const Player::IdView playerId) -> Method
{
    auto result = Method{};
    result.set_player_id(std::string{playerId});
    return result;
}

[[nodiscard]] inline auto makeReadyCheck(
    const Player::IdView playerId,
    const ReadyCheckState state,
    const std::uint64_t roundId = 0,
    const std::vector<PlayerId>& roster = {}) -> ReadyCheck
{
    auto result = makeFrom<ReadyCheck>(playerId);
    result.set_state(state);
    result.set_round_id(roundId);
    for (const auto& id : roster) { result.add_roster_player_id(id); }
    return result;
}

[[nodiscard]] inline auto makePartyInvite(
    const Player::IdView fromId, const Player::IdView toId, const PartyInviteKind kind = PartyInviteKind::INVITE)
    -> PartyInvite
{
    auto result = PartyInvite{};
    result.set_from_player_id(std::string{fromId});
    result.set_to_player_id(std::string{toId});
    result.set_kind(kind);
    return result;
}

// The answer of the invited player
[[nodiscard]] inline auto makePartyInviteReply(
    const Player::IdView fromId, const Player::IdView toId, const PartyInviteState state) -> PartyInviteReply
{
    auto result = PartyInviteReply{};
    result.set_from_player_id(std::string{fromId});
    result.set_to_player_id(std::string{toId});
    result.set_state(state);
    return result;
}

[[nodiscard]] inline auto makeBidding(const Player::IdView playerId, const std::string_view bid) -> Bidding
{
    auto result = makeFrom<Bidding>(playerId);
    result.set_bid(std::string{bid});
    return result;
}

[[nodiscard]] inline auto makePlayCard(const Player::IdView playerId, const CardNameView card) -> PlayCard
{
    auto result = makeFrom<PlayCard>(playerId);
    result.set_card(std::string{card});
    return result;
}

[[nodiscard]] inline auto makeAudioSignal(const Player::IdView fromPlayerId, const Player::IdView toPlayerId)
    -> AudioSignal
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
        logger->set_level(spdlog::level::trace);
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
[[nodiscard]] inline auto loggedTableId(std::string_view message) -> std::optional<TableId>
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

// The passwords of the server of a test are checked when the test says so. What needs one checked (a login, a
// sign-up, a password that an administrator sets) is taken and then waits for that: the test has it between its
// beginning and its end for as long as it wants, whatever the machine is busy with. Made after the server of the
// test, which it leaves as it found it.
class HeldPasswords {
public:
    explicit HeldPasswords(Server& server)
        : m_server{server}
        , m_previous{std::exchange(server.passwordCheckerEx, m_checker.get_executor())}
    {
    }
    HeldPasswords(const HeldPasswords&) = delete;
    HeldPasswords(HeldPasswords&&) = delete;
    auto operator=(const HeldPasswords&) -> HeldPasswords& = delete;
    auto operator=(HeldPasswords&&) -> HeldPasswords& = delete;
    ~HeldPasswords()
    { m_server.passwordCheckerEx = std::move(m_previous); }

    // Checks the one password that the server waits for, or will wait for when it gets there. False when the server
    // asks for none in a minute: a test checks that rather than requires it, so that what it has begun still ends.
    [[nodiscard]] auto checkOne() -> bool
    { return m_checker.run_one_for(1min) == 1; }

private:
    Server& m_server;
    net::io_context m_checker;
    net::executor_work_guard<net::io_context::executor_type> m_guard = net::make_work_guard(m_checker);
    net::any_io_executor m_previous;
};

// The tables as the shared state has them: read directly, while the server idles
[[nodiscard]] inline auto tableById(const Server& server, const TableId tableId) -> TablePtr
{
    const auto it = server.shared.tables.find(tableId);
    return it != std::end(server.shared.tables) ? it->second : nullptr;
}

[[nodiscard]] inline auto tableByPlayer(const Server& server, const PlayerIdView playerId) -> TablePtr
{
    const auto tableId = server.shared.lobbies->findByPlayer(playerId);
    return tableId ? tableById(server, *tableId) : nullptr;
}

// The server without the sockets: the messages go straight to the dispatcher, on the game threads of the server
struct TestServer {
    // Without the password checker and the writer executors their work runs on the game threads. With one game
    // thread the pieces of the server take turns in the same order every time.
    explicit TestServer(
        net::any_io_executor passwordCheckerEx = {},
        net::any_io_executor writerEx = {},
        const std::uint32_t threads = 1)
        : pool{threads}
        , server{pool.get_executor(), GameStore{}, std::move(passwordCheckerEx), std::move(writerEx)}
    {
        server.dealPause = 0ms;
        server.clockRules.turn = 0ms; // no time control: a test that wants it sets it
        server.shared.standingsRefresh = 0ms; // a deal changes the standings at once
        server.botSamples = 3; // the practice bots think quickly: the tests are of the table, not of the bots
    }

    // Runs pieces of the server to the end and collects what it has sent to the clients.
    // Several pieces run as the messages of different connections do: they take turns where they wait.
    template<typename... Tasks>
    auto run(Tasks... work) -> void
    {
        stdx::sync_wait(stdx::when_all(stdx::starts_on(pool.get_scheduler(), std::move(work))...));
        for (auto& client : clients) { drain(client); }
    }

    // Starts a piece of the server and returns once it is on its way: it has run on the game thread to where it
    // first waits, so it is taken and counted, and whatever the test does next finds it begun. It may run on from
    // there: until `end`, the test reads only what is made for that (the atomics of the server), not the log, the
    // tables or the clients. `end` waits for the pieces of the scope and collects what they have sent.
    auto begin(ex::async_scope& scope, task<> work) -> void
    {
        scope.spawn(stdx::starts_on(pool.get_scheduler(), std::move(work)));
        run([]() -> task<> { co_return; }());
    }

    auto end(ex::async_scope& scope) -> void
    {
        stdx::sync_wait(scope.on_empty());
        for (auto& client : clients) { drain(client); }
    }

    // Runs the pieces of the server at once, on all the game threads there are, to the end
    auto runAll(std::vector<task<>> work) -> void
    {
        auto scope = ex::async_scope{};
        for (auto& piece : work) { scope.spawn(stdx::starts_on(pool.get_scheduler(), std::move(piece))); }
        stdx::sync_wait(scope.on_empty());
    }

    // Collects what the server has sent to the client
    static auto drain(Client& client) -> void
    {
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

    // A new connection of the user that presents a valid auth token. The client is an older one, which doesn't know of
    // spectators, unless a test says otherwise.
    auto auth(const std::string_view name, const bool supportsSpectators = false) -> Client&
    {
        auto& client = connect(name);
        client.authToken = bytes2hex(generateToken());
        // through the shared state, as the server adds one: a write of the store may be on its way meanwhile
        run(server.shared.addAuthToken(client.id, hashToken(hex2bytes(client.authToken))));
        auto request = makeAuthRequest(client);
        if (supportsSpectators) { request.mutable_client()->set_supports_spectators(true); }
        send(client, request);
        return client;
    }

    auto authAll(const std::initializer_list<std::string_view> names) -> std::vector<Client*>
    {
        auto result = std::vector<Client*>{};
        for (const auto name : names) { result.push_back(&auth(name)); }
        return result;
    }

    auto invite(Client& from, const Client& to) -> void
    { send(from, makePartyInvite(from.id, to.id)); }

    auto answer(const Client& from, Client& to, const PartyInviteState state) -> void
    { send(to, makePartyInviteReply(from.id, to.id, state)); }

    // The player invites a friend, who accepts
    auto join(Client& from, Client& to) -> void
    {
        invite(from, to);
        answer(from, to, PartyInviteState::INVITE_ACCEPTED);
    }

    // The players, friends of the first one, come and make a party: the first one invites the others
    auto party(const std::initializer_list<std::string_view> names) -> std::vector<Client*>
    {
        auto result = authAll(names);
        for (auto* client : result | rv::drop(1)) { join(*result.front(), *client); }
        return result;
    }

    auto findMatch(Client& client) -> void
    { send(client, makeFrom<FindMatch>(client.id)); }

    // What the client does when the server tells it that a seat is free in another match
    auto retryFindMatch(Client& client) -> void
    {
        auto request = makeFrom<FindMatch>(client.id);
        request.set_retry(true);
        send(client, request);
    }

    auto leaveParty(Client& client) -> void
    { send(client, makeFrom<LeaveParty>(client.id)); }

    // The players come and look for a match, each one alone: they get to one table
    auto match(const std::initializer_list<std::string_view> names) -> std::vector<Client*>
    {
        auto result = authAll(names);
        for (auto* client : result) { findMatch(*client); }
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
    { return tableByPlayer(server, idOf(name)); }

    // All the players are in: one requests the ready check, the others accept it
    auto readyCheck(const std::vector<Client*>& players, const std::size_t from = 0) -> void
    {
        auto roster = std::vector<PlayerId>{};
        if (std::size(players) == MaxPlayers) {
            for (const auto* player : players) { roster.push_back(player->id); }
            rng::sort(roster);
        }
        for (auto i = from; i < std::size(players); ++i) {
            using enum ReadyCheckState;
            const auto roundId
                = std::size(players) == MaxPlayers and i != 0 ? tableByPlayer(server, players[i]->id)->readyRoundId : 0;
            send(
                *players[i],
                makeReadyCheck(
                    players[i]->id, i == 0 ? REQUESTED : ACCEPTED, roundId, i == 0 ? roster : std::vector<PlayerId>{}));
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

    execpools::asio_thread_pool pool;
    Server server;
    std::deque<Client> clients;
};

[[nodiscard]] inline auto seatedIds(const Table& table) -> std::set<PlayerId>
{ return toSet(table.players | rv::keys); }

} // namespace pref
