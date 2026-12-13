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
        for (auto s = 0uz; s < Seats; ++s) {
            if (static_cast<int>(s) != declarer) { whisters.push_back({ids[s], serverChoice(whist[s]), tricks[s]}); }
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

TEST_CASE("the claims of the bots weigh the layouts, and are observable", "[bot]")
{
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

TEST_CASE("bot declarer offers require a made contract or a sweep of the remaining tricks", "[bot]")
{
    auto play = Play{};
    play.stakes.declarer = 1;
    play.stakes.contract.level = 7;
    play.position.trickNo = 7;
    play.taken = {1, 5, 1};
    CHECK(declarerOfferIsAllowed(play, {1, 2, 0})); // exactly seven
    CHECK_FALSE(declarerOfferIsAllowed(play, {1, 1, 1})); // six, with defenders still taking tricks

    play.stakes.contract.level = 9;
    CHECK(declarerOfferIsAllowed(play, {0, 3, 0})); // eight, but all remaining tricks go to the bot
    CHECK_FALSE(declarerOfferIsAllowed(play, {1, 2, 0}));

    play.stakes.contract.level = Miser;
    play.taken = {4, 0, 3};
    CHECK(declarerOfferIsAllowed(play, {1, 0, 2}));
    CHECK_FALSE(declarerOfferIsAllowed(play, {1, 1, 1}));
    play.taken = {4, 1, 2};
    CHECK(declarerOfferIsAllowed(play, {1, 0, 2})); // already caught, but all remaining tricks go to defenders
    CHECK_FALSE(declarerOfferIsAllowed(play, {1, 1, 1}));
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

TEST_CASE("bot defender offers require meeting the defense goal or sweeping the remainder", "[bot]")
{
    auto play = Play{};
    play.stakes.declarer = 0;
    play.stakes.contract.level = 7;
    play.position.trickNo = 7;
    play.taken = {6, 1, 0};
    CHECK(defenderOfferIsAllowed(play, {2, 1, 0})); // 1 + 1 == 2, whist obligation met

    play.taken = {7, 0, 0};
    CHECK(defenderOfferIsAllowed(play, {1, 1, 1})); // 2 tricks meet the whist obligation
    CHECK_FALSE(defenderOfferIsAllowed(play, {2, 1, 0})); // 1 < 2 and not a sweep

    play.position.trickNo = 8;
    CHECK(defenderOfferIsAllowed(play, {0, 2, 0})); // clean sweep of all remaining tricks

    play.stakes.contract.level = 10;
    play.position.trickNo = 7;
    play.taken = {7, 0, 0};
    CHECK(defenderOfferIsAllowed(play, {2, 1, 0})); // breaks ten
    CHECK_FALSE(defenderOfferIsAllowed(play, {3, 0, 0})); // ten is made

    play.stakes.contract.level = Miser;
    play.taken = {0, 4, 3};
    CHECK_FALSE(defenderOfferIsAllowed(play, {0, 2, 1})); // clean misère
    CHECK(defenderOfferIsAllowed(play, {1, 1, 1})); // catches declarer
    play.taken = {1, 3, 3};
    CHECK(defenderOfferIsAllowed(play, {0, 2, 1})); // already caught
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

} // namespace pref
