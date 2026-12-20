// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/admin_proto.hpp"
#include "common/common.hpp"
#include "common/live_state_proto.hpp"
#include "common/logger.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
#include "lobby.hpp"
#include "shared_state.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <boost/system.hpp>
#include <exec/async_scope.hpp>
#include <exec/scope.hpp>
#include <range/v3/all.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace pref {

using Hand = std::set<CardName>;

struct PlayerSession {
    using Id = SessionId;

    Id id{}; // unique within the server, zero until the player is logged in
    std::string playerId;
    std::string playerName;
    bool subscription{}; // talks to the other players who have one (voice chat)
    AvatarVersion avatarVersion{}; // of the picture of the player, which the connection keeps up to date
    TableId tableId{};
    // The session of the player in the data (`logins`), from the login of the connection to its end: kept when the
    // connection changes the table, ended by the logout, another login, the deletion of the account or the end of the
    // connection (see `dispatchMessage`, `connectionClosed`)
    struct Login {
        std::int64_t id{}; // zero: none
        std::chrono::steady_clock::time_point started;
    };
    Login login;
};

struct Player {
    using Id = PlayerId;
    using Name = PlayerName;

    using IdView = PlayerIdView;
    using NameView = PlayerNameView;

    Player() = default;
    Player(
        Id aId,
        Name aName,
        bool aSubscription,
        AvatarVersion aAvatarVersion,
        PlayerSession::Id aSessionId,
        const ChannelPtr& ch);

    Id id;
    Name name;
    bool isBot{};
    bool joinAnnounced{}; // PlayerJoined has reached the existing seats
    std::uint64_t seatGeneration{}; // identifies this occupancy across reconnects
    std::uint64_t partyMessageAtJoin{}; // messages up to this ID predate this seat
    bool reconnectSnapshotPending{}; // the new channel must get its hand from the reconnect snapshot
    bool subscription{}; // talks to the other players at the table who have one (voice chat)
    AvatarVersion avatarVersion{}; // of the picture of the player
    PlayerSession::Id sessionId{};
    Connection conn;
    std::int64_t seatedSince{}; // the clock of the data: since when the player sits at the table
    Hand hand;
    std::vector<CardName> playedCards;
    std::string bid;
    std::string whistingChoice;
    std::string howToPlayChoice;
    int tricksTaken{};
    ReadyCheckState readyCheckState = ReadyCheckState::NOT_REQUESTED;
    // The connection was lost during the ready check of a match, and the seat is being given up in the shared state:
    // the player isn't ready for the check meanwhile (`isEveryoneReady`), so no game starts with them. It goes with the
    // player when the seat is given up, or is cleared by the connection that takes the seat over, once that has its
    // channel and its state (`reconnectPlayer`), which then starts the game the mark held back. `clear` leaves it.
    bool isLeaving{};
    // Set when restored from a live-state snapshot and cleared on the player's first reconnect (`prepareNewSession`).
    // Never serialized; holds turn clocks / deal waits and prevents pauses from extending the return window.
    bool awaitsReturn{};
    Offer offer = Offer::NO_OFFER;
    int offerTricks{};
    bool offeredThisTurn{};
    bool handRevealed{}; // a proposal of this declarer has shown their hand to the others in this deal

    auto clear() -> void
    {
        hand.clear();
        playedCards.clear();
        bid.clear();
        whistingChoice.clear();
        howToPlayChoice.clear();
        tricksTaken = 0;
        readyCheckState = ReadyCheckState::NOT_REQUESTED;
        offer = Offer::NO_OFFER;
        offerTricks = 0;
        offeredThisTurn = false;
        handRevealed = false;
    }
};

struct PlayedCard {
    Player::Id playerId;
    CardName name;
};

struct DealTrickCardEntry {
    Player::Id playerId;
    CardName card;
};

struct DealTrickEntry {
    std::vector<DealTrickCardEntry> plays;
    Player::Id winnerPlayerId;
};

enum class WhistingChoice {
    Pass,
    Whist,
    HalfWhist,
    PassWhist,
    PassPass,
};

struct Whister {
    Player::Id id;
    WhistingChoice choice = WhistingChoice::Pass;
    int tricksTaken{};
};

enum class ContractLevel {
    Six,
    Seven,
    Eight,
    Nine,
    Ten,
    Miser,
};

struct Declarer {
    Player::Id id;
    ContractLevel contractLevel = ContractLevel::Six;
    int tricksTaken{};
    bool isDownThreeTricks{};
};

struct Talon {
    std::size_t open{};
    CardName current;
    std::vector<CardName> cards;
    std::vector<CardName> discardedCards;

    auto clear() -> void
    {
        current.clear();
        cards.clear();
        discardedCards.clear();
        open = 0;
    }
};

[[nodiscard]] constexpr auto pickMinBid(int round, std::span<const std::string_view> values) noexcept
    -> std::string_view
{
    assert(not std::empty(values));
    return values[static_cast<std::size_t>(std::clamp(round, 0, static_cast<int>(std::size(values) - 1)))];
}

struct PassGame {
    static constexpr auto s_rounds = 3; // 1, 2, 3
    static constexpr auto s_progression = ProgressionArgs{.prog = Progression::Arithmetic, .first = 1, .step = 1};
    static constexpr auto s_minBids = std::array<std::string_view, 2>{PREF_SIX, PREF_SEVEN};
    int round{};
    bool now{};

    [[nodiscard]] constexpr auto minBid() const noexcept -> std::string_view
    { return pickMinBid(round, s_minBids); }

    auto update() -> void
    {
        now = true;
        if (round <= 1) {
            ++round;
        } else {
            round = s_rounds;
        }
    }

    auto resetRound() -> void
    { round = 0; }

    auto clear() -> void
    {
        now = false;
        // `round` is not reset between deals
    }
};

// The rules of the pauses of a game (as in Dota 2): any active player of the deal can pause the running game at once,
// a limited number of times per game, and resume it at once; the other active players can resume only after the
// lockout of that pause is over (the sitting-out dealer in a four-player game can neither pause nor resume). `now` is
// the clock the lockout is counted by: a seam for the tests.
struct PauseRules {
    std::uint32_t pausesPerGame = 3;
    std::chrono::milliseconds lockout = 30s;
    std::function<std::chrono::steady_clock::time_point()> now = [] { return std::chrono::steady_clock::now(); };
};

// The pause of the game of a table. The quota and the numbering belong to the game (`clearGameState`, `startGame`
// reset them), not to the deal.
struct GamePause {
    std::uint64_t id{}; // of the current pause, 0 while the game runs
    Player::Id by; // who paused, while paused
    std::chrono::steady_clock::time_point opponentsMayResumeAt; // by `PauseRules::now`, while paused
    std::uint32_t count{}; // the pauses of the game so far: they number the pauses
    std::map<Player::Id, std::uint32_t, std::less<>> used; // the pauses taken by each player in the game
    // The time the game has run, without its pauses: `played` until `runningSince`, and since then while it runs (both
    // by `PauseRules::now`)
    std::chrono::steady_clock::duration played{};
    std::chrono::steady_clock::time_point runningSince;

    [[nodiscard]] auto isPaused() const noexcept -> bool
    { return id != 0; }

    [[nodiscard]] auto playedBy(const std::chrono::steady_clock::time_point now) const noexcept
        -> std::chrono::steady_clock::duration
    { return isPaused() ? played : played + (now - runningSince); }
};

// The time control of a game: every turn has `turn` of its own, and once it is over the bonus of the player runs,
// `bonus` for the whole game, never refilled. A player whose turn and bonus are both over loses on time: the game ends
// for everyone with the deals played so far, and in a match they lose `penalty` MMR more. No time of a turn: no time
// control.
struct TurnClockRules {
    std::chrono::milliseconds turn = 60s;
    std::chrono::milliseconds bonus = 5min;
    std::int32_t penalty = AbandonmentPenalty;

    [[nodiscard]] auto isOn() const noexcept -> bool
    { return turn > std::chrono::milliseconds{}; }
};

// The clock of the turn of a game: it runs for the player who acts (see `clockPlayerId`), from the turn's start to the
// next turn or the end of the deal. Each offer reply is a separate turn, without changing the card-play turn.
// A pause holds it; the wait between the deals has none.
struct TurnClockState {
    Player::Id playerId; // whose clock runs (or is held by a pause), empty between the turns
    std::uint64_t serial{}; // of the turn: a new one for every turn and for every stop, so an old wait finds it changed
    std::chrono::milliseconds turnLeft{}; // what was left of the turn at `since`
    std::map<Player::Id, std::chrono::milliseconds, std::less<>>
        bonusLeft; // of every player, at `since` for `playerId`
    std::chrono::steady_clock::time_point since; // since when it runs, while it isn't held
    bool isHeld{}; // by a pause
    bool isHeldByReturn{}; // while restored players have not yet returned after a restart
    // A move of the player is being handled: the time still counts, but they don't lose on time while the step that
    // handles it waits, which would end the game under it. If the move starts no turn (it is refused), the wait goes
    // on from where it is.
    bool isActing{};
    std::optional<SteadyTimer> timer; // wakes the wait of the turn (`waitTurnClock`): cancelled by any change

    [[nodiscard]] auto isRunning() const noexcept -> bool
    { return not std::empty(playerId) and not isHeld and not isHeldByReturn; }

    [[nodiscard]] auto bonusOf(const Player::IdView id) const -> std::chrono::milliseconds
    {
        const auto it = bonusLeft.find(id);
        return it != std::end(bonusLeft) ? it->second : std::chrono::milliseconds{};
    }

    // The turn and the bonus left of the player whose clock runs, as of `now`
    [[nodiscard]] auto leftAt(const std::chrono::steady_clock::time_point now) const
        -> std::pair<std::chrono::milliseconds, std::chrono::milliseconds>
    {
        auto turn = turnLeft;
        auto bonus = bonusOf(playerId);
        if (not isRunning()) { return {turn, bonus}; }
        const auto elapsed
            = std::max(std::chrono::milliseconds{}, std::chrono::floor<std::chrono::milliseconds>(now - since));
        const auto fromTurn = std::min(elapsed, turn);
        turn -= fromTurn;
        bonus = std::max(std::chrono::milliseconds{}, bonus - (elapsed - fromTurn));
        return {turn, bonus};
    }

    // When the player runs out of time, while it runs
    [[nodiscard]] auto deadline() const -> std::chrono::steady_clock::time_point
    { return since + turnLeft + bonusOf(playerId); }

    // What has run since `since` is taken off the turn, then off the bonus
    auto settle(const std::chrono::steady_clock::time_point now) -> void
    {
        if (not isRunning()) { return; }
        const auto [turn, bonus] = leftAt(now);
        turnLeft = turn;
        bonusLeft[playerId] = bonus;
        since = now;
    }
};

// The state of the table is derived from who sits at it and from its game
enum class TablePhase {
    Lobby, // waits for the players
    Seated, // all the players are in: ready check, or between the games
    Game,
    Closed, // the last player left
};

// A lobby and, once all the players are in, the table with its game. It owns all the state of one game, nothing of it
// is shared with the other tables: what is, it reaches through the coroutines of `shared`.
// It runs on a strand of its own (`ex`): whatever reads or changes it is started on `sch`, so the steps of a table
// run one at a time while the tables run in parallel. They still take turns where they wait, see `SharedState`.
struct Table : std::enable_shared_from_this<Table> {
    using Players = std::map<Player::Id, Player, std::less<>>;

    Table(
        const TableId aId,
        net::any_io_executor executor,
        SharedState& sharedState,
        const std::chrono::milliseconds pauseBetweenDeals,
        const std::chrono::seconds timeToReconnect,
        PauseRules aPauseRules = {},
        ex::async_scope* const aDealScope = nullptr,
        TurnClockRules aClockRules = {},
        ex::async_scope* const aClockScope = nullptr)
        : id{aId}
        , ex{std::move(executor)}
        , sch{ex}
        , shared{sharedState}
        , dealPause{pauseBetweenDeals}
        , reconnectTimeout{timeToReconnect}
        , pauseRules{std::move(aPauseRules)}
        , dealScope{aDealScope}
        , clockRules{aClockRules}
        , clockScope{aClockScope}
    {
    }

    [[nodiscard]] auto phase() const -> TablePhase;
    [[nodiscard]] auto isSeated(const PlayerSession& session) const -> bool;
    [[nodiscard]] auto whoseTurnId() const -> Player::IdView;
    [[nodiscard]] auto player(Player::IdView playerId) const -> Player&;
    [[nodiscard]] auto playerName(Player::IdView playerId) const -> Player::NameView;
    [[nodiscard]] auto areWhistersPass() const -> bool;
    [[nodiscard]] auto areWhistersWhist() const -> bool;
    [[nodiscard]] auto areWhistersPassAndWhist() const -> bool;
    [[nodiscard]] auto isHalfWhistAfterPass() const -> bool;
    [[nodiscard]] auto isPassAfterHalfWhist() const -> bool;
    [[nodiscard]] auto isWhistAfterHalfWhist() const -> bool;
    [[nodiscard]] auto countWhistingChoice(WhistingChoice choice) const -> std::ptrdiff_t;
    [[nodiscard]] auto isPaused() const noexcept -> bool
    { return pause.isPaused(); }

    auto clear() -> void
    {
        talon.clear();
        trick.clear();
        lastTrick.clear();
        trickHistory.clear();
        pendingDealHands.clear();
        pendingDealTalon.clear();
        trump.clear();
        passGame.clear();
        isDeclarerFirstMiserTurn = false;
        isTrustCheckTieBreakPending = false;
        declarerOffersBlocked = false;
        defenderOffersBlocked = false;
        pendingOfferId = 0;
        offeredTricksMask = 0;
        counteredOffer = false;
        offerPublishing = false;
        practiceOffer.reset();
        practiceRevealedPlayer.clear();
        dealRecord = {};
        for (auto&& [_, p] : players) { p.clear(); }
    }

    TableId id{};
    net::any_io_executor ex; // the strand of the table
    StrandScheduler sch; // keeps a coroutine on it
    SharedState& shared; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::chrono::milliseconds dealPause{};
    std::chrono::seconds reconnectTimeout{};
    PauseRules pauseRules;
    // Owns the wait between the deals and the next deal, which go on without the connection of the player who played
    // the last card (`finishDeal`); the server's, awaited at its shutdown. None: they run in that connection's step.
    ex::async_scope* dealScope{};
    TurnClockRules clockRules;
    // Owns the wait of the turn (`waitTurnClock`), the server's, awaited at its shutdown. None: nobody loses on time.
    ex::async_scope* clockScope{};
    TurnClockState turnClock;
    GamePause pause;
    // Wakes `waitBetweenDeals`: cancelled by a pause, a resume and the end of the game
    std::optional<SteadyTimer> dealTimer;
    // What is left of the wait between the deals while it waits (or is held by a pause), and whether it waits
    std::atomic<std::chrono::milliseconds> dealDelayLeft{};
    std::atomic<bool> isDealDelayed{};
    bool dealDelayHeld{}; // a pause has stored what is left of the wait, which isn't armed again yet
    bool isClosed{};
    bool isFrozen{}; // shutdown freeze: refuses new steps without abandoning in-flight ones
    bool isGameStarting{}; // the game is on its way to the shared state for its ID

    [[nodiscard]] auto hasAwaitingReturn() const -> bool
    { return rng::any_of(players | rv::values, &Player::awaitsReturn); }
    std::uint64_t rosterGeneration{};
    std::uint64_t lastPartyMessageId{};
    struct PartyReceiptState {
        struct Recipient {
            std::uint64_t seatGeneration{};
            bool read{};
        };
        PlayerId author;
        std::uint64_t authorSeatGeneration{};
        std::map<PlayerId, Recipient> recipients;
        bool delivered{};
        bool read{};
    };
    std::map<std::uint64_t, PartyReceiptState> partyReceipts;
    std::optional<SteadyTimer> rosterTimer; // wakes ready requests waiting for join announcements
    std::optional<SteadyTimer> gameStartTimer; // wakes reconnects after startup has published the deal
    bool betweenDeals{}; // the previous deal was cleared, and the next has not been dealt
    std::uint64_t readyRoundId{}; // live four-human party check, or zero
    bool isGameFinishing{}; // the final deal has been submitted for recording
    // invalidates detached bot decisions when the turn changes; read by the bots' workers too, which stop a search
    // that is no longer wanted (`bot::Turn::serial`)
    std::atomic<std::uint64_t> botTurnSerial{};
    // A party, or solo players who look for a match: as the lobby lookup has it, which whoever changes it tells the
    // table
    PartyKind kind = PartyKind::PARTY;
    // A match whose game has started: it takes nobody anymore and starts no other game, and once the game is over
    // its players are told to leave it, each one to be solo again (`sendLeaveMatch`)
    bool isMatchPlayed{};
    bool isAddingBot{}; // a seat reservation is on its way back from the lobby directory
    bool legacyPractice{}; // the older StartPractice request returns the client to a solo seat
    bool decisionOddsEnabled = true;
    // The odds of the human's decision are worked out one evaluation at a time (`scheduleHumanOdds`): what is asked
    // while one runs waits as the latest wish, replacing an older one, so a player can't fill the bot workers
    bool isOddsRunning{};
    std::optional<std::uint32_t> pendingOddsDiscard; // the discard (`bot::Cards`, 0 for none) of the waiting one
    std::uint32_t oddsDiscard{}; // the discard asked for last, at the turn of `oddsDiscardSerial`
    std::uint64_t oddsDiscardSerial{};
    std::uint64_t oddsJobs{}; // how many evaluations were started: for the tests
    enum class OddsTestResult { Normal, Throw, Empty };
    OddsTestResult oddsTestResult = OddsTestResult::Normal; // for tests
    // The evaluations of one turn, whatever asks for them (the player's discards, a reconnection), start at least this
    // far apart, and after a pause three times as long as the one before took on its worker: repeating a turn keeps at
    // most a quarter of a bot worker busy. The next turn starts its own at once (`holdHumanOdds`), as the bots think on
    // each of theirs: what the turns cost follows the moves of the game. A new game (which needs no move) waits.
    std::chrono::milliseconds oddsSpacing{};
    // The evaluations of all the tables running at once (`Server::oddsRunning`), and how many may: the bots keep the
    // rest of their workers whatever the players do
    std::atomic<int>* oddsRunning{};
    std::atomic<int>* oddsRunningPeak{};
    int maxOddsRunning = 1;
    std::string oddsTurn; // the turn of the latest evaluation (`oddsTurnOf`)
    std::chrono::steady_clock::time_point oddsStartedAt; // and when it started
    std::chrono::steady_clock::time_point oddsNotBefore; // when the next evaluation of that turn may start
    std::int32_t oddsGameId{}; // the game of the latest evaluation: a new one waits as the same turn would
    std::optional<SteadyTimer> oddsTimer;

    // The game started with the odds shown (`canShowDecisionOdds` then): it isn't recorded for Prefbuff, and the odds
    // are shown in such a game only, so a recorded one never gets them (as when a subscription comes with a login)
    bool isOddsGame{};

    [[nodiscard]] auto isDecisionOddsActive() const -> bool
    { return isOddsGame and gameId != 0 and tableOrder.size() == NumberOfPlayers and canShowDecisionOdds(); }
    // The players at the table get the odds in a game of theirs
    [[nodiscard]] auto canShowDecisionOdds() const -> bool
    {
        return decisionOddsEnabled
            and kind == PartyKind::PRACTICE
            and players.size() == NumberOfPlayers
            and std::ranges::count_if(players | std::views::values, &Player::isBot) == 2
            and std::ranges::any_of(players | std::views::values, [](const Player& player) {
                    return not player.isBot and player.subscription;
                });
    }
    [[nodiscard]] auto hasUnlimitedPauses() const -> bool
    { return kind == PartyKind::PRACTICE and std::ranges::count_if(players | std::views::values, &Player::isBot) == 2; }
    // What every player has in the game against bots so far (the bots too: the deals tell the points of each deal), as
    // it is written to the disk for the humans; the shared state keeps none of it
    std::map<Player::Id, UserGame> practiceUserGames;
    // The seating of the games of one group (`setTableOrderForNewGame`): the players of the latest game (sorted) and
    // the index of the permutation of that group's next game, which advances by one per game; a different group starts
    // at the ID of its first game. Nothing else the server plays changes it.
    std::vector<Player::Id> seatingRoster;
    std::size_t seatingGames{};
    unsigned practiceBootstraps{}; // don't make bot moves while a reconnect is receiving its snapshot
    std::optional<SteadyTimer> practiceOfferBootstrapTimer; // wakes an offer resolver after the last snapshot
    std::optional<int> botSamples; // the bots think through this many deals, whatever the time: for the tests
    GameStage stage = GameStage::UNKNOWN;
    mutable Players players;
    // The friends of the players who watch the game, by their IDs (`spectators.hpp`): changed by the sends
    mutable std::map<Player::Id, WatchPtr, std::less<>> spectators;
    Player::Id whoseTurnPlayerId;
    Talon talon;
    std::vector<CardName> lastTrick;
    std::vector<PlayedCard> trick;
    std::vector<DealTrickEntry> trickHistory;
    // What the recorded deal tells beyond the cards: the answers in their order and how the play ended
    struct DealRecord {
        std::vector<std::pair<Player::Id, std::string>> bids;
        std::vector<std::pair<Player::Id, std::string>> whisting;
        DealEnd end = DealEnd::DEAL_END_UNKNOWN; // an offer or a concession; the other ends are told at the end
        Player::Id offerPlayerId;
        int offerTricks{};
    } dealRecord;
    std::vector<std::pair<Player::Id, Hand>> pendingDealHands;
    std::vector<CardName> pendingDealTalon;
    std::string trump;
    PassGame passGame;
    Player::Id forehandId;
    std::vector<Player::Id> tableOrder;
    ScoreSheet scoreSheet;
    // the entries and the rating changes of the last deal of the game: told again to a player who comes back
    ScoreSheet lastDealScoreSheet;
    std::map<Player::Id, std::int32_t> lastDealMmr;
    bool isDeclarerFirstMiserTurn{};
    bool declarerOffersBlocked{};
    bool defenderOffersBlocked{};
    std::uint64_t nextOfferId{};
    std::uint64_t pendingOfferId{};
    std::uint32_t offeredTricksMask{};
    bool counteredOffer{};
    bool offerPublishing{};
    struct PracticeOffer {
        MakeOffer request;
        std::array<int, NumberOfPlayers> tricks;
        std::vector<Player::Id> waiting; // humans who still need to accept
        std::vector<MakeOffer> accepted; // replies already sent (replayed on reconnect)
    };
    std::optional<PracticeOffer> practiceOffer; // a proposed split still waiting for a human reply
    Player::Id practiceRevealedPlayer;
    bool practiceOfferBusy{}; // evaluating a human proposal or settling an accepted offer
    bool isTrustCheckTieBreakPending{};

    std::int32_t gameId{};
    std::int32_t dealId{};
    std::int64_t gameStarted{};
    std::int32_t gameDuration{};
    std::int64_t created = nowInSec(); // the clock of the data
    std::int64_t kindSince = created; // since when the table is of its kind: a match, since it looks for players
};

// What runs the tables: the executors, the settings and the state the tables share. It makes the tables, each with
// a strand of `ex` to run on.
struct Server {
    // `executor` is the pool of the game threads. `passwordCheckerExecutor` checks the passwords and `writerExecutor`
    // writes the database, off the game threads; without them that work runs on `executor`
    Server(
        net::any_io_executor executor,
        GameStore gameStore,
        net::any_io_executor passwordCheckerExecutor = {},
        net::any_io_executor writerExecutor = {});
    Server(const Server&) = delete;
    Server(Server&&) = delete;
    auto operator=(const Server&) -> Server& = delete;
    auto operator=(Server&&) -> Server& = delete;
    ~Server() = default;

    struct RestoreResult {
        std::size_t tables{};
        std::size_t games{};
        std::size_t dropped{};
    };

    // Freezes tables, drains in-flight work, and serializes a live-state snapshot (nullopt if drain timed out).
    // A table that can't be saved is left out, counted in `snapshotSkipped` and told in the log.
    [[nodiscard]] auto freezeAndSnapshot(std::int64_t stopEventId = 0) -> task<std::optional<LiveState>>;
    // Restores tables and lobbies from a live-state snapshot before the acceptor starts.
    [[nodiscard]] auto restoreLiveState(const LiveState& state) -> task<RestoreResult>;
    // Closes the tables and writes what is left of the data. Returns whether all of it is written, the tables that
    // are to go on after the next start among it: if not, the log says what is lost, and `main` exits with an error.
    [[nodiscard]] auto shutdown() -> task<bool>;

    // the clock of the data, and the steady one for how long it has run
    std::string buildId; // bare commit (with -dirty), empty when unknown
    // A stop of the server (`freezeAndSnapshot`) has two steps. First nobody new comes (`isStopping`): no login and
    // no request of the admin API is taken, while the tables go on as they are, with what the players send and with
    // their clocks. Once those that had begun have ended, nothing is taken anymore (`isFreezing`) and the tables are
    // frozen.
    std::atomic<bool> isStopping{};
    std::atomic<bool> isFreezing{};
    std::atomic<std::size_t> inFlight{};
    // The requests of the admin API and the logins among them: the freeze lets those that have begun end before it
    // touches a table. They change the data and then a table (a ban and the kick; a token, or the user of a sign-up,
    // and the seat), and a frozen table takes no step.
    std::atomic<std::size_t> adminInFlight{};
    std::atomic<std::size_t> loginsInFlight{};
    // Those of `inFlight` that wait for the password checkers (`onPasswordCheckers`). The freeze doesn't wait for
    // them: they have changed nothing yet, and what they go on to finds the tables frozen.
    std::atomic<std::size_t> passwordsInFlight{};
    // The stop didn't wait them out (`requestWaitTimeout`): what ends from now on has had the tables frozen under it
    std::atomic<bool> isCutByFreeze{};
    // The messages of the players that the stop didn't take (the logins once it has begun, everything once the
    // tables freeze): for the log of the stop
    std::atomic<std::size_t> droppedMessages{};
    std::atomic<std::size_t> droppedLogins{};
    // How long a stop waits for the logins and the requests of the admin API that have begun to end before it
    // freezes the tables under them
    std::chrono::milliseconds requestWaitTimeout = 10s;
    // How long the freeze waits for the steps and the waits of the tables to end before it gives the snapshot up
    std::chrono::milliseconds freezeDrainTimeout = 10s;
    std::size_t snapshotSkipped{}; // the tables the last `freezeAndSnapshot` could not save
    std::int64_t started = nowInSec();
    std::chrono::steady_clock::time_point startedSteady = std::chrono::steady_clock::now();
    std::atomic<std::int32_t> openConnections{}; // of the game, logged in or not
    std::atomic<std::int32_t> adminConnections{}; // of the admin API
    net::any_io_executor ex;
    net::any_io_executor passwordCheckerEx;
    std::chrono::milliseconds dealPause = 3500ms;
    // The settings of the pauses of the games, the ones of the time the table is opened at
    PauseRules pauseRules;
    // The time control of the games, the one of the time the table is opened at
    TurnClockRules clockRules;
    // How long the seat of a player whose connection is gone waits for them: the game ends for everyone when it runs
    // out, so it covers more than a page reload (a laptop that wakes up, a router that restarts, a phone that changes
    // the network). It doesn't run while the game is paused. The others can leave the table sooner.
    std::chrono::seconds reconnectTimeout = 3min;
    // How many deals the practice bots think through for a decision; none: as many as their time allows. The tests set
    // it, to be quick and repeatable.
    std::optional<int> botSamples;
    // How often a player's practice table starts the odds of a discard they asked for (`Table::oddsSpacing`)
    std::chrono::milliseconds oddsSpacing = 2s;
    // The odds of the players' decisions run on half the bot workers at most (`botWorkers` in server.cpp)
    int maxOddsRunning = static_cast<int>(std::max(2U, std::thread::hardware_concurrency() / 2) / 2);
    std::atomic<int> oddsRunning{};
    std::atomic<int> oddsRunningPeak{}; // the most that ran at once: for the tests
    SharedState shared;
    // Reconnect waits belong to the server after their connections end.
    ex::async_scope reconnects;
    // The waits between the deals and the deals after them (`Table::dealScope`): they too outlive their connections.
    ex::async_scope deals;
    // The waits of the turns (`Table::clockScope`)
    ex::async_scope turnClocks;
    // The connections the acceptor accepted: `shutdown` waits for them before closing the tables.
    ex::async_scope sessions;
};

// The check or the hash of a password on the password checkers: Argon2 takes tens of milliseconds and 64 MiB, so the
// tables don't wait for it. The checkers get copies: the data may change meanwhile. Whoever waits here is counted
// (`Server::passwordsInFlight`), and a stop of the server doesn't wait for them: a request checks the password before
// it changes anything.
template<typename Work>
[[nodiscard]] auto onPasswordCheckers(Server& server, Work work) -> task<std::invoke_result_t<Work&>>
{
    server.passwordsInFlight.fetch_add(1, std::memory_order_seq_cst);
    auto guard
        = ex::scope_guard{[&server]() noexcept { server.passwordsInFlight.fetch_sub(1, std::memory_order_seq_cst); }};
    co_return co_await runOn(server.passwordCheckerEx, server.ex, std::move(work));
}

inline constexpr auto ToPlayerId = &Table::Players::value_type::first;
inline constexpr auto ToPlayer = &Table::Players::value_type::second;
inline constexpr auto TotalTricksPerDeal = 10;
// The version of the server, written into every recorded deal: `main` sets it at the start (the tests leave it empty)
inline auto dealServerVersion = std::string{};
using SeatingPermutation = std::array<std::size_t, NumberOfPlayers>;
inline constexpr auto ThreePlayerTablePermutations = std::array<SeatingPermutation, 6>{{
    {{0, 1, 2}},
    {{1, 0, 2}},
    {{2, 0, 1}},
    {{0, 2, 1}},
    {{1, 2, 0}},
    {{2, 1, 0}},
}};

[[nodiscard]] constexpr auto threePlayerTablePermutation(const std::size_t gameIndex) noexcept -> SeatingPermutation
{ return ThreePlayerTablePermutations[gameIndex % std::size(ThreePlayerTablePermutations)]; }

using FourPlayerSeatingPermutation = std::array<std::size_t, MaxPlayers>;
// The first index is the forehand: it is 0, 1, 2, 3 in turn, so every game of a group has a new forehand, and the
// rest of the seating changes every 4 games (the 6 orders of the other three players).
inline constexpr auto FourPlayerTablePermutations = std::array<FourPlayerSeatingPermutation, 24>{{
    {{0, 1, 2, 3}}, {{1, 0, 2, 3}}, {{2, 0, 1, 3}}, {{3, 0, 1, 2}}, {{0, 1, 3, 2}}, {{1, 0, 3, 2}},
    {{2, 0, 3, 1}}, {{3, 0, 2, 1}}, {{0, 2, 1, 3}}, {{1, 2, 0, 3}}, {{2, 1, 0, 3}}, {{3, 1, 0, 2}},
    {{0, 2, 3, 1}}, {{1, 2, 3, 0}}, {{2, 1, 3, 0}}, {{3, 1, 2, 0}}, {{0, 3, 1, 2}}, {{1, 3, 0, 2}},
    {{2, 3, 0, 1}}, {{3, 2, 0, 1}}, {{0, 3, 2, 1}}, {{1, 3, 2, 0}}, {{2, 3, 1, 0}}, {{3, 2, 1, 0}},
}};

[[nodiscard]] constexpr auto fourPlayerTablePermutation(const std::size_t gameIndex) noexcept
    -> FourPlayerSeatingPermutation
{ return FourPlayerTablePermutations[gameIndex % std::size(FourPlayerTablePermutations)]; }

struct Beat {
    std::string_view candidate;
    std::string_view best;
    std::string_view leadSuit;
    std::string_view trump;
};

[[nodiscard]] auto beats(Beat beat) -> bool;

// `talonCard` is the open card of the talon, it leads the trick in a pass game.
// When `dealerId` is provided alongside `talonCard`, the talon card plays for the dealer and can win the trick.
[[nodiscard]] auto decideTrickWinner(
    const std::vector<PlayedCard>& trick,
    std::string_view trump,
    CardNameView talonCard = {},
    const std::optional<Player::Id>& dealerId = std::nullopt) -> Player::Id;
// `scoreSheet` is the score of the game before the deal. `whisters` must be in clockwise whisting order after
// `declarer`
// (`whisters[0]` first, `whisters[1]` second).
[[nodiscard]] auto calculateDealScore(
    const ScoreSheet& scoreSheet,
    const Declarer& declarer,
    const std::vector<Whister>& whisters,
    const std::optional<Player::Id>& dealerId = std::nullopt) -> DealScore;

// Waits `Table::dealPause` before the next deal of the game `gameId`, as long as the game isn't paused: a pause holds
// what is left of the wait and a resume gives it back. Returns whether the game is still on. On the strand of the
// table; declared for the tests.
auto waitBetweenDeals(Table& table, std::int32_t gameId) -> task<bool>;

// The game of the table is over: its state is cleared, and what was asked for of it (a bot's turn) is stale. On the
// strand of the table; declared for the tests.
auto clearGameState(Table& table) -> void;

// The bot whose turn it is at a practice table is asked to decide; its turn runs later, on the strand of the table, and
// drops out if the table has changed by then. On the strand of the table; declared for the tests.
auto scheduleBotTurn(Table& table) -> void;

// Handles a message of the connection `ch` that `session` belongs to. It runs where it is called, on the strand of
// the connection, and goes to the shared state and to the table of the connection by itself.
auto dispatchMessage(Server& server, const ChannelPtr& ch, PlayerSession& session, std::optional<Message> msg)
    -> task<>;

// The connection of the session is over: its session in the data ends, and its player gets the time to come back
auto connectionClosed(Server& server, PlayerSession session) -> task<>;

// What the table is now, for the administrators: on the strand of the table, the table is held
auto describeTable(TablePtr tablePtr) -> task<TableInfo>;

// An administrator takes the player from the table, as a logout does (the game ends for the others), and closes their
// connection, which is told why first (`SessionEnded`) and doesn't come back by itself: on the strand of the table.
// Returns whether the player was at it.
auto kickAtTable(TablePtr tablePtr, Player::Id playerId, SessionEnded notice) -> task<bool>;

// The player at the table has a new name or a new picture: everyone at the table is told, the player too
auto updateAtTable(
    TablePtr tablePtr,
    Player::Id playerId,
    std::optional<PlayerName> playerName,
    std::optional<AvatarVersion> avatarVersion) -> task<>;

// An administrator renames the player at their table, as `ChangeName` does (not during a game): the store records the
// administrator as the actor
auto renameAtTableAsAdmin(TablePtr tablePtr, Player::Id playerId, PlayerName newName, PlayerId actorId)
    -> task<ChangeNameError>;

// An announcement (to everyone at the table) or a message (to the player `to`), sent without waiting: returns to how
// many it went
auto announceAtTable(TablePtr tablePtr, Announcement announcement, std::optional<Player::Id> to) -> task<std::int32_t>;

// The players of the table get their games of the season and the ladder again: they have changed (a game voided, a
// season started)
auto refreshStandingsAtTable(TablePtr tablePtr) -> task<>;

// The longest version of a client kept with a session; a longer one, or one that isn't printable ASCII, is "unknown"
inline constexpr auto MaxClientVersionLength = 64uz;

// The connections of the players are accepted on a socket that listens already: the caller has bound it, and so knows
// that the server can listen before it does anything else (`main` takes the saved tables out of the data after that)
auto acceptConnections(
    Server& server,
#ifdef PREF_SSL
    net::ssl::context ssl,
#endif // PREF_SSL
    Acceptor acceptor) -> task<>;

}; // namespace pref
