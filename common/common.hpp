// SPDX-FileCopyrightText: (c) 2025 Oleksandr Kozlov
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/logger.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"

#include <fmt/core.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <range/v3/all.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace pref {

#define PREF_SPADES "spades"
#define PREF_CLUBS "clubs"
#define PREF_HEARTS "hearts"
#define PREF_DIAMONDS "diamonds"

#define PREF_SPADE "♠"
#define PREF_CLUB "♣"
#define PREF_HEART "♥"
#define PREF_DIAMOND "♦"

inline constexpr std::string_view SpadeSign = PREF_SPADE;
inline constexpr std::string_view ClubSign = PREF_CLUB;
inline constexpr std::string_view HeartSign = PREF_HEART;
inline constexpr std::string_view DiamondSign = PREF_DIAMOND;

#define PREF_SIX "6"
#define PREF_SEVEN "7"
#define PREF_EIGHT "8"
#define PREF_NINE "9"
#define PREF_TEN "10"
#define PREF_JACK "jack"
#define PREF_QUEEN "queen"
#define PREF_KING "king"
#define PREF_ACE "ace"

#define PREF_WT "WT" // without talon
#define PREF_NINE_WT PREF_NINE " " PREF_WT
#define PREF_MIS "Mis"
#define PREF_MISER PREF_MIS "ère" // Misère
#define PREF_MISER_WT PREF_MIS "." PREF_WT // Mis.WT
#define PREF_PASS "Pass"

#define PREF_WHIST "Whist"
#define PREF_HALF_WHIST "Half-whist"
#define PREF_PASS_WHIST PREF_PASS PREF_WHIST
#define PREF_PASS_PASS PREF_PASS PREF_PASS
#define PREF_CATCH "Catch"
#define PREF_CHECK "Check"
#define PREF_TRUST "Trust"
#define PREF_OPENLY "Openly"

#define PREF_OF_ "_of_"

using namespace std::literals;
namespace rng = ranges;
namespace rv = rng::views;
namespace fs = std::filesystem;

using PlayerId = std::string;
using PlayerIdView = std::string_view;

using PlayerName = std::string;
using PlayerNameView = std::string_view;

// The version of the picture of a player (`User.avatar_version`), 0 when they have none
using AvatarVersion = std::int32_t;

using PlayerIdent = std::tuple<
    PlayerId,
    PlayerName,
    bool /*subscription*/,
    AvatarVersion,
    bool /*disconnected*/,
    std::optional<std::uint32_t> /*reconnect left in seconds*/,
    bool /*bot*/>;
using PlayersIdents = std::vector<PlayerIdent>;
using PlayersIdentsView = std::span<const PlayerIdent>;

// What a player who signs up may call themselves and choose as the password: the client asks for it and the server
// checks it. The users made with pref-cli are not held to it.
inline constexpr auto MinPlayerNameLength = 3uz;
inline constexpr auto MaxPlayerNameLength = 10uz;
inline constexpr auto MinPasswordLength = 8uz;
// The search for other users (SearchUsers): by the ID only, never by a name, so that nobody browses the users: the
// full ID or its first 8 characters at least, in any case (`4e37950d`, as the profile shows the ID). A query longer
// than an ID finds nobody.
inline constexpr auto MinSearchIdLength = 8uz;
inline constexpr auto MaxSearchQueryLength = 36uz; // a UUID
// What the profile shows of the player's ID, and what another player types to find them
inline constexpr auto ShortPlayerIdLength = MinSearchIdLength;
inline constexpr auto MaxFoundUsers = 20uz; // the best matches of a query, the others aren't sent
// The friend requests of a player that wait for an answer: no more are sent until some are answered or withdrawn
inline constexpr auto MaxPendingFriendRequests = 50uz;
inline constexpr auto MaxPasswordLength = 32uz;

// The error of a login (`LoginResponse`, `AuthResponse`) of a user who hasn't accepted the terms of use yet: it comes
// with `terms_required`, and the client asks again with `accept_terms` once the player accepts them
inline constexpr auto TermsNotAccepted = std::string_view{"terms of use not accepted"};

[[nodiscard]] constexpr auto isAsciiLetter(const char c) noexcept -> bool
{ return (c >= 'a' and c <= 'z') or (c >= 'A' and c <= 'Z'); }

[[nodiscard]] constexpr auto isAsciiDigit(const char c) noexcept -> bool
{ return c >= '0' and c <= '9'; }

// What separates the parts of a name: `Max K`, `Max_K`, `Max-K`, `Max.K`
[[nodiscard]] constexpr auto isNameSeparator(const char c) noexcept -> bool
{ return c == ' ' or c == '_' or c == '-' or c == '.'; }

// From the space to the tilde: what the keyboards of the game type
[[nodiscard]] constexpr auto isPrintableAscii(const char c) noexcept -> bool
{ return c >= ' ' and c <= '~'; }

// The same limit in both alphabets, in characters rather than bytes of UTF-8.
inline constexpr auto MaxPartyMessageLength = 256uz;
inline constexpr auto MaxPartyHistory = 100uz;

// The reactions to a party message, in the order of the panel they are picked from. To change them, edit this list
// and put the picture of each one into `client/resources/emoji/` (`tools/emoji.py <emoji>...` makes
// `<image>.png`). The emoji itself goes between the players, so the order and the pictures can change freely.
struct PartyReactionEmoji {
    std::string_view emoji;
    std::string_view image; // `client/resources/emoji/<image>.png`
};
inline constexpr auto PartyReactionEmojis = std::array<PartyReactionEmoji, 7>{{
    {"😭", "1f62d"},
    {"❤️", "2764"},
    {"🤡", "1f921"},
    {"👍", "1f44d"},
    {"💯", "1f4af"},
    {"🤷‍♂️", "1f937-200d-2642"},
    {"🔥", "1f525"},
}};

// Where the emoji is in the list, if it is a reaction.
[[nodiscard]] constexpr auto partyReactionIndex(const std::string_view emoji) noexcept -> std::optional<std::size_t>
{
    for (auto i = 0uz; i < PartyReactionEmojis.size(); ++i) {
        if (PartyReactionEmojis[i].emoji == emoji) { return i; }
    }
    return std::nullopt;
}

[[nodiscard]] constexpr auto isPartyMessageCharacter(const char32_t ch) noexcept -> bool
{
    return (ch >= U' ' and ch <= U'~')
        or (ch >= U'À' and ch <= U'ſ' and ch != U'×' and ch != U'÷')
        or (ch >= U'\u0400' and ch <= U'\u045f')
        or std::u32string_view{U"Ґґ«»‘’“”–—…"}.contains(ch);
}

[[nodiscard]] constexpr auto isValidPartyMessage(const std::string_view text) noexcept -> bool
{
    auto length = 0uz;
    auto hasText = false;
    for (auto i = 0uz; i < text.size();) {
        if (++length > MaxPartyMessageLength) { return false; }
        // All allowed characters take one to three bytes. Reject truncated and overlong encodings too.
        auto ch = static_cast<char32_t>(static_cast<unsigned char>(text[i++]));
        if (ch >= 0x80) {
            if (ch < 0xC2 or ch >= 0xF0) { return false; }
            const auto three = ch >= 0xE0;
            ch &= three ? 0x0Fu : 0x1Fu;
            for (auto n = three ? 2 : 1; n > 0; --n) {
                if (i == text.size() or (text[i] & 0xC0) != 0x80) { return false; }
                ch = (ch << 6) | (text[i++] & 0x3F);
            }
            if (three and ch < 0x800) { return false; }
        }
        if (not isPartyMessageCharacter(ch)) { return false; }
        if (ch != U' ') { hasText = true; }
    }
    return hasText;
}

// Latin letters and digits, starting with a letter, with single separators between them (see `isNameSeparator`):
// names don't differ by the spaces one can't see, nor look like one another by a run of dots or dashes
[[nodiscard]] constexpr auto isValidPlayerName(const PlayerNameView name) noexcept -> bool
{
    if (std::size(name) < MinPlayerNameLength or std::size(name) > MaxPlayerNameLength) { return false; }
    if (not isAsciiLetter(name.front())) { return false; }
    auto wasSeparator = false;
    for (const auto c : name) {
        const auto isSeparator = isNameSeparator(c);
        if ((isSeparator and wasSeparator) or (not isSeparator and not isAsciiLetter(c) and not isAsciiDigit(c))) {
            return false;
        }
        wasSeparator = isSeparator;
    }
    return not wasSeparator; // nor at the end
}

// Any characters a keyboard of the game types, the space included: nothing is required of them, only the length
[[nodiscard]] constexpr auto isValidPassword(const std::string_view password) noexcept -> bool
{
    if (std::size(password) < MinPasswordLength or std::size(password) > MaxPasswordLength) { return false; }
    return std::ranges::all_of(password, isPrintableAscii);
}

// What makes two names one for the sign-up: the case doesn't, `Anna` is taken when there is `anna`. The login still
// takes the name as it is written.
[[nodiscard]] inline auto foldPlayerName(const PlayerNameView name) -> PlayerName
{
    auto folded = PlayerName{name};
    for (auto& c : folded) {
        if (c >= 'A' and c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return folded;
}

// A password may not be the name of the player, as it is written: "Alexandra" is not the password of "Alexandra",
// "alexandra" is
[[nodiscard]] constexpr auto isPasswordTheName(const PlayerNameView name, const std::string_view password) noexcept
    -> bool
{ return not std::empty(password) and password == name; }

// The picture of a player is a PNG of this size, which the client makes of whatever image the player picks, and a
// file of at most this many bytes (a picture of this size, even one that doesn't compress, is less than that)
inline constexpr auto AvatarSize = 128;
inline constexpr auto MaxAvatarBytes = 80uz * 1024uz;
// The most pictures one AvatarRequest gets
inline constexpr auto MaxAvatarsPerRequest = 32uz;

// A picture as the server takes it, without decoding it: a PNG (its signature), whose header (the IHDR chunk, which
// comes first) is of AvatarSize x AvatarSize pixels, of MaxAvatarBytes at most
[[nodiscard]] constexpr auto isValidAvatarPng(const std::string_view image) noexcept -> bool
{
    static constexpr auto signature = std::string_view{"\x89PNG\r\n\x1a\n"};
    static constexpr auto headerType = std::string_view{"IHDR"};
    static constexpr auto headerLength = 13u;
    // the signature, the length and the type of the chunk, its data, its CRC
    static constexpr auto minSize = std::size(signature) + 8uz + headerLength + 4uz;
    if (std::size(image) < minSize or std::size(image) > MaxAvatarBytes) { return false; }
    if (not image.starts_with(signature)) { return false; }
    const auto bigEndian = [&](const std::size_t at) {
        auto result = std::uint32_t{};
        for (auto i = 0uz; i < 4uz; ++i) { result = (result << 8u) | static_cast<unsigned char>(image[at + i]); }
        return result;
    };
    const auto chunk = std::size(signature);
    return bigEndian(chunk) == headerLength
        and image.substr(chunk + 4uz, std::size(headerType)) == headerType
        and bigEndian(chunk + 8uz) == static_cast<std::uint32_t>(AvatarSize)
        and bigEndian(chunk + 12uz) == static_cast<std::uint32_t>(AvatarSize);
}

using CardName = std::string;
using CardNameView = std::string_view;

using CardsNames = std::vector<CardName>;
using CardsNamesView = std::span<const CardName>;

// Matches and bot games use three seats; human parties can add a sitting-out dealer.
inline constexpr auto NumberOfPlayers = 3uz;
inline constexpr auto MinPlayers = 3uz;
inline constexpr auto MaxPlayers = 4uz;
inline constexpr auto ActivePlayers = 3uz;
inline constexpr auto WhistersCount = 2uz;
inline constexpr auto DeclarerCount = 1uz;
// TODO: don't hardcode `scoreTarget`
inline constexpr auto ScoreTarget = 10;
// The MMR a player loses on top of the deals played for abandoning the game of a match, or losing it on time: the
// server applies it, the client tells it before
inline constexpr auto AbandonmentPenalty = std::int32_t{100};
// the penalty is shared out among the others of the game, whole: the game stays zero-sum
static_assert(AbandonmentPenalty % static_cast<std::int32_t>(NumberOfPlayers - 1) == 0);

inline constexpr auto ToString = rng::to<std::string>;
inline constexpr auto ToLower = rv::transform([](unsigned char c) { return std::tolower(c); });

using FinalWhists = std::map<PlayerId, std::int32_t>;

struct DealScoreEntry {
    auto operator<=>(const DealScoreEntry&) const = default;

    std::int32_t dump{};
    std::int32_t pool{};
    FinalWhists whists;
};

// NOLINTNEXTLINE(readability-identifier-naming)
[[maybe_unused]] auto inline format_as(const DealScoreEntry& entry) -> std::string
{ return fmt::format("dump: {}, pool: {}, whists: {}", entry.dump, entry.pool, entry.whists); }

using AllWhists = std::map<PlayerId, std::vector<std::int32_t>>;

struct Score {
    std::vector<std::int32_t> dump;
    std::vector<std::int32_t> pool;
    AllWhists whists;
};

struct FinalScoreEntry {
    auto operator<=>(const FinalScoreEntry&) const = default;

    std::int32_t dump{};
    std::int32_t pool{};
    FinalWhists whists;
};

using DealScore = std::map<PlayerId, DealScoreEntry>;
using ScoreSheet = std::map<PlayerId, Score>;
using FinalScore = std::map<PlayerId, FinalScoreEntry>;
using FinalResult = std::map<PlayerId, std::int32_t>;

[[nodiscard]] inline auto cardSuit(const std::string_view card) -> std::string
{ return std::string{card.substr(card.find(PREF_OF_) + 4)}; }

[[nodiscard]] inline auto cardRank(const std::string_view card) -> std::string
{ return std::string{card.substr(0, card.find(PREF_OF_))}; }

[[nodiscard]] inline auto rankValue(const std::string_view rank) -> int
{
    static const auto rankMap = std::map<std::string_view, int>{
        {PREF_ACE, 8},
        {PREF_KING, 7},
        {PREF_QUEEN, 6},
        {PREF_JACK, 5},
        {PREF_TEN, 4},
        {PREF_NINE, 3},
        {PREF_EIGHT, 2},
        {PREF_SEVEN, 1}};
    return rankMap.at(rank);
}

[[nodiscard]] constexpr auto getTrump(const std::string_view bid) noexcept -> std::string_view
{
    if (bid.contains(PREF_WT) or bid.contains(PREF_MIS) or bid.contains(PREF_PASS)) { return {}; }
    if (bid.contains(PREF_SPADE)) { return PREF_SPADES; }
    if (bid.contains(PREF_CLUB)) { return PREF_CLUBS; }
    if (bid.contains(PREF_HEART)) { return PREF_HEARTS; }
    if (bid.contains(PREF_DIAMOND)) { return PREF_DIAMONDS; }
    return {};
}

enum class Progression {
    Arithmetic,
    Geometric,
};

struct ProgressionArgs {
    Progression prog = Progression::Arithmetic;
    int first{};
    int step{};
};

[[nodiscard]] constexpr auto progressionTerm(const int n, const ProgressionArgs& p) noexcept -> int
{
    return (p.prog == Progression::Arithmetic) ? p.first + ((n - 1) * p.step)
                                               : static_cast<int>(p.first * std::pow(p.step, n - 1));
}

template<typename Callable>
[[nodiscard]] auto unpair(Callable&& callable)
{
    return [cb = std::forward<Callable>(callable)](const auto& pair) { return cb(pair.first, pair.second); };
}

template<typename Value>
[[nodiscard]] auto equalTo(Value&& value)
{ return std::bind_front(std::equal_to{}, std::forward<Value>(value)); }

template<typename Value>
[[nodiscard]] auto notEqualTo(Value&& value)
{ return std::bind_front(std::not_equal_to{}, std::forward<Value>(value)); }

constexpr auto sum = []<typename Rng>(Rng&& rng) { return rng::fold_left(std::forward<Rng>(rng), 0, std::plus{}); };

inline constexpr auto MaxLadderTop = 50; // the rows of the best players the ladder has

// The leagues of a season by the place among its ranked players: the winner is the champion, the others are in the
// best league whose share of the players their place is in (rounded up, so a small season has a top too)
struct LeagueBand {
    League league;
    std::int32_t percent;
};

inline constexpr auto LeagueBands = std::array{
    LeagueBand{.league = LEAGUE_DIAMOND, .percent = 2},
    LeagueBand{.league = LEAGUE_PLATINUM, .percent = 10},
    LeagueBand{.league = LEAGUE_GOLD, .percent = 34},
    LeagueBand{.league = LEAGUE_SILVER, .percent = 60}};

// The last place of a league among `ranked` players (the champion's is 1)
[[nodiscard]] constexpr auto leagueLastPlace(const std::int32_t percent, const std::int32_t ranked) noexcept
    -> std::int32_t
{ return ((ranked * percent) + 99) / 100; }

[[nodiscard]] constexpr auto leagueForPlace(const std::int32_t place, const std::int32_t ranked) noexcept -> League
{
    if (place <= 0 or place > ranked) { return LEAGUE_NONE; }
    if (place == 1) { return LEAGUE_CHAMPION; }
    for (const auto& band : LeagueBands) {
        if (place <= leagueLastPlace(band.percent, ranked)) { return band.league; }
    }
    return LEAGUE_BRONZE;
}

// The league of the latest finished season the player was ranked in
[[nodiscard]] inline auto latestLeague(const SeasonAwards& awards) -> League
{
    const auto it = rng::max_element(awards.awards(), std::less{}, &SeasonAward::season);
    return it == rng::end(awards.awards()) ? LEAGUE_NONE : it->league();
}

[[nodiscard]] inline auto championTitles(const SeasonAwards& awards) -> std::int32_t
{
    return static_cast<std::int32_t>(
        rng::count(awards.awards(), LEAGUE_CHAMPION, [](const SeasonAward& award) { return award.league(); }));
}

// By the value of the league: NONE, BRONZE, ..., CHAMPION (a switch would have to name the sentinels of protobuf)
inline constexpr auto LeagueNames
    = std::array<std::string_view, 7>{"", "Bronze", "Silver", "Gold", "Platinum", "Diamond", "Champion"};

[[nodiscard]] constexpr auto leagueName(const League league) noexcept -> std::string_view
{
    const auto index = static_cast<std::size_t>(league);
    return index < std::size(LeagueNames) ? LeagueNames[index] : "";
}

template<typename T>
concept use_refable = !std::is_trivially_copyable_v<T> && !std::is_reference_v<T>;

template<typename Range, typename Value, typename ProjIn = rng::identity, typename ProjOut = rng::identity>
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
[[nodiscard]] auto find(Range&& range, const Value& value, ProjIn projIn = {}, ProjOut projOut = {})
{
    const auto it = rng::find(range, value, projIn);
    return it != rng::cend(range) ? std::optional{std::ref(std::invoke(projOut, *it))} : std::nullopt;
}

template<typename Range, typename Value, typename ProjIn = rng::identity, typename ProjOut = rng::identity>
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
[[nodiscard]] auto find_value(Range&& range, const Value& value, ProjIn projIn = {}, ProjOut projOut = {})
{
    const auto it = rng::find(range, value, projIn);
    return it != rng::cend(range) ? std::optional{std::invoke(projOut, *it)} : std::nullopt;
}

template<typename Range, typename Pred, typename ProjIn = rng::identity, typename ProjOut = rng::identity>
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
[[nodiscard]] auto find_if(Range&& range, Pred pred, ProjIn projIn = {}, ProjOut projOut = {})
{
    const auto it = rng::find_if(range, std::move(pred), projIn);
    return it != rng::cend(range) ? std::optional{std::ref(std::invoke(projOut, *it))} : std::nullopt;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
[[nodiscard]] inline auto calculateFinalResult(FinalScore finalScore) -> FinalResult
{
    if (std::empty(finalScore)) { return {}; }
    const auto numberOfPlayers = static_cast<std::int32_t>(std::size(finalScore));
    static constexpr auto price = 10;
    const auto adjustByMin = [](auto& scores, const auto member) {
        const auto minScore = rng::min(scores | rv::values, std::less{}, member);
        for (auto& score : scores | rv::values) { score.*member -= minScore.*member; }
    };
    const auto distributeWhists = [&](const auto member, const bool isDump) {
        for (auto& [playerId, score] : finalScore | rv::filter([&](auto&& kv) { return kv.second.*member != 0; })) {
            assert(score.*member >= 0);
            const auto amount = (score.*member * price + (numberOfPlayers / 2)) / numberOfPlayers;
            for (const auto& otherId : finalScore | rv::keys | rv::filter(notEqualTo(playerId))) {
                auto& other = finalScore.at(otherId);
                if (isDump) {
                    if (other.whists.contains(playerId)) {
                        other.whists[playerId] += amount;
                    } else {
                        other.whists.emplace(playerId, amount);
                    }
                } else { // pool
                    if (score.whists.contains(otherId)) {
                        score.whists[otherId] += amount;
                    } else {
                        score.whists.emplace(otherId, amount);
                    }
                }
            }
        }
    };
    adjustByMin(finalScore, &FinalScoreEntry::dump);
    adjustByMin(finalScore, &FinalScoreEntry::pool);
    distributeWhists(&FinalScoreEntry::dump, true);
    distributeWhists(&FinalScoreEntry::pool, false);
    auto finalScoreCopy = finalScore;
    for (const auto& [playerId, score] : finalScore) {
        for (const auto& otherId : finalScore | rv::keys | rv::filter(notEqualTo(playerId))) {
            assert(finalScoreCopy.contains(playerId));
            auto& player = finalScoreCopy[playerId];
            if (not player.whists.contains(otherId)) { player.whists.emplace(otherId, 0); }
            assert(finalScore.contains(otherId));
            const auto& other = finalScore[otherId];
            if (other.whists.contains(playerId)) { player.whists[otherId] -= other.whists.at(playerId); }
        }
    }
    return finalScoreCopy
        | rv::transform(unpair([](const auto& playerId, const auto& score) { // clang-format off
        return std::pair{playerId, rng::accumulate(score.whists | rv::values, 0)}; }))
            | rng::to<FinalResult>; // clang-format on
}

[[nodiscard]] inline auto makeFinalScore(const ScoreSheet& sheet) -> FinalScore
{
    const auto accumulate = [&](const auto& whists) { // clang-format off
        return whists | rv::transform(unpair([&](const auto& playerId, const auto& whist)  {
            return std::pair{playerId, rng::accumulate(whist, 0)};
        })) | rng::to<FinalWhists>;
    };
    return sheet | rv::transform(unpair([&](const auto& playerId, const auto& score) {
        return std::pair{playerId, FinalScoreEntry{
            .dump = rng::accumulate(score.dump, 0),
            .pool = rng::accumulate(score.pool, 0),
            .whists = accumulate(score.whists)}};
    })) | rng::to<FinalScore>; // clang-format on
}

// The name of a message is its type's: every type that is sent or received has one below (a type without one doesn't
// compile, so a message never goes out with a name the other side doesn't know)
template<typename T>
[[nodiscard]] constexpr auto methodName() noexcept -> std::string_view
{
    static_assert(false, "a message without a name: add PREF_DEFINE_METHOD_NAME of its type");
    return {};
}

#define PREF_DEFINE_METHOD_NAME(Type)                                                                                  \
    template<>                                                                                                         \
    [[nodiscard]]                                                                                                      \
    constexpr auto methodName<Type>() noexcept -> std::string_view                                                     \
    { return #Type; }

PREF_DEFINE_METHOD_NAME(AuthRequest)
PREF_DEFINE_METHOD_NAME(AuthResponse)
PREF_DEFINE_METHOD_NAME(Bidding)
PREF_DEFINE_METHOD_NAME(DealCards)
PREF_DEFINE_METHOD_NAME(DealFinished)
PREF_DEFINE_METHOD_NAME(ScoreSheetState)
PREF_DEFINE_METHOD_NAME(DiscardTalon)
PREF_DEFINE_METHOD_NAME(Forehand)
PREF_DEFINE_METHOD_NAME(GamePauseRequest)
PREF_DEFINE_METHOD_NAME(GamePauseState)
PREF_DEFINE_METHOD_NAME(GameState)
PREF_DEFINE_METHOD_NAME(HowToPlay)
PREF_DEFINE_METHOD_NAME(Ladder)
PREF_DEFINE_METHOD_NAME(LadderStandingsRequest)
PREF_DEFINE_METHOD_NAME(LadderStandings)
PREF_DEFINE_METHOD_NAME(LadderVisibilityRequest)
PREF_DEFINE_METHOD_NAME(LadderVisibility)
PREF_DEFINE_METHOD_NAME(Log)
PREF_DEFINE_METHOD_NAME(LostOnTime)
PREF_DEFINE_METHOD_NAME(LoginRequest)
PREF_DEFINE_METHOD_NAME(LoginResponse)
PREF_DEFINE_METHOD_NAME(Logout)
PREF_DEFINE_METHOD_NAME(MakeOffer)
PREF_DEFINE_METHOD_NAME(MiserCards)
PREF_DEFINE_METHOD_NAME(OpenTalon)
PREF_DEFINE_METHOD_NAME(OpenWhistPlay)
PREF_DEFINE_METHOD_NAME(PingPong)
PREF_DEFINE_METHOD_NAME(PlayCard)
PREF_DEFINE_METHOD_NAME(PlayerJoined)
PREF_DEFINE_METHOD_NAME(PlayerLeft)
PREF_DEFINE_METHOD_NAME(PlayerConnectionChanged)
PREF_DEFINE_METHOD_NAME(PlayerTurn)
PREF_DEFINE_METHOD_NAME(TurnClock)
PREF_DEFINE_METHOD_NAME(ReadyCheck)
PREF_DEFINE_METHOD_NAME(SignUpRequest)
PREF_DEFINE_METHOD_NAME(SignUpResponse)
PREF_DEFINE_METHOD_NAME(DeleteAccount)
PREF_DEFINE_METHOD_NAME(DeleteAccountResponse)
PREF_DEFINE_METHOD_NAME(ChangeName)
PREF_DEFINE_METHOD_NAME(ChangeNameResponse)
PREF_DEFINE_METHOD_NAME(ChangePassword)
PREF_DEFINE_METHOD_NAME(ChangePasswordResponse)
PREF_DEFINE_METHOD_NAME(SetAvatar)
PREF_DEFINE_METHOD_NAME(SetAvatarResponse)
PREF_DEFINE_METHOD_NAME(SetLadderVisibility)
PREF_DEFINE_METHOD_NAME(AvatarRequest)
PREF_DEFINE_METHOD_NAME(Avatars)
PREF_DEFINE_METHOD_NAME(PlayerUpdated)
PREF_DEFINE_METHOD_NAME(SpeechBubble)
PREF_DEFINE_METHOD_NAME(PartyMessage)
PREF_DEFINE_METHOD_NAME(PartyTyping)
PREF_DEFINE_METHOD_NAME(PartyReceipt)
PREF_DEFINE_METHOD_NAME(PartyReaction)
PREF_DEFINE_METHOD_NAME(TableOrder)
PREF_DEFINE_METHOD_NAME(TrickFinished)
PREF_DEFINE_METHOD_NAME(UserGames)
PREF_DEFINE_METHOD_NAME(UserGamesRequest)
PREF_DEFINE_METHOD_NAME(Whisting)
PREF_DEFINE_METHOD_NAME(AudioSignal)
PREF_DEFINE_METHOD_NAME(FindMatch)
PREF_DEFINE_METHOD_NAME(StartPractice)
PREF_DEFINE_METHOD_NAME(SpectateRequest)
PREF_DEFINE_METHOD_NAME(SpectateState)
PREF_DEFINE_METHOD_NAME(Spectator)
PREF_DEFINE_METHOD_NAME(SpectatorList)
PREF_DEFINE_METHOD_NAME(SpectatorUpdate)
PREF_DEFINE_METHOD_NAME(AddBot)
PREF_DEFINE_METHOD_NAME(Friends)
PREF_DEFINE_METHOD_NAME(FriendMessage)
PREF_DEFINE_METHOD_NAME(FriendTyping)
PREF_DEFINE_METHOD_NAME(FriendReceipt)
PREF_DEFINE_METHOD_NAME(FriendReaction)
PREF_DEFINE_METHOD_NAME(FriendsRequest)
PREF_DEFINE_METHOD_NAME(SearchUsers)
PREF_DEFINE_METHOD_NAME(SearchUsersResult)
PREF_DEFINE_METHOD_NAME(FriendRequest)
PREF_DEFINE_METHOD_NAME(FriendRequestResponse)
PREF_DEFINE_METHOD_NAME(FriendRequestReply)
PREF_DEFINE_METHOD_NAME(CancelFriendRequest)
PREF_DEFINE_METHOD_NAME(RemoveFriend)
PREF_DEFINE_METHOD_NAME(LeaveParty)
PREF_DEFINE_METHOD_NAME(PartyInvite)
PREF_DEFINE_METHOD_NAME(CancelPartyInvite)
PREF_DEFINE_METHOD_NAME(PartyInviteReply)
PREF_DEFINE_METHOD_NAME(PartyState)
PREF_DEFINE_METHOD_NAME(Announcement)
PREF_DEFINE_METHOD_NAME(SessionEnded)
PREF_DEFINE_METHOD_NAME(DecisionOdds)
PREF_DEFINE_METHOD_NAME(RequestDecisionOdds)

// A text of the administrators that says nothing: there is none
[[nodiscard]] inline auto isBlank(const LocalizedText& text) -> bool
{ return std::empty(text.en()) and std::empty(text.ua()) and std::empty(text.ru()); }

[[nodiscard]] inline auto isInEveryLanguage(const LocalizedText& text) -> bool
{ return not std::empty(text.en()) and not std::empty(text.ua()) and not std::empty(text.ru()); }

template<typename Method>
[[nodiscard]] auto makeMessage(const Method& method) -> Message
{
    auto result = Message{};
    result.set_method(std::string{methodName<Method>()});
    result.set_payload(method.SerializeAsString());
    return result;
}

template<typename Method>
[[nodiscard]] auto makeMethod(const Message& msg) -> std::optional<Method>
{
    auto result = Method{};
    if (not result.ParseFromString(msg.payload())) {
        const auto error = fmt::format("failed to make {} from string", methodName<Method>());
        PREF_DW(error);
        return {};
    }
    return result;
}

template<typename T>
inline constexpr bool IsOptionalV = false;

template<typename T>
inline constexpr bool IsOptionalV<std::optional<T>> = true;

template<typename T>
concept Optional = IsOptionalV<std::remove_cvref_t<T>>;

template<typename F, typename Opt>
concept ValueAction = Optional<Opt> and requires(F&& f, typename std::remove_cvref_t<Opt>::value_type v) {
    { std::invoke(std::forward<F>(f), v) } -> std::same_as<void>;
};

template<typename F, typename Opt>
concept NoneAction = Optional<Opt> and requires(F&& f) {
    { std::invoke(std::forward<F>(f)) } -> std::same_as<void>;
};

inline constexpr auto OnValue = [](auto&& f) {
    return [fn = std::forward<decltype(f)>(f)](auto&& opt) -> decltype(auto)
               requires ValueAction<decltype(f), decltype(opt)>
    {
        if (opt) { fn(*opt); }
        return std::forward<decltype(opt)>(opt);
    };
};

inline constexpr auto OnNone = [](auto&& f) {
    return [fn = std::forward<decltype(f)>(f)](auto&& opt) -> decltype(auto)
               requires NoneAction<decltype(f), decltype(opt)>
    {
        if (!opt) { fn(); }
        return std::forward<decltype(opt)>(opt);
    };
};

template<typename Opt, typename F>
    requires IsOptionalV<std::decay_t<Opt>>
auto operator|(Opt&& opt, F&& f)
{ return std::invoke(std::forward<F>(f), std::forward<Opt>(opt)); }

} // namespace pref
