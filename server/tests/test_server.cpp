// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#include "auth.hpp"
#include "common/common.hpp"
#include "game_data.hpp"
#include "server.hpp"

#include <catch2/catch_all.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include <array>
#include <cstdint>
#include <iterator>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

template<>
struct Catch::StringMaker<pref::DealScoreEntry> {
    static auto convert(const pref::DealScoreEntry& entry) -> std::string
    { return fmt::format("{}", entry); }
};
template<>
struct Catch::StringMaker<std::map<pref::Player::Id, pref::DealScoreEntry>> {
    static auto convert(const std::map<pref::Player::Id, pref::DealScoreEntry>& scoreEntry) -> std::string
    { return fmt::format("{}", scoreEntry); }
};

namespace pref {

// clang-format off
TEST_CASE("server")
{
    SECTION("threePlayerTablePermutation cycles through every seating")
    {
        const auto actual = std::array{
            threePlayerTablePermutation(0),
            threePlayerTablePermutation(1),
            threePlayerTablePermutation(2),
            threePlayerTablePermutation(3),
            threePlayerTablePermutation(4),
            threePlayerTablePermutation(5),
        };
        const auto expected = std::array<SeatingPermutation, 6>{{
            {{0, 1, 2}},
            {{1, 0, 2}},
            {{2, 0, 1}},
            {{0, 2, 1}},
            {{1, 2, 0}},
            {{2, 1, 0}},
        }};
        REQUIRE(actual == expected);
        REQUIRE(threePlayerTablePermutation(6) == expected.front());
    }

    SECTION("gameId drives seating cycle across restarts")
    {
        REQUIRE(threePlayerTablePermutation(1) == threePlayerTablePermutation(static_cast<std::size_t>(1)));
        REQUIRE(threePlayerTablePermutation(2) == threePlayerTablePermutation(static_cast<std::size_t>(2)));
        REQUIRE(threePlayerTablePermutation(0) == threePlayerTablePermutation(static_cast<std::size_t>(6)));
        REQUIRE(threePlayerTablePermutation(1) == threePlayerTablePermutation(static_cast<std::size_t>(7)));
    }

    SECTION("beats")
    {
        REQUIRE_FALSE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_HEARTS, .best = PREF_EIGHT PREF_OF_ PREF_HEARTS, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));
        REQUIRE_FALSE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_HEARTS, .best = PREF_SEVEN PREF_OF_ PREF_HEARTS, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));
        REQUIRE_FALSE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_HEARTS, .best = PREF_SEVEN PREF_OF_ PREF_SPADES, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));

        REQUIRE(beats({.candidate = PREF_EIGHT PREF_OF_ PREF_HEARTS, .best = PREF_SEVEN PREF_OF_ PREF_HEARTS, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));
        REQUIRE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_HEARTS, .best = PREF_SEVEN PREF_OF_ PREF_SPADES, .leadSuit = PREF_HEARTS, .trump = ""}));
        REQUIRE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_SPADES, .best = PREF_EIGHT PREF_OF_ PREF_HEARTS, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));
        REQUIRE(beats({.candidate = PREF_SEVEN PREF_OF_ PREF_SPADES, .best = PREF_SEVEN PREF_OF_ PREF_HEARTS, .leadSuit = PREF_HEARTS, .trump = PREF_SPADES}));
    }

    SECTION("decideTrickWinner")
    {
        SECTION("higher rank wins last")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_EIGHT PREF_OF_ PREF_HEARTS},
                                       {.playerId = "3", .name = PREF_NINE  PREF_OF_ PREF_HEARTS}}, PREF_SPADES) == "3");
        }

        SECTION("higer rank wins first")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_NINE  PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_EIGHT PREF_OF_ PREF_HEARTS},
                                       {.playerId = "3", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS}}, PREF_SPADES) == "1");
        }

        SECTION("trump wins")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_NINE  PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_SEVEN PREF_OF_ PREF_SPADES},
                                       {.playerId = "3", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS}}, PREF_SPADES) == "2");
        }

        SECTION ("first lead wins")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_SEVEN PREF_OF_ PREF_DIAMONDS},
                                       {.playerId = "3", .name = PREF_SEVEN PREF_OF_ PREF_CLUBS}}, PREF_SPADES) == "1");
        }

        SECTION("higher rank wins second without trump")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_EIGHT PREF_OF_ PREF_HEARTS},
                                       {.playerId = "3", .name = PREF_EIGHT PREF_OF_ PREF_CLUBS}}, "") == "2");
        }
    }
}

TEST_CASE("calculateDealScore")
{
    using enum ContractLevel;
    using enum WhistingChoice;

    static constexpr auto de = "0-declarer";
    static constexpr auto w1 = "1-whister ";
    static constexpr auto w2 = "2-whister ";

    SECTION("declarer declares miser")
    {
        const auto [tricksDeclarer, tricksW1, dump, pool] = GENERATE(
            table<int, int, int, int>(
                {{ 0, 10,   0, 10},
                 { 1,  9,  10,  0},
                 { 2,  8,  20,  0},
                 { 3,  7,  30,  0},
                 { 4,  6,  40,  0},
                 { 5,  5,  50,  0},
                 { 6,  4,  60,  0},
                 { 7,  3,  70,  0},
                 { 8,  2,  80,  0},
                 { 9,  1,  90,  0},
                 {10,  0, 100,  0}}));
        const auto actual = calculateDealScore(
            {},
            { .id = de, .contractLevel = ContractLevel::Miser, .tricksTaken = tricksDeclarer},
            {{.id = w1, .choice = Whist,                       .tricksTaken = tricksW1},
             {.id = w2, .choice = Whist,                       .tricksTaken = 0}});
        const auto expected = DealScore{
            {de, {.dump = dump, .pool = pool, .whists = {}}},
            {w1, {.dump = 0,    .pool = 0,    .whists = {}}},
            {w2, {.dump = 0,    .pool = 0,    .whists = {}}},
        };
        REQUIRE(actual == expected);
    }

    SECTION("everyone fulfilled what declared")
    {
            const auto [contractLevel, tricksDeclarer, tricksW1, tricksW2, whistW1, whistW2, declarerPool] = GENERATE(
                table<ContractLevel, int,  int, int, int, int, int>({
                     {  Six, 6, 2, 2, 2 *  2, 2 *  2, 2},
                     {Seven, 7, 1, 2, 1 *  4, 2 *  4, 4},
                     {Eight, 8, 1, 1, 1 *  6, 1 *  6, 6},
                     { Nine, 9, 1, 0, 1 *  8, 0 *  8, 8},
            }));
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = contractLevel, .tricksTaken = tricksDeclarer}, {
                {.id = w1, .choice = Whist,                .tricksTaken = tricksW1},
                {.id = w2, .choice = Whist,                .tricksTaken = tricksW2},
            });
            const auto expected = DealScore{
                {de, {.dump = 0, .pool = declarerPool, .whists = {}}},
                {w1, {.dump = 0, .pool = 0,            .whists = whistW1 == 0 ? FinalWhists{} : FinalWhists{{de, whistW1}}}},
                {w2, {.dump = 0, .pool = 0,            .whists = whistW2 == 0 ? FinalWhists{} : FinalWhists{{de, whistW2}}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("declarer did not fulfill what declared")
    {
            const auto tricksDeclarer = 5;
            const auto tricksW1 = 3;
            const auto tricksW2 = 2;
            const auto [contractLevel, dump, whistW1, whistW2] = GENERATE(
                table<ContractLevel, int, int, int>(
                    {{  Six, 1 *  2, (tricksW1 *  2) + (1 *  2), (tricksW2 *  2) + (1 *  2)},
                     {Seven, 2 *  4, (tricksW1 *  4) + (2 *  4), (tricksW2 *  4) + (2 *  4)},
                     {Eight, 3 *  6, (tricksW1 *  6) + (3 *  6), (tricksW2 *  6) + (3 *  6)},
                     { Nine, 4 *  8, (tricksW1 *  8) + (4 *  8), (tricksW2 *  8) + (4 *  8)},
                     {  Ten, 5 * 10,                         0,                          0 },
            }));
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = contractLevel, .tricksTaken = tricksDeclarer}, {
                {.id = w1, .choice = Whist,                .tricksTaken = tricksW1},
                {.id = w2, .choice = Whist,                .tricksTaken = tricksW2},
            });
            const auto expected = DealScore{
                {de, {.dump = dump, .pool = 0, .whists = {}}},
                {w1, {.dump = 0,    .pool = 0, .whists = whistW1 == 0 ? FinalWhists{} : FinalWhists{{de, whistW1}}}},
                {w2, {.dump = 0,    .pool = 0, .whists = whistW2 == 0 ? FinalWhists{} : FinalWhists{{de, whistW2}}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("one whister did not fulfill what declared")
    {
            const auto [contractLevel, declarerPool, dumpW1] = GENERATE(
                table<ContractLevel, int, int>({
                    {  Six,  2, 4 *  2},
                    {Seven,  4, 2 *  4},
                    {Eight,  6, 1 *  6},
                    { Nine,  8, 1 *  8},
                    {  Ten, 10,      0},
            }));
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = contractLevel, .tricksTaken = 10}, {
                {.id = w1, .choice = Whist,                .tricksTaken = 0},
                {.id = w2, .choice = Pass,                 .tricksTaken = 0},
            });
            const auto expected = DealScore{
                {de, {.dump = 0,      .pool = declarerPool, .whists = {}}},
                {w1, {.dump = dumpW1, .pool = 0,            .whists = {}}},
                {w2, {.dump = 0,      .pool = 0,            .whists = {}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("pass whister tricks are credited to the active whister")
    {
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = Six,   .tricksTaken = 7}, {
                {.id = w1, .choice = Whist,        .tricksTaken = 1},
                {.id = w2, .choice = Pass,         .tricksTaken = 2},
            });
            const auto expected = DealScore{
                {de, {.dump = 0, .pool = 2, .whists = {}}},
                {w1, {.dump = 2, .pool = 0, .whists = {{de, 6}}}},
                {w2, {.dump = 0, .pool = 0, .whists = {}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("both whisters did not fulfill what declared")
    {
            const auto [contractLevel, declarerPool, dumpW] = GENERATE(
                table<ContractLevel, int, int>({
                    {  Six, 2, 2 *  2},
                    {Seven, 4, 1 *  4},
                    {Eight, 6, 1 *  6},
                    { Nine, 8, 1 *  8},
                    { Ten, 10,      0},
            }));
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = contractLevel, .tricksTaken = 10}, {
                {.id = w1, .choice = Whist, .tricksTaken = 0},
                {.id = w2, .choice = Whist, .tricksTaken = 0},
            });
            const auto expected = DealScore{
                {de, {.dump = 0, .pool = declarerPool, .whists = {}}},
                {w1, {.dump = dumpW, .pool = 0, .whists = {}}},
                {w2, {.dump = dumpW, .pool = 0, .whists = {}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("declarer with full pool helps an opponent with the largest pool")
    {
        const auto scoreSheet = ScoreSheet{
            {de, {.dump = {}, .pool = {10}, .whists = {}}},
            {w1, {.dump = {}, .pool = {4}, .whists = {}}},
            {w2, {.dump = {}, .pool = {2}, .whists = {}}},
        };

        const auto actual = calculateDealScore(
            scoreSheet,
            {.id = de, .contractLevel = Six, .tricksTaken = 6},
            {{.id = w1, .choice = Whist, .tricksTaken = 2}, {.id = w2, .choice = Whist, .tricksTaken = 2}});

        const auto expected = DealScore{
            {de, {.dump = 0, .pool = 0, .whists = {{w1, 20}}}},
            {w1, {.dump = 0, .pool = 2, .whists = {{de, 4}}}},
            {w2, {.dump = 0, .pool = 0, .whists = {{de, 4}}}},
        };

        REQUIRE(actual == expected);
    }

    SECTION("overflow fills all pools and subtracts the remainder from declarer dump")
    {
        const auto scoreSheet = ScoreSheet{
            {de, {.dump = {10}, .pool = {8}, .whists = {}}},
            {w1, {.dump = {}, .pool = {8}, .whists = {}}},
            {w2, {.dump = {}, .pool = {8}, .whists = {}}},
        };

        const auto actual = calculateDealScore(
            scoreSheet,
            {.id = de, .contractLevel = Ten, .tricksTaken = 10},
            {{.id = w1, .choice = Whist, .tricksTaken = 0}, {.id = w2, .choice = Whist, .tricksTaken = 0}});

        const auto expected = DealScore{
            {de, {.dump = -4, .pool = 2, .whists = {{w1, 20}, {w2, 20}}}},
            {w1, {.dump = 0, .pool = 2, .whists = {}}},
            {w2, {.dump = 0, .pool = 2, .whists = {}}},
        };

        REQUIRE(actual == expected);
    }
}
// clang-format on

TEST_CASE("calculateFinalResult")
{
    SECTION("filled")
    {
        const auto result = calculateFinalResult(
            {{"p0", {.dump = 12, .pool = 14, .whists = {{"p1", 12}, {"p2", 0}}}},
             {"p1", {.dump = 26, .pool = 8, .whists = {{"p0", 22}, {"p2", 0}}}},
             {"p2", {.dump = 6, .pool = 0, .whists = {{"p0", 22}, {"p1", 4}}}}});

        REQUIRE(result.at("p0") == 62);
        REQUIRE(result.at("p1") == -101);
        REQUIRE(result.at("p2") == 39);
        REQUIRE(result.at("p0") + result.at("p1") + result.at("p2") == 0);
    }

    SECTION("partially filled")
    {
        const auto result = calculateFinalResult(
            {{"p0", {.dump = 2, .pool = 0, .whists = {}}},
             {"p1", {.dump = 0, .pool = 0, .whists = {{"p0", 4}}}},
             {"p2", {.dump = 0, .pool = 0, .whists = {{"p0", 10}}}}});

        REQUIRE(result.at("p0") == -28);
        REQUIRE(result.at("p1") == 11);
        REQUIRE(result.at("p2") == 17);
        REQUIRE(result.at("p0") + result.at("p1") + result.at("p2") == 0);
    }
    SECTION("partially filled1")
    {
        const auto result = calculateFinalResult(
            {{"p0", {.dump = 0, .pool = 2, .whists = {{"p1", 110}, {"p2", 14}}}},
             {"p1", {.dump = 62, .pool = 0, .whists = {{"p0", 2}, {"p2", 12}}}},
             {"p2", {.dump = 6, .pool = 0, .whists = {{"p0", 4}, {"p1", 70}}}}});

        REQUIRE(result.at("p0") == 359);
        REQUIRE(result.at("p1") == -567);
        REQUIRE(result.at("p2") == 208);
        REQUIRE(result.at("p0") + result.at("p1") + result.at("p2") == 0);
    }

    SECTION("empty")
    { REQUIRE_NOTHROW(calculateFinalResult({})); }
}

TEST_CASE("makeFinalScore")
{
    SECTION("filled")
    {
        const auto scoreSheet = ScoreSheet{
            {"p0", {.dump = {1, 2, 3}, .pool = {4, 5, 6}, .whists = {{"p1", {7, 8, 9}}, {"p2", {10, 11, 12}}}}},
            {"p1",
             {.dump = {13, 14, 15}, .pool = {16, 17, 18}, .whists = {{"p0", {19, 20, 21}}, {"p2", {22, 23, 24}}}}},
            {"p2",
             {.dump = {25, 26, 27}, .pool = {28, 29, 30}, .whists = {{"p0", {31, 32, 33}}, {"p1", {34, 35, 36}}}}},
        };
        const auto result = makeFinalScore(scoreSheet);
        REQUIRE(result.at("p0").dump == 6);
        REQUIRE(result.at("p0").pool == 15);
        REQUIRE(result.at("p0").whists.at("p1") == 24);
        REQUIRE(result.at("p0").whists.at("p2") == 33);

        REQUIRE(result.at("p1").dump == 42);
        REQUIRE(result.at("p1").pool == 51);
        REQUIRE(result.at("p1").whists.at("p0") == 60);
        REQUIRE(result.at("p1").whists.at("p2") == 69);

        REQUIRE(result.at("p2").dump == 78);
        REQUIRE(result.at("p2").pool == 87);
        REQUIRE(result.at("p2").whists.at("p0") == 96);
        REQUIRE(result.at("p2").whists.at("p1") == 105);
    }

    SECTION("empty values")
    {
        const auto scoreSheet = ScoreSheet{
            {"p0", {.dump = {}, .pool = {}, .whists = {{"p1", {}}, {"p2", {}}}}},
            {"p1", {.dump = {}, .pool = {}, .whists = {{"p0", {}}, {"p2", {}}}}},
            {"p2", {.dump = {}, .pool = {}, .whists = {{"p0", {}}, {"p1", {}}}}},
        };
        const auto result = makeFinalScore(scoreSheet);
        REQUIRE(result.at("p0").dump == 0);
        REQUIRE(result.at("p0").pool == 0);
        REQUIRE(result.at("p0").whists.at("p1") == 0);
        REQUIRE(result.at("p0").whists.at("p2") == 0);

        REQUIRE(result.at("p1").dump == 0);
        REQUIRE(result.at("p1").pool == 0);
        REQUIRE(result.at("p1").whists.at("p0") == 0);
        REQUIRE(result.at("p1").whists.at("p2") == 0);

        REQUIRE(result.at("p2").dump == 0);
        REQUIRE(result.at("p2").pool == 0);
        REQUIRE(result.at("p2").whists.at("p0") == 0);
        REQUIRE(result.at("p2").whists.at("p1") == 0);
    }

    SECTION("empty whists")
    {
        const auto scoreSheet = ScoreSheet{
            {"p0", {.dump = {}, .pool = {}, .whists = {}}},
            {"p1", {.dump = {}, .pool = {}, .whists = {}}},
            {"p2", {.dump = {}, .pool = {}, .whists = {}}},
        };
        const auto result = makeFinalScore(scoreSheet);
        REQUIRE(result.at("p0").dump == 0);
        REQUIRE(result.at("p0").pool == 0);
        REQUIRE_THROWS(result.at("p0").whists.at("p1"));
        REQUIRE_THROWS(result.at("p0").whists.at("p2"));

        REQUIRE(result.at("p1").dump == 0);
        REQUIRE(result.at("p1").pool == 0);
        REQUIRE_THROWS(result.at("p1").whists.at("p0"));
        REQUIRE_THROWS(result.at("p1").whists.at("p2"));

        REQUIRE(result.at("p2").dump == 0);
        REQUIRE(result.at("p2").pool == 0);
        REQUIRE_THROWS(result.at("p2").whists.at("p0"));
        REQUIRE_THROWS(result.at("p2").whists.at("p1"));
    }

    SECTION("empty")
    { REQUIRE(std::empty(makeFinalScore({}))); }
}

TEST_CASE("auth")
{
    const auto hexStr = "b5bb9d8014a0f9b1d61e21e796d78dccdf1352f23cd32812f4850b878ae4944c"s;

    SECTION("hex2bytes & bytes2hex")
    {
        const auto bytes = std::vector<std::uint8_t>{0xB5, 0xBB, 0x9D, 0x80, 0x14, 0xA0, 0xF9, 0xB1, 0xD6, 0x1E, 0x21,
                                                     0xE7, 0x96, 0xD7, 0x8D, 0xCC, 0xDF, 0x13, 0x52, 0xF2, 0x3C, 0xD3,
                                                     0x28, 0x12, 0xF4, 0x85, 0x0B, 0x87, 0x8A, 0xE4, 0x94, 0x4C};
        const auto bytesStr = std::string{std::cbegin(bytes), std::cend(bytes)};
        REQUIRE(hex2bytes(hexStr) == bytesStr);
        REQUIRE(bytes2hex(bytesStr) == hexStr);
    }

    SECTION("generateToken")
    {
        const auto token0 = generateToken();
        const auto token1 = generateToken();
        REQUIRE(std::size(token0) == 32);
        REQUIRE(std::size(token1) == 32);
        REQUIRE(token0 != token1);
    }

    SECTION("hashToken")
    {
        const auto expectedHash = "2dc85e9a540c7016ac1e441d871c6c92b07b74416a5bb6622eeef4f579f46672"s;
        const auto actualHash = hashToken(hexStr);

        REQUIRE(std::size(expectedHash) == std::size(actualHash));
        REQUIRE(expectedHash == actualHash);
    }

    SECTION("generateUuid")
    {
        const auto uuid0 = generateUuid();
        const auto uuid1 = generateUuid();
        REQUIRE(std::size(uuid0) == 36);
        REQUIRE(std::size(uuid1) == 36);
        REQUIRE(uuid0 != uuid1);
    }

    SECTION("password")
    {
        const auto password = "aboba";
        REQUIRE(verifyPassword(password, hashPassword(password)));
    }

    SECTION("toBytes")
    {
        const auto str = "aboba"s;
        const auto view = "aboba"sv;
        const auto vec = std::vector<char>{'a', 'b', 'o', 'b', 'a', '\n'};
        const auto spanFromStr = toBytes(str);
        const auto spanFromView = toBytes(view);
        const auto spanFromVec = toBytes(vec);

        const auto strFromSpanStr = std::string{std::cbegin(spanFromStr), std::cend(spanFromStr)};
        const auto strFromSpanView = std::string{std::cbegin(spanFromView), std::cend(spanFromView)};
        const auto viewFromSpanView = std::string_view{std::cbegin(strFromSpanView), std::cend(strFromSpanView)};
        const auto vecFromSpanVec = std::vector<char>{std::cbegin(spanFromVec), std::cend(spanFromVec)};

        REQUIRE(str == strFromSpanStr);
        REQUIRE(view == viewFromSpanView);
        REQUIRE(vec == vecFromSpanVec);
    }
}

TEST_CASE("friends")
{
    auto data = GameData{};
    for (const auto* id : {"alice", "bob", "carol"}) { data.add_users()->set_player_id(id); }
    const auto friendsOf = [&](const std::string_view id) {
        return userByPlayerId(std::as_const(data), id)->get().friends() | rng::to<std::vector<std::string>>;
    };

    SECTION("addFriends is mutual and idempotent")
    {
        REQUIRE(addFriends(data, "alice", "bob"));
        REQUIRE(addFriends(data, "bob", "alice"));
        REQUIRE(areFriends(data, "alice", "bob"));
        REQUIRE(areFriends(data, "bob", "alice"));
        REQUIRE_FALSE(areFriends(data, "alice", "carol"));
        REQUIRE(friendsOf("alice") == std::vector<std::string>{"bob"});
        REQUIRE(friendsOf("bob") == std::vector<std::string>{"alice"});
        REQUIRE(friendsOf("carol").empty());
    }

    SECTION("addFriends rejects unknown users and self")
    {
        REQUIRE_FALSE(addFriends(data, "alice", "alice"));
        REQUIRE_FALSE(addFriends(data, "alice", "dave"));
        REQUIRE_FALSE(addFriends(data, "dave", "alice"));
        REQUIRE(friendsOf("alice").empty());
    }

    SECTION("removeFriends removes both sides")
    {
        REQUIRE(addFriends(data, "alice", "bob"));
        REQUIRE(addFriends(data, "alice", "carol"));
        REQUIRE(removeFriends(data, "bob", "alice"));
        REQUIRE_FALSE(areFriends(data, "alice", "bob"));
        REQUIRE_FALSE(areFriends(data, "bob", "alice"));
        REQUIRE(areFriends(data, "alice", "carol"));
        REQUIRE_FALSE(removeFriends(data, "alice", "bob"));
    }

    SECTION("removeFromAllFriends")
    {
        REQUIRE(addFriends(data, "alice", "bob"));
        REQUIRE(addFriends(data, "carol", "bob"));
        REQUIRE(addFriends(data, "alice", "carol"));
        removeFromAllFriends(data, "bob");
        REQUIRE(friendsOf("alice") == std::vector<std::string>{"carol"});
        REQUIRE(friendsOf("carol") == std::vector<std::string>{"alice"});
    }
}

TEST_CASE("seasons")
{
    auto data = GameData{};
    for (const auto* id : {"alice", "bob", "carol", "dave"}) {
        auto& user = *data.add_users();
        user.set_player_id(id);
        user.set_player_name(id);
    }
    const auto play = [&](const std::int32_t gameId, const std::array<std::int32_t, 3> mmr) {
        static constexpr auto ids = std::array{"alice", "bob", "carol"};
        for (auto i = 0uz; i < std::size(ids); ++i) {
            auto game = makeUserGame(gameId, GameType::RANKED, 1000 + gameId);
            game.set_mmr(mmr[i]);
            addOrUpdateUserGame(data, ids[i], game);
        }
    };
    const auto places = [&](const std::int32_t seasonId) {
        const auto standings = seasonStandings(data, seasonId);
        return standings
            | rv::transform([](const SeasonStanding& s) { return std::tuple{s.playerId, s.mmr, s.games, s.place}; })
            | rng::to_vector;
    };
    using Places = std::vector<std::tuple<std::string, std::int32_t, std::int32_t, std::int32_t>>;
    using HalfStars = std::map<PlayerId, std::int32_t>;
    // {season, place} of every award of the player
    const auto awardsOf = [&](const PlayerId& playerId) {
        const auto awards = seasonAwardsByPlayerId(data);
        auto result = std::vector<std::pair<std::int32_t, std::int32_t>>{};
        if (not awards.contains(playerId)) { return result; }
        for (const auto& award : awards.at(playerId).awards()) { result.emplace_back(award.season(), award.place()); }
        return result;
    };
    using Awards = std::vector<std::pair<std::int32_t, std::int32_t>>;
    const auto userGameIds = [&](const PlayerId& playerId) {
        auto msg = Message{};
        REQUIRE(msg.ParseFromString(makeUserGames(data, playerId)));
        const auto games = makeMethod<UserGames>(msg);
        REQUIRE(games);
        return games->games() | rv::transform(&UserGame::id) | rng::to_vector;
    };

    SECTION("without seasons everything is the season #1 and nobody has stars")
    {
        play(1, {100, -30, -70});
        play(2, {-10, 50, -40});
        REQUIRE(currentSeasonId(data) == FirstSeasonId);
        REQUIRE(seasonIdByGameId(data, 1) == FirstSeasonId);
        REQUIRE(seasonIdByGameId(data, 2) == FirstSeasonId);
        REQUIRE(seasonMmr(data, "alice", FirstSeasonId) == 90);
        REQUIRE(places(FirstSeasonId) == Places{{"alice", 90, 2, 1}, {"bob", 20, 2, 2}, {"carol", -110, 2, 3}});
        REQUIRE(halfStarsByPlayerId(data).empty());
        REQUIRE(userGameIds("alice") == std::vector{1, 2});
        REQUIRE(lastGameId(data) == 2);
    }

    SECTION("a new season starts from zero and awards the finished one")
    {
        play(1, {100, -30, -70});
        play(2, {-10, 50, -40});
        const auto season = startNewSeason(data, 5000);
        REQUIRE(season.id() == 2);
        REQUIRE(season.started() == 5000);
        REQUIRE(season.first_game_id() == 3);
        REQUIRE(data.seasons_size() == 2);
        REQUIRE(data.seasons(0).id() == FirstSeasonId);
        REQUIRE(data.seasons(0).started() == 1001); // the first game
        REQUIRE(currentSeasonId(data) == 2);

        REQUIRE(seasonMmr(data, "alice", 2) == 0);
        REQUIRE(places(2).empty());
        REQUIRE(userGameIds("alice").empty());
        REQUIRE(seasonMmr(data, "alice", 1) == 90); // the finished season is kept
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", WinnerHalfStars}, {"bob", RunnerUpHalfStars}});

        play(3, {-20, -40, 60});
        REQUIRE(seasonIdByGameId(data, 2) == 1);
        REQUIRE(seasonIdByGameId(data, 3) == 2);
        REQUIRE(seasonMmr(data, "carol", 2) == 60);
        REQUIRE(seasonMmr(data, "carol", 1) == -110);
        REQUIRE(userGameIds("carol") == std::vector{3});
        REQUIRE(places(2) == Places{{"carol", 60, 1, 1}, {"alice", -20, 1, 2}, {"bob", -40, 1, 3}});
        // the current season awards nothing until it is finished
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", WinnerHalfStars}, {"bob", RunnerUpHalfStars}});
    }

    SECTION("a season is dated by its first and last games")
    {
        using TimeSpan = std::optional<std::pair<std::int64_t, std::int64_t>>;
        REQUIRE(seasonGamesTimeSpan(data, FirstSeasonId) == TimeSpan{});
        play(1, {100, -30, -70});
        play(2, {-10, 50, -40});
        REQUIRE(seasonGamesTimeSpan(data, FirstSeasonId) == TimeSpan{{1001, 1002}});
        startNewSeason(data, 5000);
        REQUIRE(seasonGamesTimeSpan(data, 1) == TimeSpan{{1001, 1002}});
        REQUIRE(seasonGamesTimeSpan(data, 2) == TimeSpan{}); // nothing is played yet
        play(3, {-20, -40, 60});
        REQUIRE(seasonGamesTimeSpan(data, 2) == TimeSpan{{1003, 1003}});
    }

    SECTION("stars add up over the seasons")
    {
        play(1, {100, -30, -70});
        startNewSeason(data, 5000);
        play(2, {-10, 50, -40}); // bob, alice, carol
        startNewSeason(data, 6000);
        play(3, {30, 20, -50}); // alice, bob, carol
        startNewSeason(data, 7000);
        REQUIRE(currentSeasonId(data) == 4);
        // alice: 1st, 2nd, 1st; bob: 2nd, 1st, 2nd
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", 5}, {"bob", 4}});
        REQUIRE(awardsOf("alice") == Awards{{1, WinnerPlace}, {2, RunnerUpPlace}, {3, WinnerPlace}});
        REQUIRE(awardsOf("bob") == Awards{{1, RunnerUpPlace}, {2, WinnerPlace}, {3, RunnerUpPlace}});
        REQUIRE(awardsOf("carol").empty());
        REQUIRE(totalHalfStars(seasonAwardsByPlayerId(data).at("alice")) == 5);
    }

    SECTION("those who did not play in a season are not ranked")
    {
        play(1, {-100, -30, 130});
        REQUIRE(rng::none_of(seasonStandings(data, 1), equalTo(std::string{"dave"}), &SeasonStanding::playerId));
        startNewSeason(data, 5000);
        REQUIRE_FALSE(halfStarsByPlayerId(data).contains("dave"));
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"carol", WinnerHalfStars}, {"bob", RunnerUpHalfStars}});
    }

    SECTION("players with equal MMR share a place")
    {
        play(1, {50, 50, -100});
        REQUIRE(places(1) == Places{{"alice", 50, 1, 1}, {"bob", 50, 1, 1}, {"carol", -100, 1, 3}});
        startNewSeason(data, 5000);
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", WinnerHalfStars}, {"bob", WinnerHalfStars}});
        play(2, {80, -40, -40});
        startNewSeason(data, 6000);
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", 4}, {"bob", 3}, {"carol", RunnerUpHalfStars}});
    }

    SECTION("nobody is awarded when all are level")
    {
        play(1, {0, 0, 0});
        startNewSeason(data, 5000);
        REQUIRE(halfStarsByPlayerId(data).empty());
    }

    SECTION("an empty season keeps the game IDs of the next one apart")
    {
        play(1, {100, -30, -70});
        startNewSeason(data, 5000);
        startNewSeason(data, 6000); // nothing was played in the season #2
        REQUIRE(data.seasons(1).first_game_id() == 2);
        REQUIRE(data.seasons(2).first_game_id() == 2);
        play(2, {10, 20, -30});
        REQUIRE(seasonIdByGameId(data, 2) == 3);
        REQUIRE(places(2).empty());
        REQUIRE(halfStarsByPlayerId(data) == HalfStars{{"alice", WinnerHalfStars}, {"bob", RunnerUpHalfStars}});
    }

    SECTION("a new game never gets an ID of a finished season")
    {
        play(1, {100, -30, -70});
        play(2, {-10, 50, -40});
        startNewSeason(data, 5000);
        for (auto& user : *data.mutable_users()) { user.clear_games(); }
        REQUIRE(lastGameId(data) == 2);
        REQUIRE(seasonIdByGameId(data, lastGameId(data) + 1) == 2);
    }

    SECTION("removeLastSeason merges the games back")
    {
        REQUIRE_FALSE(removeLastSeason(data));
        play(1, {100, -30, -70});
        startNewSeason(data, 5000);
        play(2, {-10, 50, -40});
        REQUIRE(removeLastSeason(data));
        REQUIRE(currentSeasonId(data) == FirstSeasonId);
        REQUIRE(seasonMmr(data, "alice", FirstSeasonId) == 90);
        REQUIRE(halfStarsByPlayerId(data).empty());
        REQUIRE(userGameIds("alice") == std::vector{1, 2});
        REQUIRE_FALSE(removeLastSeason(data)); // the season #1 always stays
    }
}

TEST_CASE("the store finds the users as a scan does")
{
    auto store = GameStore{};
    auto& data = store.data;
    const auto add = [&](const std::string_view id, const std::string_view name) {
        auto& user = *data.add_users();
        user.set_player_id(std::string{id});
        user.set_player_name(std::string{name});
    };
    const auto idOf = [&](const PlayerIdView id) -> std::optional<int> {
        const auto byStore = userByPlayerId(std::as_const(store), id);
        const auto byScan = userByPlayerId(std::as_const(data), id);
        REQUIRE(byStore.has_value() == byScan.has_value());
        if (not byStore) { return std::nullopt; }
        REQUIRE(&byStore->get() == &byScan->get());
        return static_cast<int>(rng::distance(
            rng::begin(data.users()), rng::find(data.users(), &byStore->get(), [](const User& u) { return &u; })));
    };
    add("id-a", "anna");
    add("id-b", "boris");
    add("id-a", "anna-2"); // the first one is found
    REQUIRE(idOf("id-a") == 0);
    REQUIRE(idOf("id-b") == 1);
    REQUIRE_FALSE(idOf("id-c"));
    REQUIRE(userPlayerId(store, "boris") == "id-b");
    REQUIRE(userPlayerId(store, "anna-2") == "id-a");
    REQUIRE_FALSE(userPlayerId(store, "clara"));

    SECTION("a user added later is found")
    {
        add("id-c", "clara");
        REQUIRE(idOf("id-c"));
        REQUIRE(userPlayerId(store, "clara") == "id-c");
        userByPlayerId(store, "id-c")->get().set_password("hash");
        REQUIRE(playerPasswordHash(store, "clara") == "hash");
    }

    SECTION("the users replaced or removed are noticed")
    {
        data.mutable_users()->DeleteSubrange(0, 1);
        REQUIRE(idOf("id-b"));
        REQUIRE(idOf("id-a")); // the former third one
        data.clear_users();
        add("id-d", "dmitri");
        add("id-e", "elena");
        add("id-f", "fedir");
        REQUIRE_FALSE(idOf("id-b"));
        REQUIRE(idOf("id-d"));
        REQUIRE(idOf("id-f"));
    }
}

TEST_CASE("the store finds the games as a scan does")
{
    auto store = GameStore{};
    auto& data = store.data;
    const auto add = [&](const std::int32_t id) { data.add_games()->set_id(id); };
    const auto positionOf = [&](const std::int32_t id) -> std::optional<int> {
        const auto byStore = store.gameIndex.find(data, id);
        const auto byScan = rng::find(data.games(), id, &Game::id);
        REQUIRE(byStore.has_value() == (byScan != rng::end(data.games())));
        if (not byStore) { return std::nullopt; }
        REQUIRE(*byStore == static_cast<int>(rng::distance(rng::begin(data.games()), byScan)));
        return byStore;
    };
    // many tables play at once: a game that started earlier may get its first deal later
    add(3);
    add(1);
    add(5);
    add(2);
    add(3); // the first one is found
    REQUIRE(positionOf(3) == 0);
    REQUIRE(positionOf(1) == 1);
    REQUIRE(positionOf(5) == 2);
    REQUIRE(positionOf(2) == 3);
    REQUIRE_FALSE(positionOf(4));

    SECTION("a game added later is found")
    {
        add(4);
        REQUIRE(positionOf(4) == 5);
        REQUIRE(&store.gameById(4) == &data.games(5));
        REQUIRE(std::size(data.games()) == 6);
    }

    SECTION("a game added through the store is found")
    {
        auto& game = store.gameById(7);
        REQUIRE(game.id() == 7);
        REQUIRE(&game == &data.games(5));
        REQUIRE(positionOf(7) == 5);
        REQUIRE(&store.gameById(7) == &game); // not added again
        REQUIRE(store.gameById(6).id() == 6);
        REQUIRE(positionOf(6) == 6);
        REQUIRE(&store.gameById(1) == &data.games(1));
        REQUIRE(std::size(data.games()) == 7);
    }

    SECTION("the games replaced or removed are noticed")
    {
        data.mutable_games()->DeleteSubrange(0, 1); // fewer games
        REQUIRE(positionOf(1) == 0);
        REQUIRE(positionOf(3) == 3); // the former fifth one
        data.clear_games();
        REQUIRE_FALSE(positionOf(1));
        for (const auto id : {1, 2, 3, 5}) { add(id); }
        REQUIRE(positionOf(5) == 3);
        // as many games, other ones: the entries are stale
        data.clear_games();
        for (const auto id : {5, 3, 2, 1}) { add(id); }
        REQUIRE(positionOf(5) == 0);
        REQUIRE(positionOf(1) == 3);
        REQUIRE(&store.gameById(2) == &data.games(2));
        REQUIRE(std::size(data.games()) == 4);
    }
}

TEST_CASE("the store records the deals as the functions of the data do")
{
    auto store = GameStore{};
    auto data = GameData{};
    const auto hands = std::vector<std::pair<PlayerId, std::vector<CardName>>>{
        {"alice", {"7_of_spades", "8_of_spades"}}, {"bob", {"9_of_spades"}}, {"carol", {"ace_of_hearts"}}};
    const auto talon = std::vector<CardName>{"king_of_clubs", "queen_of_clubs"};
    const auto discarded = std::vector<CardName>{"7_of_spades", "king_of_clubs"};
    const auto choices = std::vector<std::pair<PlayerId, std::string>>{{"alice", "6S"}, {"bob", "pass"}};
    const auto tricks = std::vector<std::pair<PlayerId, int>>{{"alice", 6}, {"bob", 2}, {"carol", 2}};
    auto scores = std::vector<std::pair<PlayerId, DealPlayerScore>>{{"alice", {}}, {"bob", {}}};
    scores[0].second.set_pool(2);
    scores[1].second.set_whists(4);
    scores[1].second.set_mmr(-3);
    const auto trickHistory = std::vector<DealTrickEntry>{
        {.plays = {{"alice", "7_of_spades"}, {"bob", "9_of_spades"}}, .winnerPlayerId = "bob"}};
    // the same bytes for the same data, whatever the order of the maps
    const auto bytesOf = [](const auto& message) {
        auto result = std::string{};
        {
            auto out = google::protobuf::io::StringOutputStream{&result};
            auto coded = google::protobuf::io::CodedOutputStream{&out};
            coded.SetSerializationDeterministic(true);
            REQUIRE(message.SerializeToCodedStream(&coded));
        }
        return result;
    };
    const auto start = [&](const std::int32_t gameId, const std::int32_t dealId) {
        addOrUpdateGameDeal(store, gameId, dealId, hands, talon, {});
        addOrUpdateGameDeal(data, gameId, dealId, hands, talon, {});
    };
    const auto finish = [&](const std::int32_t gameId, const std::int32_t dealId) {
        addOrUpdateGameDeal(store, gameId, dealId, hands, talon, discarded);
        addOrUpdateGameDeal(data, gameId, dealId, hands, talon, discarded);
        const auto& byStore
            = addOrUpdateGameDealResult(store, gameId, dealId, "alice", "6S", choices, tricks, scores, trickHistory);
        const auto& byData
            = addOrUpdateGameDealResult(data, gameId, dealId, "alice", "6S", choices, tricks, scores, trickHistory);
        REQUIRE(bytesOf(byStore) == bytesOf(byData));
        REQUIRE(&byStore == &*rng::find(rng::find(store.data.games(), gameId, &Game::id)->deals(), dealId, &Deal::id));
    };
    // the deals of three tables, taking turns; the game #2 gets its first deal after the game #3
    start(3, 1);
    start(1, 1);
    finish(3, 1);
    start(2, 1);
    start(3, 2);
    finish(1, 1);
    finish(2, 1);
    start(1, 2);
    finish(3, 2);
    finish(3, 2); // again: nothing is added
    finish(4, 1); // a result without the deal recorded first

    REQUIRE(rng::equal(store.data.games() | rv::transform(&Game::id), std::array{3, 1, 2, 4}));
    REQUIRE(std::size(store.data.games(0).deals()) == 2);
    REQUIRE(bytesOf(store.data) == bytesOf(data));
}

TEST_CASE("the store keeps the current season up to date")
{
    auto store = GameStore{};
    auto& data = store.data;
    for (const auto* id : {"alice", "bob"}) {
        auto& user = *data.add_users();
        user.set_player_id(id);
        user.set_player_name(id);
    }
    // the store must tell what is computed from the whole history
    const auto isUpToDate = [&] {
        for (const auto* id : {"alice", "bob", "nobody"}) {
            const auto season = currentSeasonId(data);
            REQUIRE(store.currentSeasonMmr(id) == seasonMmr(data, id, season));
            auto msg = Message{};
            REQUIRE(msg.ParseFromString(makeUserGames(data, id)));
            REQUIRE(
                store.currentSeasonGames(id).SerializeAsString() == makeMethod<UserGames>(msg)->SerializeAsString());
        }
        return true;
    };
    const auto record = [&](const PlayerIdView id, const std::int32_t gameId, const std::int32_t mmr) {
        auto game = makeUserGame(gameId, GameType::RANKED, 1000 + gameId);
        game.set_mmr(mmr);
        store.recordUserGame(id, game);
    };
    store.prepareSeasons();

    record("alice", 1, 0); // the game starts
    record("alice", 1, 40); // a deal
    record("alice", 1, -10); // another deal, the total changes
    record("bob", 1, 10);
    record("alice", 2, 25);
    record("nobody", 3, 99); // unknown: ignored
    REQUIRE(store.currentSeasonMmr("alice") == 15);
    REQUIRE(isUpToDate());

    startNewSeason(data, 5000); // in memory, as pref-cli does in the file
    record("alice", 3, 7);
    record("bob", 1, 20); // a game of the finished season changes only the history
    REQUIRE(store.currentSeasonMmr("alice") == 7);
    REQUIRE(store.currentSeasonMmr("bob") == 0);
    REQUIRE(seasonMmr(data, "bob", FirstSeasonId) == 20);
    REQUIRE(isUpToDate());

    REQUIRE(removeLastSeason(data));
    REQUIRE(isUpToDate());
    record("bob", 4, 5);
    startNewSeason(data, 6000); // as many seasons as before the removal, starting with another game
    REQUIRE(store.currentSeasonMmr("bob") == 0);
    REQUIRE(isUpToDate());
}

TEST_CASE("formatSeasonDuration")
{
    static constexpr auto day = std::int64_t{86'400};
    static constexpr auto start = 1'770'336'000 + 20 * 3600; // Feb 6, 2026, 20:00
    REQUIRE(formatSeasonDuration(start, start) == "1 day");
    REQUIRE(formatSeasonDuration(start, start + 3 * 3600) == "1 day"); // the same evening
    REQUIRE(formatSeasonDuration(start, start + 5 * 3600) == "2 days"); // after midnight
    REQUIRE(formatSeasonDuration(start, start + 3 * day) == "4 days");
    REQUIRE(formatSeasonDuration(start, start + 29 * day) == "30 days");
    REQUIRE(formatSeasonDuration(start, start + 30 * day) == "1 month");
    REQUIRE(formatSeasonDuration(start, start + 78 * day) == "2.6 months"); // Feb 6 - Apr 25
    REQUIRE(formatSeasonDuration(start, start + 90 * day) == "3 months");
    REQUIRE(formatSeasonDuration(start, start + 400 * day) == "13.2 months");
    REQUIRE(formatSeasonDuration(start, start - day) == "1 day"); // never negative
}

TEST_CASE("formatStars")
{
    REQUIRE(formatStars(-1).empty());
    REQUIRE(formatStars(0).empty());
    REQUIRE(formatStars(1) == "★½");
    REQUIRE(formatStars(2) == "★1");
    REQUIRE(formatStars(3) == "★1½");
    REQUIRE(formatStars(4) == "★2");
    REQUIRE(formatStars(21) == "★10½");
}

TEST_CASE("progression")
{
    SECTION("arithmetic")
    {
        STATIC_REQUIRE(progressionTerm(1, {.prog = Progression::Arithmetic, .first = 1, .step = 1}) == 1);
        STATIC_REQUIRE(progressionTerm(2, {.prog = Progression::Arithmetic, .first = 1, .step = 1}) == 2);
        STATIC_REQUIRE(progressionTerm(3, {.prog = Progression::Arithmetic, .first = 1, .step = 1}) == 3);

        STATIC_REQUIRE(progressionTerm(1, {.prog = Progression::Arithmetic, .first = 2, .step = 2}) == 2);
        STATIC_REQUIRE(progressionTerm(2, {.prog = Progression::Arithmetic, .first = 2, .step = 2}) == 4);
        STATIC_REQUIRE(progressionTerm(3, {.prog = Progression::Arithmetic, .first = 2, .step = 2}) == 6);
    }

    SECTION("geometric")
    {
        STATIC_REQUIRE(progressionTerm(1, {.prog = Progression::Geometric, .first = 2, .step = 2}) == 2);
        STATIC_REQUIRE(progressionTerm(2, {.prog = Progression::Geometric, .first = 2, .step = 2}) == 4);
        STATIC_REQUIRE(progressionTerm(3, {.prog = Progression::Geometric, .first = 2, .step = 2}) == 8);
    }
}

} // namespace pref
