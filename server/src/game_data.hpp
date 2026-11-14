// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "auth.hpp"
#include "common/time.hpp"
#include "proto/pref.pb.h"

#include <common/common.hpp>
#include <common/logger.hpp>
#include <range/v3/all.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace pref {

[[nodiscard]] inline auto formatGame(const UserGame& game) -> std::string
{
    return fmt::format(
        "{{ ID: {}, DATE: {}, TIME: {}, MMR: {}, P/D/W: {}/{}/{}, DURATION: {}, TYPE: {} }}",
        game.id(),
        formatDate(game.timestamp()),
        formatTime(game.timestamp()),
        game.mmr(),
        game.pool(),
        game.dump(),
        game.whists(),
        formatDuration(game.duration()),
        GameType_Name(game.game_type()));
}

[[nodiscard]] inline auto formatUser(const User& user) -> std::string
{
    const auto games = user.games()
        | rv::transform([](const auto& game) { return fmt::format("      {}", formatGame(game)); })
        | rng::to_vector;
    return fmt::format(
        "  USER {{\n"
        "    NAME: {}\n"
        "    ID: {}\n"
        "    GAMES:\n"
        "{}\n"
        "  }}",
        user.player_name(),
        user.player_id(),
        fmt::join(games, "\n"));
}

[[nodiscard]] inline auto formatGameData(const GameData& data) -> std::string
{
    const auto users = data.users() | rv::transform(&formatUser) | rng::to_vector;
    return fmt::format(
        "\n"
        "{{\n"
        "{}\n"
        "}}",
        fmt::join(users, "\n"));
}

template<typename GameDataT>
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
[[nodiscard]] auto userByPlayerId(GameDataT&& data, const PlayerIdView playerId)
{
    if constexpr (std::is_const_v<std::remove_reference_t<GameDataT>>) {
        return pref::find(data.users(), playerId, &User::player_id);
    } else {
        return pref::find(*data.mutable_users(), playerId, &User::player_id);
    }
}

[[nodiscard]] inline auto userPlayerId(const GameData& data, const PlayerNameView playerName)
{ return pref::find_value(data.users(), playerName, &User::player_name, &User::player_id); }

[[nodiscard]] inline auto playerPasswordHash(const GameData& data, const PlayerNameView playerName)
{ return pref::find_value(data.users(), playerName, &User::player_name, &User::password); }

[[nodiscard]] inline auto verifyPlayerIdAndAuthToken(
    const GameData& data, const PlayerIdView playerId, const std::string_view authToken) -> bool
{
    PREF_DI(playerId);
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return rng::contains(user.auth_tokens(), authToken); })
        .value_or(false);
}

[[nodiscard]] inline auto verifyPlayerNameAndPassword(
    const GameData& data, const PlayerNameView playerName, const std::string_view password) -> bool
{
    PREF_DI(playerName);
    return playerPasswordHash(data, playerName)
        .transform([&](const std::string_view hash) { return verifyPassword(password, hash); })
        .value_or(false);
}

[[nodiscard]] inline auto areFriends(const GameData& data, const PlayerIdView playerId, const PlayerIdView friendId)
    -> bool
{
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return rng::contains(user.friends(), friendId); })
        .value_or(false);
}

[[nodiscard]] inline auto addFriends(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
{
    if (playerId == friendId) { return false; }
    const auto user = userByPlayerId(data, playerId);
    const auto friendUser = userByPlayerId(data, friendId);
    if (not user or not friendUser) { return false; }
    const auto addFriend = [](User& to, const PlayerIdView id) {
        if (not rng::contains(to.friends(), id)) { to.add_friends(std::string{id}); }
    };
    addFriend(user->get(), friendId);
    addFriend(friendUser->get(), playerId);
    return true;
}

inline auto eraseFriend(User& user, const PlayerIdView friendId) -> bool
{
    auto& friends = *user.mutable_friends();
    const auto it = rng::remove(friends, friendId);
    const auto erased = it != rng::end(friends);
    friends.erase(it, rng::end(friends));
    return erased;
}

inline auto removeFriends(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
{
    auto removed = false;
    userByPlayerId(data, playerId) | OnValue([&](User& user) { removed = eraseFriend(user, friendId) or removed; });
    userByPlayerId(data, friendId) | OnValue([&](User& user) { removed = eraseFriend(user, playerId) or removed; });
    return removed;
}

inline auto removeFromAllFriends(GameData& data, const PlayerIdView playerId) -> void
{
    for (auto& user : *data.mutable_users()) { eraseFriend(user, playerId); }
}

inline auto addOrUpdateUserGame(GameData& gameData, const PlayerIdView playerId, const UserGame& newGame) -> void
{
    auto& users = *gameData.mutable_users();
    const auto userIt = rng::find(users, playerId, &User::player_id);
    if (userIt == rng::end(users)) {
        PREF_W("error: {} not found", PREF_V(playerId));
        return;
    }
    auto& user = *userIt;
    auto& games = *user.mutable_games();
    const auto gameIt = rng::find(games, newGame.id(), &UserGame::id);
    if (gameIt != rng::end(games)) {
        gameIt->MergeFrom(newGame);
    } else {
        user.add_games()->CopyFrom(newGame);
    }
}

template<typename PlayerCardsRange>
inline auto addOrUpdateGameDeal(
    GameData& gameData,
    const std::int32_t gameId,
    const std::int32_t dealId,
    const PlayerCardsRange& playerCards,
    const std::vector<CardName>& talon,
    const std::vector<CardName>& discardedCards) -> void
{
    auto& games = *gameData.mutable_games();
    const auto gameIt = rng::find(games, gameId, &Game::id);
    auto* game = gameIt != rng::end(games) ? &(*gameIt) : gameData.add_games();
    game->set_id(gameId);
    auto& deals = *game->mutable_deals();
    const auto dealIt = rng::find(deals, dealId, &Deal::id);
    auto* deal = dealIt != rng::end(deals) ? &(*dealIt) : game->add_deals();
    deal->set_id(dealId);
    deal->clear_hands();
    deal->clear_talon();
    deal->clear_discarded_cards();
    for (const auto& [playerId, cards] : playerCards) {
        auto& series = (*deal->mutable_hands())[playerId];
        for (const auto& card : cards) { series.add_cards(card); }
    }
    for (const auto& card : talon) { deal->add_talon(card); }
    for (const auto& card : discardedCards) { deal->add_discarded_cards(card); }
}

template<
    typename PlayerChoicesRange,
    typename PlayerTricksRange,
    typename PlayerScoresRange,
    typename TrickHistoryRange>
inline auto addOrUpdateGameDealResult(
    GameData& gameData,
    const std::int32_t gameId,
    const std::int32_t dealId,
    const std::string_view declarerId,
    const std::string_view contract,
    const PlayerChoicesRange& playerChoices,
    const PlayerTricksRange& playerTricks,
    const PlayerScoresRange& playerScores,
    const TrickHistoryRange& trickHistory) -> void
{
    auto& games = *gameData.mutable_games();
    const auto gameIt = rng::find(games, gameId, &Game::id);
    auto* game = gameIt != rng::end(games) ? &(*gameIt) : gameData.add_games();
    game->set_id(gameId);
    auto& deals = *game->mutable_deals();
    const auto dealIt = rng::find(deals, dealId, &Deal::id);
    auto* deal = dealIt != rng::end(deals) ? &(*dealIt) : game->add_deals();
    deal->set_id(dealId);
    deal->set_declarer_id(std::string{declarerId});
    deal->set_contract(std::string{contract});
    deal->clear_decisions();
    deal->clear_tricks();
    deal->clear_scores();
    deal->clear_trick_history();
    for (const auto& [playerId, choice] : playerChoices) { (*deal->mutable_decisions())[playerId] = choice; }
    for (const auto& [playerId, tricks] : playerTricks) { (*deal->mutable_tricks())[playerId] = tricks; }
    for (const auto& [playerId, score] : playerScores) {
        auto& dst = (*deal->mutable_scores())[playerId];
        dst.set_pool(score.pool());
        dst.set_dump(score.dump());
        dst.set_whists(score.whists());
        dst.set_mmr(score.mmr());
    }
    for (const auto& trick : trickHistory) {
        auto* dstTrick = deal->add_trick_history();
        dstTrick->set_winner_player_id(trick.winnerPlayerId);
        for (const auto& play : trick.plays) {
            auto* dstPlay = dstTrick->add_plays();
            dstPlay->set_player_id(play.playerId);
            dstPlay->set_card(play.card);
        }
    }
}

// TODO: support token expiration
inline auto addAuthToken(GameData& data, const PlayerIdView playerId, std::string serverAuthToken) -> void
{
    userByPlayerId(data, playerId) | OnValue([&](User& user) {
        user.add_auth_tokens(std::move(serverAuthToken));
        const auto totalTokens = std::size(user.auth_tokens());
        PREF_DI(playerId, totalTokens);
    });
}

inline auto revokeAuthToken(GameData& data, const PlayerIdView playerId, const std::string_view serverAuthToken) -> void
{
    PREF_DI(playerId);
    userByPlayerId(data, playerId) | OnValue([&](User& user) {
        auto& tokens = *user.mutable_auth_tokens();
        const auto tokensCount = std::size(tokens);
        tokens.erase(rng::remove(tokens, serverAuthToken), rng::end(tokens));
        const auto tokensLeft = std::size(tokens);
        const auto tokensRemoved = tokensCount - tokensLeft;
        PREF_DI(playerId, tokensRemoved, tokensLeft);
    });
}

[[nodiscard]] inline auto makeUserGames(const GameData& data, const PlayerId& playerId) -> std::string
{ // clang-format off
    return makeMessage(userByPlayerId(data, playerId).transform([&](const User& user) {
        auto result = UserGames{};
        for (const auto& game : user.games()) { *result.add_games() = game; }
        return result;
    }).value_or(UserGames{})).SerializeAsString();
} // clang-format on

[[nodiscard]] inline auto makeUserGame(
    const std::int32_t gameId,
    const std::int32_t duration,
    const std::int32_t pool,
    const std::int32_t dump,
    const std::int32_t whists,
    const std::int32_t mmr) -> UserGame
{
    PREF_DI(gameId, duration, pool, dump, whists, mmr);
    auto result = UserGame{};
    result.set_id(gameId);
    result.set_duration(duration);
    result.set_pool(pool);
    result.set_dump(dump);
    result.set_whists(whists);
    result.set_mmr(mmr);
    return result;
}

[[nodiscard]] inline auto makeUserGame(const std::int32_t gameId, const GameType gameType, const std::int64_t timestamp)
    -> UserGame
{
    auto result = UserGame{};
    result.set_id(gameId);
    result.set_game_type(gameType);
    result.set_timestamp(timestamp);
    return result;
}

inline auto storeGameData(const fs::path& path, const GameData& gameData) -> void
{
    auto out = std::ofstream{path, std::ios::binary};
    if (not out) {
        PREF_W("error: {}, {}", std::strerror(errno), PREF_V(path));
        return;
    }
    if (not gameData.SerializeToOstream(&out)) {
        PREF_W("error: failed to serialize GameData, {}", PREF_V(path));
        return;
    }
}

[[nodiscard]] inline auto loadGameData(const fs::path& path) -> GameData
{
    PREF_DI(path);
    auto in = std::ifstream{path, std::ios::binary};
    if (not in) {
        PREF_W("error: {}, {}", std::strerror(errno), PREF_V(path));
        return {};
    }
    auto result = GameData{};
    if (not result.ParseFromIstream(&in)) {
        PREF_W("error: failed to parse GameData, {}", PREF_V(path));
        return {};
    }
    return result;
}

[[nodiscard]] inline auto lastGameId(const GameData& gameData) -> std::int32_t
{
    auto result = std::int32_t{};
    for (const auto& user : gameData.users()) {
        for (const auto& game : user.games()) { result = std::max(result, game.id()); }
    }
    for (const auto& game : gameData.games()) { result = std::max(result, game.id()); }
    return result;
}

} // namespace pref
