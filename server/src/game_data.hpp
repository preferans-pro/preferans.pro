// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "auth.hpp"
#include "common/time.hpp"
#include "proto/pref.pb.h"

#include <common/common.hpp>
#include <common/logger.hpp>
#include <fcntl.h>
#include <range/v3/all.hpp>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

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

struct GameStore;

// The users are looked up in the data itself (pref-cli, tests: a scan) or in the store (the server: an index)
template<typename T>
concept Users = std::same_as<std::remove_const_t<T>, GameData> or std::same_as<std::remove_const_t<T>, GameStore>;

// A scan: the first user with the ID
[[nodiscard]] inline auto userByPlayerId(const GameData& data, const PlayerIdView playerId)
{ return pref::find(data.users(), playerId, &User::player_id); }

[[nodiscard]] inline auto userByPlayerId(GameData& data, const PlayerIdView playerId)
{ return pref::find(*data.mutable_users(), playerId, &User::player_id); }

[[nodiscard]] inline auto userByPlayerName(const GameData& data, const PlayerNameView playerName)
{ return pref::find(data.users(), playerName, &User::player_name); }

template<Users Data>
[[nodiscard]] auto userPlayerId(const Data& data, const PlayerNameView playerName)
{
    return userByPlayerName(data, playerName).transform([](const User& user) { return user.player_id(); });
}

template<Users Data>
[[nodiscard]] auto playerPasswordHash(const Data& data, const PlayerNameView playerName)
{
    return userByPlayerName(data, playerName).transform([](const User& user) { return user.password(); });
}

template<Users Data>
[[nodiscard]] auto verifyPlayerIdAndAuthToken(
    const Data& data, const PlayerIdView playerId, const std::string_view authToken) -> bool
{
    PREF_DI(playerId);
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return rng::contains(user.auth_tokens(), authToken); })
        .value_or(false);
}

template<Users Data>
[[nodiscard]] auto areFriends(const Data& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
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

inline constexpr auto FirstSeasonId = std::int32_t{1};

struct SeasonStanding {
    PlayerId playerId;
    PlayerName playerName;
    std::int32_t mmr{};
    std::int32_t games{};
    std::int32_t place{}; // 1-based, players with equal MMR share a place

    [[nodiscard]] auto operator==(const SeasonStanding&) const -> bool = default;
};

[[nodiscard]] inline auto currentSeasonId(const GameData& data) -> std::int32_t
{ return std::empty(data.seasons()) ? FirstSeasonId : data.seasons().rbegin()->id(); }

[[nodiscard]] inline auto seasonIdByGameId(const GameData& data, const std::int32_t gameId) -> std::int32_t
{
    const auto& seasons = data.seasons();
    if (std::empty(seasons)) { return FirstSeasonId; }
    // The seasons go in the order of their first games: a game belongs to the last one that starts before it
    const auto it = rng::upper_bound(seasons, gameId, std::less{}, &Season::first_game_id);
    return it == rng::begin(seasons) ? seasons.begin()->id() : rng::prev(it)->id();
}

[[nodiscard]] inline auto isSeasonGame(const GameData& data, const std::int32_t seasonId)
{
    return [&data, seasonId](const UserGame& game) { return seasonIdByGameId(data, game.id()) == seasonId; };
}

[[nodiscard]] inline auto seasonMmr(const GameData& data, const User& user, const std::int32_t seasonId) -> std::int32_t
{ return rng::accumulate(user.games() | rv::filter(isSeasonGame(data, seasonId)), 0, std::plus{}, &UserGame::mmr); }

[[nodiscard]] inline auto seasonMmr(const GameData& data, const PlayerIdView playerId, const std::int32_t seasonId)
    -> std::int32_t
{
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return seasonMmr(data, user, seasonId); })
        .value_or(0);
}

// The table of a season: only the users who played in it, the best MMR first.
[[nodiscard]] inline auto seasonStandings(const GameData& data, const std::int32_t seasonId)
    -> std::vector<SeasonStanding>
{
    auto result = std::vector<SeasonStanding>{};
    for (const auto& user : data.users()) {
        auto games = user.games() | rv::filter(isSeasonGame(data, seasonId));
        const auto gamesCount = static_cast<std::int32_t>(rng::distance(games));
        if (gamesCount == 0) { continue; }
        result.push_back(
            {.playerId = std::string{user.player_id()},
             .playerName = std::string{user.player_name()},
             .mmr = rng::accumulate(games, 0, std::plus{}, &UserGame::mmr),
             .games = gamesCount,
             .place = 0});
    }
    rng::sort(result, [](const SeasonStanding& lhs, const SeasonStanding& rhs) {
        return std::tie(rhs.mmr, lhs.playerName, lhs.playerId) < std::tie(lhs.mmr, rhs.playerName, rhs.playerId);
    });
    for (auto i = 0uz; i < std::size(result); ++i) {
        const auto isTied = i > 0 and result[i].mmr == result[i - 1].mmr;
        result[i].place = isTied ? result[i - 1].place : static_cast<std::int32_t>(i + 1);
    }
    return result;
}

// A star for a season won, half a star for a season finished second.
// Nobody is awarded when all the players are level, e.g., the only game of a season was abandoned at zero.
[[nodiscard]] inline auto seasonHalfStars(const std::vector<SeasonStanding>& standings)
    -> std::map<PlayerId, std::int32_t>
{
    auto result = std::map<PlayerId, std::int32_t>{};
    if (std::empty(standings) or standings.front().mmr == standings.back().mmr) { return result; }
    for (const auto& standing : standings) {
        if (const auto halfStars = halfStarsForPlace(standing.place); halfStars > 0) {
            result.emplace(standing.playerId, halfStars);
        }
    }
    return result;
}

// Who won and who finished second in every finished season, i.e., in all but the current one.
[[nodiscard]] inline auto seasonAwardsByPlayerId(const GameData& data) -> std::map<PlayerId, SeasonAwards>
{
    auto result = std::map<PlayerId, SeasonAwards>{};
    const auto currentId = currentSeasonId(data);
    for (const auto& season : data.seasons()) {
        if (season.id() == currentId) { continue; }
        const auto standings = seasonStandings(data, season.id());
        const auto awarded = seasonHalfStars(standings);
        for (const auto& standing : standings) {
            if (not awarded.contains(standing.playerId)) { continue; }
            auto& award = *result[standing.playerId].add_awards();
            award.set_season(season.id());
            award.set_place(standing.place);
        }
    }
    return result;
}

[[nodiscard]] inline auto halfStarsByPlayerId(const GameData& data) -> std::map<PlayerId, std::int32_t>
{
    auto result = std::map<PlayerId, std::int32_t>{};
    for (const auto& [playerId, awards] : seasonAwardsByPlayerId(data)) {
        result.emplace(playerId, totalHalfStars(awards));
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
    // A new game must never get an ID that belongs to a finished season, even if the latest games were removed
    for (const auto& season : gameData.seasons()) { result = std::max(result, season.first_game_id() - 1); }
    return result;
}

// A season is shown as started with its first game and ended with its last one, the same as in Prefbuff:
// the timestamps of these two games, nothing for a season without games.
[[nodiscard]] inline auto seasonGamesTimeSpan(const GameData& data, const std::int32_t seasonId)
    -> std::optional<std::pair<std::int64_t, std::int64_t>>
{
    auto result = std::optional<std::pair<std::int64_t, std::int64_t>>{};
    for (const auto& user : data.users()) {
        for (const auto& game : user.games() | rv::filter(isSeasonGame(data, seasonId))) {
            const auto timestamp = game.timestamp();
            if (timestamp <= 0) { continue; }
            result = result ? std::pair{std::min(result->first, timestamp), std::max(result->second, timestamp)}
                            : std::pair{timestamp, timestamp};
        }
    }
    return result;
}

// How long a season lasted, both its first and last days included: "4 days", "2.6 months".
// The same as formatSeasonDuration() in Prefbuff.
[[nodiscard]] inline auto formatSeasonDuration(const std::int64_t first, const std::int64_t last) -> std::string
{
    static constexpr auto SecPerDay = std::int64_t{86'400};
    static constexpr auto DaysPerMonth = 365.25 / 12.;
    const auto days = std::max(std::int64_t{}, last / SecPerDay - first / SecPerDay) + 1;
    if (static_cast<double>(days) < DaysPerMonth) { return fmt::format("{} {}", days, days == 1 ? "day" : "days"); }
    const auto tenths = std::llround(static_cast<double>(days) / DaysPerMonth * 10.);
    if (tenths % 10 == 0) { return fmt::format("{} {}", tenths / 10, tenths == 10 ? "month" : "months"); }
    return fmt::format("{}.{} months", tenths / 10, tenths % 10);
}

[[nodiscard]] inline auto firstGameTimestamp(const GameData& data) -> std::optional<std::int64_t>
{
    auto result = std::optional<std::int64_t>{};
    for (const auto& user : data.users()) {
        for (const auto& game : user.games()) {
            if (game.timestamp() > 0 and (not result or game.timestamp() < *result)) { result = game.timestamp(); }
        }
    }
    return result;
}

// Finishes the current season and starts the next one, where everyone begins from zero MMR.
inline auto startNewSeason(GameData& data, const std::int64_t now) -> const Season&
{
    if (std::empty(data.seasons())) {
        // Everything played so far becomes the season #1
        auto& first = *data.add_seasons();
        first.set_id(FirstSeasonId);
        first.set_started(firstGameTimestamp(data).value_or(now));
        first.set_first_game_id(1);
    }
    const auto id = currentSeasonId(data) + 1;
    const auto firstGameId = lastGameId(data) + 1;
    auto& season = *data.add_seasons();
    season.set_id(id);
    season.set_started(now);
    season.set_first_game_id(firstGameId);
    return season;
}

// Undoes startNewSeason: the games of the removed season, if any, fall back into the previous one.
inline auto removeLastSeason(GameData& data) -> bool
{
    if (std::size(data.seasons()) < 2) { return false; }
    data.mutable_seasons()->RemoveLast();
    return true;
}

inline auto addOrUpdateUserGame(User& user, const UserGame& newGame) -> void
{
    auto& games = *user.mutable_games();
    const auto gameIt = rng::find(games, newGame.id(), &UserGame::id);
    if (gameIt != rng::end(games)) {
        gameIt->MergeFrom(newGame);
    } else {
        user.add_games()->CopyFrom(newGame);
    }
}

template<Users Data>
auto addOrUpdateUserGame(Data& data, const PlayerIdView playerId, const UserGame& newGame) -> void
{
    auto user = userByPlayerId(data, playerId);
    if (not user) {
        PREF_W("error: {} not found", PREF_V(playerId));
        return;
    }
    addOrUpdateUserGame(user->get(), newGame);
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
template<Users Data>
auto addAuthToken(Data& data, const PlayerIdView playerId, std::string serverAuthToken) -> void
{
    userByPlayerId(data, playerId) | OnValue([&](User& user) {
        user.add_auth_tokens(std::move(serverAuthToken));
        const auto totalTokens = std::size(user.auth_tokens());
        PREF_DI(playerId, totalTokens);
    });
}

template<Users Data>
auto revokeAuthToken(Data& data, const PlayerIdView playerId, const std::string_view serverAuthToken) -> void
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

// The game shows only the current season, the previous ones are available in Prefbuff
[[nodiscard]] inline auto makeUserGames(const GameData& data, const PlayerId& playerId) -> std::string
{ // clang-format off
    return makeMessage(userByPlayerId(data, playerId).transform([&](const User& user) {
        auto result = UserGames{};
        for (const auto& game : user.games() | rv::filter(isSeasonGame(data, currentSeasonId(data)))) {
            *result.add_games() = game;
        }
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

// Writes the file so that a crash leaves either the old content or the new one: the bytes go to `<path>.tmp`, which
// replaces the file once it is on the disk. The old file stays when anything fails.
[[nodiscard]] inline auto writeFileAtomically(const fs::path& path, const std::string_view bytes) -> bool
{
    auto tmpPath = path;
    tmpPath += ".tmp";
    const auto fail = [&](const std::string_view operation, const int error) {
        PREF_E("error: {}: {}, {}", operation, std::strerror(error), PREF_V(path));
        ::unlink(tmpPath.c_str());
        return false;
    };
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const auto fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) { return fail("open", errno); }
    auto written = std::size_t{};
    while (written < std::size(bytes)) {
        const auto result = ::write(fd, std::data(bytes) + written, std::size(bytes) - written);
        if (result < 0 and errno == EINTR) { continue; }
        if (result < 0) {
            const auto error = errno;
            ::close(fd);
            return fail("write", error);
        }
        written += static_cast<std::size_t>(result);
    }
    if (::fsync(fd) != 0) {
        const auto error = errno;
        ::close(fd);
        return fail("fsync", error);
    }
    if (::close(fd) != 0) { return fail("close", errno); }
    if (::rename(tmpPath.c_str(), path.c_str()) != 0) { return fail("rename", errno); }
    // the new name of the file is durable once its directory is on the disk too
    const auto dirPath = path.has_parent_path() ? path.parent_path() : fs::path{"."};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    if (const auto dirFd = ::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dirFd >= 0) {
        if (::fsync(dirFd) != 0) { PREF_W("error: fsync: {}, {}", std::strerror(errno), PREF_V(dirPath)); }
        ::close(dirFd);
    }
    return true;
}

inline auto storeGameData(const fs::path& path, const GameData& gameData) -> bool
{
    auto bytes = std::string{};
    if (not gameData.SerializeToString(&bytes)) {
        PREF_E("error: failed to serialize GameData, {}", PREF_V(path));
        return false;
    }
    return writeFileAtomically(path, bytes);
}

// A missing file is no data yet; a file that can't be read is an error, not to be overwritten with empty data
[[nodiscard]] inline auto loadGameData(const fs::path& path) -> GameData
{
    PREF_DI(path);
    if (auto error = std::error_code{}; not fs::exists(path, error)) {
        PREF_W("error: no such file, {}", PREF_V(path));
        return {};
    }
    auto in = std::ifstream{path, std::ios::binary};
    if (not in) { throw std::runtime_error{fmt::format("can't open {}: {}", path.string(), std::strerror(errno))}; }
    auto result = GameData{};
    if (not result.ParseFromIstream(&in)) {
        throw std::runtime_error{fmt::format("can't parse GameData from {}", path.string())};
    }
    return result;
}

// The persisted data and the only state the tables share: users, finished games, seasons.
// What the caches of the seasons are made for: pref-cli changes the seasons while the server is stopped, tests in
// memory
using SeasonsKey = std::pair<int, std::int32_t>; // how many, the first game of the latest

[[nodiscard]] inline auto seasonsKey(const GameData& data) -> SeasonsKey
{ return {data.seasons_size(), std::empty(data.seasons()) ? 0 : data.seasons().rbegin()->first_game_id()}; }

// For the maps keyed by a string to be looked up by a string_view
struct StringHash {
    using is_transparent = void;

    [[nodiscard]] auto operator()(const std::string_view value) const noexcept -> std::size_t
    { return std::hash<std::string_view>{}(value); }
};

template<typename Value>
using StringMap = std::unordered_map<std::string, Value, StringHash, std::equal_to<>>;

// Where every user is in GameData.users, by ID and by name, so that a lookup doesn't scan all the users. The first user
// with an ID or a name is the one found, as by a scan. Users are only appended (pref-cli adds them while the server is
// stopped, tests in memory) and keep their ID and name: the new ones are indexed with the next lookup. When the users
// are replaced or removed instead, the index is built anew: on fewer users, or on a user found by a stale entry.
class UserIndex {
public:
    [[nodiscard]] auto byPlayerId(const GameData& data, const PlayerIdView playerId) -> std::optional<int>
    { return find(data, &UserIndex::m_byId, playerId, &User::player_id); }

    [[nodiscard]] auto byPlayerName(const GameData& data, const PlayerNameView playerName) -> std::optional<int>
    { return find(data, &UserIndex::m_byName, playerName, &User::player_name); }

private:
    template<typename Proj>
    [[nodiscard]] auto find(
        const GameData& data, StringMap<int> UserIndex::* map, const std::string_view key, const Proj proj)
        -> std::optional<int>
    {
        update(data);
        auto it = (this->*map).find(key);
        if (it != std::end(this->*map) and std::invoke(proj, data.users(it->second)) != key) {
            m_count = 0;
            update(data);
            it = (this->*map).find(key);
        }
        return it != std::end(this->*map) ? std::optional{it->second} : std::nullopt;
    }

    auto update(const GameData& data) -> void
    {
        if (m_count > data.users_size()) { m_count = 0; }
        if (m_count == 0) {
            m_byId.clear();
            m_byName.clear();
        }
        for (; m_count < data.users_size(); ++m_count) {
            const auto& user = data.users(m_count);
            m_byId.try_emplace(std::string{user.player_id()}, m_count);
            m_byName.try_emplace(std::string{user.player_name()}, m_count);
        }
    }

    int m_count{}; // the users indexed: the first ones in GameData.users
    StringMap<int> m_byId;
    StringMap<int> m_byName;
};

// The current season of every user, so that what the server does after every deal (records the games, sends them and
// the ladder) costs as much as the games of one player in this season, not as much as all the users and their history.
struct CurrentSeason {
    struct Player {
        int user{}; // in GameData.users
        std::int32_t mmr{};
        std::vector<int> games; // in User.games, the ones of this season
    };

    std::int32_t id{};
    SeasonsKey seasons;
    int usersCount{}; // pref-cli adds them
    StringMap<Player> players;
};

[[nodiscard]] inline auto makeCurrentSeason(const GameData& data) -> CurrentSeason
{
    auto result = CurrentSeason{
        .id = currentSeasonId(data), .seasons = seasonsKey(data), .usersCount = data.users_size(), .players = {}};
    for (auto u = 0; u < data.users_size(); ++u) {
        const auto& user = data.users(u);
        const auto [it, isNew] = result.players.try_emplace(
            std::string{user.player_id()}, CurrentSeason::Player{.user = u, .mmr = 0, .games = {}});
        if (not isNew) { continue; } // the first one is the one found by userByPlayerId
        for (auto g = 0; g < user.games_size(); ++g) {
            const auto& game = user.games(g);
            if (seasonIdByGameId(data, game.id()) != result.id) { continue; }
            it->second.mmr += game.mmr();
            it->second.games.push_back(g);
        }
    }
    return result;
}

// This is the seam for an external storage.
struct GameStore {
    GameStore() = default;
    explicit GameStore(fs::path dataPath)
        : path{std::move(dataPath)}
        , data{loadGameData(path)}
        , gameId{lastGameId(data)}
    { prepareSeasons(); }

    // Game IDs are unique and grow across all the tables: a season is a range of them
    [[nodiscard]] auto nextGameId() -> std::int32_t
    { return ++gameId; }

    // The data has changed: it is written later, in the background, see `onSave`
    auto save() -> void
    {
        if (std::empty(path)) { return; } // the server runs without a data file
        isDirty = true;
        if (onSave) { onSave(); }
    }

    // The bytes to write: from now on the data counts as saved, until it changes again or the write fails
    [[nodiscard]] auto takeSnapshot() -> std::string
    {
        isDirty = false;
        return data.SerializeAsString();
    }

    auto onWritten(const bool isWritten) -> void
    {
        if (not isWritten) { isDirty = true; } // the next write retries
    }

    // Writes the data now, if it has changed
    auto flush() -> bool
    {
        if (not isDirty) { return true; }
        const auto isWritten = writeFileAtomically(path, takeSnapshot());
        onWritten(isWritten);
        return isWritten;
    }

    // The awards of the finished seasons. They change only with the seasons, so they are computed once.
    [[nodiscard]] auto finishedSeasonAwards() -> const std::map<PlayerId, SeasonAwards>&
    {
        if (not seasonAwards or seasonAwardsKey != seasonsKey(data)) {
            seasonAwards = seasonAwardsByPlayerId(data);
            seasonAwardsKey = seasonsKey(data);
        }
        return *seasonAwards;
    }

    // Goes through the history once, at startup, rather than with the first ladder
    auto prepareSeasons() -> void
    {
        std::ignore = finishedSeasonAwards();
        std::ignore = currentSeason();
    }

    [[nodiscard]] auto currentSeasonMmr(const PlayerIdView playerId) -> std::int32_t
    {
        const auto* player = currentSeasonPlayer(playerId);
        return player ? player->mmr : 0;
    }

    [[nodiscard]] auto currentSeasonGames(const PlayerIdView playerId) -> UserGames
    {
        auto result = UserGames{};
        if (const auto* player = currentSeasonPlayer(playerId)) {
            const auto& games = data.users(player->user).games();
            for (const auto g : player->games) { *result.add_games() = games.Get(g); }
        }
        return result;
    }

    // As addOrUpdateUserGame, keeping the current season up to date
    auto recordUserGame(const PlayerIdView playerId, const UserGame& newGame) -> void
    {
        auto* player = currentSeasonPlayer(playerId);
        if (not player) {
            PREF_W("error: {} not found", PREF_V(playerId));
            return;
        }
        if (seasonIdByGameId(data, newGame.id()) != currentSeason().id) {
            addOrUpdateUserGame(*data.mutable_users(player->user), newGame); // nothing of the current season changes
            return;
        }
        auto& games = *data.mutable_users(player->user)->mutable_games();
        // a game is recorded when it starts and updated after each deal: it is one of the latest
        const auto known
            = rng::find_if(player->games | rv::reverse, [&](const int g) { return games.Get(g).id() == newGame.id(); });
        if (known != rng::end(player->games | rv::reverse)) {
            auto& game = *games.Mutable(*known);
            player->mmr -= game.mmr();
            game.MergeFrom(newGame);
            player->mmr += game.mmr();
            return;
        }
        *games.Add() = newGame;
        player->mmr += newGame.mmr();
        player->games.push_back(games.size() - 1);
    }

    // The position of the user in GameData.users, see `userByPlayerId`
    [[nodiscard]] auto findUser(const PlayerIdView playerId) const -> std::optional<int>
    { return userIndex.byPlayerId(data, playerId); }

    [[nodiscard]] auto findUserByName(const PlayerNameView playerName) const -> std::optional<int>
    { return userIndex.byPlayerName(data, playerName); }

    fs::path path;
    GameData data;
    std::int32_t gameId{}; // the last one given out
    bool isDirty{};
    std::function<void()> onSave; // schedules the write
    std::optional<std::map<PlayerId, SeasonAwards>> seasonAwards;
    SeasonsKey seasonAwardsKey;
    std::optional<CurrentSeason> season;
    mutable UserIndex userIndex; // a cache: it doesn't change the data

private:
    [[nodiscard]] auto currentSeason() -> CurrentSeason&
    {
        if (not season or season->seasons != seasonsKey(data) or season->usersCount != data.users_size()) {
            season = makeCurrentSeason(data);
        }
        return *season;
    }

    [[nodiscard]] auto currentSeasonPlayer(const PlayerIdView playerId) -> CurrentSeason::Player*
    {
        auto& current = currentSeason();
        const auto it = current.players.find(playerId);
        return it != std::end(current.players) ? &it->second : nullptr;
    }
};

// The lookups of the server: in constant time, by the index of the store
[[nodiscard]] inline auto userByPlayerId(const GameStore& store, const PlayerIdView playerId)
    -> std::optional<std::reference_wrapper<const User>>
{
    return store.findUser(playerId).transform([&](const int u) { return std::cref(store.data.users(u)); });
}

[[nodiscard]] inline auto userByPlayerId(GameStore& store, const PlayerIdView playerId)
    -> std::optional<std::reference_wrapper<User>>
{
    return store.findUser(playerId).transform([&](const int u) { return std::ref(*store.data.mutable_users(u)); });
}

[[nodiscard]] inline auto userByPlayerName(const GameStore& store, const PlayerNameView playerName)
    -> std::optional<std::reference_wrapper<const User>>
{
    return store.findUserByName(playerName).transform([&](const int u) { return std::cref(store.data.users(u)); });
}

} // namespace pref
