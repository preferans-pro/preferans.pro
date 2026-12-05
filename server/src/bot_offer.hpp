// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "bot.hpp"

namespace pref::bot {

// A conservative proof for the last trick, before anyone plays to it. Unlike the move search, enumerate every
// possible assignment, including the unseen discard, and ignore soft evidence from the bidding. Return a winner
// only if the bot can prove it without knowing the unexposed hands.
[[nodiscard]] inline auto forcedLastTrickWinner(const Play& play) -> std::optional<int>
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    if (p.played != 0
        or p.trickNo != Tricks - 1
        or p.seat < 0
        or p.seat >= Seats
        or k.sizes != std::array{1, 1, 1}
        or count(k.unknown) > Seats + 2) {
        return std::nullopt;
    }
    auto cards = std::array<int, Seats>{};
    auto proved = std::optional<int>{};
    const auto allAgree = [&](auto&& visit, std::size_t seat, const Cards unknown) -> bool {
        if (seat == Seats) {
            if (count(unknown) != k.restSize or (unknown & k.excluded[Rest]) != 0) { return true; }
            auto winner = p.seat;
            const auto lead = p.lead < 0 ? suitOf(cards[static_cast<std::size_t>(winner)]) : p.lead;
            for (auto offset = 1; offset < Seats; ++offset) {
                const auto actor = (p.seat + offset) % Seats;
                if (beats(
                        cards[static_cast<std::size_t>(actor)],
                        cards[static_cast<std::size_t>(winner)],
                        lead,
                        play.stakes.contract.trump)) {
                    winner = actor;
                }
            }
            if (proved and *proved != winner) { return false; }
            proved = winner;
            return true;
        }
        const auto known = k.known[seat];
        if (known != 0) {
            if (count(known) != 1) { return false; }
            cards[seat] = lowest(known);
            return visit(visit, seat + 1, unknown);
        }
        for (auto options = unknown & ~k.excluded[seat]; options != 0; options &= options - 1) {
            cards[seat] = lowest(options);
            if (not visit(visit, seat + 1, unknown & ~bit(cards[seat]))) { return false; }
        }
        return true;
    };
    return allAgree(allAgree, 0, k.unknown) ? proved : std::nullopt;
}

// Prove the exact distribution, not merely the result of optimal play. Only knowledge is used for hands;
// position.hands may contain hidden server data. Soft bidding claims are deliberately ignored.
// At most 20,000 card-play nodes are visited on the worker; exhaustion means no offer.
[[nodiscard]] inline auto forcedRemainingTricks(const Play& play) -> std::optional<std::array<int, Seats>>
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    if (play.stakes.contract.level == AllPass
        or p.played != 0
        or p.lead != NoSuit
        or p.seat < 0
        or p.seat >= Seats
        or p.trickNo < 0
        or p.trickNo >= Tricks) {
        return std::nullopt;
    }
    const auto remaining = Tricks - p.trickNo;
    auto seen = k.unknown;
    for (auto s = 0uz; s < Seats; ++s) {
        if (k.sizes[s] != remaining or count(k.known[s]) > remaining or (seen & k.known[s]) != 0) {
            return std::nullopt;
        }
        seen |= k.known[s];
    }
    auto missing = k.restSize;
    for (auto s = 0uz; s < Seats; ++s) { missing += remaining - count(k.known[s]); }
    if (k.restSize < 0 or count(k.unknown) != missing) { return std::nullopt; }

    if (remaining == 1) {
        if (const auto winner = forcedLastTrickWinner(play)) {
            auto result = std::array<int, Seats>{};
            result[static_cast<std::size_t>(*winner)] = 1;
            return result;
        }
        return std::nullopt;
    }

    // For earlier tricks, only search hands completely established by knowledge. The remaining unknown cards
    // are exclusively the discard; they must be compatible with that slot.
    for (auto s = 0uz; s < Seats; ++s) {
        if (count(k.known[s]) != remaining) { return std::nullopt; }
    }
    if ((k.unknown & k.excluded[Rest]) != 0) { return std::nullopt; }

    // The leader can only lead this suit, and wins every trick regardless of the cards played to it.
    const auto leader = static_cast<std::size_t>(p.seat);
    const auto leadingHand = k.known[leader];
    const auto suit = suitOf(lowest(leadingHand));
    const auto opponents = k.known[(leader + 1) % Seats] | k.known[(leader + 2) % Seats];
    const auto opposingSuit = opponents & suitCards(suit);
    const auto trump = play.stakes.contract.trump;
    if ((leadingHand & ~suitCards(suit)) == 0
        and (opposingSuit == 0 or lowest(leadingHand) > highest(opposingSuit))
        and (suit == trump or (opponents & suitCards(trump)) == 0)) {
        auto result = std::array<int, Seats>{};
        result[leader] = remaining;
        return result;
    }

    auto proved = std::optional<std::array<int, Seats>>{};
    auto nodes = 0;
    constexpr auto NodeLimit = 20'000;
    const auto visit = [&](auto&& self, SolverPosition pos, std::array<int, Seats> taken) -> bool {
        if (++nodes > NodeLimit) { return false; }
        if (pos.trickNo == Tricks) {
            if (proved and *proved != taken) { return false; }
            proved = taken;
            return true;
        }
        const auto seat = static_cast<std::size_t>(pos.seat);
        const auto options = legal(pos.hands[seat], pos.lead, play.stakes.contract.trump);
        if (options == 0) { return false; }
        for (auto cards = options; cards != 0; cards &= cards - 1) {
            const auto card = lowest(cards);
            auto next = pos;
            auto nextTaken = taken;
            next.hands[seat] &= ~bit(card);
            if (next.lead == NoSuit) { next.lead = suitOf(card); }
            if (next.best < 0 or beats(card, next.best, next.lead, play.stakes.contract.trump)) {
                next.best = card;
                next.winner = next.seat;
            }
            if (++next.played == Seats) {
                ++nextTaken[static_cast<std::size_t>(next.winner)];
                ++next.trickNo;
                next.seat = next.winner;
                next.lead = NoSuit;
                next.best = next.winner = -1;
                next.played = 0;
            } else {
                next.seat = (next.seat + 1) % Seats;
            }
            if (not self(self, next, nextTaken)) { return false; }
        }
        return true;
    };
    auto position = SolverPosition{};
    position.hands = k.known;
    position.seat = p.seat;
    position.trickNo = p.trickNo;
    return visit(visit, position, {}) ? proved : std::nullopt;
}

} // namespace pref::bot
