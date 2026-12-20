// SPDX-License-Identifier: AGPL-3.0-only
// A bid and a declaration valued as one decision. What a bid is worth is what its declarer makes of it once the talon
// is seen, and they see the talon, not the hands of the others:
//
//     E over the talons [ max over the actions ( E over the hidden hands [ score | the talon seen ] ) ]
//
// The actions are the declarations (a discard and a contract: any plain contract from the one won up, in any strain)
// and going down three (`threeDownValue`, exact for the level won). The maximum is taken inside the average over the
// talons and outside the average over the hidden hands. Never per fully known deal, which would choose the contract and
// the discard knowing the cards of the others; and never once outside everything, which would ignore that the declarer
// chooses after the talon.
//
// The work is bounded at every level (`TalonLimits`, clamped to the hard caps below). A group is one talon: the talons
// drawn for a bid (`estimateAuction`), or the one talon seen (`estimateDeclaration`).
//   - screening: a few hidden deals value every candidate discard cheaply, and the best candidates of each bid step
//     are shortlisted (`shortlist`);
//   - finalists: the shortlist is valued on more hidden deals, none of the screening ones (a candidate chosen for its
//     score on some deals and valued on the same ones would be flattered by them).
// Every candidate of a group is valued on the same hidden deals, and every bid step on the same groups. A hidden deal
// that isn't done for every finalist when the work is cancelled or capped is dropped, and so is a group with fewer than
// `minInner` deals (an auction counts whole groups only): the options are never valued on different deals. The helper
// answers `nullopt` when it has too little to say, and its callers keep their own estimate then.
//
// The bids of an auction that starts at six are valued here (`Tuning::talonAuction`); the declaration is only when
// `Tuning::talonDeclare` asks for it.
#pragma once

#include "bot.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace pref::bot {

// The hard caps of the work: whatever a trial asks for, the limits are clamped to them
inline constexpr auto MaxTalonGroups = 64; // talons for a bid
inline constexpr auto MaxTalonScreen = 8; // hidden deals that screen the discards of a talon
inline constexpr auto MaxTalonInner = 48; // hidden deals that value the finalists of a talon
inline constexpr auto MaxTalonFinalists = 12;
inline constexpr auto MaxTalonDiscards = 6; // candidate discards of a strain
inline constexpr auto MaxTalonSolves = 20000; // exact searches of one estimate

// The levels a plain contract has: 6 to 10
inline constexpr auto TalonLevels = 5uz;

// The work of one estimate. The defaults are those of an auction; a declaration has `declarationLimits`.
struct TalonLimits {
    int outer = 12; // talons drawn (groups)
    int screen = 2; // hidden deals of the screening of a talon
    int inner = 6; // hidden deals of the finalists of a talon, none of the screening ones
    int finalists = 4; // candidates kept after the screening, at least the best of each bid step
    int discards = 3; // candidate discards of each strain
    int minGroups = 4; // fewer groups than this say nothing
    int minInner = 6; // the hidden deals a group needs to count; all of `inner` makes a group count only when whole
    int solves = 4000; // exact searches in all
};

[[nodiscard]] inline auto clampedLimits(TalonLimits limits) -> TalonLimits
{
    limits.outer = std::clamp(limits.outer, 1, MaxTalonGroups);
    limits.screen = std::clamp(limits.screen, 1, MaxTalonScreen);
    limits.inner = std::clamp(limits.inner, 1, MaxTalonInner);
    limits.finalists = std::clamp(limits.finalists, 1, MaxTalonFinalists);
    limits.discards = std::clamp(limits.discards, 1, MaxTalonDiscards);
    limits.minGroups = std::clamp(limits.minGroups, 1, limits.outer);
    limits.minInner = std::clamp(limits.minInner, 1, limits.inner);
    limits.solves = std::clamp(limits.solves, 1, MaxTalonSolves);
    return limits;
}

// A number of the tuning as a count, which the limits clamp further
[[nodiscard]] inline auto asCount(const double value) -> int
{ return static_cast<int>(std::clamp(value, 0.0, 1000.0)); }

// The limits of a bid (`estimateAuction`). A test or the arena (`samples`) fixes the work: no more talons than that,
// all of them done. Otherwise the groups that the time allows count, four at least.
[[nodiscard]] inline auto auctionLimits(const std::optional<int>& samples) -> TalonLimits
{
    auto limits = TalonLimits{};
    limits.outer = asCount(tuning.talonOuter);
    limits.inner = asCount(tuning.talonInner);
    limits.finalists = asCount(tuning.talonFinalists);
    limits.minInner = limits.inner;
    if (samples) {
        limits.outer = std::min(limits.outer, std::max(1, *samples));
        limits.minGroups = limits.outer;
    }
    return clampedLimits(limits);
}

// The limits of the declaration of the one talon seen (`estimateDeclaration`): more deals for the few finalists
[[nodiscard]] inline auto declarationLimits(const std::optional<int>& samples) -> TalonLimits
{
    auto limits = TalonLimits{};
    limits.outer = 1;
    limits.screen = 4;
    limits.inner = 32;
    limits.finalists = 6;
    limits.discards = 4;
    limits.minGroups = 1;
    limits.minInner = 8;
    if (samples) {
        limits.inner = std::clamp(*samples, 1, limits.inner);
        limits.screen = std::clamp(*samples / 4, 1, limits.screen);
        limits.minInner = limits.inner;
    }
    return clampedLimits(limits);
}

// What going down three is worth to the declarer who won the bid `won`: the dump takes three tricks of the contract,
// and nobody plays. Nothing for a bid that isn't a contract.
[[nodiscard]] inline auto threeDownValue(const Contract won, const int seat) -> double
{
    if (won.level < 6) { return -std::numeric_limits<double>::infinity(); }
    auto tricks = std::array<int, Seats>{};
    tricks[static_cast<std::size_t>(seat)] = won.level - 3;
    return values(contractOutcome(won, seat, {}, tricks, true))[static_cast<std::size_t>(seat)];
}

// The best action of a talon for the bid whose place in the ladder is `from`: the declarations of the contracts from
// there on (`declared[i]`: the value of the best discard of the contract `i`, minus infinity when none was valued), or
// going down three, which is chosen only when it is worth more (a tie is declared, as the declarer does).
struct TalonAction {
    double value = -std::numeric_limits<double>::infinity(); // of the best action
    double declared = -std::numeric_limits<double>::infinity(); // of the best declaration
    std::size_t contract{}; // the place in the ladder of the best declaration
    bool threeDown{}; // going down three is better than any declaration
};

[[nodiscard]] inline auto bestAction(
    const std::vector<double>& declared, const std::size_t from, const double threeDown) -> TalonAction
{
    auto action = TalonAction{};
    action.contract = from;
    for (auto i = from; i < std::size(declared); ++i) {
        if (declared[i] > action.declared) {
            action.declared = declared[i];
            action.contract = i;
        }
    }
    action.value = action.declared;
    if (threeDown > action.declared) {
        action.value = threeDown;
        action.threeDown = true;
    }
    return action;
}

// The candidates to value on more deals, from their screening scores (`scores[step][candidate]`, minus infinity for a
// candidate that has no contract at the step): the best candidate of every step, always (a step without one would have
// no value) up to `hard`, then the next best of each step in turn up to `cap` (or `hard`, if that is less). A tie goes
// to the earlier candidate.
[[nodiscard]] inline auto shortlist(
    const std::vector<std::vector<double>>& scores, const std::size_t cap, const std::size_t hard)
    -> std::vector<std::size_t>
{
    auto chosen = std::vector<std::size_t>{};
    auto orders = std::vector<std::vector<std::size_t>>{};
    for (const auto& row : scores) {
        auto order = std::vector<std::size_t>(std::size(row));
        std::iota(order.begin(), order.end(), 0uz);
        std::ranges::stable_sort(order, [&](const std::size_t a, const std::size_t b) { return row[a] > row[b]; });
        orders.push_back(std::move(order));
    }
    const auto take = [&](const std::size_t step, const std::size_t place, const std::size_t limit) {
        if (place >= std::size(orders[step]) or std::size(chosen) >= limit) { return; }
        const auto candidate = orders[step][place];
        if (std::isfinite(scores[step][candidate]) and not std::ranges::contains(chosen, candidate)) {
            chosen.push_back(candidate);
        }
    };
    const auto candidates = std::empty(scores) ? 0uz : std::size(scores.front());
    const auto limit = std::min(cap, hard);
    for (auto step = 0uz; step < std::size(orders); ++step) { take(step, 0, hard); }
    for (auto place = 1uz; std::size(chosen) < limit and place < candidates; ++place) {
        for (auto step = 0uz; step < std::size(orders); ++step) { take(step, place, limit); }
    }
    return chosen;
}

// What a candidate discard did in one group
struct TalonChoice {
    double value = -std::numeric_limits<double>::infinity(); // of the best discard of a contract, on the deals
    Cards discard{};
    int makes{}; // the deals in which the contract was made
};

// One talon valued: what each contract of the ladder is worth with its best finalist discard, and the best action of
// each bid step
struct TalonGroup {
    int deals{}; // the hidden deals every finalist was valued on
    std::vector<TalonChoice> contracts; // by place in the ladder
    std::vector<TalonAction> actions; // by bid step
};

// The question: who decides, the contracts there are, and what is valued
struct TalonProblem {
    int seat{};
    int forehand{};
    std::vector<Contract> ladder; // the plain contracts from the lowest bid step on, in the order of the auction
    std::vector<std::size_t> steps; // the bids valued: their places in the ladder (a bid allows the contracts from it)
    std::vector<Claim> claims; // what the bids of the others tell of their cards
};

// The answer of an auction: averages over the groups (`add` sums, `finish` divides)
struct TalonEstimate {
    std::vector<double> steps; // by bid step: the best action
    std::vector<double> contracts; // by place in the ladder: the best declaration, which is the average of maxima
    int groups{};
    int solves{};

    auto add(const TalonGroup& group) -> void
    {
        if (std::empty(steps)) { steps.assign(std::size(group.actions), 0.0); }
        if (std::empty(contracts)) { contracts.assign(std::size(group.contracts), 0.0); }
        for (auto i = 0uz; i < std::size(steps); ++i) { steps[i] += group.actions[i].value; }
        for (auto i = 0uz; i < std::size(contracts); ++i) { contracts[i] += group.contracts[i].value; }
        ++groups;
    }

    auto finish() -> void
    {
        if (groups == 0) { return; }
        for (auto& value : steps) { value /= groups; }
        for (auto& value : contracts) { value /= groups; }
    }
};

// Whether the work is no longer wanted: the time is over, or the turn has moved on. Unlike `Budget::isOver` it has no
// minimum of samples: the helper has its own minimum of groups and a fallback.
[[nodiscard]] inline auto isCancelled(const Budget& budget) -> bool
{
    if (budget.serial != nullptr and budget.serial->load(std::memory_order_relaxed) != budget.expected) { return true; }
    return std::chrono::steady_clock::now() >= budget.deadline;
}

namespace detail {

// What a candidate gets from one hidden deal: the value of each level of its strain, and whether it was made
struct DealResult {
    std::array<double, TalonLevels> worth{};
    std::array<int, TalonLevels> made{};
};

[[nodiscard]] inline auto playDeal(
    Solver& solver,
    const Cards twelve,
    const Layout& layout,
    const int seat,
    const int forehand,
    const int trump,
    const Cards discard,
    const std::function<bool()>& cancelled) -> std::optional<DealResult>
{
    auto position = SolverPosition{};
    for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
    position.hands[static_cast<std::size_t>(seat)] = twelve & ~discard;
    position.seat = forehand;
    const auto me = 1U << static_cast<unsigned>(seat);
    solver.reset({.trump = trump, .target = me, .maximizers = me});
    const auto tricks = solver.runChecked(
        std::numeric_limits<std::uint64_t>::max(), cancelled, [&] { return solver.solve(position); });
    if (not tricks) { return std::nullopt; }
    auto result = DealResult{};
    for (auto level = 6; level <= 10; ++level) {
        const auto at = static_cast<std::size_t>(level - 6);
        result.worth[at] = declaringValue({.level = level, .trump = trump}, seat, layout, *tricks);
        result.made[at] = *tricks >= level ? 1 : 0;
    }
    return result;
}

// One talon, valued by screening and finalists. `solves` counts the searches done (and is capped by the limits).
// Nothing when it was cancelled or capped before the group had its deals.
[[nodiscard]] inline auto evaluateGroup(
    const TalonProblem& problem,
    const TalonLimits& limits,
    const Cards twelve,
    std::mt19937_64& rng,
    const std::function<bool()>& cancelled,
    int& solves,
    const bool allStrains = false) -> std::optional<TalonGroup>
{
    const auto& ladder = problem.ladder;
    if (std::empty(ladder) or std::empty(problem.steps) or count(twelve) != 12) { return std::nullopt; }
    const auto lowestStep = *std::ranges::min_element(problem.steps);

    struct Candidate {
        Cards discard{};
        int trump{};
        std::array<double, TalonLevels> screened{}; // the values of the levels, summed over the screening deals
        std::array<double, TalonLevels> sums{}; // and over the deals of the finalists
        std::array<int, TalonLevels> made{};
    };
    auto candidates = std::vector<Candidate>{};
    for (const auto trump : Trumps) {
        auto wanted = false;
        for (auto i = lowestStep; i < std::size(ladder); ++i) { wanted = wanted or ladder[i].trump == trump; }
        if (not wanted) { continue; }
        for (const auto discard : discardCandidates(twelve, trump, false, static_cast<std::size_t>(limits.discards))) {
            candidates.push_back({.discard = discard, .trump = trump, .screened = {}, .sums = {}, .made = {}});
        }
    }
    if (std::empty(candidates)) { return std::nullopt; }

    // the others' cards: the hands of the two others, as the declaration of the one talon is made in
    // `chooseDeclaration`
    auto knowledge = Knowledge{};
    knowledge.sizes = {10, 10, 10};
    knowledge.sizes[static_cast<std::size_t>(problem.seat)] = 0;
    knowledge.unknown = ~twelve;
    knowledge.claims = problem.claims;
    auto& solver = thisThreadSolver();

    // screening: every candidate on a few deals, to shortlist them
    const auto cap = static_cast<std::size_t>(limits.finalists);
    auto finalists = std::vector<std::size_t>{};
    if (std::size(candidates) <= cap) {
        finalists.resize(std::size(candidates));
        std::iota(finalists.begin(), finalists.end(), 0uz);
    } else {
        for (auto n = 0; n < limits.screen; ++n) {
            if (solves + static_cast<int>(std::size(candidates)) > limits.solves) { return std::nullopt; }
            const auto layout = sample(knowledge, rng);
            if (not layout) { return std::nullopt; }
            for (auto& candidate : candidates) {
                const auto deal = playDeal(
                    solver,
                    twelve,
                    *layout,
                    problem.seat,
                    problem.forehand,
                    candidate.trump,
                    candidate.discard,
                    cancelled);
                ++solves;
                if (not deal) { return std::nullopt; }
                for (auto at = 0uz; at < TalonLevels; ++at) { candidate.screened[at] += deal->worth[at]; }
            }
        }
        // the screening score of a candidate at a step: its best contract that the step allows
        auto scores = std::vector<std::vector<double>>{};
        for (const auto step : problem.steps) {
            auto row = std::vector<double>(std::size(candidates), -std::numeric_limits<double>::infinity());
            for (auto i = 0uz; i < std::size(candidates); ++i) {
                for (auto c = step; c < std::size(ladder); ++c) {
                    if (ladder[c].trump != candidates[i].trump or ladder[c].level < 6 or ladder[c].level > 10) {
                        continue;
                    }
                    const auto at = static_cast<std::size_t>(ladder[c].level - 6);
                    row[i] = std::max(row[i], candidates[i].screened[at] / limits.screen);
                }
            }
            scores.push_back(std::move(row));
        }
        if (allStrains) {
            // Declaration odds must not present an unevaluated strain as a failed contract.
            for (const auto trump : Trumps) {
                auto row = std::vector<double>(candidates.size(), -std::numeric_limits<double>::infinity());
                for (auto i = 0uz; i < candidates.size(); ++i) {
                    if (candidates[i].trump != trump) { continue; }
                    for (const auto contract : ladder) {
                        if (contract.trump == trump and contract.level >= 6 and contract.level <= 10) {
                            row[i] = std::max(
                                row[i], candidates[i].screened[static_cast<std::size_t>(contract.level - 6)]);
                        }
                    }
                }
                scores.push_back(std::move(row));
            }
        }
        finalists = shortlist(scores, cap, static_cast<std::size_t>(MaxTalonFinalists));
    }
    if (std::empty(finalists)) { return std::nullopt; }

    // the finalists: more deals, which are all done for every finalist or not counted
    auto deals = 0;
    while (deals < limits.inner) {
        if (solves + static_cast<int>(std::size(finalists)) > limits.solves) { break; }
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto results = std::vector<DealResult>{};
        for (const auto f : finalists) {
            const auto& candidate = candidates[f];
            const auto deal = playDeal(
                solver, twelve, *layout, problem.seat, problem.forehand, candidate.trump, candidate.discard, cancelled);
            ++solves;
            if (not deal) { break; }
            results.push_back(*deal);
        }
        if (std::size(results) < std::size(finalists)) { break; }
        for (auto k = 0uz; k < std::size(finalists); ++k) {
            auto& candidate = candidates[finalists[k]];
            for (auto at = 0uz; at < TalonLevels; ++at) {
                candidate.sums[at] += results[k].worth[at];
                candidate.made[at] += results[k].made[at];
            }
        }
        ++deals;
    }
    if (deals < limits.minInner) { return std::nullopt; }

    // every contract of the ladder with its best finalist discard, and the best action of each bid step
    auto group = TalonGroup{.deals = deals, .contracts = {}, .actions = {}};
    group.contracts.assign(std::size(ladder), TalonChoice{});
    for (const auto f : finalists) {
        const auto& candidate = candidates[f];
        for (auto i = 0uz; i < std::size(ladder); ++i) {
            if (ladder[i].trump != candidate.trump or ladder[i].level < 6 or ladder[i].level > 10) { continue; }
            const auto at = static_cast<std::size_t>(ladder[i].level - 6);
            const auto value = candidate.sums[at] / deals;
            if (value > group.contracts[i].value) {
                group.contracts[i] = {.value = value, .discard = candidate.discard, .makes = candidate.made[at]};
            }
        }
    }
    auto declared = std::vector<double>{};
    for (const auto& choice : group.contracts) { declared.push_back(choice.value); }
    for (const auto step : problem.steps) {
        group.actions.push_back(bestAction(declared, step, threeDownValue(ladder[step], problem.seat)));
    }
    return group;
}

} // namespace detail

// What the bids of an auction are worth with the talon unseen: the hand has ten cards, the talons are drawn as the
// forecast of the bids draws them (the claims of the bids weigh the layouts), and each is valued by a group. Nothing
// when fewer than `minGroups` whole groups were done in the time and the work allowed.
[[nodiscard]] inline auto estimateAuction(
    const Cards hand,
    const TalonProblem& problem,
    const TalonLimits& wanted,
    const Budget& budget,
    const std::uint64_t seed) -> std::optional<TalonEstimate>
{
    const auto limits = clampedLimits(wanted);
    if (count(hand) != Tricks or std::empty(problem.ladder) or std::empty(problem.steps)) { return std::nullopt; }
    auto knowledge = Knowledge{};
    knowledge.claims = problem.claims;
    knowledge.known[static_cast<std::size_t>(problem.seat)] = hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~hand;
    auto rng = std::mt19937_64{seed ^ 0x74616c6f6eULL};
    const auto cancelled = std::function<bool()>{[&budget] { return isCancelled(budget); }};
    auto estimate = TalonEstimate{};
    auto solves = 0;
    for (auto g = 0; g < limits.outer and solves < limits.solves and not cancelled(); ++g) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        const auto group = detail::evaluateGroup(problem, limits, hand | (*layout)[Rest], rng, cancelled, solves);
        if (not group) { break; }
        estimate.add(*group);
    }
    estimate.solves = solves;
    if (estimate.groups < limits.minGroups) { return std::nullopt; }
    estimate.finish();
    return estimate;
}

// The declaration of a declarer who has taken the talon: `twelve` is their hand, and the one group is the talon seen.
// Nothing when too few deals were done.
[[nodiscard]] inline auto estimateDeclaration(
    const Cards twelve,
    const TalonProblem& problem,
    const TalonLimits& wanted,
    const Budget& budget,
    const std::uint64_t seed) -> std::optional<TalonGroup>
{
    const auto limits = clampedLimits(wanted);
    auto rng = std::mt19937_64{seed ^ 0x74616c6f6eULL};
    const auto cancelled = std::function<bool()>{[&budget] { return isCancelled(budget); }};
    auto solves = 0;
    return detail::evaluateGroup(problem, limits, twelve, rng, cancelled, solves, true);
}

} // namespace pref::bot
