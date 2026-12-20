// SPDX-License-Identifier: AGPL-3.0-only
// Paired, information-aware rollouts for the voluntary open/closed whist choice.
#pragma once

#include "bot.hpp"

#include <cmath>

namespace pref::bot {

namespace open_whist {

// A deliberately inexpensive policy, not double-dummy play. `visible` contains only hands the controller sees;
// `gone` includes public cards and, for the declarer, their own discard. Unknown cards may include the discard.
// `lacking` are the suits the tricks played have shown each seat to be without (public: a seat that didn't follow the
// lead has no card of it, and no trump when it didn't trump); an unseen card of such a suit isn't a threat from that
// seat. None known (the default) keeps the older estimate, which counts every unseen higher card against every seat.
[[nodiscard]] inline auto card(
    const SolverPosition& p,
    const int declarer,
    const int trump,
    const Cards gone,
    const std::array<Cards, Seats>& visible,
    const std::array<Cards, Seats>& lacking = {}) -> int
{
    const auto actor = p.seat;
    const auto hand = p.hands[static_cast<std::size_t>(actor)];
    const auto allowed = legal(hand, p.lead, trump);
    auto unseen = ~(gone | p.trick | hand | visible[0] | visible[1] | visible[2]);
    auto bestCard = lowest(allowed);
    auto bestScore = -std::numeric_limits<double>::infinity();
    for (auto choices = allowed; choices != 0; choices &= choices - 1) {
        const auto c = lowest(choices);
        const auto lead = p.lead < 0 ? suitOf(c) : p.lead;
        const auto wins = p.best < 0 or beats(c, p.best, lead, trump);
        // Estimate whether later players can overtake the current winner. Known exposed hands are checked exactly;
        // unseen higher cards are merely a risk, not read from the sampled actual hands.
        auto risk = 0.0;
        if (wins) {
            for (auto n = p.played + 1; n < Seats; ++n) {
                const auto next = (actor + n - p.played) % Seats;
                const auto known = visible[static_cast<std::size_t>(next)];
                if (known != 0) {
                    auto options = legal(known, lead, trump);
                    auto canBeat = false;
                    for (; options != 0; options &= options - 1) {
                        if (beats(lowest(options), c, lead, trump)) {
                            canBeat = true;
                            break;
                        }
                    }
                    if (canBeat) { risk += next == declarer or actor == declarer ? 1.0 : 0.15; }
                } else {
                    auto threats = 0;
                    const auto absent = lacking[static_cast<std::size_t>(next)];
                    for (auto u = unseen & ~absent; u != 0; u &= u - 1) {
                        if (beats(lowest(u), c, lead, trump)) { ++threats; }
                    }
                    risk += std::min(1.0, threats * 0.10);
                }
            }
        }
        const auto partnerWinning = p.winner >= 0 and p.winner != declarer and actor != declarer;
        // Save high cards when partner is winning; otherwise win cheaply, preferring a safe lead.
        auto score = -0.12 * rankOf(c) - (suitOf(c) == trump ? 0.35 : 0.0);
        if (wins) { score += (partnerWinning ? 0.2 : 3.0) * (1.0 - std::min(1.0, risk)); }
        if (partnerWinning and not wins) { score += 1.0; }
        if (score > bestScore) {
            bestScore = score;
            bestCard = c;
        }
    }
    return bestCard;
}

// The layout is the actual sampled deal, but card() receives only the information visible to the mover. In open
// play the active defender controls both defender hands; the declarer sees those same hands. Both modes use the
// same policy and the same underlying deal. This model is approximate, not a claim of expert play.
[[nodiscard]] inline auto rollout(
    const Layout& layout,
    const int declarer,
    const int forehand,
    const int trump,
    const bool open,
    const bool declarerKnowsRest,
    const std::chrono::steady_clock::time_point deadline) -> std::optional<std::array<int, Seats>>
{
    auto p = SolverPosition{};
    for (auto s = 0uz; s < Seats; ++s) { p.hands[s] = layout[s]; }
    p.seat = forehand;
    auto taken = std::array<int, Seats>{};
    auto gone = Cards{};
    auto lacking = std::array<Cards, Seats>{}; // what the tricks played have shown, when `Tuning::openVoids`
    auto solver = SolverRules{.trump = trump};
    // play() only updates the public trick state; the solver does not choose cards.
    auto& engine = thisThreadSolver();
    engine.reset(solver);
    for (auto n = 0; n < Seats * Tricks; ++n) {
        if (std::chrono::steady_clock::now() >= deadline) { return std::nullopt; }
        auto visible = std::array<Cards, Seats>{};
        visible[static_cast<std::size_t>(p.seat)] = p.hands[static_cast<std::size_t>(p.seat)];
        if (open) {
            for (auto s = 0; s < Seats; ++s) {
                if (s != declarer) { visible[static_cast<std::size_t>(s)] = p.hands[static_cast<std::size_t>(s)]; }
            }
        }
        const auto privateGone = p.seat == declarer and declarerKnowsRest ? layout[Rest] : Cards{};
        const auto c = card(p, declarer, trump, gone | privateGone, visible, lacking);
        if (tuning.openVoids != 0.0 and p.lead >= 0 and suitOf(c) != p.lead) {
            auto& shown = lacking[static_cast<std::size_t>(p.seat)];
            shown |= suitCards(p.lead);
            if (trump >= 0 and suitOf(c) != trump) { shown |= suitCards(trump); }
        }
        const auto previousTrick = p.trick | bit(c);
        const auto last = p.played == Seats - 1;
        static_cast<void>(engine.play(p, c));
        if (last) {
            ++taken[static_cast<std::size_t>(p.seat)];
            gone |= previousTrick;
        }
    }
    return taken;
}

} // namespace open_whist

// Call only for a voluntary choice by the whister; `partnerWhist` is the other defender's actual public choice.
// The declarer picked up a shown talon when nonzero, otherwise the talon stays hidden. Six paired deals and a
// one-standard-error advantage are required; insufficient evidence conservatively chooses closed.
struct OpenWhistForecast {
    int level{};
    int samples{};
    int openOk{};
    int closedOk{};
    double sum{};
    double squares{};
    [[nodiscard]] auto chooseOpen() const -> bool
    {
        // `Tuning::openWhistRule`: open on a one-standard-error advantage of the rollouts (0, as on `main`), on any
        // advantage (1), unless closed has a one-standard-error advantage (2), or always (3)
        const auto rule = level >= 8 and tuning.openWhistRule89 >= 0.0 ? tuning.openWhistRule89 : tuning.openWhistRule;
        if (rule == 3.0) { return true; }
        if (samples < 6) { return rule == 2.0; }
        const auto mean = sum / samples;
        const auto error = std::sqrt(std::max(0.0, (squares - sum * sum / samples) / (samples - 1)) / samples);
        if (rule == 1.0) { return mean > 0.0; }
        if (rule == 2.0) { return mean > -error; }
        return mean > error;
    }
};

[[nodiscard]] inline auto forecastOpenWhist(
    const Cards hand,
    const int seat,
    const int declarer,
    const int forehand,
    const Contract contract,
    const Cards talon,
    const Whist partnerWhist,
    const Budget& budget,
    const std::uint64_t seed) -> OpenWhistForecast
{
    if (seat < 0
        or seat >= Seats
        or declarer < 0
        or declarer >= Seats
        or seat == declarer
        or forehand < 0
        or forehand >= Seats
        or count(hand) != Tricks
        or (hand & talon) != 0
        or (talon != 0 and count(talon) != 2)
        or contract.level < 6
        or contract.level > 9
        or contract.trump < NoSuit
        or contract.trump > 3
        or partnerWhist != Whist::Pass) {
        return {};
    }
    auto k = Knowledge{};
    k.known[static_cast<std::size_t>(seat)] = hand;
    k.known[static_cast<std::size_t>(declarer)] = talon;
    k.sizes = {10, 10, 10};
    if (talon != 0) { k.sizes[static_cast<std::size_t>(declarer)] = 12; }
    k.restSize = talon == 0 ? 2 : 0;
    k.unknown = ~(hand | talon);
    k.claims.push_back(
        {.seat = declarer,
         .trump = contract.trump,
         .atLeast = contract.level - declarerSlack(contract.level),
         .played = 0,
         .tricks = declarerClaimsTricks(contract.level)});
    auto rng = std::mt19937_64{seed};
    auto whist = std::array<Whist, Seats>{};
    whist[static_cast<std::size_t>(seat)] = Whist::Whist;
    whist[static_cast<std::size_t>(Seats - seat - declarer)] = partnerWhist;
    auto result = OpenWhistForecast{.level = contract.level};
    // Bound even a test's unlimited deadline. Check the actual deadline regardless of Budget::minSamples.
    const auto limit = std::min(budget.maxSamples, 64);
    while (result.samples < limit and std::chrono::steady_clock::now() < budget.deadline) {
        if (budget.serial and budget.serial->load(std::memory_order_relaxed) != budget.expected) { break; }
        auto layout = sample(k, rng);
        if (not layout) { break; }
        if (talon != 0) {
            auto& dh = (*layout)[static_cast<std::size_t>(declarer)];
            const auto discard = discardCandidates(dh, contract.trump, false, 1).front();
            dh &= ~discard;
            (*layout)[Rest] = discard;
        }
        const auto closed
            = open_whist::rollout(*layout, declarer, forehand, contract.trump, false, talon != 0, budget.deadline);
        const auto open
            = open_whist::rollout(*layout, declarer, forehand, contract.trump, true, talon != 0, budget.deadline);
        if (not closed or not open) { break; }
        const auto me = static_cast<std::size_t>(seat);
        const auto openOut = contractOutcome(contract, declarer, whist, *open);
        const auto closedOut = contractOutcome(contract, declarer, whist, *closed);
        if (openOut.dump[me] == 0.0) { ++result.openOk; }
        if (closedOut.dump[me] == 0.0) { ++result.closedOk; }
        const auto delta = values(openOut)[me] - values(closedOut)[me];
        result.sum += delta;
        result.squares += delta * delta;
        ++result.samples;
    }
    return result;
}

[[nodiscard]] inline auto chooseOpenWhist(
    const Cards hand,
    const int seat,
    const int declarer,
    const int forehand,
    const Contract contract,
    const Cards talon,
    const Whist partnerWhist,
    const Budget& budget,
    const std::uint64_t seed) -> bool
{ return forecastOpenWhist(hand, seat, declarer, forehand, contract, talon, partnerWhist, budget, seed).chooseOpen(); }

} // namespace pref::bot
