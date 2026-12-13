// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "auth.hpp"
#include "common/common.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"
#include "game_data.hpp"

#include <docopt/docopt.h>
#include <range/v3/all.hpp>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pref {
namespace {

constexpr std::string_view Usage = R"(
Preferans CLI

Usage:
  pref-cli <path> add --user <name> <password>
  pref-cli <path> add --friend <id> <friend>...
  pref-cli <path> add --season
  pref-cli <path> add --subscription <id>...
  pref-cli <path> add --terms <id>...
  pref-cli <path> add --admin <id>...
  pref-cli <path> add --ban <id>... [--until=<date>] [--reason=<text>]
  pref-cli <path> show --users
  pref-cli <path> show --user <id>...
  pref-cli <path> show --games <id>...
  pref-cli <path> show --game <game>...
  pref-cli <path> show --tokens <id>...
  pref-cli <path> show --friends <id>...
  pref-cli <path> show --seasons
  pref-cli <path> remove --user <id>...
  pref-cli <path> remove --games <id>...
  pref-cli <path> remove --game <id> <game>...
  pref-cli <path> remove --tokens <id>...
  pref-cli <path> remove --tokens <id> (--token=<token>)...
  pref-cli <path> remove --friend <id> <friend>...
  pref-cli <path> remove --season
  pref-cli <path> remove --subscription <id>...
  pref-cli <path> remove --terms <id>...
  pref-cli <path> remove --admin <id>...
  pref-cli <path> remove --ban <id>...
  pref-cli (-h | --help)

A player ID (<id>, <friend>) can be abbreviated, as git abbreviates hashes: a unique prefix of 4 characters at least,
in any case (ea2e9ef0 for ea2e9ef0-27aa-47d1-94ca-a7914952d1b5).

An administrator (--admin) logs in to Prefadmin (tools/prefadmin). A banned player (--ban) isn't logged in until the
date (YYYY-MM-DD, the start of that day), or ever without one.
)";

// Where a command takes several values (`<id>...`), it does the same for each of them, and the changes of all go in
// one transaction. Every value is checked first: when any of them isn't found or isn't valid, the command names all
// such values, changes and shows nothing, and fails. A value given twice counts once.

constexpr auto LogOnNone
    = [](const PlayerIdView playerId) { return OnNone([playerId] { PREF_W("{} not found", PREF_V(playerId)); }); };

// The league of the latest finished season the user was ranked in, with the seasons they won: "Gold, champion x2",
// "Champion x2"
[[nodiscard]] auto formatAwards(const std::map<PlayerId, SeasonAwards>& awards, const PlayerIdView playerId)
    -> std::string
{
    const auto it = awards.find(PlayerId{playerId});
    if (it == std::end(awards)) { return {}; }
    const auto titles = championTitles(it->second);
    const auto latest = latestLeague(it->second);
    if (titles == 0 or (titles == 1 and latest == LEAGUE_CHAMPION)) { return std::string{leagueName(latest)}; }
    if (latest == LEAGUE_CHAMPION) { return fmt::format("{} x{}", leagueName(latest), titles); }
    return fmt::format("{}, champion x{}", leagueName(latest), titles);
}

// The MMR is of the current season, the leagues are of the finished ones
auto listUsers(const GameData& data) -> void
{
    auto nameWidth = std::size_t{};
    for (const auto& user : data.users()) { nameWidth = std::max(nameWidth, user.player_name().size()); }
    const auto season = currentSeasonId(data);
    const auto awards = seasonAwardsByPlayerId(data);
    rng::for_each(data.users(), [&](const auto& user) {
        const auto league = formatAwards(awards, user.player_id());
        std::println(
            "{} | {:<{}} | {:+d}{}{}",
            user.player_id(),
            user.player_name(),
            nameWidth,
            seasonMmr(data, user, season),
            std::empty(league) ? "" : fmt::format(" | {}", league),
            fmt::format(
                "{}{}{}",
                user.subscription() ? " | subscription" : "",
                user.admin() ? " | admin" : "",
                isBanned(user, localTimeSinceEpochInSec()) ? " | banned" : ""));
    });
}

// Everyone who played in the season, the best MMR first, with their league (of the current season, as it stands now):
// whoever has played a game in a season is ranked
auto printStandings(const std::vector<SeasonStanding>& standings) -> void
{
    auto nameWidth = std::size_t{};
    for (const auto& standing : standings) { nameWidth = std::max(nameWidth, std::size(standing.playerName)); }
    const auto leagues = seasonLeagues(rankedStandings(standings));
    for (const auto& standing : standings) {
        const auto it = leagues.find(standing.playerId);
        std::println(
            "  {}. {:<{}} | {:>+5} | {:>3} games | {}",
            standing.place,
            standing.playerName,
            nameWidth,
            standing.mmr,
            standing.games,
            it == std::end(leagues) ? std::string_view{"unranked"} : leagueName(it->second));
    }
}

// From the first game of the season to its last one and how long that is, the same as in Prefbuff;
// the current season lasts until now. Nothing for a season without games.
[[nodiscard]] auto formatSeasonDates(const GameData& data, const std::int32_t seasonId, const bool isCurrent)
    -> std::string
{
    const auto span = seasonGamesTimeSpan(data, seasonId);
    if (not span) { return {}; }
    const auto first = formatDate(span->first);
    if (isCurrent) {
        return fmt::format("since {} ({})", first, formatSeasonDuration(span->first, localTimeSinceEpochInSec()));
    }
    const auto last = formatDate(span->second);
    const auto dates = first == last ? first : fmt::format("{} - {}", first, last);
    return fmt::format("{} ({})", dates, formatSeasonDuration(span->first, span->second));
}

auto showSeasons(const GameData& data) -> void
{
    auto seasons = data.seasons() | rng::to_vector;
    // No season was ever started: everything belongs to the implicit season #1
    if (std::empty(seasons)) { seasons.emplace_back().set_id(FirstSeasonId); }
    for (auto i = 0uz; i < std::size(seasons); ++i) {
        const auto& season = seasons[i];
        const auto isCurrent = i + 1 == std::size(seasons);
        const auto dates = formatSeasonDates(data, season.id(), isCurrent);
        std::println(
            "Season {}{} | {}",
            season.id(),
            std::empty(dates) ? "" : fmt::format(" | {}", dates),
            isCurrent ? "current" : "finished");
        printStandings(seasonStandings(data, season.id()));
    }
}

// Whether the user is banned: until when, with the reason; a ban that has ended is no ban
[[nodiscard]] auto formatBan(const User& user) -> std::string
{
    if (not user.banned()) { return "no"; }
    const auto reason = std::empty(user.ban_reason()) ? std::string{} : fmt::format(", {}", user.ban_reason());
    if (user.banned_until() == 0) { return fmt::format("for good{}", reason); }
    if (not isBanned(user, localTimeSinceEpochInSec())) {
        return fmt::format("no (the ban ended {}{})", formatDate(user.banned_until()), reason);
    }
    return fmt::format("until {}{}", formatDate(user.banned_until()), reason);
}

auto showUser(const GameData& data, const PlayerIdView playerId) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([&data](const User& user) {
        std::println("Name:     {}", user.player_name());
        std::println("ID:       {}", user.player_id());
        std::println("Password: {}", user.password());
        std::println("Tokens:   {}", user.auth_tokens_size());
        std::println("Games:    {}", user.games_size());
        std::println("Friends:  {}", user.friends_size());
        std::println(
            "Friend requests: {} sent, {} received",
            user.friend_requests_size(),
            std::size(incomingFriendRequests(data, user.player_id())));
        std::println("Subscription: {}", user.subscription() ? "yes" : "no");
        std::println("Terms of use: {}", user.terms_accepted() ? "accepted" : "not accepted");
        const auto version = user.avatar_version();
        std::println("Avatar:   {}", version != 0 ? fmt::format("yes, version {}", version) : std::string{"no"});
        std::println("Admin:    {}", user.admin() ? "yes" : "no");
        std::println("Banned:   {}", formatBan(user));
        const auto formatWhen = [](const std::int64_t time) {
            return time != 0 ? fmt::format("{} {}", formatDate(time), formatTime(time)) : std::string{"unknown"};
        };
        std::println("Signed up: {}", formatWhen(user.created()));
        std::println("Last seen: {}", formatWhen(user.last_seen()));
    });
}

// The friends, then the friend requests that wait for an answer: the ones the player has got, and the ones they have
// sent, each marked so
auto showFriends(const GameData& data, const PlayerIdView playerId) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([&data, playerId](const User& user) {
        const auto print = [&data](const std::string_view id, const std::string_view mark) {
            const auto name = userByPlayerId(data, id)
                                  .transform([](const User& other) { return other.player_name(); })
                                  .value_or("<unknown>");
            std::println("{} | {}{}", id, name, mark);
        };
        for (const auto& friendId : user.friends()) { print(friendId, ""); }
        for (const auto& fromId : incomingFriendRequests(data, playerId)) { print(fromId, " | request received"); }
        for (const auto& toId : user.friend_requests()) { print(toId, " | request sent"); }
    });
}

auto showTokens(const GameData& data, const PlayerIdView playerId) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([](const User& user) {
        rng::for_each(user.auth_tokens(), [](const std::string_view token) { std::println("{}", token); });
    });
}

auto showGames(const GameData& data, const PlayerIdView playerId) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([&data](const User& user) {
        rng::for_each(user.games(), [&data](const UserGame& game) {
            std::println(
                "| S{:<2} | #{:<2} | {} {} | {} | {} | {:>+4} | {}/{}/{}",
                seasonIdByGameId(data, game.id()),
                game.id(),
                formatDate(game.timestamp()),
                formatTime(game.timestamp()),
                formatDuration(game.duration()),
                game.game_type() == GameType::RANKED_GAME         ? "Ranked"
                    : game.game_type() == GameType::PRACTICE_GAME ? "Practice"
                                                                  : "Unknown",
                game.mmr(),
                game.dump(),
                game.pool(),
                game.whists());
        });
    });
}

auto showGame(const GameData& data, const Game& game) -> void
{
    constexpr auto RedSuitAnsi = "\x1b[38;2;255;85;85m";
    constexpr auto AnsiReset = "\x1b[0m";
    const auto userNamesById = data.users()
        | rv::transform([](const User& user) { return std::pair{user.player_id(), user.player_name()}; })
        | rng::to<std::map<std::string, std::string>>;
    const auto cardCell = [RedSuitAnsi, AnsiReset](const std::string_view card) -> std::string {
        const auto rank = cardRank(card);
        const auto suit = cardSuit(card);
        const auto shortRank = [&]() -> std::string_view {
            if (rank == PREF_ACE) { return "A"; }
            if (rank == PREF_KING) { return "K"; }
            if (rank == PREF_QUEEN) { return "Q"; }
            if (rank == PREF_JACK) { return "J"; }
            if (rank == PREF_TEN) { return "10"; }
            if (rank == PREF_NINE) { return "9"; }
            if (rank == PREF_EIGHT) { return "8"; }
            if (rank == PREF_SEVEN) { return "7"; }
            return rank;
        }();
        const auto suitSign = [&]() -> std::string {
            if (suit == PREF_SPADES) { return std::string{SpadeSign}; }
            if (suit == PREF_CLUBS) { return std::string{ClubSign}; }
            if (suit == PREF_HEARTS) { return fmt::format("{}{}{}", RedSuitAnsi, HeartSign, AnsiReset); }
            if (suit == PREF_DIAMONDS) { return fmt::format("{}{}{}", RedSuitAnsi, DiamondSign, AnsiReset); }
            return std::string{suit};
        }();
        return shortRank == PREF_TEN ? fmt::format("{}{}", shortRank, suitSign)
                                     : fmt::format(" {}{}", shortRank, suitSign);
    };
    const auto suitValue = [](const std::string_view suit) -> int {
        static const auto map
            = std::map<std::string_view, int>{{PREF_SPADES, 1}, {PREF_DIAMONDS, 2}, {PREF_CLUBS, 3}, {PREF_HEARTS, 4}};
        return map.at(suit);
    };
    const auto cardLess = [&](const std::string_view lhs, const std::string_view rhs) {
        const auto lhsSuit = suitValue(cardSuit(lhs));
        const auto rhsSuit = suitValue(cardSuit(rhs));
        const auto lhsRank = rankValue(cardRank(lhs));
        const auto rhsRank = rankValue(cardRank(rhs));
        return std::tie(lhsSuit, lhsRank) < std::tie(rhsSuit, rhsRank);
    };
    std::println("Game #{} | deals: {}", game.id(), game.deals_size());
    for (const auto& deal : game.deals()) {
        std::println("  Deal #{}", deal.id());
        const auto visibleLen = [](const std::string_view text) -> std::size_t {
            auto len = std::size_t{};
            for (auto i = 0uz; i < std::size(text);) {
                if (text[i] == '\x1b') {
                    ++i;
                    if (i < std::size(text) and text[i] == '[') {
                        while (i < std::size(text) and text[i] != 'm') { ++i; }
                        if (i < std::size(text)) { ++i; }
                    }
                    continue;
                }
                ++len;
                ++i;
            }
            return len;
        };
        const auto padRight = [&](const std::string& text, const std::size_t width) {
            const auto len = visibleLen(text);
            return fmt::format("{}{}", text, std::string(width > len ? width - len : 0, ' '));
        };
        auto talonSorted = deal.talon() | rng::to_vector;
        rng::sort(talonSorted, cardLess);
        const auto talonCells = talonSorted | rv::transform(cardCell) | rng::to_vector;
        const auto talonText = fmt::format("{}", fmt::join(talonCells, " "));

        auto playerIds = std::set<std::string>{};
        for (const auto& [playerId, _] : deal.hands()) { playerIds.insert(playerId); }
        for (const auto& [playerId, _] : deal.scores()) { playerIds.insert(playerId); }
        auto maxNameLen = std::size_t{5};
        auto maxCardsLen = visibleLen(talonText);
        auto maxChoiceLen = std::size_t{0};
        auto maxDpwLen = std::size_t{0};
        auto maxMmrLen = std::size_t{0};
        auto rows
            = std::vector<std::tuple<std::string, std::string, std::string, std::string, std::string, std::string>>{};
        for (const auto& playerId : playerIds) {
            const auto nameIt = userNamesById.find(playerId);
            const auto& playerName = nameIt != std::end(userNamesById) ? nameIt->second : playerId;
            maxNameLen = std::max(maxNameLen, std::size(playerName));
            const auto decisionIt = deal.decisions().find(playerId);
            auto choice = decisionIt != std::end(deal.decisions()) ? decisionIt->second : std::string{};
            if (choice.empty() and playerId == deal.declarer_id()) { choice = deal.contract(); }
            const auto tricksIt = deal.tricks().find(playerId);
            const auto tricks = tricksIt != std::end(deal.tricks()) ? tricksIt->second : 0;
            auto tricksText = std::to_string(tricks);
            auto cardsText = std::string{};
            if (const auto hand = deal.hands().find(playerId); hand != std::end(deal.hands())) {
                auto cardsSorted = hand->second.cards() | rng::to_vector;
                rng::sort(cardsSorted, cardLess);
                const auto cardsCells = cardsSorted | rv::transform(cardCell) | rng::to_vector;
                cardsText = fmt::format("{}", fmt::join(cardsCells, " "));
            } else {
                choice = "Sitting out";
                if (tricksIt == std::end(deal.tricks())) { tricksText = "-"; }
            }
            maxCardsLen = std::max(maxCardsLen, visibleLen(cardsText));
            maxChoiceLen = std::max(maxChoiceLen, std::size(choice));
            const auto scoreIt = deal.scores().find(playerId);
            const auto pool = scoreIt != std::end(deal.scores()) ? scoreIt->second.pool() : 0;
            const auto dump = scoreIt != std::end(deal.scores()) ? scoreIt->second.dump() : 0;
            const auto whists = scoreIt != std::end(deal.scores()) ? scoreIt->second.whists() : 0;
            const auto mmr = scoreIt != std::end(deal.scores()) ? scoreIt->second.mmr() : 0;
            const auto dpw = fmt::format("{}/{}/{}", dump, pool, whists);
            const auto mmrText = fmt::format("{:+d}", mmr);
            maxDpwLen = std::max(maxDpwLen, std::size(dpw));
            maxMmrLen = std::max(maxMmrLen, std::size(mmrText));
            rows.emplace_back(
                std::string{playerName}, std::move(cardsText), std::move(choice), std::move(tricksText), dpw, mmrText);
        }
        std::println("    {} | {}", fmt::format("{:<{}}", "Talon", maxNameLen), padRight(talonText, maxCardsLen));
        for (const auto& [name, cardsText, choice, tricks, dpw, mmrText] : rows) {
            std::println(
                "    {} | {} | {} | {} | {} | {}",
                fmt::format("{:<{}}", name, maxNameLen),
                padRight(cardsText, maxCardsLen),
                fmt::format("{:<{}}", choice, maxChoiceLen),
                fmt::format("{:>2}", tricks),
                fmt::format("{:<{}}", dpw, maxDpwLen),
                fmt::format("{:>{}}", mmrText, maxMmrLen));
        }
    }
}

// All the tokens of the user, or only the given ones
auto removeTokens(GameData& data, const PlayerIdView playerId, const std::vector<std::string>& authTokens) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([&authTokens, playerId](User& user) {
        if (std::empty(authTokens)) {
            PREF_I("Removed {} tokens for {}", user.auth_tokens_size(), PREF_V(playerId));
            user.clear_auth_tokens();
            return;
        }
        auto& tokens = *user.mutable_auth_tokens();
        for (const auto& token : authTokens) {
            const auto it = rng::remove(tokens, token);
            if (it == rng::end(tokens)) {
                PREF_W("{} not found for {}", PREF_V(token), PREF_V(playerId));
                continue;
            }
            tokens.erase(it, rng::end(tokens));
            PREF_I("Removed {} from {}", PREF_V(token), PREF_V(playerId));
        }
    });
}

auto addUser(GameData& data, const PlayerName& name, const std::string& password) -> void
{
    auto& newUser = *data.add_users();
    newUser.set_player_id(generateUuid());
    newUser.set_player_name(name);
    newUser.set_password(hashPassword(password));
    newUser.set_version(1);
    newUser.set_created(localTimeSinceEpochInSec());
    PREF_I("Added profileId: {}", newUser.player_id());
}

auto addFriend(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> void
{
    if (playerId == friendId) {
        PREF_W("A user cannot be their own friend: {}", PREF_V(playerId));
        return;
    }
    if (not userByPlayerId(data, playerId)) {
        PREF_W("{} not found", PREF_V(playerId));
        return;
    }
    if (not userByPlayerId(data, friendId)) {
        PREF_W("{} not found", PREF_V(friendId));
        return;
    }
    if (areFriends(data, playerId, friendId) and areFriends(data, friendId, playerId)) {
        PREF_W("Already friends: {}, {}", PREF_V(playerId), PREF_V(friendId));
        return;
    }
    // the friend requests between them, either way, are answered by it
    if (addFriends(data, playerId, friendId)) { PREF_I("Added friends: {}, {}", PREF_V(playerId), PREF_V(friendId)); }
}

auto removeFriend(GameData& data, const PlayerIdView playerId, const PlayerIdView friendId) -> void
{
    if (not removeFriends(data, playerId, friendId)) {
        PREF_W("Not friends: {}, {}", PREF_V(playerId), PREF_V(friendId));
        return;
    }
    PREF_I("Removed friends: {}, {}", PREF_V(playerId), PREF_V(friendId));
}

// The server reads the database only at startup and keeps writing the changes of what it has in its memory
auto printServerNote(const std::string_view what) -> void
{ std::println("Note: the server must be stopped while {} changed, otherwise it doesn't see the change", what); }

auto addSeason(GameData& data) -> void
{
    const auto finishedId = currentSeasonId(data);
    const auto standings = seasonStandings(data, finishedId);
    if (std::empty(standings)) {
        PREF_W("Season {} has no games yet, a new season is not started", finishedId);
        return;
    }
    const auto& season = startNewSeason(data, localTimeSinceEpochInSec());
    std::println("Season {} is finished:", finishedId);
    printStandings(standings);
    std::println("Season {} is started: everyone begins from zero MMR", season.id());
    printServerNote("seasons are");
}

auto removeSeason(GameData& data) -> void
{
    const auto removedId = currentSeasonId(data);
    if (not removeLastSeason(data)) {
        PREF_W("Season {} is the only one, nothing to remove", removedId);
        return;
    }
    std::println("Season {} is removed: season {} is current again", removedId, currentSeasonId(data));
    printServerNote("seasons are");
}

auto removeUser(GameData& data, const PlayerNameView playerId) -> void
{
    auto& users = *data.mutable_users();
    const auto it = rng::remove(users, playerId, &User::player_id);
    if (it == rng::end(users)) {
        PREF_W("{} not found", PREF_V(playerId));
        return;
    }
    users.erase(it, rng::end(users));
    removeFromAllFriends(data, playerId);
    PREF_I("Removed {}", PREF_V(playerId));
}

auto removeGames(GameData& data, const PlayerNameView playerId) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([playerId](User& user) {
        PREF_I("Removed {} games for {}", user.games_size(), PREF_V(playerId));
        user.clear_games();
    });
}

auto removeGame(GameData& data, const PlayerNameView playerId, const std::int32_t game) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([playerId, game](User& user) {
        auto& games = *user.mutable_games();
        const auto it = rng::remove(games, game, &UserGame::id);
        if (it == rng::end(games)) {
            PREF_W("{} for {} not found", PREF_V(game), PREF_V(playerId));
            return;
        }
        games.erase(it, rng::end(games));
        PREF_I("Removed {} for {}", PREF_V(game), PREF_V(playerId));
    });
}

// A subscription lets the user talk to the other players who have one (voice chat)
auto setSubscription(GameData& data, const PlayerIdView playerId, const bool subscription) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([playerId, subscription](User& user) {
        if (user.subscription() == subscription) {
            PREF_W("{} {} already", PREF_V(playerId), subscription ? "has a subscription" : "has no subscription");
            return;
        }
        user.set_subscription(subscription);
        PREF_I("{} a subscription: {}", subscription ? "Added" : "Removed", PREF_V(playerId));
    });
}

// A user who hasn't accepted the terms of use is asked to accept them at the next login, with the password or with a
// token, and isn't logged in until they do
auto setTermsAccepted(GameData& data, const PlayerIdView playerId, const bool accepted) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([playerId, accepted](User& user) {
        if (user.terms_accepted() == accepted) {
            PREF_W("{} {} the terms of use already", PREF_V(playerId), accepted ? "has accepted" : "hasn't accepted");
            return;
        }
        user.set_terms_accepted(accepted);
        PREF_I("{} the terms of use: {}", accepted ? "Accepted" : "Revoked the acceptance of", PREF_V(playerId));
    });
}

// An administrator logs in to Prefadmin
auto setAdmin(GameData& data, const PlayerIdView playerId, const bool admin) -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([playerId, admin](User& user) {
        if (user.admin() == admin) {
            PREF_W("{} {} already", PREF_V(playerId), admin ? "is an administrator" : "isn't an administrator");
            return;
        }
        user.set_admin(admin);
        PREF_I("{} an administrator: {}", admin ? "Made" : "Removed", PREF_V(playerId));
    });
}

// A banned user isn't logged in until the time (0: ever); unbanned, the time and the reason go
auto setBan(
    GameData& data, const PlayerIdView playerId, const bool banned, const std::int64_t until, std::string reason)
    -> void
{
    userByPlayerId(data, playerId) | LogOnNone(playerId) | OnValue([&](User& user) {
        if (not banned and not user.banned()) {
            PREF_W("{} isn't banned already", PREF_V(playerId));
            return;
        }
        user.set_banned(banned);
        user.set_banned_until(banned ? until : 0);
        user.set_ban_reason(banned ? reason : std::string{});
        if (banned) {
            PREF_I(
                "Banned {}: {}",
                PREF_V(playerId),
                until != 0 ? fmt::format("until {}", formatDate(until)) : "for good");
        } else {
            PREF_I("Unbanned {}", PREF_V(playerId));
        }
    });
}

using Errors = std::vector<std::string>;

// A date, YYYY-MM-DD: the start of that day, on the clock of the data (`localTimeSinceEpochInSec`), which is to come
[[nodiscard]] auto parseFutureDate(const std::string_view arg) -> std::expected<std::int64_t, std::string>
{
    const auto invalid = std::unexpected{fmt::format("invalid date {}, not YYYY-MM-DD", arg)};
    if (std::size(arg) != 10 or arg[4] != '-' or arg[7] != '-') { return invalid; }
    const auto number = [&](const std::size_t from, const std::size_t count) -> std::optional<int> {
        auto value = 0;
        const auto* const first = std::next(std::data(arg), static_cast<std::ptrdiff_t>(from));
        const auto* const last = std::next(first, static_cast<std::ptrdiff_t>(count));
        const auto [end, ec] = std::from_chars(first, last, value);
        return ec == std::errc{} and end == last ? std::optional{value} : std::nullopt;
    };
    const auto year = number(0, 4);
    const auto month = number(5, 2);
    const auto day = number(8, 2);
    if (not year or not month or not day) { return invalid; }
    const auto date = std::chrono::year_month_day{
        std::chrono::year{*year},
        std::chrono::month{static_cast<unsigned>(*month)},
        std::chrono::day{static_cast<unsigned>(*day)}};
    if (not date.ok()) { return invalid; }
    const auto time
        = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::sys_days{date}.time_since_epoch()).count();
    if (time <= localTimeSinceEpochInSec()) { return std::unexpected{fmt::format("date {} is not to come", arg)}; }
    return time;
}

// The one place where an argument becomes a player ID: the full ID of a user or a unique prefix of it
[[nodiscard]] auto parsePlayerId(const GameData& data, const std::string_view arg)
    -> std::expected<PlayerId, std::string>
{ return resolvePlayerId(data, arg); }

// A game ID is a number, all of the argument
[[nodiscard]] auto parseGameId(const std::string_view arg) -> std::expected<std::int32_t, std::string>
{
    auto number = std::int32_t{};
    const auto last = std::next(std::data(arg), std::ssize(arg));
    const auto [end, ec] = std::from_chars(std::data(arg), last, number);
    if (ec != std::errc{} or end != last) { return std::unexpected{fmt::format("invalid game ID {}", arg)}; }
    return number;
}

// The values of an argument, whether docopt gives one or a list
[[nodiscard]] auto argValues(const docopt::value& value) -> std::vector<std::string>
{
    if (value.isStringList()) { return value.asStringList(); }
    if (value.isString()) { return {value.asString()}; }
    return {};
}

// The parsed values in the order given, each once; what isn't valid goes to the errors
template<typename Parse>
[[nodiscard]] auto parseEach(const std::vector<std::string>& args, Parse&& parse, Errors& errors)
{
    using Value = std::invoke_result_t<Parse&, const std::string&>::value_type;
    auto values = std::vector<Value>{};
    for (const auto& arg : args) {
        auto parsed = std::invoke(parse, arg);
        if (not parsed) {
            errors.push_back(std::move(parsed.error()));
        } else if (not rng::contains(values, *parsed)) {
            values.push_back(std::move(*parsed));
        }
    }
    return values;
}

[[nodiscard]] auto failWith(const Errors& errors) -> int
{
    for (const auto& error : errors) { PREF_E("{}", error); }
    PREF_E("Nothing is done: {} of the values are not valid", std::size(errors));
    return 1;
}

// Before the output of each of several players, whose it is
auto printHeader(const GameData& data, const PlayerIdView playerId) -> void
{
    const auto name = userByPlayerId(data, playerId).transform([](const User& user) { return user.player_name(); });
    std::println("== {} | {} ==", playerId, name.value_or("<unknown>"));
}

auto run(const std::map<std::string, docopt::value>& args) -> int
{
    const auto path = args.at("<path>").asString();
    // The games with their deals are most of the database: they are neither loaded nor, when the data is stored,
    // written; the games to show are loaded on their own
    auto data = loadGameData(path, Games::None);
    auto errors = Errors{};
    const auto isSet = [&](const char* const key) { return args.at(key).asBool(); };
    const auto playerIdsOf = [&](const char* const key) {
        return parseEach(
            argValues(args.at(key)), [&](const std::string& arg) { return parsePlayerId(data, arg); }, errors);
    };
    const auto gameIds = [&] { return parseEach(argValues(args.at("<game>")), parseGameId, errors); };
    // The same for each player, with a header before each when there are several
    const auto forEachPlayer = [&](const std::vector<PlayerId>& playerIds, const auto& action) {
        for (const auto& playerId : playerIds) {
            if (std::size(playerIds) > 1) { printHeader(data, playerId); }
            action(data, playerId);
        }
    };

    if (isSet("show")) {
        if (isSet("--users")) {
            listUsers(data);
        } else if (isSet("--seasons")) {
            showSeasons(data);
        } else if (isSet("--game")) {
            auto games = std::vector<Game>{};
            for (const auto gameId : gameIds()) {
                if (auto game = loadGame(path, gameId)) {
                    games.push_back(std::move(*game));
                } else {
                    errors.push_back(fmt::format("game {} not found", gameId));
                }
            }
            if (not std::empty(errors)) { return failWith(errors); }
            for (const auto& game : games) {
                if (&game != &games.front()) { std::println(); }
                showGame(data, game);
            }
        } else {
            const auto playerIds = playerIdsOf("<id>");
            if (not std::empty(errors)) { return failWith(errors); }
            if (isSet("--user")) {
                for (const auto& playerId : playerIds) {
                    if (playerId != playerIds.front()) { std::println(); }
                    showUser(data, playerId);
                }
            } else if (isSet("--tokens")) {
                forEachPlayer(playerIds, showTokens);
            } else if (isSet("--friends")) {
                forEachPlayer(playerIds, showFriends);
            } else if (isSet("--games")) {
                forEachPlayer(playerIds, showGames);
            }
        }
        return 0;
    }

    if (isSet("remove")) {
        if (isSet("--season")) {
            removeSeason(data);
        } else if (isSet("--friend")) {
            // A friend who is no friend changes nothing and isn't an error
            const auto playerIds = playerIdsOf("<id>");
            const auto friendIds = playerIdsOf("<friend>");
            if (not std::empty(errors)) { return failWith(errors); }
            for (const auto& friendId : friendIds) { removeFriend(data, playerIds.front(), friendId); }
        } else if (isSet("--game")) {
            const auto playerIds = playerIdsOf("<id>");
            const auto games = gameIds();
            if (std::empty(errors)) {
                const auto& user = userByPlayerId(data, playerIds.front())->get();
                for (const auto gameId : games) {
                    if (not rng::contains(user.games(), gameId, &UserGame::id)) {
                        errors.push_back(fmt::format("game {} of player {} not found", gameId, playerIds.front()));
                    }
                }
            }
            if (not std::empty(errors)) { return failWith(errors); }
            for (const auto gameId : games) { removeGame(data, playerIds.front(), gameId); }
        } else {
            const auto playerIds = playerIdsOf("<id>");
            // Given with tokens, there is one player (the usage)
            const auto tokens = argValues(args.at("--token"));
            if (std::empty(errors) and not std::empty(tokens)) {
                const auto& user = userByPlayerId(data, playerIds.front())->get();
                for (const auto& token : tokens) {
                    if (not rng::contains(user.auth_tokens(), token)) {
                        errors.push_back(fmt::format("token {} of player {} not found", token, playerIds.front()));
                    }
                }
            }
            if (not std::empty(errors)) { return failWith(errors); }
            if (isSet("--tokens")) {
                for (const auto& playerId : playerIds) { removeTokens(data, playerId, tokens); }
            } else if (isSet("--user")) {
                for (const auto& playerId : playerIds) { removeUser(data, playerId); }
            } else if (isSet("--games")) {
                for (const auto& playerId : playerIds) { removeGames(data, playerId); }
            } else if (isSet("--subscription")) {
                for (const auto& playerId : playerIds) { setSubscription(data, playerId, false); }
                printServerNote("subscriptions are");
            } else if (isSet("--terms")) {
                for (const auto& playerId : playerIds) { setTermsAccepted(data, playerId, false); }
                printServerNote("the terms of use are");
            } else if (isSet("--admin")) {
                for (const auto& playerId : playerIds) { setAdmin(data, playerId, false); }
                printServerNote("administrators are");
            } else if (isSet("--ban")) {
                for (const auto& playerId : playerIds) { setBan(data, playerId, false, 0, {}); }
                printServerNote("bans are");
            }
        }
        storeGameData(path, data, Games::None);
        return 0;
    }

    if (isSet("add")) {
        if (isSet("--user")) {
            addUser(data, args.at("<name>").asString(), args.at("<password>").asString());
        } else if (isSet("--season")) {
            addSeason(data);
        } else if (isSet("--friend")) {
            // Friends already change nothing and aren't an error
            const auto playerIds = playerIdsOf("<id>");
            const auto friendIds = playerIdsOf("<friend>");
            if (not std::empty(playerIds) and rng::contains(friendIds, playerIds.front())) {
                errors.push_back(fmt::format("player {} cannot be their own friend", playerIds.front()));
            }
            if (not std::empty(errors)) { return failWith(errors); }
            for (const auto& friendId : friendIds) { addFriend(data, playerIds.front(), friendId); }
        } else if (isSet("--subscription") or isSet("--terms") or isSet("--admin")) {
            const auto playerIds = playerIdsOf("<id>");
            if (not std::empty(errors)) { return failWith(errors); }
            if (isSet("--subscription")) {
                for (const auto& playerId : playerIds) { setSubscription(data, playerId, true); }
                printServerNote("subscriptions are");
            } else if (isSet("--admin")) {
                for (const auto& playerId : playerIds) { setAdmin(data, playerId, true); }
                printServerNote("administrators are");
            } else {
                for (const auto& playerId : playerIds) { setTermsAccepted(data, playerId, true); }
                printServerNote("the terms of use are");
            }
        } else if (isSet("--ban")) {
            const auto playerIds = playerIdsOf("<id>");
            auto until = std::int64_t{};
            if (const auto& date = args.at("--until"); date.isString()) {
                if (const auto parsed = parseFutureDate(date.asString())) {
                    until = *parsed;
                } else {
                    errors.push_back(parsed.error());
                }
            }
            if (not std::empty(errors)) { return failWith(errors); }
            const auto& reason = args.at("--reason");
            for (const auto& playerId : playerIds) {
                setBan(data, playerId, true, until, reason.isString() ? reason.asString() : std::string{});
            }
            printServerNote("bans are");
        }
        storeGameData(path, data, Games::None);
    }
    return 0;
}

} // namespace
} // namespace pref

auto main(int argc, char** argv) -> int
{
    try {
        return pref::run(docopt::docopt(std::string{pref::Usage}, {std::next(argv), std::next(argv, argc)}));
    } catch (const std::exception& error) {
        PREF_DE(error);
        return 1;
    } catch (...) {
        return 1;
    }
}
