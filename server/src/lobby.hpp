// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "game_data.hpp"
#include "proto/pref.pb.h"
#include "table_id.hpp"

#include <range/v3/all.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pref {

inline constexpr auto PartyIsFull = std::string_view{"party is full"};
// The server has as many tables as it may run: nobody opens a new one until another closes
inline constexpr auto ServerIsFull = std::string_view{"server is full"};
inline constexpr auto DefaultMaxTables = std::size_t{1024};

// What the lobby lookup knows about a lobby: who sits in it, nothing about its game
struct LobbyInfo {
    TableId id{};
    std::vector<PlayerId> players;

    [[nodiscard]] auto isFull() const noexcept -> bool
    { return std::size(players) >= NumberOfPlayers; }
};

// Lobby lookup and routing: which lobby a player sits in and who sits in a lobby.
// It holds plain data only, so it can be backed by a store shared between server instances.
class LobbyDirectory {
public:
    LobbyDirectory() = default;
    LobbyDirectory(const LobbyDirectory&) = delete;
    LobbyDirectory(LobbyDirectory&&) = delete;
    auto operator=(const LobbyDirectory&) -> LobbyDirectory& = delete;
    auto operator=(LobbyDirectory&&) -> LobbyDirectory& = delete;
    virtual ~LobbyDirectory() = default;

    [[nodiscard]] virtual auto create() -> TableId = 0;
    virtual auto remove(TableId id) -> void = 0;
    // Keeps the limit of players per lobby, and a player sits in one lobby at most
    [[nodiscard]] virtual auto seat(TableId id, PlayerIdView playerId) -> bool = 0;
    virtual auto unseat(PlayerIdView playerId) -> void = 0;
    [[nodiscard]] virtual auto find(TableId id) const -> std::optional<LobbyInfo> = 0;
    [[nodiscard]] virtual auto findByPlayer(PlayerIdView playerId) const -> std::optional<TableId> = 0;
    [[nodiscard]] virtual auto size() const -> std::size_t = 0;
};

class InMemoryLobbyDirectory final : public LobbyDirectory {
public:
    [[nodiscard]] auto create() -> TableId override
    {
        const auto id = ++m_lastId;
        m_lobbies.emplace(id, LobbyInfo{.id = id, .players = {}});
        return id;
    }

    auto remove(const TableId id) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        for (const auto& playerId : it->second.players) { m_tableIdByPlayerId.erase(playerId); }
        m_lobbies.erase(it);
    }

    [[nodiscard]] auto seat(const TableId id, const PlayerIdView playerId) -> bool override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies) or it->second.isFull() or m_tableIdByPlayerId.contains(playerId)) {
            return false;
        }
        it->second.players.emplace_back(playerId);
        m_tableIdByPlayerId.emplace(playerId, id);
        return true;
    }

    auto unseat(const PlayerIdView playerId) -> void override
    {
        const auto it = m_tableIdByPlayerId.find(playerId);
        if (it == std::end(m_tableIdByPlayerId)) { return; }
        std::erase(m_lobbies.at(it->second).players, playerId);
        m_tableIdByPlayerId.erase(it);
    }

    [[nodiscard]] auto find(const TableId id) const -> std::optional<LobbyInfo> override
    {
        const auto it = m_lobbies.find(id);
        return it != std::end(m_lobbies) ? std::optional{it->second} : std::nullopt;
    }

    [[nodiscard]] auto findByPlayer(const PlayerIdView playerId) const -> std::optional<TableId> override
    {
        const auto it = m_tableIdByPlayerId.find(playerId);
        return it != std::end(m_tableIdByPlayerId) ? std::optional{it->second} : std::nullopt;
    }

    [[nodiscard]] auto size() const -> std::size_t override
    { return std::size(m_lobbies); }

private:
    TableId m_lastId{};
    std::map<TableId, LobbyInfo> m_lobbies;
    std::map<PlayerId, TableId, std::less<>> m_tableIdByPlayerId;
};

struct JoinLobby {
    TableId id{};

    [[nodiscard]] auto operator==(const JoinLobby&) const -> bool = default;
};

struct CreateLobby {
    [[nodiscard]] auto operator==(const CreateLobby&) const -> bool = default;
};

struct RejectJoin {
    std::string error;

    [[nodiscard]] auto operator==(const RejectJoin&) const -> bool = default;
};

using JoinDecision = std::variant<JoinLobby, CreateLobby, RejectJoin>;

// The one place that decides where a player who doesn't sit anywhere yet goes: into a lobby, into a new one, or
// nowhere. The lobbies and the tables don't depend on the rule, so matchmaking can replace or extend it.
class JoinPolicy {
public:
    JoinPolicy() = default;
    JoinPolicy(const JoinPolicy&) = delete;
    JoinPolicy(JoinPolicy&&) = delete;
    auto operator=(const JoinPolicy&) -> JoinPolicy& = delete;
    auto operator=(JoinPolicy&&) -> JoinPolicy& = delete;
    virtual ~JoinPolicy() = default;

    [[nodiscard]] virtual auto decide(PlayerIdView playerId, const LobbyDirectory& lobbies) const -> JoinDecision = 0;
};

// Only friends play together: a player joins a lobby whose players are all their friends, the fullest one first and
// then the oldest. They are rejected when such lobbies are all full, and wait in a new lobby when there are none.
class FriendsOnlyJoinPolicy final : public JoinPolicy {
public:
    explicit FriendsOnlyJoinPolicy(const GameStore& store)
        : m_store{store}
    {
    }

    [[nodiscard]] auto decide(const PlayerIdView playerId, const LobbyDirectory& lobbies) const -> JoinDecision override
    {
        const auto isFriend = [&](const PlayerIdView otherId) {
            // NOLINTNEXTLINE(readability-suspicious-call-argument)
            return areFriends(m_store, playerId, otherId) and areFriends(m_store, otherId, playerId);
        };
        auto friendsLobbies = std::set<TableId>{}; // the oldest first
        userByPlayerId(m_store, playerId) | OnValue([&](const User& user) {
            for (const auto& friendId : user.friends()) {
                if (const auto tableId = lobbies.findByPlayer(friendId)) { friendsLobbies.insert(*tableId); }
            }
        });
        auto best = std::optional<LobbyInfo>{};
        auto isFull = false;
        for (const auto tableId : friendsLobbies) {
            auto lobby = lobbies.find(tableId);
            if (not lobby or not rng::all_of(lobby->players, isFriend)) { continue; }
            if (lobby->isFull()) {
                isFull = true;
            } else if (not best or std::size(lobby->players) > std::size(best->players)) {
                best = std::move(lobby);
            }
        }
        if (best) { return JoinLobby{best->id}; }
        if (isFull) { return RejectJoin{std::string{PartyIsFull}}; }
        return CreateLobby{};
    }

private:
    const GameStore& m_store; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
};

} // namespace pref
