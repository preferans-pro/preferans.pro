// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/proto.hpp"
#include "game_data.hpp"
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
inline constexpr auto InvitationExpired = std::string_view{"invitation expired"};
inline constexpr auto NotFriends = std::string_view{"not a friend"};
inline constexpr auto PlayerIsOffline = std::string_view{"player is offline"};
inline constexpr auto PlayerIsBusy = std::string_view{"player is busy"};
inline constexpr auto GameIsOn = std::string_view{"the game is on"};
inline constexpr auto NotSolo = std::string_view{"only a solo player looks for a match"};
inline constexpr auto NotSeated = std::string_view{"not at the table"};
// What a friend asks to watch isn't a practice game that is on, or one that can't be watched
inline constexpr auto NoGameToWatch = std::string_view{"no game to watch"};
inline constexpr auto TooManySpectators = std::string_view{"too many viewers"};
// The server has as many tables as it may run: nobody opens a new one until another closes
inline constexpr auto ServerIsFull = std::string_view{"server is full"};
inline constexpr auto ServerIsFrozen = std::string_view{"server is freezing"};
inline constexpr auto Banned = std::string_view{"banned"}; // suspended by an administrator
// nobody gets a seat now, but the players who have one, and no game starts (see `SharedState::maintenance`)
inline constexpr auto Maintenance = std::string_view{"maintenance"};
inline constexpr auto UnderMaintenance = std::string_view{"server is under maintenance"};
inline constexpr auto DefaultMaxTables = std::size_t{1024};

// What the lobby lookup knows about a lobby: who sits in it and what they are, nothing about its game.
// A party (`PartyKind::PARTY`) is entered by an invitation only, and a solo player is a party of one. The players of
// a match (`PartyKind::MATCH`) are solo players who look for a game: it takes whoever looks for one while it has a
// free seat, until its game starts: a match has one game, after which its players leave it.
// Only human identities are indexed; bot occupancy is counted separately.
struct LobbyInfo {
    TableId id{};
    std::vector<PlayerId> players;
    PartyKind kind = PartyKind::PARTY;
    bool isPlayed{}; // a match whose game has started: it takes nobody anymore, even with a free seat
    bool inGame{}; // a game is currently in progress at the table: no one can join or add a bot
    std::size_t botCount{};

    [[nodiscard]] auto maxPlayers() const noexcept -> std::size_t
    { return kind == PartyKind::PARTY and botCount == 0 ? MaxPlayers : MinPlayers; }

    [[nodiscard]] auto isFull() const noexcept -> bool
    { return size() >= maxPlayers(); }

    // Whether a player can come: to a free seat, or to a party of one player and two bots, where they take the place
    // of the second bot
    [[nodiscard]] auto hasSeatForPlayer() const noexcept -> bool
    { return not isFull() or (kind == PartyKind::PARTY and botCount > 1); }

    [[nodiscard]] auto canStart() const noexcept -> bool
    { return size() >= MinPlayers and size() <= maxPlayers(); }

    [[nodiscard]] auto size() const noexcept -> std::size_t
    { return std::size(players) + botCount; }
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
    // Keeps the limit of players per lobby, and a player sits in one lobby at most. A party that is full of bots has
    // one fewer with the player (`LobbyInfo::hasSeatForPlayer`).
    [[nodiscard]] virtual auto seat(TableId id, PlayerIdView playerId) -> bool = 0;
    virtual auto unseat(PlayerIdView playerId) -> void = 0;
    [[nodiscard]] virtual auto addBot(TableId id) -> bool = 0;
    virtual auto clearBots(TableId id) -> void = 0;
    [[nodiscard]] virtual auto find(TableId id) const -> std::optional<LobbyInfo> = 0;
    [[nodiscard]] virtual auto findByPlayer(PlayerIdView playerId) const -> std::optional<TableId> = 0;
    // A lobby that becomes something else isn't a played match anymore
    virtual auto setKind(TableId id, PartyKind kind) -> void = 0;
    // The game of the match starts: see `LobbyInfo::isPlayed`
    virtual auto setPlayed(TableId id) -> void = 0;
    virtual auto setInGame(TableId id, bool inGame) -> void = 0;
    // Where a solo player who looks for a match goes: the match with a free seat that has the most players, the
    // oldest of such ones. None when a new one is to be opened.
    [[nodiscard]] virtual auto findOpenMatch() const -> std::optional<TableId> = 0;
    // The matches with a free seat, the oldest first
    [[nodiscard]] virtual auto openMatches() const -> std::vector<TableId> = 0;
    [[nodiscard]] virtual auto size() const -> std::size_t = 0;
    [[nodiscard]] virtual auto lastId() const -> TableId = 0;
    virtual auto setLastId(TableId lastId) -> void = 0;
    [[nodiscard]] virtual auto restore(LobbyInfo lobby) -> bool = 0;
};

class InMemoryLobbyDirectory final : public LobbyDirectory {
public:
    [[nodiscard]] auto create() -> TableId override
    {
        const auto id = ++m_lastId;
        m_lobbies.emplace(id, LobbyInfo{.id = id, .players = {}, .kind = PartyKind::PARTY, .isPlayed = false});
        return id;
    }

    auto remove(const TableId id) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        for (const auto& playerId : it->second.players) { m_tableIdByPlayerId.erase(playerId); }
        m_openMatches.erase(id);
        m_lobbies.erase(it);
    }

    [[nodiscard]] auto seat(const TableId id, const PlayerIdView playerId) -> bool override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)
            or it->second.inGame
            or not it->second.hasSeatForPlayer()
            or m_tableIdByPlayerId.contains(playerId)) {
            return false;
        }
        if (it->second.isFull()) { --it->second.botCount; }
        it->second.players.emplace_back(playerId);
        m_tableIdByPlayerId.emplace(playerId, id);
        updateOpenMatch(it->second);
        return true;
    }

    auto unseat(const PlayerIdView playerId) -> void override
    {
        const auto it = m_tableIdByPlayerId.find(playerId);
        if (it == std::end(m_tableIdByPlayerId)) { return; }
        auto& lobby = m_lobbies.at(it->second);
        std::erase(lobby.players, playerId);
        m_tableIdByPlayerId.erase(it);
        updateOpenMatch(lobby);
    }

    [[nodiscard]] auto addBot(const TableId id) -> bool override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)
            or it->second.kind != PartyKind::PARTY
            or it->second.inGame
            or it->second.size() >= MinPlayers) {
            return false;
        }
        ++it->second.botCount;
        updateOpenMatch(it->second);
        return true;
    }

    auto clearBots(const TableId id) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        it->second.botCount = 0;
        updateOpenMatch(it->second);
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

    auto setKind(const TableId id, const PartyKind kind) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        if (it->second.kind != kind) {
            it->second.isPlayed = false;
            it->second.inGame = false;
        }
        it->second.kind = kind;
        updateOpenMatch(it->second);
    }

    auto setPlayed(const TableId id) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        it->second.isPlayed = true;
        updateOpenMatch(it->second);
    }

    auto setInGame(const TableId id, const bool inGame) -> void override
    {
        const auto it = m_lobbies.find(id);
        if (it == std::end(m_lobbies)) { return; }
        it->second.inGame = inGame;
    }

    // The matches with a free seat are few at a time, since whoever looks for a match fills them first: looking
    // through them doesn't grow with the number of lobbies
    [[nodiscard]] auto findOpenMatch() const -> std::optional<TableId> override
    {
        auto best = std::optional<TableId>{};
        auto bestSize = std::size_t{};
        for (const auto id : m_openMatches) { // the oldest first
            const auto size = std::size(m_lobbies.at(id).players);
            if (not best or size > bestSize) {
                best = id;
                bestSize = size;
            }
        }
        return best;
    }

    [[nodiscard]] auto openMatches() const -> std::vector<TableId> override
    { return {std::begin(m_openMatches), std::end(m_openMatches)}; }

    [[nodiscard]] auto size() const -> std::size_t override
    { return std::size(m_lobbies); }

    [[nodiscard]] auto lastId() const -> TableId override
    { return m_lastId; }

    auto setLastId(const TableId lastId) -> void override
    { m_lastId = std::max(m_lastId, lastId); }

    [[nodiscard]] auto restore(LobbyInfo lobby) -> bool override
    {
        if (lobby.id == 0 or m_lobbies.contains(lobby.id)) { return false; }
        for (const auto& playerId : lobby.players) {
            if (m_tableIdByPlayerId.contains(playerId)) { return false; }
        }
        const auto id = lobby.id;
        for (const auto& playerId : lobby.players) { m_tableIdByPlayerId.emplace(playerId, id); }
        auto [it, _] = m_lobbies.emplace(id, std::move(lobby));
        updateOpenMatch(it->second);
        m_lastId = std::max(m_lastId, id);
        return true;
    }

private:
    auto updateOpenMatch(const LobbyInfo& lobby) -> void
    {
        if (lobby.kind == PartyKind::MATCH and not lobby.isPlayed and not lobby.isFull()) {
            m_openMatches.insert(lobby.id);
        } else {
            m_openMatches.erase(lobby.id);
        }
    }

    TableId m_lastId{};
    std::map<TableId, LobbyInfo> m_lobbies;
    std::map<PlayerId, TableId, std::less<>> m_tableIdByPlayerId;
    std::set<TableId> m_openMatches; // the matches with a free seat
};

} // namespace pref
