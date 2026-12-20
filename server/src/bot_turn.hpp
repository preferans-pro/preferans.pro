// SPDX-License-Identifier: AGPL-3.0-only
// A practice bot's turn: the deal as the table has it (`DealState`), what the seat to act may know of it (`Turn`,
// made by `makeTurn`, which alone decides what a bot sees), and its decision (`decideTurn`).
#pragma once

#include "bot.hpp"
#include "bot_contested.hpp"
#include "bot_defence.hpp"
#include "bot_open_whist.hpp"
#include "bot_talon.hpp"
#include "bot_without_talon.hpp"
#include "common/bidding.hpp"
#include "common/proto.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pref::bot {

// The legal cards of a hand, by name, to a trick led in `leadSuit` (empty: the trick is led)
inline auto legalCards(const CardsNames& hand, const std::string_view leadSuit, const std::string_view trump)
    -> CardsNames
{ return toNames(legal(toCards(hand), suitIndex(leadSuit), suitIndex(trump))); }

inline constexpr auto& BidOrder = bidding::Order;

[[nodiscard]] inline auto bidRank(const std::string_view bid) -> int
{ return bidding::rank(bid); }

// A misère certain to take no trick, whatever the unseen cards and the defence (the talon and the declarer's discard
// count as cards the opponents may hold). In every suit, each card held, from the lowest, is below the card of the
// same place among the opponents' cards of that suit, from their lowest: on any lead the declarer has a card below
// the one that wins the trick. Following with the highest such card keeps this pairing, since the card it was paired
// with is at most the winner, which leaves play with the trick; so does discarding, when void, the highest card of a
// suit. A declarer who never wins a trick never leads, except the first trick as the forehand (`guaranteedMiserLead`).

// Whether the cards `held` of one suit pair below the opponents' cards `outside` of that suit
[[nodiscard]] inline auto pairsBelow(Cards held, Cards outside) -> bool
{
    while (held != 0 and outside != 0) {
        if (lowest(held) >= lowest(outside)) { return false; }
        held &= held - 1;
        outside &= outside - 1;
    }
    return true;
}

// Whether `hand` can always play below the winner of a trick, `outside` being the cards the opponents may still hold
[[nodiscard]] inline auto canAlwaysDuck(const Cards hand, const Cards outside) -> bool
{
    for (auto suit = 0; suit < 4; ++suit) {
        if (not pairsBelow(hand & suitCards(suit), outside & suitCards(suit))) { return false; }
    }
    return true;
}

// The first lead of a misère of these ten cards that takes no trick, or -1 when there is none (or the hand can't
// always duck). The lead is below every opponents' card of its suit, and the suit has more than two of them, so that
// somebody follows higher even when the talon (or the discard) holds two of them; the cards left in the suit still
// pair below the opponents' without counting the followers' cards gone. Of several such cards, the last one found
// (the highest suit's highest).
[[nodiscard]] inline auto guaranteedMiserLead(const Cards hand) -> int
{
    if (count(hand) != Tricks or not canAlwaysDuck(hand, ~hand)) { return -1; }
    auto lead = -1;
    for (auto suit = 0; suit < 4; ++suit) {
        const auto held = hand & suitCards(suit);
        const auto outside = suitCards(suit) & ~hand;
        if (count(outside) <= 2) { continue; }
        for (auto candidates = held; candidates != 0; candidates &= candidates - 1) {
            const auto card = lowest(candidates);
            if (card < lowest(outside) and pairsBelow(held & ~bit(card), outside)) { lead = card; }
        }
    }
    return lead;
}

// Whether a misère of these ten cards is certain to take no trick: one that doesn't lead the first trick needs only to
// always duck, the forehand needs a safe first lead too
[[nodiscard]] inline auto isCertainMiser(const Cards hand, const bool leadsFirst) -> bool
{ return count(hand) == Tricks and canAlwaysDuck(hand, ~hand) and (not leadsFirst or guaranteedMiserLead(hand) >= 0); }

// The deals a misère that isn't certain is estimated on (`forecastMiser`): far more than the other bids get, since a
// misère caught in few deals is lost in a few of them (measured in the arena: 64 deals bid about as many misères as a
// quick estimate and are caught less often, never for more than two tricks)
inline constexpr auto MiserSamples = 64;

// What a misère of these ten cards is worth, on average over deals of the unseen cards: with the talon, the declarer
// discards as it would (a certain hand when there is one, otherwise the usual discard of a misère), then the deal is
// played out exactly. Nothing when it can't reach `threshold` even if every deal left were made (it stops at once,
// which decides as the full count would), or when fewer than four deals were dealt in the time.
[[nodiscard]] inline auto forecastMiser(
    const Cards hand,
    const int seat,
    const int forehand,
    const std::vector<Claim>& claims,
    const bool withTalon,
    const Budget& budget,
    const std::uint64_t seed,
    const double threshold) -> std::optional<double>
{
    auto knowledge = Knowledge{};
    knowledge.claims = claims;
    knowledge.known[static_cast<std::size_t>(seat)] = hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~hand;
    auto rng = std::mt19937_64{seed ^ 0x6d69736572ULL};
    auto& solver = thisThreadSolver();
    const auto me = 1U << static_cast<unsigned>(seat);
    const auto misere = Contract{.level = Miser, .trump = NoSuit};
    const auto made
        = values(contractOutcome(misere, seat, {}, std::array<int, Seats>{}))[static_cast<std::size_t>(seat)];
    // the most the average can still be, with `value` for the deal at hand and every deal after it made
    auto sum = 0.0;
    auto squares = 0.0;
    auto samples = 0;
    const auto hopeless = [&](const double value) {
        return (sum + value + made * (budget.maxSamples - samples - 1)) / budget.maxSamples < threshold;
    };
    while (not budget.isOver(samples)) {
        if (budget.stopped()) { break; }
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto mine = hand;
        if (withTalon) {
            const auto twelve = hand | (*layout)[Rest];
            auto discard = discardCandidates(twelve, NoSuit, true, 1).front();
            for (const auto d : discardCandidates(twelve, NoSuit, true, 66)) {
                if (isCertainMiser(twelve & ~d, seat == forehand)) {
                    discard = d;
                    break;
                }
            }
            mine = twelve & ~discard;
        }
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        position.hands[static_cast<std::size_t>(seat)] = mine;
        position.seat = forehand;
        solver.reset({.trump = NoSuit, .target = me, .maximizers = 7U & ~me});
        // the quick search first: a deal caught for the cap at least is worth that at most
        auto cannotMatch = false;
        const auto tricks = solveWithin(solver, budget, [&] {
            const auto capped = solver.solve(position, MiserCap);
            cannotMatch = capped >= MiserCap and hopeless(declaringValue(misere, seat, *layout, MiserCap));
            return capped < MiserCap or cannotMatch ? capped : solver.solve(position);
        });
        if (cannotMatch) { return std::nullopt; }
        if (not tricks) { break; }
        const auto value = declaringValue(misere, seat, *layout, *tricks);
        if (hopeless(value)) { return std::nullopt; }
        sum += value;
        squares += value * value;
        ++samples;
        if (const auto z = tuning.miserEarlyStop; z > 0.0 and samples >= 8) {
            const auto mean = sum / samples;
            const auto variance = std::max(0.0, squares / samples - mean * mean) / (samples - 1);
            if (mean + z * std::sqrt(variance) < threshold) { return std::nullopt; }
        }
    }
    if (samples < 4) { return std::nullopt; }
    return sum / samples;
}

// A contract the bots name: no "without talon" ones
[[nodiscard]] inline auto isPlainContract(const std::string_view bid) -> bool
{ return not bid.contains(PREF_WT) and not bid.starts_with(PREF_MIS); }

// The plain contracts a declarer may name after winning the bid of the rank `from`, in the order of the auction
[[nodiscard]] inline auto plainContractsFrom(const int from) -> std::vector<Contract>
{
    auto result = std::vector<Contract>{};
    for (auto r = std::max(0, from); r < static_cast<int>(std::size(BidOrder)); ++r) {
        const auto bid = BidOrder[static_cast<std::size_t>(r)];
        if (isPlainContract(bid)) { result.push_back(parseContract(bid)); }
    }
    return result;
}

// The deal as the table has it, in the seats of the table order. The server fills it in from its table, the tests from
// theirs; only `makeTurn` reads the hands of the others.
struct DealState {
    struct Card {
        int seat{}; // -1: a talon card of an all-pass deal
        int card{};
    };
    std::array<std::string, Seats> ids;
    GameStage stage = GameStage::UNKNOWN;
    int toMove{}; // whose turn it is
    int controller{}; // who acts for them (the active whister plays the passive one's cards when they play openly)
    int forehand{};
    std::array<Cards, Seats> hands{}; // the declarer's twelve while they discard
    std::array<std::string, Seats> bids;
    std::array<std::string, Seats> whisting;
    std::array<std::string, Seats> howToPlay;
    std::array<int, Seats> tricksTaken{};
    std::vector<std::vector<Card>> history; // the tricks played
    std::vector<Card> trick; // the cards of the trick being played, the talon card aside
    int talonCard = -1; // the talon card of the trick of an all-pass deal
    Cards talon{}; // the two talon cards
    bool isTalonShown{}; // taken by the declarer, which everybody sees
    Cards discarded{};
    bool isAllPass{};
    int passRound{};
    std::string minBid;
    bool trustCheck{}; // tie-break after both defenders trusted a misère or ten
    std::array<bool, Seats> humans{}; // the seats played by people
    bool canHalfWhist{};
    bool isDeclarerFirstMiserTurn{}; // the declarer of a misère plays the first card before the hands are opened
    int revealedSeat = -1; // the bot whose offer exposed its hand for the rest of the deal
};

[[nodiscard]] inline auto declarerOf(const DealState& state) -> int
{
    for (auto s = 0; s < Seats; ++s) {
        const auto& bid = state.bids[static_cast<std::size_t>(s)];
        if (not bid.empty() and bid != PREF_PASS) { return s; }
    }
    return -1;
}

[[nodiscard]] inline auto parseWhist(const std::string_view choice) -> Whist
{
    if (choice.ends_with(PREF_HALF_WHIST)) { return Whist::HalfWhist; }
    if (choice.ends_with(PREF_WHIST)) { return Whist::Whist; }
    return Whist::Pass;
}

// What the seat to act knows, and nothing else: no reference to the table, no card it may not see
struct Turn {
    GameStage stage = GameStage::UNKNOWN;
    std::array<std::string, Seats> ids;
    int seat{}; // who acts
    int toMove{}; // whose turn (the same, but for an open whist)
    int forehand{};
    Cards hand{}; // of the one who acts
    std::array<std::string, Seats> bids;
    std::array<std::string, Seats> whisting;
    int declarer = -1;
    Contract contract;
    Cards talon{}; // shown to everybody
    int passRound{};
    std::string minBid;
    bool trustCheck{};
    std::array<bool, Seats> humans{};
    bool canHalfWhist{};
    Play play; // the card play
    Cards legal{};
    std::uint64_t seed{};
    std::chrono::steady_clock::time_point asked
        = std::chrono::steady_clock::now(); // the time to think counts from here
    std::optional<int> samples; // a test: this many sampled deals, whatever the time
    // the serial of the table's bot turns, and its value when the decision was asked for: a decision that is no longer
    // wanted stops (`Budget::serial`)
    const std::atomic<std::uint64_t>* serial{};
    std::uint64_t expected{};
};

// The suits a seat has shown to have none of: not following the lead, and not trumping then
[[nodiscard]] inline auto voids(const DealState& state, const int trump) -> std::array<Cards, Seats>
{
    auto result = std::array<Cards, Seats>{};
    const auto look = [&](const int lead, const std::vector<DealState::Card>& cards) {
        if (lead < 0) { return; }
        for (const auto& [seat, card] : cards) {
            if (seat < 0 or suitOf(card) == lead) { continue; }
            auto& v = result[static_cast<std::size_t>(seat)];
            v |= suitCards(lead);
            if (trump >= 0 and suitOf(card) != trump) { v |= suitCards(trump); }
        }
    };
    for (const auto& trick : state.history) {
        auto lead = -1;
        for (const auto& [seat, card] : trick) {
            if (seat < 0) { lead = suitOf(card); }
        }
        if (lead < 0) {
            for (const auto& [seat, card] : trick) {
                if (seat >= 0) {
                    lead = suitOf(card);
                    break;
                }
            }
        }
        look(lead, trick);
    }
    const auto lead = state.talonCard >= 0 ? suitOf(state.talonCard)
        : not state.trick.empty()          ? suitOf(state.trick.front().card)
                                           : -1;
    look(lead, state.trick);
    return result;
}

[[nodiscard]] inline auto makeTurn(const DealState& state, const std::uint64_t seed) -> Turn
{
    auto turn = Turn{};
    turn.stage = state.stage;
    turn.ids = state.ids;
    turn.seat = state.controller;
    turn.toMove = state.toMove;
    turn.forehand = state.forehand;
    const auto me = static_cast<std::size_t>(state.controller);
    turn.hand = state.hands[me];
    turn.bids = state.bids;
    turn.whisting = state.whisting;
    turn.passRound = state.passRound;
    turn.minBid = state.minBid;
    turn.trustCheck = state.trustCheck;
    turn.humans = state.humans;
    turn.canHalfWhist = state.canHalfWhist;
    turn.seed = seed;
    turn.talon = state.isTalonShown ? state.talon : 0;
    if (state.stage == GameStage::BIDDING) { return turn; }
    turn.declarer = state.isAllPass ? -1 : declarerOf(state);
    turn.contract = state.isAllPass or turn.declarer < 0
        ? Contract{}
        : parseContract(state.bids[static_cast<std::size_t>(turn.declarer)]);
    if (state.stage != GameStage::PLAYING) { return turn; }

    auto& play = turn.play;
    play.seat = state.controller;
    play.forehand = state.forehand;
    play.taken = state.tricksTaken;
    play.stakes.contract = turn.contract;
    play.stakes.declarer = turn.declarer;
    play.stakes.round = std::max(1, state.passRound);
    for (auto s = 0uz; s < Seats; ++s) { play.stakes.whist[s] = parseWhist(state.whisting[s]); }

    // the cards out of the hands for good, and the ones in the trick
    auto gone = Cards{};
    for (const auto& trick : state.history) {
        for (const auto& c : trick) { gone |= bit(c.card); }
    }
    auto inTrick = Cards{};
    for (const auto& c : state.trick) { inTrick |= bit(c.card); }
    if (state.talonCard >= 0) { inTrick |= bit(state.talonCard); }
    play.gone = gone;

    // The seat sees its own and any exposed defenders' hands, including a passive hand that it controls.
    auto& k = play.knowledge;
    k.known[me] = state.hands[me];
    if (state.revealedSeat >= 0) {
        const auto revealed = static_cast<std::size_t>(state.revealedSeat);
        k.known[revealed] = state.hands[revealed];
    }
    const auto openly = std::ranges::any_of(state.howToPlay, [](const auto& c) { return c == PREF_OPENLY; });
    const auto forcedOpen = turn.declarer >= 0
        and (turn.contract.level == Miser or turn.contract.level == 10)
        and not state.isDeclarerFirstMiserTurn;
    if (turn.declarer >= 0 and (openly or forcedOpen)) {
        for (auto s = 0uz; s < Seats; ++s) {
            if (static_cast<int>(s) != turn.declarer) { k.known[s] = state.hands[s]; }
        }
    }
    for (auto s = 0uz; s < Seats; ++s) { k.sizes[s] = count(state.hands[s]); }
    // the declarer knows their discard; the others know only that the talon they were shown is the declarer's
    auto out = gone | inTrick | k.known[0] | k.known[1] | k.known[2];
    if (static_cast<int>(me) == turn.declarer) { out |= state.discarded; }
    k.unknown = ~out;
    auto need = 0;
    for (auto s = 0uz; s < Seats; ++s) { need += k.sizes[s] - count(k.known[s]); }
    k.restSize = count(k.unknown) - need;
    const auto shownVoids = voids(state, turn.contract.trump);
    for (auto s = 0uz; s < Seats; ++s) { k.excluded[s] = shownVoids[s] & k.unknown; }
    if (turn.declarer >= 0 and turn.talon != 0) {
        for (auto s = 0uz; s < Seats; ++s) {
            if (static_cast<int>(s) != turn.declarer) { k.excluded[s] |= turn.talon & k.unknown; }
        }
    }
    // the declarer of a contract can about make it: with the cards they have played
    if (turn.declarer >= 0
        and turn.contract.level >= 6
        and static_cast<int>(me) != turn.declarer
        and k.known[static_cast<std::size_t>(turn.declarer)] == 0) {
        auto played = Cards{};
        for (const auto& trick : state.history) {
            for (const auto& c : trick) {
                if (c.seat == turn.declarer) { played |= bit(c.card); }
            }
        }
        for (const auto& c : state.trick) {
            if (c.seat == turn.declarer) { played |= bit(c.card); }
        }
        k.claims.push_back(
            {.seat = turn.declarer,
             .trump = turn.contract.trump,
             .atLeast = turn.contract.level - declarerSlack(turn.contract.level),
             .played = played,
             .tricks = declarerClaimsTricks(turn.contract.level)});
    }
    // what the cards played in an all-pass deal tell about the hands they came from
    if (state.isAllPass and tuning.allPassRead > 0.0) {
        auto read = std::array<Cards, Seats>{};
        const auto above = [](const int c) { return ~((bit(c) << 1) - 1) & suitCards(suitOf(c)); };
        const auto below = [](const int c) { return (bit(c) - 1) & suitCards(suitOf(c)); };
        const auto readTrick = [&](const auto& trick, const int talonCard) {
            auto lead = talonCard >= 0 ? suitOf(talonCard) : NoSuit;
            auto best = -1;
            for (const auto& c : trick) {
                if (c.seat < 0) { continue; }
                if (lead == NoSuit) { lead = suitOf(c.card); }
                auto& mine = read[static_cast<std::size_t>(c.seat)];
                if (suitOf(c.card) != lead) {
                    if (tuning.allPassRead >= 2.0) { mine |= above(c.card); }
                } else if (best >= 0 and c.card < best) {
                    mine |= above(c.card) & below(best);
                }
                if (suitOf(c.card) == lead and (best < 0 or c.card > best)) { best = c.card; }
            }
        };
        for (const auto& trick : state.history) {
            auto talonCard = -1;
            for (const auto& c : trick) {
                if (c.seat < 0) { talonCard = c.card; }
            }
            readTrick(trick, talonCard);
        }
        readTrick(state.trick, state.talonCard);
        // a card that every slot with room would then refuse is one the reading got wrong: it is left alone
        for (auto rest = k.unknown; rest != 0; rest &= rest - 1) {
            const auto card = rest & (~rest + 1);
            auto room = k.restSize > 0 and (k.excluded[3] & card) == 0;
            for (auto s = 0uz; s < Seats; ++s) {
                room = room
                    or (s != static_cast<std::size_t>(me)
                        and k.sizes[s] > std::popcount(k.known[s])
                        and ((k.excluded[s] | read[s]) & card) == 0);
            }
            if (not room) {
                for (auto& r : read) { r &= ~card; }
            }
        }
        for (auto s = 0uz; s < Seats; ++s) {
            if (s != static_cast<std::size_t>(me) and k.known[s] == 0) { k.excluded[s] |= read[s] & k.unknown; }
        }
    }

    // the trick being played
    auto& p = play.position;
    p.seat = state.toMove;
    p.trickNo = static_cast<int>(std::size(state.history));
    p.lead = state.talonCard >= 0 ? suitOf(state.talonCard)
        : not state.trick.empty() ? suitOf(state.trick.front().card)
                                  : NoSuit;
    for (const auto& [seat, card] : state.trick) {
        if (p.best < 0 or beats(card, p.best, p.lead, turn.contract.trump)) {
            p.best = card;
            p.winner = seat;
        }
        ++p.played;
    }
    p.trick = inTrick & ~(state.talonCard >= 0 ? bit(state.talonCard) : 0);
    turn.legal = legal(state.hands[static_cast<std::size_t>(state.toMove)], p.lead, turn.contract.trump);
    return turn;
}

// What naming each of the plain bids of the auction is worth to the seat to bid with the talon unseen, by the helper of
// `bot_talon.hpp`: `ranks` are the ranks of the bids, in the order of the auction, and the estimate has a value for
// each
// (`steps`), which is that of a bidder who wins the bid and takes the best action after the talon. The legal bids are
// the caller's: nothing here widens them. Nothing when there are too few whole groups (the caller keeps its forecast).
[[nodiscard]] inline auto planAuction(const Turn& turn, const std::vector<int>& ranks, const Budget& budget)
    -> std::optional<TalonEstimate>
{
    if (std::empty(ranks) or count(turn.hand) != Tricks) { return std::nullopt; }
    auto problem = TalonProblem{
        .seat = turn.seat,
        .forehand = turn.forehand,
        .ladder = plainContractsFrom(ranks.front()),
        .steps = {},
        .claims = bidClaims(turn.bids, turn.seat)};
    for (const auto bidRankAt : ranks) {
        const auto bid = BidOrder[static_cast<std::size_t>(bidRankAt)];
        if (not isPlainContract(bid)) { return std::nullopt; }
        const auto at = std::ranges::find(problem.ladder, parseContract(bid));
        if (at == problem.ladder.end()) { return std::nullopt; }
        problem.steps.push_back(static_cast<std::size_t>(at - problem.ladder.begin()));
    }
    return estimateAuction(turn.hand, problem, auctionLimits(turn.samples), budget, turn.seed);
}

// The declaration of the declarer who has taken the talon, by the same helper: `allowed` are the contracts they may
// name (the plain ones from the bid won up), and the group holds each one's best discard and value. The others' bids
// weigh the hidden hands as they do in the auction (the older declaration ignores them).
[[nodiscard]] inline auto planDeclaration(const Turn& turn, const std::vector<Contract>& allowed, const Budget& budget)
    -> std::optional<TalonGroup>
{
    if (std::empty(allowed) or count(turn.hand) != Tricks + 2) { return std::nullopt; }
    const auto problem = TalonProblem{
        .seat = turn.seat,
        .forehand = turn.forehand,
        .ladder = allowed,
        .steps = {0uz},
        .claims = bidClaims(turn.bids, turn.seat)};
    return estimateDeclaration(turn.hand, problem, declarationLimits(turn.samples), budget, turn.seed);
}

// The best declaration of a group, as `chooseDeclaration` answers: no discard when none was valued
[[nodiscard]] inline auto declarationOf(const TalonGroup& group, const std::vector<Contract>& allowed) -> Declaration
{
    const auto& action = group.actions.front();
    if (not std::isfinite(action.declared)) {
        return {.discard = 0, .contract = {}, .value = -std::numeric_limits<double>::infinity()};
    }
    return {
        .discard = group.contracts[action.contract].discard,
        .contract = allowed[action.contract],
        .value = action.declared};
}

// A fallback for a plain bid when no conditional talon estimate completed. The eventual declaration is chosen
// from averages over all sampled layouts, never by maximizing on the hidden layout of an individual deal.
// Going down three is available without knowing the talon or any of the hands.
[[nodiscard]] inline auto fallbackPlainBidValue(const Forecast& forecast, const int rank, const int seat) -> double
{
    if (rank < 0
        or rank >= static_cast<int>(std::size(BidOrder))
        or not isPlainContract(BidOrder[static_cast<std::size_t>(rank)])) {
        return -std::numeric_limits<double>::infinity();
    }
    auto value = tuning.downThreeFloor != 0.0
        ? threeDownValue(parseContract(BidOrder[static_cast<std::size_t>(rank)]), seat)
        : -std::numeric_limits<double>::infinity();
    for (auto r = rank; r < static_cast<int>(std::size(BidOrder)); ++r) {
        const auto bid = BidOrder[static_cast<std::size_t>(r)];
        if (isPlainContract(bid)) { value = std::max(value, forecast.value(parseContract(bid))); }
    }
    return value;
}

// What the last bid or answer to a contract of this thread compared, in whists, for the log of the server (the bots
// never read it): real games then tell how far the forecasts are from what happens. Empty when nothing was compared
inline thread_local auto lastDecisionNote = std::string{};

// The bot's decision, as the message a player would send
[[nodiscard]] inline auto decideTurn(const Turn& turn) -> Message
{
    using namespace std::chrono_literals;
    auto budget = Budget{};
    if (turn.samples) {
        budget.maxSamples = *turn.samples;
        budget.minSamples = *turn.samples;
    } else {
        // half a second for a card, which a trick has two of; a second and a half for the decisions a deal has few
        // of (at the speed of the deployment a second cut the sampled deals of the heavy bids and discards short)
        budget.deadline = turn.asked + (turn.stage == GameStage::PLAYING ? 500ms : 1500ms);
    }
    budget.serial = turn.serial;
    budget.expected = turn.expected;
    const auto& myId = turn.ids[static_cast<std::size_t>(turn.seat)];
    const auto mySeat = static_cast<std::size_t>(turn.seat);

    if (turn.stage == GameStage::BIDDING) {
        auto highest = turn.minBid == PREF_SEVEN ? bidRank(PREF_SIX) : -1;
        auto opponentHighest = -1;
        auto othersPassed = true;
        for (auto s = 0uz; s < Seats; ++s) {
            const auto r = bidRank(turn.bids[s]);
            highest = std::max(highest, r);
            if (s != mySeat) {
                opponentHighest = std::max(opponentHighest, r);
                if (turn.bids[s] != PREF_PASS) { othersPassed = false; }
            }
        }
        const auto& ownBid = turn.bids[mySeat];
        const auto floor = bidding::auctionFloor(turn.minBid, ownBid, opponentHighest, turn.seat == turn.forehand);
        auto next = -1;
        for (auto r = floor + 1; r < static_cast<int>(std::size(BidOrder)); ++r) {
            if (const auto bid = BidOrder[static_cast<std::size_t>(r)];
                isPlainContract(bid) and bidding::mayName(bid, ownBid, false)) {
                next = r;
                break;
            }
        }
        const auto canBid
            = [&](const std::string_view bid) { return floor < bidRank(bid) and bidding::mayName(bid, ownBid, false); };
        const auto miserAllowed = canBid(PREF_MISER);
        // Keep the option to take the talon while the ordinary misère can still be named.
        const auto miserWtAllowed = not miserAllowed and canBid(PREF_MISER_WT);
        const auto nineWtAllowed = highest >= bidRank(PREF_NINE) and canBid(PREF_NINE_WT);
        auto choice = std::string{PREF_PASS};
        if (next >= 0 or miserAllowed or miserWtAllowed or nineWtAllowed) {
            // who bid a contract has the cards for one, about, in the best strain: the bots bid the cheapest step, so
            // the suit of a bid isn't what its bidder holds
            const auto claims = bidClaims(turn.bids, turn.seat);
            const auto round = std::min(3, turn.passRound + 1);
            auto talonBudget = budget;
            if (nineWtAllowed and not turn.samples and next >= 0) {
                // Reserve the final third of the shared auction budget for the without-talon forecasts.
                talonBudget.deadline -= std::chrono::milliseconds{333};
            }
            // Passing leads to an all-pass deal when the others pass too: for sure when they have, about half the time
            // when nobody has bid yet; otherwise an opponent declares (`contestedPass`), whose contract is scored on
            // the deals of the forecast
            const auto someoneBid
                = std::ranges::any_of(turn.bids, [](const auto& b) { return not b.empty() and b != PREF_PASS; });
            const auto unanswered = std::ranges::count_if(std::views::iota(0, Seats), [&](const int s) {
                return s != turn.seat and turn.bids[static_cast<std::size_t>(s)].empty();
            });
            const auto openingChance = openingAllPassChance(turn.minBid == PREF_SEVEN, unanswered);
            const auto allPassChance = othersPassed ? 1.0 : someoneBid ? 0.0 : openingChance;
            // the price of the highest bid of the others, which a pass leaves them to play
            auto othersPrice = 0;
            for (auto s = 0; s < Seats; ++s) {
                const auto& bid = turn.bids[static_cast<std::size_t>(s)];
                if (s == turn.seat or bid.empty() or bid == PREF_PASS) { continue; }
                const auto c = parseContract(bid);
                if (c.level >= 6 or c.level == Miser) { othersPrice = std::max(othersPrice, price(c)); }
            }
            const auto opening = tuning.openingPass != 0.0 and not someoneBid and not othersPassed;
            const auto contested = tuning.contestedPass != 0.0 ? contestedPass(turn.bids, turn.seat, turn.forehand)
                                                               : std::optional<ContestedPass>{};
            // 2: only in an auction that starts at six (after an all-pass deal the trial lost)
            const auto isTrial = tuning.talonAuction != 0.0
                and next >= 0
                and not(tuning.talonAuction == 2.0 and turn.minBid == PREF_SEVEN);
            auto forecastBudget = talonBudget;
            if (isTrial and not turn.samples) {
                forecastBudget.deadline = turn.asked + (talonBudget.deadline - turn.asked) * 2 / 5;
            }
            auto pass = PassStats{};
            auto openingStats = PassStats{};
            auto forecast = Forecast{};
            if (next >= 0) {
                const auto scorePass = [&](const Layout& layout) {
                    const auto value
                        = contestedPassValue(*contested, layout, turn.seat, turn.forehand, thisThreadSolver());
                    if (value) { pass.add(*value); }
                };
                forecast = forecastBidding(
                    turn.hand,
                    turn.seat,
                    turn.forehand,
                    round,
                    claims,
                    forecastBudget,
                    turn.seed,
                    allPassChance > 0.0,
                    contested ? std::function<void(const Layout&)>{scorePass} : std::function<void(const Layout&)>{},
                    opening ? std::function<double(const Layout&, double)>{[&](const Layout& layout, double allPass) {
                        return openingPassValue(
                            turn.bids, turn.minBid, layout, turn.seat, turn.forehand, allPass, thisThreadSolver());
                    }}
                            : std::function<double(const Layout&, double)>{},
                    opening ? std::function<void(double)>{[&](double value) { openingStats.add(value); }}
                            : std::function<void(double)>{});
            } else if (contested) {
                pass = forecastContestedPass(
                    *contested, turn.hand, turn.seat, turn.forehand, claims, talonBudget, turn.seed);
            }
            const auto allPassValue = forecast.allPass / std::max(1, forecast.samples);
            const auto passValue = contested                         ? pass.value()
                : someoneBid                                         ? tuning.contestedPassPerPrice * othersPrice
                : opening and openingStats.samples >= MinPassSamples ? openingStats.mean()
                : opening ? openingFallback(turn.bids, turn.seat, allPassValue)
                          : allPassChance * allPassValue;
            const auto planned = isTrial ? planAuction(turn, {next}, talonBudget) : std::optional<TalonEstimate>{};
            if (next >= 0) {
                lastDecisionNote = std::format(
                    "pass {:+.1f}, bid {:+.1f}{}",
                    passValue,
                    planned ? planned->steps.front() : fallbackPlainBidValue(forecast, next, turn.seat),
                    planned ? " after the talon" : "");
            }
            auto best = passValue;
            if (planned and planned->steps.front() > best + tuning.talonBidMargin) {
                best = planned->steps.front();
                choice = BidOrder[static_cast<std::size_t>(next)];
            }
            if (not planned and next >= 0) {
                const auto value = fallbackPlainBidValue(forecast, next, turn.seat);
                if (value > best) {
                    best = value;
                    choice = BidOrder[static_cast<std::size_t>(next)];
                }
            }
            auto without = WithoutTalonForecast{};
            if (nineWtAllowed) {
                auto withoutBudget = budget;
                if (not turn.samples) { withoutBudget.minSamples = 1; }
                without = forecastWithoutTalon(turn.hand, turn.seat, turn.forehand, claims, withoutBudget, turn.seed);
            }
            // Require a clear gain before giving up the talon; the forecasts are both estimates.
            const auto withoutMargin = tuning.withoutMargin;
            if (miserAllowed or miserWtAllowed) {
                // The misère: a certain one is worth its exact value; any other is estimated on deals of its own, as
                // many as `MiserSamples` (in a game, within a second more than the other bids have)
                auto value = std::optional<double>{};
                if (isCertainMiser(turn.hand, turn.seat == turn.forehand)) {
                    value = values(contractOutcome(
                        {.level = Miser, .trump = NoSuit}, turn.seat, {}, std::array<int, Seats>{}))[mySeat];
                } else {
                    auto miserBudget = budget;
                    miserBudget.maxSamples = MiserSamples;
                    if (turn.samples) {
                        miserBudget.minSamples = MiserSamples;
                    } else {
                        miserBudget.minSamples = 8;
                        miserBudget.deadline += std::chrono::seconds{1};
                    }
                    const auto threshold = miserAllowed ? best : std::max(best + withoutMargin, without.nineValue);
                    value = forecastMiser(
                        turn.hand, turn.seat, turn.forehand, claims, miserAllowed, miserBudget, turn.seed, threshold);
                }
                if (value and miserAllowed and *value > passValue and *value >= best) {
                    best = *value;
                    choice = PREF_MISER;
                } else if (value and miserWtAllowed and *value > best + withoutMargin and *value >= without.nineValue) {
                    choice = PREF_MISER_WT;
                }
            }
            if (choice != PREF_MISER_WT and without.samples >= 4 and without.nineValue > best + withoutMargin) {
                choice = PREF_NINE_WT;
            }
        }
        auto msg = Bidding{};
        msg.set_player_id(myId);
        msg.set_bid(choice);
        return makeMessage(msg);
    }

    if (turn.stage == GameStage::TALON_PICKING or turn.stage == GameStage::WITHOUT_TALON) {
        auto msg = DiscardTalon{};
        msg.set_player_id(myId);
        const auto& ownBid = turn.bids[mySeat];
        if (turn.stage == GameStage::WITHOUT_TALON) {
            if (ownBid == PREF_MISER_WT) {
                msg.set_bid(ownBid);
            } else {
                const auto forecast = forecastWithoutTalon(turn.hand, turn.seat, turn.forehand, {}, budget, turn.seed);
                const auto contract = forecast.nineContract;
                const auto bid = std::ranges::find_if(BidOrder, [&](std::string_view name) {
                    return bidding::mayName(name, PREF_NINE_WT, true) and parseContract(name) == contract;
                });
                msg.set_bid(bid == BidOrder.end() ? PREF_NINE PREF_SPADE : *bid);
            }
            return makeMessage(msg);
        }
        if (ownBid == PREF_MISER and count(turn.hand) == 12) {
            // Every pair a misère may discard (`discardCandidates`), in the usual misère discard heuristic's order.
            // Treat the discarded cards as potential opponents' cards too, so the opening play can verify the same
            // certificate.
            for (const auto discard : discardCandidates(turn.hand, NoSuit, true, 66)) {
                if (not isCertainMiser(turn.hand & ~discard, turn.seat == turn.forehand)) { continue; }
                for (const auto& card : toNames(discard)) { msg.add_cards(card); }
                msg.set_bid(PREF_MISER);
                return makeMessage(msg);
            }
        }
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
        // The trial of the talon (`Tuning::talonDeclare`): the discards are screened on a few deals and the finalists
        // valued on more, with the claims of the bids; a misère keeps its own declaration, and so does a declaration
        // the trial has too little time to make
        const auto planned = tuning.talonDeclare != 0.0 and not ownBid.starts_with(PREF_MIS)
            ? planDeclaration(turn, allowed, budget)
            : std::optional<TalonGroup>{};
        const auto declaration = planned
            ? declarationOf(*planned, allowed)
            : chooseDeclaration(turn.hand, turn.seat, turn.forehand, allowed, budget, turn.seed);
        // going down three: the declarer writes three tricks of the contract to the dump, and nobody plays
        const auto downThree = threeDownValue(parseContract(ownBid), turn.seat);
        if (declaration.discard == 0 or downThree > declaration.value) {
            msg.set_bid(PREF_PASS);
            return makeMessage(msg);
        }
        for (const auto& card : toNames(declaration.discard)) { msg.add_cards(card); }
        auto name = std::string{PREF_MISER};
        for (const auto bid : BidOrder) {
            if (isPlainContract(bid) and parseContract(bid) == declaration.contract) { name = bid; }
        }
        msg.set_bid(name);
        return makeMessage(msg);
    }

    if (turn.stage == GameStage::WHISTING) {
        auto msg = Whisting{};
        msg.set_player_id(myId);
        auto choice = Whist::Whist;
        const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
        const auto isMiserOrTen = turn.contract.level == Miser or turn.contract.level == 10;
        if (isMiserOrTen and turn.humans[partner]) {
            // a bot defending a misère or a ten beside a human leaves the catch to the human: it trusts until the
            // human has trusted too, and then catches
            const auto& partnerChoice = turn.whisting[partner];
            choice
                = not partnerChoice.empty() and parseWhist(partnerChoice) == Whist::Pass ? Whist::Whist : Whist::Pass;
        } else if (isMiserOrTen and turn.humans[static_cast<std::size_t>(turn.declarer)]) {
            // the misère or ten of a human against two bots: the first to answer catches, the other trusts
            choice = turn.whisting[partner].empty() ? Whist::Whist : Whist::Pass;
        } else if (isMiserOrTen) {
            const auto& partnerChoice = turn.whisting[partner];
            const auto partnerWhist = partnerChoice.empty() ? std::nullopt : std::optional{parseWhist(partnerChoice)};
            const auto forecast = forecastDefence(
                turn.hand, turn.seat, turn.declarer, turn.forehand, turn.contract, turn.talon, budget, turn.seed);
            const auto score
                = trustValues(forecast, turn.contract, turn.seat, turn.declarer, partnerWhist, turn.trustCheck);
            choice = score[0] > score[1] or forecast.samples.empty() ? Whist::Whist : Whist::Pass;
        } else if (turn.contract.level >= 6 and turn.contract.level <= 9) {
            const auto& partnerChoice = turn.whisting[partner];
            // a whister who passed before and is asked again: the partner has half-whisted; a partner who hasn't
            // decided yet is guessed in each deal
            const auto partnerWhist = not turn.whisting[mySeat].empty() ? std::optional{Whist::HalfWhist}
                : partnerChoice.empty()                                 ? std::nullopt
                                                                        : std::optional{parseWhist(partnerChoice)};
            const auto forecast = forecastDefence(
                turn.hand,
                turn.seat,
                turn.declarer,
                turn.forehand,
                turn.contract,
                turn.talon,
                budget,
                turn.seed,
                partnerWhist);
            // the legal answers that follow a first defender's pass, or a half-whist, are in the values
            // (`defenceChoices`)
            const auto value
                = defenceChoices(forecast, turn.contract, turn.seat, turn.declarer, partnerWhist, turn.canHalfWhist);
            // a whist of an eight or nine must show a margin over the pass (`Tuning::whistMargin8`, `whistMargin9`)
            const auto margin = turn.contract.level == 8 ? tuning.whistMargin8
                : turn.contract.level == 9               ? tuning.whistMargin9
                                                         : 0.0;
            lastDecisionNote = std::format("whist {:+.1f}, pass {:+.1f}", value.whist, value.pass);
            choice = value.whist >= value.pass + margin ? Whist::Whist : Whist::Pass;
            if (turn.canHalfWhist and value.half > std::max(value.whist, value.pass)) { choice = Whist::HalfWhist; }
        }
        msg.set_choice(choice == Whist::Whist ? PREF_WHIST : choice == Whist::HalfWhist ? PREF_HALF_WHIST : PREF_PASS);
        return makeMessage(msg);
    }

    if (turn.stage == GameStage::HOW_TO_PLAY) {
        auto msg = HowToPlay{};
        msg.set_player_id(myId);
        auto open = false;
        if (turn.declarer >= 0 and turn.seat != turn.declarer) {
            const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
            open = turn.whisting[partner] == PREF_PASS
                and chooseOpenWhist(
                       turn.hand,
                       turn.seat,
                       turn.declarer,
                       turn.forehand,
                       turn.contract,
                       turn.talon,
                       Whist::Pass,
                       budget,
                       turn.seed);
        }
        msg.set_choice(open ? PREF_OPENLY : "Closed");
        return makeMessage(msg);
    }

    auto msg = PlayCard{};
    msg.set_player_id(turn.ids[static_cast<std::size_t>(turn.toMove)]);
    auto card = -1;
    const auto& position = turn.play.position;
    // A certain misère plays by its certificate, while the hand still has it (the opponents may hold any card not yet
    // played, the trick's included); any other misère searches as other contracts do
    if (turn.contract.level == Miser
        and turn.seat == turn.declarer
        and turn.toMove == turn.declarer
        and canAlwaysDuck(turn.hand, ~(turn.hand | turn.play.gone))) {
        if (position.trickNo == 0 and position.played == 0) {
            card = guaranteedMiserLead(turn.hand);
        } else if (position.played > 0) {
            const auto follow = turn.legal & suitCards(position.lead);
            if (follow == 0) {
                card = highest(turn.legal);
            } else if (position.best >= 0) {
                const auto below = follow & (bit(position.best) - 1);
                if (below != 0) { card = highest(below); }
            }
        }
    }
    msg.set_card(decode(card >= 0 ? card : chooseDefendingCard(turn.play, turn.legal, budget, turn.seed)));
    return makeMessage(msg);
}

} // namespace pref::bot
