// SPDX-License-Identifier: AGPL-3.0-only
// The all-pass deal as every seat plays it for itself. The paranoid search of `Solver` has the other two seats work
// together against the one that decides, which no one at the table does: here each seat plays its own cards, from its
// own hand and what is on the table, to lose as little of the settlement as it can (`allPassLoss`: the reward of a
// seat without a trick and its standing among the others included), and the final tricks of every seat are scored
// together (`allPassOutcome`).
//   - a rollout (`rolloutAllPass`): a cheap policy plays the deal out on a sampled layout; it never looks into the
//     hands of the others, only at their sizes and at what is not in sight (`AllPassView`);
//   - an exact play (`solveAllPass`), only for a few cards left in hands that are all known: every seat takes the move
//     that is worth the most to itself (max^n), and several moves worth the same are averaged, so that no seat is
//     made to help or to hurt another.
// The forecasts of the bidding and the odds share `forecastAllPass`, the card to play is `chooseAllPassCard`.
#pragma once

#include "bot.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <ranges>
#include <vector>

namespace pref::bot {

// An all-pass deal in play: the hands (sampled, in a simulation), the trick being played and what the table shows.
// The talon cards are turned up for the first two tricks, which forehand leads in their suits; forehand also leads the
// third, and the winner of a trick leads the next from then on.
struct AllPassDeal {
    std::array<Cards, Seats> hands{};
    std::array<int, Seats> taken{};
    int seat{}; // to play
    int trickNo{}; // the tricks played before this one
    int lead = NoSuit; // the suit of the trick, once there is one (or the talon card's)
    int best = -1; // the card that wins the trick so far, and its seat
    int winner = -1;
    int played{}; // cards in the trick
    Cards trick{}; // the cards in it
    Cards out{}; // in the open and in no hand: the tricks played, and the talon cards turned up
    int forehand{};
    int round = 1; // of the passing, an all-pass deal's price
    // The two talon cards, in the order they are turned up (-1: not known). The second one is closed until the second
    // trick starts: the play before then must not depend on it.
    std::array<int, 2> talon{-1, -1};
};

// One card played: the trick is over with the third, which goes to its winner, and the next trick is led as the rules
// of the all-pass deal say, which is not always by the winner
inline auto playAllPassCard(AllPassDeal& deal, const int card) -> void
{
    const auto seat = static_cast<std::size_t>(deal.seat);
    deal.hands[seat] &= ~bit(card);
    if (deal.lead < 0) { deal.lead = suitOf(card); }
    if (deal.best < 0 or beats(card, deal.best, deal.lead, NoSuit)) {
        deal.best = card;
        deal.winner = deal.seat;
    }
    deal.trick |= bit(card);
    if (++deal.played < Seats) {
        deal.seat = (deal.seat + 1) % Seats;
        return;
    }
    ++deal.taken[static_cast<std::size_t>(deal.winner)];
    deal.out |= deal.trick;
    ++deal.trickNo;
    deal.seat = deal.winner;
    deal.lead = NoSuit;
    if (deal.trickNo < 3) {
        deal.seat = deal.forehand;
        if (deal.trickNo < 2) {
            const auto talon = deal.talon[static_cast<std::size_t>(deal.trickNo)];
            if (talon >= 0) {
                deal.out |= bit(talon); // turned up now
                deal.lead = suitOf(talon);
            }
        }
    }
    deal.best = deal.winner = -1;
    deal.played = 0;
    deal.trick = 0;
}

// What the deal costs `seat` when the tricks are as `taken`: the settlement of an all-pass deal, whose zero-trick
// reward and standing among the others change with every trick
[[nodiscard]] inline auto allPassLoss(const int round, const std::array<int, Seats>& taken, const int seat) -> double
{ return -values(allPassOutcome(round, taken))[static_cast<std::size_t>(seat)]; }

// What a seat sees when it plays: its hand, the sizes of the hands, the tricks taken, the trick on the table, and the
// cards that may be in the other hands (the closed talon card is among them). Never the hands of the others.
struct AllPassView {
    int seat{};
    Cards hand{};
    Cards unseen{};
    std::array<int, Seats> sizes{};
    std::array<int, Seats> taken{};
    int lead = NoSuit;
    int best = -1;
    int winner = -1;
    int played{};
    int round = 1;
};

[[nodiscard]] inline auto allPassView(const AllPassDeal& deal) -> AllPassView
{
    auto view = AllPassView{};
    view.seat = deal.seat;
    view.hand = deal.hands[static_cast<std::size_t>(deal.seat)];
    view.unseen = ~(deal.out | deal.trick | view.hand);
    for (auto s = 0uz; s < Seats; ++s) { view.sizes[s] = count(deal.hands[s]); }
    view.taken = deal.taken;
    view.lead = deal.lead;
    view.best = deal.best;
    view.winner = deal.winner;
    view.played = deal.played;
    view.round = deal.round;
    return view;
}

// The chance that none of `beaters` cards, of `unseen`, is among the `cards` the seats to follow hold
[[nodiscard]] inline auto noneAmong(const int beaters, const int unseen, const int cards) -> double
{
    if (beaters == 0) { return 1.0; }
    if (unseen - beaters < cards) { return 0.0; }
    auto chance = 1.0;
    for (auto i = 0; i < cards; ++i) {
        chance *= static_cast<double>(unseen - beaters - i) / static_cast<double>(unseen - i);
    }
    return chance;
}

// The card a seat plays: the legal one with the least expected loss of its own settlement, for the chance that the card
// takes the trick (nobody who follows can beat it, by the cards unseen) against who takes the trick otherwise. Among
// equal ones, a card that can't take the trick goes high (the dangerous ones leave the hand first) and one that may
// goes low.
[[nodiscard]] inline auto chooseAllPassPlay(const AllPassView& view) -> int
{
    const auto me = static_cast<std::size_t>(view.seat);
    auto loss = std::array<double, Seats>{}; // for the seat, when the trick goes to a seat
    for (auto s = 0uz; s < Seats; ++s) {
        auto taken = view.taken;
        ++taken[s];
        loss[s] = allPassLoss(view.round, taken, view.seat);
    }
    const auto following = Seats - 1 - view.played;
    auto later = 0U; // the seats to play after this one, as bits
    auto laterCards = 0;
    for (auto i = 1; i <= following; ++i) {
        const auto s = static_cast<std::size_t>((view.seat + i) % Seats);
        later |= 1U << static_cast<unsigned>(s);
        laterCards += view.sizes[s];
    }
    const auto unseen = count(view.unseen);
    auto choice = -1;
    auto least = std::numeric_limits<double>::infinity();
    for (auto m = legal(view.hand, view.lead, NoSuit); m != 0; m &= m - 1) {
        const auto card = lowest(m);
        const auto lead = view.lead < 0 ? suitOf(card) : view.lead;
        const auto wins = view.best < 0 or beats(card, view.best, lead, NoSuit);
        auto others = later; // who may take the trick if this seat doesn't
        auto chance = 0.0; // that this seat takes it
        if (wins) {
            if (following == 0) {
                chance = 1.0;
            } else {
                auto beaters = 0;
                for (auto u = view.unseen & suitCards(lead); u != 0; u &= u - 1) {
                    if (beats(lowest(u), card, lead, NoSuit)) { ++beaters; }
                }
                chance = noneAmong(beaters, unseen, laterCards);
            }
        } else if (view.winner >= 0) {
            others |= 1U << static_cast<unsigned>(view.winner);
        }
        auto otherLoss = 0.0;
        auto n = 0;
        for (auto s = 0uz; s < Seats; ++s) {
            if (((others >> static_cast<unsigned>(s)) & 1U) != 0) {
                otherLoss += loss[s];
                ++n;
            }
        }
        auto expected = n == 0 ? loss[me] : chance * loss[me] + (1.0 - chance) * otherLoss / n;
        expected += 1e-6 * (chance > 0.0 ? rankOf(card) : -rankOf(card));
        if (expected < least) {
            least = expected;
            choice = card;
        }
    }
    return choice;
}

// The tricks of every seat when the deal is played out by `chooseAllPassPlay`, from where it stands
[[nodiscard]] inline auto rolloutAllPass(AllPassDeal deal) -> std::array<int, Seats>
{
    while (deal.hands[static_cast<std::size_t>(deal.seat)] != 0) {
        playAllPassCard(deal, chooseAllPassPlay(allPassView(deal)));
    }
    return deal.taken;
}

// Most cards left in a hand for the exact play: with these, its tree is small
inline constexpr auto AllPassExactCards = 4;

[[nodiscard]] inline auto allPassExactIsCheap(const AllPassDeal& deal) -> bool
{
    return std::ranges::all_of(deal.hands, [](const Cards hand) { return count(hand) <= AllPassExactCards; });
}

// What the deal is worth to every seat when all the hands are known and each seat takes the move worth the most to
// itself: the settlements of the final tricks. Moves worth the same to the seat are averaged, whatever they do to the
// others.
[[nodiscard]] inline auto solveAllPass(const AllPassDeal& deal) -> std::array<double, Seats>
{
    const auto seat = static_cast<std::size_t>(deal.seat);
    if (deal.hands[seat] == 0) { return values(allPassOutcome(deal.round, deal.taken)); }
    auto best = -std::numeric_limits<double>::infinity();
    auto sum = std::array<double, Seats>{};
    auto ties = 0;
    for (auto m = legal(deal.hands[seat], deal.lead, NoSuit); m != 0; m &= m - 1) {
        auto next = deal;
        playAllPassCard(next, lowest(m));
        const auto v = solveAllPass(next);
        if (v[seat] > best + 1e-9) {
            best = v[seat];
            sum = v;
            ties = 1;
        } else if (v[seat] > best - 1e-9) {
            for (auto s = 0uz; s < Seats; ++s) { sum[s] += v[s]; }
            ++ties;
        }
    }
    for (auto& x : sum) { x /= ties; }
    return sum;
}

// Whether every hand of the play is known to the seat that decides (the sampled deals are then all the same, but for
// the closed talon card of the first trick)
[[nodiscard]] inline auto allPassHandsKnown(const Play& play) -> bool
{
    const auto& k = play.knowledge;
    return std::ranges::all_of(std::views::iota(0, Seats), [&](const int s) {
        return count(k.known[static_cast<std::size_t>(s)]) == k.sizes[static_cast<std::size_t>(s)];
    });
}

// What each of the `candidates` is worth to the seat that decides, on one sampled `layout`: the settlement of the final
// tricks, after the card is played. The same deal and the same order of the talon for every candidate. All the hands
// known and few cards in them: exact. Otherwise the deal is played out by the rollout.
[[nodiscard]] inline auto allPassCardValues(const Play& play, const Layout& layout, const std::vector<int>& candidates)
    -> std::vector<double>
{
    const auto& k = play.knowledge;
    const auto& p = play.position;
    auto deal = AllPassDeal{};
    deal.taken = play.taken;
    deal.seat = p.seat;
    deal.trickNo = p.trickNo;
    deal.lead = p.lead;
    deal.best = p.best;
    deal.winner = p.winner;
    deal.played = p.played;
    deal.trick = p.trick;
    // in the open: the cards that aren't in a hand or among the unknown (the tricks, the talon card turned up)
    deal.out = ~(k.unknown | k.known[0] | k.known[1] | k.known[2]) & ~p.trick;
    deal.forehand = play.forehand;
    deal.round = std::max(1, play.stakes.round);
    for (auto s = 0uz; s < Seats; ++s) { deal.hands[s] = layout[s]; }
    if (p.trickNo == 0 and layout[Rest] != 0) { deal.talon[1] = lowest(layout[Rest]); }
    const auto me = static_cast<std::size_t>(p.seat);
    const auto exact = allPassHandsKnown(play) and allPassExactIsCheap(deal);
    auto result = std::vector<double>(std::size(candidates));
    for (auto i = 0uz; i < std::size(candidates); ++i) {
        auto next = deal;
        playAllPassCard(next, candidates[i]);
        result[i] = exact ? solveAllPass(next)[me] : values(allPassOutcome(next.round, rolloutAllPass(next)))[me];
    }
    return result;
}

// The card to play in an all-pass deal, of the candidates: the best on average over the sampled deals
[[nodiscard]] inline auto chooseAllPassCard(
    const Play& play, const std::vector<int>& candidates, const Budget& budget, const std::uint64_t seed) -> int
{
    auto rng = std::mt19937_64{seed};
    auto scores = std::vector<double>(std::size(candidates));
    // the closed talon card, which leads the second trick, can still make the sampled deals differ at the first one
    const auto once = allPassHandsKnown(play) and play.position.trickNo != 0;
    auto samples = 0;
    for (auto attempts = 0; not(once and samples == 1)
         and not budget.isOver(samples)
         and not budget.stopped()
         and attempts < budget.maxSamples * 4;
         ++attempts) {
        const auto layout = sample(play.knowledge, rng);
        if (not layout) { continue; }
        const auto sampled = allPassCardValues(play, *layout, candidates);
        if (budget.stopped()) { break; }
        for (auto i = 0uz; i < std::size(candidates); ++i) { scores[i] += sampled[i]; }
        ++samples;
    }
    if (samples == 0) { return candidates.front(); }
    return candidates[static_cast<std::size_t>(std::ranges::max_element(scores) - scores.begin())];
}

// What an all-pass deal is worth to `seat` in the forecast of a bid, on a sampled `layout` whose talon cards turn up as
// `first` and `second`, with `forehand` to lead (`Tuning::allPassForecast`): the solver with the others against `seat`,
// its tricks counted to five and the rest shared evenly (0, as on `main`); the cheap rollout of three independent
// players settling every seat's tricks (1); the same solver uncapped, the rest shared evenly (2). The live card play
// (`allPassRollout`) is separate.
[[nodiscard]] inline auto forecastAllPass(
    Solver& solver,
    const Layout& layout,
    const int first,
    const int second,
    const int forehand,
    const int round,
    const int seat) -> double
{
    const auto stake = std::max(1, round);
    const auto rollout = [&] {
        auto deal = AllPassDeal{};
        for (auto s = 0uz; s < Seats; ++s) { deal.hands[s] = layout[s]; }
        deal.seat = forehand;
        deal.forehand = forehand;
        deal.round = stake;
        deal.lead = suitOf(first);
        deal.out = bit(first);
        deal.talon = {first, second};
        return rolloutAllPass(deal);
    };
    if (tuning.allPassForecast == 1.0 and tuning.allPassCalibrated != 0.0) {
        // Fitted on the all-pass deals of the game's database (420 deals, the people's and the bots' seats, the hands
        // as dealt): the tricks a seat takes are about 0.32 of the rollout's, 0.45 of the most the others can push on
        // it, and 0.2 more. The rollout keeps the spread of the tricks too narrow: it gives a hand of middling cards
        // too few, and one of low cards too many.
        const auto rolled = rollout();
        const auto me = 1U << static_cast<unsigned>(seat);
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
        position.seat = forehand;
        position.lead = suitOf(first);
        solver.reset(
            {.trump = NoSuit,
             .target = me,
             .maximizers = 7U & ~me,
             .allPass = true,
             .forehand = forehand,
             .talonSuits = {suitOf(first), suitOf(second)}});
        const auto mine = static_cast<std::size_t>(seat);
        const auto expected = std::clamp(0.32 * rolled[mine] + 0.45 * solver.solve(position) + 0.2, 0.0, 10.0);
        // the others share the rest as the rollout has them, whole tricks about the expected number averaged
        const auto settle = [&](const int taken) {
            auto tricks = std::array<int, Seats>{};
            tricks[mine] = taken;
            const auto a = (mine + 1) % Seats;
            const auto b = (mine + 2) % Seats;
            const auto theirs = rolled[a] + rolled[b];
            const auto rest = Tricks - taken;
            tricks[a] = theirs == 0 ? (rest + 1) / 2 : static_cast<int>(std::lround(rest * rolled[a] / double(theirs)));
            tricks[b] = rest - tricks[a];
            return values(allPassOutcome(stake, tricks))[mine];
        };
        const auto low = static_cast<int>(expected);
        const auto part = expected - low;
        return part <= 0.0 or low >= Tricks ? settle(low) : (1.0 - part) * settle(low) + part * settle(low + 1);
    }
    if (const auto blend = tuning.allPassPessimism; tuning.allPassForecast == 1.0 and blend > 0.0) {
        // the rollout of three independent players, and the others pushing every trick they can on `seat`
        const auto easy = values(allPassOutcome(stake, rollout()))[static_cast<std::size_t>(seat)];
        const auto me = 1U << static_cast<unsigned>(seat);
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
        position.seat = forehand;
        position.lead = suitOf(first);
        solver.reset(
            {.trump = NoSuit,
             .target = me,
             .maximizers = 7U & ~me,
             .allPass = true,
             .forehand = forehand,
             .talonSuits = {suitOf(first), suitOf(second)}});
        const auto t = solver.solve(position);
        const auto mine = static_cast<std::size_t>(seat);
        auto pushed = std::array<int, Seats>{};
        pushed[mine] = t;
        pushed[(mine + 1) % Seats] = (Tricks - t + 1) / 2;
        pushed[(mine + 2) % Seats] = (Tricks - t) / 2;
        const auto hard = values(allPassOutcome(stake, pushed))[mine];
        return (1.0 - blend) * easy + blend * hard;
    }
    auto tricks = std::array<int, Seats>{};
    if (tuning.allPassForecast == 1.0) {
        tricks = rollout();
    } else {
        const auto me = 1U << static_cast<unsigned>(seat);
        auto rules = SolverRules{
            .trump = NoSuit,
            .target = me,
            .maximizers = 7U & ~me,
            .allPass = true,
            .forehand = forehand,
            .talonSuits = {suitOf(first), suitOf(second)}};
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
        position.seat = forehand;
        position.lead = suitOf(first);
        solver.reset(rules);
        const auto t = solver.solve(position, tuning.allPassForecast == 2.0 ? Tricks : 5);
        const auto mine = static_cast<std::size_t>(seat);
        tricks[mine] = t;
        tricks[(mine + 1) % Seats] = (Tricks - t + 1) / 2;
        tricks[(mine + 2) % Seats] = (Tricks - t) / 2;
    }
    return values(allPassOutcome(stake, tricks))[static_cast<std::size_t>(seat)];
}

} // namespace pref::bot
