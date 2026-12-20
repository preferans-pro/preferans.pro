// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "serialization.hpp"
#include "server.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <range/v3/all.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace pref {

using PlayerTurnData = std::tuple<Player::Id, GameStage, std::string, bool, int, CardsNames>;

[[nodiscard]] inline auto players(const Table& table) -> decltype(auto)
{ return table.players | rv::values; }

[[nodiscard]] inline auto findDeclarerId(const Table& table)
{
    const auto players = pref::players(table);
    return pref::find_if(
        players,
        [](const std::string_view bid) { return not std::empty(bid) and bid != PREF_PASS; },
        &Player::bid,
        &Player::id);
}

[[nodiscard]] inline auto getDeclarer(const Table& table) -> Player&
{
    const auto declarerId = findDeclarerId(table);
    assert(declarerId and table.players.contains(*declarerId) and "declarer exists");
    return table.players.at(*declarerId);
}

[[nodiscard]] inline auto reconnectLeftSec(const Player& player) -> std::optional<std::uint32_t>
{
    if (player.conn.disconnectedAt == 0 or not player.conn.reconnectTimer) { return {}; }
    const auto left
        = std::chrono::ceil<std::chrono::seconds>(
              player.conn.reconnectLeft ? *player.conn.reconnectLeft
                                        : player.conn.reconnectTimer->expiry() - std::chrono::steady_clock::now())
              .count();
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(left, 0, std::numeric_limits<std::uint32_t>::max()));
}

// `viewerId` is the player the list is for: their connection is the one it is sent to, so they never are
// disconnected in it (it may be that the table doesn't know yet that they are back)
[[nodiscard]] inline auto playersIdents(const Table& table, const Player::IdView viewerId = {}) -> PlayersIdents
{
    return players(table)
        | rv::transform([&](const Player& player) {
               return PlayerIdent{
                   player.id,
                   player.name,
                   player.subscription,
                   player.avatarVersion,
                   player.conn.disconnectedAt != 0 and player.id != viewerId,
                   player.id != viewerId ? reconnectLeftSec(player) : std::nullopt,
                   player.isBot};
           })
        | rng::to_vector;
}

// Everything below reaches the players of the given table only

// A practice table doesn't wait for its player's connection (its bots play on at once), so its messages are sent
// without waiting. One that doesn't fit leaves the client with a gap in a game it replays in order: then nothing more
// is sent, and the connection is closed as soon as there is room for that. The client reconnects and is sent the whole
// state again (`reconnectPlayer`).
inline auto sendToPracticePlayer(const Table& table, const Player& player, std::string payload) -> void
{
    const auto& ch = player.conn.ch;
    if (not ch or player.conn.outOfSync) { return; }
    if (trySendToOne(ch, std::move(payload)) or not ch->is_open()) { return; }
    player.conn.outOfSync = true;
    PREF_W("{}, playerId: {}, error: the channel is full, the connection is closed", PREF_V(table.id), player.id);
    if (table.dealScope != nullptr) {
        table.dealScope->spawn(
            stdx::starts_on(table.sch, sendClose(ch, OutOfSyncReason))
            | stdx::upon_error(Detached("sendToPracticePlayer")));
    }
}

inline auto sendToAll(const Table& table, std::string payload) -> task<>
{
    if (table.kind == PartyKind::PRACTICE) {
        for (const auto& player : players(table)) { sendToPracticePlayer(table, player, payload); }
        co_return;
    }
    const auto channels = players(table) //
        | rv::filter([](const Player& player) { return not player.isBot; })
        | rv::transform([](const Player& player) { return player.conn.ch; })
        | rng::to_vector;
    co_await sendToMany(channels, std::move(payload));
}

inline auto forwardToOne(const Table& table, const Player::IdView playerId, const Message& msg) -> task<>
{
    const auto ch = table.player(playerId).conn.ch;
    if (ch) { co_await sendToOne(ch, msg.SerializeAsString()); }
}

inline auto forwardToAll(const Table& table, const Message& msg) -> task<>
{ return sendToAll(table, msg.SerializeAsString()); }

inline auto sendToAllExcept(const Table& table, std::string payload, const Player::IdView excludedId) -> task<>
{
    if (table.kind == PartyKind::PRACTICE) {
        for (const auto& player : players(table)) {
            if (player.id != excludedId) { sendToPracticePlayer(table, player, payload); }
        }
        co_return;
    }
    const auto channels = pref::players(table)
        | rv::filter(notEqualTo(excludedId), &Player::id)
        | rv::filter([](const Player& player) { return not player.isBot; })
        | rv::transform([](const Player& player) { return player.conn.ch; })
        | rng::to_vector;
    co_await sendToMany(channels, std::move(payload));
}

inline auto forwardToAllExcept(const Table& table, const Message& msg, const Player::IdView excludedId) -> task<>
{ return sendToAllExcept(table, msg.SerializeAsString(), excludedId); }

inline auto sendLoginResponse(
    const Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    std::string authToken,
    const std::string_view serverBuild = {}) -> task<>
{
    co_await sendToOne(
        ch,
        makeLoginResponse(
            table.id,
            table.stage,
            table.kind,
            playerId,
            std::move(authToken),
            playersIdents(table, playerId),
            serverBuild));
}

// A player who isn't let in learns nothing about the tables
inline auto sendLoginError(const ChannelPtr& ch, std::string error) -> task<>
{ co_await sendToOne(ch, makeLoginError(std::move(error))); }

inline auto sendSignUpError(const ChannelPtr& ch, const SignUpError error) -> task<>
{ co_await sendToOne(ch, makeSignUpResponse(error)); }

inline auto sendAuthResponse(
    const Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    const Player::NameView playerName,
    const std::string_view serverBuild = {}) -> task<>
{
    co_await sendToOne(
        ch,
        makeAuthResponse(table.id, table.stage, table.kind, playerName, playersIdents(table, playerId), serverBuild));
}

// To a player who has come from another table
inline auto sendPartyStateToOne(const Table& table, const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, makePartyState(table.id, table.kind, playersIdents(table), table.isDecisionOddsActive())); }

// The table has become something else
inline auto sendPartyState(const Table& table) -> task<>
{ return sendToAll(table, makePartyState(table.id, table.kind, playersIdents(table), table.isDecisionOddsActive())); }

// A seat is free in another match: the players who wait in this one are told to look again
inline auto sendFindMatchRetry(const Table& table) -> task<>
{ return sendToAll(table, makeMessage(FindMatch{}).SerializeAsString()); }

// The game of the match is over: its players are told to leave it, and their clients do, each one to be solo again
inline auto sendLeaveMatch(const Table& table) -> task<>
{ return sendToAll(table, makeMessage(LeaveParty{}).SerializeAsString()); }

inline auto sendLeaveMatchToOne(const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, makeMessage(LeaveParty{}).SerializeAsString()); }

inline auto sendAuthError(const ChannelPtr& ch, std::string error) -> task<>
{ co_await sendToOne(ch, makeAuthError(std::move(error))); }

inline auto sendPlayerJoined(const Table& table, const PlayerSession& session) -> task<>
{
    return sendToAllExcept(
        table,
        makePlayerJoined(table.id, session.playerName, session.playerId, session.subscription, session.avatarVersion),
        session.playerId);
}

// The player has a new name or a new picture: everyone at the table is told, the player too
inline auto sendPlayerUpdated(const Table& table, const Player& player) -> task<>
{ return sendToAll(table, makePlayerUpdated(table.id, player.id, player.name, player.avatarVersion)); }

// `penalty`: what the player loses for abandoning the game, and what each of the others gets of it, which they are told
inline auto sendPlayerLeft(const Table& table, Player::Id playerId, const MmrPenalty penalty = {}) -> task<>
{ return sendToAll(table, makePlayerLeft(table.id, std::move(playerId), penalty.penalty, penalty.bonus)); }

// The connection of the player is gone, or they are back: the other players at the table are told, without waiting.
// Nothing is suspended, so the state of the table can't change between what it was told and the caller's next step
// and a full channel, of a player whose connection is gone too, doesn't
// hold the table: it loses the message.
inline auto notifyConnectionChanged(const Table& table, const Player::IdView playerId, const bool disconnected) -> void
{
    const auto payload = makePlayerConnectionChanged(
        table.id, playerId, disconnected, disconnected ? reconnectLeftSec(table.player(playerId)) : std::nullopt);
    for (const auto& player : players(table)) {
        if (player.id != playerId) { std::ignore = trySendToOne(player.conn.ch, payload); }
    }
}

// A pause or a resume has held or given back the waits for the players who are gone: the others are told what is left
// of each, after the state of the pause
inline auto notifyReconnectTimes(const Table& table) -> void
{
    for (const auto& player : players(table)) {
        if (player.conn.disconnectedAt != 0) { notifyConnectionChanged(table, player.id, true); }
    }
}

inline auto sendReadyCheckToOne(
    const Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    const ReadyCheckState state,
    const std::uint64_t roundId = 0) -> task<>
{ co_await sendToOne(ch, makeReadyCheck(table.id, playerId, state, roundId)); }

// The server asks everyone at the table whether they are ready: nobody has asked, so nobody is ready yet
inline auto sendReadyCheckOfServer(const Table& table) -> task<>
{ return sendToAll(table, makeReadyCheck(table.id, {}, ReadyCheckState::REQUESTED)); }

inline auto sendForehand(const Table& table) -> task<>
{ return sendToAll(table, makeForehand(table.id, table.forehandId)); }

inline auto sendTableOrder(const Table& table) -> task<>
{
    if (std::size(table.tableOrder) < MinPlayers or std::size(table.tableOrder) > MaxPlayers) { co_return; }
    co_await sendToAll(table, makeTableOrder(table.id, table.tableOrder));
}

inline auto sendTableOrderToOne(const Table& table, const ChannelPtr& ch) -> task<>
{
    if (std::size(table.tableOrder) < MinPlayers or std::size(table.tableOrder) > MaxPlayers) { co_return; }
    co_await sendToOne(ch, makeTableOrder(table.id, table.tableOrder));
}

inline auto sendDealCardsExcept(const Table& table, const Player::IdView playerId, const Hand& hand) -> task<>
{ return sendToAllExcept(table, makeDealCards(table.id, playerId, hand | rng::to_vector), playerId); }

inline auto sendDealCardsFor(
    const Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    const Hand& hand,
    const bool reconnectSnapshot = false) -> task<>
{ co_await sendToOne(ch, makeDealCards(table.id, playerId, hand | rng::to_vector, reconnectSnapshot)); }

inline auto sendPlayerTurn(const Table& table, const PlayerTurnData& playerTurn) -> task<>
{
    const auto& [playerId, stage, minBid, canHalfWhist, passRound, talon] = playerTurn;
    return sendToAll(table, makePlayerTurn(table.id, playerId, stage, minBid, canHalfWhist, passRound, talon));
}

inline auto sendBiddingToOne(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const std::string_view bid) -> task<>
{ return sendToOne(ch, makeBidding(table.id, playerId, bid)); }

inline auto sendBidding(const Table& table, const Player::IdView playerId, const std::string_view bid) -> task<>
{ return sendToAllExcept(table, makeBidding(table.id, playerId, bid), playerId); }

inline auto sendWhistingToOne(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const std::string_view choice) -> task<>
{ return sendToOne(ch, makeWhisting(table.id, playerId, choice)); }

inline auto sendHowToPlayToOne(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const std::string_view choice) -> task<>
{ return sendToOne(ch, makeHowToPlay(table.id, playerId, choice)); }

inline auto sendWhisting(const Table& table, const Player::IdView playerId, const std::string_view choice) -> task<>
{ return sendToAll(table, makeWhisting(table.id, playerId, choice)); }

inline auto sendHowToPlay(const Table& table, const Player::IdView playerId, const std::string_view choice) -> task<>
{ return sendToAll(table, makeHowToPlay(table.id, playerId, choice)); }

inline auto sendOpenWhistPlayToOne(
    const Table& table,
    const ChannelPtr& ch,
    const Player::IdView activeWhisterId,
    const Player::IdView passiveWhisterId) -> task<>
{ return sendToOne(ch, makeOpenWhistPlay(table.id, activeWhisterId, passiveWhisterId)); }

inline auto sendOpenWhistPlay(
    const Table& table, const Player::IdView activeWhisterId, const Player::IdView passiveWhisterId) -> task<>
{ return sendToAll(table, makeOpenWhistPlay(table.id, activeWhisterId, passiveWhisterId)); }

inline auto sendOpenTalonToOne(const Table& table, const ChannelPtr& ch) -> task<>
{ return sendToOne(ch, makeOpenTalon(table.id, table.talon.current)); }

inline auto sendOpenTalon(Table& table) -> task<>
{
    assert(table.talon.open < std::size(table.talon.cards));
    table.talon.current = table.talon.cards[table.talon.open];
    return sendToAll(table, makeOpenTalon(table.id, table.talon.current));
}

[[nodiscard]] inline auto makeMiserCards(const Table& table) -> std::string
{
    const auto& declarer = getDeclarer(table);
    const auto& discardedCards = table.talon.discardedCards;
    auto played = declarer.playedCards
        | rv::remove_if([&](const CardNameView card) { return rng::contains(discardedCards, card); })
        | rng::to_vector;
    auto remaining = rv::concat(declarer.hand, std::empty(discardedCards) ? table.talon.cards : discardedCards)
        | rv::remove_if([&](const CardNameView card) { return rng::contains(played, card); })
        | rng::to_vector;
    return makeMiserCards(table.id, std::move(remaining), std::move(played));
}

inline auto sendMiserCardsToOne(const Table& table, const ChannelPtr& ch) -> task<>
{ return sendToOne(ch, makeMiserCards(table)); }

inline auto sendMiserCards(const Table& table) -> task<>
{ return sendToAll(table, makeMiserCards(table)); }

// How long until the opponents of the one who paused may resume, in milliseconds, rounded up: nothing once the lockout
// is over and while the game runs
[[nodiscard]] inline auto lockoutLeftMs(const Table& table) -> std::uint32_t
{
    if (not table.isPaused()) { return 0; }
    const auto left
        = std::chrono::ceil<std::chrono::milliseconds>(table.pause.opponentsMayResumeAt - table.pauseRules.now())
              .count();
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(left, 0, std::numeric_limits<std::uint32_t>::max()));
}

// How long until the player may resume the pause, in milliseconds: nothing for the one who paused, the lockout for the
// others
[[nodiscard]] inline auto resumeAfterMs(const Table& table, const Player::IdView playerId) -> std::uint32_t
{ return table.isPaused() and table.pause.by == playerId ? 0 : lockoutLeftMs(table); }

// How long the game has run, without its pauses, in milliseconds
[[nodiscard]] inline auto gameTimeMs(const Table& table) -> std::uint64_t
{
    const auto played = std::chrono::floor<std::chrono::milliseconds>(table.pause.playedBy(table.pauseRules.now()));
    return static_cast<std::uint64_t>(std::max<std::int64_t>(played.count(), 0));
}

[[nodiscard]] inline auto pausesLeft(const Table& table, const Player::IdView playerId) -> std::uint32_t
{
    if (table.hasUnlimitedPauses()) { return table.pauseRules.pausesPerGame; }
    const auto it = table.pause.used.find(playerId);
    const auto used = it != std::end(table.pause.used) ? it->second : 0u;
    return table.pauseRules.pausesPerGame > used ? table.pauseRules.pausesPerGame - used : 0u;
}

// The state of the pause as the player sees it. `blockedMethod` is the method of a message refused because of the
// pause.
[[nodiscard]] inline auto makeGamePauseStateFor(
    const Table& table, const Player::IdView playerId, const std::string_view blockedMethod = {}) -> std::string
{
    return makeGamePauseState(
        table.id,
        table.pause.id,
        table.isPaused() ? table.pause.by : Player::IdView{},
        pausesLeft(table, playerId),
        resumeAfterMs(table, playerId),
        lockoutLeftMs(table),
        gameTimeMs(table),
        blockedMethod);
}

// Everyone at the table is told the state of the pause, each one their own, without waiting: nothing is suspended, so
// the messages go out in the order of the changes (a pause and its resume can't swap) and a full channel, of a player
// whose connection is gone, doesn't hold the table: it loses the message.
inline auto notifyGamePause(const Table& table) -> void
{
    for (const auto& player : players(table)) {
        std::ignore = trySendToOne(player.conn.ch, makeGamePauseStateFor(table, player.id));
    }
}

// The same to one player, on `ch`, with the method that was refused, if any
inline auto notifyGamePauseToOne(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const std::string_view blockedMethod = {})
    -> void
{ std::ignore = trySendToOne(ch, makeGamePauseStateFor(table, playerId, blockedMethod)); }

[[nodiscard]] inline auto toClockMs(const std::chrono::milliseconds value) -> std::uint32_t
{
    return static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(value.count(), 0, std::numeric_limits<std::uint32_t>::max()));
}

// The time control of the game as it is now, the same for everyone
[[nodiscard]] inline auto makeTurnClock(const Table& table) -> std::string
{
    const auto& clock = table.turnClock;
    const auto [turnLeft, bonusLeft] = clock.leftAt(std::chrono::steady_clock::now());
    auto result = TurnClock{};
    result.set_player_id(clock.playerId);
    result.set_turn_left_ms(std::empty(clock.playerId) ? 0 : toClockMs(turnLeft));
    for (const auto& [id, bonus] : clock.bonusLeft) {
        (*result.mutable_bonus_left_ms())[id] = toClockMs(id == clock.playerId ? bonusLeft : bonus);
    }
    result.set_turn_ms(toClockMs(table.clockRules.turn));
    result.set_bonus_ms(toClockMs(table.clockRules.bonus));
    result.set_running(clock.isRunning());
    PREF_T(
        "{}, clock: {}, turn left: {} ms, bonus left: {} ms{}",
        PREF_V(table.id),
        clock.playerId,
        result.turn_left_ms(),
        toClockMs(bonusLeft),
        clock.isRunning() ? "" : " (stopped)");
    return makeMessage(result).SerializeAsString();
}

// Everyone at the table is told the clock, without waiting, as for the pause (`notifyGamePause`). Nothing in a game
// without time control.
inline auto notifyTurnClock(const Table& table) -> void
{
    if (not table.clockRules.isOn() or table.kind == PartyKind::PRACTICE) { return; }
    const auto message = makeTurnClock(table);
    for (const auto& player : players(table)) { std::ignore = trySendToOne(player.conn.ch, message); }
}

inline auto notifyTurnClockToOne(const Table& table, const ChannelPtr& ch) -> void
{
    if (table.clockRules.isOn() and table.kind != PartyKind::PRACTICE) {
        std::ignore = trySendToOne(ch, makeTurnClock(table));
    }
}

[[nodiscard]] inline auto makeLostOnTime(const TableId tableId, const Player::IdView playerId, const MmrPenalty penalty)
    -> std::string
{
    PREF_DD(tableId, playerId, penalty.penalty, penalty.bonus);
    auto result = LostOnTime{};
    result.set_player_id(playerId);
    result.set_mmr_penalty(penalty.penalty);
    result.set_mmr_bonus(penalty.bonus);
    return makeMessage(result).SerializeAsString();
}

// `offerMemory` is for the player who reconnects: they may not know that they have proposed on this turn already, or
// that their hand is shown
[[nodiscard]] inline auto makeGameState(const Table& table, const std::optional<OfferMemory> offerMemory = std::nullopt)
    -> std::string
{
    const auto playersTakenTricks = players(table)
        | rv::transform([](const Player& player) { return std::pair{player.id, player.tricksTaken}; })
        | rng::to_vector;

    const auto cardsLeft = players(table)
        | rv::transform([](const Player& player) {
                               return std::pair{player.id, static_cast<int>(std::ssize(player.hand))};
                           })
        | rng::to_vector;
    return makeGameState(
        table.id,
        table.lastTrick,
        playersTakenTricks,
        cardsLeft,
        table.declarerOffersBlocked,
        table.defenderOffersBlocked,
        table.isDecisionOddsActive(),
        offerMemory);
}

inline auto sendGameState(const Table& table, const ChannelPtr& ch, const std::optional<OfferMemory> offerMemory = {})
    -> task<>
{ co_await sendToOne(ch, makeGameState(table, offerMemory)); }

inline auto sendPlayedCards(const Table& table, const ChannelPtr& ch) -> task<>
{
    const auto trick = table.trick;
    for (const auto& card : trick) { co_await sendToOne(ch, makePlayCard(table.id, card.playerId, card.name)); }
}

inline auto sendTrickFinished(const Table& table) -> task<>
{
    const auto playersTakenTricks = players(table)
        | rv::transform([](const Player& player) { return std::pair{player.id, player.tricksTaken}; })
        | rng::to_vector;
    return sendToAll(table, makeTrickFinished(table.id, playersTakenTricks));
}

inline auto sendDealFinished(
    const Table& table,
    const std::map<PlayerId, std::int32_t>& lastDealMmr,
    const ScoreSheet& lastDealScoreSheet,
    const bool isGameOver,
    const PlayerIdView downThreePlayerId = {}) -> task<>
{
    return sendToAll(
        table, makeDealFinished(table.scoreSheet, lastDealMmr, lastDealScoreSheet, isGameOver, downThreePlayerId));
}

inline auto sendPingPong(const Message& msg, const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, msg.SerializeAsString()); }

// Takes copies: the player may leave while the shared state is asked
inline auto sendUserGames(const Table& table, const Player::Id playerId, const ChannelPtr ch) -> task<>
{
    const auto games = co_await table.shared.currentSeasonGames(playerId);
    co_await sendToOne(ch, makeMessage(games).SerializeAsString());
}

inline auto sendUserGames(const Table& table) -> task<>
{
    const auto receivers = players(table)
        | rv::filter([](const Player& player) { return not player.isBot; })
        | rv::transform([](const Player& player) { return std::pair{player.id, player.conn.ch}; })
        | rng::to_vector;
    for (const auto& [playerId, ch] : receivers) { co_await sendUserGames(table, playerId, ch); }
}

// The MMR of the current season and the awards of the finished ones, for the players at the table
[[nodiscard]] inline auto makeLadder(const Table& table) -> task<std::string>
{
    const auto ladder = co_await table.shared.ladder(table.players | rv::keys | rng::to_vector);
    co_return makeLadder(ladder.mmr, ladder.awards, ladder.season);
}

inline auto sendLadderToOne(const Table& table, const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, co_await makeLadder(table)); }

inline auto sendLadder(const Table& table) -> task<>
{ co_await sendToAll(table, co_await makeLadder(table)); }

} // namespace pref
