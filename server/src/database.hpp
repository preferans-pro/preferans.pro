// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/proto.hpp"
#include "deal_storage.hpp"

#include <SQLiteCpp/SQLiteCpp.h>
#include <common/common.hpp>
#include <common/logger.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <gsl/gsl>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// The data on the disk: an SQLite database in the WAL mode, one file (with `<file>-wal` and `<file>-shm` next to it
// while it is open). The server reads it into GameData at startup, all but the games with their deals, and then only
// writes to it: every change of the data is a `StoreChange`, and the changes made since the last write go in one
// transaction, so a write costs as much as what has changed, and a crash leaves the transactions that were committed.
// A commit waits for the disk (`synchronous = FULL`).
//
// The games with their deals are most of the data, and they only grow: nobody holds them all in the memory but who
// asks for it (`Games::All`: tests). The server writes a deal when it is
// over and never reads one; pref-cli and Prefbuff read the deals of the one game they show (`readGame`).
//
// The tables follow GameData, except that a Deal is stored whole, serialized, in one row. The rows are read in the
// order they were added (`ORDER BY rowid`), which is the order of the repeated fields in GameData: a row that is
// updated keeps its place, as an element that is replaced does. Prefbuff and Prefadmin read the same tables (`Database`
// in tools/prefbuff/server.py, `AdminDatabase` in tools/prefadmin/server.py): keep them in sync.
//
// The pictures of the players (`avatars`) are not in GameData, as the deals are not: the users have the version of
// theirs (User.avatar_version, read of that table), and the server reads a picture when a player asks for it
// (`StoreDatabase::readAvatars`), on the writer thread.
//
// What the players do (`logins`: their sessions) and what happens to their accounts (`events`: by the players
// themselves or by an administrator) is not in GameData either: it is written as it happens, as the deals are, and the
// server never reads it. Prefadmin does.

namespace pref {

inline constexpr auto DatabaseVersion = 10; // `PRAGMA user_version`
inline constexpr auto CompactDealsDatabaseVersion = 9;
inline constexpr auto LiveStateDatabaseVersion = 10;
// The oldest version that is still read as it is (a reader doesn't change the file); whoever opens it to write
// upgrades it (`openDatabase`). Version 1 has no `users.subscription`: nobody has a subscription there. Versions 1 and
// 2 have no `users.terms_accepted`: nobody has accepted the terms of use there. Versions 1 to 3 have no
// `friend_requests`: no friend request waits for an answer there.
// Versions 1 to 4 have no `avatars`: nobody has a picture there. Versions 1 to 5 have no administrators, bans, dates of
// the users (`users.admin`, `banned`, `created`, ...), `logins` and `events`: nobody is an administrator or banned
// there. Versions 1 to 6 have no `users.hidden_from_ladder`: everyone is in the ladder there. Versions 1 to 7 have no
// practice games (`user_games.game_type` of `GameType::PRACTICE_GAME`, games against bots, which count for no season):
// the schema is the same, and the version only keeps a program that doesn't know them from reading the rows as games of
// the seasons (an older server or tool refuses the database), so the upgrade only sets the version. Versions 1 to 8
// store `deals.data` as a serialized `Deal`; version 9 stores a serialized `StoredDeal` (`deal_storage.hpp`). Version
// 10 adds `live_state`, written by the server on a clean stop and deleted on the next start (tools ignore it).
inline constexpr auto OldestReadableDatabaseVersion = 1;
inline constexpr auto DatabaseBusyTimeout = std::chrono::milliseconds{5000}; // waiting for the lock of another process

// Which games (GameData.games, with their deals) are read or written with the rest of the data. None: the games are
// not read, and whoever writes the data leaves the ones of the database as they are.
enum class Games : std::uint8_t {
    All,
    None,
};

// clang-format off
inline constexpr auto DatabaseSchema = R"sql(
CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY,
    player_id TEXT NOT NULL UNIQUE,
    player_name TEXT NOT NULL,
    password TEXT NOT NULL,
    version INTEGER NOT NULL,
    subscription INTEGER NOT NULL DEFAULT 0,
    terms_accepted INTEGER NOT NULL DEFAULT 0,
    admin INTEGER NOT NULL DEFAULT 0,
    created INTEGER NOT NULL DEFAULT 0,
    last_seen INTEGER NOT NULL DEFAULT 0,
    banned INTEGER NOT NULL DEFAULT 0,
    banned_until INTEGER NOT NULL DEFAULT 0,
    ban_reason TEXT NOT NULL DEFAULT '',
    hidden_from_ladder INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS auth_tokens (
    player_id TEXT NOT NULL,
    token TEXT NOT NULL,
    UNIQUE (player_id, token)
);
CREATE TABLE IF NOT EXISTS friends (
    player_id TEXT NOT NULL,
    friend_id TEXT NOT NULL,
    UNIQUE (player_id, friend_id)
);
CREATE TABLE IF NOT EXISTS user_games (
    player_id TEXT NOT NULL,
    game_id INTEGER NOT NULL,
    game_type INTEGER NOT NULL,
    timestamp INTEGER NOT NULL,
    duration INTEGER NOT NULL,
    pool INTEGER NOT NULL,
    dump INTEGER NOT NULL,
    whists INTEGER NOT NULL,
    mmr INTEGER NOT NULL,
    UNIQUE (player_id, game_id)
);
CREATE TABLE IF NOT EXISTS seasons (
    id INTEGER PRIMARY KEY,
    started INTEGER NOT NULL,
    first_game_id INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS games (
    id INTEGER NOT NULL UNIQUE
);
CREATE TABLE IF NOT EXISTS deals (
    game_id INTEGER NOT NULL,
    deal_id INTEGER NOT NULL,
    data BLOB NOT NULL, -- a serialized StoredDeal (a Deal before version 9)
    UNIQUE (game_id, deal_id)
);
)sql";

// Version 4: the friend requests that wait for an answer, who has asked whom (a friendship is the two rows of
// `friends`, made when a request is accepted), looked up by whom they ask too. Made with the rest of the schema, and
// by the upgrade of an older database.
inline constexpr auto FriendRequestsSchema = R"sql(
CREATE TABLE IF NOT EXISTS friend_requests (
    player_id TEXT NOT NULL,
    to_id TEXT NOT NULL,
    UNIQUE (player_id, to_id)
);
CREATE INDEX IF NOT EXISTS friend_requests_by_to ON friend_requests (to_id);
)sql";

// The pictures of the players (since version 5): a PNG each, see `isValidAvatarPng`
inline constexpr auto AvatarsSchema = R"sql(
CREATE TABLE IF NOT EXISTS avatars (
    player_id TEXT PRIMARY KEY,
    version INTEGER NOT NULL,
    image BLOB NOT NULL
);
)sql";

// Since version 6: the sessions of the players, a connection each, from the login to its end, and the history of the
// accounts and of the server: by the players themselves (a sign-up, a new name), by an administrator (a ban), which
// stays when the account is deleted, or by the server (its start and stop). The IDs are given by the server, in the
// order of the time; the sessions are looked up by the player and by the time, the events by whom and what they are.
inline constexpr auto ActivitySchema = R"sql(
CREATE TABLE IF NOT EXISTS logins (
    id INTEGER PRIMARY KEY,
    player_id TEXT NOT NULL,
    started INTEGER NOT NULL, -- the clock of user_games.timestamp
    duration INTEGER NOT NULL DEFAULT -1, -- seconds; -1 while the session goes on, or when the server has stopped first
    kind TEXT NOT NULL, -- password, token, sign-up
    client TEXT NOT NULL, -- web, native, unknown
    client_version TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS logins_by_player ON logins (player_id, started);
CREATE INDEX IF NOT EXISTS logins_by_started ON logins (started);
CREATE TABLE IF NOT EXISTS events (
    id INTEGER PRIMARY KEY,
    time INTEGER NOT NULL, -- the clock of user_games.timestamp
    kind TEXT NOT NULL, -- sign-up, rename, ban, kick, server-start, ... (see `EventKind`)
    player_id TEXT NOT NULL, -- whom it is about, empty for the server
    actor_id TEXT NOT NULL, -- who did it: the player, an administrator, empty for the server
    old_value TEXT NOT NULL DEFAULT '',
    new_value TEXT NOT NULL DEFAULT '',
    number INTEGER NOT NULL DEFAULT 0 -- a time, a game, a season, on or off: as the kind has it
);
CREATE INDEX IF NOT EXISTS events_by_player ON events (player_id, id);
CREATE INDEX IF NOT EXISTS events_by_kind ON events (kind, id);
)sql";

// Version 10: at most one live-state snapshot written at a clean stop and deleted at the next start.
inline constexpr auto LiveStateSchema = R"sql(
CREATE TABLE IF NOT EXISTS live_state (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    data BLOB NOT NULL
);
)sql";

// The columns of the users since version 6, added to an older database by its upgrade
inline constexpr auto UserColumnsOfVersion6 = std::array{
    std::pair{"admin", "INTEGER NOT NULL DEFAULT 0"},
    std::pair{"created", "INTEGER NOT NULL DEFAULT 0"},
    std::pair{"last_seen", "INTEGER NOT NULL DEFAULT 0"},
    std::pair{"banned", "INTEGER NOT NULL DEFAULT 0"},
    std::pair{"banned_until", "INTEGER NOT NULL DEFAULT 0"},
    std::pair{"ban_reason", "TEXT NOT NULL DEFAULT ''"},
};
// clang-format on

// What is looked up by the game: the games of a season are a range of game IDs, so the server at its start and
// Prefbuff read the games of the users of one season, not all of them ever played. Made whenever the database is
// opened to be written, so that a database made before the index gets it; whoever only reads works without it.
inline constexpr auto DatabaseIndexes = "CREATE INDEX IF NOT EXISTS user_games_by_game ON user_games (game_id)";

// One change of GameData. A change holds what it changes as a whole, so writing it again changes nothing.
struct UserGameChange {
    PlayerId playerId;
    UserGame game; // replaces the game of the user with this ID, or is added
};

struct DealChange {
    std::int32_t gameId{}; // the game is added when there isn't one
    std::int32_t dealId{};
    std::string deal; // a serialized Deal: replaces the deal of the game with this ID, or is added
};

struct AuthTokenAdded {
    PlayerId playerId;
    std::string authToken;
};

struct AuthTokenRevoked {
    PlayerId playerId;
    std::string authToken;
};

// A user who signed up (with the terms of use accepted) or was made by an administrator (without): added, unless there
// is a user with this ID already
struct UserAdded {
    PlayerId playerId;
    PlayerName playerName;
    std::string passwordHash;
    std::int64_t created{};
    bool termsAccepted = true;
};

// A user has accepted the terms of use, or is to accept them again at the next login
struct TermsChanged {
    PlayerId playerId;
    bool accepted{};
};

// A user is an administrator, or isn't anymore
struct AdminChanged {
    PlayerId playerId;
    bool admin{};
};

// A user is left out of the ladder of the others, or is in it again
struct LadderVisibilityChanged {
    PlayerId playerId;
    bool hidden{};
};

// A user has a subscription, or hasn't anymore
struct SubscriptionChanged {
    PlayerId playerId;
    bool subscription{};
};

// A user is banned, until a time (0: for good), with the reason, or isn't anymore
struct BanChanged {
    PlayerId playerId;
    bool banned{};
    std::int64_t until{};
    std::string reason;
};

// The latest session of a user has ended
struct LastSeenChanged {
    PlayerId playerId;
    std::int64_t time{};
};

// Every token of a user is revoked: they log in with the password again, everywhere
struct AuthTokensRevoked {
    PlayerId playerId;
};

// An administrator has given a user a new password: every token of theirs is revoked
struct PasswordSet {
    PlayerId playerId;
    std::string passwordHash;
};

// A game a user has played doesn't count anymore (an administrator has voided it): the deals stay
struct UserGameRemoved {
    PlayerId playerId;
    std::int32_t gameId{};
};

// A season has started: added, or replaces the season with this ID
struct SeasonAdded {
    std::int32_t id{};
    std::int64_t started{};
    std::int32_t firstGameId{};
};

// A session of a player has started (a connection that has logged in): added, unless there is one with this ID
struct LoginStarted {
    std::int64_t id{};
    PlayerId playerId;
    std::int64_t started{};
    std::string kind; // password, token, sign-up
    std::string client; // web, native, unknown
    std::string clientVersion;
};

// The session has ended, after that many seconds
struct LoginEnded {
    std::int64_t id{};
    std::int64_t duration{};
};

// Something has happened to an account, or to the server: added, unless there is one with this ID
struct EventAdded {
    std::int64_t id{};
    std::int64_t time{};
    std::string kind;
    PlayerId playerId; // whom it is about, empty for the server
    PlayerId actorId; // who did it: the player, an administrator, empty for the server
    std::string oldValue;
    std::string newValue;
    std::int64_t number{};
};

// A user has deleted their account: the user, their tokens, both sides of their friendships, their friend requests
// (the ones they have sent and the ones they have got), their games, their picture, their sessions and what they did
// to their account go. What the administrators did to it (`events` by another actor) stays.
struct UserRemoved {
    PlayerId playerId;
};

// A user has asked another one to be friends: added, unless it is there already
struct FriendRequestAdded {
    PlayerId playerId;
    PlayerId toId;
};

// A friend request is no more: declined or withdrawn
struct FriendRequestRemoved {
    PlayerId playerId;
    PlayerId toId;
};

// Two users are friends: both sides are added, unless they are there, and the requests between them go, either way
struct FriendshipAdded {
    PlayerId playerId;
    PlayerId friendId;
};

// Two users aren't friends anymore: both sides go
struct FriendshipRemoved {
    PlayerId playerId;
    PlayerId friendId;
};

// A user has a new name, which they log in with
struct UserRenamed {
    PlayerId playerId;
    PlayerName playerName;
};

// A user has a new password: the token is the only one they have from now on, the others are revoked
struct PasswordChanged {
    PlayerId playerId;
    std::string passwordHash;
    std::string authToken;
};

// A user has a new picture, or none (version 0, the image empty): it replaces the one they had
struct AvatarChanged {
    PlayerId playerId;
    std::int32_t version{};
    std::string image; // a PNG
};

struct LiveStateSaved {
    std::string data;
};

struct LiveStateCleared { };

using StoreChange = std::variant<
    UserGameChange,
    DealChange,
    AuthTokenAdded,
    AuthTokenRevoked,
    UserAdded,
    TermsChanged,
    UserRemoved,
    FriendRequestAdded,
    FriendRequestRemoved,
    FriendshipAdded,
    FriendshipRemoved,
    UserRenamed,
    PasswordChanged,
    AvatarChanged,
    AdminChanged,
    SubscriptionChanged,
    BanChanged,
    LastSeenChanged,
    AuthTokensRevoked,
    PasswordSet,
    UserGameRemoved,
    SeasonAdded,
    LoginStarted,
    LoginEnded,
    EventAdded,
    LadderVisibilityChanged,
    LiveStateSaved,
    LiveStateCleared>;

namespace detail {

struct Blob {
    std::string_view bytes;
};

inline auto bindValue(SQLite::Statement& statement, const int index, const std::int32_t value) -> void
{ statement.bind(index, value); }

inline auto bindValue(SQLite::Statement& statement, const int index, const std::int64_t value) -> void
{ statement.bind(index, value); }

inline auto bindValue(SQLite::Statement& statement, const int index, const std::string_view value) -> void
{ statement.bind(index, std::string{value}); }

inline auto bindValue(SQLite::Statement& statement, const int index, const Blob value) -> void
{ statement.bind(index, std::data(value.bytes), gsl::narrow<int>(std::size(value.bytes))); }

// Runs a statement that returns no rows, with its parameters in their order
template<typename... Args>
auto run(SQLite::Statement& statement, const Args&... args) -> void
{
    statement.tryReset(); // whatever the previous run has left: its error is not of this one
    auto index = 0;
    (bindValue(statement, ++index, args), ...);
    statement.exec();
}

template<typename... Args>
auto run(SQLite::Database& db, const char* const query, const Args&... args) -> void
{
    auto statement = SQLite::Statement{db, query};
    run(statement, args...);
}

[[nodiscard]] inline auto databaseError(const fs::path& path, const std::string_view what) -> std::runtime_error
{ return std::runtime_error{fmt::format("{} is not a database of the game: {}", path.string(), what)}; }

[[nodiscard]] inline auto hasColumn(SQLite::Database& db, const std::string_view table, const std::string_view column)
    -> bool
{
    auto query = SQLite::Statement{db, fmt::format("SELECT 1 FROM pragma_table_info('{}') WHERE name = ?", table)};
    query.bind(1, std::string{column});
    return query.executeStep();
}

// Version 6: what an older database lacks of it is added, whatever of it is there already
inline auto upgradeToVersion6(SQLite::Database& db) -> void
{
    for (const auto& [column, declaration] : UserColumnsOfVersion6) {
        if (not hasColumn(db, "users", column)) {
            db.exec(fmt::format("ALTER TABLE users ADD COLUMN {} {}", column, declaration));
        }
    }
    db.exec(ActivitySchema);
}

struct CompactDealsUpgrade {
    std::size_t converted{};
    std::size_t legacy{};
};

// Version 9: packs every `deals.data` row from serialized `Deal` into `StoredDeal`, updating by rowid so row order is
// preserved. Unparseable rows stay as their original bytes wrapped in `StoredDeal.legacy` with a warning.
[[nodiscard]] inline auto upgradeToVersion9(SQLite::Database& db) -> CompactDealsUpgrade
{
    auto stats = CompactDealsUpgrade{};
    auto select = SQLite::Statement{
        db, "SELECT rowid, game_id, deal_id, data FROM deals WHERE rowid > ? ORDER BY rowid LIMIT 512"};
    auto update = SQLite::Statement{db, "UPDATE deals SET data = ? WHERE rowid = ?"};
    auto lastRowId = std::int64_t{0};
    auto batch = std::vector<std::pair<std::int64_t, std::string>>{};
    batch.reserve(512uz);
    for (;;) {
        batch.clear();
        select.tryReset();
        select.bind(1, lastRowId);
        while (select.executeStep()) {
            const auto rowId = select.getColumn(0).getInt64();
            const auto gameId = select.getColumn(1).getInt();
            const auto dealId = select.getColumn(2).getInt();
            const auto raw = select.getColumn(3).getString();
            lastRowId = rowId;
            auto deal = Deal{};
            if (not deal.ParseFromArray(raw.data(), static_cast<int>(raw.size()))) {
                PREF_W(
                    "database: game {} deal {} failed to parse during upgrade to version 9, keeping raw bytes as "
                    "legacy",
                    gameId,
                    dealId);
                batch.emplace_back(rowId, legacyStoredDealBytes(raw));
                ++stats.converted;
                ++stats.legacy;
                continue;
            }
            const auto stored = packDeal(deal);
            if (stored.has_legacy()) { ++stats.legacy; }
            batch.emplace_back(rowId, stored.SerializeAsString());
            ++stats.converted;
        }
        select.tryReset();
        if (batch.empty()) { break; }
        for (const auto& [rowId, packed] : batch) { run(update, Blob{packed}, rowId); }
    }
    return stats;
}

} // namespace detail

// Opens the database for reading and writing, as the server and whoever stores the data do. A missing or an empty file
// becomes an empty database. A file that isn't a database of the game is an error.
[[nodiscard]] inline auto openDatabase(
    const fs::path& path, const std::chrono::milliseconds busyTimeout = DatabaseBusyTimeout) -> SQLite::Database
{
    try {
        auto db = SQLite::Database{
            path.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE, gsl::narrow<int>(busyTimeout.count())};
        if (const auto mode = db.execAndGet("PRAGMA journal_mode = WAL").getString(); mode != "wal") {
            throw std::runtime_error{fmt::format("the journal mode is {}, not wal", mode)};
        }
        db.exec("PRAGMA synchronous = FULL");
        const auto version = db.execAndGet("PRAGMA user_version").getInt();
        if (version == 0) {
            auto transaction = SQLite::Transaction{db, SQLite::TransactionBehavior::IMMEDIATE};
            db.exec(DatabaseSchema);
            db.exec(FriendRequestsSchema);
            db.exec(AvatarsSchema);
            db.exec(ActivitySchema);
            db.exec(LiveStateSchema);
            db.exec(fmt::format("PRAGMA user_version = {}", DatabaseVersion));
            transaction.commit();
        } else if (version >= OldestReadableDatabaseVersion and version < DatabaseVersion) {
            auto compactUpgrade = std::optional<detail::CompactDealsUpgrade>{};
            auto transaction = SQLite::Transaction{db, SQLite::TransactionBehavior::IMMEDIATE};
            if (version < 2) { db.exec("ALTER TABLE users ADD COLUMN subscription INTEGER NOT NULL DEFAULT 0"); }
            if (version < 3) { db.exec("ALTER TABLE users ADD COLUMN terms_accepted INTEGER NOT NULL DEFAULT 0"); }
            if (version < 4) { db.exec(FriendRequestsSchema); }
            if (version < 5) { db.exec(AvatarsSchema); }
            if (version < 6) { detail::upgradeToVersion6(db); }
            if (version < 7 and not detail::hasColumn(db, "users", "hidden_from_ladder")) {
                db.exec("ALTER TABLE users ADD COLUMN hidden_from_ladder INTEGER NOT NULL DEFAULT 0");
            }
            if (version < CompactDealsDatabaseVersion) { compactUpgrade = detail::upgradeToVersion9(db); }
            if (version < LiveStateDatabaseVersion) { db.exec(LiveStateSchema); }
            db.exec(fmt::format("PRAGMA user_version = {}", DatabaseVersion));
            transaction.commit();
            PREF_I("database: {} is upgraded from version {} to {}", path.string(), version, DatabaseVersion);
            if (compactUpgrade) {
                auto ec = std::error_code{};
                const auto sizeBefore = fs::file_size(path, ec);
                const auto hasSizeBefore = not ec;
                try {
                    db.exec("VACUUM");
                } catch (const std::exception& error) {
                    PREF_W("database: VACUUM failed after upgrade of {}: {}", path.string(), error.what());
                }
                try {
                    auto checkpoint = SQLite::Statement{db, "PRAGMA wal_checkpoint(TRUNCATE)"};
                    if (not checkpoint.executeStep() or checkpoint.getColumn(0).getInt() != 0) {
                        PREF_W("database: wal_checkpoint(TRUNCATE) was busy after upgrade of {}", path.string());
                    }
                } catch (const std::exception& error) {
                    PREF_W(
                        "database: wal_checkpoint(TRUNCATE) failed after upgrade of {}: {}",
                        path.string(),
                        error.what());
                }
                ec = {};
                const auto sizeAfter = fs::file_size(path, ec);
                const auto hasSizeAfter = not ec;
                PREF_I(
                    "database: {} packed {} deals ({} legacy), file size {} -> {} bytes",
                    path.string(),
                    compactUpgrade->converted,
                    compactUpgrade->legacy,
                    hasSizeBefore ? fmt::format("{}", sizeBefore) : "unknown",
                    hasSizeAfter ? fmt::format("{}", sizeAfter) : "unknown");
            }
        } else if (version != DatabaseVersion) {
            throw std::runtime_error{fmt::format("its version is {}, not {}", version, DatabaseVersion)};
        }
        db.exec(DatabaseIndexes);
        return db;
    } catch (const std::exception& error) {
        throw detail::databaseError(path, error.what());
    }
}

namespace detail {

[[nodiscard]] inline auto parseDeal(
    SQLite::Statement& query, const int column, const std::int32_t gameId, const int version) -> Deal
{
    const auto bytes = query.getColumn(column).getString();
    if (version >= CompactDealsDatabaseVersion) {
        try {
            return dealFromStoredBytes(bytes);
        } catch (const std::exception&) {
            throw std::runtime_error{fmt::format("can't parse a deal of the game {}", gameId)};
        }
    }
    auto deal = Deal{};
    if (not deal.ParseFromString(bytes)) {
        throw std::runtime_error{fmt::format("can't parse a deal of the game {}", gameId)};
    }
    return deal;
}

} // namespace detail

// The latest game the database knows of, 0 when there are none: the games are not in the data read without them
[[nodiscard]] inline auto lastStoredGameId(SQLite::Database& db) -> std::int32_t
{
    // a practice game is in `user_games` only, and may have no deal yet: its ID is taken all the same
    return std::max(
        {db.execAndGet("SELECT coalesce(max(id), 0) FROM games").getInt(),
         db.execAndGet("SELECT coalesce(max(game_id), 0) FROM deals").getInt(),
         db.execAndGet("SELECT coalesce(max(game_id), 0) FROM user_games").getInt()});
}

// The game with its deals, in the order they were added; nothing when the database has no such game
[[nodiscard]] inline auto readGame(SQLite::Database& db, const std::int32_t gameId) -> std::optional<Game>
{
    auto transaction = SQLite::Transaction{db};
    const auto version = db.execAndGet("PRAGMA user_version").getInt();
    auto result = std::optional<Game>{};
    auto known = SQLite::Statement{db, "SELECT 1 FROM games WHERE id = ?"};
    known.bind(1, gameId);
    if (known.executeStep()) { result.emplace().set_id(gameId); }
    auto query = SQLite::Statement{db, "SELECT data FROM deals WHERE game_id = ? ORDER BY rowid"};
    query.bind(1, gameId);
    while (query.executeStep()) {
        if (not result) { result.emplace().set_id(gameId); }
        *result->add_deals() = detail::parseDeal(query, 0, gameId, version);
    }
    transaction.commit();
    return result;
}

namespace detail {

// What the players made in the finished seasons, i.e., in all but the last one: by the index of the season in
// GameData.seasons, per user, the MMR and the number of the games
using FinishedSeasons = std::vector<std::unordered_map<const User*, std::pair<std::int32_t, std::int32_t>>>;

// The index in GameData.seasons of the season the game is of, as `seasonIdByGameId` has it: a game belongs to the
// last season that starts before it, and to the first one when there is none
[[nodiscard]] inline auto seasonIndexByGameId(const GameData& data, const std::int32_t gameId) -> int
{
    const auto& seasons = data.seasons();
    const auto it = std::ranges::upper_bound(seasons, gameId, std::less{}, &Season::first_game_id);
    return it == std::begin(seasons) ? 0 : static_cast<int>(std::distance(std::begin(seasons), it)) - 1;
}

// In the transaction of the caller. With `finished`, the games of the users (User.games) are read of the current
// season only, and the ones of the finished seasons are summed up there: one pass over all of them, as they lie. The
// practice games are left out then: the server never uses them (pref-cli and the tests, which read without
// `finished`, have them, and write them back).
[[nodiscard]] inline auto readGameData(SQLite::Database& db, const Games which, FinishedSeasons* const finished = {})
    -> GameData
{
    auto result = GameData{};
    for (auto query = SQLite::Statement{db, "SELECT id, started, first_game_id FROM seasons ORDER BY id"};
         query.executeStep();) {
        auto& season = *result.add_seasons();
        season.set_id(query.getColumn(0).getInt());
        season.set_started(query.getColumn(1).getInt64());
        season.set_first_game_id(query.getColumn(2).getInt());
    }
    auto users = std::unordered_map<std::string, User*>{};
    // an older database, which is only read, has no subscriptions (version 1), no terms accepted (1 and 2), and no
    // administrators, dates and bans (1 to 5), and nobody hidden from the ladder (1 to 6)
    const auto version = db.execAndGet("PRAGMA user_version").getInt();
    const auto usersQuery = fmt::format(
        "SELECT player_id, player_name, password, version, {}, {}, {}, {} FROM users ORDER BY id",
        version >= 2 ? "subscription" : "0",
        version >= 3 ? "terms_accepted" : "0",
        version >= 6 ? "admin, created, last_seen, banned, banned_until, ban_reason" : "0, 0, 0, 0, 0, ''",
        version >= 7 ? "hidden_from_ladder" : "0");
    for (auto query = SQLite::Statement{db, usersQuery}; query.executeStep();) {
        auto& user = *result.add_users();
        user.set_player_id(query.getColumn(0).getString());
        user.set_player_name(query.getColumn(1).getString());
        user.set_password(query.getColumn(2).getString());
        user.set_version(query.getColumn(3).getInt());
        user.set_subscription(query.getColumn(4).getInt() != 0);
        user.set_terms_accepted(query.getColumn(5).getInt() != 0);
        user.set_admin(query.getColumn(6).getInt() != 0);
        user.set_created(query.getColumn(7).getInt64());
        user.set_last_seen(query.getColumn(8).getInt64());
        user.set_banned(query.getColumn(9).getInt() != 0);
        user.set_banned_until(query.getColumn(10).getInt64());
        user.set_ban_reason(query.getColumn(11).getString());
        user.set_hidden_from_ladder(query.getColumn(12).getInt() != 0);
        users.try_emplace(std::string{user.player_id()}, &user);
    }
    const auto userOf = [&](const std::string& playerId) -> User* {
        const auto it = users.find(playerId);
        if (it == std::end(users)) { PREF_W("error: database: {} not found", PREF_V(playerId)); }
        return it != std::end(users) ? it->second : nullptr;
    };
    for (auto query = SQLite::Statement{db, "SELECT player_id, token FROM auth_tokens ORDER BY rowid"};
         query.executeStep();) {
        if (auto* user = userOf(query.getColumn(0).getString())) {
            user->add_auth_tokens(query.getColumn(1).getString());
        }
    }
    for (auto query = SQLite::Statement{db, "SELECT player_id, friend_id FROM friends ORDER BY rowid"};
         query.executeStep();) {
        if (auto* user = userOf(query.getColumn(0).getString())) { user->add_friends(query.getColumn(1).getString()); }
    }
    // nor friend requests (1 to 3)
    if (version >= 4) {
        for (auto query = SQLite::Statement{db, "SELECT player_id, to_id FROM friend_requests ORDER BY rowid"};
             query.executeStep();) {
            if (auto* user = userOf(query.getColumn(0).getString())) {
                user->add_friend_requests(query.getColumn(1).getString());
            }
        }
    }
    // the versions of the pictures, not the pictures: a database older than version 5 has none
    if (version >= 5) {
        for (auto query = SQLite::Statement{db, "SELECT player_id, version FROM avatars ORDER BY rowid"};
             query.executeStep();) {
            if (auto* user = userOf(query.getColumn(0).getString())) {
                user->set_avatar_version(query.getColumn(1).getInt());
            }
        }
    }
    const auto finishedCount = std::max(0, result.seasons_size() - 1);
    if (finished) { finished->assign(static_cast<std::size_t>(finishedCount), {}); }
    for (auto query = SQLite::Statement{
             db,
             "SELECT player_id, game_id, game_type, timestamp, duration, pool, dump, whists, mmr "
             "FROM user_games ORDER BY rowid"};
         query.executeStep();) {
        if (auto* user = userOf(query.getColumn(0).getString())) {
            const auto gameId = query.getColumn(1).getInt();
            if (finished and static_cast<GameType>(query.getColumn(2).getInt()) == GameType::PRACTICE_GAME) {
                continue;
            }
            if (const auto season = finished ? seasonIndexByGameId(result, gameId) : finishedCount;
                season < finishedCount) {
                auto& [mmr, games] = (*finished)[static_cast<std::size_t>(season)][user];
                mmr += query.getColumn(8).getInt();
                ++games;
                continue;
            }
            auto& game = *user->add_games();
            game.set_id(gameId);
            game.set_game_type(static_cast<GameType>(query.getColumn(2).getInt()));
            game.set_timestamp(query.getColumn(3).getInt64());
            game.set_duration(query.getColumn(4).getInt());
            game.set_pool(query.getColumn(5).getInt());
            game.set_dump(query.getColumn(6).getInt());
            game.set_whists(query.getColumn(7).getInt());
            game.set_mmr(query.getColumn(8).getInt());
        }
    }
    if (which == Games::None) { return result; }
    auto games = std::unordered_map<std::int32_t, Game*>{};
    const auto gameOf = [&](const std::int32_t gameId) -> Game& {
        const auto [it, isNew] = games.try_emplace(gameId, nullptr);
        if (isNew) {
            it->second = result.add_games();
            it->second->set_id(gameId);
        }
        return *it->second;
    };
    for (auto query = SQLite::Statement{db, "SELECT id FROM games ORDER BY rowid"}; query.executeStep();) {
        std::ignore = gameOf(query.getColumn(0).getInt());
    }
    for (auto query = SQLite::Statement{db, "SELECT game_id, data FROM deals ORDER BY rowid"}; query.executeStep();) {
        const auto gameId = query.getColumn(0).getInt();
        *gameOf(gameId).add_deals() = parseDeal(query, 1, gameId, version);
    }
    return result;
}

} // namespace detail

// The data, as one view of it: whoever writes meanwhile doesn't get in the way
[[nodiscard]] inline auto readGameData(SQLite::Database& db, const Games which = Games::All) -> GameData
{
    auto transaction = SQLite::Transaction{db};
    auto result = detail::readGameData(db, which);
    transaction.commit();
    return result;
}

// Replaces whatever the database has with the data, in one transaction. Without the games (`Games::None`: the data
// was read without them), the games and the deals of the database stay as they are. The pictures of the players, their
// sessions and the events of their accounts aren't in the data: the ones of the users who are there stay as they are,
// the others go, as with `UserRemoved` (what administrators did to an account stays).
inline auto writeGameData(SQLite::Database& db, const GameData& data, const Games which = Games::All) -> void
{
    using detail::run;
    auto transaction = SQLite::Transaction{db, SQLite::TransactionBehavior::IMMEDIATE};
    for (const auto* table : {"users", "auth_tokens", "friends", "friend_requests", "user_games", "seasons"}) {
        db.exec(fmt::format("DELETE FROM {}", table));
    }
    if (which == Games::All) {
        db.exec("DELETE FROM games");
        db.exec("DELETE FROM deals");
    }
    auto addUser = SQLite::Statement{
        db,
        "INSERT INTO users (player_id, player_name, password, version, subscription, terms_accepted, admin, created, "
        "last_seen, banned, banned_until, ban_reason, hidden_from_ladder) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"};
    // a token or a friend that is there twice is there once
    auto addToken = SQLite::Statement{db, "INSERT OR IGNORE INTO auth_tokens (player_id, token) VALUES (?, ?)"};
    auto addFriend = SQLite::Statement{db, "INSERT OR IGNORE INTO friends (player_id, friend_id) VALUES (?, ?)"};
    auto addFriendRequest
        = SQLite::Statement{db, "INSERT OR IGNORE INTO friend_requests (player_id, to_id) VALUES (?, ?)"};
    auto addUserGame = SQLite::Statement{
        db,
        "INSERT INTO user_games (player_id, game_id, game_type, timestamp, duration, pool, dump, whists, mmr) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)"};
    auto addSeason = SQLite::Statement{db, "INSERT INTO seasons (id, started, first_game_id) VALUES (?, ?, ?)"};
    auto addGame = SQLite::Statement{db, "INSERT INTO games (id) VALUES (?)"};
    auto addDeal = SQLite::Statement{db, "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)"};
    for (const auto& user : data.users()) {
        const auto playerId = std::string_view{user.player_id()};
        run(addUser,
            playerId,
            std::string_view{user.player_name()},
            std::string_view{user.password()},
            user.version(),
            std::int32_t{user.subscription() ? 1 : 0},
            std::int32_t{user.terms_accepted() ? 1 : 0},
            std::int32_t{user.admin() ? 1 : 0},
            user.created(),
            user.last_seen(),
            std::int32_t{user.banned() ? 1 : 0},
            user.banned_until(),
            std::string_view{user.ban_reason()},
            std::int32_t{user.hidden_from_ladder() ? 1 : 0});
        for (const auto& token : user.auth_tokens()) { run(addToken, playerId, std::string_view{token}); }
        for (const auto& friendId : user.friends()) { run(addFriend, playerId, std::string_view{friendId}); }
        for (const auto& toId : user.friend_requests()) { run(addFriendRequest, playerId, std::string_view{toId}); }
        for (const auto& game : user.games()) {
            run(addUserGame,
                playerId,
                game.id(),
                static_cast<std::int32_t>(game.game_type()),
                game.timestamp(),
                game.duration(),
                game.pool(),
                game.dump(),
                game.whists(),
                game.mmr());
        }
    }
    for (const auto& season : data.seasons()) { run(addSeason, season.id(), season.started(), season.first_game_id()); }
    db.exec("DELETE FROM avatars WHERE player_id NOT IN (SELECT player_id FROM users)");
    db.exec("DELETE FROM logins WHERE player_id NOT IN (SELECT player_id FROM users)");
    db.exec(
        "DELETE FROM events WHERE actor_id = player_id AND player_id <> '' "
        "AND player_id NOT IN (SELECT player_id FROM users)");
    if (which == Games::None) {
        transaction.commit();
        return;
    }
    for (const auto& game : data.games()) {
        run(addGame, game.id());
        for (const auto& deal : game.deals()) {
            const auto bytes = storedDealBytes(deal);
            run(addDeal, game.id(), deal.id(), detail::Blob{bytes});
        }
    }
    transaction.commit();
}

// What a player made in a season
struct SeasonTotal {
    PlayerId playerId;
    std::int32_t mmr{};
    std::int32_t games{};
};

// What the server has of the database in its memory, which doesn't grow with the history: the data without the games
// and, of the games of the users, with the ones of the current season only; the latest game ID; of every finished
// season, in their order, what its players made in it, which is all its awards are given by.
struct StoredData {
    GameData data;
    std::int32_t lastGameId{};
    std::int64_t lastLoginId{}; // of the sessions and the events, which the server gives the next IDs after
    std::int64_t lastEventId{};
    std::vector<std::pair<std::int32_t /*season ID*/, std::vector<SeasonTotal>>> finishedSeasons;
    std::optional<std::string> liveState;
};

// In the transaction of the caller
[[nodiscard]] inline auto readStoredData(SQLite::Database& db) -> StoredData
{
    auto finished = detail::FinishedSeasons{};
    const auto version = db.execAndGet("PRAGMA user_version").getInt();
    auto result = StoredData{
        .data = detail::readGameData(db, Games::None, &finished),
        .lastGameId = lastStoredGameId(db),
        .lastLoginId = db.execAndGet("SELECT coalesce(max(id), 0) FROM logins").getInt64(),
        .lastEventId = db.execAndGet("SELECT coalesce(max(id), 0) FROM events").getInt64(),
        .finishedSeasons = {},
        .liveState = std::nullopt};
    if (version >= LiveStateDatabaseVersion) {
        auto query = SQLite::Statement{db, "SELECT data FROM live_state WHERE id = 1"};
        if (query.executeStep()) { result.liveState = query.getColumn(0).getString(); }
    }
    for (auto index = 0uz; index < std::size(finished); ++index) {
        auto& totals = result.finishedSeasons
                           .emplace_back(result.data.seasons(static_cast<int>(index)).id(), std::vector<SeasonTotal>{})
                           .second;
        totals.reserve(std::size(finished[index]));
        for (const auto& [user, total] : finished[index]) {
            totals.push_back({.playerId = std::string{user->player_id()}, .mmr = total.first, .games = total.second});
        }
    }
    return result;
}

// The database as the server writes it: one connection that stays open between the writes, used by one thread at a
// time (the writer; the shared state at startup and at shutdown).
class StoreDatabase {
public:
    // How long a write waits for the lock when another process holds it
    auto setBusyTimeout(const std::chrono::milliseconds timeout) -> void
    {
        const auto lock = std::scoped_lock{m_mutex};
        m_busyTimeout = timeout;
    }

    // Throws when the database can't be opened or read
    [[nodiscard]] auto load(const fs::path& path) -> StoredData
    {
        const auto lock = std::scoped_lock{m_mutex};
        try {
            auto& db = open(path).db;
            auto transaction = SQLite::Transaction{db}; // one view of the data
            auto result = readStoredData(db);
            transaction.commit();
            return result;
        } catch (...) {
            m_connection.reset();
            throw;
        }
    }

    // Writes the changes in one transaction, all of them or none, and waits for them to reach the disk
    [[nodiscard]] auto write(const fs::path& path, const std::span<const StoreChange> changes) -> bool
    {
        if (std::empty(changes)) { return true; }
        const auto lock = std::scoped_lock{m_mutex};
        try {
            auto& connection = open(path);
            auto transaction = SQLite::Transaction{connection.db, SQLite::TransactionBehavior::IMMEDIATE};
            for (const auto& change : changes) {
                std::visit([&](const auto& value) { connection.apply(value); }, change);
            }
            transaction.commit();
            return true;
        } catch (const std::exception& error) {
            PREF_E("error: {}, {}", error.what(), PREF_V(path));
        }
        m_connection.reset(); // the next write starts with a connection of its own
        return false;
    }

    // The pictures the players have in the database, with their versions: none of a player who has none there, nor
    // when the database can't be read. On the writer thread, as the writes: a picture is read when a player asks for
    // it, the server doesn't keep them.
    [[nodiscard]] auto readAvatars(const fs::path& path, const std::span<const PlayerId> playerIds)
        -> std::vector<Avatar>
    {
        auto result = std::vector<Avatar>{};
        if (std::empty(playerIds)) { return result; }
        const auto lock = std::scoped_lock{m_mutex};
        try {
            auto& query = open(path).readAvatar;
            for (const auto& playerId : playerIds) {
                query.tryReset();
                query.bind(1, playerId);
                if (not query.executeStep()) { continue; }
                auto& avatar = result.emplace_back();
                avatar.set_player_id(playerId);
                avatar.set_version(query.getColumn(0).getInt());
                avatar.set_image(query.getColumn(1).getString());
            }
            query.tryReset(); // a statement left at a row would hold its view of the database
            return result;
        } catch (const std::exception& error) {
            PREF_E("error: {}, {}", error.what(), PREF_V(path));
        }
        m_connection.reset(); // the next one starts with a connection of its own
        return {};
    }

    // The games of the player across all seasons or of practice, in the order they were started (`game_id`).
    [[nodiscard]] auto readUserGames(const fs::path& path, const PlayerId& playerId, const UserGamesScope scope)
        -> UserGames
    {
        auto result = UserGames{};
        result.set_scope(scope);
        const auto lock = std::scoped_lock{m_mutex};
        if (std::empty(path) or not fs::exists(path)) { return result; }
        try {
            auto& conn = open(path);
            auto& query
                = scope == UserGamesScope::USER_GAMES_PRACTICE ? conn.readPracticeUserGames : conn.readSeasonUserGames;
            query.tryReset();
            query.bind(1, playerId);
            query.bind(2, static_cast<std::int32_t>(GameType::PRACTICE_GAME));
            while (query.executeStep()) {
                auto& game = *result.add_games();
                game.set_id(query.getColumn(0).getInt());
                game.set_game_type(static_cast<GameType>(query.getColumn(1).getInt()));
                game.set_timestamp(query.getColumn(2).getInt64());
                game.set_duration(query.getColumn(3).getInt());
                game.set_pool(query.getColumn(4).getInt());
                game.set_dump(query.getColumn(5).getInt());
                game.set_whists(query.getColumn(6).getInt());
                game.set_mmr(query.getColumn(7).getInt());
            }
            query.tryReset(); // a statement left at a row would hold its view of the database
            return result;
        } catch (const std::exception& error) {
            PREF_E("error: {}, {}", error.what(), PREF_V(path));
        }
        m_connection.reset();
        result.clear_games();
        return result;
    }

    // Moves what the write-ahead log has into the database file and empties the log
    auto checkpoint(const fs::path& path) -> bool
    {
        const auto lock = std::scoped_lock{m_mutex};
        try {
            auto query = SQLite::Statement{open(path).db, "PRAGMA wal_checkpoint(TRUNCATE)"};
            // busy: a reader holds the log, it is emptied by whoever closes the database last
            return query.executeStep() and query.getColumn(0).getInt() == 0;
        } catch (const std::exception& error) {
            PREF_W("error: {}, {}", error.what(), PREF_V(path));
        }
        return false;
    }

private:
    struct Connection {
        explicit Connection(SQLite::Database database)
            : db{std::move(database)}
        {
        }

        auto apply(const UserGameChange& change) -> void
        {
            const auto& game = change.game;
            detail::run(
                upsertUserGame,
                std::string_view{change.playerId},
                game.id(),
                static_cast<std::int32_t>(game.game_type()),
                game.timestamp(),
                game.duration(),
                game.pool(),
                game.dump(),
                game.whists(),
                game.mmr());
        }

        auto apply(const DealChange& change) -> void
        {
            detail::run(addGame, change.gameId);
            auto deal = Deal{};
            auto bytes = std::string{};
            if (deal.ParseFromArray(change.deal.data(), static_cast<int>(change.deal.size()))) {
                bytes = storedDealBytes(deal);
            } else {
                PREF_W(
                    "database: game {} deal {} failed to parse while writing DealChange, keeping raw bytes as legacy",
                    change.gameId,
                    change.dealId);
                bytes = legacyStoredDealBytes(change.deal);
            }
            detail::run(upsertDeal, change.gameId, change.dealId, detail::Blob{bytes});
        }

        auto apply(const AuthTokenAdded& change) -> void
        { detail::run(addToken, std::string_view{change.playerId}, std::string_view{change.authToken}); }

        auto apply(const AuthTokenRevoked& change) -> void
        { detail::run(revokeToken, std::string_view{change.playerId}, std::string_view{change.authToken}); }

        auto apply(const UserAdded& change) -> void
        {
            detail::run(
                addUser,
                std::string_view{change.playerId},
                std::string_view{change.playerName},
                std::string_view{change.passwordHash},
                std::int32_t{change.termsAccepted ? 1 : 0},
                change.created);
        }

        auto apply(const TermsChanged& change) -> void
        { detail::run(setTerms, std::int32_t{change.accepted ? 1 : 0}, std::string_view{change.playerId}); }

        auto apply(const AdminChanged& change) -> void
        { detail::run(setAdmin, std::int32_t{change.admin ? 1 : 0}, std::string_view{change.playerId}); }

        auto apply(const SubscriptionChanged& change) -> void
        { detail::run(setSubscription, std::int32_t{change.subscription ? 1 : 0}, std::string_view{change.playerId}); }

        auto apply(const LadderVisibilityChanged& change) -> void
        { detail::run(setHiddenFromLadder, std::int32_t{change.hidden ? 1 : 0}, std::string_view{change.playerId}); }

        auto apply(const BanChanged& change) -> void
        {
            detail::run(
                setBan,
                std::int32_t{change.banned ? 1 : 0},
                change.until,
                std::string_view{change.reason},
                std::string_view{change.playerId});
        }

        auto apply(const LastSeenChanged& change) -> void
        { detail::run(setLastSeen, change.time, std::string_view{change.playerId}); }

        auto apply(const AuthTokensRevoked& change) -> void
        { detail::run(removeUserTokens, std::string_view{change.playerId}); }

        auto apply(const PasswordSet& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            detail::run(changePassword, std::string_view{change.passwordHash}, playerId);
            detail::run(removeUserTokens, playerId);
        }

        auto apply(const UserGameRemoved& change) -> void
        { detail::run(removeUserGame, std::string_view{change.playerId}, change.gameId); }

        auto apply(const SeasonAdded& change) -> void
        { detail::run(upsertSeason, change.id, change.started, change.firstGameId); }

        auto apply(const LoginStarted& change) -> void
        {
            detail::run(
                addLogin,
                change.id,
                std::string_view{change.playerId},
                change.started,
                std::string_view{change.kind},
                std::string_view{change.client},
                std::string_view{change.clientVersion});
        }

        auto apply(const LoginEnded& change) -> void
        { detail::run(endLogin, change.duration, change.id); }

        auto apply(const EventAdded& change) -> void
        {
            detail::run(
                addEvent,
                change.id,
                change.time,
                std::string_view{change.kind},
                std::string_view{change.playerId},
                std::string_view{change.actorId},
                std::string_view{change.oldValue},
                std::string_view{change.newValue},
                change.number);
        }

        auto apply(const UserRemoved& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            detail::run(removeUser, playerId);
            detail::run(removeUserTokens, playerId);
            detail::run(removeUserFriends, playerId, playerId);
            detail::run(removeUserFriendRequests, playerId, playerId);
            detail::run(removeUserGames, playerId);
            detail::run(removeAvatar, playerId);
            detail::run(removeUserLogins, playerId);
            detail::run(removeOwnEvents, playerId);
        }

        auto apply(const UserRenamed& change) -> void
        { detail::run(renameUser, std::string_view{change.playerName}, std::string_view{change.playerId}); }

        auto apply(const PasswordChanged& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            detail::run(changePassword, std::string_view{change.passwordHash}, playerId);
            detail::run(removeUserTokens, playerId);
            detail::run(addToken, playerId, std::string_view{change.authToken});
        }

        auto apply(const AvatarChanged& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            if (change.version == 0) {
                detail::run(removeAvatar, playerId);
                return;
            }
            detail::run(upsertAvatar, playerId, change.version, detail::Blob{change.image});
        }

        auto apply(const FriendRequestAdded& change) -> void
        { detail::run(addFriendRequest, std::string_view{change.playerId}, std::string_view{change.toId}); }

        auto apply(const FriendRequestRemoved& change) -> void
        { detail::run(removeFriendRequest, std::string_view{change.playerId}, std::string_view{change.toId}); }

        auto apply(const FriendshipAdded& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            const auto friendId = std::string_view{change.friendId};
            detail::run(addFriend, playerId, friendId);
            detail::run(addFriend, friendId, playerId);
            detail::run(removeFriendRequest, playerId, friendId);
            detail::run(removeFriendRequest, friendId, playerId);
        }

        auto apply(const FriendshipRemoved& change) -> void
        {
            const auto playerId = std::string_view{change.playerId};
            const auto friendId = std::string_view{change.friendId};
            detail::run(removeFriend, playerId, friendId);
            detail::run(removeFriend, friendId, playerId);
        }

        auto apply(const LiveStateSaved& change) -> void
        { detail::run(upsertLiveState, detail::Blob{change.data}); }

        auto apply(const LiveStateCleared& /*change*/) -> void
        {
            clearLiveState.tryReset();
            clearLiveState.exec();
        }

        SQLite::Database db;
        SQLite::Statement upsertUserGame{
            db,
            "INSERT INTO user_games (player_id, game_id, game_type, timestamp, duration, pool, dump, whists, mmr) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT (player_id, game_id) DO UPDATE SET game_type = excluded.game_type, "
            "timestamp = excluded.timestamp, duration = excluded.duration, pool = excluded.pool, "
            "dump = excluded.dump, whists = excluded.whists, mmr = excluded.mmr"};
        SQLite::Statement addGame{db, "INSERT OR IGNORE INTO games (id) VALUES (?)"};
        SQLite::Statement upsertDeal{
            db,
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?) "
            "ON CONFLICT (game_id, deal_id) DO UPDATE SET data = excluded.data"};
        SQLite::Statement addToken{db, "INSERT OR IGNORE INTO auth_tokens (player_id, token) VALUES (?, ?)"};
        SQLite::Statement revokeToken{db, "DELETE FROM auth_tokens WHERE player_id = ? AND token = ?"};
        SQLite::Statement addUser{
            db,
            "INSERT INTO users (player_id, player_name, password, version, terms_accepted, created) "
            "VALUES (?, ?, ?, 0, ?, ?) ON CONFLICT (player_id) DO NOTHING"};
        SQLite::Statement setTerms{db, "UPDATE users SET terms_accepted = ? WHERE player_id = ?"};
        SQLite::Statement setAdmin{db, "UPDATE users SET admin = ? WHERE player_id = ?"};
        SQLite::Statement setSubscription{db, "UPDATE users SET subscription = ? WHERE player_id = ?"};
        SQLite::Statement setHiddenFromLadder{db, "UPDATE users SET hidden_from_ladder = ? WHERE player_id = ?"};
        SQLite::Statement setBan{
            db, "UPDATE users SET banned = ?, banned_until = ?, ban_reason = ? WHERE player_id = ?"};
        SQLite::Statement setLastSeen{db, "UPDATE users SET last_seen = ? WHERE player_id = ?"};
        SQLite::Statement removeUserGame{db, "DELETE FROM user_games WHERE player_id = ? AND game_id = ?"};
        SQLite::Statement upsertSeason{
            db,
            "INSERT INTO seasons (id, started, first_game_id) VALUES (?, ?, ?) "
            "ON CONFLICT (id) DO UPDATE SET started = excluded.started, first_game_id = excluded.first_game_id"};
        SQLite::Statement addLogin{
            db,
            "INSERT INTO logins (id, player_id, started, kind, client, client_version) VALUES (?, ?, ?, ?, ?, ?) "
            "ON CONFLICT (id) DO NOTHING"};
        SQLite::Statement endLogin{db, "UPDATE logins SET duration = ? WHERE id = ?"};
        SQLite::Statement addEvent{
            db,
            "INSERT INTO events (id, time, kind, player_id, actor_id, old_value, new_value, number) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?) ON CONFLICT (id) DO NOTHING"};
        SQLite::Statement removeUserLogins{db, "DELETE FROM logins WHERE player_id = ?"};
        // what the player did to their account goes with it, what the administrators did stays
        SQLite::Statement removeOwnEvents{db, "DELETE FROM events WHERE player_id = ?1 AND actor_id = ?1"};
        SQLite::Statement removeUser{db, "DELETE FROM users WHERE player_id = ?"};
        SQLite::Statement removeUserTokens{db, "DELETE FROM auth_tokens WHERE player_id = ?"};
        SQLite::Statement removeUserFriends{db, "DELETE FROM friends WHERE player_id = ? OR friend_id = ?"};
        SQLite::Statement removeUserFriendRequests{db, "DELETE FROM friend_requests WHERE player_id = ? OR to_id = ?"};
        SQLite::Statement removeUserGames{db, "DELETE FROM user_games WHERE player_id = ?"};
        SQLite::Statement addFriendRequest{
            db, "INSERT OR IGNORE INTO friend_requests (player_id, to_id) VALUES (?, ?)"};
        SQLite::Statement removeFriendRequest{db, "DELETE FROM friend_requests WHERE player_id = ? AND to_id = ?"};
        SQLite::Statement addFriend{db, "INSERT OR IGNORE INTO friends (player_id, friend_id) VALUES (?, ?)"};
        SQLite::Statement removeFriend{db, "DELETE FROM friends WHERE player_id = ? AND friend_id = ?"};
        SQLite::Statement renameUser{db, "UPDATE users SET player_name = ? WHERE player_id = ?"};
        SQLite::Statement changePassword{db, "UPDATE users SET password = ? WHERE player_id = ?"};
        SQLite::Statement upsertAvatar{
            db,
            "INSERT INTO avatars (player_id, version, image) VALUES (?, ?, ?) "
            "ON CONFLICT (player_id) DO UPDATE SET version = excluded.version, image = excluded.image"};
        SQLite::Statement removeAvatar{db, "DELETE FROM avatars WHERE player_id = ?"};
        SQLite::Statement readAvatar{db, "SELECT version, image FROM avatars WHERE player_id = ?"};
        SQLite::Statement readSeasonUserGames{
            db,
            "SELECT game_id, game_type, timestamp, duration, pool, dump, whists, mmr "
            "FROM user_games WHERE player_id = ? AND game_type != ? ORDER BY game_id"};
        SQLite::Statement readPracticeUserGames{
            db,
            "SELECT game_id, game_type, timestamp, duration, pool, dump, whists, mmr "
            "FROM user_games WHERE player_id = ? AND game_type = ? ORDER BY game_id"};
        SQLite::Statement upsertLiveState{
            db,
            "INSERT INTO live_state (id, data) VALUES (1, ?) "
            "ON CONFLICT (id) DO UPDATE SET data = excluded.data"};
        SQLite::Statement clearLiveState{db, "DELETE FROM live_state"};
    };

    [[nodiscard]] auto open(const fs::path& path) -> Connection&
    {
        if (not m_connection or m_path != path) {
            m_connection.reset();
            m_connection.emplace(openDatabase(path, m_busyTimeout));
            m_path = path;
        }
        m_connection->db.setBusyTimeout(gsl::narrow<int>(m_busyTimeout.count()));
        return *m_connection;
    }

    std::mutex m_mutex;
    std::chrono::milliseconds m_busyTimeout = DatabaseBusyTimeout;
    fs::path m_path;
    std::optional<Connection> m_connection;
};

} // namespace pref
