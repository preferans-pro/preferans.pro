// SPDX-License-Identifier: AGPL-3.0-only
// The rules of a deal as the practice bots see them: the cards as bits, the contracts, and what a deal is worth.
#pragma once

#include "common/common.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <string_view>

namespace pref::bot {

// A card is suit * 8 + rank: the suits spades, clubs, hearts, diamonds, the ranks from the seven to the ace. A set of
// cards is a mask of 32 bits.
using Cards = std::uint32_t;
inline constexpr auto Seats = 3;
inline constexpr auto Tricks = 10;
inline constexpr auto NoSuit = -1;

inline constexpr auto SuitNames = std::array<std::string_view, 4>{PREF_SPADES, PREF_CLUBS, PREF_HEARTS, PREF_DIAMONDS};
inline constexpr auto RankNames = std::array<std::string_view, 8>{
    PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};

[[nodiscard]] constexpr auto suitOf(const int card) noexcept -> int
{ return card / 8; }

[[nodiscard]] constexpr auto rankOf(const int card) noexcept -> int
{ return card % 8; }

[[nodiscard]] constexpr auto bit(const int card) noexcept -> Cards
{ return Cards{1} << static_cast<unsigned>(card); }

[[nodiscard]] constexpr auto suitCards(const int suit) noexcept -> Cards
{ return suit < 0 ? 0 : Cards{0xFF} << static_cast<unsigned>(suit * 8); }

[[nodiscard]] constexpr auto count(const Cards cards) noexcept -> int
{ return std::popcount(cards); }

[[nodiscard]] constexpr auto lowest(const Cards cards) noexcept -> int
{ return std::countr_zero(cards); }

[[nodiscard]] constexpr auto highest(const Cards cards) noexcept -> int
{ return 31 - std::countl_zero(cards); }

[[nodiscard]] inline auto suitIndex(const std::string_view suit) noexcept -> int
{
    for (auto i = 0; i < 4; ++i) {
        if (SuitNames[static_cast<std::size_t>(i)] == suit) { return i; }
    }
    return NoSuit;
}

[[nodiscard]] inline auto encode(const std::string_view card) noexcept -> int
{
    const auto at = card.find(PREF_OF_);
    if (at == std::string_view::npos) { return -1; }
    const auto suit = suitIndex(card.substr(at + 4));
    if (suit < 0) { return -1; }
    for (auto r = 0; r < 8; ++r) {
        if (RankNames[static_cast<std::size_t>(r)] == card.substr(0, at)) { return suit * 8 + r; }
    }
    return -1;
}

[[nodiscard]] inline auto decode(const int card) -> CardName
{
    return fmt::format(
        "{}" PREF_OF_ "{}",
        RankNames[static_cast<std::size_t>(rankOf(card))],
        SuitNames[static_cast<std::size_t>(suitOf(card))]);
}

template<typename Range>
[[nodiscard]] auto toCards(const Range& names) -> Cards
{
    auto result = Cards{};
    for (const auto& name : names) {
        if (const auto card = encode(name); card >= 0) { result |= bit(card); }
    }
    return result;
}

[[nodiscard]] inline auto toNames(Cards cards) -> CardsNames
{
    auto result = CardsNames{};
    for (; cards != 0; cards &= cards - 1) { result.push_back(decode(lowest(cards))); }
    return result;
}

// Whether `card` beats `best`, the card that wins the trick so far, in a trick led in `lead`
[[nodiscard]] constexpr auto beats(const int card, const int best, const int lead, const int trump) noexcept -> bool
{
    if (suitOf(card) == suitOf(best)) { return rankOf(card) > rankOf(best); }
    if (trump >= 0 and suitOf(card) == trump) { return true; }
    if (trump >= 0 and suitOf(best) == trump) { return false; }
    return suitOf(card) == lead;
}

// The cards of `hand` that may be played to a trick led in `lead` (none: the trick is led): follow the lead, or trump,
// or anything
[[nodiscard]] constexpr auto legal(const Cards hand, const int lead, const int trump) noexcept -> Cards
{
    if (lead < 0) { return hand; }
    if (const auto follow = hand & suitCards(lead); follow != 0) { return follow; }
    if (const auto trumps = hand & suitCards(trump); trumps != 0) { return trumps; }
    return hand;
}

// A contract: the level (6 to 10, `Miser` for a misère, `AllPass` when everybody has passed) and the trump suit
inline constexpr auto Miser = 0;
inline constexpr auto AllPass = -1;
struct Contract {
    int level = AllPass;
    int trump = NoSuit;

    auto operator<=>(const Contract&) const = default;
};

[[nodiscard]] inline auto parseContract(const std::string_view bid) noexcept -> Contract
{
    if (bid.empty() or bid == PREF_PASS) { return {}; }
    if (bid.starts_with(PREF_MIS)) { return {.level = Miser, .trump = NoSuit}; }
    auto level = AllPass;
    for (const auto candidate : {6, 7, 8, 9, 10}) {
        if (bid.starts_with(fmt::format("{}", candidate))) { level = candidate; }
    }
    if (level == AllPass) { return {}; }
    const auto trump = bid.contains(PREF_WT) ? NoSuit
        : bid.contains(PREF_SPADE)           ? 0
        : bid.contains(PREF_CLUB)            ? 1
        : bid.contains(PREF_HEART)           ? 2
        : bid.contains(PREF_DIAMOND)         ? 3
                                             : NoSuit;
    return {.level = level, .trump = trump};
}

[[nodiscard]] constexpr auto price(const Contract contract) noexcept -> int
{ return contract.level == Miser ? 10 : 2 * (contract.level - 5); }

// The tricks the whisters need between them (both whist, or one whists and the other passes), and each one of two who
// both whist
[[nodiscard]] constexpr auto twoWhistersNeed(const int level) noexcept -> int
{ return level == 6 ? 4 : level == 7 ? 2 : level == 8 or level == 9 ? 1 : 0; }

[[nodiscard]] constexpr auto oneWhisterNeeds(const int level, const bool isSecondWhister) noexcept -> int
{ return level == 6 ? 2 : level == 7 ? 1 : (level == 8 or level == 9) ? (isSecondWhister ? 1 : 0) : 0; }

// For the arena: the bot's own reckoning of a contract as before the rules of the shortfall changed (both whisters
// liable for a whole shortfall each, the first one too on an eight or nine), while the game is scored by the new ones
inline thread_local auto legacyWhistRules = false;

// What a deal is worth to each seat, in whists: every point of the pool and of the dump, and every whist, as the
// final settlement of the game counts them (`calculateFinalResult`), so the three values add up to zero. The pool of
// a player who has filled theirs goes to the others there, which is ignored here.
struct Outcome {
    std::array<double, Seats> pool{};
    std::array<double, Seats> dump{};
    std::array<std::array<double, Seats>, Seats> whists{}; // whists[p][q]: written by p on q
};

[[nodiscard]] inline auto values(const Outcome& outcome) -> std::array<double, Seats>
{
    auto result = std::array<double, Seats>{};
    for (auto p = 0uz; p < Seats; ++p) {
        for (auto q = 0uz; q < Seats; ++q) {
            if (p == q) {
                result[p] += 20.0 / 3.0 * (outcome.pool[p] - outcome.dump[p]);
            } else {
                result[p] += 10.0 / 3.0 * (outcome.dump[q] - outcome.pool[q]);
                result[p] += outcome.whists[p][q] - outcome.whists[q][p];
            }
        }
    }
    return result;
}

enum class Whist { Pass, Whist, HalfWhist };

// A played contract, as `calculateDealScore` scores it: `tricks` of the seats, `whist` of the two defenders (the one
// of the declarer is ignored)
[[nodiscard]] inline auto contractOutcome(
    const Contract contract,
    const int declarer,
    const std::array<Whist, Seats>& whist,
    const std::array<int, Seats>& tricks,
    const bool isDownThree = false) -> Outcome
{
    auto result = Outcome{};
    const auto p = static_cast<double>(price(contract));
    const auto d = static_cast<std::size_t>(declarer);
    const auto made = contract.level == Miser ? tricks[d] == 0 : tricks[d] >= contract.level;
    const auto failed = contract.level == Miser ? tricks[d] : std::max(0, contract.level - tricks[d]);
    if (made and not isDownThree) {
        result.pool[d] = p;
    } else {
        result.dump[d] = failed * p;
    }
    if (contract.level == Miser or contract.level == 10 or isDownThree) { return result; }
    const auto defenders = std::array{(d + 1) % Seats, (d + 2) % Seats};
    const auto together = tricks[defenders[0]] + tricks[defenders[1]];
    const auto anyPass = whist[defenders[0]] == Whist::Pass or whist[defenders[1]] == Whist::Pass;
    const auto bothWhist = whist[defenders[0]] == Whist::Whist and whist[defenders[1]] == Whist::Whist;
    const auto combinedDeficit = std::max(0, twoWhistersNeed(contract.level) - together);
    for (auto i = 0uz; i < defenders.size(); ++i) {
        const auto w = defenders[i];
        if (whist[w] == Whist::Whist) {
            const auto effective = anyPass ? together : tricks[w];
            result.whists[w][d] += effective * p;
            if (combinedDeficit > 0 and legacyWhistRules) {
                const auto need = bothWhist ? oneWhisterNeeds(contract.level, true) : twoWhistersNeed(contract.level);
                result.dump[w] += std::max(0, need - effective) * p;
            } else if (combinedDeficit > 0) {
                const auto need = bothWhist ? oneWhisterNeeds(contract.level, i == 1) : twoWhistersNeed(contract.level);
                result.dump[w] += std::min(std::max(0, need - effective), combinedDeficit) * p;
            }
        } else if (whist[w] == Whist::HalfWhist) {
            result.whists[w][d] += static_cast<double>(static_cast<int>(0.5 * twoWhistersNeed(contract.level) * p));
        }
        result.whists[w][d] += failed * p;
    }
    return result;
}

// An all-pass deal of the passing round `round` (its price): a player without a trick writes the price to the pool,
// the others the tricks over the fewest anyone took to the dump
[[nodiscard]] inline auto allPassOutcome(const int round, const std::array<int, Seats>& tricks) -> Outcome
{
    auto result = Outcome{};
    const auto fewest = std::min({tricks[0], tricks[1], tricks[2]});
    for (auto s = 0uz; s < Seats; ++s) {
        if (tricks[s] == 0) {
            result.pool[s] = round;
        } else {
            result.dump[s] = (tricks[s] - fewest) * round;
        }
    }
    return result;
}

} // namespace pref::bot
