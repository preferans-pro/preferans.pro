// SPDX-License-Identifier: AGPL-3.0-only
// The practice bots: every decision is taken by dealing the cards the bot doesn't see in many ways that agree with
// what it knows, playing each such deal out exactly (`Solver`), and choosing what is worth the most on average, in
// whists of the final settlement (`values`).
#pragma once

#include "bot_layout.hpp"
#include "bot_rules.hpp"
#include "bot_solver.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <string>
#include <vector>

namespace pref::bot {

// How long a decision may take: until the deadline, and no more than so many sampled deals (a test sets only these,
// to be repeatable)
struct Budget {
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    int maxSamples = 400;
    int minSamples = 6; // even when the time is short
    // the decision is no longer wanted once this changes from `expected` (the turn has changed): it stops at once
    const std::atomic<std::uint64_t>* serial{};
    std::uint64_t expected{};

    [[nodiscard]] auto isOver(const int samples) const -> bool
    {
        if (samples >= maxSamples) { return true; }
        if (serial != nullptr and serial->load(std::memory_order_relaxed) != expected) { return true; }
        return samples >= minSamples and std::chrono::steady_clock::now() >= deadline;
    }
};

// The judgement calls of the bots, which the arena measures (`test_arena.cpp`, "[.arena-tune]"). The server never
// changes them: a thread starts with these values, and only the arena sets others, for the decisions of one engine.
struct Tuning {
    double withoutMargin = 2.0; // the gain over the best bid with the talon that a bid without it must show
    double allPassChance = 0.5; // that a pass ends in an all-pass deal, when nobody has bid yet
    double bidSlack = 2.5; // a bidder of a contract has the strength of its level less this
    double declarerSlack = 1.5; // the declarer has the strength of the contract less this
    double whistShift = 0.0; // added to the strength a defender needs to whist
    double miserExact = 1.0; // 0: a misère declarer's tricks counted only up to `MiserCap`, as the bots once did
    // The likelihood of a deal that breaks a claim of a bid or a declaration, against 1 for one that keeps to them all
    // (`sample`): about 1 in 200 is let through, so that no claim is a sure thing, which a bluff or a careless bid
    // would make wrong, without polluting rare strong declarations. 0 makes the claims hard, as the rejection once did.
    double claimFloor = 0.005;
};
inline thread_local auto tuning = Tuning{};

// Roughly how many tricks a hand takes with `trump`: the high cards that win, and the long trumps. What a player who
// bid or declared a contract must about have: a deal of the others' cards has to agree with it.
[[nodiscard]] inline auto strength(const Cards hand, const int trump) -> double
{
    auto result = 0.0;
    for (auto suit = 0; suit < 4; ++suit) {
        const auto cards = hand & suitCards(suit);
        const auto length = count(cards);
        const auto has = [&](const int rank) { return (cards & bit(suit * 8 + rank)) != 0; };
        const auto ace = has(7);
        const auto king = has(6);
        const auto queen = has(5);
        auto tricks = 0.0;
        if (ace) { tricks += 1.0; }
        if (king and length >= 2) { tricks += ace ? 1.0 : 0.6; }
        if (queen and length >= 3) { tricks += ace and king ? 1.0 : 0.4; }
        if (suit == trump) {
            tricks += std::max(0, length - 3); // the long trumps
        } else if (trump < 0 and ace and king) {
            tricks += std::max(0, length - 4) * 0.7; // a long suit with no trump
        }
        result += std::min(tricks, static_cast<double>(length));
    }
    return result;
}

// What a seat's bid or declaration tells of its cards: their strength for a contract (with the cards it has played
// already). Soft evidence: `sample` prefers the deals that keep to it, and doesn't rule the others out.
struct Claim {
    int seat{};
    int trump = NoSuit;
    double atLeast{};
    Cards played{}; // add to the hand dealt to the seat
    // The strength is that of the best strain, whatever `trump` says. The bots bid the cheapest step of the auction, so
    // the suit a bid names is only the next rung and tells nothing of the cards in it; the contract is named in the
    // declaration, whose claim keeps its suit.
    bool anyStrain = false;
};

// What a seat knows about where the cards are, for dealing the others: the slots are the three hands and the rest (the
// closed talon, or the discards the seat hasn't seen)
inline constexpr auto Rest = 3;
struct Knowledge {
    std::array<Cards, Seats> known{}; // in the hands for sure
    std::array<int, Seats> sizes{}; // the cards in the hands now
    int restSize{};
    Cards unknown{}; // to be dealt to the hands, `known` aside, and to the rest
    std::array<Cards, 4> excluded{}; // of `unknown`, the cards a slot can't have (a void suit; the talon of a contract)
    std::vector<Claim> claims; // what the bids tell: soft evidence, which the deals keep to more often than not
};

using Layout = std::array<Cards, 4>;

// The beliefs about the cards a bot doesn't see have two parts, which are kept apart. The hard facts (`known`, `sizes`,
// `restSize`, `excluded`) define the layouts that can be: `dealAny` draws from them exactly uniformly (`dealing::Plan`:
// integer chances from counts of the completions, no rounding, nothing rejected). The soft evidence (`claims`) is a
// likelihood on top of them: 1 for a layout that keeps to every claim, `tuning.claimFloor` for any other. `sample`
// draws layouts and accepts each by its likelihood, so the deals are those of the hard facts weighed by it. A floor of
// 0 makes the claims hard: only a deal that keeps to all of them is taken, if one turns up.
//
// Nothing is dropped without a trace: `samplingStats` counts the draws, the layouts given because they keep to the
// claims, those the floor let through, and the samples that gave up after `MaxClaimDraws` draws (returning the last
// rejected layout, still consistent with the hard facts). The chance is at most `(1 - f)^MaxClaimDraws` for floor `f`;
// a floor of 0 and claims no deal keeps to bring it about every time.
struct SampleStats {
    std::uint64_t calls{}; // of `sample`
    std::uint64_t infeasible{}; // no layout agrees with the hard facts
    std::uint64_t draws{}; // layouts drawn
    std::uint64_t kept{}; // given because they keep to every claim (all of them when there are none)
    std::uint64_t floored{}; // given though they break a claim: the likelihood floor let them through
    std::uint64_t exhausted{}; // the last rejected layout, after `MaxClaimDraws` draws
};
inline thread_local auto samplingStats = SampleStats{};
inline constexpr auto MaxClaimDraws = 400;

// Whether a deal of the unknown cards to the seat of a claim keeps to it
[[nodiscard]] inline auto keeps(const Claim& claim, const Cards dealt) -> bool
{
    const auto hand = dealt | claim.played;
    if (not claim.anyStrain) { return strength(hand, claim.trump) >= claim.atLeast; }
    return std::ranges::any_of(
        std::array{NoSuit, 0, 1, 2, 3}, [&](const int trump) { return strength(hand, trump) >= claim.atLeast; });
}

// What a bid tells of the cards of whoever made it: a contract has about the strength of its level in the best strain.
// A misère, a pass and no bid tell nothing, and nor does the bid of the seat that asks.
[[nodiscard]] inline auto bidClaims(const std::array<std::string, Seats>& bids, const int seat) -> std::vector<Claim>
{
    auto claims = std::vector<Claim>{};
    for (auto s = 0; s < Seats; ++s) {
        const auto contract = parseContract(bids[static_cast<std::size_t>(s)]);
        if (s != seat and contract.level >= 6) {
            claims.push_back(
                {.seat = s,
                 .trump = contract.trump,
                 .atLeast = contract.level - tuning.bidSlack,
                 .played = 0,
                 .anyStrain = true});
        }
    }
    return claims;
}

namespace detail {

// What the hard facts of a `Knowledge` are, which the plan of its layouts is kept for
struct PlanKey {
    std::array<Cards, Seats> known{};
    std::array<int, Seats> sizes{};
    int restSize{};
    Cards unknown{};
    std::array<Cards, 4> excluded{};

    [[nodiscard]] auto operator==(const PlanKey&) const -> bool = default;
};

// The plan of the layouts of `k`: the counts are built once for the hard facts and serve every draw, of one `sample`
// and of the ones that follow while the facts stay (the cards of a decision are dealt hundreds of times). The last few
// are kept for a thread; the reference is good until the next call.
[[nodiscard]] inline auto layoutPlan(const Knowledge& k) -> const dealing::Plan&
{
    struct Entry {
        PlanKey key;
        std::shared_ptr<const dealing::Plan> plan;
    };
    thread_local auto cache = std::array<Entry, 4>{};
    thread_local auto next = 0uz;
    const auto key = PlanKey{k.known, k.sizes, k.restSize, k.unknown, k.excluded};
    for (const auto& entry : cache) {
        if (entry.plan != nullptr and entry.key == key) { return *entry.plan; }
    }
    auto need = dealing::Room{};
    for (auto s = 0uz; s < Seats; ++s) { need[s] = k.sizes[s] - count(k.known[s]); }
    need[Rest] = k.restSize;
    auto& entry = cache[next];
    next = (next + 1) % std::size(cache);
    entry = {.key = key, .plan = std::make_shared<const dealing::Plan>(k.unknown, need, k.excluded)};
    return *entry.plan;
}

[[nodiscard]] inline auto dealPlan(const dealing::Plan& plan, const Knowledge& k, std::mt19937_64& rng) -> Layout
{
    auto result = Layout{k.known[0], k.known[1], k.known[2], 0};
    plan.deal(rng, result);
    return result;
}

} // namespace detail

// The number of layouts that agree with the hard facts of `k` (the claims aside)
[[nodiscard]] inline auto layoutCount(const Knowledge& k) -> std::uint64_t
{ return detail::layoutPlan(k).layouts(); }

// A random deal of the unknown cards that agrees with the hard facts of the knowledge, every one as likely as any
// other: the most constrained cards first, each to a slot by chance in proportion to the layouts that leaves
[[nodiscard]] inline auto dealAny(const Knowledge& k, std::mt19937_64& rng) -> std::optional<Layout>
{
    const auto& plan = detail::layoutPlan(k);
    if (not plan.feasible()) { return std::nullopt; }
    return detail::dealPlan(plan, k, rng);
}

// A random deal of the unknown cards that agrees with the knowledge, the claims of the bids weighing it: a deal that
// keeps to all of them is taken, another with the chance `tuning.claimFloor` (a bid may be a bluff, a bidder may be
// careless), and otherwise the next deal is drawn. The statistics are in `samplingStats`.
[[nodiscard]] inline auto sample(const Knowledge& k, std::mt19937_64& rng) -> std::optional<Layout>
{
    ++samplingStats.calls;
    const auto& plan = detail::layoutPlan(k);
    if (not plan.feasible()) {
        ++samplingStats.infeasible;
        return std::nullopt;
    }
    auto layout = detail::dealPlan(plan, k, rng);
    ++samplingStats.draws;
    if (std::empty(k.claims)) {
        ++samplingStats.kept;
        return layout;
    }
    const auto floorChance = std::clamp(tuning.claimFloor, 0.0, 1.0);
    for (auto attempt = 1;; ++attempt) {
        const auto all = std::ranges::all_of(
            k.claims, [&](const Claim& c) { return keeps(c, layout[static_cast<std::size_t>(c.seat)]); });
        if (all) {
            ++samplingStats.kept;
            return layout;
        }
        if (floorChance > 0.0 and static_cast<double>(rng() >> 11U) * 0x1.0p-53 < floorChance) {
            ++samplingStats.floored;
            return layout;
        }
        if (attempt == MaxClaimDraws) { break; }
        layout = detail::dealPlan(plan, k, rng);
        ++samplingStats.draws;
    }
    ++samplingStats.exhausted;
    return layout;
}

// What is at stake in the deal being played
struct Stakes {
    Contract contract; // `AllPass` for an all-pass deal
    int declarer = -1;
    std::array<Whist, Seats> whist{Whist::Whist, Whist::Whist, Whist::Whist};
    int round = 1; // of the passing, an all-pass deal's price
};

// What the deal is worth to `seat` when `target` (the declarer, or `seat` itself in an all-pass deal) ends with
// `total` tricks: the tricks of the others are shared between them. The defenders play as a team: they value the
// deal as both of them together.
[[nodiscard]] inline auto dealValue(
    const Stakes& stakes, const int seat, const std::array<int, Seats>& taken, const int total) -> double
{
    const auto target = stakes.contract.level == AllPass ? seat : stakes.declarer;
    auto tricks = taken;
    const auto t = static_cast<std::size_t>(target);
    tricks[t] = total;
    const auto a = (t + 1) % Seats;
    const auto b = (t + 2) % Seats;
    const auto others = std::max(0, Tricks - total - taken[a] - taken[b]);
    tricks[a] = taken[a] + (others + 1) / 2;
    tricks[b] = taken[b] + others / 2;
    if (stakes.contract.level == AllPass) {
        return values(allPassOutcome(stakes.round, tricks))[static_cast<std::size_t>(seat)];
    }
    const auto v = values(contractOutcome(stakes.contract, stakes.declarer, stakes.whist, tricks));
    return seat == stakes.declarer ? v[t] : (v[a] + v[b]) / 2.0;
}

// The rules of the exact play for the seat that decides
[[nodiscard]] inline auto solverRules(const Stakes& stakes, const int seat, const int forehand) -> SolverRules
{
    auto rules = SolverRules{};
    rules.trump = stakes.contract.trump;
    if (stakes.contract.level == AllPass) {
        rules.target = 1U << static_cast<unsigned>(seat);
        rules.maximizers = 7U & ~rules.target;
        rules.allPass = true;
        rules.forehand = forehand;
    } else {
        rules.target = 1U << static_cast<unsigned>(stakes.declarer);
        rules.maximizers = stakes.contract.level == Miser ? 7U & ~rules.target : rules.target;
    }
    return rules;
}

// Tricks of a misère beyond these aren't counted: whether the declarer is caught is what matters, and it is far quicker
inline constexpr auto MiserCap = 3;

// The tricks of a misère declarer from the position on, exactly: every one of them costs. Searched with the cap first,
// which settles the usual case of a declarer who takes few, and again in full when the declarer reaches it.
[[nodiscard]] inline auto miserTricks(Solver& solver, const SolverPosition& position) -> int
{
    const auto capped = solver.solve(position, MiserCap);
    return capped < MiserCap or tuning.miserExact == 0.0 ? capped : solver.solve(position);
}

// The same after `card` is played by the seat to play
[[nodiscard]] inline auto miserTricksAfter(Solver& solver, const SolverPosition& position, const int card) -> int
{
    const auto capped = solver.solveAfter(position, card, MiserCap);
    return capped < MiserCap or tuning.miserExact == 0.0 ? capped : solver.solveAfter(position, card);
}

// The card play: the state of the deal as the seat that decides knows it
struct Play {
    Stakes stakes;
    Knowledge knowledge;
    SolverPosition position; // the hands are filled in by each sampled deal
    std::array<int, Seats> taken{};
    int forehand{};
    Cards gone{}; // the cards of the tricks played
    int seat{}; // who decides (the active whister for the passive one in an open whist)
};

// One of each run of the cards that are equivalent for whoever holds them: next to each other among the cards not yet
// played
[[nodiscard]] inline auto distinctCards(const Cards cards, const Cards notGone) -> std::vector<int>
{
    auto result = std::vector<int>{};
    for (auto suit = 0; suit < 4; ++suit) {
        auto inPlay = notGone & suitCards(suit);
        auto previousMine = false;
        while (inPlay != 0) {
            const auto card = highest(inPlay);
            inPlay &= ~bit(card);
            const auto mine = (cards & bit(card)) != 0;
            if (mine and not previousMine) { result.push_back(card); }
            previousMine = mine;
        }
    }
    return result;
}

[[nodiscard]] inline auto thisThreadSolver() -> Solver&
{
    thread_local auto solver = Solver{};
    return solver;
}

// The card to play, of the legal ones
[[nodiscard]] inline auto chooseCard(
    const Play& play, const Cards legalCards, const Budget& budget, const std::uint64_t seed) -> int
{
    const auto candidates = distinctCards(legalCards, ~play.gone);
    if (std::size(candidates) == 1) { return candidates.front(); }
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    auto scores = std::vector<double>(std::size(candidates));
    const auto isMiser = play.stakes.contract.level == Miser;
    const auto target = play.stakes.contract.level == AllPass ? play.position.seat : play.stakes.declarer;
    // All the hands known (open play, the last cards): every sampled deal is the same one, which is solved once. Only
    // the closed second talon card of an all-pass deal, which leads the second trick, can make them differ.
    const auto& k = play.knowledge;
    const auto known = std::ranges::all_of(std::views::iota(0, Seats), [&](const int s) {
        return count(k.known[static_cast<std::size_t>(s)]) == k.sizes[static_cast<std::size_t>(s)];
    });
    const auto once = known and not(play.stakes.contract.level == AllPass and play.position.trickNo == 0);
    auto samples = 0;
    for (auto attempts = 0;
         not(once and samples == 1) and not budget.isOver(samples) and attempts < budget.maxSamples * 4;
         ++attempts) {
        const auto layout = sample(play.knowledge, rng);
        if (not layout) { continue; }
        auto position = play.position;
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        // of the hand to play: in an all-pass deal it counts its own tricks
        auto rules = solverRules(play.stakes, play.position.seat, play.forehand);
        // the second talon card, closed still, leads the second trick of an all-pass deal
        if (rules.allPass and position.trickNo == 0 and (*layout)[Rest] != 0) {
            rules.talonSuits[1] = suitOf(lowest((*layout)[Rest]));
        }
        solver.reset(rules);
        const auto before = play.taken[static_cast<std::size_t>(target)];
        for (auto i = 0uz; i < std::size(candidates); ++i) {
            const auto tricks = before
                + (isMiser ? miserTricksAfter(solver, position, candidates[i])
                           : solver.solveAfter(position, candidates[i], Tricks - before));
            scores[i] += dealValue(play.stakes, play.position.seat, play.taken, tricks);
        }
        ++samples;
    }
    if (samples == 0) { return candidates.front(); }
    return candidates[static_cast<std::size_t>(std::ranges::max_element(scores) - scores.begin())];
}

// The two cards a declarer would discard from the twelve for a contract in `trump` (none: no trump, or a misère): the
// cheapest of the short side suits, never a trump while there is something else. A heuristic: the bots search the
// best few of these. A misère discards only the highest cards of their suits (both highest of one suit, or the highest
// of two): any other pair leaves a higher card in the hand, which keeps no misère certain that this one doesn't.
[[nodiscard]] inline auto discardCandidates(
    const Cards twelve, const int trump, const bool miser, const std::size_t many) -> std::vector<Cards>
{
    // What keeping a card is worth, roughly
    const auto keep = [&](const int card) {
        const auto suit = suitOf(card);
        const auto length = count(twelve & suitCards(suit));
        if (miser) {
            // a misère keeps the low cards, and the short suits' cards are the safe discards when they are high
            return -static_cast<double>(rankOf(card)) * 2.0 - (length <= 2 ? 6.0 : 0.0) + (length >= 4 ? 3.0 : 0.0);
        }
        auto value = static_cast<double>(rankOf(card));
        if (suit == trump) { value += 20.0; }
        if (rankOf(card) == 7) { value += 12.0; } // an ace
        if (rankOf(card) == 6 and length >= 2) { value += 6.0; } // a guarded king
        value += static_cast<double>(length) * 1.5; // the long suits make tricks
        return value;
    };
    auto pairs = std::vector<std::pair<double, Cards>>{};
    for (auto a = twelve; a != 0; a &= a - 1) {
        for (auto b = a & (a - 1); b != 0; b &= b - 1) {
            const auto x = lowest(a);
            const auto y = lowest(b);
            if (miser) {
                const auto sx = twelve & suitCards(suitOf(x));
                const auto sy = twelve & suitCards(suitOf(y));
                if (suitOf(x) == suitOf(y)) {
                    if (highest(sx) != y or highest(sx & ~bit(y)) != x) { continue; }
                } else if (highest(sx) != x or highest(sy) != y) {
                    continue;
                }
            }
            // a void made by the discard is worth something too
            const auto suitLeft
                = [&](const int card) { return count(twelve & suitCards(suitOf(card)) & ~bit(x) & ~bit(y)); };
            auto score = keep(x) + keep(y);
            if (not miser and (suitLeft(x) == 0 or suitLeft(y) == 0)) { score -= 3.0; }
            pairs.emplace_back(score, bit(x) | bit(y));
        }
    }
    std::ranges::sort(pairs, {}, &std::pair<double, Cards>::first);
    auto result = std::vector<Cards>{};
    for (const auto& [_, discard] : pairs) {
        result.push_back(discard);
        if (std::size(result) == many) { break; }
    }
    return result;
}

// The contracts a declarer can name: the four suits and no trump
inline constexpr auto Trumps = std::array{0, 1, 2, 3, NoSuit};

// Whether a whister whists, as the bots guess it of the others: with about the tricks the whisters need
[[nodiscard]] inline auto wouldWhist(const double handStrength, const int level) -> bool
{ return handStrength >= (level == 6 ? 2.0 : level == 7 ? 1.5 : 1.0) + tuning.whistShift; }

// What declaring `contract` is worth to `seat` in a sampled deal where they take `tricks` played out: the defenders
// whist as their cards suggest, except at six spades where both must whist. They share their tricks by their strength.
[[nodiscard]] inline auto declaringValue(
    const Contract contract, const int seat, const Layout& layout, const int tricks) -> double
{
    const auto d = static_cast<std::size_t>(seat);
    const auto a = (d + 1) % Seats;
    const auto b = (d + 2) % Seats;
    auto whist = std::array<Whist, Seats>{};
    auto taken = std::array<int, Seats>{};
    const auto sa = strength(layout[a], contract.trump);
    const auto sb = strength(layout[b], contract.trump);
    if (contract.level == 6 and contract.trump == suitIndex(PREF_SPADES)) {
        whist[a] = whist[b] = Whist::Whist;
    } else if (contract.level >= 6 and contract.level <= 9) {
        whist[a] = wouldWhist(sa, contract.level) ? Whist::Whist : Whist::Pass;
        whist[b] = wouldWhist(sb, contract.level) ? Whist::Whist : Whist::Pass;
    }
    if (contract.level >= 6 and contract.level <= 9 and whist[a] == Whist::Pass and whist[b] == Whist::Pass) {
        taken[d] = contract.level;
    } else {
        taken[d] = tricks;
        const auto defence = Tricks - tricks;
        taken[a] = static_cast<int>(std::lround(defence * (sa + 0.3) / (sa + sb + 0.6)));
        taken[b] = defence - taken[a];
    }
    return values(contractOutcome(contract, seat, whist, taken))[d];
}

// What the plain contracts are worth to a bidder, and an all-pass deal, from its ten cards, with the talon and the
// other hands sampled and each deal played out exactly: the average values over the deals
struct Forecast {
    std::array<std::array<double, 5>, 5> contracts{}; // [level - 6][the index of the trump in `Trumps`]
    double allPass{};
    int samples{};

    [[nodiscard]] auto value(const Contract c) const -> double
    {
        // a misère is estimated on deals of its own (`forecastMiser`)
        if (samples == 0 or c.level < 6) { return -std::numeric_limits<double>::infinity(); }
        const auto t = static_cast<std::size_t>(std::ranges::find(Trumps, c.trump) - Trumps.begin());
        return contracts[static_cast<std::size_t>(c.level - 6)][t] / samples;
    }
};

[[nodiscard]] inline auto forecastBidding(
    const Cards hand,
    const int seat,
    const int forehand,
    const int passRound, // the price of an all-pass deal
    const std::vector<Claim>& claims, // of the others' bids
    const Budget& budget,
    const std::uint64_t seed) -> Forecast
{
    auto forecast = Forecast{};
    auto knowledge = Knowledge{};
    knowledge.claims = claims;
    knowledge.known[static_cast<std::size_t>(seat)] = hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~hand;
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(seat);
    while (not budget.isOver(forecast.samples)) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        const auto twelve = hand | (*layout)[Rest];
        auto start = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { start.hands[s] = (*layout)[s]; }
        start.seat = forehand;
        for (auto i = 0uz; i < std::size(Trumps); ++i) {
            const auto discard = discardCandidates(twelve, Trumps[i], false, 1).front();
            auto position = start;
            position.hands[static_cast<std::size_t>(seat)] = twelve & ~discard;
            solver.reset({.trump = Trumps[i], .target = me, .maximizers = me});
            const auto tricks = solver.solve(position);
            for (auto level = 6; level <= 10; ++level) {
                forecast.contracts[static_cast<std::size_t>(level - 6)][i]
                    += declaringValue({.level = level, .trump = Trumps[i]}, seat, *layout, tricks);
            }
        }
        {
            // the talon cards lead the first two tricks, in a random order
            const auto talon = (*layout)[Rest];
            const auto first = rng() % 2 == 0 ? lowest(talon) : highest(talon);
            const auto second = lowest(talon & ~bit(first));
            auto rules = SolverRules{
                .trump = NoSuit,
                .target = me,
                .maximizers = 7U & ~me,
                .allPass = true,
                .forehand = forehand,
                .talonSuits = {suitOf(first), suitOf(second)}};
            auto position = start;
            position.lead = suitOf(first);
            solver.reset(rules);
            const auto t = solver.solve(position, 5);
            auto tricks = std::array<int, Seats>{};
            tricks[static_cast<std::size_t>(seat)] = t;
            tricks[(static_cast<std::size_t>(seat) + 1) % Seats] = (Tricks - t + 1) / 2;
            tricks[(static_cast<std::size_t>(seat) + 2) % Seats] = (Tricks - t) / 2;
            forecast.allPass += values(allPassOutcome(std::max(1, passRound), tricks))[static_cast<std::size_t>(seat)];
        }
        ++forecast.samples;
    }
    return forecast;
}

// The talon is taken: the discard and the contract that are worth the most, of the contracts allowed (no lower than the
// one won), or none when nothing can be made of the cards
struct Declaration {
    Cards discard{};
    Contract contract;
    double value{};
};

[[nodiscard]] inline auto chooseDeclaration(
    const Cards twelve,
    const int seat,
    const int forehand,
    const std::vector<Contract>& allowed,
    const Budget& budget,
    const std::uint64_t seed) -> Declaration
{
    // the candidates: a few discards for each trump the allowed contracts have, and their contracts
    struct Candidate {
        Cards discard{};
        int trump{};
        bool miser{};
        std::vector<Contract> contracts;
        std::vector<double> sums;
    };
    auto candidates = std::vector<Candidate>{};
    const auto add = [&](const Cards discard, const int trump, const bool miser) {
        auto candidate = Candidate{.discard = discard, .trump = trump, .miser = miser, .contracts = {}, .sums = {}};
        for (const auto contract : allowed) {
            if ((contract.level == Miser) == miser and (miser or contract.trump == trump)) {
                candidate.contracts.push_back(contract);
            }
        }
        candidate.sums.resize(std::size(candidate.contracts));
        if (not std::empty(candidate.contracts)) { candidates.push_back(std::move(candidate)); }
    };
    for (const auto trump : Trumps) {
        for (const auto discard : discardCandidates(twelve, trump, false, 4)) { add(discard, trump, false); }
    }
    for (const auto discard : discardCandidates(twelve, NoSuit, true, 6)) { add(discard, NoSuit, true); }
    auto knowledge = Knowledge{};
    knowledge.sizes = {10, 10, 10};
    knowledge.sizes[static_cast<std::size_t>(seat)] = 0;
    knowledge.unknown = ~twelve;
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(seat);
    auto samples = 0;
    while (not std::empty(candidates) and not budget.isOver(samples)) {
        auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        for (auto& candidate : candidates) {
            auto position = SolverPosition{};
            for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
            position.hands[static_cast<std::size_t>(seat)] = twelve & ~candidate.discard;
            position.seat = forehand;
            solver.reset({.trump = candidate.trump, .target = me, .maximizers = candidate.miser ? 7U & ~me : me});
            const auto tricks = candidate.miser ? miserTricks(solver, position) : solver.solve(position);
            for (auto i = 0uz; i < std::size(candidate.contracts); ++i) {
                candidate.sums[i] += declaringValue(candidate.contracts[i], seat, *layout, tricks);
            }
        }
        ++samples;
    }
    auto best = Declaration{.discard = 0, .contract = {}, .value = -std::numeric_limits<double>::infinity()};
    for (const auto& candidate : candidates) {
        for (auto i = 0uz; i < std::size(candidate.contracts); ++i) {
            const auto value = samples == 0 ? 0.0 : candidate.sums[i] / samples;
            if (value > best.value) {
                best = {.discard = candidate.discard, .contract = candidate.contracts[i], .value = value};
            }
        }
    }
    return best;
}

// A whister decides: whether to whist, from the deals of the declarer's cards they could hold (with the talon, when it
// was shown, and the discard the declarer would make), each played out exactly
struct DefenceSample {
    int declarerTricks{};
    double mine{}; // the strength of the whister's hand, and of the partner's, in this deal
    double partner{};
};
struct WhistForecast {
    std::vector<DefenceSample> samples;
};

[[nodiscard]] inline auto forecastDefence(
    const Cards hand,
    const int seat,
    const int declarer,
    const int forehand,
    const Contract contract,
    const Cards talon, // shown to everyone, or none
    const Budget& budget,
    const std::uint64_t seed) -> WhistForecast
{
    auto forecast = WhistForecast{};
    const auto partner = static_cast<std::size_t>(Seats - seat - declarer);
    auto knowledge = Knowledge{};
    knowledge.known[static_cast<std::size_t>(seat)] = hand;
    knowledge.known[static_cast<std::size_t>(declarer)] = talon;
    knowledge.sizes = {10, 10, 10};
    // the declarer's twelve, of which they discard two, when the talon was taken; the talon is closed otherwise
    const auto withTalon = talon != 0;
    if (withTalon) { knowledge.sizes[static_cast<std::size_t>(declarer)] = 12; }
    knowledge.restSize = withTalon ? 0 : 2;
    knowledge.unknown = ~hand & ~talon;
    // the declarer can about make the contract
    if (contract.level >= 6) {
        knowledge.claims.push_back(
            {.seat = declarer, .trump = contract.trump, .atLeast = contract.level - tuning.declarerSlack, .played = 0});
    }
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    const auto target = 1U << static_cast<unsigned>(declarer);
    while (not budget.isOver(static_cast<int>(std::size(forecast.samples)))) {
        auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto& declarerHand = (*layout)[static_cast<std::size_t>(declarer)];
        if (withTalon) {
            declarerHand &= ~discardCandidates(declarerHand, contract.trump, contract.level == Miser, 1).front();
        }
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        position.seat = forehand;
        solver.reset(
            {.trump = contract.trump, .target = target, .maximizers = contract.level == Miser ? 7U & ~target : target});
        forecast.samples.push_back(
            {.declarerTricks = contract.level == Miser ? miserTricks(solver, position) : solver.solve(position),
             .mine = strength(hand, contract.trump),
             .partner = strength((*layout)[partner], contract.trump)});
    }
    return forecast;
}

// Settlement of one forecast deal, shared by the recommendation and its displayed metrics.
[[nodiscard]] inline auto defenceSampleOutcome(
    const DefenceSample& sample,
    const Contract contract,
    const int seat,
    const int declarer,
    const Whist mine,
    const std::optional<Whist> partnerWhist)
{
    const auto partner = static_cast<std::size_t>(Seats - seat - declarer);
    const auto me = static_cast<std::size_t>(seat);
    const auto d = static_cast<std::size_t>(declarer);
    auto whist = std::array<Whist, Seats>{};
    whist[me] = mine;
    whist[partner] = partnerWhist.value_or(wouldWhist(sample.partner, contract.level) ? Whist::Whist : Whist::Pass);
    auto tricks = std::array<int, Seats>{};
    if (mine != Whist::Whist and whist[partner] != Whist::Whist) {
        tricks[d] = contract.level == Miser ? 0 : contract.level;
    } else {
        tricks[d] = sample.declarerTricks;
        const auto defence = Tricks - sample.declarerTricks;
        const auto share = (sample.mine + 0.3) / (sample.mine + sample.partner + 0.6);
        tricks[me] = static_cast<int>(std::lround(defence * share));
        tricks[partner] = defence - tricks[me];
    }
    return contractOutcome(contract, declarer, whist, tricks);
}

// What whisting (or passing) is worth to the whister `seat`; the partner whists or passes as `partnerWhist`, or, when
// they haven't decided yet, as their cards in each deal suggest. The whisters' tricks are shared by their strengths.
[[nodiscard]] inline auto defenceValue(
    const WhistForecast& forecast,
    const Contract contract,
    const int seat,
    const int declarer,
    const Whist mine,
    const std::optional<Whist> partnerWhist) -> double
{
    if (std::empty(forecast.samples)) { return 0.0; }
    const auto me = static_cast<std::size_t>(seat);
    auto sum = 0.0;
    for (const auto& sample : forecast.samples) {
        sum += values(defenceSampleOutcome(sample, contract, seat, declarer, mine, partnerWhist))[me];
    }
    return sum / static_cast<double>(std::size(forecast.samples));
}

// A half-whist asks the first defender again. They can override it with a whist, turning the half-whister into a
// passer. Estimate that response from each sampled partner hand, never from the actual hidden hand.
[[nodiscard]] inline auto halfWhistSampleValue(
    const DefenceSample& sample, const Contract contract, const int seat, const int declarer) -> double
{
    const auto me = static_cast<std::size_t>(seat);
    const auto partner = static_cast<std::size_t>(Seats - seat - declarer);
    const auto d = static_cast<std::size_t>(declarer);
    auto whist = std::array<Whist, Seats>{};
    auto tricks = std::array<int, Seats>{};
    if (wouldWhist(sample.partner, contract.level)) {
        whist[partner] = Whist::Whist;
        tricks[d] = sample.declarerTricks;
        const auto defence = Tricks - sample.declarerTricks;
        const auto share = (sample.mine + 0.3) / (sample.mine + sample.partner + 0.6);
        tricks[me] = static_cast<int>(std::lround(defence * share));
        tricks[partner] = defence - tricks[me];
    } else {
        whist[me] = Whist::HalfWhist;
        tricks[d] = contract.level;
    }
    return values(contractOutcome(contract, declarer, whist, tricks))[me];
}

[[nodiscard]] inline auto halfWhistValue(
    const WhistForecast& forecast, const Contract contract, const int seat, const int declarer) -> double
{
    if (forecast.samples.empty()) { return 0.0; }
    auto sum = 0.0;
    for (const auto& sample : forecast.samples) { sum += halfWhistSampleValue(sample, contract, seat, declarer); }
    return sum / static_cast<double>(forecast.samples.size());
}

// A ten or misère can also be trusted. Two trusts trigger a re-ask of the first defender, except at the tie-break.
// On a re-ask, compare the expected settlement for that defender, rather than assuming that play is compulsory.
[[nodiscard]] inline auto trustValues(
    const WhistForecast& forecast,
    const Contract contract,
    const int seat,
    const int declarer,
    const std::optional<Whist> partnerChoice,
    const bool tieBreak) -> std::array<double, 2>
{
    if (forecast.samples.empty()) { return {0.0, 0.0}; }
    const auto me = static_cast<std::size_t>(seat);
    const auto partner = static_cast<std::size_t>(Seats - seat - declarer);
    const auto d = static_cast<std::size_t>(declarer);
    auto catchSum = 0.0;
    auto trustSum = 0.0;
    auto reaskPlay = std::array<double, Seats>{};
    auto reaskNoPlay = std::array<double, Seats>{};
    for (const auto& sample : forecast.samples) {
        auto tricks = std::array<int, Seats>{};
        tricks[d] = sample.declarerTricks;
        const auto played = values(contractOutcome(contract, declarer, {}, tricks));
        tricks[d] = contract.level == Miser ? 0 : 10;
        const auto unplayed = values(contractOutcome(contract, declarer, {}, tricks));
        catchSum += played[me];
        const auto partnerWhists
            = partnerChoice ? *partnerChoice == Whist::Whist : wouldWhist(sample.partner, contract.level);
        if (partnerWhists) {
            trustSum += played[me];
        } else if (tieBreak) {
            trustSum += unplayed[me];
        } else {
            for (auto s = 0uz; s < Seats; ++s) {
                reaskPlay[s] += played[s];
                reaskNoPlay[s] += unplayed[s];
            }
        }
    }
    const auto first = partnerChoice ? partner : me;
    trustSum += reaskPlay[first] >= reaskNoPlay[first] ? reaskPlay[me] : reaskNoPlay[me];
    const auto n = static_cast<double>(forecast.samples.size());
    return {catchSum / n, trustSum / n};
}

} // namespace pref::bot
