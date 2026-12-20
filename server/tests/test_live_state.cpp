// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Oleksandr Kozlov

#include "harness.hpp"
#include "live_state.hpp"

#include <catch2/catch_test_macros.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pref {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] auto allCards32() -> std::vector<std::string>
{
    static constexpr auto ranks = std::array<std::string_view, 8>{
        PREF_SEVEN, PREF_EIGHT, PREF_NINE, PREF_TEN, PREF_JACK, PREF_QUEEN, PREF_KING, PREF_ACE};
    static constexpr auto suits = std::array<std::string_view, 4>{PREF_SPADES, PREF_CLUBS, PREF_DIAMONDS, PREF_HEARTS};
    auto result = std::vector<std::string>{};
    result.reserve(32);
    for (const auto suit : suits) {
        for (const auto rank : ranks) { result.push_back(fmt::format("{}{}{}", rank, PREF_OF_, suit)); }
    }
    return result;
}

auto dealFixtureCards(Table& table, const std::vector<std::string>& ids, const std::size_t handSize = 10) -> void
{
    const auto cards = allCards32();
    auto idx = 0uz;
    for (auto i = 0uz; i < NumberOfPlayers; ++i) {
        auto& p = table.player(ids[i]);
        p.hand.clear();
        for (auto j = 0uz; j < handSize; ++j) { p.hand.insert(cards[idx++]); }
    }
    table.talon.clear();
    table.talon.cards = {cards[30], cards[31]};
}

[[nodiscard]] auto serializeDeterministic(const LiveTable& live) -> std::string
{
    auto out = std::string{};
    auto stream = google::protobuf::io::StringOutputStream{&out};
    auto coded = google::protobuf::io::CodedOutputStream{&stream};
    coded.SetSerializationDeterministic(true);
    REQUIRE(live.SerializeToCodedStream(&coded));
    return out;
}

auto roundTripCheck(Table& src, const std::uint32_t botCount, GameStore* store = nullptr, const std::int64_t nowSec = 0)
    -> LiveTable
{
    const auto now = std::chrono::steady_clock::now();
    const auto saved = saveTable(src, botCount, now);
    REQUIRE(saved.has_value());

    const auto bytes = serializeDeterministic(*saved);
    auto parsed = LiveTable{};
    REQUIRE(parsed.ParseFromString(bytes));

    const auto valid = validateLiveTable(parsed, store, nowSec);
    INFO((valid.has_value() ? std::string{} : valid.error()));
    REQUIRE(valid.has_value());

    auto dstTest = TestServer{};
    auto dst = dstTest.server.shared.makeTable(src.id);
    loadTable(*dst, parsed, now);

    const auto resaved = saveTable(*dst, botCount, now);
    REQUIRE(resaved.has_value());
    CHECK(serializeDeterministic(*resaved) == bytes);
    return parsed;
}

auto addUsers(GameData& data, const std::initializer_list<std::string_view> names) -> void
{
    for (const auto name : names) { addUser(data, name); }
}

auto startRankedThreePlayer(TestServer& test) -> std::tuple<TablePtr, std::vector<std::string>>
{
    auto& data = test.server.shared.store.data;
    addUsers(data, {"anna", "boris", "clara"});
    befriend(data, {"anna", "boris", "clara"});
    auto& anna = test.auth("anna");
    auto& boris = test.auth("boris");
    auto& clara = test.auth("clara");
    test.join(anna, boris);
    test.join(anna, clara);
    test.send(anna, makeReadyCheck(anna.id, ReadyCheckState::REQUESTED));
    test.send(boris, makeReadyCheck(boris.id, ReadyCheckState::ACCEPTED));
    test.send(clara, makeReadyCheck(clara.id, ReadyCheckState::ACCEPTED));
    test.run(test.server.deals.on_empty());
    const auto table = test.tableOf("anna");
    REQUIRE(table);
    REQUIRE(table->phase() == TablePhase::Game);
    return {table, table->tableOrder};
}

} // namespace

TEST_CASE("shouldSaveTable filters transient tables", "[live_state]")
{
    auto test = TestServer{};
    auto& data = test.server.shared.store.data;
    addUsers(data, {"anna", "boris"});
    befriend(data, {"anna", "boris"});

    auto& anna = test.auth("anna");
    const auto solo = test.tableOf("anna");
    REQUIRE(solo);
    CHECK_FALSE(shouldSaveTable(*solo));

    solo->kind = PartyKind::MATCH;
    CHECK_FALSE(shouldSaveTable(*solo));
    solo->kind = PartyKind::PARTY;

    auto& boris = test.auth("boris");
    test.join(anna, boris);
    CHECK(shouldSaveTable(*solo));

    solo->isClosed = true;
    CHECK_FALSE(shouldSaveTable(*solo));
}

TEST_CASE("saveTable rejects tables with in-flight flags", "[live_state]")
{
    auto test = TestServer{};
    auto [table, ids] = startRankedThreePlayer(test);
    const auto now = std::chrono::steady_clock::now();

    const auto expectRejected = [&](bool& flag, const std::string_view name) {
        INFO(name);
        flag = true;
        CHECK_FALSE(saveTable(*table, 0, now).has_value());
        flag = false;
    };
    expectRejected(table->isClosed, "isClosed");
    expectRejected(table->isGameStarting, "isGameStarting");
    expectRejected(table->isGameFinishing, "isGameFinishing");
    expectRejected(table->offerPublishing, "offerPublishing");
    expectRejected(table->practiceOfferBusy, "practiceOfferBusy");
    expectRejected(table->isAddingBot, "isAddingBot");
    expectRejected(table->turnClock.isActing, "turnClock.isActing");
    CHECK(saveTable(*table, 0, now).has_value());
}

TEST_CASE("live_state round-trips every deal stage", "[live_state]")
{
    SECTION("lobby party with multiple humans")
    {
        auto test = TestServer{};
        auto& data = test.server.shared.store.data;
        addUsers(data, {"anna", "boris"});
        befriend(data, {"anna", "boris"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        test.join(anna, boris);
        const auto table = test.tableOf("anna");
        table->lastPartyMessageId = 42;
        const auto live = roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
        CHECK(live.last_party_message_id() == 42);
    }

    SECTION("BIDDING")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::BIDDING;
        table->whoseTurnPlayerId = ids[0];
        table->player(ids[1]).bid = "6♠";
        table->dealRecord.bids.emplace_back(ids[1], "6♠");
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("TALON_PICKING")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::TALON_PICKING;
        table->whoseTurnPlayerId = ids[0];
        table->player(ids[0]).bid = "6♠";
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        dealFixtureCards(*table, ids, 10);
        // Server copies talon cards into declarer's hand during TALON_PICKING
        table->player(ids[0]).hand.insert(table->talon.cards[0]);
        table->player(ids[0]).hand.insert(table->talon.cards[1]);
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("WITHOUT_TALON")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::WITHOUT_TALON;
        table->whoseTurnPlayerId = ids[0];
        table->player(ids[0]).bid = PREF_MISER_WT;
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        dealFixtureCards(*table, ids, 10);
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("WHISTING")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::WHISTING;
        table->whoseTurnPlayerId = ids[1];
        table->player(ids[0]).bid = "6♠";
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        table->player(ids[2]).whistingChoice = PREF_WHIST;
        table->trump = PREF_SPADES;
        dealFixtureCards(*table, ids, 10);
        table->talon.discardedCards = table->talon.cards;
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("HOW_TO_PLAY")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::HOW_TO_PLAY;
        table->whoseTurnPlayerId = ids[1];
        table->player(ids[0]).bid = "6♠";
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        table->player(ids[1]).whistingChoice = PREF_WHIST;
        table->player(ids[2]).whistingChoice = PREF_PASS;
        table->trump = PREF_SPADES;
        dealFixtureCards(*table, ids, 10);
        table->talon.discardedCards = table->talon.cards;
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("PLAYING contract mid-trick and after completed trick")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::PLAYING;
        table->whoseTurnPlayerId = ids[1];
        table->player(ids[0]).bid = "6♠";
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        table->player(ids[1]).whistingChoice = PREF_WHIST;
        table->player(ids[2]).whistingChoice = PREF_PASS;
        table->player(ids[1]).howToPlayChoice = PREF_OPENLY;
        table->trump = PREF_SPADES;
        dealFixtureCards(*table, ids, 10);
        table->talon.discardedCards = table->talon.cards;

        // Complete trick 1
        auto entry = DealTrickEntry{.plays = {}, .winnerPlayerId = ids[0]};
        for (const auto& id : ids) {
            const auto card = *table->player(id).hand.begin();
            table->player(id).hand.erase(card);
            table->player(id).playedCards.push_back(card);
            entry.plays.push_back(DealTrickCardEntry{.playerId = id, .card = card});
            table->lastTrick.push_back(card);
        }
        table->player(ids[0]).tricksTaken = 1;
        table->trickHistory.push_back(std::move(entry));

        // Play 1 card into trick 2
        const auto c2 = *table->player(ids[0]).hand.begin();
        table->player(ids[0]).hand.erase(c2);
        table->player(ids[0]).playedCards.push_back(c2);
        table->trick.push_back(PlayedCard{.playerId = ids[0], .name = c2});

        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("PLAYING miser")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->stage = GameStage::PLAYING;
        table->whoseTurnPlayerId = ids[0];
        table->player(ids[0]).bid = PREF_MISER;
        table->player(ids[1]).bid = PREF_PASS;
        table->player(ids[2]).bid = PREF_PASS;
        table->isDeclarerFirstMiserTurn = true;
        dealFixtureCards(*table, ids, 10);
        table->talon.discardedCards = table->talon.cards;
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    // Reached by play, not built by hand: the card of the talon that leads a trick is `talon.current` and stays in
    // `talon.cards` until the trick is taken, which a fixture of this test once had otherwise (and the check with it)
    SECTION("PLAYING all-pass deal, before every card of its first three tricks")
    {
        const auto four = GENERATE(false, true);
        auto test = TestServer{};
        auto& data = test.server.shared.store.data;
        addUsers(data, {"anna", "boris", "clara", "dmitri"});
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        const auto clients
            = four ? test.party({"anna", "boris", "clara", "dmitri"}) : test.party({"anna", "boris", "clara"});
        const auto table = test.tableOf("anna");
        REQUIRE(table);
        test.readyCheck(clients);
        REQUIRE(table->stage == GameStage::BIDDING);
        for (auto i = 0uz; i < NumberOfPlayers; ++i) { test.bid(*table, PREF_PASS); }
        REQUIRE(table->stage == GameStage::PLAYING);
        REQUIRE(table->passGame.now);
        const auto talon = table->talon.cards;
        REQUIRE(std::size(talon) == 2);
        for (auto played = 0uz; played <= 3 * NumberOfPlayers; ++played) {
            INFO("four players: " << four << ", cards played: " << played);
            const auto trick = played / NumberOfPlayers;
            const auto live = roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
            CHECK(live.talon().open() == trick);
            CHECK(live.talon().current() == (trick < std::size(talon) ? talon[trick] : CardName{}));
            CHECK(static_cast<std::size_t>(live.trick_history_size()) == trick);
            // a trick the talon led has its card too, which is then nowhere else
            for (auto i = 0uz; i < std::min(trick, std::size(talon)); ++i) {
                const auto& plays = live.trick_history(static_cast<int>(i)).plays();
                CHECK(static_cast<std::size_t>(plays.size()) == NumberOfPlayers + 1);
                CHECK(rng::count(plays, talon[i], &LivePlayedCard::name) == 1);
            }
            test.playCard(*table);
        }
    }

    SECTION("betweenDeals with score sheet and lastDealMmr")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        table->betweenDeals = true;
        table->whoseTurnPlayerId.clear();
        table->scoreSheet[ids[0]].pool = {2};
        table->scoreSheet[ids[1]].dump = {4};
        table->scoreSheet[ids[1]].whists[ids[0]] = {8};
        table->lastDealScoreSheet = table->scoreSheet;
        table->lastDealMmr[ids[0]] = 12;
        table->lastDealMmr[ids[1]] = -12;
        roundTripCheck(*table, 0, &test.server.shared.store, nowInSec());
    }

    SECTION("paused game with lockout and turn clock bonus")
    {
        auto test = TestServer{};
        auto [table, ids] = startRankedThreePlayer(test);
        const auto now = std::chrono::steady_clock::now();
        table->pause.id = 1;
        table->pause.by = ids[0];
        table->pause.count = 1;
        table->pause.used[ids[0]] = 1;
        table->pause.played = 45s;
        table->pause.runningSince = now - 10s;
        table->pause.opponentsMayResumeAt = now + 20s;
        table->turnClock.playerId = ids[1];
        table->turnClock.turnLeft = 10s;
        table->turnClock.bonusLeft[ids[0]] = 300s;
        table->turnClock.bonusLeft[ids[1]] = 250s;
        table->turnClock.bonusLeft[ids[2]] = 290s;
        table->turnClock.since = now - 5s;

        const auto saved = saveTable(*table, 0, now);
        REQUIRE(saved.has_value());
        CHECK(saved->pause().id() == 1);
        CHECK(saved->pause().by() == ids[0]);
        CHECK(saved->pause().played_ms() == 45000);
        CHECK(saved->pause().lockout_left_ms() == 20000);
        CHECK(saved->turn_clock().player_id() == ids[1]);
        CHECK(saved->turn_clock().turn_left_ms() == 5000);
        CHECK(saved->turn_clock().bonus_left_ms().at(ids[1]) == 250000);

        auto dstTest = TestServer{};
        auto dst = dstTest.server.shared.makeTable(table->id);
        loadTable(*dst, *saved, now);
        CHECK(dst->pause.isPaused());
        CHECK(dst->pause.opponentsMayResumeAt == now + 20s);
        CHECK(dst->turnClock.turnLeft == 5s);
        CHECK(dst->turnClock.bonusOf(ids[1]) == 250s);
    }

    SECTION("four-player table with sitting-out dealer")
    {
        auto test = TestServer{};
        auto& data = test.server.shared.store.data;
        addUsers(data, {"anna", "boris", "clara", "dmitri"});
        befriend(data, {"anna", "boris", "clara", "dmitri"});
        auto& anna = test.auth("anna");
        auto& boris = test.auth("boris");
        auto& clara = test.auth("clara");
        auto& dmitri = test.auth("dmitri");
        test.join(anna, boris);
        test.join(anna, clara);
        test.join(anna, dmitri);
        const auto table = test.tableOf("anna");
        table->gameId = 10;
        table->dealId = 1;
        table->stage = GameStage::BIDDING;
        table->tableOrder = {anna.id, boris.id, clara.id, dmitri.id};
        table->forehandId = anna.id;
        table->whoseTurnPlayerId = anna.id;
        dealFixtureCards(*table, {anna.id, boris.id, clara.id}, 10);
        table->player(dmitri.id).hand.clear();
        roundTripCheck(*table, 0);
    }

    SECTION("practice table with bots and active PracticeOffer")
    {
        auto test = TestServer{};
        addUser(test.server.shared.store.data, "anna");
        auto& anna = test.auth("anna");
        test.send(anna, makeFrom<StartPractice>(anna.id));
        test.run(test.server.deals.on_empty());
        const auto table = test.tableOf("anna");
        REQUIRE(table);
        table->practiceOffer = Table::PracticeOffer{
            .request = {},
            .tricks = {6, 2, 2},
            .waiting = {anna.id},
            .accepted = {},
        };
        table->practiceOffer->request.set_player_id(anna.id);
        table->practiceOffer->request.set_offer(Offer::OFFER_ACCEPTED);
        table->practiceRevealedPlayer = anna.id;
        const auto bots = static_cast<std::uint32_t>(rng::count_if(table->players | rv::values, &Player::isBot));
        REQUIRE(bots == 2);
        roundTripCheck(*table, bots, &test.server.shared.store, nowInSec());
    }
}

TEST_CASE("validateLiveTable rejects corrupted snapshots", "[live_state]")
{
    auto test = TestServer{};
    auto [table, ids] = startRankedThreePlayer(test);
    const auto now = std::chrono::steady_clock::now();
    const auto base = saveTable(*table, 0, now);
    REQUIRE(base.has_value());
    REQUIRE(validateLiveTable(*base, &test.server.shared.store, nowInSec()).has_value());

    const auto expectBad = [&](auto mutate, const std::string_view label) {
        INFO(label);
        auto bad = *base;
        mutate(bad);
        CHECK_FALSE(validateLiveTable(bad).has_value());
    };

    expectBad([](LiveTable& t) { t.set_id(0); }, "zero table id");
    expectBad([](LiveTable& t) { t.set_bot_count(1); }, "bot count mismatch");
    expectBad([](LiveTable& t) { t.set_whose_turn_player_id("missing-id"); }, "unknown whose_turn_player_id");
    expectBad([](LiveTable& t) { t.set_forehand_id("missing-id"); }, "unknown forehand_id");
    expectBad([](LiveTable& t) { t.mutable_players(0)->set_bid("not-a-bid"); }, "invalid bid");
    expectBad(
        [](LiveTable& t) {
            t.set_stage(GameStage::PLAYING);
            t.mutable_players(1)->set_whisting_choice(PREF_CATCH);
        },
        "Catch in PLAYING");
    expectBad(
        [](LiveTable& t) { t.mutable_players(0)->set_how_to_play_choice("Sideways"); }, "invalid how_to_play_choice");
    expectBad([](LiveTable& t) { t.set_trump("stars"); }, "invalid trump");
    expectBad([](LiveTable& t) { t.mutable_players(0)->set_hand(0, "joker_of_stars"); }, "invalid card name");
    expectBad(
        [](LiveTable& t) {
            const auto dup = t.players(0).hand(0);
            t.mutable_players(1)->set_hand(0, dup);
        },
        "duplicate card");
    expectBad([](LiveTable& t) { t.mutable_talon()->clear_cards(); }, "missing talon cards");
    expectBad(
        [](LiveTable& t) {
            t.set_stage(GameStage::TALON_PICKING);
            t.mutable_talon()->clear_cards();
        },
        "empty talon in TALON_PICKING");
    expectBad([](LiveTable& t) { t.mutable_turn_clock()->set_turn_left_ms(-1); }, "negative turn_left_ms");
    expectBad([](LiveTable& t) { t.mutable_pause()->set_lockout_left_ms(-5); }, "negative lockout_left_ms");
    expectBad([](LiveTable& t) { t.mutable_pass_game()->set_round(9); }, "invalid pass_game round");

    // Store-level checks: banned user and missing currentSeasonGame after season advance
    auto store = test.server.shared.store;
    const auto nowSec = nowInSec();
    auto banned = *base;
    REQUIRE(store.setBan(ids[0], true, 0, "test"));
    CHECK_FALSE(validateLiveTable(banned, &store, nowSec).has_value());
    REQUIRE(store.setBan(ids[0], false, 0, {}));
    REQUIRE(validateLiveTable(*base, &store, nowSec).has_value());

    std::ignore = store.startSeason(nowSec);
    CHECK_FALSE(validateLiveTable(*base, &store, nowSec).has_value());
}

// The totals of a practice game are read for the players at the table only: one of somebody else is left out at
// every step, and no table is dropped for it
TEST_CASE("the practice totals of a player who is gone are left out", "[live_state]")
{
    auto test = TestServer{};
    addUser(test.server.shared.store.data, "anna");
    auto& anna = test.auth("anna");
    test.send(anna, makeFrom<StartPractice>(anna.id));
    test.run(test.server.deals.on_empty());
    const auto table = test.tableOf("anna");
    REQUIRE(table);
    REQUIRE(table->kind == PartyKind::PRACTICE);
    REQUIRE(std::size(table->practiceUserGames) == 3);
    const auto now = std::chrono::steady_clock::now();

    table->practiceUserGames.emplace("id-gone", UserGame{});
    const auto saved = saveTable(*table, 2, now);
    REQUIRE(saved.has_value());
    CHECK(saved->practice_user_games_size() == 3);
    CHECK_FALSE(saved->practice_user_games().contains("id-gone"));

    // as a server that saved them all wrote it
    auto stale = *saved;
    (*stale.mutable_practice_user_games())["id-gone"] = UserGame{};
    const auto valid = validateLiveTable(stale, &test.server.shared.store, nowInSec());
    INFO((valid.has_value() ? std::string{} : valid.error()));
    REQUIRE(valid.has_value());
    auto dstTest = TestServer{};
    const auto dst = dstTest.server.shared.makeTable(table->id);
    loadTable(*dst, stale, now);
    CHECK(std::size(dst->practiceUserGames) == 3);
    CHECK_FALSE(dst->practiceUserGames.contains("id-gone"));
    CHECK(dst->practiceUserGames.contains(anna.id));
}

TEST_CASE("validateLiveTable counts the card that leads an all-pass trick once", "[live_state]")
{
    auto test = TestServer{};
    auto [table, ids] = startRankedThreePlayer(test);
    for (auto i = 0uz; i < NumberOfPlayers; ++i) { test.bid(*table, PREF_PASS); }
    REQUIRE(table->passGame.now);
    // the first trick is taken: the second card of the talon leads
    for (auto i = 0uz; i < NumberOfPlayers; ++i) { test.playCard(*table); }
    const auto base = saveTable(*table, 0, std::chrono::steady_clock::now());
    REQUIRE(base.has_value());
    REQUIRE(base->talon().open() == 1);
    REQUIRE(base->talon().current() == base->talon().cards(1));
    REQUIRE(validateLiveTable(*base).has_value());

    const auto expectBad = [&](auto mutate, const std::string_view label) {
        INFO(label);
        auto bad = *base;
        mutate(bad);
        CHECK_FALSE(validateLiveTable(bad).has_value());
    };
    expectBad(
        [&](LiveTable& t) { t.mutable_talon()->set_current(base->talon().cards(0)); },
        "the card that led the first trick leads again");
    expectBad([](LiveTable& t) { t.mutable_talon()->set_open(0); }, "the first trick's card is still in the talon");
    expectBad([](LiveTable& t) { t.mutable_talon()->set_open(2); }, "the card that leads is not in the talon");
    expectBad(
        [](LiveTable& t) {
            t.mutable_talon()->set_open(2);
            t.mutable_talon()->clear_current();
        },
        "a card of the talon is missing");
}

} // namespace pref
