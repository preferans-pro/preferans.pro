// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

// The viewers of a practice table: friends of its players who watch the game. A viewer takes no seat (they stay alone
// at a table of their own) and is shown what their friend is sent, wrapped in `SpectatorUpdate`, so that it isn't
// taken for the viewer's own table, and the hands of the other friends who play there. Of the cards that a human who
// isn't their friend holds they are told nothing, whatever the friend they watch sees: only what is played.
// Everything here is on the strand of the watched table.

#pragma once

#include "common/common.hpp"
#include "common/proto.hpp"
#include "server.hpp"
#include "transport.hpp"

#include <range/v3/all.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pref {

inline constexpr auto MaxSpectatorsPerTable = 8uz;

// The channel of a client that has missed a message it can't do without: nothing more is sent, and the connection is
// closed as soon as there is room for that. The client reconnects and is sent the whole state again.
inline auto closeOutOfSync(const Table& table, const ChannelPtr& ch) -> void
{
    if (table.dealScope == nullptr) { return; }
    table.dealScope->spawn(
        stdx::starts_on(table.sch, sendClose(ch, OutOfSyncReason)) | stdx::upon_error(Detached("closeOutOfSync")));
}

// To a player of a practice table, without waiting (see `sendToPracticePlayer`), and not to their viewers
inline auto trySendToPracticePlayer(const Table& table, const Player& player, std::string payload) -> void
{
    const auto& ch = player.conn.ch;
    if (not ch or player.conn.outOfSync) { return; }
    if (trySendToOne(ch, std::move(payload)) or not ch->is_open()) { return; }
    player.conn.outOfSync = true;
    PREF_W("{}, playerId: {}, error: the channel is full, the connection is closed", PREF_V(table.id), player.id);
    closeOutOfSync(table, ch);
}

// To a viewer, without waiting: one who doesn't keep up is let go, the others and the game go on
inline auto trySendToSpectator(const Table& table, Watch& watch, std::string payload) -> void
{
    if (watch.isLagging or trySendToOne(watch.ch, std::move(payload)) or not watch.ch->is_open()) { return; }
    watch.isLagging = true;
    watch.isOver = true;
    PREF_W("{}, viewerId: {}, error: the channel is full, the connection is closed", PREF_V(table.id), watch.viewerId);
    closeOutOfSync(table, watch.ch);
}

[[nodiscard]] inline auto makeSpectateState(const TableId tableId, const PlayerIdView friendId, std::string error = {})
    -> std::string
{
    auto result = SpectateState{};
    result.set_table_id(tableId);
    result.set_friend_id(friendId);
    result.set_error(std::move(error));
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeSpectatorUpdate(const TableId tableId, Message message) -> std::string
{
    auto result = SpectatorUpdate{};
    result.set_table_id(tableId);
    *result.mutable_message() = std::move(message);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeSpectatorList(const Table& table) -> std::string
{
    auto result = SpectatorList{};
    result.set_table_id(table.id);
    for (const auto& [viewerId, watch] : table.spectators) {
        if (watch->isOver) { continue; }
        auto* viewer = result.add_viewers();
        viewer->set_player_id(viewerId);
        viewer->set_player_name(watch->viewerName);
    }
    return makeMessage(result).SerializeAsString();
}

// The viewers who are gone are told so and forgotten, and then, or when the roster has grown, the players and the
// viewers get the roster. A viewer may turn out to lag while it is sent, which changes the roster again.
inline auto updateSpectators(const Table& table, bool isChanged = false) -> void
{
    while (true) {
        const auto removed = std::erase_if(table.spectators, [&](const auto& entry) {
            auto& watch = *entry.second;
            if (not watch.isOver) { return false; }
            trySendToSpectator(table, watch, makeSpectateState(0, {}));
            return true;
        });
        if (removed == 0 and not isChanged) { return; }
        isChanged = false;
        const auto payload = makeSpectatorList(table);
        for (const auto& player : table.players | rv::values) { trySendToPracticePlayer(table, player, payload); }
        for (const auto& watch : table.spectators | rv::values) { trySendToSpectator(table, *watch, payload); }
    }
}

// The game is over: nobody watches it anymore
inline auto endAllSpectating(const Table& table) -> void
{
    for (const auto& watch : table.spectators | rv::values) { watch->isOver = true; }
    updateSpectators(table);
}

// What a viewer is shown of a message
struct SpectatorView {
    Message message;
    std::uint64_t reactedTo{}; // the message a reaction is for, zero for anything else
};

// What a viewer is shown of a message their friend is sent: nothing unless it is of the game or of what is written and
// said at the table. Of those, what is the friend's own (their pauses, what a reconnection restores, the odds, the
// voice chat) is taken out.
[[nodiscard]] inline auto toSpectatorView(const std::string& payload) -> std::optional<SpectatorView>
{
    auto message = Message{};
    if (not message.ParseFromString(payload)) { return {}; }
    const auto method = std::string_view{message.method()};
    static constexpr auto AsTheyAre
        = std::to_array<std::string_view>({"Bidding",      "DealCards",   "DealFinished",  "DiscardTalon",
                                           "Forehand",     "HowToPlay",   "Ladder",        "LostOnTime",
                                           "MakeOffer",    "MiserCards",  "OpenTalon",     "OpenWhistPlay",
                                           "PartyMessage", "PartyTyping", "PlayCard",      "PlayerConnectionChanged",
                                           "PlayerLeft",   "PlayerTurn",  "PlayerUpdated", "ScoreSheetState",
                                           "SpeechBubble", "TableOrder",  "TrickFinished", "TurnClock",
                                           "Whisting"});
    if (rng::contains(AsTheyAre, method)) { return SpectatorView{.message = std::move(message)}; }
    if (method == "PartyReaction") {
        const auto reaction = makeMethod<PartyReaction>(message);
        if (not reaction) { return {}; }
        const auto reactedTo = reaction->message_id();
        return SpectatorView{.message = std::move(message), .reactedTo = reactedTo};
    }
    if (method == "PartyState") {
        auto state = makeMethod<PartyState>(message);
        if (not state or not state->error().empty()) { return {}; }
        state->clear_decision_odds_enabled();
        for (auto& player : *state->mutable_players()) { player.clear_subscription(); }
        return SpectatorView{.message = makeMessage(*state)};
    }
    if (method == "GameState") {
        auto state = makeMethod<GameState>(message);
        if (not state) { return {}; }
        state->clear_decision_odds_enabled();
        state->clear_offered_this_turn();
        state->clear_hand_revealed();
        return SpectatorView{.message = makeMessage(*state)};
    }
    if (method == "GamePauseState") {
        auto state = makeMethod<GamePauseState>(message);
        // a refusal answers the friend alone
        if (not state or not state->blocked_method().empty()) { return {}; }
        state->clear_pauses_left();
        state->clear_resume_after_ms();
        return SpectatorView{.message = makeMessage(*state)};
    }
    return {};
}

// Whether the viewer may see the cards that `ownerId` holds: a bot's, as their friend does, and the friend's. No other
// human's, a friend of the viewer's included, and nobody's who isn't at the table.
[[nodiscard]] inline auto maySeeHand(const Table& table, const Watch& watch, const PlayerIdView ownerId) -> bool
{
    const auto it = table.players.find(ownerId);
    return it != std::end(table.players) and (it->second.isBot or ownerId == watch.friendId);
}

// The one who plays the contract, when exactly one does: whose cards `MiserCards` tells
[[nodiscard]] inline auto soleDeclarerId(const Table& table) -> std::optional<Player::Id>
{
    auto result = std::optional<Player::Id>{};
    for (const auto& [playerId, player] : table.players) {
        if (std::empty(player.bid) or player.bid == PREF_PASS) { continue; }
        if (result) { return {}; }
        result = playerId;
    }
    return result;
}

// What the viewer may be told of a message of the table, when it has cards that somebody holds: nothing, or all of it
// but those cards. What can't be told whose cards it has isn't sent.
[[nodiscard]] inline auto withoutHiddenCards(const Table& table, const Watch& watch, const Message& message)
    -> std::optional<Message>
{
    const auto method = std::string_view{message.method()};
    if (method == "DealCards") {
        const auto cards = makeMethod<DealCards>(message);
        if (not cards or not maySeeHand(table, watch, cards->player_id())) { return {}; }
    } else if (method == "DiscardTalon") {
        const auto discard = makeMethod<DiscardTalon>(message);
        if (not discard or discard->player_id() != watch.friendId) { return {}; }
    } else if (method == "MiserCards") {
        const auto declarerId = soleDeclarerId(table);
        if (not declarerId or not maySeeHand(table, watch, *declarerId)) { return {}; }
    } else if (method == "PlayerTurn") {
        auto turn = makeMethod<PlayerTurn>(message);
        if (not turn) { return {}; }
        if (turn->talon_size() != 0 and not maySeeHand(table, watch, turn->player_id())) {
            turn->clear_talon();
            return makeMessage(*turn);
        }
    }
    return message;
}

// Every message of the table that a viewer is shown goes through here
inline auto sendViewToSpectator(const Table& table, Watch& watch, const SpectatorView& view) -> void
{
    if (watch.isOver or (view.reactedTo != 0 and view.reactedTo <= watch.partyMessageAtJoin)) { return; }
    const auto message = withoutHiddenCards(table, watch, view.message);
    if (not message) { return; }
    trySendToSpectator(table, watch, makeSpectatorUpdate(table.id, *message));
}

// The viewers of the friend `friendId` are shown what the friend is sent, or what they have done themselves
inline auto mirrorToSpectators(const Table& table, const PlayerIdView friendId, const std::string& payload) -> void
{
    const auto isTheirs = [&](const WatchPtr& watch) { return watch->friendId == friendId and not watch->isOver; };
    if (rng::none_of(table.spectators | rv::values, isTheirs)) { return; }
    const auto view = toSpectatorView(payload);
    if (not view) { return; }
    for (const auto& watch : table.spectators | rv::values) {
        if (watch->friendId == friendId) { sendViewToSpectator(table, *watch, *view); }
    }
    updateSpectators(table);
}

} // namespace pref
