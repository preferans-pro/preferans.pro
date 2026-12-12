// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The arena of the practice bots: whole deals played by the rules of the server, the bots against a simpler reference
// bot, or among themselves. The arena tests themselves are hidden and run by hand ([.arena], [.arena-self]).

#include "bot_reference.hpp"
#include "bot_turn.hpp"
#include "common/common.hpp"
#include "server.hpp"

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <numeric>
#include <random>
#include <ranges>
#include <string>
#include <vector>

namespace pref {
namespace {

using namespace bot;

template<typename Method>
[[nodiscard]] auto as(const Message& msg) -> Method
{
    auto result = makeMethod<Method>(msg);
    REQUIRE(result);
    return *result;
}

} // namespace

// The arena: the bots against a simpler reference bot (`bot_reference.hpp`), on the same deals. Every deal is played
// twice for each seat: with the bot in that seat and reference bots in the others, and with reference bots in all
// three; what the seat gains is what the bot is worth more. Run it in an optimized build:
//   PREF_ARENA_DEALS=200 PREF_ARENA_SAMPLES=60 ./build-bench-server/bin/test_server "[.arena]"
namespace {

using Engine = std::function<Message(const DealState&, std::uint64_t)>;

[[nodiscard]] auto botEngine(const int samples) -> Engine
{
    return [samples](const DealState& state, const std::uint64_t seed) {
        auto turn = makeTurn(state, seed);
        turn.samples = samples;
        return decideTurn(turn);
    };
}

// What the reference bot is given: what a seat sees of the deal, in its own terms
[[nodiscard]] auto referenceEngine() -> Engine
{
    return [](const DealState& state, const std::uint64_t seed) {
        auto turn = reference_bot::Turn{};
        turn.stage = state.stage;
        turn.playerId = state.ids[static_cast<std::size_t>(state.toMove)];
        const auto& player = state.hands[static_cast<std::size_t>(state.toMove)];
        turn.hand = toNames(player);
        turn.ownBid = state.bids[static_cast<std::size_t>(state.toMove)];
        turn.minBid = state.minBid;
        turn.bids.assign(state.bids.begin(), state.bids.end());
        turn.trustCheck = state.trustCheck;
        auto& pos = turn.position;
        pos.passGame = state.isAllPass;
        const auto declarer = state.isAllPass ? -1 : declarerOf(state);
        const auto contract = declarer < 0 ? Contract{} : parseContract(state.bids[static_cast<std::size_t>(declarer)]);
        pos.trump = contract.trump >= 0 ? std::string{SuitNames[static_cast<std::size_t>(contract.trump)]} : "";
        if (declarer >= 0) {
            turn.contract = state.bids[static_cast<std::size_t>(declarer)];
            pos.miser = contract.level == Miser;
        }
        pos.forehand = state.forehand;
        const auto open = std::ranges::any_of(state.howToPlay, [](const auto& c) { return c == PREF_OPENLY; });
        const auto forcedOpen = state.stage == GameStage::PLAYING
            and declarer >= 0
            and (contract.level == Miser or contract.level == 10)
            and not state.isDeclarerFirstMiserTurn;
        for (auto s = 0uz; s < Seats; ++s) {
            if (static_cast<int>(s) == state.toMove) { pos.turn = static_cast<int>(s); }
            if (static_cast<int>(s) == declarer) { pos.declarer = static_cast<int>(s); }
            pos.handSizes[s] = count(state.hands[s]);
            pos.tricksTaken[s] = state.tricksTaken[s];
            const auto openDefender = (open or forcedOpen) and state.bids[s] == PREF_PASS;
            if (static_cast<int>(s) == state.controller or static_cast<int>(s) == state.toMove or openDefender) {
                pos.visibleHands[s] = toNames(state.hands[s]);
            }
        }
        const auto shown = voids(state, contract.trump);
        for (auto s = 0uz; s < Seats; ++s) {
            for (auto suit = 0; suit < 4; ++suit) {
                if ((shown[s] & suitCards(suit)) != 0) { pos.voidSuits[s] |= 1U << static_cast<unsigned>(suit); }
            }
        }
        for (const auto& trick : state.history) {
            for (const auto& c : trick) { pos.unavailable.push_back(decode(c.card)); }
        }
        for (const auto& c : state.trick) { pos.trick.push_back(decode(c.card)); }
        if (state.talonCard >= 0) {
            pos.leadSuit = SuitNames[static_cast<std::size_t>(suitOf(state.talonCard))];
            pos.unavailable.push_back(decode(state.talonCard));
        } else if (not state.trick.empty()) {
            pos.leadSuit = SuitNames[static_cast<std::size_t>(suitOf(state.trick.front().card))];
        }
        if (declarer >= 0 and state.controller == declarer) {
            for (const auto& card : toNames(state.discarded)) { pos.unavailable.push_back(card); }
        }
        turn.legal = reference_bot::legalCards(turn.hand, pos.leadSuit, pos.trump);
        turn.seed = seed;
        return reference_bot::decideTurn(turn);
    };
}

struct DealResult {
    std::array<double, Seats> values{};
    std::array<int, Seats> illegal{}; // decisions the rules refused, replaced
    std::string contract; // what was played
};

// One deal, from its cards to its score, by the rules of the server (`calculateDealScore`, `calculateFinalResult`)
[[nodiscard]] auto playDeal(
    const std::array<Engine, Seats>& engines,
    const std::array<Cards, Seats>& dealt,
    const Cards talon,
    const int forehand,
    const std::uint64_t seed) -> DealResult
{
    auto result = DealResult{};
    auto state = DealState{};
    state.ids = {"s0", "s1", "s2"};
    state.hands = dealt;
    state.talon = talon;
    state.forehand = forehand;
    state.minBid = PREF_SIX;
    state.howToPlay = {"", "", ""};
    auto step = std::uint64_t{};
    const auto ask = [&](const int seat, const int controller, const GameStage stage) {
        state.stage = stage;
        state.toMove = seat;
        state.controller = controller;
        return engines[static_cast<std::size_t>(controller)](state, seed * 1000 + ++step);
    };
    const auto ids = state.ids;
    auto sheet = ScoreSheet{};
    const auto settle = [&] {
        for (const auto& id : ids) { sheet[id]; }
        const auto final = calculateFinalResult(makeFinalScore(sheet));
        for (auto s = 0uz; s < Seats; ++s) { result.values[s] = final.at(ids[s]); }
    };
    const auto writeScore = [&](const DealScore& score) {
        for (const auto& [id, entry] : score) {
            sheet[id].dump.push_back(entry.dump);
            sheet[id].pool.push_back(entry.pool);
            for (const auto& [to, whists] : entry.whists) { sheet[id].whists[to].push_back(whists); }
        }
    };

    // the bidding, from forehand round the table, until one is left with a bid or everybody has passed
    auto topRank = -1;
    auto passed = std::array<bool, Seats>{};
    for (auto seat = forehand, asked = 0; asked < 90; seat = (seat + 1) % Seats) {
        const auto active = std::ranges::count(passed, false);
        if (active == 0 or (active == 1 and topRank >= 0)) { break; }
        if (passed[static_cast<std::size_t>(seat)]) { continue; }
        ++asked;
        auto bid = std::string{as<Bidding>(ask(seat, seat, GameStage::BIDDING)).bid()};
        const auto& own = state.bids[static_cast<std::size_t>(seat)];
        auto opponentHighest = -1;
        for (auto s = 0uz; s < Seats; ++s) {
            if (s != static_cast<std::size_t>(seat)) {
                opponentHighest = std::max(opponentHighest, bidRank(state.bids[s]));
            }
        }
        const auto floor = bidding::auctionFloor(state.minBid, own, opponentHighest, seat == forehand);
        const auto valid = bid == PREF_PASS or (bidRank(bid) > floor and bidding::mayName(bid, own, false));
        if (not valid) {
            ++result.illegal[static_cast<std::size_t>(seat)];
            bid = PREF_PASS;
        }
        state.bids[static_cast<std::size_t>(seat)] = bid;
        if (bid == PREF_PASS) {
            passed[static_cast<std::size_t>(seat)] = true;
        } else {
            topRank = std::max(topRank, bidRank(bid));
        }
    }
    const auto declarer = topRank < 0 ? -1 : declarerOf(state);

    auto contract = Contract{};
    if (declarer >= 0) {
        const auto d = static_cast<std::size_t>(declarer);
        const auto won = state.bids[d];
        const auto without = won.contains(PREF_WT);
        if (not without) {
            state.hands[d] |= talon;
            state.isTalonShown = true;
        }
        const auto discard
            = as<DiscardTalon>(ask(declarer, declarer, without ? GameStage::WITHOUT_TALON : GameStage::TALON_PICKING));
        auto discarded = toCards(discard.cards());
        if (discard.bid() == PREF_PASS and not without and won != PREF_MISER) {
            // down three: the contract is given up
            const auto level = parseContract(won).level;
            auto whisters = std::vector<Whister>{};
            for (auto s = 0uz; s < Seats; ++s) {
                if (s != d) { whisters.push_back({ids[s], WhistingChoice::Pass, 0}); }
            }
            writeScore(
                calculateDealScore(sheet, {ids[d], static_cast<ContractLevel>(level - 6), level - 3, true}, whisters));
            settle();
            result.contract = won + " down three";
            return result;
        }
        auto final = std::string{discard.bid()};
        if (discard.cards_size() != (without ? 0 : 2)
            or count(discarded) != (without ? 0 : 2)
            or (discarded & ~state.hands[d]) != 0
            or not bidding::mayName(final, won, true)) {
            ++result.illegal[d];
            discarded = without ? 0 : talon;
            final = won == PREF_NINE_WT ? PREF_NINE PREF_SPADE : won;
        }
        state.hands[d] &= ~discarded;
        state.discarded = discarded;
        state.bids[d] = final;
        contract = parseContract(final);
        result.contract = final;

        // the whisting
        const auto first = (declarer + 1) % Seats;
        const auto second = (declarer + 2) % Seats;
        if (final == PREF_SIX PREF_SPADE) { // Stalingrad: both whist
            state.whisting[static_cast<std::size_t>(first)] = state.whisting[static_cast<std::size_t>(second)]
                = PREF_WHIST;
        } else {
            for (const auto w : {first, second}) {
                const auto canHalf = w == second
                    and (contract.level == 6 or contract.level == 7)
                    and state.whisting[static_cast<std::size_t>(first)] == PREF_PASS;
                state.canHalfWhist = canHalf;
                const auto decision = as<Whisting>(ask(w, w, GameStage::WHISTING));
                const auto choice = decision.choice();
                if (choice != PREF_WHIST and choice != PREF_PASS and not(canHalf and choice == PREF_HALF_WHIST)) {
                    ++result.illegal[static_cast<std::size_t>(w)];
                    state.whisting[static_cast<std::size_t>(w)] = PREF_PASS;
                } else {
                    state.whisting[static_cast<std::size_t>(w)] = choice;
                }
            }
            state.canHalfWhist = false;
            auto& firstChoice = state.whisting[static_cast<std::size_t>(first)];
            auto& secondChoice = state.whisting[static_cast<std::size_t>(second)];
            if (secondChoice == PREF_HALF_WHIST) {
                const auto response = as<Whisting>(ask(first, first, GameStage::WHISTING));
                if (response.choice() == PREF_WHIST) {
                    firstChoice = PREF_WHIST;
                    secondChoice = PREF_PASS;
                } else if (response.choice() != PREF_PASS) {
                    ++result.illegal[static_cast<std::size_t>(first)];
                }
            } else if (
                (contract.level == Miser or contract.level == 10)
                and firstChoice == PREF_PASS
                and secondChoice == PREF_PASS) {
                state.trustCheck = true;
                firstChoice.clear();
                const auto response = as<Whisting>(ask(first, first, GameStage::WHISTING));
                firstChoice = response.choice() == PREF_WHIST ? PREF_WHIST : PREF_PASS;
                if (response.choice() != PREF_WHIST and response.choice() != PREF_PASS) {
                    ++result.illegal[static_cast<std::size_t>(first)];
                }
                state.trustCheck = false;
            }
        }
        const auto whists = [&](const int s) { return state.whisting[static_cast<std::size_t>(s)] == PREF_WHIST; };
        if (not whists(first) and not whists(second)) {
            // Nobody plays: the contract counts as made, with a half-whist if taken.
            auto whisters = std::vector<Whister>{};
            for (const auto w : {first, second}) {
                const auto s = static_cast<std::size_t>(w);
                const auto choice
                    = state.whisting[s] == PREF_HALF_WHIST ? WhistingChoice::HalfWhist : WhistingChoice::Pass;
                whisters.push_back({ids[s], choice, 0});
            }
            const auto level
                = contract.level == Miser ? ContractLevel::Miser : static_cast<ContractLevel>(contract.level - 6);
            writeScore(calculateDealScore(sheet, {ids[d], level, contract.level, false}, whisters));
            settle();
            result.contract += " unplayed";
            return result;
        }
        // one whister decides whether to play openly (a ten is always open)
        if (whists(first) != whists(second) and contract.level != Miser) {
            const auto whister = whists(first) ? first : second;
            const auto choice = contract.level == 10
                ? std::string{PREF_OPENLY}
                : std::string{as<HowToPlay>(ask(whister, whister, GameStage::HOW_TO_PLAY)).choice()};
            state.howToPlay[static_cast<std::size_t>(whister)] = choice;
        }
    } else {
        state.isAllPass = true;
        state.passRound = 1;
        result.contract = "all-pass";
    }

    // the play
    const auto openly = std::ranges::any_of(state.howToPlay, [](const auto& c) { return c == PREF_OPENLY; });
    state.isDeclarerFirstMiserTurn = contract.level == Miser and declarer == forehand;
    auto leader = forehand;
    for (auto trickNo = 0; trickNo < bot::Tricks; ++trickNo) {
        state.trick.clear();
        state.talonCard = -1;
        if (state.isAllPass and trickNo < 2) {
            const auto order = std::array{lowest(talon), highest(talon)};
            state.talonCard = order[static_cast<std::size_t>(trickNo)];
            leader = forehand;
        } else if (state.isAllPass and trickNo == 2) {
            leader = forehand;
        }
        const auto lead = [&] {
            return state.talonCard >= 0 ? suitOf(state.talonCard)
                : state.trick.empty()   ? NoSuit
                                        : suitOf(state.trick.front().card);
        };
        auto best = -1;
        auto winner = -1;
        for (auto i = 0; i < Seats; ++i) {
            const auto seat = (leader + i) % Seats;
            auto controller = seat;
            if ((openly or (contract.level == Miser and not state.isDeclarerFirstMiserTurn))
                and declarer >= 0
                and seat != declarer
                and not state.whisting[static_cast<std::size_t>(seat)].ends_with(PREF_WHIST)) {
                controller = 3 - seat - declarer; // the active whister plays the passive one's cards
            }
            const auto allowed = legal(state.hands[static_cast<std::size_t>(seat)], lead(), contract.trump);
            auto card = encode(as<PlayCard>(ask(seat, controller, GameStage::PLAYING)).card());
            if (card < 0 or (allowed & bit(card)) == 0) {
                ++result.illegal[static_cast<std::size_t>(controller)];
                card = lowest(allowed);
            }
            state.hands[static_cast<std::size_t>(seat)] &= ~bit(card);
            const auto l = lead() < 0 ? suitOf(card) : lead();
            if (best < 0 or beats(card, best, l, contract.trump)) {
                best = card;
                winner = seat;
            }
            state.trick.push_back({seat, card});
            state.isDeclarerFirstMiserTurn = false;
        }
        auto finished = state.trick;
        if (state.talonCard >= 0) { finished.push_back({-1, state.talonCard}); }
        state.history.push_back(finished);
        ++state.tricksTaken[static_cast<std::size_t>(winner)];
        leader = winner;
    }
    state.trick.clear();
    state.talonCard = -1;

    if (declarer < 0) {
        const auto score = allPassOutcome(1, state.tricksTaken);
        auto entry = DealScore{};
        for (auto s = 0uz; s < Seats; ++s) {
            entry[ids[s]].pool = static_cast<std::int32_t>(score.pool[s]);
            entry[ids[s]].dump = static_cast<std::int32_t>(score.dump[s]);
        }
        writeScore(entry);
    } else {
        auto whisters = std::vector<Whister>{};
        for (auto s = 0; s < Seats; ++s) {
            if (s == declarer) { continue; }
            whisters.push_back(
                {ids[static_cast<std::size_t>(s)],
                 state.whisting[static_cast<std::size_t>(s)] == PREF_WHIST ? WhistingChoice::Whist
                                                                           : WhistingChoice::Pass,
                 state.tricksTaken[static_cast<std::size_t>(s)]});
        }
        writeScore(calculateDealScore(
            sheet,
            {ids[static_cast<std::size_t>(declarer)],
             contract.level == Miser ? ContractLevel::Miser : static_cast<ContractLevel>(contract.level - 6),
             state.tricksTaken[static_cast<std::size_t>(declarer)],
             false},
            whisters));
    }
    settle();
    return result;
}

[[nodiscard]] auto fromEnvironment(const char* name, const int fallback) -> int
{
    const auto* value = std::getenv(name);
    return value == nullptr ? fallback : std::atoi(value);
}

} // namespace

TEST_CASE("the arena plays a deal by the rules", "[bot]")
{
    // a quick game of the arena itself: its deals end, and they are zero-sum
    auto rng = std::mt19937_64{1};
    for (auto n = 0; n < 4; ++n) {
        auto deck = std::vector<int>(32);
        std::iota(deck.begin(), deck.end(), 0);
        std::ranges::shuffle(deck, rng);
        auto hands = std::array<Cards, Seats>{};
        for (auto i = 0uz; i < 30; ++i) { hands[i / 10] |= bit(deck[i]); }
        const auto talon = bit(deck[30]) | bit(deck[31]);
        const auto strong = botEngine(6);
        const auto reference = referenceEngine();
        const auto result = playDeal({strong, reference, strong}, hands, talon, n % 3, static_cast<std::uint64_t>(n));
        INFO(result.contract);
        CHECK(result.illegal == std::array<int, Seats>{});
        CHECK(std::abs(result.values[0] + result.values[1] + result.values[2]) <= 3);
    }
}

// The bots among themselves: what they bid and declare, how often all three pass
//   PREF_ARENA_DEALS=100 PREF_ARENA_SAMPLES=40 ./build-bench-server/bin/test_server "[.arena-self]"
TEST_CASE("the arena: the bots among themselves", "[.arena-self]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto strong = botEngine(fromEnvironment("PREF_ARENA_SAMPLES", 40));
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto contracts = std::map<std::string, int>{};
    auto illegal = 0;
    for (auto n = 0; n < deals; ++n) {
        auto deck = std::vector<int>(32);
        std::iota(deck.begin(), deck.end(), 0);
        std::ranges::shuffle(deck, rng);
        auto hands = std::array<Cards, Seats>{};
        for (auto i = 0uz; i < 30; ++i) { hands[i / 10] |= bit(deck[i]); }
        const auto result = playDeal(
            {strong, strong, strong}, hands, bit(deck[30]) | bit(deck[31]), n % Seats, static_cast<std::uint64_t>(n));
        ++contracts[result.contract];
        illegal += result.illegal[0] + result.illegal[1] + result.illegal[2];
    }
    for (const auto& [contract, times] : contracts) { fmt::print("  {}: {}\n", contract, times); }
    CHECK(illegal == 0);
}

namespace {

// The bot with other judgement calls (`Tuning`) and its own numbers of deals, for a card and for the other decisions
// (the server's time gives a bid far fewer than a card): the calls hold for its decisions only
[[nodiscard]] auto tunedEngine(const int cardSamples, const int otherSamples, const Tuning values) -> Engine
{
    return [cardSamples, otherSamples, values](const DealState& state, const std::uint64_t seed) {
        const auto saved = std::exchange(tuning, values);
        auto turn = makeTurn(state, seed);
        turn.samples = state.stage == GameStage::PLAYING ? cardSamples : otherSamples;
        auto decision = decideTurn(turn);
        tuning = saved;
        return decision;
    };
}

// "withoutMargin=1,whistShift=-0.5": the values that differ from the bot's
[[nodiscard]] auto parseTuning(const std::string_view text) -> Tuning
{
    auto values = Tuning{};
    const auto fields = std::array<std::pair<std::string_view, double Tuning::*>, 6>{{
        {"withoutMargin", &Tuning::withoutMargin},
        {"allPassChance", &Tuning::allPassChance},
        {"bidSlack", &Tuning::bidSlack},
        {"declarerSlack", &Tuning::declarerSlack},
        {"whistShift", &Tuning::whistShift},
        {"miserExact", &Tuning::miserExact},
    }};
    for (const auto part : text | std::views::split(',')) {
        const auto item = std::string_view{part.begin(), part.end()};
        const auto eq = item.find('=');
        if (eq == std::string_view::npos) { continue; }
        const auto name = item.substr(0, eq);
        const auto field = std::ranges::find(fields, name, &std::pair<std::string_view, double Tuning::*>::first);
        REQUIRE(field != fields.end());
        values.*(field->second) = std::stod(std::string{item.substr(eq + 1)});
    }
    return values;
}

} // namespace

// A variant of the bot against the bot itself, on the same deals: what the variant is worth more, per deal (the three
// seats of a deal averaged, so that the error is of the deals). For instance:
/*
    PREF_TUNE="whistShift=0.5" PREF_ARENA_SAMPLES=24 PREF_ARENA_DEALS=200 \
        ./build-bench-server/bin/test_server "[.arena-tune]"
*/
// PREF_ARENA_SAMPLES is the variant's deals for a card, PREF_ARENA_DECISION_SAMPLES for the other decisions (as many
// by default); PREF_ARENA_BASE_SAMPLES and PREF_ARENA_BASE_DECISION_SAMPLES are those of the bot it is measured against
// (the variant's by default).
TEST_CASE("the arena: a variant of the bot against the bot", "[.arena-tune]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto samples = fromEnvironment("PREF_ARENA_SAMPLES", 24);
    const auto decisionSamples = fromEnvironment("PREF_ARENA_DECISION_SAMPLES", samples);
    const auto baseSamples = fromEnvironment("PREF_ARENA_BASE_SAMPLES", samples);
    const auto baseDecisionSamples = fromEnvironment("PREF_ARENA_BASE_DECISION_SAMPLES", baseSamples);
    const auto* text = std::getenv("PREF_TUNE");
    const auto variant = tunedEngine(samples, decisionSamples, parseTuning(text == nullptr ? "" : text));
    const auto base = tunedEngine(baseSamples, baseDecisionSamples, Tuning{});
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto gains = std::vector<double>{};
    auto changed = 0;
    auto illegal = 0;
    const auto started = std::chrono::steady_clock::now();
    for (auto n = 0; n < deals; ++n) {
        auto deck = std::vector<int>(32);
        std::iota(deck.begin(), deck.end(), 0);
        std::ranges::shuffle(deck, rng);
        auto hands = std::array<Cards, Seats>{};
        for (auto i = 0uz; i < 30; ++i) { hands[i / 10] |= bit(deck[i]); }
        const auto talon = bit(deck[30]) | bit(deck[31]);
        const auto forehand = n % Seats;
        const auto seed = static_cast<std::uint64_t>(n);
        const auto reference = playDeal({base, base, base}, hands, talon, forehand, seed);
        auto gain = 0.0;
        for (auto s = 0uz; s < Seats; ++s) {
            auto engines = std::array<Engine, Seats>{base, base, base};
            engines[s] = variant;
            const auto result = playDeal(engines, hands, talon, forehand, seed);
            gain += result.values[s] - reference.values[s];
            changed += result.contract != reference.contract ? 1 : 0;
            illegal += result.illegal[s];
        }
        gains.push_back(gain / Seats);
    }
    const auto mean = std::accumulate(gains.begin(), gains.end(), 0.0) / static_cast<double>(std::size(gains));
    auto variance = 0.0;
    for (const auto g : gains) { variance += (g - mean) * (g - mean); }
    variance /= static_cast<double>(std::max<std::size_t>(1, std::size(gains) - 1));
    const auto error = std::sqrt(variance / static_cast<double>(std::size(gains)));
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    fmt::print(
        "arena-tune: [{}] {}/{} samples vs {}/{}: {:+.3f} whists a deal (standard error {:.3f}), {} deals, {} of {} "
        "seat "
        "games with another contract, {} illegal, {:.0f} s\n",
        text == nullptr ? "" : text,
        samples,
        decisionSamples,
        baseSamples,
        baseDecisionSamples,
        mean,
        error,
        deals,
        changed,
        deals * Seats,
        illegal,
        seconds);
    CHECK(illegal == 0);
}

TEST_CASE("the arena: the bots against the reference bot", "[.arena]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto samples = fromEnvironment("PREF_ARENA_SAMPLES", 40);
    const auto strong = botEngine(samples);
    const auto reference = referenceEngine();
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto gains = std::vector<double>{};
    auto illegal = 0;
    auto contracts = std::map<std::string, int>{};
    const auto started = std::chrono::steady_clock::now();
    for (auto n = 0; n < deals; ++n) {
        auto deck = std::vector<int>(32);
        std::iota(deck.begin(), deck.end(), 0);
        std::ranges::shuffle(deck, rng);
        auto hands = std::array<Cards, Seats>{};
        for (auto i = 0uz; i < 30; ++i) { hands[i / 10] |= bit(deck[i]); }
        const auto talon = bit(deck[30]) | bit(deck[31]);
        const auto forehand = n % Seats;
        const auto seed = static_cast<std::uint64_t>(n);
        const auto base = playDeal({reference, reference, reference}, hands, talon, forehand, seed);
        for (auto s = 0uz; s < Seats; ++s) {
            auto engines = std::array<Engine, Seats>{reference, reference, reference};
            engines[s] = strong;
            const auto result = playDeal(engines, hands, talon, forehand, seed);
            gains.push_back(result.values[s] - base.values[s]);
            illegal += result.illegal[s];
            ++contracts[result.contract.substr(0, result.contract.find(' '))];
        }
    }
    const auto mean = std::accumulate(gains.begin(), gains.end(), 0.0) / static_cast<double>(std::size(gains));
    auto variance = 0.0;
    for (const auto g : gains) { variance += (g - mean) * (g - mean); }
    variance /= static_cast<double>(std::size(gains) - 1);
    const auto error = std::sqrt(variance / static_cast<double>(std::size(gains)));
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    fmt::print(
        "arena: {} deals x 3 seats, {} samples: the bot gains {:+.2f} whists a deal over the reference (standard error "
        "{:.2f}), "
        "{} illegal decisions, {:.0f} s\n",
        deals,
        samples,
        mean,
        error,
        illegal,
        seconds);
    for (const auto& [contract, times] : contracts) { fmt::print("  {}: {}\n", contract, times); }
    CHECK(illegal == 0);
}

} // namespace pref
