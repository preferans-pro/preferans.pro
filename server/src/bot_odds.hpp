// SPDX-License-Identifier: AGPL-3.0-only
// Imperfect-information decision odds for two-bot practice games, using the bot engine without hidden-card peeking.
#pragma once

#include "bot_turn.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace pref::bot {

namespace detail {

[[nodiscard]] inline auto makeBudget(const Turn& turn, const std::chrono::milliseconds timeout) -> Budget
{
    auto budget = Budget{};
    if (turn.samples) {
        budget.maxSamples = *turn.samples;
        budget.minSamples = *turn.samples;
    } else {
        budget.deadline = turn.asked + timeout;
    }
    budget.serial = turn.serial;
    budget.expected = turn.expected;
    return budget;
}

[[nodiscard]] inline auto roundPercent(const int successes, const int total) -> int
{
    if (total <= 0) { return 0; }
    return std::clamp(
        static_cast<int>(std::lround(100.0 * static_cast<double>(successes) / static_cast<double>(total))), 0, 100);
}

[[nodiscard]] inline auto bidNameOf(const Contract contract) -> std::string_view
{
    if (contract.level == Miser) { return PREF_MISER; }
    for (const auto bid : BidOrder) {
        if (isPlainContract(bid) and parseContract(bid) == contract) { return bid; }
    }
    return {};
}

inline auto addOption(DecisionOdds& odds, const std::string_view key, const int percent, const bool best) -> void
{
    auto* opt = odds.add_options();
    opt->set_key(std::string{key});
    opt->set_percent(percent);
    opt->set_best(best);
}

inline auto markBestOptions(DecisionOdds& odds, const std::vector<double>& expectedValues, const double eps = 1e-6)
    -> void
{
    if (expectedValues.empty()) { return; }
    const auto bestValue = *std::ranges::max_element(expectedValues);
    for (auto i = 0; i < odds.options_size() and i < static_cast<int>(expectedValues.size()); ++i) {
        auto* option = odds.mutable_options(i);
        const auto best = expectedValues[static_cast<std::size_t>(i)] >= bestValue - eps;
        option->set_best(best);
        if (best) {
            option->set_reason(ODDS_REASON_EXPECTED_SCORE);
        } else {
            option->clear_reason();
        }
    }
}

[[nodiscard]] inline auto isDeclarerSuccess(const Contract contract, const int tricks) -> bool
{ return contract.level == Miser ? tricks == 0 : tricks >= contract.level; }

// A cheap, conservative model of the opponent's final Nine WT declaration. It depends only on their hand,
// not on the sampled defenders or closed talon, and always names a legal nine.
[[nodiscard]] inline auto opponentNineWtContract(const Cards hand) -> Contract
{
    auto best = -std::numeric_limits<double>::infinity();
    auto contract = Contract{.level = 9, .trump = NoSuit};
    for (const auto trump : Trumps) {
        const auto value = strength(hand, trump);
        if (value > best) {
            best = value;
            contract.trump = trump;
        }
    }
    return contract;
}

// Preserve the displayed pass probability when the experimental auction continuation is disabled.
[[nodiscard]] inline auto legacyPassIsGood(
    const std::string_view bid,
    const Layout& layout,
    const int declarer,
    const int seat,
    SolverPosition position,
    Solver& solver) -> bool
{
    const auto bidder = static_cast<std::size_t>(declarer);
    const auto me = static_cast<std::size_t>(seat);
    const auto other = Seats - me - bidder;
    auto contract = parseContract(bid);
    if (bid == PREF_NINE_WT) {
        contract = opponentNineWtContract(position.hands[bidder]);
    } else if (bid != PREF_MISER_WT and (contract.level >= 6 or contract.level == Miser)) {
        const auto twelve = layout[bidder] | layout[Rest];
        const auto discard = discardCandidates(twelve, contract.trump, contract.level == Miser, 1).front();
        position.hands[bidder] = twelve & ~discard;
    }
    if (contract.level < 6 and contract.level != Miser) { return false; }
    const auto target = 1U << static_cast<unsigned>(declarer);
    solver.reset(
        {.trump = contract.trump, .target = target, .maximizers = contract.level == Miser ? 7U & ~target : target});
    const auto declarerTricks = contract.level == Miser ? miserTricks(solver, position) : solver.solve(position);
    const auto sa = strength(layout[me], contract.trump);
    const auto sb = strength(layout[other], contract.trump);
    auto whist = std::array<Whist, Seats>{};
    auto taken = std::array<int, Seats>{};
    if (contract.level == 6 and contract.trump == suitIndex(PREF_SPADES)) {
        whist[me] = whist[other] = Whist::Whist;
    } else if (contract.level >= 6 and contract.level <= 9) {
        whist[me] = wouldWhist(sa, contract.level) ? Whist::Whist : Whist::Pass;
        whist[other] = wouldWhist(sb, contract.level) ? Whist::Whist : Whist::Pass;
    }
    if (contract.level >= 6 and contract.level <= 9 and whist[me] == Whist::Pass and whist[other] == Whist::Pass) {
        taken[bidder] = contract.level;
    } else {
        taken[bidder] = declarerTricks;
        const auto defence = Tricks - declarerTricks;
        taken[me] = static_cast<int>(std::lround(defence * (sa + 0.3) / (sa + sb + 0.6)));
        taken[other] = defence - taken[me];
    }
    return values(contractOutcome(contract, declarer, whist, taken))[me] >= 0.0;
}

[[nodiscard]] inline auto evaluateBiddingOdds(const Turn& turn) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[mySeat]);
    odds.set_stage(GameStage::BIDDING);

    auto highest = turn.minBid == PREF_SEVEN ? bidRank(PREF_SIX) : -1;
    auto opponentHighest = -1;
    auto highestBidder = -1;
    auto othersPassed = true;
    auto someoneBid = false;
    for (auto s = 0uz; s < Seats; ++s) {
        const auto r = bidRank(turn.bids[s]);
        highest = std::max(highest, r);
        if (s != mySeat) {
            if (r >= 0 and (r > opponentHighest or (r == opponentHighest and static_cast<int>(s) == turn.forehand))) {
                highestBidder = static_cast<int>(s);
            }
            opponentHighest = std::max(opponentHighest, r);
            if (turn.bids[s] != PREF_PASS) { othersPassed = false; }
        }
        if (not turn.bids[s].empty() and turn.bids[s] != PREF_PASS) { someoneBid = true; }
    }
    // when we pass, the opponent who won the auction declares: the same model as the bot's (`contestedPass`)
    const auto contested = tuning.contestedPass != 0.0 ? contestedPass(turn.bids, turn.seat, turn.forehand)
                                                       : std::optional<ContestedPass>{};
    const auto& ownBid = turn.bids[mySeat];
    const auto floor = bidding::auctionFloor(turn.minBid, ownBid, opponentHighest, turn.seat == turn.forehand);
    const auto canBid
        = [&](const std::string_view bid) { return floor < bidRank(bid) and bidding::mayName(bid, ownBid, false); };

    auto legalPlain = std::vector<std::string_view>{};
    for (auto r = std::max(floor + 1, 0); r < static_cast<int>(std::size(BidOrder)); ++r) {
        const auto bid = BidOrder[static_cast<std::size_t>(r)];
        if (isPlainContract(bid) and bidding::mayName(bid, ownBid, false)) { legalPlain.push_back(bid); }
    }
    const auto canMiser = canBid(PREF_MISER);
    const auto canMiserWt = canBid(PREF_MISER_WT);
    const auto canNineWt = canBid(PREF_NINE_WT);
    const auto earlyNineWt = canNineWt and highest < bidRank(PREF_NINE);
    // Before nine the bot never recommends Nine WT: estimate its odds using one hand-only final declaration.
    const auto earlyNineContract = opponentNineWtContract(turn.hand);

    odds.set_measure(someoneBid ? ODDS_BID_AND_DEFEND : ODDS_BID_AND_ALL_PASS);

    const auto claims = bidClaims(turn.bids, turn.seat);

    // The trial of the talon (`Tuning::talonAuction`) values the plain bids after this loop, with the rest of the time
    const auto isTrial = tuning.talonAuction != 0.0
        and not legalPlain.empty()
        and not(tuning.talonAuction == 2.0 and turn.minBid == PREF_SEVEN);
    const auto budget = makeBudget(turn, isTrial ? 400ms : 1000ms);

    auto knowledge = Knowledge{};
    knowledge.claims = claims;
    knowledge.known[mySeat] = turn.hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~turn.hand;

    auto rng = std::mt19937_64{turn.seed};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(turn.seat);
    const auto round = std::min(3, turn.passRound + 1);

    auto plainValues = std::array<std::array<double, 5>, 5>{};
    auto plainMakes = std::array<std::array<int, 5>, 5>{};
    auto miserValueSum = 0.0;
    auto miserMakes = 0;
    auto wtMiserSum = 0.0;
    auto miserWtMakes = 0;
    auto wtNineSums = std::array<std::array<double, 5>, 2>{};
    auto wtNineMakes = std::array<std::array<int, 5>, 2>{};
    auto earlyNineMakes = 0;
    auto passValueSum = 0.0;
    auto passOkCount = 0;
    auto contestedStats = PassStats{};
    auto openingStats = PassStats{};
    auto samples = 0;

    while (not budget.isOver(samples)) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        const auto twelve = turn.hand | (*layout)[Rest];
        auto start = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { start.hands[s] = (*layout)[s]; }
        start.seat = turn.forehand;

        if (not legalPlain.empty()) {
            for (auto i = 0uz; i < std::size(Trumps); ++i) {
                const auto discard = discardCandidates(twelve, Trumps[i], false, 1).front();
                auto position = start;
                position.hands[mySeat] = twelve & ~discard;
                solver.reset({.trump = Trumps[i], .target = me, .maximizers = me});
                const auto tricks = solver.solve(position);
                for (auto level = 6; level <= 10; ++level) {
                    const auto c = Contract{.level = level, .trump = Trumps[i]};
                    plainValues[static_cast<std::size_t>(level - 6)][i]
                        += declaringValue(c, turn.seat, *layout, tricks);
                    if (tricks >= level) { ++plainMakes[static_cast<std::size_t>(level - 6)][i]; }
                }
            }
        }
        auto wtMiserTricks = -1;
        if (canMiserWt) {
            solver.reset({.trump = NoSuit, .target = me, .maximizers = 7U & ~me});
            wtMiserTricks = miserTricks(solver, start);
            wtMiserSum += declaringValue({.level = Miser, .trump = NoSuit}, turn.seat, *layout, wtMiserTricks);
            if (wtMiserTricks == 0) { ++miserWtMakes; }
        }
        if (canMiser) {
            // the discard of the bot (`forecastMiser`): one that keeps the misère certain, when there is one
            auto discard = discardCandidates(twelve, NoSuit, true, 1).front();
            for (const auto d : discardCandidates(twelve, NoSuit, true, 66)) {
                if (isCertainMiser(twelve & ~d, turn.seat == turn.forehand)) {
                    discard = d;
                    break;
                }
            }
            auto position = start;
            position.hands[mySeat] = twelve & ~discard;
            solver.reset({.trump = NoSuit, .target = me, .maximizers = 7U & ~me});
            auto tricks = miserTricks(solver, position);
            if (wtMiserTricks >= 0 and wtMiserTricks < tricks) { tricks = wtMiserTricks; }
            miserValueSum += declaringValue({.level = Miser, .trump = NoSuit}, turn.seat, *layout, tricks);
            if (tricks == 0) { ++miserMakes; }
        }
        if (earlyNineWt) {
            solver.reset({.trump = earlyNineContract.trump, .target = me, .maximizers = me});
            if (solver.solve(start) >= earlyNineContract.level) { ++earlyNineMakes; }
        } else if (canNineWt) {
            for (auto t = 0uz; t < std::size(Trumps); ++t) {
                solver.reset({.trump = Trumps[t], .target = me, .maximizers = me});
                const auto tricks = solver.solve(start);
                for (auto level = 9; level <= 10; ++level) {
                    const auto c = Contract{.level = level, .trump = Trumps[t]};
                    wtNineSums[static_cast<std::size_t>(level - 9)][t] += declaringValue(c, turn.seat, *layout, tricks);
                    if (tricks >= level) { ++wtNineMakes[static_cast<std::size_t>(level - 9)][t]; }
                }
            }
        }
        if (not someoneBid) {
            const auto talon = (*layout)[Rest];
            const auto first = rng() % 2 == 0 ? lowest(talon) : bot::highest(talon);
            const auto second = lowest(talon & ~bit(first));
            const auto val = forecastAllPass(solver, *layout, first, second, turn.forehand, round, turn.seat);
            passValueSum += val;
            if (val >= 0.0) { ++passOkCount; }
            if (tuning.openingPass != 0.0 and not othersPassed) {
                const auto continued = solveWithin(solver, budget, [&] {
                    return openingPassValue(turn.bids, turn.minBid, *layout, turn.seat, turn.forehand, val, solver);
                });
                if (continued) { openingStats.add(*continued); }
            }
        } else if (contested) {
            if (const auto val = contestedPassValue(*contested, *layout, turn.seat, turn.forehand, solver)) {
                contestedStats.add(*val);
            }
        } else if (highestBidder >= 0) {
            passOkCount += legacyPassIsGood(
                turn.bids[static_cast<std::size_t>(highestBidder)], *layout, highestBidder, turn.seat, start, solver);
        }
        ++samples;
    }

    if (samples == 0) { return odds; }

    // the plain bids as the bot values them under the trial: the same helper, every legal step on the same talons
    auto auction = std::optional<TalonEstimate>{};
    if (isTrial) {
        auto ranks = std::vector<int>{};
        for (const auto bid : legalPlain) { ranks.push_back(bidRank(bid)); }
        auction = planAuction(turn, ranks, makeBudget(turn, 1000ms));
    }

    auto nineWtValue = -std::numeric_limits<double>::infinity();
    auto nineWtMakes = earlyNineMakes;
    if (canNineWt and not earlyNineWt) {
        for (auto level = 9; level <= 10; ++level) {
            for (auto t = 0uz; t < std::size(Trumps); ++t) {
                const auto val = wtNineSums[static_cast<std::size_t>(level - 9)][t] / static_cast<double>(samples);
                if (val > nineWtValue) {
                    nineWtValue = val;
                    nineWtMakes = wtNineMakes[static_cast<std::size_t>(level - 9)][t];
                }
            }
        }
    }

    auto expectedValues = std::vector<double>{};
    auto plainForecast = Forecast{};
    plainForecast.contracts = plainValues;
    plainForecast.samples = samples;
    for (auto i = 0uz; i < legalPlain.size(); ++i) {
        const auto bid = legalPlain[i];
        const auto c = parseContract(bid);
        const auto t = static_cast<std::size_t>(std::ranges::find(Trumps, c.trump) - Trumps.begin());
        const auto l = static_cast<std::size_t>(c.level - 6);
        addOption(odds, bid, roundPercent(plainMakes[l][t], samples), false);
        expectedValues.push_back(
            auction                            ? auction->steps[i]
                : tuning.downThreeFloor != 0.0 ? fallbackPlainBidValue(plainForecast, bidRank(bid), turn.seat)
                                               : plainValues[l][t] / static_cast<double>(samples));
    }
    if (canMiser) {
        addOption(odds, PREF_MISER, roundPercent(miserMakes, samples), false);
        expectedValues.push_back(samples > 0 ? miserValueSum / static_cast<double>(samples) : 0.0);
    }
    if (canMiserWt) {
        addOption(odds, PREF_MISER_WT, roundPercent(miserWtMakes, samples), false);
        const auto wtVal = samples > 0 ? wtMiserSum / static_cast<double>(samples) - tuning.withoutMargin
                                       : -std::numeric_limits<double>::infinity();
        expectedValues.push_back(canMiser ? -std::numeric_limits<double>::infinity() : wtVal);
    }
    if (canNineWt) {
        addOption(odds, PREF_NINE_WT, roundPercent(nineWtMakes, samples), false);
        // The bot considers this legal opening bid only after a nine has been named.
        expectedValues.push_back(
            highest >= bidRank(PREF_NINE) ? nineWtValue - tuning.withoutMargin
                                          : -std::numeric_limits<double>::infinity());
    }

    const auto unanswered = std::ranges::count_if(std::views::iota(0, Seats), [&](const int s) {
        return s != turn.seat and turn.bids[static_cast<std::size_t>(s)].empty();
    });
    const auto allPassChance = othersPassed ? 1.0
        : someoneBid                        ? 0.0
                                            : openingAllPassChance(turn.minBid == PREF_SEVEN, unanswered);
    const auto opening = tuning.openingPass != 0.0 and not someoneBid and not othersPassed;
    const auto allPassValue = passValueSum / static_cast<double>(samples);
    // a contested pass is worth its mean in the deals (as the bot's); an auction that ends on our own bid, nothing
    const auto passVal = contested                           ? contestedStats.value()
        : someoneBid                                         ? 0.0
        : opening and openingStats.samples >= MinPassSamples ? openingStats.mean()
        : opening                                            ? openingFallback(turn.bids, turn.seat, allPassValue)
                                                             : allPassChance * allPassValue;
    addOption(
        odds,
        PREF_PASS,
        contested ? roundPercent(contestedStats.ok, contestedStats.samples) : roundPercent(passOkCount, samples),
        false);
    expectedValues.push_back(passVal);

    constexpr auto eps = 1e-6;
    const auto plainCount = legalPlain.size();
    auto bestPlain = -std::numeric_limits<double>::infinity();
    for (auto i = 0uz; i < plainCount; ++i) { bestPlain = std::max(bestPlain, expectedValues[i]); }
    auto bestNonPlain = -std::numeric_limits<double>::infinity();
    for (auto i = plainCount; i < expectedValues.size(); ++i) {
        bestNonPlain = std::max(bestNonPlain, expectedValues[i]);
    }
    const auto bestValue = std::max(bestPlain, bestNonPlain);
    if (plainCount > 0U and bestPlain >= bestValue - eps) {
        odds.mutable_options(0)->set_best(true);
        odds.mutable_options(0)->set_reason(ODDS_REASON_LOWEST_BID);
    }
    for (auto i = plainCount; i < expectedValues.size() and static_cast<int>(i) < odds.options_size(); ++i) {
        if (expectedValues[i] >= bestValue - eps) {
            auto* option = odds.mutable_options(static_cast<int>(i));
            option->set_best(true);
            option->set_reason(
                option->key() == PREF_PASS and someoneBid ? ODDS_REASON_AUCTION_PASS : ODDS_REASON_EXPECTED_SCORE);
        }
    }
    return odds;
}

[[nodiscard]] inline auto evaluateWithoutTalonOdds(const Turn& turn) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[mySeat]);
    odds.set_stage(GameStage::WITHOUT_TALON);
    odds.set_measure(ODDS_MAKE_CONTRACT);

    const auto& ownBid = turn.bids[mySeat];
    const auto isMiserWt = ownBid == PREF_MISER_WT;
    const auto budget = makeBudget(turn, 1000ms);

    auto knowledge = Knowledge{};
    knowledge.known[mySeat] = turn.hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~turn.hand;

    auto rng = std::mt19937_64{turn.seed};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(turn.seat);

    auto miserMakes = 0;
    auto nineSums = std::array<std::array<double, 5>, 2>{};
    auto nineMakes = std::array<std::array<int, 5>, 2>{};
    auto samples = 0;

    while (not budget.isOver(samples)) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        position.seat = turn.forehand;
        if (isMiserWt) {
            solver.reset({.trump = NoSuit, .target = me, .maximizers = 7U & ~me});
            const auto tricks = miserTricks(solver, position);
            if (tricks == 0) { ++miserMakes; }
        } else {
            for (auto t = 0uz; t < std::size(Trumps); ++t) {
                solver.reset({.trump = Trumps[t], .target = me, .maximizers = me});
                const auto tricks = solver.solve(position);
                for (auto level = 9; level <= 10; ++level) {
                    const auto c = Contract{.level = level, .trump = Trumps[t]};
                    nineSums[static_cast<std::size_t>(level - 9)][t] += declaringValue(c, turn.seat, *layout, tricks);
                    if (tricks >= level) { ++nineMakes[static_cast<std::size_t>(level - 9)][t]; }
                }
            }
        }
        ++samples;
    }

    if (samples == 0) { return odds; }
    auto expectedValues = std::vector<double>{};
    if (isMiserWt) {
        addOption(odds, PREF_MISER_WT, roundPercent(miserMakes, samples), true);
        odds.mutable_options(0)->set_reason(ODDS_REASON_ONLY_CHOICE);
        return odds;
    }
    for (const auto bid : BidOrder) {
        if (not bidding::mayName(bid, PREF_NINE_WT, true)) { continue; }
        const auto c = parseContract(bid);
        const auto t = static_cast<std::size_t>(std::ranges::find(Trumps, c.trump) - Trumps.begin());
        const auto l = static_cast<std::size_t>(c.level - 9);
        addOption(odds, bid, roundPercent(nineMakes[l][t], samples), false);
        expectedValues.push_back(samples > 0 ? nineSums[l][t] / static_cast<double>(samples) : 0.0);
    }
    markBestOptions(odds, expectedValues);
    return odds;
}

[[nodiscard]] inline auto evaluateTalonPickingOdds(const Turn& turn, const Cards fixedDiscard) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[mySeat]);
    odds.set_stage(GameStage::TALON_PICKING);
    odds.set_measure(ODDS_MAKE_CONTRACT);

    const auto& ownBid = turn.bids[mySeat];
    auto allowed = std::vector<Contract>{};
    if (ownBid.starts_with(PREF_MIS)) {
        allowed.push_back({.level = Miser, .trump = NoSuit});
    } else {
        for (auto r = std::max(0, bidRank(ownBid)); r < static_cast<int>(std::size(BidOrder)); ++r) {
            if (isPlainContract(BidOrder[static_cast<std::size_t>(r)])) {
                allowed.push_back(parseContract(BidOrder[static_cast<std::size_t>(r)]));
            }
        }
    }

    auto knowledge = Knowledge{};
    knowledge.sizes = {10, 10, 10};
    knowledge.sizes[mySeat] = 0;
    knowledge.unknown = ~turn.hand;
    auto rng = std::mt19937_64{turn.seed};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(turn.seat);

    if (fixedDiscard != 0) {
        if (count(fixedDiscard) != 2 or (turn.hand & fixedDiscard) != fixedDiscard) { return odds; }
        for (const auto& cardName : toNames(fixedDiscard)) { odds.add_discard_cards(cardName); }
        const auto ten = turn.hand & ~fixedDiscard;
        const auto budget = makeBudget(turn, 500ms);
        auto trumpList = std::vector<int>{};
        const auto isMiser = ownBid.starts_with(PREF_MIS);
        if (isMiser) {
            trumpList.push_back(NoSuit);
        } else {
            for (const auto c : allowed) {
                if (not std::ranges::contains(trumpList, c.trump)) { trumpList.push_back(c.trump); }
            }
        }
        auto sums = std::vector<double>(allowed.size());
        auto makes = std::vector<int>(allowed.size());
        auto samples = 0;
        while (not budget.isOver(samples)) {
            const auto layout = sample(knowledge, rng);
            if (not layout) { break; }
            auto trumpTricks = std::array<int, 5>{};
            for (const auto trump : trumpList) {
                auto position = SolverPosition{};
                for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
                position.hands[mySeat] = ten;
                position.seat = turn.forehand;
                solver.reset({.trump = trump, .target = me, .maximizers = isMiser ? 7U & ~me : me});
                const auto tricks = isMiser ? miserTricks(solver, position) : solver.solve(position);
                const auto idx = static_cast<std::size_t>(std::ranges::find(Trumps, trump) - Trumps.begin());
                trumpTricks[idx] = tricks;
            }
            for (auto i = 0uz; i < allowed.size(); ++i) {
                const auto c = allowed[i];
                const auto idx = static_cast<std::size_t>(std::ranges::find(Trumps, c.trump) - Trumps.begin());
                const auto tricks = trumpTricks[idx];
                sums[i] += declaringValue(c, turn.seat, *layout, tricks);
                if (isDeclarerSuccess(c, tricks)) { ++makes[i]; }
            }
            ++samples;
        }
        if (samples == 0) { return odds; }
        auto expectedValues = std::vector<double>{};
        for (auto i = 0uz; i < allowed.size(); ++i) {
            addOption(odds, bidNameOf(allowed[i]), roundPercent(makes[i], samples), false);
            expectedValues.push_back(samples > 0 ? sums[i] / static_cast<double>(samples) : 0.0);
        }
        markBestOptions(odds, expectedValues);
        return odds;
    }

    // The trial of the talon (`Tuning::talonDeclare`): the options and the recommendation are those of the declaration
    // the bot makes (`planDeclaration`), the contracts valued on the deals of their best discard
    if (tuning.talonDeclare != 0.0 and not ownBid.starts_with(PREF_MIS)) {
        if (const auto group = planDeclaration(turn, allowed, makeBudget(turn, 1000ms))) {
            const auto won = parseContract(ownBid);
            const auto downThree = threeDownValue(won, turn.seat);
            const auto& action = group->actions.front();
            auto expectedValues = std::vector<double>{};
            for (auto i = 0uz; i < allowed.size(); ++i) {
                addOption(odds, bidNameOf(allowed[i]), roundPercent(group->contracts[i].makes, group->deals), false);
                expectedValues.push_back(group->contracts[i].value);
            }
            if (won.level >= 6) {
                addOption(odds, PREF_PASS, 0, false);
                expectedValues.push_back(downThree);
            }
            markBestOptions(odds, expectedValues);
            if (std::isfinite(action.declared) and downThree <= action.declared) {
                for (const auto& cardName : toNames(group->contracts[action.contract].discard)) {
                    odds.add_recommended_discard(cardName);
                }
                odds.set_recommended_discard_contract(std::string{bidNameOf(allowed[action.contract])});
            }
            for (auto& option : *odds.mutable_options()) {
                if (option.best()) {
                    option.set_reason(option.key() == PREF_PASS ? ODDS_REASON_DOWN_THREE : ODDS_REASON_DISCARD_SCORE);
                }
            }
            return odds;
        }
    }

    struct Candidate {
        Cards discard{};
        int trump{};
        bool miser{};
        std::vector<Contract> contracts;
        std::vector<double> sums;
        std::vector<int> makes;
    };
    auto candidates = std::vector<Candidate>{};
    const auto add = [&](const Cards discard, const int trump, const bool miser) {
        auto candidate
            = Candidate{.discard = discard, .trump = trump, .miser = miser, .contracts = {}, .sums = {}, .makes = {}};
        for (const auto contract : allowed) {
            if ((contract.level == Miser) == miser and (miser or contract.trump == trump)) {
                candidate.contracts.push_back(contract);
            }
        }
        candidate.sums.resize(candidate.contracts.size());
        candidate.makes.resize(candidate.contracts.size());
        if (not candidate.contracts.empty()) { candidates.push_back(std::move(candidate)); }
    };
    for (const auto trump : Trumps) {
        for (const auto discard : discardCandidates(turn.hand, trump, false, 4)) { add(discard, trump, false); }
    }
    // The misère's discards: the first that keeps it certain, as the bot discards (`decideTurn`), and the usual ones
    const auto miserDiscards = discardCandidates(turn.hand, NoSuit, true, 66);
    const auto certain = std::ranges::find_if(miserDiscards, [&](const Cards discard) {
        return count(turn.hand) == 12 and isCertainMiser(turn.hand & ~discard, turn.seat == turn.forehand);
    });
    if (certain != miserDiscards.end()) { add(*certain, NoSuit, true); }
    for (const auto discard : miserDiscards | std::views::take(6)) {
        if (certain == miserDiscards.end() or discard != *certain) { add(discard, NoSuit, true); }
    }

    const auto budget = makeBudget(turn, 1000ms);
    auto samples = 0;
    while (not candidates.empty() and not budget.isOver(samples)) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        for (auto& candidate : candidates) {
            auto position = SolverPosition{};
            for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
            position.hands[mySeat] = turn.hand & ~candidate.discard;
            position.seat = turn.forehand;
            solver.reset({.trump = candidate.trump, .target = me, .maximizers = candidate.miser ? 7U & ~me : me});
            const auto tricks = candidate.miser ? miserTricks(solver, position) : solver.solve(position);
            for (auto i = 0uz; i < candidate.contracts.size(); ++i) {
                candidate.sums[i] += declaringValue(candidate.contracts[i], turn.seat, *layout, tricks);
                if (isDeclarerSuccess(candidate.contracts[i], tricks)) { ++candidate.makes[i]; }
            }
        }
        ++samples;
    }

    if (samples == 0) { return odds; }

    auto bestValueByContract = std::vector<double>(allowed.size(), -std::numeric_limits<double>::infinity());
    auto bestMakesByContract = std::vector<int>(allowed.size(), 0);
    auto overallBestValue = -std::numeric_limits<double>::infinity();
    auto overallBestDiscard = Cards{};
    auto overallBestContract = 0uz;

    for (const auto& candidate : candidates) {
        for (auto i = 0uz; i < candidate.contracts.size(); ++i) {
            const auto cIdx
                = static_cast<std::size_t>(std::ranges::find(allowed, candidate.contracts[i]) - allowed.begin());
            const auto val = samples == 0 ? 0.0 : candidate.sums[i] / static_cast<double>(samples);
            if (val > bestValueByContract[cIdx]) {
                bestValueByContract[cIdx] = val;
                bestMakesByContract[cIdx] = candidate.makes[i];
            }
            if (val > overallBestValue) {
                overallBestValue = val;
                overallBestDiscard = candidate.discard;
                overallBestContract = cIdx;
            }
        }
    }

    const auto won = parseContract(ownBid);
    const auto downThree = threeDownValue(won, turn.seat);

    auto expectedValues = std::vector<double>{};
    for (auto i = 0uz; i < allowed.size(); ++i) {
        addOption(odds, bidNameOf(allowed[i]), roundPercent(bestMakesByContract[i], samples), false);
        expectedValues.push_back(bestValueByContract[i]);
    }
    if (won.level >= 6) {
        addOption(odds, PREF_PASS, 0, false);
        expectedValues.push_back(downThree);
    }
    markBestOptions(odds, expectedValues);
    if (overallBestDiscard != 0 and downThree <= overallBestValue) {
        for (const auto& cardName : toNames(overallBestDiscard)) { odds.add_recommended_discard(cardName); }
        odds.set_recommended_discard_contract(std::string{bidNameOf(allowed[overallBestContract])});
    }
    for (auto& option : *odds.mutable_options()) {
        if (option.best()) {
            option.set_reason(option.key() == PREF_PASS ? ODDS_REASON_DOWN_THREE : ODDS_REASON_DISCARD_SCORE);
        }
    }
    return odds;
}

[[nodiscard]] inline auto evaluateWhistingOdds(const Turn& turn) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[mySeat]);
    odds.set_stage(GameStage::WHISTING);

    const auto budget = makeBudget(turn, 1000ms);
    const auto forecast = forecastDefence(
        turn.hand, turn.seat, turn.declarer, turn.forehand, turn.contract, turn.talon, budget, turn.seed);
    const auto total = static_cast<int>(forecast.samples.size());
    const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
    const auto& partnerChoice = turn.whisting[partner];

    if (turn.contract.level == Miser or turn.contract.level == 10) {
        odds.set_measure(turn.contract.level == Miser ? ODDS_CATCH_AND_TRUST : ODDS_CHECK_AND_TRUST);
        if (total == 0) { return odds; }
        const auto partnerWhist = partnerChoice.empty() ? std::nullopt : std::optional{parseWhist(partnerChoice)};
        const auto score
            = trustValues(forecast, turn.contract, turn.seat, turn.declarer, partnerWhist, turn.trustCheck);
        auto setCount = 0;
        for (const auto& s : forecast.samples) {
            if (not isDeclarerSuccess(turn.contract, s.declarerTricks)) { ++setCount; }
        }
        const auto catchPct = roundPercent(setCount, total);
        const auto trustPct = total > 0 ? 100 - catchPct : 0;
        addOption(odds, PREF_WHIST, catchPct, false);
        addOption(odds, PREF_PASS, trustPct, false);
        markBestOptions(odds, {score[0], score[1]});
        return odds;
    }

    odds.set_measure(turn.canHalfWhist ? ODDS_WHIST_AND_HALF_WHIST : ODDS_WHIST_AND_PASS);
    if (total == 0) { return odds; }
    const auto partnerWhist = not turn.whisting[mySeat].empty() ? std::optional{Whist::HalfWhist}
        : partnerChoice.empty()                                 ? std::nullopt
                                                                : std::optional{parseWhist(partnerChoice)};
    const auto partnerIfWhist = partnerWhist == Whist::HalfWhist ? std::optional{Whist::Pass} : partnerWhist;

    auto whistOk = 0;
    auto altOk = 0;
    for (const auto& sample : forecast.samples) {
        const auto wOut
            = defenceSampleOutcome(sample, turn.contract, turn.seat, turn.declarer, Whist::Whist, partnerIfWhist);
        const auto wVal = values(wOut)[mySeat];
        if (wOut.dump[mySeat] == 0.0) { ++whistOk; }

        if (turn.canHalfWhist) {
            // As the recommendation (`halfWhistValue`) has it: a partner who would whist overrides the half-whist
            const auto hVal = halfWhistSampleValue(sample, turn.contract, turn.seat, turn.declarer);
            if (hVal >= wVal - 1e-9) { ++altOk; }
        } else {
            const auto pOut
                = defenceSampleOutcome(sample, turn.contract, turn.seat, turn.declarer, Whist::Pass, partnerWhist);
            if (values(pOut)[mySeat] >= wVal - 1e-9) { ++altOk; }
        }
    }

    // the same values as the bot's decision (`defenceChoices`), so that the option marked best is the one it takes
    const auto value
        = defenceChoices(forecast, turn.contract, turn.seat, turn.declarer, partnerWhist, turn.canHalfWhist);
    if (turn.canHalfWhist) {
        addOption(odds, PREF_WHIST, roundPercent(whistOk, total), false);
        addOption(odds, PREF_HALF_WHIST, roundPercent(altOk, total), false);
        markBestOptions(odds, {value.whist, value.half});
    } else {
        addOption(odds, PREF_WHIST, roundPercent(whistOk, total), false);
        addOption(odds, PREF_PASS, roundPercent(altOk, total), false);
        markBestOptions(odds, {value.whist, value.pass});
    }
    return odds;
}

[[nodiscard]] inline auto evaluateHowToPlayOdds(const Turn& turn) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[mySeat]);
    odds.set_stage(GameStage::HOW_TO_PLAY);
    odds.set_measure(ODDS_MEET_WHIST_OBLIGATION);

    if (turn.declarer < 0 or turn.declarer >= Seats or turn.seat == turn.declarer) { return odds; }
    const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
    const auto forecast = forecastOpenWhist(
        turn.hand,
        turn.seat,
        turn.declarer,
        turn.forehand,
        turn.contract,
        turn.talon,
        parseWhist(turn.whisting[partner]),
        makeBudget(turn, 500ms),
        turn.seed);
    if (forecast.samples == 0) { return odds; }
    const auto openBest = forecast.chooseOpen();
    addOption(odds, PREF_OPENLY, roundPercent(forecast.openOk, forecast.samples), openBest);
    addOption(odds, "Closed", roundPercent(forecast.closedOk, forecast.samples), not openBest);
    odds.mutable_options(openBest ? 0 : 1)
        ->set_reason(openBest ? ODDS_REASON_OPEN_ADVANTAGE : ODDS_REASON_CLOSED_DEFAULT);
    return odds;
}

[[nodiscard]] inline auto equivalentCandidateIndex(
    const int card, const Cards notGone, const std::vector<int>& candidates) -> std::size_t
{
    const auto suit = suitOf(card);
    auto inPlay = notGone & suitCards(suit);
    auto current = -1;
    while (inPlay != 0) {
        const auto top = highest(inPlay);
        inPlay &= ~bit(top);
        if (const auto it = std::ranges::find(candidates, top); it != candidates.end()) {
            current = static_cast<int>(it - candidates.begin());
        }
        if (top == card) { return current >= 0 ? static_cast<std::size_t>(current) : 0uz; }
    }
    return 0uz;
}

[[nodiscard]] inline auto evaluatePlayOdds(const Turn& turn) -> DecisionOdds
{
    using namespace std::chrono_literals;
    auto odds = DecisionOdds{};
    const auto mySeat = static_cast<std::size_t>(turn.seat);
    odds.set_player_id(turn.ids[static_cast<std::size_t>(turn.toMove)]);
    odds.set_stage(GameStage::PLAYING);

    if (turn.legal == 0) { return odds; }

    const auto& play = turn.play;
    const auto contract = play.stakes.contract;
    const auto isAllPass = contract.level == AllPass;
    const auto isMiser = contract.level == Miser;
    const auto isDeclarer = not isAllPass and play.seat == play.stakes.declarer;
    const auto isWhister = not isAllPass and not isDeclarer and play.stakes.whist[mySeat] == Whist::Whist;
    const auto bothWhist = not isAllPass
        and not isMiser
        and contract.level != 10
        and play.stakes.whist[static_cast<std::size_t>((play.stakes.declarer + 1) % Seats)] == Whist::Whist
        and play.stakes.whist[static_cast<std::size_t>((play.stakes.declarer + 2) % Seats)] == Whist::Whist;
    const auto hasWhistObligation = isWhister
        and not isMiser
        and contract.level != 10
        and not(bothWhist
                and (contract.level == 8 or contract.level == 9)
                and mySeat == static_cast<std::size_t>((play.stakes.declarer + 1) % Seats));

    if (isAllPass) {
        odds.set_measure(ODDS_NON_NEGATIVE_ALL_PASS);
    } else if (isDeclarer) {
        odds.set_measure(isMiser ? ODDS_TAKE_ZERO_TRICKS : ODDS_MAKE_CONTRACT);
    } else if (not hasWhistObligation) {
        odds.set_measure(ODDS_SET_DECLARER);
    } else {
        odds.set_measure(ODDS_MEET_WHIST_OBLIGATION);
    }

    const auto candidates = distinctCards(turn.legal, ~play.gone);
    const auto budget = makeBudget(turn, 500ms);
    auto rng = std::mt19937_64{turn.seed};
    auto& solver = thisThreadSolver();
    auto scores = std::vector<double>(candidates.size());
    auto successes = std::vector<int>(candidates.size());

    const auto& k = play.knowledge;
    const auto known = std::ranges::all_of(std::views::iota(0, Seats), [&](const int s) {
        return count(k.known[static_cast<std::size_t>(s)]) == k.sizes[static_cast<std::size_t>(s)];
    });
    const auto once = known and not(isAllPass and play.position.trickNo == 0);
    const auto target = isAllPass ? play.position.seat : play.stakes.declarer;

    auto samples = 0;
    // The early defence (`bot_defence.hpp`, off by default) of a defender whose cards are open: the card it plays is
    // chosen by this same search, so the odds are those of the policy and not of the sampled deals. Its measure is the
    // one of the sampled branch below (the settlement of the seat, the chance that the seat gets what it wants).
    auto searched = false;
    if (const auto limits = defenceLimits(); limits and not isAllPass and not isDeclarer and not bothWhist) {
        auto measure = DefenceMeasure{};
        const auto d = static_cast<std::size_t>(play.stakes.declarer);
        const auto a = (d + 1) % Seats;
        const auto b = (d + 2) % Seats;
        for (auto t = 0; t <= Tricks; ++t) {
            auto fullTricks = play.taken;
            fullTricks[d] = t;
            fullTricks[a] += std::max(0, Tricks - t - fullTricks[a] - fullTricks[b]);
            const auto out = contractOutcome(contract, play.stakes.declarer, play.stakes.whist, fullTricks);
            const auto i = static_cast<std::size_t>(t);
            measure.value[i] = values(out)[mySeat];
            measure.good[i] = not hasWhistObligation ? not isDeclarerSuccess(contract, t) : out.dump[mySeat] == 0.0;
        }
        // every card is searched at every level: the options are compared with one another
        auto all = *limits;
        all.topCards = 0;
        const auto found = searchDefence(play, turn.legal, measure, budget, all);
        if (found and found->candidates == candidates) {
            constexpr auto Scale = 1000;
            for (auto i = 0uz; i < candidates.size(); ++i) {
                scores[i] = found->value[i] * Scale;
                successes[i] = static_cast<int>(std::lround(found->good[i] * Scale));
            }
            samples = Scale;
            searched = true;
        }
    }
    for (auto attempts = 0; not searched
         and not(once and samples == 1)
         and not budget.isOver(samples)
         and attempts < budget.maxSamples * 4;
         ++attempts) {
        const auto layout = sample(play.knowledge, rng);
        if (not layout) { continue; }
        auto position = play.position;
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        auto rules = solverRules(play.stakes, play.position.seat, play.forehand);
        if (rules.allPass and position.trickNo == 0 and (*layout)[Rest] != 0) {
            rules.talonSuits[1] = suitOf(lowest((*layout)[Rest]));
        }
        solver.reset(rules);
        const auto before = play.taken[static_cast<std::size_t>(target)];
        // an all-pass deal is played by each seat for itself, as the bot plays it (`chooseAllPassCard`)
        const auto rolloutValues = isAllPass and tuning.allPassRollout != 0.0
            ? allPassCardValues(play, *layout, candidates)
            : std::vector<double>{};
        auto sampleScores = std::vector<double>(candidates.size());
        auto sampleSuccesses = std::vector<int>(candidates.size());
        auto complete = true;
        for (auto i = 0uz; i < candidates.size(); ++i) {
            auto ok = false;
            if (isAllPass) {
                sampleScores[i] = rolloutValues.empty()
                    ? dealValue(
                          play.stakes,
                          play.position.seat,
                          play.taken,
                          before + solver.solveAfter(position, candidates[i], Tricks - before))
                    : rolloutValues[i];
                ok = sampleScores[i] >= 0.0;
            } else {
                auto fullTricks = play.taken;
                if (bothWhist) {
                    // Only two whisters' settlements depend on individual defensive winners.
                    auto next = position;
                    static_cast<void>(solver.play(next, candidates[i]));
                    if (next.played == 0) { ++fullTricks[static_cast<std::size_t>(next.seat)]; }
                    const auto cancelled = [&] {
                        return std::chrono::steady_clock::now() >= budget.deadline
                            or (budget.serial and budget.serial->load(std::memory_order_relaxed) != budget.expected);
                    };
                    const auto line = solver.optimalLine(next, 1000000, cancelled);
                    if (not line) {
                        complete = false;
                        break;
                    }
                    for (auto s = 0uz; s < Seats; ++s) { fullTricks[s] += (*line)[s]; }
                } else {
                    const auto tricks = before
                        + (isMiser ? miserTricksAfter(solver, position, candidates[i])
                                   : solver.solveAfter(position, candidates[i], Tricks - before));
                    const auto d = static_cast<std::size_t>(play.stakes.declarer);
                    const auto a = (d + 1) % Seats;
                    const auto b = (d + 2) % Seats;
                    fullTricks[d] = tricks;
                    // For these contracts only the defenders' combined total affects settlement.
                    fullTricks[a] += std::max(0, Tricks - tricks - fullTricks[a] - fullTricks[b]);
                }
                const auto out = contractOutcome(contract, play.stakes.declarer, play.stakes.whist, fullTricks);
                sampleScores[i] = values(out)[mySeat];
                const auto tricks = fullTricks[static_cast<std::size_t>(play.stakes.declarer)];
                if (isDeclarer) {
                    ok = isDeclarerSuccess(contract, tricks);
                } else if (not hasWhistObligation) {
                    ok = not isDeclarerSuccess(contract, tricks);
                } else {
                    ok = out.dump[mySeat] == 0.0;
                }
            }
            sampleSuccesses[i] = ok ? 1 : 0;
        }
        if (not complete) { break; }
        for (auto i = 0uz; i < candidates.size(); ++i) {
            scores[i] += sampleScores[i];
            successes[i] += sampleSuccesses[i];
        }
        ++samples;
    }

    if (samples == 0) { return odds; }
    auto expectedValues = std::vector<double>{};
    for (auto m = turn.legal; m != 0; m &= m - 1) {
        const auto card = lowest(m);
        const auto cIdx = equivalentCandidateIndex(card, ~play.gone, candidates);
        addOption(odds, decode(card), roundPercent(successes[cIdx], samples), false);
        expectedValues.push_back(samples > 0 ? scores[cIdx] / static_cast<double>(samples) : 0.0);
    }
    markBestOptions(odds, expectedValues);
    if (odds.options_size() == 1 and odds.options(0).best()) {
        odds.mutable_options(0)->set_reason(ODDS_REASON_ONLY_CHOICE);
    }
    return odds;
}

} // namespace detail

[[nodiscard]] inline auto evaluateDecisionOdds(const Turn& turn, const Cards fixedDiscard = 0) -> DecisionOdds
{
    if (turn.stage == GameStage::BIDDING) { return detail::evaluateBiddingOdds(turn); }
    if (turn.stage == GameStage::WITHOUT_TALON) { return detail::evaluateWithoutTalonOdds(turn); }
    if (turn.stage == GameStage::TALON_PICKING) { return detail::evaluateTalonPickingOdds(turn, fixedDiscard); }
    if (turn.stage == GameStage::WHISTING) { return detail::evaluateWhistingOdds(turn); }
    if (turn.stage == GameStage::HOW_TO_PLAY) { return detail::evaluateHowToPlayOdds(turn); }
    if (turn.stage == GameStage::PLAYING) { return detail::evaluatePlayOdds(turn); }
    return {};
}

} // namespace pref::bot
