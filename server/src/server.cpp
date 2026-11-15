// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "server.hpp"

#include "auth.hpp"
#include "common/common.hpp"
#include "common/time.hpp"
#include "game_data.hpp"
#include "proto/pref.pb.h"
#include "send_msg.hpp"
#include "serialization.hpp"
#include "transport.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/beast.hpp>
#include <exec/async_scope.hpp>
#include <exec/scope.hpp>
#include <range/v3/all.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <tuple>
#include <utility>
#include <variant>

namespace pref {
namespace {

[[nodiscard]] auto getTwoPassers(Table& table) -> std::array<std::reference_wrapper<Player>, 2>;
[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData;

auto setWhoseTurn(Table& table, const Player::IdView playerId) -> void
{
    assert(table.players.contains(playerId) and "turn player exists");
    table.whoseTurnPlayerId = std::string{playerId};
}

[[nodiscard]] auto sortedPartyIds(Table& table) -> std::vector<Player::Id>
{
    auto result = table.players | rv::keys | rng::to_vector;
    rng::sort(result);
    return result;
}

[[nodiscard]] auto nextPlayerInTableOrder(Table& table, const Player::IdView playerId) -> Player::IdView
{
    assert(std::size(table.tableOrder) == NumberOfPlayers and "table order exists");
    const auto it = rng::find(table.tableOrder, playerId);
    assert(it != std::end(table.tableOrder) and "player exists in table order");
    const auto nextIt = std::next(it);
    return nextIt != std::end(table.tableOrder) ? *nextIt : table.tableOrder.front();
}

auto setTableOrderForNewGame(Table& table) -> void
{
    assert(std::size(table.players) == NumberOfPlayers and "all players joined");
    const auto partyIds = sortedPartyIds(table);
    assert(table.gameId > 0 and "gameId is incremented before seating is decided");
    const auto permutation = threePlayerTablePermutation(static_cast<std::size_t>(table.gameId));
    table.tableOrder.clear();
    table.tableOrder.reserve(NumberOfPlayers);
    for (const auto index : permutation) { table.tableOrder.push_back(partyIds[index]); }
    PREF_D("{}, tableOrder: {}", PREF_V(table.id), table.tableOrder);
}

auto setForehandId(Table& table) -> void
{
    table.forehandId = table.whoseTurnId();
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.forehandId);
}

auto resetWhoseTurn(Table& table) -> void
{
    assert(std::size(table.tableOrder) == NumberOfPlayers and "table order exists");
    setWhoseTurn(table, table.tableOrder.front());
}

auto advanceWhoseTurn(Table& table) -> void
{
    setWhoseTurn(table, nextPlayerInTableOrder(table, table.whoseTurnId()));
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.whoseTurnId());
}

auto forehandsTurn(Table& table) -> void
{
    PREF_DD(table.id);
    setWhoseTurn(table, table.forehandId);
}

auto advanceWhoseTurn(Table& table, const GameStage stage) -> void
{
    using enum GameStage;
    PREF_D("{}, stage: {}", PREF_V(table.id), GameStage_Name(stage));
    advanceWhoseTurn(table);
    if (not rng::contains(std::array{BIDDING, TALON_PICKING, WITHOUT_TALON}, stage)) { return; }
    while (table.player(table.whoseTurnId()).bid == PREF_PASS) { advanceWhoseTurn(table); }
}

auto setNextDealTurn(Table& table) -> void
{
    table.forehandId = std::string{nextPlayerInTableOrder(table, table.forehandId)};
    setWhoseTurn(table, table.forehandId);
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.forehandId);
}

[[nodiscard]] auto decideTrickWinner(Table& table) -> Player::Id
{
    auto finishedTrick = DealTrickEntry{};
    finishedTrick.plays.reserve(std::size(table.trick) + (std::empty(table.talon.current) ? 0 : 1));
    for (const auto& playedCard : table.trick) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = playedCard.playerId,
                .card = playedCard.name,
            });
    }
    if (not std::empty(table.talon.current)) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = {},
                .card = table.talon.current,
            });
    }
    const auto winnerId = decideTrickWinner(table.trick, table.trump, table.talon.current);
    table.talon.current.clear();
    finishedTrick.winnerPlayerId = winnerId;
    table.trickHistory.push_back(std::move(finishedTrick));
    assert(std::size(table.trickHistory) <= TotalTricksPerDeal);
    const auto winnerName = table.playerName(winnerId);
    const auto tricksTaken = ++table.player(winnerId).tricksTaken;
    PREF_DD(table.id, winnerName, winnerId, tricksTaken);
    table.lastTrick = table.trick | rv::transform(&PlayedCard::name) | rng::to_vector;
    table.trick.clear();
    return winnerId;
}

[[nodiscard]] constexpr auto makeContractLevel(const std::string_view contract) noexcept -> ContractLevel
{
    using enum ContractLevel;
    if (contract.starts_with(PREF_SIX)) { return Six; }
    if (contract.starts_with(PREF_SEVEN)) { return Seven; }
    if (contract.starts_with(PREF_EIGHT)) { return Eight; }
    if (contract.starts_with(PREF_NINE)) { return Nine; }
    if (contract.starts_with(PREF_TEN)) { return Ten; }
    if (contract.starts_with(PREF_MIS)) { return Miser; }
    std::unreachable();
}

[[nodiscard]] constexpr auto contractPrice(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 2;
    case Seven: return 4;
    case Eight: return 6;
    case Nine: return 8;
    case Ten: [[fallthrough]];
    case Miser: return 10;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto declarerReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 6;
    case Seven: return 7;
    case Eight: return 8;
    case Nine: return 9;
    case Ten: return 10;
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto twoWhistersReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 4;
    case Seven: return 2;
    case Eight: [[fallthrough]];
    case Nine: return 1;
    case Ten: [[fallthrough]];
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto oneWhisterReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 2;
    case Seven:
    case Eight: [[fallthrough]];
    case Nine: return 1;
    case Ten: [[fallthrough]];
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto makeWhistingChoice(const std::string_view choice) noexcept -> WhistingChoice
{
    using enum WhistingChoice;
    assert(choice != PREF_CATCH and choice != PREF_TRUST);
    if (choice == PREF_WHIST) { return Whist; }
    if (choice == PREF_PASS) { return Pass; }
    if (choice == PREF_HALF_WHIST) { return HalfWhist; }
    if (choice == PREF_PASS_WHIST) { return PassWhist; }
    if (choice == PREF_PASS_PASS) { return PassPass; }
    std::unreachable();
}

[[nodiscard]] auto findPasserIds(Table& table) -> std::vector<Player::Id>
{ return players(table) | rv::filter(equalTo(PREF_PASS), &Player::bid) | rv::transform(&Player::id) | rng::to_vector; }

[[nodiscard]] constexpr auto isMiserOrTenGame(const Player& declarer) noexcept -> bool
{
    const auto contractLevel = makeContractLevel(declarer.bid);
    return contractLevel == ContractLevel::Miser or contractLevel == ContractLevel::Ten;
}

auto restartTrustCheckDecision(Table& table, const Player::IdView secondDefenderId) -> task<>
{
    const auto& [p0, p1] = getTwoPassers(table);
    auto& firstDefender = (p0.get().id == secondDefenderId) ? p1.get() : p0.get();
    table.isTrustCheckTieBreakPending = true;
    firstDefender.whistingChoice.clear();
    setWhoseTurn(table, firstDefender.id);
    co_await sendWhisting(table, firstDefender.id, firstDefender.whistingChoice);
    table.stage = GameStage::WHISTING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

[[nodiscard]] auto getTwoPassers(Table& table) -> std::array<std::reference_wrapper<Player>, 2>
{
    const auto whisterIds = findPasserIds(table);
    assert(std::size(whisterIds) == 2 and "there are two passers");
    const auto& w0 = whisterIds[0];
    const auto& w1 = whisterIds[1];
    assert(table.players.contains(w0) and table.players.contains(w1) and "whisters exist");
    return {table.players.at(w0), table.players.at(w1)};
}

[[nodiscard]] auto getOneOrTwoWhisters(Table& table) -> std::vector<std::reference_wrapper<Player>>
{
    const auto passers = getTwoPassers(table);
    auto result = passers // clang-format off
        | rv::filter([](const std::string_view choice) {
            return std::ranges::contains_subrange(choice, std::string_view{PREF_WHIST});
        }, &Player::whistingChoice)
        | rng::to_vector; // clang-format on
    assert(not std::empty(result) and std::size(result) <= 2);
    return result;
}

auto prepareNewSession(Server& server, Table& table, const Player::IdView playerId, PlayerSession& session) -> task<>
{
    PREF_I(
        "{}, {}, {}, {}{}",
        PREF_V(table.id),
        PREF_V(playerId),
        PREF_V(session.playerName),
        PREF_V(session.id),
        PREF_M(session.playerId));
    auto& player = table.player(playerId);
    player.sessionId = server.nextSessionId();
    session.id = player.sessionId;
    session.playerId = playerId;
    session.playerName = player.name; // keep the first connected player's name
    session.tableId = table.id;
    if (player.conn.reconnectTimer) { player.conn.cancelReconnectTimer(table.id); }
    // the channel might be already close
    if (player.conn.ch->is_open()) { co_await player.conn.closeStream(table.id); }
}

auto addCardToHand(Table& table, const Player::IdView playerId, const CardName& card) -> void
{
    assert(not table.player(playerId).hand.contains(card) and "card doesn't exists");
    table.player(playerId).hand.insert(card);
}

[[nodiscard]] auto makePlayerTurnData(Table& table) -> PlayerTurnData
{
    using enum GameStage;
    const auto playerId = table.whoseTurnId();
    auto canHalfWhist = false; // default;
    auto talon = CardsNames{};
    if (table.stage == TALON_PICKING) {
        assert((std::size(table.talon.cards) == 2) and "talon is two cards");
        talon = table.talon.cards;
    } else if (table.stage == WHISTING) {
        if (const auto contractLevel = makeContractLevel(getDeclarer(table).bid);
            contractLevel == ContractLevel::Six or contractLevel == ContractLevel::Seven) {
            const auto checkHalfWhist = [&](const Player& self, const Player& other) {
                return self.id == playerId and std::empty(self.whistingChoice) and other.whistingChoice == PREF_PASS;
            };
            if (const auto& [p0, p1] = getTwoPassers(table); checkHalfWhist(p0, p1) or checkHalfWhist(p1, p0)) {
                canHalfWhist = true;
            }
        }
    }
    return {
        std::string{playerId},
        table.stage,
        std::string{table.passGame.minBid()},
        canHalfWhist,
        table.passGame.round,
        talon};
}

[[nodiscard]] auto playerItByWhistingChoice(Table::Players& players, const WhistingChoice choice)
    -> Table::Players::iterator
{ // clang-format off
    auto it = rng::find_if(players, [&](const Player& player) {
        return not std::empty(player.whistingChoice) and makeWhistingChoice(player.whistingChoice) == choice;
    }, ToPlayer);
    assert(it != rng::end(players) and "player with the given choice exists");
    return it;
} // clang-format on

[[nodiscard]] auto playerByWhistingChoice(Table::Players& players, const WhistingChoice choice) -> Player&
{ return playerItByWhistingChoice(players, choice)->second; }

auto openCardsAndLetAnotherWhisterPlay(Table& table) -> task<>
{
    const auto& activeWhister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
    const auto& passiveWhister = playerByWhistingChoice(table.players, WhistingChoice::Pass);
    co_await sendOpenWhistPlay(table, activeWhister.id, passiveWhister.id);
    co_await sendDealCardsExcept(table, activeWhister.id, activeWhister.hand);
    co_await sendDealCardsExcept(table, passiveWhister.id, passiveWhister.hand);
}

auto reconnectPlayer(
    Server& server, Table& table, const ChannelPtr& ch, const Player::IdView playerId, PlayerSession& session) -> task<>
{
    co_await prepareNewSession(server, table, playerId, session);
    // the player may have been removed while the previous connection was being closed
    if (not table.isSeated(session)) { co_return; }
    auto& player = table.player(playerId);
    player.conn.replaceChannel(table.id, ch);
    PREF_DD(table.id, session.playerName, session.playerId, session.id);
    const auto players = pref::players(table);
    if (table.stage == GameStage::UNKNOWN) {
        const auto readyChecks = players
            | rv::filter(notEqualTo(ReadyCheckState::NOT_REQUESTED), &Player::readyCheckState)
            | rv::transform([](const Player& p) { return std::pair{p.id, p.readyCheckState}; })
            | rng::to_vector;
        for (auto&& [id, check] : readyChecks) { co_await sendReadyCheckToOne(table, ch, id, check); }
        co_return;
    }
    // TODO: combine all the messages in a batch
    // TODO: send SpeechBubble after reconnection
    // TODO: send Offer after reconnection
    co_await sendUserGames(table, player);
    co_await sendLadderToOne(table, ch);
    co_await sendTableOrderToOne(table, ch);
    co_await sendDealCardsFor(table, ch, playerId, player.hand | rng::to<Hand>);
    co_await sendForehand(table);
    co_await sendPlayerTurn(table, makePlayerTurnData(table));
    co_await sendPlayedCards(table, ch);
    const auto bids = players
        | rv::filter(rng::not_fn(rng::empty), &Player::bid)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.bid}; })
        | rng::to_vector;
    const auto choices = players
        | rv::filter(rng::not_fn(rng::empty), &Player::whistingChoice)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.whistingChoice}; })
        | rng::to_vector;

    const auto howToPlay = players
        | rv::filter(rng::not_fn(rng::empty), &Player::howToPlayChoice)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.howToPlayChoice}; })
        | rng::to_vector;
    for (auto&& [id, bid] : bids) { co_await sendBiddingToOne(table, ch, id, bid); }
    for (auto&& [id, whist] : choices) { co_await sendWhistingToOne(table, ch, id, whist); }
    for (auto&& [id, play] : howToPlay) { co_await sendHowToPlayToOne(table, ch, id, play); }
    if (rng::any_of(players, equalTo(PREF_OPENLY), &Player::howToPlayChoice)) {
        const auto& activeWhister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
        const auto& passiveWhister = playerByWhistingChoice(table.players, WhistingChoice::Pass);
        co_await sendOpenWhistPlayToOne(table, ch, activeWhister.id, passiveWhister.id);
        if (playerId == activeWhister.id) {
            co_await sendDealCardsFor(table, ch, passiveWhister.id, passiveWhister.hand);
        } else if (playerId == passiveWhister.id) {
            co_await sendDealCardsFor(table, ch, activeWhister.id, activeWhister.hand);
        } else {
            co_await sendDealCardsFor(table, ch, passiveWhister.id, passiveWhister.hand);
            co_await sendDealCardsFor(table, ch, activeWhister.id, activeWhister.hand);
        }
    }
    if (table.passGame.now and (table.talon.open < std::size(table.talon.cards))) {
        co_await sendOpenTalonToOne(table, ch);
    }
    if (table.stage == GameStage::PLAYING) {
        if (const auto declarerId = findDeclarerId(table); declarerId) {
            const auto isMiser = table.player((*declarerId).get()).bid.contains(PREF_MIS);
            if (isMiser) { co_await sendMiserCards(table); }
        }
    }
    co_await sendGameState(table, ch);
}

auto maybeAddTalonToHand(Table& table) -> void
{
    if (table.stage != GameStage::TALON_PICKING) { return; }
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    for (const auto& card : table.talon.cards) { addCardToHand(table, table.whoseTurnId(), card); }
}

[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData
{
    maybeAddTalonToHand(table);
    return makePlayerTurnData(table);
}

auto removeCardFromHand(Table& table, const Player::IdView playerId, CardName card) -> void
{
    assert(table.player(playerId).hand.contains(card) and "card exists");
    table.player(playerId).hand.erase(card);
    table.player(playerId).playedCards.push_back(std::move(card));
}

auto dealCards(Table& table) -> task<>
{
    ++table.dealId;
    const auto suits = std::array{PREF_SPADES, PREF_DIAMONDS, PREF_CLUBS, PREF_HEARTS};
    const auto ranks
        = std::array{PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};
    const auto toCard = [](const auto& card) {
        const auto& [rank, suit] = card;
        return fmt::format("{}" PREF_OF_ "{}", rank, suit);
    };
    const auto deck = rv::cartesian_product(ranks, suits)
        | rv::transform(toCard)
        | rng::to_vector
        | rng::actions::shuffle(std::mt19937{std::invoke(std::random_device{})});
    const auto chunks = deck | rv::chunk(10);
    const auto hands = chunks | rv::take(NumberOfPlayers) | rng::to_vector;
    table.talon.cards = chunks | rv::drop(NumberOfPlayers) | rv::join | rng::to_vector;
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    assert((std::size(table.players) == NumberOfPlayers) and (std::size(hands) == NumberOfPlayers));
    for (auto&& [playerId, hand] : rv::zip(table.tableOrder, hands)) {
        table.player(playerId).hand = hand | rng::to<Hand>;
    }
    table.pendingDealHands = table.tableOrder
        | rv::transform([&](const auto& playerId) { return std::pair{playerId, table.player(playerId).hand}; })
        | rng::to_vector;
    table.pendingDealTalon = table.talon.cards;
    PREF_D("{}, talon: {}", PREF_V(table.id), table.talon.cards);
    const auto channels = table.tableOrder
        | rv::transform([&](const auto& playerId) { return std::pair{table.player(playerId).conn.ch, playerId}; })
        | rng::to_vector;
    assert((std::size(channels) == NumberOfPlayers) and (std::size(hands) == NumberOfPlayers));
    for (auto&& [ch_id, hand] : rv::zip(channels, hands)) {
        const auto& [ch, id] = ch_id;
        co_await sendDealCardsFor(table, ch, id, hand | rng::to<Hand>);
    }
}

auto clearGameState(Table& table) -> void
{
    table.clear();
    table.stage = GameStage::UNKNOWN;
    table.whoseTurnPlayerId.clear();
    table.forehandId = {};
    table.tableOrder.clear();
    table.scoreSheet = {};
    table.gameStarted = {};
    table.gameDuration = {};
    table.dealId = {};
}

// The game of the table, if any, is over: the state is dropped at once, before anyone else can act on it
auto removePlayer(Server& server, Table& table, Player::Id playerId) -> task<>
{
    assert(table.players.contains(playerId) and "player exists");
    PREF_DD(table.id, playerId);
    auto dealFinished = makeDealFinished(table.scoreSheet, {}, {}, true);
    server.unseat(table, playerId);
    clearGameState(table);
    co_await sendPlayerLeft(table, std::move(playerId));
    co_await sendToAll(table, std::move(dealFinished));
}

// Waits for the player to come back and removes them otherwise.
// The table is held: it may be closed in the meantime.
auto disconnected(Server& server, const TablePtr tablePtr, const PlayerSession session) -> task<>
{
    auto& table = *tablePtr;
    const auto& playerId = session.playerId;
    PREF_DD(table.id, playerId);
    if (not table.isSeated(session)) { co_return; }
    auto& player = table.player(playerId);
    if (not player.conn.reconnectTimer) { player.conn.reconnectTimer.emplace(player.conn.ch->get_executor()); }
    player.conn.reconnectTimer->expires_after(server.reconnectTimeout);
    if (const auto [error] = co_await player.conn.reconnectTimer->async_wait(); error) {
        if (error != net::error::operation_aborted) { PREF_DW(table.id, error); }
        co_return;
    }
    // the player may have come back or left while the timer was firing
    if (not table.isSeated(session)) { co_return; }
    co_await removePlayer(server, table, playerId);
}

using TrickComparator = std::function<bool(int, int)>;
[[nodiscard]] constexpr auto compareTricks(const ContractLevel level) -> TrickComparator
{ return level == ContractLevel::Miser ? TrickComparator{std::less_equal{}} : TrickComparator{std::greater_equal{}}; }

template<std::ranges::input_range Range, typename Pred>
[[nodiscard]] auto allPoolsSatisfy(const Range& pools, Pred pred) -> bool
{ return rng::all_of(pools, pred); }

struct DistributedPoolScore {
    std::map<Player::Id, std::int32_t> pools;
    FinalWhists whists;
    std::int32_t dump{};
};

auto distributePoolValue(
    std::map<Player::Id, std::int32_t>& currentPool,
    const Player::IdView scorePlayerId,
    const int value,
    const std::span<const Player::Id> opponentIds) -> DistributedPoolScore
{
    assert(currentPool.contains(std::string{scorePlayerId}) and "score player exists");
    assert(value >= 0 and "distributed pool score is non-negative");
    assert(rng::all_of(opponentIds, [&](const Player::Id& opponentId) { return opponentId != scorePlayerId; }));
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");

    auto result = DistributedPoolScore{};
    auto remaining = value;
    while (remaining > 0) {
        if (currentPool.at(std::string{scorePlayerId}) < ScoreTarget) {
            ++result.pools[std::string{scorePlayerId}];
            ++currentPool.at(std::string{scorePlayerId});
            --remaining;
            continue;
        }

        const auto recipientIt = rng::max_element(opponentIds, std::less<>{}, [&](const Player::Id& playerId) {
            return currentPool.at(playerId) < ScoreTarget ? currentPool.at(playerId) : -1;
        });
        if (recipientIt == std::end(opponentIds) or currentPool.at(*recipientIt) >= ScoreTarget) { break; }

        ++result.pools[*recipientIt];
        result.whists[*recipientIt] += 10;
        ++currentPool.at(*recipientIt);
        --remaining;
    }

    result.dump = -remaining;
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");
    return result;
}

[[maybe_unused]] auto hasDeclarerFulfilledContract(Table& table) -> bool
{
    return findDeclarerId(table)
        .transform([&](const Player::Id& declarerId) {
            const auto& declarer = table.players.at(declarerId);
            const auto contractLevel = makeContractLevel(declarer.bid);
            return compareTricks(contractLevel)(declarer.tricksTaken, declarerReqTricks(contractLevel));
        })
        .value_or(false);
}

auto updateScoreSheetForDeal(Table& table, const bool isDownThreeTricks) -> ScoreSheet
{
    auto lastDealScoreSheet = ScoreSheet{};
    findDeclarerId(table) | OnValue([&](const Player::Id& declarerId) {
        const auto& declarerPlayer = table.players.at(declarerId);
        const auto declarer = Declarer{
            .id = declarerId,
            .contractLevel = makeContractLevel(declarerPlayer.bid),
            .tricksTaken = declarerPlayer.tricksTaken,
            .isDownThreeTricks = isDownThreeTricks,
        };
        auto whisters = std::vector<Whister>{};
        for (const auto& passerPlayer : getTwoPassers(table)) {
            whisters.emplace_back(
                passerPlayer.get().id,
                makeWhistingChoice(passerPlayer.get().whistingChoice),
                passerPlayer.get().tricksTaken);
        }
        for (const auto& [id, entry] : calculateDealScore(table.scoreSheet, declarer, whisters)) {
            table.scoreSheet[id].dump.push_back(entry.dump);
            table.scoreSheet[id].pool.push_back(entry.pool);
            lastDealScoreSheet[id].dump.push_back(entry.dump);
            lastDealScoreSheet[id].pool.push_back(entry.pool);
            for (const auto& [targetId, whist] : entry.whists) {
                table.scoreSheet[id].whists[targetId].push_back(whist);
                lastDealScoreSheet[id].whists[targetId].push_back(whist);
            }
        }
    }) | OnNone([&] { // PassGame
        const auto players = pref::players(table);
        const auto minTricksTaken = rng::min(players | rv::transform(&Player::tricksTaken));
        auto currentPool = players
            | rv::transform([&](const Player& player) {
                               return std::pair{player.id, sum(table.scoreSheet[player.id].pool)};
                           })
            | rng::to<std::map<Player::Id, std::int32_t>>;
        for (const auto& player : players) {
            assert(table.passGame.now);
            assert(table.passGame.round != 0);
            if (const auto price = progressionTerm(table.passGame.round, PassGame::s_progression);
                player.tricksTaken == 0) {
                const auto opponentIds = table.tableOrder | rv::filter(notEqualTo(player.id)) | rng::to_vector;
                const auto distributed = distributePoolValue(currentPool, player.id, price, opponentIds);
                for (const auto& [playerId, pool] : distributed.pools) {
                    table.scoreSheet[playerId].pool.push_back(pool);
                    lastDealScoreSheet[playerId].pool.push_back(pool);
                }
                for (const auto& [targetId, whist] : distributed.whists) {
                    table.scoreSheet[player.id].whists[targetId].push_back(whist);
                    lastDealScoreSheet[player.id].whists[targetId].push_back(whist);
                }
                table.scoreSheet[player.id].dump.push_back(distributed.dump);
                lastDealScoreSheet[player.id].dump.push_back(distributed.dump);
            } else {
                const auto dump = (player.tricksTaken - minTricksTaken) * price;
                table.scoreSheet[player.id].dump.push_back(dump);
                lastDealScoreSheet[player.id].dump.push_back(dump);
            }
        }
    });
    return lastDealScoreSheet;
}

auto dealFinished(Table& table, const bool isDownThreeTricks) -> task<bool>
{
    const auto declarerId
        = findDeclarerId(table).transform([](const Player::Id& id) { return std::string{id}; }).value_or("");
    const auto contract = std::empty(declarerId) ? std::string{} : table.players.at(declarerId).bid;
    const auto decisions = players(table)
        | rv::transform([&](const Player& player) {
                               auto choice = std::string{};
                               if (not declarerId.empty() and player.id == declarerId) {
                                   choice = contract;
                               } else if (not std::empty(player.whistingChoice)) {
                                   choice = player.whistingChoice;
                               } else if (not std::empty(player.bid)) {
                                   choice = player.bid;
                               }
                               return std::pair{player.id, choice};
                           })
        | rng::to_vector;
    const auto tricks = players(table)
        | rv::transform([](const Player& player) { return std::pair{player.id, player.tricksTaken}; })
        | rng::to_vector;
    addOrUpdateGameDeal(
        table.store,
        table.gameId,
        table.dealId,
        table.pendingDealHands,
        table.pendingDealTalon,
        table.talon.discardedCards);

    table.gameDuration = pref::durationInSec(table.gameStarted);
    PREF_I("{}, gameId: {} duration: {}", PREF_V(table.id), table.gameId, formatDuration(table.gameDuration));
    const auto lastDealScoreSheet = updateScoreSheetForDeal(table, isDownThreeTricks);
    const auto finalResult = calculateFinalResult(makeFinalScore(table.scoreSheet));
    auto playerDealScores = std::vector<std::pair<Player::Id, DealPlayerScore>>{};
    auto lastDealMmr = std::map<Player::Id, std::int32_t>{};
    for (const auto& [playerId, score] : table.scoreSheet) {
        auto prevPool = 0;
        auto prevDump = 0;
        auto prevWhists = 0;
        auto prevMmr = 0;
        userByPlayerId(table.store, playerId) | OnValue([&](const User& user) {
            const auto gameIt = rng::find(user.games(), table.gameId, &UserGame::id);
            if (gameIt == rng::end(user.games())) { return; }
            prevPool = gameIt->pool();
            prevDump = gameIt->dump();
            prevWhists = gameIt->whists();
            prevMmr = gameIt->mmr();
        });

        PREF_DD(table.id, playerId, score.dump, score.pool);
        auto totalWhists = 0;
        for (const auto& [id, whists] : score.whists) {
            PREF_D("{}, whists: {} -> {}", PREF_V(table.id), whists, id);
            totalWhists += rng::accumulate(whists, 0);
        }
        const auto totalPool = rng::accumulate(score.pool, 0);
        const auto totalDump = rng::accumulate(score.dump, 0);
        const auto totalMmr = finalResult.at(playerId);
        auto dealScore = DealPlayerScore{};
        dealScore.set_pool(totalPool - prevPool);
        dealScore.set_dump(totalDump - prevDump);
        dealScore.set_whists(totalWhists - prevWhists);
        dealScore.set_mmr(totalMmr - prevMmr);
        lastDealMmr.emplace(playerId, totalMmr - prevMmr);
        playerDealScores.emplace_back(playerId, std::move(dealScore));
        table.store.recordUserGame(
            playerId, makeUserGame(table.gameId, table.gameDuration, totalPool, totalDump, totalWhists, totalMmr));
    }
    const auto& deal = addOrUpdateGameDealResult(
        table.store,
        table.gameId,
        table.dealId,
        declarerId,
        contract,
        decisions,
        tricks,
        playerDealScores,
        table.trickHistory);
    table.store.recordDeal(table.gameId, deal);
    PREF_DD(table.id, finalResult);
    table.store.save();
    co_await sendUserGames(table);
    co_await sendLadder(table);
    const auto pools = table.scoreSheet
        | rv::values
        | rv::transform(&Score::pool)
        | rv::transform([](const auto& pool) { return rng::accumulate(pool, 0); });
    const auto isGameOver = allPoolsSatisfy(pools, [](const std::int32_t pool) { return pool == ScoreTarget; });
    PREF_DD(table.id, isGameOver, pools);
    co_await sendDealFinished(table, lastDealMmr, lastDealScoreSheet, isGameOver);
    table.clear();
    co_return isGameOver;
}

auto updateStageGame(Table& table) -> void
{
    const auto bids = players(table) | rv::transform(&Player::bid);
    const auto passCount = rng::count(bids, std::string_view{PREF_PASS});
    const auto activeCount = rng::count_if(bids, [](auto&& bid) { return not std::empty(bid) and bid != PREF_PASS; });
    if (std::cmp_equal(passCount, WhistersCount) and std::cmp_equal(activeCount, DeclarerCount)) {
        const auto& contract = *rng::find_if(bids, notEqualTo(PREF_PASS));
        table.stage = contract.contains(PREF_WT) ? GameStage::WITHOUT_TALON : GameStage::TALON_PICKING;
        return;
    }
    if (std::cmp_equal(passCount, NumberOfPlayers)) {
        table.passGame.update();
        table.stage = GameStage::PLAYING;
        return;
    }
    table.stage = GameStage::BIDDING;
}

auto startGame(Table& table) -> task<>
{
    assert(std::size(table.players) == NumberOfPlayers);
    // TODO: use UTC on the server and local time zone on the client
    table.gameStarted = localTimeSinceEpochInSec();
    table.gameId = table.store.nextGameId();
    table.dealId = 0;
    PREF_I(
        "{}, gameId: {} started: {} {}",
        PREF_V(table.id),
        table.gameId,
        formatDate(table.gameStarted),
        formatTime(table.gameStarted));
    for (const auto& id : table.players | rv::keys) {
        table.store.recordUserGame(id, makeUserGame(table.gameId, GameType::RANKED, table.gameStarted));
    }
    table.store.save();
    setTableOrderForNewGame(table);
    resetWhoseTurn(table);
    setForehandId(table);
    co_await sendTableOrder(table);
    co_await dealCards(table);
    co_await sendForehand(table);
    table.stage = GameStage::BIDDING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

[[nodiscard]] auto toServerAuthToken(const std::string_view authToken) -> std::string
{ return hashToken(hex2bytes(authToken)); }

[[nodiscard]] auto generateClientAuthToken() -> std::string
{ return bytes2hex(generateToken()); }

auto handleLoginRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    auto loginRequest = makeMethod<LoginRequest>(msg);
    if (not loginRequest) { co_return PlayerSession{}; }
    auto session = PlayerSession{};
    auto& playerName = *loginRequest->mutable_player_name();
    auto& store = server.store;
    PREF_DD(playerName);
    auto isValid = false;
    if (auto hash = playerPasswordHash(store, playerName)) {
        // Argon2 takes tens of milliseconds and 64 MiB: the other tables don't wait for it.
        // The checker gets copies: the data may change meanwhile.
        isValid = co_await runOn(
            server.passwordCheckerEx, server.ex, [password = loginRequest->password(), hash = std::string{*hash}] {
                return verifyPassword(password, hash);
            });
    }
    if (not isValid) {
        auto error = fmt::format("unknown {} or wrong password", PREF_V(playerName));
        PREF_DW(error);
        co_await sendLoginError(ch, std::move(error));
        co_return session;
    }
    assert(userPlayerId(store, playerName));
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    const auto playerId = *userPlayerId(store, playerName);
    session.playerName = std::move(playerName);
    auto seat = server.seat(ch, playerId, session);
    if (not seat) {
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        co_await sendLoginError(ch, std::move(seat.error()));
        co_return PlayerSession{};
    }
    auto& table = *seat->table;
    auto authToken = generateClientAuthToken();
    store.addAuthToken(playerId, toServerAuthToken(authToken));
    server.store.save();
    PREF_DD(table.id, session.playerName, playerId);
    co_await sendLoginResponse(table, ch, playerId, std::move(authToken));
    if (not seat->isNew) {
        co_await reconnectPlayer(server, table, ch, playerId, session);
        co_return session;
    }
    co_await sendPlayerJoined(table, session);
    co_await sendUserGames(table);
    co_await sendLadder(table);
    co_return session;
}

auto handleAuthRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    const auto authRequest = makeMethod<AuthRequest>(msg);
    if (not authRequest) { co_return PlayerSession{}; }
    auto session = PlayerSession{};
    const auto playerId = authRequest->player_id();
    const auto& store = server.store;
    if (not verifyPlayerIdAndAuthToken(store, playerId, toServerAuthToken(authRequest->auth_token()))) {
        auto error = fmt::format("unknown {} or wrong auth token", PREF_V(playerId));
        PREF_DW(error);
        co_await sendAuthError(ch, std::move(error));
        co_return session;
    }
    assert(userByPlayerId(store, playerId));
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    const auto playerName = userByPlayerId(store, playerId)->get().player_name();
    session.playerName = playerName;
    auto seat = server.seat(ch, playerId, session);
    if (not seat) {
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        co_await sendAuthError(ch, std::move(seat.error()));
        co_return PlayerSession{};
    }
    auto& table = *seat->table;
    PREF_DD(table.id, playerName, playerId);
    co_await sendAuthResponse(table, ch, playerName);
    if (not seat->isNew) {
        co_await reconnectPlayer(server, table, ch, playerId, session);
        co_return session;
    }
    co_await sendPlayerJoined(table, session);
    co_await sendUserGames(table);
    co_await sendLadder(table);
    co_return session;
}

// A message acts on the table of the connection it came from: one that names a player of another table is dropped
template<typename Method>
[[nodiscard]] auto makeTableMethod(const Table& table, const Message& msg) -> std::optional<Method>
{
    auto result = makeMethod<Method>(msg);
    if (result and not table.players.contains(result->player_id())) {
        PREF_W("{}, error: {} names a player who is not at the table", PREF_V(table.id), msg.method());
        return {};
    }
    return result;
}

auto handleLogout(Server& server, Table& table, const Message& msg) -> task<>
{
    auto logout = makeTableMethod<Logout>(table, msg);
    if (not logout) { co_return; }
    auto& playerId = *logout->mutable_player_id();
    PREF_DD(table.id, playerId);
    server.store.revokeAuthToken(playerId, toServerAuthToken(logout->auth_token()));
    server.store.save();
    co_await removePlayer(server, table, std::move(playerId));
}

auto handleReadyCheck(Table& table, const Message& msg) -> task<>
{
    const auto readyCheck = makeTableMethod<ReadyCheck>(table, msg);
    if (not readyCheck) { co_return; }
    const auto playerId = readyCheck->player_id();
    const auto state = readyCheck->state();
    PREF_D("{}, {}, state: {}", PREF_V(table.id), PREF_V(playerId), ReadyCheckState_Name(state));
    if (state == ReadyCheckState::REQUESTED) {
        for (auto& readyCheckState : players(table) | rv::transform(&Player::readyCheckState)) {
            readyCheckState = ReadyCheckState::NOT_REQUESTED;
        }
    }
    table.player(playerId).readyCheckState = (state == ReadyCheckState::REQUESTED) ? ReadyCheckState::ACCEPTED : state;
    const auto isEveryoneReady = [&] {
        return std::size(table.players) == NumberOfPlayers
            and rng::all_of(players(table), equalTo(ReadyCheckState::ACCEPTED), &Player::readyCheckState);
    };
    // Decided before the message is forwarded: the players may answer at the same moment,
    // and only the answer that completes the check starts the game
    const auto isCheckCompleted = isEveryoneReady();
    co_await forwardToAllExcept(table, msg, playerId);
    if (isCheckCompleted and isEveryoneReady()) { co_await startGame(table); }
}

auto handleBidding(Table& table, const Message& msg) -> task<>
{
    auto bidding = makeTableMethod<Bidding>(table, msg);
    if (not bidding) { co_return; }
    const auto playerId = bidding->player_id();
    auto& bid = *bidding->mutable_bid();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, bid);
    table.player(playerId).bid = std::move(bid);
    co_await forwardToAllExcept(table, msg, playerId);
    updateStageGame(table);
    if (table.passGame.now) { co_await sendOpenTalon(table); }
    advanceWhoseTurn(table, table.stage);
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto startPlayingFromForehand(Table& table) -> task<>;
auto finishDeal(Table& table, bool isDownThreeTricks = false) -> task<>;

auto handleDiscardTalon(Table& table, const Message& msg) -> task<>
{
    auto discardTalon = makeTableMethod<DiscardTalon>(table, msg);
    if (not discardTalon) { co_return; }
    const auto playerId = discardTalon->player_id();
    auto& declarer = table.player(playerId);
    if (const auto isDownThreeTricks = discardTalon->bid() == PREF_PASS; isDownThreeTricks) {
        declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid)) - 3;
        assert(declarer.tricksTaken >= 3 and declarer.tricksTaken <= 7);
        for (auto& p : players(table)) {
            if (p.bid == playerId) { continue; }
            p.whistingChoice = PREF_PASS;
        }
        co_await finishDeal(table, true);
        co_return;
    }
    declarer.bid = std::move(*discardTalon->mutable_bid());
    const auto& bid = declarer.bid;
    for (auto& card : *discardTalon->mutable_cards()) {
        table.talon.discardedCards.push_back(card);
        removeCardFromHand(table, playerId, std::move(card));
    }
    auto& discardedCards = table.talon.discardedCards;
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, discardedCards, bid);
    table.trump = getTrump(bid);
    co_await sendBidding(table, playerId, bid); // final bid
    table.stage = bid.contains(PREF_SIX) and bid.contains(PREF_SPADE) ? GameStage::PLAYING : GameStage::WHISTING;
    if (table.stage == GameStage::PLAYING) { // Stalingrad
        for (auto& p : getTwoPassers(table)) {
            p.get().whistingChoice = PREF_WHIST;
            co_await sendWhisting(table, p.get().id, p.get().whistingChoice);
        }
        co_await startPlayingFromForehand(table);
        co_return;
    }
    advanceWhoseTurn(table);
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handlePingPong(const Message& msg, const ChannelPtr& ch) -> task<>
{
    const auto pingPong = makeMethod<PingPong>(msg);
    if (not pingPong) { co_return; }
    co_await sendPingPong(msg, ch);
}

auto finishDeal(Table& table, const bool isDownThreeTricks) -> task<>
{
    const auto isGameOver = co_await dealFinished(table, isDownThreeTricks);
    PREF_DD(table.id, isGameOver);
    if (isGameOver) {
        clearGameState(table);
        co_return;
    }
    const auto gameId = table.gameId;
    co_await sleepFor(table.dealPause, table.ex);
    // a player may have left during the pause: that game is over
    if (table.stage == GameStage::UNKNOWN or table.gameId != gameId) { co_return; }
    co_await dealCards(table);
    setNextDealTurn(table);
    co_await sendForehand(table);
    table.stage = GameStage::BIDDING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto updateDeclarerTakenTricks(Table& table) -> void
{
    auto& declarer = getDeclarer(table);
    declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid));
}

auto openCards(Table& table) -> task<>
{
    const auto& [p0, p1] = getTwoPassers(table);
    co_await sendDealCardsExcept(table, p0.get().id, p0.get().hand);
    co_await sendDealCardsExcept(table, p1.get().id, p1.get().hand);
}

auto startPlayingFromForehand(Table& table) -> task<>
{
    forehandsTurn(table);
    table.stage = GameStage::PLAYING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handleHowToPlayChoice(Table& table, Player& player) -> task<>
{
    if (player.howToPlayChoice == PREF_OPENLY) { co_await openCardsAndLetAnotherWhisterPlay(table); }
    co_await startPlayingFromForehand(table);
}

auto handleWhisting(Table& table, const Message& msg) -> task<>
{
    using enum WhistingChoice;
    using enum GameStage;
    const auto whisting = makeTableMethod<Whisting>(table, msg);
    if (not whisting) { co_return; }
    const auto playerId = whisting->player_id();
    const auto choice = whisting->choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    table.player(playerId).whistingChoice += choice; // Pass + Whist, Pass + Pass, etc.
    co_await forwardToAllExcept(table, msg, playerId);
    if (table.isHalfWhistAfterPass()) {
        advanceWhoseTurn(table); // skip declarer
        advanceWhoseTurn(table);
        table.stage = WHISTING;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    if (table.isWhistAfterHalfWhist()) {
        {
            auto& whister = playerByWhistingChoice(table.players, HalfWhist);
            whister.whistingChoice = PREF_PASS;
            co_await sendWhisting(table, whister.id, whister.whistingChoice);
        }
        {
            auto& whister = playerByWhistingChoice(table.players, PassWhist);
            whister.whistingChoice = PREF_WHIST;
        }
        table.stage = HOW_TO_PLAY;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    if (table.isPassAfterHalfWhist()) {
        playerByWhistingChoice(table.players, PassPass).whistingChoice = PREF_PASS;
        table.passGame.resetRound();
        updateDeclarerTakenTricks(table);
        co_return co_await finishDeal(table);
    }
    if (table.areWhistersPass()) {
        const auto wasTrustCheckTieBreakPending = std::exchange(table.isTrustCheckTieBreakPending, false);
        if (const auto& declarer = getDeclarer(table);
            isMiserOrTenGame(declarer) and not wasTrustCheckTieBreakPending) {
            co_return co_await restartTrustCheckDecision(table, playerId);
        }
        table.passGame.resetRound();
        updateDeclarerTakenTricks(table);
        co_return co_await finishDeal(table);
    }
    const auto& declarer = getDeclarer(table);
    const auto contractLevel = makeContractLevel(declarer.bid);
    const auto isMiser = declarer.bid.contains(PREF_MIS);
    const auto oneWhist = table.areWhistersPassAndWhist();
    const auto bothWhist = table.areWhistersWhist();
    const auto oneOrBothWhist = oneWhist or bothWhist;
    if (isMiser and oneOrBothWhist) [[unlikely]] {
        if (table.forehandId == declarer.id) {
            table.isDeclarerFirstMiserTurn = true;
        } else if (table.areWhistersWhist()) {
            co_await openCards(table);
            co_await sendMiserCards(table);
        } else {
            assert(table.areWhistersPassAndWhist());
            co_await openCardsAndLetAnotherWhisterPlay(table);
            co_await sendMiserCards(table);
        }
        co_return co_await startPlayingFromForehand(table);
    }
    if (bothWhist) {
        if (contractLevel == ContractLevel::Ten) { co_await openCards(table); }
        co_return co_await startPlayingFromForehand(table);
    }
    if (oneWhist) {
        if (choice != PREF_WHIST) { setWhoseTurn(table, playerByWhistingChoice(table.players, Whist).id); }
        if (contractLevel == ContractLevel::Ten) {
            auto& whister = playerByWhistingChoice(table.players, Whist);
            whister.howToPlayChoice = PREF_OPENLY;
            co_await sendHowToPlay(table, whister.id, whister.howToPlayChoice);
            co_return co_await handleHowToPlayChoice(table, whister);
        }
        table.stage = HOW_TO_PLAY;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    advanceWhoseTurn(table);
    table.stage = WHISTING;
    co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handleHowToPlay(Table& table, const Message& msg) -> task<>
{
    auto howToPlay = makeTableMethod<HowToPlay>(table, msg);
    if (not howToPlay) { co_return; }
    const auto playerId = howToPlay->player_id();
    auto& choice = *howToPlay->mutable_choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    auto& player = table.player(playerId);
    player.howToPlayChoice = std::move(choice);
    co_await forwardToAllExcept(table, msg, playerId);
    co_await handleHowToPlayChoice(table, player);
}

auto resetPassGameIfNeeded(Table& table) -> void
{
    if (table.passGame.round != 0 and hasDeclarerFulfilledContract(table)) { table.passGame.resetRound(); }
}

auto handleMakeOffer(Table& table, const Message& msg) -> task<>
{
    const auto makeOffer = makeTableMethod<MakeOffer>(table, msg);
    if (not makeOffer) { co_return; }
    const auto playerId = makeOffer->player_id();
    const auto offerRequest = makeOffer->offer();
    const auto requestedTricks = makeOffer->tricks();
    PREF_D(
        "{}, {}, offer: {}, tricks: {}", PREF_V(table.id), PREF_V(playerId), Offer_Name(offerRequest), requestedTricks);
    auto& player = table.player(playerId);
    const auto isPassGame = table.passGame.now;
    auto* declarer = isPassGame ? nullptr : &getDeclarer(table);
    const auto isMiser = declarer != nullptr and declarer->bid.contains(PREF_MIS);
    const auto isDeclarerOffer = declarer != nullptr and declarer->id == player.id;
    if (offerRequest == Offer::OFFER_REQUESTED) {
        if (player.offer != Offer::OFFER_REQUESTED) {
            if (isDeclarerOffer) { co_await sendDealCardsExcept(table, player.id, player.hand); }
            if (isMiser) { co_await sendMiserCards(table); }
        }
        for (auto& offer :
             players(table) | rv::filter(notEqualTo(playerId), &Player::id) | rv::transform(&Player::offer)) {
            offer = Offer::NO_OFFER;
        }
        player.offerTricks = requestedTricks;
        if (isPassGame) {
            const auto remainingTricks = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
            player.tricksTaken += remainingTricks;
            PREF_DD(table.id, playerId, remainingTricks, player.tricksTaken);
            for (const auto& p : players(table)) { co_await sendGameState(table, p.conn.ch); }
            co_return co_await finishDeal(table);
        }
    }
    co_await forwardToAllExcept(table, msg, playerId);
    player.offer = offerRequest;
    if (rng::count_if(players(table), equalTo(Offer::OFFER_ACCEPTED), &Player::offer)
        == std::ssize(getOneOrTwoWhisters(table))) {
        const auto requesterIt = rng::find_if(players(table), equalTo(Offer::OFFER_REQUESTED), &Player::offer);
        assert(requesterIt != players(table).end());
        auto& requester = *requesterIt;
        const auto remainingTricks = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
        if (table.areWhistersWhist()) {
            auto whisters = getOneOrTwoWhisters(table);
            assert(std::size(whisters) == 2);
            assert(declarer != nullptr);
            const auto declarerTricks = std::clamp(requester.offerTricks, 0, remainingTricks);
            declarer->tricksTaken += declarerTricks;
            const auto whisterTricks = remainingTricks - declarerTricks;
            whisters[0].get().tricksTaken += (whisterTricks / 2) + (whisterTricks % 2);
            whisters[1].get().tricksTaken += whisterTricks / 2;
            PREF_DD(table.id, remainingTricks, declarerTricks, declarer->tricksTaken, whisterTricks);
        } else if (isMiser or table.areWhistersPassAndWhist()) {
            auto& whister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
            assert(declarer != nullptr);
            const auto declarerTricks = std::clamp(requester.offerTricks, 0, remainingTricks);
            declarer->tricksTaken += declarerTricks;
            whister.tricksTaken += remainingTricks - declarerTricks;
            PREF_DD(table.id, remainingTricks, declarerTricks, declarer->tricksTaken, whister.tricksTaken);
        } else {
            assert(declarer != nullptr);
            declarer->tricksTaken += remainingTricks;
            PREF_DD(table.id, remainingTricks, declarer->tricksTaken);
        }
        resetPassGameIfNeeded(table);
        // TODO: create GameState once
        // TODO: send only taken tricks
        for (const auto& p : players(table)) { co_await sendGameState(table, p.conn.ch); }
        co_await finishDeal(table);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto handlePlayCard(Table& table, const Message& msg) -> task<>
{
    auto playCard = makeTableMethod<PlayCard>(table, msg);
    if (not playCard) { co_return; }
    const auto playerId = playCard->player_id();
    auto& card = *playCard->mutable_card();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, card);
    table.trick.emplace_back(std::string{playerId}, card);
    removeCardFromHand(table, playerId, std::move(card));
    co_await forwardToAll(table, msg);
    if (table.isDeclarerFirstMiserTurn) {
        table.isDeclarerFirstMiserTurn = false;
        if (table.areWhistersWhist()) {
            co_await openCards(table);
        } else {
            assert(table.areWhistersPassAndWhist());
            co_await openCardsAndLetAnotherWhisterPlay(table);
        }
    }
    if (const auto isNotTrickFinished = (std::size(table.trick) != 3); isNotTrickFinished) {
        advanceWhoseTurn(table);
    } else {
        const auto winnerId = decideTrickWinner(table);
        co_await sendTrickFinished(table);
        if (const auto isDealFinished = rng::all_of(players(table), &Hand::empty, &Player::hand); isDealFinished) {
            resetPassGameIfNeeded(table);
            co_return co_await finishDeal(table);
        }
        if (not table.passGame.now) {
            setWhoseTurn(table, winnerId);
        } else {
            ++table.talon.open;
            if (table.talon.open == 1) {
                co_await sendOpenTalon(table);
                forehandsTurn(table);
            } else if (table.talon.open == 2) {
                forehandsTurn(table);
            } else {
                setWhoseTurn(table, winnerId);
            }
        }
    }
    if (const auto declarerId = findDeclarerId(table); declarerId) {
        const auto isMiser = table.player((*declarerId).get()).bid.contains(PREF_MIS);
        if (isMiser and (*declarerId).get() == playerId) { co_await sendMiserCards(table); }
    }
    table.stage = GameStage::PLAYING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handleLog(const PlayerSession& session, const Message& msg) -> void
{
    const auto log = makeMethod<Log>(msg);
    if (not log) { return; }
    PREF_I("{}, [client] {}, playerId: {}", PREF_V(session.tableId), log->text(), log->player_id());
}

auto handleSpeechBubble(Table& table, const Message& msg) -> task<>
{
    const auto speechBubble = makeTableMethod<SpeechBubble>(table, msg);
    if (not speechBubble) { co_return; }
    const auto playerId = speechBubble->player_id();
    PREF_DD(table.id, playerId);
    co_await forwardToAllExcept(table, msg, playerId);
}

auto handleAudioSignal(Table& table, const Message& msg) -> task<>
{
    const auto audioSignal = makeMethod<AudioSignal>(msg);
    if (not audioSignal) { co_return; }
    const auto fromPlayerId = audioSignal->from_player_id();
    const auto toPlayerId = audioSignal->to_player_id();
    PREF_DD(table.id, fromPlayerId, toPlayerId);
    if (not table.players.contains(fromPlayerId) or not table.players.contains(toPlayerId)) {
        PREF_W("{}, error: AudioSignal names a player who is not at the table", PREF_V(table.id));
        co_return;
    }
    co_await forwardToOne(table, toPlayerId, msg);
}

auto launchSession(Server& server, Stream ws) -> task<>
{
    ws.binary(true);
    ws.set_option(web::stream_base::timeout::suggested(beast::role_type::server));
    ws.set_option(web::stream_base::decorator([](web::response_type& res) {
        res.set(beast::http::field::server, std::string{BOOST_BEAST_VERSION_STRING} + " preferans-server");
    }));
    auto scp = ex::async_scope{};
    auto buf = beast::flat_buffer{};
    auto chn = std::shared_ptr<Channel>{};
    auto sch = co_await stdx::get_scheduler();
    auto ssn = PlayerSession{};
    co_await (
#ifdef PREF_SSL
        ws.next_layer().async_handshake(net::ssl::stream_base::server, netx::use_sender)
        | stdx::let_value([&] { return ws.async_accept(useSender(ws)); })
#else // PREF_SSL
        ws.async_accept(useSender(ws))
#endif // PREF_SSL
        | stdx::then([&] {
              static constexpr auto channelSize = 128;
              chn = std::make_shared<Channel>(ws.get_executor(), channelSize);
              scp.spawn(stdx::starts_on(sch, payloadSender(ws, *chn)));
          })
        | stdx::let_value([&] {
              return ex::repeat_effect_until(
                  ws.async_read(buf, useSender(ws))
                  | stdx::let_value([&](const std::uint64_t bytes) {
                        assert(bytes == buf.size());
                        auto _ = ex::scope_guard{[&] noexcept { buf.consume(buf.size()); }};
                        return dispatchMessage(server, chn, ssn, makeMessage(buf.data().data(), buf.size()));
                    })
                  | stdx::then([&] { return ssn.id == 0; })
                  | stdx::upon_stopped([] {
                        PREF_D("[launchSession] Stream canceled");
                        return true;
                    })
                  | stdx::upon_error([](const std::exception_ptr& error) {
                        PrintError("launchSession", error);
                        return true;
                    }));
          })
        | stdx::then([&] {
              if (chn) {
                  assert(chn->is_open());
                  scp.request_stop();
              }
              // nothing to wait for when the player has left or another connection took the seat over
              auto table = server.findTable(ssn.tableId);
              if (ssn.id == 0 or not table or not table->isSeated(ssn)) { return; }
              stdx::start_detached(
                  stdx::starts_on(
                      sch, disconnected(server, std::move(table), ssn) | stdx::upon_error(Detached("disconnected"))));
          })
        | stdx::upon_error([](const std::exception_ptr& error) { PrintError("launchSession", error); }));
    co_await scp.on_empty();
}

auto saveInBackground(Server& server) -> task<>
{
    auto& store = server.store;
    while (store.isDirty and not server.isStopping) {
        co_await sleepFor(server.saveDelay, server.ex);
        if (server.isStopping) { break; } // the final write is the one of the shutdown
        // The changes are taken here, on the thread of the tables, the writer gets only them: the ones made since
        // the last write, which go to the database in one transaction. The whole data is never written.
        co_await runOn(server.writerEx, server.ex, [path = store.path, db = store.db, write = store.takeChanges()] {
            return writeStoreChanges(path, *db, *write);
        });
        store.onWritten();
    }
    server.isSaving = false;
}

} // namespace

Player::Player(Id aId, Name aName, PlayerSession::Id aSessionId, const ChannelPtr& ch)
    : id{std::move(aId)}
    , name{std::move(aName)}
    , sessionId{aSessionId}
    , conn{ch}
{
}

auto Table::phase() const -> TablePhase
{
    using enum TablePhase;
    if (isClosed) { return Closed; }
    if (stage != GameStage::UNKNOWN) { return Game; }
    return std::size(players) == NumberOfPlayers ? Seated : Lobby;
}

auto Table::isSeated(const PlayerSession& session) const -> bool
{
    const auto it = players.find(session.playerId);
    return it != std::end(players) and it->second.sessionId == session.id;
}

auto Table::whoseTurnId() const -> Player::IdView
{ return whoseTurnPlayerId; }

auto Table::player(const Player::IdView playerId) const -> Player&
{
    assert(players.contains(playerId) and "player exists");
    return players.find(playerId)->second;
}

auto Table::playerName(const Player::IdView playerId) const -> Player::NameView
{ return player(playerId).name; }

auto Table::areWhistersPass() const -> bool
{ return 2 == countWhistingChoice(WhistingChoice::Pass); }

auto Table::areWhistersWhist() const -> bool
{ return 2 == countWhistingChoice(WhistingChoice::Whist); }

auto Table::areWhistersPassAndWhist() const -> bool
{
    return 1 == countWhistingChoice(WhistingChoice::Pass) //
        and 1 == countWhistingChoice(WhistingChoice::Whist);
}

auto Table::isHalfWhistAfterPass() const -> bool
{
    return 1 == countWhistingChoice(WhistingChoice::Pass) //
        and 1 == countWhistingChoice(WhistingChoice::HalfWhist);
}

auto Table::isPassAfterHalfWhist() const -> bool
{ return 1 == countWhistingChoice(WhistingChoice::PassPass); }

auto Table::isWhistAfterHalfWhist() const -> bool
{ return 1 == countWhistingChoice(WhistingChoice::PassWhist); }

auto Table::countWhistingChoice(const WhistingChoice choice) const -> std::ptrdiff_t
{
    const auto values = pref::players(*this);
    return rng::count_if(
        values
            | rv::transform(&Player::whistingChoice)
            | rv::filter(rng::not_fn(&std::string::empty))
            | rv::transform(&makeWhistingChoice),
        equalTo(choice));
}

Server::Server(
    net::any_io_executor executor,
    GameStore gameStore,
    net::any_io_executor passwordCheckerExecutor,
    net::any_io_executor writerExecutor)
    : ex{std::move(executor)}
    , passwordCheckerEx{passwordCheckerExecutor ? std::move(passwordCheckerExecutor) : ex}
    , writerEx{writerExecutor ? std::move(writerExecutor) : ex}
    , store{std::move(gameStore)}
    , lobbies{std::make_unique<InMemoryLobbyDirectory>()}
    , joinPolicy{std::make_unique<FriendsOnlyJoinPolicy>(store)}
{
    store.onSave = [this] { scheduleSave(); };
}

auto Server::findTable(const TableId tableId) const -> TablePtr
{
    const auto it = tables.find(tableId);
    return it != std::end(tables) ? it->second : nullptr;
}

auto Server::findTableByPlayer(const Player::IdView playerId) const -> TablePtr
{
    const auto tableId = lobbies->findByPlayer(playerId);
    return tableId ? findTable(*tableId) : nullptr;
}

auto Server::openTable() -> TablePtr
{
    const auto tableId = lobbies->create();
    PREF_DD(tableId);
    return tables.emplace(tableId, std::make_shared<Table>(tableId, ex, store, dealPause)).first->second;
}

auto Server::closeTable(Table& table) -> void
{
    PREF_DD(table.id);
    assert(std::empty(table.players) and "nobody sits at the table");
    table.isClosed = true;
    lobbies->remove(table.id);
    tables.erase(table.id);
}

auto Server::seat(const ChannelPtr& ch, const Player::IdView playerId, PlayerSession& session)
    -> std::expected<Seat, std::string>
{
    if (auto table = findTableByPlayer(playerId)) { return Seat{.table = std::move(table), .isNew = false}; }
    const auto decision = joinPolicy->decide(playerId, *lobbies);
    if (const auto* reject = std::get_if<RejectJoin>(&decision)) { return std::unexpected{reject->error}; }
    const auto* join = std::get_if<JoinLobby>(&decision);
    // the server keeps the limit of tables whatever the policy decides
    if (join == nullptr and std::size(tables) >= maxTables) { return std::unexpected{std::string{ServerIsFull}}; }
    auto table = join != nullptr ? findTable(join->id) : openTable();
    // the lobby keeps the limit of players whatever the policy decides
    if (not table or not lobbies->seat(table->id, playerId)) {
        if (table and std::empty(table->players)) { closeTable(*table); }
        return std::unexpected{std::string{PartyIsFull}};
    }
    session.id = nextSessionId();
    session.playerId = playerId;
    session.tableId = table->id;
    PREF_DD(session.tableId, session.playerId, session.playerName, session.id);
    table->players.emplace(session.playerId, Player{session.playerId, session.playerName, session.id, ch});
    return Seat{.table = std::move(table), .isNew = true};
}

auto Server::unseat(Table& table, const Player::IdView playerId) -> void
{
    lobbies->unseat(playerId);
    if (const auto it = table.players.find(playerId); it != std::end(table.players)) { table.players.erase(it); }
    if (std::empty(table.players)) { closeTable(table); }
}

auto Server::nextSessionId() -> PlayerSession::Id
{ return ++lastSessionId; }

auto Server::scheduleSave() -> void
{
    if (isSaving or isStopping) { return; }
    isSaving = true;
    saves.spawn(saveInBackground(*this) | stdx::upon_error([this](const std::exception_ptr& error) {
                    PrintError("saveInBackground", error);
                    isSaving = false;
                }));
}

auto Server::shutdown() -> task<>
{
    isStopping = true;
    const auto closing = std::exchange(tables, {});
    for (const auto& [tableId, table] : closing) {
        table->isClosed = true;
        table->players.clear(); // the connections and the timers go while their executor is alive
        lobbies->remove(tableId);
    }
    saves.request_stop(); // cuts the delay before a write short
    co_await saves.on_empty(); // the write on its way is older than the final one
    store.flush(); // what is left, with the last write again if the stop has cut its result off
}

[[nodiscard]] auto beats(const Beat beat) -> bool
{
    const auto [candidate, best, leadSuit, trump] = beat;
    const auto candidateSuit = cardSuit(candidate);
    const auto bestSuit = cardSuit(best);
    if (candidateSuit == bestSuit) { return rankValue(cardRank(candidate)) > rankValue(cardRank(best)); }
    if (not std::empty(trump) and (candidateSuit == trump) and (bestSuit != trump)) { return true; }
    if (not std::empty(trump) and (candidateSuit != trump) and (bestSuit == trump)) { return false; }
    return candidateSuit == leadSuit;
}

[[nodiscard]] auto decideTrickWinner(
    const std::vector<PlayedCard>& trick, const std::string_view trump, const CardNameView talonCard) -> Player::Id
{ // clang-format off
    assert(std::size(trick) == NumberOfPlayers and "all players played cards");
    const auto& firstCard = trick.front();
    const auto& leadSuit = cardSuit(not std::empty(talonCard) ? talonCard : CardNameView{firstCard.name});
    return rng::accumulate(trick, firstCard, [&](const PlayedCard& best, const PlayedCard& candidate) {
        return beats({candidate.name, best.name, leadSuit, trump}) ? candidate : best; // NOLINT(modernize-use-designated-initializers)
    }).playerId;
} // clang-format on

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
[[nodiscard]] auto calculateDealScore(
    const ScoreSheet& scoreSheet, const Declarer& declarer, const std::vector<Whister>& whisters) -> DealScore
{
    assert(std::size(whisters) == 2);

    const auto& w1 = whisters[0];
    const auto& w2 = whisters[1];

    assert(not std::empty(declarer.id) and not std::empty(w1.id) and not std::empty(w2.id));
    assert(declarer.id != w1.id and declarer.id != w2.id and w1.id != w2.id);
    assert(0 <= w1.tricksTaken and w1.tricksTaken <= TotalTricksPerDeal);
    assert(0 <= w2.tricksTaken and w2.tricksTaken <= TotalTricksPerDeal);
    assert(0 <= declarer.tricksTaken and declarer.tricksTaken <= TotalTricksPerDeal);

    const auto contractPrice = pref::contractPrice(declarer.contractLevel);
    const auto declarerReqTricks = pref::declarerReqTricks(declarer.contractLevel);
    const auto twoWhistersReqTricks = pref::twoWhistersReqTricks(declarer.contractLevel);

    const auto whistersTakenTricks = w1.tricksTaken + w2.tricksTaken;
    assert(0 <= whistersTakenTricks and whistersTakenTricks <= TotalTricksPerDeal);

    const auto totalPool = [&](const Player::IdView playerId) {
        const auto key = std::string{playerId};
        if (not scoreSheet.contains(key)) { return 0; }
        const auto total = sum(scoreSheet.at(key).pool);
        assert(0 <= total and total <= ScoreTarget);
        return total;
    };
    auto currentPool = std::map<Player::Id, std::int32_t>{
        {declarer.id, totalPool(declarer.id)},
        {w1.id, totalPool(w1.id)},
        {w2.id, totalPool(w2.id)},
    };
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");

    const auto deficit = [](auto req, auto got) { return std::max(0, req - got); };
    const auto addWhists = [](DealScoreEntry& entry, const Player::IdView playerId, const int amount) {
        if (amount == 0) { return; }
        entry.whists[std::string{playerId}] += amount;
    };
    const auto declarerFailedTricks = declarer.contractLevel == ContractLevel::Miser
        ? deficit(declarer.tricksTaken, declarerReqTricks)
        : deficit(declarerReqTricks, declarer.tricksTaken);

    auto result = DealScore{
        {declarer.id, {}},
        {w1.id, {}},
        {w2.id, {}},
    };

    const auto makeDeclarerScore = [&] {
        auto declarerScore = DealScoreEntry{};
        if (compareTricks(declarer.contractLevel)(declarer.tricksTaken, declarerReqTricks)) {
            const auto opponentIds = std::array{w1.id, w2.id};
            const auto distributed = distributePoolValue(currentPool, declarer.id, contractPrice, opponentIds);
            for (const auto& [playerId, pool] : distributed.pools) { result.at(playerId).pool = pool; }
            declarerScore.whists = distributed.whists;
            declarerScore.dump = distributed.dump;
        } else {
            declarerScore.dump = declarerFailedTricks * contractPrice;
        }
        return declarerScore;
    };

    const auto makeWhisterScore = [&](const Whister& w) {
        auto whisterScore = DealScoreEntry{};
        if (declarer.contractLevel == ContractLevel::Miser
            or declarer.contractLevel == ContractLevel::Ten
            or declarer.isDownThreeTricks) {
            return whisterScore;
        }
        if (w.choice == WhistingChoice::Whist) {
            const auto effectiveTricksTaken = rng::any_of(whisters, equalTo(WhistingChoice::Pass), &Whister::choice)
                ? whistersTakenTricks
                : w.tricksTaken;
            addWhists(whisterScore, declarer.id, effectiveTricksTaken * contractPrice);
            if (deficit(twoWhistersReqTricks, whistersTakenTricks) > 0) {
                const auto reqTricks = rng::all_of(whisters, equalTo(WhistingChoice::Whist), &Whister::choice)
                    ? oneWhisterReqTricks(declarer.contractLevel)
                    : twoWhistersReqTricks;
                whisterScore.dump += deficit(reqTricks, effectiveTricksTaken) * contractPrice;
            }
        } else if (w.choice == WhistingChoice::HalfWhist) {
            addWhists(
                whisterScore,
                declarer.id,
                static_cast<std::int32_t>(
                    0.5f * static_cast<float>(twoWhistersReqTricks) * static_cast<float>(contractPrice)));
        }
        addWhists(whisterScore, declarer.id, declarerFailedTricks * contractPrice);
        return whisterScore;
    };

    const auto declarerScore = makeDeclarerScore();
    result.at(declarer.id).dump = declarerScore.dump;
    result.at(declarer.id).whists = declarerScore.whists;

    const auto w1Score = makeWhisterScore(w1);
    result.at(w1.id).dump = w1Score.dump;
    result.at(w1.id).whists = w1Score.whists;

    const auto w2Score = makeWhisterScore(w2);
    result.at(w2.id).dump = w2Score.dump;
    result.at(w2.id).whists = w2Score.whists;

    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");
    return result;
}

auto dispatchMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, std::optional<Message> msg) -> task<>
{ // clang-format off
    if (not msg) { co_return; }
    const auto method = msg->method();
    if (method == "LoginRequest") { session = co_await handleLoginRequest(server, *msg, ch); co_return; }
    if (method == "AuthRequest") { session = co_await handleAuthRequest(server, *msg, ch); co_return; }
    if (session.id == 0) { co_return; }
    if (method == "PingPong") { co_await handlePingPong(*msg, ch); co_return; }
    if (method == "Log") { handleLog(session, *msg); co_return; }
    // The message goes to the table of the connection and to no other one.
    // The table is held until the message is handled: it may be closed in the meantime.
    const auto tablePtr = server.findTable(session.tableId);
    if (not tablePtr or not tablePtr->isSeated(session)) {
        PREF_W(
            "{}, error: {} from a player who is not at the table, {}",
            PREF_V(session.tableId),
            method,
            PREF_V(session.playerId));
        co_return;
    }
    auto& table = *tablePtr;
    if (method == "Logout") { co_await handleLogout(server, table, *msg); co_return; }
    if (method == "ReadyCheck") { co_await handleReadyCheck(table, *msg); co_return; }
    if (method == "Bidding") { co_await handleBidding(table, *msg); co_return; }
    if (method == "DiscardTalon") { co_await handleDiscardTalon(table, *msg); co_return; }
    if (method == "Whisting") { co_await handleWhisting(table, *msg); co_return; }
    if (method == "HowToPlay") { co_await handleHowToPlay(table, *msg); co_return; }
    if (method == "MakeOffer") { co_await handleMakeOffer(table, *msg); co_return; }
    if (method == "PlayCard") { co_await handlePlayCard(table, *msg); co_return; }
    if (method == "SpeechBubble") { co_await handleSpeechBubble(table, *msg); co_return; }
    if (method == "AudioSignal") { co_await handleAudioSignal(table, *msg); co_return; }
    PREF_W("{}, error: unknown {}", PREF_V(table.id), PREF_V(method));
} // clang-format on

auto createAcceptor(
    Server& server,
#ifdef PREF_SSL
    net::ssl::context ssl,
#endif // PREF_SSL
    tcp::endpoint endpoint) -> task<>
{
    PREF_D();
    static constexpr auto RetryDelay = 100ms;
    static constexpr auto WarningInterval = 1s;
    auto acceptor = Acceptor{server.ex, endpoint};
    auto sch = co_await stdx::get_scheduler();
    auto failedAccepts = std::size_t{}; // since the last warning
    auto lastWarning = std::chrono::steady_clock::time_point{};
    // a failed accept doesn't stop the server: it may be out of file descriptors until some players leave
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        auto error = sys::error_code{};
        try {
            auto socket = co_await acceptor.async_accept();
#ifdef PREF_SSL
            auto ws = Stream{std::move(socket), ssl};
#else // PREF_SSL
            auto ws = Stream{std::move(socket)};
#endif // PREF_SSL
            stdx::start_detached(stdx::starts_on(sch, launchSession(server, std::move(ws))));
            continue;
        } catch (const sys::system_error& systemError) {
            error = systemError.code();
        }
        ++failedAccepts;
        if (const auto now = std::chrono::steady_clock::now(); now - lastWarning >= WarningInterval) {
            PREF_W("error: {}, failed accepts: {}", error, std::exchange(failedAccepts, 0));
            lastWarning = now;
        }
        co_await sleepFor(RetryDelay, server.ex);
    }
}

} // namespace pref
