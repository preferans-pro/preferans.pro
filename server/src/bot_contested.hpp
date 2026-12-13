// SPDX-License-Identifier: AGPL-3.0-only
// What a pass is worth when another has bid: the bots' decision (`decideTurn`) and the decision odds
// (`evaluateBiddingOdds`) both ask it here, so that they can't disagree. It takes the public auction and the cards,
// not a `Turn`.
//
// The model, kept simple on purpose:
//  - If we pass, the opponent with the highest bid wins the auction (the other opponent's answer is not guessed).
//  - They name a legal final contract (`bidding::mayName(..., final)`), which need not be their bid: one at least as
//    high, of any suit. They choose it, and the discard of their talon, from their own cards and the public auction
//    only (`modelDeclaration`), never from what the defenders hold.
//  - The deal is then played out exactly on each sampled layout and settled as every contract is (`declaredValues`):
//    the value is ours as a defender.
//  - A misère is bid by hands that take few tricks, which the claims of the bids don't tell: only the layouts where the
//    bidder has such a hand are scored (`bidsLikeThis`), and a pass scored on too few of them is worth nothing
//    (`PassStats::mean`).
#pragma once

#include "bot.hpp"
#include "common/bidding.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace pref::bot {

// The most a hand that bids a misère is worth in tricks (`strength`): the hands with more aren't scored as theirs
inline constexpr auto MisereBidStrength = 1.5;

// The opponent who wins the auction if we pass
struct ContestedPass {
    int bidder = -1;
    std::string_view bid; // theirs, as in `bidding::Order`
    bool withoutTalon{}; // Nine WT or misère WT: they play their ten cards
    std::vector<Contract> finals; // what they may name, in the order of the auction
};

// The contested pass of `seat`, or none when passing leaves no opponent to win: nobody else has bid, or our own bid
// stands over theirs (forehand wins a tie).
[[nodiscard]] inline auto contestedPass(const std::array<std::string, Seats>& bids, const int seat, const int forehand)
    -> std::optional<ContestedPass>
{
    auto bidder = -1;
    auto best = -1;
    for (auto s = 0; s < Seats; ++s) {
        if (s == seat) { continue; }
        const auto rank = bidding::rank(bids[static_cast<std::size_t>(s)]);
        if (rank >= 0 and (rank > best or (rank == best and s == forehand))) {
            best = rank;
            bidder = s;
        }
    }
    if (bidder < 0) { return std::nullopt; }
    const auto own = bidding::rank(bids[static_cast<std::size_t>(seat)]);
    if (own > best or (own == best and seat == forehand)) { return std::nullopt; }
    auto result = ContestedPass{
        .bidder = bidder, .bid = bidding::Order[static_cast<std::size_t>(best)], .withoutTalon = false, .finals = {}};
    result.withoutTalon = result.bid == PREF_NINE_WT or result.bid == PREF_MISER_WT;
    for (const auto name : bidding::Order) {
        if (bidding::mayName(name, result.bid, true)) { result.finals.push_back(parseContract(name)); }
    }
    if (std::empty(result.finals)) { return std::nullopt; }
    return result;
}

// What the winner of the auction plays: the contract, and the ten cards they keep
struct Declared {
    Contract contract;
    Cards hand{};
};

// A bidder raises their contract above their bid's level only with this many tricks to spare by `strength` (which is
// generous): the declarers the bots model name what they bid, in the best suit they may.
inline constexpr auto RaiseMargin = 1.5;

// The declaration a bidder is assumed to make, from their own ten cards and the talon they take (the public auction
// gives what they may name). Each legal contract is rated by the strength of the cards kept after the usual discard for
// its trump: a contract is worth its price while the hand has a trick to spare, and less as that margin runs out. The
// best rated, the lowest of equals, is named; one above the level of the bid only with `RaiseMargin` to spare.
[[nodiscard]] inline auto modelDeclaration(const ContestedPass& pass, const Cards ten, const Cards talon) -> Declared
{
    const auto twelve = pass.withoutTalon ? ten : ten | talon;
    // the usual discard of each trump (the last is the misère's), found once
    auto discards = std::array<std::optional<Cards>, std::size(Trumps) + 1>{};
    const auto discardFor = [&](const Contract contract) -> Cards {
        if (pass.withoutTalon) { return 0; }
        const auto miser = contract.level == Miser;
        const auto at = miser ? std::size(Trumps)
                              : static_cast<std::size_t>(std::ranges::find(Trumps, contract.trump) - Trumps.begin());
        if (not discards[at]) {
            const auto candidates = discardCandidates(twelve, contract.trump, miser, 1);
            discards[at] = std::empty(candidates) ? bit(lowest(twelve)) | bit(lowest(twelve & (twelve - 1)))
                                                  : candidates.front();
        }
        return *discards[at];
    };
    const auto bidLevel = pass.finals.front().level;
    auto best = Declared{.contract = pass.finals.front(), .hand = twelve & ~discardFor(pass.finals.front())};
    auto bestScore = -std::numeric_limits<double>::infinity();
    for (const auto contract : pass.finals) {
        const auto kept = twelve & ~discardFor(contract);
        const auto margin = strength(kept, contract.trump) - contract.level;
        if (contract.level > bidLevel and margin < RaiseMargin) { continue; }
        const auto score = contract.level == Miser ? 0.0 : price(contract) * std::min(1.0, margin / 2 + 0.5);
        if (score > bestScore) {
            bestScore = score;
            best = {.contract = contract, .hand = kept};
        }
    }
    return best;
}

// Whether a layout can be the deal of this auction: a misère is bid by hands that take few tricks, which the bids of
// the others tell the sampler nothing of, so the hands of a misère bidder that have winners aren't theirs
[[nodiscard]] inline auto bidsLikeThis(const ContestedPass& pass, const Cards ten) -> bool
{ return pass.finals.front().level != Miser or strength(ten, NoSuit) <= MisereBidStrength; }

// What passing is worth to `seat` in one sampled deal, or nothing when the bidder's hand isn't one that bids like this
// (`bidsLikeThis`): the winner of the auction names their contract (`modelDeclaration`, from their own hand and the
// talon of the layout), and the deal is played out exactly with the hands as they lie, the defenders (us and the other
// opponent) whisting as their cards suggest.
[[nodiscard]] inline auto contestedPassValue(
    const ContestedPass& pass, const Layout& layout, const int seat, const int forehand, Solver& solver)
    -> std::optional<double>
{
    const auto bidder = static_cast<std::size_t>(pass.bidder);
    if (not bidsLikeThis(pass, layout[bidder])) { return std::nullopt; }
    const auto declared = modelDeclaration(pass, layout[bidder], layout[Rest]);
    const auto& contract = declared.contract;
    auto position = SolverPosition{};
    for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
    position.hands[bidder] = declared.hand;
    position.seat = forehand;
    const auto target = 1U << static_cast<unsigned>(pass.bidder);
    solver.reset(
        {.trump = contract.trump, .target = target, .maximizers = contract.level == Miser ? 7U & ~target : target});
    const auto tricks = contract.level == Miser ? miserTricks(solver, position) : solver.solve(position);
    return declaredValues(contract, pass.bidder, layout, tricks)[static_cast<std::size_t>(seat)];
}

// Guarded opening approximation: opponents who have not answered are visited in auction order. The first whose
// ten-card strength meets the public minimum is assumed to bid that minimum; later raises and misères are not modeled.
// No opponent's answer or declaration is chosen using a defender's hand. This is a heuristic, not an auction proof.
template<typename WillBid>
[[nodiscard]] inline auto openingBidder(const std::array<std::string, Seats>& bids, const int seat, WillBid willBid)
    -> int
{
    for (auto n = 1; n < Seats; ++n) {
        const auto other = (seat + n) % Seats;
        if (bids[static_cast<std::size_t>(other)].empty() and willBid(other)) { return other; }
    }
    return -1;
}

[[nodiscard]] inline auto openingPassValue(
    const std::array<std::string, Seats>& bids,
    const std::string_view minBid,
    const Layout& layout,
    const int seat,
    const int forehand,
    const double allPass,
    Solver& solver) -> double
{
    const auto bid
        = minBid == PREF_SEVEN ? std::string_view{PREF_SEVEN PREF_SPADE} : std::string_view{PREF_SIX PREF_SPADE};
    const auto level = parseContract(bid).level;
    const auto bidder = openingBidder(bids, seat, [&](const int other) {
        return std::ranges::any_of(Trumps, [&](const int trump) {
            return strength(layout[static_cast<std::size_t>(other)], trump) >= level - tuning.bidSlack;
        });
    });
    if (bidder < 0) { return allPass; }
    auto virtualBids = bids;
    virtualBids[static_cast<std::size_t>(seat)] = PREF_PASS;
    virtualBids[static_cast<std::size_t>(bidder)] = bid;
    const auto pass = contestedPass(virtualBids, seat, forehand);
    if (not pass) { return allPass; }
    return contestedPassValue(*pass, layout, seat, forehand, solver).value_or(0.0);
}

// Before enough complete paired continuations, leave the defending branch neutral and discount the all-pass branch
// once per unanswered opponent. This fallback is deliberately crude and does not claim a calibrated probability.
[[nodiscard]] inline auto openingFallback(
    const std::array<std::string, Seats>& bids, const int seat, const double allPass) -> double
{
    auto value = allPass;
    for (auto s = 0; s < Seats; ++s) {
        if (s != seat and bids[static_cast<std::size_t>(s)].empty()) { value *= tuning.allPassChance; }
    }
    return value;
}

// The fewest deals a pass is trusted on: of a misère bid few hands qualify (`bidsLikeThis`)
inline constexpr auto MinPassSamples = 4;

// The values of the passes scored: what the decision averages, and in how many deals we come out even or ahead
struct PassStats {
    double sum{};
    int ok{};
    int samples{};

    auto add(const double value) -> void
    {
        sum += value;
        ok += value >= 0.0 ? 1 : 0;
        ++samples;
    }

    // Too few deals to say (or none in the time): zero, what a pass was worth before it was scored at all
    [[nodiscard]] auto mean() const -> double
    { return samples < MinPassSamples ? 0.0 : sum / samples; }

    // What the decisions take a pass to be worth: the mean, as far as the arena trusts it (`Tuning::contestedPass`)
    [[nodiscard]] auto value() const -> double
    { return tuning.contestedPass * mean(); }
};

// The pass scored on its own deals, for a decision with no bid of ours to forecast (`forecastBidding` scores it on its
// own deals, which these are the same as for the same seed and claims)
[[nodiscard]] inline auto forecastContestedPass(
    const ContestedPass& pass,
    const Cards hand,
    const int seat,
    const int forehand,
    const std::vector<Claim>& claims,
    const Budget& budget,
    const std::uint64_t seed) -> PassStats
{
    auto stats = PassStats{};
    auto knowledge = Knowledge{};
    knowledge.claims = claims;
    knowledge.known[static_cast<std::size_t>(seat)] = hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~hand;
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    for (auto layouts = 0; not budget.isOver(layouts) and not budget.stopped(); ++layouts) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto value = std::optional<double>{};
        const auto completed = solveWithin(solver, budget, [&] {
            value = contestedPassValue(pass, *layout, seat, forehand, solver);
            return true;
        });
        if (not completed) { break; }
        if (value) { stats.add(*value); }
    }
    return stats;
}

} // namespace pref::bot
