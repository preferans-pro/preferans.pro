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

    SECTION("the forehand of the three-player seating changes every game")
    {
        for (auto i = 0uz; i < 12; ++i) {
            REQUIRE(threePlayerTablePermutation(i).front() != threePlayerTablePermutation(i + 1).front());
        }
    }

    SECTION("fourPlayerTablePermutation cycles through all 24 seatings")
    {
        auto seen = std::set<FourPlayerSeatingPermutation>{};
        for (auto i = 0uz; i < 24; ++i) {
            auto sorted = fourPlayerTablePermutation(i);
            rng::sort(sorted);
            REQUIRE(sorted == FourPlayerSeatingPermutation{{0, 1, 2, 3}});
            seen.insert(fourPlayerTablePermutation(i));
        }
        REQUIRE(std::size(seen) == 24);
        REQUIRE(fourPlayerTablePermutation(24) == fourPlayerTablePermutation(0));
    }

    SECTION("the forehand of the four-player seating changes every game and takes every seat in turn")
    {
        for (auto i = 0uz; i < 48; ++i) {
            REQUIRE(fourPlayerTablePermutation(i).front() != fourPlayerTablePermutation(i + 1).front());
            REQUIRE(fourPlayerTablePermutation(i).front() == i % 4);
        }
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

        SECTION("three-player all-pass talon sets suit only")
        {
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_SPADES},
                                       {.playerId = "2", .name = PREF_KING  PREF_OF_ PREF_SPADES},
                                       {.playerId = "3", .name = PREF_ACE   PREF_OF_ PREF_HEARTS}},
                                      "",
                                      PREF_ACE PREF_OF_ PREF_SPADES) == "2");
        }

        SECTION("four-player all-pass talon plays for dealer")
        {
            const auto dealer = std::optional<Player::Id>{"dealer"};
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_SPADES},
                                       {.playerId = "2", .name = PREF_EIGHT PREF_OF_ PREF_SPADES},
                                       {.playerId = "3", .name = PREF_JACK  PREF_OF_ PREF_SPADES}},
                                      "",
                                      PREF_QUEEN PREF_OF_ PREF_SPADES,
                                      dealer) == "dealer");
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_ACE   PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_ACE   PREF_OF_ PREF_DIAMONDS},
                                       {.playerId = "3", .name = PREF_ACE   PREF_OF_ PREF_CLUBS}},
                                      "",
                                      PREF_QUEEN PREF_OF_ PREF_SPADES,
                                      dealer) == "dealer");
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_SPADES},
                                       {.playerId = "2", .name = PREF_KING  PREF_OF_ PREF_SPADES},
                                       {.playerId = "3", .name = PREF_JACK  PREF_OF_ PREF_SPADES}},
                                      "",
                                      PREF_QUEEN PREF_OF_ PREF_SPADES,
                                      dealer) == "2");
            REQUIRE(decideTrickWinner({{.playerId = "1", .name = PREF_SEVEN PREF_OF_ PREF_HEARTS},
                                       {.playerId = "2", .name = PREF_EIGHT PREF_OF_ PREF_HEARTS},
                                       {.playerId = "3", .name = PREF_NINE  PREF_OF_ PREF_HEARTS}},
                                      "",
                                      "",
                                      dealer) == "3");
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
    static constexpr auto dl = "3-dealer  ";

    SECTION("four players: dealer gets consolation on failed 6-9 contracts, 0 otherwise, and American aid when pool is open")
    {
        // Made contract: dealer gets 0
        const auto made = calculateDealScore(
            {},
            {.id = de, .contractLevel = Six, .tricksTaken = 6},
            {{.id = w1, .choice = Whist, .tricksTaken = 2}, {.id = w2, .choice = Whist, .tricksTaken = 2}},
            std::string{dl});
        REQUIRE(made.at(dl) == DealScoreEntry{});
        REQUIRE(made.at(de).pool == 2);

        // Made contract where a whister fails: dealer gets 0
        const auto whisterFailed = calculateDealScore(
            {},
            {.id = de, .contractLevel = Six, .tricksTaken = 7},
            {{.id = w1, .choice = Whist, .tricksTaken = 3}, {.id = w2, .choice = Pass, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(whisterFailed.at(dl) == DealScoreEntry{});

        // Failed 6-contract down 1: all other players (including dealer) get consolation
        const auto failed = calculateDealScore(
            {},
            {.id = de, .contractLevel = Six, .tricksTaken = 5},
            {{.id = w1, .choice = Whist, .tricksTaken = 3}, {.id = w2, .choice = Whist, .tricksTaken = 2}},
            std::string{dl});
        REQUIRE(failed.at(dl).dump == 0);
        REQUIRE(failed.at(dl).pool == 0);
        REQUIRE(failed.at(dl).whists.at(de) == 2);
        REQUIRE(failed.at(w1).whists.at(de) == 8);
        REQUIRE(failed.at(w2).whists.at(de) == 6);

        // Failed 8-contract down 2 with one whister and one passer: passer and dealer each get 2 * 6 = 12
        const auto failedEight = calculateDealScore(
            {},
            {.id = de, .contractLevel = Eight, .tricksTaken = 6},
            {{.id = w1, .choice = Whist, .tricksTaken = 4}, {.id = w2, .choice = Pass, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(failedEight.at(dl).dump == 0);
        REQUIRE(failedEight.at(dl).pool == 0);
        REQUIRE(failedEight.at(dl).whists.at(de) == 12);
        REQUIRE(failedEight.at(w2).whists.at(de) == 12);
        REQUIRE(failedEight.at(w1).whists.at(de) == 36);

        // Failed 10-contract: no consolation to active defenders or dealer
        const auto failedTen = calculateDealScore(
            {},
            {.id = de, .contractLevel = Ten, .tricksTaken = 9},
            {{.id = w1, .choice = Whist, .tricksTaken = 1}, {.id = w2, .choice = Pass, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(failedTen.at(dl) == DealScoreEntry{});

        // Down three: dealer gets 0
        const auto down3 = calculateDealScore(
            {},
            {.id = de, .contractLevel = Seven, .tricksTaken = 4, .isDownThreeTricks = true},
            {{.id = w1, .choice = Pass, .tricksTaken = 0}, {.id = w2, .choice = Pass, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(down3.at(dl) == DealScoreEntry{});
        REQUIRE(down3.at(de).dump == 12);

        // Miser: dealer gets 0
        const auto miser = calculateDealScore(
            {},
            {.id = de, .contractLevel = Miser, .tricksTaken = 1},
            {{.id = w1, .choice = Whist, .tricksTaken = 9}, {.id = w2, .choice = Whist, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(miser.at(dl) == DealScoreEntry{});
        REQUIRE(miser.at(de).dump == 10);

        // American aid: de, w1, w2 have 10 in pool; dealer has 8 -> aid flows to dealer!
        const auto sheet = ScoreSheet{
            {de, {.dump = {}, .pool = {10}, .whists = {}}},
            {w1, {.dump = {}, .pool = {10}, .whists = {}}},
            {w2, {.dump = {}, .pool = {10}, .whists = {}}},
            {dl, {.dump = {}, .pool = {8}, .whists = {}}},
        };
        const auto aid = calculateDealScore(
            sheet,
            {.id = de, .contractLevel = Six, .tricksTaken = 6},
            {{.id = w1, .choice = Whist, .tricksTaken = 2}, {.id = w2, .choice = Whist, .tricksTaken = 2}},
            std::string{dl});
        REQUIRE(aid.at(dl).pool == 2);
        REQUIRE(aid.at(de).whists.at(dl) == 20);
    }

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
            const auto [contractLevel, declarerPool, dumpW1, dumpW2] = GENERATE(
                table<ContractLevel, int, int, int>({
                    {  Six,  2, 2 * 2, 2 * 2},
                    {Seven,  4, 1 * 4, 1 * 4},
                    {Eight,  6,     0, 1 * 6},
                    { Nine,  8,     0, 1 * 8},
                    {  Ten, 10,     0,     0},
                }));
            const auto actual = calculateDealScore(
                {},
                {.id = de, .contractLevel = contractLevel, .tricksTaken = 10}, {
                {.id = w1, .choice = Whist, .tricksTaken = 0},
                {.id = w2, .choice = Whist, .tricksTaken = 0},
            });
            const auto expected = DealScore{
                {de, {.dump = 0,      .pool = declarerPool, .whists = {}}},
                {w1, {.dump = dumpW1, .pool = 0,            .whists = {}}},
                {w2, {.dump = dumpW2, .pool = 0,            .whists = {}}},
            };
        REQUIRE(actual == expected);
    }

    SECTION("six-contract both-whist dump is capped at combined shortfall")
    {
        const auto [tricksDeclarer, tricksW1, tricksW2, dumpW1, dumpW2] = GENERATE(
            table<int, int, int, int, int>({
                {6, 4, 0, 0, 0},
                {6, 3, 1, 0, 0},
                {6, 2, 2, 0, 0},
                {7, 3, 0, 0, 2},
                {7, 0, 3, 2, 0},
                {7, 2, 1, 0, 2},
                {7, 1, 2, 2, 0},
                {8, 2, 0, 0, 4},
                {8, 1, 1, 2, 2},
                {9, 1, 0, 2, 4},
            }));
        const auto actual = calculateDealScore(
            {},
            {.id = de, .contractLevel = Six, .tricksTaken = tricksDeclarer},
            {{.id = w1, .choice = Whist, .tricksTaken = tricksW1},
             {.id = w2, .choice = Whist, .tricksTaken = tricksW2}});
        auto expected = DealScore{
            {de, {.dump = 0,      .pool = 2, .whists = {}}},
            {w1, {.dump = dumpW1, .pool = 0, .whists = {}}},
            {w2, {.dump = dumpW2, .pool = 0, .whists = {}}},
        };
        if (tricksW1 > 0) { expected.at(w1).whists.emplace(de, tricksW1 * 2); }
        if (tricksW2 > 0) { expected.at(w2).whists.emplace(de, tricksW2 * 2); }
        REQUIRE(actual == expected);
    }

    SECTION("lone whister on eight or nine still pays full dump when failing")
    {
        const auto [contractLevel, price, firstWhists] = GENERATE(
            table<ContractLevel, int, bool>({
                {Eight, 6, true},
                {Eight, 6, false},
                { Nine, 8, true},
                { Nine, 8, false},
            }));
        const auto actual = calculateDealScore(
            {},
            {.id = de, .contractLevel = contractLevel, .tricksTaken = 10},
            {{.id = w1, .choice = firstWhists ? Whist : Pass, .tricksTaken = 0},
             {.id = w2, .choice = firstWhists ? Pass : Whist, .tricksTaken = 0}});
        REQUIRE(actual.at(w1).dump == (firstWhists ? price : 0));
        REQUIRE(actual.at(w2).dump == (firstWhists ? 0 : price));
    }

    SECTION("four players: only second whister pays dump on eight and nine")
    {
        const auto [contractLevel, price] = GENERATE(table<ContractLevel, int>({{Eight, 6}, {Nine, 8}}));
        const auto actual = calculateDealScore(
            {},
            {.id = de, .contractLevel = contractLevel, .tricksTaken = 10},
            {{.id = w1, .choice = Whist, .tricksTaken = 0},
             {.id = w2, .choice = Whist, .tricksTaken = 0}},
            std::string{dl});
        REQUIRE(actual.at(w1) == DealScoreEntry{});
        REQUIRE(actual.at(w2) == DealScoreEntry{.dump = price, .pool = 0, .whists = {}});
        REQUIRE(actual.at(dl) == DealScoreEntry{});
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

    SECTION("four players")
    {
        // p0 dump 4 (net +4 -> 10/player), p1 dump 1 (net +1 -> round(10/4)=3/player), p2 dump 2 (net +2 -> 5/player)
        // p3 dump 0, pool 10 for all -> 0 pool net; verify zero-sum and half-up rounding
        const auto result = calculateFinalResult(
            {{"p0", {.dump = 4, .pool = 10, .whists = {{"p1", 12}}}},
             {"p1", {.dump = 1, .pool = 10, .whists = {{"p0", 4}, {"p2", 6}}}},
             {"p2", {.dump = 2, .pool = 10, .whists = {{"p3", 8}}}},
             {"p3", {.dump = 0, .pool = 10, .whists = {}}}});

        // Dump whists: p0 gives 10 to each of p1,p2,p3 (-30); p1 gives 3 to each (-9); p2 gives 5 to each (-15).
        // Net dump: p0: -30+3+5 = -22; p1: -9+10+5 = +6; p2: -15+10+3 = -2; p3: +10+3+5 = +18.
        // Direct whists: p0: +12-4 = +8; p1: +4-12+6 = -2; p2: -6+8 = +2; p3: -8.
        REQUIRE(result.at("p0") == -14);
        REQUIRE(result.at("p1") == 4);
        REQUIRE(result.at("p2") == 0);
        REQUIRE(result.at("p3") == 10);
        REQUIRE(result.at("p0") + result.at("p1") + result.at("p2") + result.at("p3") == 0);
    }

    SECTION("four players odd dump 3")
    {
        // dump = 3 -> round(30 / 4) = 8 per opponent
        const auto result = calculateFinalResult(
            {{"p0", {.dump = 3, .pool = 0, .whists = {}}},
             {"p1", {.dump = 0, .pool = 0, .whists = {}}},
             {"p2", {.dump = 0, .pool = 0, .whists = {}}},
             {"p3", {.dump = 0, .pool = 0, .whists = {}}}});
        REQUIRE(result.at("p0") == -24);
        REQUIRE(result.at("p1") == 8);
        REQUIRE(result.at("p2") == 8);
        REQUIRE(result.at("p3") == 8);
        REQUIRE(result.at("p0") + result.at("p1") + result.at("p2") + result.at("p3") == 0);
    }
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

TEST_CASE("resolvePlayerId")
{
    auto data = GameData{};
    const auto addUser = [&](const std::string_view id, const std::string_view name) {
        auto& user = *data.add_users();
        user.set_player_id(std::string{id});
        user.set_player_name(std::string{name});
    };
    addUser("ea2e9ef0-27aa-47d1-94ca-a7914952d1b5", "Alice");
    addUser("ea2e1234-0000-4000-8000-000000000000", "Bob");
    addUser("0b5c7d1e-1111-4111-8111-111111111111", "Carol");
    addUser("bob", "Short");
    const auto resolve = [&](const std::string_view idOrPrefix) { return resolvePlayerId(data, idOrPrefix); };

    SECTION("a full ID is itself")
    {
        REQUIRE(resolve("ea2e9ef0-27aa-47d1-94ca-a7914952d1b5") == "ea2e9ef0-27aa-47d1-94ca-a7914952d1b5");
        REQUIRE(resolve("bob") == "bob"); // shorter than a prefix may be
    }

    SECTION("a unique prefix is the full ID, in any case")
    {
        REQUIRE(resolve("ea2e9") == "ea2e9ef0-27aa-47d1-94ca-a7914952d1b5");
        REQUIRE(resolve("ea2e9ef0") == "ea2e9ef0-27aa-47d1-94ca-a7914952d1b5");
        REQUIRE(resolve("EA2E9EF0-27") == "ea2e9ef0-27aa-47d1-94ca-a7914952d1b5");
        REQUIRE(resolve("0b5c") == "0b5c7d1e-1111-4111-8111-111111111111");
    }

    SECTION("an ambiguous prefix lists the candidates")
    {
        const auto result = resolve("ea2e");
        REQUIRE_FALSE(result);
        REQUIRE_THAT(result.error(), Catch::Matchers::ContainsSubstring("ambiguous"));
        REQUIRE_THAT(result.error(), Catch::Matchers::ContainsSubstring("ea2e9ef0-27aa-47d1-94ca-a7914952d1b5 Alice"));
        REQUIRE_THAT(result.error(), Catch::Matchers::ContainsSubstring("ea2e1234-0000-4000-8000-000000000000 Bob"));
        REQUIRE_THAT(result.error(), not Catch::Matchers::ContainsSubstring("Carol"));
    }

    SECTION("no match, or a prefix too short, is an error")
    {
        REQUIRE_THAT(resolve("ffff").error(), Catch::Matchers::ContainsSubstring("not found"));
        REQUIRE_THAT(
            resolve("ea2e9ef0-27aa-47d1-94ca-a7914952d1b6").error(), Catch::Matchers::ContainsSubstring("not found"));
        REQUIRE_THAT(resolve("0b5").error(), Catch::Matchers::ContainsSubstring("4 characters at least"));
        REQUIRE_FALSE(resolve(""));
        REQUIRE_FALSE(resolve("bo")); // a prefix of "bob", but too short
        REQUIRE_FALSE(resolvePlayerId(GameData{}, "ea2e9ef0"));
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
            auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId);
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
    // {season, place, league, ranked} of every award of the player
    using Award = std::tuple<std::int32_t, std::int32_t, League, std::int32_t>;
    using Awards = std::vector<Award>;
    const auto awardsOf = [&](const PlayerId& playerId) {
        const auto awards = seasonAwardsByPlayerId(data);
        auto result = Awards{};
        if (not awards.contains(playerId)) { return result; }
        for (const auto& award : awards.at(playerId).awards()) {
            result.emplace_back(award.season(), award.place(), award.league(), award.ranked());
        }
        return result;
    };
    // The league of every player in their latest ranked season
    using Leagues = std::map<PlayerId, League>;
    const auto latestLeagues = [&] {
        auto result = Leagues{};
        for (const auto& [playerId, awards] : seasonAwardsByPlayerId(data)) {
            result.emplace(playerId, latestLeague(awards));
        }
        return result;
    };
    // A game of the given MMR after the latest one: one game ranks a player
    const auto playRanked = [&](const std::array<std::int32_t, 3> mmr) { play(lastGameId(data) + 1, mmr); };
    const auto userGameIds = [&](const PlayerId& playerId) {
        auto msg = Message{};
        REQUIRE(msg.ParseFromString(makeUserGames(data, playerId)));
        const auto games = makeMethod<UserGames>(msg);
        REQUIRE(games);
        return games->games() | rv::transform(&UserGame::id) | rng::to_vector;
    };

    SECTION("without seasons everything is the season #1 and nobody has a league")
    {
        play(1, {100, -30, -70});
        play(2, {-10, 50, -40});
        REQUIRE(currentSeasonId(data) == FirstSeasonId);
        REQUIRE(seasonIdByGameId(data, 1) == FirstSeasonId);
        REQUIRE(seasonIdByGameId(data, 2) == FirstSeasonId);
        REQUIRE(seasonMmr(data, "alice", FirstSeasonId) == 90);
        REQUIRE(places(FirstSeasonId) == Places{{"alice", 90, 2, 1}, {"bob", 20, 2, 2}, {"carol", -110, 2, 3}});
        REQUIRE(seasonAwardsByPlayerId(data).empty());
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
        const auto awarded = Awards{{1, 1, LEAGUE_CHAMPION, 3}};
        REQUIRE(awardsOf("alice") == awarded);
        REQUIRE(awardsOf("bob") == Awards{{1, 2, LEAGUE_GOLD, 3}});
        REQUIRE(awardsOf("carol") == Awards{{1, 3, LEAGUE_BRONZE, 3}});

        play(3, {-20, -40, 60});
        REQUIRE(seasonIdByGameId(data, 2) == 1);
        REQUIRE(seasonIdByGameId(data, 3) == 2);
        REQUIRE(seasonMmr(data, "carol", 2) == 60);
        REQUIRE(seasonMmr(data, "carol", 1) == -110);
        REQUIRE(userGameIds("carol") == std::vector{3});
        REQUIRE(places(2) == Places{{"carol", 60, 1, 1}, {"alice", -20, 1, 2}, {"bob", -40, 1, 3}});
        REQUIRE(awardsOf("alice") == awarded); // the current season awards nothing until it is finished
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

    SECTION("every ranked player of a finished season is in a league")
    {
        playRanked({100, -30, -70});
        REQUIRE(seasonAwardsByPlayerId(data).empty()); // the current season awards nothing until it is finished
        startNewSeason(data, 5000);
        playRanked({-10, 50, -40}); // bob, alice, carol
        startNewSeason(data, 6000);
        playRanked({30, 20, -50}); // alice, bob, carol
        startNewSeason(data, 7000);
        REQUIRE(currentSeasonId(data) == 4);
        // of three: the champion, then the top 60% (rounded up: 2 places), then the rest
        REQUIRE(
            awardsOf("alice")
            == Awards{{1, 1, LEAGUE_CHAMPION, 3}, {2, 2, LEAGUE_GOLD, 3}, {3, 1, LEAGUE_CHAMPION, 3}});
        REQUIRE(awardsOf("bob") == Awards{{1, 2, LEAGUE_GOLD, 3}, {2, 1, LEAGUE_CHAMPION, 3}, {3, 2, LEAGUE_GOLD, 3}});
        REQUIRE(
            awardsOf("carol") == Awards{{1, 3, LEAGUE_BRONZE, 3}, {2, 3, LEAGUE_BRONZE, 3}, {3, 3, LEAGUE_BRONZE, 3}});
        REQUIRE(latestLeagues() == Leagues{{"alice", LEAGUE_CHAMPION}, {"bob", LEAGUE_GOLD}, {"carol", LEAGUE_BRONZE}});
        REQUIRE(championTitles(seasonAwardsByPlayerId(data).at("alice")) == 2);
        REQUIRE(championTitles(seasonAwardsByPlayerId(data).at("carol")) == 0);
    }

    SECTION("a season ranks whoever has played a game in it, however few")
    {
        play(1, {100, -30, -70}); // alice leads with this one game
        for (auto i = 2; i <= 10; ++i) {
            for (const auto* id : {"bob", "carol"}) {
                addOrUpdateUserGame(data, id, makeUserGame(i, GameType::RANKED_GAME, 1000 + i));
            }
        }
        startNewSeason(data, 5000);
        REQUIRE(awardsOf("alice") == Awards{{1, 1, LEAGUE_CHAMPION, 3}});
        REQUIRE(awardsOf("bob") == Awards{{1, 2, LEAGUE_GOLD, 3}});
        REQUIRE(awardsOf("carol") == Awards{{1, 3, LEAGUE_BRONZE, 3}});
    }

    SECTION("those who did not play in a season are not ranked")
    {
        playRanked({-100, -30, 130});
        REQUIRE(rng::none_of(seasonStandings(data, 1), equalTo(std::string{"dave"}), &SeasonStanding::playerId));
        startNewSeason(data, 5000);
        REQUIRE(latestLeagues() == Leagues{{"alice", LEAGUE_BRONZE}, {"bob", LEAGUE_GOLD}, {"carol", LEAGUE_CHAMPION}});
    }

    SECTION("players with equal MMR share a place and a league")
    {
        play(1, {50, 50, -100});
        REQUIRE(places(1) == Places{{"alice", 50, 1, 1}, {"bob", 50, 1, 1}, {"carol", -100, 1, 3}});
        startNewSeason(data, 5000);
        REQUIRE(
            latestLeagues() == Leagues{{"alice", LEAGUE_CHAMPION}, {"bob", LEAGUE_CHAMPION}, {"carol", LEAGUE_BRONZE}});
    }

    SECTION("all are in Bronze when all are level")
    {
        playRanked({0, 0, 0});
        startNewSeason(data, 5000);
        REQUIRE(latestLeagues() == Leagues{{"alice", LEAGUE_BRONZE}, {"bob", LEAGUE_BRONZE}, {"carol", LEAGUE_BRONZE}});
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
        // the season #1 is awarded, the empty one isn't
        REQUIRE(awardsOf("alice") == Awards{{1, 1, LEAGUE_CHAMPION, 3}});
        REQUIRE(awardsOf("carol") == Awards{{1, 3, LEAGUE_BRONZE, 3}});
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
        REQUIRE(seasonAwardsByPlayerId(data).empty());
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

TEST_CASE("a deal is made as it is stored")
{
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
        {.plays = {{"alice", "7_of_spades"}, {"bob", "9_of_spades"}}, .winnerPlayerId = "bob"},
        {.plays = {{"bob", "9_of_spades"}}, .winnerPlayerId = "alice"}};

    const auto deal = makeDeal(2, hands, talon, discarded, "alice", "6S", choices, tricks, scores, trickHistory);
    REQUIRE(deal.id() == 2);
    REQUIRE(std::size(deal.hands()) == 3);
    REQUIRE(rng::equal(deal.hands().at("alice").cards(), hands[0].second));
    REQUIRE(rng::equal(deal.hands().at("carol").cards(), hands[2].second));
    REQUIRE(rng::equal(deal.talon(), talon));
    REQUIRE(rng::equal(deal.discarded_cards(), discarded));
    REQUIRE(deal.declarer_id() == "alice");
    REQUIRE(deal.contract() == "6S");
    REQUIRE(std::size(deal.decisions()) == 2);
    REQUIRE(deal.decisions().at("bob") == "pass");
    REQUIRE(std::size(deal.tricks()) == 3);
    REQUIRE(deal.tricks().at("alice") == 6);
    REQUIRE(std::size(deal.scores()) == 2);
    REQUIRE(deal.scores().at("alice").pool() == 2);
    REQUIRE(deal.scores().at("bob").whists() == 4);
    REQUIRE(deal.scores().at("bob").mmr() == -3);
    REQUIRE(std::size(deal.trick_history()) == 2);
    REQUIRE(deal.trick_history(0).winner_player_id() == "bob");
    REQUIRE(std::size(deal.trick_history(0).plays()) == 2);
    REQUIRE(deal.trick_history(0).plays(1).player_id() == "bob");
    REQUIRE(deal.trick_history(0).plays(1).card() == "9_of_spades");
    REQUIRE(deal.trick_history(1).winner_player_id() == "alice");

    // a deal that was passed out has no declarer
    const auto passed = makeDeal(1, hands, talon, {}, "", "", choices, tricks, scores, trickHistory);
    REQUIRE(std::empty(passed.declarer_id()));
    REQUIRE(std::empty(passed.contract()));
    REQUIRE(std::empty(passed.discarded_cards()));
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
        auto game = makeUserGame(gameId, GameType::RANKED_GAME, 1000 + gameId);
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

TEST_CASE("practice games count for no season")
{
    auto data = GameData{};
    for (const auto* id : {"alice", "bob"}) {
        auto& user = *data.add_users();
        user.set_player_id(id);
        user.set_player_name(id);
    }
    const auto record = [&](const PlayerIdView id,
                            const std::int32_t gameId,
                            const GameType type,
                            const std::int64_t timestamp,
                            const std::int32_t mmr) {
        auto game = makeUserGame(gameId, type, timestamp);
        game.set_mmr(mmr);
        addOrUpdateUserGame(data, id, game);
    };
    record("alice", 1, GameType::RANKED_GAME, 5000, 10);
    record("bob", 1, GameType::RANKED_GAME, 5000, -10);
    // practice games, earlier and bigger: nothing of them is anywhere
    record("alice", 2, GameType::PRACTICE_GAME, 100, 500);
    record("bob", 3, GameType::PRACTICE_GAME, 200, 900);
    REQUIRE(isPracticeGame(data.users(0).games(1)));
    REQUIRE_FALSE(isPracticeGame(data.users(0).games(0)));
    CHECK(seasonMmr(data, "alice", FirstSeasonId) == 10);
    CHECK(seasonMmr(data, "bob", FirstSeasonId) == -10);
    const auto standings = seasonStandings(data, FirstSeasonId);
    REQUIRE(std::size(standings) == 2);
    CHECK(standings[0].playerId == "alice");
    CHECK(standings[0].games == 1);
    CHECK(standings[1].games == 1);
    CHECK(seasonGamesTimeSpan(data, FirstSeasonId) == std::pair{std::int64_t{5000}, std::int64_t{5000}});
    CHECK(firstGameTimestamp(data) == 5000);
    auto shown = Message{};
    REQUIRE(shown.ParseFromString(makeUserGames(data, "alice")));
    CHECK(rng::equal(makeMethod<UserGames>(shown)->games() | rv::transform(&UserGame::id), std::array{1}));
    // the IDs are the games' all the same: the next game is not one of the practice games
    CHECK(lastGameId(data) == 3);

    // a player who played practice games only is no one of the season
    record("bob", 1, GameType::PRACTICE_GAME, 5000, 0); // a ranked game turned into a practice one
    CHECK(std::size(seasonStandings(data, FirstSeasonId)) == 1);

    // the store, with them in memory (pref-cli has them so), tells the same
    auto store = GameStore{};
    store.data = data;
    CHECK(store.currentSeasonMmr("alice") == 10);
    CHECK(store.currentSeasonMmr("bob") == 0);
    CHECK(store.currentSeasonGameCount("bob") == 0);
    CHECK(store.currentSeasonGames("alice").games_size() == 1);
    CHECK(std::size(store.currentStandings(0ms).ranked) == 1);
    CHECK(store.currentSeasonGame("alice", 2) == nullptr);

    // the finished season has the awards of the ranked games alone
    startNewSeason(data, 9000);
    CHECK(data.seasons(0).started() == 5000);
    const auto awards = seasonAwardsByPlayerId(data);
    REQUIRE(awards.contains("alice"));
    CHECK_FALSE(awards.contains("bob"));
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

TEST_CASE("leagues by the place")
{
    // the leagues of the places 1..n of n ranked players
    const auto leagues = [](const std::int32_t ranked) {
        return rv::iota(1, ranked + 1)
            | rv::transform([&](const std::int32_t place) { return leagueForPlace(place, ranked); })
            | rng::to_vector;
    };
    using Leagues = std::vector<League>;
    REQUIRE(leagues(1) == Leagues{LEAGUE_CHAMPION});
    REQUIRE(leagues(2) == Leagues{LEAGUE_CHAMPION, LEAGUE_SILVER});
    REQUIRE(leagues(3) == Leagues{LEAGUE_CHAMPION, LEAGUE_GOLD, LEAGUE_BRONZE});
    REQUIRE(
        leagues(10)
        == Leagues{
            LEAGUE_CHAMPION,
            LEAGUE_GOLD,
            LEAGUE_GOLD,
            LEAGUE_GOLD,
            LEAGUE_SILVER,
            LEAGUE_SILVER,
            LEAGUE_BRONZE,
            LEAGUE_BRONZE,
            LEAGUE_BRONZE,
            LEAGUE_BRONZE});
    const auto count
        = [&](const std::int32_t ranked, const League league) { return rng::count(leagues(ranked), league); };
    // of 50: 1 champion, Diamond to place 1, Platinum to 5, Gold to 17, Silver to 30
    REQUIRE(count(50, LEAGUE_CHAMPION) == 1);
    REQUIRE(count(50, LEAGUE_DIAMOND) == 0);
    REQUIRE(count(50, LEAGUE_PLATINUM) == 4);
    REQUIRE(count(50, LEAGUE_GOLD) == 12);
    REQUIRE(count(50, LEAGUE_SILVER) == 13);
    REQUIRE(count(50, LEAGUE_BRONZE) == 20);
    // of 3000: places 2-60 Diamond, to 300 Platinum, to 1020 Gold, to 1800 Silver
    REQUIRE(count(3000, LEAGUE_CHAMPION) == 1);
    REQUIRE(count(3000, LEAGUE_DIAMOND) == 59);
    REQUIRE(count(3000, LEAGUE_PLATINUM) == 240);
    REQUIRE(count(3000, LEAGUE_GOLD) == 720);
    REQUIRE(count(3000, LEAGUE_SILVER) == 780);
    REQUIRE(count(3000, LEAGUE_BRONZE) == 1200);
    REQUIRE(leagueForPlace(0, 3) == LEAGUE_NONE);
    REQUIRE(leagueForPlace(4, 3) == LEAGUE_NONE);

    SECTION("players who share a place across the edge of a league share the better one")
    {
        // of ten at 100, 90, ..., 10: the champion, Gold to place 4, Silver to place 6
        auto standings = std::vector<SeasonStanding>{};
        for (auto i = 0; i < 10; ++i) {
            standings.push_back(
                {.playerId = fmt::format("p{}", i),
                 .playerName = fmt::format("p{}", i),
                 .mmr = 100 - (i * 10),
                 .games = 1,
                 .place = 0});
        }
        REQUIRE(seasonLeagues(rankedStandings(standings)).at("p4") == LEAGUE_SILVER);
        // the places 4 and 5 level: both share place 4, in Gold
        standings[3].mmr = 65;
        standings[4].mmr = 65;
        const auto result = seasonLeagues(rankedStandings(standings));
        REQUIRE(result.at("p3") == LEAGUE_GOLD);
        REQUIRE(result.at("p4") == LEAGUE_GOLD);
        REQUIRE(result.at("p5") == LEAGUE_SILVER);
    }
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
