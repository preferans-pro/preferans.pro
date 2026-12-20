// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The practice bots: the rules they play by, the exact play of a known deal, what a seat may know, and their decisions.

#include "bot_odds.hpp"
#include "bot_offer.hpp"
#include "bot_turn.hpp"
#include "common/common.hpp"
#include "server.hpp"

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace pref {
namespace {

using namespace bot;

[[nodiscard]] auto cards(const std::initializer_list<std::string_view> names) -> Cards
{
    auto result = Cards{};
    for (const auto name : names) {
        const auto card = encode(name);
        REQUIRE(card >= 0);
        result |= bit(card);
    }
    return result;
}

// Plain minimax: every legal card, no table, no equivalent cards
[[nodiscard]] auto bruteForce(const Solver& solver, const SolverRules& rules, const SolverPosition& p) -> int
{
    const auto hand = p.hands[static_cast<std::size_t>(p.seat)];
    if (hand == 0) { return 0; }
    const auto maximize = ((rules.maximizers >> static_cast<unsigned>(p.seat)) & 1U) != 0;
    auto best = maximize ? -1 : bot::Tricks + 1;
    for (auto m = legal(hand, p.lead, rules.trump); m != 0; m &= m - 1) {
        auto next = p;
        const auto gained = solver.play(next, lowest(m));
        const auto value = gained + bruteForce(solver, rules, next);
        best = maximize ? std::max(best, value) : std::min(best, value);
    }
    return best;
}

} // namespace

TEST_CASE("the solver plays a known deal out exactly", "[bot]")
{
    auto rng = std::mt19937_64{2026};
    auto solver = Solver{};
    for (auto n = 0; n < 1500; ++n) {
        INFO("position " << n);
        const auto allPass = n % 3 == 0;
        const auto perHand = 2 + static_cast<int>(rng() % 4);
        auto deck = std::vector<int>(32);
        std::iota(deck.begin(), deck.end(), 0);
        std::ranges::shuffle(deck, rng);
        auto rules = SolverRules{};
        auto position = SolverPosition{};
        for (auto i = 0; i < Seats * perHand; ++i) {
            position.hands[static_cast<std::size_t>(i / perHand)] |= bit(deck[static_cast<std::size_t>(i)]);
        }
        // a contract, a misère, or a player of an all-pass deal against the other two
        const auto kind = static_cast<int>(rng() % 3);
        rules.target = 1U << static_cast<unsigned>(rng() % 3);
        rules.maximizers = kind == 0 ? rules.target : 7U & ~rules.target;
        rules.trump = allPass or kind == 1 or rng() % 4 == 0 ? NoSuit : static_cast<int>(rng() % 4);
        position.seat = static_cast<int>(rng() % 3);
        if (allPass) {
            rules.allPass = true;
            rules.forehand = static_cast<int>(rng() % 3);
            rules.talonSuits = {static_cast<int>(rng() % 4), static_cast<int>(rng() % 4)};
            position.trickNo = static_cast<int>(rng() % 2);
            position.seat = rules.forehand;
            position.lead = rules.talonSuits[static_cast<std::size_t>(position.trickNo)];
        }
        solver.reset(rules);
        // a trick being played
        for (auto played = static_cast<int>(rng() % 3); played > 0; --played) {
            const auto m = legal(position.hands[static_cast<std::size_t>(position.seat)], position.lead, rules.trump);
            auto pick = m;
            for (auto k = rng() % static_cast<unsigned>(count(m)); k > 0; --k) { pick &= pick - 1; }
            std::ignore = solver.play(position, lowest(pick));
        }
        const auto exact = bruteForce(solver, rules, position);
        REQUIRE(solver.solve(position) == exact);
        const auto cap = 1 + static_cast<int>(rng() % 3);
        REQUIRE(solver.solve(position, cap) == std::min(exact, cap));
        for (auto m = legal(position.hands[static_cast<std::size_t>(position.seat)], position.lead, rules.trump);
             m != 0;
             m &= m - 1) {
            auto next = position;
            const auto gained = solver.play(next, lowest(m));
            REQUIRE(solver.solveAfter(position, lowest(m)) == gained + bruteForce(solver, rules, next));
        }
    }
}

TEST_CASE("the solver follows the rules of an all-pass deal", "[bot]")
{
    // The first trick is under the seven of diamonds: forehand (seat 0) led the ace of spades, seat 1 the ace of clubs,
    // and seat 2 must follow with the eight of diamonds, which wins it. The second talon card is the king of spades:
    // forehand leads again, under spades, and seat 2's ace of hearts takes nothing.
    auto rules = SolverRules{
        .trump = NoSuit,
        .target = 4U,
        .maximizers = 3U,
        .allPass = true,
        .forehand = 0,
        .talonSuits = {suitIndex(PREF_DIAMONDS), suitIndex(PREF_SPADES)}};
    auto solver = Solver{rules};
    auto position = SolverPosition{};
    position.hands = {cards({"8_of_spades"}), cards({"9_of_hearts"}), cards({"8_of_diamonds", "ace_of_hearts"})};
    position.seat = 0;
    position.lead = suitIndex(PREF_DIAMONDS);
    std::ignore = solver.play(position, encode("ace_of_spades"));
    // the hands had a card more: the one that was played
    position.hands[1] |= cards({"ace_of_clubs"});
    std::ignore = solver.play(position, encode("ace_of_clubs"));
    REQUIRE(position.seat == 2);
    REQUIRE(solver.solve(position) == 1);
}

TEST_CASE("the bots value a deal as the game settles it", "[bot]")
{
    // The port of the scoring agrees with the server's (`calculateDealScore`), and the values add up to zero
    const auto ids = std::array<PlayerId, Seats>{"a", "b", "c"};
    const auto choices = std::array{Whist::Pass, Whist::Whist, Whist::HalfWhist};
    const auto serverChoice = [](const Whist w) {
        return w == Whist::Whist    ? WhistingChoice::Whist
            : w == Whist::HalfWhist ? WhistingChoice::HalfWhist
                                    : WhistingChoice::Pass;
    };
    auto rng = std::mt19937_64{7};
    for (auto n = 0; n < 2000; ++n) {
        const auto level = std::array{Miser, 6, 7, 8, 9, 10}[rng() % 6];
        const auto contract
            = Contract{.level = level, .trump = level == Miser ? NoSuit : static_cast<int>(rng() % 5) - 1};
        const auto declarer = static_cast<int>(rng() % 3);
        auto tricks = std::array<int, Seats>{};
        auto left = bot::Tricks;
        for (auto s = 0uz; s < Seats - 1; ++s) {
            tricks[s] = static_cast<int>(rng() % static_cast<std::uint64_t>(left + 1));
            left -= tricks[s];
        }
        tricks[2] = left;
        auto whist = std::array<Whist, Seats>{};
        for (auto& w : whist) { w = choices[rng() % 3]; }
        if (whist[(static_cast<std::size_t>(declarer) + 1) % 3] == Whist::HalfWhist
            and whist[(static_cast<std::size_t>(declarer) + 2) % 3] == Whist::HalfWhist) {
            continue; // not a deal that can happen
        }
        const auto downThree = level >= 6 and rng() % 8 == 0;
        if (downThree) { // the declarer gives up three tricks of the contract
            const auto d = static_cast<std::size_t>(declarer);
            tricks[(d + 1) % 3] += tricks[d] - (level - 3);
            tricks[d] = level - 3;
            if (tricks[(d + 1) % 3] < 0) { continue; }
        }
        auto whisters = std::vector<Whister>{};
        const auto d = static_cast<std::size_t>(declarer);
        for (const auto s : {(d + 1) % Seats, (d + 2) % Seats}) {
            whisters.push_back({ids[s], serverChoice(whist[s]), tricks[s]});
        }
        const auto expected = calculateDealScore(
            {},
            {.id = ids[static_cast<std::size_t>(declarer)],
             .contractLevel = level == Miser ? ContractLevel::Miser : static_cast<ContractLevel>(level - 6),
             .tricksTaken = tricks[static_cast<std::size_t>(declarer)],
             .isDownThreeTricks = downThree},
            whisters);
        const auto outcome = contractOutcome(contract, declarer, whist, tricks, downThree);
        for (auto s = 0uz; s < Seats; ++s) {
            INFO(n << ", seat " << s);
            const auto& e = expected.at(ids[s]);
            REQUIRE(outcome.pool[s] == e.pool);
            REQUIRE(outcome.dump[s] == e.dump);
            for (auto q = 0uz; q < Seats; ++q) {
                const auto it = e.whists.find(ids[q]);
                REQUIRE(outcome.whists[s][q] == (it == e.whists.end() ? 0 : it->second));
            }
        }
        const auto v = values(outcome);
        REQUIRE(std::abs(v[0] + v[1] + v[2]) < 1e-9);
    }
    // a contract made is worth something to its declarer, failed it costs
    const auto whist = std::array{Whist::Whist, Whist::Whist, Whist::Whist};
    CHECK(values(contractOutcome({.level = 6, .trump = 0}, 0, whist, {6, 2, 2}))[0] > 0);
    CHECK(values(contractOutcome({.level = 6, .trump = 0}, 0, whist, {5, 3, 2}))[0] < 0);
    CHECK(values(contractOutcome({.level = Miser, .trump = NoSuit}, 1, whist, {5, 0, 5}))[1] > 0);
    CHECK(values(allPassOutcome(1, {0, 4, 6}))[0] > 0);
    CHECK(values(allPassOutcome(1, {0, 4, 6}))[2] < values(allPassOutcome(1, {0, 4, 6}))[1]);
}

TEST_CASE("the bot forecasts both compulsory whists at six spades", "[bot]")
{
    // the settlement itself, without the tricks a defence that can't see every hand gives away (`Tuning::*Gap`)
    struct NoGaps {
        Tuning saved = tuning;
        NoGaps()
        { tuning.declarerGapTwo = tuning.declarerGapOne = tuning.closedDefenceGap = 0.0; }
        NoGaps(const NoGaps&) = delete;
        auto operator=(const NoGaps&) -> NoGaps& = delete;
        ~NoGaps()
        { tuning = saved; }
    };
    const auto noGaps = NoGaps{};
    const auto stalingrad = parseContract(PREF_SIX PREF_SPADE);
    auto layout = Layout{};
    // Split the five low cards of each suit between two weak defenders.
    for (auto suit = 0; suit < 4; ++suit) {
        for (auto rank = 0; rank < 5; ++rank) {
            layout[static_cast<std::size_t>(1 + (suit + rank) % 2)] |= bit(suit * 8 + rank);
        }
    }
    REQUIRE_FALSE(wouldWhist(strength(layout[1], stalingrad.trump), stalingrad.level));
    REQUIRE_FALSE(wouldWhist(strength(layout[2], stalingrad.trump), stalingrad.level));
    for (const auto tricks : {5, 6}) {
        const auto defence = bot::Tricks - tricks;
        const auto score = calculateDealScore(
            {},
            {"a", ContractLevel::Six, tricks, false},
            {{"b", WhistingChoice::Whist, (defence + 1) / 2}, {"c", WhistingChoice::Whist, defence / 2}});
        const auto& declarer = score.at("a");
        const auto& first = score.at("b");
        const auto& second = score.at("c");
        const auto expected = (20.0 * (declarer.pool - declarer.dump) + 10.0 * (first.dump + second.dump)) / 3.0
            - first.whists.at("a")
            - second.whists.at("a");
        CHECK(declaringValue(stalingrad, 0, layout, tricks) == Catch::Approx(expected));
    }
    const auto voluntary = parseContract(PREF_SIX PREF_CLUB);
    CHECK(declaringValue(voluntary, 0, layout, 5) > 0); // a six clubs can be made without play
}

TEST_CASE("the bots deal the cards they don't see as they may lie", "[bot]")
{
    auto k = Knowledge{};
    k.known = {cards({"ace_of_spades", "king_of_spades"}), 0, 0};
    k.sizes = {2, 3, 3};
    k.restSize = 2;
    const auto unknown = cards(
        {"7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds"});
    k.unknown = unknown;
    // seat 1 has shown it has no clubs; the diamonds are the declarer's (seat 2) or discarded
    k.excluded[1] = unknown & suitCards(suitIndex(PREF_CLUBS));
    k.excluded[1] |= unknown & suitCards(suitIndex(PREF_DIAMONDS));
    auto rng = std::mt19937_64{3};
    auto seen = std::map<std::pair<int, int>, int>{};
    for (auto n = 0; n < 400; ++n) {
        const auto layout = sample(k, rng);
        REQUIRE(layout);
        REQUIRE((*layout)[0] == k.known[0]);
        REQUIRE(count((*layout)[1]) == 3);
        REQUIRE(count((*layout)[2]) == 3);
        REQUIRE(count((*layout)[Rest]) == 2);
        REQUIRE(((*layout)[1] | (*layout)[2] | (*layout)[Rest]) == unknown);
        REQUIRE(((*layout)[1] & k.excluded[1]) == 0);
        for (auto c = unknown; c != 0; c &= c - 1) {
            for (auto s = 1; s < 4; ++s) {
                if (((*layout)[static_cast<std::size_t>(s)] & bit(lowest(c))) != 0) { ++seen[{lowest(c), s}]; }
            }
        }
    }
    // every card that may be anywhere turns up everywhere
    CHECK(seen[{encode("7_of_clubs"), 2}] > 0);
    CHECK(seen[{encode("7_of_clubs"), Rest}] > 0);
    CHECK(seen[{encode("7_of_hearts"), 1}] > 0);
    // impossible knowledge is no deal
    k.excluded[2] = unknown;
    k.excluded[Rest] = unknown;
    CHECK_FALSE(sample(k, rng));
}

namespace {

// Every layout of the unknown cards that agrees with the hard facts, by trying every card in every slot
[[nodiscard]] auto everyLayout(const Knowledge& k) -> std::set<Layout>
{
    auto result = std::set<Layout>{};
    auto unknown = std::vector<int>{};
    for (auto c = k.unknown; c != 0; c &= c - 1) { unknown.push_back(lowest(c)); }
    auto total = 1uz;
    for (auto i = 0uz; i < std::size(unknown); ++i) { total *= 4; }
    for (auto code = 0uz; code < total; ++code) {
        auto layout = Layout{k.known[0], k.known[1], k.known[2], 0};
        auto rest = code;
        auto allowed = true;
        for (const auto card : unknown) {
            const auto slot = rest % 4;
            rest /= 4;
            allowed = allowed and (k.excluded[slot] & bit(card)) == 0;
            layout[slot] |= bit(card);
        }
        for (auto s = 0uz; s < Seats; ++s) { allowed = allowed and count(layout[s]) == k.sizes[s]; }
        allowed = allowed and count(layout[Rest]) == k.restSize;
        if (allowed) { result.insert(layout); }
    }
    return result;
}

// The cards of the tiny deals of the tests: an ace and a king of spades, three clubs, two hearts
const auto TinyCards = std::array{
    "ace_of_spades", "king_of_spades", "7_of_clubs", "8_of_clubs", "9_of_clubs", "7_of_hearts", "8_of_hearts"};

[[nodiscard]] auto tiny(const std::size_t at) -> Cards
{ return bit(encode(TinyCards[at])); }

// The changed judgement calls of a test, put back at its end whatever happens
struct TuningScope {
    Tuning saved = tuning;

    TuningScope() = default;
    TuningScope(const TuningScope&) = delete;
    auto operator=(const TuningScope&) -> TuningScope& = delete;

    ~TuningScope()
    { tuning = saved; }
};

} // namespace

TEST_CASE("the bots deal the unseen cards exactly uniformly over what is possible", "[bot]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.uniformLayouts = 1.0;
    SECTION("an asymmetric tiny deal has the layouts counted by hand, each as likely")
    {
        // five cards: seat 1 takes two and has no clubs, seat 2 takes two, the rest takes one and has no spade
        auto k = Knowledge{};
        k.sizes = {0, 2, 2};
        k.restSize = 1;
        k.unknown = tiny(0) | tiny(1) | tiny(2) | tiny(3) | tiny(5);
        k.excluded[1] = tiny(2) | tiny(3);
        k.excluded[Rest] = tiny(0) | tiny(1);
        // the rest holds 7 of hearts (the clubs go to seat 2, the spades to seat 1): 1 layout; or one of the clubs, and
        // seat 2 takes the other and one of three cards: 3 each; 7 layouts in all
        CHECK(layoutCount(k) == 7U);
        const auto support = everyLayout(k);
        REQUIRE(std::size(support) == 7U);
        auto rng = std::mt19937_64{11};
        auto seen = std::map<Layout, int>{};
        for (auto n = 0; n < 7000; ++n) {
            const auto layout = dealAny(k, rng);
            REQUIRE(layout);
            REQUIRE(support.contains(*layout));
            ++seen[*layout];
        }
        REQUIRE(std::size(seen) == 7U); // the whole support turns up
        for (const auto& [layout, n] : seen) {
            CHECK(n > 1000 - 150); // 1000 each, 5 standard errors of 29 about
            CHECK(n < 1000 + 150);
        }
        // the table of counts follows the facts, which are not copied: a fact changed gives the new count
        k.excluded[1] |= tiny(5);
        CHECK(layoutCount(k) == 3U);
        CHECK(std::size(everyLayout(k)) == 3U);
    }

    SECTION("the counts of many asymmetric tiny deals are those of the enumeration")
    {
        auto rng = std::mt19937_64{5};
        for (auto round = 0; round < 60; ++round) {
            auto k = Knowledge{};
            k.unknown = 0;
            for (auto i = 0uz; i < std::size(TinyCards) - 1; ++i) { k.unknown |= tiny(i); }
            auto left = count(k.unknown);
            for (auto s = 0uz; s < Seats; ++s) {
                k.sizes[s] = static_cast<int>(rng() % static_cast<std::uint64_t>(left + 1));
                left -= k.sizes[s];
            }
            k.restSize = left;
            for (auto& excluded : k.excluded) {
                excluded = static_cast<Cards>(rng()) & k.unknown & static_cast<Cards>(rng());
            }
            const auto support = everyLayout(k);
            CHECK(layoutCount(k) == std::size(support));
            auto draws = std::mt19937_64{static_cast<std::uint64_t>(round)};
            for (auto n = 0; n < 20; ++n) {
                const auto layout = dealAny(k, draws);
                CHECK(layout.has_value() == not support.empty());
                if (layout) { CHECK(support.contains(*layout)); }
            }
        }
    }

    SECTION("cards with the same slots to go to need no table, and are as uniform")
    {
        const auto unknown = tiny(0) | tiny(1) | tiny(2) | tiny(3);
        const auto plan = dealing::Plan{unknown, {0, 1, 2, 1}, {}};
        CHECK(plan.isSingleGroup());
        CHECK(plan.states() == 0U);
        CHECK(plan.layouts() == 12U); // 4! / (1! 2! 1!)
        // the same exclusion for every card changes nothing
        const auto same = dealing::Plan{unknown, {0, 1, 2, 1}, {unknown, 0, 0, 0}};
        CHECK(same.isSingleGroup());
        CHECK(same.layouts() == 12U);
        auto rng = std::mt19937_64{2};
        auto seen = std::map<Layout, int>{};
        for (auto n = 0; n < 12000; ++n) {
            auto slots = Layout{};
            plan.deal(rng, slots);
            REQUIRE(count(slots[1]) == 1);
            REQUIRE(count(slots[2]) == 2);
            REQUIRE(count(slots[Rest]) == 1);
            ++seen[slots];
        }
        REQUIRE(std::size(seen) == 12U);
        for (const auto& [layout, n] : seen) {
            CHECK(n > 1000 - 150);
            CHECK(n < 1000 + 150);
        }
        // different slots for different cards do need one, and no slot that is full takes a card
        const auto other = dealing::Plan{unknown, {0, 1, 2, 1}, {0, tiny(2), 0, 0}};
        CHECK_FALSE(other.isSingleGroup());
        CHECK(other.states() > 0U);
        CHECK(other.layouts() == 9U); // 12 less the 3 that give seat 1 the 7 of clubs
    }

    SECTION("a deal of every card has counts that fit 64 bits")
    {
        const auto all = dealing::Plan{0xFFFFFFFFU, {8, 8, 8, 8}, {}};
        CHECK(all.layouts() == 99561092450391000ULL); // 32! / (8!)^4
        // a typical unseen set: 22 cards, 10 and 10 and the 2 of the talon, with a void for each of the hands
        auto k = Knowledge{};
        k.known[0] = 0xFFC00000U;
        k.sizes = {10, 10, 10};
        k.restSize = 2;
        k.unknown = ~k.known[0];
        CHECK(layoutCount(k) == 42678636U); // 22! / (10! 10! 2!)
        k.excluded[1] = k.unknown & suitCards(0);
        k.excluded[2] = k.unknown & suitCards(1);
        CHECK(layoutCount(k) < 42678636U);
        auto rng = std::mt19937_64{9};
        for (auto n = 0; n < 200; ++n) {
            const auto layout = dealAny(k, rng);
            REQUIRE(layout);
            CHECK(((*layout)[1] & k.excluded[1]) == 0);
            CHECK(((*layout)[2] & k.excluded[2]) == 0);
        }
    }

    SECTION("facts that can't hold leave no layout")
    {
        auto k = Knowledge{};
        k.sizes = {0, 2, 1};
        k.restSize = 0;
        k.unknown = tiny(0) | tiny(1) | tiny(2);
        auto rng = std::mt19937_64{1};
        CHECK(layoutCount(k) == 3U);
        k.sizes = {0, 2, 2}; // a card short
        CHECK(layoutCount(k) == 0U);
        CHECK_FALSE(dealAny(k, rng));
        k.sizes = {0, 2, 1};
        k.excluded[1] = k.unknown; // seat 1 can't have any card
        CHECK(layoutCount(k) == 0U);
        const auto before = samplingStats.infeasible;
        CHECK_FALSE(sample(k, rng));
        CHECK(samplingStats.infeasible == before + 1);
    }
}

TEST_CASE("a defender reads the other defender's answer", "[bot]")
{
    // seat 1 defends 7♥ of seat 0; seat 2 has answered. With a margin of 0.5, a pass or a half-whist leaves the partner
    // at most the strength a whister needs plus 0.5, a whist at least that strength less 0.5.
    const auto restore = TuningScope{};
    const auto seven = Contract{.level = 7, .trump = 2};
    const auto hand = cards(
        {"ace_of_spades",
         "king_of_spades",
         "7_of_spades",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_diamonds",
         "8_of_diamonds",
         "9_of_diamonds",
         "7_of_hearts",
         "8_of_hearts"});
    const auto forecastOf = [&](const std::optional<Whist> said) {
        return forecastDefence(hand, 1, 0, 0, seven, 0, Budget{.maxSamples = 40, .minSamples = 40}, 3, said);
    };
    const auto needed = whistStrength(7);
    tuning.partnerWhistClaims = 0.0;
    const auto free = forecastOf(Whist::Pass);
    REQUIRE(std::size(free.samples) == 40);
    CHECK(std::ranges::any_of(free.samples, [&](const DefenceSample& s) { return s.partner > needed + 0.5; }));
    tuning.partnerWhistClaims = 0.5;
    for (const auto said : {Whist::Pass, Whist::HalfWhist}) {
        const auto weak = forecastOf(said);
        REQUIRE(std::size(weak.samples) == 40);
        CHECK(std::ranges::all_of(weak.samples, [&](const DefenceSample& s) { return s.partner <= needed + 0.5; }));
    }
    const auto strong = forecastOf(Whist::Whist);
    REQUIRE(std::size(strong.samples) == 40);
    CHECK(std::ranges::all_of(strong.samples, [&](const DefenceSample& s) { return s.partner >= needed - 0.5; }));
    // nothing is read before the partner answers
    const auto unanswered = forecastOf(std::nullopt);
    CHECK(std::ranges::any_of(unanswered.samples, [&](const DefenceSample& s) { return s.partner > needed + 0.5; }));
}

TEST_CASE("the chance of an all-pass deal after a pass depends on the seat and on the auction's start", "[bot]")
{
    const auto restore = TuningScope{};
    // by default: one chance in an auction from six, the measured ones in an auction from seven
    CHECK(openingAllPassChance(false, 2) == Catch::Approx(0.5));
    CHECK(openingAllPassChance(false, 1) == Catch::Approx(0.5));
    CHECK(openingAllPassChance(true, 2) == Catch::Approx(0.67));
    CHECK(openingAllPassChance(true, 1) == Catch::Approx(0.78));
    tuning.allPassChance7 = -1.0;
    tuning.allPassChanceLast7 = -1.0;
    CHECK(openingAllPassChance(true, 1) == Catch::Approx(0.5));
    tuning.allPassChance = 0.47;
    tuning.allPassChanceLast = 0.59;
    CHECK(openingAllPassChance(false, 2) == Catch::Approx(0.47));
    CHECK(openingAllPassChance(false, 1) == Catch::Approx(0.59));
    CHECK(openingAllPassChance(true, 2) == Catch::Approx(0.47));
    tuning.allPassChance7 = 0.67;
    tuning.allPassChanceLast7 = 0.78;
    CHECK(openingAllPassChance(true, 2) == Catch::Approx(0.67));
    CHECK(openingAllPassChance(true, 1) == Catch::Approx(0.78));
    CHECK(openingAllPassChance(false, 1) == Catch::Approx(0.59));
}

TEST_CASE("a bid claims a contract that ranks at least as high as itself", "[bot]")
{
    // 6♥ with a bidder's slack of 2.5: 3.5 in hearts or no trump, 4.5 in spades, clubs or diamonds (7♠ is the lowest
    // contract of those suits that ranks above 6♥)
    const auto restore = TuningScope{};
    tuning.bidSlack = 2.5;
    const auto claimOf = [](const double mode) {
        tuning.anyStrainClaims = mode;
        return bidClaims({"", PREF_SIX PREF_HEART, ""}, 0).front();
    };
    const auto fourSpades = cards({"ace_of_spades", "king_of_spades", "queen_of_spades", "9_of_spades"});
    const auto fiveSpades = fourSpades | cards({"8_of_spades"});
    const auto fourHearts = cards({"ace_of_hearts", "king_of_hearts", "queen_of_hearts", "9_of_hearts"});
    REQUIRE(strength(fourSpades, 0) == Catch::Approx(4.0));
    REQUIRE(strength(fiveSpades, 0) == Catch::Approx(5.0));
    REQUIRE(strength(fourHearts, 2) == Catch::Approx(4.0));
    // as on `main`: the suit of the bid
    CHECK_FALSE(keeps(claimOf(0.0), fourSpades));
    CHECK_FALSE(keeps(claimOf(0.0), fiveSpades));
    CHECK(keeps(claimOf(0.0), fourHearts));
    // the best strain at the level of the bid
    CHECK(keeps(claimOf(1.0), fourSpades));
    CHECK(keeps(claimOf(1.0), fiveSpades));
    CHECK(keeps(claimOf(1.0), fourHearts));
    // a contract that ranks at least as high: spades need the next level
    CHECK_FALSE(keeps(claimOf(2.0), fourSpades));
    CHECK(keeps(claimOf(2.0), fiveSpades));
    CHECK(keeps(claimOf(2.0), fourHearts));
}

TEST_CASE("the claims of the bots weigh the layouts, and are observable", "[bot]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.uniformLayouts = 1.0;
    tuning.anyStrainClaims = 1.0;
    // six cards, seat 1 takes three: it has the ace of spades in 10 of the 20 layouts, and only then the strength of 1
    auto k = Knowledge{};
    k.sizes = {0, 3, 3};
    k.restSize = 0;
    k.unknown = tiny(0) | tiny(2) | tiny(3) | tiny(4) | tiny(5) | tiny(6);
    REQUIRE(layoutCount(k) == 20U);
    k.claims.push_back({.seat = 1, .trump = NoSuit, .atLeast = 1.0, .played = 0, .anyStrain = true});
    const auto withAce = [&](const std::optional<Layout>& layout) { return ((*layout)[1] & tiny(0)) != 0; };
    const auto run = [&](const double chance, const int draws) {
        const auto scope = TuningScope{};
        tuning.claimFloor = chance;
        const auto before = samplingStats;
        auto rng = std::mt19937_64{21};
        auto aces = 0;
        for (auto n = 0; n < draws; ++n) {
            const auto layout = sample(k, rng);
            REQUIRE(layout);
            aces += withAce(layout) ? 1 : 0;
        }
        auto stats = samplingStats;
        stats.calls -= before.calls;
        stats.draws -= before.draws;
        stats.kept -= before.kept;
        stats.floored -= before.floored;
        stats.exhausted -= before.exhausted;
        return std::pair{static_cast<double>(aces) / draws, stats};
    };

    SECTION("a floor makes the layouts that break a claim less likely, not impossible")
    {
        const auto [share, stats] = run(0.25, 20000);
        // the ace is kept by 10 layouts of 1, the others 10 of 0.25: 10 / (10 + 2.5) = 0.8 (the standard error is
        // 0.003)
        CHECK(share == Catch::Approx(0.8).margin(0.02));
        CHECK(stats.calls == 20000U);
        CHECK(stats.kept + stats.floored + stats.exhausted == 20000U);
        CHECK(stats.kept > 0U);
        CHECK(stats.floored > 0U);
        CHECK(stats.exhausted == 0U);
        CHECK(stats.draws > stats.calls); // the layouts that broke the claim were drawn again
    }

    SECTION("a floor of 0 makes the claim hard, and says so when no layout can keep it")
    {
        const auto [share, stats] = run(0.0, 400);
        CHECK(share == 1.0);
        CHECK(stats.floored == 0U);
        CHECK(stats.exhausted == 0U);
        k.claims.front().atLeast = 9.0; // no hand has it
        const auto [none, gave] = run(0.0, 20);
        CHECK(gave.exhausted == 20U); // each gave up after `MaxClaimDraws` draws, and still dealt a layout
        CHECK(gave.draws == 20U * MaxClaimDraws);
        CHECK(gave.kept == 0U);
    }

    SECTION("with a floor, a claim no layout keeps costs about 1 / floor draws and gives up never")
    {
        k.claims.front().atLeast = 9.0;
        const auto [share, stats] = run(0.05, 2000);
        CHECK(stats.floored == 2000U);
        CHECK(stats.exhausted == 0U);
        CHECK(stats.draws < 2000U * 40U); // 20 on average
        CHECK(share == Catch::Approx(0.5).margin(0.05)); // the ace is where it is
    }

    SECTION("a bid claims the strength of its level in the best strain, a declaration the strength in its suit")
    {
        // five low hearts: the long trumps are worth two tricks with hearts, nothing in the other strains
        const auto hearts = cards({"7_of_hearts", "8_of_hearts", "9_of_hearts", "10_of_hearts", "jack_of_hearts"});
        const auto spades = Claim{.seat = 1, .trump = suitIndex(PREF_SPADES), .atLeast = 2.0, .played = 0};
        const auto named = Claim{.seat = 1, .trump = suitIndex(PREF_HEARTS), .atLeast = 2.0, .played = 0};
        const auto bid
            = Claim{.seat = 1, .trump = suitIndex(PREF_SPADES), .atLeast = 2.0, .played = 0, .anyStrain = true};
        CHECK_FALSE(Claim{}.anyStrain); // the claims of a declaration keep their suit
        CHECK_FALSE(keeps(spades, hearts));
        CHECK(keeps(named, hearts));
        CHECK(keeps(bid, hearts)); // a 7 of spades bidder may as well hold hearts: the bots bid the cheapest step
        // what was played counts with the cards dealt
        auto played = named;
        played.atLeast = 1.0;
        played.trump = suitIndex(PREF_SPADES);
        played.played = cards({"ace_of_spades"});
        CHECK(keeps(played, 0));
    }

    SECTION("the bids of the others claim, the own bid, a pass and a misère don't")
    {
        const auto scope = TuningScope{};
        const auto bids = std::array<std::string, Seats>{PREF_SEVEN PREF_SPADE, PREF_PASS, PREF_NINE_WT};
        const auto claims = bidClaims(bids, 1);
        REQUIRE(std::size(claims) == 2);
        CHECK(claims[0].seat == 0);
        CHECK(claims[0].atLeast == Catch::Approx(7 - tuning.bidSlack));
        CHECK(claims[0].anyStrain);
        CHECK(claims[1].seat == 2);
        CHECK(claims[1].atLeast == Catch::Approx(9 - tuning.bidSlack));
        CHECK(claims[1].anyStrain);
        const auto own = bidClaims(bids, 0);
        REQUIRE(std::size(own) == 1);
        CHECK(own[0].seat == 2);
        CHECK(std::empty(bidClaims({PREF_MISER, PREF_PASS, ""}, 2)));
    }
}

namespace {

// A deal being played: seat 0 declared six of spades, seats 1 and 2 whist
[[nodiscard]] auto playingState() -> DealState
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::PLAYING;
    state.hands
        = {cards(
               {"ace_of_spades",
                "king_of_spades",
                "queen_of_spades",
                "jack_of_spades",
                "10_of_spades",
                "ace_of_clubs",
                "king_of_clubs",
                "ace_of_hearts",
                "ace_of_diamonds",
                "king_of_diamonds"}),
           cards(
               {"9_of_spades",
                "8_of_spades",
                "queen_of_clubs",
                "jack_of_clubs",
                "10_of_clubs",
                "king_of_hearts",
                "queen_of_hearts",
                "queen_of_diamonds",
                "jack_of_diamonds",
                "10_of_diamonds"}),
           cards(
               {"7_of_spades",
                "9_of_clubs",
                "8_of_clubs",
                "7_of_clubs",
                "jack_of_hearts",
                "10_of_hearts",
                "9_of_hearts",
                "8_of_hearts",
                "9_of_diamonds",
                "8_of_diamonds"})};
    state.talon = cards({"7_of_hearts", "7_of_diamonds"});
    state.discarded = state.talon;
    state.isTalonShown = true;
    state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, PREF_PASS};
    state.whisting = {"", PREF_WHIST, PREF_WHIST};
    state.howToPlay = {"", "", ""};
    return state;
}

} // namespace

TEST_CASE("a bot sees only what its seat may see", "[bot]")
{
    auto state = playingState();
    SECTION("a defender sees their own hand; the talon is the declarer's or discarded")
    {
        state.toMove = state.controller = 1;
        const auto turn = makeTurn(state, 1);
        const auto& k = turn.play.knowledge;
        CHECK(k.known[1] == state.hands[1]);
        CHECK(k.known[0] == 0);
        CHECK(k.known[2] == 0);
        CHECK((k.unknown & state.hands[0]) == state.hands[0]);
        CHECK((k.unknown & state.hands[2]) == state.hands[2]);
        CHECK((k.unknown & state.talon) == state.talon);
        CHECK(k.restSize == 2);
        CHECK((k.excluded[2] & state.talon) == state.talon); // the partner hasn't got the talon
        CHECK((k.excluded[0] & state.talon) == 0);
        CHECK(turn.legal == state.hands[1]);
    }
    SECTION("the declarer knows their discard")
    {
        state.toMove = state.controller = 0;
        const auto turn = makeTurn(state, 1);
        CHECK((turn.play.knowledge.unknown & state.discarded) == 0);
        CHECK(turn.play.knowledge.restSize == 0);
    }
    SECTION("an open whist: the defenders' hands are open, the active whister plays the passive one's")
    {
        state.whisting = {"", PREF_PASS, PREF_WHIST};
        state.howToPlay = {"", "", PREF_OPENLY};
        state.toMove = 1;
        state.controller = 2;
        const auto turn = makeTurn(state, 1);
        CHECK(turn.play.knowledge.known[1] == state.hands[1]);
        CHECK(turn.play.knowledge.known[2] == state.hands[2]);
        CHECK(turn.play.knowledge.known[0] == 0);
        CHECK(turn.legal == state.hands[1]);
        // the declarer sees the open hands too
        state.toMove = state.controller = 0;
        CHECK(makeTurn(state, 1).play.knowledge.known[1] == state.hands[1]);
    }
    SECTION("a misère: the defenders' hands open after the first card, the declarer's stays closed")
    {
        state.bids[0] = PREF_MISER;
        state.toMove = state.controller = 1;
        state.isDeclarerFirstMiserTurn = true;
        CHECK(makeTurn(state, 1).play.knowledge.known[2] == 0);
        state.isDeclarerFirstMiserTurn = false;
        const auto turn = makeTurn(state, 1);
        CHECK(turn.play.knowledge.known[2] == state.hands[2]);
        CHECK(turn.play.knowledge.known[0] == 0);
        // what the defender doesn't know is the declarer's cards and the discard, nothing else
        CHECK(turn.play.knowledge.unknown == (state.hands[0] | state.discarded));
    }
    SECTION("the cards played and the suits a seat has none of")
    {
        state.toMove = state.controller = 1;
        state.history = {{{0, encode("ace_of_hearts")}, {1, encode("king_of_hearts")}, {2, encode("9_of_clubs")}}};
        state.hands[0] &= ~bit(encode("ace_of_hearts"));
        state.hands[1] &= ~bit(encode("king_of_hearts"));
        state.hands[2] &= ~bit(encode("9_of_clubs"));
        const auto turn = makeTurn(state, 1);
        // seat 2 neither followed the hearts nor trumped: no hearts, no spades
        CHECK((turn.play.knowledge.excluded[2] & bit(encode("7_of_spades"))) != 0);
        CHECK((turn.play.knowledge.excluded[2] & bit(encode("jack_of_hearts"))) != 0);
        CHECK((turn.play.knowledge.unknown & bit(encode("ace_of_hearts"))) == 0);
        CHECK(turn.play.gone == cards({"ace_of_hearts", "king_of_hearts", "9_of_clubs"}));
    }
}

TEST_CASE("a bot reads the cards the others play in an all-pass deal", "[bot]")
{
    auto state = playingState();
    state.bids = {PREF_PASS, PREF_PASS, PREF_PASS};
    state.whisting = {"", "", ""};
    state.isAllPass = true;
    state.isTalonShown = false;
    state.discarded = 0;
    state.toMove = state.controller = 0;
    state.talonCard = encode("7_of_hearts");
    const auto give = [&](const std::size_t from, const std::size_t to, const Cards moved) {
        state.hands[from] &= ~moved;
        state.hands[to] |= moved;
    };
    const auto has = [](const Cards set, const std::string_view name) { return (set & bit(encode(name))) != 0; };
    SECTION("who follows below the winning card has no card between the two")
    {
        // seat 1 holds every heart from the nine to the king, seat 2 only the eight
        give(2, 1, cards({"jack_of_hearts", "10_of_hearts", "9_of_hearts"}));
        give(1, 2, cards({"queen_of_diamonds", "jack_of_diamonds", "10_of_diamonds"}));
        state.trick = {{1, encode("king_of_hearts")}, {2, encode("8_of_hearts")}};
        state.hands[1] &= ~bit(encode("king_of_hearts"));
        state.hands[2] &= ~bit(encode("8_of_hearts"));
        const auto turn = makeTurn(state, 1);
        const auto& excluded = turn.play.knowledge.excluded;
        for (const auto name : {"9_of_hearts", "10_of_hearts", "jack_of_hearts", "queen_of_hearts"}) {
            CHECK(has(excluded[2], name));
            CHECK_FALSE(has(excluded[1], name));
        }
        CHECK_FALSE(has(excluded[2], "9_of_clubs")); // nothing is told of the other suits
    }
    SECTION("who discards has no higher card of the suit discarded")
    {
        // seat 2 has no hearts and lets go of its highest club
        give(2, 1, cards({"jack_of_hearts", "10_of_hearts", "9_of_hearts", "8_of_hearts"}));
        give(1, 2, cards({"queen_of_diamonds", "jack_of_diamonds", "10_of_diamonds", "10_of_clubs"}));
        state.trick = {{1, encode("8_of_hearts")}, {2, encode("10_of_clubs")}};
        state.hands[1] &= ~bit(encode("8_of_hearts"));
        state.hands[2] &= ~bit(encode("10_of_clubs"));
        const auto turn = makeTurn(state, 1);
        const auto& excluded = turn.play.knowledge.excluded;
        CHECK(has(excluded[2], "jack_of_clubs"));
        CHECK(has(excluded[2], "queen_of_clubs"));
        CHECK_FALSE(has(excluded[2], "9_of_clubs"));
        CHECK_FALSE(has(excluded[1], "jack_of_clubs"));
    }
}

namespace {

[[nodiscard]] auto decision(const Turn& turn) -> Message
{
    auto t = turn;
    t.samples = 40;
    return decideTurn(t);
}

template<typename Method>
[[nodiscard]] auto as(const Message& msg) -> Method
{
    auto result = makeMethod<Method>(msg);
    REQUIRE(result);
    return *result;
}

[[nodiscard]] auto biddingTurn(const Cards hand, const std::array<std::string, Seats> bids = {"", "", ""}) -> Turn
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::BIDDING;
    state.hands[0] = hand;
    state.bids = bids;
    state.minBid = PREF_SIX;
    return makeTurn(state, 11);
}

} // namespace

TEST_CASE("the bots bid what their cards are worth", "[bot]")
{
    // the choice among the bids, with a pass worth nothing (`Tuning::contestedPass`): the pass of another's bid is
    // tested on its own
    auto scope = TuningScope{};
    tuning.contestedPass = 0.0;
    const auto strong = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "ace_of_diamonds"});
    const auto weak = cards(
        {"7_of_spades",
         "9_of_spades",
         "8_of_clubs",
         "10_of_clubs",
         "queen_of_clubs",
         "8_of_hearts",
         "jack_of_hearts",
         "9_of_diamonds",
         "jack_of_diamonds",
         "king_of_diamonds"});
    const auto miser = cards(
        {"7_of_spades",
         "8_of_spades",
         "7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds"});
    CHECK(as<Bidding>(decision(biddingTurn(strong))).bid() == PREF_SIX PREF_SPADE);
    CHECK(as<Bidding>(decision(biddingTurn(weak))).bid() == PREF_PASS);
    CHECK(as<Bidding>(decision(biddingTurn(miser))).bid() == PREF_MISER);
    // over another's bid: non-forehand raises with the strong hand; forehand matches without raising
    auto nonForehand = biddingTurn(strong, {"", PREF_SEVEN PREF_HEART, ""});
    nonForehand.forehand = 1;
    CHECK(as<Bidding>(decision(nonForehand)).bid() == PREF_SEVEN);
    CHECK(
        as<Bidding>(decision(biddingTurn(strong, {PREF_SIX PREF_SPADE, PREF_SEVEN PREF_HEART, ""}))).bid()
        == PREF_SEVEN PREF_HEART);
    // a misère is a player's first bid or never: after a bid of their own, the cards are worth nothing more
    CHECK(
        as<Bidding>(decision(biddingTurn(miser, {PREF_SIX PREF_CLUB, PREF_SIX PREF_DIAMOND, ""}))).bid() == PREF_PASS);
}

TEST_CASE("auction floor allows forehand to match an opponent's bid", "[bot]")
{
    CHECK(bidding::auctionFloor(PREF_SIX, "", -1, true) == -1);
    CHECK(bidding::auctionFloor(PREF_SEVEN, "", -1, true) == bidding::rank(PREF_SIX));
    CHECK(bidding::auctionFloor(PREF_SEVEN, "", bidding::rank(PREF_SIX PREF_HEART), true) == bidding::rank(PREF_SIX));

    const auto sixHeart = bidding::rank(PREF_SIX PREF_HEART);
    CHECK(bidding::auctionFloor(PREF_SIX, PREF_SIX PREF_SPADE, sixHeart, true) == sixHeart - 1);
    CHECK(bidding::auctionFloor(PREF_SIX, PREF_SIX PREF_SPADE, sixHeart, false) == sixHeart);
    // Forehand still cannot repeat their own highest bid.
    CHECK(bidding::auctionFloor(PREF_SIX, PREF_SIX PREF_HEART, sixHeart, true) == sixHeart);

    const auto miserWtFloor = bidding::auctionFloor(PREF_SIX, PREF_MISER, bidding::rank(PREF_NINE), true);
    CHECK(bidding::rank(PREF_MISER_WT) > miserWtFloor);
    const auto nineWtFloor = bidding::auctionFloor(PREF_SIX, "", bidding::rank(PREF_NINE_WT), true);
    CHECK(bidding::rank(PREF_NINE_WT) > nineWtFloor);
}

TEST_CASE("bots declare without touching the talon", "[bot]")
{
    // the choice among the bids, with a pass worth nothing (`Tuning::contestedPass`): the pass of another's bid is
    // tested on its own
    auto scope = TuningScope{};
    tuning.contestedPass = 0.0;
    const auto nineHand = suitCards(0) | bit(15) | bit(16);
    auto turn = biddingTurn(nineHand, {"", PREF_MISER_WT, PREF_PASS});
    turn.samples = 24;
    CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_NINE_WT);
    turn.stage = GameStage::WITHOUT_TALON;
    turn.bids[0] = PREF_NINE_WT;
    const auto nine = as<DiscardTalon>(decideTurn(turn));
    CHECK(nine.cards().empty());
    CHECK(bidding::mayName(nine.bid(), PREF_NINE_WT, true));
    CHECK_FALSE(bidding::mayName(PREF_NINE_WT, PREF_NINE_WT, true));
    CHECK_FALSE(bidding::mayName(PREF_EIGHT, PREF_NINE_WT, true));
    CHECK_FALSE(bidding::mayName(PREF_MISER_WT, PREF_NINE, false));
    CHECK(bidding::mayName(PREF_MISER_WT, PREF_MISER, false));
    const auto miserHand = cards(
        {"7_of_spades",
         "8_of_spades",
         "7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds"});
    turn = biddingTurn(miserHand, {PREF_MISER, PREF_NINE, PREF_PASS});
    turn.samples = 24;
    CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_MISER_WT);
    turn.bids[0].clear();
    CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_MISER_WT);
    turn.stage = GameStage::WITHOUT_TALON;
    turn.bids[0] = PREF_MISER_WT;
    const auto miser = as<DiscardTalon>(decideTurn(turn));
    CHECK(miser.cards().empty());
    CHECK(miser.bid() == PREF_MISER_WT);
}

TEST_CASE("certified misère keeps its guarantee through bidding, talon and play", "[bot]")
{
    // the choice among the bids, with a pass worth nothing (`Tuning::contestedPass`): the pass of another's bid is
    // tested on its own
    auto scope = TuningScope{};
    tuning.contestedPass = 0.0;
    // Not low-rank prefixes: each hand card is paired with a higher outside card in the same suit.
    const auto hand = bit(0) | bit(2) | bit(4) | bit(8) | bit(10) | bit(12) | bit(16) | bit(18) | bit(24) | bit(25);
    REQUIRE(guaranteedMiserLead(hand) >= 0);
    REQUIRE(isCertainMiser(hand, true));
    CHECK(as<Bidding>(decision(biddingTurn(hand))).bid() == PREF_MISER);
    CHECK(as<Bidding>(decision(biddingTurn(hand, {"", PREF_NINE, PREF_PASS}))).bid() == PREF_MISER_WT);
    CHECK_FALSE(as<Bidding>(decision(biddingTurn(hand, {PREF_SIX, PREF_SEVEN, ""}))).bid().starts_with(PREF_MIS));
    // A certified misère is eligible, not compulsory: it is still weighed against passing. When the others have
    // passed, an all-pass deal of a late round, where these low cards take nothing, is worth more than the misère.
    // (The first round's all-pass deal is worth 40 at most, below the misère's 66.7; the third round's pass rests on
    // the sampled estimate exceeding 66.7, of 120 at most.)
    auto lastToBid = biddingTurn(hand, {"", PREF_PASS, PREF_PASS});
    lastToBid.samples = 24;
    CHECK(as<Bidding>(decideTurn(lastToBid)).bid() == PREF_MISER);
    lastToBid.passRound = 2;
    CHECK(as<Bidding>(decideTurn(lastToBid)).bid() == PREF_PASS);
    const auto unsafe = (hand & ~bit(0)) | bit(7);
    CHECK(guaranteedMiserLead(unsafe) == -1);
    CHECK_FALSE(isCertainMiser(unsafe, false));
    CHECK_FALSE(as<Bidding>(decision(biddingTurn(unsafe))).bid().starts_with(PREF_MIS));

    // The first lead needs a suit of more than two others' cards: the king and the ace of spades may be the talon, and
    // the clubs and hearts can't lead and still duck. Such a hand is certain only when somebody else leads first.
    const auto noSafeLead = (suitCards(0) & ~bit(6) & ~bit(7)) | bit(8) | bit(10) | bit(16) | bit(18);
    CHECK(guaranteedMiserLead(noSafeLead) == -1);
    CHECK_FALSE(isCertainMiser(noSafeLead, true));
    CHECK(isCertainMiser(noSafeLead, false));
    // after the seven of hearts led, the nine of hearts is above the eight, which may be in the talon
    const auto leadBreaksPairing = bit(16) | bit(18) | suitCards(3);
    CHECK(guaranteedMiserLead(leadBreaksPairing) == -1);
    CHECK(isCertainMiser(leadBreaksPairing, false));
    // when somebody else leads first, it is bid at its exact value; as the forehand, on its estimate
    auto secondHandBids = biddingTurn(noSafeLead);
    secondHandBids.forehand = 1;
    CHECK(as<Bidding>(decision(secondHandBids)).bid() == PREF_MISER);
    // the odds shown to a player discard as the bot does, so a certain misère is made in every deal
    auto oddsTurn = biddingTurn(hand);
    oddsTurn.samples = 12;
    const auto odds = evaluateDecisionOdds(oddsTurn);
    const auto miserOdds
        = std::ranges::find_if(odds.options(), [](const auto& option) { return option.key() == PREF_MISER; });
    REQUIRE(miserOdds != odds.options().end());
    CHECK(miserOdds->percent() == 100);

    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::TALON_PICKING;
    state.bids[0] = PREF_MISER;
    state.talon = bit(1) | bit(31);
    state.isTalonShown = true;
    state.hands[0] = hand | state.talon;
    const auto declaration = as<DiscardTalon>(decideTurn(makeTurn(state, 1)));
    CHECK(declaration.bid() == PREF_MISER);
    const auto discarded = toCards(declaration.cards());
    CHECK(count(discarded) == 2);
    CHECK((discarded & hand) != 0);
    CHECK((discarded & bit(1)) == 0); // keep the helpful eight from the talon
    const auto retained = state.hands[0] & ~discarded;
    REQUIRE(guaranteedMiserLead(retained) >= 0);

    state.stage = GameStage::PLAYING;
    state.hands[0] = retained;
    auto turn = makeTurn(state, 1);
    const auto lead = encode(as<PlayCard>(decideTurn(turn)).card());
    CHECK(lead == guaranteedMiserLead(retained));
    CHECK(count(suitCards(suitOf(lead)) & ~retained) > 2);
    CHECK(lead < lowest(suitCards(suitOf(lead)) & ~retained));

    // The highest loser retains lower cards for later; when void, shed a suit's highest card.
    turn.play.position.trickNo = 1;
    turn.play.position.played = 1;
    turn.play.position.lead = 0;
    turn.play.position.best = 3;
    turn.legal = hand & suitCards(0);
    CHECK(encode(as<PlayCard>(decideTurn(turn)).card()) == 2);
    turn.play.position.lead = 0;
    turn.legal = hand & ~suitCards(0);
    CHECK(encode(as<PlayCard>(decideTurn(turn)).card()) == highest(turn.legal));
}

TEST_CASE("a misère that isn't certain is bid on its estimate", "[bot]")
{
    // the choice among the bids, with a pass worth nothing (`Tuning::contestedPass`): the pass of another's bid is
    // tested on its own
    auto scope = TuningScope{};
    tuning.contestedPass = 0.0;
    // The queen of spades isn't covered (the jack may lead under it), but the misère is made in most deals: worth more
    // than the six it could bid
    const auto good = cards(
        {"7_of_spades",
         "9_of_spades",
         "queen_of_spades",
         "7_of_clubs",
         "8_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds"});
    REQUIRE_FALSE(isCertainMiser(good, false));
    const auto estimate
        = forecastMiser(good, 0, 0, {}, true, {.maxSamples = MiserSamples, .minSamples = MiserSamples}, 11, 0);
    REQUIRE(estimate);
    CHECK(*estimate > 0);
    CHECK(as<Bidding>(decision(biddingTurn(good))).bid() == PREF_MISER);
    // over a nine, without the talon
    CHECK(as<Bidding>(decision(biddingTurn(good, {"", PREF_NINE, PREF_PASS}))).bid() == PREF_MISER_WT);
    // Four aces: two discards don't save it, it's caught in too many deals, and the estimate stops early, as hopeless
    const auto risky = (good & ~cards({"queen_of_spades", "8_of_clubs", "9_of_hearts", "8_of_diamonds"}))
        | cards({"ace_of_spades", "ace_of_clubs", "ace_of_hearts", "ace_of_diamonds"});
    CHECK_FALSE(forecastMiser(risky, 0, 0, {}, true, {.maxSamples = MiserSamples, .minSamples = MiserSamples}, 11, 0));
    CHECK_FALSE(as<Bidding>(decision(biddingTurn(risky))).bid().starts_with(PREF_MIS));
}

TEST_CASE("a certified misère takes no trick in whole deals against any defence", "[bot]")
{
    // Random certified hands, talons and defenders' hands, with and without the talon, the declarer in every seat and
    // every seat leading; the defenders play legal cards, mostly the lowest, which tries hardest to give a trick away
    auto rng = std::mt19937_64{20261206};
    auto deck = std::array<int, 32>{};
    std::iota(deck.begin(), deck.end(), 0);
    const auto cardsOf = [&](const std::size_t from, const std::size_t n) {
        auto result = Cards{};
        for (auto i = from; i < from + n; ++i) { result |= bit(deck[i]); }
        return result;
    };
    constexpr auto Deals = 240;
    for (auto deal = 0; deal < Deals; ++deal) {
        const auto declarer = deal % Seats;
        const auto forehand = (deal / Seats) % Seats;
        do {
            std::ranges::shuffle(deck, rng);
        } while (not isCertainMiser(cardsOf(0, 10), declarer == forehand));
        const auto withTalon = deal % 2 == 0;
        auto state = DealState{};
        state.ids = {"a", "b", "c"};
        state.forehand = forehand;
        state.bids = {PREF_PASS, PREF_PASS, PREF_PASS};
        state.bids[static_cast<std::size_t>(declarer)] = withTalon ? PREF_MISER : PREF_MISER_WT;
        state.whisting = {PREF_WHIST, PREF_WHIST, PREF_WHIST};
        state.whisting[static_cast<std::size_t>(declarer)].clear();
        state.howToPlay = {"", "", ""};
        state.talon = cardsOf(10, 2);
        state.hands[static_cast<std::size_t>(declarer)] = cardsOf(0, 10);
        state.hands[static_cast<std::size_t>((declarer + 1) % Seats)] = cardsOf(12, 10);
        state.hands[static_cast<std::size_t>((declarer + 2) % Seats)] = cardsOf(22, 10);
        state.toMove = state.controller = declarer;
        INFO("deal " << deal << ", declarer " << declarer << ", forehand " << forehand << ", talon " << withTalon);
        if (withTalon) {
            // the declarer takes the talon and discards what it chooses
            auto& hand = state.hands[static_cast<std::size_t>(declarer)];
            hand |= state.talon;
            state.isTalonShown = true;
            state.stage = GameStage::TALON_PICKING;
            const auto declaration = as<DiscardTalon>(decideTurn(makeTurn(state, 1)));
            REQUIRE(declaration.bid() == PREF_MISER);
            const auto discard = toCards(declaration.cards());
            REQUIRE(count(discard) == 2);
            REQUIRE((discard & hand) == discard);
            hand &= ~discard;
            state.discarded = discard;
        }
        state.stage = GameStage::PLAYING;
        state.isDeclarerFirstMiserTurn = declarer == forehand;
        auto leader = forehand;
        for (auto trick = 0; trick < bot::Tricks; ++trick) {
            auto lead = NoSuit;
            auto best = -1;
            auto winner = -1;
            for (auto i = 0; i < Seats; ++i) {
                const auto seat = (leader + i) % Seats;
                auto& hand = state.hands[static_cast<std::size_t>(seat)];
                const auto allowed = legal(hand, lead, NoSuit);
                auto card = -1;
                if (seat == declarer) {
                    state.toMove = state.controller = seat;
                    auto turn = makeTurn(state, static_cast<std::uint64_t>(deal));
                    // no samples: a fallback to the search plays its first candidate, which a certificate that
                    // didn't hold would show as a trick taken
                    turn.samples = 0;
                    card = encode(as<PlayCard>(decideTurn(turn)).card());
                    REQUIRE(card >= 0);
                    REQUIRE((allowed & bit(card)) != 0);
                    state.isDeclarerFirstMiserTurn = false;
                } else if (rng() % 4 != 0) {
                    card = lowest(allowed);
                } else {
                    auto pick = static_cast<int>(rng() % static_cast<std::uint64_t>(count(allowed)));
                    auto rest = allowed;
                    for (; pick > 0; --pick) { rest &= rest - 1; }
                    card = lowest(rest);
                }
                if (lead == NoSuit) { lead = suitOf(card); }
                if (best < 0 or beats(card, best, lead, NoSuit)) {
                    best = card;
                    winner = seat;
                }
                hand &= ~bit(card);
                state.trick.push_back({.seat = seat, .card = card});
            }
            INFO("trick " << trick);
            REQUIRE(winner != declarer);
            ++state.tricksTaken[static_cast<std::size_t>(winner)];
            state.history.push_back(std::exchange(state.trick, {}));
            leader = winner;
        }
    }
}

TEST_CASE("a misère without the certificate searches its cards", "[bot]")
{
    // The declarer has the ace of spades and the seven of hearts, and none of the clubs led: shedding the highest card
    // of the highest suit (the certificate's discard) would keep the ace, which takes the king of spades led next
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::PLAYING;
    state.bids = {PREF_PASS, PREF_PASS, PREF_MISER};
    state.whisting = {PREF_WHIST, PREF_WHIST, ""};
    state.howToPlay = {"", "", ""};
    state.hands = {cards({"king_of_spades"}), cards({"9_of_hearts"}), cards({"ace_of_spades", "7_of_hearts"})};
    state.trick = {{0, encode("queen_of_clubs")}, {1, encode("10_of_clubs")}};
    state.toMove = state.controller = 2;
    const auto turn = makeTurn(state, 3);
    REQUIRE_FALSE(canAlwaysDuck(turn.hand, ~(turn.hand | turn.play.gone)));
    CHECK(as<PlayCard>(decision(turn)).card() == "ace_of_spades");
}

TEST_CASE("a bot that declares keeps its trumps and aces and names what it makes", "[bot]")
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::TALON_PICKING;
    state.toMove = state.controller = 0;
    state.hands[0] = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "8_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "7_of_diamonds",
         "8_of_hearts"});
    state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, PREF_PASS};
    state.isTalonShown = true;
    const auto discard = as<DiscardTalon>(decision(makeTurn(state, 5)));
    REQUIRE(discard.cards_size() == 2);
    CHECK(toCards(discard.cards()) == cards({"7_of_diamonds", "8_of_hearts"}));
    CHECK(bidRank(discard.bid()) >= bidRank(PREF_EIGHT PREF_SPADE)); // eight tricks are there for sure
    CHECK(parseContract(discard.bid()).trump == suitIndex(PREF_SPADES));
    // nothing to make of a hopeless hand: down three costs less than going down more
    state.hands[0] = cards(
        {"7_of_spades",
         "8_of_spades",
         "7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds",
         "9_of_diamonds",
         "10_of_clubs"});
    state.bids[0] = PREF_TEN;
    CHECK(as<DiscardTalon>(decision(makeTurn(state, 5))).bid() == PREF_PASS);
}

TEST_CASE("a bot leaves the catch of a misère or ten to the human defender", "[bot]")
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::WHISTING;
    state.toMove = state.controller = 1;
    state.bids = {GENERATE(std::string{PREF_MISER}, std::string{PREF_TEN}), PREF_PASS, PREF_PASS};
    state.whisting = {"", "", ""};
    state.humans = {false, false, true};
    state.talon = cards({"7_of_hearts", "7_of_diamonds"});
    state.isTalonShown = true;
    // a hand that would catch a misère on its own
    state.hands[1] = cards(
        {"7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "10_of_clubs",
         "jack_of_clubs",
         "7_of_spades",
         "8_of_spades",
         "9_of_spades",
         "10_of_spades",
         "jack_of_spades"});
    const auto choice = [&] { return as<Whisting>(decision(makeTurn(state, 3))).choice(); };
    // first: trusts, waiting for the human
    CHECK(choice() == PREF_PASS);
    // after the human's catch: trusts
    state.whisting[2] = PREF_WHIST;
    CHECK(choice() == PREF_PASS);
    // after the human's trust, second or asked again: catches
    state.whisting[2] = PREF_PASS;
    CHECK(choice() == PREF_WHIST);
    state.whisting[1] = PREF_PASS;
    state.trustCheck = true;
    CHECK(choice() == PREF_WHIST);
}

TEST_CASE("against a human's misère or ten, the first bot catches and the other trusts", "[bot]")
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::WHISTING;
    state.toMove = state.controller = 1;
    state.bids = {GENERATE(std::string{PREF_MISER}, std::string{PREF_TEN}), PREF_PASS, PREF_PASS};
    state.whisting = {"", "", ""};
    state.humans = {true, false, false};
    state.talon = cards({"7_of_hearts", "7_of_diamonds"});
    state.isTalonShown = true;
    // a hand that would trust a misère on its own
    state.hands[1] = cards(
        {"ace_of_clubs",
         "king_of_clubs",
         "queen_of_clubs",
         "ace_of_hearts",
         "king_of_hearts",
         "ace_of_diamonds",
         "king_of_diamonds",
         "queen_of_diamonds",
         "ace_of_spades",
         "king_of_spades"});
    const auto choice = [&] { return as<Whisting>(decision(makeTurn(state, 3))).choice(); };
    CHECK(choice() == PREF_WHIST);
    state.whisting[2] = PREF_WHIST;
    CHECK(choice() == PREF_PASS);
}

TEST_CASE("a bot whists when the defence pays", "[bot]")
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::WHISTING;
    state.toMove = state.controller = 1;
    state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, PREF_PASS};
    state.whisting = {"", "", ""};
    state.talon = cards({"7_of_hearts", "7_of_diamonds"});
    state.isTalonShown = true;
    state.hands[1] = cards(
        {"ace_of_clubs",
         "king_of_clubs",
         "queen_of_clubs",
         "ace_of_hearts",
         "king_of_hearts",
         "ace_of_diamonds",
         "king_of_diamonds",
         "queen_of_diamonds",
         "jack_of_spades",
         "10_of_spades"});
    CHECK(as<Whisting>(decision(makeTurn(state, 3))).choice() == PREF_WHIST);
    // with nothing, behind a partner who whists: let them
    state.hands[1] = cards(
        {"7_of_clubs",
         "8_of_clubs",
         "9_of_clubs",
         "8_of_hearts",
         "9_of_hearts",
         "8_of_diamonds",
         "9_of_diamonds",
         "10_of_diamonds",
         "7_of_spades",
         "8_of_spades"});
    state.whisting[2] = PREF_WHIST;
    CHECK(as<Whisting>(decision(makeTurn(state, 3))).choice() == PREF_PASS);
}

TEST_CASE("bot defence scores half-whist and trust", "[bot]")
{
    const auto six = Contract{.level = 6, .trump = 0};
    const auto made = WhistForecast{{{.declarerTricks = 10, .mine = 0, .partner = 0}}};
    const auto half = defenceValue(made, six, 1, 0, Whist::HalfWhist, Whist::Pass);
    CHECK(half > defenceValue(made, six, 1, 0, Whist::Pass, Whist::Pass));
    CHECK(half > defenceValue(made, six, 1, 0, Whist::Whist, Whist::Pass));
    CHECK(halfWhistValue(made, six, 1, 0) == half);
    const auto override = WhistForecast{{{.declarerTricks = 5, .mine = 0, .partner = 4}}};
    CHECK(halfWhistValue(override, six, 1, 0) == defenceValue(override, six, 1, 0, Whist::Pass, Whist::Whist));
    CHECK(halfWhistValue(override, six, 1, 0) != defenceValue(override, six, 1, 0, Whist::HalfWhist, Whist::Pass));
    // The odds of a half-whist score each sample by it: an override makes the player a passer, not a whister
    CHECK(halfWhistSampleValue(made.samples.front(), six, 1, 0) == half);
    CHECK(
        halfWhistSampleValue(override.samples.front(), six, 1, 0)
        == defenceValue(override, six, 1, 0, Whist::Pass, Whist::Whist));
    CHECK(
        halfWhistSampleValue(override.samples.front(), six, 1, 0)
        != defenceValue(override, six, 1, 0, Whist::Whist, Whist::Pass));
    // A half-whist is paid by the declarer, not by the passing defender.
    CHECK(
        defenceValue(made, six, 1, 0, Whist::Pass, Whist::HalfWhist)
        == defenceValue(made, six, 1, 0, Whist::Pass, Whist::Pass));

    const auto ten = Contract{.level = 10, .trump = NoSuit};
    const auto beaten = WhistForecast{{{.declarerTricks = 9, .mine = 0, .partner = 0}}};
    const auto tie = trustValues(beaten, ten, 1, 0, Whist::Pass, true);
    CHECK(tie[0] > tie[1]); // at the tie-break, a second trust ends the deal
    const auto reask = trustValues(beaten, ten, 1, 0, Whist::Pass, false);
    CHECK(reask[0] == reask[1]); // the first defender catches on the re-ask
    const auto miser = Contract{.level = Miser, .trump = NoSuit};
    const auto safe = WhistForecast{{{.declarerTricks = 0, .mine = 0, .partner = 0}}};
    CHECK(trustValues(safe, miser, 1, 0, Whist::Pass, true)[0] == trustValues(safe, miser, 1, 0, Whist::Pass, true)[1]);

    auto state = DealState{};
    state.stage = GameStage::BIDDING;
    state.canHalfWhist = true;
    CHECK(makeTurn(state, 1).canHalfWhist);
    state.canHalfWhist = false;
    CHECK_FALSE(makeTurn(state, 1).canHalfWhist);
}

TEST_CASE("a first defender's pass keeps the legal answers that follow it", "[bot]")
{
    auto restore = TuningScope{};
    tuning.whistSequence = 1.0;
    const auto six = Contract{.level = 6, .trump = 1};
    const auto eight = Contract{.level = 8, .trump = 1};
    // seat 1 is the first defender, seat 0 the declarer, seat 2 the partner
    const auto one
        = [](const Whist first, const Whist second) { return std::array<Whist, Seats>{Whist::Pass, first, second}; };

    SECTION("the answers the second defender may give")
    {
        CHECK(mayHalfWhist(six));
        CHECK(mayHalfWhist({.level = 7, .trump = 2}));
        CHECK_FALSE(mayHalfWhist(eight));
        CHECK_FALSE(mayHalfWhist({.level = 9, .trump = NoSuit}));
        CHECK_FALSE(mayHalfWhist({.level = 10, .trump = NoSuit}));
        const auto weak = DefenceSample{.declarerTricks = 5, .mine = 4, .partner = 0};
        const auto strong = DefenceSample{.declarerTricks = 5, .mine = 0, .partner = 4};
        CHECK(sampledAnswer(strong, six) == Whist::Whist);
        CHECK(sampledAnswer(strong, eight) == Whist::Whist);
        CHECK(sampledAnswer(weak, six) == Whist::HalfWhist); // six and seven: the half-whist is open
        CHECK(sampledAnswer(weak, eight) == Whist::Pass); // eight and nine: whist or pass only
    }

    SECTION("a half-whist asks the first defender again, who whists alone or passes")
    {
        // the partner is too weak to whist, and the declarer is one trick short
        const auto forecast = WhistForecast{{{.declarerTricks = 5, .mine = 4, .partner = 0}}};
        const auto alone = values(contractOutcome(six, 0, one(Whist::Whist, Whist::Pass), {5, 5, 0}))[1];
        const auto passed = values(contractOutcome(six, 0, one(Whist::Pass, Whist::HalfWhist), {6, 0, 0}))[1];
        REQUIRE(alone > passed);
        CHECK(firstPassValue(forecast, six, 1, 0) == Catch::Approx(alone));
        // the pass that ignores the half-whist (as it was) is the one that passes again
        CHECK(defenceValue(forecast, six, 1, 0, Whist::Pass, std::nullopt) == Catch::Approx(passed));
        CHECK(firstPassValue(forecast, six, 1, 0) > defenceValue(forecast, six, 1, 0, Whist::Pass, std::nullopt));
        // the first defender's whist is not asked again, and the partner has no half-whist to give after it
        const auto choices = defenceChoices(forecast, six, 1, 0, std::nullopt, false);
        CHECK(choices.pass == Catch::Approx(alone));
        CHECK(choices.whist == Catch::Approx(defenceValue(forecast, six, 1, 0, Whist::Whist, std::nullopt)));
        CHECK(choices.half == -std::numeric_limits<double>::infinity());
        {
            auto scope = TuningScope{};
            tuning.whistSequence = 0.0;
            CHECK(defenceChoices(forecast, six, 1, 0, std::nullopt, false).pass == Catch::Approx(passed));
        }
        // a partner who has answered is answered as before
        CHECK(
            defenceChoices(forecast, six, 1, 0, Whist::Pass, false).pass
            == Catch::Approx(defenceValue(forecast, six, 1, 0, Whist::Pass, Whist::Pass)));
        // asked again after a half-whist: a whist makes the half-whister a passer
        CHECK(
            defenceChoices(forecast, six, 1, 0, Whist::HalfWhist, false).whist
            == Catch::Approx(defenceValue(forecast, six, 1, 0, Whist::Whist, Whist::Pass)));
        CHECK(
            defenceChoices(forecast, six, 1, 0, Whist::HalfWhist, false).pass
            == Catch::Approx(defenceValue(forecast, six, 1, 0, Whist::Pass, Whist::HalfWhist)));
    }

    SECTION("the second answer is one choice for the deals in which it is asked, not one for each")
    {
        // in the first deal whisting alone pays (the declarer is two short), in the second it costs
        const auto beaten = DefenceSample{.declarerTricks = 4, .mine = 4, .partner = 0};
        const auto made = DefenceSample{.declarerTricks = 10, .mine = 4, .partner = 0};
        const auto forecast = WhistForecast{{beaten, made}};
        const auto alone = [&](const DefenceSample& s) {
            return values(defenceSampleOutcome(s, six, 1, 0, Whist::Whist, Whist::Pass))[1];
        };
        const auto passed = [&](const DefenceSample& s) {
            return values(defenceSampleOutcome(s, six, 1, 0, Whist::Pass, Whist::HalfWhist))[1];
        };
        REQUIRE(alone(beaten) > passed(beaten));
        REQUIRE(alone(made) < passed(made));
        const auto together = std::max(alone(beaten) + alone(made), passed(beaten) + passed(made)) / 2.0;
        const auto hindsight = (alone(beaten) + passed(made)) / 2.0;
        CHECK(firstPassValue(forecast, six, 1, 0) == Catch::Approx(together));
        CHECK(firstPassValue(forecast, six, 1, 0) < hindsight);
    }

    SECTION("without a half-whist to give, or with a partner who whists, the pass is what it was")
    {
        const auto weak = WhistForecast{{{.declarerTricks = 6, .mine = 2, .partner = 0}}};
        CHECK(
            firstPassValue(weak, eight, 1, 0)
            == Catch::Approx(defenceValue(weak, eight, 1, 0, Whist::Pass, std::nullopt)));
        const auto strong = WhistForecast{{{.declarerTricks = 6, .mine = 2, .partner = 4}}};
        CHECK(
            firstPassValue(strong, six, 1, 0)
            == Catch::Approx(defenceValue(strong, six, 1, 0, Whist::Pass, Whist::Whist)));
        CHECK(
            firstPassValue(strong, six, 1, 0)
            == Catch::Approx(defenceValue(strong, six, 1, 0, Whist::Pass, std::nullopt)));
        CHECK(firstPassValue({}, six, 1, 0) == 0.0);
    }
}

TEST_CASE("a double whist is settled by the tricks of each defender", "[bot]")
{
    // the settlement itself, without the tricks a defence that can't see every hand gives away (`Tuning::*Gap`)
    struct NoGaps {
        Tuning saved = tuning;
        NoGaps()
        { tuning.declarerGapTwo = tuning.declarerGapOne = tuning.closedDefenceGap = 0.0; }
        NoGaps(const NoGaps&) = delete;
        auto operator=(const NoGaps&) -> NoGaps& = delete;
        ~NoGaps()
        { tuning = saved; }
    };
    const auto noGaps = NoGaps{};
    const auto six = Contract{.level = 6, .trump = 1};
    const auto both = std::array<Whist, Seats>{Whist::Pass, Whist::Whist, Whist::Whist};
    const auto alone = std::array<Whist, Seats>{Whist::Pass, Whist::Whist, Whist::Pass};
    const auto neither = std::array<Whist, Seats>{Whist::Pass, Whist::Pass, Whist::Pass};
    auto sample = DefenceSample{.declarerTricks = 5, .mine = 3, .partner = 2};

    SECTION("by strength, without the line")
    {
        CHECK(defenceTricks(sample, six, 1, 0, both) == std::array<int, Seats>{5, 3, 2});
        CHECK(defenceSampleOutcome(sample, six, 1, 0, Whist::Whist, Whist::Whist).whists[1][0] == Catch::Approx(8.0));
    }

    SECTION("by their own tricks, with it")
    {
        sample.taken = {5, 5, 0};
        sample.line = true;
        CHECK(defenceTricks(sample, six, 1, 0, both) == std::array<int, Seats>{5, 5, 0});
        // each one's whists are their own tricks and the declarer's shortfall, at the price of the contract (2)
        const auto outcome = defenceSampleOutcome(sample, six, 1, 0, Whist::Whist, Whist::Whist);
        CHECK(outcome.whists[1][0] == Catch::Approx(5 * 2.0 + 1 * 2.0));
        CHECK(outcome.whists[2][0] == Catch::Approx(0 * 2.0 + 1 * 2.0));
        CHECK(values(outcome)[1] > values(outcome)[2]);
        // the same deal, from the other seat
        CHECK(defenceTricks(sample, six, 2, 0, both) == std::array<int, Seats>{5, 5, 0});
    }

    SECTION("only a double whist reads it; one whister's total, and a deal nobody plays, are as they were")
    {
        auto line = sample;
        line.taken = {5, 5, 0};
        line.line = true;
        CHECK(defenceTricks(line, six, 1, 0, alone) == defenceTricks(sample, six, 1, 0, alone));
        CHECK(defenceTricks(line, six, 1, 0, neither) == std::array<int, Seats>{6, 0, 0});
        // a line that doesn't add up to the deal's declarer tricks is not trusted
        line.taken = {4, 6, 0};
        CHECK(defenceTricks(line, six, 1, 0, both) == defenceTricks(sample, six, 1, 0, both));
        // the half-whist's settlement is of the declarer's contract, not of the play
        const auto half = std::array<Whist, Seats>{Whist::Pass, Whist::HalfWhist, Whist::Pass};
        CHECK(defenceTricks(line, six, 1, 0, half) == std::array<int, Seats>{6, 0, 0});
    }

    SECTION("a forecast finds the winners along a best line of each deal, only when asked to")
    {
        const auto hand = cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "jack_of_spades",
             "10_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "ace_of_hearts",
             "ace_of_diamonds",
             "king_of_diamonds"});
        CHECK(Tuning{}.whistLine == 0.0);
        const auto forecastOf
            = [&] { return forecastDefence(hand, 1, 0, 0, six, 0, Budget{.maxSamples = 4, .minSamples = 4}, 7); };
        const auto off = forecastOf();
        auto scope = TuningScope{};
        tuning.whistLine = 1.0;
        const auto on = forecastOf();
        REQUIRE(std::size(on.samples) == 4);
        REQUIRE(std::size(off.samples) == 4);
        for (const auto& s : off.samples) { CHECK_FALSE(s.line); }
        for (auto i = 0uz; i < std::size(on.samples); ++i) {
            const auto& s = on.samples[i];
            CHECK(s.declarerTricks == off.samples[i].declarerTricks); // the same deals, the same exact play
            REQUIRE(s.line);
            CHECK(s.taken[0] == s.declarerTricks);
            CHECK(s.taken[0] + s.taken[1] + s.taken[2] == bot::Tricks);
        }
    }
}

TEST_CASE("the open whist's policy may know the voids that the tricks played have shown", "[bot]")
{
    // the whister to lead holds the queen of spades and the ace of hearts, in a deal with no trump; the declarer is 0
    auto p = SolverPosition{};
    p.seat = 1;
    p.hands[1] = bit(5) | bit(23);
    const auto unknown = std::array<Cards, Seats>{};
    // nothing is known of the others: the queen of spades risks the king and the ace, and the ace of hearts is safe
    CHECK(open_whist::card(p, 0, NoSuit, 0, unknown) == 23);
    // neither of the others has a spade left: the queen of spades is safe, and cheaper
    const auto spades = suitCards(0);
    CHECK(open_whist::card(p, 0, NoSuit, 0, unknown, std::array<Cards, Seats>{spades, spades, spades}) == 5);
    // only one of them has none: the other one still may
    CHECK(open_whist::card(p, 0, NoSuit, 0, unknown, std::array<Cards, Seats>{0, 0, spades}) == 23);

    SECTION("a rollout of a whole deal plays all the tricks, with and without them")
    {
        // 30 cards dealt round the table, and the last two as the talon
        auto layout = Layout{};
        for (auto c = 0; c < 30; ++c) { layout[static_cast<std::size_t>(c % Seats)] |= bit(c); }
        layout[Rest] = bit(30) | bit(31);
        for (const auto setting : {0.0, 1.0}) {
            auto scope = TuningScope{};
            tuning.openVoids = setting;
            for (const auto open : {false, true}) {
                const auto taken
                    = open_whist::rollout(layout, 0, 0, 1, open, false, std::chrono::steady_clock::time_point::max());
                REQUIRE(taken);
                CHECK((*taken)[0] + (*taken)[1] + (*taken)[2] == bot::Tricks);
            }
        }
    }
}

TEST_CASE("a bot compares playing openly with playing closed", "[bot]")
{
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::HOW_TO_PLAY;
    state.hands[0] = 2233565770U;
    state.bids = {PREF_PASS, PREF_PASS, PREF_SIX};
    state.whisting = {PREF_WHIST, PREF_PASS, ""};
    auto turn = makeTurn(state, 3);
    // The paired evidence of `samples` deals, as the decision takes it (the same seed and the same count of deals)
    const auto evidence = [&](const int samples) {
        turn.samples = samples;
        return forecastOpenWhist(
            turn.hand,
            turn.seat,
            turn.declarer,
            turn.forehand,
            turn.contract,
            turn.talon,
            Whist::Pass,
            bot::detail::makeBudget(turn, std::chrono::milliseconds{500}),
            turn.seed);
    };
    const auto choice = [&](const int samples) {
        turn.samples = samples;
        return as<HowToPlay>(decideTurn(turn)).choice();
    };

    SECTION("the decision follows the evidence of its own deals, whatever their number")
    {
        // How often a few deals show an advantage depends on which deals were dealt, so no count of deals is assumed to
        // open: the choice has to be the one the same deals give.
        for (const auto samples : {6, 12, 24, 48}) {
            const auto forecast = evidence(samples);
            REQUIRE(forecast.samples == samples);
            CHECK(choice(samples) == (forecast.chooseOpen() ? PREF_OPENLY : "Closed"));
        }
    }

    SECTION("fewer than six deals, or a whist of the partner, close")
    {
        CHECK_FALSE(evidence(5).chooseOpen());
        CHECK(choice(5) == "Closed");
        CHECK(choice(1) == "Closed");
        turn.whisting[1] = PREF_WHIST;
        CHECK(choice(12) == "Closed");
    }

    SECTION("an advantage opens only when it is beyond one standard error of the paired differences")
    {
        // the sums of the differences of the settled whists, open less closed, of `samples` paired deals
        const auto opens = [](const int samples, const double total, const double squares) {
            return OpenWhistForecast{.samples = samples, .openOk = 0, .closedOk = 0, .sum = total, .squares = squares}
                .chooseOpen();
        };
        // too few deals, whatever they show
        CHECK_FALSE(opens(5, 50.0, 500.0));
        // the same gain in every deal: no spread, any gain is beyond it
        CHECK(opens(6, 12.0, 24.0));
        // a gain of 1 with a spread (the standard error is 0.6): beyond it
        CHECK(opens(12, 12.0, 60.0));
        // a gain of 0.25 with the spread of +1 and -1 (the standard error is 0.29): not beyond it
        CHECK_FALSE(opens(12, 3.0, 12.0));
        // no gain, and a loss
        CHECK_FALSE(opens(12, 0.0, 0.0));
        CHECK_FALSE(opens(12, -12.0, 12.0));
    }
}

TEST_CASE("bots prove the last trick without seeing hidden cards", "[bot]")
{
    auto play = Play{};
    play.position.trickNo = 9;
    play.knowledge.sizes = {1, 1, 1};
    play.knowledge.known[0] = bit(7);
    play.knowledge.unknown = bit(0) | bit(8) | bit(9) | bit(10);
    play.knowledge.restSize = 2;
    CHECK(forcedLastTrickWinner(play) == 0);
    play.stakes.contract.level = 6;
    CHECK(forcedRemainingTricks(play) == std::array{1, 0, 0});
    play.stakes.contract.trump = 1;
    CHECK_FALSE(forcedLastTrickWinner(play));
    CHECK_FALSE(forcedRemainingTricks(play));
    play.position.played = 1;
    CHECK_FALSE(forcedLastTrickWinner(play));
}

TEST_CASE("bots prove remaining tricks only when every continuation agrees", "[bot]")
{
    auto play = Play{};
    play.stakes.contract.level = 6;
    play.position.trickNo = 8;
    play.knowledge.sizes = {2, 2, 2};
    play.knowledge.known
        = {cards({"ace_of_spades", "king_of_spades"}),
           cards({"queen_of_spades", "jack_of_spades"}),
           cards({"10_of_spades", "9_of_spades"})};
    const auto result = [&] { return forcedRemainingTricks(play); };
    CHECK(result() == std::array{2, 0, 0});
    // Actual hidden hands in the position are not an input to the proof.
    play.position.hands = {0, 0, 0};
    CHECK(result() == std::array{2, 0, 0});
    play.stakes.contract.level = Miser;
    CHECK(result() == std::array{2, 0, 0});
    play.stakes.contract.level = AllPass;
    CHECK_FALSE(result());
    play.stakes.contract.level = 6;

    play.knowledge.known
        = {cards({"ace_of_spades", "7_of_clubs"}),
           cards({"king_of_spades", "ace_of_clubs"}),
           cards({"queen_of_spades", "king_of_clubs"})};
    CHECK(result() == std::array{1, 1, 0});

    // Seat 2 can discard the ace of clubs on a spade, or keep it to win the other trick.
    play.knowledge.known[1] = cards({"king_of_spades", "king_of_clubs"});
    play.knowledge.known[2] = cards({"ace_of_clubs", "7_of_hearts"});
    CHECK_FALSE(result());

    play.knowledge.unknown = play.knowledge.known[2];
    play.knowledge.known[2] = 0;
    CHECK_FALSE(result()); // more than one trick and a hidden hand: conservatively decline
    play.position.played = 1;
    CHECK_FALSE(result());
}

TEST_CASE("a bot proves a long unbeatable suit without searching every play", "[bot]")
{
    auto play = Play{};
    play.stakes.contract.level = 6;
    play.position.trickNo = 2;
    play.knowledge.sizes = {8, 8, 8};
    play.knowledge.known = {suitCards(0), suitCards(1), suitCards(2)};
    CHECK(forcedRemainingTricks(play) == std::array{8, 0, 0});
    play.stakes.contract.trump = 0;
    CHECK(forcedRemainingTricks(play) == std::array{8, 0, 0});
    // A void opponent can trump the lead, so the shortcut must not award the leader all tricks.
    play.stakes.contract.trump = 2;
    CHECK(forcedRemainingTricks(play) != std::array{8, 0, 0});
}

TEST_CASE("a bot concedes an all-pass deal only when no card of its hand can be overtaken", "[bot]")
{
    // The bot (seat 0) leads an empty trick of an all-pass deal; what it doesn't hold and hasn't seen out is unknown.
    auto play = Play{};
    play.stakes.contract.level = AllPass;
    play.seat = 0;
    play.position.seat = 0;
    play.position.trickNo = 2;
    const auto hold = [&](const Cards hand, const Cards unknown) {
        play.knowledge.known[0] = hand;
        play.knowledge.unknown = unknown;
    };
    const auto kingQueenOfSpades = cards({"king_of_spades", "queen_of_spades"});

    hold(cards({"ace_of_spades", "ace_of_hearts"}), cards({"king_of_spades", "7_of_hearts", "king_of_hearts"}));
    CHECK(allPassSweepIsCertain(play));

    // an unseen card above one of its own, in any suit it holds, may take a trick
    hold(cards({"ace_of_spades", "king_of_hearts"}), cards({"queen_of_spades", "ace_of_hearts", "7_of_clubs"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    hold(cards({"ace_of_spades", "7_of_hearts"}), cards({"king_of_spades", "8_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // an unseen ace of a suit the bot doesn't hold says nothing: only the unseen cards of its own suits count
    hold(cards({"queen_of_spades", "ace_of_hearts"}), cards({"jack_of_spades", "king_of_hearts", "ace_of_clubs"}));
    CHECK(allPassSweepIsCertain(play));

    // a suit that nobody else can hold any more needs no top card (7♠ here), and a suit the bot has none of is never
    // led
    hold(cards({"7_of_spades", "ace_of_hearts"}), cards({"king_of_hearts", "ace_of_clubs"}));
    CHECK(allPassSweepIsCertain(play));
    hold(cards({"7_of_spades", "8_of_spades"}), kingQueenOfSpades);
    CHECK_FALSE(allPassSweepIsCertain(play));
    hold(cards({"ace_of_hearts"}), cards({"king_of_hearts"}));
    CHECK(allPassSweepIsCertain(play));

    // nothing to take
    hold(0, cards({"king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));

    // the other situations are not a free lead
    hold(cards({"ace_of_spades", "ace_of_hearts"}), cards({"king_of_spades"}));
    REQUIRE(allPassSweepIsCertain(play));
    auto talonTrick = play;
    talonTrick.position.lead = suitOf(encode("9_of_clubs")); // the talon card of the first tricks sets the suit
    CHECK_FALSE(allPassSweepIsCertain(talonTrick));
    auto midTrick = play;
    midTrick.position.played = 1;
    midTrick.position.lead = suitOf(encode("9_of_clubs"));
    CHECK_FALSE(allPassSweepIsCertain(midTrick));
    auto notLeading = play;
    notLeading.position.played = 1; // cards of the trick are down while the lead says nothing yet: still not free
    CHECK_FALSE(allPassSweepIsCertain(notLeading));
    auto otherSeatToMove = play;
    otherSeatToMove.position.seat = 1;
    CHECK_FALSE(allPassSweepIsCertain(otherSeatToMove));
    auto contract = play;
    contract.stakes.contract.level = 7;
    CHECK_FALSE(allPassSweepIsCertain(contract));
}

TEST_CASE("a bot concedes an all-pass deal that it must win with a trick under way", "[bot]")
{
    // The bot (seat 1) follows a spade that seat 0 led; what it doesn't hold and hasn't seen is unknown.
    auto play = Play{};
    play.stakes.contract.level = AllPass;
    play.seat = 1;
    play.forehand = 0;
    play.position.seat = 1;
    play.position.trickNo = 4;
    play.position.played = 1;
    play.position.lead = suitOf(encode("9_of_spades"));
    play.position.best = encode("9_of_spades");
    play.position.winner = 0;
    play.position.trick = bit(play.position.best);
    const auto hold = [&](const Cards hand, const Cards unknown) {
        play.knowledge.known[1] = hand;
        play.knowledge.unknown = unknown;
        play.knowledge.excluded = {};
    };

    hold(cards({"ace_of_spades", "ace_of_hearts"}), cards({"king_of_spades", "king_of_hearts", "7_of_clubs"}));
    CHECK(allPassSweepIsCertain(play));

    // the trick must be won: a card that doesn't beat the one down, one that the seat behind may overtake, no card of
    // the suit led (nothing else wins, and the bot may not choose)
    hold(cards({"8_of_spades", "ace_of_hearts"}), cards({"king_of_spades", "king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    hold(cards({"queen_of_spades", "ace_of_hearts"}), cards({"king_of_spades", "king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    hold(cards({"ace_of_clubs", "ace_of_hearts"}), cards({"king_of_spades", "king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // and every later trick too, which the bot leads
    hold(cards({"ace_of_spades", "7_of_hearts"}), cards({"king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // every card that the bot may play must do it, or the concession takes away a better move: the ace wins and leaves
    // a hand that sweeps, but the 8♠ may be played instead, and ducks under the 9♠
    hold(cards({"ace_of_spades", "8_of_spades"}), cards({"king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // both win, and both leave a sweep
    hold(cards({"ace_of_spades", "king_of_spades"}), cards({"queen_of_spades", "king_of_hearts"}));
    CHECK(allPassSweepIsCertain(play));
    // the 10♠ doesn't stop the unseen queen, which takes the trick or the next one from either card
    hold(cards({"ace_of_spades", "10_of_spades"}), cards({"queen_of_spades"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // a card that neither of the others can hold is no danger: both have shown to be void in hearts (seats 2 and 0)
    hold(cards({"ace_of_spades", "7_of_hearts"}), cards({"king_of_hearts"}));
    play.knowledge.excluded[0] = play.knowledge.excluded[2] = cards({"king_of_hearts"});
    CHECK(allPassSweepIsCertain(play));
    play.knowledge.excluded[2] = 0;
    CHECK_FALSE(allPassSweepIsCertain(play));
    // the others' hands, where they are known, count in full
    play.knowledge.excluded[0] = play.knowledge.excluded[2] = cards({"king_of_hearts"});
    play.knowledge.known[2] = cards({"king_of_hearts"});
    CHECK_FALSE(allPassSweepIsCertain(play));

    // the last to play beats only the cards down, but each card it may play has to leave a sweep
    play.knowledge = {};
    play.position.played = 2;
    play.position.best = encode("8_of_spades");
    play.position.trick = bit(play.position.best) | bit(encode("7_of_spades"));
    hold(cards({"9_of_spades", "ace_of_spades"}), cards({"king_of_hearts"}));
    CHECK(allPassSweepIsCertain(play));
    // the ace wins, but would leave the 9♠ under the unseen 10♠, and the bot may play it instead of the 9♠
    hold(cards({"9_of_spades", "ace_of_spades"}), cards({"10_of_spades", "king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    // the ace is the only card that beats the 9♠ down, the 8♠ ducks under it: the bot may play it
    hold(cards({"8_of_spades", "ace_of_spades"}), cards({"king_of_hearts"}));
    play.position.best = encode("9_of_spades");
    play.position.trick = bit(play.position.best) | bit(encode("7_of_spades"));
    CHECK_FALSE(allPassSweepIsCertain(play));
    play.position.best = encode("8_of_spades");
    play.position.trick = bit(play.position.best) | bit(encode("7_of_spades"));
    hold(cards({"jack_of_spades", "queen_of_spades"}), cards({"king_of_spades"}));
    CHECK_FALSE(allPassSweepIsCertain(play));
    hold(cards({"7_of_hearts", "queen_of_spades"}), cards({"king_of_hearts"}));
    CHECK_FALSE(allPassSweepIsCertain(play));

    // the last trick has nothing after it
    play.position.trickNo = 9;
    play.position.played = 1;
    play.position.best = encode("king_of_spades");
    play.position.trick = bit(play.position.best);
    hold(cards({"ace_of_spades"}), cards({"queen_of_spades"}));
    CHECK(allPassSweepIsCertain(play));
    hold(cards({"queen_of_spades"}), cards({"jack_of_spades"}));
    CHECK_FALSE(allPassSweepIsCertain(play)); // under the king

    // what is down has to be what the position says
    hold(cards({"ace_of_spades", "ace_of_hearts"}), cards({"king_of_hearts"}));
    play.position.trickNo = 4;
    REQUIRE(allPassSweepIsCertain(play));
    auto wrongBest = play;
    wrongBest.position.best = encode("9_of_spades");
    CHECK_FALSE(allPassSweepIsCertain(wrongBest));
    auto wrongCount = play;
    wrongCount.position.played = 2;
    CHECK_FALSE(allPassSweepIsCertain(wrongCount));
    auto noSuit = play;
    noSuit.position.lead = NoSuit;
    CHECK_FALSE(allPassSweepIsCertain(noSuit));
    auto cardInTrick = play;
    cardInTrick.position.trick |= bit(encode("ace_of_spades"));
    cardInTrick.position.played = 2;
    CHECK_FALSE(allPassSweepIsCertain(cardInTrick));
}

TEST_CASE("a bot concedes a talon trick of an all-pass deal only when it leads every trick after it", "[bot]")
{
    // The bot (seat 0, the forehand) plays first to a trick led by the talon card, a club.
    auto play = Play{};
    play.stakes.contract.level = AllPass;
    play.seat = 0;
    play.forehand = 0;
    play.position.seat = 0;
    play.position.trickNo = 1;
    play.position.lead = suitOf(encode("9_of_clubs"));
    play.knowledge.known[0] = cards({"ace_of_clubs", "ace_of_hearts"});
    play.knowledge.unknown = cards({"king_of_clubs", "king_of_hearts"});
    CHECK(allPassSweepIsCertain(play)); // the third trick is the forehand's to lead
    // the second talon card, which leads the next trick, is not turned over yet
    play.position.trickNo = 0;
    CHECK_FALSE(allPassSweepIsCertain(play));
    // a talon card leads only the first two tricks
    play.position.trickNo = 2;
    CHECK_FALSE(allPassSweepIsCertain(play));
    play.position.trickNo = 1;
    // the forehand leads the third trick, and the bot does not win it until then
    auto notForehand = play;
    notForehand.forehand = 1;
    CHECK_FALSE(allPassSweepIsCertain(notForehand));
    auto behind = play;
    behind.seat = behind.position.seat = 2;
    behind.knowledge.known = {0, 0, play.knowledge.known[0]};
    behind.position.played = 2;
    behind.position.best = encode("10_of_clubs");
    behind.position.trick = bit(behind.position.best) | bit(encode("8_of_clubs"));
    CHECK_FALSE(allPassSweepIsCertain(behind));
    // an empty trick is led freely from the third trick, and from no earlier one
    auto free = play;
    free.position.lead = NoSuit;
    free.position.trickNo = 2;
    CHECK(allPassSweepIsCertain(free));
    free.position.trickNo = 1;
    CHECK_FALSE(allPassSweepIsCertain(free));
    // the winner of a trick leads the next one from the fourth trick
    behind.position.trickNo = 2;
    CHECK(allPassSweepIsCertain(behind));
}

TEST_CASE("bots prove that a leader of unbeatable cards takes every remaining trick", "[bot]")
{
    // Eight tricks to play, which the search of every continuation does not finish. Seat 0 leads the top four cards of
    // two suits; seat 1 has the rest of them, and seat 2 a suit of its own.
    auto play = Play{};
    play.stakes.contract.level = 6;
    play.stakes.declarer = 0;
    play.position.trickNo = 2;
    play.knowledge.sizes = {8, 8, 8};
    const auto high = [](const int suit) { return suitCards(suit) & (Cards{0xF0} << static_cast<unsigned>(suit * 8)); };
    const auto low = [](const int suit) { return suitCards(suit) & (Cards{0x0F} << static_cast<unsigned>(suit * 8)); };
    play.knowledge.known = {high(0) | high(2), low(0) | low(2), suitCards(1)};
    CHECK(forcedRemainingTricks(play) == std::array{8, 0, 0});
    CHECK(optimalRemainingTricks(play) == std::array{8, 0, 0});
    play.stakes.contract.level = Miser; // forced all the same: a misère declarer pays for each of them
    CHECK(optimalRemainingTricks(play) == std::array{8, 0, 0});
    play.stakes.contract.level = 6;
    // the stops of the search stay: no nodes, no time
    CHECK_FALSE(optimalRemainingTricks(play, {}, 0));
    auto expired = Budget{};
    expired.deadline = std::chrono::steady_clock::time_point::min();
    CHECK_FALSE(optimalRemainingTricks(play, expired));

    // an opponent's heart above the leader's lowest is no sweep, and neither is a trump that an opponent may play
    auto beaten = play;
    beaten.knowledge.known[0] = high(0) | (high(2) & ~bit(encode("jack_of_hearts"))) | bit(encode("10_of_hearts"));
    beaten.knowledge.known[1] = low(0) | (low(2) & ~bit(encode("10_of_hearts"))) | bit(encode("jack_of_hearts"));
    CHECK_FALSE(forcedRemainingTricks(beaten) == std::array{8, 0, 0});
    auto trumped = play;
    trumped.stakes.contract.trump = 1;
    CHECK_FALSE(forcedRemainingTricks(trumped) == std::array{8, 0, 0});
    // the leader's own trumps, when they are all there is to lead and nobody's can beat them, still sweep
    trumped.position.trickNo = 6;
    trumped.knowledge.sizes = {4, 4, 4};
    trumped.knowledge.known = {high(1), low(1), low(0)};
    CHECK(forcedRemainingTricks(trumped) == std::array{4, 0, 0});
}

TEST_CASE("a defending bot that leads cards nobody can beat takes the rest without searching", "[bot]")
{
    // seat 0 declares and holds two of three diamonds that are not in sight; seat 1 leads the spades nobody can beat
    auto play = Play{};
    play.stakes.declarer = 0;
    play.stakes.contract.level = 7;
    play.seat = 1;
    play.position.seat = 1;
    play.position.trickNo = 8;
    play.knowledge.sizes = {2, 2, 2};
    play.knowledge.known = {0, cards({"ace_of_spades", "king_of_spades"}), cards({"7_of_hearts", "8_of_hearts"})};
    play.knowledge.unknown = cards({"9_of_diamonds", "10_of_diamonds", "jack_of_diamonds"});
    play.knowledge.restSize = 1;
    CHECK(defenderRemainingTricks(play) == std::array{0, 2, 0});
    CHECK_FALSE(defenderRemainingTricks(play, {}, 0));
    auto expired = Budget{};
    expired.deadline = std::chrono::steady_clock::time_point::min();
    CHECK_FALSE(defenderRemainingTricks(play, expired));
    // the declarer may hold a spade above the leader's: the search says what it takes
    play.knowledge.known[1] = cards({"queen_of_spades", "king_of_spades"});
    play.knowledge.unknown = cards({"ace_of_spades", "10_of_diamonds", "jack_of_diamonds"});
    CHECK_FALSE(defenderRemainingTricks(play)); // the worlds disagree
}

TEST_CASE("bot whists an eight or nine only with a margin over the pass", "[bot]")
{
    CHECK(Tuning{}.whistMargin8 == 0.0); // an eight has none
    CHECK(Tuning{}.whistMargin9 == 20.0);
}

TEST_CASE("the trick strength counts ruffs and length", "[bot]")
{
    // seven spades without the ace, a void in clubs: a nine of spades that `strength` takes for a weak hand
    const auto hand = cards(
        {"king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "8_of_spades",
         "7_of_spades",
         "ace_of_hearts",
         "king_of_hearts",
         "ace_of_diamonds"});
    CHECK(strength(hand, 0) < 8.5);
    CHECK(trickStrength(hand, 0) > 8.5);
    CHECK(trickStrength(hand, 0) > trickStrength(hand, 1)); // clubs, of which it has none, are no trump for it
    // only the declarer of a seven is judged by it
    CHECK(Tuning{}.declarerTricks == 7.0);
    CHECK(declarerClaimsTricks(7));
    CHECK_FALSE(declarerClaimsTricks(6));
    CHECK_FALSE(declarerClaimsTricks(9));
    CHECK(declarerSlack(7) == Tuning{}.declarerTrickSlack);
    CHECK(declarerSlack(9) == Tuning{}.declarerSlack);
}

TEST_CASE("a sample that can't keep to a claim is the closest one", "[bot]")
{
    const auto restore = TuningScope{};
    REQUIRE(Tuning{}.claimClosest == 2.0);
    auto k = Knowledge{};
    k.sizes = {10, 10, 10};
    k.restSize = 2;
    k.known[0] = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "king_of_hearts",
         "ace_of_diamonds",
         "king_of_diamonds"});
    k.unknown = ~k.known[0];
    // seat 1 can't have this strength in spades without the top spades, which seat 0 holds
    k.claims.push_back({.seat = 1, .trump = 0, .atLeast = 9.5, .played = 0});
    const auto mean = [&] {
        auto rng = std::mt19937_64{7};
        auto totalStrength = 0.0;
        for (auto i = 0; i < 30; ++i) {
            const auto layout = sample(k, rng);
            REQUIRE(layout);
            totalStrength += strength((*layout)[1], 0);
        }
        return totalStrength / 30;
    };
    tuning.claimClosest = 0.0;
    const auto last = mean();
    tuning.claimClosest = 1.0;
    const auto closest = mean();
    CHECK(closest > last + 1.0);
}

TEST_CASE("a late all-pass card mixes the rollout of independent players", "[bot]")
{
    const auto restore = TuningScope{};
    REQUIRE(Tuning{}.lateAllPassMix == 0.35);
    REQUIRE(Tuning{}.lateAllPassFrom == 3.0);
    auto play = Play{};
    play.stakes.contract.level = AllPass;
    play.stakes.round = 2;
    play.seat = 0;
    play.position.seat = 0;
    play.position.trickNo = 7;
    play.taken = {2, 3, 2};
    play.knowledge.sizes = {3, 3, 3};
    play.knowledge.known
        = {cards({"7_of_spades", "king_of_hearts", "9_of_clubs"}),
           cards({"8_of_spades", "7_of_hearts", "ace_of_clubs"}),
           cards({"ace_of_spades", "8_of_hearts", "7_of_clubs"})};
    const auto hand = play.knowledge.known[0];
    const auto candidates = distinctCards(hand, ~play.gone);
    auto layout = Layout{};
    for (auto s = 0uz; s < Seats; ++s) { layout[s] = play.knowledge.known[s]; }
    const auto rolled = allPassCardValues(play, layout, candidates);
    const auto best = candidates[static_cast<std::size_t>(std::ranges::max_element(rolled) - rolled.begin())];
    tuning.lateAllPassMix = 0.0;
    const auto off = chooseCard(play, hand, Budget{}, 1);
    tuning.lateAllPassMix = 1.0;
    CHECK(chooseCard(play, hand, Budget{}, 1) == best);
    // before `lateAllPassFrom` the mix is not used
    play.position.trickNo = 2;
    tuning.lateAllPassMix = 0.0;
    const auto early = chooseCard(play, hand, Budget{}, 1);
    tuning.lateAllPassMix = 1.0;
    CHECK(chooseCard(play, hand, Budget{}, 1) == early);
    // other contracts are untouched
    play.position.trickNo = 7;
    play.stakes.contract.level = 6;
    play.stakes.declarer = 1;
    tuning.lateAllPassMix = 0.0;
    const auto contract = chooseCard(play, hand, Budget{}, 1);
    tuning.lateAllPassMix = 1.0;
    CHECK(chooseCard(play, hand, Budget{}, 1) == contract);
    CHECK((off >= 0 and (hand & bit(off)) != 0));
}

TEST_CASE("bot offer upside proof covers cooperative play and hard knowledge", "[bot]")
{
    auto play = Play{};
    play.stakes.contract.level = 7;
    play.stakes.declarer = 0;
    play.position.trickNo = 8;
    play.knowledge.sizes = {2, 2, 2};
    play.knowledge.known
        = {cards({"ace_of_spades", "7_of_clubs"}),
           cards({"king_of_spades", "8_of_hearts"}),
           cards({"ace_of_clubs", "7_of_hearts"})};
    const auto optimal = optimalRemainingTricks(play);
    REQUIRE(optimal);
    REQUIRE((*optimal)[0] == 1);
    CHECK_FALSE(offerHasNoUpside(play, 1)); // defenders can cooperate to give declarer both
    CHECK(offerHasNoUpside(play, 2));
    play.position.hands = {~Cards{}, ~Cards{}, ~Cards{}};
    CHECK_FALSE(offerHasNoUpside(play, 1));
    CHECK_FALSE(offerHasNoUpside(play, 2, {}, 0));
    auto budget = Budget{};
    budget.deadline = std::chrono::steady_clock::time_point::min();
    CHECK_FALSE(offerHasNoUpside(play, 2, budget));
    auto serial = std::atomic<std::uint64_t>{2};
    budget = {};
    budget.serial = &serial;
    budget.expected = 1;
    CHECK_FALSE(offerHasNoUpside(play, 2, budget));
    play.seat = 1;
    CHECK_FALSE(offerHasNoUpside(play, 2));
    CHECK(offerHasNoUpside(play, 0));
    play.stakes.contract.level = Miser;
    CHECK_FALSE(offerHasNoUpside(play, 1));
    CHECK(offerHasNoUpside(play, 2));
    play.seat = 0;
    CHECK_FALSE(offerHasNoUpside(play, 2));
    CHECK(offerHasNoUpside(play, 0));
    play.stakes.contract.level = 7;

    // Two compatible hidden worlds, one with upside and one without: TT bounds must not leak.
    play.position.trickNo = 9;
    play.knowledge.sizes = {1, 1, 1};
    play.knowledge.known = {bit(6), bit(5), 0};
    play.knowledge.unknown = bit(7) | bit(8);
    play.knowledge.restSize = 1;
    CHECK_FALSE(offerHasNoUpside(play, 0));
    play.knowledge.excluded[2] = bit(8);
    CHECK(offerHasNoUpside(play, 0));
    play.knowledge.excluded[2] = bit(7);
    CHECK_FALSE(offerHasNoUpside(play, 0));
    play.knowledge.excluded[Rest] = bit(7) | bit(8);
    CHECK_FALSE(offerHasNoUpside(play, 1)); // no valid world

    // A partial trick, won by the declarer, reverses the preference for each side in misère.
    play.knowledge = {};
    play.position = {};
    play.position.trickNo = 9;
    play.position.seat = 1;
    play.position.played = 1;
    play.position.lead = 0;
    play.position.best = 7;
    play.position.winner = 0;
    play.position.trick = bit(7);
    play.knowledge.sizes = {0, 1, 1};
    play.knowledge.known = {0, bit(6), bit(5)};
    CHECK(offerHasNoUpside(play, 1));
    CHECK_FALSE(offerHasNoUpside(play, 0));
    play.seat = 1;
    CHECK(offerHasNoUpside(play, 1));
    CHECK(offerHasNoUpside(play, 0));
    play.stakes.contract.level = Miser;
    CHECK_FALSE(offerHasNoUpside(play, 0));
    CHECK(offerHasNoUpside(play, 1));
    play.seat = 0;
    CHECK(offerHasNoUpside(play, 1));
    CHECK(offerHasNoUpside(play, 0));
    play.position.winner = 1; // the winner cannot be a seat yet to play
    CHECK_FALSE(offerHasNoUpside(play, 1));
}

TEST_CASE("bot low card tie keeps the chosen suit and exact score", "[bot]")
{
    const auto restore = TuningScope{};
    REQUIRE(Tuning{}.lowCardTie == 1.0);
    const auto candidates = std::vector{6, 3, 11, 2};
    const auto tied = std::vector{4.0, 4.0, 4.0, 3.0};
    tuning.lowCardTie = 0.0;
    CHECK(scoredCard(candidates, tied, 6, 1) == 6);
    tuning.lowCardTie = Tuning{}.lowCardTie;
    CHECK(scoredCard(candidates, tied, 6, 1) == 3);
    CHECK(scoredCard(candidates, tied, 10, 1) == 3);
    CHECK(scoredCard(candidates, tied, Miser, 1) == 6);
    CHECK(scoredCard(candidates, tied, AllPass, 1) == 6);
    CHECK(scoredCard(candidates, tied, 6, 0) == 6);
    CHECK(scoredCard(candidates, std::vector{4.0, 3.0, 4.0, 2.0}, 7, 1) == 6);
    CHECK(scoredCard(candidates, std::vector{3.0, 3.0, 4.0, 3.0}, 7, 1) == 11);
    CHECK(scoredCard(candidates, std::vector{4.0, 4.0 - 1e-12, 3.0, 2.0}, 7, 1) == 6);

    auto play = Play{};
    play.stakes.contract.level = 6;
    play.stakes.declarer = 0;
    play.position.trickNo = 8;
    play.knowledge.sizes = {2, 2, 2};
    play.knowledge.known
        = {cards({"7_of_clubs", "9_of_clubs"}),
           cards({"8_of_clubs", "7_of_hearts"}),
           cards({"10_of_clubs", "8_of_hearts"})};
    const auto hand = play.knowledge.known[0];
    tuning.lowCardTie = 0.0;
    CHECK(chooseCard(play, hand, Budget{}, 1) == encode("9_of_clubs"));
    tuning.lowCardTie = Tuning{}.lowCardTie;
    CHECK(chooseCard(play, hand, Budget{}, 1) == encode("7_of_clubs"));
    CHECK(chooseCard(play, hand, Budget{.maxSamples = 0}, 1) == encode("9_of_clubs"));
}

TEST_CASE("a bot offers an exact optimal continuation with visible hands", "[bot]")
{
    auto play = Play{};
    play.stakes.contract.level = 7;
    play.stakes.declarer = 0;
    play.position.trickNo = 8;
    play.knowledge.sizes = {2, 2, 2};
    play.knowledge.known
        = {cards({"ace_of_spades", "7_of_clubs"}),
           cards({"king_of_spades", "king_of_clubs"}),
           cards({"ace_of_clubs", "7_of_hearts"})};
    CHECK_FALSE(forcedRemainingTricks(play)); // suboptimal defensive plays change the result
    const auto result = optimalRemainingTricks(play);
    REQUIRE(result);
    CHECK((*result)[0] == 1); // independent of the declared seven
    CHECK((*result)[0] + (*result)[1] + (*result)[2] == 2);
    play.position.hands = {~Cards{}, ~Cards{}, ~Cards{}}; // hidden server hands are irrelevant
    CHECK(optimalRemainingTricks(play) == result);
    CHECK_FALSE(optimalRemainingTricks(play, {}, 0));
    auto budget = Budget{};
    budget.deadline = std::chrono::steady_clock::time_point::min();
    CHECK_FALSE(optimalRemainingTricks(play, budget));
    play.knowledge.unknown = play.knowledge.known[2];
    play.knowledge.known[2] = 0;
    CHECK_FALSE(optimalRemainingTricks(play));
}

TEST_CASE("a bot solves a partially played trick", "[bot]")
{
    auto play = Play{};
    play.stakes.contract.level = 6;
    play.stakes.declarer = 0;
    play.position.trickNo = 9;
    play.position.seat = 1;
    play.position.played = 1;
    play.position.lead = 0;
    play.position.best = 7;
    play.position.winner = 0;
    play.position.trick = bit(7);
    play.knowledge.sizes = {0, 1, 1};
    play.knowledge.known = {0, bit(6), bit(5)};
    CHECK(optimalRemainingTricks(play) == std::array{1, 0, 0});
    play.stakes.contract.level = Miser;
    CHECK(optimalRemainingTricks(play) == std::array{1, 0, 0});
}

TEST_CASE("a defending bot proves exact remaining tricks across hidden declarer cards", "[bot]")
{
    // Multi-trick non-forced optimal defense with hidden declarer cards.
    {
        auto play = Play{};
        play.stakes.declarer = 0;
        play.stakes.contract.level = 7;
        play.stakes.contract.trump = 0;
        play.seat = 1;
        play.position.seat = 1;
        play.position.trickNo = 8;
        play.position.hands = {~Cards{}, 0, 0}; // hidden server hands are ignored
        play.knowledge.sizes = {2, 2, 2};
        play.knowledge.known = {
            cards({"ace_of_spades"}),
            cards({"king_of_spades", "7_of_clubs"}),
            cards({"ace_of_clubs", "8_of_clubs"}),
        };
        play.knowledge.unknown = cards({"7_of_diamonds", "8_of_diamonds", "9_of_diamonds"});
        play.knowledge.restSize = 2;
        CHECK_FALSE(forcedRemainingTricks(play));
        const auto result = defenderRemainingTricks(play);
        REQUIRE(result);
        CHECK((*result)[0] == 1);
        CHECK((*result)[0] + (*result)[1] + (*result)[2] == 2);

        // Node limit 0 and expired deadline return nullopt.
        CHECK_FALSE(defenderRemainingTricks(play, {}, 0));
        auto budget = Budget{};
        budget.deadline = std::chrono::steady_clock::time_point::min();
        CHECK_FALSE(defenderRemainingTricks(play, budget));

        // If worlds disagree on declarer's trick count, no offer is made.
        play.knowledge.known[0] = 0;
        play.knowledge.unknown = cards({"ace_of_spades", "7_of_diamonds", "8_of_diamonds"});
        play.knowledge.restSize = 1;
        CHECK_FALSE(defenderRemainingTricks(play));
    }

    // Belief-state trap: both worlds have double-dummy value 2, yet no single lead achieves 2 in both.
    {
        auto play = Play{};
        play.stakes.declarer = 0;
        play.stakes.contract.level = Miser;
        play.stakes.contract.trump = NoSuit;
        play.seat = 1;
        play.position.seat = 1;
        play.position.trickNo = 8;
        play.knowledge.sizes = {2, 2, 2};
        play.knowledge.known = {
            cards({"9_of_hearts"}),
            cards({"8_of_spades", "8_of_clubs"}),
            cards({"7_of_spades", "7_of_clubs"}),
        };
        play.knowledge.unknown = cards({"ace_of_spades", "ace_of_clubs"});
        play.knowledge.restSize = 1;
        CHECK_FALSE(defenderRemainingTricks(play));

        // With both aces known to be in declarer's hand (1 world), the defense forces 2 tricks.
        play.knowledge.known[0] = cards({"ace_of_spades", "ace_of_clubs"});
        play.knowledge.unknown = 0;
        play.knowledge.restSize = 0;
        CHECK(defenderRemainingTricks(play) == std::array{2, 0, 0});
    }

    // Void-forced single world via excluded[declarer].
    {
        auto play = Play{};
        play.stakes.declarer = 0;
        play.stakes.contract.level = 7;
        play.stakes.contract.trump = 0;
        play.seat = 1;
        play.position.seat = 1;
        play.position.trickNo = 9;
        play.knowledge.sizes = {1, 1, 1};
        play.knowledge.known = {0, cards({"king_of_spades"}), cards({"7_of_clubs"})};
        play.knowledge.unknown = cards({"ace_of_spades", "7_of_diamonds", "8_of_diamonds"});
        play.knowledge.restSize = 2;
        play.knowledge.excluded[0] = cards({"7_of_diamonds", "8_of_diamonds"});
        CHECK(defenderRemainingTricks(play) == std::array{1, 0, 0});
    }

    // Partially played tricks (played == 1 and played == 2).
    {
        auto play = Play{};
        play.stakes.declarer = 0;
        play.stakes.contract.level = 6;
        play.stakes.contract.trump = NoSuit;
        play.seat = 1;
        play.position.trickNo = 9;
        play.position.seat = 1;
        play.position.played = 1;
        play.position.lead = 0;
        play.position.best = encode("7_of_spades");
        play.position.winner = 0;
        play.position.trick = bit(encode("7_of_spades"));
        play.knowledge.sizes = {0, 1, 1};
        play.knowledge.known = {0, cards({"ace_of_spades"}), cards({"8_of_spades"})};
        CHECK(defenderRemainingTricks(play) == std::array{0, 1, 0});

        play.position.seat = 2;
        play.position.played = 2;
        play.position.best = encode("ace_of_spades");
        play.position.winner = 1;
        play.position.trick |= bit(encode("ace_of_spades"));
        play.knowledge.sizes = {0, 0, 1};
        play.knowledge.known = {0, 0, cards({"8_of_spades"})};
        CHECK(defenderRemainingTricks(play) == std::array{0, 1, 0});
    }

    // Full 10-card opening sweep across C(12, 2) = 66 worlds via the sweep fast-path.
    {
        auto play = Play{};
        play.stakes.declarer = 0;
        play.stakes.contract.level = 6;
        play.stakes.contract.trump = 0;
        play.seat = 1;
        play.position.seat = 1;
        play.position.trickNo = 0;
        play.knowledge.sizes = {10, 10, 10};
        play.knowledge.known[1] = suitCards(0) | cards({"ace_of_clubs", "ace_of_diamonds"});
        play.knowledge.known[2] = cards(
            {"7_of_hearts",
             "8_of_hearts",
             "9_of_hearts",
             "10_of_hearts",
             "jack_of_hearts",
             "queen_of_hearts",
             "king_of_hearts",
             "ace_of_hearts",
             "7_of_clubs",
             "8_of_clubs"});
        play.knowledge.unknown = ~(play.knowledge.known[1] | play.knowledge.known[2]);
        play.knowledge.restSize = 2;
        const auto result = defenderRemainingTricks(play);
        REQUIRE(result);
        CHECK(*result == std::array{0, 10, 0});
    }
}

TEST_CASE("a bot solves full opening hands independent of the contract level", "[bot]")
{
    auto rng = std::mt19937_64{20261206};
    for (auto deal = 0; deal <= 15; ++deal) {
        auto deck = std::array<int, 32>{};
        for (auto i = 0; i < 32; ++i) { deck[static_cast<std::size_t>(i)] = i; }
        std::shuffle(deck.begin(), deck.end(), rng);
        if (deal != 0 and deal != 15) { continue; }
        auto play = Play{};
        play.stakes.contract.level = 7;
        play.stakes.contract.trump = deal % 5 - 1;
        play.stakes.declarer = 0;
        play.knowledge.sizes = {10, 10, 10};
        for (auto i = 0; i < 30; ++i) {
            play.knowledge.known[static_cast<std::size_t>(i / 10)] |= bit(deck[static_cast<std::size_t>(i)]);
        }
        play.knowledge.unknown = bit(deck[30]) | bit(deck[31]);
        play.knowledge.restSize = 2;
        auto strongest = 0;
        for (auto s = 1; s < Seats; ++s) {
            if (strength(play.knowledge.known[static_cast<std::size_t>(s)], play.stakes.contract.trump)
                > strength(play.knowledge.known[static_cast<std::size_t>(strongest)], play.stakes.contract.trump)) {
                strongest = s;
            }
        }
        std::swap(play.knowledge.known[0], play.knowledge.known[static_cast<std::size_t>(strongest)]);
        const auto result = optimalRemainingTricks(play);
        REQUIRE(result);
        CHECK((*result)[0] == (deal == 0 ? 8 : 6));
    }
}

TEST_CASE("a misère declarer pays for every trick, past the quick search's cap", "[bot]")
{
    // the declarer leads five spades nobody else holds: it takes all five, not just the three the cap counts
    auto solver = Solver{};
    solver.reset({.trump = NoSuit, .target = 1U, .maximizers = 6U});
    auto position = SolverPosition{};
    position.hands
        = {cards({"ace_of_spades", "king_of_spades", "queen_of_spades", "jack_of_spades", "10_of_spades"}),
           cards({"7_of_clubs", "8_of_clubs", "9_of_clubs", "10_of_clubs", "jack_of_clubs"}),
           cards({"7_of_hearts", "8_of_hearts", "9_of_hearts", "10_of_hearts", "jack_of_hearts"})};
    CHECK(solver.solve(position, MiserCap) == MiserCap);
    CHECK(miserTricks(solver, position) == 5);
    CHECK(miserTricksAfter(solver, position, encode("ace_of_spades")) == 5);
    // a declarer who takes none is settled by the quick search alone
    position.hands[0] = cards({"7_of_spades", "8_of_spades", "9_of_spades", "7_of_diamonds", "8_of_diamonds"});
    position.hands[1]
        = cards({"ace_of_spades", "king_of_spades", "queen_of_spades", "ace_of_diamonds", "king_of_diamonds"});
    CHECK(miserTricks(solver, position) == 0);
    // and the forecast of a misère charges them all: five tricks cost more than three
    auto layout = Layout{};
    const auto misere = Contract{.level = Miser, .trump = NoSuit};
    CHECK(declaringValue(misere, 0, layout, 5) < declaringValue(misere, 0, layout, 3));
}

TEST_CASE("a bot plays to make or catch the contract", "[bot]")
{
    // The last two tricks: seat 0 led the king of spades, seat 1 played the queen; seat 2 holds the seven and the ace
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::PLAYING;
    state.hands = {cards({"ace_of_clubs"}), cards({"king_of_clubs"}), cards({"7_of_spades", "ace_of_spades"})};
    state.trick = {{0, encode("king_of_spades")}, {1, encode("queen_of_spades")}};
    state.toMove = state.controller = 2;
    state.tricksTaken = {0, 4, 4};
    state.howToPlay = {"", "", ""};
    const auto card = [&] { return as<PlayCard>(decision(makeTurn(state, 9))).card(); };
    SECTION("the declarer takes the trick, or ducks it in a misère")
    {
        state.bids = {PREF_PASS, PREF_PASS, PREF_SIX PREF_HEART};
        state.whisting = {PREF_WHIST, PREF_WHIST, ""};
        CHECK(card() == "ace_of_spades");
        state.bids[2] = PREF_MISER;
        CHECK(card() == "7_of_spades");
    }
    SECTION("a defender takes it, or leaves it to the declarer of a misère")
    {
        state.bids = {PREF_SIX PREF_HEART, PREF_PASS, PREF_PASS};
        state.whisting = {"", PREF_WHIST, PREF_WHIST};
        CHECK(card() == "ace_of_spades");
        state.bids[0] = PREF_MISER;
        CHECK(card() == "7_of_spades");
    }
}

TEST_CASE("expired auctions do not complete a partial layout", "[bot]")
{
    const auto hand = cards(
        {"ace_of_hearts",
         "king_of_hearts",
         "queen_of_hearts",
         "jack_of_hearts",
         "10_of_hearts",
         "9_of_hearts",
         "7_of_spades",
         "8_of_spades",
         "7_of_clubs",
         "7_of_diamonds"});
    const auto expired = Budget{.deadline = std::chrono::steady_clock::time_point::min()};
    CHECK(forecastBidding(hand, 0, 0, 1, {}, expired, 3).samples == 0);
    CHECK(forecastWithoutTalon(hand, 0, 0, {}, expired, 3).samples == 0);
    CHECK_FALSE(forecastMiser(hand, 0, 0, {}, true, expired, 3, 0));
    const auto twelve = hand | cards({"8_of_clubs", "8_of_diamonds"});
    const auto allowed = std::vector<Contract>{{.level = 6, .trump = NoSuit}};
    const auto fallback = chooseDeclaration(twelve, 0, 0, allowed, expired, 3);
    CHECK(fallback.contract == allowed.front());
    CHECK(count(fallback.discard) == 2);
    CHECK((fallback.discard & ~twelve) == 0);
}

TEST_CASE("a declarer sure of a higher contract does not order a lower one", "[bot]")
{
    // six diamonds from the ace and four clubs with the ace: seven tricks whatever the others hold. A six would be
    // worth more whists, since a whister of it is left short of their tricks
    const auto twelve = cards(
        {"king_of_spades",
         "jack_of_spades",
         "ace_of_clubs",
         "9_of_clubs",
         "8_of_clubs",
         "7_of_clubs",
         "ace_of_diamonds",
         "king_of_diamonds",
         "queen_of_diamonds",
         "jack_of_diamonds",
         "10_of_diamonds",
         "8_of_diamonds"});
    auto allowed = std::vector<Contract>{};
    for (auto level = 6; level <= 10; ++level) {
        for (const auto trump : Trumps) { allowed.push_back({.level = level, .trump = trump}); }
    }
    const auto budget = Budget{.maxSamples = 64, .minSamples = 64};
    const auto saved = tuning;
    tuning.sureDeclare = 0.0;
    const auto byWhists = chooseDeclaration(twelve, 2, 0, allowed, budget, 7);
    tuning.sureDeclare = 1.0;
    const auto fair = chooseDeclaration(twelve, 2, 0, allowed, budget, 7);
    tuning = saved;
    CHECK(byWhists.contract.level == 6);
    CHECK(fair.contract.level == 7);
    CHECK(fair.value < byWhists.value);
}

TEST_CASE("expired card and whist searches do not start a layout", "[bot]")
{
    const auto expired = Budget{.deadline = std::chrono::steady_clock::time_point::min()};
    auto play = Play{};
    play.stakes.contract = {.level = 6, .trump = NoSuit};
    const auto legalCards = cards({"7_of_clubs", "king_of_spades"});
    const auto before = samplingStats.calls;
    const auto card = chooseCard(play, legalCards, expired, 0);
    CHECK((legalCards & bit(card)) != 0);
    play.stakes.contract.level = AllPass;
    const auto restore = TuningScope{};
    tuning.allPassRollout = 1.0;
    CHECK((legalCards & bit(chooseCard(play, legalCards, expired, 0))) != 0);
    CHECK(forecastDefence(0, 1, 0, 0, {.level = Miser, .trump = NoSuit}, 0, expired, 0).samples.empty());
    CHECK(samplingStats.calls == before);
}

TEST_CASE("a bot decides within its time", "[bot]")
{
    // without a number of deals set, a decision takes its time and no more: half a second for a card, a second for
    // the rest (a debug build may need a little more for the few deals it always looks at)
    const auto timed = [](Turn turn) {
        turn.asked = std::chrono::steady_clock::now();
        const auto started = std::chrono::steady_clock::now();
        std::ignore = decideTurn(turn);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    };
    const auto hand = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "ace_of_diamonds"});
    auto bidding = biddingTurn(hand);
    bidding.samples.reset();
    CHECK(timed(bidding) < 2.0);
    // a misère worth estimating has a second more
    auto miser = biddingTurn(cards(
        {"7_of_spades",
         "9_of_spades",
         "queen_of_spades",
         "7_of_clubs",
         "8_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "9_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds"}));
    miser.samples.reset();
    CHECK(timed(miser) < 3.0);
    auto state = playingState();
    state.toMove = state.controller = 1;
    auto play = makeTurn(state, 1);
    CHECK(timed(play) < 1.5);
    // a decision whose turn is gone stops at once: the table has moved on
    auto serial = std::atomic<std::uint64_t>{2};
    bidding.serial = &serial;
    bidding.expected = 1;
    CHECK(timed(bidding) < 0.2);
}

TEST_CASE("decision odds evaluate contracts, whisting, open play, and card play without peeking", "[bot][odds]")
{
    const auto findOption = [](const DecisionOdds& odds, const std::string_view key) -> const DecisionOddsOption* {
        for (const auto& opt : odds.options()) {
            if (opt.key() == key) { return &opt; }
        }
        return nullptr;
    };
    const auto checkReasons = [](const DecisionOdds& odds) {
        for (const auto& option : odds.options()) {
            CHECK((option.reason() != ODDS_REASON_NONE) == option.best());
            CHECK(option.has_reason() == option.best());
        }
    };

    SECTION("opposing Nine WT finalization uses only the bidder's hand")
    {
        const auto hand = cards(
            {"ace_of_hearts",
             "king_of_hearts",
             "queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts",
             "9_of_hearts",
             "ace_of_spades",
             "ace_of_diamonds",
             "8_of_diamonds",
             "7_of_diamonds"});
        auto knowledge = Knowledge{};
        knowledge.known[0] = hand;
        knowledge.sizes = {10, 10, 10};
        knowledge.restSize = 2;
        knowledge.unknown = ~hand;
        auto rng = std::mt19937_64{42};
        const auto first = dealAny(knowledge, rng);
        const auto second = dealAny(knowledge, rng);
        REQUIRE(first);
        REQUIRE(second);
        REQUIRE((*first)[1] != (*second)[1]);
        const auto a = bot::detail::opponentNineWtContract((*first)[0]);
        const auto b = bot::detail::opponentNineWtContract((*second)[0]);
        CHECK(a == b);
        CHECK(a.level == 9);
        CHECK(a.trump == suitIndex(PREF_HEARTS));
    }

    SECTION("the last trick goes to its actual defender")
    {
        auto turn = Turn{};
        turn.stage = GameStage::PLAYING;
        turn.ids = {"declarer", "partner", "human"};
        turn.seat = turn.toMove = 2;
        turn.samples = 1;
        const auto ace = cards({"ace_of_hearts"});
        const auto seven = cards({"7_of_hearts"});
        const auto eight = cards({"8_of_hearts"});
        turn.legal = ace;
        turn.play.seat = 2;
        turn.play.stakes.contract = {.level = 6, .trump = suitIndex(PREF_SPADES)};
        turn.play.stakes.declarer = 0;
        turn.play.stakes.whist = {Whist::Pass, Whist::Whist, Whist::Whist};
        turn.play.taken = {7, 1, 1};
        turn.play.knowledge.known[2] = ace;
        turn.play.knowledge.sizes = {0, 0, 1};
        turn.play.position.seat = 2;
        turn.play.position.trickNo = 9;
        turn.play.position.lead = suitIndex(PREF_HEARTS);
        turn.play.position.best = lowest(eight);
        turn.play.position.winner = 0;
        turn.play.position.played = 2;
        turn.play.position.trick = seven | eight;
        const auto odds = evaluateDecisionOdds(turn);
        REQUIRE(odds.options_size() == 1);
        CHECK(odds.options(0).percent() == 100);
        CHECK(odds.options(0).reason() == ODDS_REASON_ONLY_CHOICE);
    }

    SECTION("bidding odds give 100% for a sure 6H, intermediate for uncertain 7H, and 0% for impossible miser")
    {
        const auto hand = cards(
            {"ace_of_hearts",
             "king_of_hearts",
             "queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts",
             "9_of_hearts",
             "7_of_spades",
             "8_of_spades",
             "7_of_clubs",
             "7_of_diamonds"});
        auto turn = biddingTurn(hand);
        turn.samples = 0;
        const auto emptyBid = evaluateDecisionOdds(turn);
        CHECK(emptyBid.stage() == GameStage::BIDDING);
        CHECK(emptyBid.options_size() == 0);
        turn.stage = GameStage::WITHOUT_TALON;
        turn.bids[static_cast<std::size_t>(turn.seat)] = PREF_MISER_WT;
        CHECK(evaluateDecisionOdds(turn).options_size() == 0);
        turn.stage = GameStage::BIDDING;
        turn.bids[static_cast<std::size_t>(turn.seat)] = "";
        turn.samples = 16;
        const auto odds = evaluateDecisionOdds(turn);
        REQUIRE(odds.stage() == GameStage::BIDDING);
        REQUIRE(odds.measure() == ODDS_BID_AND_ALL_PASS);
        CHECK(findOption(odds, PREF_NINE_WT) != nullptr);
        const auto* sixS = findOption(odds, PREF_SIX PREF_SPADE);
        const auto* sixH = findOption(odds, PREF_SIX PREF_HEART);
        const auto* eightH = findOption(odds, PREF_EIGHT PREF_HEART);
        const auto* miser = findOption(odds, PREF_MISER);
        REQUIRE(sixS != nullptr);
        REQUIRE(sixH != nullptr);
        REQUIRE(eightH != nullptr);
        REQUIRE(miser != nullptr);
        CHECK(sixH->percent() == 100);
        CHECK(eightH->percent() > 0);
        CHECK(eightH->percent() < 100);
        // A misère is not impossible with these cards: with 7 or 8 of hearts in the talon (about 1 deal in 6) the
        // declarer can part with the high hearts and lose every trick, so a count of 16 deals can show a few of them.
        // What it must be is unlikely, and far from the sure 6 of hearts. (The misère that is impossible is below.)
        CHECK(miser->percent() < 50);
        CHECK(miser->percent() < sixH->percent());
        CHECK(sixS->best());
        CHECK_FALSE(sixH->best());
        CHECK(sixS->reason() == ODDS_REASON_LOWEST_BID);
        checkReasons(odds);
        CHECK(std::ranges::any_of(odds.options(), &DecisionOddsOption::best));

        turn.stage = GameStage::WITHOUT_TALON;
        turn.bids[static_cast<std::size_t>(turn.seat)] = PREF_NINE_WT;
        turn.samples = 1;
        const auto finalOdds = evaluateDecisionOdds(turn);
        checkReasons(finalOdds);
        for (const auto& option : finalOdds.options()) {
            if (option.best()) { CHECK(option.reason() == ODDS_REASON_EXPECTED_SCORE); }
        }
        for (const auto bid : BidOrder) {
            CHECK((findOption(finalOdds, bid) != nullptr) == bidding::mayName(bid, PREF_NINE_WT, true));
        }
        CHECK(findOption(finalOdds, PREF_NINE PREF_SPADE) != nullptr);
        CHECK(findOption(finalOdds, PREF_TEN) != nullptr);
        CHECK(findOption(finalOdds, PREF_NINE_WT) == nullptr);

        turn.bids[static_cast<std::size_t>(turn.seat)] = PREF_MISER_WT;
        const auto forcedMiser = evaluateDecisionOdds(turn);
        REQUIRE(forcedMiser.options_size() == 1);
        CHECK(forcedMiser.options(0).best());
        CHECK(forcedMiser.options(0).reason() == ODDS_REASON_ONLY_CHOICE);

        turn.stage = GameStage::BIDDING;
        turn.bids = {"", PREF_NINE_WT, ""};
        const auto defendNineWt = evaluateDecisionOdds(turn);
        CHECK(findOption(defendNineWt, PREF_PASS) != nullptr);
        checkReasons(defendNineWt);
        if (findOption(defendNineWt, PREF_PASS)->best()) {
            CHECK(findOption(defendNineWt, PREF_PASS)->reason() == ODDS_REASON_AUCTION_PASS);
        }
        turn.bids = {"", PREF_MISER_WT, ""};
        const auto defendMiserWt = evaluateDecisionOdds(turn);
        CHECK(findOption(defendMiserWt, PREF_PASS) != nullptr);
    }

    SECTION("odds give 0% to a forced first-trick win in misère without talon")
    {
        // The declarer leads and every card in their hand beats every outside card of its suit. With no pickup or
        // discard, the first trick is lost in misère regardless of the opponents' hands.
        const auto hand = cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "queen_of_clubs",
             "ace_of_hearts",
             "king_of_hearts",
             "ace_of_diamonds",
             "king_of_diamonds"});
        auto turn = biddingTurn(hand);
        turn.stage = GameStage::WITHOUT_TALON;
        turn.bids[static_cast<std::size_t>(turn.seat)] = PREF_MISER_WT;
        REQUIRE(turn.forehand == turn.seat);
        turn.samples = 16;
        const auto odds = evaluateDecisionOdds(turn);
        REQUIRE(odds.stage() == GameStage::WITHOUT_TALON);
        const auto* miser = findOption(odds, PREF_MISER_WT);
        REQUIRE(miser != nullptr);
        CHECK(miser->percent() == 0);
    }

    SECTION("bidding odds prefer miser over miser without talon while miser is legal")
    {
        const auto hand = cards(
            {"7_of_spades",
             "8_of_spades",
             "9_of_spades",
             "7_of_clubs",
             "8_of_clubs",
             "7_of_diamonds",
             "8_of_diamonds",
             "9_of_diamonds",
             "7_of_hearts",
             "8_of_hearts"});
        auto turn = biddingTurn(hand);
        turn.samples = 16;
        const auto odds = evaluateDecisionOdds(turn);
        const auto* miser = findOption(odds, PREF_MISER);
        const auto* miserWt = findOption(odds, PREF_MISER_WT);
        REQUIRE(miser != nullptr);
        REQUIRE(miserWt != nullptr);
        CHECK(miser->percent() >= miserWt->percent());
        CHECK(miser->best());
        CHECK_FALSE(miserWt->best());

        turn.bids = {"", PREF_NINE PREF_SPADE, ""};
        const auto afterNine = evaluateDecisionOdds(turn);
        CHECK(findOption(afterNine, PREF_MISER) == nullptr);
        const auto* miserWtOnly = findOption(afterNine, PREF_MISER_WT);
        REQUIRE(miserWtOnly != nullptr);
        CHECK(miserWtOnly->best());
    }

    SECTION("bidding odds let forehand match an opponent's bid and evaluate defense when matched")
    {
        const auto heartHand = cards(
            {"ace_of_hearts",
             "king_of_hearts",
             "queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts",
             "9_of_hearts",
             "ace_of_spades",
             "king_of_spades",
             "7_of_clubs",
             "7_of_diamonds"});
        auto fhTurn = biddingTurn(heartHand, {PREF_SIX PREF_SPADE, PREF_SIX PREF_HEART, PREF_PASS});
        fhTurn.samples = 16;
        auto scope = TuningScope{};
        tuning.contestedPass = 0.0;
        const auto fhOdds = evaluateDecisionOdds(fhTurn);
        const auto* matched = findOption(fhOdds, PREF_SIX PREF_HEART);
        REQUIRE(matched != nullptr);
        CHECK(matched->best());

        fhTurn.forehand = 1;
        const auto nonFhOdds = evaluateDecisionOdds(fhTurn);
        CHECK(findOption(nonFhOdds, PREF_SIX PREF_HEART) == nullptr);

        // Forehand at seat 2 matched seat 0's 6♥: seat 0 cannot repeat 6♥ and evaluates defense against seat 2.
        const auto defHand = cards(
            {"ace_of_spades",
             "king_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "ace_of_diamonds",
             "king_of_diamonds",
             "ace_of_hearts",
             "7_of_spades",
             "7_of_clubs",
             "7_of_diamonds"});
        auto defTurn = biddingTurn(defHand, {PREF_SIX PREF_HEART, PREF_PASS, PREF_SIX PREF_HEART});
        defTurn.forehand = 2;
        defTurn.samples = 16;
        const auto defOdds = evaluateDecisionOdds(defTurn);
        CHECK(findOption(defOdds, PREF_SIX PREF_HEART) == nullptr);
        const auto* passOpt = findOption(defOdds, PREF_PASS);
        REQUIRE(passOpt != nullptr);
        CHECK(passOpt->percent() > 0);
    }

    SECTION("miser discard candidates always shed the highest card in each discarded suit")
    {
        const auto hand = cards(
            {"8_of_spades",
             "9_of_spades",
             "10_of_spades",
             "king_of_spades",
             "ace_of_spades",
             "7_of_diamonds",
             "8_of_diamonds",
             "10_of_diamonds",
             "queen_of_diamonds",
             "7_of_clubs",
             "8_of_clubs",
             "10_of_clubs"});
        const auto checkHighestInSuit = [&](const Cards discard) {
            const auto kept = hand & ~discard;
            for (auto m = discard; m != 0; m &= m - 1) {
                const auto c = lowest(m);
                const auto higherKept = kept & suitCards(suitOf(c)) & ~(bit(c) - 1U);
                CHECK(higherKept == 0);
            }
        };
        const auto cands = discardCandidates(hand, NoSuit, true, 10);
        REQUIRE_FALSE(cands.empty());
        for (const auto discard : cands) { checkHighestInSuit(discard); }

        for (int seed = 1; seed <= 6; ++seed) {
            auto state = DealState{};
            state.stage = GameStage::TALON_PICKING;
            state.ids = {"p0", "p1", "p2"};
            state.toMove = 0;
            state.controller = 0;
            state.forehand = seed % 3;
            state.bids = {PREF_MISER, PREF_PASS, PREF_PASS};
            state.isTalonShown = true;
            state.hands[0] = hand;
            auto turn = makeTurn(state, static_cast<std::uint64_t>(seed));
            turn.samples = 6;
            const auto odds = evaluateDecisionOdds(turn);
            REQUIRE(odds.recommended_discard_size() == 2);
            const auto* contract = findOption(odds, odds.recommended_discard_contract());
            REQUIRE(contract != nullptr);
            CHECK(contract->best());
            checkHighestInSuit(toCards(odds.recommended_discard()));
        }
    }

    SECTION("talon picking odds support pre-discard and fixed-discard evaluation")
    {
        auto state = DealState{};
        state.stage = GameStage::TALON_PICKING;
        state.ids = {"p0", "p1", "p2"};
        state.toMove = 0;
        state.controller = 0;
        state.forehand = 0;
        state.bids = {PREF_SIX PREF_HEART, PREF_PASS, PREF_PASS};
        state.isTalonShown = true;
        state.talon = cards({"7_of_clubs", "8_of_clubs"});
        state.hands[0] = cards(
            {"ace_of_hearts",
             "king_of_hearts",
             "queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts",
             "9_of_hearts",
             "8_of_hearts",
             "7_of_hearts",
             "ace_of_spades",
             "ace_of_diamonds",
             "7_of_clubs",
             "8_of_clubs"});
        state.hands[1] = cards(
            {"8_of_diamonds",
             "7_of_diamonds",
             "king_of_spades",
             "queen_of_spades",
             "jack_of_spades",
             "10_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "queen_of_clubs",
             "king_of_diamonds"});
        state.hands[2] = ~state.hands[0] & ~state.hands[1];

        auto turn = makeTurn(state, 17);
        turn.samples = 12;
        const auto preOdds = evaluateDecisionOdds(turn);
        checkReasons(preOdds);
        for (const auto& option : preOdds.options()) {
            if (option.best()) {
                CHECK(
                    option.reason()
                    == (option.key() == PREF_PASS ? ODDS_REASON_DOWN_THREE : ODDS_REASON_DISCARD_SCORE));
            }
        }
        REQUIRE(preOdds.stage() == GameStage::TALON_PICKING);
        REQUIRE(preOdds.measure() == ODDS_MAKE_CONTRACT);
        CHECK(preOdds.recommended_discard_size() == 2);
        const auto* discardContract = findOption(preOdds, preOdds.recommended_discard_contract());
        REQUIRE(discardContract != nullptr);
        CHECK(discardContract->best());
        const auto pairedOdds = evaluateDecisionOdds(turn, toCards(preOdds.recommended_discard()));
        const auto* pairedContract = findOption(pairedOdds, preOdds.recommended_discard_contract());
        REQUIRE(pairedContract != nullptr);
        CHECK(pairedContract->percent() == discardContract->percent());
        const auto* sixH = findOption(preOdds, PREF_SIX PREF_HEART);
        REQUIRE(sixH != nullptr);
        CHECK(sixH->percent() == 100);

        const auto fixed = cards({"7_of_clubs", "8_of_clubs"});
        turn.samples = 0;
        const auto emptyPre = evaluateDecisionOdds(turn);
        const auto emptyPost = evaluateDecisionOdds(turn, fixed);
        CHECK(emptyPre.stage() == GameStage::TALON_PICKING);
        CHECK(emptyPre.player_id() == "p0");
        CHECK(emptyPre.options_size() == 0);
        CHECK(emptyPre.recommended_discard_size() == 0);
        CHECK(emptyPre.recommended_discard_contract().empty());
        CHECK(emptyPost.options_size() == 0);
        CHECK(emptyPost.discard_cards_size() == 2);
        turn.samples = 12;
        const auto postOdds = evaluateDecisionOdds(turn, fixed);
        CHECK(postOdds.recommended_discard_contract().empty());
        for (const auto& option : postOdds.options()) {
            if (option.best()) { CHECK(option.reason() == ODDS_REASON_EXPECTED_SCORE); }
        }
        REQUIRE(postOdds.discard_cards_size() == 2);
        const auto* postSixH = findOption(postOdds, PREF_SIX PREF_HEART);
        REQUIRE(postSixH != nullptr);
        CHECK(postSixH->percent() == 100);
        const auto* postTenH = findOption(postOdds, PREF_TEN PREF_HEART);
        REQUIRE(postTenH != nullptr);
        CHECK(postTenH->percent() == 100);
        const auto costly = cards({"ace_of_hearts", "king_of_hearts"});
        const auto costlyOdds = evaluateDecisionOdds(turn, costly);
        REQUIRE(costlyOdds.discard_cards_size() == 2);
        CHECK(toCards(costlyOdds.discard_cards()) == costly);
        const auto* costlyTenH = findOption(costlyOdds, PREF_TEN PREF_HEART);
        REQUIRE(costlyTenH != nullptr);
        CHECK(costlyTenH->percent() == 0);

        // Hidden-card invariance: swap opponent hands and verify identical odds
        std::swap(state.hands[1], state.hands[2]);
        auto swappedTurn = makeTurn(state, 17);
        swappedTurn.samples = 12;
        const auto swappedOdds = evaluateDecisionOdds(swappedTurn, fixed);
        REQUIRE(swappedOdds.options_size() == postOdds.options_size());
        for (int i = 0; i < postOdds.options_size(); ++i) {
            CHECK(swappedOdds.options(i).key() == postOdds.options(i).key());
            CHECK(swappedOdds.options(i).percent() == postOdds.options(i).percent());
            CHECK(swappedOdds.options(i).best() == postOdds.options(i).best());
        }
    }

    SECTION("down three is recommended when ten no trumps cannot be made")
    {
        auto state = DealState{};
        state.stage = GameStage::TALON_PICKING;
        state.ids = {"p0", "p1", "p2"};
        state.toMove = 0;
        state.controller = 0;
        state.forehand = 0;
        state.bids = {PREF_TEN, PREF_PASS, PREF_PASS};
        state.isTalonShown = true;
        state.hands[0] = cards(
            {"7_of_spades",
             "8_of_spades",
             "9_of_spades",
             "7_of_clubs",
             "8_of_clubs",
             "9_of_clubs",
             "7_of_diamonds",
             "8_of_diamonds",
             "9_of_diamonds",
             "7_of_hearts",
             "8_of_hearts",
             "9_of_hearts"});
        auto turn = makeTurn(state, 17);
        turn.samples = 2;
        const auto odds = evaluateDecisionOdds(turn);
        checkReasons(odds);
        const auto* pass = findOption(odds, PREF_PASS);
        REQUIRE(pass != nullptr);
        CHECK(pass->best());
        CHECK(pass->reason() == ODDS_REASON_DOWN_THREE);
        CHECK(odds.recommended_discard_size() == 0);
        CHECK(odds.recommended_discard_contract().empty());
    }

    SECTION("whisting, how-to-play, and card play odds never peek at hidden hands")
    {
        auto state = playingState();
        state.toMove = 1;
        state.controller = 1;
        auto playTurn1 = makeTurn(state, 23);
        playTurn1.samples = 0;
        const auto emptyPlay = evaluateDecisionOdds(playTurn1);
        CHECK(emptyPlay.player_id() == "b");
        CHECK(emptyPlay.options_size() == 0);
        playTurn1.samples = 10;
        const auto playOdds1 = evaluateDecisionOdds(playTurn1);
        checkReasons(playOdds1);
        REQUIRE(playOdds1.stage() == GameStage::PLAYING);
        REQUIRE(playOdds1.options_size() > 0);
        CHECK(playOdds1.player_id() == "b");

        // Swap hidden hands (p0 and p2) and closed talon: p1's odds must be bit-for-bit identical
        std::swap(state.hands[0], state.hands[2]);
        auto playTurn2 = makeTurn(state, 23);
        playTurn2.samples = 10;
        const auto playOdds2 = evaluateDecisionOdds(playTurn2);
        REQUIRE(playOdds2.options_size() == playOdds1.options_size());
        for (int i = 0; i < playOdds1.options_size(); ++i) {
            CHECK(playOdds2.options(i).key() == playOdds1.options(i).key());
            CHECK(playOdds2.options(i).percent() == playOdds1.options(i).percent());
            CHECK(playOdds2.options(i).best() == playOdds1.options(i).best());
        }

        // Open whist: controller (p1) plays passive partner's (p2) hand; player_id must match toMove (p2)
        state.howToPlay = {"", PREF_OPENLY, ""};
        state.whisting = {"", PREF_WHIST, PREF_PASS};
        state.toMove = 2;
        state.controller = 1;
        auto openTurn = makeTurn(state, 29);
        openTurn.samples = 6;
        const auto openOdds = evaluateDecisionOdds(openTurn);
        CHECK(openOdds.player_id() == "c");
        CHECK(openOdds.measure() == ODDS_MEET_WHIST_OBLIGATION);
        CHECK(openOdds.options_size() == count(openTurn.legal));
    }

    SECTION("whisting and how-to-play options cover half-whist, catch/trust, and open/closed")
    {
        auto state = DealState{};
        state.stage = GameStage::WHISTING;
        state.ids = {"p0", "p1", "p2"};
        state.forehand = 0;
        state.toMove = 2;
        state.controller = 2;
        state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, ""};
        state.whisting = {"", PREF_PASS, ""};
        state.canHalfWhist = true;
        state.isTalonShown = true;
        state.talon = cards({"7_of_clubs", "8_of_clubs"});
        state.hands[2] = cards(
            {"ace_of_hearts",
             "king_of_hearts",
             "7_of_hearts",
             "8_of_hearts",
             "9_of_hearts",
             "ace_of_diamonds",
             "7_of_diamonds",
             "8_of_diamonds",
             "9_of_diamonds",
             "10_of_diamonds"});
        state.hands[0] = cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "jack_of_spades",
             "10_of_spades",
             "9_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "queen_of_clubs",
             "jack_of_clubs"});
        state.hands[1] = ~state.hands[0] & ~state.hands[2] & ~state.talon;

        auto halfTurn = makeTurn(state, 31);
        halfTurn.samples = 12;
        const auto halfOdds = evaluateDecisionOdds(halfTurn);
        checkReasons(halfOdds);
        for (const auto& option : halfOdds.options()) {
            if (option.best()) { CHECK(option.reason() == ODDS_REASON_EXPECTED_SCORE); }
        }
        CHECK(halfOdds.measure() == ODDS_WHIST_AND_HALF_WHIST);
        CHECK(findOption(halfOdds, PREF_WHIST) != nullptr);
        CHECK(findOption(halfOdds, PREF_HALF_WHIST) != nullptr);

        state.stage = GameStage::HOW_TO_PLAY;
        state.toMove = 1;
        state.controller = 1;
        state.whisting = {"", PREF_WHIST, PREF_PASS};
        auto htpTurn = makeTurn(state, 37);
        htpTurn.samples = 8;
        const auto htpOdds = evaluateDecisionOdds(htpTurn);
        checkReasons(htpOdds);
        CHECK(htpOdds.measure() == ODDS_MEET_WHIST_OBLIGATION);
        CHECK(findOption(htpOdds, PREF_OPENLY) != nullptr);
        CHECK(findOption(htpOdds, "Closed") != nullptr);
        const auto forecast = forecastOpenWhist(
            htpTurn.hand,
            htpTurn.seat,
            htpTurn.declarer,
            htpTurn.forehand,
            htpTurn.contract,
            htpTurn.talon,
            Whist::Pass,
            bot::detail::makeBudget(htpTurn, std::chrono::milliseconds{500}),
            htpTurn.seed);
        REQUIRE(forecast.samples == 8);
        CHECK(findOption(htpOdds, PREF_OPENLY)->best() == forecast.chooseOpen());
        CHECK(
            (forecast.chooseOpen() ? findOption(htpOdds, PREF_OPENLY) : findOption(htpOdds, "Closed"))->reason()
            == (forecast.chooseOpen() ? ODDS_REASON_OPEN_ADVANTAGE : ODDS_REASON_CLOSED_DEFAULT));
        CHECK(
            findOption(htpOdds, PREF_OPENLY)->percent()
            == bot::detail::roundPercent(forecast.openOk, forecast.samples));
        CHECK(
            findOption(htpOdds, "Closed")->percent() == bot::detail::roundPercent(forecast.closedOk, forecast.samples));

        htpTurn.samples = 0;
        CHECK(evaluateDecisionOdds(htpTurn).options_size() == 0);
        halfTurn.samples = 0;
        CHECK(evaluateDecisionOdds(halfTurn).options_size() == 0);
        auto cancelled = std::atomic<std::uint64_t>{1};
        htpTurn.samples = 8;
        htpTurn.serial = &cancelled;
        htpTurn.expected = 0;
        CHECK(evaluateDecisionOdds(htpTurn).options_size() == 0);
    }
}

namespace {

[[nodiscard]] auto hearts() -> Cards
{
    return cards(
        {"ace_of_hearts",
         "king_of_hearts",
         "queen_of_hearts",
         "jack_of_hearts",
         "10_of_hearts",
         "9_of_hearts",
         "ace_of_spades",
         "ace_of_diamonds",
         "8_of_diamonds",
         "7_of_diamonds"});
}

} // namespace

TEST_CASE("a pass over another's bid scores the opponent's own legal final declaration", "[bot][odds]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.uniformLayouts = 1.0;
    tuning.anyStrainClaims = 1.0;
    auto restore = TuningScope{};
    tuning.contestedPass = 1.0;
    const auto findPass = [](const DecisionOdds& odds) -> const DecisionOddsOption* {
        for (const auto& option : odds.options()) {
            if (option.key() == PREF_PASS) { return &option; }
        }
        return nullptr;
    };
    const auto bidsOf = [](const std::string& a, const std::string& b, const std::string& c) {
        return std::array<std::string, Seats>{a, b, c};
    };

    SECTION("the winner of the auction and what they may name")
    {
        const auto seven = bot::contestedPass(bidsOf("", PREF_SEVEN PREF_HEART, ""), 0, 0);
        REQUIRE(seven);
        CHECK(seven->bidder == 1);
        CHECK_FALSE(seven->withoutTalon);
        CHECK(seven->finals.front() == Contract{.level = 7, .trump = suitIndex(PREF_HEARTS)});
        CHECK(std::ranges::count(seven->finals, Contract{.level = 7, .trump = NoSuit}) == 1);
        CHECK(std::ranges::count(seven->finals, Contract{.level = 10, .trump = NoSuit}) == 1);
        CHECK(std::ranges::none_of(seven->finals, [](const Contract c) { return c.level < 7 or c.level == Miser; }));
        // every one of them is a bid the bidder may make; none is skipped
        auto legal = 0;
        for (const auto bid : bidding::Order) { legal += bidding::mayName(bid, PREF_SEVEN PREF_HEART, true) ? 1 : 0; }
        CHECK(static_cast<int>(seven->finals.size()) == legal);

        // not the suit of the bid alone: a bid of six spades may be declared at any suit and level above it
        const auto six = bot::contestedPass(bidsOf(PREF_SIX PREF_SPADE, "", PREF_PASS), 1, 0);
        REQUIRE(six);
        CHECK(six->bidder == 0);
        CHECK(std::ranges::count(six->finals, Contract{.level = 6, .trump = suitIndex(PREF_HEARTS)}) == 1);
        CHECK(six->finals.size() == 25);

        for (const auto bid :
             {std::string_view{PREF_NINE_WT}, std::string_view{PREF_MISER_WT}, std::string_view{PREF_MISER}}) {
            const auto pass = bot::contestedPass(bidsOf("", std::string{bid}, ""), 0, 0);
            REQUIRE(pass);
            CHECK(pass->withoutTalon == (bid != PREF_MISER));
            if (bid == PREF_NINE_WT) {
                // nine or ten, in any trump, but never another special bid
                CHECK(pass->finals.size() == 10);
                CHECK(
                    std::ranges::all_of(pass->finals, [](const Contract c) { return c.level == 9 or c.level == 10; }));
            } else {
                CHECK(pass->finals == std::vector{Contract{.level = Miser, .trump = NoSuit}});
            }
        }
    }

    SECTION("the highest bid wins, a tie to the forehand, and our own bid may stand")
    {
        const auto sixHeart = std::string{PREF_SIX PREF_HEART};
        const auto sevenSpade = std::string{PREF_SEVEN PREF_SPADE};
        CHECK(bot::contestedPass(bidsOf("", sixHeart, sevenSpade), 0, 0)->bidder == 2);
        CHECK(bot::contestedPass(bidsOf(sevenSpade, sixHeart, ""), 2, 0)->bidder == 0);
        // forehand matched the other's bid: they hold the auction
        CHECK(bot::contestedPass(bidsOf(sixHeart, "", sixHeart), 1, 2)->bidder == 2);
        CHECK(bot::contestedPass(bidsOf(sixHeart, "", sixHeart), 1, 0)->bidder == 0);
        // nobody has bid, or only passed
        CHECK_FALSE(bot::contestedPass(bidsOf("", "", ""), 0, 0));
        CHECK_FALSE(bot::contestedPass(bidsOf("", PREF_PASS, PREF_PASS), 0, 0));
        // our own bid is the highest: passing hands the deal to nobody else
        CHECK_FALSE(bot::contestedPass(bidsOf(sevenSpade, sixHeart, ""), 0, 0));
        CHECK_FALSE(bot::contestedPass(bidsOf(sixHeart, sixHeart, ""), 0, 0));
        CHECK(bot::contestedPass(bidsOf(sixHeart, sixHeart, ""), 0, 1)->bidder == 1);
    }

    SECTION("the declaration comes from their own cards and the auction, and is legal")
    {
        const auto ten = hearts();
        const auto talon = cards({"7_of_clubs", "8_of_clubs"});
        for (const auto bid :
             {std::string_view{PREF_SIX PREF_SPADE},
              std::string_view{PREF_SEVEN PREF_CLUB},
              std::string_view{PREF_EIGHT},
              std::string_view{PREF_NINE_WT}}) {
            const auto pass = bot::contestedPass(bidsOf("", std::string{bid}, ""), 0, 0);
            REQUIRE(pass);
            const auto declared = bot::modelDeclaration(*pass, ten, talon);
            CHECK(std::ranges::count(pass->finals, declared.contract) == 1);
            CHECK(count(declared.hand) == bot::Tricks);
            CHECK((declared.hand & ~(ten | talon)) == 0);
            // the long hearts: the suit that a bid of six spades or seven clubs doesn't name; eight without a trump
            // can only be named in no trump, at its level, and a nine without the talon in hearts
            if (bid != PREF_EIGHT) { CHECK(declared.contract.trump == suitIndex(PREF_HEARTS)); }
            if (bid == PREF_EIGHT) { CHECK(declared.contract.level >= 8); }
        }
        const auto six = bot::contestedPass(bidsOf("", PREF_SIX PREF_SPADE, ""), 0, 0);
        const auto nine = bot::contestedPass(bidsOf("", PREF_NINE_WT, ""), 0, 0);
        REQUIRE(six);
        REQUIRE(nine);
        // without the talon the ten cards are played as they are
        CHECK(bot::modelDeclaration(*nine, ten, talon).hand == ten);
        CHECK(bot::modelDeclaration(*nine, ten, talon).contract.level == 9);
        // it doesn't depend on anything but the cards it is given
        CHECK(bot::modelDeclaration(*six, ten, talon).contract == bot::modelDeclaration(*six, ten, talon).contract);
        const auto misere = bot::contestedPass(bidsOf("", PREF_MISER, ""), 0, 0);
        REQUIRE(misere);
        const auto declared = bot::modelDeclaration(*misere, ten, talon);
        CHECK(declared.contract == Contract{.level = Miser, .trump = NoSuit});
        CHECK(count(declared.hand) == bot::Tricks);
        CHECK((declared.hand & ~(ten | talon)) == 0);
    }

    SECTION("the bot and the odds score the same pass, on the same deals")
    {
        using namespace std::chrono_literals;
        for (const auto& bids :
             {bidsOf("", PREF_SEVEN PREF_HEART, PREF_PASS),
              bidsOf("", PREF_SIX PREF_SPADE, ""),
              bidsOf("", PREF_NINE_WT, PREF_PASS),
              bidsOf("", PREF_MISER_WT, ""),
              bidsOf("", PREF_MISER, PREF_PASS)}) {
            auto turn = biddingTurn(hearts(), bids);
            turn.samples = 16;
            const auto pass = bot::contestedPass(turn.bids, turn.seat, turn.forehand);
            REQUIRE(pass);
            const auto budget = bot::detail::makeBudget(turn, 1000ms);
            const auto claims = bot::bidClaims(turn.bids, turn.seat);
            const auto alone
                = bot::forecastContestedPass(*pass, turn.hand, turn.seat, turn.forehand, claims, budget, turn.seed);
            // a misère is bid by hands with few winners: the others' deals aren't scored
            CHECK(alone.samples <= 16);
            CHECK((alone.samples == 16) == (pass->finals.front().level != Miser));

            // the pass scored along with the bids is scored on the same deals, and no all-pass deal is solved
            auto paired = bot::PassStats{};
            const auto forecast = bot::forecastBidding(
                turn.hand, turn.seat, turn.forehand, 1, claims, budget, turn.seed, false, [&](const Layout& layout) {
                    if (const auto value
                        = bot::contestedPassValue(*pass, layout, turn.seat, turn.forehand, bot::thisThreadSolver())) {
                        paired.add(*value);
                    }
                });
            CHECK(forecast.samples == 16);
            CHECK(forecast.allPass == 0.0);
            CHECK(paired.samples == alone.samples);
            CHECK(paired.ok == alone.ok);
            CHECK(paired.sum == alone.sum);

            // the odds count the deals that don't lose, as the same pass
            const auto odds = evaluateDecisionOdds(turn);
            const auto* option = findPass(odds);
            REQUIRE(option != nullptr);
            CHECK(option->percent() == bot::detail::roundPercent(alone.ok, alone.samples));
        }
    }

    SECTION("a misère bid is scored only on the hands that bid one, and a pass on too few deals isn't trusted")
    {
        const auto misere = bot::contestedPass(bidsOf("", PREF_MISER_WT, ""), 0, 0);
        REQUIRE(misere);
        CHECK(
            bot::bidsLikeThis(
                *misere,
                cards(
                    {"7_of_spades",
                     "8_of_spades",
                     "7_of_clubs",
                     "9_of_clubs",
                     "7_of_hearts",
                     "8_of_hearts",
                     "9_of_hearts",
                     "7_of_diamonds",
                     "8_of_diamonds",
                     "10_of_diamonds"})));
        CHECK_FALSE(bot::bidsLikeThis(*misere, hearts()));
        const auto plain = bot::contestedPass(bidsOf("", PREF_SIX PREF_SPADE, ""), 0, 0);
        REQUIRE(plain);
        CHECK(bot::bidsLikeThis(*plain, hearts()));

        auto stats = bot::PassStats{};
        for (auto i = 1; i < bot::MinPassSamples; ++i) {
            stats.add(100.0);
            CHECK(stats.mean() == 0.0);
        }
        stats.add(100.0);
        CHECK(stats.mean() == 100.0);
        CHECK(stats.ok == bot::MinPassSamples);
    }

    SECTION("the bot passes when the odds rank the pass first, and bids when they don't")
    {
        for (const auto& hand :
             {hearts(),
              cards(
                  {"7_of_spades",
                   "9_of_spades",
                   "8_of_clubs",
                   "10_of_clubs",
                   "queen_of_clubs",
                   "8_of_hearts",
                   "jack_of_hearts",
                   "9_of_diamonds",
                   "jack_of_diamonds",
                   "king_of_diamonds"})}) {
            auto turn = biddingTurn(hand, {"", PREF_SIX PREF_SPADE, ""});
            turn.samples = 16;
            const auto odds = evaluateDecisionOdds(turn);
            const auto* option = findPass(odds);
            REQUIRE(option != nullptr);
            const auto bid = as<Bidding>(decideTurn(turn)).bid();
            CHECK((bid == PREF_PASS) == option->best());
        }
    }

    SECTION("a hand that beats the bid defends it, and the weight of the pass tunes that")
    {
        const auto strong = cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "jack_of_spades",
             "10_of_spades",
             "9_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "ace_of_hearts",
             "ace_of_diamonds"});
        auto turn = biddingTurn(strong, {"", PREF_SEVEN PREF_HEART, ""});
        turn.forehand = 1;
        turn.samples = 40;
        const auto defended = evaluateDecisionOdds(turn);
        const auto* pass = findPass(defended);
        REQUIRE(pass != nullptr);
        CHECK(pass->best());
        CHECK(pass->reason() == ODDS_REASON_AUCTION_PASS);
        CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_PASS);
        {
            // a pass worth nothing, as before it was scored: the strong hand raises
            auto scope = TuningScope{};
            tuning.contestedPass = 0.0;
            const auto raised = evaluateDecisionOdds(turn);
            REQUIRE(findPass(raised) != nullptr);
            CHECK_FALSE(findPass(raised)->best());
            CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_SEVEN);
        }
    }

    SECTION("with no time or no deal, a pass is worth what it was before, and the bot still answers")
    {
        auto turn = biddingTurn(hearts(), {"", PREF_SEVEN PREF_HEART, ""});
        const auto pass = bot::contestedPass(turn.bids, turn.seat, turn.forehand);
        REQUIRE(pass);
        const auto none = bot::forecastContestedPass(
            *pass, turn.hand, turn.seat, turn.forehand, {}, {.maxSamples = 0, .minSamples = 0}, turn.seed);
        CHECK(none.samples == 0);
        CHECK(none.mean() == 0.0);
        // late, the least samples are still scored
        const auto late = bot::forecastContestedPass(
            *pass,
            turn.hand,
            turn.seat,
            turn.forehand,
            {},
            {.deadline = std::chrono::steady_clock::now() - std::chrono::seconds{1},
             .maxSamples = 400,
             .minSamples = 3},
            turn.seed);
        CHECK(late.samples == 0);
        CHECK(std::isfinite(late.mean()));
        // a decision no longer wanted stops at once, and falls back to a pass
        auto cancelled = std::atomic<std::uint64_t>{1};
        turn.samples = 16;
        turn.serial = &cancelled;
        turn.expected = 0;
        CHECK(as<Bidding>(decideTurn(turn)).bid() == PREF_PASS);
        CHECK(evaluateDecisionOdds(turn).options_size() == 0);
        // a deadline long past: at least the least samples, a legal answer
        turn.samples.reset();
        turn.serial = nullptr;
        turn.asked = std::chrono::steady_clock::now() - std::chrono::seconds{10};
        const auto bid = as<Bidding>(decideTurn(turn)).bid();
        CHECK((bid == PREF_PASS or bidding::mayName(bid, "", false)));
    }
}

TEST_CASE("a bid is valued as the best action after the talon, averaged over the talons", "[bot][talon]")
{
    const auto minusInfinity = -std::numeric_limits<double>::infinity();
    const auto strong = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "ace_of_diamonds"});
    const auto ladder = plainContractsFrom(bidRank(PREF_SIX PREF_SPADE));
    REQUIRE(std::size(ladder) == 25U); // five levels in five strains
    const auto makeProblem = [&](std::vector<std::size_t> steps) {
        return TalonProblem{.seat = 0, .forehand = 0, .ladder = ladder, .steps = std::move(steps), .claims = {}};
    };

    SECTION("the best action is a declaration of a contract from the bid won, or going down three; a tie declares")
    {
        const auto declared = std::vector<double>{5.0, 8.0, minusInfinity, 7.0};
        auto action = bestAction(declared, 0, -12.0);
        CHECK(action.contract == 1U);
        CHECK(action.declared == 8.0);
        CHECK(action.value == 8.0);
        CHECK_FALSE(action.threeDown);
        // the contracts below the bid won aren't allowed
        action = bestAction(declared, 2, -12.0);
        CHECK(action.contract == 3U);
        CHECK(action.value == 7.0);
        // going down three only when it is worth more: a tie is declared, as the declarer does
        CHECK_FALSE(bestAction(declared, 0, 8.0).threeDown);
        action = bestAction(declared, 0, 8.5);
        CHECK(action.threeDown);
        CHECK(action.value == 8.5);
        CHECK(action.declared == 8.0); // the best declaration is kept apart
        // nothing valued: only going down three is left
        action = bestAction({minusInfinity, minusInfinity}, 0, -12.0);
        CHECK(action.threeDown);
        CHECK(action.value == -12.0);
        CHECK(action.declared == minusInfinity);
    }

    SECTION("the best action is taken inside the average over the talons, outside the hidden deals' average")
    {
        const auto group = [](const double a, const double b, const double down) {
            auto result = TalonGroup{};
            result.deals = 8;
            result.contracts = {
                TalonChoice{.value = a, .discard = 0, .makes = 0}, TalonChoice{.value = b, .discard = 0, .makes = 0}};
            result.actions = {bestAction({a, b}, 0, down)};
            return result;
        };
        // a contract is right for one talon, the other for another: either alone is worth nothing on average, and the
        // declarer who chooses after the talon gets 10 from both
        auto estimate = TalonEstimate{};
        estimate.add(group(10.0, -10.0, -40.0));
        estimate.add(group(-10.0, 10.0, -40.0));
        estimate.finish();
        REQUIRE(estimate.groups == 2);
        REQUIRE(std::size(estimate.steps) == 1U);
        CHECK(estimate.steps[0] == Catch::Approx(10.0));
        CHECK(estimate.contracts[0] == Catch::Approx(0.0));
        CHECK(estimate.contracts[1] == Catch::Approx(0.0));
        CHECK(estimate.steps[0] > *std::ranges::max_element(estimate.contracts));
    }

    SECTION("going down three is chosen in the talons that go wrong, which makes a marginal bid worth more")
    {
        const auto six = Contract{.level = 6, .trump = suitIndex(PREF_SPADES)};
        CHECK(threeDownValue(six, 0) == Catch::Approx(-40.0)); // three tricks of two points, to the dump
        CHECK(threeDownValue({.level = 8, .trump = NoSuit}, 1) == Catch::Approx(-120.0));
        CHECK(threeDownValue({.level = Miser, .trump = NoSuit}, 0) == minusInfinity);
        const auto group = [&](const double contract) {
            auto result = TalonGroup{};
            result.deals = 8;
            result.contracts = {TalonChoice{.value = contract, .discard = 0, .makes = 0}};
            result.actions = {bestAction({contract}, 0, threeDownValue(six, 0))};
            return result;
        };
        const auto bad = group(-90.0);
        const auto good = group(6.0);
        CHECK(bad.actions[0].threeDown);
        CHECK(bad.actions[0].value == Catch::Approx(-40.0));
        CHECK_FALSE(good.actions[0].threeDown);
        auto estimate = TalonEstimate{};
        estimate.add(bad);
        estimate.add(good);
        estimate.finish();
        CHECK(estimate.steps[0] == Catch::Approx(-17.0)); // (-40 + 6) / 2
        CHECK(estimate.contracts[0] == Catch::Approx(-42.0)); // (-90 + 6) / 2: the contract alone
        CHECK(estimate.steps[0] > estimate.contracts[0]);
        CHECK(estimate.steps[0] > threeDownValue(six, 0)); // and more than going down three in every talon
    }

    SECTION("the shortlist keeps the best candidate of every step first, then the next best of each in turn")
    {
        // two steps, four candidates: candidate 1 is the best of the first step, candidate 0 of the second
        const auto scores = std::vector<std::vector<double>>{{1.0, 5.0, 3.0, 4.0}, {9.0, 0.0, minusInfinity, 2.0}};
        CHECK(shortlist(scores, 2, 4) == std::vector<std::size_t>{1, 0});
        CHECK(shortlist(scores, 3, 4) == std::vector<std::size_t>{1, 0, 3});
        CHECK(shortlist(scores, 4, 4) == std::vector<std::size_t>{1, 0, 3, 2}); // candidate 2 has a step to go to
        CHECK(shortlist(scores, 1, 4) == std::vector<std::size_t>{1, 0}); // the best of every step stays
        CHECK(shortlist(scores, 4, 1) == std::vector<std::size_t>{1}); // up to the hard cap
        CHECK(shortlist(std::vector<std::vector<double>>{}, 4, 4).empty());
        // a tie goes to the earlier candidate, and a candidate with no contract at a step is never a finalist for it
        const auto tied = std::vector<std::vector<double>>{{2.0, 2.0, minusInfinity}};
        CHECK(shortlist(tied, 3, 4) == std::vector<std::size_t>{0, 1});
    }

    SECTION("the limits are clamped to the hard caps")
    {
        auto wanted = TalonLimits{};
        wanted.outer = 1000;
        wanted.screen = 1000;
        wanted.inner = 1000;
        wanted.finalists = 1000;
        wanted.discards = 1000;
        wanted.minGroups = 5000;
        wanted.minInner = 5000;
        wanted.solves = 1000000;
        const auto limits = clampedLimits(wanted);
        CHECK(limits.outer == MaxTalonGroups);
        CHECK(limits.screen == MaxTalonScreen);
        CHECK(limits.inner == MaxTalonInner);
        CHECK(limits.finalists == MaxTalonFinalists);
        CHECK(limits.discards == MaxTalonDiscards);
        CHECK(limits.minGroups == MaxTalonGroups);
        CHECK(limits.minInner == MaxTalonInner);
        CHECK(limits.solves == MaxTalonSolves);
        wanted
            = {.outer = -1,
               .screen = -1,
               .inner = -1,
               .finalists = -1,
               .discards = -1,
               .minGroups = -1,
               .minInner = -1,
               .solves = -1};
        const auto least = clampedLimits(wanted);
        CHECK(least.outer == 1);
        CHECK(least.screen == 1);
        CHECK(least.inner == 1);
        CHECK(least.finalists == 1);
        CHECK(least.discards == 1);
        CHECK(least.solves == 1);
        // the trials ask for numbers of the tuning, which are clamped too
        const auto scope = TuningScope{};
        tuning.talonOuter = 1e9;
        tuning.talonInner = -5;
        CHECK(auctionLimits({}).outer == MaxTalonGroups);
        CHECK(auctionLimits({}).inner == 1);
        CHECK(auctionLimits(3).outer == 3); // a test's samples bound the talons, and all must be done
        CHECK(auctionLimits(3).minGroups == 3);
        CHECK(declarationLimits({}).inner <= MaxTalonInner);
        CHECK(declarationLimits(8).inner == 8);
    }

    SECTION("the steps of an auction are nested, and none trails a contract valued alone")
    {
        // seven steps from six spades to ten no trump, every one on the same four talons and the same hidden deals
        const auto problem = makeProblem({0uz, 4uz, 8uz, 12uz, 16uz, 20uz, 24uz});
        auto limits = TalonLimits{};
        limits.outer = 4;
        const auto estimate = estimateAuction(strong, problem, limits, Budget{}, 7);
        REQUIRE(estimate);
        CHECK(estimate->groups == 4);
        CHECK(estimate->solves <= limits.solves);
        REQUIRE(std::size(estimate->steps) == std::size(problem.steps));
        REQUIRE(std::size(estimate->contracts) == std::size(ladder));
        for (auto j = 1uz; j < std::size(estimate->steps); ++j) {
            // a bid allows the contracts of the next one and more, and its three down is no worse
            CHECK(estimate->steps[j] <= estimate->steps[j - 1] + 1e-9);
        }
        for (auto j = 0uz; j < std::size(estimate->steps); ++j) {
            for (auto i = problem.steps[j]; i < std::size(ladder); ++i) {
                CHECK(estimate->steps[j] >= estimate->contracts[i] - 1e-9); // the maximum inside, not outside
            }
            CHECK(estimate->steps[j] >= threeDownValue(ladder[problem.steps[j]], 0) - 1e-9);
        }
        // six spades with these cards is a sure thing
        CHECK(estimate->steps[0] > 0.0);
        // the same inputs give the same numbers
        const auto again = estimateAuction(strong, problem, limits, Budget{}, 7);
        REQUIRE(again);
        CHECK(again->steps == estimate->steps);
    }

    SECTION("the work is capped, and a group that isn't whole is dropped, never mixed in")
    {
        // five candidates (one discard of each strain), two finalists on two deals: a group takes 5 + 2 * 2 = 9
        // searches
        auto limits = TalonLimits{};
        limits.outer = 3;
        limits.screen = 1;
        limits.inner = 2;
        limits.finalists = 2;
        limits.discards = 1;
        limits.minGroups = 1;
        limits.minInner = 2;
        limits.solves = 100;
        const auto problem = makeProblem({0uz});
        const auto whole = estimateAuction(strong, problem, limits, Budget{}, 5);
        REQUIRE(whole);
        CHECK(whole->groups == 3);
        CHECK(whole->solves == 27);
        auto one = limits;
        one.outer = 1;
        const auto first = estimateAuction(strong, problem, one, Budget{}, 5);
        REQUIRE(first);
        CHECK(first->groups == 1);
        CHECK(first->solves == 9);
        // room for two groups: the third doesn't start (5 more searches would pass the cap of 20)
        limits.solves = 20;
        const auto two = estimateAuction(strong, problem, limits, Budget{}, 5);
        REQUIRE(two);
        CHECK(two->groups == 2);
        CHECK(two->solves == 18);
        // room for the second group's screening and one of its two deals: the second group is dropped as a whole, and
        // what is left is the first group alone, as if it had been asked for
        limits.solves = 16;
        const auto partial = estimateAuction(strong, problem, limits, Budget{}, 5);
        REQUIRE(partial);
        CHECK(partial->groups == 1);
        CHECK(partial->solves == 16);
        CHECK(partial->steps == first->steps);
        CHECK(partial->contracts == first->contracts);
        // with fewer groups than the minimum, there is no estimate at all
        limits.minGroups = 2;
        CHECK_FALSE(estimateAuction(strong, problem, limits, Budget{}, 5));
    }

    SECTION("cancelled work gives nothing")
    {
        auto serial = std::atomic<std::uint64_t>{2};
        auto moved = Budget{};
        moved.serial = &serial;
        moved.expected = 1; // the turn has moved on
        auto late = Budget{};
        late.deadline = std::chrono::steady_clock::now();
        const auto problem = makeProblem({0uz});
        auto limits = TalonLimits{};
        limits.outer = 4;
        CHECK_FALSE(estimateAuction(strong, problem, limits, moved, 3));
        CHECK_FALSE(estimateAuction(strong, problem, limits, late, 3));
        CHECK(estimateAuction(strong, problem, limits, Budget{}, 3));
        const auto twelve = strong | cards({"7_of_diamonds", "8_of_hearts"});
        CHECK_FALSE(estimateDeclaration(twelve, problem, declarationLimits(8), moved, 3));
        CHECK_FALSE(estimateDeclaration(twelve, problem, declarationLimits(8), late, 3));
        CHECK(estimateDeclaration(twelve, problem, declarationLimits(8), Budget{}, 3));
        // not a hand the helper can value
        CHECK_FALSE(estimateAuction(twelve, problem, limits, Budget{}, 3));
        CHECK_FALSE(estimateDeclaration(strong, problem, declarationLimits(8), Budget{}, 3));
    }
}

TEST_CASE("an opening pass visits unanswered seats in order", "[bot][auction]")
{
    const auto saysYes = [](int) { return true; };
    const auto saysNo = [](int) { return false; };
    // The player on lead has two unanswered opponents, the second player has one, and the last has none.
    CHECK(openingBidder({"", "", ""}, 0, saysYes) == 1);
    CHECK(openingBidder({PREF_PASS, "", ""}, 1, saysYes) == 2);
    CHECK(openingBidder({PREF_PASS, PREF_PASS, ""}, 2, saysYes) == -1);
    CHECK(openingBidder({"", "", ""}, 0, [](int s) { return s == 2; }) == 2);
    CHECK(openingBidder({"", "", ""}, 0, saysNo) == -1);
    const auto scope = TuningScope{};
    tuning.allPassChance = 0.5;
    CHECK(openingFallback({"", "", ""}, 0, -80.0) == Catch::Approx(-20.0));
    CHECK(openingFallback({PREF_PASS, "", ""}, 1, -80.0) == Catch::Approx(-40.0));
    CHECK(openingFallback({PREF_PASS, PREF_PASS, ""}, 2, -80.0) == Catch::Approx(-80.0));

    // Verify openingPass = 1.0 runs cleanly in decideTurn on an unresolved opening and defaults to off.
    CHECK(Tuning{}.openingPass == 0.0);
    auto turn = Turn{};
    turn.stage = GameStage::BIDDING;
    turn.ids = {"p0", "p1", "p2"};
    turn.seat = 0;
    turn.forehand = 0;
    turn.bids = {"", "", ""};
    turn.passRound = 0;
    turn.minBid = PREF_SIX;
    turn.samples = 4;
    turn.seed = 7;
    turn.hand = cards(
        {"ace_of_spades",
         "king_of_spades",
         "7_of_spades",
         "8_of_clubs",
         "9_of_clubs",
         "7_of_hearts",
         "8_of_hearts",
         "7_of_diamonds",
         "8_of_diamonds",
         "9_of_diamonds"});
    tuning.openingPass = 1.0;
    const auto msg = decideTurn(turn);
    REQUIRE(msg.method() == "Bidding");
    auto bidding = Bidding{};
    REQUIRE(bidding.ParseFromString(msg.payload()));
    CHECK((bidding.bid() == PREF_PASS or bidding.bid() == PREF_SIX PREF_SPADE));
}

TEST_CASE("an auction fallback includes the legal down-three action", "[bot][talon]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.downThreeFloor = 1.0;
    auto forecast = Forecast{};
    forecast.samples = 1;
    for (auto& level : forecast.contracts) { level.fill(-100.0); }
    const auto six = bidRank(PREF_SIX PREF_SPADE);
    const auto seven = bidRank(PREF_SEVEN);
    const auto sixDown = threeDownValue(parseContract(PREF_SIX PREF_SPADE), 0);
    const auto sevenDown = threeDownValue(parseContract(PREF_SEVEN), 0);
    CHECK(fallbackPlainBidValue(forecast, six, 0) == Catch::Approx(sixDown));
    CHECK(fallbackPlainBidValue(forecast, seven, 0) == Catch::Approx(sevenDown));
    CHECK(fallbackPlainBidValue(forecast, six, 0) > sixDown - 1.0); // bid rather than a worse all-pass
    CHECK(fallbackPlainBidValue(forecast, six, 0) < sixDown + 1.0); // pass rather than a better all-pass

    // A losing declaration can still be better than conceding three; maximize only after averaging each contract.
    forecast.contracts[0][0] = sixDown + 1.0;
    CHECK(fallbackPlainBidValue(forecast, six, 0) >= sixDown + 1.0);
    forecast.samples = 0;
    CHECK(fallbackPlainBidValue(forecast, six, 0) == Catch::Approx(sixDown));
    CHECK_FALSE(std::isfinite(fallbackPlainBidValue(forecast, -1, 0)));
}

TEST_CASE("default bidding uses the down-three floor against a worse all-pass", "[bot][talon][all-pass]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.downThreeFloor = 1.0;
    tuning.allPassForecast = 1.0;
    auto restore = TuningScope{};
    auto turn = Turn{};
    turn.stage = GameStage::BIDDING;
    turn.ids = {"p0", "p1", "p2"};
    turn.seat = 2;
    turn.forehand = 0;
    turn.bids = {PREF_PASS, PREF_PASS, ""};
    turn.passRound = 2;
    turn.minBid = PREF_SEVEN;
    turn.samples = 6;
    turn.seed = 1;
    turn.hand = cards(
        {"king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "king_of_clubs",
         "queen_of_clubs",
         "jack_of_clubs",
         "king_of_hearts",
         "queen_of_hearts",
         "king_of_diamonds",
         "queen_of_diamonds"});
    auto budget = Budget{};
    budget.maxSamples = *turn.samples;
    budget.minSamples = *turn.samples;
    const auto claims = bidClaims(turn.bids, turn.seat);
    const auto forecast = forecastBidding(turn.hand, turn.seat, turn.forehand, 3, claims, budget, turn.seed, true);
    REQUIRE(forecast.samples == 6);
    const auto downThree = threeDownValue(parseContract(PREF_SEVEN PREF_SPADE), turn.seat);
    CHECK(forecast.allPass / forecast.samples < downThree);
    const auto msg = decideTurn(turn);
    REQUIRE(msg.method() == "Bidding");
    auto bidding = Bidding{};
    REQUIRE(bidding.ParseFromString(msg.payload()));
    CHECK(bidding.bid() == PREF_SEVEN PREF_SPADE);
}

TEST_CASE("the talon values the bids of an auction from six, and decides as the helper values", "[bot][talon]")
{
    CHECK(Tuning{}.talonAuction == 2.0);
    CHECK(Tuning{}.talonDeclare == 0.0);
    const auto findOption = [](const DecisionOdds& odds, const std::string_view key) -> const DecisionOddsOption* {
        for (const auto& opt : odds.options()) {
            if (opt.key() == key) { return &opt; }
        }
        return nullptr;
    };
    const auto strong = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "ace_of_diamonds"});
    const auto weak = cards(
        {"7_of_spades",
         "9_of_spades",
         "8_of_clubs",
         "10_of_clubs",
         "queen_of_clubs",
         "8_of_hearts",
         "jack_of_hearts",
         "9_of_diamonds",
         "jack_of_diamonds",
         "king_of_diamonds"});

    SECTION("a bid is made when the bidder gains by it after the talon, with the legal bid of the auction")
    {
        const auto scope = TuningScope{};
        tuning.talonAuction = 1.0;
        CHECK(as<Bidding>(decision(biddingTurn(strong))).bid() == PREF_SIX PREF_SPADE);
        CHECK(as<Bidding>(decision(biddingTurn(weak))).bid() == PREF_PASS);
        // over the bid of another, the least bid that is legal
        auto nonForehand = biddingTurn(strong, {"", PREF_SEVEN PREF_HEART, ""});
        nonForehand.forehand = 1;
        CHECK(as<Bidding>(decision(nonForehand)).bid() == PREF_SEVEN);
    }

    SECTION("an auction that starts at seven is decided without the talon, unless every auction is asked for")
    {
        for (const auto hand : {strong, weak}) {
            auto turn = biddingTurn(hand);
            turn.minBid = PREF_SEVEN;
            turn.samples = 4;
            const auto scope = TuningScope{};
            tuning.talonAuction = 0.0;
            const auto without = decideTurn(turn).SerializeAsString();
            const auto oddsWithout = evaluateDecisionOdds(turn).SerializeAsString();
            tuning.talonAuction = 2.0;
            CHECK(decideTurn(turn).SerializeAsString() == without);
            CHECK(evaluateDecisionOdds(turn).SerializeAsString() == oddsWithout);
        }
    }

    SECTION("the odds of the bids keep their options and percentages, and their best option is the bot's")
    {
        auto turn = biddingTurn(strong);
        turn.samples = 4;
        const auto scope = TuningScope{};
        tuning.talonAuction = 0.0;
        const auto before = evaluateDecisionOdds(turn);
        tuning.talonAuction = 1.0;
        const auto trial = evaluateDecisionOdds(turn);
        REQUIRE(trial.options_size() == before.options_size());
        for (auto i = 0; i < trial.options_size(); ++i) {
            CHECK(trial.options(i).key() == before.options(i).key());
            CHECK(trial.options(i).percent() == before.options(i).percent());
        }
        REQUIRE(findOption(trial, PREF_SIX PREF_SPADE) != nullptr);
        CHECK(findOption(trial, PREF_SIX PREF_SPADE)->best());
        CHECK(findOption(trial, PREF_SIX PREF_SPADE)->reason() == ODDS_REASON_LOWEST_BID);
    }

    SECTION("the declaration screens the discards and keeps the aces, the trumps and what makes the tricks")
    {
        auto state = DealState{};
        state.ids = {"a", "b", "c"};
        state.stage = GameStage::TALON_PICKING;
        state.toMove = state.controller = 0;
        state.hands[0] = cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "jack_of_spades",
             "10_of_spades",
             "9_of_spades",
             "8_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "ace_of_hearts",
             "7_of_diamonds",
             "8_of_hearts"});
        state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, PREF_PASS};
        state.isTalonShown = true;
        auto turn = makeTurn(state, 5);
        turn.samples = 8;
        const auto scope = TuningScope{};
        tuning.talonDeclare = 1.0;
        auto strains = std::vector<Contract>{};
        for (const auto trump : Trumps) { strains.push_back({.level = 6, .trump = trump}); }
        const auto group = planDeclaration(turn, strains, Budget{.maxSamples = *turn.samples});
        REQUIRE(group);
        CHECK(std::ranges::all_of(group->contracts, [](const TalonChoice& c) { return c.discard != 0; }));
        const auto discard = as<DiscardTalon>(decideTurn(turn));
        REQUIRE(discard.cards_size() == 2);
        // an ace or a king, or a high trump, is never what is thrown away
        const auto keep = cards(
            {"ace_of_spades", "king_of_spades", "queen_of_spades", "ace_of_clubs", "king_of_clubs", "ace_of_hearts"});
        CHECK((toCards(discard.cards()) & keep) == 0U);
        CHECK(bidRank(discard.bid()) >= bidRank(PREF_EIGHT PREF_SPADE));
        CHECK(parseContract(discard.bid()).trump == suitIndex(PREF_SPADES));
        // the odds of the same turn recommend the same discard and contract: both are the helper's
        const auto odds = evaluateDecisionOdds(turn);
        REQUIRE(odds.recommended_discard_size() == 2);
        CHECK(toCards(odds.recommended_discard()) == toCards(discard.cards()));
        CHECK(odds.recommended_discard_contract() == discard.bid());
        REQUIRE(findOption(odds, PREF_PASS) != nullptr);
        CHECK_FALSE(findOption(odds, PREF_PASS)->best());
        REQUIRE(findOption(odds, odds.recommended_discard_contract()) != nullptr);
        CHECK(findOption(odds, odds.recommended_discard_contract())->best());
        // down three, the legal action of the declarer who has nothing, beats going down further
        state.hands[0] = cards(
            {"7_of_spades",
             "8_of_spades",
             "7_of_clubs",
             "8_of_clubs",
             "9_of_clubs",
             "7_of_hearts",
             "8_of_hearts",
             "9_of_hearts",
             "7_of_diamonds",
             "8_of_diamonds",
             "9_of_diamonds",
             "10_of_clubs"});
        state.bids[0] = PREF_TEN;
        turn = makeTurn(state, 5);
        turn.samples = 8;
        CHECK(as<DiscardTalon>(decideTurn(turn)).bid() == PREF_PASS);
        const auto hopeless = evaluateDecisionOdds(turn);
        REQUIRE(findOption(hopeless, PREF_PASS) != nullptr);
        CHECK(findOption(hopeless, PREF_PASS)->best());
        CHECK(findOption(hopeless, PREF_PASS)->reason() == ODDS_REASON_DOWN_THREE);
        CHECK(hopeless.recommended_discard_size() == 0);
    }

    SECTION("a misère keeps its own declaration under the trials")
    {
        auto state = DealState{};
        state.ids = {"a", "b", "c"};
        state.stage = GameStage::TALON_PICKING;
        state.toMove = state.controller = 0;
        state.hands[0] = cards(
            {"7_of_spades",
             "8_of_spades",
             "7_of_clubs",
             "8_of_clubs",
             "9_of_clubs",
             "7_of_hearts",
             "8_of_hearts",
             "9_of_hearts",
             "7_of_diamonds",
             "8_of_diamonds",
             "ace_of_diamonds",
             "king_of_diamonds"});
        state.bids = {PREF_MISER, PREF_PASS, PREF_PASS};
        state.isTalonShown = true;
        const auto reference = as<DiscardTalon>(decision(makeTurn(state, 5)));
        const auto scope = TuningScope{};
        tuning.talonAuction = 1.0;
        tuning.talonDeclare = 1.0;
        const auto discard = as<DiscardTalon>(decision(makeTurn(state, 5)));
        CHECK(discard.bid() == reference.bid());
        CHECK(toCards(discard.cards()) == toCards(reference.cards()));
    }
}

TEST_CASE("a bot with the talon trials decides within its time, and stops when the turn is gone", "[bot][talon]")
{
    const auto scope = TuningScope{};
    tuning.talonAuction = 1.0;
    tuning.talonDeclare = 1.0;
    const auto timed = [](Turn turn) {
        turn.asked = std::chrono::steady_clock::now();
        const auto started = std::chrono::steady_clock::now();
        std::ignore = decideTurn(turn);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    };
    auto bidding = biddingTurn(cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "ace_of_diamonds"}));
    bidding.samples.reset();
    CHECK(timed(bidding) < 2.0);

    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::TALON_PICKING;
    state.toMove = state.controller = 0;
    state.hands[0] = cards(
        {"ace_of_spades",
         "king_of_spades",
         "queen_of_spades",
         "jack_of_spades",
         "10_of_spades",
         "9_of_spades",
         "8_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "7_of_diamonds",
         "8_of_hearts"});
    state.bids = {PREF_SIX PREF_SPADE, PREF_PASS, PREF_PASS};
    state.isTalonShown = true;
    auto declaring = makeTurn(state, 5);
    declaring.samples.reset();
    CHECK(timed(declaring) < 3.0);

    // a decision whose turn is gone stops at once: the table has moved on
    auto serial = std::atomic<std::uint64_t>{2};
    for (auto* turn : {&bidding, &declaring}) {
        turn->serial = &serial;
        turn->expected = 1;
        CHECK(timed(*turn) < 0.2);
    }
}

TEST_CASE("an all-pass deal is led by forehand for three tricks and then by the winner", "[bot][all-pass]")
{
    // Forehand is seat 1. The talon cards, turned up in this order, set the suits of the first two tricks; the second
    // one stays closed until the first trick is over.
    auto deal = AllPassDeal{};
    deal.forehand = 1;
    deal.seat = 1;
    deal.talon = {encode("9_of_hearts"), encode("8_of_clubs")};
    deal.lead = suitOf(deal.talon[0]);
    deal.out = bit(deal.talon[0]);
    deal.hands
        = {cards({"ace_of_hearts", "10_of_clubs", "9_of_spades"}),
           cards({"7_of_hearts", "9_of_clubs", "7_of_spades"}),
           cards({"king_of_hearts", "jack_of_clubs", "8_of_spades"})};
    const auto play = [&](const std::string_view name) { playAllPassCard(deal, encode(name)); };
    CHECK((deal.out & bit(deal.talon[1])) == 0);

    // seat 0 wins the first trick, and forehand leads the second, in the suit of the second talon card
    play("7_of_hearts");
    play("king_of_hearts");
    CHECK(deal.seat == 0);
    play("ace_of_hearts");
    CHECK(deal.taken == std::array{1, 0, 0});
    CHECK(deal.trickNo == 1);
    CHECK(deal.seat == 1);
    CHECK(deal.lead == suitOf(deal.talon[1]));
    CHECK((deal.out & bit(deal.talon[1])) != 0);
    const auto firstTrick = cards({"7_of_hearts", "king_of_hearts", "ace_of_hearts"});
    CHECK((deal.out & firstTrick) == firstTrick);
    CHECK(deal.trick == 0);

    // seat 2 wins the second, and forehand leads the third, in any suit
    play("9_of_clubs");
    play("jack_of_clubs");
    play("10_of_clubs");
    CHECK(deal.taken == std::array{1, 0, 1});
    CHECK(deal.trickNo == 2);
    CHECK(deal.seat == 1);
    CHECK(deal.lead == NoSuit);

    // from the fourth trick on the winner leads
    play("7_of_spades");
    play("8_of_spades");
    play("9_of_spades");
    CHECK(deal.taken == std::array{2, 0, 1});
    CHECK(deal.trickNo == 3);
    CHECK(deal.seat == 0);
    CHECK(deal.lead == NoSuit);
    CHECK(std::ranges::all_of(deal.hands, [](const Cards hand) { return hand == 0; }));
}

TEST_CASE("an all-pass loss counts the reward of a seat without a trick and its standing", "[bot][all-pass]")
{
    // the first trick of a seat costs it the reward of its zero, and the standing of the others changes with it
    CHECK(allPassLoss(2, {1, 1, 1}, 0) - allPassLoss(2, {0, 1, 1}, 0) == Catch::Approx(80.0 / 3.0));
    // a seat with tricks pays only for the tricks over the fewest anyone took
    CHECK(allPassLoss(1, {2, 1, 1}, 0) == Catch::Approx(20.0 / 3.0));
    CHECK(allPassLoss(1, {2, 2, 2}, 0) == Catch::Approx(0.0));
}

TEST_CASE("an all-pass seat plays from its own hand and the table, whoever holds the rest", "[bot][all-pass]")
{
    // Seat 0 plays last on a trick that seat 1 leads with the king of spades and seat 2 follows with the jack
    auto deal = AllPassDeal{};
    deal.seat = 0;
    deal.trickNo = 5;
    deal.taken = {0, 3, 2};
    deal.lead = suitOf(encode("king_of_spades"));
    deal.best = encode("king_of_spades");
    deal.winner = 1;
    deal.played = 2;
    deal.trick = cards({"king_of_spades", "jack_of_spades"});
    deal.hands = {cards({"ace_of_spades", "7_of_spades"}), cards({"queen_of_hearts"}), cards({"8_of_hearts"})};
    const auto close = [&] { deal.out = ~(deal.hands[0] | deal.hands[1] | deal.hands[2] | deal.trick); };
    const auto choose = [&] {
        close();
        return chooseAllPassPlay(allPassView(deal));
    };
    // with no trick yet, it doesn't take the one it can, under the king
    CHECK(choose() == encode("7_of_spades"));
    // without a card of the suit, it gets rid of the high card, not the low one
    deal.hands[0] = cards({"ace_of_hearts", "7_of_diamonds"});
    CHECK(choose() == encode("ace_of_hearts"));

    // seat 0 leads and can't tell which of the others holds what: the same cards in the other hands, the other way
    // round, make no difference
    deal = {};
    deal.seat = 0;
    deal.trickNo = 5;
    deal.taken = {1, 2, 2};
    deal.hands
        = {cards({"10_of_spades", "10_of_clubs"}),
           cards({"ace_of_spades", "8_of_clubs"}),
           cards({"king_of_spades", "jack_of_clubs"})};
    const auto before = choose();
    std::swap(deal.hands[1], deal.hands[2]);
    CHECK(choose() == before);
    CHECK(before == encode("10_of_spades"));
}

TEST_CASE("an all-pass forecast settles the tricks of every seat as they fall", "[bot][all-pass]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.allPassForecast = 1.0;
    auto restore = TuningScope{};
    tuning.allPassRollout = 1.0;
    // Seat 0, forehand, holds the highest cards of every suit that the others have: it takes all ten tricks whatever
    // anyone plays, and the two others stay at zero.
    const auto layout = Layout{
        cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "queen_of_clubs",
             "ace_of_hearts",
             "king_of_hearts",
             "ace_of_diamonds",
             "king_of_diamonds"}),
        cards(
            {"jack_of_spades",
             "10_of_spades",
             "9_of_spades",
             "8_of_spades",
             "7_of_spades",
             "jack_of_clubs",
             "10_of_clubs",
             "9_of_clubs",
             "8_of_clubs",
             "7_of_clubs"}),
        cards(
            {"queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts",
             "9_of_hearts",
             "8_of_hearts",
             "queen_of_diamonds",
             "jack_of_diamonds",
             "10_of_diamonds",
             "9_of_diamonds",
             "8_of_diamonds"}),
        cards({"7_of_hearts", "7_of_diamonds"})};
    const auto first = encode("7_of_hearts");
    const auto second = encode("7_of_diamonds");
    auto& solver = thisThreadSolver();
    for (const auto enabled : {0.0, 1.0}) {
        tuning.allPassRollout = enabled;
        for (auto round = 1; round <= 3; ++round) {
            const auto expected = values(allPassOutcome(round, {10, 0, 0}));
            for (auto seat = 0; seat < Seats; ++seat) {
                CHECK(
                    forecastAllPass(solver, layout, first, second, 0, round, seat)
                    == Catch::Approx(expected[static_cast<std::size_t>(seat)]));
            }
        }
    }
}

TEST_CASE("an all-pass forecast settles six-to-nine trick allocations without capping", "[bot][all-pass]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.allPassForecast = 1.0;
    auto restore = TuningScope{};
    // Seat 0 holds 8 top cards across spades, clubs and hearts, plus two low diamonds.
    // Seat 1 holds the ace and king of diamonds, plus low cards. Seat 2 holds the remaining middle cards.
    const auto layout = Layout{
        cards(
            {"ace_of_spades",
             "king_of_spades",
             "queen_of_spades",
             "ace_of_clubs",
             "king_of_clubs",
             "ace_of_hearts",
             "king_of_hearts",
             "ace_of_diamonds",
             "7_of_hearts",
             "7_of_diamonds"}),
        cards(
            {"king_of_diamonds",
             "queen_of_diamonds",
             "7_of_spades",
             "8_of_spades",
             "7_of_clubs",
             "8_of_clubs",
             "8_of_hearts",
             "9_of_hearts",
             "8_of_diamonds",
             "9_of_diamonds"}),
        cards(
            {"jack_of_spades",
             "10_of_spades",
             "9_of_spades",
             "queen_of_clubs",
             "jack_of_clubs",
             "10_of_clubs",
             "9_of_clubs",
             "queen_of_hearts",
             "jack_of_hearts",
             "10_of_hearts"}),
        cards({"jack_of_diamonds", "10_of_diamonds"})};
    const auto first = encode("jack_of_diamonds");
    const auto second = encode("10_of_diamonds");
    auto deal = AllPassDeal{};
    for (auto s = 0uz; s < Seats; ++s) { deal.hands[s] = layout[s]; }
    deal.seat = 0;
    deal.forehand = 0;
    deal.round = 1;
    deal.lead = suitOf(first);
    deal.out = bit(first);
    deal.talon = {first, second};
    const auto tricks = rolloutAllPass(deal);
    REQUIRE(tricks[0] >= 6);
    REQUIRE(tricks[0] <= 9);
    REQUIRE(tricks[0] + tricks[1] + tricks[2] == bot::Tricks);

    auto& solver = thisThreadSolver();
    for (const auto enabled : {0.0, 1.0}) {
        tuning.allPassRollout = enabled;
        for (auto round = 1; round <= 3; ++round) {
            const auto expected = values(allPassOutcome(round, tricks));
            for (auto seat = 0; seat < Seats; ++seat) {
                CHECK(
                    forecastAllPass(solver, layout, first, second, 0, round, seat)
                    == Catch::Approx(expected[static_cast<std::size_t>(seat)]));
            }
        }
    }
}

TEST_CASE("an uncapped all-pass loss flips bidding from pass to seven spades", "[bot][all-pass]")
{
    // a change measured against `main`: on for this test
    auto features = TuningScope{};
    tuning.allPassForecast = 1.0;
    auto restore = TuningScope{};
    auto turn = Turn{};
    turn.stage = GameStage::BIDDING;
    turn.ids = {"p0", "p1", "p2"};
    turn.seat = 2;
    turn.forehand = 0;
    turn.bids = {PREF_PASS, PREF_PASS, ""};
    turn.passRound = 2;
    turn.minBid = PREF_SEVEN;
    turn.samples = 4;
    turn.seed = 1;
    turn.hand = cards(
        {"ace_of_spades",
         "king_of_spades",
         "ace_of_clubs",
         "king_of_clubs",
         "ace_of_hearts",
         "king_of_hearts",
         "ace_of_diamonds",
         "king_of_diamonds",
         "queen_of_spades",
         "queen_of_clubs"});
    auto budget = Budget{};
    budget.maxSamples = *turn.samples;
    budget.minSamples = *turn.samples;
    const auto claims = bidClaims(turn.bids, turn.seat);
    const auto forecast = forecastBidding(turn.hand, turn.seat, turn.forehand, 3, claims, budget, turn.seed, true);
    REQUIRE(forecast.samples == 4);
    // The old five-trick cap had a worst possible round-3 loss of -50 whists.
    CHECK(forecast.allPass / forecast.samples < -50.0);
    const auto msg = decideTurn(turn);
    REQUIRE(msg.method() == "Bidding");
    auto bidding = Bidding{};
    REQUIRE(bidding.ParseFromString(msg.payload()));
    CHECK(bidding.bid() == PREF_SEVEN PREF_SPADE);
}

TEST_CASE("a bot plays an all-pass ending for itself, not against a coalition", "[bot][all-pass]")
{
    auto restore = TuningScope{};
    tuning.allPassRollout = 1.0;
    // Three cards each, seat 0 to lead, the seven tricks played so far taken (2, 4, 1)
    auto play = Play{};
    play.stakes.contract.level = AllPass;
    play.seat = 0;
    play.position.seat = 0;
    play.position.trickNo = 7;
    play.taken = {2, 4, 1};
    play.knowledge.sizes = {3, 3, 3};
    play.knowledge.known
        = {cards({"10_of_spades", "king_of_clubs", "queen_of_diamonds"}),
           cards({"jack_of_spades", "king_of_spades", "jack_of_hearts"}),
           cards({"9_of_spades", "queen_of_spades", "10_of_clubs"})};
    const auto hand = play.knowledge.known[0];
    const auto choose = [&] { return chooseCard(play, hand, Budget{}, 7); };
    // each of the other two seats plays for its own settlement, which the 10 of spades leaves best for the bot
    CHECK(choose() == encode("10_of_spades"));
    // the paranoid search has the others make the bot's best card the worst for them: it leads the king of clubs
    const auto saved = tuning;
    tuning.allPassRollout = 0.0;
    CHECK(choose() == encode("king_of_clubs"));
    tuning = saved;
}

namespace {

// A deal in the middle of the play with the defenders' hands open (a misère, a ten, an open whist): seats 1 and 2 hold
// `size` cards each and lead from seat 1; the declarer (seat 0) holds `size` of the other cards, `unseen`, two more of
// which were discarded. `high`: the unseen cards are the highest ones, which the declarer can't duck.
struct OpenDeal {
    Play play;
    Cards legalCards{};
    Cards unseen{};
};

[[nodiscard]] auto openDeal(const std::uint64_t seed, const int size, const Contract contract, const bool high = false)
    -> OpenDeal
{
    auto rng = std::mt19937_64{seed};
    auto deck = std::vector<int>(32);
    std::iota(deck.begin(), deck.end(), 0);
    std::ranges::shuffle(deck, rng);
    if (high) {
        std::ranges::stable_sort(deck, std::ranges::greater{}, [](const int card) { return rankOf(card); });
    }
    const auto take = [&](const int from, const int n) {
        auto result = Cards{};
        for (auto i = from; i < from + n; ++i) { result |= bit(deck[static_cast<std::size_t>(i)]); }
        return result;
    };
    const auto unseen = take(0, size + 2);
    const auto hand1 = take(size + 2, size);
    const auto hand2 = take(2 * size + 2, size);
    auto result = OpenDeal{};
    auto& play = result.play;
    play.stakes.contract = contract;
    play.stakes.declarer = 0;
    play.forehand = 1;
    play.seat = 1;
    play.knowledge.known[1] = hand1;
    play.knowledge.known[2] = hand2;
    play.knowledge.sizes = {size, size, size};
    play.knowledge.restSize = 2;
    play.knowledge.unknown = unseen;
    play.position.seat = 1;
    play.position.trickNo = bot::Tricks - size;
    play.gone = ~(unseen | hand1 | hand2);
    result.legalCards = hand1;
    result.unseen = unseen;
    return result;
}

// What the declarer's tricks are worth to the defenders: one each (a misère), or minus one each (a contract)
[[nodiscard]] auto countMeasure(const bool defendersWantMore) -> DefenceMeasure
{
    auto measure = DefenceMeasure{};
    for (auto t = 0; t <= bot::Tricks; ++t) {
        measure.value[static_cast<std::size_t>(t)] = static_cast<double>(defendersWantMore ? t : -t);
    }
    return measure;
}

// The limits of a search that is finished whatever it costs, to `levels`
[[nodiscard]] auto unboundedLimits(const int levels) -> DefenceLimits
{
    auto limits = DefenceLimits{};
    limits.levels = levels;
    limits.topCards = 0;
    limits.nodes = 1'000'000'000;
    limits.timeShare = 1.0;
    limits.lastTrick = bot::Tricks;
    return limits;
}

// What every card is worth when each layout is played out exactly, with the hidden cards known, as the sampled
// estimate does (`chooseCard`), but over every layout: the reference the search at level 1 must give. `capped`: a
// misère counted only to `MiserCap`, as the quick search does.
[[nodiscard]] auto plainMeans(
    const Play& play, const Cards legalCards, const DefenceMeasure& measure, const bool capped) -> std::vector<double>
{
    const auto layouts = enumerateLayouts(play.knowledge, DefenceMaxLayouts);
    REQUIRE(layouts);
    const auto candidates = distinctCards(legalCards, ~play.gone);
    auto solver = Solver{};
    solver.reset(solverRules(play.stakes, play.position.seat, play.forehand));
    const auto before = play.taken[static_cast<std::size_t>(play.stakes.declarer)];
    const auto isMiser = play.stakes.contract.level == Miser;
    auto means = std::vector<double>(candidates.size());
    for (const auto& layout : *layouts) {
        auto position = play.position;
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
        for (auto i = 0uz; i < candidates.size(); ++i) {
            const auto rest = isMiser ? (capped ? solver.solveAfter(position, candidates[i], MiserCap)
                                                : miserTricksAfter(solver, position, candidates[i]))
                                      : solver.solveAfter(position, candidates[i], bot::Tricks - before);
            means[i] += measure.value[static_cast<std::size_t>(before + rest)];
        }
    }
    for (auto& mean : means) { mean /= static_cast<double>(layouts->size()); }
    return means;
}

// A misère (seat 0 declares, the discard is the shown talon) played for `played` tricks with random legal cards, the
// defenders' hands open: the table as the server would give it to a bot, or nothing when the declarer leads
[[nodiscard]] auto playedMisere(const std::uint64_t seed, const int played) -> std::optional<DealState>
{
    auto rng = std::mt19937_64{seed};
    auto deck = std::vector<int>(32);
    std::iota(deck.begin(), deck.end(), 0);
    std::ranges::shuffle(deck, rng);
    auto state = DealState{};
    state.ids = {"a", "b", "c"};
    state.stage = GameStage::PLAYING;
    for (auto s = 0uz; s < Seats; ++s) {
        for (auto i = 0uz; i < 10; ++i) { state.hands[s] |= bit(deck[s * 10 + i]); }
    }
    state.discarded = bit(deck[30]) | bit(deck[31]);
    state.talon = state.discarded;
    state.isTalonShown = true;
    state.bids = {PREF_MISER, PREF_PASS, PREF_PASS};
    state.whisting = {"", PREF_WHIST, PREF_WHIST};
    state.howToPlay = {"", "", ""};
    state.forehand = 1;
    auto leader = 1;
    for (auto t = 0; t < played; ++t) {
        auto trick = std::vector<DealState::Card>{};
        auto lead = NoSuit;
        auto best = -1;
        auto winner = -1;
        for (auto k = 0; k < Seats; ++k) {
            const auto seat = (leader + k) % Seats;
            const auto at = static_cast<std::size_t>(seat);
            auto options = std::vector<int>{};
            for (auto m = legal(state.hands[at], lead, NoSuit); m != 0; m &= m - 1) { options.push_back(lowest(m)); }
            const auto card = options[rng() % options.size()];
            if (lead < 0) { lead = suitOf(card); }
            if (best < 0 or beats(card, best, lead, NoSuit)) {
                best = card;
                winner = seat;
            }
            state.hands[at] &= ~bit(card);
            trick.push_back({seat, card});
        }
        state.history.push_back(trick);
        ++state.tricksTaken[static_cast<std::size_t>(winner)];
        leader = winner;
    }
    state.toMove = state.controller = leader;
    if (leader == 0) { return std::nullopt; }
    return state;
}

} // namespace

TEST_CASE("the early defence lists every hidden layout of an open deal", "[bot][defence]")
{
    auto deal = openDeal(5, 10, {.level = Miser, .trump = NoSuit});
    {
        const auto& k = deal.play.knowledge;
        const auto layouts = enumerateLayouts(k, DefenceMaxLayouts);
        REQUIRE(layouts);
        // twelve cards, two of them discarded
        CHECK(layouts->size() == 66);
        CHECK(layoutCount(k) == 66);
        auto seen = std::set<Layout>{};
        for (const auto& layout : *layouts) {
            CHECK(count(layout[0]) == 10);
            CHECK(count(layout[3]) == 2);
            CHECK(layout[1] == k.known[1]);
            CHECK(layout[2] == k.known[2]);
            CHECK((layout[0] | layout[3]) == k.unknown);
            CHECK((layout[0] & layout[3]) == 0);
            seen.insert(layout);
        }
        CHECK(seen.size() == 66);
        CHECK_FALSE(enumerateLayouts(k, 65).has_value()); // more than the search takes
    }
    SECTION("a suit the declarer showed to be void puts its cards in the discard")
    {
        const auto forced = lowest(deal.play.knowledge.unknown);
        deal.play.knowledge.excluded[0] = bit(forced);
        const auto layouts = enumerateLayouts(deal.play.knowledge, DefenceMaxLayouts);
        REQUIRE(layouts);
        CHECK(layouts->size() == 11);
        for (const auto& layout : *layouts) { CHECK((layout[3] & bit(forced)) != 0); }
        // more cards than the discard has room for: no layout
        auto three = Cards{};
        auto left = deal.play.knowledge.unknown;
        for (auto i = 0; i < 3; ++i) {
            three |= bit(lowest(left));
            left &= left - 1;
        }
        deal.play.knowledge.excluded[0] = three;
        CHECK_FALSE(enumerateLayouts(deal.play.knowledge, DefenceMaxLayouts).has_value());
    }
    SECTION("only a defence whose hidden cards are the declarer's is searched")
    {
        const auto eligible = [](const OpenDeal& d) { return defenceLayouts(d.play, d.legalCards, 3).has_value(); };
        CHECK(eligible(deal));
        auto late = deal;
        late.play.position.trickNo = 4;
        CHECK_FALSE(eligible(late));
        auto allPass = deal;
        allPass.play.stakes.contract = {.level = AllPass, .trump = NoSuit};
        CHECK_FALSE(eligible(allPass));
        auto declarer = deal;
        declarer.play.seat = 0;
        CHECK_FALSE(eligible(declarer));
        auto closed = deal;
        closed.play.knowledge.known[2] = 0; // the partner's hand isn't open: not a defence of one hidden hand
        CHECK_FALSE(eligible(closed));
        auto contract = deal;
        contract.play.stakes.contract = {.level = 7, .trump = 2};
        CHECK(eligible(contract));
    }
}

TEST_CASE(
    "the early defence at level 1 is the exact estimate over the layouts, a misère counted trick by trick",
    "[bot][defence]")
{
    const auto measure = countMeasure(true);
    auto beyondCap = 0;
    for (auto seed = 1; seed <= 120; ++seed) {
        const auto deal = openDeal(static_cast<std::uint64_t>(seed), 5, {.level = Miser, .trump = NoSuit}, true);
        const auto found = searchDefence(deal.play, deal.legalCards, measure, Budget{}, unboundedLimits(1));
        REQUIRE(found);
        REQUIRE(found->levels == 1);
        REQUIRE(found->candidates == distinctCards(deal.legalCards, ~deal.play.gone));
        const auto full = plainMeans(deal.play, deal.legalCards, measure, false);
        const auto capped = plainMeans(deal.play, deal.legalCards, measure, true);
        for (auto i = 0uz; i < found->candidates.size(); ++i) {
            CHECK(found->searched[i]);
            CHECK(found->value[i] == Catch::Approx(full[i]));
            // a catch of more than three tricks is counted in full (the capped estimate stops at three)
            if (full[i] > capped[i] + 0.5) { ++beyondCap; }
        }
    }
    CHECK(beyondCap > 0);
}

TEST_CASE("the early defence plays one policy per observable state, so it never overrates a card", "[bot][defence]")
{
    // With the hidden cards known the defenders can answer each layout in its own way; as one policy they can't. So a
    // card is worth no more than the plain estimate says (the policy is one of the strategies the plain estimate
    // maximizes over, whatever the declarer holds), and somewhere it is worth less: the layouts that look alike at
    // the table can't be told apart by the defenders' later cards.
    auto strict = 0;
    auto checked = 0;
    for (const auto misere : {true, false}) {
        const auto contract = misere ? Contract{.level = Miser, .trump = NoSuit} : Contract{.level = 6, .trump = 0};
        const auto measure = countMeasure(misere);
        for (auto seed = 1; seed <= 40; ++seed) {
            const auto deal = openDeal(static_cast<std::uint64_t>(seed), 5, contract);
            const auto plain = searchDefence(deal.play, deal.legalCards, measure, Budget{}, unboundedLimits(1));
            const auto policy = searchDefence(deal.play, deal.legalCards, measure, Budget{}, unboundedLimits(2));
            REQUIRE(plain);
            REQUIRE(policy);
            CHECK(policy->levels == 2);
            CHECK(policy->candidates == plain->candidates);
            for (auto i = 0uz; i < plain->candidates.size(); ++i) {
                CHECK(policy->searched[i]);
                CHECK(policy->value[i] <= plain->value[i] + 1e-9);
                strict += policy->value[i] < plain->value[i] - 1e-9 ? 1 : 0;
                ++checked;
            }
        }
    }
    CHECK(checked > 0);
    CHECK(strict > 0);
}

TEST_CASE("the early defence weighs the layouts by the claims, and the claims alone", "[bot][defence]")
{
    // a claim the declarer's cards break weighs the layout `claimFloor`, as in `sample`: with a floor of 0 only the
    // layouts that keep to it count, so the value is their mean
    const auto scope = TuningScope{};
    const auto measure = countMeasure(false);
    auto deal = openDeal(9, 5, {.level = 6, .trump = 0}, true);
    const auto layouts = enumerateLayouts(deal.play.knowledge, DefenceMaxLayouts);
    REQUIRE(layouts);
    // the declarer is claimed to hold so many tricks' worth of cards in some strain; find a claim that some layouts
    // keep and others don't (the unseen cards are the aces and kings, so the strengths differ with what is discarded)
    auto keepers = 0;
    for (const auto atLeast : {2.0, 3.0, 3.5, 4.0, 4.5, 5.0, 6.0}) {
        const auto claim = Claim{.seat = 0, .trump = 0, .atLeast = atLeast, .played = 0};
        keepers = 0;
        for (const auto& layout : *layouts) { keepers += keeps(claim, layout[0]) ? 1 : 0; }
        if (keepers > 0 and keepers < static_cast<int>(layouts->size())) {
            deal.play.knowledge.claims.push_back(claim);
            break;
        }
    }
    REQUIRE_FALSE(deal.play.knowledge.claims.empty());
    tuning.claimFloor = 0.0;
    const auto weighted = searchDefence(deal.play, deal.legalCards, measure, Budget{}, unboundedLimits(1));
    REQUIRE(weighted);
    auto solver = Solver{};
    solver.reset(solverRules(deal.play.stakes, deal.play.position.seat, deal.play.forehand));
    const auto candidates = distinctCards(deal.legalCards, ~deal.play.gone);
    for (auto i = 0uz; i < candidates.size(); ++i) {
        auto total = 0.0;
        for (const auto& layout : *layouts) {
            if (not keeps(deal.play.knowledge.claims[0], layout[0])) { continue; }
            auto position = deal.play.position;
            for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
            total += measure.value[static_cast<std::size_t>(solver.solveAfter(position, candidates[i]))];
        }
        CHECK(weighted->value[i] == Catch::Approx(total / keepers));
    }
}

TEST_CASE("the early defence chooses from what the seat sees, never from the hidden cards", "[bot][defence]")
{
    const auto scope = TuningScope{};
    tuning.defenceLevels = 2;
    auto decided = std::uint64_t{};
    auto tried = 0;
    for (auto seed = 1; seed <= 40 and tried < 6; ++seed) {
        const auto state = playedMisere(static_cast<std::uint64_t>(seed), 3);
        if (not state) { continue; }
        // The same table but for a card of the declarer's hand and a card of their discard exchanged: nothing the seat
        // sees is different, so what it chooses can't be either
        auto swapped = *state;
        const auto inHand = lowest(state->hands[0]);
        const auto discarded = lowest(state->discarded);
        swapped.hands[0] = (swapped.hands[0] & ~bit(inHand)) | bit(discarded);
        swapped.discarded = (swapped.discarded & ~bit(discarded)) | bit(inHand);
        const auto turn = makeTurn(*state, 3);
        const auto other = makeTurn(swapped, 3);
        const auto& k = turn.play.knowledge;
        const auto& o = other.play.knowledge;
        CHECK(k.known == o.known);
        CHECK(k.sizes == o.sizes);
        CHECK(k.restSize == o.restSize);
        CHECK(k.unknown == o.unknown);
        CHECK(k.excluded == o.excluded);
        const auto limits = unboundedLimits(2);
        const auto measure = defenceMeasure(turn.play);
        const auto a = searchDefence(turn.play, turn.legal, measure, Budget{}, limits);
        const auto b = searchDefence(other.play, other.legal, measure, Budget{}, limits);
        CHECK(a.has_value() == b.has_value());
        if (a and b) {
            CHECK(a->candidates == b->candidates);
            CHECK(a->value == b->value);
            CHECK(a->best() == b->best());
        }
        const auto decidedBefore = defenceStats.found;
        const auto card = as<PlayCard>(decision(turn)).card();
        decided += defenceStats.found - decidedBefore;
        CHECK(card == as<PlayCard>(decision(other)).card());
        CHECK((turn.legal & bit(encode(card))) != 0);
        ++tried;
    }
    REQUIRE(tried > 0);
    CHECK(decided > 0); // the search applied to the bots' cards, and finished
}

TEST_CASE("the early defence gives way to the sampled estimate when it can't finish", "[bot][defence]")
{
    const auto scope = TuningScope{};
    tuning.defenceLevels = 2;
    tuning.defenceLastTrick = 10;
    const auto deal = openDeal(3, 6, {.level = Miser, .trump = NoSuit});
    const auto measure = defenceMeasure(deal.play);
    auto limits = unboundedLimits(2);
    REQUIRE(searchDefence(deal.play, deal.legalCards, measure, Budget{}, limits).has_value());
    // a node limit too small for level 1
    auto starved = limits;
    starved.nodes = 1;
    CHECK_FALSE(searchDefence(deal.play, deal.legalCards, measure, Budget{}, starved).has_value());
    // a decision whose turn is gone
    auto serial = std::atomic<std::uint64_t>{2};
    auto stale = Budget{};
    stale.serial = &serial;
    stale.expected = 1;
    CHECK_FALSE(searchDefence(deal.play, deal.legalCards, measure, stale, limits).has_value());
    // no time left
    auto late = Budget{};
    late.deadline = std::chrono::steady_clock::now() - std::chrono::seconds{1};
    CHECK_FALSE(searchDefence(deal.play, deal.legalCards, measure, late, limits).has_value());
    // so the card comes from the samples, and is a legal one
    const auto fellBack = defenceStats.fellBack;
    tuning.defenceNodes = 1;
    auto samples = Budget{};
    samples.maxSamples = 6;
    samples.minSamples = 6;
    const auto card = chooseDefendingCard(deal.play, deal.legalCards, samples, 4);
    CHECK((deal.legalCards & bit(card)) != 0);
    CHECK(defenceStats.fellBack == fellBack + 1);
    // and with the early defence off, nothing is searched at all
    tuning.defenceLevels = 0;
    const auto asked = defenceStats.asked;
    CHECK((deal.legalCards & bit(chooseDefendingCard(deal.play, deal.legalCards, samples, 4))) != 0);
    CHECK(defenceStats.asked == asked);
}

TEST_CASE("the odds of an open defence come from the search that plays the card", "[bot][odds][defence]")
{
    const auto scope = TuningScope{};
    tuning.defenceLevels = 2;
    auto tried = 0;
    for (auto seed = 1; seed <= 40 and tried < 3; ++seed) {
        const auto state = playedMisere(static_cast<std::uint64_t>(seed), 3);
        if (not state) { continue; }
        auto turn = makeTurn(*state, 3);
        turn.samples = 40;
        const auto before = defenceStats.found;
        const auto odds = evaluateDecisionOdds(turn);
        if (defenceStats.found == before) { continue; } // too few layouts left to search in this deal
        CHECK(odds.options_size() == count(turn.legal));
        CHECK(std::ranges::any_of(odds.options(), [](const auto& option) { return option.best(); }));
        ++tried;
    }
    CHECK(tried > 0);
}

// What the search changes and what it costs, for choosing its limits: PREF_DEFENCE_DEALS deals of each size, at each
// level, in an optimized build. Prints the time, the solver nodes, the levels finished, and how many cards the policy
// changes against the plain estimate.
TEST_CASE("the early defence: what it changes and what it costs", "[.defence-bench]")
{
    const auto* text = std::getenv("PREF_DEFENCE_DEALS");
    const auto deals = text == nullptr ? 20 : std::max(1, std::atoi(text));
    for (const auto misere : {true, false}) {
        const auto contract = misere ? Contract{.level = Miser, .trump = NoSuit} : Contract{.level = 6, .trump = 0};
        const auto measure = countMeasure(misere);
        for (const auto size : {6, 8, 10}) {
            for (const auto levels : {1, 2, 3}) {
                auto limits = unboundedLimits(levels);
                limits.topCards = 3;
                limits.nodes = 50'000'000;
                auto finished = 0;
                auto changed = 0;
                auto nodes = std::uint64_t{};
                const auto started = std::chrono::steady_clock::now();
                for (auto seed = 1; seed <= deals; ++seed) {
                    const auto deal = openDeal(static_cast<std::uint64_t>(seed), size, contract);
                    const auto plain = searchDefence(deal.play, deal.legalCards, measure, Budget{}, unboundedLimits(1));
                    const auto policy = searchDefence(deal.play, deal.legalCards, measure, Budget{}, limits);
                    if (not plain or not policy) { continue; }
                    finished += policy->levels == levels ? 1 : 0;
                    changed += policy->best() != plain->best() ? 1 : 0;
                    nodes += policy->nodes;
                }
                const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                fmt::print(
                    "defence-bench: {} {} cards, level {}: {} of {} finished, {} cards changed, {} nodes, {:.2f} s\n",
                    misere ? "misère" : "six spades",
                    size,
                    levels,
                    finished,
                    deals,
                    changed,
                    nodes,
                    seconds);
            }
        }
    }
}

} // namespace pref
