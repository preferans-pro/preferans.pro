// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "auth.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"
#include "database.hpp"

#include <common/common.hpp>
#include <common/logger.hpp>
#include <range/v3/all.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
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

// The shortest prefix of a player ID that resolvePlayerId takes, as git takes 4 hex digits of a hash at least
constexpr auto MinPlayerIdPrefix = std::size_t{4};

// A player ID as pref-cli takes it, the way git takes a short hash: the full ID of a user is that user, whatever its
// length; otherwise a prefix of MinPlayerIdPrefix characters at least, in any case (the IDs are lowercase UUIDs), is
// the one user whose ID starts with it. No such user, or more than one, is an error that says so (with the candidates)
[[nodiscard]] inline auto resolvePlayerId(const GameData& data, const std::string_view idOrPrefix)
    -> std::expected<PlayerId, std::string>
{
    if (userByPlayerId(data, idOrPrefix)) { return PlayerId{idOrPrefix}; }
    if (std::size(idOrPrefix) < MinPlayerIdPrefix) {
        return std::unexpected{fmt::format(
            "player ID '{}' not found (a prefix takes {} characters at least)", idOrPrefix, MinPlayerIdPrefix)};
    }
    const auto lower = [](const unsigned char c) { return static_cast<char>(std::tolower(c)); };
    const auto startsWith = [&](const User& user) {
        const auto& id = user.player_id();
        return std::size(id) >= std::size(idOrPrefix)
            and rng::equal(
                   id | rv::take(std::size(idOrPrefix)) | rv::transform(lower), idOrPrefix | rv::transform(lower));
    };
    const auto matches = data.users()
        | rv::filter(startsWith)
        | rv::transform([](const User& user) { return &user; })
        | rng::to_vector;
    if (matches.empty()) { return std::unexpected{fmt::format("player ID '{}' not found", idOrPrefix)}; }
    if (std::size(matches) > 1) {
        const auto candidates = matches
            | rv::transform([](const User* user) {
                                    return fmt::format("  {} {}", user->player_id(), user->player_name());
                                })
            | rng::to_vector;
        return std::unexpected{
            fmt::format("player ID '{}' is ambiguous, candidates:\n{}", idOrPrefix, fmt::join(candidates, "\n"))};
    }
    return PlayerId{matches.front()->player_id()};
}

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
    PREF_DD(playerId);
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return rng::contains(user.auth_tokens(), authToken); })
        .value_or(false);
}

// What the events of the accounts and of the server are (`events.kind`), with what their values are
namespace event_kind {
inline constexpr auto SignUp = std::string_view{"sign-up"}; // new_value: the name
inline constexpr auto Rename = std::string_view{"rename"}; // old_value, new_value: the names
inline constexpr auto PasswordChanged = std::string_view{"password-changed"};
inline constexpr auto AvatarChanged = std::string_view{"avatar-changed"}; // number: the version, 0 when removed
inline constexpr auto TermsAccepted = std::string_view{"terms-accepted"};
inline constexpr auto AccountDeleted = std::string_view{"account-deleted"}; // old_value: the name
inline constexpr auto LadderVisibility = std::string_view{"ladder-visibility"}; // number: 1 hidden, 0 shown again
// by an administrator, the actor
inline constexpr auto UserCreated = std::string_view{"user-created"}; // new_value: the name
inline constexpr auto Admin = std::string_view{"admin"}; // number: 1 made one, 0 not anymore
inline constexpr auto Subscription = std::string_view{"subscription"}; // number: 1 given, 0 taken
inline constexpr auto TermsReset = std::string_view{"terms-reset"};
inline constexpr auto Ban = std::string_view{"ban"}; // new_value: the reason, number: until (0 for good)
inline constexpr auto Unban = std::string_view{"unban"};
inline constexpr auto Kick = std::string_view{"kick"}; // new_value: the reason
inline constexpr auto TokensRevoked = std::string_view{"tokens-revoked"};
inline constexpr auto PasswordReset = std::string_view{"password-reset"};
inline constexpr auto AvatarRemoved = std::string_view{"avatar-removed"};
inline constexpr auto Friendship = std::string_view{"friendship"}; // new_value: the friend, number: 1 made, 0 ended
inline constexpr auto FriendRequestDropped = std::string_view{"friend-request-dropped"}; // new_value: whom it asked
inline constexpr auto Message = std::string_view{"message"}; // new_value: the text, number: 1 a warning
inline constexpr auto GameVoided = std::string_view{"game-voided"}; // number: the game
inline constexpr auto TableClosed = std::string_view{"table-closed"}; // number: the table
inline constexpr auto SeasonStarted = std::string_view{"season-started"}; // number: the season
// new_value: the text in English, number: until
inline constexpr auto Announcement = std::string_view{"announcement"};
// new_value: the message in English, number: 1 on, 0 off
inline constexpr auto Maintenance = std::string_view{"maintenance"};
inline constexpr auto Stop = std::string_view{"stop"}; // number: 1 when idle
inline constexpr auto AdminLogin = std::string_view{"admin-login"};
// by the server
inline constexpr auto ServerStart = std::string_view{"server-start"}; // new_value: the version of the build
inline constexpr auto ServerStop = std::string_view{"server-stop"};
} // namespace event_kind

// An event of a kind of `event_kind`, about a player (none for the server), by an actor (the player themselves, an
// administrator, or none for the server), with its values: given its ID and time by `GameStore::recordEvent`
[[nodiscard]] inline auto makeEvent(
    const std::string_view kind,
    const PlayerIdView playerId = {},
    const PlayerIdView actorId = {},
    std::string oldValue = {},
    std::string newValue = {},
    const std::int64_t number = 0) -> EventAdded
{
    return EventAdded{
        .id = 0,
        .time = 0,
        .kind = std::string{kind},
        .playerId = PlayerId{playerId},
        .actorId = PlayerId{actorId},
        .oldValue = std::move(oldValue),
        .newValue = std::move(newValue),
        .number = number};
}

// Whether the user is banned now: until a time that hasn't come yet, or for good (`banned_until` 0)
[[nodiscard]] inline auto isBanned(const User& user, const std::int64_t now) -> bool
{ return user.banned() and (user.banned_until() == 0 or user.banned_until() > now); }

template<Users Data>
[[nodiscard]] auto areFriends(const Data& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
{
    return userByPlayerId(data, playerId)
        .transform([&](const User& user) { return rng::contains(user.friends(), friendId); })
        .value_or(false);
}

// Whether the user has asked the other one to be friends, and waits for the answer
[[nodiscard]] inline auto hasFriendRequest(const User& user, const PlayerIdView toId) -> bool
{ return rng::contains(user.friend_requests(), toId); }

// Of the repeated strings (the friends, the friend requests of a user), the ones that are the ID go
inline auto eraseId(google::protobuf::RepeatedPtrField<std::string>& ids, const PlayerIdView id) -> bool
{
    const auto it = rng::remove(ids, id);
    const auto erased = it != rng::end(ids);
    ids.erase(it, rng::end(ids));
    return erased;
}

inline auto eraseFriend(User& user, const PlayerIdView friendId) -> bool
{ return eraseId(*user.mutable_friends(), friendId); }

inline auto eraseFriendRequest(User& user, const PlayerIdView toId) -> bool
{ return eraseId(*user.mutable_friend_requests(), toId); }

// Friends on both sides, made at once (pref-cli): the requests between the two, either way, are answered by it
[[nodiscard]] inline auto addFriends(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
{
    if (playerId == friendId) { return false; }
    const auto user = userByPlayerId(data, playerId);
    const auto friendUser = userByPlayerId(data, friendId);
    if (not user or not friendUser) { return false; }
    const auto addFriend = [](User& to, const PlayerIdView id) {
        if (not rng::contains(to.friends(), id)) { to.add_friends(std::string{id}); }
        eraseFriendRequest(to, id);
    };
    addFriend(user->get(), friendId);
    addFriend(friendUser->get(), playerId);
    return true;
}

inline auto removeFriends(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> bool
{
    auto removed = false;
    userByPlayerId(data, playerId) | OnValue([&](User& user) { removed = eraseFriend(user, friendId) or removed; });
    userByPlayerId(data, friendId) | OnValue([&](User& user) { removed = eraseFriend(user, playerId) or removed; });
    return removed;
}

// The player is gone: nobody has them as a friend, nor waits for their answer to a friend request
inline auto removeFromAllFriends(GameData& data, const PlayerIdView playerId) -> void
{
    for (auto& user : *data.mutable_users()) {
        eraseFriend(user, playerId);
        eraseFriendRequest(user, playerId);
    }
}

// Who has asked the user to be friends and waits for the answer, in the order of the users: a scan (pref-cli, tests)
[[nodiscard]] inline auto incomingFriendRequests(const GameData& data, const PlayerIdView playerId)
    -> std::vector<PlayerId>
{
    return data.users()
        | rv::filter([&](const User& user) { return hasFriendRequest(user, playerId); })
        | rv::transform([](const User& user) { return PlayerId{user.player_id()}; })
        | rng::to_vector;
}

// What a user is to the viewer, who has looked them up (see `searchUsers`)
[[nodiscard]] inline auto userRelation(const User& viewer, const User& user) -> UserRelation
{
    if (rng::contains(viewer.friends(), std::string_view{user.player_id()})) { return UserRelation::RELATION_FRIEND; }
    if (hasFriendRequest(viewer, user.player_id())) { return UserRelation::RELATION_REQUEST_SENT; }
    if (hasFriendRequest(user, viewer.player_id())) { return UserRelation::RELATION_REQUEST_RECEIVED; }
    return UserRelation::RELATION_NONE;
}

// A user found by a search, with what they are to the one who searched
struct FoundUserData {
    PlayerId id;
    PlayerName name;
    UserRelation relation = UserRelation::RELATION_NONE;
    AvatarVersion avatarVersion{};

    [[nodiscard]] auto operator==(const FoundUserData&) const -> bool = default;
};

// The users a player looks for, to ask them to be friends (SearchUsers): by the ID only, the full one or its first
// `MinSearchIdLength` characters at least, in any case; never by the name. The viewer isn't found. The full ID first,
// then by the ID, `MaxFoundUsers` at most. A scan of all the users.
[[nodiscard]] inline auto searchUsers(const GameData& data, const User& viewer, const std::string_view query)
    -> std::vector<FoundUserData>
{
    const auto isSpace = [](const char c) { return c == ' '; };
    auto trimmed = query;
    while (not std::empty(trimmed) and isSpace(trimmed.front())) { trimmed.remove_prefix(1); }
    while (not std::empty(trimmed) and isSpace(trimmed.back())) { trimmed.remove_suffix(1); }
    if (std::size(trimmed) < MinSearchIdLength or std::size(trimmed) > MaxSearchQueryLength) { return {}; }
    const auto folded = foldPlayerName(trimmed); // the IDs are lowercase UUIDs: folded the same way
    auto matches = std::vector<const User*>{};
    for (const auto& user : data.users()) {
        if (user.player_id() != viewer.player_id() and foldPlayerName(user.player_id()).starts_with(folded)) {
            matches.push_back(&user);
        }
    }
    const auto key = [&](const User* user) {
        return std::tuple{foldPlayerName(user->player_id()) != folded, std::string_view{user->player_id()}};
    };
    const auto count = std::min(std::size(matches), MaxFoundUsers);
    std::partial_sort(
        std::begin(matches),
        std::next(std::begin(matches), static_cast<std::ptrdiff_t>(count)),
        std::end(matches),
        [&](const User* lhs, const User* rhs) { return key(lhs) < key(rhs); });
    matches.resize(count);
    return matches
        | rv::transform([&](const User* user) {
               return FoundUserData{
                   .id = PlayerId{user->player_id()},
                   .name = PlayerName{user->player_name()},
                   .relation = userRelation(viewer, *user),
                   .avatarVersion = user->avatar_version()};
           })
        | rng::to_vector;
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

// A game against bots. It takes an ID like any other game, but it is of no season: it is in no standings, MMR, league
// or award, which are made of the games of the users that this is not. Prefbuff shows them apart.
[[nodiscard]] constexpr auto isPracticeGame(const UserGame& game) noexcept -> bool
{ return game.game_type() == GameType::PRACTICE_GAME; }

// The games of a season that count: the ones with the IDs of the season, but no practice ones
[[nodiscard]] inline auto isSeasonGame(const GameData& data, const std::int32_t seasonId)
{
    return [&data, seasonId](const UserGame& game) {
        return not isPracticeGame(game) and seasonIdByGameId(data, game.id()) == seasonId;
    };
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

// Puts the players of a season in their places: the best MMR first, players with equal MMR share a place
[[nodiscard]] inline auto rankSeasonStandings(std::vector<SeasonStanding> result) -> std::vector<SeasonStanding>
{
    rng::sort(result, [](const SeasonStanding& lhs, const SeasonStanding& rhs) {
        return std::tie(rhs.mmr, lhs.playerName, lhs.playerId) < std::tie(lhs.mmr, rhs.playerName, rhs.playerId);
    });
    for (auto i = 0uz; i < std::size(result); ++i) {
        const auto isTied = i > 0 and result[i].mmr == result[i - 1].mmr;
        result[i].place = isTied ? result[i - 1].place : static_cast<std::int32_t>(i + 1);
    }
    return result;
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
    return rankSeasonStandings(std::move(result));
}

// The players a season ranks: everyone who has played a game in it, in their places among themselves
[[nodiscard]] inline auto rankedStandings(std::vector<SeasonStanding> standings) -> std::vector<SeasonStanding>
{
    std::erase_if(standings, [](const SeasonStanding& standing) { return standing.games == 0; });
    return rankSeasonStandings(std::move(standings));
}

// The league of every ranked player of a season, given its ranked standings (`rankedStandings`). When all of them
// are level, e.g., all the games of the season were abandoned at zero, nobody is ahead: all are in Bronze.
[[nodiscard]] inline auto seasonLeagues(const std::vector<SeasonStanding>& ranked) -> std::map<PlayerId, League>
{
    auto result = std::map<PlayerId, League>{};
    const auto isLevel = not std::empty(ranked) and ranked.front().mmr == ranked.back().mmr;
    const auto count = static_cast<std::int32_t>(std::size(ranked));
    for (const auto& standing : ranked) {
        result.emplace(standing.playerId, isLevel ? LEAGUE_BRONZE : leagueForPlace(standing.place, count));
    }
    return result;
}

// Adds the awards of a finished season, given its table (of everyone who played in it, in any order): every ranked
// player gets one
inline auto addSeasonAwards(
    std::map<PlayerId, SeasonAwards>& awards, const std::int32_t seasonId, std::vector<SeasonStanding> standings)
    -> void
{
    const auto ranked = rankedStandings(std::move(standings));
    const auto leagues = seasonLeagues(ranked);
    for (const auto& standing : ranked) {
        auto& award = *awards[standing.playerId].add_awards();
        award.set_season(seasonId);
        award.set_place(standing.place);
        award.set_league(leagues.at(standing.playerId));
        award.set_ranked(static_cast<std::int32_t>(std::size(ranked)));
    }
}

// What every player made in every finished season, i.e., in all but the current one
[[nodiscard]] inline auto seasonAwardsByPlayerId(const GameData& data) -> std::map<PlayerId, SeasonAwards>
{
    auto result = std::map<PlayerId, SeasonAwards>{};
    const auto currentId = currentSeasonId(data);
    for (const auto& season : data.seasons()) {
        if (season.id() == currentId) { continue; }
        addSeasonAwards(result, season.id(), seasonStandings(data, season.id()));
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
        for (const auto& game : user.games() | rv::filter(std::not_fn(isPracticeGame))) {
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

// Returns the game as it is now
inline auto addOrUpdateUserGame(User& user, const UserGame& newGame) -> UserGame&
{
    auto& games = *user.mutable_games();
    const auto gameIt = rng::find(games, newGame.id(), &UserGame::id);
    if (gameIt != rng::end(games)) {
        gameIt->MergeFrom(newGame);
        return *gameIt;
    }
    auto& game = *user.add_games();
    game.CopyFrom(newGame);
    return game;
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

// A deal as it is stored, made when it is over: the server writes it (`GameStore::recordDeal`) and doesn't keep it
template<
    typename PlayerCardsRange,
    typename PlayerChoicesRange,
    typename PlayerTricksRange,
    typename PlayerScoresRange,
    typename TrickHistoryRange>
[[nodiscard]] inline auto makeDeal(
    const std::int32_t dealId,
    const PlayerCardsRange& playerCards,
    const std::vector<CardName>& talon,
    const std::vector<CardName>& discardedCards,
    const std::string_view declarerId,
    const std::string_view contract,
    const PlayerChoicesRange& playerChoices,
    const PlayerTricksRange& playerTricks,
    const PlayerScoresRange& playerScores,
    const TrickHistoryRange& trickHistory) -> Deal
{
    auto deal = Deal{};
    deal.set_id(dealId);
    for (const auto& [playerId, cards] : playerCards) {
        auto& series = (*deal.mutable_hands())[playerId];
        for (const auto& card : cards) { series.add_cards(card); }
    }
    for (const auto& card : talon) { deal.add_talon(card); }
    for (const auto& card : discardedCards) { deal.add_discarded_cards(card); }
    deal.set_declarer_id(std::string{declarerId});
    deal.set_contract(std::string{contract});
    for (const auto& [playerId, choice] : playerChoices) { (*deal.mutable_decisions())[playerId] = choice; }
    for (const auto& [playerId, tricks] : playerTricks) { (*deal.mutable_tricks())[playerId] = tricks; }
    for (const auto& [playerId, score] : playerScores) {
        auto& dst = (*deal.mutable_scores())[playerId];
        dst.set_pool(score.pool());
        dst.set_dump(score.dump());
        dst.set_whists(score.whists());
        dst.set_mmr(score.mmr());
    }
    for (const auto& trick : trickHistory) {
        auto* dstTrick = deal.add_trick_history();
        dstTrick->set_winner_player_id(trick.winnerPlayerId);
        for (const auto& play : trick.plays) {
            auto* dstPlay = dstTrick->add_plays();
            dstPlay->set_player_id(play.playerId);
            dstPlay->set_card(play.card);
        }
    }
    return deal;
}

// TODO: support token expiration
template<Users Data>
auto addAuthToken(Data& data, const PlayerIdView playerId, std::string serverAuthToken) -> void
{
    userByPlayerId(data, playerId) | OnValue([&](User& user) {
        user.add_auth_tokens(std::move(serverAuthToken));
        const auto totalTokens = std::size(user.auth_tokens());
        PREF_DD(playerId, totalTokens);
    });
}

template<Users Data>
auto revokeAuthToken(Data& data, const PlayerIdView playerId, const std::string_view serverAuthToken) -> void
{
    PREF_DD(playerId);
    userByPlayerId(data, playerId) | OnValue([&](User& user) {
        auto& tokens = *user.mutable_auth_tokens();
        const auto tokensCount = std::size(tokens);
        tokens.erase(rng::remove(tokens, serverAuthToken), rng::end(tokens));
        const auto tokensLeft = std::size(tokens);
        const auto tokensRemoved = tokensCount - tokensLeft;
        PREF_DD(playerId, tokensRemoved, tokensLeft);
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
    PREF_DD(gameId, duration, pool, dump, whists, mmr);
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

// Replaces whatever the database has with the data, in one transaction: for pref-cli and tests, not while the server
// runs, which keeps writing the changes of the data it has in its memory. Data that was loaded without the games is
// stored without them (`Games::None`): the games and the deals of the database stay as they are.
inline auto storeGameData(const fs::path& path, const GameData& gameData, const Games which = Games::All) -> bool
{
    try {
        auto db = openDatabase(path);
        writeGameData(db, gameData, which);
        return true;
    } catch (const std::exception& error) {
        PREF_E("error: {}, {}", error.what(), PREF_V(path));
    }
    return false;
}

namespace detail {

// The database to be only read; nothing when the file is missing or empty, which is no data yet
[[nodiscard]] inline auto openDatabaseToRead(const fs::path& path) -> std::optional<SQLite::Database>
{
    auto error = std::error_code{};
    if (not fs::exists(path, error)) {
        PREF_W("error: no such file, {}", PREF_V(path));
        return std::nullopt;
    }
    if (const auto size = fs::file_size(path, error); not error and size == 0) { return std::nullopt; }
    auto db = SQLite::Database{path.string(), SQLite::OPEN_READONLY, gsl::narrow<int>(DatabaseBusyTimeout.count())};
    if (const auto version = db.execAndGet("PRAGMA user_version").getInt();
        version < OldestReadableDatabaseVersion or version > DatabaseVersion) {
        throw std::runtime_error{
            fmt::format("its version is {}, not {} to {}", version, OldestReadableDatabaseVersion, DatabaseVersion)};
    }
    return db;
}

} // namespace detail

// The data of the database, which is only read. A missing or an empty file is no data yet; a file that can't be read
// is an error, not to be taken for empty data. The games with their deals are most of the data: whoever doesn't need
// them all loads the data without them (`Games::None`) and the one game it needs with `loadGame`.
[[nodiscard]] inline auto loadGameData(const fs::path& path, const Games which = Games::All) -> GameData
{
    PREF_DI(path);
    try {
        auto db = detail::openDatabaseToRead(path);
        return db ? readGameData(*db, which) : GameData{};
    } catch (const std::exception& exception) {
        throw detail::databaseError(path, exception.what());
    }
}

// The game with its deals; nothing when the database has no such game
[[nodiscard]] inline auto loadGame(const fs::path& path, const std::int32_t gameId) -> std::optional<Game>
{
    try {
        auto db = detail::openDatabaseToRead(path);
        return db ? readGame(*db, gameId) : std::nullopt;
    } catch (const std::exception& exception) {
        throw detail::databaseError(path, exception.what());
    }
}

// The persisted data and the only state the tables share: users with their games, seasons. Not the history, so the
// memory doesn't grow with it: a deal is written when it is over (`recordDeal`) and is never read, and of the games of
// the users (User.games) a store loaded from a database has the ones of the current season only. All that the
// finished seasons are needed for are their awards, which are made of what the database tells of them, at startup.
// The functions that take a bare GameData (`seasonStandings`, `seasonAwardsByPlayerId`, ...) want the whole of it,
// as pref-cli and tests have it: on the data of such a store they see the current season only.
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
// with an ID or a name is the one found, as by a scan. Users are appended (by the server when a player signs up, by
// pref-cli while the server is stopped, by tests in memory) and keep their ID: the new ones are indexed with the next
// lookup. When the users are replaced or removed instead, the index is built anew: on fewer users, or on a user found
// by a stale entry. A user who changes their name is no stale entry for their new name: whoever renames resets the
// index (`reset`).
class UserIndex {
public:
    // Built anew with the next lookup: a name has changed
    auto reset() -> void
    { m_count = 0; }

    [[nodiscard]] auto byPlayerId(const GameData& data, const PlayerIdView playerId) -> std::optional<int>
    { return find(data, &UserIndex::m_byId, playerId, &User::player_id); }

    [[nodiscard]] auto byPlayerName(const GameData& data, const PlayerNameView playerName) -> std::optional<int>
    { return find(data, &UserIndex::m_byName, playerName, &User::player_name); }

    // The first user whose name is `playerName` in any case (see `foldPlayerName`)
    [[nodiscard]] auto byFoldedName(const GameData& data, const PlayerNameView playerName) -> std::optional<int>
    {
        return find(data, &UserIndex::m_byFoldedName, foldPlayerName(playerName), [](const User& user) {
            return foldPlayerName(user.player_name());
        });
    }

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
            m_byFoldedName.clear();
        }
        for (; m_count < data.users_size(); ++m_count) {
            const auto& user = data.users(m_count);
            m_byId.try_emplace(std::string{user.player_id()}, m_count);
            m_byName.try_emplace(std::string{user.player_name()}, m_count);
            m_byFoldedName.try_emplace(foldPlayerName(user.player_name()), m_count);
        }
    }

    int m_count{}; // the users indexed: the first ones in GameData.users
    StringMap<int> m_byId;
    StringMap<int> m_byName;
    StringMap<int> m_byFoldedName;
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
    int usersCount{}; // they are added
    StringMap<Player> players;
};

// The ranked standings of the current season (`rankedStandings`), with the league each place would get if the season
// ended now, and the lowest place and the MMR of each league: what the ladder shows. Made of `CurrentSeason`.
struct CurrentStandings {
    std::int32_t seasonId{};
    std::vector<SeasonStanding> ranked; // by place
    std::vector<League> leagues; // of `ranked`, in its order
    StringMap<std::size_t> indexByPlayer; // in `ranked`
    std::vector<LeagueCutoff> cutoffs; // the lowest league first, Bronze left out
    std::chrono::steady_clock::time_point madeAt;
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
            if (isPracticeGame(game) or seasonIdByGameId(data, game.id()) != result.id) { continue; }
            it->second.mmr += game.mmr();
            it->second.games.push_back(g);
        }
    }
    return result;
}

// What goes to the disk with one write: the changes made since the previous one. The writer marks the write as
// written, and the store keeps it until it learns how it went: the changes of a write that failed, or whose result
// never came back (the stop of the server cuts it off), are written again.
struct StoreWrite {
    std::vector<StoreChange> changes;
    std::atomic_bool isWritten;
};

using StoreWritePtr = std::shared_ptr<StoreWrite>;

struct PendingUserGameDelta {
    bool userRemoved{};
    std::map<std::int32_t, std::optional<UserGame>> games;
};

// Writes the changes, all of them or none: for the writer thread, one write at a time
inline auto writeStoreChanges(const fs::path& path, StoreDatabase& db, StoreWrite& write) -> bool
{
    const auto isWritten = db.write(path, write.changes);
    write.isWritten = isWritten;
    return isWritten;
}

// This is the seam for an external storage.
//
// On the disk the data is an SQLite database (see database.hpp). The server changes the data only through the
// functions of the store that record the change (`recordUserGame`, `recordDeal`, `addAuthToken`, `revokeAuthToken`,
// `addUser`, `acceptTerms`, `removeUser`, `requestFriend`, `answerFriendRequest`, `cancelFriendRequest`,
// `removeFriendship`, `renameUser`, `changePassword`, `setAvatar`, `setHiddenFromLadder`, and the ones of the
// administrators: `setAdmin`, `setSubscription`, `setTermsAccepted`, `setBan`, `revokeAuthTokens`, `setPassword`,
// `makeFriends`, `voidGame`, `startSeason`; and `startLogin`, `endLogin`, `setLastSeen`, `recordEvent`): what is
// changed in `data` directly never gets to the disk. So saving costs as much as what has changed, not as much as
// everything ever played.
struct GameStore {
    GameStore() = default;
    explicit GameStore(fs::path dataPath)
        : path{std::move(dataPath)}
    { load(); }

    // Reads what the server keeps in its memory from the database: at startup
    auto load() -> void
    {
        auto stored = db->load(path);
        data = std::move(stored.data);
        // the games are not in the data: the latest one may be known to the database only
        gameId = std::max(lastGameId(data), stored.lastGameId);
        loginId = stored.lastLoginId;
        eventId = stored.lastEventId;
        // the finished seasons are not in the data either: their awards are made of what the players made in them
        auto awards = std::map<PlayerId, SeasonAwards>{};
        for (const auto& [seasonId, totals] : stored.finishedSeasons) {
            auto finishedStandings = std::vector<SeasonStanding>{};
            for (const auto& total : totals) {
                const auto user = findUser(total.playerId);
                if (not user) { continue; }
                finishedStandings.push_back(
                    {.playerId = total.playerId,
                     .playerName = std::string{data.users(*user).player_name()},
                     .mmr = total.mmr,
                     .games = total.games,
                     .place = 0});
            }
            addSeasonAwards(awards, seasonId, std::move(finishedStandings));
        }
        seasonAwards = std::move(awards);
        seasonAwardsKey = seasonsKey(data);
        season.reset();
        incomingRequests.reset();
        prepareSeasons();
        lastAvatarVersion = 0;
        for (const auto& user : data.users()) {
            lastAvatarVersion = std::max(lastAvatarVersion, user.avatar_version());
        }
        loadedLiveState = std::move(stored.liveState);
    }

    // Game IDs are unique and grow across all the tables: a season is a range of them
    [[nodiscard]] auto nextGameId() -> std::int32_t
    { return ++gameId; }

    // The data has changed: it is written later, in the background, see `onSave`
    auto save() -> void
    {
        if (not isDirty) { return; } // nothing is recorded, or the server runs without a database
        if (onSave) { onSave(); }
    }

    // What to write: from now on the data counts as saved, until it changes again or the write fails.
    // One write at a time: the previous one is over.
    [[nodiscard]] auto takeChanges() -> StoreWritePtr
    {
        onWritten(); // a write whose result never came back
        isDirty = false;
        writing = std::make_shared<StoreWrite>();
        writing->changes = std::exchange(pendingChanges, {});
        return writing;
    }

    // The write taken with `takeChanges` is over
    auto onWritten() -> void
    {
        const auto write = std::exchange(writing, nullptr);
        if (not write or write->isWritten or std::empty(write->changes)) { return; }
        // the next write retries, the changes stay in their order
        pendingChanges.insert(
            std::begin(pendingChanges),
            std::make_move_iterator(std::begin(write->changes)),
            std::make_move_iterator(std::end(write->changes)));
        isDirty = true;
    }

    auto saveLiveState(std::string bytes) -> void
    { recordChange(LiveStateSaved{.data = std::move(bytes)}); }

    auto clearLiveState() -> void
    { recordChange(LiveStateCleared{}); }

    // Writes the changes now, and empties the write-ahead log into the database file
    auto flush() -> bool
    {
        if (std::empty(path)) { return true; }
        const auto write = takeChanges();
        const auto isWritten = writeStoreChanges(path, *db, *write);
        onWritten();
        if (isWritten) { db->checkpoint(path); }
        return isWritten;
    }

    auto addAuthToken(const PlayerIdView playerId, std::string serverAuthToken) -> void
    {
        recordChange(AuthTokenAdded{.playerId = PlayerId{playerId}, .authToken = serverAuthToken});
        pref::addAuthToken(*this, playerId, std::move(serverAuthToken));
    }

    auto revokeAuthToken(const PlayerIdView playerId, const std::string_view serverAuthToken) -> void
    {
        pref::revokeAuthToken(*this, playerId, serverAuthToken);
        recordChange(AuthTokenRevoked{.playerId = PlayerId{playerId}, .authToken = std::string{serverAuthToken}});
    }

    // A player has signed up: a new user, as `pref-cli add --user` makes one, with a name nobody has in any case, and
    // with the terms of use accepted (the sign-up shows them first); or an administrator has made one, who is asked to
    // accept them at the first login. Returns the ID of the user, nothing when the name is taken (`isNameTaken`).
    [[nodiscard]] auto addUser(
        const PlayerNameView playerName, std::string passwordHash, const bool termsAccepted = true)
        -> std::optional<PlayerId>
    {
        if (isNameTaken(playerName)) { return std::nullopt; }
        const auto created = nowInSec();
        // the season as it is, before the user: it is kept up to date rather than made again of all the users
        auto* current = season ? &currentSeason() : nullptr;
        auto& user = *data.add_users();
        user.set_player_id(generateUuid());
        user.set_player_name(std::string{playerName});
        user.set_password(passwordHash);
        user.set_terms_accepted(termsAccepted);
        user.set_created(created);
        auto playerId = PlayerId{user.player_id()};
        if (current != nullptr) {
            current->players.try_emplace(
                playerId, CurrentSeason::Player{.user = data.users_size() - 1, .mmr = 0, .games = {}});
            current->usersCount = data.users_size();
        }
        recordChange(
            UserAdded{
                .playerId = playerId,
                .playerName = PlayerName{playerName},
                .passwordHash = std::move(passwordHash),
                .created = created,
                .termsAccepted = termsAccepted});
        return playerId;
    }

    // The user has read and accepted the terms of use, at a login: they aren't asked again
    auto acceptTerms(const PlayerIdView playerId) -> void
    { std::ignore = setTermsAccepted(playerId, true); }

    // Whether the user has accepted the terms of use: not, and they are asked at the next login. Returns whether there
    // is such a user.
    [[nodiscard]] auto setTermsAccepted(const PlayerIdView playerId, const bool accepted) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        if (user->terms_accepted() == accepted) { return true; }
        user->set_terms_accepted(accepted);
        recordChange(TermsChanged{.playerId = PlayerId{playerId}, .accepted = accepted});
        return true;
    }

    // The user is an administrator, or isn't. Returns whether there is such a user.
    [[nodiscard]] auto setAdmin(const PlayerIdView playerId, const bool admin) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        if (user->admin() == admin) { return true; }
        user->set_admin(admin);
        recordChange(AdminChanged{.playerId = PlayerId{playerId}, .admin = admin});
        return true;
    }

    // The user has a subscription, or hasn't. Returns whether there is such a user.
    [[nodiscard]] auto setSubscription(const PlayerIdView playerId, const bool subscription) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        if (user->subscription() == subscription) { return true; }
        user->set_subscription(subscription);
        recordChange(SubscriptionChanged{.playerId = PlayerId{playerId}, .subscription = subscription});
        return true;
    }

    // The user is left out of the ladder of the others, or is in it. Returns whether there is such a user.
    [[nodiscard]] auto setHiddenFromLadder(const PlayerIdView playerId, const bool hidden) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        if (user->hidden_from_ladder() == hidden) { return true; }
        user->set_hidden_from_ladder(hidden);
        recordChange(LadderVisibilityChanged{.playerId = PlayerId{playerId}, .hidden = hidden});
        return true;
    }

    // The user is banned until a time (0: for good), with the reason, or isn't (`banned` false: the time and the reason
    // go). Returns whether there is such a user.
    [[nodiscard]] auto setBan(
        const PlayerIdView playerId, const bool banned, const std::int64_t until = 0, std::string reason = {}) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        const auto bannedUntil = banned ? until : std::int64_t{};
        if (not banned) { reason.clear(); }
        if (user->banned() == banned and user->banned_until() == bannedUntil and user->ban_reason() == reason) {
            return true;
        }
        user->set_banned(banned);
        user->set_banned_until(bannedUntil);
        user->set_ban_reason(reason);
        recordChange(
            BanChanged{
                .playerId = PlayerId{playerId}, .banned = banned, .until = bannedUntil, .reason = std::move(reason)});
        return true;
    }

    // The latest session of the user has ended
    auto setLastSeen(const PlayerIdView playerId, const std::int64_t time) -> void
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr or user->last_seen() == time) { return; }
        user->set_last_seen(time);
        recordChange(LastSeenChanged{.playerId = PlayerId{playerId}, .time = time});
    }

    // Every token of the user goes: they log in with the password everywhere. Returns whether there is such a user.
    [[nodiscard]] auto revokeAuthTokens(const PlayerIdView playerId) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        if (std::empty(user->auth_tokens())) { return true; }
        user->clear_auth_tokens();
        recordChange(AuthTokensRevoked{.playerId = PlayerId{playerId}});
        return true;
    }

    // An administrator gives the user a new password (its hash): every token of theirs goes. Returns whether there is
    // such a user.
    [[nodiscard]] auto setPassword(const PlayerIdView playerId, std::string passwordHash) -> bool
    {
        auto* user = mutableUser(playerId);
        if (user == nullptr) { return false; }
        user->set_password(passwordHash);
        user->clear_auth_tokens();
        recordChange(PasswordSet{.playerId = PlayerId{playerId}, .passwordHash = std::move(passwordHash)});
        return true;
    }

    // Friends on both sides at once, as `pref-cli add --friend` makes them: the requests between them, either way, are
    // answered. Returns whether both users are there and aren't the same one.
    [[nodiscard]] auto makeFriends(const PlayerIdView playerId, const PlayerIdView friendId) -> bool
    {
        if (playerId == friendId or not findUser(playerId) or not findUser(friendId)) { return false; }
        addFriendship(playerId, friendId);
        return true;
    }

    // The game doesn't count anymore for whoever played it (the deals stay): only a game of the current season, which
    // is all the server has of the games. Returns the players who had it.
    [[nodiscard]] auto voidGame(const std::int32_t id) -> std::vector<PlayerId>
    {
        auto result = std::vector<PlayerId>{};
        if (seasonIdByGameId(data, id) != currentSeason().id) { return result; }
        for (auto& user : *data.mutable_users()) {
            auto& games = *user.mutable_games();
            const auto it = rng::find(games, id, &UserGame::id);
            if (it == rng::end(games)) { continue; }
            games.erase(it);
            result.emplace_back(user.player_id());
            recordChange(UserGameRemoved{.playerId = PlayerId{user.player_id()}, .gameId = id});
        }
        if (not std::empty(result)) { season.reset(); } // the positions of the games have changed
        return result;
    }

    // The current season is finished and the next one starts with the next game: everyone begins from zero MMR. The
    // awards of the finished season are added to the others, of what the memory has of it: the server has nothing of
    // the seasons before, it can't make them again. Its games go from the memory, as after a start of the server,
    // which reads the current season only. No game may be on meanwhile: one that has started would be of the finished
    // season. Returns the new season, nothing when the current one has no games (as `pref-cli add --season`).
    auto startSeason(const std::int64_t now) -> std::optional<Season>
    {
        std::ignore = finishedSeasonAwards(); // the awards as they are, before the season is added
        const auto finishedId = currentSeason().id;
        auto finishedStandings = std::vector<SeasonStanding>{};
        for (const auto& [playerId, player] : currentSeason().players) {
            if (std::empty(player.games)) { continue; }
            finishedStandings.push_back(
                {.playerId = playerId,
                 .playerName = PlayerName{data.users(player.user).player_name()},
                 .mmr = player.mmr,
                 .games = static_cast<std::int32_t>(std::size(player.games)),
                 .place = 0});
        }
        if (std::empty(finishedStandings)) { return std::nullopt; }
        if (std::empty(data.seasons())) {
            // everything played so far is the season #1, as with `startNewSeason`
            auto& first = *data.add_seasons();
            first.set_id(FirstSeasonId);
            first.set_started(firstGameTimestamp(data).value_or(now));
            first.set_first_game_id(1);
            recordChange(
                SeasonAdded{.id = first.id(), .started = first.started(), .firstGameId = first.first_game_id()});
        }
        auto& added = *data.add_seasons();
        added.set_id(finishedId + 1);
        added.set_started(now);
        added.set_first_game_id(gameId + 1);
        recordChange(SeasonAdded{.id = added.id(), .started = added.started(), .firstGameId = added.first_game_id()});
        auto result = added;
        addSeasonAwards(*seasonAwards, finishedId, std::move(finishedStandings));
        seasonAwardsKey = seasonsKey(data);
        for (auto& user : *data.mutable_users()) {
            auto& games = *user.mutable_games();
            games.erase(
                std::remove_if(
                    std::begin(games),
                    std::end(games),
                    [&](const UserGame& game) { return seasonIdByGameId(data, game.id()) != result.id(); }),
                std::end(games));
        }
        season.reset();
        return result;
    }

    // A session of a player has started (a connection that has logged in): written, not kept. Returns its ID, for
    // its end.
    [[nodiscard]] auto startLogin(
        const PlayerIdView playerId, std::string kind, std::string client, std::string clientVersion) -> std::int64_t
    {
        const auto id = ++loginId;
        recordChange(
            LoginStarted{
                .id = id,
                .playerId = PlayerId{playerId},
                .started = nowInSec(),
                .kind = std::move(kind),
                .client = std::move(client),
                .clientVersion = std::move(clientVersion)});
        return id;
    }

    // The session has ended, after that many seconds: the user was last seen now
    auto endLogin(const std::int64_t id, const PlayerIdView playerId, const std::int64_t duration) -> void
    {
        recordChange(LoginEnded{.id = id, .duration = duration});
        setLastSeen(playerId, nowInSec());
    }

    // Something has happened to an account or to the server: written, not kept. It is given its ID, and the time
    // when it has none. Returns the ID.
    auto recordEvent(EventAdded event) -> std::int64_t
    {
        event.id = ++eventId;
        if (event.time == 0) { event.time = nowInSec(); }
        const auto id = event.id;
        recordChange(std::move(event));
        return id;
    }

    // The user has deleted their account: they, their tokens, both sides of their friendships, their friend requests
    // (sent and got) and their games are gone (the deals stay, naming no user). The index of the users, the one of the
    // friend requests and the current season are made anew, of fewer users. Of the awards of the finished seasons
    // only theirs go: the places of the others move up at the next start, when the awards are made again of the
    // database. Returns whether there was such a user.
    auto removeUser(const PlayerIdView playerId) -> bool
    {
        const auto user = findUser(playerId);
        if (not user) { return false; }
        auto& users = *data.mutable_users();
        users.erase(std::next(std::begin(users), *user));
        removeFromAllFriends(data, playerId);
        incomingRequests.reset();
        if (seasonAwards) { seasonAwards->erase(PlayerId{playerId}); }
        avatarImages.erase(PlayerId{playerId});
        recordChange(UserRemoved{.playerId = PlayerId{playerId}});
        return true;
    }

    // The player asks another one to be friends (FriendRequest): the request waits for the answer of the other one.
    // When the other one has asked already, they are friends at once (`FRIEND_REQUEST_ACCEPTED`). With any other error
    // nothing changes.
    [[nodiscard]] auto requestFriend(const PlayerIdView playerId, const PlayerIdView toId) -> FriendRequestError
    {
        if (playerId == toId) { return FriendRequestError::FRIEND_REQUEST_SELF; }
        const auto user = findUser(playerId);
        const auto toUser = findUser(toId);
        if (not user or not toUser) { return FriendRequestError::FRIEND_REQUEST_NOT_FOUND; }
        if (rng::contains(data.users(*user).friends(), toId)) {
            return FriendRequestError::FRIEND_REQUEST_ALREADY_FRIENDS;
        }
        if (hasFriendRequest(data.users(*toUser), playerId)) {
            addFriendship(playerId, toId);
            return FriendRequestError::FRIEND_REQUEST_ACCEPTED;
        }
        if (hasFriendRequest(data.users(*user), toId)) { return FriendRequestError::FRIEND_REQUEST_ALREADY_SENT; }
        if (std::cmp_greater_equal(data.users(*user).friend_requests_size(), MaxPendingFriendRequests)) {
            return FriendRequestError::FRIEND_REQUEST_TOO_MANY;
        }
        auto& index = incoming(); // made of the data before the request is in it
        data.mutable_users(*user)->add_friend_requests(std::string{toId});
        index[PlayerId{toId}].push_back(PlayerId{playerId});
        recordChange(FriendRequestAdded{.playerId = PlayerId{playerId}, .toId = PlayerId{toId}});
        return FriendRequestError::FRIEND_REQUEST_OK;
    }

    // The player accepts the friend request of another one, and they are friends, or declines it, and it is gone.
    // Returns whether there was such a request.
    auto answerFriendRequest(const PlayerIdView playerId, const PlayerIdView fromId, const bool accept) -> bool
    {
        const auto from = findUser(fromId);
        if (not findUser(playerId) or not from or not hasFriendRequest(data.users(*from), playerId)) { return false; }
        if (accept) {
            addFriendship(fromId, playerId);
        } else {
            removeFriendRequest(fromId, playerId);
        }
        return true;
    }

    // The player withdraws their friend request. Returns whether there was one.
    auto cancelFriendRequest(const PlayerIdView playerId, const PlayerIdView toId) -> bool
    {
        const auto user = findUser(playerId);
        if (not user or not hasFriendRequest(data.users(*user), toId)) { return false; }
        removeFriendRequest(playerId, toId);
        return true;
    }

    // The two aren't friends anymore, on both sides at once: the other one isn't asked. Returns whether they were.
    auto removeFriendship(const PlayerIdView playerId, const PlayerIdView friendId) -> bool
    {
        auto removed = false;
        for (const auto& [id, other] : {std::pair{playerId, friendId}, std::pair{friendId, playerId}}) {
            if (const auto user = findUser(id)) { removed = eraseFriend(*data.mutable_users(*user), other) or removed; }
        }
        if (removed) {
            recordChange(FriendshipRemoved{.playerId = PlayerId{playerId}, .friendId = PlayerId{friendId}});
        }
        return removed;
    }

    // Who has asked the player to be friends and waits for the answer: the other side of `User.friend_requests`
    [[nodiscard]] auto incomingFriendRequests(const PlayerIdView playerId) const -> const std::vector<PlayerId>&
    {
        static const auto none = std::vector<PlayerId>{};
        const auto& index = incoming();
        const auto it = index.find(playerId);
        return it != std::end(index) ? it->second : none;
    }

    // The user has a new name, which they log in with from now on: one that no other user has in any case (see
    // `foldPlayerName`), their own one in another case included. Returns whether the user has that name now.
    [[nodiscard]] auto renameUser(const PlayerIdView playerId, const PlayerNameView playerName) -> bool
    {
        const auto user = findUser(playerId);
        if (not user or isNameTakenByOther(*user, playerName)) { return false; }
        auto& renamed = *data.mutable_users(*user);
        if (renamed.player_name() == playerName) { return true; }
        renamed.set_player_name(std::string{playerName});
        // the index has the user by the old name: a rename is rare, the index is made anew with the next lookup
        userIndex.reset();
        recordChange(UserRenamed{.playerId = PlayerId{playerId}, .playerName = PlayerName{playerName}});
        return true;
    }

    // The user has a new password (its hash), and the token is the only one they have from now on: the other devices
    // and Prefbuff log in again. `checkedHash` is the hash the current password was checked against: when it isn't the
    // one of the user anymore (the password has been changed meanwhile), nothing changes. Returns whether it has.
    [[nodiscard]] auto changePassword(
        const PlayerIdView playerId,
        const std::string_view checkedHash,
        std::string passwordHash,
        std::string serverAuthToken) -> bool
    {
        const auto user = findUser(playerId);
        if (not user or data.users(*user).password() != checkedHash) { return false; }
        auto& changed = *data.mutable_users(*user);
        changed.set_password(passwordHash);
        changed.clear_auth_tokens();
        changed.add_auth_tokens(serverAuthToken);
        recordChange(
            PasswordChanged{
                .playerId = PlayerId{playerId},
                .passwordHash = std::move(passwordHash),
                .authToken = std::move(serverAuthToken)});
        return true;
    }

    // The user has a new picture, a PNG (see `isValidAvatarPng`), or none when it is empty. Returns its version (0 for
    // none), nothing when there is no such user. Only the version stays in the memory, with the user: the picture goes
    // to the database, which it is read from when it is asked for (`pendingAvatar`, `StoreDatabase::readAvatars`). A
    // store without a database keeps it.
    [[nodiscard]] auto setAvatar(const PlayerIdView playerId, std::string image) -> std::optional<AvatarVersion>
    {
        const auto user = findUser(playerId);
        if (not user) { return std::nullopt; }
        auto& changed = *data.mutable_users(*user);
        if (std::empty(image) and changed.avatar_version() == 0) { return AvatarVersion{}; } // there is none
        const auto version = std::empty(image) ? AvatarVersion{} : nextAvatarVersion();
        changed.set_avatar_version(version);
        if (std::empty(path)) {
            if (version == 0) {
                avatarImages.erase(PlayerId{playerId});
            } else {
                avatarImages.insert_or_assign(PlayerId{playerId}, std::move(image));
            }
            return version;
        }
        recordChange(AvatarChanged{.playerId = PlayerId{playerId}, .version = version, .image = std::move(image)});
        return version;
    }

    // The picture of the user as the memory has it: of a change that isn't written yet (the latest one), or, without a
    // database, the picture itself. Nothing when it is to be read from the database.
    [[nodiscard]] auto pendingAvatar(const PlayerIdView playerId) const -> std::optional<Avatar>
    {
        const auto makeAvatar = [&](const AvatarVersion version, std::string image) {
            auto result = Avatar{};
            result.set_player_id(std::string{playerId});
            result.set_version(version);
            result.set_image(std::move(image));
            return result;
        };
        if (std::empty(path)) {
            const auto user = findUser(playerId);
            const auto it = avatarImages.find(playerId);
            if (not user or it == std::end(avatarImages)) { return makeAvatar(AvatarVersion{}, {}); }
            return makeAvatar(data.users(*user).avatar_version(), it->second);
        }
        const auto latest = [&](const std::vector<StoreChange>& changes) -> std::optional<Avatar> {
            for (const auto& change : changes | rv::reverse) {
                if (const auto* avatar = std::get_if<AvatarChanged>(&change);
                    avatar != nullptr and avatar->playerId == playerId) {
                    return makeAvatar(avatar->version, avatar->image);
                }
                if (const auto* removed = std::get_if<UserRemoved>(&change);
                    removed != nullptr and removed->playerId == playerId) {
                    return makeAvatar(AvatarVersion{}, {});
                }
            }
            return std::nullopt;
        };
        // the changes not taken yet are later than the ones of the write on its way
        if (auto avatar = latest(pendingChanges)) { return avatar; }
        return writing ? latest(writing->changes) : std::nullopt;
    }

    // The deal of the game (see `makeDeal`) is over: it goes to the disk only, the data doesn't have the deals
    auto recordDeal(const std::int32_t dealGameId, const Deal& deal) -> void
    {
        if (std::empty(path)) { return; }
        recordChange(DealChange{.gameId = dealGameId, .dealId = deal.id(), .deal = deal.SerializeAsString()});
    }

    // The awards of the finished seasons. They change only with the seasons, so they are computed once: when the
    // store is loaded, from the database; when the seasons are changed in the memory, which tests do with the whole
    // data there (pref-cli changes them in the database, while the server is stopped), from the data.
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

    [[nodiscard]] auto currentSeasonGameCount(const PlayerIdView playerId) -> std::int32_t
    {
        const auto* player = currentSeasonPlayer(playerId);
        return player ? static_cast<std::int32_t>(std::ssize(player->games)) : 0;
    }

    // The standings of everyone in the current season. Made again when they are older than `refresh` (a ranking of all
    // the players of the season: the deals of every table change it, and nobody needs it to the deal), or the season,
    // or the users, have changed.
    [[nodiscard]] auto currentStandings(const std::chrono::steady_clock::duration refresh) -> const CurrentStandings&
    {
        const auto& current = currentSeason();
        const auto now = std::chrono::steady_clock::now();
        if (standings and standings->seasonId == current.id and now - standings->madeAt < refresh) {
            return *standings;
        }
        auto all = std::vector<SeasonStanding>{};
        all.reserve(std::size(current.players));
        for (const auto& [playerId, player] : current.players) {
            if (std::empty(player.games)) { continue; }
            all.push_back(
                SeasonStanding{
                    .playerId = playerId,
                    .playerName = PlayerName{data.users(player.user).player_name()},
                    .mmr = player.mmr,
                    .games = static_cast<std::int32_t>(std::ssize(player.games)),
                    .place = 0});
        }
        auto result = CurrentStandings{
            .seasonId = current.id,
            .ranked = rankedStandings(std::move(all)),
            .leagues = {},
            .indexByPlayer = {},
            .cutoffs = {},
            .madeAt = now};
        const auto count = static_cast<std::int32_t>(std::ssize(result.ranked));
        const auto isLevel = count > 0 and result.ranked.front().mmr == result.ranked.back().mmr;
        auto lastPlaces = std::map<League, std::size_t>{}; // the last index of each league
        for (auto i = 0uz; i < std::size(result.ranked); ++i) {
            const auto& standing = result.ranked[i];
            const auto league = isLevel ? LEAGUE_BRONZE : leagueForPlace(standing.place, count);
            result.leagues.push_back(league);
            result.indexByPlayer.emplace(standing.playerId, i);
            lastPlaces.insert_or_assign(league, i);
        }
        for (const auto& [league, i] : lastPlaces) {
            if (league == LEAGUE_BRONZE) { continue; }
            auto& cutoff = result.cutoffs.emplace_back();
            cutoff.set_league(league);
            cutoff.set_place(static_cast<std::int32_t>(i + 1));
            cutoff.set_mmr(result.ranked[i].mmr);
        }
        standings = std::move(result);
        return *standings;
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

    // Changes to `user_games` of `playerId` and `scope` that may not be on the disk yet (`writing` and
    // `pendingChanges`).
    [[nodiscard]] auto pendingUserGameDelta(const PlayerIdView playerId, const UserGamesScope scope) const
        -> PendingUserGameDelta
    {
        auto delta = PendingUserGameDelta{};
        const auto wantPractice = scope == UserGamesScope::USER_GAMES_PRACTICE;
        const auto apply = [&](const std::vector<StoreChange>& changes) {
            for (const auto& change : changes) {
                if (const auto* removed = std::get_if<UserRemoved>(&change);
                    removed != nullptr and removed->playerId == playerId) {
                    delta.userRemoved = true;
                    delta.games.clear();
                } else if (
                    const auto* gameChange = std::get_if<UserGameChange>(&change); gameChange != nullptr
                    and gameChange->playerId == playerId
                    and isPracticeGame(gameChange->game) == wantPractice) {
                    delta.games.insert_or_assign(gameChange->game.id(), gameChange->game);
                } else if (
                    const auto* gameRemoved = std::get_if<UserGameRemoved>(&change);
                    gameRemoved != nullptr and gameRemoved->playerId == playerId) {
                    delta.games.insert_or_assign(gameRemoved->gameId, std::nullopt);
                }
            }
        };
        if (writing) { apply(writing->changes); }
        apply(pendingChanges);
        return delta;
    }

    // Fallback when running without a database path (`std::empty(path)`): read directly from in-memory `User.games`.
    [[nodiscard]] auto inMemoryUserGames(const PlayerIdView playerId, const UserGamesScope scope) const -> UserGames
    {
        auto result = UserGames{};
        result.set_scope(scope);
        const auto user = findUser(playerId);
        if (not user) { return result; }
        const auto wantPractice = scope == UserGamesScope::USER_GAMES_PRACTICE;
        auto byId = std::map<std::int32_t, UserGame>{};
        for (const auto& game : data.users(*user).games()) {
            if (isPracticeGame(game) == wantPractice) { byId.emplace(game.id(), game); }
        }
        for (auto& [_, game] : byId) { *result.add_games() = std::move(game); }
        return result;
    }

    // The game of the player in the current season, as it is now: a game that is being played is the latest one of
    // its players, the first one looked at, so finding it doesn't take longer as the season goes
    [[nodiscard]] auto currentSeasonGame(const PlayerIdView playerId, const std::int32_t id) -> const UserGame*
    {
        auto* player = currentSeasonPlayer(playerId);
        if (not player) { return nullptr; }
        const auto& games = data.users(player->user).games();
        if (seasonIdByGameId(data, id) != currentSeason().id) {
            // not a game the server plays: a new game gets an ID of the current season
            const auto it = rng::find(games, id, &UserGame::id);
            return it != rng::end(games) ? &*it : nullptr;
        }
        const auto g = currentSeasonGameIndex(*player, id);
        return g ? &games.Get(*g) : nullptr;
    }

    // As addOrUpdateUserGame, keeping the current season up to date
    auto recordUserGame(const PlayerIdView playerId, const UserGame& newGame) -> void
    {
        const auto* game = updateUserGame(playerId, newGame);
        if (not game or std::empty(path)) { return; }
        recordChange(UserGameChange{.playerId = PlayerId{playerId}, .game = *game});
    }

    // A game against bots goes to the disk only, as the deals do: it is of no season, and the server has no use of it
    // in its memory (it is never read back, see `readGameData`). The game is written as a whole, each time. Nothing
    // is written for a player who isn't a user (a bot) or who has deleted their account.
    auto recordPracticeUserGame(const PlayerIdView playerId, const UserGame& game) -> void
    {
        assert(isPracticeGame(game));
        if (std::empty(path) or not findUser(playerId)) { return; }
        recordChange(UserGameChange{.playerId = PlayerId{playerId}, .game = game});
    }

    // The position of the user in GameData.users, see `userByPlayerId`
    [[nodiscard]] auto findUser(const PlayerIdView playerId) const -> std::optional<int>
    { return userIndex.byPlayerId(data, playerId); }

    [[nodiscard]] auto findUserByName(const PlayerNameView playerName) const -> std::optional<int>
    { return userIndex.byPlayerName(data, playerName); }

    // A name a player can't sign up with: there is a user with it, in any case (see `foldPlayerName`)
    [[nodiscard]] auto isNameTaken(const PlayerNameView playerName) const -> bool
    { return userIndex.byFoldedName(data, playerName).has_value(); }

    // A name the user (in GameData.users) can't take: another user has it, in any case
    [[nodiscard]] auto isNameTakenByOther(const int user, const PlayerNameView playerName) const -> bool
    {
        const auto first = userIndex.byFoldedName(data, playerName);
        if (not first) { return false; }
        if (*first != user) { return true; }
        // the user is the first one with the name: users made with pref-cli may differ in the case only
        const auto folded = foldPlayerName(playerName);
        for (auto u = user + 1; u < data.users_size(); ++u) {
            if (foldPlayerName(data.users(u).player_name()) == folded) { return true; }
        }
        return false;
    }

    fs::path path;
    std::shared_ptr<StoreDatabase> db = std::make_shared<StoreDatabase>();
    GameData data;
    std::int32_t gameId{}; // the last one given out
    std::int64_t loginId{}; // the last ID of a session given out
    std::int64_t eventId{}; // the last ID of an event given out
    bool isDirty{}; // there are changes to write
    std::vector<StoreChange> pendingChanges; // the changes not written yet, in their order
    StoreWritePtr writing; // the write on its way
    std::function<void()> onSave; // schedules the write
    std::optional<std::map<PlayerId, SeasonAwards>> seasonAwards;
    SeasonsKey seasonAwardsKey;
    std::optional<CurrentSeason> season;
    std::optional<CurrentStandings> standings;
    mutable UserIndex userIndex; // a cache: it doesn't change the data
    // Who has asked each user to be friends (see `incomingFriendRequests`), so that the requests a player has got are
    // found without a scan of all the users. Made of the data when it is first needed, made anew when the users are
    // loaded or one of them is removed, and kept up to date by the functions of the store that change the requests,
    // which are the only ones that do: a request put into `data` directly isn't seen here.
    mutable std::optional<StringMap<std::vector<PlayerId>>> incomingRequests;
    AvatarVersion lastAvatarVersion{}; // the latest version of a picture given out, or of the database
    StringMap<std::string> avatarImages; // the pictures of the users, when there is no database to keep them
    std::optional<std::string> loadedLiveState; // snapshot read at startup before clearing it

private:
    [[nodiscard]] auto mutableUser(const PlayerIdView playerId) -> User*
    {
        const auto user = findUser(playerId);
        return user ? data.mutable_users(*user) : nullptr;
    }

    // A version of a picture is never given twice, not even after a restart of the server or a picture removed: it is
    // the time (in seconds since 2026), unless that isn't more than the last one given out
    [[nodiscard]] auto nextAvatarVersion() -> AvatarVersion
    {
        static constexpr auto epoch = std::chrono::sys_days{std::chrono::January / 1 / 2026};
        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now() - epoch).count();
        lastAvatarVersion = std::max(lastAvatarVersion + 1, gsl::narrow_cast<AvatarVersion>(now));
        return lastAvatarVersion;
    }

    auto recordChange(StoreChange change) -> void
    {
        if (std::empty(path)) { return; } // the server runs without a database
        pendingChanges.push_back(std::move(change));
        isDirty = true;
    }

    [[nodiscard]] auto incoming() const -> StringMap<std::vector<PlayerId>>&
    {
        if (not incomingRequests) {
            auto& index = incomingRequests.emplace();
            for (const auto& user : data.users()) {
                for (const auto& toId : user.friend_requests()) { index[toId].push_back(PlayerId{user.player_id()}); }
            }
        }
        return *incomingRequests;
    }

    auto eraseIncoming(const PlayerIdView toId, const PlayerIdView fromId) -> void
    {
        auto& index = incoming();
        const auto it = index.find(toId);
        if (it == std::end(index)) { return; }
        std::erase(it->second, fromId);
        if (std::empty(it->second)) { index.erase(it); }
    }

    // Both users are there. They are friends on both sides, and the requests between them, either way, are answered.
    auto addFriendship(const PlayerIdView playerId, const PlayerIdView friendId) -> void
    {
        for (const auto& [id, other] : {std::pair{playerId, friendId}, std::pair{friendId, playerId}}) {
            const auto u = findUser(id);
            assert(u);
            // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
            auto& user = *data.mutable_users(*u);
            if (not rng::contains(user.friends(), other)) { user.add_friends(std::string{other}); }
            if (eraseFriendRequest(user, other)) { eraseIncoming(other, id); }
        }
        recordChange(FriendshipAdded{.playerId = PlayerId{playerId}, .friendId = PlayerId{friendId}});
    }

    // The user is there and has asked the other one
    auto removeFriendRequest(const PlayerIdView playerId, const PlayerIdView toId) -> void
    {
        const auto u = findUser(playerId);
        assert(u);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        eraseFriendRequest(*data.mutable_users(*u), toId);
        eraseIncoming(toId, playerId);
        recordChange(FriendRequestRemoved{.playerId = PlayerId{playerId}, .toId = PlayerId{toId}});
    }

    // Returns the game as it is now
    [[nodiscard]] auto updateUserGame(const PlayerIdView playerId, const UserGame& newGame) -> const UserGame*
    {
        auto* player = currentSeasonPlayer(playerId);
        if (not player) {
            PREF_W("error: {} not found", PREF_V(playerId));
            return nullptr;
        }
        if (seasonIdByGameId(data, newGame.id()) != currentSeason().id) {
            // nothing of the current season changes
            return &addOrUpdateUserGame(*data.mutable_users(player->user), newGame);
        }
        auto& games = *data.mutable_users(player->user)->mutable_games();
        if (const auto known = currentSeasonGameIndex(*player, newGame.id())) {
            auto& game = *games.Mutable(*known);
            player->mmr -= game.mmr();
            game.MergeFrom(newGame);
            player->mmr += game.mmr();
            return &game;
        }
        auto& game = *games.Add();
        game = newGame;
        player->mmr += newGame.mmr();
        player->games.push_back(games.size() - 1);
        return &game;
    }

    // Where the game is in User.games. A game is recorded when it starts and updated after each deal: it is one of
    // the latest, so they are looked at first.
    [[nodiscard]] auto currentSeasonGameIndex(const CurrentSeason::Player& player, const std::int32_t id) const
        -> std::optional<int>
    {
        const auto& games = data.users(player.user).games();
        const auto latestFirst = player.games | rv::reverse;
        const auto known = rng::find_if(latestFirst, [&](const int g) { return games.Get(g).id() == id; });
        return known != rng::end(latestFirst) ? std::optional{*known} : std::nullopt;
    }

    [[nodiscard]] auto currentSeason() -> CurrentSeason&
    {
        if (not season or season->seasons != seasonsKey(data) or season->usersCount != data.users_size()) {
            season = makeCurrentSeason(data);
            standings.reset();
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
