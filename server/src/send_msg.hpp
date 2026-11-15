// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "game_data.hpp"
#include "proto/pref.pb.h"
#include "serialization.hpp"
#include "server.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <range/v3/all.hpp>

#include <cassert>
#include <coroutine>
#include <functional>
#include <iterator>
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

[[nodiscard]] inline auto playersIdents(const Table& table) -> PlayersIdents
{
    return players(table)
        | rv::transform([](const Player& player) { return PlayerIdent{player.id, player.name}; })
        | rng::to_vector;
}

// Everything below reaches the players of the given table only

inline auto sendToAll(const Table& table, std::string payload) -> task<>
{
    const auto channels = players(table) //
        | rv::transform([](const Player& player) { return player.conn.ch; })
        | rng::to_vector;
    co_await sendToMany(channels, std::move(payload));
}

inline auto forwardToOne(const Table& table, const Player::IdView playerId, const Message& msg) -> task<>
{ return sendToOne(table.player(playerId).conn.ch, msg.SerializeAsString()); }

inline auto forwardToAll(const Table& table, const Message& msg) -> task<>
{ return sendToAll(table, msg.SerializeAsString()); }

inline auto sendToAllExcept(const Table& table, std::string payload, const Player::IdView excludedId) -> task<>
{
    const auto channels = pref::players(table)
        | rv::filter(notEqualTo(excludedId), &Player::id)
        | rv::transform([](const Player& player) { return player.conn.ch; })
        | rng::to_vector;
    co_await sendToMany(channels, std::move(payload));
}

inline auto forwardToAllExcept(const Table& table, const Message& msg, const Player::IdView excludedId) -> task<>
{ return sendToAllExcept(table, msg.SerializeAsString(), excludedId); }

inline auto sendLoginResponse(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, std::string authToken) -> task<>
{
    co_await sendToOne(
        ch, makeLoginResponse(table.id, table.stage, playerId, std::move(authToken), playersIdents(table)));
}

// A player who isn't let in learns nothing about the tables
inline auto sendLoginError(const ChannelPtr& ch, std::string error) -> task<>
{ co_await sendToOne(ch, makeLoginError(std::move(error))); }

inline auto sendAuthResponse(const Table& table, const ChannelPtr& ch, const Player::NameView playerName) -> task<>
{ co_await sendToOne(ch, makeAuthResponse(table.id, table.stage, playerName, playersIdents(table))); }

inline auto sendAuthError(const ChannelPtr& ch, std::string error) -> task<>
{ co_await sendToOne(ch, makeAuthError(std::move(error))); }

inline auto sendPlayerJoined(const Table& table, const PlayerSession& session) -> task<>
{ return sendToAllExcept(table, makePlayerJoined(table.id, session.playerName, session.playerId), session.playerId); }

inline auto sendPlayerLeft(const Table& table, Player::Id playerId) -> task<>
{ return sendToAll(table, makePlayerLeft(table.id, std::move(playerId))); }

inline auto sendReadyCheckToOne(
    const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const ReadyCheckState state) -> task<>
{ co_await sendToOne(ch, makeReadyCheck(table.id, playerId, state)); }

inline auto sendForehand(const Table& table) -> task<>
{ return sendToAll(table, makeForehand(table.id, table.forehandId)); }

inline auto sendTableOrder(const Table& table) -> task<>
{
    if (std::size(table.tableOrder) != NumberOfPlayers) { co_return; }
    co_await sendToAll(table, makeTableOrder(table.id, table.tableOrder));
}

inline auto sendTableOrderToOne(const Table& table, const ChannelPtr& ch) -> task<>
{
    if (std::size(table.tableOrder) != NumberOfPlayers) { co_return; }
    co_await sendToOne(ch, makeTableOrder(table.id, table.tableOrder));
}

inline auto sendDealCardsExcept(const Table& table, const Player::IdView playerId, const Hand& hand) -> task<>
{ return sendToAllExcept(table, makeDealCards(table.id, playerId, hand | rng::to_vector), playerId); }

inline auto sendDealCardsFor(const Table& table, const ChannelPtr& ch, const Player::IdView playerId, const Hand& hand)
    -> task<>
{ co_await sendToOne(ch, makeDealCards(table.id, playerId, hand | rng::to_vector)); }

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

inline auto sendGameState(const Table& table, const ChannelPtr& ch) -> task<>
{
    const auto playersTakenTricks = players(table)
        | rv::transform([](const Player& player) { return std::pair{player.id, player.tricksTaken}; })
        | rng::to_vector;

    const auto cardsLeft = players(table)
        | rv::transform([](const Player& player) {
                               return std::pair{player.id, static_cast<int>(std::ssize(player.hand))};
                           })
        | rng::to_vector;
    co_await sendToOne(ch, makeGameState(table.id, table.lastTrick, playersTakenTricks, cardsLeft));
}

inline auto sendPlayedCards(const Table& table, const ChannelPtr& ch) -> task<>
{
    for (const auto& card : table.trick) { co_await sendToOne(ch, makePlayCard(table.id, card.playerId, card.name)); }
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
    const bool isGameOver) -> task<>
{ return sendToAll(table, makeDealFinished(table.scoreSheet, lastDealMmr, lastDealScoreSheet, isGameOver)); }

inline auto sendPingPong(const Message& msg, const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, msg.SerializeAsString()); }

inline auto sendUserGames(const Table& table, const Player& player) -> task<>
{ co_await sendToOne(player.conn.ch, makeMessage(table.store.currentSeasonGames(player.id)).SerializeAsString()); }

inline auto sendUserGames(const Table& table) -> task<>
{
    for (const auto& player : players(table)) { co_await sendUserGames(table, player); }
}

// The MMR of the current season and the awards of the finished ones, for the players at the table
[[nodiscard]] inline auto makeLadder(const Table& table) -> std::string
{
    const auto& data = table.store.data;
    const auto season = currentSeasonId(data);
    const auto& allAwards = table.store.finishedSeasonAwards();
    auto mmr = std::map<PlayerId, std::int32_t>{};
    auto awards = std::map<PlayerId, SeasonAwards>{};
    for (const auto& player : players(table)) {
        mmr.emplace(player.id, table.store.currentSeasonMmr(player.id));
        if (const auto it = allAwards.find(player.id); it != std::end(allAwards)) { awards.insert(*it); }
    }
    return makeLadder(mmr, awards, season);
}

inline auto sendLadderToOne(const Table& table, const ChannelPtr& ch) -> task<>
{ co_await sendToOne(ch, makeLadder(table)); }

inline auto sendLadder(const Table& table) -> task<>
{ co_await sendToAll(table, makeLadder(table)); }

} // namespace pref
