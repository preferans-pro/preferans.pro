// SPDX-License-Identifier: AGPL-3.0-only
// A simpler practice bot, the reference of the arena (`test_arena.cpp`): card play by rollouts of a heuristic policy,
// with an exact search of the last three tricks, and bids by the tricks its rollouts expect.
#pragma once

#include "common/proto.hpp"

#include <common/common.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pref::reference_bot {

struct Position {
    std::array<CardsNames, 3> visibleHands;
    std::array<int, 3> handSizes{};
    std::array<int, 3> tricksTaken{};
    // Bits, in order: spades, clubs, hearts, diamonds.
    std::array<unsigned, 3> voidSuits{};
    CardsNames unavailable;
    CardsNames trick;
    std::string leadSuit, trump;
    int turn{}, declarer{-1};
    // Of an all-pass deal: the seat that leads the first three tricks (the first two under the talon cards)
    int forehand{-1};
    bool miser{}, passGame{};
};

namespace detail {

inline constexpr auto index(int value) -> std::size_t
{ return static_cast<std::size_t>(value); }

// Cards are encoded suit-major, from seven to ace.
inline constexpr std::array<std::string_view, 4> suits{PREF_SPADES, PREF_CLUBS, PREF_HEARTS, PREF_DIAMONDS};
inline constexpr std::array<std::string_view, 8> ranks{
    PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};

inline auto suitIndex(std::string_view suit) -> int
{
    for (int i = 0; i < 4; ++i) {
        if (suits[index(i)] == suit) { return i; }
    }
    return -1;
}

inline auto encode(std::string_view card) -> int
{
    const auto at = card.find(PREF_OF_);
    if (at == std::string_view::npos) { return -1; }
    const auto suit = suitIndex(card.substr(at + 4));
    for (int r = 0; r < 8; ++r) {
        if (suit >= 0 and ranks[index(r)] == card.substr(0, at)) { return suit * 8 + r; }
    }
    return -1;
}

inline auto beats(int card, int best, int lead, int trump) -> bool
{
    if (card / 8 == best / 8) { return card % 8 > best % 8; }
    if (trump >= 0 and card / 8 == trump) { return true; }
    if (trump >= 0 and best / 8 == trump) { return false; }
    return card / 8 == lead;
}

struct Deal {
    std::array<std::vector<int>, 3> hands;
    std::vector<int> rest; // the unknown cards in no hand: the closed talon, in a random order
};

// Randomized constrained assignment. The unused cards include the unknown talon.
inline auto assign(Deal& deal, std::vector<int>& pool, const Position& pos, std::mt19937_64& rng) -> bool
{
    std::array<int, 3> missing{};
    for (std::size_t s = 0; s < 3; ++s) {
        missing[s] = std::max(0, pos.handSizes[s] - static_cast<int>(deal.hands[s].size()));
    }
    std::shuffle(pool.begin(), pool.end(), rng);
    // Seats are filled in order; backtracking handles uneven void constraints.
    int budget = 10000;
    auto place = [&](auto&& self, std::size_t seat) -> bool {
        if (--budget < 0) { return false; }
        while (seat < 3 and missing[seat] == 0) { ++seat; }
        if (seat == 3) { return true; }
        for (std::size_t i = 0; i < pool.size(); ++i) {
            const int c = pool[i];
            if (c < 0 or (pos.voidSuits[seat] & (1u << (c / 8)))) { continue; }
            pool[i] = -1;
            deal.hands[seat].push_back(c);
            --missing[seat];
            if (self(self, seat)) { return true; }
            ++missing[seat];
            deal.hands[seat].pop_back();
            pool[i] = c;
        }
        return false;
    };
    if (not place(place, 0)) { return false; }
    for (const int c : pool) {
        if (c >= 0) { deal.rest.push_back(c); }
    }
    return true;
}

inline auto sample(const Position& pos, std::mt19937_64& rng, Deal& deal) -> bool
{
    std::array<bool, 32> used{};
    const auto mark = [&](const CardsNames& cards) {
        for (const auto& name : cards) {
            const int c = encode(name);
            if (c >= 0) { used[index(c)] = true; }
        }
    };
    mark(pos.unavailable);
    mark(pos.trick);
    deal = {};
    for (std::size_t s = 0; s < 3; ++s) {
        for (const auto& name : pos.visibleHands[s]) {
            const int c = encode(name);
            if (c >= 0 and not used[index(c)]) {
                used[index(c)] = true;
                deal.hands[s].push_back(c);
            }
        }
    }
    std::vector<int> pool;
    for (int c = 0; c < 32; ++c) {
        if (not used[index(c)]) { pool.push_back(c); }
    }
    return assign(deal, pool, pos, rng);
}

inline auto options(const std::vector<int>& hand, int lead, int trump) -> std::vector<int>
{
    std::vector<int> result;
    if (lead >= 0) {
        for (int c : hand) {
            if (c / 8 == lead) { result.push_back(c); }
        }
        if (not result.empty()) { return result; }
        if (trump >= 0) {
            for (int c : hand) {
                if (c / 8 == trump) { result.push_back(c); }
            }
            if (not result.empty()) { return result; }
        }
    }
    return hand;
}

inline auto sameSide(int a, int b, const Position& pos) -> bool
{
    if (pos.passGame or pos.declarer < 0) { return a == b; }
    return (a == pos.declarer) == (b == pos.declarer);
}

// A fast, imperfect-information-friendly rollout policy: protect partner's winner,
// use the cheapest winning card, and keep high cards and trumps for later.
inline auto policy(
    const std::vector<int>& legal,
    const std::vector<int>& hand,
    int seat,
    int best,
    int winner,
    int lead,
    int trump,
    const Position& pos) -> int
{
    int chosen = legal.front();
    double bestValue = -1e9;
    for (int c : legal) {
        const bool wins = best < 0 or beats(c, best, lead < 0 ? c / 8 : lead, trump);
        const bool wantWin = pos.passGame ? false : (pos.miser ? seat != pos.declarer : true);
        const bool partnerWinning = winner >= 0 and sameSide(seat, winner, pos) and seat != winner;
        double value = -0.07 * (c % 8) - (c / 8 == trump ? 0.32 : 0.0);
        if (best >= 0) {
            if (pos.miser and seat != pos.declarer) {
                // In miser, defenders want the declarer to win, not themselves.
                value += wins ? (winner == pos.declarer ? -2.0 : 0.0) : (winner == pos.declarer ? 2.0 : 0.0);
            } else if (wantWin) {
                value += wins ? (partnerWinning ? -0.6 : 1.8) : 0.0;
            } else {
                value += wins ? -1.8 : 0.0;
                // Discard dangerous high cards when not winning.
                if (not wins) { value += 0.13 * (c % 8); }
            }
        } else {
            const auto length = std::count_if(hand.begin(), hand.end(), [&](int x) { return x / 8 == c / 8; });
            if (wantWin) {
                value += 0.15 * static_cast<double>(length) + 0.14 * (c % 8);
            } else {
                value -= 0.08 * (c % 8);
            }
        }
        if (value > bestValue) {
            bestValue = value;
            chosen = c;
        }
    }
    return chosen;
}

inline auto rollout(Deal deal, const Position& pos, int firstCard) -> double
{
    int seat = pos.turn;
    const int trump = suitIndex(pos.trump);
    int lead = suitIndex(pos.leadSuit);
    int best = -1, winner = -1;
    int count = 0;
    for (const auto& name : pos.trick) {
        const int c = encode(name);
        if (c < 0) { continue; }
        const int player = (pos.turn + 3 - static_cast<int>(pos.trick.size()) + count) % 3;
        if (lead < 0) { lead = c / 8; }
        if (best < 0 or beats(c, best, lead, trump)) {
            best = c;
            winner = player;
        }
        ++count;
    }
    auto tricks = pos.tricksTaken;
    bool first = true;
    // At most ten tricks, including the partially played one.
    for (int steps = 0; steps < 30; ++steps) {
        auto& hand = deal.hands[index(seat)];
        if (hand.empty()) { break; }
        auto legal = options(hand, lead, trump);
        int c = first ? firstCard : policy(legal, hand, seat, best, winner, lead, trump, pos);
        first = false;
        auto it = std::find(hand.begin(), hand.end(), c);
        if (it == hand.end()) { break; }
        hand.erase(it);
        if (lead < 0) { lead = c / 8; }
        if (best < 0 or beats(c, best, lead, trump)) {
            best = c;
            winner = seat;
        }
        if (++count == 3) {
            ++tricks[index(winner)];
            seat = winner;
            count = 0;
            lead = -1;
            best = -1;
            winner = -1;
            // All-pass: forehand leads the first three tricks, the second one under the second talon card
            const auto completed = tricks[0] + tricks[1] + tricks[2];
            if (pos.passGame and pos.forehand >= 0 and pos.forehand < 3 and (completed == 1 or completed == 2)) {
                seat = pos.forehand;
                if (completed == 1 and not deal.rest.empty()) { lead = deal.rest.front() / 8; }
            }
        } else {
            seat = (seat + 1) % 3;
        }
    }
    if (pos.passGame or pos.declarer < 0) { return -tricks[index(pos.turn)]; }
    const double declarerTricks = tricks[index(pos.declarer)];
    if (pos.miser) { return pos.turn == pos.declarer ? -declarerTricks : declarerTricks; }
    return pos.turn == pos.declarer ? declarerTricks : -declarerTricks + 0.15 * tricks[index(pos.turn)];
}

// Perfect-information partnership search on one sampled deal. This optimizes
// declarer's trick count (reversed for miser); the contract level is not in
// Position, so making a particular contract cannot be scored here.
struct Endgame {
    Deal deal;
    std::array<int, 3> tricks;
    int seat, lead, best, winner, count;
};

inline auto play(Endgame& state, int card, int trump) -> bool
{
    auto& hand = state.deal.hands[index(state.seat)];
    const auto it = std::find(hand.begin(), hand.end(), card);
    if (it == hand.end()) { return false; }
    hand.erase(it);
    if (state.lead < 0) { state.lead = card / 8; }
    if (state.best < 0 or beats(card, state.best, state.lead, trump)) {
        state.best = card;
        state.winner = state.seat;
    }
    if (++state.count == 3) {
        ++state.tricks[index(state.winner)];
        state.seat = state.winner;
        state.lead = state.best = state.winner = -1;
        state.count = 0;
    } else {
        state.seat = (state.seat + 1) % 3;
    }
    return true;
}

inline auto endgameSearch(
    Endgame state, const Position& pos, int trump, int& budget, bool& complete, int alpha, int beta) -> int
{
    if (--budget < 0) {
        complete = false;
        return 0;
    }
    const auto& hand = state.deal.hands[index(state.seat)];
    if (hand.empty()) {
        const int taken = state.tricks[index(pos.declarer)];
        const bool maximizeDeclarer = (pos.turn == pos.declarer) != pos.miser;
        return maximizeDeclarer ? taken : -taken;
    }
    const bool maximize = sameSide(state.seat, pos.turn, pos);
    int value = maximize ? -100 : 100;
    for (const int card : options(hand, state.lead, trump)) {
        auto next = state;
        play(next, card, trump);
        const int child = endgameSearch(std::move(next), pos, trump, budget, complete, alpha, beta);
        if (not complete) { return 0; }
        if (maximize) {
            value = std::max(value, child);
            alpha = std::max(alpha, value);
        } else {
            value = std::min(value, child);
            beta = std::min(beta, value);
        }
        if (alpha >= beta) { break; }
    }
    return value;
}

// Evaluate every candidate within one shared budget. If any branch exceeds it,
// use rollouts for the entire sample rather than mixing incomparable estimates.
inline auto endgameScores(const Deal& deal, const Position& pos, const CardsNames& legal, std::vector<double>& scores)
    -> bool
{
    if (pos.passGame or pos.declarer < 0 or pos.declarer >= 3) { return false; }
    for (const auto& hand : deal.hands) {
        if (hand.size() > 3) { return false; }
    }
    Endgame initial{deal, pos.tricksTaken, pos.turn, suitIndex(pos.leadSuit), -1, -1, 0};
    const int trump = suitIndex(pos.trump);
    for (const auto& name : pos.trick) {
        const int card = encode(name);
        if (card < 0) { return false; }
        const int player = (pos.turn + 3 - static_cast<int>(pos.trick.size()) + initial.count) % 3;
        if (initial.lead < 0) { initial.lead = card / 8; }
        if (initial.best < 0 or beats(card, initial.best, initial.lead, trump)) {
            initial.best = card;
            initial.winner = player;
        }
        ++initial.count;
    }
    int budget = 20000;
    bool complete = true;
    for (std::size_t i = 0; i < legal.size(); ++i) {
        auto state = initial;
        if (not play(state, encode(legal[i]), trump)) { return false; }
        scores[i] = endgameSearch(std::move(state), pos, trump, budget, complete, -100, 100);
        if (not complete) { return false; }
    }
    return true;
}

} // namespace detail

// The caller supplies the rules-authoritative legal set, including any special
// first-trick restrictions. An empty set has no legal answer.
[[nodiscard]] inline auto chooseCard(const Position& pos, const CardsNames& legal, std::uint64_t seed) -> CardName
{
    if (legal.empty()) { return {}; }
    if (legal.size() == 1 or pos.turn < 0 or pos.turn >= 3) { return legal.front(); }
    std::mt19937_64 rng(seed);
    std::vector<double> scores(legal.size());
    int samples = 0;
    for (int n = 0; n < 80 and samples < 64; ++n) {
        detail::Deal deal;
        if (not detail::sample(pos, rng, deal)) { continue; }
        ++samples;
        std::vector<double> exact(legal.size());
        const bool solved = detail::endgameScores(deal, pos, legal, exact);
        for (std::size_t i = 0; i < legal.size(); ++i) {
            const int c = detail::encode(legal[i]);
            const auto& hand = deal.hands[detail::index(pos.turn)];
            if (c >= 0 and std::find(hand.begin(), hand.end(), c) != hand.end()) {
                scores[i] += solved ? exact[i] : detail::rollout(deal, pos, c);
            } else {
                scores[i] -= 1000;
            }
        }
    }
    if (samples == 0) { return legal.front(); }
    return legal[static_cast<std::size_t>(std::max_element(scores.begin(), scores.end()) - scores.begin())];
}

// Expected declarer tricks against randomly distributed hands, using the same
// rollout policy as card play. The cards left over are an unknown talon; `dead` are out of play (the declarer's
// own discards), so no opponent is dealt them.
[[nodiscard]] inline auto estimateContract(const CardsNames& hand, std::string_view trump, const CardsNames& dead = {})
    -> double
{
    if (hand.empty()) { return 0.0; }
    Position pos;
    pos.visibleHands[0] = hand;
    pos.unavailable = dead;
    pos.handSizes = {static_cast<int>(hand.size()), static_cast<int>(hand.size()), static_cast<int>(hand.size())};
    pos.declarer = 0;
    pos.trump = trump;
    std::mt19937_64 rng(0x707265666572616eULL);
    double total = 0;
    int count = 0;
    for (int n = 0; n < 112 and count < 96; ++n) {
        detail::Deal deal;
        if (not detail::sample(pos, rng, deal) or deal.hands[0].empty()) { continue; }
        const auto legal = deal.hands[0];
        const int first = detail::policy(legal, legal, 0, -1, -1, -1, detail::suitIndex(trump), pos);
        total += detail::rollout(deal, pos, first);
        ++count;
    }
    return count ? total / count : 0.0;
}

} // namespace pref::reference_bot
namespace pref::reference_bot {

inline auto legalCards(const CardsNames& hand, const std::string_view leadSuit, const std::string_view trump)
    -> CardsNames
{
    if (leadSuit.empty()) { return hand; }
    const auto hasSuit = [&](const std::string_view suit) {
        return not suit.empty()
            and std::any_of(hand.begin(), hand.end(), [&](const auto& card) { return cardSuit(card) == suit; });
    };
    const auto required = hasSuit(leadSuit) ? leadSuit : hasSuit(trump) ? trump : std::string_view{};
    CardsNames result;
    for (const auto& card : hand) {
        if (required.empty() or cardSuit(card) == required) { result.push_back(card); }
    }
    return result;
}

// A copy of public information and the acting bot's cards. Never holds a table reference.
struct Turn {
    GameStage stage{};
    std::string playerId;
    CardsNames hand;
    std::vector<std::string> bids;
    std::string ownBid;
    std::string minBid;
    std::string contract;
    bool canHalfWhist{};
    bool trustCheck{};
    Position position;
    CardsNames legal;
    std::uint64_t seed{};
};

inline auto decideTurn(const Turn& turn) -> Message
{
    constexpr auto bids = std::array<std::string_view, 29>{
        PREF_SIX PREF_SPADE,
        PREF_SIX PREF_CLUB,
        PREF_SIX PREF_DIAMOND,
        PREF_SIX PREF_HEART,
        PREF_SIX,
        PREF_SEVEN PREF_SPADE,
        PREF_SEVEN PREF_CLUB,
        PREF_SEVEN PREF_DIAMOND,
        PREF_SEVEN PREF_HEART,
        PREF_SEVEN,
        PREF_EIGHT PREF_SPADE,
        PREF_EIGHT PREF_CLUB,
        PREF_EIGHT PREF_DIAMOND,
        PREF_EIGHT PREF_HEART,
        PREF_EIGHT,
        PREF_MISER,
        PREF_NINE PREF_SPADE,
        PREF_NINE PREF_CLUB,
        PREF_NINE PREF_DIAMOND,
        PREF_NINE PREF_HEART,
        PREF_NINE,
        PREF_MISER_WT,
        PREF_NINE_WT,
        PREF_TEN PREF_SPADE,
        PREF_TEN PREF_CLUB,
        PREF_TEN PREF_DIAMOND,
        PREF_TEN PREF_HEART,
        PREF_TEN,
        PREF_PASS};
    if (turn.stage == GameStage::BIDDING) {
        int highest = turn.minBid == PREF_SEVEN ? 4 : -1;
        for (const auto& bid : turn.bids) {
            const auto it = std::find(bids.begin(), bids.end() - 1, bid);
            if (it != bids.end() - 1) { highest = std::max(highest, static_cast<int>(it - bids.begin())); }
        }
        auto best = std::string{PREF_PASS};
        auto bestMargin = 0.35;
        for (int i = std::max(0, highest + 1); i < 28; ++i) {
            const auto bid = bids[static_cast<std::size_t>(i)];
            if (bid.contains(PREF_MIS) or bid.contains(PREF_WT)) { continue; }
            const auto level = bid.starts_with(PREF_TEN) ? 10 : bid.front() - '0';
            const auto margin = estimateContract(turn.hand, getTrump(bid)) - level;
            if (margin > bestMargin) {
                bestMargin = margin;
                best = bid;
            }
        }
        Bidding msg;
        msg.set_player_id(turn.playerId);
        msg.set_bid(best);
        return makeMessage(msg);
    }
    if (turn.stage == GameStage::TALON_PICKING or turn.stage == GameStage::WITHOUT_TALON) {
        DiscardTalon msg;
        msg.set_player_id(turn.playerId);
        msg.set_bid(turn.ownBid);
        if (turn.stage == GameStage::TALON_PICKING and turn.hand.size() >= 2) {
            auto best = -std::numeric_limits<double>::infinity();
            std::size_t first = 0, second = 1;
            for (std::size_t i = 0; i < turn.hand.size(); ++i) {
                for (std::size_t j = i + 1; j < turn.hand.size(); ++j) {
                    CardsNames remaining;
                    for (std::size_t k = 0; k < turn.hand.size(); ++k) {
                        if (k != i and k != j) { remaining.push_back(turn.hand[k]); }
                    }
                    // the discarded cards are out of play: no opponent holds them
                    const auto discarded = CardsNames{turn.hand[i], turn.hand[j]};
                    const auto score = estimateContract(remaining, getTrump(turn.ownBid), discarded);
                    if (score > best) {
                        best = score;
                        first = i;
                        second = j;
                    }
                }
            }
            msg.add_cards(turn.hand[first]);
            msg.add_cards(turn.hand[second]);
        }
        return makeMessage(msg);
    }
    if (turn.stage == GameStage::WHISTING) {
        Whisting msg;
        msg.set_player_id(turn.playerId);
        const auto level = turn.contract.starts_with(PREF_TEN) ? 10
            : turn.contract.starts_with(PREF_MIS)              ? 10
                                                               : turn.contract.front() - '0';
        const auto strength = estimateContract(turn.hand, getTrump(turn.contract));
        // High contracts need fewer tricks from the defense. The trust-check
        // tiebreak must choose whist or it would restart the same decision.
        const auto threshold = level <= 6 ? 2.2 : level == 7 ? 1.5 : 0.8;
        msg.set_choice(turn.trustCheck or strength >= threshold ? PREF_WHIST : PREF_PASS);
        return makeMessage(msg);
    }
    if (turn.stage == GameStage::HOW_TO_PLAY) {
        HowToPlay msg;
        msg.set_player_id(turn.playerId);
        msg.set_choice(PREF_OPENLY);
        return makeMessage(msg);
    }
    PlayCard msg;
    msg.set_player_id(turn.playerId);
    auto card = chooseCard(turn.position, turn.legal, turn.seed);
    if (std::find(turn.legal.begin(), turn.legal.end(), card) == turn.legal.end()) { card = turn.legal.front(); }
    msg.set_card(card);
    return makeMessage(msg);
}

} // namespace pref::reference_bot
