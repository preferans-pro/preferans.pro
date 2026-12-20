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
#include <functional>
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

    [[nodiscard]] auto stopped() const -> bool
    {
        return (serial != nullptr and serial->load(std::memory_order_relaxed) != expected)
            or std::chrono::steady_clock::now() >= deadline;
    }

    [[nodiscard]] auto isOver(const int samples) const -> bool
    {
        if (samples >= maxSamples) { return true; }
        if (serial != nullptr and serial->load(std::memory_order_relaxed) != expected) { return true; }
        return samples >= minSamples and std::chrono::steady_clock::now() >= deadline;
    }
};

// A worker scores a layout as a unit. Discard it if a solve is interrupted, so no candidate gets a different sample.
template<typename Fn>
[[nodiscard]] auto solveWithin(Solver& solver, const Budget& budget, Fn&& fn)
{
    return solver.runChecked(
        std::numeric_limits<std::uint64_t>::max(), [&] { return budget.stopped(); }, std::forward<Fn>(fn));
}

// The judgement calls of the bots, which the arena measures (`test_arena.cpp`, "[.arena-tune]"). The server never
// changes them: a thread starts with these values, and only the arena sets others, for the decisions of one engine.
struct Tuning {
    double withoutMargin = 2.0; // the gain over the best bid with the talon that a bid without it must show
    double allPassChance = 0.5; // that a pass ends in an all-pass deal, when nobody has bid yet
    double contestedPass = 0.0; // the weight of what a pass is worth over another's bid (`PassStats`); 0: nothing
    double openingPass = 0.0; // 1: model unanswered opponents in an opening pass; 0: fixed allPassChance
    double bidSlack = 2.5; // a bidder of a contract has the strength of its level less this
    double declarerSlack = 0.5; // the declarer has the strength of the contract less this (1.5 before the arena)
    // The level (6 to 9; 1: every level, 0: none) at which the declarer's claim is in `trickStrength`, with
    // `declarerTrickSlack` below the level, rather than in `strength`. At seven, on fresh deals, it gained +0.19 whists
    // a deal over all scenarios weighted by frequency (+0.5 after two all-pass deals) and +0.18 at the real time
    // limits: a seven is declared on long trumps and voids, which `strength` takes for a weak hand. At eight and nine
    // it lost: there the forecast with every hand seen flatters the defence, and `strength` errs the helpful way.
    double declarerTricks = 7.0;
    double declarerTrickSlack = 1.0;
    double whistShift = 0.0; // added to the strength a defender needs to whist
    // The strength a defender of a six, a seven, an eight or nine needs to whist, as the bots guess it of another
    // (below 0: 2, 1.5 and 1, as on `main`)
    double whistStrength6 = -1.0;
    double whistStrength7 = -1.0;
    double whistStrength89 = -1.0;
    // How a declarer's forecast guesses the defenders' answers in each sampled deal: by the strength of their hands (0,
    // as on `main`); each whists when whisting pays them in that deal, the first answering as the second will (1); or
    // either way (2: when their strength says so, or when it pays)
    double rationalWhist = 0.0;
    // A misère forecast stops once its mean is this many standard errors short of what it must reach, after 8 deals at
    // least (0: it runs to its end or to the certain shortfall). On 300 deals in the arena no decision changed, and a
    // bid with a misère to weigh took a fifth less time.
    double miserEarlyStop = 3.0;
    // 1: the bot reckons the shortfall of the whisters by the rules before 757bed4 (`legacyWhistRules`), for the arena
    double legacyWhistRules = 0.0;
    // How the first defender guesses the answer of the second in each sampled deal: by the strength of the second's
    // hand (0, as on `main`); the second whists when whisting pays them there, knowing the first's answer (1); or
    // either way (2: when their strength says so, or when it pays)
    double rationalPartner = 0.0;
    // The tricks more than the solver foresees that a declarer takes when both defenders whist and so play closed, in a
    // defender's forecast of its answer (0: none, as on `main`; fractions are an average of the two whole numbers next
    // to it)
    double closedDefenceGap = 0.25;
    // How a lone whister chooses to play openly (`OpenWhistForecast::chooseOpen`; 0 as on `main`)
    double openWhistRule = 0.0;
    double openWhistRule89 = 3.0;
    // The whists a defender of an eight wants from a whist over a pass before it whists (0: none): none, since a margin
    // there passed whists that pay (on fresh deals no margin on eights gave +0.73 whists a deal on eights and +0.12
    // over all)
    double whistMargin8 = 0.0;
    // The same for a nine (a ten is caught or trusted, `trustValues`). On fresh deals a margin of 20 over 5 gave +1.37
    // whists a deal on nines (+1.65 at the real time limits) and +0.16 over all; 99 (no whist of a nine) gained no more
    // and would let anyone bid nine on any hand.
    double whistMargin9 = 20.0;
    // With `allPassForecast` 1: the share of the all-pass value taken from the others pushing every trick they can on
    // the bidder (the uncapped solver) rather than from the rollout of independent players (0: none)
    double allPassPessimism = 0.0;
    // 1: an all-pass deal in the forecast of a bid by the fit of the rollout and the pushed tricks to the deals played
    // (`forecastAllPass`; 0: the rollout alone)
    double allPassCalibrated = 0.0; // the same for an eight or a nine (below 0: `openWhistRule`)
    // A declarer's forecast of a contract of six to nine: the tricks more than the solver it takes when both defenders
    // whist, and when one does (they play closed, mostly); and whether the second defender half-whists a six or a seven
    // the first has passed rather than pass too (1), as the bots do (0: the solver's tricks and passes, as on `main`)
    double declarerGapTwo = 0.25;
    double declarerGapOne = 0.18;
    double declarerHalfWhist = 0.0;
    double miserExact = 1.0; // 0: a misère declarer's tricks counted only up to `MiserCap`, as the bots once did
    // The likelihood of a deal that breaks a claim of a bid or a declaration, against 1 for one that keeps to them all
    // (`sample`): about 1 in 200 is let through, so that no claim is a sure thing, which a bluff or a careless bid
    // would make wrong, without polluting rare strong declarations. 0 makes the claims hard, as the rejection once did.
    double claimFloor = 0.005;
    // The changes of the layouts and the auction, each switchable so that the arena can measure it against `main` (0:
    // the bots as before them, unless said otherwise). `uniformLayouts`: exact uniform layouts and `claimFloor` (0: the
    // shuffled dealing and the hard rejection of 300 tries). `anyStrainClaims`: a bid tells strength in its suit (0),
    // in the best strain (1), or in some contract that ranks at least as high as the bid (2: the next level in a lower
    // strain). `allPassForecast`: an all-pass deal in the forecast of a bid is valued by the solver capped at five
    // tricks with the rest shared (0), by the rollout of three independent players (1), or by the solver uncapped (2);
    // 1 by default. `downThreeFloor`: a plain bid is worth at least going down three (1 by default).
    double uniformLayouts = 0.0;
    // When no layout of `sample` keeps to the claims within its tries: 0 takes the last one drawn, which ignores them;
    // 1 the one closest to them (`claimShortfall`); 2 the closest one only in the forecast of a whist
    // (`forecastDefence`), and the last one elsewhere. With a strong hand of its own, a defender drew too few strong
    // hands of a declarer of eight or nine and whisted contracts that were made: on fresh deals 2 gained +0.32 whists a
    // deal on eights and nines (+0.76 at the real time limits) and +0.05 over all; 1 lost after three all-pass deals.
    double claimClosest = 2.0;
    double anyStrainClaims = 0.0;
    double allPassForecast = 1.0;
    double downThreeFloor = 1.0;
    // A pass over another's bid is worth this many times the price of the highest bid of the others (0: nothing, as on
    // `main`); and the chance of an all-pass deal when one opponent has yet to speak (below 0: `allPassChance`)
    double contestedPassPerPrice = 0.0;
    double allPassChanceLast = -1.0;
    // The same two when the auction starts at seven, after an all-pass deal (below 0: the ones above), as measured
    // among the bots: two thirds after a pass of the first to speak, four fifths after passes of the first two
    double allPassChance7 = 0.67;
    double allPassChanceLast7 = 0.78;
    // A defender reads the other defender's public answer: a whist claims a hand of at least the strength a whister
    // needs less this margin, a pass or a half-whist at most that strength plus it (0: nothing is read, as on `main`)
    double partnerWhistClaims = 0.0;
    // The talon (`bot_talon.hpp`). A bid is worth the best action after the talon, averaged over the talons: 2 in an
    // auction that starts at six (+0.30 a deal there at the speed of the server; after an all-pass deal it lost), 1 in
    // every auction, 0 never (a bid is then worth its best contract over all the talons at once).
    double talonAuction = 2.0;
    // What a bid valued after the talon must be worth more than the pass. Below zero, as the pass is overvalued: a
    // deal that another seat then declares counts as nothing in it and costs about 5 whists, and the last seat to
    // speak expects about 6 too many of an all-pass deal (+0.17 a deal at the speed of the server with -6; from -2 to
    // -8 alike). The smallest that keeps the gain: with -6 a noisy valuation at times made a bid the bot itself held 8
    // to 12 whists worse than the pass
    double talonBidMargin = -3.0;
    // What the cards of the others in an all-pass deal tell, as hard facts of the sampled deals (of such cards of the
    // bots, 1.4% and 1.6% break them). 1: who followed below the winning card has no card between the two; 2: also,
    // who discarded has no higher card of the suit discarded (+0.13 a deal at the speed of the server, +0.2 to +0.4
    // after all-pass deals). 0: nothing is read. Reading also "who followed above the winning card has no higher card
    // of the suit" (broken 7.6% of the time) adds nothing
    double allPassRead = 2.0;
    // Fair play: the share of the deals a higher contract must make for the declarer to order it rather than a lower
    // one that is worth more whists (a sure seven ordered as a six, to catch a whister short of their tricks). 1: a
    // contract made on every deal the declarer looked at is never ordered lower, whatever it costs; 0: by whists alone
    double sureDeclare = 1.0;
    double talonDeclare = 0.0; // 1: the declaration is screened on a few deals, the finalists valued on more
    double talonOuter = 12.0; // the talons drawn for a bid (at most `MaxTalonGroups`)
    double talonInner = 6.0; // the hidden deals each finalist is valued on, in each talon (at most `MaxTalonInner`)
    double talonFinalists = 4.0; // the discards valued on all of them (at most `MaxTalonFinalists`)
    double allPassRollout = 0.0;
    double lowCardTie = 1.0; // ordinary contracts: prefer the lower equally scored card of the chosen suit
    // From trick `lateAllPassFrom` (counted from 0) of an all-pass deal: the share of each card's value taken from the
    // rollout of independent players (`allPassCardValues`) on the same sampled deal, the rest from the paranoid solver
    // (0: none). Against the paranoid solver alone, 0.35 from the fourth trick gained +0.46 whists a deal on fresh
    // deals over all scenarios weighted by their frequency (+1.5 after two all-pass deals) and +0.63 at the real time
    // limits; 0.2 and 0.5 did worse, and so did starting from the second, fifth or sixth trick.
    double lateAllPassMix = 0.35;
    double lateAllPassFrom = 3.0;
    double whistSequence = 0.0;
    double whistLine = 0.0; // 1: extract one optimal defensive line from the warm search for two-whister settlement
    double openVoids = 0.0;
    double defenceLevels = 0.0;
    double defenceLastTrick = 3.0;
    double defenceTopCards = 3.0;
    double defenceNodes = 1.5e6;
    double defenceTimeShare = 0.6;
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

// The tricks a declarer's ten cards take in `trump` (no trump: `NoSuit`), as a fit to the declared contracts of the
// bots played with every hand seen: unlike `strength`, it counts the voids and singletons a trump ruffs in, the length
// of the longest side suit and the top trumps (in 2018 contracts its error is 0.52 tricks against 0.68, 0.47 against
// 0.64 at eight and above)
[[nodiscard]] inline auto trickStrength(const Cards hand, const int trump) -> double
{
    auto result = -2.29;
    auto longest = 0;
    for (auto suit = 0; suit < 4; ++suit) {
        const auto cards = hand & suitCards(suit);
        const auto length = count(cards);
        const auto has = [&](const int rank) { return (cards & bit(suit * 8 + rank)) != 0; };
        if (suit == trump) {
            result += 0.59 * length + (has(7) ? 1.24 : 0.0) + (has(6) ? 0.86 : 0.0) + (has(5) ? 0.38 : 0.0);
            continue;
        }
        result += (has(7) ? 1.10 : 0.0)
            + (has(6) and length >= 2 ? 0.58 : 0.0)
            + (has(5) and length >= 3 ? 0.39 : 0.0)
            + (has(7) and has(6) ? 0.45 : 0.0);
        if (trump >= 0) { result += length == 0 ? 1.08 : length == 1 ? 0.54 : 0.0; }
        longest = std::max(longest, length);
    }
    return result + 0.36 * longest;
}

// What a seat's bid or declaration tells of its cards: their strength for a contract (with the cards it has played
// already). Soft evidence: `sample` prefers the deals that keep to it, and doesn't rule the others out.
struct Claim {
    int seat{};
    int trump = NoSuit;
    double atLeast{};
    Cards played{}; // add to the hand dealt to the seat
    bool tricks = false; // the strength is `declarerTricks` (`trickStrength`) rather than `strength`
    // The strength is that of the best strain, whatever `trump` says. The bots bid the cheapest step of the auction, so
    // the suit a bid names is only the next rung and tells nothing of the cards in it; the contract is named in the
    // declaration, whose claim keeps its suit.
    bool anyStrain = false;
    // With `anyStrain`: a bid is a floor of the auction, so the bidder may hold any contract that ranks at least as
    // high: the same level in a strain not below the one named, or the next level in a lower strain
    bool ranked = false;
    // and no more than this strength (in `trump`): a defender who passed or half-whisted has no hand to whist with
    double atMost = std::numeric_limits<double>::infinity();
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
// Whether `forecastDefence` is sampling on this thread (`Tuning::claimClosest` 2)
inline thread_local auto inWhistForecast = false;
inline constexpr auto MaxClaimDraws = 400;

[[nodiscard]] inline auto discardCandidates(Cards twelve, int trump, bool miser, std::size_t many)
    -> std::vector<Cards>;

// `trickStrength` of the ten cards a declarer plays with: of twelve (the talon taken, nothing discarded yet), those
// left after the discard a declarer would make
[[nodiscard]] inline auto declarerTricks(const Cards hand, const int trump) -> double
{
    if (count(hand) <= 10) { return trickStrength(hand, trump); }
    return trickStrength(hand & ~discardCandidates(hand, trump, false, 1).front(), trump);
}

// Whether the claim of the declarer of a contract of `level` is in `trickStrength` (`Tuning::declarerTricks`)
[[nodiscard]] inline auto declarerClaimsTricks(const int level) -> bool
{ return tuning.declarerTricks == 1.0 or tuning.declarerTricks == static_cast<double>(level); }

// What the declarer of a contract of `level` is taken to have below it
[[nodiscard]] inline auto declarerSlack(const int level) -> double
{ return declarerClaimsTricks(level) ? tuning.declarerTrickSlack : tuning.declarerSlack; }

// Whether a deal of the unknown cards to the seat of a claim keeps to it
[[nodiscard]] inline auto keeps(const Claim& claim, const Cards dealt) -> bool
{
    const auto hand = dealt | claim.played;
    if (not claim.anyStrain) {
        const auto value = claim.tricks ? declarerTricks(hand, claim.trump) : strength(hand, claim.trump);
        return value >= claim.atLeast and value <= claim.atMost;
    }
    if (claim.ranked) {
        // the order of the strains in the auction: spades, clubs, diamonds, hearts, no trump
        const auto rank = [](const int trump) { return trump == NoSuit ? 4 : trump == 2 ? 3 : trump == 3 ? 2 : trump; };
        return std::ranges::any_of(std::array{NoSuit, 0, 1, 2, 3}, [&](const int trump) {
            const auto higher = rank(trump) < rank(claim.trump) ? 1.0 : 0.0;
            return strength(hand, trump) >= claim.atLeast + higher;
        });
    }
    return std::ranges::any_of(
        std::array{NoSuit, 0, 1, 2, 3}, [&](const int trump) { return strength(hand, trump) >= claim.atLeast; });
}

// How far a deal of the unknown cards to the seat of a claim is from keeping to it (0: it keeps to it)
[[nodiscard]] inline auto claimShortfall(const Claim& claim, const Cards dealt) -> double
{
    if (keeps(claim, dealt)) { return 0.0; }
    const auto hand = dealt | claim.played;
    if (not claim.anyStrain) {
        const auto value = claim.tricks ? declarerTricks(hand, claim.trump) : strength(hand, claim.trump);
        return std::max(0.0, claim.atLeast - value) + std::max(0.0, value - claim.atMost);
    }
    const auto rank = [](const int trump) { return trump == NoSuit ? 4 : trump == 2 ? 3 : trump == 3 ? 2 : trump; };
    auto best = std::numeric_limits<double>::infinity();
    for (const auto trump : std::array{NoSuit, 0, 1, 2, 3}) {
        const auto higher = claim.ranked and rank(trump) < rank(claim.trump) ? 1.0 : 0.0;
        best = std::min(best, std::max(0.0, claim.atLeast + higher - strength(hand, trump)));
    }
    return best;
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
                 .anyStrain = tuning.anyStrainClaims != 0.0,
                 .ranked = tuning.anyStrainClaims == 2.0});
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

// The dealing of `main`: the most constrained cards first, each to a slot with room for it, by chance in proportion to
// that room (uniform when no card is constrained)
[[nodiscard]] inline auto legacyDealAny(const Knowledge& k, std::mt19937_64& rng) -> std::optional<Layout>
{
    auto need = std::array<int, 4>{};
    for (auto s = 0uz; s < Seats; ++s) { need[s] = k.sizes[s] - count(k.known[s]); }
    need[Rest] = k.restSize;
    if (need[0] + need[1] + need[2] + need[3] != count(k.unknown)) { return std::nullopt; }
    if (std::ranges::any_of(need, [](const int n) { return n < 0; })) { return std::nullopt; }
    auto cards = std::vector<int>{};
    for (auto c = k.unknown; c != 0; c &= c - 1) { cards.push_back(lowest(c)); }
    const auto options = [&](const int card) {
        auto n = 0;
        for (auto s = 0uz; s < 4; ++s) { n += (k.excluded[s] & bit(card)) == 0 ? 1 : 0; }
        return n;
    };
    for (auto attempt = 0; attempt < 64; ++attempt) {
        std::ranges::shuffle(cards, rng);
        std::ranges::stable_sort(cards, {}, options);
        auto left = need;
        auto result = Layout{k.known[0], k.known[1], k.known[2], 0};
        auto ok = true;
        for (const auto card : cards) {
            auto room = 0;
            for (auto s = 0uz; s < 4; ++s) {
                if ((k.excluded[s] & bit(card)) == 0) { room += left[s]; }
            }
            if (room == 0) {
                ok = false;
                break;
            }
            auto pick = static_cast<int>(rng() % static_cast<std::uint64_t>(room));
            for (auto s = 0uz; s < 4; ++s) {
                if ((k.excluded[s] & bit(card)) != 0) { continue; }
                if (pick < left[s]) {
                    result[s] |= bit(card);
                    --left[s];
                    break;
                }
                pick -= left[s];
            }
        }
        if (ok) { return result; }
    }
    return std::nullopt;
}

// The number of layouts that agree with the hard facts of `k` (the claims aside)
[[nodiscard]] inline auto layoutCount(const Knowledge& k) -> std::uint64_t
{ return detail::layoutPlan(k).layouts(); }

// A random deal of the unknown cards that agrees with the hard facts of the knowledge, every one as likely as any
// other: the most constrained cards first, each to a slot by chance in proportion to the layouts that leaves
[[nodiscard]] inline auto dealAny(const Knowledge& k, std::mt19937_64& rng) -> std::optional<Layout>
{
    if (tuning.uniformLayouts == 0.0) { return legacyDealAny(k, rng); }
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
    if (tuning.uniformLayouts == 0.0) {
        // `main`: a few hundred tries for a deal that keeps to the claims, else the last one
        auto layout = legacyDealAny(k, rng);
        if (not layout) {
            ++samplingStats.infeasible;
            return layout;
        }
        ++samplingStats.draws;
        const auto shortfall = [&](const Layout& l) {
            auto sum = 0.0;
            for (const auto& c : k.claims) { sum += claimShortfall(c, l[static_cast<std::size_t>(c.seat)]); }
            return sum;
        };
        const auto closest = (tuning.claimClosest == 1.0 or (tuning.claimClosest == 2.0 and inWhistForecast))
            and not std::empty(k.claims);
        auto best = layout;
        auto bestShortfall = closest ? shortfall(*layout) : 0.0;
        for (auto attempt = 0; not std::empty(k.claims) and attempt < 300; ++attempt) {
            const auto all = std::ranges::all_of(
                k.claims, [&](const Claim& c) { return keeps(c, (*layout)[static_cast<std::size_t>(c.seat)]); });
            if (all) { break; }
            auto next = legacyDealAny(k, rng);
            if (not next) { break; }
            ++samplingStats.draws;
            layout = next;
            if (closest) {
                if (const auto s = shortfall(*layout); s < bestShortfall) {
                    best = layout;
                    bestShortfall = s;
                }
            }
            if (attempt == 299) {
                ++samplingStats.exhausted;
                if (closest) { layout = best; }
            }
        }
        ++samplingStats.kept;
        return layout;
    }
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

// An all-pass deal is played by each seat for itself (`bot_all_pass.hpp`): the card to play and the forecast of a deal
[[nodiscard]] inline auto allPassCardValues(const Play& play, const Layout& layout, const std::vector<int>& candidates)
    -> std::vector<double>;
[[nodiscard]] inline auto chooseAllPassCard(
    const Play& play, const std::vector<int>& candidates, const Budget& budget, std::uint64_t seed) -> int;
[[nodiscard]] inline auto forecastAllPass(
    Solver& solver, const Layout& layout, int first, int second, int forehand, int round, int seat) -> double;

// Select only among the existing scored representatives: equivalent legal runs stay collapsed as before.
[[nodiscard]] inline auto scoredCard(
    const std::vector<int>& candidates, const std::vector<double>& scores, const int level, const int samples) -> int
{
    if (samples == 0) { return candidates.front(); }
    const auto best = static_cast<std::size_t>(std::ranges::max_element(scores) - scores.begin());
    auto card = candidates[best];
    if (tuning.lowCardTie != 0.0 and level >= 6 and level <= 10) {
        for (auto i = 0uz; i < candidates.size(); ++i) {
            if (scores[i] == scores[best] and suitOf(candidates[i]) == suitOf(card) and candidates[i] < card) {
                card = candidates[i];
            }
        }
    }
    return card;
}

// The card to play, of the legal ones
[[nodiscard]] inline auto chooseCard(
    const Play& play, const Cards legalCards, const Budget& budget, const std::uint64_t seed) -> int
{
    const auto candidates = distinctCards(legalCards, ~play.gone);
    if (std::size(candidates) == 1) { return candidates.front(); }
    if (play.stakes.contract.level == AllPass and tuning.allPassRollout != 0.0) {
        return chooseAllPassCard(play, candidates, budget, seed);
    }
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    auto scores = std::vector<double>(std::size(candidates));
    auto compared = scores;
    const auto isMiser = play.stakes.contract.level == Miser;
    const auto target = play.stakes.contract.level == AllPass ? play.position.seat : play.stakes.declarer;
    // All the hands known (open play, the last cards): every sampled deal is the same one, which is solved once. Only
    // the closed second talon card of an all-pass deal, which leads the second trick, can make them differ.
    const auto& k = play.knowledge;
    const auto known = std::ranges::all_of(std::views::iota(0, Seats), [&](const int s) {
        return count(k.known[static_cast<std::size_t>(s)]) == k.sizes[static_cast<std::size_t>(s)];
    });
    const auto once = known and not(play.stakes.contract.level == AllPass and play.position.trickNo == 0);
    const auto lateMix
        = play.stakes.contract.level == AllPass and play.position.trickNo >= static_cast<int>(tuning.lateAllPassFrom)
        ? std::clamp(tuning.lateAllPassMix, 0.0, 1.0)
        : 0.0;
    auto samples = 0;
    for (auto attempts = 0; not(once and samples == 1)
         and not budget.isOver(samples)
         and not budget.stopped()
         and attempts < budget.maxSamples * 4;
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
        const auto completed = solveWithin(solver, budget, [&] {
            for (auto i = 0uz; i < std::size(candidates); ++i) {
                const auto tricks = before
                    + (isMiser ? miserTricksAfter(solver, position, candidates[i])
                               : solver.solveAfter(position, candidates[i], Tricks - before));
                compared[i] = dealValue(play.stakes, play.position.seat, play.taken, tricks);
            }
            if (lateMix > 0.0) {
                const auto rolled = allPassCardValues(play, *layout, candidates);
                for (auto i = 0uz; i < std::size(candidates); ++i) {
                    compared[i] = (1.0 - lateMix) * compared[i] + lateMix * rolled[i];
                }
            }
            return true;
        });
        if (not completed) { break; }
        for (auto i = 0uz; i < scores.size(); ++i) { scores[i] += compared[i]; }
        ++samples;
    }
    return scoredCard(candidates, scores, play.stakes.contract.level, samples);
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

// That a pass ends in an all-pass deal when nobody has bid yet, with `unanswered` opponents still to speak, in an
// auction that starts at seven (after an all-pass deal) or at six
[[nodiscard]] inline auto openingAllPassChance(const bool startsAtSeven, const long unanswered) -> double
{
    if (unanswered == 1) {
        if (startsAtSeven and tuning.allPassChanceLast7 >= 0.0) { return tuning.allPassChanceLast7; }
        if (tuning.allPassChanceLast >= 0.0) { return tuning.allPassChanceLast; }
    }
    if (startsAtSeven and tuning.allPassChance7 >= 0.0) { return tuning.allPassChance7; }
    return tuning.allPassChance;
}

// The contracts a declarer can name: the four suits and no trump
inline constexpr auto Trumps = std::array{0, 1, 2, 3, NoSuit};

// Whether a whister whists, as the bots guess it of the others: with about the tricks the whisters need
[[nodiscard]] inline auto whistStrength(const int level) -> double
{
    const auto measured = level == 6 ? tuning.whistStrength6
        : level == 7                 ? tuning.whistStrength7
                                     : tuning.whistStrength89;
    return (measured >= 0.0 ? measured : level == 6 ? 2.0 : level == 7 ? 1.5 : 1.0) + tuning.whistShift;
}

[[nodiscard]] inline auto wouldWhist(const double handStrength, const int level) -> bool
{ return handStrength >= whistStrength(level); }

// What the deal is worth to each seat when the declarer `seat` takes `tricks` of `contract`, played out in a sampled
// deal: the defenders whist as their cards suggest, except at six spades where both must whist. They share their tricks
// by their strength.
[[nodiscard]] inline auto declaredValues(
    const Contract contract, const int seat, const Layout& layout, const int tricks) -> std::array<double, Seats>
{
    const auto d = static_cast<std::size_t>(seat);
    const auto a = (d + 1) % Seats;
    const auto b = (d + 2) % Seats;
    const auto sa = strength(layout[a], contract.trump);
    const auto sb = strength(layout[b], contract.trump);
    const auto settleFor = [&](const Whist wa, const Whist wb, const int declarerTricks) {
        auto whist = std::array<Whist, Seats>{};
        auto taken = std::array<int, Seats>{};
        whist[a] = wa;
        whist[b] = wb;
        if (contract.level >= 6 and contract.level <= 9 and wa != Whist::Whist and wb != Whist::Whist) {
            taken[d] = contract.level;
        } else {
            taken[d] = declarerTricks;
            const auto defence = Tricks - declarerTricks;
            taken[a] = static_cast<int>(std::lround(defence * (sa + 0.3) / (sa + sb + 0.6)));
            taken[b] = defence - taken[a];
        }
        return values(contractOutcome(contract, seat, whist, taken));
    };
    const auto settle = [&](const Whist wa, const Whist wb) {
        const auto whisters = (wa == Whist::Whist ? 1 : 0) + (wb == Whist::Whist ? 1 : 0);
        const auto gap = whisters == 2 ? tuning.declarerGapTwo : whisters == 1 ? tuning.declarerGapOne : 0.0;
        if (gap <= 0.0 or contract.level < 6 or contract.level > 9) { return settleFor(wa, wb, tricks); }
        // the defence doesn't see every hand as the solver does: an average of the two whole numbers about the gap
        const auto whole = static_cast<int>(gap);
        const auto part = gap - whole;
        const auto low = settleFor(wa, wb, std::min(Tricks, tricks + whole));
        if (part <= 0.0) { return low; }
        const auto high = settleFor(wa, wb, std::min(Tricks, tricks + whole + 1));
        auto mixed = std::array<double, Seats>{};
        for (auto i = 0uz; i < Seats; ++i) { mixed[i] = (1.0 - part) * low[i] + part * high[i]; }
        return mixed;
    };
    if (contract.level == 6 and contract.trump == suitIndex(PREF_SPADES)) { return settle(Whist::Whist, Whist::Whist); }
    if (contract.level < 6 or contract.level > 9) { return settle(Whist::Pass, Whist::Pass); }
    auto wa = wouldWhist(sa, contract.level) ? Whist::Whist : Whist::Pass;
    auto wb = wouldWhist(sb, contract.level) ? Whist::Whist : Whist::Pass;
    if (tuning.rationalWhist != 0.0) {
        // the second answers what pays them, knowing the first's answer; the first answers what pays them, knowing that
        const auto reply = [&](const Whist first) {
            return settle(first, Whist::Whist)[b] > settle(first, Whist::Pass)[b] ? Whist::Whist : Whist::Pass;
        };
        const auto whistPays
            = settle(Whist::Whist, reply(Whist::Whist))[a] > settle(Whist::Pass, reply(Whist::Pass))[a];
        const auto first = whistPays ? Whist::Whist : Whist::Pass;
        const auto second = reply(first);
        if (tuning.rationalWhist == 2.0) {
            wa = wa == Whist::Whist or first == Whist::Whist ? Whist::Whist : Whist::Pass;
            wb = wb == Whist::Whist or second == Whist::Whist ? Whist::Whist : Whist::Pass;
        } else {
            wa = first;
            wb = second;
        }
    }
    if (tuning.declarerHalfWhist != 0.0
        and (contract.level == 6 or contract.level == 7)
        and wa == Whist::Pass
        and wb == Whist::Pass) {
        wb = Whist::HalfWhist;
    }
    return settle(wa, wb);
}

// What declaring `contract` is worth to `seat` in a sampled deal where they take `tricks` played out
[[nodiscard]] inline auto declaringValue(
    const Contract contract, const int seat, const Layout& layout, const int tricks) -> double
{ return declaredValues(contract, seat, layout, tricks)[static_cast<std::size_t>(seat)]; }

// What the plain contracts and an all-pass deal are worth to a bidder, with the talon and the other hands sampled.
// Contracts use the solver; all-pass uses a cheap individual-play rollout. Both are estimates over sampled deals.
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

// `allPass` is false when passing can't end in an all-pass deal (another has bid): that deal is then not solved. The
// pass of such an auction is scored on the same sampled deals by `perDeal` (`contestedPassValue`), one call a deal.
[[nodiscard]] inline auto forecastBidding(
    const Cards hand,
    const int seat,
    const int forehand,
    const int passRound, // the price of an all-pass deal
    const std::vector<Claim>& claims, // of the others' bids
    const Budget& budget,
    const std::uint64_t seed,
    const bool allPass = true,
    const std::function<void(const Layout&)>& perDeal = {},
    const std::function<double(const Layout&, double)>& opening = {},
    const std::function<void(double)>& commitOpening = {}) -> Forecast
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
        if (budget.stopped()) { break; }
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto accumulated = forecast;
        auto openingValue = std::optional<double>{};
        const auto completed = solveWithin(solver, budget, [&] {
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
                    accumulated.contracts[static_cast<std::size_t>(level - 6)][i]
                        += declaringValue({.level = level, .trump = Trumps[i]}, seat, *layout, tricks);
                }
            }
            // Keep the old stream when only the all-pass solve is skipped. The contested model shares
            // its stream with the stand-alone pass evaluator and the odds, which have no talon-order draw.
            const auto lowFirst = (allPass or not perDeal) and rng() % 2 == 0;
            if (allPass) {
                // the talon cards lead the first two tricks, in a random order
                const auto talon = (*layout)[Rest];
                const auto first = lowFirst ? lowest(talon) : highest(talon);
                const auto second = lowest(talon & ~bit(first));
                const auto value = forecastAllPass(solver, *layout, first, second, forehand, passRound, seat);
                accumulated.allPass += value;
                if (opening) { openingValue = opening(*layout, value); }
            }
            // Last: a cancelled evaluation must not update the pass statistics on its own.
            if (perDeal) { perDeal(*layout); }
            return true;
        });
        if (not completed) { break; }
        if (openingValue and commitOpening) { commitOpening(*openingValue); }
        forecast = accumulated;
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
        std::vector<int> made; // the deals each contract is made on
    };
    auto candidates = std::vector<Candidate>{};
    const auto add = [&](const Cards discard, const int trump, const bool miser) {
        auto candidate
            = Candidate{.discard = discard, .trump = trump, .miser = miser, .contracts = {}, .sums = {}, .made = {}};
        for (const auto contract : allowed) {
            if ((contract.level == Miser) == miser and (miser or contract.trump == trump)) {
                candidate.contracts.push_back(contract);
            }
        }
        candidate.sums.resize(std::size(candidate.contracts));
        candidate.made.resize(std::size(candidate.contracts));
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
    auto taken = std::vector<int>(candidates.size());
    while (not std::empty(candidates) and not budget.isOver(samples)) {
        if (budget.stopped()) { break; }
        auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        const auto completed = solveWithin(solver, budget, [&] {
            for (auto c = 0uz; c < candidates.size(); ++c) {
                const auto& candidate = candidates[c];
                auto position = SolverPosition{};
                for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
                position.hands[static_cast<std::size_t>(seat)] = twelve & ~candidate.discard;
                position.seat = forehand;
                solver.reset({.trump = candidate.trump, .target = me, .maximizers = candidate.miser ? 7U & ~me : me});
                taken[c] = candidate.miser ? miserTricks(solver, position) : solver.solve(position);
            }
            return true;
        });
        if (not completed) { break; }
        for (auto c = 0uz; c < candidates.size(); ++c) {
            auto& candidate = candidates[c];
            for (auto i = 0uz; i < std::size(candidate.contracts); ++i) {
                candidate.sums[i] += declaringValue(candidate.contracts[i], seat, *layout, taken[c]);
                candidate.made[i] += not candidate.miser and taken[c] >= candidate.contracts[i].level ? 1 : 0;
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
    // A contract that is as good as sure is ordered in full (`Tuning::sureDeclare`): the highest one above the choice
    // that is made on that share of the deals, and of those the one worth the most
    if (tuning.sureDeclare > 0.0 and samples > 0 and best.discard != 0 and best.contract.level != Miser) {
        const auto chosen = best.contract.level;
        for (const auto& candidate : candidates) {
            if (candidate.miser) { continue; }
            for (auto i = 0uz; i < std::size(candidate.contracts); ++i) {
                const auto contract = candidate.contracts[i];
                const auto value = candidate.sums[i] / samples;
                const auto higher = contract.level > best.contract.level
                    or (contract.level == best.contract.level and contract.level > chosen and value > best.value);
                if (higher and candidate.made[i] >= tuning.sureDeclare * samples) {
                    best = {.discard = candidate.discard, .contract = contract, .value = value};
                }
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
    // The tricks of the seats along one best line of the declarer, whose individual winners among the defenders settle
    // a double whist (`Tuning::whistLine`); `line` tells that it is known
    std::array<int, Seats> taken{};
    bool line{};
};
struct WhistForecast {
    std::vector<DefenceSample> samples;
};

// The nodes of the search of one line of a sampled deal: more than that, the deal is settled without it
inline constexpr auto WhistLineNodes = std::uint64_t{1'000'000};

[[nodiscard]] inline auto forecastDefence(
    const Cards hand,
    const int seat,
    const int declarer,
    const int forehand,
    const Contract contract,
    const Cards talon, // shown to everyone, or none
    const Budget& budget,
    const std::uint64_t seed,
    const std::optional<Whist> partnerSaid = std::nullopt) -> WhistForecast
{
    struct Scope {
        bool before = std::exchange(inWhistForecast, true);
        Scope() = default;
        Scope(const Scope&) = delete;
        auto operator=(const Scope&) -> Scope& = delete;
        ~Scope()
        { inWhistForecast = before; }
    } const scope;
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
            {.seat = declarer,
             .trump = contract.trump,
             .atLeast = contract.level - declarerSlack(contract.level),
             .played = 0,
             .tricks = declarerClaimsTricks(contract.level)});
    }
    // what the other defender's answer tells of their hand (`Tuning::partnerWhistClaims`)
    if (const auto margin = tuning.partnerWhistClaims;
        margin > 0.0 and partnerSaid and contract.level >= 6 and contract.level <= 9) {
        const auto needed = whistStrength(contract.level);
        auto claim = Claim{.seat = static_cast<int>(partner), .trump = contract.trump, .atLeast = needed - margin};
        if (*partnerSaid != Whist::Whist) {
            claim.atLeast = -std::numeric_limits<double>::infinity();
            claim.atMost = needed + margin;
        }
        knowledge.claims.push_back(claim);
    }
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    const auto target = 1U << static_cast<unsigned>(declarer);
    while (not budget.isOver(static_cast<int>(std::size(forecast.samples)))) {
        if (budget.stopped()) { break; }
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
        const auto tricks = solveWithin(solver, budget, [&] {
            return contract.level == Miser ? miserTricks(solver, position) : solver.solve(position);
        });
        if (not tricks) { break; }
        auto next = DefenceSample{
            .declarerTricks = *tricks,
            .mine = strength(hand, contract.trump),
            .partner = strength((*layout)[partner], contract.trump)};
        // Only a whist of two settles by the tricks of each: the winners along one best line of the declarer (the
        // search of the deal is warm), as far as it is found within its nodes and the time of the decision
        if (tuning.whistLine != 0.0 and contract.level >= 6 and contract.level <= 9) {
            const auto d = static_cast<std::size_t>(declarer);
            if (next.declarerTricks == Tricks) {
                next.taken[d] = Tricks;
                next.line = true;
            } else {
                const auto cancelled = [&] { return budget.stopped(); };
                if (const auto line = solver.optimalLine(position, WhistLineNodes, cancelled);
                    line and (*line)[d] == next.declarerTricks) {
                    next.taken = *line;
                    next.line = true;
                }
            }
        }
        forecast.samples.push_back(next);
    }
    return forecast;
}

// The second defender may half-whist, when the first has passed, at six and seven. (At six spades both whist without
// being asked, which the server never asks the bots about: `declaringValue` has it for the declarer's forecasts.)
[[nodiscard]] constexpr auto mayHalfWhist(const Contract contract) noexcept -> bool
{ return contract.level == 6 or contract.level == 7; }

// The tricks of the seats in a sampled deal that the defenders answered `whist` to. Nobody whists: the declarer is
// given the contract. Otherwise the deal is played: the defenders' tricks are those of the best line of the declarer,
// each one's own when both whist (they settle by them) and `sample.line` is known, else shared by their strengths
// (only their sum matters when one of them passes).
[[nodiscard]] inline auto defenceTricks(
    const DefenceSample& sample,
    const Contract contract,
    const int seat,
    const int declarer,
    const std::array<Whist, Seats>& whist) -> std::array<int, Seats>
{
    const auto me = static_cast<std::size_t>(seat);
    const auto partner = static_cast<std::size_t>(Seats - seat - declarer);
    const auto d = static_cast<std::size_t>(declarer);
    auto tricks = std::array<int, Seats>{};
    if (whist[me] != Whist::Whist and whist[partner] != Whist::Whist) {
        tricks[d] = contract.level == Miser ? 0 : contract.level;
        return tricks;
    }
    tricks[d] = sample.declarerTricks;
    if (sample.line
        and whist[me] == Whist::Whist
        and whist[partner] == Whist::Whist
        and sample.taken[d] == sample.declarerTricks) {
        tricks[me] = sample.taken[me];
        tricks[partner] = sample.taken[partner];
        return tricks;
    }
    const auto defence = Tricks - sample.declarerTricks;
    const auto share = (sample.mine + 0.3) / (sample.mine + sample.partner + 0.6);
    tricks[me] = static_cast<int>(std::lround(defence * share));
    tricks[partner] = defence - tricks[me];
    return tricks;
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
    auto whist = std::array<Whist, Seats>{};
    whist[me] = mine;
    whist[partner] = partnerWhist.value_or(wouldWhist(sample.partner, contract.level) ? Whist::Whist : Whist::Pass);
    const auto settle = [&] {
        auto tricks = defenceTricks(sample, contract, seat, declarer, whist);
        const auto gap = tuning.closedDefenceGap;
        if (gap <= 0.0
            or contract.level < 6
            or contract.level > 9
            or whist[me] != Whist::Whist
            or whist[partner] != Whist::Whist) {
            return contractOutcome(contract, declarer, whist, tricks);
        }
        // two whisters play closed, and give the declarer more than the solver, which sees every hand
        const auto d = static_cast<std::size_t>(declarer);
        const auto shifted = [&](const int more) {
            auto t = tricks;
            for (auto k = 0; k < more and t[d] < Tricks; ++k) {
                ++t[d];
                --t[t[me] >= t[partner] ? me : partner];
            }
            return contractOutcome(contract, declarer, whist, t);
        };
        const auto whole = static_cast<int>(gap);
        const auto part = gap - whole;
        const auto low = shifted(whole);
        if (part <= 0.0) { return low; }
        const auto high = shifted(whole + 1);
        auto mixed = Outcome{};
        for (auto i = 0uz; i < Seats; ++i) {
            mixed.pool[i] = (1.0 - part) * low.pool[i] + part * high.pool[i];
            mixed.dump[i] = (1.0 - part) * low.dump[i] + part * high.dump[i];
            for (auto j = 0uz; j < Seats; ++j) {
                mixed.whists[i][j] = (1.0 - part) * low.whists[i][j] + part * high.whists[i][j];
            }
        }
        return mixed;
    };
    if (not partnerWhist and tuning.rationalPartner != 0.0 and contract.level >= 6 and contract.level <= 9) {
        const auto guessed = whist[partner];
        whist[partner] = Whist::Whist;
        const auto ifWhist = values(settle())[partner];
        whist[partner] = Whist::Pass;
        const auto ifPass = values(settle())[partner];
        const auto pays = ifWhist > ifPass;
        whist[partner]
            = pays or (tuning.rationalPartner == 2.0 and guessed == Whist::Whist) ? Whist::Whist : Whist::Pass;
    }
    return settle();
}

// What whisting (or passing) is worth to the whister `seat`; the partner whists or passes as `partnerWhist`, or, when
// they haven't decided yet, as their cards in each deal suggest. The whisters' tricks are shared by their strengths, or
// are each one's own where the forecast has them.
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
    auto whist = std::array<Whist, Seats>{};
    if (wouldWhist(sample.partner, contract.level)) {
        whist[partner] = Whist::Whist;
    } else {
        whist[me] = Whist::HalfWhist;
    }
    return values(
        contractOutcome(contract, declarer, whist, defenceTricks(sample, contract, seat, declarer, whist)))[me];
}

[[nodiscard]] inline auto halfWhistValue(
    const WhistForecast& forecast, const Contract contract, const int seat, const int declarer) -> double
{
    if (forecast.samples.empty()) { return 0.0; }
    auto sum = 0.0;
    for (const auto& sample : forecast.samples) { sum += halfWhistSampleValue(sample, contract, seat, declarer); }
    return sum / static_cast<double>(forecast.samples.size());
}

// How the partner, answering after the first defender's pass, would answer in a sampled deal, as their cards suggest (a
// stand-in for their own forecast): they whist with the strength a defender needs; otherwise they half-whist where it
// is open to them (the declarer pays it, and the first defender may still whist); otherwise they pass.
[[nodiscard]] inline auto sampledAnswer(const DefenceSample& sample, const Contract contract) -> Whist
{
    if (wouldWhist(sample.partner, contract.level)) { return Whist::Whist; }
    return mayHalfWhist(contract) ? Whist::HalfWhist : Whist::Pass;
}

// What the first defender's pass is worth while the partner hasn't answered, with the legal answers that follow it: the
// partner whists, passes, or half-whists (six and seven), which asks the first defender again, once. They then whist,
// which makes the half-whister a passer, or pass. That second answer is one choice for all the deals in which it is
// asked, the one worth more on average (the first defender doesn't know which deal it is), as `trustValues` has it.
[[nodiscard]] inline auto firstPassValue(
    const WhistForecast& forecast, const Contract contract, const int seat, const int declarer) -> double
{
    if (std::empty(forecast.samples)) { return 0.0; }
    const auto me = static_cast<std::size_t>(seat);
    auto sum = 0.0;
    auto again = 0.0; // of the deals in which the first defender is asked again: they whist alone
    auto pass = 0.0; // and they pass
    for (const auto& sample : forecast.samples) {
        const auto answer = sampledAnswer(sample, contract);
        if (answer == Whist::HalfWhist) {
            again += values(defenceSampleOutcome(sample, contract, seat, declarer, Whist::Whist, Whist::Pass))[me];
            pass += values(defenceSampleOutcome(sample, contract, seat, declarer, Whist::Pass, Whist::HalfWhist))[me];
        } else {
            sum += values(defenceSampleOutcome(sample, contract, seat, declarer, Whist::Pass, answer))[me];
        }
    }
    return (sum + std::max(again, pass)) / static_cast<double>(std::size(forecast.samples));
}

// What the three answers of a whister are worth, for the decision and for the odds shown, on the same forecast.
// `partnerWhist` is the partner's public answer (a half-whist when the first defender is asked again), none when they
// haven't answered; `halfOpen` is whether a half-whist is open to the whister now.
struct DefenceChoices {
    double whist{};
    double pass{};
    double half = -std::numeric_limits<double>::infinity(); // only when `halfOpen`
};

[[nodiscard]] inline auto defenceChoices(
    const WhistForecast& forecast,
    const Contract contract,
    const int seat,
    const int declarer,
    const std::optional<Whist> partnerWhist,
    const bool halfOpen) -> DefenceChoices
{
    // a whist after the partner's half-whist turns it into a pass
    const auto partnerIfWhist = partnerWhist == Whist::HalfWhist ? std::optional{Whist::Pass} : partnerWhist;
    auto result = DefenceChoices{};
    result.whist = defenceValue(forecast, contract, seat, declarer, Whist::Whist, partnerIfWhist);
    result.pass = not partnerWhist and tuning.whistSequence != 0.0 and contract.level >= 6 and contract.level <= 9
        ? firstPassValue(forecast, contract, seat, declarer)
        : defenceValue(forecast, contract, seat, declarer, Whist::Pass, partnerWhist);
    if (halfOpen) { result.half = halfWhistValue(forecast, contract, seat, declarer); }
    return result;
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

#include "bot_all_pass.hpp"
