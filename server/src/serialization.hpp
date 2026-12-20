// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "table_id.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pref {

template<std::convertible_to<std::string> T, typename MutRepeatedField>
auto moveVectorToRepeated(std::vector<T>& input, MutRepeatedField& output) -> void
{
    output.Reserve(static_cast<int>(std::size(input)));
    for (auto& value : input) { output.Add(std::move(value)); }
}

[[nodiscard]] inline auto makeMessage(const void* data, const std::size_t size) -> std::optional<Message>
{
    if (auto result = Message{}; result.ParseFromArray(data, static_cast<int>(size))) { return result; }
    PREF_W("error: failed to make Message from array");
    return {};
}

// The messages made for a table take its ID first: the ID goes into the log only, not into the message

[[nodiscard]] inline auto makeLoginResponse(
    const TableId tableId,
    const GameStage stage,
    const PartyKind kind,
    const PlayerIdView playerId,
    std::string authToken,
    const PlayersIdentsView players,
    const std::string_view serverBuild = {}) -> std::string
{
    PREF_D("{}, stage: {}, {}, {}", PREF_V(tableId), GameStage_Name(stage), PREF_V(players), PREF_V(playerId));
    auto result = LoginResponse{};
    result.set_table_id(tableId);
    result.set_stage(stage);
    result.set_kind(kind);
    result.set_player_id(playerId);
    result.set_auth_token(std::move(authToken));
    if (not std::empty(serverBuild)) { result.set_server_build(serverBuild); }
    for (const auto& [id, name, subscription, avatarVersion, disconnected, reconnectLeft, bot] : players) {
        auto* p = result.add_players();
        p->set_player_id(id);
        p->set_player_name(name);
        p->set_subscription(subscription);
        p->set_avatar_version(avatarVersion);
        p->set_disconnected(disconnected);
        p->set_bot(bot);
        if (reconnectLeft) { p->set_reconnect_left_sec(*reconnectLeft); }
    }
    return makeMessage(result).SerializeAsString();
}

// A player who isn't let in has no table
[[nodiscard]] inline auto makeLoginError(std::string error) -> std::string
{
    PREF_DD(error);
    auto result = LoginResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::move(error));
    return makeMessage(result).SerializeAsString();
}

// The user is suspended: not logged in, the password is right
[[nodiscard]] inline auto makeLoginBanned(const std::int64_t until, std::string reason) -> std::string
{
    auto result = LoginResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{Banned});
    result.mutable_ban()->set_until(until);
    result.mutable_ban()->set_reason(std::move(reason));
    return makeMessage(result).SerializeAsString();
}

// As `makeLoginBanned`, for a login with a token, which stays
[[nodiscard]] inline auto makeAuthBanned(const std::int64_t until, std::string reason) -> std::string
{
    auto result = AuthResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{Banned});
    result.mutable_ban()->set_until(until);
    result.mutable_ban()->set_reason(std::move(reason));
    return makeMessage(result).SerializeAsString();
}

// The message of the maintenance, if there is one: in every language, and in English for the older clients
auto setMaintenanceText(auto& result, const LocalizedText& message) -> void
{
    if (isBlank(message)) { return; }
    result.set_maintenance(message.en());
    *result.mutable_maintenance_text() = message;
}

// The maintenance is on: a player who isn't seated isn't let in, told the message of the administrators
[[nodiscard]] inline auto makeLoginMaintenance(const LocalizedText& message) -> std::string
{
    auto result = LoginResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{Maintenance});
    setMaintenanceText(result, message);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeAuthMaintenance(const LocalizedText& message) -> std::string
{
    auto result = AuthResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{Maintenance});
    setMaintenanceText(result, message);
    return makeMessage(result).SerializeAsString();
}

// The user hasn't accepted the terms of use: not logged in, until they accept them (`LoginRequest.accept_terms`)
[[nodiscard]] inline auto makeLoginTermsRequired() -> std::string
{
    auto result = LoginResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{TermsNotAccepted});
    result.set_terms_required(true);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeDeleteAccountResponse(const TableId tableId, const DeleteAccountError error)
    -> std::string
{
    PREF_I("{}, error: {}", PREF_V(tableId), DeleteAccountError_Name(error));
    auto result = DeleteAccountResponse{};
    result.set_error(error);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeFriendRequestResponse(
    const TableId tableId, const PlayerIdView toId, const FriendRequestError error) -> std::string
{
    PREF_D("{}, {}, error: {}", PREF_V(tableId), PREF_V(toId), FriendRequestError_Name(error));
    auto result = FriendRequestResponse{};
    result.set_to_player_id(std::string{toId});
    result.set_error(error);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeChangeNameResponse(
    const TableId tableId, const ChangeNameError error, const PlayerNameView playerName) -> std::string
{
    PREF_I("{}, error: {}, {}", PREF_V(tableId), ChangeNameError_Name(error), PREF_V(playerName));
    auto result = ChangeNameResponse{};
    result.set_error(error);
    result.set_player_name(playerName);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeChangePasswordResponse(
    const TableId tableId, const ChangePasswordError error, std::string authToken = {}) -> std::string
{
    PREF_I("{}, error: {}", PREF_V(tableId), ChangePasswordError_Name(error));
    auto result = ChangePasswordResponse{};
    result.set_error(error);
    result.set_auth_token(std::move(authToken));
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeSetAvatarResponse(
    const TableId tableId, const SetAvatarError error, const AvatarVersion avatarVersion = {}) -> std::string
{
    PREF_I("{}, error: {}, {}", PREF_V(tableId), SetAvatarError_Name(error), PREF_V(avatarVersion));
    auto result = SetAvatarResponse{};
    result.set_error(error);
    result.set_avatar_version(avatarVersion);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeSignUpResponse(const SignUpError error) -> std::string
{
    PREF_I("error: {}", SignUpError_Name(error));
    auto result = SignUpResponse{};
    result.set_error(error);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeAuthResponse(
    const TableId tableId,
    const GameStage stage,
    const PartyKind kind,
    const PlayerNameView playerName,
    const PlayersIdentsView players,
    const std::string_view serverBuild = {}) -> std::string
{
    PREF_D("{}, stage: {}, {}, {}", PREF_V(tableId), GameStage_Name(stage), PREF_V(playerName), PREF_V(players));
    auto result = AuthResponse{};
    result.set_table_id(tableId);
    result.set_stage(stage);
    result.set_kind(kind);
    result.set_player_name(playerName);
    if (not std::empty(serverBuild)) { result.set_server_build(serverBuild); }
    for (const auto& [id, name, subscription, avatarVersion, disconnected, reconnectLeft, bot] : players) {
        auto* p = result.add_players();
        p->set_player_id(id);
        p->set_player_name(name);
        p->set_subscription(subscription);
        p->set_avatar_version(avatarVersion);
        p->set_disconnected(disconnected);
        p->set_bot(bot);
        if (reconnectLeft) { p->set_reconnect_left_sec(*reconnectLeft); }
    }
    return makeMessage(result).SerializeAsString();
}

// The client is running an older build and can reload: tell it to reload without seating it
[[nodiscard]] inline auto makeAuthReload(const std::string_view serverBuild) -> std::string
{
    auto result = AuthResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_server_build(serverBuild);
    result.set_reload(true);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeAuthError(std::string error) -> std::string
{
    PREF_DD(error);
    auto result = AuthResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::move(error));
    return makeMessage(result).SerializeAsString();
}

// As `makeLoginTermsRequired`, for a login with a token (`AuthRequest.accept_terms`)
[[nodiscard]] inline auto makeAuthTermsRequired() -> std::string
{
    auto result = AuthResponse{};
    result.set_stage(GameStage::UNKNOWN);
    result.set_error(std::string{TermsNotAccepted});
    result.set_terms_required(true);
    return makeMessage(result).SerializeAsString();
}

// The table the player is at from now on, or what their table has become
[[nodiscard]] inline auto makePartyState(
    const TableId tableId, const PartyKind kind, const PlayersIdentsView players, const bool decisionOddsEnabled)
    -> std::string
{
    PREF_D("{}, kind: {}, {}", PREF_V(tableId), PartyKind_Name(kind), PREF_V(players));
    auto result = PartyState{};
    result.set_table_id(tableId);
    result.set_kind(kind);
    result.set_decision_odds_enabled(decisionOddsEnabled);
    for (const auto& [id, name, subscription, avatarVersion, disconnected, reconnectLeft, bot] : players) {
        auto* p = result.add_players();
        p->set_player_id(id);
        p->set_player_name(name);
        p->set_subscription(subscription);
        p->set_avatar_version(avatarVersion);
        p->set_disconnected(disconnected);
        p->set_bot(bot);
        if (reconnectLeft) { p->set_reconnect_left_sec(*reconnectLeft); }
    }
    return makeMessage(result).SerializeAsString();
}

// The player stays where they are
[[nodiscard]] inline auto makePartyError(
    const TableId tableId, std::string error, const LocalizedText& maintenance = {}) -> std::string
{
    PREF_DD(tableId, error);
    auto result = PartyState{};
    result.set_error(std::move(error));
    setMaintenanceText(result, maintenance);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePartyInvite(
    const TableId tableId,
    const PlayerIdView fromId,
    const PlayerNameView fromName,
    const PlayerIdView toId,
    const PartyInviteKind kind,
    const std::uint64_t joinRequestId = 0) -> std::string
{
    PREF_D("{}, {}, {}, kind: {}", PREF_V(tableId), PREF_V(fromId), PREF_V(toId), PartyInviteKind_Name(kind));
    auto result = PartyInvite{};
    result.set_kind(kind);
    result.set_join_request_id(joinRequestId);
    result.set_from_player_id(fromId);
    result.set_from_player_name(fromName);
    result.set_to_player_id(toId);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePartyInviteReply(
    const TableId tableId,
    const PlayerIdView fromId,
    const PlayerIdView toId,
    const PartyInviteState state,
    const std::string_view error = {},
    const std::uint64_t joinRequestId = 0) -> std::string
{
    PREF_D(
        "{}, {}, {}, state: {}, {}",
        PREF_V(tableId),
        PREF_V(fromId),
        PREF_V(toId),
        PartyInviteState_Name(state),
        PREF_V(error));
    auto result = PartyInviteReply{};
    result.set_from_player_id(fromId);
    result.set_to_player_id(toId);
    result.set_state(state);
    result.set_error(error);
    result.set_join_request_id(joinRequestId);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePlayerJoined(
    const TableId tableId,
    const PlayerNameView playerName,
    const PlayerIdView playerId,
    const bool subscription,
    const AvatarVersion avatarVersion) -> std::string
{
    PREF_DD(tableId, playerName, playerId, subscription, avatarVersion);
    auto result = PlayerJoined{};
    result.set_player_id(playerId);
    result.set_player_name(playerName);
    result.set_subscription(subscription);
    result.set_avatar_version(avatarVersion);
    return makeMessage(result).SerializeAsString();
}

// A player at the table has a new name or a new picture
[[nodiscard]] inline auto makePlayerUpdated(
    const TableId tableId,
    const PlayerIdView playerId,
    const PlayerNameView playerName,
    const AvatarVersion avatarVersion) -> std::string
{
    PREF_DD(tableId, playerId, playerName, avatarVersion);
    auto result = PlayerUpdated{};
    result.set_player_id(playerId);
    result.set_player_name(playerName);
    result.set_avatar_version(avatarVersion);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePlayerLeft(
    const TableId tableId, PlayerId playerId, const std::int32_t penalty = 0, const std::int32_t bonus = 0)
    -> std::string
{
    PREF_DD(tableId, playerId, penalty, bonus);
    auto result = PlayerLeft{};
    result.set_player_id(std::move(playerId));
    result.set_mmr_penalty(penalty);
    result.set_mmr_bonus(bonus);
    return makeMessage(result).SerializeAsString();
}

// The connection of a player at the table is gone, or they are back: they are still at the table
[[nodiscard]] inline auto makePlayerConnectionChanged(
    const TableId tableId,
    const PlayerIdView playerId,
    const bool disconnected,
    const std::optional<std::uint32_t> reconnectLeft) -> std::string
{
    PREF_DD(tableId, playerId, disconnected);
    auto result = PlayerConnectionChanged{};
    result.set_player_id(playerId);
    result.set_disconnected(disconnected);
    if (reconnectLeft) { result.set_reconnect_left_sec(*reconnectLeft); }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeReadyCheck(
    const TableId tableId, const PlayerIdView playerId, const ReadyCheckState state, const std::uint64_t roundId = 0)
    -> std::string
{
    PREF_D("{}, {}, state: {}", PREF_V(tableId), PREF_V(playerId), ReadyCheckState_Name(state));
    auto result = ReadyCheck{};
    result.set_player_id(playerId);
    result.set_state(state);
    result.set_round_id(roundId);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeForehand(const TableId tableId, const PlayerIdView playerId) -> std::string
{
    PREF_DD(tableId, playerId);
    auto result = Forehand{};
    result.set_player_id(playerId);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeTableOrder(const TableId tableId, const std::span<const PlayerId> playerIds)
    -> std::string
{
    PREF_DD(tableId, playerIds);
    auto result = TableOrder{};
    for (const auto& playerId : playerIds) { result.add_player_id(playerId); }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeDealCards(
    const TableId tableId, const PlayerIdView playerId, const CardsNamesView hand, const bool reconnectSnapshot = false)
    -> std::string
{
    PREF_DD(tableId, playerId, hand);
    auto result = DealCards{};
    result.set_player_id(playerId);
    result.set_reconnect_snapshot(reconnectSnapshot);
    for (const auto& card : hand) { result.add_cards(card); }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePlayerTurn(
    const TableId tableId,
    const PlayerIdView playerId,
    const GameStage stage,
    std::string_view minBid,
    const bool canHalfWhist,
    const int passRound,
    const CardsNamesView talon) -> std::string
{
    PREF_T(
        "{}, {}, {}, {}{}{}",
        PREF_V(tableId),
        PREF_V(playerId),
        GameStage_Name(stage),
        PREF_V(minBid),
        PREF_B(canHalfWhist),
        PREF_B(passRound),
        PREF_M(talon));
    auto result = PlayerTurn{};
    result.set_player_id(playerId);
    result.set_stage(stage);
    result.set_min_bid(std::move(minBid));
    result.set_can_half_whist(canHalfWhist);
    result.set_pass_round(passRound);
    for (const auto& card : talon) { result.add_talon(card); }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeBidding(const TableId tableId, const PlayerIdView playerId, const std::string_view bid)
    -> std::string
{
    PREF_DD(tableId, playerId, bid);
    auto result = Bidding{};
    result.set_player_id(playerId);
    result.set_bid(bid);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeWhisting(
    const TableId tableId, const PlayerIdView playerId, const std::string_view choice) -> std::string
{
    PREF_DD(tableId, playerId, choice);
    auto result = Whisting{};
    result.set_player_id(playerId);
    result.set_choice(choice);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeHowToPlay(
    const TableId tableId, const PlayerIdView playerId, const std::string_view choice) -> std::string
{
    PREF_DD(tableId, playerId, choice);
    auto result = HowToPlay{};
    result.set_player_id(playerId);
    result.set_choice(choice);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeOpenWhistPlay(
    const TableId tableId, const PlayerIdView activeWhisterId, const PlayerIdView passiveWhisterId) -> std::string
{
    PREF_DD(tableId, activeWhisterId, passiveWhisterId);
    auto result = OpenWhistPlay{};
    result.set_active_whister_id(activeWhisterId);
    result.set_passive_whister_id(passiveWhisterId);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeOpenTalon(const TableId tableId, const CardNameView card) -> std::string
{
    PREF_DD(tableId, card);
    auto result = OpenTalon{};
    result.set_card(card);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeMiserCards(const TableId tableId, CardsNames remainingCards, CardsNames playedCards)
    -> std::string
{
    PREF_DD(tableId, remainingCards, playedCards);
    auto result = MiserCards{};
    moveVectorToRepeated(remainingCards, *result.mutable_remaining_cards());
    moveVectorToRepeated(playedCards, *result.mutable_played_cards());
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makePlayCard(const TableId tableId, const PlayerIdView playerId, const CardNameView cardName)
    -> std::string
{
    PREF_DD(tableId, playerId, cardName);
    auto result = PlayCard{};
    result.set_player_id(playerId);
    result.set_card(cardName);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeGamePauseState(
    const TableId tableId,
    const std::uint64_t pauseId,
    const PlayerIdView pausedBy,
    const std::uint32_t pausesLeft,
    const std::uint32_t resumeAfterMs,
    const std::uint32_t lockoutLeftMs,
    const std::uint64_t gameTimeMs,
    const std::string_view blockedMethod = {}) -> std::string
{
    PREF_DD(tableId, pauseId, pausedBy, pausesLeft, resumeAfterMs, lockoutLeftMs, gameTimeMs, blockedMethod);
    auto result = GamePauseState{};
    result.set_game_time_ms(gameTimeMs);
    result.set_pause_id(pauseId);
    result.set_paused_by(pausedBy);
    result.set_pauses_left(pausesLeft);
    result.set_resume_after_ms(resumeAfterMs);
    result.set_lockout_left_ms(lockoutLeftMs);
    result.set_blocked_method(blockedMethod);
    return makeMessage(result).SerializeAsString();
}

// What a reconnecting player's client has lost of its own proposals
struct OfferMemory {
    bool offeredThisTurn{};
    bool handRevealed{};
};

[[nodiscard]] inline auto makeGameState(
    const TableId tableId,
    const std::span<const CardName> lastTrick,
    const std::span<const std::pair<PlayerId, int>> playersTakenTricks,
    const std::span<const std::pair<PlayerId, int>> playersCardsLeft,
    const bool declarerOffersBlocked,
    const bool defenderOffersBlocked,
    const bool decisionOddsEnabled,
    const std::optional<OfferMemory> offerMemory = std::nullopt) -> std::string
{
    PREF_DD(tableId, lastTrick, playersTakenTricks, playersCardsLeft);
    auto result = GameState{};
    if (offerMemory) {
        result.set_offered_this_turn(offerMemory->offeredThisTurn);
        result.set_hand_revealed(offerMemory->handRevealed);
    }
    result.set_declarer_offers_blocked(declarerOffersBlocked);
    result.set_defender_offers_blocked(defenderOffersBlocked);
    result.set_decision_odds_enabled(decisionOddsEnabled);
    for (const auto& card : lastTrick) { result.add_last_trick(card); }
    for (const auto& [playerId, tricksTaken] : playersTakenTricks) {
        auto* tricks = result.add_taken_tricks();
        tricks->set_player_id(playerId);
        tricks->set_taken(tricksTaken);
    }
    for (const auto& [playerId, cardsLeft] : playersCardsLeft) {
        auto* left = result.add_cards_left();
        left->set_player_id(playerId);
        left->set_count(cardsLeft);
    }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeTrickFinished(
    const TableId tableId, const std::span<const std::pair<PlayerId, int>> playersTakenTricks) -> std::string
{
    PREF_DD(tableId, playersTakenTricks);
    auto result = TrickFinished{};
    for (const auto& [playerId, tricksTaken] : playersTakenTricks) {
        auto* tricks = result.add_tricks();
        tricks->set_player_id(playerId);
        tricks->set_taken(tricksTaken);
    }
    return makeMessage(result).SerializeAsString();
}

// The scores, the last deal's entries and its rating changes, as `DealFinished` and `ScoreSheetState` have them
template<typename Result>
auto setScores(
    Result& result,
    const ScoreSheet& scoreSheet,
    const std::map<PlayerId, std::int32_t>& lastDealMmr,
    const ScoreSheet& lastDealScoreSheet) -> void
{
    const auto fill = [](auto& map, const ScoreSheet& sheet) {
        for (const auto& [playerId, score] : sheet) {
            auto& data = map[playerId];
            for (const auto value : score.dump) { data.mutable_dump()->add_values(value); }
            for (const auto value : score.pool) { data.mutable_pool()->add_values(value); }
            for (const auto& [whistPlayerId, values] : score.whists) {
                for (const auto value : values) { (*data.mutable_whists())[whistPlayerId].add_values(value); }
            }
        }
    };
    fill(*result.mutable_score_sheet(), scoreSheet);
    for (const auto& [playerId, value] : lastDealMmr) { (*result.mutable_last_deal_mmr())[playerId] = value; }
    fill(*result.mutable_last_deal_score_sheet(), lastDealScoreSheet);
}

[[nodiscard]] inline auto makeDealFinished(
    const ScoreSheet& scoreSheet,
    const std::map<PlayerId, std::int32_t>& lastDealMmr,
    const ScoreSheet& lastDealScoreSheet,
    const auto isGameOver,
    const PlayerIdView downThreePlayerId = {}) -> std::string
{
    auto result = DealFinished{};
    setScores(result, scoreSheet, lastDealMmr, lastDealScoreSheet);
    result.set_is_game_over(isGameOver);
    if (not std::empty(downThreePlayerId)) { result.set_down_three_player_id(downThreePlayerId); }
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeScoreSheetState(
    const ScoreSheet& scoreSheet,
    const std::map<PlayerId, std::int32_t>& lastDealMmr,
    const ScoreSheet& lastDealScoreSheet) -> std::string
{
    auto result = ScoreSheetState{};
    setScores(result, scoreSheet, lastDealMmr, lastDealScoreSheet);
    return makeMessage(result).SerializeAsString();
}

[[nodiscard]] inline auto makeLadder(
    const std::map<PlayerId, std::int32_t>& mmr,
    const std::map<PlayerId, SeasonAwards>& awards,
    const std::int32_t season) -> std::string
{
    auto result = Ladder{};
    for (const auto& [playerId, value] : mmr) { (*result.mutable_mmr())[playerId] = value; }
    for (const auto& [playerId, value] : awards) { (*result.mutable_awards())[playerId] = value; }
    result.set_season(season);
    return makeMessage(result).SerializeAsString();
}

} // namespace pref
