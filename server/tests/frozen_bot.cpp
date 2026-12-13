// SPDX-License-Identifier: AGPL-3.0-only
// The frozen control of the arena: see `frozen_bot.hpp` and `frozen_bot.cmake`. Without PREF_ARENA_FROZEN this file is
// not part of the build.

#include "frozen_bot.hpp"

#ifdef PREF_ARENA_FROZEN

// The old bot, as pref::bot_frozen (generated: the snapshot of the pinned commit, with `bot` renamed while it is read)
#include "frozen_bot_include.hpp"

namespace pref::frozen {
namespace {

// The current state in the terms of the old bot. Every field of the old state is named here, so that a field the
// current bot loses doesn't go unnoticed (it stops compiling), and one it gains stays unknown to the old bot.
[[nodiscard]] auto cards(const std::vector<bot::DealState::Card>& from) -> std::vector<bot_frozen::DealState::Card>
{
    auto to = std::vector<bot_frozen::DealState::Card>{};
    to.reserve(from.size());
    for (const auto& [seat, card] : from) { to.push_back({.seat = seat, .card = card}); }
    return to;
}

[[nodiscard]] auto convert(const bot::DealState& from) -> bot_frozen::DealState
{
    auto to = bot_frozen::DealState{};
    to.ids = from.ids;
    to.stage = from.stage;
    to.toMove = from.toMove;
    to.controller = from.controller;
    to.forehand = from.forehand;
    to.hands = from.hands;
    to.bids = from.bids;
    to.whisting = from.whisting;
    to.howToPlay = from.howToPlay;
    to.tricksTaken = from.tricksTaken;
    for (const auto& trick : from.history) { to.history.push_back(cards(trick)); }
    to.trick = cards(from.trick);
    to.talonCard = from.talonCard;
    to.talon = from.talon;
    to.isTalonShown = from.isTalonShown;
    to.discarded = from.discarded;
    to.isAllPass = from.isAllPass;
    to.passRound = from.passRound;
    to.minBid = from.minBid;
    to.trustCheck = from.trustCheck;
    to.humans = from.humans;
    to.canHalfWhist = from.canHalfWhist;
    to.isDeclarerFirstMiserTurn = from.isDeclarerFirstMiserTurn;
    to.revealedSeat = from.revealedSeat;
    return to;
}

} // namespace

auto decide(const bot::DealState& state, const std::uint64_t seed, const std::optional<int> samples) -> Message
{
    auto turn = bot_frozen::makeTurn(convert(state), seed);
    turn.samples = samples;
    return bot_frozen::decideTurn(turn);
}

auto identity() -> std::string
{ return PREF_FROZEN_ID; }

} // namespace pref::frozen

#endif
