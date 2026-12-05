// SPDX-License-Identifier: AGPL-3.0-only
// A practice bot's turn: the deal as the table has it (`DealState`), what the seat to act may know of it (`Turn`,
// made by `makeTurn`, which alone decides what a bot sees), and its decision (`decideTurn`).
#pragma once

#include "bot.hpp"
#include "bot_open_whist.hpp"
#include "bot_without_talon.hpp"
#include "common/bidding.hpp"
#include "common/proto.hpp"

#include <algorithm>
#include <array>
#include <chrono>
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

// A contract the bots name: no "without talon" ones
[[nodiscard]] inline auto isPlainContract(const std::string_view bid) -> bool
{ return not bid.contains(PREF_WT) and not bid.starts_with(PREF_MIS); }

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
             .atLeast = turn.contract.level - tuning.declarerSlack,
             .played = played});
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

// The bot's decision, as the message a player would send
[[nodiscard]] inline auto decideTurn(const Turn& turn) -> Message
{
    using namespace std::chrono_literals;
    auto budget = Budget{};
    if (turn.samples) {
        budget.maxSamples = *turn.samples;
        budget.minSamples = *turn.samples;
    } else {
        // half a second for a card, which a trick has two of; a second for the decisions a deal has one of
        budget.deadline = turn.asked + (turn.stage == GameStage::PLAYING ? 500ms : 1000ms);
    }
    budget.serial = turn.serial;
    budget.expected = turn.expected;
    const auto& myId = turn.ids[static_cast<std::size_t>(turn.seat)];
    const auto mySeat = static_cast<std::size_t>(turn.seat);

    if (turn.stage == GameStage::BIDDING) {
        auto highest = turn.minBid == PREF_SEVEN ? bidRank(PREF_SIX) : -1;
        auto othersPassed = true;
        for (auto s = 0uz; s < Seats; ++s) {
            highest = std::max(highest, bidRank(turn.bids[s]));
            if (s != mySeat and turn.bids[s] != PREF_PASS) { othersPassed = false; }
        }
        const auto& ownBid = turn.bids[mySeat];
        auto next = -1;
        for (auto r = highest + 1; r < static_cast<int>(std::size(BidOrder)); ++r) {
            if (const auto bid = BidOrder[static_cast<std::size_t>(r)];
                isPlainContract(bid) and bidding::mayName(bid, ownBid, false)) {
                next = r;
                break;
            }
        }
        const auto canBid = [&](const std::string_view bid) {
            return highest < bidRank(bid) and bidding::mayName(bid, ownBid, false);
        };
        const auto miserAllowed = canBid(PREF_MISER);
        // Keep the option to take the talon while the ordinary contract can still stay in the auction.
        const auto miserWtAllowed = not miserAllowed and canBid(PREF_MISER_WT);
        const auto nineWtAllowed = highest >= bidRank(PREF_NINE) and canBid(PREF_NINE_WT);
        auto choice = std::string{PREF_PASS};
        if (next >= 0 or miserAllowed or miserWtAllowed or nineWtAllowed) {
            // who bid a contract has the cards for one, about
            auto claims = std::vector<Claim>{};
            for (auto s = 0; s < Seats; ++s) {
                const auto contract = parseContract(turn.bids[static_cast<std::size_t>(s)]);
                if (s != turn.seat and contract.level >= 6) {
                    claims.push_back(
                        {.seat = s, .trump = contract.trump, .atLeast = contract.level - tuning.bidSlack, .played = 0});
                }
            }
            const auto round = std::min(3, turn.passRound + 1);
            auto talonBudget = budget;
            const auto wantWithout = miserWtAllowed or nineWtAllowed;
            if (wantWithout and not turn.samples and (next >= 0 or miserAllowed)) {
                // Reserve the final third of the shared auction budget for the without-talon forecasts.
                talonBudget.deadline -= std::chrono::milliseconds{333};
            }
            const auto forecast = next >= 0 or miserAllowed
                ? forecastBidding(turn.hand, turn.seat, turn.forehand, round, claims, talonBudget, turn.seed)
                : Forecast{};
            // Passing leads to an all-pass deal when the others pass too: for sure when they have, about half the time
            // when nobody has bid yet; otherwise another declares, which is about even
            const auto someoneBid
                = std::ranges::any_of(turn.bids, [](const auto& b) { return not b.empty() and b != PREF_PASS; });
            const auto allPassChance = othersPassed ? 1.0 : someoneBid ? 0.0 : tuning.allPassChance;
            const auto passValue = allPassChance * forecast.allPass / std::max(1, forecast.samples);
            auto best = passValue;
            for (auto r = std::max(next, 0); next >= 0 and r < static_cast<int>(std::size(BidOrder)); ++r) {
                const auto bid = BidOrder[static_cast<std::size_t>(r)];
                if (isPlainContract(bid) and forecast.value(parseContract(bid)) > best) {
                    best = forecast.value(parseContract(bid));
                    choice = BidOrder[static_cast<std::size_t>(next)];
                }
            }
            if (const auto miserValue = forecast.value({.level = Miser, .trump = NoSuit});
                miserAllowed and miserValue > passValue and miserValue >= best) {
                best = miserValue;
                choice = PREF_MISER;
            }
            if (wantWithout) {
                auto withoutBudget = budget;
                if (not turn.samples) { withoutBudget.minSamples = 1; }
                const auto without = forecastWithoutTalon(
                    turn.hand,
                    turn.seat,
                    turn.forehand,
                    claims,
                    withoutBudget,
                    turn.seed,
                    miserWtAllowed,
                    nineWtAllowed);
                // Require a clear gain before giving up the talon; the forecasts are both estimates.
                const auto withoutMargin = tuning.withoutMargin;
                if (without.samples >= 4
                    and without.miserValue > best + withoutMargin
                    and without.miserValue >= without.nineValue) {
                    choice = PREF_MISER_WT;
                } else if (without.samples >= 4 and without.nineValue > best + withoutMargin) {
                    choice = PREF_NINE_WT;
                }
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
                const auto forecast
                    = forecastWithoutTalon(turn.hand, turn.seat, turn.forehand, {}, budget, turn.seed, false, true);
                const auto contract = forecast.nineContract;
                const auto bid = std::ranges::find_if(BidOrder, [&](std::string_view name) {
                    return bidding::mayName(name, PREF_NINE_WT, true) and parseContract(name) == contract;
                });
                msg.set_bid(bid == BidOrder.end() ? PREF_NINE PREF_SPADE : *bid);
            }
            return makeMessage(msg);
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
        const auto declaration = chooseDeclaration(turn.hand, turn.seat, turn.forehand, allowed, budget, turn.seed);
        // going down three: the declarer writes three tricks of the contract to the dump, and nobody plays
        const auto won = parseContract(ownBid);
        auto downThree = -std::numeric_limits<double>::infinity();
        if (won.level >= 6) {
            auto tricks = std::array<int, Seats>{};
            tricks[mySeat] = won.level - 3;
            downThree = values(contractOutcome(won, turn.seat, {}, tricks, true))[mySeat];
        }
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
        if (turn.contract.level == Miser or turn.contract.level == 10) {
            const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
            const auto& partnerChoice = turn.whisting[partner];
            const auto partnerWhist = partnerChoice.empty() ? std::nullopt : std::optional{parseWhist(partnerChoice)};
            const auto forecast = forecastDefence(
                turn.hand, turn.seat, turn.declarer, turn.forehand, turn.contract, turn.talon, budget, turn.seed);
            const auto score
                = trustValues(forecast, turn.contract, turn.seat, turn.declarer, partnerWhist, turn.trustCheck);
            choice = score[0] > score[1] or forecast.samples.empty() ? Whist::Whist : Whist::Pass;
        } else if (turn.contract.level >= 6 and turn.contract.level <= 9) {
            const auto partner = static_cast<std::size_t>(Seats - turn.seat - turn.declarer);
            const auto& partnerChoice = turn.whisting[partner];
            // a whister who passed before and is asked again: the partner has half-whisted; a partner who hasn't
            // decided yet is guessed in each deal
            const auto partnerWhist = not turn.whisting[mySeat].empty() ? std::optional{Whist::HalfWhist}
                : partnerChoice.empty()                                 ? std::nullopt
                                                                        : std::optional{parseWhist(partnerChoice)};
            const auto forecast = forecastDefence(
                turn.hand, turn.seat, turn.declarer, turn.forehand, turn.contract, turn.talon, budget, turn.seed);
            // a whist after the partner's half-whist turns it into a pass
            const auto partnerIfWhist = partnerWhist == Whist::HalfWhist ? std::optional{Whist::Pass} : partnerWhist;
            const auto whist
                = defenceValue(forecast, turn.contract, turn.seat, turn.declarer, Whist::Whist, partnerIfWhist);
            const auto pass
                = defenceValue(forecast, turn.contract, turn.seat, turn.declarer, Whist::Pass, partnerWhist);
            choice = whist >= pass ? Whist::Whist : Whist::Pass;
            if (turn.canHalfWhist) {
                const auto half = halfWhistValue(forecast, turn.contract, turn.seat, turn.declarer);
                if (half > std::max(whist, pass)) { choice = Whist::HalfWhist; }
            }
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
    msg.set_card(decode(chooseCard(turn.play, turn.legal, budget, turn.seed)));
    return makeMessage(msg);
}

} // namespace pref::bot
