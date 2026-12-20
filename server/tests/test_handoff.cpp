// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Oleksandr Kozlov

#include "harness.hpp"
#include "live_state.hpp"

#include <catch2/catch_test_macros.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace pref {
namespace {

using namespace std::chrono_literals;

template<typename Sender>
auto runValue(TestServer& test, Sender&& sender)
{ return std::get<0>(*stdx::sync_wait(stdx::starts_on(test.pool.get_scheduler(), std::forward<Sender>(sender)))); }

auto addUsersAndBefriend(GameData& data, const std::initializer_list<std::string_view> names) -> void
{
    for (const auto name : names) { addUser(data, name); }
    befriend(data, names);
}

auto copyStoreInto(TestServer& dst, const TestServer& src) -> void
{
    dst.server.shared.store.data = src.server.shared.store.data;
    dst.server.shared.store.gameId = src.server.shared.store.gameId;
    dst.server.shared.store.eventId = src.server.shared.store.eventId;
    dst.server.shared.store.loginId = src.server.shared.store.loginId;
    // Rebuild current season index from copied data
    dst.server.shared.store.prepareSeasons();
}

auto reconnectClient(
    TestServer& test,
    const std::string_view name,
    const std::string_view build = {},
    const bool supportsSpectators = false) -> Client&
{
    auto& client = test.connect(name);
    client.authToken = bytes2hex(generateToken());
    test.run(test.server.shared.addAuthToken(client.id, hashToken(hex2bytes(client.authToken))));
    auto req = makeAuthRequest(client);
    if (not std::empty(build)) {
        req.mutable_client()->set_kind(ClientKind::CLIENT_WEB);
        req.mutable_client()->set_build(build);
    }
    if (supportsSpectators) { req.mutable_client()->set_supports_spectators(true); }
    test.send(client, req);
    return client;
}

// The data of the server goes into a database, as the real one's does: only such a server saves its tables when it
// stops. With the users added and nobody connected yet. Returns the directory of the database, for the test to remove.
[[nodiscard]] auto giveDatabase(TestServer& test, const std::string_view name) -> std::filesystem::path
{
    const auto dir = std::filesystem::temp_directory_path() / fmt::format("pref-test-{}-{}", name, ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto& store = test.server.shared.store;
    store.path = dir / "game.db";
    REQUIRE(storeGameData(store.path, store.data));
    store.load();
    return dir;
}

// `withUsers` runs once the users are in the data, before any of them connects
auto startThreePlayerGame(
    TestServer& test, const PartyKind kind = PartyKind::PARTY, const std::function<void()>& withUsers = {})
    -> std::tuple<TablePtr, std::vector<Client*>>
{
    addUsersAndBefriend(test.server.shared.store.data, {"anna", "boris", "clara"});
    if (withUsers) { withUsers(); }
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    if (kind == PartyKind::MATCH) {
        test.send(anna, makeFrom<FindMatch>(anna.id));
        test.send(boris, makeFrom<FindMatch>(boris.id));
        test.send(clara, makeFrom<FindMatch>(clara.id));
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::ACCEPTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.send(clara, makeReadyCheck(clara.id, ReadyCheckState::ACCEPTED));
    } else {
        test.join(anna, boris);
        test.join(anna, clara);
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        test.send(clara, makeReadyCheck(clara.id, ReadyCheckState::ACCEPTED));
    }
    test.run(test.server.deals.on_empty());
    const auto table = test.tableOf("anna");
    REQUIRE(table);
    REQUIRE(table->phase() == TablePhase::Game);
    return {table, {&anna, &boris, &clara}};
}

// A game as a test plays it, on the server that has it now: a handoff gives it to another one
struct Game {
    std::vector<std::string> names; // of its players
    std::unique_ptr<TestServer> test;
    TablePtr table;
    std::int32_t riggedDealId{}; // the deal whose cards `rigDeal` has dealt
    int handoffs{};
};

// A new server takes the tables of the snapshot over, with the data of `src`, and every player comes back to it: each
// one gets the cards they hold
[[nodiscard]] auto takeOver(const LiveState& snap, const TestServer& src, const std::vector<std::string>& names) -> Game
{
    auto game = Game{
        .names = names,
        .test = std::make_unique<TestServer>(),
        .table = {},
        .riggedDealId = 0,
        .handoffs = 0,
    };
    auto& dst = *game.test;
    copyStoreInto(dst, src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(snap));
    REQUIRE(restored.dropped == 0);
    REQUIRE(restored.tables == static_cast<std::size_t>(snap.tables_size()));
    for (const auto& name : names) { reconnectClient(dst, name); }
    game.table = dst.tableOf(names.front());
    REQUIRE(game.table);
    REQUIRE(std::size(game.table->players) == std::size(names));
    REQUIRE_FALSE(game.table->hasAwaitingReturn());
    if (game.table->stage != GameStage::UNKNOWN and not game.table->betweenDeals) {
        for (const auto& name : names) {
            const auto& client = dst.clientOf(idOf(name));
            const auto dealt = received<DealCards>(client);
            const auto mine = rng::find(dealt, client.id, &DealCards::player_id);
            REQUIRE(mine != rng::end(dealt));
            CHECK(Hand{mine->cards().begin(), mine->cards().end()} == game.table->player(client.id).hand);
        }
    }
    return game;
}

// The server of the game stops with its tables saved, and a new one takes them over: what a deploy does
auto handOff(Game& game) -> void
{
    const auto snap = runValue(*game.test, game.test->server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    auto next = takeOver(*snap, *game.test, game.names);
    game.table = std::move(next.table);
    game.test = std::move(next.test);
    ++game.handoffs;
}

// The cards of the deal that has just been dealt are dealt anew, the same for the same seats: the game that is handed
// off plays the cards of the one that isn't. The player to move holds all the spades, so that their contract is made
// whatever the others play (the server doesn't check the rules of the trick). On the strand of the table.
auto rigDeal(TestServer& test, const TablePtr& table) -> void
{
    test.run(
        stdx::starts_on(
            table->sch,
            stdx::just() | stdx::then([&] {
                REQUIRE(table->stage == GameStage::BIDDING);
                REQUIRE(table->forehandId == table->whoseTurnPlayerId);
                auto spades = std::vector<CardName>{};
                auto others = std::vector<CardName>{};
                for (const std::string_view suit : {PREF_SPADES, PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS}) {
                    for (const std::string_view rank :
                         {PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE}) {
                        (suit == PREF_SPADES ? spades : others).push_back(fmt::format("{}" PREF_OF_ "{}", rank, suit));
                    }
                }
                auto next = std::begin(others);
                const auto take = [&](const std::ptrdiff_t count) {
                    auto cards = std::vector(next, std::next(next, count));
                    next = std::next(next, count);
                    return cards;
                };
                const auto& order = table->tableOrder;
                const auto forehand = static_cast<std::size_t>(rng::find(order, table->forehandId) - std::begin(order));
                for (auto& [_, player] : table->players) { player.hand.clear(); }
                table->pendingDealHands.clear();
                for (auto i = 0uz; i < NumberOfPlayers; ++i) {
                    const auto& id = order[(forehand + i) % std::size(order)];
                    auto& hand = table->player(id).hand;
                    if (i == 0) { hand.insert(std::begin(spades), std::end(spades)); }
                    const auto mine = take(i == 0 ? 2 : 10);
                    hand.insert(std::begin(mine), std::end(mine));
                    table->pendingDealHands.emplace_back(id, hand);
                }
                table->talon.cards = take(2);
                table->pendingDealTalon = table->talon.cards;
                REQUIRE(next == std::end(others));
            })));
}

// The deals of the scripted game: what the player to move does follows from the kind of the deal and its stage
enum class DealKind {
    SixSpades, // "Stalingrad": both defenders whist, played at once
    AllPass, // nobody bids: the cards of the talon lead the first two tricks
    SevenSpades, // one defender whists and plays openly, for the other one too
    EightSpades, // both defenders pass: the deal is over without a card played
    // Seven spades played openly, with proposals about the tricks that are left before the first card:
    Settled, // the declarer proposes, each side proposes another count, and the defender accepts the last one
    // each side proposes at its first turn, and the other one refuses that and any other in this deal, which is played
    Refused,
};

[[nodiscard]] auto isSevenSpades(const DealKind kind) -> bool
{ return kind == DealKind::SevenSpades or kind == DealKind::Settled or kind == DealKind::Refused; }

// The next move of a deal with proposals, when it is one of them rather than a card. The declarer proposes at their
// first turn, and the defender who whists answers: the server takes a proposal from whoever may make it, whoever's
// turn it is to play.
auto makeProposal(TestServer& test, Table& table, const DealKind kind) -> bool
{
    if (kind != DealKind::Settled and kind != DealKind::Refused) { return false; }
    auto seated = table.players | rv::values;
    const auto declarer = rng::find_if(
        seated, [](const Player& player) { return not std::empty(player.bid) and player.bid != PREF_PASS; });
    const auto whister = rng::find_if(
        seated, [](const Player& player) { return player.bid == PREF_PASS and player.whistingChoice == PREF_WHIST; });
    REQUIRE(declarer != rng::end(seated));
    REQUIRE(whister != rng::end(seated));
    const auto send = [&](const Player& from, const Offer offer, const int tricks, const bool forDeal = false) {
        auto proposal = makeFrom<MakeOffer>(from.id);
        proposal.set_offer(offer);
        proposal.set_tricks(tricks);
        proposal.set_decline_for_deal(forDeal);
        if (offer != Offer::OFFER_REQUESTED) { proposal.set_proposal_id(table.pendingOfferId); }
        test.send(test.clientOf(from.id), proposal);
    };
    const auto requester = rng::find(seated, Offer::OFFER_REQUESTED, &Player::offer);
    if (requester == rng::end(seated)) {
        const auto isFirstTrick = rng::all_of(seated, [](const Player& player) { return player.tricksTaken == 0; });
        const auto isDeclarersTurn = table.whoseTurnId() == declarer->id;
        if (isFirstTrick and isDeclarersTurn and not declarer->offeredThisTurn and not table.declarerOffersBlocked) {
            send(*declarer, Offer::OFFER_REQUESTED, TotalTricksPerDeal);
            return true;
        }
        // the defender who whists plays the cards of the other one too
        if (kind == DealKind::Refused
            and isFirstTrick
            and not isDeclarersTurn
            and not whister->offeredThisTurn
            and not table.defenderOffersBlocked) {
            send(*whister, Offer::OFFER_REQUESTED, TotalTricksPerDeal - 3);
            return true;
        }
        return false;
    }
    if (kind == DealKind::Refused) {
        send(requester->id == whister->id ? *declarer : *whister, Offer::OFFER_DECLINED, 0, true);
    } else if (requester->id == whister->id) {
        send(*declarer, Offer::OFFER_COUNTERED, TotalTricksPerDeal - 2);
    } else if (table.counteredOffer) {
        send(*whister, Offer::OFFER_ACCEPTED, 0);
    } else {
        send(*whister, Offer::OFFER_COUNTERED, TotalTricksPerDeal - 1);
    }
    return true;
}

auto makeMove(TestServer& test, Table& table, const DealKind kind) -> void
{
    using enum GameStage;
    const auto id = PlayerId{table.whoseTurnId()};
    auto& client = test.clientOf(id);
    const auto contract = isSevenSpades(kind) ? PREF_SEVEN PREF_SPADE
        : kind == DealKind::EightSpades       ? PREF_EIGHT PREF_SPADE
                                              : PREF_SIX PREF_SPADE;
    switch (table.stage) {
    case BIDDING: {
        const auto isBid = rng::any_of(table.players | rv::values, [](const Player& player) {
            return not std::empty(player.bid) and player.bid != PREF_PASS;
        });
        test.send(client, makeBidding(id, kind == DealKind::AllPass or isBid ? PREF_PASS : contract));
        break;
    }
    case TALON_PICKING: {
        auto discard = makeFrom<DiscardTalon>(id);
        discard.set_bid(contract);
        for (const auto& card : table.player(id).hand) {
            if (discard.cards_size() == 2) { break; }
            if (not card.ends_with("_of_" PREF_SPADES)) { discard.add_cards(card); }
        }
        REQUIRE(discard.cards_size() == 2);
        test.send(client, discard);
        break;
    }
    case WHISTING: {
        const auto isFirst = rng::all_of(table.players | rv::values, &std::string::empty, &Player::whistingChoice);
        auto whisting = makeFrom<Whisting>(id);
        whisting.set_choice(isSevenSpades(kind) and isFirst ? PREF_WHIST : PREF_PASS);
        test.send(client, whisting);
        break;
    }
    case HOW_TO_PLAY: {
        auto howToPlay = makeFrom<HowToPlay>(id);
        howToPlay.set_choice(PREF_OPENLY);
        test.send(client, howToPlay);
        break;
    }
    case PLAYING:
        if (not makeProposal(test, table, kind)) { test.playCard(table); }
        break;
    case UNKNOWN:
    case WITHOUT_TALON:
    case GameStage_INT_MIN_SENTINEL_DO_NOT_USE_:
    case GameStage_INT_MAX_SENTINEL_DO_NOT_USE_:
        FAIL("the script has no move for the stage " << GameStage_Name(table.stage));
    }
}

// The same bytes for the same message: its maps go in the order of their keys
[[nodiscard]] auto bytesOf(const google::protobuf::MessageLite& message) -> std::string
{
    auto out = std::string{};
    {
        auto stream = google::protobuf::io::StringOutputStream{&out};
        auto coded = google::protobuf::io::CodedOutputStream{&stream};
        coded.SetSerializationDeterministic(true);
        REQUIRE(message.SerializeToCodedStream(&coded));
    }
    return out;
}

// What the table has of its game, without what the clock of the wall gives it: the time played and the duration
[[nodiscard]] auto gameOf(const Table& table) -> std::string
{
    auto live = saveTable(table, 0, std::chrono::steady_clock::now());
    REQUIRE(live.has_value());
    live->mutable_pause()->clear_played_ms();
    live->clear_game_duration();
    return bytesOf(*live);
}

// A game with bots whose server was stopped at the turn of a bot
struct StoppedAtBot {
    std::unique_ptr<TestServer> src; // the server that was stopped
    LiveState snap;
    PlayerId botId; // whose turn it is
    GameStage stage{};
    std::int32_t gameId{};
    std::int32_t dealId{};

    // Whether the game is where the server left it: the bot hasn't made its move. (After it the turn is another
    // player's, or the stage, the deal or a proposal of the bot is another one.)
    [[nodiscard]] auto isAt(const Table& table) const -> bool
    {
        return table.gameId == gameId
            and table.dealId == dealId
            and table.stage == stage
            and table.whoseTurnPlayerId == botId
            and not table.practiceOffer;
    }
};

// `start` starts a game with bots for the player `host`. The humans pass until a bot is next, and the server stops
// together with the last of those passes, before the bot has answered it. In the first round of the bidding the turn
// goes on in the order of the table, and after the last pass of the round it is the bot's too: the declarer's, or the
// forehand's of a deal that nobody has bid in.
[[nodiscard]] auto stopAtBotTurn(const std::string_view host, const std::function<void(TestServer&)>& start)
    -> StoppedAtBot
{
    // The bot thinks on another thread, and for as long as this many deals take, so the server freezes its tables
    // first. A decision that takes no thinking may still be the quicker one: then another game is tried.
    static constexpr auto Attempts = 20;
    static constexpr auto DealsToThinkThrough = 1'000'000;
    for (auto attempt = 0; attempt < Attempts; ++attempt) {
        auto src = std::make_unique<TestServer>();
        auto& test = *src;
        // the stop waits for the thinking to end, which a slow machine (a sanitizer) takes long for
        test.server.freezeDrainTimeout = 2min;
        start(test);
        const auto settle = [&] { test.run(test.server.deals.on_empty()); };
        settle();
        const auto table = test.tableOf(host);
        REQUIRE(table);
        REQUIRE(table->kind == PartyKind::PRACTICE);
        REQUIRE(table->stage == GameStage::BIDDING);
        const auto isBot = [&](const Player::IdView id) { return table->player(PlayerId{id}).isBot; };
        const auto nextId = [&] {
            const auto& order = table->tableOrder;
            const auto mine = rng::find(order, table->whoseTurnId());
            REQUIRE(mine != rng::end(order));
            return std::next(mine) == rng::end(order) ? order.front() : *std::next(mine);
        };
        while (not isBot(nextId())) {
            const auto id = PlayerId{table->whoseTurnId()};
            REQUIRE_FALSE(isBot(id));
            test.send(test.clientOf(id), makeBidding(id, PREF_PASS));
            settle();
            REQUIRE(table->stage == GameStage::BIDDING);
        }
        const auto humanId = PlayerId{table->whoseTurnId()};
        REQUIRE_FALSE(isBot(humanId));
        test.run(
            stdx::starts_on(table->sch, stdx::just() | stdx::then([&] { table->botSamples = DealsToThinkThrough; })));
        auto snap = std::optional<LiveState>{};
        const auto passAndStop = [&]() -> task<> {
            co_await test.dispatch(test.clientOf(humanId), makeBidding(humanId, PREF_PASS));
            snap = co_await test.server.freezeAndSnapshot();
        };
        test.run(passAndStop());
        REQUIRE(snap);
        REQUIRE(snap->tables_size() == 1);
        const auto& saved = snap->tables(0);
        const auto turn = rng::find(saved.players(), saved.whose_turn_player_id(), &LivePlayer::id);
        REQUIRE(turn != rng::end(saved.players()));
        if (not turn->is_bot() or saved.has_practice_offer()) { continue; }
        return StoppedAtBot{
            .src = std::move(src),
            .snap = *snap,
            .botId = PlayerId{saved.whose_turn_player_id()},
            .stage = saved.stage(),
            .gameId = saved.game_id(),
            .dealId = saved.deal_id(),
        };
    }
    FAIL("no server was stopped at the turn of a bot");
    return {};
}

struct Script {
    std::function<DealKind(std::int32_t dealId)> kindOf;
    // whether the server is replaced before the move of the deal, counted from zero
    std::function<bool(std::int32_t dealId, int move)> handsOffBefore;
    std::int32_t deals{}; // how many deals are played; none: the whole game
    // looks at the game that is handed off before the move, on the server that has just taken it over, if any did
    std::function<void(const Game& game, std::int32_t dealId, int move)> beforeMove = {};
};

struct Played {
    Game reference; // on one server all along
    Game handedOff;
    std::int32_t gameId{};
    std::int32_t deals{};
    int moves{};
};

// Friends start a game (or three players find a match, `kind`) and play it by the script twice, from the same first
// deal: on one server all along, and on servers that take it over from each other. After every move both tables have
// the same game.
[[nodiscard]] auto playHandedOff(const bool four, const Script& script, const PartyKind kind = PartyKind::PARTY)
    -> Played
{
    static constexpr auto MaxDeals = 80; // a game of the script takes about 20: more is a surprise
    const auto names = four ? std::vector<std::string>{"anna", "boris", "clara", "dmitri"}
                            : std::vector<std::string>{"anna", "boris", "clara"};
    auto first = TestServer{};
    for (const auto& name : names) { addUser(first.server.shared.store.data, name); }
    for (const auto& lhs : names) {
        for (const auto& rhs : names) {
            if (lhs < rhs) { REQUIRE(addFriends(first.server.shared.store.data, idOf(lhs), idOf(rhs))); }
        }
    }
    auto clients = std::vector<Client*>{};
    for (const auto& name : names) { clients.push_back(&first.auth(name)); }
    if (kind == PartyKind::MATCH) {
        REQUIRE_FALSE(four);
        for (auto* client : clients) { first.findMatch(*client); }
        for (auto* client : clients) { first.send(*client, makeReadyCheck(client->id, ReadyCheckState::ACCEPTED)); }
        first.run(first.server.deals.on_empty());
    } else {
        for (auto* client : clients | rv::drop(1)) { first.join(*clients.front(), *client); }
        first.readyCheck(clients);
    }
    const auto started = first.tableOf(names.front());
    REQUIRE(started);
    REQUIRE(started->kind == kind);
    REQUIRE(started->stage == GameStage::BIDDING);
    REQUIRE(std::size(started->tableOrder) == std::size(names));
    const auto snap = runValue(first, first.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());

    auto played = Played{
        .reference = takeOver(*snap, first, names),
        .handedOff = takeOver(*snap, first, names),
        .gameId = started->gameId,
        .deals = 0,
        .moves = 0,
    };
    auto& reference = played.reference;
    auto& handedOff = played.handedOff;
    // a deal gets its cards as soon as it is dealt: a server that takes it over has them
    const auto rigNewDeal = [](Game& game) {
        if (game.table->stage == GameStage::BIDDING and game.table->dealId != game.riggedDealId) {
            rigDeal(*game.test, game.table);
            game.riggedDealId = game.table->dealId;
        }
    };
    const auto play = [&](Game& game) {
        makeMove(*game.test, *game.table, script.kindOf(game.table->dealId));
        rigNewDeal(game);
    };
    rigNewDeal(reference);
    rigNewDeal(handedOff);
    REQUIRE(gameOf(*handedOff.table) == gameOf(*reference.table));
    auto dealId = std::int32_t{};
    auto move = 0;
    for (;;) {
        const auto& table = *reference.table;
        if (table.stage == GameStage::UNKNOWN) { break; } // the game is over
        if (table.dealId != dealId) {
            if (script.deals != 0 and table.dealId > script.deals) { break; }
            REQUIRE(table.dealId <= MaxDeals);
            dealId = table.dealId;
            move = 0;
        }
        INFO(
            "four players: "
            << four
            << ", deal: "
            << dealId
            << ", move: "
            << move
            << ", stage: "
            << GameStage_Name(table.stage)
            << ", handoffs: "
            << handedOff.handoffs);
        if (script.handsOffBefore(dealId, move)) { handOff(handedOff); }
        if (script.beforeMove) { script.beforeMove(handedOff, dealId, move); }
        play(reference);
        play(handedOff);
        REQUIRE(gameOf(*handedOff.table) == gameOf(*reference.table));
        ++move;
        ++played.moves;
    }
    played.deals = dealId;
    return played;
}

} // namespace

// A server that has frozen its tables takes nothing anymore: what it saves is what the tables had when it froze them.
// The mutators of the shared state refuse, the steps at a table that no player's message starts (the wait between the
// deals, those of the administrators) do nothing, and a message of a player, whatever it asks for, changes neither
// the table nor the data. (A step that was on its way when the tables froze is another matter: the stop waits for it,
// see "freeze unblocks a step stalled on a full client channel".)
TEST_CASE("frozen table refuses entry points and shared state mutators", "[handoff]")
{
    auto test = TestServer{};
    auto [table, clients] = startThreePlayerGame(test);
    auto& anna = *clients[0];
    auto& boris = *clients[1];
    auto& shared = test.server.shared;

    const auto snap = runValue(test, test.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    CHECK(table->isFrozen);
    CHECK(test.server.isFreezing.load());
    const auto savedTable = gameOf(*table);
    const auto savedData = bytesOf(shared.store.data);
    const auto eventId = shared.store.eventId;
    const auto checkUnchanged = [&] {
        CHECK(gameOf(*table) == savedTable);
        CHECK(bytesOf(shared.store.data) == savedData);
        CHECK(shared.store.eventId == eventId);
    };

    SECTION("the mutators of the shared state")
    {
        // Each one says that the server is stopping: the table then tells nobody (`refuseGame`), where a refusal for
        // another reason is shown to the players
        const auto seat = runValue(test, shared.seat(anna.id));
        REQUIRE_FALSE(seat.has_value());
        CHECK(seat.error() == ServerIsFrozen);
        const auto move = runValue(test, shared.move(table->id, anna.id, anna.session.id, ToSolo{}));
        REQUIRE_FALSE(move.has_value());
        CHECK(move.error() == ServerIsFrozen);
        const auto game = runValue(test, shared.startGame(table->id, table->tableOrder, nowInSec()));
        REQUIRE_FALSE(game.has_value());
        CHECK(game.error() == ServerIsFrozen);
        // nor a game against bots, which takes a game ID as any game does: the snapshot has the last one already
        const auto humans = std::vector<PlayerId>{anna.id};
        const auto practice = runValue(test, shared.startPracticeGame(table->id, humans, nowInSec(), true));
        REQUIRE_FALSE(practice.has_value());
        CHECK(practice.error() == ServerIsFrozen);
        CHECK(runValue(test, shared.startBotParty(table->id, humans)) == ServerIsFrozen);
        CHECK(shared.store.gameId == snap->last_game_id());
        CHECK(runValue(test, shared.addBot(table->id, anna.id, anna.session.id)) == ServerIsFrozen);
        CHECK_FALSE(runValue(test, shared.addUser("dana", "a hash")).has_value());
        checkUnchanged();
    }

    SECTION("the steps at the table that no message of a player starts")
    {
        const auto atTable = [&](auto step) { return stdx::starts_on(table->sch, std::move(step)); };
        // the wait between two deals, and the steps of the administrators
        CHECK(runValue(test, atTable(waitBetweenDeals(*table, table->gameId))) == false);
        CHECK(runValue(test, atTable(kickAtTable(table, anna.id, SessionEnded{}))) == false);
        CHECK(runValue(test, atTable(announceAtTable(table, Announcement{}, anna.id))) == 0);
        CHECK(runValue(test, atTable(announceAtTable(table, Announcement{}, std::nullopt))) == 0);
        CHECK(
            runValue(test, atTable(renameAtTableAsAdmin(table, anna.id, "NewName", anna.id)))
            == ChangeNameError::CHANGE_NAME_FAILED);
        test.run(atTable(updateAtTable(table, anna.id, PlayerName{"NewName"}, AvatarVersion{7})));
        test.run(atTable(refreshStandingsAtTable(table)));
        CHECK(table->player(anna.id).name == "anna");
        CHECK(table->players.contains(anna.id));
        checkUnchanged();
    }

    SECTION("the messages of the players")
    {
        auto changeName = makeFrom<ChangeName>(anna.id);
        changeName.set_new_name("Hanna");
        auto removeFriend = makeFrom<RemoveFriend>(anna.id);
        removeFriend.set_friend_id(boris.id);
        auto partyMessage = makeFrom<PartyMessage>(anna.id);
        partyMessage.set_text("hello");
        partyMessage.set_table_id(table->id);
        auto phrase = makeFrom<SpeechBubble>(anna.id);
        phrase.set_text("hello");
        auto pause = GamePauseRequest{};
        pause.set_pause(true);
        auto hide = makeFrom<SetLadderVisibility>(anna.id);
        hide.set_hidden(true);
        auto logout = makeFrom<Logout>(anna.id);
        logout.set_auth_token(anna.authToken);
        // of every way a message takes: to the table, to the player between the tables, out of the session
        const auto messages = std::vector<Message>{
            makeMessage(makeBidding(anna.id, PREF_PASS)),
            makeMessage(makeReadyCheck(anna.id, ReadyCheckState::REQUESTED)),
            makeMessage(phrase),
            makeMessage(pause),
            makeMessage(partyMessage),
            makeMessage(makeFrom<LeaveParty>(anna.id)),
            makeMessage(makeFrom<AddBot>(anna.id)),
            makeMessage(makeFrom<StartPractice>(anna.id)),
            makeMessage(makeFrom<FindMatch>(anna.id)),
            makeMessage(makePartyInvite(anna.id, boris.id)),
            makeMessage(changeName),
            makeMessage(removeFriend),
            makeMessage(hide),
            makeMessage(logout),
        };
        const auto session = anna.session.id;
        for (const auto& message : messages) {
            INFO(message.method());
            test.run(dispatchMessage(test.server, anna.ch, anna.session, message));
            CHECK(anna.session.id == session);
            checkUnchanged();
        }
        CHECK(std::empty(table->player(anna.id).bid));

        // and nobody logs in: the connection is told nothing and asks the next server
        auto& late = test.connect("boris");
        late.authToken = boris.authToken;
        test.send(late, makeAuthRequest(late));
        CHECK(late.session.id == 0);
        CHECK(std::empty(late.inbox));
        checkUnchanged();
    }
}

// The steps of the administrators at a table look at the table, not at whether its players can still be told. A stop
// closes the connections in the step that freezes the table, so a step that went on at a frozen table would send
// nothing all the same and look as if it had kept away. Here the table is frozen with the connections open, which no
// stop leaves: a step that goes on is seen.
TEST_CASE("the steps of the administrators keep away from a frozen table", "[handoff]")
{
    auto test = TestServer{};
    auto [table, clients] = startThreePlayerGame(test);
    auto& anna = *clients[0];
    test.run(stdx::starts_on(table->sch, [](const TablePtr frozen) -> task<> {
        frozen->isFrozen = true;
        co_return;
    }(table)));
    const auto told = [&] {
        return clients | rv::transform([](const Client* client) { return std::size(client->inbox); }) | rng::to_vector;
    };
    const auto before = told();
    const auto saved = gameOf(*table);
    const auto atTable = [&](auto step) { return stdx::starts_on(table->sch, std::move(step)); };
    auto announcement = Announcement{};
    announcement.set_text("the server is about to stop");
    CHECK(runValue(test, atTable(announceAtTable(table, announcement, std::nullopt))) == 0);
    CHECK(runValue(test, atTable(announceAtTable(table, announcement, anna.id))) == 0);
    test.run(atTable(refreshStandingsAtTable(table)));
    test.run(atTable(updateAtTable(table, anna.id, PlayerName{"NewName"}, AvatarVersion{7})));
    CHECK(runValue(test, atTable(kickAtTable(table, anna.id, SessionEnded{}))) == false);
    CHECK(
        runValue(test, atTable(renameAtTableAsAdmin(table, anna.id, "NewName", anna.id)))
        == ChangeNameError::CHANGE_NAME_FAILED);
    CHECK(told() == before);
    CHECK(std::empty(anna.closeReason));
    CHECK(gameOf(*table) == saved);
    test.run(test.server.shutdown());
}

TEST_CASE("handoff preserves active game across servers and fairness rules", "[handoff]")
{
    SECTION("mid-bidding handoff restores hands and lets players continue")
    {
        auto src = TestServer{};
        auto [table, clients] = startThreePlayerGame(src);
        const auto gameId = table->gameId;
        const auto turnId = table->whoseTurnPlayerId;
        const auto handBefore = table->player(turnId).hand;
        const auto talonBefore = table->talon.cards;

        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        REQUIRE(snap->tables_size() == 1);

        auto dst = TestServer{};
        dst.server.buildId = "newbuild";
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        CHECK(restored.tables == 1);
        CHECK(restored.games == 1);
        CHECK(restored.dropped == 0);

        const auto dstTable = dst.tableOf("anna");
        REQUIRE(dstTable);
        CHECK(dstTable->gameId == gameId);
        CHECK(dstTable->whoseTurnPlayerId == turnId);
        CHECK(dstTable->player(turnId).hand == handBefore);
        CHECK(dstTable->talon.cards == talonBefore);
        CHECK(dstTable->hasAwaitingReturn());

        // Outdated client gets reload=true and does NOT clear awaitsReturn
        auto& outdated = reconnectClient(dst, "anna", "oldbuild");
        const auto reloadReply = received<AuthResponse>(outdated);
        REQUIRE(std::size(reloadReply) == 1);
        CHECK(reloadReply.front().reload());
        CHECK(outdated.session.id == 0);
        CHECK(dstTable->player(idOf("anna")).awaitsReturn);
        CHECK(dstTable->hasAwaitingReturn());

        // Reconnect all three players with matching build
        auto& a2 = reconnectClient(dst, "anna", "newbuild");
        auto& b2 = reconnectClient(dst, "boris", "newbuild");
        auto& c2 = reconnectClient(dst, "clara", "newbuild");
        CHECK_FALSE(dstTable->hasAwaitingReturn());
        CHECK_FALSE(dstTable->turnClock.isHeldByReturn);

        // Players receive DealCards snapshot matching pre-handoff hands
        const auto findClient = [&](const std::string_view id) -> Client& {
            if (a2.id == id) { return a2; }
            if (b2.id == id) { return b2; }
            return c2;
        };
        auto& acting = findClient(turnId);
        const auto dealt = received<DealCards>(acting);
        REQUIRE_FALSE(std::empty(dealt));
        const auto dealtSet = Hand{dealt.back().cards().begin(), dealt.back().cards().end()};
        CHECK(dealtSet == handBefore);

        // Game continues: acting player passes
        dst.send(acting, makeBidding(acting.id, PREF_PASS));
        CHECK(dstTable->player(acting.id).bid == PREF_PASS);
        CHECK(dstTable->whoseTurnPlayerId != acting.id);

        dst.run(dst.server.shutdown());
    }

    SECTION("restored turn clock stays held until all awaited seats return, and runs from then on")
    {
        // The clock of the server that stops has minutes, so that it doesn't run out before the stop however slow
        // the machine is. What the player to move has left is made short in the snapshot, as it is at a stop late in
        // their turn: 80 ms in all.
        auto src = TestServer{};
        src.server.clockRules.turn = 5min;
        src.server.clockRules.bonus = 5min;
        auto [table, clients] = startThreePlayerGame(src);
        auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        auto& saved = *snap->mutable_tables(0)->mutable_turn_clock();
        const auto turnId = PlayerId{saved.player_id()};
        REQUIRE_FALSE(std::empty(turnId));
        saved.set_turn_left_ms(40);
        (*saved.mutable_bonus_left_ms())[turnId] = 40;

        auto dst = TestServer{};
        dst.server.clockRules.turn = 5min;
        dst.server.clockRules.bonus = 5min;
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        REQUIRE(restored.games == 1);

        const auto dstTable = dst.tableOf("anna");
        REQUIRE(dstTable);
        CHECK(dstTable->turnClock.isHeldByReturn);
        CHECK(dstTable->turnClock.playerId == turnId);
        CHECK(dstTable->turnClock.turnLeft == 40ms);
        CHECK(dstTable->turnClock.bonusOf(turnId) == 40ms);

        // Two of three return: still held, for much longer than the player has left
        auto& anna = reconnectClient(dst, "anna");
        reconnectClient(dst, "boris");
        CHECK(dstTable->hasAwaitingReturn());
        CHECK(dstTable->turnClock.isHeldByReturn);
        dst.run(sleepFor(400ms, dst.server.ex));
        CHECK(dstTable->stage != GameStage::UNKNOWN);
        CHECK(std::empty(received<LostOnTime>(anna)));
        CHECK(dstTable->turnClock.turnLeft == 40ms);

        // The third returns: the hold is over, and the clock runs from what it had. The player doesn't move and
        // loses on time (the wait of the clock is woken to see that it runs; left asleep, it would never end).
        reconnectClient(dst, "clara");
        CHECK_FALSE(dstTable->hasAwaitingReturn());
        CHECK_FALSE(dstTable->turnClock.isHeldByReturn);
        for (auto waited = 0ms; std::empty(received<LostOnTime>(anna)) and waited < 20s; waited += 20ms) {
            dst.run(sleepFor(20ms, dst.server.ex));
        }
        const auto lost = received<LostOnTime>(anna);
        CHECK(std::size(lost) == 1);
        if (not std::empty(lost)) { CHECK(lost.front().player_id() == turnId); }
        CHECK(dstTable->stage == GameStage::UNKNOWN);

        dst.run(dst.server.shutdown());
    }

    SECTION("missing player after restart ends match without abandonment penalty")
    {
        auto src = TestServer{};
        auto [table, clients] = startThreePlayerGame(src, PartyKind::MATCH);
        const auto gameId = table->gameId;
        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());

        auto dst = TestServer{};
        dst.server.reconnectTimeout = 0s;
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        REQUIRE(restored.games == 1);

        // Wait for the zero-length return window to expire
        dst.run(dst.server.reconnects.on_empty());
        // The game is over for everyone, and it costs nobody anything: the one whose time ran out first isn't the
        // one who left the game, and the others get nothing of a penalty
        for (const std::string_view name : {"anna", "boris", "clara"}) {
            INFO(name);
            CHECK_FALSE(dst.tableOf(name));
            const auto* game = dst.server.shared.store.currentSeasonGame(idOf(name), gameId);
            REQUIRE(game != nullptr);
            CHECK(game->mmr() == 0);
        }
        dst.run(dst.server.shutdown());
    }

    SECTION("after a restart, only a player who has come back can abandon the match")
    {
        // The seats of a restored game wait for their players without the price of leaving a match: nobody chose
        // to be away. That ends for each player as they come back, not for the table: one who has come back and
        // goes again leaves the match as ever, while another one is still awaited.
        auto src = TestServer{};
        auto [table, clients] = startThreePlayerGame(src, PartyKind::MATCH);
        const auto gameId = table->gameId;
        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());

        auto dst = TestServer{};
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        REQUIRE(restored.games == 1);
        const auto dstTable = dst.tableOf("anna");
        REQUIRE(dstTable);
        auto& anna = reconnectClient(dst, "anna");
        auto& boris = reconnectClient(dst, "boris");
        REQUIRE(dstTable->hasAwaitingReturn());
        REQUIRE(dstTable->stage != GameStage::UNKNOWN);
        const auto mmrOf = [&](const std::string_view name) {
            const auto* game = dst.server.shared.store.currentSeasonGame(idOf(name), gameId);
            REQUIRE(game != nullptr);
            return game->mmr();
        };
        const auto leftOf = [&](const Client& client, const std::string_view name) {
            const auto left = received<PlayerLeft>(client);
            const auto it = rng::find(left, idOf(name), &PlayerLeft::player_id);
            REQUIRE(it != std::end(left));
            return *it;
        };

        SECTION("the one who never came back costs nobody anything")
        {
            // Her time to come back runs out now, as it does by itself after `reconnectTimeout`: the wait of the
            // seat is woken to see that
            const auto arm = [](const TablePtr seated, const PlayerId playerId) -> task<bool> {
                auto& conn = seated->player(playerId).conn;
                if (not conn.reconnectTimer) { co_return false; }
                conn.armReconnectTimer(0s, false);
                co_return true;
            };
            REQUIRE(runValue(dst, stdx::starts_on(dstTable->sch, arm(dstTable, idOf("clara")))));
            dst.run(dst.server.reconnects.on_empty());
            CHECK(dstTable->stage == GameStage::UNKNOWN);
            for (const std::string_view name : {"anna", "boris", "clara"}) {
                INFO(name);
                CHECK(mmrOf(name) == 0);
            }
            for (const auto* client : {&anna, &boris}) {
                INFO(client->name);
                const auto left = leftOf(*client, "clara");
                CHECK(left.mmr_penalty() == 0);
                CHECK(left.mmr_bonus() == 0);
            }
        }

        SECTION("the one who came back and went again pays as ever")
        {
            // the time to come back is none from here on: the seat of a connection that goes is free at once
            dst.run(stdx::starts_on(dstTable->sch, [](const TablePtr seated) -> task<> {
                seated->reconnectTimeout = 0s;
                co_return;
            }(dstTable)));
            dst.run(connectionClosed(dst.server, anna.session));
            // (the seat of the third player still waits for her, so the waits of the seats aren't all over)
            const auto hasLeft
                = [&] { return rng::contains(received<PlayerLeft>(boris), idOf("anna"), &PlayerLeft::player_id); };
            for (auto waited = 0ms; not hasLeft() and waited < 20s; waited += 10ms) {
                dst.run(sleepFor(10ms, dst.server.ex));
            }
            REQUIRE(hasLeft());
            CHECK(dstTable->stage == GameStage::UNKNOWN);
            CHECK(mmrOf("anna") == -AbandonmentPenalty);
            CHECK(mmrOf("boris") == AbandonmentPenalty / 2);
            CHECK(mmrOf("clara") == AbandonmentPenalty / 2);
            const auto left = leftOf(boris, "anna");
            CHECK(left.mmr_penalty() == AbandonmentPenalty);
            CHECK(left.mmr_bonus() == AbandonmentPenalty / 2);
        }
        dst.run(dst.server.shutdown());
    }

    SECTION("pause does not hold the return window of a restored seat")
    {
        auto src = TestServer{};
        auto [table, clients] = startThreePlayerGame(src);
        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        auto pausedSnap = *snap;
        pausedSnap.mutable_tables(0)->mutable_pause()->set_id(1);
        pausedSnap.mutable_tables(0)->mutable_pause()->set_by(idOf("anna"));
        pausedSnap.mutable_tables(0)->mutable_pause()->set_count(1);
        pausedSnap.mutable_tables(0)->mutable_pause()->set_lockout_left_ms(20000);

        auto dst = TestServer{};
        dst.server.reconnectTimeout = 0s;
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(pausedSnap));
        REQUIRE(restored.games == 1);

        dst.run(dst.server.reconnects.on_empty());
        CHECK_FALSE(dst.tableOf("anna"));
        dst.run(dst.server.shutdown());
    }

    SECTION("corrupted table is dropped while valid sibling restores")
    {
        auto src = TestServer{};
        addUsersAndBefriend(src.server.shared.store.data, {"anna", "boris", "clara", "dmitri", "elena"});
        auto& anna = src.auth("anna");
        auto& boris = src.auth("boris");
        src.join(anna, boris);
        auto& clara = src.auth("clara");
        auto& dmitri = src.auth("dmitri");
        src.join(clara, dmitri);

        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        REQUIRE(snap->tables_size() == 2);

        auto mixed = *snap;
        mixed.mutable_tables(0)->set_whose_turn_player_id("nonexistent-player");

        auto dst = TestServer{};
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(mixed));
        CHECK(restored.tables == 1);
        CHECK(restored.dropped == 1);
        dst.run(dst.server.shutdown());
    }
}

TEST_CASE("practice game handoff resumes bots after human reconnects", "[handoff]")
{
    // The server stops at the turn of a bot: only then do the bots have to be woken up once the human is back. (At the
    // turn of the human the game goes on with the human's move, whatever is done about the bots.)
    const auto stopped = stopAtBotTurn("anna", [](TestServer& src) {
        addUser(src.server.shared.store.data, "anna");
        auto& anna = src.auth("anna");
        src.send(anna, makeFrom<StartPractice>(anna.id));
    });
    REQUIRE(stopped.src);

    auto dst = TestServer{};
    copyStoreInto(dst, *stopped.src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(stopped.snap));
    CHECK(restored.tables == 1);
    CHECK(restored.games == 1);
    const auto dstTable = dst.tableOf("anna");
    REQUIRE(dstTable);
    CHECK(dstTable->gameId == stopped.gameId);

    // nobody plays while the human is away
    dst.run(dst.server.deals.on_empty());
    CHECK(dstTable->hasAwaitingReturn());
    CHECK(stopped.isAt(*dstTable));

    // the human is back: the bot makes its move, and the bots play on until the game waits for the human
    auto& a2 = reconnectClient(dst, "anna");
    CHECK_FALSE(dstTable->hasAwaitingReturn());
    CHECK_FALSE(received<DealCards>(a2).empty());
    dst.run(dst.server.deals.on_empty());
    CHECK_FALSE(stopped.isAt(*dstTable));
    CHECK(dstTable->gameId == stopped.gameId);
    CHECK(dstTable->stage != GameStage::UNKNOWN);
    dst.run(dst.server.shutdown());
}

TEST_CASE("a restored practice game can be watched", "[handoff][spectators]")
{
    auto src = TestServer{};
    addUsersAndBefriend(src.server.shared.store.data, {"anna", "boris"});
    auto& anna = src.auth("anna", true);
    src.send(anna, makeFrom<StartPractice>(anna.id));
    src.run(src.server.deals.on_empty());
    const auto snap = runValue(src, src.server.freezeAndSnapshot());
    REQUIRE(snap);
    src.run(src.server.shutdown());

    auto dst = TestServer{};
    copyStoreInto(dst, src);
    REQUIRE(runValue(dst, dst.server.restoreLiveState(*snap)).games == 1);
    const auto tableId = dst.tableOf("anna")->id;
    auto& boris = reconnectClient(dst, "boris", {}, true);
    const auto canSpectate = [&] {
        dst.send(boris, makeFrom<FriendsRequest>(boris.id));
        const auto lists = received<Friends>(boris);
        REQUIRE_FALSE(lists.empty());
        REQUIRE(lists.back().friends_size() == 1);
        return lists.back().friends(0).can_spectate();
    };
    CHECK_FALSE(canSpectate()); // the player isn't back yet

    reconnectClient(dst, "anna", {}, true);
    dst.run(dst.server.deals.on_empty());
    CHECK(canSpectate());
    auto request = SpectateRequest{};
    request.set_friend_id(idOf("anna"));
    request.set_table_id(tableId);
    dst.send(boris, request);
    dst.run(dst.server.deals.on_empty());
    const auto states = received<SpectateState>(boris);
    REQUIRE(std::size(states) == 1);
    CHECK(states.front().error().empty());
    CHECK(states.front().table_id() == tableId);
    CHECK_FALSE(received<SpectatorUpdate>(boris).empty());
    dst.run(dst.server.shutdown());
}

TEST_CASE("betweenDeals restore holds deal wait until all awaited seats return", "[handoff]")
{
    auto src = TestServer{};
    src.server.dealPause = 60s;
    auto [table, clients] = startThreePlayerGame(src);

    const auto findClient = [&](const std::string_view id) -> Client& {
        for (auto* c : clients) {
            if (c->id == id) { return *c; }
        }
        FAIL("unknown player id");
        return *clients.front();
    };

    const auto forehandId = table->whoseTurnPlayerId;
    src.send(findClient(forehandId), makeBidding(forehandId, PREF_SIX PREF_SPADE));
    src.send(findClient(table->whoseTurnPlayerId), makeBidding(table->whoseTurnPlayerId, PREF_PASS));
    src.send(findClient(table->whoseTurnPlayerId), makeBidding(table->whoseTurnPlayerId, PREF_PASS));
    REQUIRE(table->stage == GameStage::TALON_PICKING);
    REQUIRE(table->whoseTurnPlayerId == forehandId);

    auto discard = makeFrom<DiscardTalon>(forehandId);
    discard.set_bid(PREF_PASS);
    src.send(findClient(forehandId), discard);
    REQUIRE(table->betweenDeals);
    REQUIRE(table->dealId == 1);

    const auto snap = runValue(src, src.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    REQUIRE(snap->tables_size() == 1);
    CHECK(snap->tables(0).between_deals());
    CHECK(snap->tables(0).deal_id() == 1);

    auto dst = TestServer{};
    dst.server.dealPause = 20ms;
    copyStoreInto(dst, src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
    REQUIRE(restored.tables == 1);
    REQUIRE(restored.games == 1);

    const auto dstTable = dst.tableOf("anna");
    REQUIRE(dstTable);
    CHECK(dstTable->betweenDeals);
    CHECK(dstTable->dealId == 1);

    // Two of three return: deal wait must stay held
    auto& a2 = reconnectClient(dst, "anna");
    auto& b2 = reconnectClient(dst, "boris");
    CHECK(dstTable->hasAwaitingReturn());
    dst.run(sleepFor(80ms, dst.server.ex));
    CHECK(dstTable->betweenDeals);
    CHECK(dstTable->dealId == 1);

    // Third returns: hold releases and deal 2 starts
    auto& c2 = reconnectClient(dst, "clara");
    CHECK_FALSE(dstTable->hasAwaitingReturn());
    dst.run(dst.server.deals.on_empty());
    CHECK_FALSE(dstTable->betweenDeals);
    CHECK(dstTable->dealId == 2);
    CHECK_FALSE(received<DealCards>(a2).empty());
    CHECK_FALSE(received<DealCards>(b2).empty());
    CHECK_FALSE(received<DealCards>(c2).empty());

    dst.run(dst.server.shutdown());
}

TEST_CASE("freeze unblocks a step stalled on a full client channel", "[handoff]")
{
    auto src = TestServer{};
    auto [table, clients] = startThreePlayerGame(src);
    const auto turnId = table->whoseTurnPlayerId;
    Client* acting = nullptr;
    Client* blocked = nullptr;
    for (auto* c : clients) {
        if (c->id == turnId) {
            acting = c;
        } else if (blocked == nullptr) {
            blocked = c;
        }
    }
    REQUIRE(acting != nullptr);
    REQUIRE(blocked != nullptr);

    // Fill the other player's channel so sendToAll suspends mid-step
    while (blocked->ch->try_send(boost::system::error_code{}, std::string{})) { }

    auto bidding = makeBidding(acting->id, PREF_PASS);
    auto msg = Message{};
    msg.set_method(std::string{methodName<Bidding>()});
    msg.set_payload(bidding.SerializeAsString());

    auto stepScope = exec::async_scope{};
    stepScope.spawn(
        stdx::starts_on(
            src.pool.get_scheduler(), dispatchMessage(src.server, acting->ch, acting->session, std::move(msg))));
    src.run(sleepFor(20ms, src.server.ex));

    // Freeze cancels and closes the full channel so the in-flight Bidding step completes before snapshot
    const auto snap = runValue(src, src.server.freezeAndSnapshot());
    src.run(stepScope.on_empty());
    REQUIRE(snap.has_value());
    REQUIRE(snap->tables_size() == 1);

    const auto& savedTable = snap->tables(0);
    const auto savedIt = rng::find(savedTable.players(), acting->id, &LivePlayer::id);
    REQUIRE(savedIt != rng::end(savedTable.players()));
    CHECK(savedIt->bid() == PREF_PASS);
}

TEST_CASE("a stop tells whether the tables are saved", "[handoff]")
{
    auto test = TestServer{};
    auto dir = std::filesystem::path{};
    auto removeDir = ex::scope_guard{[&]() noexcept {
        auto error = std::error_code{};
        std::filesystem::remove_all(dir, error);
    }};
    auto [table, clients] = startThreePlayerGame(test, PartyKind::PARTY, [&] { dir = giveDatabase(test, "stop"); });
    auto& server = test.server;
    const auto path = server.shared.store.path;
    // the tables of the snapshot that the next start would find in the database
    const auto savedTables = [&path] {
        const auto raw = GameStore{path}.loadedLiveState;
        if (not raw) { return 0; }
        auto state = LiveState{};
        REQUIRE(state.ParseFromString(*raw));
        return state.tables_size();
    };

    SECTION("everything is saved")
    {
        CHECK(runValue(test, server.shutdown()));
        CHECK(server.snapshotSkipped == 0);
        CHECK(savedTables() == 1);
    }

    SECTION("the data can't be written")
    {
        // another process holds the database for longer than the server waits for it
        server.shared.store.db->setBusyTimeout(0ms);
        auto other = openDatabase(path);
        other.exec("BEGIN IMMEDIATE");
        CHECK_FALSE(runValue(test, server.shutdown()));
        other.exec("ROLLBACK");
        CHECK(savedTables() == 0);
    }

    SECTION("a wait of the server doesn't end")
    {
        // The freeze wakes the waits of the tables and waits for them to end. One that it doesn't wake, as this one,
        // used to keep the server from ever stopping: the freeze gave up after `freezeDrainTimeout` but asked the
        // waits to stop only after waiting for them. So with each kind of the waits it waits for. And with a request
        // that doesn't end: one that is on its way, not one that waits for a password, which the stop passes over
        // (`onPasswordCheckers`). The tables aren't saved under it: it may be in the middle of a step.
        server.freezeDrainTimeout = 100ms;
        const auto kind = GENERATE(as<std::string_view>{}, "deals", "reconnects", "turn clocks", "a request");
        INFO(kind);
        const auto isRequest = kind == "a request";
        if (isRequest) {
            server.inFlight.fetch_add(1, std::memory_order_seq_cst);
        } else {
            auto& waits = kind == "deals" ? server.deals : kind == "reconnects" ? server.reconnects : server.turnClocks;
            waits.spawn(stdx::starts_on(test.pool.get_scheduler(), sleepFor(1h, server.ex)));
        }
        auto isOver = std::atomic<bool>{};
        auto isSaved = true;
        const auto stop = [&]() -> task<> {
            isSaved = co_await server.shutdown();
            isOver = true;
        };
        auto stopping = ex::async_scope{};
        stopping.spawn(stdx::starts_on(test.pool.get_scheduler(), stop()));
        for (auto waited = 0ms; not isOver and waited < 20s; waited += 10ms) { std::this_thread::sleep_for(10ms); }
        const auto hasStopped = isOver.load();
        CHECK(hasStopped);
        if (not hasStopped) {
            // what the freeze is to do by itself: the test fails then, rather than never ends
            test.run([&]() -> task<> {
                server.reconnects.request_stop();
                server.deals.request_stop();
                server.turnClocks.request_stop();
                co_return;
            }());
        }
        // (the request ends: a stop that still waited for it would end with it)
        if (isRequest) { server.inFlight.fetch_sub(1, std::memory_order_seq_cst); }
        stdx::sync_wait(stopping.on_empty());
        CHECK_FALSE(isSaved);
        CHECK(savedTables() == 0);
    }

    SECTION("a table can't be saved")
    {
        // No step of a table leaves it like this once the freeze has waited for them all; the codec checks it all the
        // same, and a table it refuses is told, not passed over
        test.run(stdx::starts_on(table->sch, [](const TablePtr busy) -> task<> {
            busy->isAddingBot = true;
            co_return;
        }(table)));
        CHECK_FALSE(runValue(test, server.shutdown()));
        CHECK(server.snapshotSkipped == 1);
        CHECK(savedTables() == 0);
    }
}

TEST_CASE("a stop waits for a login or a sign-up that has begun", "[handoff]")
{
    // The password of a login is checked, the one of a sign-up is hashed, and then the player is seated. A stop that
    // began in between used to seat nobody, and the player got no answer. The stop lets what has begun end first, as
    // it does an action of an administrator: the player is answered, and what was made for them (the token, the user)
    // is in the data that the stop writes.
    auto test = TestServer{};
    auto& server = test.server;
    auto& data = server.shared.store.data;
    // a game goes on meanwhile, at a table of others
    auto [table, players] = startThreePlayerGame(test);
    REQUIRE(table->stage == GameStage::BIDDING);
    const auto firstId = PlayerId{table->whoseTurnId()};
    auto& first = test.clientOf(firstId);
    addUser(data, "dmitri").set_password(hashPassword("secret password"));
    // the server stops for as long as the password takes, whatever the machine is busy with
    server.requestWaitTimeout = 2min;
    auto passwords = HeldPasswords{server};
    auto scope = ex::async_scope{};
    auto snapshot = std::optional<LiveState>{};
    auto isStopped = std::atomic<bool>{};
    const auto freeze = [&]() -> task<> {
        snapshot = co_await server.freezeAndSnapshot();
        isStopped.store(true);
    };
    // The request has begun and waits for its password, and the stop has begun and waits for the request: the
    // password is checked, and both end
    const auto stopDuring = [&](task<> request) {
        auto& late = test.connect("dmitri");
        // (checks, not requirements, from here to the end of both: a scope isn't left with its pieces)
        test.begin(scope, std::move(request));
        CHECK(server.loginsInFlight.load() == 1);
        test.begin(scope, freeze());
        CHECK(server.isStopping.load());
        CHECK_FALSE(server.isFreezing.load());
        CHECK_FALSE(isStopped.load());
        // The tables go on while the stop waits, and so do their clocks: what a player sends is taken. (It used not
        // to be, from the beginning of the stop on: a move made while a password was checked was lost, and the turn
        // could run out with it.) Who comes now isn't taken.
        test.send(first, makeBidding(firstId, PREF_PASS));
        test.begin(scope, test.dispatch(late, makeLoginRequest(late, "secret password")));
        // (were the one who comes taken, they would wait for a password too: every one is checked, so that the test
        // ends either way)
        const auto waiting = server.loginsInFlight.load();
        CHECK(waiting == 1);
        CHECK(server.droppedMessages.load() == 1);
        CHECK(server.droppedLogins.load() == 1);
        CHECK_FALSE(isStopped.load());
        for (auto i = std::size_t{0}; i < waiting; ++i) { CHECK(passwords.checkOne()); }
        test.end(scope);
        CHECK(isStopped.load());
        CHECK(server.isFreezing.load());
        CHECK(snapshot);
        CHECK(server.loginsInFlight.load() == 0);
        CHECK_FALSE(server.isCutByFreeze.load());
        CHECK(late.session.id == 0);
        CHECK(std::empty(late.inbox));
        // the move is made, at the table and in what the next server gets of it
        CHECK(table->player(firstId).bid == PREF_PASS);
        CHECK(table->whoseTurnId() != firstId);
        if (snapshot) {
            const auto saved = rng::find(snapshot->tables(), table->id, &LiveTable::id);
            CHECK(saved != std::end(snapshot->tables()));
            if (saved != std::end(snapshot->tables())) { CHECK(saved->whose_turn_player_id() == table->whoseTurnId()); }
        }
    };
    // Once the tables are frozen nothing is taken, and the stop tells how many messages it didn't take (not what a
    // client sends by itself, as the ping)
    const auto comeLate = [&] {
        const auto secondId = PlayerId{table->whoseTurnId()};
        auto& second = test.clientOf(secondId);
        const auto log = LogCapture{};
        test.send(second, makeBidding(secondId, PREF_PASS));
        test.send(second, PingPong{});
        CHECK(table->whoseTurnId() == secondId);
        CHECK(server.droppedMessages.load() == 2);
        CHECK(server.droppedLogins.load() == 1);
        test.run(server.shutdown());
        CHECK(rng::any_of(log.lines(), [](const LogCapture::Line& line) {
            return line.message.contains("didn't take 2 message(s) of the players, 1 login(s) among them");
        }));
    };

    SECTION("a login")
    {
        auto& dmitri = test.connect("dmitri");
        stopDuring(test.dispatch(dmitri, makeLoginRequest(dmitri, "secret password")));
        CHECK(dmitri.session.id != 0);
        const auto answers = received<LoginResponse>(dmitri);
        CHECK(std::size(answers) == 1);
        if (not std::empty(answers)) {
            CHECK(std::empty(answers.front().error()));
            CHECK_FALSE(std::empty(answers.front().auth_token()));
        }
        CHECK(std::size(userByPlayerId(data, idOf("dmitri"))->get().auth_tokens()) == 1);
        comeLate();
    }

    SECTION("a sign-up")
    {
        auto& dana = test.connect("dana");
        stopDuring(test.dispatch(dana, makeSignUpRequest("dana", "a password of dana")));
        CHECK(dana.session.id != 0);
        CHECK(std::empty(received<SignUpResponse>(dana)));
        const auto answers = received<LoginResponse>(dana);
        CHECK(std::size(answers) == 1);
        if (not std::empty(answers)) { CHECK(std::empty(answers.front().error())); }
        CHECK(rng::contains(data.users(), std::string_view{"dana"}, &User::player_name));
        comeLate();
    }
}

TEST_CASE("a login or a sign-up that a stop doesn't wait out leaves nothing behind", "[handoff]")
{
    // The stop waits for what has begun only for so long (`requestWaitTimeout`: here not at all), and then freezes
    // the tables under it. Nobody is seated anymore: there is no answer (the connection goes with the others), and
    // the client asks the next server, which has neither a token that nobody was given nor a user whose name is
    // taken for them. The tables are saved all the same: who waits for a password has changed nothing yet, and the
    // stop doesn't wait for them once more. (It used to, and gave the snapshot up when the password took that long
    // too: the games of everyone, for a login of one.)
    auto test = TestServer{};
    auto& server = test.server;
    server.requestWaitTimeout = 0ms;
    auto& data = server.shared.store.data;
    // a game goes on meanwhile, at a table of others
    auto [table, players] = startThreePlayerGame(test);
    REQUIRE(table->stage == GameStage::BIDDING);
    addUser(data, "dmitri").set_password(hashPassword("secret password"));
    auto passwords = HeldPasswords{server};
    auto scope = ex::async_scope{};
    const auto log = LogCapture{};
    const auto isTold = [&](const std::string_view text) {
        return rng::any_of(log.lines(), [&](const LogCapture::Line& line) { return line.message.contains(text); });
    };
    // The request has begun and waits for its password. The stop begins and is over before the password is checked,
    // with the game of the others in what the next server gets.
    const auto stopDuring = [&](task<> request) {
        // (checks, not requirements, from here to the end: a scope isn't left with its pieces)
        test.begin(scope, std::move(request));
        CHECK(server.loginsInFlight.load() == 1);
        auto snapshot = std::optional<LiveState>{};
        const auto began = std::chrono::steady_clock::now();
        test.run([&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); }());
        // not at all: the wait for the requests has a limit of its own, which isn't the one of the steps of the tables
        CHECK(std::chrono::steady_clock::now() - began < server.freezeDrainTimeout / 2);
        CHECK(snapshot);
        if (snapshot) {
            CHECK(snapshot->tables_size() == 1);
            if (snapshot->tables_size() == 1) {
                CHECK(snapshot->tables(0).id() == table->id);
                CHECK(snapshot->tables(0).players_size() == 3);
            }
        }
        CHECK(server.isCutByFreeze.load());
        CHECK(server.loginsInFlight.load() == 1);
        // (it has got there by now: the stop waits for whatever is on its way elsewhere)
        CHECK(server.passwordsInFlight.load() == 1);
        CHECK(passwords.checkOne());
        test.end(scope);
        CHECK(server.loginsInFlight.load() == 0);
        CHECK(server.passwordsInFlight.load() == 0);
        CHECK(isTold("0 action(s) of administrators and 1 login(s) haven't ended"));
        CHECK(isTold("1 request(s) still wait for the password checkers"));
    };

    SECTION("a login")
    {
        auto& dmitri = test.connect("dmitri");
        stopDuring(test.dispatch(dmitri, makeLoginRequest(dmitri, "secret password")));
        CHECK(dmitri.session.id == 0);
        CHECK(std::empty(received<LoginResponse>(dmitri)));
        CHECK(std::empty(userByPlayerId(data, idOf("dmitri"))->get().auth_tokens()));
        CHECK(isTold("the server is stopping, a login gets no answer"));
    }

    SECTION("a sign-up")
    {
        auto& dana = test.connect("dana");
        stopDuring(test.dispatch(dana, makeSignUpRequest("dana", "a password of dana")));
        CHECK(dana.session.id == 0);
        CHECK(std::empty(received<SignUpResponse>(dana)));
        CHECK(std::empty(received<LoginResponse>(dana)));
        CHECK_FALSE(rng::contains(data.users(), std::string_view{"dana"}, &User::player_name));
        CHECK(isTold("the server is stopping, a sign-up gets no answer"));
    }
}

TEST_CASE("an account isn't deleted once the tables are saved", "[handoff]")
{
    // A player deletes their account with the password typed again: it is checked first, and then the player leaves
    // the table and the user goes. A stop that takes the tables in between (it doesn't wait for a password) has the
    // player at theirs, and the table refuses the step from then on. Were the account deleted all the same, the next
    // start would miss a user of the table and drop it, with the party of the others.
    auto test = TestServer{};
    auto& server = test.server;
    auto& store = server.shared.store;
    for (const auto* name : {"anna", "boris", "clara"}) {
        addUser(store.data, name).set_password(hashPassword("secret password"));
    }
    befriend(store.data, {"anna", "boris", "clara"});
    // a party in the lobby: during a game an account isn't deleted anyway
    const auto clients = test.party({"anna", "boris", "clara"});
    auto& boris = *clients[1];
    const auto table = test.tableOf("anna");
    REQUIRE(table);
    REQUIRE(table->stage == GameStage::UNKNOWN);
    REQUIRE(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
    auto passwords = HeldPasswords{server};
    auto scope = ex::async_scope{};
    auto request = DeleteAccount{};
    request.set_player_id(boris.id);
    request.set_password("secret password");
    // (checks, not requirements, from here to the end: a scope isn't left with its pieces)
    test.begin(scope, test.dispatch(boris, request));
    CHECK(server.inFlight.load() == 1);
    auto snapshot = std::optional<LiveState>{};
    test.run([&]() -> task<> { snapshot = co_await server.freezeAndSnapshot(); }());
    CHECK(snapshot);
    if (snapshot) {
        CHECK(snapshot->tables_size() == 1);
        if (snapshot->tables_size() == 1) { CHECK(snapshot->tables(0).players_size() == 3); }
    }
    // (it has got there by now: the stop waits for whatever is on its way elsewhere)
    CHECK(server.passwordsInFlight.load() == 1);
    CHECK(passwords.checkOne());
    test.end(scope);
    CHECK(server.inFlight.load() == 0);
    // the user is in the data and at the table, as the next server finds them in what the stop has taken
    CHECK(store.findUser(boris.id));
    CHECK(seatedIds(*table) == idsOf({"anna", "boris", "clara"}));
}

// A stop freezes the shared state, which gives the snapshot its last game ID, and then the tables, one after
// another. A step of a table that is on its way in between and asks for a game is refused: a game against bots too,
// which takes a game ID as any game does and used to go on at the frozen table with one that the snapshot didn't
// know of (the next server gave it to another game). The players of that table can still be told, and used to get
// the refusal as it is for the server ("server is freezing") a moment before their connections went: nobody is
// told, and the next server shows them the table as it is left, with nobody ready. (Here the shared state is frozen
// and the message comes after that: a stop takes no new message by then, and it is a step on its way that gets
// this far.)
TEST_CASE("no game starts once a stop has begun, and nobody is told", "[handoff]")
{
    auto test = TestServer{};
    auto& server = test.server;
    const auto checkNotTold = [](const Client& client, const std::size_t from) {
        INFO(client.name);
        for (const auto& message : client.inbox | rv::drop(from)) {
            if (message.method() == "PartyState") {
                const auto state = makeMethod<PartyState>(message);
                REQUIRE(state);
                CHECK(std::empty(state->error()));
            }
            if (message.method() == "ReadyCheck") {
                const auto check = makeMethod<ReadyCheck>(message);
                REQUIRE(check);
                CHECK(check->state() != ReadyCheckState::DECLINED);
            }
        }
    };
    const auto checkNobodyReady = [](const Table& table) {
        CHECK(table.stage == GameStage::UNKNOWN);
        CHECK(table.kind == PartyKind::PARTY);
        CHECK(table.gameId == 0);
        CHECK(table.readyRoundId == 0);
        for (const auto& [id, player] : table.players) {
            INFO(id);
            CHECK(player.readyCheckState == ReadyCheckState::NOT_REQUESTED);
        }
    };

    SECTION("against bots")
    {
        addUser(server.shared.store.data, "anna");
        auto& anna = test.auth("anna");
        test.send(anna, makeFrom<AddBot>(anna.id));
        test.send(anna, makeFrom<AddBot>(anna.id));
        const auto table = test.tableOf("anna");
        REQUIRE(table);
        REQUIRE(std::size(table->players) == 3);
        const auto told = std::size(anna.inbox);
        const auto frozen = runValue(test, server.shared.freeze());
        test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        // no game has an ID that the snapshot doesn't know of
        CHECK(server.shared.store.gameId == frozen.lastGameId);
        checkNobodyReady(*table);
        checkNotTold(anna, told);

        // the stop goes on, and the next server has the party: the player asks again
        const auto snapshot = runValue(test, server.freezeAndSnapshot());
        REQUIRE(snapshot);
        REQUIRE(snapshot->tables_size() == 1);
        CHECK(snapshot->tables(0).kind() == PartyKind::PARTY);
        CHECK(snapshot->tables(0).stage() == GameStage::UNKNOWN);
        CHECK(snapshot->last_game_id() == frozen.lastGameId);
        auto dst = TestServer{};
        copyStoreInto(dst, test);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snapshot));
        REQUIRE(restored.tables == 1);
        REQUIRE(restored.dropped == 0);
        auto& back = reconnectClient(dst, "anna");
        dst.send(back, makeReadyCheck(back.id, ReadyCheckState::REQUESTED));
        const auto dstTable = dst.tableOf("anna");
        REQUIRE(dstTable);
        CHECK(dstTable->kind == PartyKind::PRACTICE);
        CHECK(dstTable->stage != GameStage::UNKNOWN);
        CHECK(dstTable->gameId == snapshot->last_game_id() + 1);
        dst.run(dst.server.shutdown());
    }

    SECTION("of friends")
    {
        addUsersAndBefriend(server.shared.store.data, {"anna", "boris", "clara"});
        const auto friends = test.party({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        REQUIRE(table);
        REQUIRE(std::size(table->players) == 3);
        const auto told
            = friends | rv::transform([](const Client* client) { return std::size(client->inbox); }) | rng::to_vector;
        const auto frozen = runValue(test, server.shared.freeze());
        test.send(*friends[0], makeReadyCheck(friends[0]->id, ReadyCheckState::REQUESTED));
        test.send(*friends[1], makeReadyCheck(friends[1]->id, ReadyCheckState::ACCEPTED));
        test.send(*friends[2], makeReadyCheck(friends[2]->id, ReadyCheckState::ACCEPTED));
        CHECK(server.shared.store.gameId == frozen.lastGameId);
        checkNobodyReady(*table);
        for (auto i = 0uz; i < std::size(friends); ++i) { checkNotTold(*friends[i], told[i]); }
    }
}

TEST_CASE("a client of another build that is seated is told in the log", "[handoff]")
{
    auto test = TestServer{};
    test.server.buildId = "newbuild";
    addUser(test.server.shared.store.data, "anna");
    const auto log = LogCapture{};
    const auto told = [&] {
        return rng::count_if(log.lines(), [](const LogCapture::Line& line) {
            return line.message.contains("seated with a client of another build");
        });
    };
    // a client that can load itself anew is told to, and isn't seated
    auto& outdated = reconnectClient(test, "anna", "oldbuild");
    CHECK(outdated.session.id == 0);
    CHECK(told() == 0);
    // one of the build of the server
    auto& current = reconnectClient(test, "anna", "newbuild");
    CHECK(current.session.id != 0);
    CHECK(told() == 0);
    // one that doesn't tell its build (it can't load itself anew, or is of before the builds were told) is seated
    auto& silent = reconnectClient(test, "anna");
    CHECK(silent.session.id != 0);
    CHECK(told() == 1);
    // with the table it is seated at first, as every line about a table
    CHECK(rng::any_of(log.lines(), [&](const LogCapture::Line& line) {
        return loggedTableId(line.message) == silent.session.tableId
            and line.message.contains("client build: not told, server build: newbuild, login: token");
    }));
    test.run(test.server.shutdown());
}

TEST_CASE("many-thread practice handoff stress test", "[handoff]")
{
    constexpr auto Count = 4;
    auto names = std::vector<std::string>{"p0", "p1", "p2", "p3"};

    auto src = TestServer{{}, {}, 4};
    src.server.botSamples = 15;
    src.server.dealPause = 0ms;
    for (const auto& name : names) { addUser(src.server.shared.store.data, name); }
    for (const auto& name : names) {
        auto& c = src.auth(name);
        src.send(c, makeFrom<StartPractice>(c.id));
    }
    src.run(sleepFor(30ms, src.server.ex));

    const auto snap = runValue(src, src.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    CHECK(snap->tables_size() == Count);

    auto dst = TestServer{{}, {}, 4};
    dst.server.botSamples = 15;
    dst.server.dealPause = 0ms;
    copyStoreInto(dst, src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
    CHECK(restored.tables == Count);
    CHECK(restored.games == Count);
    CHECK(restored.dropped == 0);

    for (const auto& name : names) { reconnectClient(dst, name); }
    dst.run(dst.server.deals.on_empty());
    for (const auto& name : names) {
        const auto t = dst.tableOf(name);
        REQUIRE(t);
        CHECK_FALSE(t->hasAwaitingReturn());
        CHECK(t->stage != GameStage::UNKNOWN);
    }
    dst.run(dst.server.shutdown());
}

TEST_CASE("live-state snapshot persists in database version 10 and clears on load", "[handoff]")
{
    const auto dir = std::filesystem::temp_directory_path() / fmt::format("pref-test-live-state-v10-{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto dbPath = dir / "game.db";

    auto removeDir = ex::scope_guard{[&]() noexcept {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }};

    {
        auto db = openDatabase(dbPath);
        auto data = GameData{};
        for (const auto name : {"anna", "boris", "clara"}) { addUser(data, name); }
        writeGameData(db, data, Games::None);
    }

    auto gameId = std::int32_t{};
    auto turnId = PlayerId{};
    auto handBefore = Hand{};
    auto annaToken = std::string{};
    auto borisToken = std::string{};
    auto claraToken = std::string{};
    {
        auto pool = execpools::asio_thread_pool{1};
        auto server = Server{pool.get_executor(), GameStore{dbPath}};
        server.dealPause = 0ms;
        server.clockRules.turn = 0ms;
        server.shared.standingsRefresh = 0ms;
        const auto run = [&](auto work) { stdx::sync_wait(stdx::starts_on(pool.get_scheduler(), std::move(work))); };

        auto makeClient = [&](const std::string_view name) {
            auto c = Client{};
            c.name = std::string{name};
            c.id = idOf(name);
            c.authToken = bytes2hex(generateToken());
            c.ch = std::make_shared<Channel>(server.ex, 128);
            run(server.shared.addAuthToken(c.id, hashToken(hex2bytes(c.authToken))));
            return c;
        };
        auto anna = makeClient("anna");
        auto boris = makeClient("boris");
        auto clara = makeClient("clara");
        annaToken = anna.authToken;
        borisToken = boris.authToken;
        claraToken = clara.authToken;

        const auto send = [&](Client& c, const auto& payload) {
            using Method = std::decay_t<decltype(payload)>;
            auto msg = Message{};
            msg.set_method(std::string{methodName<Method>()});
            msg.set_payload(payload.SerializeAsString());
            run(dispatchMessage(server, c.ch, c.session, std::move(msg)));
        };

        // Befriend via store API
        run([&]() -> task<> {
            co_await exec::reschedule_coroutine_on(server.shared.sch);
            REQUIRE(server.shared.store.makeFriends(anna.id, boris.id));
            REQUIRE(server.shared.store.makeFriends(anna.id, clara.id));
            REQUIRE(server.shared.store.makeFriends(boris.id, clara.id));
        }());

        send(anna, makeAuthRequest(anna));
        send(boris, makeAuthRequest(boris));
        send(clara, makeAuthRequest(clara));
        send(anna, makePartyInvite(anna.id, boris.id));
        send(boris, makePartyInviteReply(anna.id, boris.id, PartyInviteState::INVITE_ACCEPTED));
        send(anna, makePartyInvite(anna.id, clara.id));
        send(clara, makePartyInviteReply(anna.id, clara.id, PartyInviteState::INVITE_ACCEPTED));
        send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        send(clara, makeReadyCheck(clara.id, ReadyCheckState::ACCEPTED));
        run(server.deals.on_empty());

        const auto table = tableByPlayer(server, anna.id);
        REQUIRE(table);
        gameId = table->gameId;
        turnId = table->whoseTurnPlayerId;
        handBefore = table->player(turnId).hand;

        run(server.shutdown());
    }

    // Reopen DB: live_state row must exist with stop_event_id matching loaded eventId
    auto raw = std::string{};
    auto loadedEventId = std::int64_t{};
    {
        auto reloaded = GameStore{dbPath};
        REQUIRE(reloaded.loadedLiveState.has_value());
        raw = *reloaded.loadedLiveState;
        loadedEventId = reloaded.eventId;

        auto parsed = LiveState{};
        REQUIRE(parsed.ParseFromString(raw));
        CHECK(parsed.format() == LiveStateFormat);
        CHECK(parsed.stop_event_id() == loadedEventId);
        CHECK(parsed.tables_size() == 1);
        CHECK((nowInSec() - parsed.saved_at()) <= LiveStateMaxAgeSec);

        // Clearing and flushing removes the row permanently (at-most-once)
        reloaded.clearLiveState();
        REQUIRE(reloaded.flush());
    }
    {
        auto reopened = GameStore{dbPath};
        CHECK_FALSE(reopened.loadedLiveState.has_value());
    }

    // Restore into a fresh server backed by the same DB
    {
        auto parsed = LiveState{};
        REQUIRE(parsed.ParseFromString(raw));

        auto pool = execpools::asio_thread_pool{1};
        auto server = Server{pool.get_executor(), GameStore{dbPath}};
        server.dealPause = 0ms;
        server.clockRules.turn = 0ms;
        const auto restored
            = std::get<0>(*stdx::sync_wait(stdx::starts_on(pool.get_scheduler(), server.restoreLiveState(parsed))));
        CHECK(restored.tables == 1);
        CHECK(restored.games == 1);
        CHECK(restored.dropped == 0);

        const auto table = tableByPlayer(server, idOf("anna"));
        REQUIRE(table);
        CHECK(table->gameId == gameId);
        CHECK(table->whoseTurnPlayerId == turnId);
        CHECK(table->player(turnId).hand == handBefore);
        stdx::sync_wait(stdx::starts_on(pool.get_scheduler(), server.shutdown()));
    }
}

TEST_CASE("party lobby with bots survives handoff", "[handoff]")
{
    auto src = TestServer{};
    addUser(src.server.shared.store.data, "anna");
    auto& anna = src.auth("anna");
    src.send(anna, makeFrom<AddBot>(anna.id));
    src.send(anna, makeFrom<AddBot>(anna.id));
    const auto table = src.tableOf("anna");
    REQUIRE(table);
    REQUIRE(table->kind == PartyKind::PARTY);
    REQUIRE(table->stage == GameStage::UNKNOWN);
    REQUIRE(table->players.size() == 3);
    CHECK(shouldSaveTable(*table));

    const auto snap = runValue(src, src.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    REQUIRE(snap->tables_size() == 1);
    CHECK(snap->tables(0).bot_count() == 2);

    auto dst = TestServer{};
    copyStoreInto(dst, src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
    CHECK(restored.tables == 1);
    CHECK(restored.games == 0);
    CHECK(restored.dropped == 0);

    auto& a2 = reconnectClient(dst, "anna");
    const auto auth = received<AuthResponse>(a2);
    REQUIRE(auth.size() == 1);
    CHECK(auth.front().stage() == GameStage::UNKNOWN);
    CHECK(auth.front().kind() == PartyKind::PARTY);
    CHECK(auth.front().players_size() == 3);
    const auto dstTable = dst.tableOf("anna");
    REQUIRE(dstTable);
    CHECK(dstTable->players.size() == 3);
    CHECK(dstTable->stage == GameStage::UNKNOWN);
    dst.run(dst.server.shutdown());
}

TEST_CASE("bot turns stay held until all restored humans return", "[handoff]")
{
    // The server stops at the turn of the bot: at the turn of a human the bot has nothing to do whoever is back
    const auto stopped = stopAtBotTurn("anna", [](TestServer& src) {
        addUsersAndBefriend(src.server.shared.store.data, {"anna", "boris"});
        auto& anna = src.auth("anna");
        auto& boris = src.auth("boris");
        src.join(anna, boris);
        src.send(anna, makeFrom<AddBot>(anna.id));
        src.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        src.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    });
    REQUIRE(stopped.src);

    auto dst = TestServer{};
    copyStoreInto(dst, *stopped.src);
    const auto restored = runValue(dst, dst.server.restoreLiveState(stopped.snap));
    REQUIRE(restored.tables == 1);
    REQUIRE(restored.games == 1);
    const auto dstTable = dst.tableOf("anna");
    REQUIRE(dstTable);
    CHECK(stopped.isAt(*dstTable));

    // one of the two humans is back: the bot waits for the other one
    reconnectClient(dst, "anna");
    CHECK(dstTable->hasAwaitingReturn());
    dst.run(dst.server.deals.on_empty());
    CHECK(stopped.isAt(*dstTable));

    // the other one is back: the bot makes its move
    reconnectClient(dst, "boris");
    CHECK_FALSE(dstTable->hasAwaitingReturn());
    dst.run(dst.server.deals.on_empty());
    CHECK_FALSE(stopped.isAt(*dstTable));
    CHECK(dstTable->gameId == stopped.gameId);
    CHECK(dstTable->stage != GameStage::UNKNOWN);
    dst.run(dst.server.shutdown());
}

// A practice game keeps the totals of its players, the bots among them, and kept them after it was over: the check of
// the snapshot then met players who weren't at the table anymore and dropped the table, with whatever the players who
// had stayed at it did next
TEST_CASE("a table is handed off after its practice game is over", "[handoff]")
{
    SECTION("the host leaves the bots and plays with friends at the same table")
    {
        auto src = TestServer{};
        addUsersAndBefriend(src.server.shared.store.data, {"anna", "boris", "clara"});
        auto& anna = src.auth("anna");
        src.send(anna, makeFrom<AddBot>(anna.id));
        src.send(anna, makeFrom<AddBot>(anna.id));
        src.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        src.run(src.server.deals.on_empty());
        const auto table = src.tableOf("anna");
        REQUIRE(table);
        REQUIRE(table->kind == PartyKind::PRACTICE);
        REQUIRE(table->stage != GameStage::UNKNOWN);
        REQUIRE(std::size(table->practiceUserGames) == 3);

        // the game is over for the one who leaves it, and the bots go with it: the table is the player's, alone
        src.leaveParty(anna);
        REQUIRE(src.tableOf("anna") == table);
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(table->stage == GameStage::UNKNOWN);
        REQUIRE(std::size(table->players) == 1);
        CHECK(std::empty(table->practiceUserGames));

        auto& boris = src.auth("boris");
        auto& clara = src.auth("clara");
        src.join(anna, boris);
        src.join(anna, clara);
        src.readyCheck({&anna, &boris, &clara});
        REQUIRE(src.tableOf("boris") == table);
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(table->stage == GameStage::BIDDING);
        const auto gameId = table->gameId;
        const auto turnId = PlayerId{table->whoseTurnId()};

        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        REQUIRE(snap->tables_size() == 1);
        auto dst = TestServer{};
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        CHECK(restored.dropped == 0);
        REQUIRE(restored.tables == 1);
        REQUIRE(restored.games == 1);
        for (const auto* name : {"anna", "boris", "clara"}) { reconnectClient(dst, name); }
        const auto dstTable = dst.tableOf("anna");
        REQUIRE(dstTable);
        CHECK(dstTable->gameId == gameId);
        REQUIRE(dstTable->whoseTurnId() == turnId);
        dst.bid(*dstTable, PREF_PASS);
        CHECK(dstTable->player(turnId).bid == PREF_PASS);
        dst.run(dst.server.shutdown());
    }

    SECTION("one of two humans leaves the practice game: the other one stays with the bot")
    {
        auto src = TestServer{};
        addUsersAndBefriend(src.server.shared.store.data, {"anna", "boris"});
        auto& anna = src.auth("anna");
        auto& boris = src.auth("boris");
        src.join(anna, boris);
        src.send(anna, makeFrom<AddBot>(anna.id));
        src.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
        src.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
        src.run(src.server.deals.on_empty());
        const auto table = src.tableOf("anna");
        REQUIRE(table);
        REQUIRE(table->kind == PartyKind::PRACTICE);
        REQUIRE(table->stage != GameStage::UNKNOWN);
        REQUIRE(table->practiceUserGames.contains(boris.id));

        src.leaveParty(boris);
        src.run(src.server.deals.on_empty());
        REQUIRE(src.tableOf("anna") == table);
        REQUIRE(src.tableOf("boris") != table);
        REQUIRE(table->kind == PartyKind::PARTY);
        REQUIRE(table->stage == GameStage::UNKNOWN);
        REQUIRE(std::size(table->players) == 2);
        CHECK(std::empty(table->practiceUserGames));

        const auto snap = runValue(src, src.server.freezeAndSnapshot());
        REQUIRE(snap.has_value());
        REQUIRE(snap->tables_size() == 1);
        auto dst = TestServer{};
        copyStoreInto(dst, src);
        const auto restored = runValue(dst, dst.server.restoreLiveState(*snap));
        CHECK(restored.dropped == 0);
        REQUIRE(restored.tables == 1);
        CHECK(restored.games == 0);
        auto& again = reconnectClient(dst, "anna");
        const auto auth = received<AuthResponse>(again);
        REQUIRE(std::size(auth) == 1);
        CHECK(auth.front().kind() == PartyKind::PARTY);
        CHECK(auth.front().players_size() == 2);
        dst.run(dst.server.shutdown());
    }
}

// The card of the talon that leads a trick of an all-pass deal is `talon.current` and is still in `talon.cards`: the
// check of the snapshot once counted it twice and dropped every game stopped in one of those two tricks
TEST_CASE("an all-pass deal is handed off before each of its moves", "[handoff]")
{
    const auto four = GENERATE(false, true);
    auto played = playHandedOff(
        four,
        Script{
            .kindOf = [](std::int32_t) { return DealKind::AllPass; },
            .handsOffBefore = [](std::int32_t, int) { return true; },
            .deals = 1,
        });
    CHECK(played.deals == 1);
    CHECK(played.moves == 3 + TotalTricksPerDeal * static_cast<int>(NumberOfPlayers));
    CHECK(played.handedOff.handoffs == played.moves);
    // the second deal is dealt, on the server that took the last move
    CHECK(played.handedOff.table->dealId == 2);
    CHECK(played.handedOff.table->stage == GameStage::BIDDING);
    played.reference.test->run(played.reference.test->server.shutdown());
    played.handedOff.test->run(played.handedOff.test->server.shutdown());
}

// The proposals about the tricks that are left: who has proposed how many, what was proposed before, who has yet to
// answer, and that a side isn't to be asked again in the deal. A server that takes the table over has all of it, and
// tells the proposal that waits for an answer to the players as they come back.
TEST_CASE("a deal with proposals is handed off before each of its moves", "[handoff]")
{
    // three bids, the talon, two answers of the defenders and how the deal is played: then the proposals
    static constexpr auto FirstProposal = 7;
    const auto four = GENERATE(false, true);
    const auto kind = GENERATE(DealKind::Settled, DealKind::Refused);
    CAPTURE(four, kind == DealKind::Settled);
    auto pending = std::vector<MakeOffer>{}; // the proposal the table had before each move with one
    // the moves before which the declarer, and the defenders, weren't to propose anymore
    auto declarerBlocked = 0;
    auto defendersBlocked = 0;
    auto played = playHandedOff(
        four,
        Script{
            .kindOf = [kind](std::int32_t) { return kind; },
            .handsOffBefore = [](std::int32_t, int) { return true; },
            .deals = 1,
            .beforeMove =
                [&](const auto& game, const std::int32_t dealId, const int move) {
                    const auto& table = *game.table;
                    if (dealId != 1 or table.stage != GameStage::PLAYING) { return; }
                    declarerBlocked += static_cast<int>(table.declarerOffersBlocked);
                    defendersBlocked += static_cast<int>(table.defenderOffersBlocked);
                    auto seated = table.players | rv::values;
                    const auto requester = rng::find(seated, Offer::OFFER_REQUESTED, &Player::offer);
                    if (requester == rng::end(seated)) {
                        CHECK(table.pendingOfferId == 0);
                        return;
                    }
                    INFO("move: " << move << ", proposal of: " << requester->id);
                    REQUIRE(table.pendingOfferId != 0);
                    // Every player who has come back to the server is told the proposal that waits, once: a
                    // first one as asked, one that answers another with its own count as such
                    for (const auto& name : game.names) {
                        const auto told = received<MakeOffer>(game.test->clientOf(idOf(name)));
                        REQUIRE(std::size(told) == 1);
                        const auto& waiting = told.front();
                        CHECK(waiting.reconnect_snapshot());
                        CHECK(
                            waiting.offer()
                            == (table.counteredOffer ? Offer::OFFER_COUNTERED : Offer::OFFER_REQUESTED));
                        CHECK(waiting.player_id() == requester->id);
                        CHECK(waiting.tricks() == requester->offerTricks);
                        CHECK(waiting.proposal_id() == table.pendingOfferId);
                        CHECK(waiting.offered_tricks_mask() == table.offeredTricksMask);
                    }
                    auto proposal = makeFrom<MakeOffer>(requester->id);
                    proposal.set_tricks(requester->offerTricks);
                    proposal.set_proposal_id(table.pendingOfferId);
                    proposal.set_offered_tricks_mask(table.offeredTricksMask);
                    pending.push_back(std::move(proposal));
                },
        });
    CHECK(played.deals == 1);
    CHECK(played.handedOff.handoffs == played.moves);
    // the second deal is dealt, on the server that took the last move
    CHECK(played.handedOff.table->dealId == 2);
    CHECK(played.handedOff.table->stage == GameStage::BIDDING);
    const auto bit = [](const int tricks) { return 1u << static_cast<unsigned>(tricks); };
    if (kind == DealKind::Settled) {
        // the declarer proposes all ten, the defender nine, the declarer eight, and the defender accepts
        CHECK(played.moves == FirstProposal + 4);
        REQUIRE(std::size(pending) == 3);
        CHECK(pending[0].tricks() == TotalTricksPerDeal);
        CHECK(pending[1].tricks() == TotalTricksPerDeal - 1);
        CHECK(pending[2].tricks() == TotalTricksPerDeal - 2);
        CHECK(pending[0].player_id() == pending[2].player_id());
        CHECK(pending[0].player_id() != pending[1].player_id());
        CHECK(pending[0].proposal_id() < pending[1].proposal_id());
        CHECK(pending[1].proposal_id() < pending[2].proposal_id());
        CHECK(pending[0].offered_tricks_mask() == bit(TotalTricksPerDeal));
        CHECK(
            pending[2].offered_tricks_mask()
            == (bit(TotalTricksPerDeal) | bit(TotalTricksPerDeal - 1) | bit(TotalTricksPerDeal - 2)));
        CHECK(declarerBlocked == 0);
        CHECK(defendersBlocked == 0);
    } else {
        // The declarer proposes and the defender refuses for the deal; the declarer plays a card; the defender
        // proposes and the declarer refuses for the deal; the other twenty-nine cards are played
        static constexpr auto Cards = TotalTricksPerDeal * static_cast<int>(NumberOfPlayers);
        CHECK(played.moves == FirstProposal + 4 + Cards);
        REQUIRE(std::size(pending) == 2);
        CHECK(pending[0].tricks() == TotalTricksPerDeal);
        CHECK(pending[1].tricks() == TotalTricksPerDeal - 3);
        CHECK(pending[0].player_id() != pending[1].player_id());
        CHECK(pending[0].proposal_id() < pending[1].proposal_id());
        CHECK(declarerBlocked == 2 + Cards);
        CHECK(defendersBlocked == Cards - 1);
    }
    // what the players were told of the deal is the same on both servers
    for (const auto& name : played.reference.names) {
        INFO(name);
        const auto expected = received<DealFinished>(played.reference.test->clientOf(idOf(name)));
        const auto actual = received<DealFinished>(played.handedOff.test->clientOf(idOf(name)));
        REQUIRE_FALSE(std::empty(expected));
        REQUIRE_FALSE(std::empty(actual));
        CHECK(bytesOf(actual.back()) == bytesOf(expected.back()));
    }
    played.reference.test->run(played.reference.test->server.shutdown());
    played.handedOff.test->run(played.handedOff.test->server.shutdown());
}

// Every kind of deal the script has, each stopped before each of its moves; then the rest of the game, stopped before
// the first move of every deal and before one more of its moves. The game ends as the one that was never stopped, and
// the friends who played it can start another one on a server that took their table over after it.
TEST_CASE("a game handed off before its moves ends as the one that is not", "[handoff]")
{
    static constexpr auto Kinds = std::array{
        DealKind::SixSpades, DealKind::AllPass, DealKind::SevenSpades, DealKind::EightSpades, DealKind::SixSpades};
    const auto four = GENERATE(false, true);
    auto played = playHandedOff(
        four,
        Script{
            // five kinds in turn: every player declares each of them, with three players and with four
            .kindOf
            = [](const std::int32_t dealId) { return Kinds[static_cast<std::size_t>(dealId - 1) % std::size(Kinds)]; },
            .handsOffBefore =
                [](const std::int32_t dealId, const int move) {
                    return std::cmp_less_equal(dealId, std::size(Kinds)) or move == 0 or move == (dealId * 7) % 30;
                },
            .deals = 0,
        });
    auto& reference = played.reference;
    auto& handedOff = played.handedOff;
    INFO(
        "four players: "
        << four
        << ", deals: "
        << played.deals
        << ", moves: "
        << played.moves
        << ", handoffs: "
        << handedOff.handoffs);
    CHECK(played.deals > static_cast<std::int32_t>(std::size(Kinds)));
    CHECK(handedOff.handoffs > played.deals);
    REQUIRE(reference.table->stage == GameStage::UNKNOWN);
    REQUIRE(handedOff.table->stage == GameStage::UNKNOWN);
    for (const auto& name : reference.names) {
        INFO(name);
        const auto id = idOf(name);
        const auto* expected = reference.test->server.shared.store.currentSeasonGame(id, played.gameId);
        const auto* actual = handedOff.test->server.shared.store.currentSeasonGame(id, played.gameId);
        REQUIRE(expected != nullptr);
        REQUIRE(actual != nullptr);
        CHECK(actual->pool() == expected->pool());
        CHECK(actual->dump() == expected->dump());
        CHECK(actual->whists() == expected->whists());
        CHECK(actual->mmr() == expected->mmr());
        // what the players were told of the last deal
        const auto expectedFinished = received<DealFinished>(reference.test->clientOf(id));
        const auto actualFinished = received<DealFinished>(handedOff.test->clientOf(id));
        REQUIRE_FALSE(std::empty(expectedFinished));
        REQUIRE_FALSE(std::empty(actualFinished));
        CHECK(bytesOf(actualFinished.back()) == bytesOf(expectedFinished.back()));
    }

    // The game is over and its table is a party again: it is handed off as one, and the next game is another one
    handOff(handedOff);
    auto& test = *handedOff.test;
    const auto table = handedOff.table;
    REQUIRE(table->stage == GameStage::UNKNOWN);
    auto clients = std::vector<Client*>{};
    for (const auto& name : handedOff.names) { clients.push_back(&test.clientOf(idOf(name))); }
    test.readyCheck(clients);
    CHECK(table->stage == GameStage::BIDDING);
    CHECK(table->gameId > played.gameId);
    CHECK(table->dealId == 1);
    reference.test->run(reference.test->server.shutdown());
    test.run(test.server.shutdown());
}

// A match is one game, with what is at stake in it: the places of the season. Its servers are replaced as those of a
// game of friends are, and it ends as the match that was never stopped: the same scores and the same MMR for every
// player. It stays the match that is played all along (nobody is seated at it, even when a seat opens), and when it is
// over its players are told to leave it, as on a server that was never stopped.
TEST_CASE("a match handed off before its moves ends as the one that is not", "[handoff]")
{
    static constexpr auto Kinds
        = std::array{DealKind::SixSpades, DealKind::AllPass, DealKind::SevenSpades, DealKind::EightSpades};
    auto played = playHandedOff(
        false,
        Script{
            .kindOf
            = [](const std::int32_t dealId) { return Kinds[static_cast<std::size_t>(dealId - 1) % std::size(Kinds)]; },
            // before the first move of every deal, and before one more of them
            .handsOffBefore
            = [](const std::int32_t dealId, const int move) { return move == 0 or move == (dealId * 5) % 20; },
            .deals = 0,
            .beforeMove =
                [](const auto& game, std::int32_t, int) {
                    // whichever server has it: the match that is played, in its game
                    const auto& table = *game.table;
                    REQUIRE(table.kind == PartyKind::MATCH);
                    REQUIRE(table.isMatchPlayed);
                    const auto lobby = game.test->server.shared.lobbies->find(table.id);
                    REQUIRE(lobby);
                    REQUIRE(lobby->kind == PartyKind::MATCH);
                    REQUIRE(lobby->isPlayed);
                    REQUIRE(lobby->inGame);
                },
        },
        PartyKind::MATCH);
    auto& reference = played.reference;
    auto& handedOff = played.handedOff;
    INFO("deals: " << played.deals << ", moves: " << played.moves << ", handoffs: " << handedOff.handoffs);
    CHECK(handedOff.handoffs > played.deals);
    REQUIRE(reference.table->stage == GameStage::UNKNOWN);
    REQUIRE(handedOff.table->stage == GameStage::UNKNOWN);
    auto anyMmr = false;
    for (const auto& name : reference.names) {
        INFO(name);
        const auto id = idOf(name);
        const auto* expected = reference.test->server.shared.store.currentSeasonGame(id, played.gameId);
        const auto* actual = handedOff.test->server.shared.store.currentSeasonGame(id, played.gameId);
        REQUIRE(expected != nullptr);
        REQUIRE(actual != nullptr);
        CHECK(actual->pool() == expected->pool());
        CHECK(actual->dump() == expected->dump());
        CHECK(actual->whists() == expected->whists());
        CHECK(actual->mmr() == expected->mmr());
        anyMmr = anyMmr or actual->mmr() != 0;
        // and of the season, which the match is played for
        CHECK(
            handedOff.test->server.shared.store.currentSeasonMmr(id)
            == reference.test->server.shared.store.currentSeasonMmr(id));
        // the match is over: each of its players is told to leave it, once, on both servers
        CHECK(std::size(received<LeaveParty>(reference.test->clientOf(id))) == 1);
        CHECK(std::size(received<LeaveParty>(handedOff.test->clientOf(id))) == 1);
    }
    CHECK(anyMmr); // the game was for something
    auto& test = *handedOff.test;
    const auto table = handedOff.table;
    CHECK(table->isMatchPlayed);

    // A match that is over isn't handed off: a server that stops now saves nothing of it, and the players who come
    // to the next one are in the lobby, each at a table of their own, with what the match gave them
    const auto snap = runValue(test, test.server.freezeAndSnapshot());
    REQUIRE(snap.has_value());
    CHECK(snap->tables_size() == 0);
    auto next = TestServer{};
    copyStoreInto(next, test);
    const auto restored = runValue(next, next.server.restoreLiveState(*snap));
    CHECK(restored.tables == 0);
    CHECK(restored.dropped == 0);
    auto tables = std::set<TableId>{};
    for (const auto& name : handedOff.names) {
        INFO(name);
        auto& client = reconnectClient(next, name);
        const auto own = next.tableOf(name);
        REQUIRE(own);
        CHECK(own->kind == PartyKind::PARTY);
        CHECK(std::size(own->players) == 1);
        CHECK(own->stage == GameStage::UNKNOWN);
        tables.insert(own->id);
        const auto auth = received<AuthResponse>(client);
        REQUIRE(std::size(auth) == 1);
        CHECK(auth.front().stage() == GameStage::UNKNOWN);
        const auto* game = next.server.shared.store.currentSeasonGame(idOf(name), played.gameId);
        const auto* expected = reference.test->server.shared.store.currentSeasonGame(idOf(name), played.gameId);
        REQUIRE(game != nullptr);
        CHECK(game->mmr() == expected->mmr());
    }
    CHECK(std::size(tables) == std::size(handedOff.names));
    reference.test->run(reference.test->server.shutdown());
    next.run(next.server.shutdown());
}

} // namespace pref
