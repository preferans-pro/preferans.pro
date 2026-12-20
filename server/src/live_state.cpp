// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Oleksandr Kozlov

#include "live_state.hpp"

#include "common/bidding.hpp"
#include "common/common.hpp"
#include "game_data.hpp"

#include <range/v3/all.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace pref {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] auto allCanonicalCards() -> const std::unordered_set<std::string>&
{
    static const auto cards = [] {
        auto result = std::unordered_set<std::string>{};
        static constexpr auto ranks = std::array<std::string_view, 8>{
            PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};
        static constexpr auto suits
            = std::array<std::string_view, 4>{PREF_SPADES, PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS};
        for (const auto suit : suits) {
            for (const auto rank : ranks) { result.emplace(fmt::format("{}{}{}", rank, PREF_OF_, suit)); }
        }
        return result;
    }();
    return cards;
}

[[nodiscard]] auto isValidCardName(const std::string_view card) -> bool
{ return allCanonicalCards().contains(std::string{card}); }

[[nodiscard]] auto isValidTrump(const std::string_view trump) -> bool
{ return trump == PREF_SPADES or trump == PREF_CLUBS or trump == PREF_DIAMONDS or trump == PREF_HEARTS; }

[[nodiscard]] auto isValidBid(const std::string_view bid) -> bool
{
    if (bid == PREF_PASS or bid == PREF_MISER or bid == PREF_MISER_WT or bid == PREF_NINE_WT) { return true; }
    return bidding::rank(bid) >= 0;
}

[[nodiscard]] auto isValidContractBid(const std::string_view bid) -> bool
{
    return bid.starts_with(PREF_SIX)
        or bid.starts_with(PREF_SEVEN)
        or bid.starts_with(PREF_EIGHT)
        or bid.starts_with(PREF_NINE)
        or bid.starts_with(PREF_TEN)
        or bid.starts_with(PREF_MIS);
}

[[nodiscard]] auto isValidWhistingChoice(const std::string_view choice, const bool allowDecisionChoices) -> bool
{
    if (choice == PREF_WHIST
        or choice == PREF_PASS
        or choice == PREF_HALF_WHIST
        or choice == PREF_PASS_WHIST
        or choice == PREF_PASS_PASS) {
        return true;
    }
    if (allowDecisionChoices and (choice == PREF_CATCH or choice == PREF_TRUST or choice == PREF_CHECK)) {
        return true;
    }
    return false;
}

[[nodiscard]] auto isValidHowToPlayChoice(const std::string_view choice) -> bool
{ return choice == PREF_OPENLY or choice == "Closed"; }

[[nodiscard]] auto toMs(const std::chrono::steady_clock::duration d) -> std::int64_t
{
    if (d <= std::chrono::steady_clock::duration::zero()) { return 0; }
    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
}

auto writeScoreSheet(const ScoreSheet& src, google::protobuf::Map<std::string, LiveScoreEntry>* dst) -> void
{
    for (const auto& [playerId, score] : src) {
        auto& entry = (*dst)[playerId];
        for (const auto v : score.dump) { entry.add_dump(v); }
        for (const auto v : score.pool) { entry.add_pool(v); }
        for (const auto& [otherId, values] : score.whists) {
            auto& col = (*entry.mutable_whists())[otherId];
            for (const auto v : values) { col.add_values(v); }
        }
    }
}

auto readScoreSheet(const google::protobuf::Map<std::string, LiveScoreEntry>& src) -> ScoreSheet
{
    auto dst = ScoreSheet{};
    for (const auto& [playerId, entry] : src) {
        auto score = Score{};
        score.dump.assign(entry.dump().begin(), entry.dump().end());
        score.pool.assign(entry.pool().begin(), entry.pool().end());
        for (const auto& [otherId, col] : entry.whists()) {
            score.whists.emplace(otherId, std::vector<std::int32_t>{col.values().begin(), col.values().end()});
        }
        dst.emplace(playerId, std::move(score));
    }
    return dst;
}

[[nodiscard]] auto addCardUnique(
    std::unordered_set<std::string>& seen, const std::string_view card, const std::string_view where)
    -> std::expected<void, std::string>
{
    if (not isValidCardName(card)) { return std::unexpected{fmt::format("invalid card '{}' in {}", card, where)}; }
    if (not seen.emplace(card).second) {
        return std::unexpected{fmt::format("duplicate card '{}' in {}", card, where)};
    }
    return {};
}

} // namespace

auto shouldSaveTable(const Table& table) -> bool
{
    if (table.isClosed) { return false; }
    if (table.stage != GameStage::UNKNOWN) { return true; }
    if (table.kind == PartyKind::MATCH) { return false; }
    const auto humans = rng::count_if(table.players | rv::values, [](const Player& p) { return not p.isBot; });
    return humans >= 1 and std::size(table.players) >= 2;
}

auto saveTable(const Table& table, const std::uint32_t botCount, const std::chrono::steady_clock::time_point now)
    -> std::expected<LiveTable, std::string>
{
    if (table.isClosed) { return std::unexpected{"table is closed"}; }
    if (table.isGameStarting) { return std::unexpected{"table has isGameStarting set"}; }
    if (table.isGameFinishing) { return std::unexpected{"table has isGameFinishing set"}; }
    if (table.offerPublishing) { return std::unexpected{"table has offerPublishing set"}; }
    if (table.practiceOfferBusy) { return std::unexpected{"table has practiceOfferBusy set"}; }
    if (table.isAddingBot) { return std::unexpected{"table has isAddingBot set"}; }
    if (table.turnClock.isActing) { return std::unexpected{"table has turnClock.isActing set"}; }

    auto live = LiveTable{};
    // identity and kind
    live.set_id(table.id);
    live.set_kind(table.kind);
    live.set_is_match_played(table.isMatchPlayed);
    live.set_legacy_practice(table.legacyPractice);
    live.set_decision_odds_enabled(table.decisionOddsEnabled);
    live.set_is_odds_game(table.isOddsGame);
    live.set_created(table.created);
    live.set_kind_since(table.kindSince);
    live.set_bot_count(botCount);

    // seating
    for (const auto& id : table.seatingRoster) { live.add_seating_roster(id); }
    live.set_seating_games(table.seatingGames);
    live.set_roster_generation(table.rosterGeneration);
    for (const auto& id : table.tableOrder) { live.add_table_order(id); }
    live.set_forehand_id(table.forehandId);

    for (const auto& [_, p] : table.players) {
        auto* lp = live.add_players();
        lp->set_id(p.id);
        lp->set_name(p.name);
        lp->set_is_bot(p.isBot);
        lp->set_seat_generation(p.seatGeneration);
        lp->set_party_message_at_join(p.partyMessageAtJoin);
        lp->set_seated_since(p.seatedSince);
        for (const auto& card : p.hand) { lp->add_hand(card); }
        for (const auto& card : p.playedCards) { lp->add_played_cards(card); }
        lp->set_bid(p.bid);
        lp->set_whisting_choice(p.whistingChoice);
        lp->set_how_to_play_choice(p.howToPlayChoice);
        lp->set_tricks_taken(p.tricksTaken);
        lp->set_offer(p.offer);
        lp->set_offer_tricks(p.offerTricks);
        lp->set_offered_this_turn(p.offeredThisTurn);
        lp->set_hand_revealed(p.handRevealed);
    }

    // game
    live.set_game_id(table.gameId);
    live.set_deal_id(table.dealId);
    live.set_game_started(table.gameStarted);
    live.set_game_duration(table.gameDuration);
    live.set_stage(table.stage);
    live.set_whose_turn_player_id(table.whoseTurnPlayerId);
    live.set_between_deals(table.betweenDeals);
    writeScoreSheet(table.scoreSheet, live.mutable_score_sheet());
    writeScoreSheet(table.lastDealScoreSheet, live.mutable_last_deal_score_sheet());
    for (const auto& [playerId, mmr] : table.lastDealMmr) { (*live.mutable_last_deal_mmr())[playerId] = mmr; }
    // of the players at the table only: nothing else is read (`dealFinished`), and whoever restores the table checks
    // every player it names
    for (const auto& [playerId, game] : table.practiceUserGames) {
        if (table.players.contains(playerId)) { (*live.mutable_practice_user_games())[playerId] = game; }
    }
    live.mutable_pass_game()->set_round(table.passGame.round);
    live.mutable_pass_game()->set_now(table.passGame.now);

    // deal
    auto* talon = live.mutable_talon();
    talon->set_open(table.talon.open);
    talon->set_current(table.talon.current);
    for (const auto& card : table.talon.cards) { talon->add_cards(card); }
    for (const auto& card : table.talon.discardedCards) { talon->add_discarded_cards(card); }
    for (const auto& played : table.trick) {
        auto* lp = live.add_trick();
        lp->set_player_id(played.playerId);
        lp->set_name(played.name);
    }
    for (const auto& card : table.lastTrick) { live.add_last_trick(card); }
    for (const auto& entry : table.trickHistory) {
        auto* le = live.add_trick_history();
        le->set_winner_player_id(entry.winnerPlayerId);
        for (const auto& play : entry.plays) {
            auto* lp = le->add_plays();
            lp->set_player_id(play.playerId);
            lp->set_name(play.card);
        }
    }
    auto* rec = live.mutable_deal_record();
    for (const auto& [id, value] : table.dealRecord.bids) {
        auto* pair = rec->add_bids();
        pair->set_player_id(id);
        pair->set_value(value);
    }
    for (const auto& [id, value] : table.dealRecord.whisting) {
        auto* pair = rec->add_whisting();
        pair->set_player_id(id);
        pair->set_value(value);
    }
    rec->set_end(table.dealRecord.end);
    rec->set_offer_player_id(table.dealRecord.offerPlayerId);
    rec->set_offer_tricks(table.dealRecord.offerTricks);
    for (const auto& [id, hand] : table.pendingDealHands) {
        auto* ph = live.add_pending_deal_hands();
        ph->set_player_id(id);
        for (const auto& card : hand) { ph->add_cards(card); }
    }
    for (const auto& card : table.pendingDealTalon) { live.add_pending_deal_talon(card); }
    live.set_trump(table.trump);
    live.set_is_declarer_first_miser_turn(table.isDeclarerFirstMiserTurn);
    live.set_is_trust_check_tie_break_pending(table.isTrustCheckTieBreakPending);

    // offers
    live.set_next_offer_id(table.nextOfferId);
    live.set_pending_offer_id(table.pendingOfferId);
    live.set_offered_tricks_mask(table.offeredTricksMask);
    live.set_countered_offer(table.counteredOffer);
    live.set_declarer_offers_blocked(table.declarerOffersBlocked);
    live.set_defender_offers_blocked(table.defenderOffersBlocked);
    if (table.practiceOffer) {
        auto* po = live.mutable_practice_offer();
        *po->mutable_request() = table.practiceOffer->request;
        for (const auto t : table.practiceOffer->tricks) { po->add_tricks(t); }
        for (const auto& id : table.practiceOffer->waiting) { po->add_waiting(id); }
        for (const auto& accepted : table.practiceOffer->accepted) { *po->add_accepted() = accepted; }
    }
    live.set_practice_revealed_player(table.practiceRevealedPlayer);

    // pause (durations relative to `now`)
    auto* pause = live.mutable_pause();
    pause->set_id(table.pause.id);
    pause->set_by(table.pause.by);
    pause->set_count(table.pause.count);
    for (const auto& [id, used] : table.pause.used) { (*pause->mutable_used())[id] = used; }
    pause->set_played_ms(table.gameId != 0 ? toMs(table.pause.playedBy(now)) : 0);
    if (table.pause.isPaused()) { pause->set_lockout_left_ms(toMs(table.pause.opponentsMayResumeAt - now)); }

    // turn clock (settled at `now`)
    auto* clock = live.mutable_turn_clock();
    clock->set_player_id(table.turnClock.playerId);
    if (not std::empty(table.turnClock.playerId)) {
        const auto [turnLeft, bonusLeft] = table.turnClock.leftAt(now);
        clock->set_turn_left_ms(toMs(turnLeft));
        for (const auto& [id, bonus] : table.turnClock.bonusLeft) {
            (*clock->mutable_bonus_left_ms())[id] = toMs(id == table.turnClock.playerId ? bonusLeft : bonus);
        }
    } else {
        for (const auto& [id, bonus] : table.turnClock.bonusLeft) {
            (*clock->mutable_bonus_left_ms())[id] = toMs(bonus);
        }
    }

    // party message counter
    live.set_last_party_message_id(table.lastPartyMessageId);
    return live;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto validateLiveTable(const LiveTable& live, GameStore* const store, const std::int64_t nowSec)
    -> std::expected<void, std::string>
{
    if (live.id() == 0) { return std::unexpected{"table id is 0"}; }
    if (not PartyKind_IsValid(live.kind())) { return std::unexpected{"invalid party kind"}; }
    if (not GameStage_IsValid(live.stage())) { return std::unexpected{"invalid game stage"}; }
    if (live.players_size() == 0 or static_cast<std::size_t>(live.players_size()) > MaxPlayers) {
        return std::unexpected{fmt::format("invalid player count {}", live.players_size())};
    }

    auto playerIds = std::unordered_set<std::string>{};
    auto botCount = std::uint32_t{};
    auto humanIds = std::vector<std::string>{};
    for (const auto& p : live.players()) {
        if (std::empty(p.id())) { return std::unexpected{"empty player id"}; }
        if (not playerIds.emplace(p.id()).second) {
            return std::unexpected{fmt::format("duplicate player {}", p.id())};
        }
        if (p.is_bot()) {
            ++botCount;
        } else {
            humanIds.emplace_back(p.id());
        }
        if (not Offer_IsValid(p.offer())) { return std::unexpected{"invalid player offer enum"}; }
        if (p.tricks_taken() < 0 or p.tricks_taken() > TotalTricksPerDeal) {
            return std::unexpected{"invalid tricks_taken"};
        }
        if (not std::empty(p.bid()) and not isValidBid(p.bid())) {
            return std::unexpected{fmt::format("invalid bid '{}'", p.bid())};
        }
        const auto allowDecisionChoices = live.stage() == GameStage::WHISTING or live.stage() == GameStage::BIDDING;
        if (not std::empty(p.whisting_choice())
            and not isValidWhistingChoice(p.whisting_choice(), allowDecisionChoices)) {
            return std::unexpected{fmt::format("invalid whisting choice '{}'", p.whisting_choice())};
        }
        if (not std::empty(p.how_to_play_choice()) and not isValidHowToPlayChoice(p.how_to_play_choice())) {
            return std::unexpected{fmt::format("invalid how_to_play choice '{}'", p.how_to_play_choice())};
        }
        for (const auto& card : p.hand()) {
            if (not isValidCardName(card)) { return std::unexpected{fmt::format("invalid card '{}' in hand", card)}; }
        }
        for (const auto& card : p.played_cards()) {
            if (not isValidCardName(card)) {
                return std::unexpected{fmt::format("invalid card '{}' in played_cards", card)};
            }
        }
    }
    if (botCount != live.bot_count()) {
        return std::unexpected{fmt::format("bot_count mismatch: {} vs {}", live.bot_count(), botCount)};
    }

    const auto checkRef
        = [&](const std::string_view id, const std::string_view where) -> std::expected<void, std::string> {
        if (not std::empty(id) and not playerIds.contains(std::string{id})) {
            return std::unexpected{fmt::format("unknown player '{}' in {}", id, where)};
        }
        return {};
    };
    const auto checkRefs = [&](const auto& ids, const std::string_view where) -> std::expected<void, std::string> {
        for (const auto& id : ids) {
            if (const auto ok = checkRef(id, where); not ok) { return ok; }
        }
        return {};
    };

    if (const auto ok = checkRefs(live.table_order(), "table_order"); not ok) { return ok; }
    if (const auto ok = checkRef(live.forehand_id(), "forehand_id"); not ok) { return ok; }
    if (const auto ok = checkRef(live.whose_turn_player_id(), "whose_turn_player_id"); not ok) { return ok; }
    if (const auto ok = checkRef(live.practice_revealed_player(), "practice_revealed_player"); not ok) { return ok; }
    for (const auto& played : live.trick()) {
        if (const auto ok = checkRef(played.player_id(), "trick"); not ok) { return ok; }
        if (not isValidCardName(played.name())) { return std::unexpected{"invalid card in trick"}; }
    }
    for (const auto& card : live.last_trick()) {
        if (not isValidCardName(card)) { return std::unexpected{"invalid card in last_trick"}; }
    }
    if (live.trick_history_size() > TotalTricksPerDeal) { return std::unexpected{"trick_history exceeds 10 tricks"}; }
    for (const auto& entry : live.trick_history()) {
        if (const auto ok = checkRef(entry.winner_player_id(), "trick_history.winner"); not ok) { return ok; }
        for (const auto& play : entry.plays()) {
            if (const auto ok = checkRef(play.player_id(), "trick_history.plays"); not ok) { return ok; }
            if (not isValidCardName(play.name())) { return std::unexpected{"invalid card in trick_history"}; }
        }
    }
    if (live.has_deal_record()) {
        const auto& rec = live.deal_record();
        if (not DealEnd_IsValid(rec.end())) { return std::unexpected{"invalid deal_record.end"}; }
        for (const auto& pair : rec.bids()) {
            if (const auto ok = checkRef(pair.player_id(), "deal_record.bids"); not ok) { return ok; }
        }
        for (const auto& pair : rec.whisting()) {
            if (const auto ok = checkRef(pair.player_id(), "deal_record.whisting"); not ok) { return ok; }
        }
        if (const auto ok = checkRef(rec.offer_player_id(), "deal_record.offer_player_id"); not ok) { return ok; }
    }
    for (const auto& ph : live.pending_deal_hands()) {
        if (const auto ok = checkRef(ph.player_id(), "pending_deal_hands"); not ok) { return ok; }
        for (const auto& card : ph.cards()) {
            if (not isValidCardName(card)) { return std::unexpected{"invalid card in pending_deal_hands"}; }
        }
    }
    for (const auto& card : live.pending_deal_talon()) {
        if (not isValidCardName(card)) { return std::unexpected{"invalid card in pending_deal_talon"}; }
    }
    if (not std::empty(live.trump()) and not isValidTrump(live.trump())) {
        return std::unexpected{fmt::format("invalid trump '{}'", live.trump())};
    }
    if (live.has_pass_game() and (live.pass_game().round() < 0 or live.pass_game().round() > PassGame::s_rounds)) {
        return std::unexpected{"invalid pass_game round"};
    }
    if (live.has_talon()) {
        const auto& talon = live.talon();
        if (not std::empty(talon.current()) and not isValidCardName(talon.current())) {
            return std::unexpected{"invalid talon.current card"};
        }
        for (const auto& card : talon.cards()) {
            if (not isValidCardName(card)) { return std::unexpected{"invalid card in talon.cards"}; }
        }
        for (const auto& card : talon.discarded_cards()) {
            if (not isValidCardName(card)) { return std::unexpected{"invalid card in talon.discarded_cards"}; }
        }
    }
    for (const auto& [id, _] : live.score_sheet()) {
        if (const auto ok = checkRef(id, "score_sheet"); not ok) { return ok; }
    }
    for (const auto& [id, _] : live.last_deal_score_sheet()) {
        if (const auto ok = checkRef(id, "last_deal_score_sheet"); not ok) { return ok; }
    }
    for (const auto& [id, _] : live.last_deal_mmr()) {
        if (const auto ok = checkRef(id, "last_deal_mmr"); not ok) { return ok; }
    }
    // `practice_user_games` may name a player who is gone: such a total is never read, and `loadTable` leaves it out.
    // A table is not dropped for it (a game was once lost to the totals of an earlier practice game of the table).
    if (live.has_practice_offer()) {
        const auto& po = live.practice_offer();
        if (po.tricks_size() != static_cast<int>(NumberOfPlayers)) {
            return std::unexpected{"practice_offer.tricks must have 3 entries"};
        }
        if (const auto ok = checkRefs(po.waiting(), "practice_offer.waiting"); not ok) { return ok; }
        if (po.has_request()) {
            if (const auto ok = checkRef(po.request().player_id(), "practice_offer.request"); not ok) { return ok; }
        }
        for (const auto& accepted : po.accepted()) {
            if (const auto ok = checkRef(accepted.player_id(), "practice_offer.accepted"); not ok) { return ok; }
        }
    }
    if (live.has_pause()) {
        const auto& pause = live.pause();
        if (pause.played_ms() < 0 or pause.lockout_left_ms() < 0) { return std::unexpected{"negative pause duration"}; }
        if (pause.id() != 0) {
            if (const auto ok = checkRef(pause.by(), "pause.by"); not ok) { return ok; }
        }
        for (const auto& [id, _] : pause.used()) {
            if (const auto ok = checkRef(id, "pause.used"); not ok) { return ok; }
        }
    }
    if (live.has_turn_clock()) {
        const auto& clock = live.turn_clock();
        if (clock.turn_left_ms() < 0) { return std::unexpected{"negative turn_left_ms"}; }
        if (const auto ok = checkRef(clock.player_id(), "turn_clock.player_id"); not ok) { return ok; }
        for (const auto& [id, bonus] : clock.bonus_left_ms()) {
            if (bonus < 0) { return std::unexpected{"negative bonus_left_ms"}; }
            if (const auto ok = checkRef(id, "turn_clock.bonus_left_ms"); not ok) { return ok; }
        }
    }

    if (live.stage() != GameStage::UNKNOWN) {
        if (live.game_id() <= 0) { return std::unexpected{"game_id must be positive during a game"}; }
        const auto count = static_cast<std::size_t>(live.players_size());
        if (count != MinPlayers and count != MaxPlayers) {
            return std::unexpected{"in-progress game must have 3 or 4 players"};
        }
        if (static_cast<std::size_t>(live.table_order_size()) != count) {
            return std::unexpected{"table_order must match player count"};
        }
        auto orderSet = std::unordered_set<std::string>{live.table_order().begin(), live.table_order().end()};
        if (orderSet != playerIds) { return std::unexpected{"table_order is not a permutation of players"}; }
        if (std::empty(live.forehand_id())) { return std::unexpected{"forehand_id is empty during a game"}; }

        if (not live.between_deals()) {
            if (std::empty(live.whose_turn_player_id())) {
                return std::unexpected{"whose_turn_player_id is empty during a deal"};
            }
            const auto& talon = live.talon();
            if (live.stage() == GameStage::TALON_PICKING and talon.cards_size() != 2) {
                return std::unexpected{"talon.cards must have 2 cards in TALON_PICKING"};
            }
            // Verify declarer/whisting bids won't hit std::unreachable() in makeContractLevel/makeWhistingChoice
            for (const auto& p : live.players()) {
                if (live.stage() != GameStage::BIDDING
                    and not std::empty(p.bid())
                    and p.bid() != PREF_PASS
                    and not isValidContractBid(p.bid())) {
                    return std::unexpected{fmt::format("invalid contract bid '{}'", p.bid())};
                }
            }
            // Exact 32-card accounting matching server.cpp ownership semantics
            auto seen = std::unordered_set<std::string>{};
            for (const auto& p : live.players()) {
                for (const auto& card : p.hand()) {
                    if (const auto ok = addCardUnique(seen, card, "hand"); not ok) { return ok; }
                }
            }
            for (const auto& played : live.trick()) {
                if (const auto ok = addCardUnique(seen, played.name(), "trick"); not ok) { return ok; }
            }
            for (const auto& entry : live.trick_history()) {
                for (const auto& play : entry.plays()) {
                    if (const auto ok = addCardUnique(seen, play.name(), "trick_history"); not ok) { return ok; }
                }
            }
            const auto isPassGame = live.has_pass_game() and live.pass_game().now();
            if (live.stage() == GameStage::TALON_PICKING) {
                for (const auto& card : talon.cards()) {
                    if (not seen.contains(card)) {
                        return std::unexpected{fmt::format("talon card '{}' missing from declarer hand", card)};
                    }
                }
            } else if (isPassGame) {
                // The cards of the talon lead the first two tricks. `talon.open` counts those that have gone into
                // the history with their trick; the one that leads the trick being played is `talon.current`, and
                // it stays in `talon.cards` at that index until the trick is taken (`sendOpenTalon`,
                // `decideTrickWinner`, `handlePlayCard`). So it names a card counted below, not one more.
                const auto size = static_cast<std::size_t>(talon.cards_size());
                const auto open = static_cast<std::size_t>(std::min<std::uint64_t>(talon.open(), size));
                if (not std::empty(talon.current())
                    and (open >= size or talon.current() != talon.cards(static_cast<int>(open)))) {
                    return std::unexpected{
                        fmt::format("talon.current '{}' is not the open card of the talon", talon.current())};
                }
                for (auto i = open; i < size; ++i) {
                    if (const auto ok = addCardUnique(seen, talon.cards(static_cast<int>(i)), "talon.cards"); not ok) {
                        return ok;
                    }
                }
            } else if (talon.discarded_cards_size() > 0) {
                for (const auto& card : talon.discarded_cards()) {
                    if (const auto ok = addCardUnique(seen, card, "talon.discarded_cards"); not ok) { return ok; }
                }
            } else {
                for (const auto& card : talon.cards()) {
                    if (const auto ok = addCardUnique(seen, card, "talon.cards"); not ok) { return ok; }
                }
            }
            if (seen.size() != allCanonicalCards().size()) {
                return std::unexpected{fmt::format("expected 32 unique cards, got {}", seen.size())};
            }
        }
    }

    if (store != nullptr) {
        const auto isRankedGame
            = live.stage() != GameStage::UNKNOWN and live.kind() != PartyKind::PRACTICE and not live.is_odds_game();
        for (const auto& id : humanIds) {
            const auto user = userByPlayerId(*store, id);
            if (not user) { return std::unexpected{fmt::format("user '{}' no longer exists", id)}; }
            if (isBanned(user->get(), nowSec)) { return std::unexpected{fmt::format("user '{}' is banned", id)}; }
            if (isRankedGame and store->currentSeasonGame(id, live.game_id()) == nullptr) {
                return std::unexpected{
                    fmt::format("game {} missing from current season for user '{}'", live.game_id(), id)};
            }
        }
    }
    return {};
}

auto loadTable(Table& table, const LiveTable& live, const std::chrono::steady_clock::time_point now) -> void
{
    table.kind = live.kind();
    table.isMatchPlayed = live.is_match_played();
    table.legacyPractice = live.legacy_practice();
    table.decisionOddsEnabled = live.decision_odds_enabled();
    table.isOddsGame = live.is_odds_game();
    table.created = live.created();
    table.kindSince = live.kind_since();

    table.seatingRoster.assign(live.seating_roster().begin(), live.seating_roster().end());
    table.seatingGames = live.seating_games();
    table.rosterGeneration = live.roster_generation();
    table.tableOrder.assign(live.table_order().begin(), live.table_order().end());
    table.forehandId = live.forehand_id();

    table.players.clear();
    for (const auto& lp : live.players()) {
        auto p = Player{};
        p.id = lp.id();
        p.name = lp.name();
        p.isBot = lp.is_bot();
        p.seatGeneration = lp.seat_generation();
        p.partyMessageAtJoin = lp.party_message_at_join();
        p.seatedSince = lp.seated_since();
        p.hand.insert(lp.hand().begin(), lp.hand().end());
        p.playedCards.assign(lp.played_cards().begin(), lp.played_cards().end());
        p.bid = lp.bid();
        p.whistingChoice = lp.whisting_choice();
        p.howToPlayChoice = lp.how_to_play_choice();
        p.tricksTaken = lp.tricks_taken();
        p.offer = lp.offer();
        p.offerTricks = lp.offer_tricks();
        p.offeredThisTurn = lp.offered_this_turn();
        p.handRevealed = lp.hand_revealed();
        table.players.emplace(p.id, std::move(p));
    }

    table.gameId = live.game_id();
    table.dealId = live.deal_id();
    table.gameStarted = live.game_started();
    table.gameDuration = live.game_duration();
    table.stage = live.stage();
    table.whoseTurnPlayerId = live.whose_turn_player_id();
    table.betweenDeals = live.between_deals();
    table.scoreSheet = readScoreSheet(live.score_sheet());
    table.lastDealScoreSheet = readScoreSheet(live.last_deal_score_sheet());
    table.lastDealMmr.clear();
    for (const auto& [id, mmr] : live.last_deal_mmr()) { table.lastDealMmr.emplace(id, mmr); }
    table.practiceUserGames.clear();
    for (const auto& [id, game] : live.practice_user_games()) {
        if (table.players.contains(id)) { table.practiceUserGames.emplace(id, game); }
    }
    table.passGame.round = live.pass_game().round();
    table.passGame.now = live.pass_game().now();

    table.talon.clear();
    table.talon.open = live.talon().open();
    table.talon.current = live.talon().current();
    table.talon.cards.assign(live.talon().cards().begin(), live.talon().cards().end());
    table.talon.discardedCards.assign(live.talon().discarded_cards().begin(), live.talon().discarded_cards().end());
    table.trick.clear();
    for (const auto& played : live.trick()) {
        table.trick.push_back(
            PlayedCard{.playerId = std::string{played.player_id()}, .name = std::string{played.name()}});
    }
    table.lastTrick.assign(live.last_trick().begin(), live.last_trick().end());
    table.trickHistory.clear();
    for (const auto& entry : live.trick_history()) {
        auto out = DealTrickEntry{.plays = {}, .winnerPlayerId = std::string{entry.winner_player_id()}};
        for (const auto& play : entry.plays()) {
            out.plays.push_back(
                DealTrickCardEntry{.playerId = std::string{play.player_id()}, .card = std::string{play.name()}});
        }
        table.trickHistory.push_back(std::move(out));
    }
    table.dealRecord = {};
    for (const auto& pair : live.deal_record().bids()) {
        table.dealRecord.bids.emplace_back(pair.player_id(), pair.value());
    }
    for (const auto& pair : live.deal_record().whisting()) {
        table.dealRecord.whisting.emplace_back(pair.player_id(), pair.value());
    }
    table.dealRecord.end = live.deal_record().end();
    table.dealRecord.offerPlayerId = live.deal_record().offer_player_id();
    table.dealRecord.offerTricks = live.deal_record().offer_tricks();
    table.pendingDealHands.clear();
    for (const auto& ph : live.pending_deal_hands()) {
        table.pendingDealHands.emplace_back(ph.player_id(), Hand{ph.cards().begin(), ph.cards().end()});
    }
    table.pendingDealTalon.assign(live.pending_deal_talon().begin(), live.pending_deal_talon().end());
    table.trump = live.trump();
    table.isDeclarerFirstMiserTurn = live.is_declarer_first_miser_turn();
    table.isTrustCheckTieBreakPending = live.is_trust_check_tie_break_pending();

    table.nextOfferId = live.next_offer_id();
    table.pendingOfferId = live.pending_offer_id();
    table.offeredTricksMask = live.offered_tricks_mask();
    table.counteredOffer = live.countered_offer();
    table.declarerOffersBlocked = live.declarer_offers_blocked();
    table.defenderOffersBlocked = live.defender_offers_blocked();
    table.practiceOffer.reset();
    if (live.has_practice_offer()) {
        const auto& po = live.practice_offer();
        auto restored = Table::PracticeOffer{};
        restored.request = po.request();
        for (auto i = 0uz; i < NumberOfPlayers and i < static_cast<std::size_t>(po.tricks_size()); ++i) {
            restored.tricks[i] = po.tricks(static_cast<int>(i));
        }
        restored.waiting.assign(po.waiting().begin(), po.waiting().end());
        restored.accepted.assign(po.accepted().begin(), po.accepted().end());
        table.practiceOffer = std::move(restored);
    }
    table.practiceRevealedPlayer = live.practice_revealed_player();

    table.pause = {};
    table.pause.id = live.pause().id();
    table.pause.by = live.pause().by();
    table.pause.count = live.pause().count();
    for (const auto& [id, used] : live.pause().used()) { table.pause.used.emplace(id, used); }
    table.pause.played = std::chrono::milliseconds{live.pause().played_ms()};
    table.pause.runningSince = now;
    if (table.pause.isPaused()) {
        table.pause.opponentsMayResumeAt = now + std::chrono::milliseconds{live.pause().lockout_left_ms()};
    }

    table.turnClock = {};
    table.turnClock.playerId = live.turn_clock().player_id();
    table.turnClock.turnLeft = std::chrono::milliseconds{live.turn_clock().turn_left_ms()};
    for (const auto& [id, bonus] : live.turn_clock().bonus_left_ms()) {
        table.turnClock.bonusLeft.emplace(id, std::chrono::milliseconds{bonus});
    }
    table.turnClock.since = now;

    table.lastPartyMessageId = live.last_party_message_id();
}

} // namespace pref
