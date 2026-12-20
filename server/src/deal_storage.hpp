// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/bidding.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"

#include <fmt/format.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Compact on-disk encoding for `Deal` rows in `deals.data` (database version 9+).
// The rest of the server keeps using `Deal`; only the database writer packs and readers unpack.
// Every lookup table below is append-only: never reorder or remove an entry, because codes are stored on disk.
// Mirrored byte-for-byte in tools/prefdata.py (checked by tests/test_deal_storage.py).

namespace pref {

// Keep plain UTF-8 string literals between the BEGIN/END markers so tests/test_deal_storage.py can verify sync.
// clang-format off
// DEAL_STORAGE_RANKS_BEGIN
inline constexpr auto DealStorageRanks = std::array<std::string_view, 8>{
    "7", "8", "9", "10", "jack", "queen", "king", "ace",
};
// DEAL_STORAGE_RANKS_END

// DEAL_STORAGE_SUITS_BEGIN
inline constexpr auto DealStorageSuits = std::array<std::string_view, 4>{
    "spades", "clubs", "diamonds", "hearts",
};
// DEAL_STORAGE_SUITS_END

// DEAL_STORAGE_CHOICES_BEGIN
inline constexpr auto DealStorageChoices = std::array<std::string_view, 39>{
    "",
    "Pass",
    "Whist",
    "Half-whist",
    "PassWhist",
    "PassPass",
    "Misère",
    "Mis.WT",
    "9 WT",
    "Openly",
    "Closed",
    "Catch",
    "Check",
    "Trust",
    "6♠", "6♣", "6♦", "6♥", "6",
    "7♠", "7♣", "7♦", "7♥", "7",
    "8♠", "8♣", "8♦", "8♥", "8",
    "9♠", "9♣", "9♦", "9♥", "9",
    "10♠", "10♣", "10♦", "10♥", "10",
};
// DEAL_STORAGE_CHOICES_END
// clang-format on

inline constexpr auto DealStorageMaxPlayers = 7uz;
inline constexpr auto DealStorageCardCount = std::size(DealStorageRanks) * std::size(DealStorageSuits);

namespace detail {

[[nodiscard]] consteval auto hasDealStorageChoice(const std::string_view choice) noexcept -> bool
{
    for (const auto entry : DealStorageChoices) {
        if (entry == choice) { return true; }
    }
    return false;
}

static_assert(std::size(DealStorageRanks) == 8uz);
static_assert(std::size(DealStorageSuits) == 4uz);
static_assert(DealStorageCardCount == 32uz);
static_assert(std::size(DealStorageChoices) <= 256uz);
static_assert(DealStorageChoices[0].empty());

static_assert(DealStorageRanks[0] == PREF_SEVEN);
static_assert(DealStorageRanks[1] == PREF_EIGHT);
static_assert(DealStorageRanks[2] == PREF_NINE);
static_assert(DealStorageRanks[3] == PREF_TEN);
static_assert(DealStorageRanks[4] == PREF_JACK);
static_assert(DealStorageRanks[5] == PREF_QUEEN);
static_assert(DealStorageRanks[6] == PREF_KING);
static_assert(DealStorageRanks[7] == PREF_ACE);

static_assert(DealStorageSuits[0] == PREF_SPADES);
static_assert(DealStorageSuits[1] == PREF_CLUBS);
static_assert(DealStorageSuits[2] == PREF_DIAMONDS);
static_assert(DealStorageSuits[3] == PREF_HEARTS);

static_assert(hasDealStorageChoice(PREF_PASS));
static_assert(hasDealStorageChoice(PREF_WHIST));
static_assert(hasDealStorageChoice(PREF_HALF_WHIST));
static_assert(hasDealStorageChoice(PREF_PASS_WHIST));
static_assert(hasDealStorageChoice(PREF_PASS_PASS));
static_assert(hasDealStorageChoice(PREF_MISER));
static_assert(hasDealStorageChoice(PREF_MISER_WT));
static_assert(hasDealStorageChoice(PREF_NINE_WT));
static_assert(hasDealStorageChoice(PREF_OPENLY));
static_assert(hasDealStorageChoice("Closed"));
static_assert(hasDealStorageChoice(PREF_CATCH));
static_assert(hasDealStorageChoice(PREF_CHECK));
static_assert(hasDealStorageChoice(PREF_TRUST));
static_assert([]() consteval {
    for (const auto bid : bidding::Order) {
        if (not hasDealStorageChoice(bid)) { return false; }
    }
    return true;
}());

[[nodiscard]] inline auto dealStorageCardNames() -> const std::array<std::string, DealStorageCardCount>&
{
    static const auto names = [] {
        auto result = std::array<std::string, DealStorageCardCount>{};
        for (auto suit = 0uz; suit < std::size(DealStorageSuits); ++suit) {
            for (auto rank = 0uz; rank < std::size(DealStorageRanks); ++rank) {
                result[(suit * std::size(DealStorageRanks)) + rank]
                    = fmt::format("{}{}{}", DealStorageRanks[rank], PREF_OF_, DealStorageSuits[suit]);
            }
        }
        return result;
    }();
    return names;
}

[[nodiscard]] inline auto encodeCardId(const std::string_view card) -> std::optional<std::uint8_t>
{
    static const auto table = [] {
        auto result = std::unordered_map<std::string_view, std::uint8_t>{};
        const auto& names = dealStorageCardNames();
        result.reserve(std::size(names));
        for (auto i = 0uz; i < std::size(names); ++i) { result.emplace(names[i], static_cast<std::uint8_t>(i)); }
        return result;
    }();
    const auto it = table.find(card);
    if (it == std::end(table)) { return std::nullopt; }
    return it->second;
}

[[nodiscard]] inline auto decodeCardId(const std::uint8_t cardId) -> const std::string&
{
    if (cardId >= DealStorageCardCount) {
        throw std::runtime_error{fmt::format("invalid card id {}", static_cast<unsigned>(cardId))};
    }
    return dealStorageCardNames()[cardId];
}

[[nodiscard]] inline auto encodeChoiceId(const std::string_view choice) -> std::optional<std::uint8_t>
{
    static const auto table = [] {
        auto result = std::unordered_map<std::string_view, std::uint8_t>{};
        result.reserve(std::size(DealStorageChoices));
        for (auto i = 0uz; i < std::size(DealStorageChoices); ++i) {
            result.emplace(DealStorageChoices[i], static_cast<std::uint8_t>(i));
        }
        return result;
    }();
    const auto it = table.find(choice);
    if (it == std::end(table)) { return std::nullopt; }
    return it->second;
}

[[nodiscard]] inline auto decodeChoiceId(const std::uint8_t choiceId) -> std::string_view
{
    if (choiceId >= std::size(DealStorageChoices)) {
        throw std::runtime_error{fmt::format("invalid choice id {}", static_cast<unsigned>(choiceId))};
    }
    return DealStorageChoices[choiceId];
}

[[nodiscard]] constexpr auto hexNibble(const char c) noexcept -> int
{
    if (c >= '0' and c <= '9') { return c - '0'; }
    if (c >= 'a' and c <= 'f') { return (c - 'a') + 10; }
    return -1;
}

[[nodiscard]] inline auto isValidUtf8(const std::string_view text) noexcept -> bool
{
    for (auto i = 0uz; i < std::size(text);) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u and b0 <= 0xDFu) {
            if (i + 1uz >= std::size(text)) { return false; }
            const auto b1 = static_cast<unsigned char>(text[i + 1uz]);
            if ((b1 & 0xC0u) != 0x80u) { return false; }
            i += 2uz;
            continue;
        }
        if (b0 >= 0xE0u and b0 <= 0xEFu) {
            if (i + 2uz >= std::size(text)) { return false; }
            const auto b1 = static_cast<unsigned char>(text[i + 1uz]);
            const auto b2 = static_cast<unsigned char>(text[i + 2uz]);
            if ((b1 & 0xC0u) != 0x80u or (b2 & 0xC0u) != 0x80u) { return false; }
            if (b0 == 0xE0u and b1 < 0xA0u) { return false; } // overlong
            if (b0 == 0xEDu and b1 >= 0xA0u) { return false; } // UTF-16 surrogates
            i += 3uz;
            continue;
        }
        if (b0 >= 0xF0u and b0 <= 0xF4u) {
            if (i + 3uz >= std::size(text)) { return false; }
            const auto b1 = static_cast<unsigned char>(text[i + 1uz]);
            const auto b2 = static_cast<unsigned char>(text[i + 2uz]);
            const auto b3 = static_cast<unsigned char>(text[i + 3uz]);
            if ((b1 & 0xC0u) != 0x80u or (b2 & 0xC0u) != 0x80u or (b3 & 0xC0u) != 0x80u) { return false; }
            if (b0 == 0xF0u and b1 < 0x90u) { return false; } // overlong
            if (b0 == 0xF4u and b1 >= 0x90u) { return false; } // > U+10FFFF
            i += 4uz;
            continue;
        }
        return false;
    }
    return true;
}

// Encodes a canonical lowercase UUID to 16 raw bytes; returns nullopt if `id` is not one.
[[nodiscard]] inline auto parseCanonicalUuid(const std::string_view id) -> std::optional<std::string>
{
    if (std::size(id) != 36uz) { return std::nullopt; }
    if (id[8] != '-' or id[13] != '-' or id[18] != '-' or id[23] != '-') { return std::nullopt; }
    auto bytes = std::string{};
    bytes.reserve(16uz);
    auto pos = 0uz;
    for (auto out = 0uz; out < 16uz; ++out) {
        if (pos == 8uz or pos == 13uz or pos == 18uz or pos == 23uz) { ++pos; }
        const auto hi = hexNibble(id[pos]);
        const auto lo = hexNibble(id[pos + 1uz]);
        if (hi < 0 or lo < 0) { return std::nullopt; }
        bytes.push_back(static_cast<char>((hi << 4) | lo));
        pos += 2uz;
    }
    return bytes;
}

[[nodiscard]] inline auto formatUuid(const std::string_view bytes) -> std::string
{
    static constexpr char hex[] = "0123456789abcdef";
    auto result = std::string{};
    result.reserve(36uz);
    for (auto i = 0uz; i < 16uz; ++i) {
        if (i == 4uz or i == 6uz or i == 8uz or i == 10uz) { result.push_back('-'); }
        const auto b = static_cast<unsigned char>(bytes[i]);
        result.push_back(hex[b >> 4u]);
        result.push_back(hex[b & 0x0Fu]);
    }
    return result;
}

[[nodiscard]] inline auto encodePlayerId(const std::string_view id) -> std::optional<std::string>
{
    if (id.empty()) { return std::nullopt; }
    if (auto uuid = parseCanonicalUuid(id)) { return uuid; }
    if (std::size(id) == 16uz) { return std::nullopt; } // ambiguous with raw UUID bytes
    return std::string{id};
}

[[nodiscard]] inline auto decodePlayerId(const std::string_view bytes) -> std::string
{
    if (bytes.empty()) { throw std::runtime_error{"empty player entry in StoredDeal"}; }
    if (std::size(bytes) == 16uz) { return formatUuid(bytes); }
    if (not isValidUtf8(bytes)) { throw std::runtime_error{"invalid UTF-8 player ID in StoredDeal"}; }
    return std::string{bytes};
}

[[nodiscard]] inline auto decodePlayerRef(const std::vector<std::string>& players, const std::uint64_t ref)
    -> std::string_view
{
    if (ref == 0u) { return {}; }
    if (ref > std::size(players)) {
        throw std::runtime_error{fmt::format("player ref {} out of range ({})", ref, std::size(players))};
    }
    return players[ref - 1u];
}

[[nodiscard]] inline auto decodeMapPlayerRefs(
    const std::string_view encodedRefs,
    const std::size_t entryCount,
    const std::size_t playerCount,
    const std::string_view fieldName) -> std::vector<std::uint8_t>
{
    auto refs = std::vector<std::uint8_t>{};
    refs.reserve(entryCount);
    if (encodedRefs.empty()) {
        if (entryCount > playerCount) {
            throw std::runtime_error{
                fmt::format("{} has {} entries for {} players", fieldName, entryCount, playerCount)};
        }
        for (auto i = 0uz; i < entryCount; ++i) { refs.push_back(static_cast<std::uint8_t>(i + 1uz)); }
        return refs;
    }
    if (std::size(encodedRefs) != entryCount) {
        throw std::runtime_error{
            fmt::format("{} size {} does not match {} entries", fieldName, std::size(encodedRefs), entryCount)};
    }
    auto seen = std::array<bool, DealStorageMaxPlayers + 1uz>{};
    for (const auto ch : encodedRefs) {
        const auto ref = static_cast<std::uint8_t>(ch);
        if (ref > playerCount) {
            throw std::runtime_error{
                fmt::format("{} player ref {} out of range ({})", fieldName, static_cast<unsigned>(ref), playerCount)};
        }
        if (seen[ref]) {
            throw std::runtime_error{
                fmt::format("duplicate player ref {} in {}", static_cast<unsigned>(ref), fieldName)};
        }
        seen[ref] = true;
        refs.push_back(ref);
    }
    return refs;
}

[[nodiscard]] inline auto isSequentialRefs(const std::vector<std::uint8_t>& refs) noexcept -> bool
{
    for (auto i = 0uz; i < std::size(refs); ++i) {
        if (refs[i] != i + 1uz) { return false; }
    }
    return true;
}

[[nodiscard]] inline auto hasAnyNonLegacyField(const StoredDeal& stored) noexcept -> bool
{
    return stored.players_size() > 0
        or stored.has_id()
        or stored.hand_cards_size() > 0
        or stored.has_talon()
        or stored.has_discarded()
        or stored.has_declarer()
        or stored.has_contract()
        or stored.has_decisions()
        or stored.trick_counts_size() > 0
        or stored.scores_size() > 0
        or stored.has_plays()
        or stored.has_trick_winners()
        or stored.has_bids()
        or stored.has_whisting()
        or stored.has_forehand()
        or stored.has_table_order_size()
        or stored.has_end()
        or stored.has_server_version()
        or stored.has_trick_sizes()
        or stored.has_hand_players()
        or stored.has_decision_players()
        or stored.has_trick_count_players()
        or stored.has_score_players()
        or stored.has_how_to_play()
        or stored.has_offer_player()
        or stored.has_offer_tricks()
        or not stored.unknown_fields().empty();
}

} // namespace detail

[[nodiscard]] inline auto serializeDealDeterministic(const Deal& deal) -> std::string
{
    auto result = std::string{};
    {
        auto out = google::protobuf::io::StringOutputStream{&result};
        auto coded = google::protobuf::io::CodedOutputStream{&out};
        coded.SetSerializationDeterministic(true);
        if (not deal.SerializeToCodedStream(&coded)) {
            throw std::runtime_error{"failed to serialize Deal deterministically"};
        }
    }
    return result;
}

[[nodiscard]] inline auto unpackDeal(const StoredDeal& stored) -> Deal
{
    auto deal = Deal{};
    if (stored.has_legacy()) {
        if (detail::hasAnyNonLegacyField(stored)) {
            throw std::runtime_error{"StoredDeal has both legacy and compact fields set"};
        }
        const auto legacy = stored.legacy();
        if (not deal.ParseFromArray(legacy.data(), static_cast<int>(legacy.size()))) {
            throw std::runtime_error{"can't parse legacy Deal bytes in StoredDeal"};
        }
        return deal;
    }

    if (static_cast<std::size_t>(stored.players_size()) > DealStorageMaxPlayers) {
        throw std::runtime_error{fmt::format("StoredDeal has too many players: {}", stored.players_size())};
    }
    auto players = std::vector<std::string>{};
    players.reserve(static_cast<std::size_t>(stored.players_size()));
    auto uniquePlayers = std::unordered_set<std::string>{};
    uniquePlayers.reserve(static_cast<std::size_t>(stored.players_size()));
    for (const auto& rawPlayer : stored.players()) {
        auto id = detail::decodePlayerId(rawPlayer);
        if (not uniquePlayers.insert(id).second) { throw std::runtime_error{"duplicate player ID in StoredDeal"}; }
        players.push_back(std::move(id));
    }

    const auto playerCount = std::size(players);
    const auto tableOrderSize
        = stored.has_table_order_size() ? static_cast<std::size_t>(stored.table_order_size()) : 0uz;
    if (tableOrderSize > playerCount) {
        throw std::runtime_error{
            fmt::format("table_order_size {} exceeds player count {}", tableOrderSize, playerCount)};
    }
    for (auto i = 0uz; i < tableOrderSize; ++i) { deal.add_table_order(players[i]); }

    if (stored.has_id()) { deal.set_id(stored.id()); }
    if (stored.has_declarer()) { deal.set_declarer_id(detail::decodePlayerRef(players, stored.declarer())); }
    if (stored.has_contract()) {
        const auto choice = stored.contract();
        if (choice > std::numeric_limits<std::uint8_t>::max()) {
            throw std::runtime_error{fmt::format("invalid contract choice id {}", choice)};
        }
        deal.set_contract(detail::decodeChoiceId(static_cast<std::uint8_t>(choice)));
    }
    if (stored.has_forehand()) { deal.set_forehand_id(detail::decodePlayerRef(players, stored.forehand())); }
    if (stored.has_end()) { deal.set_end(stored.end()); }
    if (stored.has_server_version()) { deal.set_server_version(stored.server_version()); }
    if (stored.has_offer_player()) {
        deal.set_offer_player_id(detail::decodePlayerRef(players, stored.offer_player()));
    }
    if (stored.has_offer_tricks()) { deal.set_offer_tricks(stored.offer_tricks()); }

    if (stored.has_talon()) {
        for (const auto ch : stored.talon()) { deal.add_talon(detail::decodeCardId(static_cast<std::uint8_t>(ch))); }
    }
    if (stored.has_discarded()) {
        for (const auto ch : stored.discarded()) {
            deal.add_discarded_cards(detail::decodeCardId(static_cast<std::uint8_t>(ch)));
        }
    }

    const auto handRefs = detail::decodeMapPlayerRefs(
        stored.has_hand_players() ? std::string_view{stored.hand_players()} : std::string_view{},
        static_cast<std::size_t>(stored.hand_cards_size()),
        playerCount,
        "hand_players");
    for (auto i = 0uz; i < std::size(handRefs); ++i) {
        const auto playerId = std::string{detail::decodePlayerRef(players, handRefs[i])};
        auto& series = (*deal.mutable_hands())[playerId];
        for (const auto ch : stored.hand_cards(static_cast<int>(i))) {
            series.add_cards(detail::decodeCardId(static_cast<std::uint8_t>(ch)));
        }
    }

    const auto decisionsBytes = stored.has_decisions() ? std::string_view{stored.decisions()} : std::string_view{};
    const auto decisionRefs = detail::decodeMapPlayerRefs(
        stored.has_decision_players() ? std::string_view{stored.decision_players()} : std::string_view{},
        std::size(decisionsBytes),
        playerCount,
        "decision_players");
    for (auto i = 0uz; i < std::size(decisionRefs); ++i) {
        const auto playerId = std::string{detail::decodePlayerRef(players, decisionRefs[i])};
        (*deal.mutable_decisions())[playerId]
            = std::string{detail::decodeChoiceId(static_cast<std::uint8_t>(decisionsBytes[i]))};
    }

    const auto trickCountRefs = detail::decodeMapPlayerRefs(
        stored.has_trick_count_players() ? std::string_view{stored.trick_count_players()} : std::string_view{},
        static_cast<std::size_t>(stored.trick_counts_size()),
        playerCount,
        "trick_count_players");
    for (auto i = 0uz; i < std::size(trickCountRefs); ++i) {
        const auto playerId = std::string{detail::decodePlayerRef(players, trickCountRefs[i])};
        (*deal.mutable_tricks())[playerId] = stored.trick_counts(static_cast<int>(i));
    }

    if (stored.scores_size() % 4 != 0) {
        throw std::runtime_error{fmt::format("scores count {} is not a multiple of 4", stored.scores_size())};
    }
    const auto scoreEntries = static_cast<std::size_t>(stored.scores_size()) / 4uz;
    const auto scoreRefs = detail::decodeMapPlayerRefs(
        stored.has_score_players() ? std::string_view{stored.score_players()} : std::string_view{},
        scoreEntries,
        playerCount,
        "score_players");
    for (auto i = 0uz; i < std::size(scoreRefs); ++i) {
        const auto playerId = std::string{detail::decodePlayerRef(players, scoreRefs[i])};
        const auto base = static_cast<int>(i * 4uz);
        auto& score = (*deal.mutable_scores())[playerId];
        score.set_pool(stored.scores(base));
        score.set_dump(stored.scores(base + 1));
        score.set_whists(stored.scores(base + 2));
        score.set_mmr(stored.scores(base + 3));
    }

    if (stored.has_how_to_play()) {
        const auto bytes = std::string_view{stored.how_to_play()};
        if (std::size(bytes) % 2uz != 0uz) { throw std::runtime_error{"how_to_play byte length must be even"}; }
        auto seen = std::array<bool, DealStorageMaxPlayers + 1uz>{};
        for (auto i = 0uz; i < std::size(bytes); i += 2uz) {
            const auto ref = static_cast<std::uint8_t>(bytes[i]);
            if (ref > playerCount) {
                throw std::runtime_error{
                    fmt::format("how_to_play player ref {} out of range", static_cast<unsigned>(ref))};
            }
            if (seen[ref]) {
                throw std::runtime_error{
                    fmt::format("duplicate player ref {} in how_to_play", static_cast<unsigned>(ref))};
            }
            seen[ref] = true;
            const auto choice = detail::decodeChoiceId(static_cast<std::uint8_t>(bytes[i + 1uz]));
            (*deal.mutable_how_to_play())[std::string{detail::decodePlayerRef(players, ref)}] = std::string{choice};
        }
    }

    if (stored.has_bids()) {
        const auto bytes = std::string_view{stored.bids()};
        if (std::size(bytes) % 2uz != 0uz) { throw std::runtime_error{"bids byte length must be even"}; }
        for (auto i = 0uz; i < std::size(bytes); i += 2uz) {
            auto* action = deal.add_bids();
            action->set_player_id(detail::decodePlayerRef(players, static_cast<std::uint8_t>(bytes[i])));
            action->set_choice(detail::decodeChoiceId(static_cast<std::uint8_t>(bytes[i + 1uz])));
        }
    }

    if (stored.has_whisting()) {
        const auto bytes = std::string_view{stored.whisting()};
        if (std::size(bytes) % 2uz != 0uz) { throw std::runtime_error{"whisting byte length must be even"}; }
        for (auto i = 0uz; i < std::size(bytes); i += 2uz) {
            auto* action = deal.add_whisting();
            action->set_player_id(detail::decodePlayerRef(players, static_cast<std::uint8_t>(bytes[i])));
            action->set_choice(detail::decodeChoiceId(static_cast<std::uint8_t>(bytes[i + 1uz])));
        }
    }

    const auto winners = stored.has_trick_winners() ? std::string_view{stored.trick_winners()} : std::string_view{};
    const auto plays = stored.has_plays() ? std::string_view{stored.plays()} : std::string_view{};
    const auto trickSizes = stored.has_trick_sizes() ? std::string_view{stored.trick_sizes()} : std::string_view{};
    const auto numTricks = std::size(winners);
    if (trickSizes.empty()) {
        if (std::size(plays) != numTricks * 3uz) {
            throw std::runtime_error{
                fmt::format("plays size {} does not match {} tricks of 3", std::size(plays), numTricks)};
        }
    } else {
        if (std::size(trickSizes) != numTricks) {
            throw std::runtime_error{
                fmt::format("trick_sizes length {} does not match {} tricks", std::size(trickSizes), numTricks)};
        }
        auto expectedPlays = 0uz;
        for (const auto ch : trickSizes) { expectedPlays += static_cast<std::uint8_t>(ch); }
        if (expectedPlays != std::size(plays)) {
            throw std::runtime_error{
                fmt::format("plays size {} does not match trick_sizes total {}", std::size(plays), expectedPlays)};
        }
    }

    auto playIndex = 0uz;
    for (auto t = 0uz; t < numTricks; ++t) {
        auto* trick = deal.add_trick_history();
        trick->set_winner_player_id(detail::decodePlayerRef(players, static_cast<std::uint8_t>(winners[t])));
        const auto trickSize = trickSizes.empty() ? 3uz : static_cast<std::uint8_t>(trickSizes[t]);
        for (auto p = 0uz; p < trickSize; ++p) {
            const auto packed = static_cast<std::uint8_t>(plays[playIndex++]);
            const auto cardId = static_cast<std::uint8_t>(packed & 0x1Fu);
            const auto ref = static_cast<std::uint8_t>(packed >> 5u);
            auto* play = trick->add_plays();
            play->set_player_id(detail::decodePlayerRef(players, ref));
            play->set_card(detail::decodeCardId(cardId));
        }
    }

    return deal;
}

[[nodiscard]] inline auto packDeal(const Deal& deal) -> StoredDeal
{
    const auto makeLegacy = [&] {
        auto legacy = StoredDeal{};
        legacy.set_legacy(serializeDealDeterministic(deal));
        return legacy;
    };

    auto stored = StoredDeal{};
    auto players = std::vector<std::string>{};
    players.reserve(DealStorageMaxPlayers);
    const auto findPlayer = [&](const std::string_view id) -> std::optional<std::uint8_t> {
        if (id.empty()) { return std::uint8_t{0}; }
        for (auto i = 0uz; i < std::size(players); ++i) {
            if (players[i] == id) { return static_cast<std::uint8_t>(i + 1uz); }
        }
        return std::nullopt;
    };
    const auto refOf = [&](const std::string_view id) -> std::uint8_t { return *findPlayer(id); };

    for (const auto& rawId : deal.table_order()) {
        if (rawId.empty()) { return makeLegacy(); }
        if (findPlayer(rawId)) { return makeLegacy(); } // duplicate in table_order
        if (std::size(players) >= DealStorageMaxPlayers) { return makeLegacy(); }
        players.push_back(rawId);
    }

    auto extras = std::vector<std::string>{};
    const auto notePlayer = [&](const std::string_view id) {
        if (id.empty() or findPlayer(id)) { return; }
        extras.emplace_back(id);
    };

    if (deal.has_declarer_id()) { notePlayer(deal.declarer_id()); }
    if (deal.has_forehand_id()) { notePlayer(deal.forehand_id()); }
    if (deal.has_offer_player_id()) { notePlayer(deal.offer_player_id()); }
    for (const auto& [id, _] : deal.hands()) { notePlayer(id); }
    for (const auto& [id, _] : deal.decisions()) { notePlayer(id); }
    for (const auto& [id, _] : deal.tricks()) { notePlayer(id); }
    for (const auto& [id, _] : deal.scores()) { notePlayer(id); }
    for (const auto& [id, _] : deal.how_to_play()) { notePlayer(id); }
    for (const auto& action : deal.bids()) { notePlayer(action.player_id()); }
    for (const auto& action : deal.whisting()) { notePlayer(action.player_id()); }
    for (const auto& trick : deal.trick_history()) {
        notePlayer(trick.winner_player_id());
        for (const auto& play : trick.plays()) { notePlayer(play.player_id()); }
    }

    std::ranges::sort(extras);
    extras.erase(std::ranges::unique(extras).begin(), extras.end());
    for (auto& id : extras) {
        if (std::size(players) >= DealStorageMaxPlayers) { return makeLegacy(); }
        players.push_back(std::move(id));
    }
    if (std::size(players) > DealStorageMaxPlayers) { return makeLegacy(); }

    for (const auto& id : players) {
        auto encoded = detail::encodePlayerId(id);
        if (not encoded) { return makeLegacy(); }
        stored.add_players(std::move(*encoded));
    }
    if (deal.table_order_size() > 0) {
        stored.set_table_order_size(static_cast<std::uint32_t>(deal.table_order_size()));
    }

    if (deal.has_id()) { stored.set_id(deal.id()); }
    if (deal.has_declarer_id()) { stored.set_declarer(refOf(deal.declarer_id())); }
    if (deal.has_contract()) {
        const auto choice = detail::encodeChoiceId(deal.contract());
        if (not choice) { return makeLegacy(); }
        stored.set_contract(*choice);
    }
    if (deal.has_forehand_id()) { stored.set_forehand(refOf(deal.forehand_id())); }
    if (deal.has_end()) { stored.set_end(deal.end()); }
    if (deal.has_server_version()) { stored.set_server_version(deal.server_version()); }
    if (deal.has_offer_player_id()) { stored.set_offer_player(refOf(deal.offer_player_id())); }
    if (deal.has_offer_tricks()) { stored.set_offer_tricks(deal.offer_tricks()); }

    if (deal.talon_size() > 0) {
        auto talon = std::string{};
        talon.reserve(static_cast<std::size_t>(deal.talon_size()));
        for (const auto& card : deal.talon()) {
            const auto cardId = detail::encodeCardId(card);
            if (not cardId) { return makeLegacy(); }
            talon.push_back(static_cast<char>(*cardId));
        }
        stored.set_talon(std::move(talon));
    }
    if (deal.discarded_cards_size() > 0) {
        auto discarded = std::string{};
        discarded.reserve(static_cast<std::size_t>(deal.discarded_cards_size()));
        for (const auto& card : deal.discarded_cards()) {
            const auto cardId = detail::encodeCardId(card);
            if (not cardId) { return makeLegacy(); }
            discarded.push_back(static_cast<char>(*cardId));
        }
        stored.set_discarded(std::move(discarded));
    }

    if (not deal.hands().empty()) {
        auto entries = std::vector<std::pair<std::uint8_t, const StringSeries*>>{};
        entries.reserve(deal.hands().size());
        for (const auto& [id, series] : deal.hands()) { entries.emplace_back(refOf(id), &series); }
        std::ranges::sort(entries, std::less{}, &decltype(entries)::value_type::first);
        auto refs = std::vector<std::uint8_t>{};
        refs.reserve(std::size(entries));
        for (const auto& [ref, series] : entries) {
            refs.push_back(ref);
            auto cards = std::string{};
            cards.reserve(static_cast<std::size_t>(series->cards_size()));
            for (const auto& card : series->cards()) {
                const auto cardId = detail::encodeCardId(card);
                if (not cardId) { return makeLegacy(); }
                cards.push_back(static_cast<char>(*cardId));
            }
            stored.add_hand_cards(std::move(cards));
        }
        if (not detail::isSequentialRefs(refs)) {
            stored.set_hand_players(std::string{reinterpret_cast<const char*>(refs.data()), std::size(refs)});
        }
    }

    if (not deal.decisions().empty()) {
        auto entries = std::vector<std::pair<std::uint8_t, std::string_view>>{};
        entries.reserve(deal.decisions().size());
        for (const auto& [id, choice] : deal.decisions()) { entries.emplace_back(refOf(id), choice); }
        std::ranges::sort(entries, std::less{}, &decltype(entries)::value_type::first);
        auto refs = std::vector<std::uint8_t>{};
        auto choices = std::string{};
        refs.reserve(std::size(entries));
        choices.reserve(std::size(entries));
        for (const auto& [ref, choice] : entries) {
            const auto choiceId = detail::encodeChoiceId(choice);
            if (not choiceId) { return makeLegacy(); }
            refs.push_back(ref);
            choices.push_back(static_cast<char>(*choiceId));
        }
        stored.set_decisions(std::move(choices));
        if (not detail::isSequentialRefs(refs)) {
            stored.set_decision_players(std::string{reinterpret_cast<const char*>(refs.data()), std::size(refs)});
        }
    }

    if (not deal.tricks().empty()) {
        auto entries = std::vector<std::pair<std::uint8_t, std::int32_t>>{};
        entries.reserve(deal.tricks().size());
        for (const auto& [id, count] : deal.tricks()) { entries.emplace_back(refOf(id), count); }
        std::ranges::sort(entries, std::less{}, &decltype(entries)::value_type::first);
        auto refs = std::vector<std::uint8_t>{};
        refs.reserve(std::size(entries));
        for (const auto& [ref, count] : entries) {
            refs.push_back(ref);
            stored.add_trick_counts(count);
        }
        if (not detail::isSequentialRefs(refs)) {
            stored.set_trick_count_players(std::string{reinterpret_cast<const char*>(refs.data()), std::size(refs)});
        }
    }

    if (not deal.scores().empty()) {
        auto entries = std::vector<std::pair<std::uint8_t, const DealPlayerScore*>>{};
        entries.reserve(deal.scores().size());
        for (const auto& [id, score] : deal.scores()) {
            if (not score.has_pool() or not score.has_dump() or not score.has_whists() or not score.has_mmr()) {
                return makeLegacy();
            }
            entries.emplace_back(refOf(id), &score);
        }
        std::ranges::sort(entries, std::less{}, &decltype(entries)::value_type::first);
        auto refs = std::vector<std::uint8_t>{};
        refs.reserve(std::size(entries));
        for (const auto& [ref, score] : entries) {
            refs.push_back(ref);
            stored.add_scores(score->pool());
            stored.add_scores(score->dump());
            stored.add_scores(score->whists());
            stored.add_scores(score->mmr());
        }
        if (not detail::isSequentialRefs(refs)) {
            stored.set_score_players(std::string{reinterpret_cast<const char*>(refs.data()), std::size(refs)});
        }
    }

    if (not deal.how_to_play().empty()) {
        auto entries = std::vector<std::pair<std::uint8_t, std::string_view>>{};
        entries.reserve(deal.how_to_play().size());
        for (const auto& [id, choice] : deal.how_to_play()) { entries.emplace_back(refOf(id), choice); }
        std::ranges::sort(entries, std::less{}, &decltype(entries)::value_type::first);
        auto bytes = std::string{};
        bytes.reserve(std::size(entries) * 2uz);
        for (const auto& [ref, choice] : entries) {
            const auto choiceId = detail::encodeChoiceId(choice);
            if (not choiceId) { return makeLegacy(); }
            bytes.push_back(static_cast<char>(ref));
            bytes.push_back(static_cast<char>(*choiceId));
        }
        stored.set_how_to_play(std::move(bytes));
    }

    if (deal.bids_size() > 0) {
        auto bytes = std::string{};
        bytes.reserve(static_cast<std::size_t>(deal.bids_size()) * 2uz);
        for (const auto& action : deal.bids()) {
            if (not action.has_player_id() or not action.has_choice()) { return makeLegacy(); }
            const auto choiceId = detail::encodeChoiceId(action.choice());
            if (not choiceId) { return makeLegacy(); }
            bytes.push_back(static_cast<char>(refOf(action.player_id())));
            bytes.push_back(static_cast<char>(*choiceId));
        }
        stored.set_bids(std::move(bytes));
    }

    if (deal.whisting_size() > 0) {
        auto bytes = std::string{};
        bytes.reserve(static_cast<std::size_t>(deal.whisting_size()) * 2uz);
        for (const auto& action : deal.whisting()) {
            if (not action.has_player_id() or not action.has_choice()) { return makeLegacy(); }
            const auto choiceId = detail::encodeChoiceId(action.choice());
            if (not choiceId) { return makeLegacy(); }
            bytes.push_back(static_cast<char>(refOf(action.player_id())));
            bytes.push_back(static_cast<char>(*choiceId));
        }
        stored.set_whisting(std::move(bytes));
    }

    if (deal.trick_history_size() > 0) {
        auto winners = std::string{};
        auto plays = std::string{};
        auto trickSizes = std::string{};
        auto nonDefaultSize = false;
        winners.reserve(static_cast<std::size_t>(deal.trick_history_size()));
        trickSizes.reserve(static_cast<std::size_t>(deal.trick_history_size()));
        for (const auto& trick : deal.trick_history()) {
            if (not trick.has_winner_player_id()) { return makeLegacy(); }
            if (trick.plays_size() > 255) { return makeLegacy(); }
            const auto size = static_cast<std::size_t>(trick.plays_size());
            if (size != 3uz) { nonDefaultSize = true; }
            trickSizes.push_back(static_cast<char>(size));
            winners.push_back(static_cast<char>(refOf(trick.winner_player_id())));
            for (const auto& play : trick.plays()) {
                if (not play.has_player_id() or not play.has_card()) { return makeLegacy(); }
                const auto cardId = detail::encodeCardId(play.card());
                if (not cardId) { return makeLegacy(); }
                const auto ref = refOf(play.player_id());
                plays.push_back(static_cast<char>(static_cast<std::uint8_t>(*cardId | (ref << 5u))));
            }
        }
        stored.set_trick_winners(std::move(winners));
        if (not plays.empty()) { stored.set_plays(std::move(plays)); }
        if (nonDefaultSize) { stored.set_trick_sizes(std::move(trickSizes)); }
    }

    // Guarantee exact preservation: if anything differs (unknown fields, missing presence, etc.), keep legacy bytes.
    const auto originalBytes = serializeDealDeterministic(deal);
    try {
        if (serializeDealDeterministic(unpackDeal(stored)) != originalBytes) {
            auto legacy = StoredDeal{};
            legacy.set_legacy(originalBytes);
            return legacy;
        }
    } catch (...) {
        auto legacy = StoredDeal{};
        legacy.set_legacy(originalBytes);
        return legacy;
    }

    return stored;
}

[[nodiscard]] inline auto legacyStoredDealBytes(const std::string_view rawDealBytes) -> std::string
{
    auto stored = StoredDeal{};
    stored.set_legacy(rawDealBytes);
    return stored.SerializeAsString();
}

[[nodiscard]] inline auto storedDealBytes(const Deal& deal) -> std::string
{ return packDeal(deal).SerializeAsString(); }

[[nodiscard]] inline auto dealFromStoredBytes(const std::string_view bytes) -> Deal
{
    auto stored = StoredDeal{};
    if (not stored.ParseFromArray(bytes.data(), static_cast<int>(bytes.size()))) {
        throw std::runtime_error{"can't parse StoredDeal"};
    }
    return unpackDeal(stored);
}

} // namespace pref
