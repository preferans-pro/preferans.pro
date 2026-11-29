// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "server.hpp"

#include "auth.hpp"
#include "common/common.hpp"
#include "common/proto.hpp"
#include "common/time.hpp"
#include "game_data.hpp"
#include "send_msg.hpp"
#include "serialization.hpp"
#include "transport.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/beast.hpp>
#include <exec/async_scope.hpp>
#include <exec/scope.hpp>
#include <range/v3/all.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <tuple>
#include <utility>
#include <variant>

namespace pref {
namespace {

[[nodiscard]] auto getTwoPassers(Table& table) -> std::array<std::reference_wrapper<Player>, 2>;
[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData;

auto setWhoseTurn(Table& table, const Player::IdView playerId) -> void
{
    assert(table.players.contains(playerId) and "turn player exists");
    table.whoseTurnPlayerId = std::string{playerId};
}

[[nodiscard]] auto sortedPartyIds(Table& table) -> std::vector<Player::Id>
{
    auto result = table.players | rv::keys | rng::to_vector;
    rng::sort(result);
    return result;
}

[[nodiscard]] auto nextPlayerInTableOrder(Table& table, const Player::IdView playerId) -> Player::IdView
{
    assert(std::size(table.tableOrder) == NumberOfPlayers and "table order exists");
    const auto it = rng::find(table.tableOrder, playerId);
    assert(it != std::end(table.tableOrder) and "player exists in table order");
    const auto nextIt = std::next(it);
    return nextIt != std::end(table.tableOrder) ? *nextIt : table.tableOrder.front();
}

auto setTableOrderForNewGame(Table& table) -> void
{
    assert(std::size(table.players) == NumberOfPlayers and "all players joined");
    const auto partyIds = sortedPartyIds(table);
    assert(table.gameId > 0 and "gameId is incremented before seating is decided");
    const auto permutation = threePlayerTablePermutation(static_cast<std::size_t>(table.gameId));
    table.tableOrder.clear();
    table.tableOrder.reserve(NumberOfPlayers);
    for (const auto index : permutation) { table.tableOrder.push_back(partyIds[index]); }
    PREF_D("{}, tableOrder: {}", PREF_V(table.id), table.tableOrder);
}

auto setForehandId(Table& table) -> void
{
    table.forehandId = table.whoseTurnId();
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.forehandId);
}

auto resetWhoseTurn(Table& table) -> void
{
    assert(std::size(table.tableOrder) == NumberOfPlayers and "table order exists");
    setWhoseTurn(table, table.tableOrder.front());
}

auto advanceWhoseTurn(Table& table) -> void
{
    setWhoseTurn(table, nextPlayerInTableOrder(table, table.whoseTurnId()));
    PREF_T("{}, playerId: {}", PREF_V(table.id), table.whoseTurnId());
}

auto forehandsTurn(Table& table) -> void
{
    PREF_DD(table.id);
    setWhoseTurn(table, table.forehandId);
}

auto advanceWhoseTurn(Table& table, const GameStage stage) -> void
{
    using enum GameStage;
    PREF_T("{}, stage: {}", PREF_V(table.id), GameStage_Name(stage));
    advanceWhoseTurn(table);
    if (not rng::contains(std::array{BIDDING, TALON_PICKING, WITHOUT_TALON}, stage)) { return; }
    while (table.player(table.whoseTurnId()).bid == PREF_PASS) { advanceWhoseTurn(table); }
}

auto setNextDealTurn(Table& table) -> void
{
    table.forehandId = std::string{nextPlayerInTableOrder(table, table.forehandId)};
    setWhoseTurn(table, table.forehandId);
    PREF_D("{}, playerId: {}", PREF_V(table.id), table.forehandId);
}

[[nodiscard]] auto decideTrickWinner(Table& table) -> Player::Id
{
    auto finishedTrick = DealTrickEntry{};
    finishedTrick.plays.reserve(std::size(table.trick) + (std::empty(table.talon.current) ? 0 : 1));
    for (const auto& playedCard : table.trick) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = playedCard.playerId,
                .card = playedCard.name,
            });
    }
    if (not std::empty(table.talon.current)) {
        finishedTrick.plays.push_back(
            DealTrickCardEntry{
                .playerId = {},
                .card = table.talon.current,
            });
    }
    const auto winnerId = decideTrickWinner(table.trick, table.trump, table.talon.current);
    table.talon.current.clear();
    finishedTrick.winnerPlayerId = winnerId;
    table.trickHistory.push_back(std::move(finishedTrick));
    assert(std::size(table.trickHistory) <= TotalTricksPerDeal);
    const auto winnerName = table.playerName(winnerId);
    const auto tricksTaken = ++table.player(winnerId).tricksTaken;
    PREF_DD(table.id, winnerName, winnerId, tricksTaken);
    table.lastTrick = table.trick | rv::transform(&PlayedCard::name) | rng::to_vector;
    table.trick.clear();
    return winnerId;
}

[[nodiscard]] constexpr auto makeContractLevel(const std::string_view contract) noexcept -> ContractLevel
{
    using enum ContractLevel;
    if (contract.starts_with(PREF_SIX)) { return Six; }
    if (contract.starts_with(PREF_SEVEN)) { return Seven; }
    if (contract.starts_with(PREF_EIGHT)) { return Eight; }
    if (contract.starts_with(PREF_NINE)) { return Nine; }
    if (contract.starts_with(PREF_TEN)) { return Ten; }
    if (contract.starts_with(PREF_MIS)) { return Miser; }
    std::unreachable();
}

[[nodiscard]] constexpr auto contractPrice(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 2;
    case Seven: return 4;
    case Eight: return 6;
    case Nine: return 8;
    case Ten: [[fallthrough]];
    case Miser: return 10;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto declarerReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 6;
    case Seven: return 7;
    case Eight: return 8;
    case Nine: return 9;
    case Ten: return 10;
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto twoWhistersReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 4;
    case Seven: return 2;
    case Eight: [[fallthrough]];
    case Nine: return 1;
    case Ten: [[fallthrough]];
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto oneWhisterReqTricks(const ContractLevel level) noexcept -> int
{
    using enum ContractLevel;
    switch (level) {
    case Six: return 2;
    case Seven:
    case Eight: [[fallthrough]];
    case Nine: return 1;
    case Ten: [[fallthrough]];
    case Miser: return 0;
    };
    std::unreachable();
}

[[nodiscard]] constexpr auto makeWhistingChoice(const std::string_view choice) noexcept -> WhistingChoice
{
    using enum WhistingChoice;
    assert(choice != PREF_CATCH and choice != PREF_TRUST);
    if (choice == PREF_WHIST) { return Whist; }
    if (choice == PREF_PASS) { return Pass; }
    if (choice == PREF_HALF_WHIST) { return HalfWhist; }
    if (choice == PREF_PASS_WHIST) { return PassWhist; }
    if (choice == PREF_PASS_PASS) { return PassPass; }
    std::unreachable();
}

[[nodiscard]] auto findPasserIds(Table& table) -> std::vector<Player::Id>
{ return players(table) | rv::filter(equalTo(PREF_PASS), &Player::bid) | rv::transform(&Player::id) | rng::to_vector; }

[[nodiscard]] constexpr auto isMiserOrTenGame(const Player& declarer) noexcept -> bool
{
    const auto contractLevel = makeContractLevel(declarer.bid);
    return contractLevel == ContractLevel::Miser or contractLevel == ContractLevel::Ten;
}

auto restartTrustCheckDecision(Table& table, const Player::IdView secondDefenderId) -> task<>
{
    const auto& [p0, p1] = getTwoPassers(table);
    auto& firstDefender = (p0.get().id == secondDefenderId) ? p1.get() : p0.get();
    table.isTrustCheckTieBreakPending = true;
    firstDefender.whistingChoice.clear();
    setWhoseTurn(table, firstDefender.id);
    co_await sendWhisting(table, firstDefender.id, firstDefender.whistingChoice);
    table.stage = GameStage::WHISTING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

[[nodiscard]] auto getTwoPassers(Table& table) -> std::array<std::reference_wrapper<Player>, 2>
{
    const auto whisterIds = findPasserIds(table);
    assert(std::size(whisterIds) == 2 and "there are two passers");
    const auto& w0 = whisterIds[0];
    const auto& w1 = whisterIds[1];
    assert(table.players.contains(w0) and table.players.contains(w1) and "whisters exist");
    return {table.players.at(w0), table.players.at(w1)};
}

[[nodiscard]] auto getOneOrTwoWhisters(Table& table) -> std::vector<std::reference_wrapper<Player>>
{
    const auto passers = getTwoPassers(table);
    auto result = passers // clang-format off
        | rv::filter([](const std::string_view choice) {
            return std::ranges::contains_subrange(choice, std::string_view{PREF_WHIST});
        }, &Player::whistingChoice)
        | rng::to_vector; // clang-format on
    assert(not std::empty(result) and std::size(result) <= 2);
    return result;
}

// The connection of `session` takes the seat of the player over from their previous one. If the seat was waiting for
// the player (the connection of the previous session was gone), the others are told that they are back at once,
// before anything is waited for: a newer connection may take the seat over meanwhile, and it finds nothing to tell.
auto prepareNewSession(
    Table& table, const Player::IdView playerId, PlayerSession& session, const PlayerSession::Id sessionId) -> task<>
{
    PREF_I(
        "{}, {}, {}, {}{}",
        PREF_V(table.id),
        PREF_V(playerId),
        PREF_V(session.playerName),
        PREF_V(session.id),
        PREF_M(session.playerId));
    auto& player = table.player(playerId);
    player.sessionId = sessionId;
    session.id = player.sessionId;
    session.playerId = playerId;
    session.playerName = player.name; // keep the first connected player's name
    session.tableId = table.id;
    // `isLeaving` stays until the new connection has its state (`reconnectPlayer`): no game starts before that
    if (std::exchange(player.conn.disconnectedAt, 0) != 0) { notifyConnectionChanged(table, playerId, false); }
    if (player.conn.reconnectTimer) { player.conn.cancelReconnectTimer(table.id); }
    // the channel might be already close
    if (player.conn.ch->is_open()) { co_await player.conn.closeStream(table.id); }
}

auto addCardToHand(Table& table, const Player::IdView playerId, const CardName& card) -> void
{
    assert(not table.player(playerId).hand.contains(card) and "card doesn't exists");
    table.player(playerId).hand.insert(card);
}

[[nodiscard]] auto makePlayerTurnData(Table& table) -> PlayerTurnData
{
    using enum GameStage;
    const auto playerId = table.whoseTurnId();
    auto canHalfWhist = false; // default;
    auto talon = CardsNames{};
    if (table.stage == TALON_PICKING) {
        assert((std::size(table.talon.cards) == 2) and "talon is two cards");
        talon = table.talon.cards;
    } else if (table.stage == WHISTING) {
        if (const auto contractLevel = makeContractLevel(getDeclarer(table).bid);
            contractLevel == ContractLevel::Six or contractLevel == ContractLevel::Seven) {
            const auto checkHalfWhist = [&](const Player& self, const Player& other) {
                return self.id == playerId and std::empty(self.whistingChoice) and other.whistingChoice == PREF_PASS;
            };
            if (const auto& [p0, p1] = getTwoPassers(table); checkHalfWhist(p0, p1) or checkHalfWhist(p1, p0)) {
                canHalfWhist = true;
            }
        }
    }
    return {
        std::string{playerId},
        table.stage,
        std::string{table.passGame.minBid()},
        canHalfWhist,
        table.passGame.round,
        talon};
}

[[nodiscard]] auto playerItByWhistingChoice(Table::Players& players, const WhistingChoice choice)
    -> Table::Players::iterator
{ // clang-format off
    auto it = rng::find_if(players, [&](const Player& player) {
        return not std::empty(player.whistingChoice) and makeWhistingChoice(player.whistingChoice) == choice;
    }, ToPlayer);
    assert(it != rng::end(players) and "player with the given choice exists");
    return it;
} // clang-format on

[[nodiscard]] auto playerByWhistingChoice(Table::Players& players, const WhistingChoice choice) -> Player&
{ return playerItByWhistingChoice(players, choice)->second; }

auto openCardsAndLetAnotherWhisterPlay(Table& table) -> task<>
{
    const auto& activeWhister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
    const auto& passiveWhister = playerByWhistingChoice(table.players, WhistingChoice::Pass);
    co_await sendOpenWhistPlay(table, activeWhister.id, passiveWhister.id);
    co_await sendDealCardsExcept(table, activeWhister.id, activeWhister.hand);
    co_await sendDealCardsExcept(table, passiveWhister.id, passiveWhister.hand);
}

// The solo players who looked for a match are all in: the server asks them whether they are ready
[[nodiscard]] auto isMatchReady(const Table& table) -> bool
{
    return table.kind == PartyKind::MATCH
        and not table.isMatchPlayed
        and std::size(table.players) == NumberOfPlayers
        and table.stage == GameStage::UNKNOWN
        and not table.isGameStarting;
}

auto startGame(Table& table) -> task<>;

// Everyone at the table has answered the ready check, and nobody is giving up the seat (see `Player::isLeaving`)
[[nodiscard]] auto isEveryoneReady(const Table& table) -> bool
{
    return std::size(table.players) == NumberOfPlayers and rng::all_of(players(table), [](const Player& player) {
               return player.readyCheckState == ReadyCheckState::ACCEPTED and not player.isLeaving;
           });
}

auto reconnectPlayer(
    Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    PlayerSession& session,
    const PlayerSession::Id sessionId) -> task<>
{
    co_await prepareNewSession(table, playerId, session, sessionId);
    // the player may have been removed while the previous connection was being closed
    if (not table.isSeated(session)) { co_return; }
    // `isLeaving` stays set here (see below): the awaits of the bootstrap may let another connection take the seat over
    // or another answer of the ready check in
    table.player(playerId).conn.replaceChannel(table.id, ch);
    PREF_DD(table.id, session.playerName, session.playerId, session.id);
    // the games of the season, for the scoreboard, wherever the player is: in the lobby, at a table or in a game
    co_await sendUserGames(table, Player::Id{playerId}, ch);
    // the player may have left, or a newer connection may have taken the seat (it finds `isLeaving` still set)
    if (not table.isSeated(session)) { co_return; }
    const auto players = pref::players(table);
    // the game of the match is over, and the player hasn't left it yet
    if (table.isMatchPlayed and table.stage == GameStage::UNKNOWN and not table.isGameStarting) {
        co_await sendLadderToOne(table, ch);
        co_await sendLeaveMatchToOne(ch);
        co_return;
    }
    if (table.stage == GameStage::UNKNOWN) {
        const auto readyChecks = players
            | rv::filter(notEqualTo(ReadyCheckState::NOT_REQUESTED), &Player::readyCheckState)
            | rv::transform([](const Player& p) { return std::pair{p.id, p.readyCheckState}; })
            | rng::to_vector;
        // the server has asked the players of a match, and this one hasn't answered yet
        if (isMatchReady(table) and table.player(playerId).readyCheckState == ReadyCheckState::NOT_REQUESTED) {
            co_await sendReadyCheckToOne(table, ch, {}, ReadyCheckState::REQUESTED);
        }
        for (auto&& [id, check] : readyChecks) { co_await sendReadyCheckToOne(table, ch, id, check); }
        // the leagues of the players, for their badges
        co_await sendLadderToOne(table, ch);
        // A newer connection has the seat, which is the one that goes on: it finds the mark still set
        if (not table.isSeated(session)) { co_return; }
        // The seat is kept: a removal that was on its way gives it up for no one. The mark, set until now, held the
        // game back while this connection got its state, and nobody has started it for the player: this connection
        // does, the last one to get here. Nothing is waited for between taking the mark and the start, and the
        // player has no game to be told of (the stage is `UNKNOWN`): the deal goes to their channel once, with the
        // game. Not if the game has started meanwhile (`isMatchReady`).
        if (std::exchange(table.player(playerId).isLeaving, false) and isMatchReady(table) and isEveryoneReady(table)) {
            co_await startGame(table);
        }
        co_return;
    }
    // TODO: combine all the messages in a batch
    // TODO: send SpeechBubble after reconnection
    // TODO: send Offer after reconnection
    co_await sendLadderToOne(table, ch);
    // the player may have left or come back with one more connection while the shared state was asked
    if (not table.isSeated(session) or table.stage == GameStage::UNKNOWN) { co_return; }
    const auto& player = table.player(playerId);
    // before the turn: the client knows the game is paused when it learns whose move it is
    notifyGamePauseToOne(table, ch, playerId);
    co_await sendTableOrderToOne(table, ch);
    co_await sendDealCardsFor(table, ch, playerId, player.hand | rng::to<Hand>);
    co_await sendForehand(table);
    co_await sendPlayerTurn(table, makePlayerTurnData(table));
    // the clock as it is now (the turn goes on: it isn't started again)
    notifyTurnClockToOne(table, ch);
    co_await sendPlayedCards(table, ch);
    const auto bids = players
        | rv::filter(rng::not_fn(rng::empty), &Player::bid)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.bid}; })
        | rng::to_vector;
    const auto choices = players
        | rv::filter(rng::not_fn(rng::empty), &Player::whistingChoice)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.whistingChoice}; })
        | rng::to_vector;

    const auto howToPlay = players
        | rv::filter(rng::not_fn(rng::empty), &Player::howToPlayChoice)
        | rv::transform([](const Player& p) { return std::pair{p.id, p.howToPlayChoice}; })
        | rng::to_vector;
    for (auto&& [id, bid] : bids) { co_await sendBiddingToOne(table, ch, id, bid); }
    for (auto&& [id, whist] : choices) { co_await sendWhistingToOne(table, ch, id, whist); }
    for (auto&& [id, play] : howToPlay) { co_await sendHowToPlayToOne(table, ch, id, play); }
    if (rng::any_of(players, equalTo(PREF_OPENLY), &Player::howToPlayChoice)) {
        const auto& activeWhister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
        const auto& passiveWhister = playerByWhistingChoice(table.players, WhistingChoice::Pass);
        co_await sendOpenWhistPlayToOne(table, ch, activeWhister.id, passiveWhister.id);
        if (playerId == activeWhister.id) {
            co_await sendDealCardsFor(table, ch, passiveWhister.id, passiveWhister.hand);
        } else if (playerId == passiveWhister.id) {
            co_await sendDealCardsFor(table, ch, activeWhister.id, activeWhister.hand);
        } else {
            co_await sendDealCardsFor(table, ch, passiveWhister.id, passiveWhister.hand);
            co_await sendDealCardsFor(table, ch, activeWhister.id, activeWhister.hand);
        }
    }
    if (table.passGame.now and (table.talon.open < std::size(table.talon.cards))) {
        co_await sendOpenTalonToOne(table, ch);
    }
    if (table.stage == GameStage::PLAYING) {
        if (const auto declarerId = findDeclarerId(table); declarerId) {
            const auto isMiser = table.player((*declarerId).get()).bid.contains(PREF_MIS);
            if (isMiser) { co_await sendMiserCards(table); }
        }
    }
    co_await sendGameState(table, ch);
}

auto maybeAddTalonToHand(Table& table) -> void
{
    if (table.stage != GameStage::TALON_PICKING) { return; }
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    for (const auto& card : table.talon.cards) { addCardToHand(table, table.whoseTurnId(), card); }
}

// The one who acts for the turn, whose clock runs: the player whose turn it is, or the active whister for the passive
// one, whose cards they play when they play openly
[[nodiscard]] auto clockPlayerId(Table& table) -> Player::Id
{
    auto result = Player::Id{table.whoseTurnId()};
    if (table.stage != GameStage::PLAYING
        or not rng::any_of(players(table), equalTo(PREF_OPENLY), &Player::howToPlayChoice)) {
        return result;
    }
    const auto hasChoice = [&](const WhistingChoice choice) {
        const auto it = rng::find_if(players(table), [&](const Player& player) {
            return not std::empty(player.whistingChoice) and makeWhistingChoice(player.whistingChoice) == choice;
        });
        return it != rng::end(players(table)) ? std::optional{(*it).id} : std::nullopt;
    };
    const auto passive = hasChoice(WhistingChoice::Pass);
    const auto active = hasChoice(WhistingChoice::Whist);
    return passive == result and active ? *active : result;
}

// The clock of the turn stops: what has run is taken off the turn and the bonus, and the wait of the turn ends
auto stopTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    clock.settle(std::chrono::steady_clock::now());
    clock.playerId.clear();
    clock.turnLeft = 0ms;
    clock.isHeld = false;
    clock.isActing = false;
    ++clock.serial;
    if (clock.timer) { clock.timer->cancel(); }
}

auto waitTurnClock(TablePtr tablePtr, std::int32_t gameId, std::uint64_t serial) -> task<>;

// A turn starts: the clock of the one who acts runs from the whole time of a turn, and is held at once while the game
// is paused. Its wait ends the game when the time is over. Without a scope for it (no wait can outlive the step), the
// clock is counted and shown, and nobody loses on time. A game without time control has no clock.
auto startTurnClock(Table& table) -> void
{
    if (not table.clockRules.isOn()) { return; }
    stopTurnClock(table);
    auto& clock = table.turnClock;
    clock.playerId = clockPlayerId(table);
    clock.turnLeft = table.clockRules.turn;
    clock.since = std::chrono::steady_clock::now();
    clock.isHeld = table.isPaused();
    clock.bonusLeft.try_emplace(clock.playerId, table.clockRules.bonus);
    PREF_D(
        "{}, {}, clock started, bonus left: {} ms",
        PREF_V(table.id),
        PREF_V(clock.playerId),
        clock.bonusOf(clock.playerId).count());
    notifyTurnClock(table);
    if (table.clockScope == nullptr) { return; }
    table.clockScope->spawn(
        stdx::starts_on(table.sch, waitTurnClock(table.shared_from_this(), table.gameId, clock.serial))
        | stdx::upon_error(Detached("waitTurnClock")));
}

// The pause holds the clock: what has run is taken off, and the wait waits for the resume
auto holdTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    if (not clock.isRunning()) { return; }
    clock.settle(std::chrono::steady_clock::now());
    clock.isHeld = true;
    if (clock.timer) { clock.timer->cancel(); }
}

// The resume lets it run again from what it had left
auto resumeTurnClock(Table& table) -> void
{
    auto& clock = table.turnClock;
    if (std::empty(clock.playerId) or not clock.isHeld) { return; }
    clock.isHeld = false;
    clock.since = std::chrono::steady_clock::now();
    if (clock.timer) { clock.timer->cancel(); }
}

[[nodiscard]] auto decidePlayerTurn(Table& table) -> PlayerTurnData
{
    maybeAddTalonToHand(table);
    startTurnClock(table);
    return makePlayerTurnData(table);
}

auto removeCardFromHand(Table& table, const Player::IdView playerId, CardName card) -> void
{
    assert(table.player(playerId).hand.contains(card) and "card exists");
    table.player(playerId).hand.erase(card);
    table.player(playerId).playedCards.push_back(std::move(card));
}

auto dealCards(Table& table) -> task<>
{
    ++table.dealId;
    const auto suits = std::array{PREF_SPADES, PREF_DIAMONDS, PREF_CLUBS, PREF_HEARTS};
    const auto ranks
        = std::array{PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};
    const auto toCard = [](const auto& card) {
        const auto& [rank, suit] = card;
        return fmt::format("{}" PREF_OF_ "{}", rank, suit);
    };
    const auto deck = rv::cartesian_product(ranks, suits)
        | rv::transform(toCard)
        | rng::to_vector
        | rng::actions::shuffle(std::mt19937{std::invoke(std::random_device{})});
    const auto chunks = deck | rv::chunk(10);
    const auto hands = chunks | rv::take(NumberOfPlayers) | rng::to_vector;
    table.talon.cards = chunks | rv::drop(NumberOfPlayers) | rv::join | rng::to_vector;
    assert((std::size(table.talon.cards) == 2) and "talon is two cards");
    assert((std::size(table.players) == NumberOfPlayers) and (std::size(hands) == NumberOfPlayers));
    for (auto&& [playerId, hand] : rv::zip(table.tableOrder, hands)) {
        table.player(playerId).hand = hand | rng::to<Hand>;
    }
    table.pendingDealHands = table.tableOrder
        | rv::transform([&](const auto& playerId) { return std::pair{playerId, table.player(playerId).hand}; })
        | rng::to_vector;
    table.pendingDealTalon = table.talon.cards;
    PREF_D("{}, talon: {}", PREF_V(table.id), table.talon.cards);
    const auto channels = table.tableOrder
        | rv::transform([&](const auto& playerId) { return std::pair{table.player(playerId).conn.ch, playerId}; })
        | rng::to_vector;
    assert((std::size(channels) == NumberOfPlayers) and (std::size(hands) == NumberOfPlayers));
    for (auto&& [ch_id, hand] : rv::zip(channels, hands)) {
        const auto& [ch, id] = ch_id;
        co_await sendDealCardsFor(table, ch, id, hand | rng::to<Hand>);
    }
}

auto clearGameState(Table& table) -> void
{
    table.clear();
    table.stage = GameStage::UNKNOWN;
    table.whoseTurnPlayerId.clear();
    table.forehandId = {};
    table.tableOrder.clear();
    table.scoreSheet = {};
    table.gameStarted = {};
    table.isGameFinishing = false;
    table.gameDuration = {};
    table.dealId = {};
    // the pause goes with the game, and a wait between the deals that is held by it is woken to find the game gone
    table.pause = {};
    table.dealDelayLeft = 0ms;
    table.dealDelayHeld = false;
    if (table.dealTimer) { table.dealTimer->cancel(); }
    // the clock goes with the game too, and its wait ends
    stopTurnClock(table);
    table.turnClock.bonusLeft.clear();
    // and the waits for the players who are gone, which it held, go on
    for (auto& [_, player] : table.players) { player.conn.resumeReconnectTimer(); }
}

// The seat of the player is given up in the shared state: the player is gone from the table, with the game of the
// table, if any, and with the ready check, whose state is dropped at once, before anyone else can act on it
// Returns the MMR the player loses for it, and what each of the others gets of it.
auto vacateSeat(Table& table, Player::Id playerId, const bool isClosed, const bool penalize = false) -> task<MmrPenalty>
{
    auto dealFinished = makeDealFinished(table.scoreSheet, {}, {}, true);
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    const auto penaltyGameId
        = penalize and table.kind == PartyKind::MATCH and table.gameStarted != 0 and not table.isGameFinishing
        ? table.gameId
        : 0;
    table.players.erase(playerId);
    table.isClosed = isClosed;
    clearGameState(table);
    // the others of the game are the ones left at the table
    const auto penalty = penaltyGameId != 0
        ? co_await table.shared.penalizeAbandonment(
              table.id, playerId, penaltyGameId, AbandonmentPenalty, table.players | rv::keys | rng::to_vector)
        : MmrPenalty{};
    co_await sendPlayerLeft(table, std::move(playerId), penalty);
    // The players who stay may not have received this game's row yet, or may still have the score before the penalty.
    if (isGameOn) { co_await sendUserGames(table); }
    co_await sendToAll(table, std::move(dealFinished));
    // The game of the match ends with the one who leaves, and the others don't look for another player: each one is
    // solo again. After the game they have been told already.
    if (table.isMatchPlayed and isGameOn) { co_await sendLeaveMatch(table); }
    co_return penalty;
}

// The player has run out of time: the game is over for everyone with the deals played so far, and in a match they lose
// the penalty on top of them (as one who abandons it does; a party of friends has none). Everyone stays at the table;
// the players of a match leave it, as after any game of a match.
auto loseOnTime(Table& table, const Player::Id playerId) -> task<>
{
    const auto gameId = table.gameId;
    const auto penaltyMmr = table.kind == PartyKind::MATCH ? table.clockRules.penalty : 0;
    PREF_I("{}, {}, gameId: {}, lost on time", PREF_V(table.id), PREF_V(playerId), gameId);
    auto dealFinished = makeDealFinished(table.scoreSheet, {}, {}, true);
    // the game is over before anything is waited for: no move gets in
    clearGameState(table);
    const auto others
        = table.players | rv::keys | rv::filter([&](const PlayerId& id) { return id != playerId; }) | rng::to_vector;
    const auto penalty = penaltyMmr != 0
        ? co_await table.shared.penalizeAbandonment(table.id, playerId, gameId, penaltyMmr, others)
        : MmrPenalty{};
    co_await sendToAll(table, makeLostOnTime(table.id, playerId, penalty));
    co_await sendUserGames(table);
    co_await sendLadder(table);
    co_await sendToAll(table, std::move(dealFinished));
    if (table.isMatchPlayed) { co_await sendLeaveMatch(table); }
}

// On the strand of the table, held by `tablePtr`: waits for the time of the turn `serial` of the game `gameId` to run
// out, and ends the game if it does. Any change of the clock wakes it (`TurnClock::timer`): a pause, which holds it
// until the resume, and the end of the turn, of the deal and of the game, which change the serial and end the wait.
auto waitTurnClock(const TablePtr tablePtr, const std::int32_t gameId, const std::uint64_t serial) -> task<>
{
    auto& table = *tablePtr;
    const auto isTurnOn = [&] {
        return not table.isClosed
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId
            and table.turnClock.serial == serial;
    };
    if (not isTurnOn()) { co_return; }
    if (not table.turnClock.timer) { table.turnClock.timer.emplace(table.ex); }
    for (;;) {
        auto& clock = table.turnClock;
        auto& timer = *clock.timer;
        const auto isWaiting = clock.isHeld or clock.isActing;
        timer.expires_at(isWaiting ? std::chrono::steady_clock::time_point::max() : clock.deadline());
        std::ignore = co_await timer.async_wait();
        if ((co_await stdx::get_stop_token()).stop_requested() or not isTurnOn()) { co_return; }
        if (table.turnClock.isRunning()
            and not table.turnClock.isActing
            and std::chrono::steady_clock::now() >= table.turnClock.deadline()) {
            break;
        }
    }
    table.turnClock.settle(std::chrono::steady_clock::now());
    co_await loseOnTime(table, table.turnClock.playerId);
}

// The players who wait in the match are told that a seat is free in another one: their clients look again
auto promptMatchRetry(const TablePtr tablePtr) -> task<>
{
    const auto& table = *tablePtr;
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    if (table.isClosed or table.kind != PartyKind::MATCH or table.isMatchPlayed or isGameOn) { co_return; }
    PREF_DD(table.id);
    co_await sendFindMatchRetry(table);
}

// A player has left the match, so it has a free seat: the players who wait in the other matches, or in this one
// when another is fuller, are told to look again. The server moves nobody by itself, see `changeTable`.
auto seatOpened(const Table& table) -> task<>
{
    // a match that has had its game takes nobody: its players leave it
    if (table.isClosed or table.kind != PartyKind::MATCH or table.isMatchPlayed) { co_return; }
    for (auto& waiting : co_await table.shared.matchesToRetry()) {
        const auto sch = waiting->sch;
        co_await stdx::starts_on(sch, promptMatchRetry(std::move(waiting)));
    }
}

// The player leaves with the session that holds their seat. The game of the table, if any, is over.
auto removePlayer(Table& table, Player::Id playerId, const PlayerSession::Id sessionId, const bool penalize = false)
    -> task<>
{
    PREF_DD(table.id, playerId, sessionId);
    // The seat is given up in the shared state, the table is changed here. Not if the seat isn't of this session
    // anymore: the player is being removed already, or has come back, here or on the way to the table.
    if (const auto it = table.players.find(playerId);
        it == std::end(table.players) or it->second.sessionId != sessionId) {
        co_return;
    }
    const auto unseated = co_await table.shared.unseat(table.id, playerId, sessionId);
    if (unseated == Unseated::SeatNotHeld) { co_return; }
    co_await vacateSeat(table, std::move(playerId), unseated == Unseated::Closed, penalize);
    co_await seatOpened(table);
}

// What the table is from now on: a match since now, say, which is how long its players have looked for one
auto setKind(Table& table, const PartyKind kind) -> void
{
    if (table.kind == kind) { return; }
    table.kind = kind;
    table.isMatchPlayed = false; // the last player of a match that is over stays at it, solo
    table.kindSince = localTimeSinceEpochInSec();
}

// The player of the session goes to another table: into a party, to a match, or out of either. The seat
// changes in the shared state; here the player leaves this table, with the connection as it is, and the caller brings
// them to the table they got. Only a player who leaves for nowhere else does it during a game, which is over then,
// as when they log out. A player whose table only becomes something else stays, and everyone at it learns what it is.
auto leaveTable(const TablePtr tablePtr, const PlayerSession session, const MoveTarget target)
    -> task<std::expected<Moved, std::string>>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, session.id);
    if (not table.isSeated(session)) { co_return std::unexpected{std::string{NotSeated}}; }
    const auto isGameOn = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    if (isGameOn and not std::holds_alternative<ToSolo>(target)) { co_return std::unexpected{std::string{GameIsOn}}; }
    auto moved = co_await table.shared.move(table.id, session.playerId, session.id, target);
    if (not moved) { co_return moved; }
    if (not moved->table) {
        // a player who was told to look for a match again and has nowhere to go: nothing has changed
        if (const auto* toMatch = std::get_if<ToMatch>(&target); toMatch != nullptr and toMatch->isRetry) {
            co_return moved;
        }
        setKind(table, moved->kind);
        co_await sendPartyState(table);
        co_return moved;
    }
    // The seat is of that session still: the shared state has just checked, and gives a newer one of the player the
    // seat at the other table. The one who leaves a game is told, as the others are, that they have left it and what it
    // costs them; the rest they learn from what the other table tells them.
    const auto ch = table.player(session.playerId).conn.ch;
    // the game may have ended while the shared state was asked
    const auto isLeavingGame = table.stage != GameStage::UNKNOWN or table.isGameStarting;
    const auto penalty
        = co_await vacateSeat(table, session.playerId, moved->isClosed, std::holds_alternative<ToSolo>(target));
    if (isLeavingGame) {
        co_await sendToOne(ch, makePlayerLeft(table.id, session.playerId, penalty.penalty, penalty.bonus));
    }
    co_await seatOpened(table);
    co_return moved;
}

// Waits for the player to come back and removes them otherwise; the time of a pause of the game doesn't count. The
// others at the table and the friends of the player are told that the connection is gone, and told again if they come
// back.
// The table is held: it may be closed in the meantime.
auto disconnected(const TablePtr tablePtr, const PlayerSession session) -> task<>
{
    auto& table = *tablePtr;
    const auto& playerId = session.playerId;
    PREF_DD(table.id, playerId);
    // nothing to wait for when the player has left or another connection took the seat over
    if (not table.isSeated(session)) { co_return; }
    // The three players of a match are being asked whether they are ready: the other two wait for this one, so the
    // seat doesn't wait for them to come back. The player leaves as one who logs out does, and the others are told to
    // look again. A party of friends keeps the seat, and so does a game that has started (`isGameStarting` included).
    if (isMatchReady(table)) {
        PREF_I("{}, {}, disconnected during the ready check of a match", PREF_V(table.id), PREF_V(playerId));
        // Marked with no suspension after the check above: the last answer of the others may arrive while the shared
        // state is asked for the seat, and no game starts with a player who is on the way out (`isEveryoneReady`,
        // `startGame`). A game that is starting already (`isGameStarting`) has made `isMatchReady` false: its players
        // keep their seats, and nobody is removed from a game that is recorded.
        table.player(playerId).isLeaving = true;
        co_await removePlayer(table, playerId, session.id);
        // The seat is given up: the player is gone with the mark, the players left are reset (`clearGameState`), and
        // the check starts again with the next one who joins. Or another connection of the player took the seat over
        // meanwhile: the mark stays for it, which clears it when it has its channel (`reconnectPlayer`) and starts the
        // game that was held back. Or the shared state didn't give the seat up as a newer session of the player has
        // it, and this session has it still: the mark stays for that session too, and the code below handles this
        // one as any lost connection.
        if (not table.isSeated(session)) { co_return; }
    }
    // The shared state tells whether the seat is still held by this session: a newer connection of the player may be
    // on its way to the table, which doesn't know it yet. Their friends are told if it is.
    const auto holdsSeat = co_await table.shared.setDisconnected(table.id, playerId, session.id);
    // the player may have come back or left while the shared state was asked
    if (not table.isSeated(session)) { co_return; }
    auto& player = table.player(playerId);
    if (not player.conn.reconnectTimer) { player.conn.reconnectTimer.emplace(table.ex); }
    // Nothing is waited for from here to the wait for the timer, so a connection that comes back can't be missed: it
    // finds the timer armed and the player marked, and cancels the one and clears the other.
    player.conn.armReconnectTimer(table.reconnectTimeout, table.isPaused());
    if (holdsSeat) {
        player.conn.disconnectedAt = localTimeSinceEpochInSec();
        notifyConnectionChanged(table, playerId, true);
    }
    // A pause and a resume wake the wait too, as they arm the timer again: it goes on until the time has run out
    for (;;) {
        // looked up each time: the player may be gone after a wait
        const auto [error] = co_await table.player(playerId).conn.reconnectTimer->async_wait();
        // the server stops
        if ((co_await stdx::get_stop_token()).stop_requested()) { co_return; }
        if (error and error != net::error::operation_aborted) {
            PREF_DW(table.id, error);
            co_return;
        }
        // the player may have come back or left meanwhile
        if (not table.isSeated(session)) { co_return; }
        // a timer that a pause holds expires at the end of time
        if (table.player(playerId).conn.reconnectTimer->expiry() <= std::chrono::steady_clock::now()) { break; }
    }
    co_await removePlayer(table, playerId, session.id, true);
}

using TrickComparator = std::function<bool(int, int)>;
[[nodiscard]] constexpr auto compareTricks(const ContractLevel level) -> TrickComparator
{ return level == ContractLevel::Miser ? TrickComparator{std::less_equal{}} : TrickComparator{std::greater_equal{}}; }

template<std::ranges::input_range Range, typename Pred>
[[nodiscard]] auto allPoolsSatisfy(const Range& pools, Pred pred) -> bool
{ return rng::all_of(pools, pred); }

struct DistributedPoolScore {
    std::map<Player::Id, std::int32_t> pools;
    FinalWhists whists;
    std::int32_t dump{};
};

auto distributePoolValue(
    std::map<Player::Id, std::int32_t>& currentPool,
    const Player::IdView scorePlayerId,
    const int value,
    const std::span<const Player::Id> opponentIds) -> DistributedPoolScore
{
    assert(currentPool.contains(std::string{scorePlayerId}) and "score player exists");
    assert(value >= 0 and "distributed pool score is non-negative");
    assert(rng::all_of(opponentIds, [&](const Player::Id& opponentId) { return opponentId != scorePlayerId; }));
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");

    auto result = DistributedPoolScore{};
    auto remaining = value;
    while (remaining > 0) {
        if (currentPool.at(std::string{scorePlayerId}) < ScoreTarget) {
            ++result.pools[std::string{scorePlayerId}];
            ++currentPool.at(std::string{scorePlayerId});
            --remaining;
            continue;
        }

        const auto recipientIt = rng::max_element(opponentIds, std::less<>{}, [&](const Player::Id& playerId) {
            return currentPool.at(playerId) < ScoreTarget ? currentPool.at(playerId) : -1;
        });
        if (recipientIt == std::end(opponentIds) or currentPool.at(*recipientIt) >= ScoreTarget) { break; }

        ++result.pools[*recipientIt];
        result.whists[*recipientIt] += 10;
        ++currentPool.at(*recipientIt);
        --remaining;
    }

    result.dump = -remaining;
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");
    return result;
}

[[maybe_unused]] auto hasDeclarerFulfilledContract(Table& table) -> bool
{
    return findDeclarerId(table)
        .transform([&](const Player::Id& declarerId) {
            const auto& declarer = table.players.at(declarerId);
            const auto contractLevel = makeContractLevel(declarer.bid);
            return compareTricks(contractLevel)(declarer.tricksTaken, declarerReqTricks(contractLevel));
        })
        .value_or(false);
}

auto updateScoreSheetForDeal(Table& table, const bool isDownThreeTricks) -> ScoreSheet
{
    auto lastDealScoreSheet = ScoreSheet{};
    findDeclarerId(table) | OnValue([&](const Player::Id& declarerId) {
        const auto& declarerPlayer = table.players.at(declarerId);
        const auto declarer = Declarer{
            .id = declarerId,
            .contractLevel = makeContractLevel(declarerPlayer.bid),
            .tricksTaken = declarerPlayer.tricksTaken,
            .isDownThreeTricks = isDownThreeTricks,
        };
        auto whisters = std::vector<Whister>{};
        for (const auto& passerPlayer : getTwoPassers(table)) {
            whisters.emplace_back(
                passerPlayer.get().id,
                makeWhistingChoice(passerPlayer.get().whistingChoice),
                passerPlayer.get().tricksTaken);
        }
        for (const auto& [id, entry] : calculateDealScore(table.scoreSheet, declarer, whisters)) {
            table.scoreSheet[id].dump.push_back(entry.dump);
            table.scoreSheet[id].pool.push_back(entry.pool);
            lastDealScoreSheet[id].dump.push_back(entry.dump);
            lastDealScoreSheet[id].pool.push_back(entry.pool);
            for (const auto& [targetId, whist] : entry.whists) {
                table.scoreSheet[id].whists[targetId].push_back(whist);
                lastDealScoreSheet[id].whists[targetId].push_back(whist);
            }
        }
    }) | OnNone([&] { // PassGame
        const auto players = pref::players(table);
        const auto minTricksTaken = rng::min(players | rv::transform(&Player::tricksTaken));
        auto currentPool = players
            | rv::transform([&](const Player& player) {
                               return std::pair{player.id, sum(table.scoreSheet[player.id].pool)};
                           })
            | rng::to<std::map<Player::Id, std::int32_t>>;
        for (const auto& player : players) {
            assert(table.passGame.now);
            assert(table.passGame.round != 0);
            if (const auto price = progressionTerm(table.passGame.round, PassGame::s_progression);
                player.tricksTaken == 0) {
                const auto opponentIds = table.tableOrder | rv::filter(notEqualTo(player.id)) | rng::to_vector;
                const auto distributed = distributePoolValue(currentPool, player.id, price, opponentIds);
                for (const auto& [playerId, pool] : distributed.pools) {
                    table.scoreSheet[playerId].pool.push_back(pool);
                    lastDealScoreSheet[playerId].pool.push_back(pool);
                }
                for (const auto& [targetId, whist] : distributed.whists) {
                    table.scoreSheet[player.id].whists[targetId].push_back(whist);
                    lastDealScoreSheet[player.id].whists[targetId].push_back(whist);
                }
                table.scoreSheet[player.id].dump.push_back(distributed.dump);
                lastDealScoreSheet[player.id].dump.push_back(distributed.dump);
            } else {
                const auto dump = (player.tricksTaken - minTricksTaken) * price;
                table.scoreSheet[player.id].dump.push_back(dump);
                lastDealScoreSheet[player.id].dump.push_back(dump);
            }
        }
    });
    return lastDealScoreSheet;
}

// The deal is scored and recorded. Returns whether the game is over with it, or nothing when the game is gone: a
// player has left while the shared state was asked.
auto dealFinished(Table& table, const bool isDownThreeTricks) -> task<std::optional<bool>>
{
    const auto gameId = table.gameId;
    const auto isGameOn = [&] { return table.stage != GameStage::UNKNOWN and table.gameId == gameId; };
    const auto declarerId
        = findDeclarerId(table).transform([](const Player::Id& id) { return std::string{id}; }).value_or("");
    const auto contract = std::empty(declarerId) ? std::string{} : table.players.at(declarerId).bid;
    const auto decisions = players(table)
        | rv::transform([&](const Player& player) {
                               auto choice = std::string{};
                               if (not declarerId.empty() and player.id == declarerId) {
                                   choice = contract;
                               } else if (not std::empty(player.whistingChoice)) {
                                   choice = player.whistingChoice;
                               } else if (not std::empty(player.bid)) {
                                   choice = player.bid;
                               }
                               return std::pair{player.id, choice};
                           })
        | rng::to_vector;
    const auto tricks = players(table)
        | rv::transform([](const Player& player) { return std::pair{player.id, player.tricksTaken}; })
        | rng::to_vector;
    table.gameDuration = pref::durationInSec(table.gameStarted);
    PREF_I("{}, gameId: {} duration: {}", PREF_V(table.id), table.gameId, formatDuration(table.gameDuration));
    const auto lastDealScoreSheet = updateScoreSheetForDeal(table, isDownThreeTricks);
    const auto finalResult = calculateFinalResult(makeFinalScore(table.scoreSheet));
    auto playerDealScores = std::vector<std::pair<Player::Id, DealPlayerScore>>{};
    auto lastDealMmr = std::map<Player::Id, std::int32_t>{};
    auto userGames = std::vector<std::pair<Player::Id, UserGame>>{};
    // what the players had in the game before this deal
    const auto prevGames = co_await table.shared.userGames(gameId, table.scoreSheet | rv::keys | rng::to_vector);
    if (not isGameOn()) { co_return std::nullopt; }
    for (const auto& [playerId, score] : table.scoreSheet) {
        auto prevPool = 0;
        auto prevDump = 0;
        auto prevWhists = 0;
        auto prevMmr = 0;
        if (const auto it = prevGames.find(playerId); it != std::end(prevGames)) {
            const auto& game = it->second;
            prevPool = game.pool();
            prevDump = game.dump();
            prevWhists = game.whists();
            prevMmr = game.mmr();
        }

        PREF_DD(table.id, playerId, score.dump, score.pool);
        auto totalWhists = 0;
        for (const auto& [id, whists] : score.whists) {
            PREF_D("{}, whists: {} -> {}", PREF_V(table.id), whists, id);
            totalWhists += rng::accumulate(whists, 0);
        }
        const auto totalPool = rng::accumulate(score.pool, 0);
        const auto totalDump = rng::accumulate(score.dump, 0);
        const auto totalMmr = finalResult.at(playerId);
        auto dealScore = DealPlayerScore{};
        dealScore.set_pool(totalPool - prevPool);
        dealScore.set_dump(totalDump - prevDump);
        dealScore.set_whists(totalWhists - prevWhists);
        dealScore.set_mmr(totalMmr - prevMmr);
        lastDealMmr.emplace(playerId, totalMmr - prevMmr);
        playerDealScores.emplace_back(playerId, std::move(dealScore));
        userGames.emplace_back(
            playerId, makeUserGame(table.gameId, table.gameDuration, totalPool, totalDump, totalWhists, totalMmr));
    }
    const auto deal = makeDeal(
        table.dealId,
        table.pendingDealHands,
        table.pendingDealTalon,
        table.talon.discardedCards,
        declarerId,
        contract,
        decisions,
        tricks,
        playerDealScores,
        table.trickHistory);
    const auto pools = table.scoreSheet
        | rv::values
        | rv::transform(&Score::pool)
        | rv::transform([](const auto& pool) { return rng::accumulate(pool, 0); });
    const auto isGameOver = allPoolsSatisfy(pools, [](const std::int32_t pool) { return pool == ScoreTarget; });
    PREF_DD(table.id, isGameOver, pools);
    table.isGameFinishing = isGameOver;
    co_await table.shared.recordDeal(gameId, deal, userGames);
    if (not isGameOn()) { co_return std::nullopt; }
    PREF_DD(table.id, finalResult);
    co_await sendUserGames(table);
    co_await sendLadder(table);
    if (not isGameOn()) { co_return std::nullopt; }
    co_await sendDealFinished(table, lastDealMmr, lastDealScoreSheet, isGameOver);
    table.clear();
    co_return isGameOver;
}

auto updateStageGame(Table& table) -> void
{
    const auto bids = players(table) | rv::transform(&Player::bid);
    const auto passCount = rng::count(bids, std::string_view{PREF_PASS});
    const auto activeCount = rng::count_if(bids, [](auto&& bid) { return not std::empty(bid) and bid != PREF_PASS; });
    if (std::cmp_equal(passCount, WhistersCount) and std::cmp_equal(activeCount, DeclarerCount)) {
        const auto& contract = *rng::find_if(bids, notEqualTo(PREF_PASS));
        table.stage = contract.contains(PREF_WT) ? GameStage::WITHOUT_TALON : GameStage::TALON_PICKING;
        return;
    }
    if (std::cmp_equal(passCount, NumberOfPlayers)) {
        table.passGame.update();
        table.stage = GameStage::PLAYING;
        return;
    }
    table.stage = GameStage::BIDDING;
}

// No game starts during the maintenance: the ready check of the players (of all, or of `only`) is over, and they are
// told why
auto refuseGame(Table& table, const std::optional<Player::Id> only) -> task<>
{
    PREF_DI(table.id, UnderMaintenance);
    for (auto& [playerId, player] : table.players) {
        if (only and playerId != *only) { continue; }
        player.readyCheckState = ReadyCheckState::NOT_REQUESTED;
        // as if they had declined: the client shows the button to ask again
        std::ignore = trySendToOne(player.conn.ch, makeReadyCheck(table.id, playerId, ReadyCheckState::DECLINED));
        std::ignore = trySendToOne(player.conn.ch, makePartyError(table.id, std::string{UnderMaintenance}));
    }
    co_return;
}

auto startGame(Table& table) -> task<>
{
    assert(std::size(table.players) == NumberOfPlayers);
    // one more answer to the ready check may come while the game starts, or later: it starts no other game
    if (table.isGameStarting or table.stage != GameStage::UNKNOWN) { co_return; }
    table.isGameStarting = true;
    auto _ = ex::scope_guard{[&] noexcept { table.isGameStarting = false; }};
    const auto playerIds = table.players | rv::keys | rng::to_vector;
    // TODO: use UTC on the server and local time zone on the client
    const auto gameStarted = localTimeSinceEpochInSec();
    const auto gameId = co_await table.shared.startGame(table.id, playerIds, gameStarted);
    if (gameId == 0) {
        co_await refuseGame(table, std::nullopt);
        co_return;
    }
    // the shared state has taken the match out of the search
    if (table.kind == PartyKind::MATCH) { table.isMatchPlayed = true; }
    // a player may have left meanwhile: nobody plays that game, and the match is over for the others
    if (not rng::equal(table.players | rv::keys, playerIds)) {
        if (table.isMatchPlayed) { co_await sendLeaveMatch(table); }
        co_return;
    }
    table.gameStarted = gameStarted;
    table.gameId = gameId;
    table.dealId = 0;
    table.pause = {}; // the quota of the pauses and the time played are of a game
    table.pause.runningSince = table.pauseRules.now();
    // the whole bonus of every player, for the game
    stopTurnClock(table);
    table.turnClock.bonusLeft.clear();
    for (const auto& id : playerIds) { table.turnClock.bonusLeft.emplace(id, table.clockRules.bonus); }
    PREF_I(
        "{}, gameId: {} started: {} {}",
        PREF_V(table.id),
        table.gameId,
        formatDate(table.gameStarted),
        formatTime(table.gameStarted));
    setTableOrderForNewGame(table);
    resetWhoseTurn(table);
    setForehandId(table);
    // a player who leaves while the cards are dealt takes the game with them
    const auto isGameOn = [&] { return table.gameId == gameId and std::size(table.tableOrder) == NumberOfPlayers; };
    co_await sendTableOrder(table);
    if (not isGameOn()) { co_return; }
    co_await dealCards(table);
    if (not isGameOn()) { co_return; }
    co_await sendForehand(table);
    if (not isGameOn()) { co_return; }
    // the state of the pause (running, the whole quota) before anyone can act, with nothing suspended up to the turn
    notifyGamePause(table);
    table.stage = GameStage::BIDDING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

[[nodiscard]] auto toServerAuthToken(const std::string_view authToken) -> std::string
{ return hashToken(hex2bytes(authToken)); }

[[nodiscard]] auto generateClientAuthToken() -> std::string
{ return bytes2hex(generateToken()); }

// The player sits down at the table: the seat is theirs in the shared state already
auto takeSeat(
    Table& table,
    const ChannelPtr& ch,
    const Player::IdView playerId,
    PlayerSession& session,
    const PlayerSession::Id sessionId) -> void
{
    session.id = sessionId;
    session.playerId = playerId;
    session.tableId = table.id;
    PREF_DD(session.tableId, session.playerId, session.playerName, session.id, session.subscription);
    const auto [it, _] = table.players.emplace(
        session.playerId,
        Player{session.playerId, session.playerName, session.subscription, session.avatarVersion, session.id, ch});
    it->second.seatedSince = localTimeSinceEpochInSec();
}

// What a player who gets to a table is answered with
struct LoggedIn {
    std::string authToken; // the new token
};
struct Authenticated { };
struct ChangedTable {
    PartyKind kind = PartyKind::PARTY; // what the table is, as the shared state had it when the player was seated
};
using JoinedAs = std::variant<LoggedIn, Authenticated, ChangedTable>;

// The server asks the players of a match whether they are ready, once the last of them is in
auto startMatchReadyCheck(Table& table) -> task<>
{
    PREF_DD(table.id);
    for (auto& readyCheckState : players(table) | rv::transform(&Player::readyCheckState)) {
        readyCheckState = ReadyCheckState::NOT_REQUESTED;
    }
    co_await sendReadyCheckOfServer(table);
}

// The player gets to the table with the seat the shared state gave them: a new player sits down, one who is at the
// table already comes back with this connection. It is the table that tells: the connections of a player get here
// in any order, and the latest session keeps the seat. Returns the session of the connection, an empty one when it
// isn't let in. A player who logs in is new or comes back; one who comes from another table is new.
auto joinTable(
    const TablePtr tablePtr,
    const ChannelPtr ch,
    const Player::Id playerId,
    Player::Name playerName,
    const bool subscription,
    const AvatarVersion avatarVersion,
    const PlayerSession::Id sessionId,
    JoinedAs joinedAs) -> task<PlayerSession>
{
    auto& table = *tablePtr;
    auto session = PlayerSession{};
    if (table.isClosed) { co_return session; } // the server stops
    const auto it = table.players.find(playerId);
    const auto isNew = it == std::end(table.players);
    const auto* changedTable = std::get_if<ChangedTable>(&joinedAs);
    // of a player who changes the table, a connection that came later is at the new one already
    if (not isNew and (it->second.sessionId > sessionId or changedTable != nullptr)) {
        PREF_DW(table.id, playerId, sessionId);
        co_await sendClose(ch, AnotherTabConnected);
        co_return session;
    }
    session.playerName = std::move(playerName);
    session.subscription = subscription;
    session.avatarVersion = avatarVersion;
    if (isNew) { takeSeat(table, ch, playerId, session, sessionId); }
    PREF_DD(table.id, session.playerName, playerId);
    // the one who made the table what it is may be still on the way here
    if (changedTable != nullptr) { setKind(table, changedTable->kind); }
    // Told now, before anything is waited for: the players get here one at a time, and it is the last of them who
    // makes the server ask
    const auto isLastOfMatch = changedTable != nullptr and isMatchReady(table);
    if (changedTable != nullptr) {
        co_await sendPartyStateToOne(table, ch);
    } else if (auto* loggedIn = std::get_if<LoggedIn>(&joinedAs)) {
        co_await sendLoginResponse(table, ch, playerId, std::move(loggedIn->authToken));
    } else {
        co_await sendAuthResponse(table, ch, playerId, session.playerName);
    }
    if (not isNew) {
        co_await reconnectPlayer(table, ch, playerId, session, sessionId);
        co_return session;
    }
    co_await sendPlayerJoined(table, session);
    co_await sendUserGames(table);
    co_await sendLadder(table);
    // a player may have left while the shared state was asked: nobody is asked then
    if (isLastOfMatch and isMatchReady(table)) { co_await startMatchReadyCheck(table); }
    co_return session;
}

// The player of the session goes to another table, see `leaveTable`. The session of the connection is of the new
// table then; it is empty when the connection isn't let in there. A player who can't go stays and is told why.
auto changeTable(Server& server, const ChannelPtr& ch, PlayerSession& session, MoveTarget target) -> task<>
{
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) { co_return; }
    auto sch = table->sch;
    auto moved = co_await stdx::starts_on(sch, leaveTable(std::move(table), session, std::move(target)));
    if (not moved) {
        PREF_I("{}, {}, error: {}", PREF_V(session.tableId), PREF_V(session.playerId), moved.error());
        co_await sendToOne(ch, makePartyError(session.tableId, std::move(moved.error())));
        co_return;
    }
    // the player as the store has them: an administrator may have renamed them since the connection logged in
    if (not std::empty(moved->playerName)) {
        session.playerName = moved->playerName;
        session.subscription = moved->subscription;
        session.avatarVersion = moved->avatarVersion;
    }
    if (not moved->table) { co_return; }
    sch = moved->table->sch;
    session = co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(moved->table),
            ch,
            session.playerId,
            session.playerName,
            session.subscription,
            session.avatarVersion,
            session.id,
            ChangedTable{.kind = moved->kind}));
}

// The player, whose password is checked or who has just signed up, gets a token and a seat
auto logIn(Server& server, const ChannelPtr& ch, const PlayerId playerId, PlayerName playerName) -> task<PlayerSession>
{
    auto& shared = server.shared;
    auto authToken = generateClientAuthToken();
    co_await shared.addAuthToken(playerId, toServerAuthToken(authToken));
    auto seat = co_await shared.seat(playerId);
    if (not seat) {
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        // the token of a login that hasn't happened is nobody's
        co_await shared.revokeAuthToken(playerId, toServerAuthToken(authToken));
        if (seat.error() == Maintenance) {
            co_await sendToOne(ch, makeLoginMaintenance((co_await shared.maintenanceState()).message));
        } else {
            co_await sendLoginError(ch, std::move(seat.error()));
        }
        co_return PlayerSession{};
    }
    const auto sch = seat->table->sch;
    co_return co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(seat->table),
            ch,
            playerId,
            std::move(playerName),
            seat->subscription,
            seat->avatarVersion,
            seat->sessionId,
            LoggedIn{.authToken = std::move(authToken)}));
}

auto handleLoginRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    auto loginRequest = makeMethod<LoginRequest>(msg);
    if (not loginRequest) { co_return PlayerSession{}; }
    auto& playerName = *loginRequest->mutable_player_name();
    auto& shared = server.shared;
    PREF_DD(playerName);
    auto isValid = false;
    const auto login = co_await shared.findLogin(playerName);
    if (login) {
        // Argon2 takes tens of milliseconds and 64 MiB: the tables don't wait for it.
        // The checker gets copies: the data may change meanwhile.
        isValid = co_await runOn(
            server.passwordCheckerEx, server.ex, [password = loginRequest->password(), hash = login->passwordHash] {
                return verifyPassword(password, hash);
            });
    }
    if (not isValid) {
        auto error = fmt::format("unknown {} or wrong password", PREF_V(playerName));
        PREF_DW(error);
        co_await sendLoginError(ch, std::move(error));
        co_return PlayerSession{};
    }
    assert(login);
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    // a suspended user is told so, and until when: the password is right
    if (login->banned) {
        PREF_I("banned: {}, {}", PREF_V(playerName), PREF_V(login->playerId));
        co_await sendToOne(ch, makeLoginBanned(login->bannedUntil, login->banReason));
        co_return PlayerSession{};
    }
    // a user who hasn't accepted the terms of use isn't logged in until they do: the client shows them and asks again
    if (not login->termsAccepted) {
        if (not loginRequest->accept_terms()) {
            PREF_DI(login->playerId, TermsNotAccepted);
            co_await sendToOne(ch, makeLoginTermsRequired());
            co_return PlayerSession{};
        }
        co_await shared.acceptTerms(login->playerId);
        PREF_I("terms of use accepted: {}, {}", PREF_V(playerName), PREF_V(login->playerId));
    }
    co_return co_await logIn(server, ch, login->playerId, std::move(playerName));
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A new user, made as `pref-cli add --user` makes one, and logged in at once. The answer is the one of a login when
// the user is made, a `SignUpResponse` with what is wrong when not.
auto handleSignUpRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    auto signUpRequest = makeMethod<SignUpRequest>(msg);
    if (not signUpRequest) { co_return PlayerSession{}; }
    auto& playerName = *signUpRequest->mutable_player_name();
    auto& shared = server.shared;
    PREF_DD(playerName);
    auto error = SignUpError::SIGN_UP_OK;
    if (not isValidPlayerName(playerName)) {
        error = SignUpError::SIGN_UP_INVALID_NAME;
    } else if (not isValidPassword(signUpRequest->password())) {
        error = SignUpError::SIGN_UP_INVALID_PASSWORD;
    } else if (isPasswordTheName(playerName, signUpRequest->password())) {
        error = SignUpError::SIGN_UP_PASSWORD_IS_NAME;
    }
    // nobody signs up during the maintenance, and no password is hashed for a name that is taken
    if (error == SignUpError::SIGN_UP_OK and (co_await shared.maintenanceState()).on) {
        error = SignUpError::SIGN_UP_MAINTENANCE;
    }
    if (error == SignUpError::SIGN_UP_OK and co_await shared.isNameTaken(playerName)) {
        error = SignUpError::SIGN_UP_NAME_TAKEN;
    }
    auto playerId = std::optional<PlayerId>{};
    if (error == SignUpError::SIGN_UP_OK) {
        // Argon2, as the check of a password: the tables don't wait for it
        auto passwordHash
            = co_await runOn(server.passwordCheckerEx, server.ex, [password = std::string{signUpRequest->password()}] {
                  return hashPassword(password);
              });
        // the name may have been taken meanwhile: of those who sign up with it at once, one gets it
        playerId = co_await shared.addUser(playerName, std::move(passwordHash));
        if (not playerId) { error = SignUpError::SIGN_UP_NAME_TAKEN; }
    }
    if (not playerId) {
        co_await sendSignUpError(ch, error);
        co_return PlayerSession{};
    }
    PREF_I("signed up: {}, {}", PREF_V(playerName), PREF_V(*playerId));
    co_return co_await logIn(server, ch, *playerId, std::move(playerName));
}

auto handleAuthRequest(Server& server, const Message& msg, const ChannelPtr& ch) -> task<PlayerSession>
{
    const auto authRequest = makeMethod<AuthRequest>(msg);
    if (not authRequest) { co_return PlayerSession{}; }
    const auto& playerId = authRequest->player_id();
    auto& shared = server.shared;
    auto user = co_await shared.authenticate(playerId, toServerAuthToken(authRequest->auth_token()));
    if (not user) {
        auto error = fmt::format("unknown {} or wrong auth token", PREF_V(playerId));
        PREF_DW(error);
        co_await sendAuthError(ch, std::move(error));
        co_return PlayerSession{};
    }
    // as with the password (see `handleLoginRequest`); the token stays, for when the ban ends
    if (user->banned) {
        PREF_I("banned: {}", PREF_V(playerId));
        co_await sendToOne(ch, makeAuthBanned(user->bannedUntil, user->banReason));
        co_return PlayerSession{};
    }
    if (not user->termsAccepted) {
        if (not authRequest->accept_terms()) {
            PREF_DI(playerId, TermsNotAccepted);
            co_await sendToOne(ch, makeAuthTermsRequired());
            co_return PlayerSession{};
        }
        co_await shared.acceptTerms(playerId);
        PREF_I("terms of use accepted: {}, {}", PREF_V(user->playerName), PREF_V(playerId));
    }
    auto seat = co_await shared.seat(playerId);
    if (not seat) {
        PREF_W("error: {}, {}", seat.error(), PREF_V(playerId));
        if (seat.error() == Maintenance) {
            co_await sendToOne(ch, makeAuthMaintenance((co_await shared.maintenanceState()).message));
        } else {
            co_await sendAuthError(ch, std::move(seat.error()));
        }
        co_return PlayerSession{};
    }
    const auto sch = seat->table->sch;
    co_return co_await stdx::starts_on(
        sch,
        joinTable(
            std::move(seat->table),
            ch,
            Player::Id{playerId},
            std::move(user->playerName),
            seat->subscription,
            seat->avatarVersion,
            seat->sessionId,
            Authenticated{}));
}

// A message acts on the table of the connection it came from: one that names a player of another table is dropped
template<typename Method>
[[nodiscard]] auto makeTableMethod(const Table& table, const Message& msg) -> std::optional<Method>
{
    auto result = makeMethod<Method>(msg);
    if (result and not table.players.contains(result->player_id())) {
        PREF_W("{}, error: {} names a player who is not at the table", PREF_V(table.id), msg.method());
        return {};
    }
    return result;
}

auto handleLogout(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    auto logout = makeTableMethod<Logout>(table, msg);
    if (not logout or logout->player_id() != session.playerId) { co_return; }
    auto& playerId = *logout->mutable_player_id();
    PREF_DD(table.id, playerId);
    // of now: the player may come back with another connection while the token is revoked, and stays then
    const auto sessionId = table.player(playerId).sessionId;
    co_await table.shared.revokeAuthToken(playerId, toServerAuthToken(logout->auth_token()));
    co_await removePlayer(table, std::move(playerId), sessionId, true);
}

// Returns whether the player leaves the table with their answer: a solo player who isn't ready for the match they
// were found is solo again, and the others go on looking for one
auto handleReadyCheck(Table& table, const Message& msg) -> task<bool>
{
    const auto readyCheck = makeTableMethod<ReadyCheck>(table, msg);
    if (not readyCheck) { co_return false; }
    const auto playerId = readyCheck->player_id();
    const auto state = readyCheck->state();
    PREF_D("{}, {}, state: {}", PREF_V(table.id), PREF_V(playerId), ReadyCheckState_Name(state));
    // a game is of three players: two aren't ready for whoever joins them later. A match has one game.
    if (std::size(table.players) != NumberOfPlayers or table.isMatchPlayed) { co_return false; }
    if (state == ReadyCheckState::REQUESTED) {
        for (auto& readyCheckState : players(table) | rv::transform(&Player::readyCheckState)) {
            readyCheckState = ReadyCheckState::NOT_REQUESTED;
        }
    }
    table.player(playerId).readyCheckState = (state == ReadyCheckState::REQUESTED) ? ReadyCheckState::ACCEPTED : state;
    // Decided before the message is forwarded: the players may answer at the same moment,
    // and only the answer that completes the check starts the game
    const auto isCheckCompleted = isEveryoneReady(table);
    const auto isLeaving = state == ReadyCheckState::DECLINED
        and table.kind == PartyKind::MATCH
        and table.stage == GameStage::UNKNOWN
        and not table.isGameStarting;
    co_await forwardToAllExcept(table, msg, playerId);
    if (isCheckCompleted and isEveryoneReady(table)) { co_await startGame(table); }
    co_return isLeaving;
}

auto handleBidding(Table& table, const Message& msg) -> task<>
{
    auto bidding = makeTableMethod<Bidding>(table, msg);
    if (not bidding) { co_return; }
    const auto playerId = bidding->player_id();
    auto& bid = *bidding->mutable_bid();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, bid);
    table.player(playerId).bid = std::move(bid);
    co_await forwardToAllExcept(table, msg, playerId);
    updateStageGame(table);
    if (table.passGame.now) { co_await sendOpenTalon(table); }
    advanceWhoseTurn(table, table.stage);
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto startPlayingFromForehand(Table& table) -> task<>;
auto finishDeal(Table& table, bool isDownThreeTricks = false) -> task<>;

auto handleDiscardTalon(Table& table, const Message& msg) -> task<>
{
    auto discardTalon = makeTableMethod<DiscardTalon>(table, msg);
    if (not discardTalon) { co_return; }
    const auto playerId = discardTalon->player_id();
    auto& declarer = table.player(playerId);
    if (const auto isDownThreeTricks = discardTalon->bid() == PREF_PASS; isDownThreeTricks) {
        declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid)) - 3;
        assert(declarer.tricksTaken >= 3 and declarer.tricksTaken <= 7);
        for (auto& p : players(table)) {
            if (p.bid == playerId) { continue; }
            p.whistingChoice = PREF_PASS;
        }
        co_await finishDeal(table, true);
        co_return;
    }
    declarer.bid = std::move(*discardTalon->mutable_bid());
    const auto& bid = declarer.bid;
    for (auto& card : *discardTalon->mutable_cards()) {
        table.talon.discardedCards.push_back(card);
        removeCardFromHand(table, playerId, std::move(card));
    }
    auto& discardedCards = table.talon.discardedCards;
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, discardedCards, bid);
    table.trump = getTrump(bid);
    co_await sendBidding(table, playerId, bid); // final bid
    table.stage = bid.contains(PREF_SIX) and bid.contains(PREF_SPADE) ? GameStage::PLAYING : GameStage::WHISTING;
    if (table.stage == GameStage::PLAYING) { // Stalingrad
        for (auto& p : getTwoPassers(table)) {
            p.get().whistingChoice = PREF_WHIST;
            co_await sendWhisting(table, p.get().id, p.get().whistingChoice);
        }
        co_await startPlayingFromForehand(table);
        co_return;
    }
    advanceWhoseTurn(table);
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handlePingPong(const Message& msg, const ChannelPtr& ch) -> task<>
{
    const auto pingPong = makeMethod<PingPong>(msg);
    if (not pingPong) { co_return; }
    co_await sendPingPong(msg, ch);
}

} // namespace

// Waits `Table::dealPause` before the next deal, as long as the game isn't paused: a pause holds what is left of the
// wait (the pause handler stores it, at the moment of the pause) and a resume gives it back, so the deal never starts
// during a pause. Returns whether the game is still on (a player may have left, or the table is closed); a game that
// isn't on at the start is not waited for, and the timer of the table is left alone.
auto waitBetweenDeals(Table& table, const std::int32_t gameId) -> task<bool>
{
    const auto isGameOn
        = [&] { return not table.isClosed and table.stage != GameStage::UNKNOWN and table.gameId == gameId; };
    // a detached wait may start after the game is gone: the timer may be another game's by now
    if (not isGameOn()) { co_return false; }
    if (not table.dealTimer) { table.dealTimer.emplace(table.ex); }
    table.dealDelayLeft = table.dealPause;
    table.dealDelayHeld = false;
    table.isDealDelayed = true;
    auto _ = ex::scope_guard{[&] noexcept { table.isDealDelayed = false; }};
    for (;;) {
        auto& timer = *table.dealTimer;
        if (table.isPaused()) {
            // Held before the timer is armed with the sentinel: a resume and another pause may be handled before this
            // wait wakes, and the pause handler must not take the sentinel's expiry for what is left of the wait
            table.dealDelayHeld = true;
            // woken by the resume (or by the end of the game)
            timer.expires_at(std::chrono::steady_clock::time_point::max());
            co_await timer.async_wait();
            if (not isGameOn()) { co_return false; }
            continue;
        }
        table.dealDelayHeld = false;
        timer.expires_after(table.dealDelayLeft.load());
        const auto [error] = co_await timer.async_wait();
        if (not isGameOn()) { co_return false; }
        // woken by a pause, or by a pause and its resume, which left what remained in `dealDelayLeft`: wait on
        if (not error and not table.isPaused()) { co_return true; }
    }
}

namespace {

// Deals the next deal of the game `gameId`, unless the game is gone: a detached step may meet a table that has been
// closed, or whose player has left (the game is over then), at each wait
auto startNextDeal(Table& table, const std::int32_t gameId) -> task<>
{
    const auto isGameOn = [&] {
        return not table.isClosed
            and table.stage != GameStage::UNKNOWN
            and table.gameId == gameId
            and std::size(table.players) == NumberOfPlayers
            and std::size(table.tableOrder) == NumberOfPlayers;
    };
    if (not isGameOn()) { co_return; }
    co_await dealCards(table);
    if (not isGameOn()) { co_return; }
    setNextDealTurn(table);
    co_await sendForehand(table);
    if (not isGameOn()) { co_return; }
    table.stage = GameStage::BIDDING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

// On the strand of the table, held by `tablePtr`: waits for the next deal as long as the game is on, and deals
auto nextDealAfterWait(const TablePtr tablePtr, const std::int32_t gameId) -> task<>
{
    auto& table = *tablePtr;
    // a player may have left during the wait: that game is over
    if (not co_await waitBetweenDeals(table, gameId)) { co_return; }
    co_await startNextDeal(table, gameId);
}

auto finishDeal(Table& table, const bool isDownThreeTricks) -> task<>
{
    const auto gameId = table.gameId;
    // nobody has a turn until the next deal: the clock stops before anything is waited for
    stopTurnClock(table);
    notifyTurnClock(table);
    const auto isGameOver = co_await dealFinished(table, isDownThreeTricks);
    if (not isGameOver) { co_return; } // a player has left: that game is over
    PREF_DD(table.id, *isGameOver);
    if (*isGameOver) {
        clearGameState(table);
        // the players of a match don't play another game together: each one is solo again
        if (table.isMatchPlayed) { co_await sendLeaveMatch(table); }
        co_return;
    }
    // The wait before the next deal doesn't belong to the connection of the player who played the last card: that one
    // reads its next message only when this step is over, so they couldn't pause, resume or do anything else meanwhile.
    // Without a wait to hold (none is set and no pause is on), the deal follows at once, in this step.
    if (table.dealScope == nullptr or (table.dealPause == 0ms and not table.isPaused())) {
        if (table.dealPause != 0ms and not co_await waitBetweenDeals(table, gameId)) { co_return; }
        co_await startNextDeal(table, gameId);
        co_return;
    }
    table.dealScope->spawn(
        stdx::starts_on(table.sch, nextDealAfterWait(table.shared_from_this(), gameId))
        | stdx::upon_error(Detached("nextDealAfterWait")));
}

auto updateDeclarerTakenTricks(Table& table) -> void
{
    auto& declarer = getDeclarer(table);
    declarer.tricksTaken = declarerReqTricks(makeContractLevel(declarer.bid));
}

auto openCards(Table& table) -> task<>
{
    const auto& [p0, p1] = getTwoPassers(table);
    co_await sendDealCardsExcept(table, p0.get().id, p0.get().hand);
    co_await sendDealCardsExcept(table, p1.get().id, p1.get().hand);
}

auto startPlayingFromForehand(Table& table) -> task<>
{
    forehandsTurn(table);
    table.stage = GameStage::PLAYING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handleHowToPlayChoice(Table& table, Player& player) -> task<>
{
    if (player.howToPlayChoice == PREF_OPENLY) { co_await openCardsAndLetAnotherWhisterPlay(table); }
    co_await startPlayingFromForehand(table);
}

auto handleWhisting(Table& table, const Message& msg) -> task<>
{
    using enum WhistingChoice;
    using enum GameStage;
    const auto whisting = makeTableMethod<Whisting>(table, msg);
    if (not whisting) { co_return; }
    const auto playerId = whisting->player_id();
    const auto choice = whisting->choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    table.player(playerId).whistingChoice += choice; // Pass + Whist, Pass + Pass, etc.
    co_await forwardToAllExcept(table, msg, playerId);
    if (table.isHalfWhistAfterPass()) {
        advanceWhoseTurn(table); // skip declarer
        advanceWhoseTurn(table);
        table.stage = WHISTING;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    if (table.isWhistAfterHalfWhist()) {
        {
            auto& whister = playerByWhistingChoice(table.players, HalfWhist);
            whister.whistingChoice = PREF_PASS;
            co_await sendWhisting(table, whister.id, whister.whistingChoice);
        }
        {
            auto& whister = playerByWhistingChoice(table.players, PassWhist);
            whister.whistingChoice = PREF_WHIST;
        }
        table.stage = HOW_TO_PLAY;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    if (table.isPassAfterHalfWhist()) {
        playerByWhistingChoice(table.players, PassPass).whistingChoice = PREF_PASS;
        table.passGame.resetRound();
        updateDeclarerTakenTricks(table);
        co_return co_await finishDeal(table);
    }
    if (table.areWhistersPass()) {
        const auto wasTrustCheckTieBreakPending = std::exchange(table.isTrustCheckTieBreakPending, false);
        if (const auto& declarer = getDeclarer(table);
            isMiserOrTenGame(declarer) and not wasTrustCheckTieBreakPending) {
            co_return co_await restartTrustCheckDecision(table, playerId);
        }
        table.passGame.resetRound();
        updateDeclarerTakenTricks(table);
        co_return co_await finishDeal(table);
    }
    const auto& declarer = getDeclarer(table);
    const auto contractLevel = makeContractLevel(declarer.bid);
    const auto isMiser = declarer.bid.contains(PREF_MIS);
    const auto oneWhist = table.areWhistersPassAndWhist();
    const auto bothWhist = table.areWhistersWhist();
    const auto oneOrBothWhist = oneWhist or bothWhist;
    if (isMiser and oneOrBothWhist) [[unlikely]] {
        if (table.forehandId == declarer.id) {
            table.isDeclarerFirstMiserTurn = true;
        } else if (table.areWhistersWhist()) {
            co_await openCards(table);
            co_await sendMiserCards(table);
        } else {
            assert(table.areWhistersPassAndWhist());
            co_await openCardsAndLetAnotherWhisterPlay(table);
            co_await sendMiserCards(table);
        }
        co_return co_await startPlayingFromForehand(table);
    }
    if (bothWhist) {
        if (contractLevel == ContractLevel::Ten) { co_await openCards(table); }
        co_return co_await startPlayingFromForehand(table);
    }
    if (oneWhist) {
        if (choice != PREF_WHIST) { setWhoseTurn(table, playerByWhistingChoice(table.players, Whist).id); }
        if (contractLevel == ContractLevel::Ten) {
            auto& whister = playerByWhistingChoice(table.players, Whist);
            whister.howToPlayChoice = PREF_OPENLY;
            co_await sendHowToPlay(table, whister.id, whister.howToPlayChoice);
            co_return co_await handleHowToPlayChoice(table, whister);
        }
        table.stage = HOW_TO_PLAY;
        co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
    }
    advanceWhoseTurn(table);
    table.stage = WHISTING;
    co_return co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

auto handleHowToPlay(Table& table, const Message& msg) -> task<>
{
    auto howToPlay = makeTableMethod<HowToPlay>(table, msg);
    if (not howToPlay) { co_return; }
    const auto playerId = howToPlay->player_id();
    auto& choice = *howToPlay->mutable_choice();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, choice);
    auto& player = table.player(playerId);
    player.howToPlayChoice = std::move(choice);
    co_await forwardToAllExcept(table, msg, playerId);
    co_await handleHowToPlayChoice(table, player);
}

auto resetPassGameIfNeeded(Table& table) -> void
{
    if (table.passGame.round != 0 and hasDeclarerFulfilledContract(table)) { table.passGame.resetRound(); }
}

auto handleMakeOffer(Table& table, const Message& msg) -> task<>
{
    const auto makeOffer = makeTableMethod<MakeOffer>(table, msg);
    if (not makeOffer) { co_return; }
    const auto playerId = makeOffer->player_id();
    const auto offerRequest = makeOffer->offer();
    const auto requestedTricks = makeOffer->tricks();
    PREF_D(
        "{}, {}, offer: {}, tricks: {}", PREF_V(table.id), PREF_V(playerId), Offer_Name(offerRequest), requestedTricks);
    auto& player = table.player(playerId);
    const auto isPassGame = table.passGame.now;
    auto* declarer = isPassGame ? nullptr : &getDeclarer(table);
    const auto isMiser = declarer != nullptr and declarer->bid.contains(PREF_MIS);
    const auto isDeclarerOffer = declarer != nullptr and declarer->id == player.id;
    if (offerRequest == Offer::OFFER_REQUESTED) {
        if (player.offer != Offer::OFFER_REQUESTED) {
            if (isDeclarerOffer) { co_await sendDealCardsExcept(table, player.id, player.hand); }
            if (isMiser) { co_await sendMiserCards(table); }
        }
        for (auto& offer :
             players(table) | rv::filter(notEqualTo(playerId), &Player::id) | rv::transform(&Player::offer)) {
            offer = Offer::NO_OFFER;
        }
        player.offerTricks = requestedTricks;
        if (isPassGame) {
            const auto remainingTricks = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
            player.tricksTaken += remainingTricks;
            PREF_DD(table.id, playerId, remainingTricks, player.tricksTaken);
            for (const auto& p : players(table)) { co_await sendGameState(table, p.conn.ch); }
            co_return co_await finishDeal(table);
        }
    }
    co_await forwardToAllExcept(table, msg, playerId);
    player.offer = offerRequest;
    if (rng::count_if(players(table), equalTo(Offer::OFFER_ACCEPTED), &Player::offer)
        == std::ssize(getOneOrTwoWhisters(table))) {
        const auto requesterIt = rng::find_if(players(table), equalTo(Offer::OFFER_REQUESTED), &Player::offer);
        assert(requesterIt != players(table).end());
        auto& requester = *requesterIt;
        const auto remainingTricks = TotalTricksPerDeal - sum(players(table) | rv::transform(&Player::tricksTaken));
        if (table.areWhistersWhist()) {
            auto whisters = getOneOrTwoWhisters(table);
            assert(std::size(whisters) == 2);
            assert(declarer != nullptr);
            const auto declarerTricks = std::clamp(requester.offerTricks, 0, remainingTricks);
            declarer->tricksTaken += declarerTricks;
            const auto whisterTricks = remainingTricks - declarerTricks;
            whisters[0].get().tricksTaken += (whisterTricks / 2) + (whisterTricks % 2);
            whisters[1].get().tricksTaken += whisterTricks / 2;
            PREF_DD(table.id, remainingTricks, declarerTricks, declarer->tricksTaken, whisterTricks);
        } else if (isMiser or table.areWhistersPassAndWhist()) {
            auto& whister = playerByWhistingChoice(table.players, WhistingChoice::Whist);
            assert(declarer != nullptr);
            const auto declarerTricks = std::clamp(requester.offerTricks, 0, remainingTricks);
            declarer->tricksTaken += declarerTricks;
            whister.tricksTaken += remainingTricks - declarerTricks;
            PREF_DD(table.id, remainingTricks, declarerTricks, declarer->tricksTaken, whister.tricksTaken);
        } else {
            assert(declarer != nullptr);
            declarer->tricksTaken += remainingTricks;
            PREF_DD(table.id, remainingTricks, declarer->tricksTaken);
        }
        resetPassGameIfNeeded(table);
        // TODO: create GameState once
        // TODO: send only taken tricks
        for (const auto& p : players(table)) { co_await sendGameState(table, p.conn.ch); }
        co_await finishDeal(table);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto handlePlayCard(Table& table, const Message& msg) -> task<>
{
    auto playCard = makeTableMethod<PlayCard>(table, msg);
    if (not playCard) { co_return; }
    const auto playerId = playCard->player_id();
    auto& card = *playCard->mutable_card();
    const auto playerName = table.playerName(playerId);
    PREF_DD(table.id, playerName, playerId, card);
    table.trick.emplace_back(std::string{playerId}, card);
    removeCardFromHand(table, playerId, std::move(card));
    co_await forwardToAll(table, msg);
    if (table.isDeclarerFirstMiserTurn) {
        table.isDeclarerFirstMiserTurn = false;
        if (table.areWhistersWhist()) {
            co_await openCards(table);
        } else {
            assert(table.areWhistersPassAndWhist());
            co_await openCardsAndLetAnotherWhisterPlay(table);
        }
    }
    if (const auto isNotTrickFinished = (std::size(table.trick) != 3); isNotTrickFinished) {
        advanceWhoseTurn(table);
    } else {
        const auto winnerId = decideTrickWinner(table);
        co_await sendTrickFinished(table);
        if (const auto isDealFinished = rng::all_of(players(table), &Hand::empty, &Player::hand); isDealFinished) {
            resetPassGameIfNeeded(table);
            co_return co_await finishDeal(table);
        }
        if (not table.passGame.now) {
            setWhoseTurn(table, winnerId);
        } else {
            ++table.talon.open;
            if (table.talon.open == 1) {
                co_await sendOpenTalon(table);
                forehandsTurn(table);
            } else if (table.talon.open == 2) {
                forehandsTurn(table);
            } else {
                setWhoseTurn(table, winnerId);
            }
        }
    }
    if (const auto declarerId = findDeclarerId(table); declarerId) {
        const auto isMiser = table.player((*declarerId).get()).bid.contains(PREF_MIS);
        if (isMiser and (*declarerId).get() == playerId) { co_await sendMiserCards(table); }
    }
    table.stage = GameStage::PLAYING;
    co_await sendPlayerTurn(table, decidePlayerTurn(table));
}

// Whether the message moves the game forward: a player's decision, which a pause refuses
[[nodiscard]] auto isGameplayMethod(const std::string_view method) -> bool
{
    return rng::contains(
        std::array<std::string_view, 6>{"Bidding", "DiscardTalon", "Whisting", "HowToPlay", "MakeOffer", "PlayCard"},
        method);
}

// A player pauses the game or resumes it, at once, on the strand of the table. A request that is refused changes
// nothing and is answered with the state of the pause as it is.
auto handleGamePause(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeMethod<GamePauseRequest>(msg);
    if (not request) { co_return; }
    const auto& playerId = session.playerId;
    const auto& ch = table.player(playerId).conn.ch;
    const auto refuse = [&](const std::string_view why) {
        PREF_D("{}, {}, pause request refused: {}", PREF_V(table.id), PREF_V(playerId), why);
        notifyGamePauseToOne(table, ch, playerId);
    };
    const auto& rules = table.pauseRules;
    const auto holdWait = [&] {
        // what is left of the wait between the deals is kept, once, until the wait takes it up again
        // (never from the sentinel of a wait that is held already)
        if (table.isDealDelayed
            and table.dealTimer
            and not table.dealDelayHeld
            and table.dealTimer->expiry() != std::chrono::steady_clock::time_point::max()) {
            table.dealDelayHeld = true;
            table.dealDelayLeft = std::max(
                0ms,
                std::chrono::ceil<std::chrono::milliseconds>(
                    table.dealTimer->expiry() - std::chrono::steady_clock::now()));
        }
        if (table.dealTimer) { table.dealTimer->cancel(); }
    };
    if (request->pause()) {
        if (table.stage == GameStage::UNKNOWN or table.isGameStarting or table.isGameFinishing) {
            co_return refuse("no game to pause");
        }
        if (table.isPaused()) { co_return refuse("already paused"); }
        auto& used = table.pause.used[playerId];
        if (used >= rules.pausesPerGame) { co_return refuse("no pauses left"); }
        ++used;
        ++table.pause.count;
        table.pause.played = table.pause.playedBy(rules.now()); // before the ID: it counts while the game runs
        // never zero, and never the ID of a pause of another game
        table.pause.id = (static_cast<std::uint64_t>(table.gameId) << 32) | table.pause.count;
        table.pause.by = playerId;
        table.pause.opponentsMayResumeAt = rules.now() + rules.lockout;
        holdWait();
        holdTurnClock(table);
        for (auto& [_, player] : table.players) { player.conn.holdReconnectTimer(); }
        PREF_DI(table.id, playerId, table.pause.id, used);
        notifyGamePause(table);
        notifyTurnClock(table);
        notifyReconnectTimes(table);
        co_return;
    }
    if (not table.isPaused()) { co_return refuse("not paused"); }
    if (request->pause_id() != table.pause.id) { co_return refuse("not the current pause"); }
    if (table.pause.by != playerId and rules.now() < table.pause.opponentsMayResumeAt) {
        co_return refuse("locked out");
    }
    PREF_DI(table.id, playerId, table.pause.id);
    table.pause.id = 0;
    table.pause.by.clear();
    table.pause.runningSince = rules.now();
    if (table.dealTimer) { table.dealTimer->cancel(); } // the wait goes on with what it has left
    resumeTurnClock(table);
    for (auto& [_, player] : table.players) { player.conn.resumeReconnectTimer(); }
    notifyGamePause(table);
    notifyTurnClock(table);
    notifyReconnectTimes(table);
}

auto handleLog(const PlayerSession& session, const Message& msg) -> void
{
    const auto log = makeMethod<Log>(msg);
    if (not log) { return; }
    PREF_I("{}, [client] {}, playerId: {}", PREF_V(session.tableId), log->text(), log->player_id());
}

auto handleSpeechBubble(Table& table, const Message& msg) -> task<>
{
    const auto speechBubble = makeTableMethod<SpeechBubble>(table, msg);
    if (not speechBubble) { co_return; }
    const auto playerId = speechBubble->player_id();
    PREF_DD(table.id, playerId);
    co_await forwardToAllExcept(table, msg, playerId);
}

// Voice chat is between the players who have a subscription: a signal from or to anyone else goes nowhere
auto handleAudioSignal(Table& table, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto audioSignal = makeMethod<AudioSignal>(msg);
    if (not audioSignal) { co_return; }
    const auto& fromPlayerId = audioSignal->from_player_id();
    const auto& toPlayerId = audioSignal->to_player_id();
    PREF_DD(table.id, fromPlayerId, toPlayerId);
    if (fromPlayerId != session.playerId) {
        PREF_W(
            "{}, error: AudioSignal names a player who didn't send it, {}", PREF_V(table.id), PREF_V(session.playerId));
        co_return;
    }
    const auto from = table.players.find(fromPlayerId);
    const auto to = table.players.find(toPlayerId);
    if (from == std::end(table.players) or to == std::end(table.players)) {
        PREF_W("{}, error: AudioSignal names a player who is not at the table", PREF_V(table.id));
        co_return;
    }
    if (not from->second.subscription or not to->second.subscription) {
        PREF_W(
            "{}, error: AudioSignal of a player without a subscription, {}, {}",
            PREF_V(table.id),
            PREF_V(fromPlayerId),
            PREF_V(toPlayerId));
        co_return;
    }
    co_await forwardToOne(table, toPlayerId, msg);
}

// A message between the tables is of the player of the connection it came from
template<typename Method>
[[nodiscard]] auto makeSessionMethod(const PlayerSession& session, const Message& msg, const auto playerIdOf)
    -> std::optional<Method>
{
    auto result = makeMethod<Method>(msg);
    if (result and std::invoke(playerIdOf, *result) != session.playerId) {
        PREF_W(
            "{}, error: {} names a player who didn't send it, {}",
            PREF_V(session.tableId),
            msg.method(),
            PREF_V(session.playerId));
        return {};
    }
    return result;
}

auto handleFriendsRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    if (not makeSessionMethod<FriendsRequest>(session, msg, &FriendsRequest::player_id)) { co_return; }
    co_await server.shared.subscribeFriends(session.playerId, session.id, ch);
    const auto friends = co_await server.shared.friends(session.playerId);
    auto result = Friends{};
    result.set_viewer_table_id(session.tableId);
    for (const auto& [id, name, isOnline, isDisconnected, partySize, partyId, avatarVersion, lastSeenAgo] :
         friends.friends) {
        auto* f = result.add_friends();
        f->set_player_id(id);
        f->set_player_name(name);
        f->set_status(
            not isOnline ? FriendStatus::OFFLINE
                         : (isDisconnected ? FriendStatus::DISCONNECTED : FriendStatus::ONLINE));
        f->set_party_size(partySize);
        f->set_party_id(partyId);
        f->set_avatar_version(avatarVersion);
        if (lastSeenAgo) { f->set_last_seen_ago_seconds(*lastSeenAgo); }
    }
    const auto addRequests = [](auto& entries, const std::vector<FriendRequestData>& requests) {
        for (const auto& [id, name, avatarVersion] : requests) {
            auto* entry = entries.Add();
            entry->set_player_id(id);
            entry->set_player_name(name);
            entry->set_avatar_version(avatarVersion);
        }
    };
    addRequests(*result.mutable_incoming(), friends.incoming);
    addRequests(*result.mutable_outgoing(), friends.outgoing);
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

// The standings of the current season, of everyone (the LADDER window)
auto handleLadderStandingsRequest(
    Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<LadderStandingsRequest>(session, msg, &LadderStandingsRequest::player_id);
    if (not request) { co_return; }
    auto others = request->player_ids() | rv::take(NumberOfPlayers - 1) | rng::to<std::vector<PlayerId>>;
    const auto result = co_await server.shared.ladderStandings(session.playerId, std::move(others));
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

[[nodiscard]] auto makeLadderVisibility(const bool hidden) -> std::string
{
    auto result = LadderVisibility{};
    result.set_hidden(hidden);
    return makeMessage(result).SerializeAsString();
}

// Whether the player is in the ladder of the others (the PROFILE window)
auto handleLadderVisibilityRequest(
    Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<LadderVisibilityRequest>(session, msg, &LadderVisibilityRequest::player_id);
    if (not request) { co_return; }
    const auto hidden = co_await server.shared.isHiddenFromLadder(session.playerId);
    if (not hidden) { co_return; }
    co_await sendToOne(ch, makeLadderVisibility(*hidden));
}

// The player leaves the ladder of the others, or comes back to it
auto handleSetLadderVisibility(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<SetLadderVisibility>(session, msg, &SetLadderVisibility::player_id);
    if (not request) { co_return; }
    const auto hidden = co_await server.shared.setHiddenFromLadder(session.playerId, request->hidden());
    PREF_I("{}, {}, hidden: {}", PREF_V(session.tableId), PREF_V(session.playerId), request->hidden());
    if (not hidden) { co_return; }
    co_await sendToOne(ch, makeLadderVisibility(*hidden));
}

// The users the player looks for, to ask them to be friends
auto handleSearchUsers(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<SearchUsers>(session, msg, &SearchUsers::player_id);
    if (not request) { co_return; }
    const auto users = co_await server.shared.searchUsers(session.playerId, request->query());
    PREF_D(
        "{}, {}, query: {}, found: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        request->query(),
        std::size(users));
    auto result = SearchUsersResult{};
    result.set_query(request->query());
    for (const auto& [id, name, relation, avatarVersion] : users) {
        auto* user = result.add_users();
        user->set_player_id(id);
        user->set_player_name(name);
        user->set_relation(relation);
        user->set_avatar_version(avatarVersion);
    }
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

auto handleFriendRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<FriendRequest>(session, msg, &FriendRequest::player_id);
    if (not request) { co_return; }
    const auto toId = PlayerId{request->to_player_id()};
    const auto error = co_await server.shared.requestFriend(session.playerId, toId);
    PREF_I(
        "{}, {}, {}, error: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        PREF_V(toId),
        FriendRequestError_Name(error));
    co_await sendToOne(ch, makeFriendRequestResponse(session.tableId, toId, error));
}

// The player accepts or declines a friend request: both get the list of their friends again, nothing else is told
auto handleFriendRequestReply(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto reply = makeSessionMethod<FriendRequestReply>(session, msg, &FriendRequestReply::player_id);
    if (not reply) { co_return; }
    const auto fromId = PlayerId{reply->from_player_id()};
    const auto isAnswered = co_await server.shared.answerFriendRequest(session.playerId, fromId, reply->accept());
    PREF_I(
        "{}, {}, {}, accept: {}, answered: {}",
        PREF_V(session.tableId),
        PREF_V(session.playerId),
        PREF_V(fromId),
        reply->accept(),
        isAnswered);
}

auto handleCancelFriendRequest(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<CancelFriendRequest>(session, msg, &CancelFriendRequest::player_id);
    if (not request) { co_return; }
    const auto toId = PlayerId{request->to_player_id()};
    const auto isCancelled = co_await server.shared.cancelFriendRequest(session.playerId, toId);
    PREF_I("{}, {}, {}, cancelled: {}", PREF_V(session.tableId), PREF_V(session.playerId), PREF_V(toId), isCancelled);
}

// The player ends a friendship: it is over for both at once
auto handleRemoveFriend(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<RemoveFriend>(session, msg, &RemoveFriend::player_id);
    if (not request) { co_return; }
    const auto friendId = PlayerId{request->friend_id()};
    const auto isRemoved = co_await server.shared.removeFriend(session.playerId, friendId, true);
    PREF_I("{}, {}, {}, removed: {}", PREF_V(session.tableId), PREF_V(session.playerId), PREF_V(friendId), isRemoved);
}

// The invitation gets to the invited player at their table, unless they play. Returns whether it has.
auto deliverPartyInvite(const TablePtr tablePtr, const Player::Id playerId, std::string invite) -> task<bool>
{
    const auto& table = *tablePtr;
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players) or table.stage != GameStage::UNKNOWN or table.isGameStarting) { co_return false; }
    co_await sendToOne(it->second.conn.ch, std::move(invite));
    co_return true;
}

// The one who invited learns that the invited player has declined
auto deliverPartyInviteReply(const TablePtr tablePtr, const Player::Id playerId, std::string reply) -> task<>
{
    const auto& table = *tablePtr;
    if (const auto it = table.players.find(playerId); it != std::end(table.players)) {
        co_await sendToOne(it->second.conn.ch, std::move(reply));
    }
}

auto handlePartyInvite(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto invite = makeSessionMethod<PartyInvite>(session, msg, &PartyInvite::from_player_id);
    if (not invite) { co_return; }
    const auto& fromId = session.playerId;
    const auto toId = Player::Id{invite->to_player_id()};
    PREF_DD(session.tableId, fromId, toId);
    const auto kind = invite->kind();
    // a player asks to be let into the party of the friend, or calls the friend to theirs
    auto generation = std::uint64_t{};
    auto table = std::expected<TablePtr, std::string>{std::unexpected{std::string{}}};
    if (kind == PartyInviteKind::JOIN_REQUEST) {
        auto request
            = co_await server.shared.requestJoin(session.tableId, fromId, session.id, toId, invite->join_request_id());
        if (request) {
            generation = request->second;
            table = std::move(request->first);
        } else {
            table = std::unexpected{std::move(request.error())};
        }
    } else {
        table
            = co_await server.shared.invite(session.tableId, fromId, session.id, toId, kind, invite->join_request_id());
    }
    auto error = std::string{};
    if (table) {
        const auto sch = (*table)->sch;
        const auto isDelivered = co_await stdx::starts_on(
            sch,
            deliverPartyInvite(
                std::move(*table),
                toId,
                makePartyInvite(session.tableId, fromId, session.playerName, toId, kind, invite->join_request_id())));
        if (isDelivered) { co_return; }
        if (kind == PartyInviteKind::JOIN_REQUEST) {
            co_await server.shared.dropFailedJoinRequest(fromId, toId, generation);
        } else {
            std::ignore = co_await server.shared.dropInvite(fromId, toId);
        }
        error = PlayerIsBusy;
    } else {
        error = std::move(table.error());
    }
    PREF_I("{}, {}, {}, error: {}", PREF_V(session.tableId), PREF_V(fromId), PREF_V(toId), error);
    if (kind == PartyInviteKind::JOIN_ACCEPTED) {
        co_await sendToOne(ch, makePartyError(session.tableId, std::move(error)));
        co_return;
    }
    co_await sendToOne(
        ch,
        makePartyInviteReply(
            session.tableId, fromId, toId, PartyInviteState::INVITE_FAILED, error, invite->join_request_id()));
}

auto handleCancelPartyInvite(Server& server, const PlayerSession& session, const Message& msg) -> task<>
{
    const auto cancel = makeSessionMethod<CancelPartyInvite>(session, msg, &CancelPartyInvite::from_player_id);
    if (not cancel) { co_return; }
    const auto toId = PlayerId{cancel->to_player_id()};
    auto table = co_await server.shared.cancelPartyInvite(
        session.tableId, session.playerId, session.id, toId, cancel->kind(), cancel->join_request_id());
    if (not table) { co_return; }
    const auto sch = table->sch;
    co_await stdx::starts_on(
        sch, deliverPartyInviteReply(std::move(table), toId, makeMessage(*cancel).SerializeAsString()));
}

auto handlePartyInviteReply(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto reply = makeSessionMethod<PartyInviteReply>(session, msg, &PartyInviteReply::to_player_id);
    if (not reply) { co_return; }
    auto fromId = Player::Id{reply->from_player_id()};
    PREF_D(
        "{}, {}, {}, state: {}",
        PREF_V(session.tableId),
        PREF_V(fromId),
        PREF_V(session.playerId),
        PartyInviteState_Name(reply->state()));
    if (reply->state() == PartyInviteState::INVITE_ACCEPTED) {
        co_await changeTable(server, ch, session, ToParty{.inviterId = std::move(fromId)});
        co_return;
    }
    auto table = reply->join_request_id() != 0
        ? co_await server.shared.declineJoinRequest(
              session.tableId, session.playerId, session.id, fromId, reply->join_request_id())
        : co_await server.shared.dropInvite(fromId, session.playerId);
    if (not table) { co_return; }
    const auto sch = table->sch;
    auto declined = makePartyInviteReply(
        session.tableId, fromId, session.playerId, PartyInviteState::INVITE_DECLINED, {}, reply->join_request_id());
    co_await stdx::starts_on(sch, deliverPartyInviteReply(std::move(table), std::move(fromId), std::move(declined)));
}

auto handleFindMatch(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<FindMatch>(session, msg, &FindMatch::player_id);
    if (not request) { co_return; }
    co_await changeTable(server, ch, session, ToMatch{.isRetry = request->retry()});
}

auto handleLeaveParty(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    if (not makeSessionMethod<LeaveParty>(session, msg, &LeaveParty::player_id)) { co_return; }
    co_await changeTable(server, ch, session, ToSolo{});
}

// The player of the session leaves the table to delete their account, as with a logout, but never during a game
auto leaveToDeleteAccount(const TablePtr tablePtr, const PlayerSession session) -> task<DeleteAccountError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, session.id);
    if (not table.isSeated(session)) { co_return DeleteAccountError::DELETE_ACCOUNT_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) {
        co_return DeleteAccountError::DELETE_ACCOUNT_IN_GAME;
    }
    co_await removePlayer(table, session.playerId, session.id);
    co_return DeleteAccountError::DELETE_ACCOUNT_OK;
}

// The player deletes their account (`GameStore::removeUser`), with the password typed again, and not during a game.
// They leave the table first, and the user is removed only when they hold no seat anymore: not when they have come back
// on another connection meanwhile. The connection is left without a session then: nothing it sends counts.
auto handleDeleteAccount(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<DeleteAccount>(session, msg, &DeleteAccount::player_id);
    if (not request) { co_return; }
    auto& shared = server.shared;
    const auto reply = [&](const DeleteAccountError error) {
        return sendToOne(ch, makeDeleteAccountResponse(session.tableId, error));
    };
    const auto hash = co_await shared.passwordHash(session.playerId);
    // Argon2, as at a login: the tables don't wait for it
    const auto isValid
        = hash and co_await runOn(server.passwordCheckerEx, server.ex, [password = request->password(), hash = *hash] {
              return verifyPassword(password, hash);
          });
    if (not isValid) {
        co_await reply(DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD);
        co_return;
    }
    auto table = co_await shared.findTable(session.tableId);
    if (not table) {
        co_await reply(DeleteAccountError::DELETE_ACCOUNT_FAILED);
        co_return;
    }
    const auto sch = table->sch;
    auto error = co_await stdx::starts_on(sch, leaveToDeleteAccount(std::move(table), session));
    if (error == DeleteAccountError::DELETE_ACCOUNT_OK and not co_await shared.removeUser(session.playerId)) {
        error = DeleteAccountError::DELETE_ACCOUNT_FAILED;
    }
    if (error == DeleteAccountError::DELETE_ACCOUNT_OK) {
        PREF_I(
            "{}, account deleted: {}, {}",
            PREF_V(session.tableId),
            PREF_V(session.playerName),
            PREF_V(session.playerId));
    }
    co_await reply(error);
    // the player has left the table, whether or not the user is gone: the connection is logged out
    if (error != DeleteAccountError::DELETE_ACCOUNT_WRONG_PASSWORD
        and error != DeleteAccountError::DELETE_ACCOUNT_IN_GAME) {
        session = PlayerSession{};
    }
}

// Whether the password is the one of the player: Argon2, as at a login, so the tables don't wait for it
auto isPasswordOf(Server& server, const PlayerIdView playerId, std::string password) -> task<bool>
{
    const auto hash = co_await server.shared.passwordHash(playerId);
    if (not hash) { co_return false; }
    co_return co_await runOn(server.passwordCheckerEx, server.ex, [password = std::move(password), hash = *hash] {
        return verifyPassword(password, hash);
    });
}

// The player of the session takes the new name at the table, which is checked to have no game on, and in the shared
// state, which checks that nobody else has it. The players at the table are told; a game that has started meanwhile
// has the new name too: it is the name of the player by then.
auto renameAtTable(const TablePtr tablePtr, const PlayerSession session, const PlayerName newName)
    -> task<ChangeNameError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, session.id, newName);
    if (not table.isSeated(session)) { co_return ChangeNameError::CHANGE_NAME_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) { co_return ChangeNameError::CHANGE_NAME_IN_GAME; }
    const auto error = co_await table.shared.renameUser(session.playerId, newName);
    // the player may have left meanwhile: the user has the new name all the same
    if (error != ChangeNameError::CHANGE_NAME_OK or not table.isSeated(session)) { co_return error; }
    auto& player = table.player(session.playerId);
    player.name = newName;
    co_await sendPlayerUpdated(table, player);
    co_return error;
}

// The player changes their name, which they log in with from now on (`GameStore::renameUser`): the player is logged
// in, no password is asked for; a name of the rules of a sign-up that nobody else has, and not during a game
auto handleChangeName(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<ChangeName>(session, msg, &ChangeName::player_id);
    if (not request) { co_return; }
    const auto reply = [&](const ChangeNameError error) {
        return sendToOne(ch, makeChangeNameResponse(session.tableId, error, session.playerName));
    };
    const auto& newName = request->new_name();
    if (not isValidPlayerName(newName)) {
        co_await reply(ChangeNameError::CHANGE_NAME_INVALID_NAME);
        co_return;
    }
    // the player is logged in: no password is asked for. The name isn't the password, as at a sign-up: the hash of the
    // password is checked against the name, on the password checker threads
    if (co_await isPasswordOf(server, session.playerId, std::string{newName})) {
        co_await reply(ChangeNameError::CHANGE_NAME_PASSWORD_IS_NAME);
        co_return;
    }
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) {
        co_await reply(ChangeNameError::CHANGE_NAME_FAILED);
        co_return;
    }
    const auto sch = table->sch;
    const auto error = co_await stdx::starts_on(sch, renameAtTable(std::move(table), session, newName));
    if (error == ChangeNameError::CHANGE_NAME_OK) {
        PREF_I(
            "{}, renamed: {} to {}, {}",
            PREF_V(session.tableId),
            session.playerName,
            newName,
            PREF_V(session.playerId));
        session.playerName = newName;
    }
    co_await reply(error);
}

// The player changes their password, typing the current one (`GameStore::changePassword`). Every token of the user is
// revoked and the connection gets a new one: the other devices and Prefbuff log in again. Allowed during a game.
auto handleChangePassword(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<ChangePassword>(session, msg, &ChangePassword::player_id);
    if (not request) { co_return; }
    const auto reply = [&](const ChangePasswordError error, std::string authToken = {}) {
        return sendToOne(ch, makeChangePasswordResponse(session.tableId, error, std::move(authToken)));
    };
    auto newPassword = std::string{request->new_password()};
    if (not isValidPassword(newPassword)) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_INVALID_PASSWORD);
        co_return;
    }
    if (isPasswordTheName(session.playerName, newPassword)) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_PASSWORD_IS_NAME);
        co_return;
    }
    auto& shared = server.shared;
    const auto hash = co_await shared.passwordHash(session.playerId);
    auto newHash = std::optional<std::string>{};
    if (hash) {
        // Argon2 twice, the check of the current password and the hash of the new one: the tables don't wait for it
        newHash = co_await runOn(
            server.passwordCheckerEx,
            server.ex,
            [password = std::string{request->password()},
             hash = *hash,
             newPassword = std::move(newPassword)] -> std::optional<std::string> {
                if (not verifyPassword(password, hash)) { return std::nullopt; }
                return hashPassword(newPassword);
            });
    }
    if (not hash or not newHash) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_WRONG_PASSWORD);
        co_return;
    }
    auto authToken = generateClientAuthToken();
    if (not co_await shared.changePassword(
            session.playerId, *hash, std::move(*newHash), toServerAuthToken(authToken))) {
        co_await reply(ChangePasswordError::CHANGE_PASSWORD_FAILED);
        co_return;
    }
    PREF_I(
        "{}, password changed: {}, {}", PREF_V(session.tableId), PREF_V(session.playerName), PREF_V(session.playerId));
    co_await reply(ChangePasswordError::CHANGE_PASSWORD_OK, std::move(authToken));
}

// The players at the table are told that the player of the session has a new picture
auto avatarAtTable(const TablePtr tablePtr, const PlayerSession session, const AvatarVersion version) -> task<>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, session.playerId, version);
    if (not table.isSeated(session)) { co_return; }
    auto& player = table.player(session.playerId);
    player.avatarVersion = version;
    co_await sendPlayerUpdated(table, player);
}

// The player has a new picture, or removes theirs (`GameStore::setAvatar`): a PNG as the client makes it, which the
// server checks without decoding it (`isValidAvatarPng`). Allowed during a game.
auto handleSetAvatar(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>
{
    const auto request = makeSessionMethod<SetAvatar>(session, msg, &SetAvatar::player_id);
    if (not request) { co_return; }
    auto image = std::string{request->image()};
    if (not std::empty(image) and not isValidAvatarPng(image)) {
        PREF_W(
            "{}, error: not a picture, {}, size: {}",
            PREF_V(session.tableId),
            PREF_V(session.playerId),
            std::size(image));
        co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_INVALID_IMAGE));
        co_return;
    }
    const auto version = co_await server.shared.setAvatar(session.playerId, std::move(image));
    if (not version) {
        co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_FAILED));
        co_return;
    }
    session.avatarVersion = *version;
    if (auto table = co_await server.shared.findTable(session.tableId)) {
        const auto sch = table->sch;
        co_await stdx::starts_on(sch, avatarAtTable(std::move(table), session, *version));
    }
    co_await sendToOne(ch, makeSetAvatarResponse(session.tableId, SetAvatarError::SET_AVATAR_OK, *version));
}

// The pictures the client doesn't have, of the players it shows: at most MaxAvatarsPerRequest of them at once
auto handleAvatarRequest(Server& server, const ChannelPtr& ch, const PlayerSession& session, const Message& msg)
    -> task<>
{
    const auto request = makeSessionMethod<AvatarRequest>(session, msg, &AvatarRequest::player_id);
    if (not request) { co_return; }
    auto playerIds = std::vector<PlayerId>{};
    for (const auto& id : request->player_ids()) {
        if (std::size(playerIds) == MaxAvatarsPerRequest) { break; }
        if (not rng::contains(playerIds, id)) { playerIds.emplace_back(id); }
    }
    PREF_DD(session.tableId, session.playerId, playerIds);
    auto result = Avatars{};
    for (auto& avatar : co_await server.shared.avatars(std::move(playerIds))) {
        *result.add_avatars() = std::move(avatar);
    }
    co_await sendToOne(ch, makeMessage(result).SerializeAsString());
}

// The connection of the session is over: its player gets the time to come back
auto waitForReconnect(Server& server, const PlayerSession& session) -> task<>
{
    if (session.id == 0) { co_return; }
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) { co_return; }
    const auto sch = table->sch;
    server.reconnects.spawn(
        stdx::starts_on(sch, disconnected(std::move(table), session) | stdx::upon_error(Detached("disconnected"))));
}

// A message of a seated player, on the strand of their table. Returns whether the player leaves the table with it.
auto handleTableMessage(const TablePtr tablePtr, const PlayerSession& session, const Message& msg) -> task<bool>
{ // clang-format off
    auto& table = *tablePtr;
    const auto& method = msg.method();
    if (not table.isSeated(session)) {
        PREF_W(
            "{}, error: {} from a player who is not at the table, {}",
            PREF_V(session.tableId),
            method,
            PREF_V(session.playerId));
        co_return false;
    }
    if (method == "Logout") { co_await handleLogout(table, session, msg); co_return false; }
    if (method == "ReadyCheck") { co_return co_await handleReadyCheck(table, msg); }
    if (method == "GamePauseRequest") { co_await handleGamePause(table, session, msg); co_return false; }
    // Nothing that moves the game forward is accepted during a pause, and none of it is kept for later: the sender is
    // told which request was refused, with the state of the pause. Checked before any handler changes the table.
    if (table.isPaused() and isGameplayMethod(method)) {
        PREF_D("{}, {}, refused while the game is paused: {}", PREF_V(table.id), PREF_V(session.playerId), PREF_V(method));
        notifyGamePauseToOne(table, table.player(session.playerId).conn.ch, session.playerId, method);
        co_return false;
    }
    // The move of the player whose clock runs: they can't lose on time while it is handled (`TurnClockState::isActing`)
    auto& clock = table.turnClock;
    const auto serial = clock.serial;
    if (isGameplayMethod(method) and clock.isRunning() and clock.playerId == session.playerId) { clock.isActing = true; }
    const auto _ = ex::scope_guard{[&] noexcept {
        // the move started no turn: the wait of this one goes on
        if (clock.serial == serial and std::exchange(clock.isActing, false) and clock.timer) { clock.timer->cancel(); }
    }};
    if (method == "Bidding") { co_await handleBidding(table, msg); co_return false; }
    if (method == "DiscardTalon") { co_await handleDiscardTalon(table, msg); co_return false; }
    if (method == "Whisting") { co_await handleWhisting(table, msg); co_return false; }
    if (method == "HowToPlay") { co_await handleHowToPlay(table, msg); co_return false; }
    if (method == "MakeOffer") { co_await handleMakeOffer(table, msg); co_return false; }
    if (method == "PlayCard") { co_await handlePlayCard(table, msg); co_return false; }
    if (method == "SpeechBubble") { co_await handleSpeechBubble(table, msg); co_return false; }
    if (method == "AudioSignal") { co_await handleAudioSignal(table, session, msg); co_return false; }
    PREF_W("{}, error: unknown {}", PREF_V(table.id), PREF_V(method));
    co_return false;
} // clang-format on

// The server stops: the wait of the table between the deals ends, on its strand
auto stopDealing(const TablePtr table) -> task<>
{
    table->isClosed = true;
    if (table->dealTimer) { table->dealTimer->cancel(); }
    if (table->turnClock.timer) { table->turnClock.timer->cancel(); }
    co_return;
}

// The server stops: the table is closed, on its strand
auto closeTable(const TablePtr table) -> task<>
{
    table->isClosed = true;
    if (table->dealTimer) { table->dealTimer->cancel(); }
    if (table->turnClock.timer) { table->turnClock.timer->cancel(); }
    table->players.clear(); // the connections and the timers go while their executor is alive
    co_return;
}

// The stop of the server ends the connection (the read), but not what ends it properly (`unstoppable`): the player
// gets the time to come back, and the writer of the connection is waited for.

auto launchSession(Server& server, Stream ws) -> task<>
{
    ++server.openConnections;
    auto counted = ex::scope_guard{[&] noexcept { --server.openConnections; }};
    ws.binary(true);
    ws.set_option(web::stream_base::timeout::suggested(beast::role_type::server));
    ws.set_option(web::stream_base::decorator([](web::response_type& res) {
        res.set(beast::http::field::server, std::string{BOOST_BEAST_VERSION_STRING} + " preferans-server");
    }));
    auto scp = ex::async_scope{};
    auto buf = beast::flat_buffer{};
    auto chn = std::shared_ptr<Channel>{};
    auto sch = co_await stdx::get_scheduler();
    auto ssn = PlayerSession{};
    co_await (
#ifdef PREF_SSL
        ws.next_layer().async_handshake(net::ssl::stream_base::server, netx::use_sender)
        | stdx::let_value([&] { return ws.async_accept(useSender(ws)); })
#else // PREF_SSL
        ws.async_accept(useSender(ws))
#endif // PREF_SSL
        | stdx::then([&] {
              static constexpr auto channelSize = 128;
              chn = std::make_shared<Channel>(ws.get_executor(), channelSize);
              scp.spawn(stdx::starts_on(sch, payloadSender(ws, *chn)));
          })
        | stdx::let_value([&] {
              return ex::repeat_effect_until(
                  ws.async_read(buf, useSender(ws))
                  | stdx::let_value([&]([[maybe_unused]] const std::uint64_t bytes) {
                        assert(bytes == buf.size());
                        auto _ = ex::scope_guard{[&] noexcept { buf.consume(buf.size()); }};
                        return dispatchMessage(server, chn, ssn, makeMessage(buf.data().data(), buf.size()));
                    })
                  | stdx::then([&] { return ssn.id == 0; })
                  | stdx::upon_stopped([] {
                        PREF_D("[launchSession] Stream canceled");
                        return true;
                    })
                  | stdx::upon_error([](const std::exception_ptr& error) {
                        PrintError("launchSession", error);
                        return true;
                    }));
          })
        | stdx::upon_stopped([] { PREF_D("[launchSession] stopped"); })
        | stdx::let_value([&] {
              if (chn) {
                  assert(chn->is_open());
                  scp.request_stop();
              }
              return unstoppable(connectionClosed(server, ssn));
          })
        | stdx::upon_error([](const std::exception_ptr& error) { PrintError("launchSession", error); }));
    co_await unstoppable(scp.on_empty());
}

} // namespace

Player::Player(
    Id aId,
    Name aName,
    const bool aSubscription,
    const AvatarVersion aAvatarVersion,
    PlayerSession::Id aSessionId,
    const ChannelPtr& ch)
    : id{std::move(aId)}
    , name{std::move(aName)}
    , subscription{aSubscription}
    , avatarVersion{aAvatarVersion}
    , sessionId{aSessionId}
    , conn{ch}
{
}

auto Table::phase() const -> TablePhase
{
    using enum TablePhase;
    if (isClosed) { return Closed; }
    if (stage != GameStage::UNKNOWN) { return Game; }
    return std::size(players) == NumberOfPlayers ? Seated : Lobby;
}

auto Table::isSeated(const PlayerSession& session) const -> bool
{
    const auto it = players.find(session.playerId);
    return it != std::end(players) and it->second.sessionId == session.id;
}

auto Table::whoseTurnId() const -> Player::IdView
{ return whoseTurnPlayerId; }

auto Table::player(const Player::IdView playerId) const -> Player&
{
    assert(players.contains(playerId) and "player exists");
    return players.find(playerId)->second;
}

auto Table::playerName(const Player::IdView playerId) const -> Player::NameView
{ return player(playerId).name; }

auto Table::areWhistersPass() const -> bool
{ return 2 == countWhistingChoice(WhistingChoice::Pass); }

auto Table::areWhistersWhist() const -> bool
{ return 2 == countWhistingChoice(WhistingChoice::Whist); }

auto Table::areWhistersPassAndWhist() const -> bool
{
    return 1 == countWhistingChoice(WhistingChoice::Pass) //
        and 1 == countWhistingChoice(WhistingChoice::Whist);
}

auto Table::isHalfWhistAfterPass() const -> bool
{
    return 1 == countWhistingChoice(WhistingChoice::Pass) //
        and 1 == countWhistingChoice(WhistingChoice::HalfWhist);
}

auto Table::isPassAfterHalfWhist() const -> bool
{ return 1 == countWhistingChoice(WhistingChoice::PassPass); }

auto Table::isWhistAfterHalfWhist() const -> bool
{ return 1 == countWhistingChoice(WhistingChoice::PassWhist); }

auto Table::countWhistingChoice(const WhistingChoice choice) const -> std::ptrdiff_t
{
    const auto values = pref::players(*this);
    return rng::count_if(
        values
            | rv::transform(&Player::whistingChoice)
            | rv::filter(rng::not_fn(&std::string::empty))
            | rv::transform(&makeWhistingChoice),
        equalTo(choice));
}

Server::Server(
    net::any_io_executor executor,
    GameStore gameStore,
    net::any_io_executor passwordCheckerExecutor,
    net::any_io_executor writerExecutor)
    : ex{std::move(executor)}
    , passwordCheckerEx{passwordCheckerExecutor ? std::move(passwordCheckerExecutor) : ex}
    , shared{ex, std::move(gameStore), writerExecutor ? std::move(writerExecutor) : ex}
{
    // the settings are the ones of the time the table is opened at
    shared.makeTable = [this](const TableId tableId) {
        return std::make_shared<Table>(
            tableId, makeStrand(ex), shared, dealPause, reconnectTimeout, pauseRules, &deals, clockRules, &turnClocks);
    };
}

auto Server::shutdown() -> task<>
{
    // The connections go first: they work with the tables and the shared state, and the server is gone after this
    sessions.request_stop();
    co_await sessions.on_empty();
    // A connection can start a reconnect wait as it ends. Cancel these before closing the tables.
    reconnects.request_stop();
    co_await reconnects.on_empty();
    const auto closing = co_await shared.stop();
    // The waits between the deals end first, the tables are closed after they have: a deal doesn't start in a closed
    // one
    for (const auto& table : closing | rv::values) { co_await stdx::starts_on(table->sch, stopDealing(table)); }
    // and a deal that is on its way, blocked sending to a connection that is gone, is asked to stop
    deals.request_stop();
    co_await deals.on_empty();
    // the waits of the turns, which `stopDealing` has woken to find their tables closed
    turnClocks.request_stop();
    co_await turnClocks.on_empty();
    for (const auto& [_, table] : closing) { co_await stdx::starts_on(table->sch, closeTable(table)); }
    std::ignore = co_await shared.recordEvent(makeEvent(event_kind::ServerStop));
    co_await shared.flush();
}

[[nodiscard]] auto beats(const Beat beat) -> bool
{
    const auto [candidate, best, leadSuit, trump] = beat;
    const auto candidateSuit = cardSuit(candidate);
    const auto bestSuit = cardSuit(best);
    if (candidateSuit == bestSuit) { return rankValue(cardRank(candidate)) > rankValue(cardRank(best)); }
    if (not std::empty(trump) and (candidateSuit == trump) and (bestSuit != trump)) { return true; }
    if (not std::empty(trump) and (candidateSuit != trump) and (bestSuit == trump)) { return false; }
    return candidateSuit == leadSuit;
}

[[nodiscard]] auto decideTrickWinner(
    const std::vector<PlayedCard>& trick, const std::string_view trump, const CardNameView talonCard) -> Player::Id
{ // clang-format off
    assert(std::size(trick) == NumberOfPlayers and "all players played cards");
    const auto& firstCard = trick.front();
    const auto& leadSuit = cardSuit(not std::empty(talonCard) ? talonCard : CardNameView{firstCard.name});
    return rng::accumulate(trick, firstCard, [&](const PlayedCard& best, const PlayedCard& candidate) {
        return beats({candidate.name, best.name, leadSuit, trump}) ? candidate : best; // NOLINT(modernize-use-designated-initializers)
    }).playerId;
} // clang-format on

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
[[nodiscard]] auto calculateDealScore(
    const ScoreSheet& scoreSheet, const Declarer& declarer, const std::vector<Whister>& whisters) -> DealScore
{
    assert(std::size(whisters) == 2);

    const auto& w1 = whisters[0];
    const auto& w2 = whisters[1];

    assert(not std::empty(declarer.id) and not std::empty(w1.id) and not std::empty(w2.id));
    assert(declarer.id != w1.id and declarer.id != w2.id and w1.id != w2.id);
    assert(0 <= w1.tricksTaken and w1.tricksTaken <= TotalTricksPerDeal);
    assert(0 <= w2.tricksTaken and w2.tricksTaken <= TotalTricksPerDeal);
    assert(0 <= declarer.tricksTaken and declarer.tricksTaken <= TotalTricksPerDeal);

    const auto contractPrice = pref::contractPrice(declarer.contractLevel);
    const auto declarerReqTricks = pref::declarerReqTricks(declarer.contractLevel);
    const auto twoWhistersReqTricks = pref::twoWhistersReqTricks(declarer.contractLevel);

    const auto whistersTakenTricks = w1.tricksTaken + w2.tricksTaken;
    assert(0 <= whistersTakenTricks and whistersTakenTricks <= TotalTricksPerDeal);

    const auto totalPool = [&](const Player::IdView playerId) {
        const auto key = std::string{playerId};
        if (not scoreSheet.contains(key)) { return 0; }
        const auto total = sum(scoreSheet.at(key).pool);
        assert(0 <= total and total <= ScoreTarget);
        return total;
    };
    auto currentPool = std::map<Player::Id, std::int32_t>{
        {declarer.id, totalPool(declarer.id)},
        {w1.id, totalPool(w1.id)},
        {w2.id, totalPool(w2.id)},
    };
    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");

    const auto deficit = [](auto req, auto got) { return std::max(0, req - got); };
    const auto addWhists = [](DealScoreEntry& entry, const Player::IdView playerId, const int amount) {
        if (amount == 0) { return; }
        entry.whists[std::string{playerId}] += amount;
    };
    const auto declarerFailedTricks = declarer.contractLevel == ContractLevel::Miser
        ? deficit(declarer.tricksTaken, declarerReqTricks)
        : deficit(declarerReqTricks, declarer.tricksTaken);

    auto result = DealScore{
        {declarer.id, {}},
        {w1.id, {}},
        {w2.id, {}},
    };

    const auto makeDeclarerScore = [&] {
        auto declarerScore = DealScoreEntry{};
        if (compareTricks(declarer.contractLevel)(declarer.tricksTaken, declarerReqTricks)) {
            const auto opponentIds = std::array{w1.id, w2.id};
            const auto distributed = distributePoolValue(currentPool, declarer.id, contractPrice, opponentIds);
            for (const auto& [playerId, pool] : distributed.pools) { result.at(playerId).pool = pool; }
            declarerScore.whists = distributed.whists;
            declarerScore.dump = distributed.dump;
        } else {
            declarerScore.dump = declarerFailedTricks * contractPrice;
        }
        return declarerScore;
    };

    const auto makeWhisterScore = [&](const Whister& w) {
        auto whisterScore = DealScoreEntry{};
        if (declarer.contractLevel == ContractLevel::Miser
            or declarer.contractLevel == ContractLevel::Ten
            or declarer.isDownThreeTricks) {
            return whisterScore;
        }
        if (w.choice == WhistingChoice::Whist) {
            const auto effectiveTricksTaken = rng::any_of(whisters, equalTo(WhistingChoice::Pass), &Whister::choice)
                ? whistersTakenTricks
                : w.tricksTaken;
            addWhists(whisterScore, declarer.id, effectiveTricksTaken * contractPrice);
            if (deficit(twoWhistersReqTricks, whistersTakenTricks) > 0) {
                const auto reqTricks = rng::all_of(whisters, equalTo(WhistingChoice::Whist), &Whister::choice)
                    ? oneWhisterReqTricks(declarer.contractLevel)
                    : twoWhistersReqTricks;
                whisterScore.dump += deficit(reqTricks, effectiveTricksTaken) * contractPrice;
            }
        } else if (w.choice == WhistingChoice::HalfWhist) {
            addWhists(
                whisterScore,
                declarer.id,
                static_cast<std::int32_t>(
                    0.5f * static_cast<float>(twoWhistersReqTricks) * static_cast<float>(contractPrice)));
        }
        addWhists(whisterScore, declarer.id, declarerFailedTricks * contractPrice);
        return whisterScore;
    };

    const auto declarerScore = makeDeclarerScore();
    result.at(declarer.id).dump = declarerScore.dump;
    result.at(declarer.id).whists = declarerScore.whists;

    const auto w1Score = makeWhisterScore(w1);
    result.at(w1.id).dump = w1Score.dump;
    result.at(w1.id).whists = w1Score.whists;

    const auto w2Score = makeWhisterScore(w2);
    result.at(w2.id).dump = w2Score.dump;
    result.at(w2.id).whists = w2Score.whists;

    assert(
        allPoolsSatisfy(currentPool | rv::values, [](const std::int32_t pool) { return pool <= ScoreTarget; })
        and "pool score must not exceed score target");
    return result;
}

namespace {

// How a connection has logged in, with what client: kept with its session in the data (`logins`)
struct LoginKind {
    std::string kind; // password, token, sign-up
    std::string client; // web, native, unknown
    std::string clientVersion;
};

[[nodiscard]] auto clientVersionOf(const ClientInfo& client) -> std::string
{
    const auto& version = client.version();
    const auto isPrintable = rng::all_of(version, [](const char c) { return c >= ' ' and c <= '~'; });
    if (std::empty(version) or std::size(version) > MaxClientVersionLength or not isPrintable) { return "unknown"; }
    return std::string{version};
}

[[nodiscard]] auto clientKindName(const ClientKind kind) -> std::string
{
    if (kind == ClientKind::CLIENT_WEB) { return "web"; }
    if (kind == ClientKind::CLIENT_NATIVE) { return "native"; }
    return "unknown";
}

// The message is a login, a token or a sign-up that has logged the connection in
[[nodiscard]] auto loginKindOf(const Message& msg) -> LoginKind
{
    const auto make = [](std::string kind, const ClientInfo& client) {
        return LoginKind{
            .kind = std::move(kind), .client = clientKindName(client.kind()), .clientVersion = clientVersionOf(client)};
    };
    const auto& method = msg.method();
    if (method == "LoginRequest") {
        if (const auto request = makeMethod<LoginRequest>(msg)) { return make("password", request->client()); }
    } else if (method == "AuthRequest") {
        if (const auto request = makeMethod<AuthRequest>(msg)) { return make("token", request->client()); }
    } else if (method == "SignUpRequest") {
        if (const auto request = makeMethod<SignUpRequest>(msg)) { return make("sign-up", request->client()); }
    }
    return {.kind = "unknown", .client = "unknown", .clientVersion = "unknown"};
}

[[nodiscard]] auto isLoginMethod(const std::string_view method) -> bool
{ return method == "LoginRequest" or method == "AuthRequest" or method == "SignUpRequest"; }

// The message logs the player of the session out (a player who names another one doesn't log out)
[[nodiscard]] auto isOwnLogout(const Message& msg, const PlayerSession& session) -> bool
{
    if (msg.method() != "Logout" or session.id == 0) { return false; }
    const auto logout = makeMethod<Logout>(msg);
    return logout and logout->player_id() == session.playerId;
}

// The session of the player in the data is over: it lasted from its login until now
auto endLogin(Server& server, const PlayerSession& session) -> task<>
{
    const auto duration
        = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - session.login.started);
    co_await server.shared.endLogin(session.login.id, session.playerId, duration.count());
}

auto routeMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& msg) -> task<>;

} // namespace

// The session of the player in the data (`PlayerSession::login`) isn't the handlers' to keep: it goes on while the
// connection holds the session it has, also at another table, and the handlers that replace the session (a table
// change) don't carry it. It ends with the session (a logout of the player, a deletion of the account, a login that
// fails or that logs the connection in anew), and a new one starts with a login, a token or a sign-up that seats the
// connection.
auto dispatchMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, std::optional<Message> msg) -> task<>
{
    if (not msg) { co_return; }
    const auto before = session;
    co_await routeMessage(server, ch, session, *msg);
    const auto isLogin = isLoginMethod(msg->method()) and session.id != 0;
    if (isLoginMethod(msg->method()) and session.id == 0) { ++server.shared.counters.refusedLogins; }
    const auto isOver = session.id != before.id or isOwnLogout(*msg, before);
    if (not isLogin and not isOver) {
        session.login = before.login;
        co_return;
    }
    if (before.login.id != 0) { co_await endLogin(server, before); }
    session.login = {};
    if (not isLogin) { co_return; }
    auto [kind, client, clientVersion] = loginKindOf(*msg);
    auto& counters = server.shared.counters;
    ++(kind == "password" ? counters.loginsPassword : kind == "token" ? counters.loginsToken : counters.signUps);
    const auto id = co_await server.shared.startLogin(
        session.playerId, std::move(kind), std::move(client), std::move(clientVersion));
    session.login = {.id = id, .started = std::chrono::steady_clock::now()};
    // what the administrators announce now, a player who comes is told too
    if (const auto announcement = co_await server.shared.activeAnnouncement()) {
        co_await sendToOne(ch, makeMessage(*announcement).SerializeAsString());
    }
}

auto connectionClosed(Server& server, PlayerSession session) -> task<>
{
    if (session.login.id != 0) { co_await endLogin(server, session); }
    co_await waitForReconnect(server, session);
}

auto kickAtTable(const TablePtr tablePtr, const Player::Id playerId, const SessionEnded notice) -> task<bool>
{
    auto& table = *tablePtr;
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return false; }
    // the channel and the session of the seat now: the player goes, the channel stays to be closed
    const auto ch = it->second.conn.ch;
    const auto sessionId = it->second.sessionId;
    PREF_I("{}, kicked: {}, reason: {}", PREF_V(table.id), PREF_V(playerId), SessionEndReason_Name(notice.reason()));
    // without waiting: the channel of a player whose connection is gone may be full
    std::ignore = trySendToOne(ch, makeMessage(notice).SerializeAsString());
    co_await removePlayer(table, playerId, sessionId);
    std::ignore = trySendClose(ch, SessionEndedReason);
    co_return true;
}

auto updateAtTable(
    const TablePtr tablePtr,
    const Player::Id playerId,
    const std::optional<PlayerName> playerName,
    const std::optional<AvatarVersion> avatarVersion) -> task<>
{
    auto& table = *tablePtr;
    const auto it = table.players.find(playerId);
    if (it == std::end(table.players)) { co_return; }
    if (playerName) { it->second.name = *playerName; }
    if (avatarVersion) { it->second.avatarVersion = *avatarVersion; }
    co_await sendPlayerUpdated(table, it->second);
}

auto renameAtTableAsAdmin(
    const TablePtr tablePtr, const Player::Id playerId, const PlayerName newName, const PlayerId actorId)
    -> task<ChangeNameError>
{
    auto& table = *tablePtr;
    PREF_DD(table.id, playerId, newName);
    if (not table.players.contains(playerId)) { co_return ChangeNameError::CHANGE_NAME_FAILED; }
    if (table.stage != GameStage::UNKNOWN or table.isGameStarting) { co_return ChangeNameError::CHANGE_NAME_IN_GAME; }
    const auto error = co_await table.shared.renameUser(playerId, newName, actorId);
    // the player may have left meanwhile: the user has the new name all the same
    if (error != ChangeNameError::CHANGE_NAME_OK) { co_return error; }
    if (const auto it = table.players.find(playerId); it != std::end(table.players)) {
        it->second.name = newName;
        co_await sendPlayerUpdated(table, it->second);
    }
    co_return error;
}

auto announceAtTable(const TablePtr tablePtr, const Announcement announcement, const std::optional<Player::Id> to)
    -> task<std::int32_t>
{
    const auto& table = *tablePtr;
    const auto payload = makeMessage(announcement).SerializeAsString();
    auto delivered = std::int32_t{};
    for (const auto& [playerId, player] : table.players) {
        if (to and playerId != *to) { continue; }
        if (trySendToOne(player.conn.ch, payload)) { ++delivered; }
    }
    co_return delivered;
}

auto refreshStandingsAtTable(const TablePtr tablePtr) -> task<>
{
    const auto& table = *tablePtr;
    if (table.isClosed) { co_return; }
    co_await sendUserGames(table);
    co_await sendLadder(table);
}

auto describeTable(const TablePtr tablePtr) -> task<TableInfo>
{
    const auto& table = *tablePtr;
    auto result = TableInfo{};
    result.set_table_id(table.id);
    result.set_kind(table.kind);
    switch (table.phase()) {
    case TablePhase::Lobby: result.set_phase(TablePhaseInfo::PHASE_LOBBY); break;
    case TablePhase::Seated: result.set_phase(TablePhaseInfo::PHASE_SEATED); break;
    case TablePhase::Game: result.set_phase(TablePhaseInfo::PHASE_GAME); break;
    case TablePhase::Closed: result.set_phase(TablePhaseInfo::PHASE_CLOSED); break;
    }
    result.set_stage(table.stage);
    result.set_is_game_starting(table.isGameStarting);
    result.set_game_id(table.gameId);
    result.set_deal_id(table.dealId);
    result.set_game_started(table.gameStarted);
    result.set_game_duration(table.gameDuration);
    result.set_created(table.created);
    result.set_kind_since(table.kindSince);
    for (const auto& [playerId, player] : table.players) {
        auto& seat = *result.add_seats();
        seat.set_player_id(playerId);
        seat.set_player_name(player.name);
        seat.set_avatar_version(player.avatarVersion);
        seat.set_subscription(player.subscription);
        seat.set_connected(player.conn.disconnectedAt == 0);
        seat.set_seated_since(player.seatedSince);
        seat.set_disconnected_at(player.conn.disconnectedAt);
        if (const auto left = reconnectLeftSec(player)) {
            seat.set_reconnect_left_sec(static_cast<std::int32_t>(*left));
        }
        seat.set_ready_check(player.readyCheckState);
        seat.set_is_turn(table.stage != GameStage::UNKNOWN and table.whoseTurnPlayerId == playerId);
        if (const auto score = table.scoreSheet.find(playerId); score != std::end(table.scoreSheet)) {
            seat.set_pool(sum(score->second.pool));
            seat.set_dump(sum(score->second.dump));
            auto whists = std::int32_t{};
            for (const auto& [_, values] : score->second.whists) { whists += sum(values); }
            seat.set_whists(whists);
        }
    }
    co_return result;
}

namespace {

auto routeMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, const Message& message) -> task<>
{ // clang-format off
    const auto* const msg = &message;
    const auto method = msg->method();
    if (method == "LoginRequest") { session = co_await handleLoginRequest(server, *msg, ch); co_return; }
    if (method == "AuthRequest") { session = co_await handleAuthRequest(server, *msg, ch); co_return; }
    if (method == "SignUpRequest") { session = co_await handleSignUpRequest(server, *msg, ch); co_return; }
    if (session.id == 0) { co_return; }
    if (method == "PingPong") { co_await handlePingPong(*msg, ch); co_return; }
    if (method == "Log") { handleLog(session, *msg); co_return; }
    // What is between the tables: the friends, the parties and the matches
    if (method == "FriendsRequest") { co_await handleFriendsRequest(server, ch, session, *msg); co_return; }
    if (method == "SearchUsers") { co_await handleSearchUsers(server, ch, session, *msg); co_return; }
    if (method == "LadderStandingsRequest") { co_await handleLadderStandingsRequest(server, ch, session, *msg); co_return; }
    if (method == "LadderVisibilityRequest") { co_await handleLadderVisibilityRequest(server, ch, session, *msg); co_return; }
    if (method == "SetLadderVisibility") { co_await handleSetLadderVisibility(server, ch, session, *msg); co_return; }
    if (method == "FriendRequest") { co_await handleFriendRequest(server, ch, session, *msg); co_return; }
    if (method == "FriendRequestReply") { co_await handleFriendRequestReply(server, session, *msg); co_return; }
    if (method == "CancelFriendRequest") { co_await handleCancelFriendRequest(server, session, *msg); co_return; }
    if (method == "RemoveFriend") { co_await handleRemoveFriend(server, session, *msg); co_return; }
    if (method == "PartyInvite") { co_await handlePartyInvite(server, ch, session, *msg); co_return; }
    if (method == "CancelPartyInvite") { co_await handleCancelPartyInvite(server, session, *msg); co_return; }
    if (method == "PartyInviteReply") { co_await handlePartyInviteReply(server, ch, session, *msg); co_return; }
    if (method == "FindMatch") { co_await handleFindMatch(server, ch, session, *msg); co_return; }
    if (method == "LeaveParty") { co_await handleLeaveParty(server, ch, session, *msg); co_return; }
    if (method == "DeleteAccount") { co_await handleDeleteAccount(server, ch, session, *msg); co_return; }
    // The profile of the player: their name, password and picture, and the pictures of the others
    if (method == "ChangeName") { co_await handleChangeName(server, ch, session, *msg); co_return; }
    if (method == "ChangePassword") { co_await handleChangePassword(server, ch, session, *msg); co_return; }
    if (method == "SetAvatar") { co_await handleSetAvatar(server, ch, session, *msg); co_return; }
    if (method == "AvatarRequest") { co_await handleAvatarRequest(server, ch, session, *msg); co_return; }
    // The message goes to the table of the connection and to no other one, on the strand of that table.
    // The table is held until the message is handled: it may be closed in the meantime.
    auto table = co_await server.shared.findTable(session.tableId);
    if (not table) {
        PREF_W(
            "{}, error: {} from a player whose table is closed, {}",
            PREF_V(session.tableId),
            method,
            PREF_V(session.playerId));
        co_return;
    }
    const auto sch = table->sch;
    const auto isLeaving = co_await stdx::starts_on(sch, handleTableMessage(std::move(table), session, *msg));
    if (isLeaving) { co_await changeTable(server, ch, session, ToSolo{}); }
} // clang-format on

} // namespace

auto createAcceptor(
    Server& server,
#ifdef PREF_SSL
    net::ssl::context ssl,
#endif // PREF_SSL
    tcp::endpoint endpoint) -> task<>
{
    PREF_D();
    static constexpr auto RetryDelay = 100ms;
    static constexpr auto WarningInterval = 1s;
    auto acceptor = Acceptor{server.ex, endpoint};
    auto failedAccepts = std::size_t{}; // since the last warning
    auto lastWarning = std::chrono::steady_clock::time_point{};
    // a failed accept doesn't stop the server: it may be out of file descriptors until some players leave
    while (not(co_await stdx::get_stop_token()).stop_requested()) {
        auto error = sys::error_code{};
        try {
            // A connection gets a strand: its stream is read and written at once, on any of the game threads
            auto socket = co_await acceptor.async_accept(makeStrand(server.ex));
#ifdef PREF_SSL
            auto ws = Stream{std::move(socket), ssl};
#else // PREF_SSL
            auto ws = Stream{std::move(socket)};
#endif // PREF_SSL
            const auto sch = StrandScheduler{ws.get_executor()};
            server.sessions.spawn(
                stdx::starts_on(sch, launchSession(server, std::move(ws)))
                | stdx::upon_error([](const std::exception_ptr& e) { PrintError("launchSession", e); }));
            continue;
        } catch (const sys::system_error& systemError) {
            error = systemError.code();
        }
        ++failedAccepts;
        if (const auto now = std::chrono::steady_clock::now(); now - lastWarning >= WarningInterval) {
            PREF_W("error: {}, failed accepts: {}", error, std::exchange(failedAccepts, 0));
            lastWarning = now;
        }
        co_await sleepFor(RetryDelay, server.ex);
    }
}

} // namespace pref
