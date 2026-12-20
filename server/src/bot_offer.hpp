// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "bot.hpp"

namespace pref::bot {

namespace detail {

// Whether a leader of an empty trick takes every remaining trick whatever anyone plays, the leader's own choice of
// lead included, with the cards of the others as `theirs` (what they may hold: more is safe, less is not): each card of
// the leader is higher than every card of its suit that the others may play, and, when there is a trump, nobody else
// may trump in. Unlike `defenderLeaderSweepsAll`, which has the leader draw the trumps first (a strategy: some moves of
// the leader lose a trick), no move of the leader or of anyone else changes the result.
[[nodiscard]] inline auto leaderTakesEveryTrick(const Cards leader, const Cards theirs, const int trump) -> bool
{
    for (auto suit = 0; suit < 4; ++suit) {
        const auto mine = leader & suitCards(suit);
        if (mine == 0) { continue; }
        const auto others = theirs & suitCards(suit);
        if (others != 0 and lowest(mine) <= highest(others)) { return false; }
        if (trump >= 0 and suit != trump and (theirs & suitCards(trump)) != 0) { return false; }
    }
    return true;
}

// The cards that the others of `seat` may still play in an all-pass deal, from what `seat` knows: every card it has not
// seen, less those that neither other seat can hold (the suits both have shown to be void in, which only the closed
// talon card may still be of), and the hands of the others that are known.
[[nodiscard]] inline auto allPassOthersMayPlay(const Knowledge& k, const int seat) -> Cards
{
    const auto a = static_cast<std::size_t>((seat + 1) % Seats);
    const auto b = static_cast<std::size_t>((seat + 2) % Seats);
    return (k.unknown & ~(k.excluded[a] & k.excluded[b])) | k.known[a] | k.known[b];
}

// Whether a decision is no longer wanted (the turn has changed) or has no time left
[[nodiscard]] inline auto isStopped(const Budget& budget) -> bool
{
    return (budget.serial != nullptr and budget.serial->load(std::memory_order_relaxed) != budget.expected)
        or std::chrono::steady_clock::now() >= budget.deadline;
}

} // namespace detail

// Prove that no legal continuation in any hard-knowledge world improves the proposed declarer count.
// Everyone cooperates to improve it, so this is stronger than an optimal-play guarantee. Bidding claims
// and position.hands are deliberately ignored. Enumeration and search share the same node budget.
[[nodiscard]] inline auto offerHasNoUpside(
    const Play& play, const int proposed, const Budget& budget = {}, const std::uint64_t nodeLimit = 1'000'000) -> bool
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    const auto declarer = play.stakes.declarer;
    const auto trump = play.stakes.contract.trump;
    const auto level = play.stakes.contract.level;
    if (declarer < 0
        or declarer >= Seats
        or play.seat < 0
        or play.seat >= Seats
        or p.seat < 0
        or p.seat >= Seats
        or (level != Miser and (level < 6 or level > 10))
        or trump < NoSuit
        or trump >= 4
        or p.trickNo < 0
        or p.trickNo >= Tricks
        or p.played < 0
        or p.played >= Seats
        or count(p.trick) != p.played
        or proposed < 0
        or proposed > Tricks - p.trickNo
        or k.restSize < 0) {
        return false;
    }
    if (p.played == 0) {
        if (p.lead != NoSuit or p.best != -1 or p.winner != -1) { return false; }
    } else {
        if (p.lead < 0
            or p.lead >= 4
            or p.best < 0
            or p.best >= 32
            or p.winner < 0
            or p.winner >= Seats
            or (p.trick & bit(p.best)) == 0
            or (p.trick & suitCards(p.lead)) == 0) {
            return false;
        }
        auto winnerPlayed = false;
        for (auto i = 1; i <= p.played; ++i) { winnerPlayed |= (p.seat + Seats - i) % Seats == p.winner; }
        if (not winnerPlayed) { return false; }
        for (auto cards = p.trick & ~bit(p.best); cards != 0; cards &= cards - 1) {
            if (beats(lowest(cards), p.best, p.lead, trump)) { return false; }
        }
    }
    auto seen = p.trick | k.unknown;
    if ((p.trick & k.unknown) != 0) { return false; }
    auto needs = std::array<int, 4>{};
    auto missing = k.restSize;
    needs[Rest] = k.restSize;
    for (auto s = 0; s < Seats; ++s) {
        auto played = false;
        for (auto i = 1; i <= p.played; ++i) { played |= (p.seat + Seats - i) % Seats == s; }
        const auto index = static_cast<std::size_t>(s);
        const auto size = Tricks - p.trickNo - static_cast<int>(played);
        if (k.sizes[index] != size or count(k.known[index]) > size or (seen & k.known[index]) != 0) { return false; }
        seen |= k.known[index];
        needs[index] = size - count(k.known[index]);
        missing += needs[index];
    }
    if (count(k.unknown) != missing) { return false; }

    const auto wantsMore = (play.seat == declarer) != (level == Miser);
    auto rules = SolverRules{};
    rules.trump = trump;
    rules.target = 1U << static_cast<unsigned>(declarer);
    rules.maximizers = wantsMore ? 7U : 0U;
    auto& solver = thisThreadSolver();
    solver.reset(rules);
    const auto result = solver.runChecked(
        nodeLimit,
        [&] { return detail::isStopped(budget); },
        [&] {
            constexpr auto MaxWorlds = 128;
            auto worlds = 0;
            auto position = p;
            position.hands = k.known;
            const auto visit = [&](auto&& self, const Cards unknown) -> bool {
                solver.checkCancelled();
                if (unknown == 0) {
                    if (std::ranges::any_of(needs, [](const int n) { return n != 0; })) { return true; }
                    if (++worlds > MaxWorlds) { return false; }
                    return wantsMore ? solver.valueAtMost(position, proposed) : solver.valueAtLeast(position, proposed);
                }
                const auto card = lowest(unknown);
                const auto mask = bit(card);
                for (auto s = 0uz; s < needs.size(); ++s) {
                    if (needs[s] == 0 or (k.excluded[s] & mask) != 0) { continue; }
                    --needs[s];
                    if (s != Rest) { position.hands[s] |= mask; }
                    const auto proved = self(self, unknown & ~mask);
                    if (s != Rest) { position.hands[s] &= ~mask; }
                    ++needs[s];
                    if (not proved) { return false; }
                }
                return true;
            };
            return visit(visit, k.unknown) and worlds != 0 and not detail::isStopped(budget);
        });
    return result.value_or(false);
}

// In an all-pass deal there are no trumps, so a hand that wins the trick it is to play to, and then leads every
// remaining trick with each of its cards higher than every card of its suit that it has not seen (the hands of the
// others, a closed talon card), takes every remaining trick, and nobody can overtake it. This is the whole of the
// reasoning: it uses the bot's own hand and what is public, never the hands of the others, and wherever the position
// does not settle it, it says no.
//   - An empty trick that the bot leads: nothing to win first. The first tricks, which have a talon card to follow, are
//     not led freely.
//   - A trick that is under way, or that a talon card leads, and that the bot follows: every card it may play (those of
//     the suit led) must beat what is down and whoever plays after it, and leave a hand that takes the rest, so that no
//     other move of the bot gives a better result than the concession. The bot must also lead the next trick (the
//     winner of a trick leads from the third; the forehand leads the first three, and the second talon card, not yet
//     turned over, would decide the suit of the second one).
[[nodiscard]] inline auto allPassSweepIsCertain(const Play& play) -> bool
{
    const auto& p = play.position;
    const auto& k = play.knowledge;
    const auto seat = play.seat;
    if (play.stakes.contract.level != AllPass
        or seat < 0
        or seat >= Seats
        or p.seat != seat
        or p.trickNo < 0
        or p.trickNo >= Tricks
        or p.played < 0
        or p.played >= Seats
        or count(p.trick) != p.played) {
        return false;
    }
    const auto hand = k.known[static_cast<std::size_t>(seat)];
    if (hand == 0 or (hand & (k.unknown | p.trick)) != 0) { return false; }
    const auto theirs = detail::allPassOthersMayPlay(k, seat);

    if (p.played == 0 and p.lead == NoSuit) {
        return p.trickNo >= 2 and detail::leaderTakesEveryTrick(hand, theirs, NoSuit);
    }

    // a trick to win first: the talon card of one of the first two tricks leads it, or other cards are down
    if (p.lead < 0 or p.lead >= 4) { return false; }
    if (p.played == 0 ? p.trickNo >= 2 : (p.best < 0 or p.best >= 32 or (p.trick & bit(p.best)) == 0)) { return false; }
    // the next trick is led by this seat: the winner leads from the third trick, the forehand leads the one before
    const auto next = p.trickNo + 1;
    if (next < Tricks and (next < 2 or (next == 2 and play.forehand != seat))) { return false; }
    const auto behind = Seats - 1 - p.played; // those who play after this seat
    const auto lead = suitCards(p.lead);
    // The bot must follow suit, and in an all-pass deal a trick taken is a loss, so a concession that takes everything
    // is made only when the bot has no choice: every card it may play (there is at least one) wins this trick and
    // leaves a hand that takes the rest. A card that would duck, or whose remainder could be overtaken, makes the
    // answer no.
    const auto follow = hand & lead;
    if (follow == 0) { return false; }
    for (auto cards = follow; cards != 0; cards &= cards - 1) {
        const auto card = lowest(cards);
        if (p.played != 0 and not beats(card, p.best, p.lead, NoSuit)) { return false; }
        if (behind != 0 and (theirs & lead) != 0 and card <= highest(theirs & lead)) { return false; }
        // what is left of the hand, which is empty after the last trick, must take all of the rest
        if (not detail::leaderTakesEveryTrick(hand & ~bit(card), theirs, NoSuit)) { return false; }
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

    // A defender who leads cards that no hand of the declarer or the partner can beat can take every remaining trick,
    // whatever the declarer holds: no search needed. This is what the defender can enforce (with trumps it has to draw
    // them first), not an outcome of any moves; the line returned is that strategy, one legal optimal continuation.
    if (p.played == 0
        and p.seat != play.stakes.declarer
        and play.stakes.contract.level != Miser
        and nodeLimit != 0
        and not detail::isStopped(budget)) {
        const auto leader = static_cast<std::size_t>(p.seat);
        auto declarerUnion = Cards{};
        for (const auto& w : worlds) { declarerUnion |= w.hands[declarer]; }
        const auto partner = static_cast<std::size_t>(Seats - p.seat - play.stakes.declarer);
        if (detail::defenderLeaderSweepsAll(
                k.known[leader], k.known[partner], declarerUnion, play.stakes.contract.trump)) {
            auto result = std::array<int, Seats>{};
            result[leader] = Tricks - p.trickNo;
            return result;
        }
    }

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
    // A declarer who leads cards that nobody can beat takes every remaining trick whatever anyone plays, in a misère
    // too (the declarer has no say in it): no search needed.
    if (p.played == 0 and p.seat == play.stakes.declarer) {
        const auto declarer = static_cast<std::size_t>(p.seat);
        const auto opponents = k.known[(declarer + 1) % Seats] | k.known[(declarer + 2) % Seats];
        if (nodeLimit != 0
            and not detail::isStopped(budget)
            and detail::leaderTakesEveryTrick(k.known[declarer], opponents, play.stakes.contract.trump)) {
            auto result = std::array<int, Seats>{};
            result[declarer] = Tricks - p.trickNo;
            return result;
        }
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

    // The leader wins every trick, whatever anyone plays, when no card of its hand can be beaten: forced, not a
    // strategy.
    const auto leader = static_cast<std::size_t>(p.seat);
    const auto opponents = k.known[(leader + 1) % Seats] | k.known[(leader + 2) % Seats];
    if (detail::leaderTakesEveryTrick(k.known[leader], opponents, play.stakes.contract.trump)) {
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
