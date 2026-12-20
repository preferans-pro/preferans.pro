// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The arena of the practice bots: whole deals played by the rules of the server, the bots against a simpler reference
// bot, or among themselves. The arena tests themselves are hidden and run by hand ([.arena], [.arena-self]).

#include "bot_offer.hpp"
#include "bot_reference.hpp"
#include "bot_turn.hpp"
#include "common/common.hpp"
#include "frozen_bot.hpp"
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
#include <optional>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace pref {
namespace {

using namespace bot;

// What an answer holds when it is a `Method` of the player `expectedId`, as the server takes it: the envelope names the
// method, the payload parses, and the player is the one whose turn it is (a bot that plays a passive hand's card
// answers for the hand's owner, whose id the message carries). Anything else is a refused answer: an empty `Method` and
// false.
template<typename Method>
[[nodiscard]] auto read(const Message& msg, const std::string_view expectedId) -> std::pair<Method, bool>
{
    if (msg.method() != methodName<Method>()) { return {Method{}, false}; }
    auto result = makeMethod<Method>(msg);
    if (not result or result->player_id() != expectedId) { return {Method{}, false}; }
    return {*result, true};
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

// A deal as it is dealt: the hands, and the two talon cards in the order they lie. The order matters: an all-pass deal
// leads the first talon card in the first trick and the second in the next (`Table::talon.cards`, as the server does),
// so every path of the arena keeps it, never the cards of the talon as a set.
struct Dealt {
    std::array<Cards, Seats> hands{};
    std::array<int, 2> talon{};

    [[nodiscard]] auto talonCards() const -> Cards
    { return bit(talon[0]) | bit(talon[1]); }
};

[[nodiscard]] auto dealCards(std::mt19937_64& rng) -> Dealt
{
    auto deck = std::vector<int>(32);
    std::iota(deck.begin(), deck.end(), 0);
    std::ranges::shuffle(deck, rng);
    auto deal = Dealt{};
    for (auto i = 0uz; i < 30; ++i) { deal.hands[i / 10] |= bit(deck[i]); }
    deal.talon = {deck[30], deck[31]};
    return deal;
}

// A hand that might be played as a misère: a 7 or an 8 in every suit it holds, and no more than three cards above
// the ten. Not a sure one: the scenarios below want the decisions that are close.
[[nodiscard]] auto looksLikeMiser(const Cards hand) -> bool
{
    auto high = 0;
    for (auto suit = 0; suit < 4; ++suit) {
        const auto cards = hand & suitCards(suit);
        if (cards == 0) { continue; }
        if ((cards & (bit(suit * 8) | bit(suit * 8 + 1))) == 0) { return false; }
        for (auto rank = 4; rank < 8; ++rank) { high += (cards & bit(suit * 8 + rank)) != 0 ? 1 : 0; }
    }
    return high <= 3;
}

[[nodiscard]] auto bestStrength(const Cards hand) -> double
{
    auto best = 0.0;
    for (const auto trump : Trumps) { best = std::max(best, strength(hand, trump)); }
    return best;
}

// The deals of a scenario of the auction at its top, with forehand as given: "nine-miser" (forehand has the cards for a
// nine, the next seat a misère, whose ordinary misère the nine has outbid), "miserwt-nine" (forehand a misère, which
// it names without the talon, the next seat a nine) and "misere" (forehand a misère, which it names: the others outbid
// it or catch it) and "eight" (forehand the cards for about a nine, who names eight spades: the defenders' whists of
// an eight or nine), "nine" (the cards for about a ten, who names nine spades). Other scenarios take any deal.
[[nodiscard]] auto scenarioDeal(std::mt19937_64& rng, const std::string_view scenario, const int forehand) -> Dealt
{
    const auto first = static_cast<std::size_t>(forehand);
    const auto next = static_cast<std::size_t>((forehand + 1) % Seats);
    for (auto tries = 0; tries < 1'000'000; ++tries) {
        auto deal = dealCards(rng);
        if (scenario == "nine-miser") {
            if (bestStrength(deal.hands[first]) >= 7.0 and looksLikeMiser(deal.hands[next])) { return deal; }
        } else if (scenario == "eight") {
            if (bestStrength(deal.hands[first]) >= 7.0) { return deal; }
        } else if (scenario == "nine") {
            if (bestStrength(deal.hands[first]) >= 8.0) { return deal; }
        } else if (scenario == "misere") {
            if (looksLikeMiser(deal.hands[first])) { return deal; }
        } else if (scenario == "miserwt-nine") {
            if (looksLikeMiser(deal.hands[first]) and bestStrength(deal.hands[next]) >= 7.0) { return deal; }
        } else {
            return deal;
        }
    }
    FAIL("no deal of the scenario " << scenario);
    return {};
}

// The kinds of decision, which the arena counts apart
enum class Kind : std::size_t { Bid, Discard, Whist, How, Card };
inline constexpr auto Kinds = 5uz;
inline constexpr auto KindNames = std::array<std::string_view, Kinds>{"bid", "discard", "whist", "how", "card"};

[[nodiscard]] auto kindOf(const GameStage stage) -> Kind
{
    if (stage == GameStage::BIDDING) { return Kind::Bid; }
    if (stage == GameStage::TALON_PICKING or stage == GameStage::WITHOUT_TALON) { return Kind::Discard; }
    if (stage == GameStage::WHISTING) { return Kind::Whist; }
    if (stage == GameStage::HOW_TO_PLAY) { return Kind::How; }
    return Kind::Card;
}

// How long the server lets a bot think: half a second for a card, a second and a half for the others (`decideTurn`)
[[nodiscard]] constexpr auto limitMs(const Kind kind) -> double
{ return kind == Kind::Card ? 500.0 : 1500.0; }

// The latest a decision may end by any deadline it can have. A bid may be given a second more (a misère that isn't
// certain: `decideTurn` extends its deadline when it estimates one), which the arena can't see from outside, so a bid
// that took longer than the nominal limit but within this one isn't called an overrun of its deadline.
[[nodiscard]] constexpr auto latestMs(const Kind kind) -> double
{ return kind == Kind::Bid ? limitMs(kind) + 1000.0 : limitMs(kind); }

// One decision of a deal, in the order they were taken
struct Decision {
    int controller{}; // the seat whose engine decided
    Kind kind{};
    std::string action; // what was played: the engine's answer, or what the rules made of it when they refused it
    bool illegal{};
    double ms{}; // the time the engine took
};

struct DealResult {
    std::array<double, Seats> values{};
    std::array<int, Seats> illegal{}; // decisions the rules refused, replaced; by the seat of the engine
    std::string contract; // what was played
    std::vector<Decision> decisions;
    std::vector<int> talonLead; // the talon cards of an all-pass deal in the order they were led
    int declarer{-1};
    bool made{};
    bool downThree{};
    // the answers of the defenders of a contract of six to nine, with the strength of their hands in its trump: what
    // the bots' guess of another's whist (`wouldWhist`) can be measured against
    struct WhistAnswer {
        int level{};
        int turn{}; // 0: the first to answer, 1: the second, 2: the first again after a half-whist
        std::string partner; // the other defender's answer before this one, if any
        double strength{};
        std::string choice;
    };
    std::vector<WhistAnswer> whistAnswers;
    // the declarer's tricks of a contract of six to ten as the solver, which sees every hand, foresees them when the
    // play starts, and as they are taken: the cost of a defence that can't see as much (two whisters, or one playing
    // closed)
    struct PlayGap {
        int level{};
        std::string mode; // "two closed", "one open", "one closed"
        int perfect{};
        int taken{};
    };
    std::optional<PlayGap> playGap;
};

// Synthetic, legal auction prefixes; passRound is the round already completed before this deal.
struct ArenaStart {
    int passRound{};
    std::string scenario{"opening"};
};

// One deal, from its cards to its score, by the rules of the server (`calculateDealScore`, `calculateFinalResult`)
[[nodiscard]] auto playDeal(
    const std::array<Engine, Seats>& engines,
    const Dealt& deal,
    const int forehand,
    const std::uint64_t seed,
    const ArenaStart& start = {}) -> DealResult
{
    auto result = DealResult{};
    const auto dealt = deal.hands;
    const auto talon = deal.talonCards();
    auto state = DealState{};
    state.ids = {"s0", "s1", "s2"};
    state.hands = dealt;
    state.talon = talon;
    state.forehand = forehand;
    auto passGame = PassGame{};
    passGame.round = start.passRound;
    state.passRound = start.passRound;
    state.minBid = passGame.minBid();
    state.howToPlay = {"", "", ""};
    auto step = std::uint64_t{};
    auto lastMs = 0.0;
    const auto ask = [&](const int seat, const int controller, const GameStage stage) {
        state.stage = stage;
        state.toMove = seat;
        state.controller = controller;
        const auto started = std::chrono::steady_clock::now();
        auto message = engines[static_cast<std::size_t>(controller)](state, seed * 1000 + ++step);
        lastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        return message;
    };
    // what was played of the answer just asked for
    const auto note = [&](const int controller, const GameStage stage, std::string action, const bool illegal) {
        if (illegal) { ++result.illegal[static_cast<std::size_t>(controller)]; }
        result.decisions.push_back({controller, kindOf(stage), std::move(action), illegal, lastMs});
    };
    const auto idOf = [&](const int seat) -> const std::string& { return state.ids[static_cast<std::size_t>(seat)]; };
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
    auto firstSeat = forehand;
    if (start.scenario == "nine-miser"
        or start.scenario == "miserwt-nine"
        or start.scenario == "misere"
        or start.scenario == "eight"
        or start.scenario == "nine") {
        const auto bid = start.scenario == "nine-miser" ? std::string{PREF_NINE PREF_SPADE}
            : start.scenario == "misere"                ? std::string{PREF_MISER}
            : start.scenario == "eight"                 ? std::string{PREF_EIGHT PREF_SPADE}
            : start.scenario == "nine"                  ? std::string{PREF_NINE PREF_SPADE}
                                                        : std::string{PREF_MISER_WT};
        state.bids[static_cast<std::size_t>(forehand)] = bid;
        topRank = bidRank(bid);
        firstSeat = (forehand + 1) % Seats;
    }
    if (start.scenario == "contested" or start.scenario == "forehand") {
        state.bids[static_cast<std::size_t>(forehand)] = PREF_SIX PREF_SPADE;
        topRank = bidRank(PREF_SIX PREF_SPADE);
        firstSeat = (forehand + 1) % Seats;
        if (start.scenario == "forehand") {
            state.bids[static_cast<std::size_t>(firstSeat)] = PREF_SIX PREF_CLUB;
            topRank = bidRank(PREF_SIX PREF_CLUB);
            const auto third = (forehand + 2) % Seats;
            state.bids[static_cast<std::size_t>(third)] = PREF_PASS;
            passed[static_cast<std::size_t>(third)] = true;
            firstSeat = forehand;
        }
    }
    for (auto seat = firstSeat, asked = 0; asked < 90; seat = (seat + 1) % Seats) {
        const auto active = std::ranges::count(passed, false);
        if (active == 0 or (active == 1 and topRank >= 0)) { break; }
        if (passed[static_cast<std::size_t>(seat)]) { continue; }
        ++asked;
        const auto [reply, replied] = read<Bidding>(ask(seat, seat, GameStage::BIDDING), idOf(seat));
        auto bid = std::string{reply.bid()};
        const auto& own = state.bids[static_cast<std::size_t>(seat)];
        auto opponentHighest = -1;
        for (auto s = 0uz; s < Seats; ++s) {
            if (s != static_cast<std::size_t>(seat)) {
                opponentHighest = std::max(opponentHighest, bidRank(state.bids[s]));
            }
        }
        const auto floor = bidding::auctionFloor(state.minBid, own, opponentHighest, seat == forehand);
        const auto valid
            = replied and (bid == PREF_PASS or (bidRank(bid) > floor and bidding::mayName(bid, own, false)));
        if (not valid) { bid = PREF_PASS; }
        note(seat, GameStage::BIDDING, bid, not valid);
        state.bids[static_cast<std::size_t>(seat)] = bid;
        if (bid == PREF_PASS) {
            passed[static_cast<std::size_t>(seat)] = true;
        } else {
            topRank = std::max(topRank, bidRank(bid));
        }
    }
    const auto declarer = topRank < 0 ? -1 : declarerOf(state);
    result.declarer = declarer;

    auto contract = Contract{};
    if (declarer >= 0) {
        const auto d = static_cast<std::size_t>(declarer);
        const auto won = state.bids[d];
        const auto without = won.contains(PREF_WT);
        if (not without) {
            state.hands[d] |= talon;
            state.isTalonShown = true;
        }
        const auto discardStage = without ? GameStage::WITHOUT_TALON : GameStage::TALON_PICKING;
        const auto [discard, discardRead] = read<DiscardTalon>(ask(declarer, declarer, discardStage), idOf(declarer));
        auto discarded = toCards(discard.cards());
        if (discard.bid() == PREF_PASS and not without and won != PREF_MISER) {
            // down three: the contract is given up
            note(declarer, discardStage, "down three", false);
            const auto level = parseContract(won).level;
            auto whisters = std::vector<Whister>{};
            for (const auto s : {(d + 1) % Seats, (d + 2) % Seats}) {
                whisters.push_back({ids[s], WhistingChoice::Pass, 0});
            }
            writeScore(
                calculateDealScore(sheet, {ids[d], static_cast<ContractLevel>(level - 6), level - 3, true}, whisters));
            settle();
            result.contract = won + " down three";
            result.downThree = true;
            return result;
        }
        auto final = std::string{discard.bid()};
        const auto badDiscard = not discardRead
            or discard.cards_size() != (without ? 0 : 2)
            or count(discarded) != (without ? 0 : 2)
            or (discarded & ~state.hands[d]) != 0
            or not bidding::mayName(final, won, true);
        if (badDiscard) {
            discarded = without ? 0 : talon;
            final = won == PREF_NINE_WT ? PREF_NINE PREF_SPADE : won;
        }
        note(declarer, discardStage, fmt::format("{} {:08x}", final, discarded), badDiscard);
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
                const auto [decision, decisionRead] = read<Whisting>(ask(w, w, GameStage::WHISTING), idOf(w));
                const auto choice = decision.choice();
                const auto badWhist = not decisionRead
                    or (choice != PREF_WHIST and choice != PREF_PASS and not(canHalf and choice == PREF_HALF_WHIST));
                state.whisting[static_cast<std::size_t>(w)] = badWhist ? std::string{PREF_PASS} : std::string{choice};
                note(w, GameStage::WHISTING, state.whisting[static_cast<std::size_t>(w)], badWhist);
                if (contract.level >= 6 and contract.level <= 9) {
                    result.whistAnswers.push_back(
                        {contract.level,
                         w == first ? 0 : 1,
                         w == first ? std::string{} : state.whisting[static_cast<std::size_t>(first)],
                         strength(state.hands[static_cast<std::size_t>(w)], contract.trump),
                         state.whisting[static_cast<std::size_t>(w)]});
                }
            }
            state.canHalfWhist = false;
            auto& firstChoice = state.whisting[static_cast<std::size_t>(first)];
            auto& secondChoice = state.whisting[static_cast<std::size_t>(second)];
            if (secondChoice == PREF_HALF_WHIST) {
                const auto [response, responseRead]
                    = read<Whisting>(ask(first, first, GameStage::WHISTING), idOf(first));
                const auto badResponse
                    = not responseRead or (response.choice() != PREF_WHIST and response.choice() != PREF_PASS);
                if (response.choice() == PREF_WHIST) {
                    firstChoice = PREF_WHIST;
                    secondChoice = PREF_PASS;
                }
                note(first, GameStage::WHISTING, response.choice() == PREF_WHIST ? PREF_WHIST : PREF_PASS, badResponse);
                result.whistAnswers.push_back(
                    {contract.level,
                     2,
                     std::string{PREF_HALF_WHIST},
                     strength(state.hands[static_cast<std::size_t>(first)], contract.trump),
                     response.choice() == PREF_WHIST ? std::string{PREF_WHIST} : std::string{PREF_PASS}});
            } else if (
                (contract.level == Miser or contract.level == 10)
                and firstChoice == PREF_PASS
                and secondChoice == PREF_PASS) {
                state.trustCheck = true;
                firstChoice.clear();
                const auto [response, responseRead]
                    = read<Whisting>(ask(first, first, GameStage::WHISTING), idOf(first));
                firstChoice = response.choice() == PREF_WHIST ? PREF_WHIST : PREF_PASS;
                note(
                    first,
                    GameStage::WHISTING,
                    firstChoice,
                    not responseRead or (response.choice() != PREF_WHIST and response.choice() != PREF_PASS));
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
            result.made = true;
            return result;
        }
        // one whister decides whether to play openly (a ten is always open)
        if (whists(first) != whists(second) and contract.level != Miser) {
            const auto whister = whists(first) ? first : second;
            auto choice = std::string{PREF_OPENLY};
            if (contract.level != 10) {
                const auto [reply, replied]
                    = read<HowToPlay>(ask(whister, whister, GameStage::HOW_TO_PLAY), idOf(whister));
                choice = std::string{reply.choice()};
                const auto badChoice = not replied or (choice != PREF_OPENLY and choice != "Closed");
                if (badChoice) { choice = "Closed"; }
                note(whister, GameStage::HOW_TO_PLAY, choice, badChoice);
            }
            state.howToPlay[static_cast<std::size_t>(whister)] = choice;
        }
    } else {
        state.isAllPass = true;
        passGame.update();
        state.passRound = passGame.round;
        result.contract = "all-pass";
    }

    // the play
    const auto openly = std::ranges::any_of(state.howToPlay, [](const auto& c) { return c == PREF_OPENLY; });
    if (declarer >= 0 and contract.level >= 6) {
        const auto whisters = std::ranges::count(state.whisting, std::string{PREF_WHIST});
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = state.hands[s]; }
        position.seat = forehand;
        auto solver = Solver{};
        const auto target = 1U << static_cast<unsigned>(declarer);
        solver.reset({.trump = contract.trump, .target = target, .maximizers = target});
        result.playGap = DealResult::PlayGap{
            .level = contract.level,
            .mode = whisters == 2 ? "two closed"
                : openly          ? "one open"
                                  : "one closed",
            .perfect = solver.solve(position)};
    }
    state.isDeclarerFirstMiserTurn = contract.level == Miser and declarer == forehand;
    auto leader = forehand;
    for (auto trickNo = 0; trickNo < bot::Tricks; ++trickNo) {
        state.trick.clear();
        state.talonCard = -1;
        if (state.isAllPass and trickNo < 2) {
            state.talonCard = deal.talon[static_cast<std::size_t>(trickNo)]; // in the order dealt
            result.talonLead.push_back(state.talonCard);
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
            const auto [played, playedRead] = read<PlayCard>(ask(seat, controller, GameStage::PLAYING), idOf(seat));
            auto card = encode(played.card());
            const auto badCard = not playedRead or card < 0 or (allowed & bit(card)) == 0;
            if (badCard) { card = lowest(allowed); }
            note(controller, GameStage::PLAYING, std::to_string(card), badCard);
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
        const auto score = allPassOutcome(state.passRound, state.tricksTaken);
        auto entry = DealScore{};
        for (auto s = 0uz; s < Seats; ++s) {
            entry[ids[s]].pool = static_cast<std::int32_t>(score.pool[s]);
            entry[ids[s]].dump = static_cast<std::int32_t>(score.dump[s]);
        }
        writeScore(entry);
    } else {
        result.made = contract.level == Miser ? state.tricksTaken[static_cast<std::size_t>(declarer)] == 0
                                              : state.tricksTaken[static_cast<std::size_t>(declarer)] >= contract.level;
        if (result.playGap) { result.playGap->taken = state.tricksTaken[static_cast<std::size_t>(declarer)]; }
        auto whisters = std::vector<Whister>{};
        const auto d = static_cast<std::size_t>(declarer);
        for (const auto s : {(d + 1) % Seats, (d + 2) % Seats}) {
            whisters.push_back(
                {ids[s],
                 state.whisting[s] == PREF_WHIST ? WhistingChoice::Whist : WhistingChoice::Pass,
                 state.tricksTaken[s]});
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

[[nodiscard]] auto textFromEnvironment(const char* name, const std::string_view fallback) -> std::string
{
    const auto* value = std::getenv(name);
    return value == nullptr ? std::string{fallback} : std::string{value};
}

// A number that may be left out (the server's time instead of a number of deals)
[[nodiscard]] auto optionalFromEnvironment(const char* name, const std::optional<int> fallback) -> std::optional<int>
{
    const auto* value = std::getenv(name);
    return value == nullptr ? fallback : std::optional{std::atoi(value)};
}

// A mean and its standard error, of values that are independent (one for each deal)
struct Estimate {
    double mean{};
    double error{};
};

[[nodiscard]] auto estimate(const std::vector<double>& values) -> Estimate
{
    if (values.empty()) { return {}; }
    const auto n = static_cast<double>(values.size());
    const auto mean = std::accumulate(values.begin(), values.end(), 0.0) / n;
    auto variance = 0.0;
    for (const auto v : values) { variance += (v - mean) * (v - mean); }
    variance /= std::max(1.0, n - 1);
    return {mean, std::sqrt(variance / n)};
}

// An engine of the arena: the bot of the tree (the candidate) or the frozen control (`frozen_bot.hpp`), with
// `cardSamples` sampled deals for a card and `decisionSamples` for the other decisions, or with the time of the server
// when they are empty; `seedShift` moves its random numbers (an A/A comparison with other numbers measures the noise of
// the sampling).
// The deals of a bid and of a discard (the talon and the declaration), when they differ from the other decisions'
struct StageSamples {
    std::optional<int> bid;
    std::optional<int> discard;
};

[[nodiscard]] auto armEngine(
    const std::string_view which,
    const std::optional<int> cardSamples,
    const std::optional<int> decisionSamples,
    const std::uint64_t seedShift,
    const std::optional<Tuning> policy = std::nullopt,
    const StageSamples stages = {}) -> Engine
{
    const auto isFrozen = which == "frozen";
    REQUIRE((isFrozen or which == "candidate"));
    if (isFrozen and not frozen::Available) {
        FAIL("the frozen control isn't built: configure with -DPREF_ARENA_FROZEN_REV=<commit> (frozen_bot.cmake)");
    }
    REQUIRE_FALSE((isFrozen and policy.has_value()));
    return [isFrozen, cardSamples, decisionSamples, seedShift, policy, stages](
               const DealState& state, const std::uint64_t seed) {
        auto samples = state.stage == GameStage::PLAYING ? cardSamples : decisionSamples;
        if (state.stage == GameStage::BIDDING and stages.bid) { samples = stages.bid; }
        if ((state.stage == GameStage::TALON_PICKING or state.stage == GameStage::WITHOUT_TALON) and stages.discard) {
            samples = stages.discard;
        }
#ifdef PREF_ARENA_FROZEN
        if (isFrozen) { return frozen::decide(state, seed + seedShift, samples); }
#endif
        static_cast<void>(isFrozen);
        struct Restore {
            Tuning saved;
            ~Restore()
            { tuning = saved; }
        };
        const auto restore = Restore{tuning};
        tuning = policy.value_or(Tuning{});
        legacyWhistRules = tuning.legacyWhistRules != 0.0;
        auto turn = makeTurn(state, seed + seedShift);
        turn.samples = samples;
        auto decision = decideTurn(turn);
        legacyWhistRules = false;
        return decision;
    };
}

[[nodiscard]] auto illegalIn(const std::array<int, Seats>& values) -> int
{ return values[0] + values[1] + values[2]; }

// Which control it is (the commit and the hash of its snapshot), for the report
[[nodiscard]] auto frozenIdentity() -> std::string
{
#ifdef PREF_ARENA_FROZEN
    return frozen::identity();
#else
    return "no frozen control built";
#endif
}

} // namespace

TEST_CASE("the arena plays a deal by the rules", "[bot]")
{
    // a quick game of the arena itself: its deals end, and they are zero-sum
    auto rng = std::mt19937_64{1};
    for (auto n = 0; n < 4; ++n) {
        const auto deal = dealCards(rng);
        const auto strong = botEngine(6);
        const auto reference = referenceEngine();
        const auto result = playDeal({strong, reference, strong}, deal, n % 3, static_cast<std::uint64_t>(n));
        INFO(result.contract);
        CHECK(result.illegal == std::array<int, Seats>{});
        CHECK(std::abs(result.values[0] + result.values[1] + result.values[2]) <= 3);
    }
}

// An engine that passes and plays the lowest legal card, with a fault in how it answers: the envelope names another
// method, or the message names another player
enum class Fault { None, Method, Player };

[[nodiscard]] auto passiveEngine(const Fault fault) -> Engine
{
    return [fault](const DealState& state, const std::uint64_t) {
        const auto& id = state.ids[static_cast<std::size_t>(state.toMove)];
        const auto name = fault == Fault::Player ? std::string{"somebody else"} : id;
        auto message = Message{};
        if (state.stage == GameStage::BIDDING) {
            auto msg = Bidding{};
            msg.set_player_id(name);
            msg.set_bid(PREF_PASS);
            message = makeMessage(msg);
        } else {
            const auto lead = state.talonCard >= 0 ? suitOf(state.talonCard)
                : state.trick.empty()              ? NoSuit
                                                   : suitOf(state.trick.front().card);
            auto msg = PlayCard{};
            msg.set_player_id(name);
            msg.set_card(decode(lowest(legal(state.hands[static_cast<std::size_t>(state.toMove)], lead, NoSuit))));
            message = makeMessage(msg);
        }
        if (fault == Fault::Method) { message.set_method("Whisting"); }
        return message;
    };
}

TEST_CASE("the arena refuses an answer of another method or for another player", "[bot]")
{
    auto rng = std::mt19937_64{5};
    const auto deal = dealCards(rng);
    // three bids and thirty cards, each one refused (and replaced by a pass and the lowest legal card)
    for (const auto fault : {Fault::Method, Fault::Player}) {
        const auto engine = passiveEngine(fault);
        const auto result = playDeal({engine, engine, engine}, deal, 0, 1);
        CHECK(illegalIn(result.illegal) == 33);
    }
    const auto engine = passiveEngine(Fault::None);
    CHECK(illegalIn(playDeal({engine, engine, engine}, deal, 0, 1).illegal) == 0);
}

TEST_CASE("the arena leads the talon of an all-pass deal in the order dealt", "[bot]")
{
    const auto passive = passiveEngine(Fault::None);
    // the dealt order against the one by rank, both ways
    for (const auto& talon : {std::array{0, 31}, std::array{31, 0}, std::array{12, 3}}) {
        auto deal = Dealt{};
        deal.talon = talon;
        auto rest = ~deal.talonCards();
        for (auto& hand : deal.hands) {
            for (auto i = 0; i < bot::Tricks; ++i) {
                hand |= bit(lowest(rest));
                rest &= rest - 1;
            }
        }
        const auto result = playDeal({passive, passive, passive}, deal, 1, 1);
        CHECK(result.contract == "all-pass");
        CHECK(result.talonLead == std::vector<int>{talon[0], talon[1]});
        CHECK(result.illegal == std::array<int, Seats>{});
    }
}

TEST_CASE("the arena starts targeted auction and all-pass positions", "[bot]")
{
    auto rng = std::mt19937_64{17};
    const auto deal = dealCards(rng);
    for (const auto scenario : {"contested", "forehand"}) {
        auto seen = std::optional<DealState>{};
        const auto passive = passiveEngine(Fault::None);
        const Engine recording = [&](const DealState& state, const std::uint64_t seed) {
            if (not seen) { seen = state; }
            return passive(state, seed);
        };
        static_cast<void>(playDeal({recording, recording, recording}, deal, 1, 0, {.scenario = scenario}));
        REQUIRE(seen);
        CHECK(seen->stage == GameStage::BIDDING);
        CHECK(seen->toMove == (std::string_view{scenario} == "forehand" ? 1 : 2));
        CHECK(seen->bids[1] == PREF_SIX PREF_SPADE);
        if (std::string_view{scenario} == "forehand") {
            CHECK(seen->bids[2] == PREF_SIX PREF_CLUB);
            CHECK(seen->bids[0] == PREF_PASS);
        }
    }
    for (auto previous = 0; previous <= 3; ++previous) {
        auto biddingRound = -1;
        auto playingRound = -1;
        auto minimum = std::string{};
        const auto passive = passiveEngine(Fault::None);
        const Engine recording = [&](const DealState& state, const std::uint64_t seed) {
            if (state.stage == GameStage::BIDDING) {
                biddingRound = state.passRound;
                minimum = state.minBid;
            } else {
                playingRound = state.passRound;
            }
            return passive(state, seed);
        };
        const auto result = playDeal({recording, recording, recording}, deal, 0, 0, {.passRound = previous});
        auto passGame = PassGame{};
        passGame.round = previous;
        CHECK(biddingRound == previous);
        CHECK(minimum == passGame.minBid());
        passGame.update();
        CHECK(playingRound == passGame.round);
        CHECK(result.contract == "all-pass");
        CHECK(illegalIn(result.illegal) == 0);
    }
}

TEST_CASE("the arena deals and starts the scenarios of the top of the auction", "[bot]")
{
    auto rng = std::mt19937_64{5};
    const auto bots = botEngine(4);
    for (const auto scenario : {"nine-miser", "miserwt-nine"}) {
        const auto deal = scenarioDeal(rng, scenario, 1);
        const auto strong = std::string_view{scenario} == "nine-miser" ? 1uz : 2uz;
        CHECK(bestStrength(deal.hands[strong]) >= 7.0);
        CHECK(looksLikeMiser(deal.hands[strong == 1 ? 2 : 1]));
        const auto result = playDeal({bots, bots, bots}, deal, 1, 0, {.scenario = scenario});
        INFO(scenario << ": " << result.contract);
        CHECK(result.illegal == std::array<int, Seats>{});
        CHECK(result.declarer >= 0);
    }
}

TEST_CASE("the frozen control plays legal deals", "[bot]")
{
    if (not frozen::Available) { return; } // built without PREF_ARENA_FROZEN_REV
    auto rng = std::mt19937_64{3};
    const auto control = armEngine("frozen", 4, 4, 0);
    for (auto n = 0; n < 2; ++n) {
        const auto result = playDeal({control, control, control}, dealCards(rng), n, static_cast<std::uint64_t>(n));
        INFO(result.contract);
        CHECK(result.illegal == std::array<int, Seats>{});
        CHECK(std::abs(result.values[0] + result.values[1] + result.values[2]) <= 3);
    }
}

// The frozen control is the bot of the pinned commit: while the tree's bot is that same code, the two decide alike in
// every state, so a deal played by three of one and by three of the other has the same decisions. A check of the
// control itself (and of the arena's use of it), not a test of a change: it fails once the bot has changed.
//   PREF_ARENA_DEALS=6 PREF_ARENA_SAMPLES=6 ./build-bench-server/bin/test_server "[.arena-frozen-identity]"
TEST_CASE("the arena: the frozen control against an unchanged bot", "[.arena-frozen-identity]")
{
    REQUIRE(frozen::Available);
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 6);
    const auto samples = fromEnvironment("PREF_ARENA_SAMPLES", 6);
    const auto control = armEngine("frozen", samples, samples, 0);
    const auto candidate = armEngine("candidate", samples, samples, 0);
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto different = 0;
    auto illegal = 0;
    auto decisions = 0uz;
    for (auto n = 0; n < deals; ++n) {
        const auto deal = dealCards(rng);
        const auto a = playDeal({control, control, control}, deal, n % Seats, static_cast<std::uint64_t>(n));
        const auto b = playDeal({candidate, candidate, candidate}, deal, n % Seats, static_cast<std::uint64_t>(n));
        decisions += a.decisions.size();
        illegal += illegalIn(a.illegal) + illegalIn(b.illegal);
        const auto same = std::ranges::equal(a.decisions, b.decisions, [](const Decision& x, const Decision& y) {
            return x.controller == y.controller and x.kind == y.kind and x.action == y.action;
        });
        different += same and a.values == b.values ? 0 : 1;
    }
    fmt::print(
        "arena-frozen-identity: {} ({} deals, {} decisions), {} deals with other decisions, {} illegal\n",
        frozenIdentity(),
        deals,
        decisions,
        different,
        illegal);
    CHECK(different == 0);
    CHECK(illegal == 0);
}

// The bots among themselves: what they bid and declare, how often all three pass, and how often a pass of the first
// to speak, or of the first two, ends in an all-pass deal (what `Tuning::allPassChance` and `allPassChanceLast` guess)
//   PREF_ARENA_DEALS=100 PREF_ARENA_PASS_ROUND=2 PREF_ARENA_A=frozen ./build-bench-server/bin/test_server
//   "[.arena-self]"
TEST_CASE("the arena: the bots among themselves", "[.arena-self]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto* named = std::getenv("PREF_ARENA_A");
    const auto which = std::string{named == nullptr ? "candidate" : named};
    const auto* scenario = std::getenv("PREF_ARENA_SCENARIO");
    const auto start = ArenaStart{
        .passRound = fromEnvironment("PREF_ARENA_PASS_ROUND", 0),
        .scenario = scenario == nullptr ? std::string{"opening"} : std::string{scenario}};
    REQUIRE((start.passRound >= 0 and start.passRound <= 3));
    const auto bots = armEngine(
        which, fromEnvironment("PREF_ARENA_SAMPLES", 24), fromEnvironment("PREF_ARENA_DECISION_SAMPLES", 12), 0);
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto contracts = std::map<std::string, int>{};
    auto illegal = 0;
    // of the deals whose first k bids are passes (k = 0, 1, 2): how many, and how many of them all pass
    auto opened = std::array<int, Seats>{};
    auto allPass = std::array<int, Seats>{};
    // the time of the decisions of each kind, with the deals they are given: what a machine takes (`[.arena-self]` on
    // two machines tells how many more deals the faster one gets in a turn's time)
    auto ms = std::array<std::vector<double>, Kinds>{};
    // a digest of every decision, which a change that must not change them (a faster search) keeps
    auto digest = std::uint64_t{1469598103934665603ULL};
    for (auto n = 0; n < deals; ++n) {
        const auto result = playDeal(
            {bots, bots, bots},
            scenarioDeal(rng, start.scenario, n % Seats),
            n % Seats,
            static_cast<std::uint64_t>(n),
            start);
        ++contracts[result.contract];
        illegal += illegalIn(result.illegal);
        for (const auto& d : result.decisions) {
            ms[static_cast<std::size_t>(d.kind)].push_back(d.ms);
            for (const auto c : d.action + ';') {
                digest = (digest ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
            }
        }
        if (const auto& g = result.playGap; g and std::ranges::count(result.contract, ' ') == 0) {
            fmt::print("play-gap level {} mode {} perfect {} taken {}\n", g->level, g->mode, g->perfect, g->taken);
        }
        for (const auto& w : result.whistAnswers) {
            fmt::print(
                "whist-answer level {} turn {} partner {} strength {:.2f} choice {}\n",
                w.level,
                w.turn,
                w.partner.empty() ? std::string{"-"} : w.partner,
                w.strength,
                w.choice);
        }
        auto passes = 0;
        for (const auto& d : result.decisions) {
            if (d.kind != Kind::Bid or d.action != PREF_PASS or passes == Seats) { break; }
            ++passes;
        }
        for (auto k = 0; k < Seats and k <= passes; ++k) {
            ++opened[static_cast<std::size_t>(k)];
            if (result.declarer < 0) { ++allPass[static_cast<std::size_t>(k)]; }
        }
    }
    for (const auto& [contract, times] : contracts) { fmt::print("  {}: {}\n", contract, times); }
    fmt::print(
        "arena-self: {} bots, previous all-pass round {}, {} deals, decisions digest {:016x}\n",
        which,
        start.passRound,
        deals,
        digest);
    for (auto k = 0uz; k < Seats; ++k) {
        fmt::print(
            "  after {} passes: {} deals, all-pass {} ({:.3f})\n",
            k,
            opened[k],
            allPass[k],
            opened[k] == 0 ? 0.0 : static_cast<double>(allPass[k]) / opened[k]);
    }
    for (auto k = 0uz; k < Kinds; ++k) {
        auto& times = ms[k];
        if (times.empty()) { continue; }
        std::ranges::sort(times);
        const auto mean = std::accumulate(times.begin(), times.end(), 0.0) / static_cast<double>(std::size(times));
        fmt::print(
            "  {:<8} {:5} decisions, ms mean {:8.1f} p50 {:8.1f} p90 {:8.1f}\n",
            KindNames[k],
            std::size(times),
            mean,
            times[std::size(times) / 2],
            times[std::size(times) * 9 / 10]);
    }
    CHECK(illegal == 0);
}

// Every settlement the bots prove from what they see, checked against the cards as they are: a certain sweep of the
// rest of an all-pass deal, and the exact split of the rest of a contract, must hold however anyone plays
//   PREF_ARENA_DEALS=200 ./build-bench-server/bin/test_server "[.offer-proofs]"
TEST_CASE("the arena: the proofs of the settlements hold", "[.offer-proofs]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 40);
    const auto bots = armEngine("candidate", fromEnvironment("PREF_ARENA_SAMPLES", 24), 12, 0);
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto solver = Solver{};
    auto checked = std::array<int, 3>{};
    auto wrong = std::array<int, 3>{};
    // the fewest and the most tricks `seat` can take from the position, however everyone plays
    const auto range = [&](const DealState& state, const Play& play, const int seat, const bool allPass) {
        auto position = play.position;
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = state.hands[s]; }
        auto rules = SolverRules{.trump = allPass ? NoSuit : play.stakes.contract.trump, .target = 1U << seat};
        rules.allPass = allPass;
        rules.forehand = play.forehand;
        solver.reset(rules);
        const auto fewest = solver.solve(position);
        rules.maximizers = 7U;
        solver.reset(rules);
        return std::pair{fewest, solver.solve(position)};
    };
    const Engine checking = [&](const DealState& state, const std::uint64_t seed) {
        if (state.stage == GameStage::PLAYING) {
            const auto turn = makeTurn(state, seed);
            const auto& play = turn.play;
            const auto& p = play.position;
            if (play.stakes.contract.level == AllPass and p.trickNo >= 2 and allPassSweepIsCertain(play)) {
                ++checked[0];
                const auto [fewest, most] = range(state, play, play.seat, true);
                if (fewest != bot::Tricks - p.trickNo) {
                    ++wrong[0];
                    fmt::print("a sweep that isn't: trick {}, seat {}, {}..{}\n", p.trickNo, play.seat, fewest, most);
                }
            } else if (play.stakes.contract.level != AllPass) {
                // the declarer's tricks of optimal play, which an offer settles: as the server proves them for the
                // declarer and for a defender
                const auto d = play.stakes.declarer;
                const auto optimal = play.seat == d ? optimalRemainingTricks(play) : defenderRemainingTricks(play);
                if (optimal and d >= 0) {
                    ++checked[2];
                    auto position = play.position;
                    for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = state.hands[s]; }
                    const auto isMiser = play.stakes.contract.level == Miser;
                    const auto target = 1U << static_cast<unsigned>(d);
                    solver.reset(
                        {.trump = play.stakes.contract.trump,
                         .target = target,
                         .maximizers = isMiser ? 7U & ~target : target});
                    const auto actual = solver.solve(position);
                    if (actual != (*optimal)[static_cast<std::size_t>(d)]) {
                        ++wrong[2];
                        fmt::print(
                            "an offer that isn't: trick {}, seat {}, declarer proved {}, takes {}\n",
                            p.trickNo,
                            play.seat,
                            (*optimal)[static_cast<std::size_t>(d)],
                            actual);
                    }
                }
                if (const auto proved = forcedRemainingTricks(play)) {
                    ++checked[1];
                    for (auto s = 0; s < Seats; ++s) {
                        const auto [fewest, most] = range(state, play, s, false);
                        const auto expected = (*proved)[static_cast<std::size_t>(s)];
                        if (fewest != expected or most != expected) {
                            ++wrong[1];
                            fmt::print(
                                "a split that isn't: trick {}, seat {} proved {}, {}..{}\n",
                                p.trickNo,
                                s,
                                expected,
                                fewest,
                                most);
                        }
                    }
                }
            }
        }
        return bots(state, seed);
    };
    for (auto n = 0; n < deals; ++n) {
        for (const auto round : {0, 2}) {
            const auto result = playDeal(
                {checking, checking, checking},
                dealCards(rng),
                n % Seats,
                static_cast<std::uint64_t>(n),
                {.passRound = round});
            CHECK(illegalIn(result.illegal) == 0);
        }
    }
    fmt::print(
        "offer-proofs: {} deals, {} certain sweeps ({} wrong), {} proved splits ({} wrong), {} offers ({} wrong)\n",
        deals * 2,
        checked[0],
        wrong[0],
        checked[1],
        wrong[1],
        checked[2],
        wrong[2]);
    CHECK(wrong == std::array<int, 3>{});
}

// One all-pass deal of a game, checked with the solver: the fewest and the most tricks the seat could have taken from
// the start, however the others play (`PREF_DEAL_HANDS`: the three hands in the order of play from forehand, card
// names apart by spaces and hands by commas; `PREF_DEAL_TALON`; `PREF_DEAL_SEAT`, 0 being forehand)
TEST_CASE("the arena: a deal checked with the solver", "[.deal-check]")
{
    const auto split = [](const std::string& text, const char by) {
        auto parts = std::vector<std::string>{};
        for (const auto part : text | std::views::split(by)) {
            auto item = std::string{part.begin(), part.end()};
            if (not item.empty()) { parts.push_back(item); }
        }
        return parts;
    };
    const auto* handsText = std::getenv("PREF_DEAL_HANDS");
    const auto* talonText = std::getenv("PREF_DEAL_TALON");
    REQUIRE(handsText != nullptr);
    REQUIRE(talonText != nullptr);
    const auto hands = split(handsText, ',');
    REQUIRE(std::size(hands) == 3uz);
    const auto talon = split(talonText, ' ');
    REQUIRE(std::size(talon) == 2uz);
    const auto seat = fromEnvironment("PREF_DEAL_SEAT", 0);
    auto position = SolverPosition{};
    for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = toCards(split(hands[s], ' ')); }
    const auto first = lowest(toCards(std::vector{talon[0]}));
    const auto second = lowest(toCards(std::vector{talon[1]}));
    position.seat = 0;
    position.lead = suitOf(first);
    auto solver = Solver{};
    const auto me = 1U << static_cast<unsigned>(seat);
    auto rules = SolverRules{
        .trump = NoSuit,
        .target = me,
        .maximizers = 0U,
        .allPass = true,
        .forehand = 0,
        .talonSuits = {suitOf(first), suitOf(second)}};
    solver.reset(rules);
    const auto fewest = solver.solve(position);
    rules.maximizers = 7U & ~me;
    solver.reset(rules);
    const auto againstAll = solver.solve(position);
    fmt::print(
        "deal-check: seat {} takes at least {} (everyone helping it) and {} when the others push tricks on it\n",
        seat,
        fewest,
        againstAll);
    // the forecast's models of every seat, on the hands as they were: the rollout of independent players, and the most
    // the others can push on each
    auto deal = AllPassDeal{};
    for (auto s = 0uz; s < Seats; ++s) { deal.hands[s] = position.hands[s]; }
    deal.seat = 0;
    deal.forehand = 0;
    deal.round = 3;
    deal.lead = suitOf(first);
    deal.out = bit(first);
    deal.talon = {first, second};
    const auto rolled = rolloutAllPass(deal);
    auto pushed = std::array<int, Seats>{};
    for (auto s = 0; s < Seats; ++s) {
        const auto target = 1U << static_cast<unsigned>(s);
        rules.target = target;
        rules.maximizers = 7U & ~target;
        solver.reset(rules);
        pushed[static_cast<std::size_t>(s)] = solver.solve(position);
    }
    fmt::print(
        "deal-models: rollout {} {} {} pushed {} {} {}\n",
        rolled[0],
        rolled[1],
        rolled[2],
        pushed[0],
        pushed[1],
        pushed[2]);
}

// One bid of a game, as the bot weighs it: an all-pass deal, the best contract from seven up, and going down three
// (`PREF_CHECK_HAND`, card names apart by spaces; `PREF_CHECK_SEAT` and `PREF_CHECK_FOREHAND`; `PREF_CHECK_ROUND`,
// the all-pass deals before; `PREF_CHECK_BIDS`, the three bids so far apart by commas, empty when not made)
TEST_CASE("the arena: a bid checked", "[.bid-check]")
{
    const auto text = [](const char* name) {
        const auto* value = std::getenv(name);
        return value == nullptr ? std::string{} : std::string{value};
    };
    auto hand = std::vector<std::string>{};
    for (const auto part : text("PREF_CHECK_HAND") | std::views::split(' ')) {
        if (not std::ranges::empty(part)) { hand.emplace_back(part.begin(), part.end()); }
    }
    REQUIRE(std::size(hand) == 10uz);
    const auto seat = fromEnvironment("PREF_CHECK_SEAT", 0);
    const auto forehand = fromEnvironment("PREF_CHECK_FOREHAND", 0);
    const auto passRound = fromEnvironment("PREF_CHECK_ROUND", 0);
    auto bids = std::array<std::string, Seats>{};
    auto i = 0uz;
    for (const auto part : text("PREF_CHECK_BIDS") | std::views::split(',')) {
        if (i < Seats) { bids[i++] = std::string{part.begin(), part.end()}; }
    }
    const auto cards = toCards(hand);
    const auto saved = tuning;
    tuning.allPassForecast = fromEnvironment("PREF_CHECK_ALL_PASS", static_cast<int>(tuning.allPassForecast));
    tuning.allPassPessimism = fromEnvironment("PREF_CHECK_PESSIMISM", 0) / 100.0;
    tuning.allPassCalibrated = fromEnvironment("PREF_CHECK_CALIBRATED", 0);
    const auto round = std::min(3, passRound + 1);
    const auto someoneBid = std::ranges::any_of(bids, [](const auto& b) { return not b.empty() and b != PREF_PASS; });
    const auto forecast = forecastBidding(
        cards,
        seat,
        forehand,
        round,
        bidClaims(bids, seat),
        Budget{.maxSamples = 64, .minSamples = 64},
        7,
        not someoneBid);
    auto best = -std::numeric_limits<double>::infinity();
    auto bestName = std::string{};
    for (auto level = 7; level <= 10; ++level) {
        for (const auto trump : Trumps) {
            const auto value = forecast.value({.level = level, .trump = trump});
            if (value > best) {
                best = value;
                bestName = fmt::format("{}/{}", level, trump);
            }
        }
    }
    fmt::print(
        "bid-check: all-pass {:+.1f}; best contract from seven {} {:+.1f}; down three on seven {:+.1f}\n",
        forecast.allPass / std::max(1, forecast.samples),
        bestName,
        best,
        threeDownValue({.level = 7, .trump = 0}, seat));
    auto state = DealState{};
    state.ids = {"s0", "s1", "s2"};
    state.stage = GameStage::BIDDING;
    state.toMove = state.controller = seat;
    state.forehand = forehand;
    state.hands[static_cast<std::size_t>(seat)] = cards;
    state.bids = bids;
    state.passRound = passRound;
    auto passGame = PassGame{};
    passGame.round = passRound;
    state.minBid = passGame.minBid();
    for (const auto seed : {1, 2, 3}) {
        auto turn = makeTurn(state, static_cast<std::uint64_t>(seed));
        turn.samples = 24;
        const auto message = decideTurn(turn);
        auto bid = Bidding{};
        REQUIRE(bid.ParseFromString(message.payload()));
        fmt::print("bid-check: the bot bids {}\n", bid.bid());
    }
    tuning = saved;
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
    const std::pair<std::string_view, double Tuning::*> fields[]{
        {"withoutMargin", &Tuning::withoutMargin},
        {"allPassChance", &Tuning::allPassChance},
        {"contestedPass", &Tuning::contestedPass},
        {"openingPass", &Tuning::openingPass},
        {"bidSlack", &Tuning::bidSlack},
        {"declarerSlack", &Tuning::declarerSlack},
        {"claimFloor", &Tuning::claimFloor},
        {"uniformLayouts", &Tuning::uniformLayouts},
        {"anyStrainClaims", &Tuning::anyStrainClaims},
        {"allPassForecast", &Tuning::allPassForecast},
        {"downThreeFloor", &Tuning::downThreeFloor},
        {"contestedPassPerPrice", &Tuning::contestedPassPerPrice},
        {"allPassChanceLast", &Tuning::allPassChanceLast},
        {"allPassChance7", &Tuning::allPassChance7},
        {"allPassChanceLast7", &Tuning::allPassChanceLast7},
        {"partnerWhistClaims", &Tuning::partnerWhistClaims},
        {"whistShift", &Tuning::whistShift},
        {"whistStrength6", &Tuning::whistStrength6},
        {"whistStrength7", &Tuning::whistStrength7},
        {"whistStrength89", &Tuning::whistStrength89},
        {"rationalWhist", &Tuning::rationalWhist},
        {"miserEarlyStop", &Tuning::miserEarlyStop},
        {"legacyWhistRules", &Tuning::legacyWhistRules},
        {"rationalPartner", &Tuning::rationalPartner},
        {"closedDefenceGap", &Tuning::closedDefenceGap},
        {"openWhistRule", &Tuning::openWhistRule},
        {"openWhistRule89", &Tuning::openWhistRule89},
        {"whistMargin8", &Tuning::whistMargin8},
        {"whistMargin9", &Tuning::whistMargin9},
        {"allPassPessimism", &Tuning::allPassPessimism},
        {"allPassCalibrated", &Tuning::allPassCalibrated},
        {"declarerGapTwo", &Tuning::declarerGapTwo},
        {"declarerGapOne", &Tuning::declarerGapOne},
        {"declarerHalfWhist", &Tuning::declarerHalfWhist},
        {"miserExact", &Tuning::miserExact},
        {"talonAuction", &Tuning::talonAuction},
        {"talonBidMargin", &Tuning::talonBidMargin},
        {"sureDeclare", &Tuning::sureDeclare},
        {"talonDeclare", &Tuning::talonDeclare},
        {"talonOuter", &Tuning::talonOuter},
        {"talonInner", &Tuning::talonInner},
        {"talonFinalists", &Tuning::talonFinalists},
        {"allPassRollout", &Tuning::allPassRollout},
        {"lowCardTie", &Tuning::lowCardTie},
        {"lateAllPassMix", &Tuning::lateAllPassMix},
        {"claimClosest", &Tuning::claimClosest},
        {"declarerTricks", &Tuning::declarerTricks},
        {"declarerTrickSlack", &Tuning::declarerTrickSlack},
        {"lateAllPassFrom", &Tuning::lateAllPassFrom},
        {"whistSequence", &Tuning::whistSequence},
        {"whistLine", &Tuning::whistLine},
        {"openVoids", &Tuning::openVoids},
        {"defenceLevels", &Tuning::defenceLevels},
        {"defenceLastTrick", &Tuning::defenceLastTrick},
        {"defenceTopCards", &Tuning::defenceTopCards},
        {"defenceNodes", &Tuning::defenceNodes},
        {"defenceTimeShare", &Tuning::defenceTimeShare},
    };
    for (const auto part : text | std::views::split(',')) {
        const auto item = std::string_view{part.begin(), part.end()};
        const auto eq = item.find('=');
        if (eq == std::string_view::npos) { continue; }
        const auto name = item.substr(0, eq);
        const auto field = std::ranges::find(fields, name, &std::pair<std::string_view, double Tuning::*>::first);
        REQUIRE(field != std::end(fields));
        const auto value = std::stod(std::string{item.substr(eq + 1)});
        REQUIRE(std::isfinite(value));
        values.*(field->second) = value;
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
// by default); PREF_ARENA_BASE_SAMPLES and PREF_ARENA_BASE_DECISION_SAMPLES are those of the bot it is measured
// against. The bot it is measured against thinks as the variant does unless told otherwise, each number for itself: its
// deals for a card are the variant's, and its deals for the other decisions are the variant's too (never its own card
// ones).
TEST_CASE("the arena: a variant of the bot against the bot", "[.arena-tune]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto samples = fromEnvironment("PREF_ARENA_SAMPLES", 24);
    const auto decisionSamples = fromEnvironment("PREF_ARENA_DECISION_SAMPLES", samples);
    const auto baseSamples = fromEnvironment("PREF_ARENA_BASE_SAMPLES", samples);
    const auto baseDecisionSamples = fromEnvironment("PREF_ARENA_BASE_DECISION_SAMPLES", decisionSamples);
    const auto* text = std::getenv("PREF_TUNE");
    const auto variant = tunedEngine(samples, decisionSamples, parseTuning(text == nullptr ? "" : text));
    const auto base = tunedEngine(baseSamples, baseDecisionSamples, Tuning{});
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto gains = std::vector<double>{};
    auto changed = 0;
    auto illegalVariant = 0;
    auto illegalBase = 0;
    const auto defenceBefore = defenceStats;
    const auto started = std::chrono::steady_clock::now();
    for (auto n = 0; n < deals; ++n) {
        const auto deal = dealCards(rng);
        const auto forehand = n % Seats;
        const auto seed = static_cast<std::uint64_t>(n);
        const auto reference = playDeal({base, base, base}, deal, forehand, seed);
        illegalBase += illegalIn(reference.illegal);
        auto gain = 0.0;
        for (auto s = 0uz; s < Seats; ++s) {
            auto engines = std::array<Engine, Seats>{base, base, base};
            engines[s] = variant;
            const auto result = playDeal(engines, deal, forehand, seed);
            gain += result.values[s] - reference.values[s];
            changed += result.contract != reference.contract ? 1 : 0;
            illegalVariant += result.illegal[s];
            illegalBase += illegalIn(result.illegal) - result.illegal[s];
        }
        gains.push_back(gain / Seats);
    }
    const auto [mean, error] = estimate(gains);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    fmt::print(
        "arena-tune: [{}] {}/{} samples vs {}/{}: {:+.3f} whists a deal (standard error {:.3f}), {} deals, {} of {} "
        "seat games with another contract, illegal: {} of the variant, {} of the base, {:.0f} s\n",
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
        illegalVariant,
        illegalBase,
        seconds);
    // the early defence (`defenceLevels`), when the variant has it on: how often it applied and how deep it got
    fmt::print(
        "  early defence: {} searches, {} finished, {} fell back to sampling, by level {}/{}/{}/{}, {} layouts, "
        "{} solver nodes\n",
        defenceStats.asked - defenceBefore.asked,
        defenceStats.found - defenceBefore.found,
        defenceStats.fellBack - defenceBefore.fellBack,
        defenceStats.byLevel[1] - defenceBefore.byLevel[1],
        defenceStats.byLevel[2] - defenceBefore.byLevel[2],
        defenceStats.byLevel[3] - defenceBefore.byLevel[3],
        defenceStats.byLevel[4] - defenceBefore.byLevel[4],
        defenceStats.layouts - defenceBefore.layouts,
        defenceStats.nodes - defenceBefore.nodes);
    CHECK(illegalVariant == 0);
    CHECK(illegalBase == 0);
}

TEST_CASE("the arena: the bots against the reference bot", "[.arena]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    const auto samples = fromEnvironment("PREF_ARENA_SAMPLES", 40);
    const auto strong = botEngine(samples);
    const auto reference = referenceEngine();
    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto gains = std::vector<double>{}; // one per deal: its three seats averaged, so the error is of the deals
    auto illegal = 0;
    auto illegalReference = 0;
    auto contracts = std::map<std::string, int>{};
    const auto started = std::chrono::steady_clock::now();
    for (auto n = 0; n < deals; ++n) {
        const auto deal = dealCards(rng);
        const auto forehand = n % Seats;
        const auto seed = static_cast<std::uint64_t>(n);
        const auto base = playDeal({reference, reference, reference}, deal, forehand, seed);
        illegalReference += illegalIn(base.illegal);
        auto gain = 0.0;
        for (auto s = 0uz; s < Seats; ++s) {
            auto engines = std::array<Engine, Seats>{reference, reference, reference};
            engines[s] = strong;
            const auto result = playDeal(engines, deal, forehand, seed);
            gain += result.values[s] - base.values[s];
            illegal += result.illegal[s];
            illegalReference += illegalIn(result.illegal) - result.illegal[s];
            ++contracts[result.contract.substr(0, result.contract.find(' '))];
        }
        gains.push_back(gain / Seats);
    }
    const auto [mean, error] = estimate(gains);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    fmt::print(
        "arena: {} deals x 3 seats, {} samples: the bot gains {:+.2f} whists a deal over the reference (standard error "
        "{:.2f}, by deal), {} illegal decisions of the bot, {} of the reference, {:.0f} s\n",
        deals,
        samples,
        mean,
        error,
        illegal,
        illegalReference,
        seconds);
    for (const auto& [contract, times] : contracts) { fmt::print("  {}: {}\n", contract, times); }
    CHECK(illegal == 0);
    CHECK(illegalReference == 0);
}

namespace {

// The comparison of two bots on the same deals ("A", the control, and "B", the one measured): for each deal, forehand
// and seat, B plays that seat and A the other two, against the game that A plays in all three; what B gains is what the
// seat scores more. The unit of the error is the deal (its seats and rotations are averaged first).
//
// The first decision at which the game with B differs from the all-A game is taken in a state both games share, so it
// is B's own change (or, if the seat that decided is another one, the A engine deciding differently in the same state:
// noise of the time or of the sampling, which a repeatable run, with a fixed number of sampled deals, must not show).
// Every B decision after that comes in a state that is not shared any more, and says nothing of the change: they are
// counted apart ("later"), as is what each kind of first change is worth.
constexpr auto Groups = 1 + 2 * Kinds; // unchanged, B changed at a kind of decision, another seat changed at one

[[nodiscard]] auto groupName(const std::size_t group) -> std::string
{
    if (group == 0) { return "same game"; }
    if (group <= Kinds) { return fmt::format("B changed {}", KindNames[group - 1]); }
    return fmt::format("other seat {}", KindNames[group - 1 - Kinds]);
}

// The first decision at which two games differ (the index in both), if they do
[[nodiscard]] auto firstDivergence(const DealResult& reference, const DealResult& game) -> std::optional<std::size_t>
{
    const auto common = std::min(reference.decisions.size(), game.decisions.size());
    for (auto i = 0uz; i < common; ++i) {
        const auto& a = reference.decisions[i];
        const auto& b = game.decisions[i];
        if (a.controller != b.controller or a.kind != b.kind or a.action != b.action) { return i; }
    }
    return reference.decisions.size() == game.decisions.size() ? std::nullopt : std::optional{common};
}

// What an arm did over all the games it played in (the prefixes the games share included)
struct ArmStats {
    std::array<std::vector<double>, Kinds> ms;
    std::array<int, Kinds> illegal{};
};

auto account(const DealResult& game, const int bSeat, ArmStats& a, ArmStats& b) -> void
{
    for (const auto& decision : game.decisions) {
        auto& arm = decision.controller == bSeat ? b : a;
        const auto kind = static_cast<std::size_t>(decision.kind);
        arm.ms[kind].push_back(decision.ms);
        arm.illegal[kind] += decision.illegal ? 1 : 0;
    }
}

[[nodiscard]] auto percentile(const std::vector<double>& sorted, const double p) -> double
{
    if (sorted.empty()) { return 0.0; }
    const auto rank = static_cast<std::size_t>(std::ceil(p * static_cast<double>(sorted.size())));
    return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

auto printArm(const std::string_view name, ArmStats& stats) -> void
{
    for (auto k = 0uz; k < Kinds; ++k) {
        auto& ms = stats.ms[k];
        std::ranges::sort(ms);
        const auto limit = limitMs(static_cast<Kind>(k));
        const auto latest = latestMs(static_cast<Kind>(k));
        const auto nominal = std::ranges::count_if(ms, [limit](const double v) { return v > limit; });
        const auto actual = std::ranges::count_if(ms, [latest](const double v) { return v > latest; });
        fmt::print(
            "    {} {:<7} {:>6} decisions, {:>3} illegal; ms p50 {:>8.1f} p90 {:>8.1f} p99 {:>8.1f} max {:>8.1f}; "
            "past {:.0f} ms (nominal): {}, past {:.0f} ms (latest possible deadline): {}\n",
            name,
            KindNames[k],
            ms.size(),
            stats.illegal[k],
            percentile(ms, 0.5),
            percentile(ms, 0.9),
            percentile(ms, 0.99),
            ms.empty() ? 0.0 : ms.back(),
            limit,
            nominal,
            latest,
            actual);
    }
}

} // namespace

// B against A on the same deals. By default the frozen bot of the pinned commit (A) against the tree's bot (B), with a
// fixed number of sampled deals for each decision, which makes every game repeatable (the same numbers on every run
// and on any machine speed):
/*
    cmake -S server -B build-bench-server -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DPREF_ARENA_FROZEN_REV=05d50e38dc22835f2cdde46e3e4ec9d67b0ab608
    cmake --build build-bench-server --target test_server
    PREF_ARENA_DEALS=8 PREF_ARENA_SAMPLES=8 PREF_ARENA_SCENARIO=forehand \
        ./build-bench-server/bin/test_server "[.arena-compare]"
*/
// PREF_ARENA_MODE=wall gives each bot the time of the server instead (500 ms for a card, 1.5 s for the others, so a
// game takes minutes; run one process at a time on an idle machine, or the latencies mean little). PREF_ARENA_A and
// PREF_ARENA_B name the bots ("frozen" or "candidate"), PREF_ARENA_AA=1 makes B the same as A, with the same budgets
// and seeds (an A/A comparison, the null: nothing differs in fixed work, only the time does in wall mode; unequal
// budgets are refused; PREF_ARENA_B_SEED_SHIFT=<n> moves B's seeds, which shows how much the deals sampled matter),
// PREF_ARENA_SAMPLES and PREF_ARENA_DECISION_SAMPLES the sampled deals for a card and for the other decisions (the card
// number by default), PREF_ARENA_{A,B}_SAMPLES and PREF_ARENA_{A,B}_DECISION_SAMPLES those of one arm (the common
// numbers by default: an arm's decision number never follows its card number), PREF_ARENA_ROTATIONS (1 or 3) the
// forehands each deal is played with, PREF_ARENA_SEED the deals. PREF_ARENA_{A,B}_TUNE overrides the candidate
// policy for that arm (e.g. B: allPassRollout=1); a frozen arm cannot be tuned.
// PREF_ARENA_SCENARIO=opening|contested|forehand chooses an auction prefix. PREF_ARENA_PASS_ROUND=0..3
// sets the previous all-pass round, including its min-bid rule and next-round scoring (independent deals, not a game).
// Prefix scenarios require round 0. Run the same cases with PREF_ARENA_AA=1 as a null.
TEST_CASE("the arena: a bot against the frozen control", "[.arena-compare]")
{
    const auto deals = fromEnvironment("PREF_ARENA_DEALS", 60);
    REQUIRE(deals > 0);
    const auto start = ArenaStart{
        .passRound = fromEnvironment("PREF_ARENA_PASS_ROUND", 0),
        .scenario = textFromEnvironment("PREF_ARENA_SCENARIO", "opening")};
    REQUIRE(
        (start.scenario == "opening"
         or start.scenario == "contested"
         or start.scenario == "forehand"
         or start.scenario == "nine-miser"
         or start.scenario == "miserwt-nine"
         or start.scenario == "misere"
         or start.scenario == "eight"
         or start.scenario == "nine"));
    REQUIRE((start.passRound >= 0 and start.passRound <= 3));
    REQUIRE((start.scenario == "opening" or start.passRound == 0));
    const auto rotations = std::clamp(fromEnvironment("PREF_ARENA_ROTATIONS", 1), 1, Seats);
    const auto mode = textFromEnvironment("PREF_ARENA_MODE", "fixed");
    REQUIRE((mode == "fixed" or mode == "wall"));
    const auto isWall = mode == "wall";
    const auto samples = isWall ? std::optional<int>{} : std::optional{fromEnvironment("PREF_ARENA_SAMPLES", 24)};
    const auto decisionSamples
        = isWall ? std::optional<int>{} : optionalFromEnvironment("PREF_ARENA_DECISION_SAMPLES", samples);
    const auto isAA = fromEnvironment("PREF_ARENA_AA", 0) != 0;
    const auto nameA = textFromEnvironment("PREF_ARENA_A", "frozen");
    const auto nameB = isAA ? nameA : textFromEnvironment("PREF_ARENA_B", "candidate");
    // the same seeds in both arms, in an A/A too: its null is the noise of the time (wall mode) or none (fixed work); a
    // shift of B's seeds is asked for, and measures how much the deals sampled matter
    const auto shift = static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_B_SEED_SHIFT", 0));
    const auto cardsA = isWall ? samples : optionalFromEnvironment("PREF_ARENA_A_SAMPLES", samples);
    const auto othersA = isWall ? samples : optionalFromEnvironment("PREF_ARENA_A_DECISION_SAMPLES", decisionSamples);
    const auto cardsB = isWall ? samples : optionalFromEnvironment("PREF_ARENA_B_SAMPLES", samples);
    const auto othersB = isWall ? samples : optionalFromEnvironment("PREF_ARENA_B_DECISION_SAMPLES", decisionSamples);
    if (isAA and (cardsA != cardsB or othersA != othersB)) {
        FAIL(
            "an A/A comparison needs equal budgets in both arms: remove PREF_ARENA_{A,B}_SAMPLES and "
            "PREF_ARENA_{A,B}_DECISION_SAMPLES that differ");
    }
    const auto tuneA = textFromEnvironment("PREF_ARENA_A_TUNE", "");
    const auto tuneB = textFromEnvironment("PREF_ARENA_B_TUNE", isAA ? tuneA : "");
    if (isAA) { REQUIRE(tuneA == tuneB); }
    const auto policy = [](const std::string_view text) {
        return text.empty() ? std::optional<Tuning>{} : std::optional{parseTuning(text)};
    };
    // in fixed mode, the deals of a bid or a discard of one arm may differ from its other decisions
    const auto stagesOf = [&](const char* bid, const char* discard) {
        return isWall ? StageSamples{}
                      : StageSamples{optionalFromEnvironment(bid, {}), optionalFromEnvironment(discard, {})};
    };
    const auto stagesA = stagesOf("PREF_ARENA_A_BID_SAMPLES", "PREF_ARENA_A_DISCARD_SAMPLES");
    const auto stagesB = stagesOf("PREF_ARENA_B_BID_SAMPLES", "PREF_ARENA_B_DISCARD_SAMPLES");
    if (isAA and (stagesA.bid != stagesB.bid or stagesA.discard != stagesB.discard)) {
        FAIL("an A/A comparison has the same deals in both arms");
    }
    const auto armA = armEngine(nameA, cardsA, othersA, 0, policy(tuneA), stagesA);
    const auto armB = armEngine(nameB, cardsB, othersB, shift, policy(tuneB), stagesB);
    const auto describe
        = [](const std::optional<int> cards, const std::optional<int> others, const StageSamples stages) {
              if (not cards) { return std::string{"server time"}; }
              auto text = fmt::format("{}/{} samples", *cards, others.value_or(0));
              if (stages.bid) { text += fmt::format(", bid {}", *stages.bid); }
              if (stages.discard) { text += fmt::format(", discard {}", *stages.discard); }
              return text;
          };

    auto rng = std::mt19937_64{static_cast<std::uint64_t>(fromEnvironment("PREF_ARENA_SEED", 1))};
    auto statsA = ArmStats{};
    auto statsB = ArmStats{};
    auto perDeal = std::vector<std::array<double, Groups>>(static_cast<std::size_t>(deals));
    auto games = std::array<int, Groups>{};
    auto opportunities = std::array<int, Kinds>{}; // B's decisions in states the two games share
    auto changed = std::array<int, Kinds>{}; // of them, the ones that differ
    auto later = std::array<int, Kinds>{}; // B's decisions after the games differed
    auto anotherContract = 0;
    auto total = 0;
    auto roleCounts = std::array<std::array<int, 4>, 2>{}; // declarer, made, failed, down three
    const auto weight = 1.0 / (Seats * rotations);
    const auto samplingBefore = samplingStats;
    const auto started = std::chrono::steady_clock::now();
    for (auto n = 0; n < deals; ++n) {
        // a scenario of its own deals holds for the first rotation
        const auto deal = scenarioDeal(rng, start.scenario, n % Seats);
        for (auto r = 0; r < rotations; ++r) {
            const auto forehand = (n + r) % Seats;
            const auto seed = static_cast<std::uint64_t>(n * rotations + r);
            const auto reference = playDeal({armA, armA, armA}, deal, forehand, seed, start);
            account(reference, -1, statsA, statsB);
            for (auto s = 0uz; s < Seats; ++s) {
                auto engines = std::array<Engine, Seats>{armA, armA, armA};
                engines[s] = armB;
                const auto game = playDeal(engines, deal, forehand, seed, start);
                for (const auto& [index, result] : {std::pair{0, &reference}, std::pair{1, &game}}) {
                    if (result->declarer == static_cast<int>(s)) {
                        auto& counts = roleCounts[static_cast<std::size_t>(index)];
                        ++counts[0];
                        counts[1] += result->made ? 1 : 0;
                        counts[2] += result->made ? 0 : 1;
                        counts[3] += result->downThree ? 1 : 0;
                    }
                }
                account(game, static_cast<int>(s), statsA, statsB);
                const auto divergence = firstDivergence(reference, game);
                auto group = 0uz;
                auto end = game.decisions.size();
                if (divergence) {
                    const auto at = std::min(*divergence, game.decisions.size() - 1);
                    const auto kind = static_cast<std::size_t>(game.decisions[at].kind);
                    const auto isB = game.decisions[at].controller == static_cast<int>(s);
                    group = (isB ? 1 : 1 + Kinds) + kind;
                    end = at + 1;
                    changed[kind] += isB ? 1 : 0;
                    // B's decisions after the first difference, whoever made it, are in states the games don't share
                    for (auto i = at + 1; i < game.decisions.size(); ++i) {
                        later[static_cast<std::size_t>(game.decisions[i].kind)]
                            += game.decisions[i].controller == static_cast<int>(s) ? 1 : 0;
                    }
                }
                for (auto i = 0uz; i < end; ++i) {
                    opportunities[static_cast<std::size_t>(game.decisions[i].kind)]
                        += game.decisions[i].controller == static_cast<int>(s) ? 1 : 0;
                }
                ++games[group];
                ++total;
                anotherContract += game.contract != reference.contract ? 1 : 0;
                perDeal[static_cast<std::size_t>(n)][group] += (game.values[s] - reference.values[s]) * weight;
            }
        }
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    auto effects = std::vector<double>{};
    for (const auto& groups : perDeal) { effects.push_back(std::accumulate(groups.begin(), groups.end(), 0.0)); }
    const auto [mean, error] = estimate(effects);
    fmt::print(
        "arena-compare{}: B {} ({}) minus A {} ({}), {} mode, {}; {} deals x {} forehands x 3 seats = {} paired "
        "games\n",
        isAA ? " (A/A)" : "",
        nameB,
        describe(cardsB, othersB, stagesB),
        nameA,
        describe(cardsA, othersA, stagesA),
        mode,
        frozenIdentity(),
        deals,
        rotations,
        total);
    fmt::print("  tuning A: {}; tuning B: {}\n", tuneA.empty() ? "default" : tuneA, tuneB.empty() ? "default" : tuneB);
    fmt::print(
        "  start: {}, previous all-pass round {}, min bid {}\n",
        start.scenario,
        start.passRound,
        PassGame{.round = start.passRound}.minBid());
    for (auto i = 0uz; i < roleCounts.size(); ++i) {
        const auto& c = roleCounts[i];
        fmt::print(
            "  {} seat declarer {}, made {}, failed {} (including {} down three)\n",
            i == 0 ? "A" : "B",
            c[0],
            c[1],
            c[2],
            c[3]);
    }
    if (isWall) { fmt::print("  Wall-time other-seat divergences are timing disturbances, not candidate effects.\n"); }
    fmt::print(
        "  Observed B - A (includes any other-seat timing disturbances): {:+.3f} whists a deal "
        "(standard error {:.3f}, by deal); {} of {} games with another contract; "
        "B seed shift {}; {:.0f} s\n",
        mean,
        error,
        anotherContract,
        total,
        shift,
        seconds);
    fmt::print(
        "  by the first decision at which a game differs (other-seat groups are disturbances, not B effects):\n");
    for (auto g = 0uz; g < Groups; ++g) {
        if (games[g] == 0) { continue; }
        auto part = std::vector<double>{};
        for (const auto& groups : perDeal) { part.push_back(groups[g]); }
        const auto [partMean, partError] = estimate(part);
        if (g > Kinds) {
            fmt::print(
                "    {:<18} {:>5} games ({:>5.1f}%), excluded from B effects\n",
                groupName(g),
                games[g],
                100.0 * games[g] / std::max(1, total));
        } else {
            fmt::print(
                "    {:<18} {:>5} games ({:>5.1f}%): {:+.3f} (standard error {:.3f})\n",
                groupName(g),
                games[g],
                100.0 * games[g] / std::max(1, total),
                partMean,
                partError);
        }
    }
    fmt::print(
        "  B's decisions in states both games share, and how many of them changed (the first change of a game);\n");
    fmt::print("  'later': B's decisions in states already different, which no change is measured on\n");
    for (auto k = 0uz; k < Kinds; ++k) {
        fmt::print(
            "    {:<8} {:>7} shared, {:>5} changed ({:>5.2f}%), {:>7} later\n",
            KindNames[k],
            opportunities[k],
            changed[k],
            100.0 * changed[k] / std::max(1, opportunities[k]),
            later[k]);
    }
    fmt::print(
        "  decisions of every game played, shared prefixes included; time of each decision (a bid may have had a "
        "second more for a misère: not told apart, so only a bid past limit + 1 s counts as past its deadline):\n");
    printArm("A", statsA);
    printArm("B", statsB);
    fmt::print(
        "  candidate sampling: {} calls, {} infeasible, {} draws, {} matching claims, {} soft evidence floor, "
        "{} exhausted\n",
        samplingStats.calls - samplingBefore.calls,
        samplingStats.infeasible - samplingBefore.infeasible,
        samplingStats.draws - samplingBefore.draws,
        samplingStats.kept - samplingBefore.kept,
        samplingStats.floored - samplingBefore.floored,
        samplingStats.exhausted - samplingBefore.exhausted);

    const auto illegalA = std::accumulate(statsA.illegal.begin(), statsA.illegal.end(), 0);
    const auto illegalB = std::accumulate(statsB.illegal.begin(), statsB.illegal.end(), 0);
    CHECK(illegalA == 0);
    CHECK(illegalB == 0);
    if (not isWall) {
        // repeatable bots: in a state both games share, the A seats decide as they did in the all-A game, and a game
        // that never differs has the score it had
        auto otherSeats = 0;
        for (auto g = 1 + Kinds; g < Groups; ++g) { otherSeats += games[g]; }
        CHECK(otherSeats == 0);
        auto unchanged = 0.0;
        for (const auto& groups : perDeal) { unchanged += std::abs(groups[0]); }
        CHECK(unchanged == 0.0);
    }
}

} // namespace pref
