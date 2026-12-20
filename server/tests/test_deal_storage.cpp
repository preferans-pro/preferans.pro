// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "database.hpp"
#include "deal_storage.hpp"
#include "game_data.hpp"

#include <SQLiteCpp/SQLiteCpp.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <fmt/format.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace pref {
namespace {

constexpr auto UuidA = "11111111-2222-3333-4444-555555555555"sv;
constexpr auto UuidB = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"sv;
constexpr auto UuidC = "01234567-89ab-cdef-0123-456789abcdef"sv;
constexpr auto UuidD = "fedcba98-7654-3210-fedc-ba9876543210"sv;

[[nodiscard]] auto makeScore(
    const std::int32_t pool, const std::int32_t dump, const std::int32_t whists, const std::int32_t mmr)
    -> DealPlayerScore
{
    auto score = DealPlayerScore{};
    score.set_pool(pool);
    score.set_dump(dump);
    score.set_whists(whists);
    score.set_mmr(mmr);
    return score;
}

[[nodiscard]] auto makeFullUuidDeal() -> Deal
{
    auto deal = Deal{};
    deal.set_id(7);
    deal.add_table_order(UuidB);
    deal.add_table_order(UuidC);
    deal.add_table_order(UuidA);
    deal.set_forehand_id(UuidB);
    deal.set_declarer_id(UuidA);
    deal.set_contract("7♠");
    deal.set_end(DealEnd::DEAL_END_PLAYED);
    deal.set_server_version("91bc367");

    const auto hands = std::vector<std::pair<std::string_view, std::vector<std::string_view>>>{
        {UuidA,
         {"ace_of_spades",
          "king_of_spades",
          "queen_of_spades",
          "jack_of_spades",
          "10_of_spades",
          "9_of_spades",
          "8_of_spades",
          "7_of_spades",
          "ace_of_hearts",
          "king_of_hearts"}},
        {UuidB,
         {"ace_of_clubs",
          "king_of_clubs",
          "queen_of_clubs",
          "jack_of_clubs",
          "10_of_clubs",
          "9_of_clubs",
          "8_of_clubs",
          "7_of_clubs",
          "queen_of_hearts",
          "jack_of_hearts"}},
        {UuidC,
         {"ace_of_diamonds",
          "king_of_diamonds",
          "queen_of_diamonds",
          "jack_of_diamonds",
          "10_of_diamonds",
          "9_of_diamonds",
          "8_of_diamonds",
          "7_of_diamonds",
          "10_of_hearts",
          "9_of_hearts"}},
    };
    for (const auto& [pid, cards] : hands) {
        auto& series = (*deal.mutable_hands())[std::string{pid}];
        for (const auto card : cards) { series.add_cards(card); }
    }
    deal.add_talon("8_of_hearts");
    deal.add_talon("7_of_hearts");
    deal.add_discarded_cards("8_of_hearts");
    deal.add_discarded_cards("7_of_hearts");

    (*deal.mutable_decisions())[std::string{UuidA}] = "7♠";
    (*deal.mutable_decisions())[std::string{UuidB}] = "Whist";
    (*deal.mutable_decisions())[std::string{UuidC}] = "Pass";
    (*deal.mutable_tricks())[std::string{UuidA}] = 8;
    (*deal.mutable_tricks())[std::string{UuidB}] = 2;
    (*deal.mutable_tricks())[std::string{UuidC}] = 0;
    (*deal.mutable_scores())[std::string{UuidA}] = makeScore(4, 0, 0, 12);
    (*deal.mutable_scores())[std::string{UuidB}] = makeScore(0, 0, 8, -4);
    (*deal.mutable_scores())[std::string{UuidC}] = makeScore(0, 2, 0, -8);
    (*deal.mutable_how_to_play())[std::string{UuidB}] = "Openly";

    for (const auto& [pid, choice] : std::vector<std::pair<std::string_view, std::string_view>>{
             {UuidB, "6♠"}, {UuidC, "Pass"}, {UuidA, "7♠"}, {UuidB, "Pass"}}) {
        auto* action = deal.add_bids();
        action->set_player_id(pid);
        action->set_choice(choice);
    }
    for (const auto& [pid, choice] : std::vector<std::pair<std::string_view, std::string_view>>{
             {UuidB, "Half-whist"}, {UuidC, "Pass"}, {UuidB, "Whist"}}) {
        auto* action = deal.add_whisting();
        action->set_player_id(pid);
        action->set_choice(choice);
    }

    for (auto i = 0; i < 10; ++i) {
        auto* trick = deal.add_trick_history();
        trick->set_winner_player_id(i < 8 ? UuidA : UuidB);
        auto* p0 = trick->add_plays();
        p0->set_player_id(UuidB);
        p0->set_card(hands[1].second[static_cast<std::size_t>(i)]);
        auto* p1 = trick->add_plays();
        p1->set_player_id(UuidC);
        p1->set_card(hands[2].second[static_cast<std::size_t>(i)]);
        auto* p2 = trick->add_plays();
        p2->set_player_id(UuidA);
        p2->set_card(hands[0].second[static_cast<std::size_t>(i)]);
    }
    return deal;
}

auto checkExactRoundTrip(const Deal& deal, const bool expectLegacy = false) -> StoredDeal
{
    const auto stored = packDeal(deal);
    INFO("has_legacy=" << stored.has_legacy());
    CHECK(stored.has_legacy() == expectLegacy);
    const auto bytes = stored.SerializeAsString();
    const auto decoded = dealFromStoredBytes(bytes);
    CHECK(serializeDealDeterministic(decoded) == serializeDealDeterministic(deal));
    return stored;
}

[[nodiscard]] auto parseProtoMessageFieldNumbers(const fs::path& protoPath, const std::string_view messageName)
    -> std::set<int>
{
    auto file = std::ifstream{protoPath};
    REQUIRE(file.is_open());
    const auto content = std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const auto header = fmt::format("message {} {{", messageName);
    const auto start = content.find(header);
    REQUIRE(start != std::string::npos);
    const auto openBrace = content.find('{', start);
    REQUIRE(openBrace != std::string::npos);
    auto depth = 0;
    auto end = openBrace;
    for (; end < content.size(); ++end) {
        if (content[end] == '{') { ++depth; }
        if (content[end] == '}') {
            if (--depth == 0) { break; }
        }
    }
    REQUIRE(depth == 0);
    const auto body = content.substr(openBrace + 1, end - openBrace - 1);
    auto numbers = std::set<int>{};
    const auto fieldRe = std::regex{R"(=\s*(\d+)\s*(?:\[[^\]]*\])?\s*;)"};
    auto lineStream = std::istringstream{body};
    auto line = std::string{};
    while (std::getline(lineStream, line)) {
        if (const auto comment = line.find("//"); comment != std::string::npos) { line.resize(comment); }
        auto match = std::smatch{};
        if (std::regex_search(line, match, fieldRe)) { numbers.insert(std::stoi(match[1].str())); }
    }
    return numbers;
}

[[nodiscard]] auto describeLegacyReason(const Deal& deal) -> std::string
{
    if (not deal.unknown_fields().empty()) { return "unknown_fields"; }
    auto players = std::set<std::string>{};
    auto seenOrder = std::set<std::string>{};
    for (const auto& id : deal.table_order()) {
        if (id.empty()) { return "empty_table_order"; }
        if (not seenOrder.insert(id).second) { return "duplicate_table_order"; }
        players.insert(id);
    }
    auto checkPlayer = [&](const std::string_view id) -> std::string {
        if (id.empty()) { return {}; }
        if (not detail::encodePlayerId(id)) { return fmt::format("unencodable_player_id({})", id); }
        players.emplace(id);
        return {};
    };
    auto checkCard = [&](const std::string_view card) -> std::string {
        if (not detail::encodeCardId(card)) { return fmt::format("unknown_card({})", card); }
        return {};
    };
    auto checkChoice = [&](const std::string_view choice) -> std::string {
        if (not detail::encodeChoiceId(choice)) { return fmt::format("unknown_choice({})", choice); }
        return {};
    };

    for (const auto& [id, series] : deal.hands()) {
        if (auto r = checkPlayer(id); not r.empty()) { return r; }
        for (const auto& c : series.cards()) {
            if (auto r = checkCard(c); not r.empty()) { return r; }
        }
    }
    for (const auto& c : deal.talon()) {
        if (auto r = checkCard(c); not r.empty()) { return r; }
    }
    for (const auto& c : deal.discarded_cards()) {
        if (auto r = checkCard(c); not r.empty()) { return r; }
    }
    if (deal.has_declarer_id()) {
        if (auto r = checkPlayer(deal.declarer_id()); not r.empty()) { return r; }
    }
    if (deal.has_contract()) {
        if (auto r = checkChoice(deal.contract()); not r.empty()) { return r; }
    }
    for (const auto& [id, ch] : deal.decisions()) {
        if (auto r = checkPlayer(id); not r.empty()) { return r; }
        if (auto r = checkChoice(ch); not r.empty()) { return r; }
    }
    for (const auto& [id, _] : deal.tricks()) {
        if (auto r = checkPlayer(id); not r.empty()) { return r; }
    }
    for (const auto& [id, score] : deal.scores()) {
        if (auto r = checkPlayer(id); not r.empty()) { return r; }
        if (not score.has_pool() or not score.has_dump() or not score.has_whists() or not score.has_mmr()) {
            return "partial_score_presence";
        }
    }
    for (const auto& [id, ch] : deal.how_to_play()) {
        if (auto r = checkPlayer(id); not r.empty()) { return r; }
        if (auto r = checkChoice(ch); not r.empty()) { return r; }
    }
    for (const auto& a : deal.bids()) {
        if (not a.has_player_id() or not a.has_choice()) { return "partial_bid_presence"; }
        if (auto r = checkPlayer(a.player_id()); not r.empty()) { return r; }
        if (auto r = checkChoice(a.choice()); not r.empty()) { return r; }
    }
    for (const auto& a : deal.whisting()) {
        if (not a.has_player_id() or not a.has_choice()) { return "partial_whisting_presence"; }
        if (auto r = checkPlayer(a.player_id()); not r.empty()) { return r; }
        if (auto r = checkChoice(a.choice()); not r.empty()) { return r; }
    }
    if (deal.has_forehand_id()) {
        if (auto r = checkPlayer(deal.forehand_id()); not r.empty()) { return r; }
    }
    if (deal.has_offer_player_id()) {
        if (auto r = checkPlayer(deal.offer_player_id()); not r.empty()) { return r; }
    }
    for (const auto& t : deal.trick_history()) {
        if (not t.has_winner_player_id()) { return "missing_trick_winner_presence"; }
        if (auto r = checkPlayer(t.winner_player_id()); not r.empty()) { return r; }
        if (t.plays_size() > 255) { return "trick_too_large"; }
        for (const auto& p : t.plays()) {
            if (not p.has_player_id() or not p.has_card()) { return "partial_play_presence"; }
            if (auto r = checkPlayer(p.player_id()); not r.empty()) { return r; }
            if (auto r = checkCard(p.card()); not r.empty()) { return r; }
        }
    }
    if (std::size(players) > DealStorageMaxPlayers) { return fmt::format("too_many_players({})", std::size(players)); }
    return "round_trip_mismatch";
}

} // namespace

TEST_CASE("compact deal storage round trips")
{
    SECTION("typical full 3-player UUID deal is compact")
    {
        const auto deal = makeFullUuidDeal();
        const auto stored = checkExactRoundTrip(deal);
        CHECK(stored.table_order_size() == 3);
        CHECK_FALSE(stored.has_trick_sizes());
        CHECK_FALSE(stored.has_hand_players());
        CHECK_FALSE(stored.has_decision_players());
        CHECK_FALSE(stored.has_trick_count_players());
        CHECK_FALSE(stored.has_score_players());
        const auto packedSize = stored.ByteSizeLong();
        const auto rawSize = deal.ByteSizeLong();
        INFO("packed=" << packedSize << " raw=" << rawSize);
        CHECK(packedSize < 220uz);
        CHECK(packedSize * 5uz < rawSize);
    }

    SECTION("empty deal")
    {
        const auto stored = checkExactRoundTrip(Deal{});
        CHECK(stored.SerializeAsString().empty());
    }

    SECTION("4-player game with sitting-out dealer only in scores and pass tricks")
    {
        auto deal = Deal{};
        deal.set_id(1);
        for (const auto pid : {UuidA, UuidB, UuidC}) {
            (*deal.mutable_hands())[std::string{pid}].add_cards("7_of_spades");
            (*deal.mutable_tricks())[std::string{pid}] = 3;
            (*deal.mutable_scores())[std::string{pid}] = makeScore(0, 2, 0, -5);
        }
        (*deal.mutable_tricks())[std::string{UuidD}] = 1;
        (*deal.mutable_scores())[std::string{UuidD}] = makeScore(1, 0, 0, 15);
        const auto stored = checkExactRoundTrip(deal);
        CHECK(stored.players_size() == 4);
        CHECK(stored.hand_cards_size() == 3);
        CHECK_FALSE(stored.has_hand_players());
        CHECK_FALSE(stored.has_trick_count_players());
        CHECK_FALSE(stored.has_score_players());
    }

    SECTION("all-pass deal with 4-play talon tricks and empty player_id")
    {
        auto deal = Deal{};
        deal.set_id(3);
        deal.set_declarer_id("");
        deal.set_contract("");
        deal.add_talon("7_of_clubs");
        deal.add_talon("8_of_diamonds");
        for (const auto pid : {UuidA, UuidB, UuidC}) {
            (*deal.mutable_hands())[std::string{pid}].add_cards("9_of_clubs");
            (*deal.mutable_scores())[std::string{pid}] = makeScore(0, 1, 0, 0);
        }
        for (auto t = 0; t < 3; ++t) {
            auto* trick = deal.add_trick_history();
            trick->set_winner_player_id(UuidA);
            for (const auto pid : {UuidA, UuidB, UuidC}) {
                auto* play = trick->add_plays();
                play->set_player_id(pid);
                play->set_card("9_of_clubs");
            }
            if (t < 2) {
                auto* talonPlay = trick->add_plays();
                talonPlay->set_player_id("");
                talonPlay->set_card(t == 0 ? "7_of_clubs" : "8_of_diamonds");
            }
        }
        const auto stored = checkExactRoundTrip(deal);
        CHECK(stored.has_declarer());
        CHECK(stored.declarer() == 0u);
        CHECK(stored.has_contract());
        CHECK(stored.contract() == 0u);
        CHECK(stored.has_trick_sizes());
        CHECK(stored.trick_sizes() == std::string{"\x04\x04\x03", 3});
    }

    SECTION("old deal without fields 11-19 keeps them unset")
    {
        auto deal = Deal{};
        deal.set_id(5);
        deal.set_declarer_id(UuidA);
        deal.set_contract("6");
        deal.add_talon("ace_of_spades");
        deal.add_talon("king_of_clubs");
        (*deal.mutable_decisions())[std::string{UuidA}] = "6";
        (*deal.mutable_scores())[std::string{UuidA}] = makeScore(2, 0, 0, 4);
        const auto stored = checkExactRoundTrip(deal);
        const auto decoded = dealFromStoredBytes(stored.SerializeAsString());
        CHECK_FALSE(decoded.has_forehand_id());
        CHECK(decoded.table_order_size() == 0);
        CHECK(decoded.bids_size() == 0);
        CHECK(decoded.whisting_size() == 0);
        CHECK(decoded.how_to_play().empty());
        CHECK_FALSE(decoded.has_end());
        CHECK_FALSE(decoded.has_offer_player_id());
        CHECK_FALSE(decoded.has_offer_tricks());
        CHECK_FALSE(decoded.has_server_version());
    }

    SECTION("unplayed and short deals")
    {
        auto unplayed = Deal{};
        unplayed.set_id(8);
        unplayed.set_declarer_id(UuidA);
        unplayed.set_contract("Misère");
        unplayed.set_end(DealEnd::DEAL_END_NOT_PLAYED);
        (*unplayed.mutable_hands())[std::string{UuidA}].add_cards("7_of_hearts");
        checkExactRoundTrip(unplayed);

        auto shortDeal = unplayed;
        shortDeal.set_end(DealEnd::DEAL_END_OFFER);
        shortDeal.set_offer_player_id(UuidA);
        shortDeal.set_offer_tricks(5);
        auto* trick = shortDeal.add_trick_history();
        trick->set_winner_player_id(UuidB);
        for (const auto pid : {UuidA, UuidB, UuidC}) {
            auto* play = trick->add_plays();
            play->set_player_id(pid);
            play->set_card("7_of_hearts");
        }
        checkExactRoundTrip(shortDeal);
    }

    SECTION("concession with explicit zero offer_tricks")
    {
        auto deal = Deal{};
        deal.set_id(9);
        deal.set_declarer_id("");
        deal.set_contract("");
        deal.set_end(DealEnd::DEAL_END_CONCESSION);
        deal.set_offer_player_id(UuidB);
        deal.set_offer_tricks(0);
        const auto stored = checkExactRoundTrip(deal);
        CHECK(stored.has_offer_tricks());
        CHECK(stored.offer_tricks() == 0);
        const auto decoded = dealFromStoredBytes(stored.SerializeAsString());
        CHECK(decoded.has_offer_tricks());
        CHECK(decoded.offer_tricks() == 0);
    }

    SECTION("bots and UUID players together")
    {
        auto deal = Deal{};
        deal.set_id(10);
        deal.add_table_order(UuidA);
        deal.add_table_order("bot-1");
        deal.add_table_order("bot-2");
        deal.set_declarer_id("bot-1");
        deal.set_contract("Mis.WT");
        (*deal.mutable_decisions())[std::string{UuidA}] = "Check";
        (*deal.mutable_decisions())["bot-1"] = "Mis.WT";
        (*deal.mutable_decisions())["bot-2"] = "Trust";
        (*deal.mutable_how_to_play())[std::string{UuidA}] = "Closed";
        (*deal.mutable_how_to_play())["bot-2"] = "Openly";
        checkExactRoundTrip(deal);
    }

    SECTION("empty-string key in maps and non-canonical uppercase UUID")
    {
        auto deal = Deal{};
        deal.set_id(11);
        const auto upper = std::string{"11111111-2222-3333-4444-55555555555A"};
        (*deal.mutable_hands())[""].add_cards("7_of_diamonds");
        (*deal.mutable_hands())[upper].add_cards("8_of_diamonds");
        (*deal.mutable_decisions())[""] = "Pass";
        (*deal.mutable_tricks())[""] = 1;
        (*deal.mutable_scores())[""] = makeScore(0, 0, 0, 0);
        (*deal.mutable_how_to_play())[""] = "Openly";
        const auto stored = checkExactRoundTrip(deal);
        CHECK(stored.has_hand_players());
        CHECK(stored.has_decision_players());
        CHECK(stored.has_trick_count_players());
        CHECK(stored.has_score_players());
        // Uppercase UUID is stored as 36-byte text, not 16 raw bytes.
        REQUIRE(stored.players_size() == 1);
        CHECK(stored.players(0) == upper);
    }

    SECTION("all choices and all 32 cards round trip")
    {
        auto deal = Deal{};
        for (const auto& card : detail::dealStorageCardNames()) { deal.add_discarded_cards(card); }
        for (const auto choice : DealStorageChoices) {
            auto* action = deal.add_bids();
            action->set_player_id(UuidA);
            action->set_choice(choice);
        }
        checkExactRoundTrip(deal);
    }
}

TEST_CASE("compact deal storage legacy fallback")
{
    SECTION("unknown card")
    {
        auto deal = Deal{};
        deal.add_talon("joker");
        checkExactRoundTrip(deal, true);
    }

    SECTION("unknown choice")
    {
        auto deal = Deal{};
        deal.set_contract("11♠");
        checkExactRoundTrip(deal, true);
    }

    SECTION("8 players")
    {
        auto deal = Deal{};
        for (auto i = 0; i < 8; ++i) { (*deal.mutable_tricks())[fmt::format("p{}", i)] = i; }
        checkExactRoundTrip(deal, true);
    }

    SECTION("16-byte non-UUID text player ID")
    {
        auto deal = Deal{};
        deal.set_declarer_id("0123456789abcdef");
        checkExactRoundTrip(deal, true);
    }

    SECTION("duplicate and empty entries in table_order")
    {
        auto dup = Deal{};
        dup.add_table_order(UuidA);
        dup.add_table_order(UuidA);
        checkExactRoundTrip(dup, true);

        auto emptyEntry = Deal{};
        emptyEntry.add_table_order("");
        checkExactRoundTrip(emptyEntry, true);
    }

    SECTION("partial DealPlayerScore presence")
    {
        auto deal = Deal{};
        (*deal.mutable_scores())[std::string{UuidA}].set_mmr(5);
        checkExactRoundTrip(deal, true);
    }

    SECTION("unknown protobuf field")
    {
        auto deal = makeFullUuidDeal();
        auto raw = deal.SerializeAsString();
        raw.append("\xa0\x01\x01", 3); // field 20, varint 1
        REQUIRE(deal.ParseFromString(raw));
        REQUIRE_FALSE(deal.unknown_fields().empty());
        checkExactRoundTrip(deal, true);
    }
}

TEST_CASE("compact deal storage rejects malformed StoredDeal")
{
    const auto expectThrows = [](const StoredDeal& stored) { CHECK_THROWS(unpackDeal(stored)); };

    SECTION("corrupt wire bytes")
    { CHECK_THROWS(dealFromStoredBytes(std::string_view{"\xff", 1})); }

    SECTION("legacy mixed with another field")
    {
        auto stored = StoredDeal{};
        stored.set_legacy(Deal{}.SerializeAsString());
        stored.set_id(1);
        expectThrows(stored);
    }

    SECTION("corrupt legacy bytes")
    {
        auto stored = StoredDeal{};
        stored.set_legacy(std::string{"\xff", 1});
        expectThrows(stored);
    }

    SECTION("too many players, empty player, duplicate player, invalid UTF-8")
    {
        auto tooMany = StoredDeal{};
        for (auto i = 0; i < 8; ++i) { tooMany.add_players(fmt::format("p{}", i)); }
        expectThrows(tooMany);

        auto emptyPlayer = StoredDeal{};
        emptyPlayer.add_players("");
        expectThrows(emptyPlayer);

        auto dupPlayer = StoredDeal{};
        dupPlayer.add_players("bot-1");
        dupPlayer.add_players("bot-1");
        expectThrows(dupPlayer);

        // Same UUID encoded as 16 raw bytes and as 36-byte text.
        auto uuidBytes = detail::parseCanonicalUuid(UuidA);
        REQUIRE(uuidBytes.has_value());
        auto dupUuid = StoredDeal{};
        dupUuid.add_players(*uuidBytes);
        dupUuid.add_players(std::string{UuidA});
        expectThrows(dupUuid);

        auto badUtf8 = StoredDeal{};
        badUtf8.add_players(std::string{"\xff\xfe", 2});
        expectThrows(badUtf8);
    }

    SECTION("table_order_size and scalar refs out of range")
    {
        auto badOrder = StoredDeal{};
        badOrder.add_players("bot-1");
        badOrder.set_table_order_size(2);
        expectThrows(badOrder);

        auto badDeclarer = StoredDeal{};
        badDeclarer.set_declarer(1);
        expectThrows(badDeclarer);

        auto badForehand = StoredDeal{};
        badForehand.set_forehand(1);
        expectThrows(badForehand);

        auto badOffer = StoredDeal{};
        badOffer.set_offer_player(1);
        expectThrows(badOffer);

        auto badContract = StoredDeal{};
        badContract.set_contract(static_cast<std::uint32_t>(std::size(DealStorageChoices)));
        expectThrows(badContract);
    }

    SECTION("invalid card ids")
    {
        auto badTalon = StoredDeal{};
        badTalon.set_talon(std::string{"\x20", 1});
        expectThrows(badTalon);

        auto badDiscarded = StoredDeal{};
        badDiscarded.set_discarded(std::string{"\xff", 1});
        expectThrows(badDiscarded);

        auto badHand = StoredDeal{};
        badHand.add_players("bot-1");
        badHand.add_hand_cards(std::string{"\x20", 1});
        expectThrows(badHand);
    }

    SECTION("map size mismatch, out-of-range refs, and duplicate refs")
    {
        auto tooManyHands = StoredDeal{};
        tooManyHands.add_hand_cards(std::string{"\x00", 1});
        expectThrows(tooManyHands);

        auto mismatch = StoredDeal{};
        mismatch.add_players("bot-1");
        mismatch.add_players("bot-2");
        mismatch.add_trick_counts(1);
        mismatch.set_trick_count_players(std::string{"\x01\x02", 2});
        expectThrows(mismatch);

        auto dupRef = StoredDeal{};
        dupRef.add_players("bot-1");
        dupRef.add_trick_counts(1);
        dupRef.add_trick_counts(2);
        dupRef.set_trick_count_players(std::string{"\x01\x01", 2});
        expectThrows(dupRef);

        auto badScores = StoredDeal{};
        badScores.add_players("bot-1");
        badScores.add_scores(1);
        badScores.add_scores(2);
        expectThrows(badScores);

        auto badHowOdd = StoredDeal{};
        badHowOdd.set_how_to_play(std::string{"\x00", 1});
        expectThrows(badHowOdd);

        auto badHowDup = StoredDeal{};
        badHowDup.add_players("bot-1");
        badHowDup.set_how_to_play(std::string{"\x01\x09\x01\x0a", 4});
        expectThrows(badHowDup);

        auto badHowChoice = StoredDeal{};
        badHowChoice.add_players("bot-1");
        badHowChoice.set_how_to_play(std::string{"\x01\xff", 2});
        expectThrows(badHowChoice);

        auto badDecisionChoice = StoredDeal{};
        badDecisionChoice.add_players("bot-1");
        badDecisionChoice.set_decisions(std::string{"\xff", 1});
        expectThrows(badDecisionChoice);
    }

    SECTION("bids, whisting, and trick mismatches")
    {
        auto badBids = StoredDeal{};
        badBids.set_bids(std::string{"\x00", 1});
        expectThrows(badBids);

        auto badWhist = StoredDeal{};
        badWhist.set_whisting(std::string{"\x01\x01", 2});
        expectThrows(badWhist);

        auto badPlaysCount = StoredDeal{};
        badPlaysCount.add_players("bot-1");
        badPlaysCount.set_trick_winners(std::string{"\x01", 1});
        badPlaysCount.set_plays(std::string{"\x20\x21", 2});
        expectThrows(badPlaysCount);

        auto badTrickSizesLen = StoredDeal{};
        badTrickSizesLen.add_players("bot-1");
        badTrickSizesLen.set_trick_winners(std::string{"\x01", 1});
        badTrickSizesLen.set_trick_sizes(std::string{"\x01\x02", 2});
        expectThrows(badTrickSizesLen);

        auto badTrickSizesSum = StoredDeal{};
        badTrickSizesSum.add_players("bot-1");
        badTrickSizesSum.set_trick_winners(std::string{"\x01", 1});
        badTrickSizesSum.set_trick_sizes(std::string{"\x02", 1});
        badTrickSizesSum.set_plays(std::string{"\x20", 1});
        expectThrows(badTrickSizesSum);

        auto badPlayRef = StoredDeal{};
        badPlayRef.add_players("bot-1");
        badPlayRef.set_trick_winners(std::string{"\x01", 1});
        badPlayRef.set_trick_sizes(std::string{"\x01", 1});
        badPlayRef.set_plays(std::string{"\x40", 1}); // ref 2, card 0
        expectThrows(badPlayRef);
    }
}

TEST_CASE("Deal schema guard for compact storage")
{
    static_assert(Deal::kIdFieldNumber == 1);
    static_assert(Deal::kHandsFieldNumber == 2);
    static_assert(Deal::kTalonFieldNumber == 3);
    static_assert(Deal::kDeclarerIdFieldNumber == 4);
    static_assert(Deal::kContractFieldNumber == 5);
    static_assert(Deal::kDecisionsFieldNumber == 6);
    static_assert(Deal::kTricksFieldNumber == 7);
    static_assert(Deal::kScoresFieldNumber == 8);
    static_assert(Deal::kDiscardedCardsFieldNumber == 9);
    static_assert(Deal::kTrickHistoryFieldNumber == 10);
    static_assert(Deal::kForehandIdFieldNumber == 11);
    static_assert(Deal::kTableOrderFieldNumber == 12);
    static_assert(Deal::kBidsFieldNumber == 13);
    static_assert(Deal::kWhistingFieldNumber == 14);
    static_assert(Deal::kHowToPlayFieldNumber == 15);
    static_assert(Deal::kEndFieldNumber == 16);
    static_assert(Deal::kOfferPlayerIdFieldNumber == 17);
    static_assert(Deal::kOfferTricksFieldNumber == 18);
    static_assert(Deal::kServerVersionFieldNumber == 19);

    const auto protoPath = fs::path{__FILE__}.parent_path().parent_path().parent_path() / "proto" / "pref.proto";
    const auto dealFields = parseProtoMessageFieldNumbers(protoPath, "Deal");
    auto expectedDealFields = std::set<int>{};
    for (auto i = 1; i <= 19; ++i) { expectedDealFields.insert(i); }
    INFO(
        "A field was added to or removed from Deal: add it to StoredDeal and both codecs (deal_storage.hpp and "
        "tools/prefdata.py).");
    CHECK(dealFields == expectedDealFields);

    CHECK(parseProtoMessageFieldNumbers(protoPath, "DealPlayerScore") == std::set<int>{1, 2, 3, 4});
    CHECK(parseProtoMessageFieldNumbers(protoPath, "DealTrick") == std::set<int>{1, 2});
    CHECK(parseProtoMessageFieldNumbers(protoPath, "DealTrickCard") == std::set<int>{1, 2});
    CHECK(parseProtoMessageFieldNumbers(protoPath, "DealAction") == std::set<int>{1, 2});
}

TEST_CASE("pack real database deals", "[.deal-storage]")
{
    const auto* dbPath = std::getenv("PREF_DEAL_STORAGE_DB");
    REQUIRE(dbPath != nullptr);
    auto db = SQLite::Database{dbPath, SQLite::OPEN_READONLY};
    auto query = SQLite::Statement{db, "SELECT game_id, deal_id, data FROM deals ORDER BY rowid"};
    auto deals = std::vector<std::pair<std::pair<std::int32_t, std::int32_t>, Deal>>{};
    auto rawTotal = 0uz;
    while (query.executeStep()) {
        const auto gameId = query.getColumn(0).getInt();
        const auto dealId = query.getColumn(1).getInt();
        const auto raw = query.getColumn(2).getString();
        rawTotal += std::size(raw);
        auto deal = Deal{};
        REQUIRE(deal.ParseFromString(raw));
        deals.emplace_back(std::pair{gameId, dealId}, std::move(deal));
    }
    REQUIRE_FALSE(deals.empty());

    auto packedBlobs = std::vector<std::string>{};
    packedBlobs.reserve(std::size(deals));
    auto packedTotal = 0uz;
    auto legacyCount = 0uz;
    const auto packStart = std::chrono::steady_clock::now();
    for (const auto& [ids, deal] : deals) {
        const auto stored = packDeal(deal);
        if (stored.has_legacy()) {
            ++legacyCount;
            UNSCOPED_INFO(
                fmt::format("legacy game={} deal={} reason={}", ids.first, ids.second, describeLegacyReason(deal)));
        }
        auto bytes = stored.SerializeAsString();
        packedTotal += std::size(bytes);
        packedBlobs.push_back(std::move(bytes));
    }
    const auto packElapsed = std::chrono::steady_clock::now() - packStart;

    const auto unpackStart = std::chrono::steady_clock::now();
    for (auto i = 0uz; i < std::size(deals); ++i) {
        const auto decoded = dealFromStoredBytes(packedBlobs[i]);
        REQUIRE(serializeDealDeterministic(decoded) == serializeDealDeterministic(deals[i].second));
    }
    const auto unpackElapsed = std::chrono::steady_clock::now() - unpackStart;

    const auto count = static_cast<double>(std::size(deals));
    const auto packUs = std::chrono::duration<double, std::micro>(packElapsed).count() / count;
    const auto unpackUs = std::chrono::duration<double, std::micro>(unpackElapsed).count() / count;
    fmt::print(
        "deals: {}, legacy: {}, raw avg: {:.1f} B ({} B total), packed avg: {:.1f} B ({} B total), "
        "pack: {:.1f} us/deal, unpack: {:.1f} us/deal\n",
        std::size(deals),
        legacyCount,
        static_cast<double>(rawTotal) / count,
        rawTotal,
        static_cast<double>(packedTotal) / count,
        packedTotal,
        packUs,
        unpackUs);
    CHECK(legacyCount == 0uz);
}

TEST_CASE("database version 9 upgrade and compact DealChange writes")
{
    // a directory of its own for every process that runs the test: several may run at once
    const auto dir = fs::temp_directory_path() / fmt::format("pref-test-deal-storage-v9-{}", ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto path = dir / "game.db";
    struct Cleanup {
        fs::path p;
        ~Cleanup()
        { fs::remove_all(p); }
    } cleanup{dir};

    const auto fullDeal = makeFullUuidDeal();
    auto fourPlayer = Deal{};
    fourPlayer.set_id(1);
    for (const auto pid : {UuidA, UuidB, UuidC}) {
        (*fourPlayer.mutable_hands())[std::string{pid}].add_cards("7_of_spades");
        (*fourPlayer.mutable_scores())[std::string{pid}] = makeScore(0, 1, 0, -5);
    }
    (*fourPlayer.mutable_scores())[std::string{UuidD}] = makeScore(1, 0, 0, 15);
    auto allPass = Deal{};
    allPass.set_id(2);
    allPass.set_declarer_id("");
    allPass.set_contract("");
    allPass.add_talon("7_of_clubs");
    allPass.add_talon("8_of_diamonds");
    auto* t0 = allPass.add_trick_history();
    t0->set_winner_player_id(UuidA);
    for (const auto pid : {UuidA, UuidB, UuidC}) {
        auto* p = t0->add_plays();
        p->set_player_id(pid);
        p->set_card("9_of_clubs");
    }
    auto* tp = t0->add_plays();
    tp->set_player_id("");
    tp->set_card("7_of_clubs");
    auto oldDeal = Deal{};
    oldDeal.set_id(1);
    oldDeal.set_declarer_id(UuidA);
    oldDeal.set_contract("6");
    const auto badRaw = std::string{"\xff", 1};

    // Build a version 8 database with raw Deal blobs (and one corrupt row).
    {
        auto db = openDatabase(path);
        db.exec("PRAGMA user_version = 8");
        db.exec("INSERT INTO games (id) VALUES (10), (20), (30)");
        detail::run(
            db,
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)",
            10,
            7,
            detail::Blob{fullDeal.SerializeAsString()});
        detail::run(
            db,
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)",
            20,
            1,
            detail::Blob{fourPlayer.SerializeAsString()});
        detail::run(
            db,
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)",
            20,
            2,
            detail::Blob{allPass.SerializeAsString()});
        detail::run(
            db,
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)",
            30,
            1,
            detail::Blob{oldDeal.SerializeAsString()});
        detail::run(db, "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)", 30, 2, detail::Blob{badRaw});
    }

    const auto readOrder = [&](SQLite::Database& db) {
        auto order = std::vector<std::tuple<std::int64_t, std::int32_t, std::int32_t>>{};
        auto q = SQLite::Statement{db, "SELECT rowid, game_id, deal_id FROM deals ORDER BY rowid"};
        while (q.executeStep()) {
            order.emplace_back(q.getColumn(0).getInt64(), q.getColumn(1).getInt(), q.getColumn(2).getInt());
        }
        return order;
    };
    const auto readBlobs = [&](SQLite::Database& db) {
        auto blobs = std::vector<std::string>{};
        auto q = SQLite::Statement{db, "SELECT data FROM deals ORDER BY rowid"};
        while (q.executeStep()) { blobs.push_back(q.getColumn(0).getString()); }
        return blobs;
    };

    // Version 8 is still readable as-is; the corrupt row fails on game 30.
    auto orderBefore = std::vector<std::tuple<std::int64_t, std::int32_t, std::int32_t>>{};
    {
        auto ro = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
        REQUIRE(ro.execAndGet("PRAGMA user_version").getInt() == 8);
        orderBefore = readOrder(ro);
    }
    const auto g10Before = loadGame(path, 10);
    const auto g20Before = loadGame(path, 20);
    REQUIRE(g10Before.has_value());
    REQUIRE(g20Before.has_value());
    CHECK(serializeDealDeterministic(g10Before->deals(0)) == serializeDealDeterministic(fullDeal));
    CHECK_THROWS_WITH(loadGame(path, 30), Catch::Matchers::ContainsSubstring("can't parse a deal of the game 30"));

    // Upgrade to version 9 via openDatabase.
    auto blobsAfterUpgrade = std::vector<std::string>{};
    {
        auto db = openDatabase(path);
        REQUIRE(db.execAndGet("PRAGMA user_version").getInt() == DatabaseVersion);
        CHECK(db.execAndGet("PRAGMA integrity_check").getString() == "ok");
        CHECK(readOrder(db) == orderBefore);
        blobsAfterUpgrade = readBlobs(db);
        REQUIRE(std::size(blobsAfterUpgrade) == 5uz);

        // Valid rows are compact non-legacy StoredDeals; fullDeal is much smaller than raw Deal.
        for (auto i = 0uz; i < 4uz; ++i) {
            auto stored = StoredDeal{};
            REQUIRE(stored.ParseFromString(blobsAfterUpgrade[i]));
            CHECK_FALSE(stored.has_legacy());
        }
        CHECK(std::size(blobsAfterUpgrade[0]) < fullDeal.ByteSizeLong() / 5uz);

        // Corrupt row is preserved verbatim inside StoredDeal.legacy.
        auto badStored = StoredDeal{};
        REQUIRE(badStored.ParseFromString(blobsAfterUpgrade[4]));
        CHECK(badStored.has_legacy());
        CHECK(badStored.legacy() == badRaw);

        // readGame decodes upgraded deals identically and still throws on the bad row.
        const auto g10After = readGame(db, 10);
        const auto g20After = readGame(db, 20);
        REQUIRE(g10After.has_value());
        REQUIRE(g20After.has_value());
        CHECK(serializeDealDeterministic(g10After->deals(0)) == serializeDealDeterministic(fullDeal));
        CHECK(serializeDealDeterministic(g20After->deals(0)) == serializeDealDeterministic(fourPlayer));
        CHECK(serializeDealDeterministic(g20After->deals(1)) == serializeDealDeterministic(allPass));
        CHECK_THROWS_WITH(readGame(db, 30), Catch::Matchers::ContainsSubstring("can't parse a deal of the game 30"));
    }

    // Reopening changes nothing.
    {
        auto db = openDatabase(path);
        CHECK(readOrder(db) == orderBefore);
        CHECK(readBlobs(db) == blobsAfterUpgrade);
        CHECK(db.execAndGet("PRAGMA integrity_check").getString() == "ok");
    }

    // Writing a DealChange packs the serialized Deal on the writer thread.
    {
        auto store = StoreDatabase{};
        const auto changes = std::vector<StoreChange>{
            DealChange{.gameId = 40, .dealId = 7, .deal = fullDeal.SerializeAsString()},
        };
        REQUIRE(store.write(path, changes));
        auto ro = SQLite::Database{path.string(), SQLite::OPEN_READONLY};
        auto q = SQLite::Statement{ro, "SELECT data FROM deals WHERE game_id = 40 AND deal_id = 7"};
        REQUIRE(q.executeStep());
        const auto blob = q.getColumn(0).getString();
        auto stored = StoredDeal{};
        REQUIRE(stored.ParseFromString(blob));
        CHECK_FALSE(stored.has_legacy());
        CHECK(std::size(blob) < 220uz);
        CHECK(serializeDealDeterministic(dealFromStoredBytes(blob)) == serializeDealDeterministic(fullDeal));
    }
}

} // namespace pref
