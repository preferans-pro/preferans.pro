// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/logger.hpp"
#include "game_data.hpp"
#include "lobby.hpp"
#include "proto/pref.pb.h"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <boost/system.hpp>
#include <exec/async_scope.hpp>
#include <range/v3/all.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace pref {

using Hand = std::set<CardName>;

struct PlayerSession {
    using Id = std::uint64_t;

    Id id{}; // unique within the server, zero until the player is logged in
    std::string playerId;
    std::string playerName;
    TableId tableId{};
};

struct Player {
    using Id = PlayerId;
    using Name = PlayerName;

    using IdView = PlayerIdView;
    using NameView = PlayerNameView;

    Player() = default;
    Player(Id aId, Name aName, PlayerSession::Id aSessionId, const ChannelPtr& ch);

    Id id;
    Name name;
    PlayerSession::Id sessionId{};
    Connection conn;
    Hand hand;
    std::vector<CardName> playedCards;
    std::string bid;
    std::string whistingChoice;
    std::string howToPlayChoice;
    int tricksTaken{};
    ReadyCheckState readyCheckState = ReadyCheckState::NOT_REQUESTED;
    Offer offer = Offer::NO_OFFER;
    int offerTricks{};

    auto clear() -> void
    {
        hand.clear();
        playedCards.clear();
        bid.clear();
        whistingChoice.clear();
        howToPlayChoice.clear();
        tricksTaken = 0;
        readyCheckState = ReadyCheckState::NOT_REQUESTED;
        offer = Offer::NO_OFFER;
        offerTricks = 0;
    }
};

struct PlayedCard {
    Player::Id playerId;
    CardName name;
};

struct DealTrickCardEntry {
    Player::Id playerId;
    CardName card;
};

struct DealTrickEntry {
    std::vector<DealTrickCardEntry> plays;
    Player::Id winnerPlayerId;
};

enum class WhistingChoice {
    Pass,
    Whist,
    HalfWhist,
    PassWhist,
    PassPass,
};

struct Whister {
    Player::Id id;
    WhistingChoice choice = WhistingChoice::Pass;
    int tricksTaken{};
};

enum class ContractLevel {
    Six,
    Seven,
    Eight,
    Nine,
    Ten,
    Miser,
};

struct Declarer {
    Player::Id id;
    ContractLevel contractLevel = ContractLevel::Six;
    int tricksTaken{};
    bool isDownThreeTricks{};
};

struct Talon {
    std::size_t open{};
    CardName current;
    std::vector<CardName> cards;
    std::vector<CardName> discardedCards;

    auto clear() -> void
    {
        current.clear();
        cards.clear();
        discardedCards.clear();
        open = 0;
    }
};

[[nodiscard]] constexpr auto pickMinBid(int round, std::span<const std::string_view> values) noexcept
    -> std::string_view
{
    assert(not std::empty(values));
    return values[static_cast<std::size_t>(std::clamp(round, 0, static_cast<int>(std::size(values) - 1)))];
}

struct PassGame {
    static constexpr auto s_rounds = 3; // 1, 2, 3
    static constexpr auto s_progression = ProgressionArgs{.prog = Progression::Arithmetic, .first = 1, .step = 1};
    static constexpr auto s_minBids = std::array<std::string_view, 2>{PREF_SIX, PREF_SEVEN};
    int round{};
    bool now{};

    [[nodiscard]] constexpr auto minBid() const noexcept -> std::string_view
    { return pickMinBid(round, s_minBids); }

    auto update() -> void
    {
        now = true;
        if (round <= 1) {
            ++round;
        } else {
            round = s_rounds;
        }
    }

    auto resetRound() -> void
    { round = 0; }

    auto clear() -> void
    {
        now = false;
        // `round` is not reset between deals
    }
};

// The state of the table is derived from who sits at it and from its game
enum class TablePhase {
    Lobby, // waits for the players
    Seated, // all the players are in: ready check, or between the games
    Game,
    Closed, // the last player left
};

// A lobby and, once all the players are in, the table with its game. It owns all the state of one game, nothing of it
// is shared with the other tables.
struct Table {
    using Players = std::map<Player::Id, Player, std::less<>>;

    Table(
        const TableId aId,
        net::any_io_executor executor,
        GameStore& gameStore,
        const std::chrono::milliseconds pauseBetweenDeals)
        : id{aId}
        , ex{std::move(executor)}
        , store{gameStore}
        , dealPause{pauseBetweenDeals}
    {
    }

    [[nodiscard]] auto phase() const -> TablePhase;
    [[nodiscard]] auto isSeated(const PlayerSession& session) const -> bool;
    [[nodiscard]] auto whoseTurnId() const -> Player::IdView;
    [[nodiscard]] auto player(Player::IdView playerId) const -> Player&;
    [[nodiscard]] auto playerName(Player::IdView playerId) const -> Player::NameView;
    [[nodiscard]] auto areWhistersPass() const -> bool;
    [[nodiscard]] auto areWhistersWhist() const -> bool;
    [[nodiscard]] auto areWhistersPassAndWhist() const -> bool;
    [[nodiscard]] auto isHalfWhistAfterPass() const -> bool;
    [[nodiscard]] auto isPassAfterHalfWhist() const -> bool;
    [[nodiscard]] auto isWhistAfterHalfWhist() const -> bool;
    [[nodiscard]] auto countWhistingChoice(WhistingChoice choice) const -> std::ptrdiff_t;

    auto clear() -> void
    {
        talon.clear();
        trick.clear();
        lastTrick.clear();
        trickHistory.clear();
        pendingDealHands.clear();
        pendingDealTalon.clear();
        trump.clear();
        passGame.clear();
        isDeclarerFirstMiserTurn = false;
        isTrustCheckTieBreakPending = false;
        for (auto&& [_, p] : players) { p.clear(); }
    }

    TableId id{};
    net::any_io_executor ex;
    GameStore& store; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::chrono::milliseconds dealPause{};
    bool isClosed{};
    GameStage stage = GameStage::UNKNOWN;
    mutable Players players;
    Player::Id whoseTurnPlayerId;
    Talon talon;
    std::vector<CardName> lastTrick;
    std::vector<PlayedCard> trick;
    std::vector<DealTrickEntry> trickHistory;
    std::vector<std::pair<Player::Id, Hand>> pendingDealHands;
    std::vector<CardName> pendingDealTalon;
    std::string trump;
    PassGame passGame;
    Player::Id forehandId;
    std::vector<Player::Id> tableOrder;
    ScoreSheet scoreSheet;
    bool isDeclarerFirstMiserTurn{};
    bool isTrustCheckTieBreakPending{};

    std::int32_t gameId{};
    std::int32_t dealId{};
    std::int64_t gameStarted{};
    std::int32_t gameDuration{};
};

// Whoever works with a table across suspension points holds it, a closed table included
using TablePtr = std::shared_ptr<Table>;

struct Seat {
    TablePtr table;
    bool isNew{}; // the player has just sat down, otherwise they come back to their seat
};

// Everything the server runs: the persisted data, the lobby lookup, the join policy and the live tables.
// It owns the lifecycle of the tables: a table is opened for its first player and closed when the last one leaves.
struct Server {
    // `passwordCheckerExecutor` checks the passwords and `writerExecutor` writes the database, off the thread of the
    // tables; without them that work runs on `executor`
    Server(
        net::any_io_executor executor,
        GameStore gameStore,
        net::any_io_executor passwordCheckerExecutor = {},
        net::any_io_executor writerExecutor = {});
    Server(const Server&) = delete;
    Server(Server&&) = delete;
    auto operator=(const Server&) -> Server& = delete;
    auto operator=(Server&&) -> Server& = delete;
    ~Server() = default;

    [[nodiscard]] auto findTable(TableId tableId) const -> TablePtr;
    [[nodiscard]] auto findTableByPlayer(Player::IdView playerId) const -> TablePtr;
    [[nodiscard]] auto openTable() -> TablePtr;
    auto closeTable(Table& table) -> void;
    // The seat of the player, taken with `session` when they don't have one: the join policy picks the lobby
    [[nodiscard]] auto seat(const ChannelPtr& ch, Player::IdView playerId, PlayerSession& session)
        -> std::expected<Seat, std::string>;
    auto unseat(Table& table, Player::IdView playerId) -> void;
    [[nodiscard]] auto nextSessionId() -> PlayerSession::Id;
    // Writes the changes in the background, unless a write is already on its way: it writes again when it's done
    auto scheduleSave() -> void;
    // Closes the tables and writes the whole data
    auto shutdown() -> task<>;

    net::any_io_executor ex;
    net::any_io_executor passwordCheckerEx;
    net::any_io_executor writerEx;
    GameStore store;
    std::unique_ptr<LobbyDirectory> lobbies;
    std::unique_ptr<JoinPolicy> joinPolicy;
    std::map<TableId, TablePtr> tables;
    std::size_t maxTables = DefaultMaxTables;
    std::chrono::milliseconds dealPause = 3s;
    std::chrono::seconds reconnectTimeout = 60s;
    std::chrono::milliseconds saveDelay = 1s; // the changes made meanwhile go in the same write
    PlayerSession::Id lastSessionId{};
    bool isSaving{};
    bool isStopping{};
    exec::async_scope saves;
};

inline constexpr auto ToPlayerId = &Table::Players::value_type::first;
inline constexpr auto ToPlayer = &Table::Players::value_type::second;
inline constexpr auto TotalTricksPerDeal = 10;
using SeatingPermutation = std::array<std::size_t, NumberOfPlayers>;
inline constexpr auto ThreePlayerTablePermutations = std::array<SeatingPermutation, 6>{{
    {{0, 1, 2}},
    {{1, 0, 2}},
    {{2, 0, 1}},
    {{0, 2, 1}},
    {{1, 2, 0}},
    {{2, 1, 0}},
}};

[[nodiscard]] constexpr auto threePlayerTablePermutation(const std::size_t gameIndex) noexcept -> SeatingPermutation
{ return ThreePlayerTablePermutations[gameIndex % std::size(ThreePlayerTablePermutations)]; }

struct Beat {
    std::string_view candidate;
    std::string_view best;
    std::string_view leadSuit;
    std::string_view trump;
};

[[nodiscard]] auto beats(Beat beat) -> bool;

// `talonCard` is the open card of the talon, it leads the trick in a pass game
[[nodiscard]] auto decideTrickWinner(
    const std::vector<PlayedCard>& trick, std::string_view trump, CardNameView talonCard = {}) -> Player::Id;
// `scoreSheet` is the score of the game before the deal
[[nodiscard]] auto calculateDealScore(
    const ScoreSheet& scoreSheet, const Declarer& declarer, const std::vector<Whister>& whisters) -> DealScore;

// Handles a message of the connection `ch` that `session` belongs to
auto dispatchMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, std::optional<Message> msg)
    -> task<>;

auto createAcceptor(
    Server& server,
#ifdef PREF_SSL
    net::ssl::context ssl,
#endif // PREF_SSL
    net::ip::tcp::endpoint endpoint) -> task<>;

}; // namespace pref
