// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "bot.hpp"

namespace pref::bot {

// A declarer normally offers only a made contract. A clean sweep of the remaining tricks in the
// declarer's favor is still worth offering even when the contract was already lost.
[[nodiscard]] inline auto declarerOfferIsAllowed(const Play& play, const std::array<int, Seats>& tricks) -> bool
{
    const auto declarer = static_cast<std::size_t>(play.stakes.declarer);
    const auto future = tricks[declarer];
    const auto level = play.stakes.contract.level;
    // In misère, no further tricks is both the goal and the exception if the bot was already caught.
    if (level == Miser) { return future == 0; }
    return play.taken[declarer] + future >= level or future == Tricks - play.position.trickNo;
}

// A defender normally offers when the defense meets its goal (catching misère, breaking 10, or making the whist
// obligation). A clean sweep of all remaining tricks is still worth offering even if the whist obligation was lost.
[[nodiscard]] inline auto defenderOfferIsAllowed(const Play& play, const std::array<int, Seats>& tricks) -> bool
{
    const auto declarer = static_cast<std::size_t>(play.stakes.declarer);
    const auto remaining = Tricks - play.position.trickNo;
    const auto declarerFuture = tricks[declarer];
    const auto declarerTotal = play.taken[declarer] + declarerFuture;
    const auto level = play.stakes.contract.level;
    if (level == Miser) { return declarerTotal > 0; }
    if (level == 10) { return declarerTotal < 10; }
    const auto defendersFuture = remaining - declarerFuture;
    const auto defendersTotal
        = play.taken[(declarer + 1) % Seats] + play.taken[(declarer + 2) % Seats] + defendersFuture;
    return defendersTotal >= twoWhistersNeed(level) or defendersFuture == remaining;
}

// In an all-pass deal there are no trumps: the hand that leads an empty trick takes every remaining trick when each of
// its cards is higher than every card of its suit that it has not seen (the hands of the others, a closed talon card),
// so that nobody can overtake it. The talon tricks, which have a talon card to follow, are not led freely.
[[nodiscard]] inline auto allPassSweepIsCertain(const Play& play) -> bool
{
    const auto& p = play.position;
    if (play.stakes.contract.level != AllPass or p.seat != play.seat or p.played != 0 or p.lead != NoSuit) {
        return false;
    }
    const auto hand = play.knowledge.known[static_cast<std::size_t>(play.seat)];
    if (hand == 0) { return false; }
    for (auto suit = 0; suit < 4; ++suit) {
        const auto mine = hand & suitCards(suit);
        const auto unseen = play.knowledge.unknown & suitCards(suit);
        if (mine != 0 and unseen != 0 and lowest(mine) <= highest(unseen)) { return false; }
    }
    return true;
}

namespace detail {

[[nodiscard]] inline auto defenderLeaderSweepsAll(
    const Cards leaderHand, const Cards partnerHand, const Cards declarerUnion, const int trump) -> bool
{
    const auto other = declarerUnion | partnerHand;
    if (trump >= 0 and (other & suitCards(trump)) != 0) {
        const auto leaderTrumps = leaderHand & suitCards(trump);
        const auto declarerTrumps = declarerUnion & suitCards(trump);
        const auto partnerTrumps = partnerHand & suitCards(trump);
        if (leaderTrumps == 0
            or count(leaderTrumps) < std::max(count(declarerTrumps), count(partnerTrumps))
            or lowest(leaderTrumps) <= highest(other & suitCards(trump))) {
            return false;
        }
    }
    for (auto suit = 0; suit < 4; ++suit) {
        if (suit == trump) { continue; }
        const auto mine = leaderHand & suitCards(suit);
        const auto theirs = other & suitCards(suit);
        if (mine != 0 and theirs != 0 and lowest(mine) <= highest(theirs)) { return false; }
    }
    return true;
}

[[nodiscard]] inline auto canDefenseGuarantee(
    const std::vector<SolverPosition>& worlds,
    const int goal,
    const int declarer,
    const int trump,
    const bool isMiser,
    Solver& solver) -> bool
{
    solver.checkCancelled();
    const auto& base = worlds.front();
    const auto remaining = Tricks - base.trickNo;
    if (remaining == 0) { return isMiser ? goal <= 0 : goal >= 0; }
    if (isMiser ? goal <= 0 : goal >= remaining) { return true; }
    if (isMiser ? goal > remaining : goal < 0) { return false; }
    if (worlds.size() == 1) { return isMiser ? solver.valueAtLeast(base, goal) : solver.valueAtMost(base, goal); }

    auto declarerUnion = Cards{};
    for (const auto& w : worlds) { declarerUnion |= w.hands[static_cast<std::size_t>(declarer)]; }
    if (not isMiser and goal == 0 and base.played == 0 and base.seat != declarer) {
        const auto partner = static_cast<std::size_t>(Seats - base.seat - declarer);
        if (defenderLeaderSweepsAll(
                base.hands[static_cast<std::size_t>(base.seat)], base.hands[partner], declarerUnion, trump)) {
            return true;
        }
    }

    if (base.seat != declarer) {
        const auto seat = static_cast<std::size_t>(base.seat);
        const auto allowed = legal(base.hands[seat], base.lead, trump);
        const auto inPlay = base.hands[(static_cast<std::size_t>(declarer) + 1) % Seats]
            | base.hands[(static_cast<std::size_t>(declarer) + 2) % Seats]
            | base.trick
            | declarerUnion;
        auto candidates = distinctCards(allowed, inPlay);
        const auto wantsTricks = not isMiser;
        const auto wins = [&](const int card) {
            return base.best < 0 or beats(card, base.best, base.lead < 0 ? suitOf(card) : base.lead, trump);
        };
        std::ranges::sort(candidates, [&](const int x, const int y) {
            if (base.played == 0) { return wantsTricks ? rankOf(x) > rankOf(y) : rankOf(x) < rankOf(y); }
            const auto wx = wins(x);
            const auto wy = wins(y);
            if (wx != wy) { return wantsTricks ? wx : wy; }
            return wantsTricks ? rankOf(x) < rankOf(y) : rankOf(x) > rankOf(y);
        });
        for (const auto card : candidates) {
            auto nextWorlds = std::vector<SolverPosition>{};
            nextWorlds.reserve(worlds.size());
            auto gained = 0;
            for (const auto& w : worlds) {
                auto next = w;
                gained = solver.play(next, card);
                nextWorlds.push_back(next);
            }
            const auto nextGoal = goal - gained;
            if (isMiser ? nextGoal > Tricks - nextWorlds.front().trickNo : nextGoal < 0) { continue; }
            auto feasible = true;
            for (const auto& next : nextWorlds) {
                if (not(isMiser ? solver.valueAtLeast(next, nextGoal) : solver.valueAtMost(next, nextGoal))) {
                    feasible = false;
                    break;
                }
            }
            if (not feasible) { continue; }
            if (canDefenseGuarantee(nextWorlds, nextGoal, declarer, trump, isMiser, solver)) { return true; }
        }
        return false;
    }

    auto allLegal = Cards{};
    for (const auto& w : worlds) { allLegal |= legal(w.hands[static_cast<std::size_t>(declarer)], base.lead, trump); }
    for (auto cards = allLegal; cards != 0; cards &= cards - 1) {
        const auto card = lowest(cards);
        auto subWorlds = std::vector<SolverPosition>{};
        auto gained = 0;
        for (const auto& w : worlds) {
            if ((legal(w.hands[static_cast<std::size_t>(declarer)], base.lead, trump) & bit(card)) == 0) { continue; }
            auto next = w;
            gained = solver.play(next, card);
            subWorlds.push_back(next);
        }
        if (not canDefenseGuarantee(subWorlds, goal - gained, declarer, trump, isMiser, solver)) { return false; }
    }
    return true;
}

} // namespace detail

// Exact minimax play for a defending bot in open play, guaranteeing the exact declarer trick count across every
// possible assignment of the declarer's hidden hand and the discard without peeking at hidden server cards.
[[nodiscard]] inline auto defenderRemainingTricks(
    const Play& play, const Budget& budget = {}, const std::uint64_t nodeLimit = 1'000'000)
    -> std::optional<std::array<int, Seats>>
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    if (play.stakes.contract.level == AllPass
        or play.stakes.declarer < 0
        or play.stakes.declarer >= Seats
        or play.seat < 0
        or play.seat >= Seats
        or play.seat == play.stakes.declarer
        or p.seat < 0
        or p.seat >= Seats
        or p.trickNo < 0
        or p.trickNo >= Tricks
        or p.played < 0
        or p.played >= Seats
        or count(p.trick) != p.played
        or k.restSize < 0
        or (k.unknown & p.trick) != 0) {
        return std::nullopt;
    }
    if ((p.played == 0 and (p.lead != NoSuit or p.best != -1 or p.winner != -1))
        or (p.played != 0
            and (p.lead < 0 or p.lead >= 4 or p.best < 0 or p.best >= 32 or p.winner < 0 or p.winner >= Seats or (p.trick & bit(p.best)) == 0))) {
        return std::nullopt;
    }
    const auto declarer = static_cast<std::size_t>(play.stakes.declarer);
    auto seen = p.trick;
    for (auto s = 0; s < Seats; ++s) {
        auto alreadyPlayed = false;
        for (auto i = 1; i <= p.played; ++i) { alreadyPlayed |= (p.seat + Seats - i) % Seats == s; }
        const auto size = Tricks - p.trickNo - static_cast<int>(alreadyPlayed);
        const auto index = static_cast<std::size_t>(s);
        if (k.sizes[index] != size or (seen & k.known[index]) != 0) { return std::nullopt; }
        if (index != declarer ? count(k.known[index]) != size : count(k.known[index]) > size) { return std::nullopt; }
        seen |= k.known[index];
    }
    if ((seen & k.unknown) != 0) { return std::nullopt; }
    if (count(k.unknown) != (k.sizes[declarer] - count(k.known[declarer])) + k.restSize) { return std::nullopt; }

    const auto forcedRest = k.unknown & k.excluded[declarer];
    if ((forcedRest & k.excluded[Rest]) != 0 or count(forcedRest) > k.restSize) { return std::nullopt; }
    const auto restNeed = k.restSize - count(forcedRest);
    const auto restCandidates = k.unknown & ~forcedRest & ~k.excluded[Rest];
    if (count(restCandidates) < restNeed) { return std::nullopt; }

    constexpr auto MaxWorlds = 128uz;
    auto worlds = std::vector<SolverPosition>{};
    auto exceeded = false;
    const auto buildWorlds = [&](auto&& self, const Cards remaining, const int need, const Cards chosen) -> void {
        if (exceeded) { return; }
        if (need == 0) {
            if (worlds.size() >= MaxWorlds) {
                exceeded = true;
                return;
            }
            auto pos = p;
            pos.hands = k.known;
            pos.hands[declarer] = k.known[declarer] | (k.unknown & ~(forcedRest | chosen));
            worlds.push_back(pos);
            return;
        }
        if (count(remaining) < need) { return; }
        const auto card = lowest(remaining);
        const auto nextRemaining = remaining & ~bit(card);
        self(self, nextRemaining, need - 1, chosen | bit(card));
        self(self, nextRemaining, need, chosen);
    };
    buildWorlds(buildWorlds, restCandidates, restNeed, 0);
    if (exceeded or worlds.empty()) { return std::nullopt; }

    auto& solver = thisThreadSolver();
    solver.reset(solverRules(play.stakes, play.seat, play.forehand));
    return solver.runChecked(
        nodeLimit,
        [&] {
            return (budget.serial != nullptr and budget.serial->load(std::memory_order_relaxed) != budget.expected)
                or std::chrono::steady_clock::now() >= budget.deadline;
        },
        [&]() -> std::optional<std::array<int, Seats>> {
            const auto line = solver.optimalLineUnchecked(worlds[0]);
            const auto expected = line[declarer];
            for (auto i = 1uz; i < worlds.size(); ++i) {
                if (not solver.valueEquals(worlds[i], expected)) { return std::nullopt; }
            }
            if (worlds.size() > 1) {
                const auto isMiser = play.stakes.contract.level == Miser;
                if (not detail::canDefenseGuarantee(
                        worlds, expected, play.stakes.declarer, play.stakes.contract.trump, isMiser, solver)) {
                    return std::nullopt;
                }
            }
            return line;
        });
}

// Exact minimax play with visible hands only. The defensive allocation is one legal optimal continuation, not an
// assertion that every optimal continuation distributes the defenders' tricks identically.
[[nodiscard]] inline auto optimalRemainingTricks(
    const Play& play, const Budget& budget = {}, const std::uint64_t nodeLimit = 1'000'000)
    -> std::optional<std::array<int, Seats>>
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    if (play.stakes.contract.level == AllPass
        or play.stakes.declarer < 0
        or play.stakes.declarer >= Seats
        or p.seat < 0
        or p.seat >= Seats
        or p.trickNo < 0
        or p.trickNo >= Tricks
        or p.played < 0
        or p.played >= Seats
        or count(p.trick) != p.played
        or k.restSize < 0
        or count(k.unknown) != k.restSize
        or (k.unknown & k.excluded[Rest]) != 0) {
        return std::nullopt;
    }
    if ((p.played == 0 and (p.lead != NoSuit or p.best != -1 or p.winner != -1))
        or (p.played != 0
            and (p.lead < 0 or p.lead >= 4 or p.best < 0 or p.best >= 32 or p.winner < 0 or p.winner >= Seats or (p.trick & bit(p.best)) == 0))) {
        return std::nullopt;
    }
    auto seen = k.unknown | p.trick;
    if ((k.unknown & p.trick) != 0) { return std::nullopt; }
    for (auto s = 0; s < Seats; ++s) {
        auto alreadyPlayed = false;
        for (auto i = 1; i <= p.played; ++i) { alreadyPlayed |= (p.seat + Seats - i) % Seats == s; }
        const auto size = Tricks - p.trickNo - static_cast<int>(alreadyPlayed);
        const auto index = static_cast<std::size_t>(s);
        if (k.sizes[index] != size or count(k.known[index]) != size or (seen & k.known[index]) != 0) {
            return std::nullopt;
        }
        seen |= k.known[index];
    }
    auto position = p;
    position.hands = k.known;
    auto& solver = thisThreadSolver();
    solver.reset(solverRules(play.stakes, play.seat, play.forehand));
    return solver.optimalLine(position, nodeLimit, [&] {
        return (budget.serial != nullptr and budget.serial->load(std::memory_order_relaxed) != budget.expected)
            or std::chrono::steady_clock::now() >= budget.deadline;
    });
}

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
