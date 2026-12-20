// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "server.hpp"

#include "auth.hpp"
#include "bot_odds.hpp"
#include "bot_offer.hpp"
#include "bot_turn.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"
#include "game_data.hpp"
#include "live_state.hpp"
#include "send_msg.hpp"
#include "serialization.hpp"
#include "server_version.hpp"
#include "transport.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/beast.hpp>
#include <exec/async_scope.hpp>
#include <exec/scope.hpp>
#include <exec/when_any.hpp>
#include <range/v3/all.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <exception>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>

namespace pref {
namespace {

[[nodiscard]] auto getTwoPassers(Table& table) -> std::array<std::reference_wrapper<Player>, 2>;
[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData;
auto publishPlayerTurn(Table& table) -> task<>;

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
    assert(
        std::size(table.tableOrder) >= MinPlayers
        and std::size(table.tableOrder) <= MaxPlayers
        and "table order exists");
    const auto it = rng::find(table.tableOrder, playerId);
    assert(it != std::end(table.tableOrder) and "player exists in table order");
    const auto nextIt = std::next(it);
    return nextIt != std::end(table.tableOrder) ? *nextIt : table.tableOrder.front();
}

[[nodiscard]] auto isFourPlayer(const Table& table) -> bool
{ return std::size(table.tableOrder) == MaxPlayers; }

[[nodiscard]] auto prevPlayerInTableOrder(const Table& table, const Player::IdView playerId) -> Player::IdView
{
    assert(
        std::size(table.tableOrder) >= MinPlayers
        and std::size(table.tableOrder) <= MaxPlayers
        and "table order exists");
    const auto it = rng::find(table.tableOrder, playerId);
    assert(it != std::end(table.tableOrder) and "player exists in table order");
    return it == std::begin(table.tableOrder) ? table.tableOrder.back() : *std::prev(it);
}

[[nodiscard]] auto dealerId(const Table& table) -> std::optional<Player::Id>
{
    if (not isFourPlayer(table) or std::empty(table.forehandId)) { return std::nullopt; }
    return std::string{prevPlayerInTableOrder(table, table.forehandId)};
}

[[nodiscard]] auto isDealer(const Table& table, const Player::IdView playerId) -> bool
{
    const auto dealer = dealerId(table);
    return dealer and *dealer == playerId;
}

[[nodiscard]] auto nextActivePlayerInTableOrder(Table& table, const Player::IdView playerId) -> Player::IdView
{
    const auto dealer = dealerId(table);
    auto next = nextPlayerInTableOrder(table, playerId);
    if (dealer and next == *dealer) { next = nextPlayerInTableOrder(table, next); }
    return next;
}

[[nodiscard]] auto activePlayerIds(const Table& table) -> std::vector<Player::Id>
{
    const auto dealer = dealerId(table);
    auto result = std::vector<Player::Id>{};
    result.reserve(ActivePlayers);
    for (const auto& id : table.tableOrder) {
        if (not dealer or id != *dealer) { result.push_back(id); }
    }
    return result;
}

auto setTableOrderForNewGame(Table& table) -> void
{
    assert(std::size(table.players) >= MinPlayers and std::size(table.players) <= MaxPlayers and "all players joined");
    const auto partyIds = sortedPartyIds(table);
    // The same players go through the permutations one game after another, whatever else the server plays. Other
    // players start at the ID of their first game, so that the players of the matches, which play one game each,
    // aren't seated alike.
    assert(table.gameId != 0 and "the game has an ID before seating is decided");
    if (partyIds != table.seatingRoster) {
        table.seatingRoster = partyIds;
        table.seatingGames = static_cast<std::size_t>(table.gameId);
    }
    const auto ordinal = table.seatingGames++;
    table.tableOrder.clear();
    table.tableOrder.reserve(std::size(partyIds));
    if (std::size(partyIds) == MaxPlayers) {
        for (const auto index : fourPlayerTablePermutation(ordinal)) { table.tableOrder.push_back(partyIds[index]); }
    } else {
        for (const auto index : threePlayerTablePermutation(ordinal)) { table.tableOrder.push_back(partyIds[index]); }
    }
    PREF_D("{}, tableOrder: {}", PREF_V(table.id), table.tableOrder);
}

auto setForehandId(Table& table) -> void
{
    table.forehandId = table.whoseTurnId();
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.forehandId);
}

auto resetWhoseTurn(Table& table) -> void
{
    assert(
        std::size(table.tableOrder) >= MinPlayers
        and std::size(table.tableOrder) <= MaxPlayers
        and "table order exists");
    setWhoseTurn(table, table.tableOrder.front());
}

auto advanceWhoseTurn(Table& table) -> void
{
    setWhoseTurn(table, nextActivePlayerInTableOrder(table, table.whoseTurnId()));
    PREF_T("{}, playerId: {}", PREF_V(table.id), table.whoseTurnId());
}

auto forehandsTurn(Table& table) -> void
{
    PREF_DD(table.id);
    setWhoseTurn(table, table.forehandId);
}

auto advanceWhoseTurn(Table& table, const GameStage stage) -> void
{
    using enum GameStage;
    PREF_T("{}, stage: {}", PREF_V(table.id), GameStage_Name(stage));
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
    const auto dealer = dealerId(table);
    auto finishedTrick = DealTrickEntry{};
    finishedTrick.plays.reserve(std::size(table.trick) + (std::empty(table.talon.current) ? 0 : 1));
    if (dealer and not std::empty(table.talon.current)) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = *dealer,
                .card = table.talon.current,
            });
    }
    for (const auto& playedCard : table.trick) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = playedCard.playerId,
                .card = playedCard.name,
            });
    }
    if (not dealer and not std::empty(table.talon.current)) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = {},
                .card = table.talon.current,
            });
    }
    const auto winnerId = decideTrickWinner(table.trick, table.trump, table.talon.current, dealer);
    table.talon.current.clear();
    finishedTrick.winnerPlayerId = winnerId;
    table.lastTrick = finishedTrick.plays | rv::transform(&DealTrickCardEntry::card) | rng::to_vector;
    table.trickHistory.push_back(std::move(finishedTrick));
    assert(std::size(table.trickHistory) <= TotalTricksPerDeal);
    const auto winnerName = table.playerName(winnerId);
    const auto tricksTaken = ++table.player(winnerId).tricksTaken;
    PREF_DD(table.id, winnerName, winnerId, tricksTaken);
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

[[nodiscard]] constexpr auto oneWhisterReqTricks(const ContractLevel level, const bool isSecondWhister) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 2;
    case Seven: return 1;
    case Eight: [[fallthrough]];
    case Nine: return isSecondWhister ? 1 : 0;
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

// The deal a step of the table works on: whether it is still on after a wait, while which the other steps of the table
// run. A player may have left meanwhile, which ends the game for everyone (and takes a practice table's bots), or the
// game may have ended otherwise: the step must not go on with a deal that is gone.
[[nodiscard]] auto dealGuard(const Table& table)
{
    return [&table, gameId = table.gameId, dealId = table.dealId] {
        return not table.isClosed
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId
            and table.dealId == dealId;
    };
}

auto restartTrustCheckDecision(Table& table, const Player::IdView secondDefenderId) -> task<>
{
    const auto isDealOn = dealGuard(table);
    const auto& [p0, p1] = getTwoPassers(table);
    auto& firstDefender = (p0.get().id == secondDefenderId) ? p1.get() : p0.get();
    table.isTrustCheckTieBreakPending = true;
    firstDefender.whistingChoice.clear();
    setWhoseTurn(table, firstDefender.id);
    const auto firstDefenderId = firstDefender.id;
    co_await sendWhisting(table, firstDefenderId, {});
    if (not isDealOn()) { co_return; }
    table.stage = GameStage::WHISTING;
    co_await publishPlayerTurn(table);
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

auto releaseReturnHold(Table& table) -> void;

// The connection of `session` takes the seat of the player over from their previous one. If the seat was waiting for
// the player (the connection of the previous session was gone), the others are told that they are back at once,
// before anything is waited for: a newer connection may take the seat over meanwhile, and it finds nothing to tell.
auto prepareNewSession(
    Table& table, const Player::IdView playerId, PlayerSession& session, const PlayerSession::Id sessionId) -> task<>
{
    PREF_I(
        "{}, {}, {}, {}{}",
        PREF_V(table.id),
        PREF_V(playerId),
        PREF_V(session.playerName),
        PREF_V(session.id),
        PREF_M(session.playerId));
    auto& player = table.player(playerId);
    player.sessionId = sessionId;
    player.subscription = session.subscription;
    player.awaitsReturn = false;
    session.id = player.sessionId;
    session.playerId = playerId;
    session.playerName = player.name; // keep the first connected player's name
    session.tableId = table.id;
    // `isLeaving` stays until the new connection has its state (`reconnectPlayer`): no game starts before that
    if (std::exchange(player.conn.disconnectedAt, 0) != 0) { notifyConnectionChanged(table, playerId, false); }
    if (player.conn.reconnectTimer) { player.conn.cancelReconnectTimer(table.id); }
    releaseReturnHold(table);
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
    } else if (table.stage == WHISTING and findDeclarerId(table)) {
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

// Copies what it sends: the players may be gone after a wait
auto openCardsAndLetAnotherWhisterPlay(Table& table) -> task<>
{
    const auto& active = playerByWhistingChoice(table.players, WhistingChoice::Whist);
    const auto& passive = playerByWhistingChoice(table.players, WhistingChoice::Pass);
    const auto activeId = active.id;
    const auto activeHand = active.hand;
    const auto passiveId = passive.id;
    const auto passiveHand = passive.hand;
    co_await sendOpenWhistPlay(table, activeId, passiveId);
    co_await sendDealCardsExcept(table, activeId, activeHand);
    co_await sendDealCardsExcept(table, passiveId, passiveHand);
}

// The solo players who looked for a match are all in: the server asks them whether they are ready
[[nodiscard]] auto isMatchReady(const Table& table) -> bool
{
    return table.kind == PartyKind::MATCH
        and not table.isMatchPlayed
        and std::size(table.players) == NumberOfPlayers
        and table.stage == GameStage::UNKNOWN
        and not table.isGameStarting;
}

auto startGame(Table& table) -> task<>;
auto setKind(Table& table, PartyKind kind) -> void;

constexpr auto BotSeats = std::array{std::pair{"bot-1", "Dealina"}, std::pair{"bot-2", "Vistera"}};

auto rosterChanged(Table& table) -> void
{
    ++table.rosterGeneration;
    if (table.rosterTimer) { table.rosterTimer->cancel(); }
}

auto addBotSeat(Table& table) -> void
{
    for (const auto& [id, name] : BotSeats) {
        if (table.players.contains(id)) { continue; }
        auto player = Player{};
        player.id = id;
        player.name = name;
        player.isBot = true;
        table.players.emplace(id, std::move(player));
        rosterChanged(table);
        return;
    }
}

// The bots over `botCount` give up their seats, the last one first: returns who they were
auto removeSurplusBots(Table& table, const std::size_t botCount) -> std::vector<Player::Id>
{
    auto result = std::vector<Player::Id>{};
    auto surplus = rng::count_if(players(table), &Player::isBot) - static_cast<std::ptrdiff_t>(botCount);
    for (const auto& [id, _] : BotSeats | rv::reverse) {
        if (surplus <= 0) { break; }
        if (table.players.erase(id) == 0) { continue; }
        result.emplace_back(id);
        --surplus;
    }
    if (not std::empty(result)) { rosterChanged(table); }
    return result;
}

[[nodiscard]] auto hasBots(const Table& table) -> bool
{ return rng::any_of(players(table), &Player::isBot); }

[[nodiscard]] auto tableMaxPlayers(const Table& table) -> std::size_t
{ return table.kind == PartyKind::PARTY and not hasBots(table) ? MaxPlayers : MinPlayers; }

[[nodiscard]] auto canStartTableGame(const Table& table) -> bool
{ return std::size(table.players) >= MinPlayers and std::size(table.players) <= tableMaxPlayers(table); }

// Everyone at the table has answered the ready check, and nobody is giving up the seat (see `Player::isLeaving`)
[[nodiscard]] auto isEveryoneReady(const Table& table) -> bool
{
    return canStartTableGame(table) and rng::all_of(players(table), [](const Player& player) {
               return player.readyCheckState == ReadyCheckState::ACCEPTED and not player.isLeaving;
           });
}

// All waiters share the cancellation at the end of startup.
auto waitForGameStart(Table& table) -> task<>
{
    while (table.isGameStarting and not table.isClosed) {
        if (not table.gameStartTimer) {
            table.gameStartTimer.emplace(table.ex);
            table.gameStartTimer->expires_at(std::chrono::steady_clock::time_point::max());
        }
        co_await table.gameStartTimer->async_wait();
    }
}

auto reconnectPlayer(
    Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    PlayerSession& session,
    const PlayerSession::Id sessionId,
    const bool channelPrepared) -> task<>
{
    if (not channelPrepared) {
        co_await prepareNewSession(table, playerId, session, sessionId);
        // the player may have been removed while the previous connection was being closed
        if (not table.isSeated(session)) { co_return; }
        table.player(playerId).reconnectSnapshotPending = true;
        table.player(playerId).conn.replaceChannel(table.id, ch);
    }
    const auto snapshotGuard = ex::scope_guard{[&] noexcept {
        if (table.isSeated(session)) { table.player(playerId).reconnectSnapshotPending = false; }
    }};
    co_await waitForGameStart(table);
    if (not table.isSeated(session)) { co_return; }
    PREF_DD(table.id, session.playerName, session.playerId, session.id);
    // the games of the season, for the scoreboard, wherever the player is: in the lobby, at a table or in a game
    co_await sendUserGames(table, Player::Id{playerId}, ch);
    co_await waitForGameStart(table);
    // the player may have left, or a newer connection may have taken the seat (it finds `isLeaving` still set)
    if (not table.isSeated(session)) { co_return; }
    const auto players = pref::players(table);
    // the game of the match is over, and the player hasn't left it yet
    if ((table.isMatchPlayed or table.legacyPractice)
        and table.stage == GameStage::UNKNOWN
        and not table.isGameStarting) {
        co_await sendLadderToOne(table, ch);
        co_await sendLeaveMatchToOne(ch);
        co_return;
    }
    if (table.stage == GameStage::UNKNOWN) {
        const auto readyChecks = players
            | rv::filter(notEqualTo(ReadyCheckState::NOT_REQUESTED), &Player::readyCheckState)
            | rv::transform([](const Player& p) { return std::pair{p.id, p.readyCheckState}; })
            | rng::to_vector;
        // the server has asked the players of a match, and this one hasn't answered yet
        const auto partyCheck = table.kind == PartyKind::PARTY
            and std::size(table.players) != MaxPlayers
            and rng::any_of(readyChecks, [](const auto& check) { return check.second == ReadyCheckState::ACCEPTED; })
            and rng::none_of(readyChecks, [](const auto& check) { return check.second == ReadyCheckState::DECLINED; });
        const auto roundId = table.readyRoundId;
        if (roundId != 0
            or partyCheck
            or (isMatchReady(table) and table.player(playerId).readyCheckState == ReadyCheckState::NOT_REQUESTED)) {
            co_await sendReadyCheckToOne(table, ch, {}, ReadyCheckState::REQUESTED, roundId);
        }
        for (auto&& [id, check] : readyChecks) {
            if (roundId != 0 and table.readyRoundId != roundId) { break; }
            co_await sendReadyCheckToOne(table, ch, id, check, roundId);
        }
        // the leagues of the players, for their badges
        co_await sendLadderToOne(table, ch);
        // A newer connection has the seat, which is the one that goes on: it finds the mark still set
        if (not table.isSeated(session)) { co_return; }
        // The seat is kept: a removal that was on its way gives it up for no one. The mark, set until now, held the
        // game back while this connection got its state, and nobody has started it for the player: this connection
        // does, the last one to get here. Nothing is waited for between taking the mark and the start, and the
        // player has no game to be told of (the stage is `UNKNOWN`): the deal goes to their channel once, with the
        // game. Not if the game has started meanwhile (`isMatchReady`).
        if (std::exchange(table.player(playerId).isLeaving, false)
            and (isMatchReady(table) or table.kind == PartyKind::PARTY)
            and isEveryoneReady(table)) {
            co_await startGame(table);
        }
        co_return;
    }
    // TODO: combine all the messages in a batch
    // TODO: send SpeechBubble after reconnection
    co_await sendLadderToOne(table, ch);
    // the player may have left or come back with one more connection while the shared state was asked
    if (not table.isSeated(session) or table.stage == GameStage::UNKNOWN) { co_return; }
    const auto gameId = table.gameId;
    const auto dealId = table.dealId;
    const auto betweenDeals = table.betweenDeals;
    const auto stillPlaying = [&] {
        return table.isSeated(session)
            and table.gameId == gameId
            and table.dealId == dealId
            and table.betweenDeals == betweenDeals
            and table.stage != GameStage::UNKNOWN;
    };
    // who watches the game now
    if (table.kind == PartyKind::PRACTICE) { std::ignore = trySendToOne(ch, makeSpectatorList(table)); }
    // before the turn: the client knows the game is paused when it learns whose move it is
    notifyGamePauseToOne(table, ch, playerId);
    co_await sendTableOrderToOne(table, ch);
    if (not stillPlaying()) { co_return; }
    if (betweenDeals) {
        // There is no hand or turn until the next deal. In particular, WHISTING may outlive its cleared bids.
        // The empty snapshot brings a freshly opened client to the table instead of the lobby.
        co_await sendDealCardsFor(table, ch, playerId, Hand{}, true);
        if (not stillPlaying()) { co_return; }
        co_await sendToOne(ch, makeForehand(table.id, table.forehandId));
        if (not stillPlaying()) { co_return; }
        co_await sendToOne(
            ch,
            makePlayerTurn(
                table.id,
                {},
                GameStage::UNKNOWN,
                std::string{table.passGame.minBid()},
                false,
                table.passGame.round,
                {}));
        if (not stillPlaying()) { co_return; }
        notifyTurnClockToOne(table, ch);
        if (not std::empty(table.scoreSheet)) {
            co_await sendToOne(ch, makeScoreSheetState(table.scoreSheet, table.lastDealMmr, table.lastDealScoreSheet));
        }
        if (stillPlaying()) { co_await sendGameState(table, ch); }
        co_return;
    }
    co_await sendDealCardsFor(table, ch, playerId, table.player(playerId).hand | rng::to<Hand>, true);
    if (not stillPlaying()) { co_return; }
    co_await sendToOne(ch, makeForehand(table.id, table.forehandId));
    if (not stillPlaying()) { co_return; }
    {
        const auto [id, stage, minBid, canHalfWhist, passRound, talon] = makePlayerTurnData(table);
        co_await sendToOne(ch, makePlayerTurn(table.id, id, stage, minBid, canHalfWhist, passRound, talon));
    }
    if (not stillPlaying()) { co_return; }
    // the clock as it is now (the turn goes on: it isn't started again)
    notifyTurnClockToOne(table, ch);
    co_await sendPlayedCards(table, ch);
    if (not stillPlaying()) { co_return; }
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
    if (not stillPlaying()) { co_return; }
    const auto practiceDeclarer = table.kind == PartyKind::PRACTICE ? findDeclarerId(table) : std::nullopt;
    const auto practiceOpen = practiceDeclarer
        and table.stage == GameStage::PLAYING
        and not table.passGame.now
        and not table.isDeclarerFirstMiserTurn
        and isMiserOrTenGame(table.player(practiceDeclarer->get()));
    if (rng::any_of(players, equalTo(PREF_OPENLY), &Player::howToPlayChoice)
        or (practiceOpen and table.areWhistersPassAndWhist())) {
        const auto activeId = playerByWhistingChoice(table.players, WhistingChoice::Whist).id;
        const auto passiveId = playerByWhistingChoice(table.players, WhistingChoice::Pass).id;
        co_await sendOpenWhistPlayToOne(table, ch, activeId, passiveId);
        for (const auto& id : {passiveId, activeId}) {
            if (not stillPlaying()) { co_return; }
            if (id != playerId) { co_await sendDealCardsFor(table, ch, id, table.player(id).hand | rng::to<Hand>); }
        }
    } else if (practiceOpen and table.areWhistersWhist()) {
        const auto openHands = players
            | rv::filter(equalTo(PREF_PASS), &Player::bid)
            | rv::transform([](const Player& p) { return std::pair{p.id, p.hand}; })
            | rng::to_vector;
        for (const auto& [id, hand] : openHands) {
            if (not stillPlaying()) { co_return; }
            if (id != playerId) { co_await sendDealCardsFor(table, ch, id, hand); }
        }
    }
    if (not stillPlaying()) { co_return; }
    if (table.kind == PartyKind::PRACTICE) {
        const auto shown = players
            | rv::filter([](const Player& p) { return p.handRevealed; })
            | rv::transform([](const Player& p) { return std::pair{p.id, p.hand}; })
            | rng::to_vector;
        for (const auto& [id, hand] : shown) {
            if (id != playerId) { co_await sendDealCardsFor(table, ch, id, hand); }
            if (not stillPlaying()) { co_return; }
        }
    }
    if (not table.practiceRevealedPlayer.empty() and table.practiceRevealedPlayer != playerId) {
        const auto id = table.practiceRevealedPlayer;
        co_await sendDealCardsFor(table, ch, id, table.player(id).hand | rng::to<Hand>);
    }
    if (not stillPlaying()) { co_return; }
    if (table.passGame.now and (table.talon.open < std::size(table.talon.cards))) {
        co_await sendOpenTalonToOne(table, ch);
    }
    if (stillPlaying() and table.stage == GameStage::PLAYING) {
        if (const auto declarerId = findDeclarerId(table); declarerId) {
            const auto isMiser = table.player((*declarerId).get()).bid.contains(PREF_MIS);
            if (isMiser) { co_await sendMiserCardsToOne(table, ch); }
        }
    }
    // the score so far: the client has none after a reload, and a practice one starts again from the snapshot
    if (not stillPlaying()) { co_return; }
    if (not std::empty(table.scoreSheet)) {
        co_await sendToOne(ch, makeScoreSheetState(table.scoreSheet, table.lastDealMmr, table.lastDealScoreSheet));
    }
    if (not stillPlaying()) { co_return; }
    // the client forgets that its player has proposed on this turn already
    {
        const auto& self = table.player(playerId);
        const auto revealed = self.handRevealed or table.practiceRevealedPlayer == playerId;
        co_await sendGameState(
            table, ch, OfferMemory{.offeredThisTurn = self.offeredThisTurn, .handRevealed = revealed});
    }
    if (not stillPlaying()) { co_return; }
    if (table.practiceOffer) {
        const auto& practicePlayer = table.player(playerId);
        const auto sendOfferSnapshot = [&](MakeOffer offer) {
            offer.set_reconnect_snapshot(true);
            sendToPracticePlayer(table, practicePlayer, makeMessage(offer).SerializeAsString());
        };
        sendOfferSnapshot(table.practiceOffer->request);
        for (const auto& reply : table.practiceOffer->accepted) { sendOfferSnapshot(reply); }
        co_return;
    }
    if (table.kind == PartyKind::PRACTICE) { co_return; }
    // The hands that proposals of this deal have shown to the table, as practice keeps them shown, whether or not a
    // proposal is pending now (the hand is current: the cards played since are gone from it)
    auto shown = std::vector<std::pair<Player::Id, Hand>>{};
    for (const auto& p : players) {
        if (p.id != playerId and p.handRevealed) { shown.emplace_back(p.id, p.hand | rng::to<Hand>); }
    }
    for (const auto& [id, hand] : shown) {
        co_await sendDealCardsFor(table, ch, id, hand);
        if (not stillPlaying()) { co_return; }
    }
    // A proposal that waits for answers: the request and the answers so far, for the one who comes back to answer it
    if (rng::none_of(players, equalTo(Offer::OFFER_REQUESTED), &Player::offer)) { co_return; }
    auto replay = std::vector<std::string>{};
    for (const auto& p : players) {
        if (p.offer != Offer::OFFER_REQUESTED and p.offer != Offer::OFFER_ACCEPTED) { continue; }
        auto offer = MakeOffer{};
        offer.set_player_id(p.id);
        offer.set_offer(p.offer);
        offer.set_tricks(p.offer == Offer::OFFER_REQUESTED ? p.offerTricks : 0);
        offer.set_proposal_id(table.pendingOfferId);
        if (p.offer == Offer::OFFER_REQUESTED) {
            offer.set_offered_tricks_mask(table.offeredTricksMask);
            if (table.counteredOffer) { offer.set_offer(Offer::OFFER_COUNTERED); }
        }
        offer.set_reconnect_snapshot(true);
        // the request first: the answers refer to it
        replay.insert(
            p.offer == Offer::OFFER_REQUESTED ? replay.begin() : replay.end(), makeMessage(offer).SerializeAsString());
    }
    for (const auto& payload : replay) {
        co_await sendToOne(ch, payload);
        if (not stillPlaying()) { co_return; }
    }
}

auto maybeAddTalonToHand(Table& table) -> void
{
    if (table.stage != GameStage::TALON_PICKING) { return; }
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    for (const auto& card : table.talon.cards) { addCardToHand(table, table.whoseTurnId(), card); }
}

// The one who acts for the turn, whose clock runs: the player whose turn it is, or the active whister for the passive
// one, whose cards they play when they play openly
[[nodiscard]] auto clockPlayerId(Table& table) -> Player::Id
{
    auto result = Player::Id{table.whoseTurnId()};
    const auto declarer = findDeclarerId(table);
    const auto miserOpen
        = declarer and table.player((*declarer).get()).bid.contains(PREF_MIS) and not table.isDeclarerFirstMiserTurn;
    if (table.stage != GameStage::PLAYING
        or (not miserOpen and not rng::any_of(players(table), equalTo(PREF_OPENLY), &Player::howToPlayChoice))) {
        return result;
    }
    const auto hasChoice = [&](const WhistingChoice choice) {
        const auto it = rng::find_if(players(table), [&](const Player& player) {
            return not std::empty(player.whistingChoice) and makeWhistingChoice(player.whistingChoice) == choice;
        });
        return it != rng::end(players(table)) ? std::optional{(*it).id} : std::nullopt;
    };
    const auto passive = hasChoice(WhistingChoice::Pass);
    const auto active = hasChoice(WhistingChoice::Whist);
    return passive == result and active ? *active : result;
}

// The clock of the turn stops: what has run is taken off the turn and the bonus, and the wait of the turn ends
auto stopTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    clock.settle(std::chrono::steady_clock::now());
    clock.playerId.clear();
    clock.turnLeft = 0ms;
    clock.isHeld = false;
    clock.isActing = false;
    ++clock.serial;
    if (clock.timer) { clock.timer->cancel(); }
}

auto waitTurnClock(TablePtr tablePtr, std::int32_t gameId, std::uint64_t serial) -> task<>;

// A turn starts: the clock of the one who acts runs from the whole time of a turn, and is held at once while the game
// is paused. Its wait ends the game when the time is over. Without a scope for it (no wait can outlive the step), the
// clock is counted and shown, and nobody loses on time. A game without time control has no clock.
auto startTurnClock(Table& table, Player::Id playerId = {}) -> void
{
    if (not table.clockRules.isOn() or table.kind == PartyKind::PRACTICE) { return; }
    stopTurnClock(table);
    auto& clock = table.turnClock;
    clock.playerId = std::empty(playerId) ? clockPlayerId(table) : std::move(playerId);
    clock.turnLeft = table.clockRules.turn;
    clock.since = std::chrono::steady_clock::now();
    clock.isHeld = table.isPaused();
    clock.isHeldByReturn = table.hasAwaitingReturn();
    clock.bonusLeft.try_emplace(clock.playerId, table.clockRules.bonus);
    PREF_D(
        "{}, {}, clock started, bonus left: {} ms",
        PREF_V(table.id),
        PREF_V(clock.playerId),
        clock.bonusOf(clock.playerId).count());
    notifyTurnClock(table);
    if (table.clockScope == nullptr) { return; }
    table.clockScope->spawn(
        stdx::starts_on(table.sch, waitTurnClock(table.shared_from_this(), table.gameId, clock.serial))
        | stdx::upon_error(Detached("waitTurnClock")));
}

// The pause holds the clock: what has run is taken off, and the wait waits for the resume
auto holdTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    if (not clock.isRunning()) { return; }
    clock.settle(std::chrono::steady_clock::now());
    clock.isHeld = true;
    if (clock.timer) { clock.timer->cancel(); }
}

// The resume lets it run again from what it had left
auto resumeTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    if (std::empty(clock.playerId) or not clock.isHeld) { return; }
    clock.isHeld = false;
    if (clock.isRunning()) { clock.since = std::chrono::steady_clock::now(); }
    if (clock.timer) { clock.timer->cancel(); }
}

auto releaseReturnHold(Table& table) -> void
{
    if (table.hasAwaitingReturn()) { return; }
    auto& clock = table.turnClock;
    if (clock.isHeldByReturn) {
        clock.isHeldByReturn = false;
        if (clock.isRunning()) { clock.since = std::chrono::steady_clock::now(); }
        if (clock.timer) { clock.timer->cancel(); }
        notifyTurnClock(table);
    }
    if (table.dealTimer) { table.dealTimer->cancel(); }
    scheduleBotTurn(table);
}

[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData
{
    maybeAddTalonToHand(table);
    startTurnClock(table);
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
    table.betweenDeals = false;
    ++table.dealId;
    const auto gameId = table.gameId;
    const auto dealId = table.dealId;
    const auto stillDealing = [&] {
        return not table.isClosed
            and table.gameId == gameId
            and table.dealId == dealId
            and not table.tableOrder.empty();
    };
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
    const auto hands = chunks | rv::take(ActivePlayers) | rng::to_vector;
    table.talon.cards = chunks | rv::drop(ActivePlayers) | rv::join | rng::to_vector;
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    const auto activeIds = activePlayerIds(table);
    assert((std::size(activeIds) == ActivePlayers) and (std::size(hands) == ActivePlayers));
    for (auto& [_, player] : table.players) { player.hand.clear(); }
    for (auto&& [playerId, hand] : rv::zip(activeIds, hands)) { table.player(playerId).hand = hand | rng::to<Hand>; }
    table.pendingDealHands = activeIds
        | rv::transform([&](const auto& playerId) { return std::pair{playerId, table.player(playerId).hand}; })
        | rng::to_vector;
    table.pendingDealTalon = table.talon.cards;
    PREF_D("{}, talon: {}", PREF_V(table.id), table.talon.cards);
    const auto channels
        = activeIds
        | rv::transform([&](const auto& playerId) {
              const auto& player = table.player(playerId);
              return std::pair{
                  table.isGameStarting and player.reconnectSnapshotPending ? ChannelPtr{} : player.conn.ch, playerId};
          })
        | rng::to_vector;
    const auto dealer = dealerId(table);
    const auto dealerChannel = dealer and not(table.isGameStarting and table.player(*dealer).reconnectSnapshotPending)
        ? table.player(*dealer).conn.ch
        : ChannelPtr{};
    const auto practice = table.kind == PartyKind::PRACTICE;
    assert((std::size(channels) == ActivePlayers) and (std::size(hands) == ActivePlayers));
    for (auto&& [ch_id, hand] : rv::zip(channels, hands)) {
        const auto& [ch, id] = ch_id;
        if (not ch) { continue; }
        if (practice) {
            sendToPracticePlayer(table, table.player(id), makeDealCards(table.id, id, hand | rng::to_vector));
        } else {
            co_await sendDealCardsFor(table, ch, id, hand | rng::to<Hand>);
            if (not stillDealing()) { co_return; }
        }
    }
    if (dealer and dealerChannel) { co_await sendDealCardsFor(table, dealerChannel, *dealer, Hand{}); }
}

} // namespace

auto clearGameState(Table& table) -> void
{
    ++table.botTurnSerial;
    endAllSpectating(table);
    table.clear();
    table.passGame.resetRound();
    table.stage = GameStage::UNKNOWN;
    table.decisionOddsEnabled = true;
    table.betweenDeals = false;
    table.whoseTurnPlayerId.clear();
    table.forehandId = {};
    table.tableOrder.clear();
    table.scoreSheet = {};
    table.lastDealScoreSheet = {};
    table.lastDealMmr = {};
    // the totals of a practice game go with it: they name its bots, who may be gone by the next game of the table
    table.practiceUserGames.clear();
    table.gameStarted = {};
    table.isGameFinishing = false;
    table.practiceOfferBusy = false;
    table.gameDuration = {};
    table.dealId = {};
    // the pause goes with the game, and a wait between the deals that is held by it is woken to find the game gone
    table.pause = {};
    table.dealDelayLeft = 0ms;
    table.dealDelayHeld = false;
    table.isDealDelayed = false;
    if (table.dealTimer) { table.dealTimer->cancel(); }
    if (table.practiceOfferBootstrapTimer) { table.practiceOfferBootstrapTimer->cancel(); }
    // the clock goes with the game too, and its wait ends
    stopTurnClock(table);
    table.turnClock.bonusLeft.clear();
    // and the waits for the players who are gone, which it held, go on
    for (auto& [_, player] : table.players) { player.conn.resumeReconnectTimer(); }
}

namespace {

auto returnBotParty(Table& table) -> task<>
{
    co_await table.shared.endBotParty(table.id);
    if (table.isClosed or table.stage != GameStage::UNKNOWN) { co_return; }
    setKind(table, PartyKind::PARTY);
    const auto payload = makePartyState(table.id, table.kind, playersIdents(table), table.isDecisionOddsActive());
    for (const auto& player : players(table)) { sendToPracticePlayer(table, player, payload); }
}

// The seat of the player is given up in the shared state: the player is gone from the table, with the game of the
// table, if any, and with the ready check, whose state is dropped at once, before anyone else can act on it
// Returns the MMR the player loses for it, and what each of the others gets of it.
auto vacateSeat(Table& table, Player::Id playerId, const bool isClosed, const bool penalize = false) -> task<MmrPenalty>
{
    auto dealFinished = makeDealFinished(table.scoreSheet, {}, {}, true);
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    const auto practice = table.kind == PartyKind::PRACTICE;
    const auto penaltyGameId
        = penalize and table.kind == PartyKind::MATCH and table.gameStarted != 0 and not table.isGameFinishing
        ? table.gameId
        : 0;
    table.readyRoundId = 0;
    table.players.erase(playerId);
    rosterChanged(table);
    if (isClosed) {
        std::erase_if(table.players, [](const auto& entry) { return entry.second.isBot; });
    }
    table.isClosed = isClosed;
    clearGameState(table);
    releaseReturnHold(table);
    if (isGameOn and not practice and not isClosed) { co_await table.shared.endGame(table.id); }
    if (isGameOn and practice and not isClosed) { co_await table.shared.endPracticeGame(table.id); }
    // the others of the game are the ones left at the table
    const auto penalty = penaltyGameId != 0
        ? co_await table.shared.penalizeAbandonment(
              table.id, playerId, penaltyGameId, AbandonmentPenalty, table.players | rv::keys | rng::to_vector)
        : MmrPenalty{};
    co_await sendPlayerLeft(table, std::move(playerId), penalty);
    // The players who stay may not have received this game's row yet, or may still have the score before the penalty.
    if (isGameOn and not practice) { co_await sendUserGames(table); }
    co_await sendToAll(table, std::move(dealFinished));
    // The game of the match ends with the one who leaves, and the others don't look for another player: each one is
    // solo again. After the game they have been told already.
    if (table.isMatchPlayed and isGameOn) { co_await sendLeaveMatch(table); }
    if (practice and not table.legacyPractice and not isClosed) { co_await returnBotParty(table); }
    co_return penalty;
}

// The player has run out of time: the game is over for everyone with the deals played so far, and in a match they lose
// the penalty on top of them (as one who abandons it does; a party of friends has none). Everyone stays at the table;
// the players of a match leave it, as after any game of a match.
auto loseOnTime(Table& table, const Player::Id playerId) -> task<>
{
    const auto gameId = table.gameId;
    const auto penaltyMmr = table.kind == PartyKind::MATCH ? table.clockRules.penalty : 0;
    PREF_I("{}, {}, gameId: {}, lost on time", PREF_V(table.id), PREF_V(playerId), gameId);
    auto dealFinished = makeDealFinished(table.scoreSheet, {}, {}, true);
    // the game is over before anything is waited for: no move gets in
    clearGameState(table);
    if (not table.isClosed) { co_await table.shared.endGame(table.id); }
    const auto others
        = table.players | rv::keys | rv::filter([&](const PlayerId& id) { return id != playerId; }) | rng::to_vector;
    const auto penalty = penaltyMmr != 0
        ? co_await table.shared.penalizeAbandonment(table.id, playerId, gameId, penaltyMmr, others)
        : MmrPenalty{};
    co_await sendToAll(table, makeLostOnTime(table.id, playerId, penalty));
    co_await sendUserGames(table);
    co_await sendLadder(table);
    co_await sendToAll(table, std::move(dealFinished));
    if (table.isMatchPlayed) { co_await sendLeaveMatch(table); }
}

// On the strand of the table, held by `tablePtr`: waits for the time of the turn `serial` of the game `gameId` to run
// out, and ends the game if it does. Any change of the clock wakes it (`TurnClock::timer`): a pause, which holds it
// until the resume, and the end of the turn, of the deal and of the game, which change the serial and end the wait.
auto waitTurnClock(const TablePtr tablePtr, const std::int32_t gameId, const std::uint64_t serial) -> task<>
{
    auto& table = *tablePtr;
    const auto isTurnOn = [&] {
        return not table.isClosed
            and not table.isFrozen
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId
            and table.turnClock.serial == serial;
    };
    if (not isTurnOn()) { co_return; }
    if (not table.turnClock.timer) { table.turnClock.timer.emplace(table.ex); }
    for (;;) {
        auto& clock = table.turnClock;
        auto& timer = *clock.timer;
        const auto isWaiting = clock.isHeld or clock.isHeldByReturn or clock.isActing;
        timer.expires_at(isWaiting ? std::chrono::steady_clock::time_point::max() : clock.deadline());
        std::ignore = co_await timer.async_wait();
        if ((co_await stdx::get_stop_token()).stop_requested() or not isTurnOn()) { co_return; }
        if (table.turnClock.isRunning()
            and not table.turnClock.isActing
            and std::chrono::steady_clock::now() >= table.turnClock.deadline()) {
            break;
        }
    }
    if (not isTurnOn()) { co_return; }
    table.turnClock.settle(std::chrono::steady_clock::now());
    co_await loseOnTime(table, table.turnClock.playerId);
}

// The players who wait in the match are told that a seat is free in another one: their clients look again
auto promptMatchRetry(const TablePtr tablePtr) -> task<>
{
    const auto& table = *tablePtr;
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    if (table.isClosed or table.isFrozen or table.kind != PartyKind::MATCH or table.isMatchPlayed or isGameOn) {
        co_return;
    }
    PREF_DD(table.id);
    co_await sendFindMatchRetry(table);
}

// A player has left the match, so it has a free seat: the players who wait in the other matches, or in this one
// when another is fuller, are told to look again. The server moves nobody by itself, see `changeTable`.
auto seatOpened(const Table& table) -> task<>
{
    // a match that has had its game takes nobody: its players leave it
    if (table.isClosed or table.kind != PartyKind::MATCH or table.isMatchPlayed) { co_return; }
    for (auto& waiting : co_await table.shared.matchesToRetry()) {
        const auto sch = waiting->sch;
        co_await stdx::starts_on(sch, promptMatchRetry(std::move(waiting)));
    }
}

// The player leaves with the session that holds their seat. The game of the table, if any, is over.
auto removePlayer(Table& table, Player::Id playerId, const PlayerSession::Id sessionId, const bool penalize = false)
    -> task<>
{
    PREF_DD(table.id, playerId, sessionId);
    // The seat is given up in the shared state, the table is changed here. Not if the seat isn't of this session
    // anymore: the player is being removed already, or has come back, here or on the way to the table.
    if (const auto it = table.players.find(playerId);
        it == std::end(table.players) or it->second.sessionId != sessionId) {
        co_return;
    }
    const auto unseated = co_await table.shared.unseat(table.id, playerId, sessionId);
    if (unseated == Unseated::SeatNotHeld) { co_return; }
    co_await vacateSeat(table, std::move(playerId), unseated == Unseated::Closed, penalize);
    co_await seatOpened(table);
}

// What the table is from now on: a match since now, say, which is how long its players have looked for one
auto setKind(Table& table, const PartyKind kind) -> void
{
    if (table.kind == kind) { return; }
    table.kind = kind;
    table.isMatchPlayed = false; // the last player of a match that is over stays at it, solo
    table.kindSince = nowInSec();
}

// The player of the session goes to another table: into a party, to a match, or out of either. The seat
// changes in the shared state; here the player leaves this table, with the connection as it is, and the caller brings
// them to the table they got. Only a player who leaves for nowhere else does it during a game, which is over then,
// as when they log out. A player whose table only becomes something else stays, and everyone at it learns what it is.
auto leaveTable(const TablePtr tablePtr, const PlayerSession session, const MoveTarget target)
    -> task<std::expected<Moved, std::string>>
{
    auto& table = *tablePtr;
    if (table.isFrozen) { co_return std::unexpected{std::string{ServerIsFrozen}}; }
    PREF_DD(table.id, session.playerId, session.id);
    if (not table.isSeated(session)) { co_return std::unexpected{std::string{NotSeated}}; }
    if (table.isAddingBot) { co_return std::unexpected{std::string{PlayerIsBusy}}; }
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    // a practice game also ends for a player who accepts an invitation to a party
    const auto leavesPractice = table.kind == PartyKind::PRACTICE and std::holds_alternative<ToParty>(target);
    if (isGameOn and not std::holds_alternative<ToSolo>(target) and not leavesPractice) {
        co_return std::unexpected{std::string{GameIsOn}};
    }
    auto moved = co_await table.shared.move(table.id, session.playerId, session.id, target);
    if (not moved) { co_return moved; }
    if (not moved->table) {
        // a player who was told to look for a match again and has nowhere to go: nothing has changed
        if (const auto* toMatch = std::get_if<ToMatch>(&target); toMatch != nullptr and toMatch->isRetry) {
            co_return moved;
        }
        if (moved->kind == PartyKind::PARTY and std::holds_alternative<ToSolo>(target)) {
            if (std::erase_if(table.players, [](const auto& entry) { return entry.second.isBot; }) != 0) {
                rosterChanged(table);
                clearGameState(table);
                table.legacyPractice = false;
            }
        }
        if (table.isClosed or not table.players.contains(session.playerId)) { co_return moved; }
        setKind(table, moved->kind);
        if (moved->kind == PartyKind::PRACTICE) {
            table.legacyPractice = true;
            addBotSeat(table);
            addBotSeat(table);
            co_await startGame(table);
        } else {
            co_await sendPartyState(table);
        }
        co_return moved;
    }
    // The seat is of that session still: the shared state has just checked, and gives a newer one of the player the
    // seat at the other table. The one who leaves a game is told, as the others are, that they have left it and what it
    // costs them; the rest they learn from what the other table tells them.
    const auto ch = table.player(session.playerId).conn.ch;
    // the game may have ended while the shared state was asked
    const auto isLeavingGame = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    const auto penalty
        = co_await vacateSeat(table, session.playerId, moved->isClosed, std::holds_alternative<ToSolo>(target));
    if (isLeavingGame) {
        co_await sendToOne(ch, makePlayerLeft(table.id, session.playerId, penalty.penalty, penalty.bonus));
    }
    co_await seatOpened(table);
    co_return moved;
}

// Waits for the player to come back and removes them otherwise; the time of a pause of the game doesn't count. The
// others at the table and the friends of the player are told that the connection is gone, and told again if they come
// back.
// The table is held: it may be closed in the meantime.
auto disconnected(
    const TablePtr tablePtr, const PlayerSession session, const bool penalize = true, const bool isRestored = false)
    -> task<>
{
    auto& table = *tablePtr;
    if (table.isFrozen) { co_return; }
    const auto& playerId = session.playerId;
    PREF_DD(table.id, playerId);
    // nothing to wait for when the player has left or another connection took the seat over
    if (not table.isSeated(session)) { co_return; }
    if (not isRestored) {
        // The three players of a match are being asked whether they are ready: the other two wait for this one, so the
        // seat doesn't wait for them to come back. The player leaves as one who logs out does, and the others are told
        // to look again. A party of friends keeps the seat, and so does a game that has started (`isGameStarting`
        // included).
        if (isMatchReady(table)) {
            PREF_I("{}, {}, disconnected during the ready check of a match", PREF_V(table.id), PREF_V(playerId));
            // Marked with no suspension after the check above: the last answer of the others may arrive while the
            // shared state is asked for the seat, and no game starts with a player who is on the way out
            // (`isEveryoneReady`, `startGame`). A game that is starting already (`isGameStarting`) has made
            // `isMatchReady` false: its players keep their seats, and nobody is removed from a game that is recorded.
            table.player(playerId).isLeaving = true;
            co_await removePlayer(table, playerId, session.id);
            if (not table.isSeated(session) or table.isFrozen) { co_return; }
        }
        // The shared state tells whether the seat is still held by this session: a newer connection of the player may
        // be on its way to the table, which doesn't know it yet. Their friends are told if it is.
        const auto holdsSeat = co_await table.shared.setDisconnected(table.id, playerId, session.id);
        // the player may have come back or left while the shared state was asked
        if (not table.isSeated(session) or table.isFrozen) { co_return; }
        auto& player = table.player(playerId);
        if (not player.conn.reconnectTimer) { player.conn.reconnectTimer.emplace(table.ex); }
        player.conn.armReconnectTimer(table.reconnectTimeout, table.isPaused() and not player.awaitsReturn);
        if (holdsSeat) {
            player.conn.disconnectedAt = nowInSec();
            notifyConnectionChanged(table, playerId, true);
        }
    } else {
        auto& player = table.player(playerId);
        if (not player.conn.reconnectTimer) { player.conn.reconnectTimer.emplace(table.ex); }
        // A pause never holds the return window of a seat restored after a restart.
        player.conn.armReconnectTimer(table.reconnectTimeout, false);
    }
    // A pause and a resume wake the wait too, as they arm the timer again: it goes on until the time has run out
    for (;;) {
        if (table.isFrozen) { co_return; }
        // looked up each time: the player may be gone after a wait
        const auto [error] = co_await table.player(playerId).conn.reconnectTimer->async_wait();
        // the server stops
        if ((co_await stdx::get_stop_token()).stop_requested() or table.isFrozen) { co_return; }
        if (error and error != net::error::operation_aborted) {
            PREF_DW(table.id, error);
            co_return;
        }
        // the player may have come back or left meanwhile
        if (not table.isSeated(session)) { co_return; }
        // a timer that a pause holds expires at the end of time
        if (table.player(playerId).conn.reconnectTimer->expiry() <= std::chrono::steady_clock::now()) { break; }
    }
    if (table.isFrozen) { co_return; }
    co_await removePlayer(table, playerId, session.id, penalize);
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
        const auto firstWhisterId = std::string{nextActivePlayerInTableOrder(table, declarerId)};
        const auto secondWhisterId = std::string{nextActivePlayerInTableOrder(table, firstWhisterId)};
        auto whisters = std::vector<Whister>{};
        for (const auto& id : {firstWhisterId, secondWhisterId}) {
            const auto& passerPlayer = table.player(id);
            whisters.emplace_back(
                passerPlayer.id, makeWhistingChoice(passerPlayer.whistingChoice), passerPlayer.tricksTaken);
        }
        for (const auto& [id, entry] : calculateDealScore(table.scoreSheet, declarer, whisters, dealerId(table))) {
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
        for (const auto& id : table.tableOrder) {
            table.scoreSheet[id];
            lastDealScoreSheet[id];
        }
        auto awardIds = table.tableOrder;
        if (not isFourPlayer(table)) { rng::sort(awardIds); }
        for (const auto& id : awardIds) {
            const auto& player = table.player(id);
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

// The deal is scored and recorded. Returns whether the game is over with it, or nothing when the game is gone: a
// player has left while the shared state was asked.
// What the recorded deal tells beyond its cards and scores: the order of the answers, the open or closed play, how
// the play ended, and the server that played it
auto recordDealCourse(const Table& table, Deal& deal, const std::string_view declarerId, const bool isDownThreeTricks)
    -> void
{
    deal.set_forehand_id(table.forehandId);
    for (const auto& id : table.tableOrder) { deal.add_table_order(id); }
    for (const auto& [id, bid] : table.dealRecord.bids) {
        auto* action = deal.add_bids();
        action->set_player_id(id);
        action->set_choice(bid);
    }
    for (const auto& [id, choice] : table.dealRecord.whisting) {
        auto* action = deal.add_whisting();
        action->set_player_id(id);
        action->set_choice(choice);
    }
    for (const auto& p : players(table)) {
        if (not std::empty(p.howToPlayChoice)) { (*deal.mutable_how_to_play())[p.id] = p.howToPlayChoice; }
    }
    auto end = table.dealRecord.end;
    if (isDownThreeTricks) {
        end = DealEnd::DEAL_END_DOWN_THREE;
    } else if (end == DealEnd::DEAL_END_UNKNOWN) {
        const auto played = not std::empty(table.trickHistory) or not std::empty(table.trick);
        end = std::empty(declarerId) or played ? DealEnd::DEAL_END_PLAYED : DealEnd::DEAL_END_NOT_PLAYED;
    }
    deal.set_end(end);
    if (end == DealEnd::DEAL_END_OFFER or end == DealEnd::DEAL_END_CONCESSION) {
        deal.set_offer_player_id(table.dealRecord.offerPlayerId);
        deal.set_offer_tricks(table.dealRecord.offerTricks);
    }
    deal.set_server_version(dealServerVersion);
}

auto dealFinished(Table& table, const bool isDownThreeTricks) -> task<std::optional<bool>>
{
    const auto gameId = table.gameId;
    const auto isGameOn = [&] { return table.stage != GameStage::UNKNOWN and table.gameId == gameId; };
    const auto declarerId
        = findDeclarerId(table).transform([](const Player::Id& id) { return std::string{id}; }).value_or("");
    const auto contract = std::empty(declarerId) ? std::string{} : table.players.at(declarerId).bid;
    const auto activeIds = activePlayerIds(table);
    const auto decisions = activeIds
        | rv::transform([&](const Player::Id& id) {
                               const auto& player = table.player(id);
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
    const auto& trickIds = isFourPlayer(table) and table.passGame.now ? table.tableOrder : activeIds;
    const auto tricks = trickIds
        | rv::transform([&](const Player::Id& id) { return std::pair{id, table.player(id).tricksTaken}; })
        | rng::to_vector;
    table.gameDuration = static_cast<std::int32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(table.pause.playedBy(table.pauseRules.now())).count());
    PREF_I("{}, gameId: {} duration: {}", PREF_V(table.id), table.gameId, formatDuration(table.gameDuration));
    const auto lastDealScoreSheet = updateScoreSheetForDeal(table, isDownThreeTricks);
    const auto pools = table.scoreSheet
        | rv::values
        | rv::transform(&Score::pool)
        | rv::transform([](const auto& pool) { return rng::accumulate(pool, 0); });
    const auto isGameOver = allPoolsSatisfy(pools, [](const std::int32_t pool) { return pool == ScoreTarget; });
    table.isGameFinishing = isGameOver;
    table.lastDealScoreSheet = lastDealScoreSheet;
    table.lastDealMmr.clear();
    const auto practice = table.kind == PartyKind::PRACTICE;
    const auto finalResult = calculateFinalResult(makeFinalScore(table.scoreSheet));
    auto playerDealScores = std::vector<std::pair<Player::Id, DealPlayerScore>>{};
    auto lastDealMmr = std::map<Player::Id, std::int32_t>{};
    auto userGames = std::vector<std::pair<Player::Id, UserGame>>{};
    // what the players had in the game before this deal
    // (a game against bots is not in the shared state: the table has what it wrote of it)
    const auto prevGames = practice
        ? std::map<PlayerId, UserGame>{std::begin(table.practiceUserGames), std::end(table.practiceUserGames)}
        : co_await table.shared.userGames(gameId, table.scoreSheet | rv::keys | rng::to_vector);
    if (not isGameOn()) { co_return std::nullopt; }
    for (const auto& [playerId, score] : table.scoreSheet) {
        auto prevPool = 0;
        auto prevDump = 0;
        auto prevWhists = 0;
        auto prevMmr = 0;
        if (const auto it = prevGames.find(playerId); it != std::end(prevGames)) {
            const auto& game = it->second;
            prevPool = game.pool();
            prevDump = game.dump();
            prevWhists = game.whists();
            prevMmr = game.mmr();
        }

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
        userGames.emplace_back(
            playerId, makeUserGame(table.gameId, table.gameDuration, totalPool, totalDump, totalWhists, totalMmr));
    }
    auto deal = makeDeal(
        table.dealId,
        table.pendingDealHands,
        table.pendingDealTalon,
        table.talon.discardedCards,
        declarerId,
        contract,
        decisions,
        tricks,
        playerDealScores,
        table.trickHistory);
    recordDealCourse(table, deal, declarerId, isDownThreeTricks);
    PREF_DD(table.id, isGameOver, pools);
    const auto downThreePlayerId = isDownThreeTricks ? PlayerIdView{declarerId} : PlayerIdView{};
    if (practice) {
        // Written for Prefbuff, for the humans only: their players don't get the MMR, the games or the ladder
        auto humanGames = std::vector<std::pair<Player::Id, UserGame>>{};
        for (auto& [playerId, game] : userGames) {
            auto& total = table.practiceUserGames[playerId];
            // set whole: a zero is the new total too, which a merge would leave as it was
            total.set_duration(game.duration());
            total.set_pool(game.pool());
            total.set_dump(game.dump());
            total.set_whists(game.whists());
            total.set_mmr(game.mmr());
            if (not table.player(playerId).isBot) { humanGames.emplace_back(playerId, total); }
        }
        if (not table.isOddsGame) {
            co_await table.shared.recordPracticeDeal(gameId, deal, humanGames);
            if (not isGameOn()) { co_return std::nullopt; }
        }
        co_await sendDealFinished(table, {}, lastDealScoreSheet, isGameOver, downThreePlayerId);
        if (not isGameOn()) { co_return std::nullopt; }
        table.clear();
        table.betweenDeals = true;
        co_return isGameOver;
    }
    co_await table.shared.recordDeal(gameId, deal, userGames);
    if (not isGameOn()) { co_return std::nullopt; }
    PREF_DD(table.id, finalResult);
    co_await sendUserGames(table);
    co_await sendLadder(table);
    if (not isGameOn()) { co_return std::nullopt; }
    table.lastDealMmr = lastDealMmr;
    co_await sendDealFinished(table, lastDealMmr, lastDealScoreSheet, isGameOver, downThreePlayerId);
    if (not isGameOn()) { co_return std::nullopt; }
    table.clear();
    table.betweenDeals = true;
    co_return isGameOver;
}

auto updateStageGame(Table& table) -> void
{
    const auto activeIds = activePlayerIds(table);
    const auto bids
        = activeIds | rv::transform([&](const Player::Id& id) -> const std::string& { return table.player(id).bid; });
    const auto passCount = rng::count(bids, std::string_view{PREF_PASS});
    const auto activeCount = rng::count_if(bids, [](auto&& bid) { return not std::empty(bid) and bid != PREF_PASS; });
    if (std::cmp_equal(passCount, WhistersCount) and std::cmp_equal(activeCount, DeclarerCount)) {
        const auto& contract = *rng::find_if(bids, notEqualTo(PREF_PASS));
        table.stage = contract.contains(PREF_WT) ? GameStage::WITHOUT_TALON : GameStage::TALON_PICKING;
        return;
    }
    if (std::cmp_equal(passCount, ActivePlayers)) {
        table.passGame.update();
        table.stage = GameStage::PLAYING;
        return;
    }
    table.stage = GameStage::BIDDING;
}

// No game starts during the maintenance: the ready check of the players (of all, or of `only`) is over, and they are
// told why
auto refuseGame(Table& table, const std::optional<Player::Id> only, const std::string_view reason) -> task<>
{
    PREF_DI(table.id, reason);
    const auto maintenance
        = reason == UnderMaintenance ? (co_await table.shared.maintenanceState()).message : LocalizedText{};
    if (table.isClosed) { co_return; }
    // A server that is stopping tells nobody: the connections go with it, and the next server shows the players the
    // table as it is left here, with nobody ready
    const auto isStopping = reason == ServerIsFrozen;
    const auto roundId = std::exchange(table.readyRoundId, 0);
    for (auto& [playerId, player] : table.players) {
        if (only and playerId != *only) { continue; }
        player.readyCheckState = ReadyCheckState::NOT_REQUESTED;
        if (isStopping) { continue; }
        // as if they had declined: the client shows the button to ask again
        std::ignore
            = trySendToOne(player.conn.ch, makeReadyCheck(table.id, playerId, ReadyCheckState::DECLINED, roundId));
        std::ignore = trySendToOne(player.conn.ch, makePartyError(table.id, std::string{reason}, maintenance));
    }
    co_return;
}

auto startGame(Table& table) -> task<>
{
    // one more answer to the ready check may come while the game starts, or later: it starts no other game
    if (table.isClosed or table.isGameStarting or table.stage != GameStage::UNKNOWN or not canStartTableGame(table)) {
        co_return;
    }
    table.isGameStarting = true;
    auto _ = ex::scope_guard{[&] noexcept {
        table.isGameStarting = false;
        if (table.gameStartTimer) { table.gameStartTimer->cancel(); }
    }};
    const auto playerIds = table.players | rv::keys | rng::to_vector;
    // TODO: use UTC on the server and local time zone on the client
    const auto gameStarted = nowInSec();
    const auto newBotParty = table.kind == PartyKind::PARTY and rng::any_of(players(table), &Player::isBot);
    if (newBotParty) {
        const auto humans = players(table)
            | rv::filter([](const Player& player) { return not player.isBot; })
            | rv::transform(&Player::id)
            | rng::to_vector;
        if (const auto error = co_await table.shared.startBotParty(table.id, humans); not error.empty()) {
            co_await refuseGame(table, std::nullopt, error);
            co_return;
        }
        if (table.isClosed or not rng::equal(table.players | rv::keys, playerIds) or not isEveryoneReady(table)) {
            co_await table.shared.endBotParty(table.id);
            // The reconnect may have finished while we were rolling back, after its own start attempt was blocked.
            if (not table.isClosed and rng::equal(table.players | rv::keys, playerIds) and isEveryoneReady(table)) {
                table.isGameStarting = false;
                co_await startGame(table);
            }
            co_return;
        }
        setKind(table, PartyKind::PRACTICE);
    }
    const auto practice = table.kind == PartyKind::PRACTICE;
    const auto humanIds = players(table)
        | rv::filter([](const Player& player) { return not player.isBot; })
        | rv::transform(&Player::id)
        | rng::to_vector;
    // decided for the whole game: a game with the odds isn't recorded
    const auto oddsGame = table.canShowDecisionOdds();
    const auto started = practice
        ? co_await table.shared.startPracticeGame(table.id, humanIds, gameStarted, not oddsGame)
        : co_await table.shared.startGame(table.id, playerIds, gameStarted);
    if (not started) {
        // the party with bots that this start has made a practice table of is a party again (the server stops)
        if (newBotParty) { co_await returnBotParty(table); }
        co_await refuseGame(table, std::nullopt, started.error());
        co_return;
    }
    const auto gameId = *started;
    // the shared state has taken the match out of the search
    if (table.kind == PartyKind::MATCH) { table.isMatchPlayed = true; }
    // a player may have left meanwhile: nobody plays that game, and the match is over for the others
    if (not rng::equal(table.players | rv::keys, playerIds)) {
        if (not practice and not table.isClosed) { co_await table.shared.endGame(table.id); }
        if (practice and not table.isClosed) { co_await table.shared.endPracticeGame(table.id); }
        if (table.isMatchPlayed) { co_await sendLeaveMatch(table); }
        co_return;
    }
    table.readyRoundId = 0;
    table.gameStarted = gameStarted;
    table.gameId = gameId;
    table.isOddsGame = oddsGame;
    if (practice) {
        table.practiceUserGames.clear();
        for (const auto& id : playerIds) {
            table.practiceUserGames.emplace(id, makeUserGame(gameId, GameType::PRACTICE_GAME, gameStarted));
        }
    }
    table.dealId = 0;
    table.pause = {}; // the quota of the pauses and the time played are of a game
    table.pause.runningSince = table.pauseRules.now();
    // the whole bonus of every player, for the game
    stopTurnClock(table);
    table.turnClock.bonusLeft.clear();
    for (const auto& id : playerIds) {
        table.turnClock.bonusLeft.emplace(id, table.clockRules.bonus);
        table.scoreSheet.try_emplace(id);
    }
    PREF_I(
        "{}, gameId: {} started: {} {}",
        PREF_V(table.id),
        table.gameId,
        formatDate(table.gameStarted),
        formatTime(table.gameStarted));
    setTableOrderForNewGame(table);
    resetWhoseTurn(table);
    setForehandId(table);
    // a player who leaves while the cards are dealt takes the game with them
    const auto isGameOn
        = [&] { return table.gameId == gameId and std::size(table.tableOrder) == std::size(playerIds); };
    if (practice) {
        co_await sendPartyState(table);
        if (not isGameOn()) { co_return; }
    }
    co_await sendTableOrder(table);
    if (not isGameOn()) { co_return; }
    co_await dealCards(table);
    if (not isGameOn()) { co_return; }
    co_await sendForehand(table);
    if (not isGameOn()) { co_return; }
    // the state of the pause (running, the whole quota) before anyone can act, with nothing suspended up to the turn
    notifyGamePause(table);
    table.stage = GameStage::BIDDING;
    co_await publishPlayerTurn(table);
}

[[nodiscard]] auto toServerAuthToken(const std::string_view authToken) -> std::string
{ return hashToken(hex2bytes(authToken)); }

[[nodiscard]] auto generateClientAuthToken() -> std::string
{ return bytes2hex(generateToken()); }

// The player sits down at the table: the seat is theirs in the shared state already
auto takeSeat(
    Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    PlayerSession& session,
    const PlayerSession::Id sessionId) -> void
{
    session.id = sessionId;
    session.playerId = playerId;
    session.tableId = table.id;
    PREF_DD(session.tableId, session.playerId, session.playerName, session.id, session.subscription);
    const auto [it, _] = table.players.emplace(
        session.playerId,
        Player{session.playerId, session.playerName, session.subscription, session.avatarVersion, session.id, ch});
    rosterChanged(table);
    it->second.seatGeneration = table.rosterGeneration;
    it->second.partyMessageAtJoin = table.lastPartyMessageId;
    it->second.seatedSince = nowInSec();
}

// What a player who gets to a table is answered with
struct LoggedIn {
    std::string authToken; // the new token
};
struct Authenticated { };
struct ChangedTable {
    PartyKind kind = PartyKind::PARTY; // what the table is, as the shared state had it when the player was seated
    std::size_t botCount{}; // and how many bots it has with the player at it
};
using JoinedAs = std::variant<LoggedIn, Authenticated, ChangedTable>;

// The server asks the players of a match whether they are ready, once the last of them is in
auto startMatchReadyCheck(Table& table) -> task<>
{
    PREF_DD(table.id);
    for (auto& readyCheckState : players(table) | rv::transform(&Player::readyCheckState)) {
        readyCheckState = ReadyCheckState::NOT_REQUESTED;
    }
    co_await sendReadyCheckOfServer(table);
}

// The player gets to the table with the seat the shared state gave them: a new player sits down, one who is at the
// table already comes back with this connection. It is the table that tells: the connections of a player get here
// in any order, and the latest session keeps the seat. Returns the session of the connection, an empty one when it
// isn't let in. A player who logs in is new or comes back; one who comes from another table is new.
[[nodiscard]] auto shouldReloadClient(const std::string_view serverBuild, const ClientInfo& client) -> bool
{
    return not std::empty(serverBuild)
        and not std::empty(client.build())
        and client.build() != serverBuild
        and client.reloaded_for() != serverBuild;
}

auto joinTable(
    const TablePtr tablePtr,
    const ChannelPtr ch,
    const Player::Id playerId,
    Player::Name playerName,
    const bool subscription,
    const AvatarVersion avatarVersion,
    const PlayerSession::Id sessionId,
    JoinedAs joinedAs,
    const std::string serverBuild = {}) -> task<PlayerSession>
{
    auto& table = *tablePtr;
    auto session = PlayerSession{};
    if (table.isClosed or table.isFrozen) { co_return session; } // the server stops
    const auto it = table.players.find(playerId);
    const auto isNew = it == std::end(table.players);
    const auto* changedTable = std::get_if<ChangedTable>(&joinedAs);
    // of a player who changes the table, a connection that came later is at the new one already
    if (not isNew and (it->second.sessionId > sessionId or changedTable != nullptr)) {
        PREF_DW(table.id, playerId, sessionId);
        co_await sendClose(ch, AnotherTabConnected);
        co_return session;
    }
    session.playerName = std::move(playerName);
    session.subscription = subscription;
    session.avatarVersion = avatarVersion;
    if (isNew and table.stage == GameStage::UNKNOWN and not table.isGameStarting) {
        table.readyRoundId = 0;
        for (auto& p : players(table)) { p.readyCheckState = ReadyCheckState::NOT_REQUESTED; }
    }
    // the player has taken the place of a bot, if the party was full of them
    const auto replacedBots
        = changedTable != nullptr ? removeSurplusBots(table, changedTable->botCount) : std::vector<Player::Id>{};
    if (isNew) { takeSeat(table, ch, playerId, session, sessionId); }
    const auto seatGeneration = table.player(playerId).seatGeneration;
    PREF_DD(table.id, session.playerName, playerId);
    // the one who made the table what it is may be still on the way here
    if (changedTable != nullptr) { setKind(table, changedTable->kind); }
    // Told now, before anything is waited for: the players get here one at a time, and it is the last of them who
    // makes the server ask
    const auto isLastOfMatch = changedTable != nullptr and isMatchReady(table);
    const auto practiceBootstrap
        = not isNew and (table.kind == PartyKind::PRACTICE or rng::any_of(players(table), &Player::isBot));
    if (practiceBootstrap) {
        ++table.practiceBootstraps;
        ++table.botTurnSerial;
        if (table.dealTimer) { table.dealTimer->cancel(); }
    }
    const auto bootstrap = ex::scope_guard{[&] noexcept {
        if (practiceBootstrap and --table.practiceBootstraps == 0) {
            if (table.dealTimer) { table.dealTimer->cancel(); }
            if (table.practiceOfferBootstrapTimer) { table.practiceOfferBootstrapTimer->cancel(); }
            scheduleBotTurn(table);
        }
    }};
    if (practiceBootstrap) {
        co_await prepareNewSession(table, playerId, session, sessionId);
        if (not table.isSeated(session)) { co_return PlayerSession{}; }
        auto& player = table.player(playerId);
        if (table.kind == PartyKind::PARTY) { player.isLeaving = true; }
        player.reconnectSnapshotPending = true;
        // The response and channel replacement are one step: kind changes before this are reflected in the response,
        // and later ones go to the new channel, after that response.
        player.conn.replaceChannel(table.id, ch);
        const auto idents = playersIdents(table, playerId);
        auto payload = std::string{};
        if (auto* loggedIn = std::get_if<LoggedIn>(&joinedAs)) {
            payload = makeLoginResponse(
                table.id, table.stage, table.kind, playerId, std::move(loggedIn->authToken), idents, serverBuild);
        } else {
            payload = makeAuthResponse(table.id, table.stage, table.kind, session.playerName, idents, serverBuild);
        }
        sendToPracticePlayer(table, player, std::move(payload));
    } else if (changedTable != nullptr) {
        co_await sendPartyStateToOne(table, ch);
    } else if (auto* loggedIn = std::get_if<LoggedIn>(&joinedAs)) {
        co_await sendLoginResponse(table, ch, playerId, std::move(loggedIn->authToken), serverBuild);
    } else {
        co_await sendAuthResponse(table, ch, playerId, session.playerName, serverBuild);
    }
    if (not isNew) {
        co_await reconnectPlayer(table, ch, playerId, session, sessionId, practiceBootstrap);
        co_return session;
    }
    for (const auto& botId : replacedBots) {
        co_await sendToAllExcept(table, makePlayerLeft(table.id, botId, 0, 0), playerId);
    }
    co_await sendPlayerJoined(table, session);
    if (const auto current = table.players.find(playerId);
        current != table.players.end() and current->second.seatGeneration == seatGeneration) {
        current->second.joinAnnounced = true;
    }
    if (table.rosterTimer) { table.rosterTimer->cancel(); }
    co_await sendUserGames(table);
    co_await sendLadder(table);
    // a player may have left while the shared state was asked: nobody is asked then
    if (isLastOfMatch and isMatchReady(table)) { co_await startMatchReadyCheck(table); }
    co_return session;
}

// The player of the session goes to another table, see `leaveTable`. The session of the connection is of the new
// table then; it is empty when the connection isn't let in there. A player who can't go stays and is told why.
auto changeTable(Server& server, const ChannelPtr& ch, PlayerSession& session, MoveTarget target) -> task<>
{
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) { co_return; }
    auto sch = table->sch;
    auto moved = co_await stdx::starts_on(sch, leaveTable(std::move(table), session, std::move(target)));
    if (not moved) {
        PREF_I("{}, {}, error: {}", PREF_V(session.tableId), PREF_V(session.playerId), moved.error());
        const auto maintenance
            = moved.error() == UnderMaintenance ? (co_await server.shared.maintenanceState()).message : LocalizedText{};
        co_await sendToOne(ch, makePartyError(session.tableId, std::move(moved.error()), maintenance));
        co_return;
    }
    // the player as the store has them: an administrator may have renamed them since the connection logged in
    if (not std::empty(moved->playerName)) {
        session.playerName = moved->playerName;
        session.subscription = moved->subscription;
        session.avatarVersion = moved->avatarVersion;
    }
    if (not moved->table) { co_return; }
    sch = moved->table->sch;
    session = co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(moved->table),
            ch,
            session.playerId,
            session.playerName,
            session.subscription,
            session.avatarVersion,
            session.id,
            ChangedTable{.kind = moved->kind, .botCount = moved->botCount}));
}

// The player, whose password is checked or who has just signed up, gets a token and a seat
auto logIn(
    Server& server, const ChannelPtr& ch, const PlayerId playerId, PlayerName playerName, const bool supportsSpectators)
    -> task<PlayerSession>
{
    auto& shared = server.shared;
    auto authToken = generateClientAuthToken();
    co_await shared.addAuthToken(playerId, toServerAuthToken(authToken));
    auto seat = co_await shared.seat(playerId, supportsSpectators);
    if (not seat) {
        // the token of a login that hasn't happened is nobody's
        co_await shared.revokeAuthToken(playerId, toServerAuthToken(authToken));
        // The server is stopping: there is no answer, the connection goes with the others, and the client asks the
        // next server
        if (seat.error() == ServerIsFrozen) {
            PREF_I("the server is stopping, a login gets no answer: {}", PREF_V(playerId));
            co_return PlayerSession{};
        }
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        if (seat.error() == Maintenance) {
            co_await sendToOne(ch, makeLoginMaintenance((co_await shared.maintenanceState()).message));
        } else {
            co_await sendLoginError(ch, std::move(seat.error()));
        }
        co_return PlayerSession{};
    }
    const auto sch = seat->table->sch;
    co_return co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(seat->table),
            ch,
            playerId,
            std::move(playerName),
            seat->subscription,
            seat->avatarVersion,
            seat->sessionId,
            LoggedIn{.authToken = std::move(authToken)},
            server.buildId));
}

auto handleLoginRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    auto loginRequest = makeMethod<LoginRequest>(msg);
    if (not loginRequest) { co_return PlayerSession{}; }
    auto& playerName = *loginRequest->mutable_player_name();
    auto& shared = server.shared;
    PREF_DD(playerName);
    auto isValid = false;
    const auto login = co_await shared.findLogin(playerName);
    if (login) {
        // Argon2 takes tens of milliseconds and 64 MiB: the tables don't wait for it.
        // The checker gets copies: the data may change meanwhile.
        isValid
            = co_await onPasswordCheckers(server, [password = loginRequest->password(), hash = login->passwordHash] {
                  return verifyPassword(password, hash);
              });
    }
    if (not isValid) {
        auto error = fmt::format("unknown {} or wrong password", PREF_V(playerName));
        PREF_DW(error);
        co_await sendLoginError(ch, std::move(error));
        co_return PlayerSession{};
    }
    assert(login);
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    // a suspended user is told so, and until when: the password is right
    if (login->banned) {
        PREF_I("banned: {}, {}", PREF_V(playerName), PREF_V(login->playerId));
        co_await sendToOne(ch, makeLoginBanned(login->bannedUntil, login->banReason));
        co_return PlayerSession{};
    }
    // a user who hasn't accepted the terms of use isn't logged in until they do: the client shows them and asks again
    if (not login->termsAccepted) {
        if (not loginRequest->accept_terms()) {
            PREF_DI(login->playerId, TermsNotAccepted);
            co_await sendToOne(ch, makeLoginTermsRequired());
            co_return PlayerSession{};
        }
        co_await shared.acceptTerms(login->playerId);
        PREF_I("terms of use accepted: {}, {}", PREF_V(playerName), PREF_V(login->playerId));
    }
    co_return co_await logIn(
        server, ch, login->playerId, std::move(playerName), loginRequest->client().supports_spectators());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A new user, made as `pref-cli add --user` makes one, and logged in at once. The answer is the one of a login when
// the user is made, a `SignUpResponse` with what is wrong when not.
auto handleSignUpRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    auto signUpRequest = makeMethod<SignUpRequest>(msg);
    if (not signUpRequest) { co_return PlayerSession{}; }
    auto& playerName = *signUpRequest->mutable_player_name();
    auto& shared = server.shared;
    PREF_DD(playerName);
    auto error = SignUpError::SIGN_UP_OK;
    if (not isValidPlayerName(playerName)) {
        error = SignUpError::SIGN_UP_INVALID_NAME;
    } else if (not isValidPassword(signUpRequest->password())) {
        error = SignUpError::SIGN_UP_INVALID_PASSWORD;
    } else if (isPasswordTheName(playerName, signUpRequest->password())) {
        error = SignUpError::SIGN_UP_PASSWORD_IS_NAME;
    }
    // nobody signs up during the maintenance, and no password is hashed for a name that is taken
    if (error == SignUpError::SIGN_UP_OK and (co_await shared.maintenanceState()).on) {
        error = SignUpError::SIGN_UP_MAINTENANCE;
    }
    if (error == SignUpError::SIGN_UP_OK and co_await shared.isNameTaken(playerName)) {
        error = SignUpError::SIGN_UP_NAME_TAKEN;
    }
    auto playerId = std::optional<PlayerId>{};
    if (error == SignUpError::SIGN_UP_OK) {
        // Argon2, as the check of a password: the tables don't wait for it
        auto passwordHash = co_await onPasswordCheckers(
            server, [password = std::string{signUpRequest->password()}] { return hashPassword(password); });
        // the name may have been taken meanwhile: of those who sign up with it at once, one gets it
        playerId = co_await shared.addUser(playerName, std::move(passwordHash));
        if (not playerId) {
            // A server that is stopping makes no user, who would get no answer and find the name taken at the next
            // one: the connection goes with the others, and the sign-up is made again
            if (server.isFreezing.load(std::memory_order_seq_cst)) {
                PREF_I("the server is stopping, a sign-up gets no answer: {}", PREF_V(playerName));
                co_return PlayerSession{};
            }
            error = SignUpError::SIGN_UP_NAME_TAKEN;
        }
    }
    if (not playerId) {
        co_await sendSignUpError(ch, error);
        co_return PlayerSession{};
    }
    PREF_I("signed up: {}, {}", PREF_V(playerName), PREF_V(*playerId));
    co_return co_await logIn(
        server, ch, *playerId, std::move(playerName), signUpRequest->client().supports_spectators());
}

auto handleAuthRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    const auto authRequest = makeMethod<AuthRequest>(msg);
    if (not authRequest) { co_return PlayerSession{}; }
    if (shouldReloadClient(server.buildId, authRequest->client())) {
        PREF_I("reload requested: client build {}, server build {}", authRequest->client().build(), server.buildId);
        co_await sendToOne(ch, makeAuthReload(server.buildId));
        co_return PlayerSession{};
    }
    const auto& playerId = authRequest->player_id();
    auto& shared = server.shared;
    auto user = co_await shared.authenticate(playerId, toServerAuthToken(authRequest->auth_token()));
    if (not user) {
        auto error = fmt::format("unknown {} or wrong auth token", PREF_V(playerId));
        PREF_DW(error);
        co_await sendAuthError(ch, std::move(error));
        co_return PlayerSession{};
    }
    // as with the password (see `handleLoginRequest`); the token stays, for when the ban ends
    if (user->banned) {
        PREF_I("banned: {}", PREF_V(playerId));
        co_await sendToOne(ch, makeAuthBanned(user->bannedUntil, user->banReason));
        co_return PlayerSession{};
    }
    if (not user->termsAccepted) {
        if (not authRequest->accept_terms()) {
            PREF_DI(playerId, TermsNotAccepted);
            co_await sendToOne(ch, makeAuthTermsRequired());
            co_return PlayerSession{};
        }
        co_await shared.acceptTerms(playerId);
        PREF_I("terms of use accepted: {}, {}", PREF_V(user->playerName), PREF_V(playerId));
    }
    auto seat = co_await shared.seat(playerId, authRequest->client().supports_spectators());
    if (not seat) {
        if (seat.error() == ServerIsFrozen) {
            PREF_I("the server is stopping, a login gets no answer: {}", PREF_V(playerId));
            co_return PlayerSession{};
        }
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        if (seat.error() == Maintenance) {
            co_await sendToOne(ch, makeAuthMaintenance((co_await shared.maintenanceState()).message));
        } else {
            co_await sendAuthError(ch, std::move(seat.error()));
        }
        co_return PlayerSession{};
    }
    const auto sch = seat->table->sch;
    co_return co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(seat->table),
            ch,
            Player::Id{playerId},
            std::move(user->playerName),
            seat->subscription,
            seat->avatarVersion,
            seat->sessionId,
            Authenticated{},
            server.buildId));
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

template<typename Method>
[[nodiscard]] auto makeActiveTableMethod(const Table& table, const Message& msg) -> std::optional<Method>
{
    auto result = makeTableMethod<Method>(table, msg);
    if (result and isDealer(table, result->player_id())) { return {}; }
    return result;
}

auto handleLogout(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    auto logout = makeTableMethod<Logout>(table, msg);
    if (not logout or logout->player_id() != session.playerId) { co_return; }
    auto& playerId = *logout->mutable_player_id();
    PREF_DD(table.id, playerId);
    // of now: the player may come back with another connection while the token is revoked, and stays then
    const auto sessionId = table.player(playerId).sessionId;
    co_await table.shared.revokeAuthToken(playerId, toServerAuthToken(logout->auth_token()));
    co_await removePlayer(table, std::move(playerId), sessionId, true);
}

// Returns whether the player leaves the table with their answer: a solo player who isn't ready for the match they
// were found is solo again, and the others go on looking for one
auto handleReadyCheck(Table& table, const PlayerSession& session, const Message& msg) -> task<bool>
{
    const auto readyCheck = makeTableMethod<ReadyCheck>(table, msg);
    if (not readyCheck or readyCheck->player_id() != session.playerId) { co_return false; }
    const auto playerId = readyCheck->player_id();
    const auto state = readyCheck->state();
    PREF_D("{}, {}, state: {}", PREF_V(table.id), PREF_V(playerId), ReadyCheckState_Name(state));
    // a game is of three or four players: two aren't ready for whoever joins them later. A match has one game.
    if (not canStartTableGame(table)
        or table.isMatchPlayed
        or table.stage != GameStage::UNKNOWN
        or table.isGameStarting) {
        co_return false;
    }
    const auto fourHumans
        = table.kind == PartyKind::PARTY and std::size(table.players) == MaxPlayers and not hasBots(table);
    if (state == ReadyCheckState::REQUESTED) {
        const auto roster = sortedPartyIds(table);
        const auto supplied
            = std::vector<std::string>{readyCheck->roster_player_id().begin(), readyCheck->roster_player_id().end()};
        if ((fourHumans or not supplied.empty()) and supplied != roster) { co_return false; }
        if (fourHumans) {
            const auto generation = table.rosterGeneration;
            while (rng::any_of(players(table), [](const Player& p) { return not p.joinAnnounced; })) {
                if (not table.rosterTimer) {
                    table.rosterTimer.emplace(table.ex);
                    table.rosterTimer->expires_at(std::chrono::steady_clock::time_point::max());
                }
                co_await table.rosterTimer->async_wait();
                if (table.isClosed
                    or table.isFrozen
                    or not table.isSeated(session)
                    or table.rosterGeneration != generation
                    or table.kind != PartyKind::PARTY
                    or hasBots(table)
                    or not canStartTableGame(table)
                    or table.isMatchPlayed
                    or table.stage != GameStage::UNKNOWN
                    or table.isGameStarting
                    or sortedPartyIds(table) != supplied) {
                    co_return false;
                }
            }
        }
    }
    if (not fourHumans and state != ReadyCheckState::REQUESTED and readyCheck->round_id() != 0) { co_return false; }
    if (fourHumans and state != ReadyCheckState::REQUESTED
        and ((state != ReadyCheckState::ACCEPTED and state != ReadyCheckState::DECLINED)
             or table.readyRoundId == 0 or readyCheck->round_id() != table.readyRoundId)) {
        co_return false;
    }
    auto bots = std::vector<PlayerId>{};
    if (state == ReadyCheckState::REQUESTED) {
        table.decisionOddsEnabled = not readyCheck->disable_decision_odds();
        if (fourHumans) {
            // IDs must not collide when a player changes tables with an old answer still in flight.
            static auto nextRoundId = std::atomic<std::uint64_t>{};
            table.readyRoundId = ++nextRoundId;
            if (table.readyRoundId == 0) { table.readyRoundId = ++nextRoundId; }
        }
        for (auto& player : players(table)) {
            player.readyCheckState = player.isBot ? ReadyCheckState::ACCEPTED : ReadyCheckState::NOT_REQUESTED;
            if (player.isBot) { bots.push_back(player.id); }
        }
    }
    table.player(playerId).readyCheckState = (state == ReadyCheckState::REQUESTED) ? ReadyCheckState::ACCEPTED : state;
    // Decided before the message is forwarded: the players may answer at the same moment,
    // and only the answer that completes the check starts the game
    const auto isCheckCompleted = isEveryoneReady(table);
    const auto isLeaving = state == ReadyCheckState::DECLINED
        and table.kind == PartyKind::MATCH
        and table.stage == GameStage::UNKNOWN
        and not table.isGameStarting;
    const auto roundId = table.readyRoundId;
    if (fourHumans and state == ReadyCheckState::DECLINED) { table.readyRoundId = 0; }
    if (fourHumans) {
        const auto channels = players(table)
            | rv::filter([&](const Player& p) { return state == ReadyCheckState::REQUESTED or p.id != playerId; })
            | rv::transform([](const Player& p) { return p.conn.ch; })
            | rng::to_vector;
        const auto payload = makeReadyCheck(table.id, playerId, state, roundId);
        const auto expectedRound = state == ReadyCheckState::DECLINED ? 0 : roundId;
        for (const auto& ch : channels) {
            if (table.readyRoundId != expectedRound or table.stage != GameStage::UNKNOWN or table.isGameStarting) {
                break;
            }
            if (ch) { co_await sendToOne(ch, payload); }
        }
    } else {
        co_await forwardToAllExcept(table, msg, playerId);
    }
    for (const auto& bot : bots) {
        if (table.stage != GameStage::UNKNOWN
            or not table.players.contains(bot)
            or table.player(bot).readyCheckState != ReadyCheckState::ACCEPTED) {
            break;
        }
        co_await sendToAll(table, makeReadyCheck(table.id, bot, ReadyCheckState::ACCEPTED));
    }
    if (isCheckCompleted and (not fourHumans or table.readyRoundId == roundId) and isEveryoneReady(table)) {
        co_await startGame(table);
    }
    co_return isLeaving;
}

auto handleBidding(Table& table, const Message& msg) -> task<>
{
    auto bidding = makeActiveTableMethod<Bidding>(table, msg);
    if (not bidding) { co_return; }
    const auto playerId = bidding->player_id();
    auto& bid = *bidding->mutable_bid();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, bid);
    table.dealRecord.bids.emplace_back(playerId, bid);
    table.player(playerId).bid = std::move(bid);
    const auto isDealOn = dealGuard(table);
    // the viewers of the player are told what the player knows without being told
    mirrorToSpectators(table, playerId, makeBidding(table.id, playerId, table.player(playerId).bid));
    co_await forwardToAllExcept(table, msg, playerId);
    if (not isDealOn()) { co_return; }
    updateStageGame(table);
    if (table.passGame.now) {
        co_await sendOpenTalon(table);
        if (not isDealOn()) { co_return; }
    }
    advanceWhoseTurn(table, table.stage);
    co_await publishPlayerTurn(table);
}

auto startPlayingFromForehand(Table& table) -> task<>;
auto finishDeal(Table& table, bool isDownThreeTricks = false) -> task<>;

auto handleDiscardTalon(Table& table, const Message& msg) -> task<>
{
    auto discardTalon = makeActiveTableMethod<DiscardTalon>(table, msg);
    if (not discardTalon) { co_return; }
    const auto playerId = discardTalon->player_id();
    auto& declarer = table.player(playerId);
    // Nobody is told of a discard, its own player knows it: their viewers are told here. The copy is taken before the
    // cards are moved out of the message.
    const auto discarded = makeMessage(*discardTalon).SerializeAsString();
    if (const auto isDownThreeTricks = discardTalon->bid() == PREF_PASS; isDownThreeTricks) {
        if (table.stage != GameStage::TALON_PICKING
            or table.betweenDeals
            or table.whoseTurnId() != playerId
            or declarer.bid.contains(PREF_MIS)
            or not std::empty(table.talon.discardedCards)) {
            co_return;
        }
        mirrorToSpectators(table, playerId, discarded);
        declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid)) - 3;
        assert(declarer.tricksTaken >= 3 and declarer.tricksTaken <= 7);
        for (auto& p : getTwoPassers(table)) { p.get().whistingChoice = PREF_PASS; }
        co_await finishDeal(table, true);
        co_return;
    }
    mirrorToSpectators(table, playerId, discarded);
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
    const auto finalBid = bid;
    const auto isDealOn = dealGuard(table);
    co_await sendBidding(table, playerId, finalBid);
    if (not isDealOn()) { co_return; }
    table.stage
        = finalBid.contains(PREF_SIX) and finalBid.contains(PREF_SPADE) ? GameStage::PLAYING : GameStage::WHISTING;
    if (table.stage == GameStage::PLAYING) { // Stalingrad
        auto passerIds = std::vector<Player::Id>{};
        for (auto& p : getTwoPassers(table)) {
            p.get().whistingChoice = PREF_WHIST;
            passerIds.push_back(p.get().id);
            table.dealRecord.whisting.emplace_back(p.get().id, PREF_WHIST);
        }
        for (const auto& id : passerIds) {
            co_await sendWhisting(table, id, PREF_WHIST);
            if (not isDealOn()) { co_return; }
        }
        co_await startPlayingFromForehand(table);
        co_return;
    }
    advanceWhoseTurn(table);
    co_await publishPlayerTurn(table);
}

auto handlePingPong(const Message& msg, const ChannelPtr& ch) -> task<>
{
    const auto pingPong = makeMethod<PingPong>(msg);
    if (not pingPong) { co_return; }
    co_await sendPingPong(msg, ch);
}

} // namespace

// Waits `Table::dealPause` before the next deal, as long as the game isn't paused: a pause holds what is left of the
// wait (the pause handler stores it, at the moment of the pause) and a resume gives it back, so the deal never starts
// during a pause. Returns whether the game is still on (a player may have left, or the table is closed); a game that
// isn't on at the start is not waited for, and the timer of the table is left alone.
auto waitBetweenDeals(Table& table, const std::int32_t gameId) -> task<bool>
{
    const auto isGameOn = [&] {
        return not table.isClosed
            and not table.isFrozen
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId;
    };
    // a detached wait may start after the game is gone: the timer may be another game's by now
    if (not isGameOn()) { co_return false; }
    if (not table.dealTimer) { table.dealTimer.emplace(table.ex); }
    table.dealDelayLeft = table.dealPause;
    table.dealDelayHeld = false;
    table.isDealDelayed = true;
    auto _ = ex::scope_guard{[&] noexcept {
        if (table.gameId == gameId) { table.isDealDelayed = false; }
    }};
    for (;;) {
        auto& timer = *table.dealTimer;
        if (table.isPaused() or table.hasAwaitingReturn() or table.practiceBootstraps != 0) {
            // Held before the timer is armed with the sentinel: a resume and another pause may be handled before this
            // wait wakes, and the pause handler must not take the sentinel's expiry for what is left of the wait
            table.dealDelayHeld = true;
            // woken by the resume (or by the end of the game)
            timer.expires_at(std::chrono::steady_clock::time_point::max());
            co_await timer.async_wait();
            if (not isGameOn()) { co_return false; }
            continue;
        }
        table.dealDelayHeld = false;
        timer.expires_after(table.dealDelayLeft.load());
        const auto [error] = co_await timer.async_wait();
        if (not isGameOn()) { co_return false; }
        // woken by a pause, or by a pause and its resume, which left what remained in `dealDelayLeft`: wait on
        if (not error and not table.isPaused() and not table.hasAwaitingReturn() and table.practiceBootstraps == 0) {
            co_return true;
        }
    }
}

namespace {

// Deals the next deal of the game `gameId`, unless the game is gone: a detached step may meet a table that has been
// closed, or whose player has left (the game is over then), at each wait
auto startNextDeal(Table& table, const std::int32_t gameId) -> task<>
{
    const auto isGameOn = [&] {
        return not table.isClosed
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId
            and canStartTableGame(table)
            and std::size(table.players) == std::size(table.tableOrder);
    };
    if (not isGameOn()) { co_return; }
    setNextDealTurn(table);
    co_await dealCards(table);
    if (not isGameOn()) { co_return; }
    co_await sendForehand(table);
    if (not isGameOn()) { co_return; }
    table.stage = GameStage::BIDDING;
    co_await publishPlayerTurn(table);
}

// On the strand of the table, held by `tablePtr`: waits for the next deal as long as the game is on, and deals
auto nextDealAfterWait(const TablePtr tablePtr, const std::int32_t gameId) -> task<>
{
    auto& table = *tablePtr;
    // a player may have left during the wait: that game is over
    if (not co_await waitBetweenDeals(table, gameId)) { co_return; }
    co_await startNextDeal(table, gameId);
}

auto finishDeal(Table& table, const bool isDownThreeTricks) -> task<>
{
    const auto gameId = table.gameId;
    // nobody has a turn until the next deal: the clock stops before anything is waited for
    stopTurnClock(table);
    notifyTurnClock(table);
    ++table.botTurnSerial;
    table.pendingOddsDiscard.reset();
    if (table.oddsTimer) { table.oddsTimer->cancel(); }
    const auto isGameOver = co_await dealFinished(table, isDownThreeTricks);
    if (not isGameOver) { co_return; } // a player has left: that game is over
    PREF_DD(table.id, *isGameOver);
    if (*isGameOver) {
        const auto practice = table.kind == PartyKind::PRACTICE;
        clearGameState(table);
        if (not practice and not table.isClosed) { co_await table.shared.endGame(table.id); }
        if (practice and not table.isClosed) { co_await table.shared.endPracticeGame(table.id); }
        // the players of a match don't play another game together: each one is solo again
        if (table.isMatchPlayed or table.legacyPractice) {
            co_await sendLeaveMatch(table);
        } else if (practice) {
            co_await returnBotParty(table);
        }
        co_return;
    }
    // The wait before the next deal doesn't belong to the connection of the player who played the last card: that one
    // reads its next message only when this step is over, so they couldn't pause, resume or do anything else meanwhile.
    // Without a wait to hold (none is set and no pause is on), the deal follows at once, in this step.
    if (table.dealScope == nullptr or (table.dealPause == 0ms and not table.isPaused())) {
        if (table.dealPause != 0ms and not co_await waitBetweenDeals(table, gameId)) { co_return; }
        co_await startNextDeal(table, gameId);
        co_return;
    }
    table.dealScope->spawn(
        stdx::starts_on(table.sch, nextDealAfterWait(table.shared_from_this(), gameId))
        | stdx::upon_error(Detached("nextDealAfterWait")));
}

auto updateDeclarerTakenTricks(Table& table) -> void
{
    auto& declarer = getDeclarer(table);
    declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid));
}

// Copies what it sends: the players may be gone after a wait
auto openCards(Table& table) -> task<>
{
    const auto& [p0, p1] = getTwoPassers(table);
    const auto ids = std::array{p0.get().id, p1.get().id};
    const auto hands = std::array{p0.get().hand, p1.get().hand};
    co_await sendDealCardsExcept(table, ids[0], hands[0]);
    co_await sendDealCardsExcept(table, ids[1], hands[1]);
}

auto startPlayingFromForehand(Table& table) -> task<>
{
    forehandsTurn(table);
    table.stage = GameStage::PLAYING;
    co_await publishPlayerTurn(table);
}

auto handleHowToPlayChoice(Table& table, Player& player) -> task<>
{
    const auto isDealOn = dealGuard(table);
    if (player.howToPlayChoice == PREF_OPENLY) {
        co_await openCardsAndLetAnotherWhisterPlay(table);
        if (not isDealOn()) { co_return; }
    }
    co_await startPlayingFromForehand(table);
}

auto handleWhisting(Table& table, const Message& msg) -> task<>
{
    using enum WhistingChoice;
    using enum GameStage;
    const auto whisting = makeActiveTableMethod<Whisting>(table, msg);
    if (not whisting) { co_return; }
    const auto playerId = whisting->player_id();
    const auto choice = whisting->choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    table.dealRecord.whisting.emplace_back(playerId, choice);
    table.player(playerId).whistingChoice += choice; // Pass + Whist, Pass + Pass, etc.
    const auto isDealOn = dealGuard(table);
    mirrorToSpectators(table, playerId, makeWhisting(table.id, playerId, choice));
    co_await forwardToAllExcept(table, msg, playerId);
    if (not isDealOn()) { co_return; }
    if (table.isHalfWhistAfterPass()) {
        advanceWhoseTurn(table); // skip declarer
        advanceWhoseTurn(table);
        table.stage = WHISTING;
        co_return co_await publishPlayerTurn(table);
    }
    if (table.isWhistAfterHalfWhist()) {
        auto& halfWhister = playerByWhistingChoice(table.players, HalfWhist);
        auto& whister = playerByWhistingChoice(table.players, PassWhist);
        halfWhister.whistingChoice = PREF_PASS;
        whister.whistingChoice = PREF_WHIST;
        const auto halfWhisterId = halfWhister.id;
        co_await sendWhisting(table, halfWhisterId, PREF_PASS);
        if (not isDealOn()) { co_return; }
        table.stage = HOW_TO_PLAY;
        co_return co_await publishPlayerTurn(table);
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
        } else {
            if (table.areWhistersWhist()) {
                co_await openCards(table);
            } else {
                assert(table.areWhistersPassAndWhist());
                co_await openCardsAndLetAnotherWhisterPlay(table);
            }
            if (not isDealOn()) { co_return; }
            co_await sendMiserCards(table);
            if (not isDealOn()) { co_return; }
        }
        co_return co_await startPlayingFromForehand(table);
    }
    if (bothWhist) {
        if (contractLevel == ContractLevel::Ten) {
            co_await openCards(table);
            if (not isDealOn()) { co_return; }
        }
        co_return co_await startPlayingFromForehand(table);
    }
    if (oneWhist) {
        if (choice != PREF_WHIST) { setWhoseTurn(table, playerByWhistingChoice(table.players, Whist).id); }
        if (contractLevel == ContractLevel::Ten) {
            auto& whister = playerByWhistingChoice(table.players, Whist);
            whister.howToPlayChoice = PREF_OPENLY;
            const auto whisterId = whister.id;
            co_await sendHowToPlay(table, whisterId, PREF_OPENLY);
            if (not isDealOn()) { co_return; }
            co_return co_await handleHowToPlayChoice(table, table.player(whisterId));
        }
        table.stage = HOW_TO_PLAY;
        co_return co_await publishPlayerTurn(table);
    }
    advanceWhoseTurn(table);
    table.stage = WHISTING;
    co_return co_await publishPlayerTurn(table);
}

auto handleHowToPlay(Table& table, const Message& msg) -> task<>
{
    auto howToPlay = makeActiveTableMethod<HowToPlay>(table, msg);
    if (not howToPlay) { co_return; }
    const auto playerId = howToPlay->player_id();
    auto& choice = *howToPlay->mutable_choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    table.player(playerId).howToPlayChoice = std::move(choice);
    const auto isDealOn = dealGuard(table);
    mirrorToSpectators(table, playerId, makeHowToPlay(table.id, playerId, table.player(playerId).howToPlayChoice));
    co_await forwardToAllExcept(table, msg, playerId);
    if (not isDealOn()) { co_return; }
    co_await handleHowToPlayChoice(table, table.player(playerId));
}

auto resetPassGameIfNeeded(Table& table) -> void
{
    if (table.passGame.round != 0 and hasDeclarerFulfilledContract(table)) { table.passGame.resetRound(); }
}

[[nodiscard]] auto isActiveDefender(const Player& player) -> bool
{ return player.bid == PREF_PASS and player.whistingChoice == PREF_WHIST; }

[[nodiscard]] auto isOpenContractPlay(Table& table) -> bool
{
    if (table.stage != GameStage::PLAYING or table.passGame.now) { return false; }
    return isMiserOrTenGame(getDeclarer(table))
        or rng::any_of(players(table), equalTo(PREF_OPENLY), &Player::howToPlayChoice);
}

// Whom a proposal asks: the declarer's, the active defenders; a defender's, the declarer and the other active defender
[[nodiscard]] auto offerOpponent(const Player& requester, const Player& other) -> bool
{
    if (std::empty(other.bid)) { return false; } // the dealer of a table of four sits out
    return requester.bid == PREF_PASS ? other.bid != PREF_PASS : isActiveDefender(other);
}

[[nodiscard]] auto offerNeedsReply(const Player& requester, const Player& other) -> bool
{
    return offerOpponent(requester, other)
        or (requester.id != other.id and isActiveDefender(requester) and isActiveDefender(other));
}

// A proposal is a turn for each unanswered player: a counter goes back to the previous requester, otherwise in table
// order. An answer from someone else must not refill the current responder's turn. The card-play turn stays unchanged.
auto updateOfferReplyClock(Table& table, Player::Id preferred = {}) -> void
{
    const auto requester = rng::find_if(players(table), equalTo(Offer::OFFER_REQUESTED), &Player::offer);
    if (requester == players(table).end()) { return; }
    const auto unanswered = [&](const Player::Id& id) {
        const auto& player = table.player(id);
        return offerNeedsReply(*requester, player) and player.offer != Offer::OFFER_ACCEPTED;
    };
    if (not std::empty(table.turnClock.playerId) and unanswered(table.turnClock.playerId)) { return; }
    if (not std::empty(preferred) and unanswered(preferred)) {
        startTurnClock(table, std::move(preferred));
        return;
    }
    for (const auto& id : table.tableOrder) {
        if (not unanswered(id)) { continue; }
        startTurnClock(table, id);
        return;
    }
    stopTurnClock(table);
    notifyTurnClock(table);
}

[[nodiscard]] auto hasBotOfferResponder(Table& table, const Player& requester) -> bool
{
    return rng::any_of(players(table), [&](const Player& p) { return p.isBot and offerNeedsReply(requester, p); });
}

// The remaining tricks as a proposal of `requested` tricks for the declarer splits them: the active defenders share the
// rest, the first of them in the table order having the odd one. Indexed by the seats of the table order.
[[nodiscard]] auto negotiatedTableSplit(Table& table, const int requested) -> std::array<int, MaxPlayers>
{
    const auto remaining = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
    const auto declarerTricks = std::clamp(requested, 0, remaining);
    auto tricks = std::array<int, MaxPlayers>{};
    auto whisters = 0;
    for (const auto& id : table.tableOrder) { whisters += static_cast<int>(isActiveDefender(table.player(id))); }
    auto defensiveTricks = remaining - declarerTricks;
    for (auto seat = 0uz; seat < std::size(table.tableOrder); ++seat) {
        const auto& player = table.player(table.tableOrder[seat]);
        if (std::empty(player.bid)) { continue; }
        if (player.bid != PREF_PASS) {
            tricks[seat] = declarerTricks;
        } else if (isActiveDefender(player) and whisters > 0) {
            tricks[seat] = (defensiveTricks + whisters - 1) / whisters;
            defensiveTricks -= tricks[seat];
            --whisters;
        }
    }
    return tricks;
}

// Whether `player` may propose now, for every table (friends, matchmaking, practice) and every kind of play: on their
// own turn only (the active whister also on the passive one's, playing that hand), once per turn, in open play or an
// all-pass deal, not after "Don't ask again", and with someone to answer.
[[nodiscard]] auto mayRequestOffer(Table& table, const Player& player, const int tricks) -> bool
{
    if (table.stage != GameStage::PLAYING or clockPlayerId(table) != player.id) { return false; }
    if (table.passGame.now) { return tricks == 0; }
    if (not isOpenContractPlay(table) or (table.isDeclarerFirstMiserTurn and hasBotOfferResponder(table, player))) {
        return false;
    }
    const auto isDeclarer = player.bid != PREF_PASS;
    if (isDeclarer ? table.declarerOffersBlocked : table.defenderOffersBlocked) { return false; }
    if (player.offeredThisTurn or (not isDeclarer and not isActiveDefender(player))) { return false; }
    const auto remaining = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
    return tricks >= 0
        and tricks <= remaining
        and rng::any_of(players(table), [&](const Player& p) { return offerNeedsReply(player, p); });
}

// Every player gets the state of the table as it is when it is sent to them. The channels are taken first: a player
// may leave while a send waits, and the players can't be iterated across it.
auto sendGameStateToAll(const Table& table) -> task<>
{
    const auto channels = players(table) | rv::transform([](const Player& p) { return p.conn.ch; }) | rng::to_vector;
    for (const auto& ch : channels) { co_await sendGameState(table, ch); }
}

auto handleMakeOffer(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto makeOffer = makeActiveTableMethod<MakeOffer>(table, msg);
    if (not makeOffer or makeOffer->player_id() != session.playerId) { co_return; }
    const auto playerId = makeOffer->player_id();
    const auto offerRequest = makeOffer->offer();
    const auto requestedTricks = makeOffer->tricks();
    PREF_D(
        "{}, {}, offer: {}, tricks: {}", PREF_V(table.id), PREF_V(playerId), Offer_Name(offerRequest), requestedTricks);
    auto& player = table.player(playerId);
    // The sender's client may be waiting for an answer, as in practice: a refusal goes to the sender only. The seat is
    // looked up again: it may be gone after a wait, and then so is the deal, and there is nobody to tell.
    const auto refuse = [&](const std::string_view why) {
        const auto it = table.players.find(playerId);
        if (it == table.players.end()) { return; }
        PREF_D("{}, {}, offer refused: {}", PREF_V(table.id), PREF_V(playerId), why);
        notifyGamePauseToOne(table, it->second.conn.ch, playerId, "MakeOffer");
    };
    if (makeOffer->reconnect_snapshot() or makeOffer->offered_tricks_mask() != 0) {
        co_return refuse("snapshot and mask are server-only");
    }
    if (table.stage != GameStage::PLAYING or table.betweenDeals or table.isGameFinishing) {
        refuse("no card play");
        co_return;
    }
    const auto isPassGame = table.passGame.now;
    const auto isDeclarerOffer = player.bid != PREF_PASS;
    const auto isOfferBlocked = [&] {
        return not isPassGame and (isDeclarerOffer ? table.declarerOffersBlocked : table.defenderOffersBlocked);
    };
    const auto findRequester
        = [&] { return rng::find_if(players(table), equalTo(Offer::OFFER_REQUESTED), &Player::offer); };
    const auto isDealOn = dealGuard(table);
    if (makeOffer->decline_for_deal() and offerRequest != Offer::OFFER_DECLINED) {
        refuse("only a decline blocks the proposals");
        co_return;
    }
    if ((offerRequest == Offer::OFFER_ACCEPTED or offerRequest == Offer::OFFER_DECLINED) and requestedTricks != 0) {
        co_return refuse("reply has a trick count");
    }
    auto requesterIsDeclarer = false;
    if (table.offerPublishing) { co_return refuse("proposal is being published"); }
    if (offerRequest != Offer::OFFER_REQUESTED) {
        // Only a player who must answer may, and only while a proposal waits for answers
        const auto requesterIt = findRequester();
        if (isPassGame
            or not isOpenContractPlay(table)
            or (offerRequest != Offer::OFFER_ACCEPTED
                and offerRequest != Offer::OFFER_DECLINED
                and offerRequest != Offer::OFFER_COUNTERED)
            or requesterIt == players(table).end()
            or (makeOffer->proposal_id() != table.pendingOfferId
                and (makeOffer->proposal_id() != 0 or table.counteredOffer))
            or (offerRequest == Offer::OFFER_COUNTERED and makeOffer->proposal_id() == 0)
            or not offerNeedsReply(*requesterIt, player)
            or player.offer == Offer::OFFER_ACCEPTED // who has accepted has answered
            // two defenders who answer each other have no proposals of the other to block
            or (makeOffer->decline_for_deal() and (requesterIt->bid == PREF_PASS) == (player.bid == PREF_PASS))) {
            refuse("nothing to answer");
            co_return;
        }
        requesterIsDeclarer = requesterIt->bid != PREF_PASS;
    }
    if (offerRequest == Offer::OFFER_DECLINED) {
        auto reply = *makeOffer;
        reply.set_proposal_id(table.pendingOfferId);
        table.pendingOfferId = 0;
        table.offeredTricksMask = 0;
        // Declining completes the reply turn; playing the next card gets a whole turn of its own.
        startTurnClock(table);
        if (makeOffer->decline_for_deal()) {
            (requesterIsDeclarer ? table.declarerOffersBlocked : table.defenderOffersBlocked) = true;
            for (auto& p : players(table)) {
                p.offer = Offer::NO_OFFER;
                p.offerTricks = 0;
            }
            co_return co_await forwardToAll(table, makeMessage(reply));
        }
        for (auto& p : players(table)) { p.offer = Offer::NO_OFFER; }
        co_return co_await forwardToAllExcept(table, makeMessage(reply), playerId);
    }
    if (offerRequest == Offer::OFFER_COUNTERED) {
        const auto remaining = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
        if (requestedTricks < 0
            or requestedTricks > remaining
            or (table.offeredTricksMask & (1u << requestedTricks)) != 0
            or isOfferBlocked()
            or (not isDeclarerOffer and not isActiveDefender(player))) {
            co_return refuse("invalid counteroffer");
        }
        // Publishing may wait: the sender has acted, but nobody can answer until the proposal is published.
        const auto previousRequesterId = findRequester()->id;
        stopTurnClock(table);
        notifyTurnClock(table);
        for (auto& p : players(table)) { p.offer = Offer::NO_OFFER; }
        player.offer = Offer::OFFER_REQUESTED;
        player.offerTricks = requestedTricks;
        table.pendingOfferId = ++table.nextOfferId;
        table.offeredTricksMask |= 1u << requestedTricks;
        table.counteredOffer = true;
        table.offerPublishing = true;
        if (isDeclarerOffer) {
            player.handRevealed = true;
            co_await sendDealCardsExcept(table, player.id, player.hand);
            if (not isDealOn()) {
                table.offerPublishing = false;
                co_return;
            }
        }
        if (getDeclarer(table).bid.contains(PREF_MIS)) { co_await sendMiserCards(table); }
        if (not isDealOn()) {
            table.offerPublishing = false;
            co_return;
        }
        if (table.isDeclarerFirstMiserTurn and getDeclarer(table).bid.contains(PREF_MIS)) {
            auto hands = std::vector<std::pair<Player::Id, Hand>>{};
            for (auto& defender : players(table)) {
                if (defender.bid != PREF_PASS) { continue; }
                defender.handRevealed = true;
                hands.emplace_back(defender.id, defender.hand);
            }
            for (const auto& [id, hand] : hands) {
                co_await sendDealCardsExcept(table, id, hand);
                if (not isDealOn()) {
                    table.offerPublishing = false;
                    co_return;
                }
            }
        }
        auto replacement = *makeOffer;
        replacement.set_proposal_id(table.pendingOfferId);
        replacement.set_offered_tricks_mask(table.offeredTricksMask);
        co_await forwardToAll(table, makeMessage(replacement));
        table.offerPublishing = false;
        if (isDealOn()) { updateOfferReplyClock(table, previousRequesterId); }
        co_return;
    }
    if (offerRequest == Offer::OFFER_REQUESTED) {
        if (makeOffer->proposal_id() != 0
            or table.pendingOfferId != 0
            or not mayRequestOffer(table, player, requestedTricks)) {
            refuse("not allowed now");
            co_return;
        }
        // Claim the turn's proposal before waiting for anything: a second request meanwhile is refused.
        player.offeredThisTurn = true;
        if (not isPassGame) {
            stopTurnClock(table);
            notifyTurnClock(table);
            player.offer = Offer::OFFER_REQUESTED;
            player.offerTricks = requestedTricks;
            table.pendingOfferId = ++table.nextOfferId;
            table.offeredTricksMask = 1u << requestedTricks;
            table.counteredOffer = false;
            table.offerPublishing = true;
        }
        {
            if (isDeclarerOffer and not isPassGame) {
                player.handRevealed = true;
                co_await sendDealCardsExcept(table, player.id, player.hand);
            }
            // a deal that is gone has nobody to tell; a block that came meanwhile is told to the sender
            if (not isDealOn()) {
                table.offerPublishing = false;
                co_return;
            }
            if (isOfferBlocked()) {
                table.offerPublishing = false;
                table.pendingOfferId = 0;
                startTurnClock(table);
                refuse("blocked meanwhile");
                co_return;
            }
            if (not isPassGame and getDeclarer(table).bid.contains(PREF_MIS)) { co_await sendMiserCards(table); }
            if (not isDealOn()) {
                table.offerPublishing = false;
                co_return;
            }
            if (isOfferBlocked()) {
                table.offerPublishing = false;
                table.pendingOfferId = 0;
                startTurnClock(table);
                refuse("blocked meanwhile");
                co_return;
            }
        }
        for (auto& offer :
             players(table) | rv::filter(notEqualTo(playerId), &Player::id) | rv::transform(&Player::offer)) {
            offer = Offer::NO_OFFER;
        }
        player.offerTricks = requestedTricks;
        if (isPassGame) {
            const auto remainingTricks = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
            player.tricksTaken += remainingTricks;
            table.dealRecord.end = DealEnd::DEAL_END_CONCESSION;
            table.dealRecord.offerPlayerId = playerId;
            PREF_DD(table.id, playerId, remainingTricks, player.tricksTaken);
            // a concession needs no answer: the others are told of it, then of the settlement, as in practice
            co_await forwardToAllExcept(table, msg, playerId);
            if (not isDealOn()) { co_return; }
            co_await sendGameStateToAll(table);
            if (not isDealOn()) { co_return; }
            co_return co_await finishDeal(table);
        }
        // Record the request before forwarding it so a reply can act on it during the broadcast.
        player.offer = offerRequest;
        auto request = *makeOffer;
        request.set_proposal_id(table.pendingOfferId);
        request.set_offered_tricks_mask(table.offeredTricksMask);
        co_await forwardToAll(table, makeMessage(request));
        table.offerPublishing = false;
        if (isDealOn()) { updateOfferReplyClock(table); }
        co_return;
    }
    // OFFER_ACCEPTED, recorded before the others are told, so that the answers that follow count it
    const auto acceptedProposalId = table.pendingOfferId;
    player.offer = Offer::OFFER_ACCEPTED;
    updateOfferReplyClock(table);
    auto reply = *makeOffer;
    reply.set_proposal_id(acceptedProposalId);
    co_await forwardToAllExcept(table, makeMessage(reply), playerId);
    if (not isDealOn() or table.pendingOfferId != acceptedProposalId) { co_return; }
    const auto requesterIt = findRequester();
    if (requesterIt == players(table).end()) { co_return; }
    const auto& requester = *requesterIt;
    const auto answered = rng::count_if(players(table), [&](const Player& p) {
        return offerNeedsReply(requester, p) and p.offer == Offer::OFFER_ACCEPTED;
    });
    if (answered != rng::count_if(players(table), [&](const Player& p) { return offerNeedsReply(requester, p); })) {
        co_return;
    }
    table.offerPublishing = true; // settlement owns the deal until it is cleared for the next one
    const auto split = negotiatedTableSplit(table, requester.offerTricks);
    for (auto seat = 0uz; seat < std::size(table.tableOrder); ++seat) {
        table.player(table.tableOrder[seat]).tricksTaken += split[seat];
    }
    PREF_DD(table.id, requester.id, requester.offerTricks, split);
    table.dealRecord.end = DealEnd::DEAL_END_OFFER;
    table.dealRecord.offerPlayerId = requester.id;
    table.dealRecord.offerTricks = requester.offerTricks;
    // settled: a late answer finds nothing to answer
    for (auto& p : players(table)) { p.offer = Offer::NO_OFFER; }
    table.pendingOfferId = 0;
    table.offeredTricksMask = 0;
    resetPassGameIfNeeded(table);
    // TODO: create GameState once
    // TODO: send only taken tricks
    co_await sendGameStateToAll(table);
    if (not isDealOn()) { co_return; }
    co_await finishDeal(table);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto handlePlayCard(Table& table, const Message& msg) -> task<>
{
    auto playCard = makeActiveTableMethod<PlayCard>(table, msg);
    if (not playCard) { co_return; }
    const auto playerId = playCard->player_id();
    auto& card = *playCard->mutable_card();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, card);
    table.trick.emplace_back(std::string{playerId}, card);
    removeCardFromHand(table, playerId, std::move(card));
    for (auto& p : players(table)) { p.offeredThisTurn = false; }
    const auto isDealOn = dealGuard(table);
    co_await forwardToAll(table, msg);
    if (not isDealOn()) { co_return; }
    if (table.isDeclarerFirstMiserTurn) {
        table.isDeclarerFirstMiserTurn = false;
        if (table.areWhistersWhist()) {
            co_await openCards(table);
        } else {
            assert(table.areWhistersPassAndWhist());
            co_await openCardsAndLetAnotherWhisterPlay(table);
        }
        if (not isDealOn()) { co_return; }
    }
    if (const auto isNotTrickFinished = (std::size(table.trick) != 3); isNotTrickFinished) {
        advanceWhoseTurn(table);
    } else {
        const auto winnerId = decideTrickWinner(table);
        co_await sendTrickFinished(table);
        if (not isDealOn()) { co_return; }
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
                if (not isDealOn()) { co_return; }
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
        if (isMiser and (*declarerId).get() == playerId) {
            co_await sendMiserCards(table);
            if (not isDealOn()) { co_return; }
        }
    }
    table.stage = GameStage::PLAYING;
    co_await publishPlayerTurn(table);
}

// The deal of the table as the practice bots read it: the seats are of the table order. Only `bot::makeTurn` takes from
// it what the seat that acts may know: the other hands and the closed talon never leave the table's strand.
[[nodiscard]] auto botDealState(Table& table) -> bot::DealState
{
    auto state = bot::DealState{};
    const auto seatOf = [&](const Player::IdView id) {
        const auto it = rng::find(table.tableOrder, id);
        return it == std::end(table.tableOrder) ? -1 : static_cast<int>(it - std::begin(table.tableOrder));
    };
    state.stage = table.stage;
    state.toMove = seatOf(table.whoseTurnId());
    state.controller = seatOf(clockPlayerId(table));
    state.forehand = seatOf(table.forehandId);
    for (auto s = 0uz; s < NumberOfPlayers; ++s) {
        const auto& player = table.player(table.tableOrder[s]);
        state.ids[s] = player.id;
        state.hands[s] = bot::toCards(player.hand);
        state.bids[s] = player.bid;
        state.whisting[s] = player.whistingChoice;
        state.howToPlay[s] = player.howToPlayChoice;
        state.tricksTaken[s] = player.tricksTaken;
        state.humans[s] = not player.isBot;
    }
    for (const auto& trick : table.trickHistory) {
        auto& cards = state.history.emplace_back();
        for (const auto& play : trick.plays) {
            cards.push_back(
                {.seat = play.playerId.empty() ? -1 : seatOf(play.playerId), .card = bot::encode(play.card)});
        }
    }
    for (const auto& play : table.trick) {
        state.trick.push_back({.seat = seatOf(play.playerId), .card = bot::encode(play.name)});
    }
    state.talonCard = table.talon.current.empty() ? -1 : bot::encode(table.talon.current);
    state.talon = bot::toCards(table.talon.cards);
    state.discarded = bot::toCards(table.talon.discardedCards);
    // the talon a declarer takes is shown to everybody; one of a game without talon never is
    state.isTalonShown = not table.passGame.now
        and (table.stage == GameStage::TALON_PICKING or not std::empty(table.talon.discardedCards));
    state.isAllPass = table.passGame.now;
    state.passRound = table.passGame.round;
    state.minBid = table.passGame.minBid();
    state.canHalfWhist = table.stage == GameStage::WHISTING and std::get<3>(makePlayerTurnData(table));
    state.trustCheck = table.isTrustCheckTieBreakPending;
    state.isDeclarerFirstMiserTurn = table.isDeclarerFirstMiserTurn;
    state.revealedSeat = seatOf(table.practiceRevealedPlayer);
    return state;
}

[[nodiscard]] auto practicePlayIsOpen(Table& table) -> bool
{ return not table.isDeclarerFirstMiserTurn and isOpenContractPlay(table); }

[[nodiscard]] auto practiceOfferMessage(const Player::IdView id, const Offer action, const int tricks = 0) -> MakeOffer
{
    auto offer = MakeOffer{};
    offer.set_player_id(id);
    offer.set_offer(action);
    offer.set_tricks(tricks);
    return offer;
}

auto broadcastPracticeOffer(Table& table, const MakeOffer& offer) -> void
{
    const auto payload = makeMessage(offer).SerializeAsString();
    for (const auto& player : players(table)) { sendToPracticePlayer(table, player, payload); }
}

[[nodiscard]] auto botWorkers() -> net::thread_pool&
{
    // Thinking must not block other steps on the table's strand.
    static auto workers = net::thread_pool{std::max(2U, std::thread::hardware_concurrency() / 2)};
    return workers;
}

// What a bot may spend on proving an offer of its own before it chooses a card: a fifth of the half second a card has
// (`decideTurn`), counted from when the turn was asked for, whoever the bot is. The rest is for the card.
constexpr auto AutomaticOfferProof = std::chrono::milliseconds{100};

// With `window`, the time from when the turn was asked for that the proof may take, and none at all if that has passed
// already; without, the time of a bot that answers an offer (more for the declarer, who is the one asked for tricks).
// A turn with a count of samples (a test) has no time limit, only the nodes of the search.
[[nodiscard]] auto exactPracticeOfferSplit(
    const bot::Turn& turn, const std::optional<std::chrono::milliseconds> window = std::nullopt)
    -> std::optional<std::array<int, bot::Seats>>
{
    using namespace std::chrono_literals;
    const auto declarer = turn.seat == turn.declarer;
    const auto budget = bot::Budget{
        .deadline = turn.samples ? bot::Budget{}.deadline : turn.asked + window.value_or(declarer ? 500ms : 250ms),
        .serial = turn.serial,
        .expected = turn.expected};
    if (window and not turn.samples and std::chrono::steady_clock::now() >= budget.deadline) { return std::nullopt; }
    return declarer ? bot::optimalRemainingTricks(turn.play, budget) : bot::defenderRemainingTricks(turn.play, budget);
}

[[nodiscard]] auto negotiatedPracticeSplit(const bot::Turn& turn, const int requested) -> std::array<int, bot::Seats>
{
    const auto declarer = static_cast<std::size_t>(turn.declarer);
    auto tricks = std::array<int, bot::Seats>{};
    tricks[declarer] = requested;
    const auto whist = [&](const std::size_t seat) {
        return seat != declarer and turn.play.stakes.whist[seat] == bot::Whist::Whist;
    };
    auto whisters = 0;
    for (auto seat = 0uz; seat < bot::Seats; ++seat) { whisters += static_cast<int>(whist(seat)); }
    auto defensiveTricks = bot::Tricks - turn.play.position.trickNo - requested;
    for (auto seat = 0uz; seat < bot::Seats; ++seat) {
        if (not whist(seat)) { continue; }
        tricks[seat] = (defensiveTricks + whisters - 1) / whisters;
        defensiveTricks -= tricks[seat];
        --whisters;
    }
    return tricks;
}

using PracticeTrickSplit = std::array<int, NumberOfPlayers>;

[[nodiscard]] auto agreedPracticeOfferSplit(
    const bot::Turn& turn, const int requested, bool& exact, std::optional<PracticeTrickSplit>& proof)
    -> std::optional<PracticeTrickSplit>
{
    const auto declarer = static_cast<std::size_t>(turn.declarer);
    if (turn.seat != turn.declarer) {
        proof = exactPracticeOfferSplit(turn);
        if (not proof) { return std::nullopt; }
        const auto expected = (*proof)[declarer];
        exact = requested == expected;
        const auto miser = turn.contract.level == bot::Miser;
        if (miser ? requested < expected : requested > expected) { return std::nullopt; }
        // Fewer tricks for the declarer (more in misère) is never worse for a defender who answers: an open contract of
        // six to nine has one active whister, who is credited with every defensive trick (the partner passed), and the
        // defenders of a misère or a ten have no whists of their own. So how the agreed tricks are shared between the
        // defenders can't make an offer that is better for the defence worse for one of them.
        const auto negotiated = negotiatedPracticeSplit(turn, requested);
        return negotiated;
    }

    const auto remaining = bot::Tricks - turn.play.position.trickNo;
    const auto miser = turn.contract.level == bot::Miser;
    // Nothing beats a sweep in a regular contract or taking no more tricks in misère.
    if (requested != (miser ? 0 : remaining)) {
        proof = exactPracticeOfferSplit(turn);
        if (not proof) { return std::nullopt; }
        const auto expected = (*proof)[declarer];
        if (requested == expected) {
            exact = true;
            return proof;
        }
        if (miser ? requested > expected : requested < expected) { return std::nullopt; }
    }
    return negotiatedPracticeSplit(turn, requested);
}

struct PracticeOfferAnswer {
    std::vector<MakeOffer> replies;
    std::optional<PracticeTrickSplit> split;
    std::optional<PracticeTrickSplit> declinedProof;
    // the bot that declined had no proof of what the best play gives it (no time, or too large a search): the offer
    // may have been a fair one
    bool unproved{};
};

[[nodiscard]] auto answerPracticeOffer(
    const std::vector<bot::Turn>& responders, const int requested, const std::optional<bot::Turn>& declarerView)
    -> PracticeOfferAnswer
{
    auto replies = std::vector<MakeOffer>{};
    auto split = std::optional<PracticeTrickSplit>{};
    auto allExact = true;
    for (const auto& turn : responders) {
        auto exact = false;
        auto proof = std::optional<PracticeTrickSplit>{};
        const auto result = agreedPracticeOfferSplit(turn, requested, exact, proof);
        // All of them agree on what the declarer takes; the declarer, if a bot, has the exact split of the rest.
        const auto declarer = static_cast<std::size_t>(turn.declarer);
        const auto accepts = result and (not split or (*split)[declarer] == (*result)[declarer]);
        replies.push_back(practiceOfferMessage(
            turn.ids[static_cast<std::size_t>(turn.seat)], accepts ? Offer::OFFER_ACCEPTED : Offer::OFFER_DECLINED));
        if (not accepts) { return {std::move(replies), std::nullopt, proof, not result and not proof}; }
        allExact = allExact and exact;
        if (not split or turn.seat == turn.declarer) { split = result; }
    }
    if (not allExact and not responders.empty()) { split = negotiatedPracticeSplit(responders.front(), requested); }
    if (declarerView and allExact) {
        // Responses are already decided. Use the actual position only to allocate the agreed tricks.
        const auto actual = exactPracticeOfferSplit(*declarerView);
        const auto declarer = static_cast<std::size_t>(declarerView->declarer);
        split
            = actual and (*actual)[declarer] == requested ? *actual : negotiatedPracticeSplit(*declarerView, requested);
    }
    return {std::move(replies), split, std::nullopt};
}

// A bot offers (or counters) only a split it can't better: however everyone plays, even its opponents helping it, its
// side takes no more tricks (`offerHasNoUpside`; fewer for the declarer of a misère)
[[nodiscard]] auto botOfferIsAllowed(const bot::Turn& turn, const PracticeTrickSplit& split) -> bool
{
    auto budget = bot::Budget{};
    budget.deadline = std::chrono::steady_clock::now() + AutomaticOfferProof;
    return bot::offerHasNoUpside(turn.play, split[static_cast<std::size_t>(turn.declarer)], budget);
}

// `proposal` is the accepted offer or the concession, which the recorded deal names
auto settlePracticeOffer(Table& table, const std::array<int, NumberOfPlayers> tricks, const MakeOffer& proposal)
    -> task<>
{
    table.dealRecord.end = table.passGame.now ? DealEnd::DEAL_END_CONCESSION : DealEnd::DEAL_END_OFFER;
    table.dealRecord.offerPlayerId = proposal.player_id();
    table.dealRecord.offerTricks = table.passGame.now ? 0 : proposal.tricks();
    const auto isDealOn = dealGuard(table);
    const auto gameId = table.gameId;
    table.practiceOffer.reset();
    table.pendingOfferId = 0;
    table.offeredTricksMask = 0;
    table.practiceOfferBusy = true;
    ++table.botTurnSerial;
    for (auto seat = 0uz; seat < NumberOfPlayers; ++seat) {
        table.player(table.tableOrder[seat]).tricksTaken += tricks[seat];
    }
    if (not table.passGame.now) { resetPassGameIfNeeded(table); }
    co_await sendToAll(table, makeGameState(table));
    if (isDealOn()) { co_await finishDeal(table); }
    if (table.gameId == gameId) {
        table.practiceOfferBusy = false;
        scheduleBotTurn(table);
    }
}

// Each bot answers from its own view, including the hand a declarer exposes by proposing.
auto resolvePracticeOffer(
    Table& table,
    const MakeOffer& offer,
    const std::optional<std::array<int, NumberOfPlayers>> proposedSplit = {},
    std::optional<Table::PracticeOffer> previous = {},
    const std::uint32_t previousMask = 0,
    const std::optional<MakeOffer> pauseDecline = {}) -> task<>
{
    const auto& requester = table.player(offer.player_id());
    const auto defenderProposes = requester.bid == PREF_PASS;
    // As in a ranked game, a declarer's proposal shows the hand even when all responders are bots.
    const auto revealHand = proposedSplit.has_value() or not defenderProposes;
    const auto reveal = revealHand and (not defenderProposes or table.practiceRevealedPlayer.empty());
    const auto revealMiserDefenders = [&] {
        if (offer.offer() != Offer::OFFER_COUNTERED
            or not table.isDeclarerFirstMiserTurn
            or not getDeclarer(table).bid.contains(PREF_MIS)) {
            return;
        }
        for (auto& defender : players(table)) {
            if (defender.bid != PREF_PASS) { continue; }
            defender.handRevealed = true;
            const auto hand = makeDealCards(table.id, defender.id, defender.hand | rng::to_vector);
            for (const auto& other : players(table)) {
                if (other.id != defender.id) { sendToPracticePlayer(table, other, hand); }
            }
        }
    };
    auto waiting = std::vector<Player::Id>{};
    auto responders = std::vector<bot::Turn>{};
    auto counterHasHuman = std::vector<bool>{};
    auto state = std::optional<bot::DealState>{};
    const auto dealState = [&]() -> bot::DealState& {
        if (not state) {
            state = botDealState(table);
            if (reveal) {
                state->revealedSeat = static_cast<int>(rng::find(state->ids, requester.id) - state->ids.begin());
            }
        }
        return *state;
    };
    for (auto seat = 0uz; seat < NumberOfPlayers; ++seat) {
        const auto& id = table.tableOrder[seat];
        const auto& responder = table.player(id);
        if (not offerNeedsReply(requester, responder)) { continue; }
        if (not responder.isBot) {
            waiting.push_back(id);
            continue;
        }
        auto& s = dealState();
        s.controller = static_cast<int>(seat);
        responders.push_back(bot::makeTurn(s, 0));
        responders.back().samples = table.botSamples;
        counterHasHuman.push_back(rng::any_of(players(table), [&](const Player& p) {
            return not p.isBot and offerNeedsReply(responder, p);
        }));
    }

    auto replies = std::vector<MakeOffer>{};
    auto tricks = proposedSplit;
    const auto splitFromBotDeclarer = proposedSplit and not defenderProposes;
    if (not responders.empty()) {
        auto declarerView = std::optional<bot::Turn>{};
        const auto& declarer = getDeclarer(table);
        if (not declarer.isBot) {
            auto& s = dealState();
            s.controller = static_cast<int>(rng::find(s.ids, declarer.id) - s.ids.begin());
            declarerView.emplace(bot::makeTurn(s, 0));
            declarerView->samples = table.botSamples;
        }
        const auto isDealOn = dealGuard(table);
        table.practiceOfferBusy = true;
        const auto used = table.offeredTricksMask;
        const auto declarerBlocked = table.declarerOffersBlocked;
        const auto defenderBlocked = table.defenderOffersBlocked;
        const auto answer = [responders = std::move(responders),
                             requested = offer.tricks(),
                             declarerView = std::move(declarerView),
                             counterHasHuman = std::move(counterHasHuman),
                             used,
                             declarerBlocked,
                             defenderBlocked] {
            auto result = answerPracticeOffer(responders, requested, declarerView);
            auto counter = std::optional<std::pair<Player::Id, int>>{};
            if (result.declinedProof) {
                const auto& reply = result.replies.back();
                const auto it = rng::find_if(responders, [&](const bot::Turn& t) {
                    return t.ids[static_cast<std::size_t>(t.seat)] == reply.player_id();
                });
                if (it != responders.end()
                    and counterHasHuman[static_cast<std::size_t>(it - responders.begin())]
                    and not(it->seat == it->declarer ? declarerBlocked : defenderBlocked)
                    and botOfferIsAllowed(*it, *result.declinedProof)) {
                    // The answer already proved this line. Do not search it again within the same deadline.
                    const auto n = (*result.declinedProof)[static_cast<std::size_t>(it->declarer)];
                    if (n >= 0 and n <= bot::Tricks - it->play.position.trickNo and (used & (1u << n)) == 0) {
                        counter.emplace(reply.player_id(), n);
                    }
                }
            }
            return std::pair{std::move(result), std::move(counter)};
        };
        auto [answerResult, counter] = co_await runOn(botWorkers().get_executor(), table.ex, answer);
        auto& [answers, agreed, declinedProof, unproved] = answerResult;
        if (not isDealOn()) { co_return; }
        if (unproved) {
            // how often a slow machine makes a bot decline what it couldn't judge (the time of
            // `exactPracticeOfferSplit`)
            const auto& botId = answers.back().player_id();
            PREF_I(
                "{}, {}, gameId: {}, tricks: {}, a bot declined an offer it had no time to judge",
                PREF_V(table.id),
                PREF_V(botId),
                table.gameId,
                offer.tricks());
        }
        // A reconnect sends the old position as a snapshot. Do not publish live offers or end that deal halfway
        // through it. Keep gameplay blocked until the last snapshot finishes, or the deal is gone.
        while (table.practiceBootstraps != 0) {
            if (not table.practiceOfferBootstrapTimer) {
                table.practiceOfferBootstrapTimer.emplace(table.ex);
                table.practiceOfferBootstrapTimer->expires_at(std::chrono::steady_clock::time_point::max());
            }
            std::ignore = co_await table.practiceOfferBootstrapTimer->async_wait();
            if (not isDealOn()) { co_return; }
        }
        table.practiceOfferBusy = false;
        if (table.isPaused()) {
            if (previous) {
                table.pendingOfferId = previous->request.proposal_id();
                table.counteredOffer = previous->request.offer() == Offer::OFFER_COUNTERED;
                table.offeredTricksMask = previousMask;
                table.practiceOffer = std::move(previous);
            } else {
                table.pendingOfferId = 0;
                table.offeredTricksMask = 0;
                if (pauseDecline) { broadcastPracticeOffer(table, *pauseDecline); }
            }
            if (previous or (not proposedSplit and not pauseDecline)) {
                const auto& player = table.player(offer.player_id());
                notifyGamePauseToOne(table, player.conn.ch, player.id, "MakeOffer");
            }
            co_return;
        }
        if (counter) {
            if (previous) { table.practiceOffer.reset(); }
            if (offer.offer() == Offer::OFFER_REQUESTED) { table.player(offer.player_id()).offeredThisTurn = true; }
            if (revealHand) {
                const auto& proposer = table.player(offer.player_id());
                if (reveal) { table.practiceRevealedPlayer = proposer.id; }
                const auto hand = makeDealCards(table.id, proposer.id, proposer.hand | rng::to_vector);
                for (const auto& other : players(table)) {
                    if (proposedSplit or other.id != proposer.id) { sendToPracticePlayer(table, other, hand); }
                }
            }
            if (getDeclarer(table).bid.contains(PREF_MIS)) {
                const auto cards = makeMiserCards(table);
                for (const auto& other : players(table)) { sendToPracticePlayer(table, other, cards); }
            }
            revealMiserDefenders();
            broadcastPracticeOffer(table, offer);
            for (auto reply : answers) {
                if (reply.offer() != Offer::OFFER_ACCEPTED) { break; }
                reply.set_proposal_id(offer.proposal_id());
                broadcastPracticeOffer(table, reply);
            }
            auto replacement = practiceOfferMessage(counter->first, Offer::OFFER_COUNTERED, counter->second);
            auto decline = practiceOfferMessage(counter->first, Offer::OFFER_DECLINED);
            decline.set_proposal_id(offer.proposal_id());
            replacement.set_proposal_id(++table.nextOfferId);
            table.pendingOfferId = replacement.proposal_id();
            table.offeredTricksMask |= 1u << counter->second;
            table.counteredOffer = true;
            replacement.set_offered_tricks_mask(table.offeredTricksMask);
            co_return co_await resolvePracticeOffer(table, replacement, {}, {}, 0, decline);
        }
        replies = std::move(answers);
        tricks = agreed and splitFromBotDeclarer ? proposedSplit : agreed;
    } else if (not tricks) {
        const auto split = negotiatedTableSplit(table, offer.tricks());
        tricks = std::array<int, NumberOfPlayers>{split[0], split[1], split[2]};
    }
    if (previous) { table.practiceOffer.reset(); }

    if (revealHand) {
        const auto& player = table.player(offer.player_id());
        const auto alreadyRevealed = not proposedSplit and table.practiceRevealedPlayer == player.id;
        if (reveal) { table.practiceRevealedPlayer = player.id; }
        if (not alreadyRevealed) {
            const auto hand = makeDealCards(table.id, player.id, player.hand | rng::to_vector);
            for (const auto& other : players(table)) {
                if (proposedSplit or other.id != player.id) { sendToPracticePlayer(table, other, hand); }
            }
            if (not proposedSplit and player.bid.contains(PREF_MIS)) {
                const auto miserCards = makeMiserCards(table);
                for (const auto& other : players(table)) { sendToPracticePlayer(table, other, miserCards); }
            }
        }
    }
    if (offer.offer() == Offer::OFFER_COUNTERED and getDeclarer(table).bid.contains(PREF_MIS)) {
        const auto cards = makeMiserCards(table);
        for (const auto& other : players(table)) { sendToPracticePlayer(table, other, cards); }
        revealMiserDefenders();
    }
    if (offer.offer() == Offer::OFFER_REQUESTED) { table.player(offer.player_id()).offeredThisTurn = true; }
    const auto needsHumanReply = not waiting.empty();
    for (auto& reply : replies) { reply.set_proposal_id(offer.proposal_id()); }
    if (tricks and needsHumanReply) {
        table.practiceOffer = Table::PracticeOffer{offer, *tricks, std::move(waiting), replies};
    }
    broadcastPracticeOffer(table, offer);
    for (const auto& reply : replies) { broadcastPracticeOffer(table, reply); }
    if (tricks and not needsHumanReply) {
        co_await settlePracticeOffer(table, *tricks, offer);
    } else if (not tricks) {
        // A decline leaves the proposer on turn; its flag of this turn prevents a second offer before it plays.
        scheduleBotTurn(table);
    }
    if (not tricks) {
        table.pendingOfferId = 0;
        table.offeredTricksMask = 0;
    }
}

// An all-pass concession needs no answer: the player takes every remaining trick and the deal is settled.
auto concedeAllPass(Table& table, const MakeOffer& offer) -> task<>
{
    table.player(offer.player_id()).offeredThisTurn = true;
    broadcastPracticeOffer(table, offer);
    const auto remaining = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
    auto tricks = std::array<int, NumberOfPlayers>{};
    const auto seat = rng::find(table.tableOrder, offer.player_id()) - table.tableOrder.begin();
    tricks[static_cast<std::size_t>(seat)] = remaining;
    co_return co_await settlePracticeOffer(table, tricks, offer);
}

auto handlePracticeOffer(Table& table, const PlayerSession& session, const MakeOffer& offer) -> task<>
{
    if (offer.offer() == Offer::OFFER_DECLINED) {
        auto pending = std::exchange(table.practiceOffer, std::nullopt);
        auto reply = offer;
        reply.set_proposal_id(table.pendingOfferId);
        table.pendingOfferId = 0;
        table.offeredTricksMask = 0;
        if (offer.decline_for_deal()) {
            if (table.player(pending->request.player_id()).bid != PREF_PASS) {
                table.declarerOffersBlocked = true;
            } else {
                table.defenderOffersBlocked = true;
            }
        }
        broadcastPracticeOffer(table, reply);
        scheduleBotTurn(table);
        co_return;
    }
    if (offer.offer() == Offer::OFFER_COUNTERED) {
        auto previous = table.practiceOffer;
        const auto previousMask = table.offeredTricksMask;
        auto replacement = offer;
        replacement.set_proposal_id(++table.nextOfferId);
        table.pendingOfferId = replacement.proposal_id();
        table.offeredTricksMask |= 1u << offer.tricks();
        table.counteredOffer = true;
        replacement.set_offered_tricks_mask(table.offeredTricksMask);
        co_return co_await resolvePracticeOffer(table, replacement, {}, std::move(previous), previousMask);
    }
    if (offer.offer() == Offer::OFFER_ACCEPTED) {
        std::erase(table.practiceOffer->waiting, session.playerId);
        auto reply = offer;
        reply.set_proposal_id(table.pendingOfferId);
        table.practiceOffer->accepted.push_back(reply);
        broadcastPracticeOffer(table, reply);
        if (table.practiceOffer->waiting.empty()) {
            const auto tricks = table.practiceOffer->tricks;
            const auto request = table.practiceOffer->request;
            co_await settlePracticeOffer(table, tricks, request);
        }
        co_return;
    }
    if (table.passGame.now) { co_return co_await concedeAllPass(table, offer); }
    auto request = offer;
    request.set_proposal_id(++table.nextOfferId);
    table.pendingOfferId = request.proposal_id();
    table.offeredTricksMask = 1u << request.tricks();
    table.counteredOffer = false;
    request.set_offered_tricks_mask(table.offeredTricksMask);
    co_await resolvePracticeOffer(table, request);
}

[[nodiscard]] auto botCanMakePracticeOffer(Table& table, const Player& requester) -> bool
{
    if (table.stage != GameStage::PLAYING or requester.offeredThisTurn) { return false; }
    if (table.passGame.now) { return true; } // a concession needs no answer
    if (not practicePlayIsOpen(table)) { return false; }
    if (requester.bid == PREF_PASS) {
        if (table.defenderOffersBlocked or not isActiveDefender(requester)) { return false; }
    } else if (table.declarerOffersBlocked) {
        return false;
    }
    auto hasRecipient = false;
    for (const auto& player : players(table)) {
        if (not offerNeedsReply(requester, player)) { continue; }
        if (not player.isBot and (not player.conn.ch or not player.conn.ch->is_open())) { return false; }
        hasRecipient = true;
    }
    return hasRecipient;
}

// Whether only bots play the cards of an open contract: the declarer and every active defender (a human who passed
// only watches the whister play their cards). Then nobody can err in anyone's favour, and what the best play gives is
// what the deal comes to.
[[nodiscard]] auto onlyBotsPlayOpenly(Table& table) -> bool
{
    if (table.passGame.now or not practicePlayIsOpen(table)) { return false; }
    return rng::all_of(players(table), [](const Player& player) {
        return player.isBot or std::empty(player.bid) or (player.bid == PREF_PASS and not isActiveDefender(player));
    });
}

// What a bot's turn is asked for, as the table is when it is: the turn starts later, on the table's strand, and what
// ran in between (a player who left, taking the bots with them) may have changed the table
struct BotTurnAsked {
    std::uint64_t serial{};
    std::int32_t gameId{};
    std::int32_t dealId{};
    bool mayOffer{};
    bool amongBots{}; // `onlyBotsPlayOpenly`: the exact split is offered at once
};

auto runBotTurn(const TablePtr tablePtr, const BotTurnAsked asked, bot::Turn turn) -> task<>
{
    // The bots think on workers of their own, half the machine's threads, so that the tables never wait for them; a
    // decision has its time from when it is asked for (`bot::Turn::asked`), so a queue of them makes them quicker, not
    // later. The server's deal scope owns this operation until it is back on the table's strand.
    auto& table = *tablePtr;
    const auto [serial, gameId, dealId, mayOffer, amongBots] = asked;
    // A turn asked for before the table changed is not the bot's to take anymore: it reads nothing of the table
    if (table.isFrozen or table.botTurnSerial != serial) { co_return; }
    const auto stage = turn.stage;
    const auto playerId = turn.ids[static_cast<std::size_t>(turn.toMove)];
    const auto& requesterId = turn.ids[static_cast<std::size_t>(turn.seat)];
    // What a decision got to think with: how long it waited for a worker, how long it thought, and the deals it
    // sampled; the strength of the bots depends on these, and only the log of a deployment shows them
    struct Thought {
        Message message;
        std::optional<std::array<int, bot::Seats>> tricks;
        std::chrono::milliseconds queued{};
        std::chrono::milliseconds thought{};
        std::uint64_t sampled{};
        std::string note; // what a bid or an answer to a contract compared
    };
    const auto [message, tricks, queued, thought, sampled, note]
        = co_await runOn(botWorkers().get_executor(), table.ex, [turn, mayOffer, amongBots] {
              const auto started = std::chrono::steady_clock::now();
              const auto sampledBefore = bot::samplingStats.calls;
              auto split = std::optional<std::array<int, bot::Seats>>{};
              if (mayOffer and turn.contract.level == bot::AllPass) {
                  // The bot concedes when it takes every remaining trick anyway: all of them go to it.
                  if (bot::allPassSweepIsCertain(turn.play)) {
                      split.emplace();
                      (*split)[static_cast<std::size_t>(turn.seat)] = bot::Tricks - turn.play.position.trickNo;
                  }
              } else if (mayOffer) {
                  split = exactPracticeOfferSplit(turn, AutomaticOfferProof);
              }
              // Against a human who plays, a bot offers only what nobody's play could better for it; among bots the
              // best play is what would be played anyway
              if (split
                  and turn.contract.level != bot::AllPass
                  and not amongBots
                  and not botOfferIsAllowed(turn, *split)) {
                  split.reset();
              }
              // The exact offer often makes choosing a card unnecessary. If it can no longer be sent, reschedule.
              bot::lastDecisionNote.clear();
              auto decision = split ? Message{} : bot::decideTurn(turn);
              using std::chrono::duration_cast;
              return Thought{
                  .message = std::move(decision),
                  .tricks = split,
                  .queued = duration_cast<std::chrono::milliseconds>(started - turn.asked),
                  .thought = duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started),
                  .sampled = bot::samplingStats.calls - sampledBefore,
                  .note = std::move(bot::lastDecisionNote)};
          });
    PREF_I(
        "{}, bot decision, stage: {}, offer: {}, queued ms: {}, thought ms: {}, sampled deals: {}, gameId: {}, "
        "dealId: {}, seat: {}, compared: {}",
        PREF_V(table.id),
        GameStage_Name(stage),
        tricks.has_value(),
        queued.count(),
        thought.count(),
        sampled,
        gameId,
        dealId,
        turn.seat,
        note);
    if (table.isClosed
        or table.isFrozen
        or table.kind != PartyKind::PRACTICE
        or table.gameId != gameId
        or gameId == 0
        or table.isPaused()
        or table.practiceBootstraps != 0
        or table.botTurnSerial != serial
        or table.dealId != dealId
        or table.stage != stage
        or table.whoseTurnId() != playerId
        or not table.players.contains(playerId)
        or not table.player(clockPlayerId(table)).isBot) {
        co_return;
    }
    if (stage == GameStage::BIDDING) {
        co_await handleBidding(table, message);
    } else if (stage == GameStage::TALON_PICKING or stage == GameStage::WITHOUT_TALON) {
        co_await handleDiscardTalon(table, message);
    } else if (stage == GameStage::WHISTING) {
        co_await handleWhisting(table, message);
    } else if (stage == GameStage::HOW_TO_PLAY) {
        co_await handleHowToPlay(table, message);
    } else if (stage == GameStage::PLAYING) {
        if (tricks) {
            if (botCanMakePracticeOffer(table, table.player(requesterId))) {
                if (table.passGame.now) {
                    co_await concedeAllPass(table, practiceOfferMessage(requesterId, Offer::OFFER_REQUESTED));
                } else {
                    auto request = practiceOfferMessage(
                        requesterId, Offer::OFFER_REQUESTED, (*tricks)[static_cast<std::size_t>(turn.declarer)]);
                    request.set_proposal_id(++table.nextOfferId);
                    table.pendingOfferId = request.proposal_id();
                    table.offeredTricksMask = 1u << request.tricks();
                    table.counteredOffer = false;
                    request.set_offered_tricks_mask(table.offeredTricksMask);
                    co_await resolvePracticeOffer(table, request, tricks);
                }
            } else {
                scheduleBotTurn(table);
            }
        } else {
            co_await handlePlayCard(table, message);
        }
    }
}

[[nodiscard]] auto isTwoBotPractice(const Table& table) -> bool
{ return table.isDecisionOddsActive(); }

auto scheduleHumanOdds(Table& table, bot::Cards fixedDiscard = 0, bool bumpSerial = false) -> bool;

// The evaluation of the table is over: the one that waits starts, on the state of the table as it is now
auto finishHumanOdds(Table& table) noexcept -> void
{
    table.isOddsRunning = false;
    if (const auto pending = std::exchange(table.pendingOddsDiscard, std::nullopt)) {
        try {
            scheduleHumanOdds(table, *pending, false);
        } catch (const std::exception& e) {
            PREF_W("{}, error: the odds that waited are not started, {}", PREF_V(table.id), PREF_V(e.what()));
        }
    }
}

// What makes a turn another one: the deal, the stage, who acts, and what was done so far
[[nodiscard]] auto oddsTurnOf(const Table& table) -> std::string
{
    auto result = fmt::format(
        "{}/{}/{}/{}", table.dealId, static_cast<int>(table.stage), table.whoseTurnId(), std::size(table.trick));
    for (const auto& player : players(table)) {
        result += fmt::format("/{}:{}:{}:{}", player.id, player.bid, player.whistingChoice, std::size(player.hand));
    }
    return result;
}

// An evaluation of the turn asked for too soon after the one before waits for `Table::oddsSpacing` to be over, holding
// the table's place, or for the next turn, which wakes it (`scheduleHumanOdds`)
auto holdHumanOdds(const TablePtr tablePtr, const std::chrono::steady_clock::time_point until) -> task<>
{
    auto& table = *tablePtr;
    auto _ = ex::scope_guard{[&] noexcept { finishHumanOdds(table); }};
    if (oddsTurnOf(table) != table.oddsTurn or std::chrono::steady_clock::now() >= until) { co_return; }
    if (not table.oddsTimer) { table.oddsTimer.emplace(table.ex); }
    table.oddsTimer->expires_at(until);
    const auto [error] = co_await table.oddsTimer->async_wait();
    if (error and error != net::error::operation_aborted) {
        PREF_W("{}, error: decision odds timer failed, {}", PREF_V(table.id), PREF_V(error.message()));
        table.pendingOddsDiscard.reset(); // do not retry a broken timer indefinitely
    }
}

// How long an evaluation waits for a place among the bot workers before it tries again
constexpr auto OddsRetryDelay = 100ms;

auto spawnHumanOdds(Table& table, task<> work) -> void
{
    table.isOddsRunning = true;
    try {
        table.dealScope->spawn(stdx::starts_on(table.sch, std::move(work)) | stdx::upon_error(Detached("humanOdds")));
    } catch (...) {
        table.isOddsRunning = false;
        throw;
    }
}

auto runHumanOdds(const TablePtr tablePtr, const std::uint64_t serial, bot::Turn turn, const bot::Cards fixedDiscard)
    -> task<>
{
    auto& table = *tablePtr;
    // However this ends, the evaluation that waits starts after it
    auto _ = ex::scope_guard{[&] noexcept { finishHumanOdds(table); }};
    // the place among the bot workers is taken while the evaluation runs on one, no longer
    const auto freePlace = [&] {
        if (table.oddsRunning != nullptr) { --*table.oddsRunning; }
    };
    const auto stage = turn.stage;
    const auto playerId = turn.ids[static_cast<std::size_t>(turn.toMove)];
    const auto controllerId = turn.ids[static_cast<std::size_t>(turn.seat)];
    const auto dealId = table.dealId;
    const auto gameId = table.gameId;
    using Evaluation = std::tuple<DecisionOdds, std::chrono::steady_clock::duration, std::exception_ptr>;
    auto evaluated = Evaluation{};
    try {
        const auto testResult = table.oddsTestResult;
        evaluated = co_await runOn(botWorkers().get_executor(), table.ex, [turn, fixedDiscard, testResult] {
            const auto start = std::chrono::steady_clock::now();
            auto result = DecisionOdds{};
            auto error = std::exception_ptr{};
            try {
                if (testResult == Table::OddsTestResult::Throw) { throw std::runtime_error{"injected odds failure"}; }
                if (testResult != Table::OddsTestResult::Empty) {
                    result = bot::evaluateDecisionOdds(turn, fixedDiscard);
                }
            } catch (...) {
                error = std::current_exception();
            }
            return Evaluation{std::move(result), std::chrono::steady_clock::now() - start, error};
        });
    } catch (...) {
        freePlace();
        throw;
    }
    freePlace();
    auto& [odds, busy, error] = evaluated;
    if (error) {
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            PREF_W(
                "{}, error: decision odds worker failed, deal: {}, stage: {}, player: {}, {}",
                PREF_V(table.id),
                dealId,
                static_cast<int>(stage),
                playerId,
                PREF_V(e.what()));
        } catch (...) {
            PREF_W(
                "{}, error: decision odds worker failed, deal: {}, stage: {}, player: {}, unknown exception",
                PREF_V(table.id),
                dealId,
                static_cast<int>(stage),
                playerId);
        }
    }
    // the worker is left alone three times as long as it worked: a quarter of it at most
    table.oddsNotBefore = std::max(table.oddsNotBefore, std::chrono::steady_clock::now() + 3 * busy);
    const auto isWanted = not table.isClosed
        and isTwoBotPractice(table)
        and table.gameId == gameId
        and not table.isPaused()
        and table.practiceBootstraps == 0
        and table.botTurnSerial == serial
        and table.dealId == dealId
        and table.stage == stage
        and table.whoseTurnId() == playerId
        and table.players.contains(playerId)
        and table.players.contains(controllerId)
        and clockPlayerId(table) == controllerId
        and not table.player(controllerId).isBot;
    // sent as the table's other messages to its player are: without waiting for a slow connection
    if (isWanted) {
        // Empty evaluations are terminal too. Supply the identity even when the evaluator failed before setting it.
        odds.set_player_id(playerId);
        odds.set_stage(stage);
        if (fixedDiscard != 0 and odds.discard_cards_size() == 0) {
            for (const auto& card : bot::toNames(fixedDiscard)) { odds.add_discard_cards(card); }
        }
        sendToPracticePlayer(table, table.player(controllerId), makeMessage(odds).SerializeAsString());
    }
    co_return;
}

// Whether the evaluation is started or waits for the running one
auto scheduleHumanOdds(Table& table, const bot::Cards fixedDiscard, const bool bumpSerial) -> bool
{
    if (bumpSerial) { ++table.botTurnSerial; }
    table.pendingOddsDiscard.reset();
    if (not isTwoBotPractice(table)
        or table.isClosed
        or table.isFrozen
        or table.isPaused()
        or table.stage == GameStage::UNKNOWN
        or table.dealScope == nullptr
        or table.practiceOffer
        or table.practiceOfferBusy
        or table.practiceBootstraps != 0
        or table.isDealDelayed
        or not table.players.contains(table.whoseTurnId())
        or table.player(clockPlayerId(table)).isBot) {
        return false;
    }
    // One evaluation at a time: the running one stops early, its serial being old, and this one starts after it
    const auto oddsTurn = oddsTurnOf(table);
    if (table.isOddsRunning) {
        table.pendingOddsDiscard = fixedDiscard;
        if (oddsTurn != table.oddsTurn and table.oddsTimer) { table.oddsTimer->cancel(); } // a new turn doesn't wait
        return true;
    }
    const auto state = botDealState(table);
    if (state.toMove < 0 or state.controller < 0) { return false; }
    const auto now = std::chrono::steady_clock::now();
    if ((oddsTurn == table.oddsTurn or table.gameId != table.oddsGameId) and now < table.oddsNotBefore) {
        // held as this turn, which the hold then waits for
        table.oddsTurn = oddsTurn;
        table.oddsGameId = table.gameId;
        table.pendingOddsDiscard = fixedDiscard;
        spawnHumanOdds(table, holdHumanOdds(table.shared_from_this(), table.oddsNotBefore));
        return true;
    }
    auto turn = bot::makeTurn(state, (static_cast<std::uint64_t>(table.dealId) << 32U) ^ table.botTurnSerial);
    turn.samples = table.botSamples;
    turn.serial = &table.botTurnSerial;
    turn.expected = table.botTurnSerial;
    if (turn.stage == GameStage::PLAYING and turn.legal == 0) { return false; }
    // All the tables' evaluations take half the bot workers at most: the others wait a moment and try again
    if (table.oddsRunning != nullptr) {
        const auto running = table.oddsRunning->fetch_add(1) + 1;
        if (running > table.maxOddsRunning) {
            --*table.oddsRunning;
            table.oddsTurn = oddsTurn;
            table.oddsGameId = table.gameId;
            table.pendingOddsDiscard = fixedDiscard;
            spawnHumanOdds(table, holdHumanOdds(table.shared_from_this(), now + OddsRetryDelay));
            return true;
        }
        if (table.oddsRunningPeak != nullptr) {
            for (auto peak = table.oddsRunningPeak->load();
                 running > peak and not table.oddsRunningPeak->compare_exchange_weak(peak, running);) { }
        }
    }
    table.oddsTurn = oddsTurn;
    table.oddsStartedAt = now;
    table.oddsGameId = table.gameId;
    table.oddsNotBefore = now + table.oddsSpacing;
    ++table.oddsJobs;
    try {
        spawnHumanOdds(
            table, runHumanOdds(table.shared_from_this(), table.botTurnSerial, std::move(turn), fixedDiscard));
    } catch (...) {
        if (table.oddsRunning != nullptr) { --*table.oddsRunning; }
        throw;
    }
    return true;
}

} // namespace

auto scheduleBotTurn(Table& table) -> void
{
    ++table.botTurnSerial;
    if (table.kind != PartyKind::PRACTICE
        or table.gameId == 0
        or table.isClosed
        or table.isFrozen
        or table.isPaused()
        or table.stage == GameStage::UNKNOWN
        or table.dealScope == nullptr
        or table.practiceOffer
        or table.practiceOfferBusy
        or table.practiceBootstraps != 0
        or table.hasAwaitingReturn()
        or table.tableOrder.size() != NumberOfPlayers
        or table.isDealDelayed
        or not table.players.contains(table.whoseTurnId())) {
        return;
    }
    if (not table.player(clockPlayerId(table)).isBot) {
        scheduleHumanOdds(table, 0, false);
        return;
    }
    const auto state = botDealState(table);
    if (state.toMove < 0 or state.controller < 0) { return; }
    auto turn = bot::makeTurn(state, (static_cast<std::uint64_t>(table.dealId) << 32U) ^ table.botTurnSerial);
    turn.samples = table.botSamples;
    turn.serial = &table.botTurnSerial;
    turn.expected = table.botTurnSerial;
    if (turn.stage == GameStage::PLAYING and turn.legal == 0) { return; }
    const auto asked = BotTurnAsked{
        .serial = table.botTurnSerial,
        .gameId = table.gameId,
        .dealId = table.dealId,
        .mayOffer = botCanMakePracticeOffer(table, table.player(state.ids[static_cast<std::size_t>(state.controller)])),
        .amongBots = onlyBotsPlayOpenly(table),
    };
    table.dealScope->spawn(
        stdx::starts_on(table.sch, runBotTurn(table.shared_from_this(), asked, std::move(turn)))
        | stdx::upon_error(Detached("runBotTurn")));
}

namespace {

auto publishPlayerTurn(Table& table) -> task<>
{
    const auto serial = ++table.botTurnSerial;
    const auto data = decidePlayerTurn(table);
    co_await sendPlayerTurn(table, data);
    if (table.botTurnSerial == serial) { scheduleBotTurn(table); }
}

// Whether the message moves the game forward: a player's decision, which a pause refuses
[[nodiscard]] auto isGameplayMethod(const std::string_view method) -> bool
{
    return rng::contains(
        std::array<std::string_view, 6>{"Bidding", "DiscardTalon", "Whisting", "HowToPlay", "MakeOffer", "PlayCard"},
        method);
}

// A player pauses the game or resumes it, at once, on the strand of the table. A request that is refused changes
// nothing and is answered with the state of the pause as it is.
auto handleGamePause(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeMethod<GamePauseRequest>(msg);
    if (not request) { co_return; }
    const auto& playerId = session.playerId;
    const auto& ch = table.player(playerId).conn.ch;
    const auto refuse = [&](const std::string_view why) {
        PREF_D("{}, {}, pause request refused: {}", PREF_V(table.id), PREF_V(playerId), why);
        notifyGamePauseToOne(table, ch, playerId);
    };
    const auto& rules = table.pauseRules;
    const auto holdWait = [&] {
        // what is left of the wait between the deals is kept, once, until the wait takes it up again
        // (never from the sentinel of a wait that is held already)
        if (table.isDealDelayed
            and table.dealTimer
            and not table.dealDelayHeld
            and table.dealTimer->expiry() != std::chrono::steady_clock::time_point::max()) {
            table.dealDelayHeld = true;
            table.dealDelayLeft = std::max(
                0ms,
                std::chrono::ceil<std::chrono::milliseconds>(
                    table.dealTimer->expiry() - std::chrono::steady_clock::now()));
        }
        if (table.dealTimer) { table.dealTimer->cancel(); }
    };
    if (request->pause()) {
        if (table.stage == GameStage::UNKNOWN or table.isGameStarting or table.isGameFinishing) {
            co_return refuse("no game to pause");
        }
        if (isDealer(table, playerId)) { co_return refuse("dealer cannot pause"); }
        if (table.isPaused()) { co_return refuse("already paused"); }
        const auto unlimited = table.hasUnlimitedPauses();
        auto& used = table.pause.used[playerId];
        if (not unlimited and used >= rules.pausesPerGame) { co_return refuse("no pauses left"); }
        ++used;
        ++table.pause.count;
        table.pause.played = table.pause.playedBy(rules.now()); // before the ID: it counts while the game runs
        // never zero, and never the ID of a pause of another game
        table.pause.id = (static_cast<std::uint64_t>(table.gameId) << 32) | table.pause.count;
        table.pause.by = playerId;
        table.pause.opponentsMayResumeAt = rules.now() + rules.lockout;
        holdWait();
        holdTurnClock(table);
        for (auto& [_, player] : table.players) {
            if (not player.awaitsReturn) { player.conn.holdReconnectTimer(); }
        }
        PREF_DI(table.id, playerId, table.pause.id, used);
        notifyGamePause(table);
        notifyTurnClock(table);
        notifyReconnectTimes(table);
        co_return;
    }
    if (not table.isPaused()) { co_return refuse("not paused"); }
    if (isDealer(table, playerId)) { co_return refuse("dealer cannot resume"); }
    if (request->pause_id() != table.pause.id) { co_return refuse("not the current pause"); }
    if (table.pause.by != playerId and rules.now() < table.pause.opponentsMayResumeAt) {
        co_return refuse("locked out");
    }
    PREF_DI(table.id, playerId, table.pause.id);
    table.pause.id = 0;
    table.pause.by.clear();
    table.pause.runningSince = rules.now();
    if (table.dealTimer) { table.dealTimer->cancel(); } // the wait goes on with what it has left
    resumeTurnClock(table);
    for (auto& [_, player] : table.players) { player.conn.resumeReconnectTimer(); }
    notifyGamePause(table);
    notifyTurnClock(table);
    notifyReconnectTimes(table);
    scheduleBotTurn(table);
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
    mirrorToSpectators(table, playerId, makeMessage(*speechBubble).SerializeAsString());
    co_await forwardToAllExcept(table, msg, playerId);
}

// Voice chat is between the players who have a subscription: a signal from or to anyone else goes nowhere
auto handleAudioSignal(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto audioSignal = makeMethod<AudioSignal>(msg);
    if (not audioSignal) { co_return; }
    const auto& fromPlayerId = audioSignal->from_player_id();
    const auto& toPlayerId = audioSignal->to_player_id();
    PREF_DD(table.id, fromPlayerId, toPlayerId);
    if (fromPlayerId != session.playerId) {
        PREF_W(
            "{}, error: AudioSignal names a player who didn't send it, {}", PREF_V(table.id), PREF_V(session.playerId));
        co_return;
    }
    const auto from = table.players.find(fromPlayerId);
    const auto to = table.players.find(toPlayerId);
    if (from == std::end(table.players) or to == std::end(table.players)) {
        PREF_W("{}, error: AudioSignal names a player who is not at the table", PREF_V(table.id));
        co_return;
    }
    if (not from->second.subscription or not to->second.subscription) {
        PREF_W(
            "{}, error: AudioSignal of a player without a subscription, {}, {}",
            PREF_V(table.id),
            PREF_V(fromPlayerId),
            PREF_V(toPlayerId));
        co_return;
    }
    co_await forwardToOne(table, toPlayerId, msg);
}

// A message between the tables is of the player of the connection it came from
template<typename Method>
[[nodiscard]] auto makeSessionMethod(const PlayerSession& session, const Message& msg, const auto playerIdOf)
    -> std::optional<Method>
{
    auto result = makeMethod<Method>(msg);
    if (result and std::invoke(playerIdOf, *result) != session.playerId) {
        PREF_W(
            "{}, error: {} names a player who didn't send it, {}",
            PREF_V(session.tableId),
            msg.method(),
            PREF_V(session.playerId));
        return {};
    }
    return result;
}

// The players of a party write to each other in the lobby too. Those of a match are strangers, who do it only once the
// game has started, and still when they look at its results.
[[nodiscard]] auto arePartyMessagesOpen(const Table& table) -> bool
{ return table.kind != PartyKind::MATCH or table.isMatchPlayed; }

auto handlePartyMessage(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    auto message = makeSessionMethod<PartyMessage>(session, msg, &PartyMessage::player_id);
    if (not message
        or message->table_id() != table.id
        or not arePartyMessagesOpen(table)
        or not isValidPartyMessage(message->text())) {
        co_return;
    }
    message->set_message_id(++table.lastPartyMessageId);
    auto state = Table::PartyReceiptState{};
    state.author = session.playerId;
    state.authorSeatGeneration = table.player(session.playerId).seatGeneration;
    for (const auto& player : players(table)) {
        if (player.id != session.playerId
            and not player.isBot
            and player.conn.ch
            and player.conn.ch->is_open()
            and not player.conn.outOfSync) {
            state.recipients.emplace(player.id, Table::PartyReceiptState::Recipient{player.seatGeneration});
        }
    }
    table.partyReceipts.emplace(message->message_id(), std::move(state));
    while (table.partyReceipts.size() > MaxPartyHistory) { table.partyReceipts.erase(table.partyReceipts.begin()); }
    co_await forwardToAll(table, makeMessage(*message));
}

auto handlePartyTyping(const Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto typing = makeSessionMethod<PartyTyping>(session, msg, &PartyTyping::player_id);
    if (not typing or typing->table_id() != table.id or not arePartyMessagesOpen(table)) { co_return; }
    co_await forwardToAllExcept(table, msg, session.playerId);
}

auto handlePartyReceipt(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto receipt = makeSessionMethod<PartyReceipt>(session, msg, &PartyReceipt::player_id);
    if (not receipt or receipt->table_id() != table.id) { co_return; }
    const auto found = table.partyReceipts.find(receipt->message_id());
    if (found == table.partyReceipts.end()) { co_return; }
    auto& state = found->second;
    const auto recipient = state.recipients.find(session.playerId);
    if (recipient == state.recipients.end()
        or recipient->second.seatGeneration != table.player(session.playerId).seatGeneration) {
        co_return;
    }
    if (receipt->read()) { recipient->second.read = true; }
    const auto allRead = rng::all_of(state.recipients, [](const auto& entry) { return entry.second.read; });
    if (state.read or (state.delivered and not allRead)) { co_return; }
    state.delivered = true;
    state.read = allRead;
    const auto author = table.players.find(state.author);
    if (author == table.players.end() or author->second.seatGeneration != state.authorSeatGeneration) { co_return; }
    auto result = PartyReceipt{};
    result.set_player_id(state.author);
    result.set_table_id(table.id);
    result.set_message_id(receipt->message_id());
    result.set_read(allRead);
    const auto envelope = makeMessage(result);
    if (table.kind == PartyKind::PRACTICE) {
        sendToPracticePlayer(table, author->second, envelope.SerializeAsString());
    } else {
        co_await forwardToOne(table, state.author, envelope);
    }
}

auto handlePartyReaction(const Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto reaction = makeSessionMethod<PartyReaction>(session, msg, &PartyReaction::player_id);
    if (not reaction or reaction->table_id() != table.id or not partyReactionIndex(reaction->emoji())) { co_return; }
    const auto id = reaction->message_id();
    if (id <= table.player(session.playerId).partyMessageAtJoin
        or id > table.lastPartyMessageId
        or table.lastPartyMessageId - id >= MaxPartyHistory) {
        co_return;
    }

    // The seat's join boundary excludes late arrivals without retaining any message text or reaction history.
    auto channels = std::vector<ChannelPtr>{};
    for (const auto& player : players(table)) {
        if (player.isBot or id <= player.partyMessageAtJoin) { continue; }
        if (table.kind == PartyKind::PRACTICE) {
            sendToPracticePlayer(table, player, msg.SerializeAsString());
        } else {
            channels.push_back(player.conn.ch);
        }
    }
    if (not channels.empty()) { co_await sendToMany(channels, msg.SerializeAsString()); }
}

// The game as the friend `friendId` of a viewer sees it now, as the one who reconnects is told it (`reconnectPlayer`).
// Made in one go, so that it is the state at one moment and what follows it is what has happened since.
[[nodiscard]] auto spectatorSnapshot(Table& table, const Player::Id& friendId, const std::string& ladder)
    -> std::vector<std::string>
{
    auto result = std::vector<std::string>{};
    result.push_back(makePartyState(table.id, table.kind, playersIdents(table, friendId), false));
    result.push_back(ladder);
    result.push_back(makeGamePauseStateFor(table, friendId));
    result.push_back(makeTableOrder(table.id, table.tableOrder));
    const auto addHand = [&](const Player::Id& id, const Hand& hand, const bool isSnapshot = false) {
        result.push_back(makeDealCards(table.id, id, hand | rng::to_vector, isSnapshot));
    };
    const auto addScore = [&] {
        if (not std::empty(table.scoreSheet)) {
            result.push_back(makeScoreSheetState(table.scoreSheet, table.lastDealMmr, table.lastDealScoreSheet));
        }
    };
    if (table.betweenDeals) {
        addHand(friendId, {}, true);
        result.push_back(makeForehand(table.id, table.forehandId));
        result.push_back(
            makePlayerTurn(table.id, {}, GameStage::UNKNOWN, table.passGame.minBid(), false, table.passGame.round, {}));
        addScore();
        result.push_back(makeGameState(table));
        return result;
    }
    addHand(friendId, table.player(friendId).hand, true);
    result.push_back(makeForehand(table.id, table.forehandId));
    {
        const auto [id, stage, minBid, canHalfWhist, passRound, talon] = makePlayerTurnData(table);
        result.push_back(makePlayerTurn(table.id, id, stage, minBid, canHalfWhist, passRound, talon));
    }
    for (const auto& card : table.trick) { result.push_back(makePlayCard(table.id, card.playerId, card.name)); }
    const auto players = pref::players(table);
    for (const auto& p : players) {
        if (not std::empty(p.bid)) { result.push_back(makeBidding(table.id, p.id, p.bid)); }
    }
    for (const auto& p : players) {
        if (not std::empty(p.whistingChoice)) { result.push_back(makeWhisting(table.id, p.id, p.whistingChoice)); }
    }
    for (const auto& p : players) {
        if (not std::empty(p.howToPlayChoice)) { result.push_back(makeHowToPlay(table.id, p.id, p.howToPlayChoice)); }
    }
    // the hands the friend sees besides their own
    const auto declarerId = findDeclarerId(table);
    const auto practiceOpen = declarerId
        and table.stage == GameStage::PLAYING
        and not table.passGame.now
        and not table.isDeclarerFirstMiserTurn
        and isMiserOrTenGame(table.player(declarerId->get()));
    auto shown = std::set<Player::Id>{};
    if (rng::any_of(players, equalTo(PREF_OPENLY), &Player::howToPlayChoice)
        or (practiceOpen and table.areWhistersPassAndWhist())) {
        const auto activeId = playerByWhistingChoice(table.players, WhistingChoice::Whist).id;
        const auto passiveId = playerByWhistingChoice(table.players, WhistingChoice::Pass).id;
        result.push_back(makeOpenWhistPlay(table.id, activeId, passiveId));
        shown.insert({passiveId, activeId});
    } else if (practiceOpen and table.areWhistersWhist()) {
        for (const auto& p : players) {
            if (p.bid == PREF_PASS) { shown.insert(p.id); }
        }
    }
    for (const auto& p : players) {
        if (p.handRevealed or p.id == table.practiceRevealedPlayer) { shown.insert(p.id); }
    }
    shown.erase(friendId);
    for (const auto& id : shown) { addHand(id, table.player(id).hand); }
    if (table.passGame.now and table.talon.open < std::size(table.talon.cards)) {
        result.push_back(makeOpenTalon(table.id, table.talon.current));
    }
    if (table.stage == GameStage::PLAYING and declarerId and table.player(declarerId->get()).bid.contains(PREF_MIS)) {
        result.push_back(makeMiserCards(table));
    }
    addScore();
    result.push_back(makeGameState(table));
    if (table.practiceOffer) {
        const auto addOffer = [&](MakeOffer offer) {
            offer.set_reconnect_snapshot(true);
            result.push_back(makeMessage(offer).SerializeAsString());
        };
        addOffer(table.practiceOffer->request);
        for (const auto& reply : table.practiceOffer->accepted) { addOffer(reply); }
    }
    return result;
}

// Lets the viewer of `watch` in, unless what the shared state has granted is gone by now
auto joinSpectators(const TablePtr tablePtr, const WatchPtr watch) -> task<>
{
    auto& table = *tablePtr;
    co_await waitForGameStart(table);
    auto ladder = std::string{};
    if (not table.isClosed) { ladder = co_await makeLadder(table); }
    // nothing is waited for from here on
    // a server that is stopping tells nobody: the connections go with it
    if (table.isFrozen) {
        watch->isOver = true;
        co_return;
    }
    const auto isOn = [&] {
        const auto it = table.players.find(watch->friendId);
        return not watch->isOver
            and not table.isClosed
            and table.kind == PartyKind::PRACTICE
            and table.stage != GameStage::UNKNOWN
            and not table.isGameStarting
            and std::size(table.tableOrder) == NumberOfPlayers
            and it != std::end(table.players)
            and it->second.conn.disconnectedAt == 0;
    };
    const auto error = not isOn()                              ? NoGameToWatch
        : std::size(table.spectators) >= MaxSpectatorsPerTable ? TooManySpectators
                                                               : std::string_view{};
    if (not error.empty()) {
        watch->isOver = true;
        std::ignore = trySendToOne(watch->ch, makeSpectateState(0, {}, std::string{error}));
        co_return;
    }
    PREF_I("{}, {}, watches: {}", PREF_V(table.id), PREF_V(watch->viewerId), PREF_V(watch->friendId));
    table.spectators.insert_or_assign(watch->viewerId, watch);
    trySendToSpectator(table, *watch, makeSpectateState(table.id, watch->friendId));
    // the players learn who watches before the viewer is shown anything
    updateSpectators(table, true);
    for (const auto& payload : spectatorSnapshot(table, watch->friendId, ladder)) {
        if (const auto view = toSpectatorView(payload)) { sendViewToSpectator(table, *watch, *view); }
    }
    // the viewer may not have kept up
    updateSpectators(table);
}

// The viewer stops watching
auto leaveSpectators(const TablePtr tablePtr, const WatchPtr watch) -> task<>
{
    watch->isOver = true;
    if (not tablePtr->isFrozen) { updateSpectators(*tablePtr); }
    co_return;
}

// Starts to watch the game of a friend, or with neither of them named stops watching
auto handleSpectateRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeMethod<SpectateRequest>(msg);
    if (not request) { co_return; }
    const auto friendId = PlayerId{request->friend_id()};
    const auto tableId = TableId{request->table_id()};
    auto current = co_await server.shared.watching(session.playerId, session.id);
    if (friendId.empty() and tableId == 0) {
        auto& [watch, table] = current;
        if (not watch or not table) {
            co_await sendToOne(ch, makeSpectateState(0, {}));
            co_return;
        }
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, leaveSpectators(std::move(table), std::move(watch)));
        co_return;
    }
    auto watching
        = co_await server.shared.spectate(session.tableId, session.playerId, session.id, friendId, tableId, ch);
    if (not watching) {
        PREF_I(
            "{}, {}, {}, error: {}",
            PREF_V(session.tableId),
            PREF_V(session.playerId),
            PREF_V(friendId),
            watching.error());
        const auto& watch = current.first;
        co_await sendToOne(
            ch,
            makeSpectateState(
                watch ? watch->tableId : TableId{}, watch ? watch->friendId : PlayerId{}, std::move(watching.error())));
        co_return;
    }
    auto& [watch, table] = *watching;
    const auto sch = table->sch;
    co_await stdx::starts_on(sch, joinSpectators(std::move(table), std::move(watch)));
}

auto handleFriendsRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    if (not makeSessionMethod<FriendsRequest>(session, msg, &FriendsRequest::player_id)) { co_return; }
    co_await server.shared.subscribeFriends(session.playerId, session.id, ch);
    const auto friends = co_await server.shared.friends(session.playerId);
    auto result = Friends{};
    result.set_viewer_table_id(session.tableId);
    for (
        const auto& [id, name, isOnline, isDisconnected, partySize, partyId, avatarVersion, lastSeenAgo, partyBotCount, isInPractice, canSpectate] :
        friends.friends) {
        auto* f = result.add_friends();
        f->set_player_id(id);
        f->set_player_name(name);
        f->set_status(
            not isOnline ? FriendStatus::OFFLINE
                         : (isDisconnected ? FriendStatus::DISCONNECTED : FriendStatus::ONLINE));
        f->set_party_size(partySize);
        f->set_party_id(partyId);
        f->set_avatar_version(avatarVersion);
        f->set_party_bot_count(partyBotCount);
        f->set_in_practice(isInPractice);
        f->set_can_spectate(canSpectate);
        if (lastSeenAgo) { f->set_last_seen_ago_seconds(*lastSeenAgo); }
    }
    const auto addRequests = [](auto& entries, const std::vector<FriendRequestData>& requests) {
        for (const auto& [id, name, avatarVersion] : requests) {
            auto* entry = entries.Add();
            entry->set_player_id(id);
            entry->set_player_name(name);
            entry->set_avatar_version(avatarVersion);
        }
    };
    addRequests(*result.mutable_incoming(), friends.incoming);
    addRequests(*result.mutable_outgoing(), friends.outgoing);
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

auto handleFriendMessage(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    auto message = makeSessionMethod<FriendMessage>(session, msg, &FriendMessage::player_id);
    if (not message or not isValidPartyMessage(message->text())) { co_return; }
    co_await server.shared.messageFriend(session.tableId, session.id, ch, *std::move(message));
}

auto handleFriendTyping(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    auto typing = makeSessionMethod<FriendTyping>(session, msg, &FriendTyping::player_id);
    if (not typing) { co_return; }
    co_await server.shared.tellFriendOfTyping(session.tableId, session.id, *std::move(typing));
}

auto handleFriendReceipt(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    auto receipt = makeSessionMethod<FriendReceipt>(session, msg, &FriendReceipt::player_id);
    if (not receipt) { co_return; }
    co_await server.shared.acknowledgeFriendMessage(session.tableId, session.id, *std::move(receipt));
}

auto handleFriendReaction(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    auto reaction = makeSessionMethod<FriendReaction>(session, msg, &FriendReaction::player_id);
    if (not reaction or not partyReactionIndex(reaction->emoji())) { co_return; }
    co_await server.shared.reactToFriendMessage(session.tableId, session.id, ch, *std::move(reaction));
}

// The games of the requested scope (current season, all seasons or practice) for the SCOREBOARD window
auto handleUserGamesRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<UserGamesRequest>(session, msg, &UserGamesRequest::player_id);
    if (not request) { co_return; }
    const auto scope = request->scope();
    if (scope != UserGamesScope::USER_GAMES_CURRENT_SEASON
        and scope != UserGamesScope::USER_GAMES_ALL_SEASONS
        and scope != UserGamesScope::USER_GAMES_PRACTICE) {
        co_return;
    }
    const auto result = co_await server.shared.userGamesByScope(session.playerId, scope);
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

// The standings of the current season, of everyone (the LADDER window)
auto handleLadderStandingsRequest(
    Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<LadderStandingsRequest>(session, msg, &LadderStandingsRequest::player_id);
    if (not request) { co_return; }
    auto others = request->player_ids() | rv::take(MaxPlayers - 1) | rng::to<std::vector<PlayerId>>;
    const auto result = co_await server.shared.ladderStandings(session.playerId, std::move(others));
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

[[nodiscard]] auto makeLadderVisibility(const bool hidden) -> std::string
{
    auto result = LadderVisibility{};
    result.set_hidden(hidden);
    return makeMessage(result).SerializeAsString();
}

// Whether the player is in the ladder of the others (the PROFILE window)
auto handleLadderVisibilityRequest(
    Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<LadderVisibilityRequest>(session, msg, &LadderVisibilityRequest::player_id);
    if (not request) { co_return; }
    const auto hidden = co_await server.shared.isHiddenFromLadder(session.playerId);
    if (not hidden) { co_return; }
    co_await sendToOne(ch, makeLadderVisibility(*hidden));
}

// The player leaves the ladder of the others, or comes back to it
auto handleSetLadderVisibility(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<SetLadderVisibility>(session, msg, &SetLadderVisibility::player_id);
    if (not request) { co_return; }
    const auto hidden = co_await server.shared.setHiddenFromLadder(session.playerId, request->hidden());
    PREF_I("{}, {}, hidden: {}", PREF_V(session.tableId), PREF_V(session.playerId), request->hidden());
    if (not hidden) { co_return; }
    co_await sendToOne(ch, makeLadderVisibility(*hidden));
}

// The users the player looks for, to ask them to be friends
auto handleSearchUsers(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<SearchUsers>(session, msg, &SearchUsers::player_id);
    if (not request) { co_return; }
    const auto users = co_await server.shared.searchUsers(session.playerId, request->query());
    PREF_D(
        "{}, {}, query: {}, found: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        request->query(),
        std::size(users));
    auto result = SearchUsersResult{};
    result.set_query(request->query());
    for (const auto& [id, name, relation, avatarVersion] : users) {
        auto* user = result.add_users();
        user->set_player_id(id);
        user->set_player_name(name);
        user->set_relation(relation);
        user->set_avatar_version(avatarVersion);
    }
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

auto handleFriendRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<FriendRequest>(session, msg, &FriendRequest::player_id);
    if (not request) { co_return; }
    const auto toId = PlayerId{request->to_player_id()};
    const auto error = co_await server.shared.requestFriend(session.playerId, toId);
    PREF_I(
        "{}, {}, {}, error: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        PREF_V(toId),
        FriendRequestError_Name(error));
    co_await sendToOne(ch, makeFriendRequestResponse(session.tableId, toId, error));
}

// The player accepts or declines a friend request: both get the list of their friends again, nothing else is told
auto handleFriendRequestReply(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto reply = makeSessionMethod<FriendRequestReply>(session, msg, &FriendRequestReply::player_id);
    if (not reply) { co_return; }
    const auto fromId = PlayerId{reply->from_player_id()};
    const auto isAnswered = co_await server.shared.answerFriendRequest(session.playerId, fromId, reply->accept());
    PREF_I(
        "{}, {}, {}, accept: {}, answered: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        PREF_V(fromId),
        reply->accept(),
        isAnswered);
}

auto handleCancelFriendRequest(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<CancelFriendRequest>(session, msg, &CancelFriendRequest::player_id);
    if (not request) { co_return; }
    const auto toId = PlayerId{request->to_player_id()};
    const auto isCancelled = co_await server.shared.cancelFriendRequest(session.playerId, toId);
    PREF_I("{}, {}, {}, cancelled: {}", PREF_V(session.tableId), PREF_V(session.playerId), PREF_V(toId), isCancelled);
}

// The player ends a friendship: it is over for both at once
auto handleRemoveFriend(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<RemoveFriend>(session, msg, &RemoveFriend::player_id);
    if (not request) { co_return; }
    const auto friendId = PlayerId{request->friend_id()};
    const auto isRemoved = co_await server.shared.removeFriend(session.playerId, friendId, true);
    PREF_I("{}, {}, {}, removed: {}", PREF_V(session.tableId), PREF_V(session.playerId), PREF_V(friendId), isRemoved);
}

// The invitation gets to the invited player at their table, unless they play a game that isn't a practice one (which
// accepting it ends). Returns whether it has.
auto deliverPartyInvite(
    const TablePtr tablePtr, const Player::Id playerId, std::string invite, const PartyInviteKind kind) -> task<bool>
{
    const auto& table = *tablePtr;
    if (table.isFrozen) { co_return false; }
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return false; }
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    const auto isPractice = table.kind == PartyKind::PRACTICE;
    if (isPractice ? kind != PartyInviteKind::INVITE : isGameOn) { co_return false; }
    if (isPractice) {
        sendToPracticePlayer(table, it->second, std::move(invite));
    } else {
        co_await sendToOne(it->second.conn.ch, std::move(invite));
    }
    co_return true;
}

// The one who invited learns that the invited player has declined, or the invited one that it is withdrawn
auto deliverPartyInviteReply(const TablePtr tablePtr, const Player::Id playerId, std::string reply) -> task<>
{
    const auto& table = *tablePtr;
    if (table.isFrozen) { co_return; }
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return; }
    if (table.kind == PartyKind::PRACTICE) {
        sendToPracticePlayer(table, it->second, std::move(reply));
    } else {
        co_await sendToOne(it->second.conn.ch, std::move(reply));
    }
}

auto handlePartyInvite(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto invite = makeSessionMethod<PartyInvite>(session, msg, &PartyInvite::from_player_id);
    if (not invite) { co_return; }
    const auto& fromId = session.playerId;
    const auto toId = Player::Id{invite->to_player_id()};
    PREF_DD(session.tableId, fromId, toId);
    const auto kind = invite->kind();
    // a player asks to be let into the party of the friend, or calls the friend to theirs
    auto generation = std::uint64_t{};
    auto table = std::expected<TablePtr, std::string>{std::unexpected{std::string{}}};
    if (kind == PartyInviteKind::JOIN_REQUEST) {
        auto request
            = co_await server.shared.requestJoin(session.tableId, fromId, session.id, toId, invite->join_request_id());
        if (request) {
            generation = request->second;
            table = std::move(request->first);
        } else {
            table = std::unexpected{std::move(request.error())};
        }
    } else {
        table
            = co_await server.shared.invite(session.tableId, fromId, session.id, toId, kind, invite->join_request_id());
    }
    auto error = std::string{};
    if (table) {
        const auto sch = (*table)->sch;
        const auto isDelivered = co_await stdx::starts_on(
            sch,
            deliverPartyInvite(
                std::move(*table),
                toId,
                makePartyInvite(session.tableId, fromId, session.playerName, toId, kind, invite->join_request_id()),
                kind));
        if (isDelivered) { co_return; }
        if (kind == PartyInviteKind::JOIN_REQUEST) {
            co_await server.shared.dropFailedJoinRequest(fromId, toId, generation);
        } else {
            std::ignore = co_await server.shared.dropInvite(fromId, toId);
        }
        error = PlayerIsBusy;
    } else {
        error = std::move(table.error());
    }
    PREF_I("{}, {}, {}, error: {}", PREF_V(session.tableId), PREF_V(fromId), PREF_V(toId), error);
    if (kind == PartyInviteKind::JOIN_ACCEPTED) {
        co_await sendToOne(ch, makePartyError(session.tableId, std::move(error)));
        co_return;
    }
    co_await sendToOne(
        ch,
        makePartyInviteReply(
            session.tableId, fromId, toId, PartyInviteState::INVITE_FAILED, error, invite->join_request_id()));
}

auto handleCancelPartyInvite(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto cancel = makeSessionMethod<CancelPartyInvite>(session, msg, &CancelPartyInvite::from_player_id);
    if (not cancel) { co_return; }
    const auto toId = PlayerId{cancel->to_player_id()};
    auto table = co_await server.shared.cancelPartyInvite(
        session.tableId, session.playerId, session.id, toId, cancel->kind(), cancel->join_request_id());
    if (not table) { co_return; }
    const auto sch = table->sch;
    co_await stdx::starts_on(
        sch, deliverPartyInviteReply(std::move(table), toId, makeMessage(*cancel).SerializeAsString()));
}

auto handlePartyInviteReply(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto reply = makeSessionMethod<PartyInviteReply>(session, msg, &PartyInviteReply::to_player_id);
    if (not reply) { co_return; }
    auto fromId = Player::Id{reply->from_player_id()};
    PREF_D(
        "{}, {}, {}, state: {}",
        PREF_V(session.tableId),
        PREF_V(fromId),
        PREF_V(session.playerId),
        PartyInviteState_Name(reply->state()));
    if (reply->state() == PartyInviteState::INVITE_ACCEPTED) {
        co_await changeTable(server, ch, session, ToParty{.inviterId = std::move(fromId)});
        co_return;
    }
    auto table = reply->join_request_id() != 0
        ? co_await server.shared.declineJoinRequest(
              session.tableId, session.playerId, session.id, fromId, reply->join_request_id())
        : co_await server.shared.dropInvite(fromId, session.playerId);
    if (not table) { co_return; }
    const auto sch = table->sch;
    auto declined = makePartyInviteReply(
        session.tableId, fromId, session.playerId, PartyInviteState::INVITE_DECLINED, {}, reply->join_request_id());
    co_await stdx::starts_on(sch, deliverPartyInviteReply(std::move(table), std::move(fromId), std::move(declined)));
}

auto handleFindMatch(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<FindMatch>(session, msg, &FindMatch::player_id);
    if (not request) { co_return; }
    co_await changeTable(server, ch, session, ToMatch{.isRetry = request->retry()});
}

auto handleStartPractice(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    if (not makeSessionMethod<StartPractice>(session, msg, &StartPractice::player_id)) { co_return; }
    co_await changeTable(server, ch, session, ToPractice{});
}

auto addBotToParty(const TablePtr tablePtr, const ChannelPtr ch, const PlayerSession session) -> task<>
{
    auto& table = *tablePtr;
    if (table.isFrozen or not table.isSeated(session)) { co_return; }
    if (table.kind != PartyKind::PARTY
        or table.stage != GameStage::UNKNOWN
        or table.isGameStarting
        or table.isAddingBot) {
        co_await sendToOne(ch, makePartyError(table.id, std::string{PlayerIsBusy}));
        co_return;
    }
    table.isAddingBot = true;
    const auto error = co_await table.shared.addBot(table.id, session.playerId, session.id);
    table.isAddingBot = false;
    if (not error.empty()) {
        co_await sendToOne(ch, makePartyError(table.id, std::string{error}));
    } else if (not table.isClosed) {
        addBotSeat(table);
        co_await sendPartyState(table);
    }
}

auto handleAddBot(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    if (not makeSessionMethod<AddBot>(session, msg, &AddBot::player_id)) { co_return; }
    if (auto table = co_await server.shared.findTable(session.tableId)) {
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, addBotToParty(std::move(table), ch, session));
    }
}

auto handleLeaveParty(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    if (not makeSessionMethod<LeaveParty>(session, msg, &LeaveParty::player_id)) { co_return; }
    co_await changeTable(server, ch, session, ToSolo{});
}

// The player of the session leaves the table to delete their account, as with a logout, but never during a game
auto leaveToDeleteAccount(const TablePtr tablePtr, const PlayerSession session) -> task<DeleteAccountError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, session.id);
    if (table.isFrozen or not table.isSeated(session)) { co_return DeleteAccountError::DELETE_ACCOUNT_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) {
        co_return DeleteAccountError::DELETE_ACCOUNT_IN_GAME;
    }
    co_await removePlayer(table, session.playerId, session.id);
    co_return DeleteAccountError::DELETE_ACCOUNT_OK;
}

// The player deletes their account (`GameStore::removeUser`), with the password typed again, and not during a game.
// They leave the table first, and the user is removed only when they hold no seat anymore: not when they have come back
// on another connection meanwhile. The connection is left without a session then: nothing it sends counts.
auto handleDeleteAccount(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<DeleteAccount>(session, msg, &DeleteAccount::player_id);
    if (not request) { co_return; }
    auto& shared = server.shared;
    const auto reply = [&](const DeleteAccountError error) {
        return sendToOne(ch, makeDeleteAccountResponse(session.tableId, error));
    };
    const auto hash = co_await shared.passwordHash(session.playerId);
    // Argon2, as at a login: the tables don't wait for it
    const auto isValid = hash and co_await onPasswordCheckers(server, [password = request->password(), hash = *hash] {
                             return verifyPassword(password, hash);
                         });
    if (not isValid) {
        co_await reply(DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD);
        co_return;
    }
    auto table = co_await shared.findTable(session.tableId);
    if (not table) {
        co_await reply(DeleteAccountError::DELETE_ACCOUNT_FAILED);
        co_return;
    }
    const auto sch = table->sch;
    auto error = co_await stdx::starts_on(sch, leaveToDeleteAccount(std::move(table), session));
    if (error == DeleteAccountError::DELETE_ACCOUNT_OK and not co_await shared.removeUser(session.playerId)) {
        error = DeleteAccountError::DELETE_ACCOUNT_FAILED;
    }
    if (error == DeleteAccountError::DELETE_ACCOUNT_OK) {
        PREF_I(
            "{}, account deleted: {}, {}",
            PREF_V(session.tableId),
            PREF_V(session.playerName),
            PREF_V(session.playerId));
    }
    co_await reply(error);
    // the player has left the table, whether or not the user is gone: the connection is logged out
    if (error != DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD
        and error != DeleteAccountError::DELETE_ACCOUNT_IN_GAME) {
        session = PlayerSession{};
    }
}

// Whether the password is the one of the player: Argon2, as at a login, so the tables don't wait for it
auto isPasswordOf(Server& server, const PlayerIdView playerId, std::string password) -> task<bool>
{
    const auto hash = co_await server.shared.passwordHash(playerId);
    if (not hash) { co_return false; }
    co_return co_await onPasswordCheckers(
        server, [password = std::move(password), hash = *hash] { return verifyPassword(password, hash); });
}

// The player of the session takes the new name at the table, which is checked to have no game on, and in the shared
// state, which checks that nobody else has it. The players at the table are told; a game that has started meanwhile
// has the new name too: it is the name of the player by then.
auto renameAtTable(const TablePtr tablePtr, const PlayerSession session, const PlayerName newName)
    -> task<ChangeNameError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, session.id, newName);
    if (table.isFrozen or not table.isSeated(session)) { co_return ChangeNameError::CHANGE_NAME_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) { co_return ChangeNameError::CHANGE_NAME_IN_GAME; }
    const auto error = co_await table.shared.renameUser(session.playerId, newName);
    // the player may have left meanwhile: the user has the new name all the same
    if (error != ChangeNameError::CHANGE_NAME_OK or not table.isSeated(session)) { co_return error; }
    auto& player = table.player(session.playerId);
    player.name = newName;
    co_await sendPlayerUpdated(table, player);
    co_return error;
}

// The player changes their name, which they log in with from now on (`GameStore::renameUser`): the player is logged
// in, no password is asked for; a name of the rules of a sign-up that nobody else has, and not during a game
auto handleChangeName(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<ChangeName>(session, msg, &ChangeName::player_id);
    if (not request) { co_return; }
    const auto reply = [&](const ChangeNameError error) {
        return sendToOne(ch, makeChangeNameResponse(session.tableId, error, session.playerName));
    };
    const auto& newName = request->new_name();
    if (not isValidPlayerName(newName)) {
        co_await reply(ChangeNameError::CHANGE_NAME_INVALID_NAME);
        co_return;
    }
    // the player is logged in: no password is asked for. The name isn't the password, as at a sign-up: the hash of the
    // password is checked against the name, on the password checker threads
    if (co_await isPasswordOf(server, session.playerId, std::string{newName})) {
        co_await reply(ChangeNameError::CHANGE_NAME_PASSWORD_IS_NAME);
        co_return;
    }
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) {
        co_await reply(ChangeNameError::CHANGE_NAME_FAILED);
        co_return;
    }
    const auto sch = table->sch;
    const auto error = co_await stdx::starts_on(sch, renameAtTable(std::move(table), session, newName));
    if (error == ChangeNameError::CHANGE_NAME_OK) {
        PREF_I(
            "{}, renamed: {} to {}, {}",
            PREF_V(session.tableId),
            session.playerName,
            newName,
            PREF_V(session.playerId));
        session.playerName = newName;
    }
    co_await reply(error);
}

// The player changes their password, typing the current one (`GameStore::changePassword`). Every token of the user is
// revoked and the connection gets a new one: the other devices and Prefbuff log in again. Allowed during a game.
auto handleChangePassword(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<ChangePassword>(session, msg, &ChangePassword::player_id);
    if (not request) { co_return; }
    const auto reply = [&](const ChangePasswordError error, std::string authToken = {}) {
        return sendToOne(ch, makeChangePasswordResponse(session.tableId, error, std::move(authToken)));
    };
    auto newPassword = std::string{request->new_password()};
    if (not isValidPassword(newPassword)) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_INVALID_PASSWORD);
        co_return;
    }
    if (isPasswordTheName(session.playerName, newPassword)) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_PASSWORD_IS_NAME);
        co_return;
    }
    auto& shared = server.shared;
    const auto hash = co_await shared.passwordHash(session.playerId);
    auto newHash = std::optional<std::string>{};
    if (hash) {
        // Argon2 twice, the check of the current password and the hash of the new one: the tables don't wait for it
        newHash = co_await onPasswordCheckers(
            server,
            [password = std::string{request->password()},
             hash = *hash,
             newPassword = std::move(newPassword)] -> std::optional<std::string> {
                if (not verifyPassword(password, hash)) { return std::nullopt; }
                return hashPassword(newPassword);
            });
    }
    if (not hash or not newHash) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_WRONG_PASSWORD);
        co_return;
    }
    auto authToken = generateClientAuthToken();
    if (not co_await shared.changePassword(
            session.playerId, *hash, std::move(*newHash), toServerAuthToken(authToken))) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_FAILED);
        co_return;
    }
    PREF_I(
        "{}, password changed: {}, {}", PREF_V(session.tableId), PREF_V(session.playerName), PREF_V(session.playerId));
    co_await reply(ChangePasswordError::CHANGE_PASSWORD_OK, std::move(authToken));
}

// The players at the table are told that the player of the session has a new picture
auto avatarAtTable(const TablePtr tablePtr, const PlayerSession session, const AvatarVersion version) -> task<>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, version);
    if (table.isFrozen or not table.isSeated(session)) { co_return; }
    auto& player = table.player(session.playerId);
    player.avatarVersion = version;
    co_await sendPlayerUpdated(table, player);
}

// The player has a new picture, or removes theirs (`GameStore::setAvatar`): a PNG as the client makes it, which the
// server checks without decoding it (`isValidAvatarPng`). Allowed during a game.
auto handleSetAvatar(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<SetAvatar>(session, msg, &SetAvatar::player_id);
    if (not request) { co_return; }
    auto image = std::string{request->image()};
    if (not std::empty(image) and not isValidAvatarPng(image)) {
        PREF_W(
            "{}, error: not a picture, {}, size: {}",
            PREF_V(session.tableId),
            PREF_V(session.playerId),
            std::size(image));
        co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_INVALID_IMAGE));
        co_return;
    }
    const auto version = co_await server.shared.setAvatar(session.playerId, std::move(image));
    if (not version) {
        co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_FAILED));
        co_return;
    }
    session.avatarVersion = *version;
    if (auto table = co_await server.shared.findTable(session.tableId)) {
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, avatarAtTable(std::move(table), session, *version));
    }
    co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_OK, *version));
}

// The pictures the client doesn't have, of the players it shows: at most MaxAvatarsPerRequest of them at once
auto handleAvatarRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<AvatarRequest>(session, msg, &AvatarRequest::player_id);
    if (not request) { co_return; }
    auto playerIds = std::vector<PlayerId>{};
    for (const auto& id : request->player_ids()) {
        if (std::size(playerIds) == MaxAvatarsPerRequest) { break; }
        if (not rng::contains(playerIds, id)) { playerIds.emplace_back(id); }
    }
    PREF_DD(session.tableId, session.playerId, playerIds);
    auto result = Avatars{};
    for (auto& avatar : co_await server.shared.avatars(std::move(playerIds))) {
        *result.add_avatars() = std::move(avatar);
    }
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

// The connection of the session is over: its player gets the time to come back
auto waitForReconnect(Server& server, const PlayerSession& session) -> task<>
{
    if (session.id == 0) { co_return; }
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) { co_return; }
    const auto sch = table->sch;
    server.reconnects.spawn(
        stdx::starts_on(sch, disconnected(std::move(table), session) | stdx::upon_error(Detached("disconnected"))));
}

// A message of a seated player, on the strand of their table. Returns whether the player leaves the table with it.
// In practice a client acts only for its own seat or the passive hand it controls in open whist.
[[nodiscard]] auto validPracticeAction(Table& table, const PlayerSession& session, const Message& msg) -> bool
{
    if (table.stage == GameStage::UNKNOWN
        or table.isDealDelayed
        or table.practiceOfferBusy
        or table.practiceBootstraps != 0
        or table.isGameFinishing
        or table.whoseTurnId().empty()) {
        return false;
    }
    const auto turn = table.whoseTurnId();
    const auto& method = msg.method();
    if (method == "MakeOffer") {
        const auto offer = makeMethod<MakeOffer>(msg);
        if (not offer or offer->player_id() != session.playerId or table.stage != GameStage::PLAYING) { return false; }
        if (offer->reconnect_snapshot() or offer->offered_tricks_mask() != 0) { return false; }
        if ((offer->offer() == Offer::OFFER_ACCEPTED or offer->offer() == Offer::OFFER_DECLINED)
            and offer->tricks() != 0) {
            return false;
        }
        if (table.practiceOffer) {
            const auto& requester = table.player(table.practiceOffer->request.player_id());
            const auto& responder = table.player(session.playerId);
            if (offer->decline_for_deal()
                and (offer->offer() != Offer::OFFER_DECLINED or not offerOpponent(requester, responder))) {
                return false;
            }
            if (not rng::contains(table.practiceOffer->waiting, session.playerId)
                or (offer->proposal_id() != table.pendingOfferId
                    and (offer->proposal_id() != 0 or table.counteredOffer))) {
                return false;
            }
            if (offer->offer() == Offer::OFFER_COUNTERED) {
                const auto remaining = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
                const auto declarer = responder.bid != PREF_PASS;
                return offer->proposal_id() != 0
                    and not offer->decline_for_deal()
                    and offer->tricks() >= 0
                    and offer->tricks() <= remaining
                    and (table.offeredTricksMask & (1u << offer->tricks())) == 0
                    and not(declarer ? table.declarerOffersBlocked : table.defenderOffersBlocked)
                    and (declarer or isActiveDefender(responder));
            }
            return offer->offer() == Offer::OFFER_ACCEPTED or offer->offer() == Offer::OFFER_DECLINED;
        }
        const auto& player = table.player(session.playerId);
        if (offer->decline_for_deal() or offer->offer() != Offer::OFFER_REQUESTED or offer->proposal_id() != 0) {
            return false;
        }
        return not table.player(turn).hand.empty() and mayRequestOffer(table, player, offer->tricks());
    }
    if (table.practiceOffer or clockPlayerId(table) != session.playerId) { return false; }
    const auto& player = table.player(turn);
    if (player.hand.empty()) { return false; }
    using enum GameStage;
    if (method == "Bidding" and table.stage == BIDDING) {
        const auto move = makeMethod<Bidding>(msg);
        if (not move or move->player_id() != turn or not bidding::mayName(move->bid(), player.bid, false)) {
            return false;
        }
        if (move->bid() == PREF_PASS) { return true; }
        auto opponentHighest = -1;
        for (const auto& p : players(table)) {
            if (p.id != turn) { opponentHighest = std::max(opponentHighest, bidding::rank(p.bid)); }
        }
        const auto floor
            = bidding::auctionFloor(table.passGame.minBid(), player.bid, opponentHighest, turn == table.forehandId);
        return bidding::rank(move->bid()) > floor;
    }
    if (method == "DiscardTalon" and (table.stage == TALON_PICKING or table.stage == WITHOUT_TALON)) {
        const auto move = makeMethod<DiscardTalon>(msg);
        if (not move or move->player_id() != turn) { return false; }
        if (move->bid() == PREF_PASS) {
            return table.stage == TALON_PICKING
                and not player.bid.contains(PREF_MIS)
                and std::empty(table.talon.discardedCards);
        }
        if (not bidding::mayName(move->bid(), player.bid, true)) { return false; }
        if (table.stage == WITHOUT_TALON) { return move->cards().empty(); }
        return move->cards_size() == 2
            and move->cards(0) != move->cards(1)
            and player.hand.contains(std::string{move->cards(0)})
            and player.hand.contains(std::string{move->cards(1)});
    }
    if (method == "Whisting" and table.stage == WHISTING) {
        const auto move = makeMethod<Whisting>(msg);
        if (not move or move->player_id() != turn) { return false; }
        if (move->choice() == PREF_HALF_WHIST) { return std::get<3>(makePlayerTurnData(table)); }
        return move->choice() == PREF_WHIST or move->choice() == PREF_PASS;
    }
    if (method == "HowToPlay" and table.stage == HOW_TO_PLAY) {
        const auto move = makeMethod<HowToPlay>(msg);
        return move and move->player_id() == turn and (move->choice() == PREF_OPENLY or move->choice() == "Closed");
    }
    if (method == "PlayCard" and table.stage == PLAYING) {
        const auto move = makeMethod<PlayCard>(msg);
        if (not move or move->player_id() != turn or not player.hand.contains(move->card())) { return false; }
        const auto lead = not table.talon.current.empty() ? cardSuit(table.talon.current)
            : not table.trick.empty()                     ? cardSuit(table.trick.front().name)
                                                          : std::string{};
        if (lead.empty()) { return true; }
        return rng::contains(bot::legalCards(player.hand | rng::to_vector, lead, table.trump), move->card());
    }
    return false;
}

auto handleRequestDecisionOdds(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    // Two card names, "queen_of_diamonds" the longest, with their tags: anything longer isn't read at all
    constexpr auto MaxRequestSize = 64uz;
    if (not isTwoBotPractice(table)
        or table.isPaused()
        or table.betweenDeals
        or table.stage != GameStage::TALON_PICKING
        or clockPlayerId(table) != session.playerId) {
        // the request may have crossed a change of the table (the discard made, a pause)
        PREF_D("{}, the odds of a discard aren't asked for now, {}", PREF_V(table.id), PREF_V(session.playerId));
        co_return;
    }
    const auto refuse = [&](const std::string_view why) {
        PREF_W("{}, error: RequestDecisionOdds {}, {}", PREF_V(table.id), why, PREF_V(session.playerId));
    };
    if (std::size(msg.payload()) > MaxRequestSize) {
        refuse("is too long");
        co_return;
    }
    const auto request = makeMethod<RequestDecisionOdds>(msg);
    if (not request or request->discard_cards_size() != 2) {
        refuse("doesn't name two cards");
        co_return;
    }
    auto fixedDiscard = bot::Cards{};
    for (const auto& cardName : request->discard_cards()) {
        const auto card = bot::encode(cardName);
        if (card < 0) {
            refuse("names no card");
            co_return;
        }
        fixedDiscard |= bot::bit(card);
    }
    const auto hand = bot::toCards(table.player(session.playerId).hand);
    if (bot::count(fixedDiscard) != 2 or (hand & fixedDiscard) != fixedDiscard) {
        refuse("names cards the player can't discard");
        co_return;
    }
    // The same discard at the same turn is worked out already, or is being so
    if (fixedDiscard == table.oddsDiscard and table.botTurnSerial == table.oddsDiscardSerial) { co_return; }
    if (scheduleHumanOdds(table, fixedDiscard, true)) {
        table.oddsDiscard = fixedDiscard;
        table.oddsDiscardSerial = table.botTurnSerial;
    }
    co_return;
}

auto handleTableMessage(const TablePtr tablePtr, const PlayerSession& session, const Message& msg) -> task<bool>
{ // clang-format off
    auto& table = *tablePtr;
    const auto& method = msg.method();
    if (table.isFrozen) { co_return false; }
    if (not table.isSeated(session)) {
        PREF_W(
            "{}, error: {} from a player who is not at the table, {}",
            PREF_V(session.tableId),
            method,
            PREF_V(session.playerId));
        co_return false;
    }
    if (method == "Logout") { co_await handleLogout(table, session, msg); co_return false; }
    if (method == "PartyMessage") { co_await handlePartyMessage(table, session, msg); co_return false; }
    if (method == "PartyTyping") { co_await handlePartyTyping(table, session, msg); co_return false; }
    if (method == "PartyReceipt") { co_await handlePartyReceipt(table, session, msg); co_return false; }
    if (method == "PartyReaction") { co_await handlePartyReaction(table, session, msg); co_return false; }
    if (method == "ReadyCheck") {
        if (table.kind == PartyKind::PRACTICE) { co_return false; }
        co_return co_await handleReadyCheck(table, session, msg);
    }
    if (method == "GamePauseRequest") { co_await handleGamePause(table, session, msg); co_return false; }
    // Without a game there is nothing to move, and a viewer's own table has none. A practice table and a proposal
    // answer such a message themselves.
    if (table.stage == GameStage::UNKNOWN and table.kind != PartyKind::PRACTICE and isGameplayMethod(method)
        and method != "MakeOffer") {
        co_return false;
    }
    if (isGameplayMethod(method) and isDealer(table, session.playerId)) { co_return false; }
    // Nothing that moves the game forward is accepted during a pause, and none of it is kept for later: the sender is
    // told which request was refused, with the state of the pause. Checked before any handler changes the table.
    if (table.isPaused() and isGameplayMethod(method)) {
        PREF_D("{}, {}, refused while the game is paused: {}", PREF_V(table.id), PREF_V(session.playerId), PREF_V(method));
        notifyGamePauseToOne(table, table.player(session.playerId).conn.ch, session.playerId, method);
        co_return false;
    }
    if (table.kind == PartyKind::PRACTICE and isGameplayMethod(method)
        and not validPracticeAction(table, session, msg)) {
        PREF_D("{}, {}, rejected practice action: {}", PREF_V(table.id), PREF_V(session.playerId), PREF_V(method));
        // The client may have hidden a decision menu or be waiting for a PlayCard echo.
        // A refusal must release that pending input even when the game isn't paused.
        notifyGamePauseToOne(table, table.player(session.playerId).conn.ch, session.playerId, method);
        co_return false;
    }
    if (table.kind != PartyKind::PRACTICE and method == "PlayCard"
        and (table.pendingOfferId != 0 or table.offerPublishing)) {
        notifyGamePauseToOne(table, table.player(session.playerId).conn.ch, session.playerId, method);
        co_return false;
    }
    // The move of the player whose clock runs: they can't lose on time while it is handled (`TurnClockState::isActing`)
    auto& clock = table.turnClock;
    const auto serial = clock.serial;
    if (isGameplayMethod(method) and clock.isRunning() and clock.playerId == session.playerId) { clock.isActing = true; }
    const auto _ = ex::scope_guard{[&] noexcept {
        // the move started no turn: the wait of this one goes on
        if (clock.serial == serial and std::exchange(clock.isActing, false) and clock.timer) { clock.timer->cancel(); }
    }};
    if (method == "Bidding") { co_await handleBidding(table, msg); co_return false; }
    if (method == "DiscardTalon") { co_await handleDiscardTalon(table, msg); co_return false; }
    if (method == "Whisting") { co_await handleWhisting(table, msg); co_return false; }
    if (method == "HowToPlay") { co_await handleHowToPlay(table, msg); co_return false; }
    if (method == "MakeOffer") {
        if (table.kind == PartyKind::PRACTICE) {
            const auto offer = makeMethod<MakeOffer>(msg);
            co_await handlePracticeOffer(table, session, *offer);
        } else {
            co_await handleMakeOffer(table, session, msg);
        }
        co_return false;
    }
    if (method == "PlayCard") { co_await handlePlayCard(table, msg); co_return false; }
    if (method == "SpeechBubble") { co_await handleSpeechBubble(table, msg); co_return false; }
    if (method == "AudioSignal") { co_await handleAudioSignal(table, session, msg); co_return false; }
    if (method == "RequestDecisionOdds") { co_await handleRequestDecisionOdds(table, session, msg); co_return false; }
    PREF_W("{}, error: unknown {}", PREF_V(table.id), PREF_V(method));
    co_return false;
} // clang-format on

// Freezes the table on its strand: rejects new steps, cancels timers, and closes human channels so blocked sends
// unwind immediately.
auto freezeTable(const TablePtr table) -> task<>
{
    table->isFrozen = true;
    ++table->botTurnSerial;
    if (table->oddsTimer) { table->oddsTimer->cancel(); }
    if (table->rosterTimer) { table->rosterTimer->cancel(); }
    if (table->gameStartTimer) { table->gameStartTimer->cancel(); }
    if (table->dealTimer) { table->dealTimer->cancel(); }
    if (table->practiceOfferBootstrapTimer) { table->practiceOfferBootstrapTimer->cancel(); }
    if (table->turnClock.timer) { table->turnClock.timer->cancel(); }
    for (auto& [_, player] : table->players) {
        if (player.conn.reconnectTimer) { player.conn.reconnectTimer->cancel(); }
        if (not player.isBot and player.conn.ch) {
            player.conn.ch->cancel();
            player.conn.ch->close();
        }
    }
    co_return;
}

// The server stops: the wait of the table between the deals ends, on its strand
auto stopDealing(const TablePtr table) -> task<>
{
    table->isClosed = true;
    ++table->botTurnSerial;
    if (table->oddsTimer) { table->oddsTimer->cancel(); }
    if (table->rosterTimer) { table->rosterTimer->cancel(); }
    if (table->gameStartTimer) { table->gameStartTimer->cancel(); }
    if (table->dealTimer) { table->dealTimer->cancel(); }
    if (table->practiceOfferBootstrapTimer) { table->practiceOfferBootstrapTimer->cancel(); }
    if (table->turnClock.timer) { table->turnClock.timer->cancel(); }
    co_return;
}

// The server stops: the table is closed, on its strand
auto closeTable(const TablePtr table) -> task<>
{
    table->isClosed = true;
    ++table->botTurnSerial;
    if (table->oddsTimer) { table->oddsTimer->cancel(); }
    if (table->rosterTimer) { table->rosterTimer->cancel(); }
    if (table->gameStartTimer) { table->gameStartTimer->cancel(); }
    if (table->dealTimer) { table->dealTimer->cancel(); }
    if (table->practiceOfferBootstrapTimer) { table->practiceOfferBootstrapTimer->cancel(); }
    if (table->turnClock.timer) { table->turnClock.timer->cancel(); }
    table->players.clear(); // the connections and the timers go while their executor is alive
    table->spectators.clear();
    co_return;
}

// The stop of the server ends the connection (the read), but not what ends it properly (`unstoppable`): the player
// gets the time to come back, and the writer of the connection is waited for.

auto launchSession(Server& server, Stream ws) -> task<>
{
    ++server.openConnections;
    auto counted = ex::scope_guard{[&] noexcept { --server.openConnections; }};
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
    auto stopRequested = false;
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
                  | stdx::let_value([&]([[maybe_unused]] const std::uint64_t bytes) {
                        assert(bytes == buf.size());
                        auto _ = ex::scope_guard{[&] noexcept { buf.consume(buf.size()); }};
                        return dispatchMessage(server, chn, ssn, makeMessage(buf.data().data(), buf.size()));
                    })
                  | stdx::then([&] { return ssn.id == 0; })
                  | stdx::upon_stopped([&] {
                        PREF_D("[launchSession] Stream canceled");
                        stopRequested = true;
                        return true;
                    })
                  | stdx::upon_error([](const std::exception_ptr& error) {
                        PrintError("launchSession", error);
                        return true;
                    }));
          })
        | stdx::upon_stopped([&] {
              stopRequested = true;
              PREF_D("[launchSession] stopped");
          })
        | stdx::let_value([&] {
              if (chn) {
                  // When ending normally without a session, close the channel so payloadSender flushes queued replies
                  // (e.g. AuthResponse with reload=true) before exiting.
                  if (stopRequested) {
                      scp.request_stop();
                  } else {
                      chn->close();
                  }
              }
              return unstoppable(connectionClosed(server, ssn));
          })
        | stdx::upon_error([](const std::exception_ptr& error) { PrintError("launchSession", error); }));
    co_await unstoppable(scp.on_empty());
}

} // namespace

Player::Player(
    Id aId,
    Name aName,
    const bool aSubscription,
    const AvatarVersion aAvatarVersion,
    PlayerSession::Id aSessionId,
    const ChannelPtr& ch)
    : id{std::move(aId)}
    , name{std::move(aName)}
    , subscription{aSubscription}
    , avatarVersion{aAvatarVersion}
    , sessionId{aSessionId}
    , conn{ch}
{
}

auto Table::phase() const -> TablePhase
{
    using enum TablePhase;
    if (isClosed) { return Closed; }
    if (stage != GameStage::UNKNOWN) { return Game; }
    return canStartTableGame(*this) ? Seated : Lobby;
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
    : buildId{ServerBuild}
    , ex{std::move(executor)}
    , passwordCheckerEx{passwordCheckerExecutor ? std::move(passwordCheckerExecutor) : ex}
    , shared{ex, std::move(gameStore), writerExecutor ? std::move(writerExecutor) : ex}
{
    shared.updateSpectatorsAt = [](TablePtr table) {
        const auto strand = table->ex;
        net::post(strand, [table = std::move(table)] {
            if (not table->isFrozen) { updateSpectators(*table); }
        });
    };
    // the settings are the ones of the time the table is opened at
    shared.makeTable = [this](const TableId tableId) {
        auto table = std::make_shared<Table>(
            tableId, makeStrand(ex), shared, dealPause, reconnectTimeout, pauseRules, &deals, clockRules, &turnClocks);
        table->botSamples = botSamples;
        table->oddsSpacing = oddsSpacing;
        table->oddsRunning = &oddsRunning;
        table->oddsRunningPeak = &oddsRunningPeak;
        table->maxOddsRunning = maxOddsRunning;
        return table;
    };
}

auto Server::freezeAndSnapshot(const std::int64_t stopEventId) -> task<std::optional<LiveState>>
{
    snapshotSkipped = 0;
    isStopping.store(true, std::memory_order_seq_cst);
    // What has begun and changes the data before it changes a table runs to its end first, with the tables as they
    // are: a frozen table refuses every step. An action of an administrator is a ban and then the kick: frozen in
    // between, it kept a banned player seated in the snapshot, and the next start dropped the table with the game of
    // the others. A login is a token, or the user of a sign-up, and then the seat: frozen in between, it left a player
    // without an answer, and the one who signed up found the name taken at the next server. New ones aren't taken
    // from here on (`handleAdminRequest`, `dispatchMessage`). The tables go on meanwhile: what the players send is
    // taken until the tables freeze, since their clocks run until then too (a move that wasn't taken while a login
    // was checked could cost the player the turn).
    for (const auto deadline = std::chrono::steady_clock::now() + requestWaitTimeout;;) {
        const auto actions = adminInFlight.load(std::memory_order_seq_cst);
        const auto logins = loginsInFlight.load(std::memory_order_seq_cst);
        if (actions == 0 and logins == 0) { break; }
        if (std::chrono::steady_clock::now() >= deadline) {
            PREF_W(
                "{} action(s) of administrators and {} login(s) haven't ended in {} ms: the tables are frozen under "
                "them",
                actions,
                logins,
                requestWaitTimeout.count());
            isCutByFreeze.store(true, std::memory_order_seq_cst);
            break;
        }
        co_await sleepFor(1ms, ex);
    }
    // nothing is taken from here on
    isFreezing.store(true, std::memory_order_seq_cst);
    const auto frozen = co_await shared.freeze();
    for (const auto& entry : frozen.tables) { co_await stdx::starts_on(entry.table->sch, freezeTable(entry.table)); }

    auto timedOut = false;
    // Whoever waits for the password checkers isn't waited for (`onPasswordCheckers`): they have changed nothing yet,
    // and what they go on to finds the tables frozen. Waited for, a password that took as long as this wait too cost
    // the snapshot: the games of everyone, for a login of one.
    const auto isAnyOnItsWay = [this] {
        // In this order: one that comes back from the checkers in between still counts as on its way. The other way
        // round, one that came back and ended in between would hide another.
        const auto all = inFlight.load(std::memory_order_seq_cst);
        return all > passwordsInFlight.load(std::memory_order_seq_cst);
    };
    auto waitDrain = [&]() -> task<> {
        while (isAnyOnItsWay()) {
            if ((co_await stdx::get_stop_token()).stop_requested()) { co_return; }
            co_await sleepFor(1ms, ex);
        }
        co_await reconnects.on_empty();
        co_await deals.on_empty();
        co_await turnClocks.on_empty();
    };
    auto watchdog = [&]() -> task<> {
        auto timer = SteadyTimer{ex, freezeDrainTimeout};
        const auto [error] = co_await timer.async_wait();
        if (error or (co_await stdx::get_stop_token()).stop_requested()) { co_return; }
        timedOut = true;
        // The waits the drain is waiting for are asked to stop here: `on_empty` isn't cut short by the stop request
        // `when_any` makes when this one is done, so the drain would never be over, nor the stop of the server
        reconnects.request_stop();
        deals.request_stop();
        turnClocks.request_stop();
    };
    co_await ex::when_any(
        stdx::starts_on(StrandScheduler{ex}, waitDrain()), stdx::starts_on(StrandScheduler{ex}, watchdog()));
    if (timedOut) {
        // with what is known of the requests that haven't ended: whoever reads this looks for them
        PREF_E(
            "freeze drain timed out after {} ms, in flight: {}, {} login(s) and {} action(s) of administrators among "
            "them, {} waiting for the password checkers: no live-state snapshot is made",
            freezeDrainTimeout.count(),
            inFlight.load(std::memory_order_seq_cst),
            loginsInFlight.load(std::memory_order_seq_cst),
            adminInFlight.load(std::memory_order_seq_cst),
            passwordsInFlight.load(std::memory_order_seq_cst));
        co_return std::nullopt;
    }
    if (const auto waiting = passwordsInFlight.load(std::memory_order_seq_cst); waiting > 0) {
        PREF_W("{} request(s) still wait for the password checkers: the tables are saved without them", waiting);
    }

    const auto now = std::chrono::steady_clock::now();
    auto state = LiveState{};
    state.set_format(LiveStateFormat);
    state.set_server_build(buildId);
    state.set_saved_at(nowInSec());
    state.set_stop_event_id(stopEventId);
    state.set_last_table_id(frozen.lastTableId);
    state.set_last_game_id(frozen.lastGameId);
    for (const auto& entry : frozen.tables) {
        // whether the table is to be saved, and what is saved of it
        const auto [isWanted, saved] = co_await stdx::starts_on(
            entry.table->sch, [&entry, now]() -> task<std::pair<bool, std::optional<LiveTable>>> {
                const auto& table = *entry.table;
                if (not shouldSaveTable(table)) { co_return {false, std::nullopt}; }
                const auto botCount
                    = static_cast<std::uint32_t>(rng::count_if(table.players | rv::values, &Player::isBot));
                auto result = saveTable(table, botCount, now);
                if (not result) {
                    PREF_E(
                        "{}, the table is left out of the live-state snapshot: {}", PREF_V(table.id), result.error());
                    co_return {true, std::nullopt};
                }
                co_return {true, std::move(*result)};
            }());
        if (saved) {
            *state.add_tables() = *saved;
        } else if (isWanted) {
            ++snapshotSkipped;
        }
    }
    co_return state;
}

auto Server::restoreLiveState(const LiveState& state) -> task<RestoreResult>
{
    auto result = RestoreResult{};
    if (state.format() != LiveStateFormat) {
        PREF_W("restore: unsupported live-state format {}", state.format());
        result.dropped = static_cast<std::size_t>(state.tables_size());
        co_return result;
    }
    co_await shared.restoreCounters(state.last_table_id(), state.last_game_id());
    const auto now = std::chrono::steady_clock::now();
    const auto nowSec = nowInSec();
    for (const auto& live : state.tables()) {
        const auto restored = co_await shared.restoreTable(live);
        if (not restored) {
            ++result.dropped;
            continue;
        }
        const auto table = restored->table;
        const auto humans = restored->humans;
        co_await stdx::starts_on(table->sch, [this, table, &live, &humans, now, nowSec]() -> task<> {
            loadTable(*table, live, now);
            for (const auto& seat : humans) {
                auto it = table->players.find(seat.playerId);
                if (it == std::end(table->players)) { continue; }
                auto& player = it->second;
                player.name = seat.playerName;
                player.subscription = seat.subscription;
                player.avatarVersion = seat.avatarVersion;
                player.sessionId = seat.sessionId;
                player.joinAnnounced = true;
                player.awaitsReturn = true;
                player.conn.disconnectedAt = nowSec;
                auto ch = std::make_shared<Channel>(table->ex, 1);
                ch->close();
                player.conn.ch = std::move(ch);
            }
            if (table->stage != GameStage::UNKNOWN) {
                table->turnClock.isHeld = table->isPaused();
                table->turnClock.isHeldByReturn = table->hasAwaitingReturn();
                if (not table->betweenDeals
                    and not std::empty(table->turnClock.playerId)
                    and table->clockRules.isOn()
                    and table->kind != PartyKind::PRACTICE
                    and table->clockScope != nullptr) {
                    table->clockScope->spawn(
                        stdx::starts_on(table->sch, waitTurnClock(table, table->gameId, table->turnClock.serial))
                        | stdx::upon_error(Detached("waitTurnClock")));
                }
                if (table->betweenDeals and table->dealScope != nullptr) {
                    table->dealScope->spawn(
                        stdx::starts_on(table->sch, nextDealAfterWait(table, table->gameId))
                        | stdx::upon_error(Detached("restoreBetweenDeals")));
                }
            }
            for (const auto& seat : humans) {
                auto session = PlayerSession{
                    .id = seat.sessionId,
                    .playerId = seat.playerId,
                    .playerName = seat.playerName,
                    .subscription = seat.subscription,
                    .avatarVersion = seat.avatarVersion,
                    .tableId = table->id,
                    .login = {},
                };
                reconnects.spawn(
                    stdx::starts_on(
                        table->sch,
                        disconnected(table, std::move(session), /*penalize=*/false, /*isRestored=*/true)
                            | stdx::upon_error(Detached("disconnected"))));
            }
            co_return;
        }());
        ++result.tables;
        if (live.stage() != GameStage::UNKNOWN) { ++result.games; }
    }
    co_return result;
}

auto Server::shutdown() -> task<bool>
{
    // whether every table that is to go on after the next start is in the snapshot
    auto isWhole = true;
    auto snapshot = std::optional<LiveState>{};
    if (co_await shared.hasDatabase()) {
        snapshot = co_await freezeAndSnapshot(0);
        isWhole = snapshot and snapshotSkipped == 0;
    }
    // The connections go first: they work with the tables and the shared state, and the server is gone after this
    sessions.request_stop();
    co_await sessions.on_empty();
    // A connection can start a reconnect wait as it ends. Cancel these before closing the tables.
    reconnects.request_stop();
    co_await reconnects.on_empty();
    const auto closing = co_await shared.stop();
    // The waits between the deals end first, the tables are closed after they have: a deal doesn't start in a closed
    // one
    for (const auto& table : closing | rv::values) { co_await stdx::starts_on(table->sch, stopDealing(table)); }
    // and a deal that is on its way, blocked sending to a connection that is gone, is asked to stop
    deals.request_stop();
    co_await deals.on_empty();
    // the waits of the turns, which `stopDealing` has woken to find their tables closed
    turnClocks.request_stop();
    co_await turnClocks.on_empty();
    for (const auto& [_, table] : closing) { co_await stdx::starts_on(table->sch, closeTable(table)); }
    const auto stopEventId = co_await shared.recordEvent(makeEvent(event_kind::ServerStop));
    const auto tables = snapshot ? snapshot->tables_size() : 0;
    if (tables > 0) {
        snapshot->set_stop_event_id(stopEventId);
        co_await shared.saveLiveState(snapshot->SerializeAsString());
    }
    // The snapshot is saved when it is written, not before: the log of a stop says what the next start will find
    const auto isWritten = co_await shared.flush();
    if (tables > 0 and isWritten) {
        PREF_I("saved live-state snapshot: {} table(s), stop_event_id: {}", tables, stopEventId);
    } else if (tables > 0) {
        PREF_E("the live-state snapshot of {} table(s) is not saved: the data can't be written", tables);
    }
    if (not isWhole) { PREF_E("the stop didn't save every table that was to go on: see the errors above"); }
    if (const auto dropped = droppedMessages.load(std::memory_order_relaxed); dropped > 0) {
        PREF_I(
            "while it was stopping, the server didn't take {} message(s) of the players, {} login(s) among them",
            dropped,
            droppedLogins.load(std::memory_order_relaxed));
    }
    co_return isWhole and isWritten;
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
    const std::vector<PlayedCard>& trick,
    const std::string_view trump,
    const CardNameView talonCard,
    const std::optional<Player::Id>& dealerId) -> Player::Id
{ // clang-format off
    assert(std::size(trick) == NumberOfPlayers and "all players played cards");
    const auto& firstCard = trick.front();
    const auto hasDealerTalon = dealerId and not std::empty(talonCard);
    const auto initial = hasDealerTalon ? PlayedCard{.playerId = *dealerId, .name = std::string{talonCard}} : firstCard;
    const auto& leadSuit = cardSuit(not std::empty(talonCard) ? talonCard : CardNameView{firstCard.name});
    return rng::accumulate(trick, initial, [&](const PlayedCard& best, const PlayedCard& candidate) {
        return beats({candidate.name, best.name, leadSuit, trump}) ? candidate : best; // NOLINT(modernize-use-designated-initializers)
    }).playerId;
} // clang-format on

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
[[nodiscard]] auto calculateDealScore(
    const ScoreSheet& scoreSheet,
    const Declarer& declarer,
    const std::vector<Whister>& whisters,
    const std::optional<Player::Id>& dealerId) -> DealScore
{
    assert(std::size(whisters) == 2);

    const auto& w1 = whisters[0];
    const auto& w2 = whisters[1];

    assert(not std::empty(declarer.id) and not std::empty(w1.id) and not std::empty(w2.id));
    assert(declarer.id != w1.id and declarer.id != w2.id and w1.id != w2.id);
    assert(not dealerId or (*dealerId != declarer.id and *dealerId != w1.id and *dealerId != w2.id));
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
    if (dealerId) { currentPool.emplace(*dealerId, totalPool(*dealerId)); }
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
    if (dealerId) { result.emplace(*dealerId, DealScoreEntry{}); }

    const auto makeDeclarerScore = [&] {
        auto declarerScore = DealScoreEntry{};
        if (compareTricks(declarer.contractLevel)(declarer.tricksTaken, declarerReqTricks)) {
            auto opponentIds = std::vector<Player::Id>{w1.id, w2.id};
            if (dealerId) { opponentIds.push_back(*dealerId); }
            const auto distributed = distributePoolValue(currentPool, declarer.id, contractPrice, opponentIds);
            for (const auto& [playerId, pool] : distributed.pools) { result.at(playerId).pool = pool; }
            declarerScore.whists = distributed.whists;
            declarerScore.dump = distributed.dump;
        } else {
            declarerScore.dump = declarerFailedTricks * contractPrice;
        }
        return declarerScore;
    };

    const auto bothWhist = rng::all_of(whisters, equalTo(WhistingChoice::Whist), &Whister::choice);
    const auto combinedDeficit = deficit(twoWhistersReqTricks, whistersTakenTricks);

    const auto makeWhisterScore = [&](const Whister& w, const bool isSecondWhister) {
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
            if (combinedDeficit > 0) {
                const auto reqTricks
                    = bothWhist ? oneWhisterReqTricks(declarer.contractLevel, isSecondWhister) : twoWhistersReqTricks;
                whisterScore.dump
                    += std::min(deficit(reqTricks, effectiveTricksTaken), combinedDeficit) * contractPrice;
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

    const auto w1Score = makeWhisterScore(w1, false);
    result.at(w1.id).dump = w1Score.dump;
    result.at(w1.id).whists = w1Score.whists;

    const auto w2Score = makeWhisterScore(w2, true);
    result.at(w2.id).dump = w2Score.dump;
    result.at(w2.id).whists = w2Score.whists;

    if (dealerId
        and declarer.contractLevel != ContractLevel::Miser
        and declarer.contractLevel != ContractLevel::Ten
        and not declarer.isDownThreeTricks) {
        addWhists(result.at(*dealerId), declarer.id, declarerFailedTricks * contractPrice);
    }

    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");
    return result;
}

namespace {

// How a connection has logged in, with what client: kept with its session in the data (`logins`)
struct LoginKind {
    std::string kind; // password, token, sign-up
    std::string client; // web, native, unknown
    std::string clientVersion;
    std::string clientBuild; // empty when the client doesn't tell it
};

[[nodiscard]] auto clientVersionOf(const ClientInfo& client) -> std::string
{
    const auto& version = client.version();
    const auto isPrintable = rng::all_of(version, [](const char c) { return c >= ' ' and c <= '~'; });
    if (std::empty(version) or std::size(version) > MaxClientVersionLength or not isPrintable) { return "unknown"; }
    return std::string{version};
}

// the build as the client tells it, for the log
[[nodiscard]] auto clientBuildOf(const ClientInfo& client) -> std::string
{
    const auto& build = client.build();
    const auto isPrintable = rng::all_of(build, [](const char c) { return c >= ' ' and c <= '~'; });
    if (std::size(build) > MaxClientVersionLength or not isPrintable) { return "unknown"; }
    return std::string{build};
}

[[nodiscard]] auto clientKindName(const ClientKind kind) -> std::string
{
    if (kind == ClientKind::CLIENT_WEB) { return "web"; }
    if (kind == ClientKind::CLIENT_NATIVE) { return "native"; }
    return "unknown";
}

// The message is a login, a token or a sign-up that has logged the connection in
[[nodiscard]] auto loginKindOf(const Message& msg) -> LoginKind
{
    const auto make = [](std::string kind, const ClientInfo& client) {
        return LoginKind{
            .kind = std::move(kind),
            .client = clientKindName(client.kind()),
            .clientVersion = clientVersionOf(client),
            .clientBuild = clientBuildOf(client),
        };
    };
    const auto& method = msg.method();
    if (method == "LoginRequest") {
        if (const auto request = makeMethod<LoginRequest>(msg)) { return make("password", request->client()); }
    } else if (method == "AuthRequest") {
        if (const auto request = makeMethod<AuthRequest>(msg)) { return make("token", request->client()); }
    } else if (method == "SignUpRequest") {
        if (const auto request = makeMethod<SignUpRequest>(msg)) { return make("sign-up", request->client()); }
    }
    return {.kind = "unknown", .client = "unknown", .clientVersion = "unknown", .clientBuild = {}};
}

[[nodiscard]] auto isLoginMethod(const std::string_view method) -> bool
{ return method == "LoginRequest" or method == "AuthRequest" or method == "SignUpRequest"; }

// The message logs the player of the session out (a player who names another one doesn't log out)
[[nodiscard]] auto isOwnLogout(const Message& msg, const PlayerSession& session) -> bool
{
    if (msg.method() != "Logout" or session.id == 0) { return false; }
    const auto logout = makeMethod<Logout>(msg);
    return logout and logout->player_id() == session.playerId;
}

// The session of the player in the data is over: it lasted from its login until now
auto endLogin(Server& server, const PlayerSession& session) -> task<>
{
    const auto duration
        = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - session.login.started);
    co_await server.shared.endLogin(session.login.id, session.playerId, duration.count());
}

auto routeMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>;

} // namespace

// The session of the player in the data (`PlayerSession::login`) isn't the handlers' to keep: it goes on while the
// connection holds the session it has, also at another table, and the handlers that replace the session (a table
// change) don't carry it. It ends with the session (a logout of the player, a deletion of the account, a login that
// fails or that logs the connection in anew), and a new one starts with a login, a token or a sign-up that seats the
// connection.
auto dispatchMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, std::optional<Message> msg) -> task<>
{
    // Counted before the stop is looked at, which is set before the counters are looked at (as with the requests
    // of the admin API, `handleAdminRequest`): a login either sees the stop and isn't taken, or is seen by it and
    // runs to its end with the tables as they are
    const auto isLoginMessage = msg and isLoginMethod(msg->method());
    server.inFlight.fetch_add(1, std::memory_order_seq_cst);
    if (isLoginMessage) { server.loginsInFlight.fetch_add(1, std::memory_order_seq_cst); }
    auto inFlightGuard = ex::scope_guard{[&server, isLoginMessage]() noexcept {
        if (isLoginMessage) { server.loginsInFlight.fetch_sub(1, std::memory_order_seq_cst); }
        server.inFlight.fetch_sub(1, std::memory_order_seq_cst);
    }};
    if (not msg) { co_return; }
    // A login once the stop has begun, anything once the tables freeze
    if (server.isFreezing.load(std::memory_order_seq_cst)
        or (isLoginMessage and server.isStopping.load(std::memory_order_seq_cst))) {
        // Not taken and not answered: the connection goes with the server, and the client asks the next one, which
        // tells it where its game is. Counted for the log of the stop (not what a client sends by itself).
        if (msg->method() != "PingPong" and msg->method() != "Log") {
            server.droppedMessages.fetch_add(1, std::memory_order_relaxed);
        }
        if (isLoginMessage) { server.droppedLogins.fetch_add(1, std::memory_order_relaxed); }
        co_return;
    }
    const auto before = session;
    co_await routeMessage(server, ch, session, *msg);
    const auto isLogin = isLoginMethod(msg->method()) and session.id != 0;
    const auto isReload = msg->method() == "AuthRequest" and session.id == 0 and [&]
    {
        const auto auth = makeMethod<AuthRequest>(*msg);
        return auth and shouldReloadClient(server.buildId, auth->client());
    }
    ();
    if (isLoginMethod(msg->method()) and session.id == 0 and not isReload) { ++server.shared.counters.refusedLogins; }
    const auto isOver = session.id != before.id or isOwnLogout(*msg, before);
    if (not isLogin and not isOver) {
        session.login = before.login;
        co_return;
    }
    if (before.login.id != 0) { co_await endLogin(server, before); }
    session.login = {};
    if (not isLogin) { co_return; }
    auto [kind, client, clientVersion, clientBuild] = loginKindOf(*msg);
    // A client of another build that is seated all the same: one that can't load itself anew (it doesn't tell its
    // build then), one that has done so and got the client it had (the cache of the browser), or one that does so
    // now, logged in (a login with the password, a sign-up). What the server sends, it may not understand.
    if (not std::empty(server.buildId) and clientBuild != server.buildId) {
        PREF_I(
            "{}, seated with a client of another build: {}, client build: {}, server build: {}, login: {}",
            PREF_V(session.tableId),
            PREF_V(session.playerId),
            std::empty(clientBuild) ? "not told" : clientBuild,
            server.buildId,
            kind);
    }
    auto& counters = server.shared.counters;
    ++(kind == "password" ? counters.loginsPassword : kind == "token" ? counters.loginsToken : counters.signUps);
    const auto id = co_await server.shared.startLogin(
        session.playerId, std::move(kind), std::move(client), std::move(clientVersion));
    session.login = {.id = id, .started = std::chrono::steady_clock::now()};
    // what the administrators announce now, a player who comes is told too
    if (const auto announcement = co_await server.shared.activeAnnouncement()) {
        co_await sendToOne(ch, makeMessage(*announcement).SerializeAsString());
    }
}

auto connectionClosed(Server& server, PlayerSession session) -> task<>
{
    if (session.login.id != 0) { co_await endLogin(server, session); }
    co_await waitForReconnect(server, session);
}

auto kickAtTable(const TablePtr tablePtr, const Player::Id playerId, const SessionEnded notice) -> task<bool>
{
    auto& table = *tablePtr;
    if (table.isFrozen) { co_return false; }
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return false; }
    // the channel and the session of the seat now: the player goes, the channel stays to be closed
    const auto ch = it->second.conn.ch;
    const auto sessionId = it->second.sessionId;
    PREF_I("{}, kicked: {}, reason: {}", PREF_V(table.id), PREF_V(playerId), SessionEndReason_Name(notice.reason()));
    // without waiting: the channel of a player whose connection is gone may be full
    std::ignore = trySendToOne(ch, makeMessage(notice).SerializeAsString());
    co_await removePlayer(table, playerId, sessionId);
    std::ignore = trySendClose(ch, SessionEndedReason);
    co_return true;
}

auto updateAtTable(
    const TablePtr tablePtr,
    const Player::Id playerId,
    const std::optional<PlayerName> playerName,
    const std::optional<AvatarVersion> avatarVersion) -> task<>
{
    auto& table = *tablePtr;
    if (table.isFrozen) { co_return; }
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return; }
    if (playerName) { it->second.name = *playerName; }
    if (avatarVersion) { it->second.avatarVersion = *avatarVersion; }
    co_await sendPlayerUpdated(table, it->second);
}

auto renameAtTableAsAdmin(
    const TablePtr tablePtr, const Player::Id playerId, const PlayerName newName, const PlayerId actorId)
    -> task<ChangeNameError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, playerId, newName);
    if (table.isFrozen or not table.players.contains(playerId)) { co_return ChangeNameError::CHANGE_NAME_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) { co_return ChangeNameError::CHANGE_NAME_IN_GAME; }
    const auto error = co_await table.shared.renameUser(playerId, newName, actorId);
    // the player may have left meanwhile: the user has the new name all the same
    if (error != ChangeNameError::CHANGE_NAME_OK) { co_return error; }
    if (const auto it = table.players.find(playerId); it != std::end(table.players)) {
        it->second.name = newName;
        co_await sendPlayerUpdated(table, it->second);
    }
    co_return error;
}

auto announceAtTable(const TablePtr tablePtr, const Announcement announcement, const std::optional<Player::Id> to)
    -> task<std::int32_t>
{
    const auto& table = *tablePtr;
    if (table.isFrozen) { co_return 0; }
    const auto payload = makeMessage(announcement).SerializeAsString();
    auto delivered = std::int32_t{};
    for (const auto& [playerId, player] : table.players) {
        if (to and playerId != *to) { continue; }
        if (trySendToOne(player.conn.ch, payload)) { ++delivered; }
    }
    co_return delivered;
}

auto refreshStandingsAtTable(const TablePtr tablePtr) -> task<>
{
    const auto& table = *tablePtr;
    if (table.isClosed or table.isFrozen) { co_return; }
    co_await sendUserGames(table);
    co_await sendLadder(table);
}

auto describeTable(const TablePtr tablePtr) -> task<TableInfo>
{
    const auto& table = *tablePtr;
    auto result = TableInfo{};
    result.set_table_id(table.id);
    result.set_kind(table.kind);
    switch (table.phase()) {
    case TablePhase::Lobby: result.set_phase(TablePhaseInfo::PHASE_LOBBY); break;
    case TablePhase::Seated: result.set_phase(TablePhaseInfo::PHASE_SEATED); break;
    case TablePhase::Game: result.set_phase(TablePhaseInfo::PHASE_GAME); break;
    case TablePhase::Closed: result.set_phase(TablePhaseInfo::PHASE_CLOSED); break;
    }
    result.set_stage(table.stage);
    result.set_is_game_starting(table.isGameStarting);
    result.set_game_id(table.gameId);
    result.set_deal_id(table.dealId);
    result.set_game_started(table.gameStarted);
    result.set_game_duration(table.gameDuration);
    result.set_created(table.created);
    result.set_kind_since(table.kindSince);
    for (const auto& [playerId, player] : table.players) {
        auto& seat = *result.add_seats();
        seat.set_player_id(playerId);
        seat.set_player_name(player.name);
        seat.set_avatar_version(player.avatarVersion);
        seat.set_subscription(player.subscription);
        seat.set_connected(player.conn.disconnectedAt == 0);
        seat.set_seated_since(player.seatedSince);
        seat.set_disconnected_at(player.conn.disconnectedAt);
        if (const auto left = reconnectLeftSec(player)) {
            seat.set_reconnect_left_sec(static_cast<std::int32_t>(*left));
        }
        seat.set_ready_check(player.readyCheckState);
        seat.set_is_turn(table.stage != GameStage::UNKNOWN and table.whoseTurnPlayerId == playerId);
        if (const auto score = table.scoreSheet.find(playerId); score != std::end(table.scoreSheet)) {
            seat.set_pool(sum(score->second.pool));
            seat.set_dump(sum(score->second.dump));
            auto whists = std::int32_t{};
            for (const auto& [_, values] : score->second.whists) { whists += sum(values); }
            seat.set_whists(whists);
        }
    }
    co_return result;
}

namespace {

auto routeMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& message) -> task<>
{ // clang-format off
    const auto* const msg = &message;
    const auto method = msg->method();
    if (method == "LoginRequest") { session = co_await handleLoginRequest(server, *msg, ch); co_return; }
    if (method == "AuthRequest") { session = co_await handleAuthRequest(server, *msg, ch); co_return; }
    if (method == "SignUpRequest") { session = co_await handleSignUpRequest(server, *msg, ch); co_return; }
    if (session.id == 0) { co_return; }
    if (method == "PingPong") { co_await handlePingPong(*msg, ch); co_return; }
    if (method == "Log") { handleLog(session, *msg); co_return; }
    // Watching the game of a friend, and writing to its table
    if (method == "SpectateRequest") { co_await handleSpectateRequest(server, ch, session, *msg); co_return; }
    // What is between the tables: the friends, the parties and the matches
    if (method == "FriendsRequest") { co_await handleFriendsRequest(server, ch, session, *msg); co_return; }
    if (method == "FriendMessage") { co_await handleFriendMessage(server, ch, session, *msg); co_return; }
    if (method == "FriendTyping") { co_await handleFriendTyping(server, session, *msg); co_return; }
    if (method == "FriendReceipt") { co_await handleFriendReceipt(server, session, *msg); co_return; }
    if (method == "FriendReaction") { co_await handleFriendReaction(server, ch, session, *msg); co_return; }
    if (method == "SearchUsers") { co_await handleSearchUsers(server, ch, session, *msg); co_return; }
    if (method == "UserGamesRequest") { co_await handleUserGamesRequest(server, ch, session, *msg); co_return; }
    if (method == "LadderStandingsRequest") { co_await handleLadderStandingsRequest(server, ch, session, *msg); co_return; }
    if (method == "LadderVisibilityRequest") { co_await handleLadderVisibilityRequest(server, ch, session, *msg); co_return; }
    if (method == "SetLadderVisibility") { co_await handleSetLadderVisibility(server, ch, session, *msg); co_return; }
    if (method == "FriendRequest") { co_await handleFriendRequest(server, ch, session, *msg); co_return; }
    if (method == "FriendRequestReply") { co_await handleFriendRequestReply(server, session, *msg); co_return; }
    if (method == "CancelFriendRequest") { co_await handleCancelFriendRequest(server, session, *msg); co_return; }
    if (method == "RemoveFriend") { co_await handleRemoveFriend(server, session, *msg); co_return; }
    if (method == "PartyInvite") { co_await handlePartyInvite(server, ch, session, *msg); co_return; }
    if (method == "CancelPartyInvite") { co_await handleCancelPartyInvite(server, session, *msg); co_return; }
    if (method == "PartyInviteReply") { co_await handlePartyInviteReply(server, ch, session, *msg); co_return; }
    if (method == "FindMatch") { co_await handleFindMatch(server, ch, session, *msg); co_return; }
    if (method == "StartPractice") { co_await handleStartPractice(server, ch, session, *msg); co_return; }
    if (method == "AddBot") { co_await handleAddBot(server, ch, session, *msg); co_return; }
    if (method == "LeaveParty") { co_await handleLeaveParty(server, ch, session, *msg); co_return; }
    if (method == "DeleteAccount") { co_await handleDeleteAccount(server, ch, session, *msg); co_return; }
    // The profile of the player: their name, password and picture, and the pictures of the others
    if (method == "ChangeName") { co_await handleChangeName(server, ch, session, *msg); co_return; }
    if (method == "ChangePassword") { co_await handleChangePassword(server, ch, session, *msg); co_return; }
    if (method == "SetAvatar") { co_await handleSetAvatar(server, ch, session, *msg); co_return; }
    if (method == "AvatarRequest") { co_await handleAvatarRequest(server, ch, session, *msg); co_return; }
    // The message goes to the table of the connection and to no other one, on the strand of that table.
    // The table is held until the message is handled: it may be closed in the meantime.
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) {
        PREF_W(
            "{}, error: {} from a player whose table is closed, {}",
            PREF_V(session.tableId),
            method,
            PREF_V(session.playerId));
        co_return;
    }
    const auto sch = table->sch;
    const auto isLeaving = co_await stdx::starts_on(sch, handleTableMessage(std::move(table), session, *msg));
    if (isLeaving) { co_await changeTable(server, ch, session, ToSolo{}); }
} // clang-format on

} // namespace

auto acceptConnections(
    Server& server,
#ifdef PREF_SSL
    net::ssl::context ssl,
#endif // PREF_SSL
    Acceptor acceptor) -> task<>
{
    PREF_D();
    static constexpr auto RetryDelay = 100ms;
    static constexpr auto WarningInterval = 1s;
    auto failedAccepts = std::size_t{}; // since the last warning
    auto lastWarning = std::chrono::steady_clock::time_point{};
    // a failed accept doesn't stop the server: it may be out of file descriptors until some players leave
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        auto error = sys::error_code{};
        try {
            // A connection gets a strand: its stream is read and written at once, on any of the game threads
            auto socket = co_await acceptor.async_accept(makeStrand(server.ex));
#ifdef PREF_SSL
            auto ws = Stream{std::move(socket), ssl};
#else // PREF_SSL
            auto ws = Stream{std::move(socket)};
#endif // PREF_SSL
            const auto sch = StrandScheduler{ws.get_executor()};
            server.sessions.spawn(
                stdx::starts_on(sch, launchSession(server, std::move(ws)))
                | stdx::upon_error([](const std::exception_ptr& e) { PrintError("launchSession", e); }));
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
