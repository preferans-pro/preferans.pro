// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/logger.hpp"
#include "game_data.hpp"
#include "lobby.hpp"
#include "proto/pref.pb.h"
#include "table_id.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <exec/async_scope.hpp>
#include <stdexec/execution.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pref {

struct Table;

// Whoever works with a table across suspension points holds it, a closed table included
using TablePtr = std::shared_ptr<Table>;

using SessionId = std::uint64_t;

struct Seat {
    TablePtr table;
    bool isNew{}; // the player has just got the seat, otherwise they come back to it
    SessionId sessionId{}; // of a new seat
};

// What a login is checked against
struct Login {
    PlayerId playerId;
    std::string passwordHash;
};

// The MMR of the current season and the awards of the finished ones
struct LadderData {
    std::map<PlayerId, std::int32_t> mmr;
    std::map<PlayerId, SeasonAwards> awards;
    std::int32_t season{};
};

// Everything the tables share: the persisted data, the lobby lookup, the join policy, the live tables and the writes
// in flight. A table owns the rest (see `Table`), so this is all that tables running on different threads would have
// in common.
//
// The tables and the connections reach it only through its coroutines. They take and return values: nothing they
// give out points into the shared data, and they never change a table, which is up to whoever called. They run where
// they are called for now; with a thread of its own, the shared state is hopped to and back inside of them, and the
// callers stay as they are. A coroutine is one step of a table (a game started, a deal recorded): one hop then.
//
// The fields are for the startup and the tests.
struct SharedState {
    // `writerExecutor` writes the database
    SharedState(net::any_io_executor executor, GameStore gameStore, net::any_io_executor writerExecutor)
        : ex{std::move(executor)}
        , writerEx{std::move(writerExecutor)}
        , store{std::move(gameStore)}
        , lobbies{std::make_unique<InMemoryLobbyDirectory>()}
        , joinPolicy{std::make_unique<FriendsOnlyJoinPolicy>(store)}
    {
        store.onSave = [this] { scheduleSave(); };
    }
    SharedState(const SharedState&) = delete;
    SharedState(SharedState&&) = delete;
    auto operator=(const SharedState&) -> SharedState& = delete;
    auto operator=(SharedState&&) -> SharedState& = delete;
    ~SharedState() = default;

    [[nodiscard]] auto findLogin(const PlayerNameView playerName) -> task<std::optional<Login>>
    {
        co_return userByPlayerName(store, playerName).transform([](const User& user) {
            return Login{.playerId = PlayerId{user.player_id()}, .passwordHash = std::string{user.password()}};
        });
    }

    // The name of the player the token belongs to
    [[nodiscard]] auto authenticate(const PlayerIdView playerId, const std::string_view serverAuthToken)
        -> task<std::optional<PlayerName>>
    {
        if (not verifyPlayerIdAndAuthToken(store, playerId, serverAuthToken)) { co_return std::nullopt; }
        co_return userByPlayerId(std::as_const(store), playerId).transform([](const User& user) {
            return PlayerName{user.player_name()};
        });
    }

    auto addAuthToken(const PlayerIdView playerId, std::string serverAuthToken) -> task<>
    {
        store.addAuthToken(playerId, std::move(serverAuthToken));
        store.save();
        co_return;
    }

    auto revokeAuthToken(const PlayerIdView playerId, const std::string_view serverAuthToken) -> task<>
    {
        store.revokeAuthToken(playerId, serverAuthToken);
        store.save();
        co_return;
    }

    // The seat of the player, taken in the lobby the join policy picks when they don't have one. A table is opened
    // for its first player. The caller puts the player of a new seat at the table.
    [[nodiscard]] auto seat(const PlayerIdView playerId) -> task<std::expected<Seat, std::string>>
    {
        if (auto table = tableByPlayer(playerId)) { co_return Seat{.table = std::move(table), .isNew = false}; }
        const auto decision = joinPolicy->decide(playerId, *lobbies);
        if (const auto* reject = std::get_if<RejectJoin>(&decision)) { co_return std::unexpected{reject->error}; }
        const auto* join = std::get_if<JoinLobby>(&decision);
        // the limit of tables is kept whatever the policy decides
        if (join == nullptr and std::size(tables) >= maxTables) {
            co_return std::unexpected{std::string{ServerIsFull}};
        }
        const auto tableId = join != nullptr ? join->id : lobbies->create();
        auto table = join != nullptr ? tableById(tableId) : openTable(tableId);
        // the lobby keeps the limit of players whatever the policy decides
        if (not table or not lobbies->seat(tableId, playerId)) {
            if (join == nullptr) { closeTable(tableId); }
            co_return std::unexpected{std::string{PartyIsFull}};
        }
        co_return Seat{.table = std::move(table), .isNew = true, .sessionId = ++lastSessionId};
    }

    // The player leaves the table. The table is closed with its last player: returns whether it is, for the caller
    // to mark it.
    [[nodiscard]] auto unseat(const TableId tableId, const PlayerIdView playerId) -> task<bool>
    {
        lobbies->unseat(playerId);
        const auto lobby = lobbies->find(tableId);
        if (lobby and not std::empty(lobby->players)) { co_return false; }
        closeTable(tableId);
        co_return true;
    }

    [[nodiscard]] auto findTable(const TableId tableId) -> task<TablePtr>
    { co_return tableById(tableId); }

    [[nodiscard]] auto nextSessionId() -> task<SessionId>
    { co_return ++lastSessionId; }

    // A game of the players starts. Game IDs are unique and grow across all the tables: a season is a range of them.
    [[nodiscard]] auto startGame(const std::vector<PlayerId>& playerIds, const std::int64_t started)
        -> task<std::int32_t>
    {
        const auto gameId = store.nextGameId();
        for (const auto& playerId : playerIds) {
            store.recordUserGame(playerId, makeUserGame(gameId, GameType::RANKED, started));
        }
        store.save();
        co_return gameId;
    }

    // What the players have in the game by now, of the ones who have it
    [[nodiscard]] auto userGames(const std::int32_t gameId, const std::vector<PlayerId>& playerIds)
        -> task<std::map<PlayerId, UserGame>>
    {
        auto result = std::map<PlayerId, UserGame>{};
        for (const auto& playerId : playerIds) {
            if (const auto* game = store.currentSeasonGame(playerId, gameId)) { result.emplace(playerId, *game); }
        }
        co_return result;
    }

    // A deal of the game is over: `games` is what its players have in the game now
    auto recordDeal(
        const std::int32_t gameId, const Deal& deal, const std::vector<std::pair<PlayerId, UserGame>>& games) -> task<>
    {
        for (const auto& [playerId, game] : games) { store.recordUserGame(playerId, game); }
        store.recordDeal(gameId, deal);
        store.save();
        co_return;
    }

    [[nodiscard]] auto currentSeasonGames(const PlayerIdView playerId) -> task<UserGames>
    { co_return store.currentSeasonGames(playerId); }

    [[nodiscard]] auto ladder(const std::vector<PlayerId>& playerIds) -> task<LadderData>
    {
        auto result = LadderData{.mmr = {}, .awards = {}, .season = currentSeasonId(store.data)};
        const auto& allAwards = store.finishedSeasonAwards();
        for (const auto& playerId : playerIds) {
            result.mmr.emplace(playerId, store.currentSeasonMmr(playerId));
            if (const auto it = allAwards.find(playerId); it != std::end(allAwards)) { result.awards.insert(*it); }
        }
        co_return result;
    }

    // The server stops: no table is open anymore. Returns the ones that were, for the caller to close.
    [[nodiscard]] auto stop() -> task<std::map<TableId, TablePtr>>
    {
        isStopping = true;
        auto closing = std::exchange(tables, {});
        for (const auto& [tableId, _] : closing) { lobbies->remove(tableId); }
        co_return closing;
    }

    // Writes what is left: after `stop`
    auto flush() -> task<>
    {
        saves.request_stop(); // cuts the delay before a write short
        co_await saves.on_empty(); // the write on its way is older than the final one
        store.flush(); // what is left, with the last write again if the stop has cut its result off
    }

    // Writes the changes in the background, unless a write is already on its way: it writes again when it's done
    auto scheduleSave() -> void
    {
        if (isSaving or isStopping) { return; }
        isSaving = true;
        saves.spawn(saveInBackground() | stdx::upon_error([this](const std::exception_ptr& error) {
                        PrintError("saveInBackground", error);
                        isSaving = false;
                    }));
    }

    net::any_io_executor ex; // what the shared state runs on
    net::any_io_executor writerEx;
    GameStore store;
    std::unique_ptr<LobbyDirectory> lobbies;
    std::unique_ptr<JoinPolicy> joinPolicy;
    std::map<TableId, TablePtr> tables;
    std::function<TablePtr(TableId)> makeTable; // the shared state doesn't know what a table is made of
    std::size_t maxTables = DefaultMaxTables;
    std::chrono::milliseconds saveDelay = 1s; // the changes made meanwhile go in the same write
    SessionId lastSessionId{};
    bool isSaving{};
    bool isStopping{};
    exec::async_scope saves;

private:
    [[nodiscard]] auto tableById(const TableId tableId) const -> TablePtr
    {
        const auto it = tables.find(tableId);
        return it != std::end(tables) ? it->second : nullptr;
    }

    [[nodiscard]] auto tableByPlayer(const PlayerIdView playerId) const -> TablePtr
    {
        const auto tableId = lobbies->findByPlayer(playerId);
        return tableId ? tableById(*tableId) : nullptr;
    }

    [[nodiscard]] auto openTable(const TableId tableId) -> TablePtr
    {
        PREF_DD(tableId);
        return tables.emplace(tableId, makeTable(tableId)).first->second;
    }

    auto closeTable(const TableId tableId) -> void
    {
        PREF_DD(tableId);
        lobbies->remove(tableId);
        tables.erase(tableId);
    }

    auto saveInBackground() -> task<>
    {
        while (store.isDirty and not isStopping) {
            co_await sleepFor(saveDelay, ex);
            if (isStopping) { break; } // the final write is the one of the shutdown
            // The changes are taken here, the writer gets only them: the ones made since the last write, which go to
            // the database in one transaction. The whole data is never written.
            co_await runOn(writerEx, ex, [path = store.path, db = store.db, write = store.takeChanges()] {
                return writeStoreChanges(path, *db, *write);
            });
            store.onWritten();
        }
        isSaving = false;
    }
};

} // namespace pref
