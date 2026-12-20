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
#include "table_id.hpp"
#include "transport.hpp"

#include <boost/asio.hpp>
#include <exec/async_scope.hpp>
#include <stdexec/execution.hpp>

#include <atomic>
#include <cassert>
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
#include <utility>
#include <variant>
#include <vector>

namespace pref {

struct Table;
[[nodiscard]] auto validateLiveTable(const LiveTable& live, GameStore* store, std::int64_t nowSec)
    -> std::expected<void, std::string>;

// Whoever works with a table across suspension points holds it, a closed table included
using TablePtr = std::shared_ptr<Table>;

using SessionId = std::uint64_t;

// A friend who watches the practice game of a player: asked of the shared state (`SharedState::spectate`), shown the
// game by the watched table (`Table::spectators`). Both may end it, by `isOver`: nothing of the game is sent from then
// on.
struct Watch {
    PlayerId viewerId;
    PlayerName viewerName;
    SessionId sessionId{}; // of the viewer
    PlayerId friendId; // whose game, and whose view of it
    TableId tableId{}; // the watched one
    ChannelPtr ch; // of the viewer
    std::atomic<bool> isOver{};
    // of the watched table's strand
    bool isLagging{}; // a message didn't fit in the channel
};
using WatchPtr = std::shared_ptr<Watch>;

// The watch and the table it is of
using Watching = std::pair<WatchPtr, TablePtr>;

// A seat of a player, the one they had or a new one: the table tells which when the player gets to it
struct Seat {
    TablePtr table;
    SessionId sessionId{}; // of the connection that asked: the latest one of a player holds the seat
    bool subscription{}; // of the player
    AvatarVersion avatarVersion{}; // of the picture of the player
};

enum class Unseated {
    SeatNotHeld, // the seat isn't of that session: the player has left already or has come back since
    Left,
    Closed, // the last player left: the table is closed
};

// Where a player who changes the table goes
struct ToParty {
    PlayerId inviterId; // into the party of the player who invited them
};
// To the solo players who look for a match
struct ToMatch {
    // The server has told the player, who waits in a match, that a seat is free in another one, and their client
    // asks again: the player goes to a fuller match if there is one, and nothing changes otherwise
    bool isRetry{};
};
struct ToSolo { }; // out of the party, or out of the match
struct ToPractice { }; // an unranked game on the same solo table
using MoveTarget = std::variant<ToParty, ToMatch, ToSolo, ToPractice>;

// A player has changed the table, or what their table is
struct Moved {
    TablePtr table; // the table they go to; none when they stay where they are, and only its kind has changed
    PartyKind kind = PartyKind::PARTY; // what the table they are at from now on is
    bool isClosed{}; // the table they left is closed: they were the last one there
    std::size_t botCount{}; // the bots at the table they go to, without the one whose place they have taken
    // the player as the store has them now: an administrator may have changed them since the connection logged in
    PlayerName playerName;
    bool subscription{};
    AvatarVersion avatarVersion{};
};

struct FriendData {
    PlayerId id;
    PlayerName name;
    bool isOnline{}; // has a seat: also while their connection is gone and the seat waits for them
    bool isDisconnected{}; // online, and the connection is gone
    std::int32_t partySize{}; // the players of their party, them included; zero when offline or looking for a match
    TableId partyId{};
    AvatarVersion avatarVersion{};
    std::optional<std::int64_t> lastSeenAgo;
    std::uint32_t partyBotCount{};
    bool isInPractice{}; // plays against bots: invited to a party, which ends that game
    bool canSpectate{}; // online in a running practice game, whose players all see who watches
};

// A friend request that waits for an answer: who has asked the player, or whom the player has asked
struct FriendRequestData {
    PlayerId id;
    PlayerName name;
    AvatarVersion avatarVersion{};

    [[nodiscard]] auto operator==(const FriendRequestData&) const -> bool = default;
};

// What the list of the friends of a player shows
struct FriendsData {
    std::vector<FriendData> friends;
    std::vector<FriendRequestData> incoming; // who asks the player to be friends
    std::vector<FriendRequestData> outgoing; // whom the player has asked
};

// What a login is checked against
struct Login {
    PlayerId playerId;
    std::string passwordHash;
    bool termsAccepted{};
    bool admin{};
    bool banned{}; // now: a ban that has ended is none
    std::int64_t bannedUntil{}; // 0: for good
    std::string banReason;
};

// The user a token belongs to
struct Authenticated {
    PlayerName playerName;
    bool termsAccepted{};
    bool banned{}; // as in `Login`
    std::int64_t bannedUntil{};
    std::string banReason;
};

// The MMR of the current season and the awards of the finished ones
// What a player who abandons a game or loses it on time loses on top of its deals, and what each of the others gets of
// it
struct MmrPenalty {
    std::int32_t penalty{}; // positive: what is taken off
    std::int32_t bonus{}; // the penalty shared out among the others
};

struct LadderData {
    std::map<PlayerId, std::int32_t> mmr;
    std::map<PlayerId, SeasonAwards> awards;
    std::int32_t season{};
};

// What the server has done since its start, for the administrators: counted wherever it happens, on any thread
struct ServerCountersData {
    std::atomic<std::int64_t> loginsPassword;
    std::atomic<std::int64_t> loginsToken;
    std::atomic<std::int64_t> signUps;
    std::atomic<std::int64_t> refusedLogins;
    std::atomic<std::int64_t> gamesStarted;
    std::atomic<std::int64_t> deals;
    std::atomic<std::int64_t> kicks;
    std::atomic<std::int64_t> adminActions;
};

// The maintenance of the server, which an administrator turns on and off: while it is on, a player who has no seat (an
// administrator but) isn't let in, nobody looks for a match, and no game starts; the games that are on go on
struct MaintenanceData {
    bool on{};
    std::int64_t since{}; // the clock of the data
    LocalizedText message; // of the administrator, for the players who aren't let in: blank when there is none
};

// What the shared state is, for the administrators, with the tables to ask what they are
struct SharedSnapshot {
    ServerStats stats; // what the shared state knows of it
    std::vector<TablePtr> tables;
};

struct FrozenTable {
    TablePtr table;
    std::uint32_t botCount{};
};

struct FreezeSnapshot {
    std::vector<FrozenTable> tables;
    TableId lastTableId{};
    std::int32_t lastGameId{};
};

struct RestoredSeat {
    PlayerId playerId;
    SessionId sessionId{};
    PlayerName playerName;
    bool subscription{};
    AvatarVersion avatarVersion{};
};

struct RestoredTable {
    TablePtr table;
    std::vector<RestoredSeat> humans;
};

// Everything the tables share: the persisted data, the lobby lookup, the invitations to the parties, the live tables
// and the writes in flight. A table owns the rest (see `Table`), so this is all that tables running on different
// threads would have in common.
//
// It runs on a strand of its own (`ex`), as every table does on its one. The tables and the connections reach it only
// through its coroutines, which hop to its strand and, when they are done, back to where they were called: the
// callers don't see it. They take and return values: nothing they give out points into the shared data, and they
// never change a table, which is up to whoever called. A coroutine is one step of a table (a game started, a deal
// recorded): one hop then. Whoever called waits meanwhile, and the other steps of its table go on: what was true at
// the table before the call is checked again after it.
//
// The fields are for the startup and the tests, which read them while the server idles.
struct SharedState {
    // The shared state gets a strand of `executor`; `writerExecutor` writes the database
    SharedState(const net::any_io_executor& executor, GameStore gameStore, net::any_io_executor writerExecutor)
        : ex{makeStrand(executor)}
        , sch{ex}
        , writerEx{std::move(writerExecutor)}
        , store{std::move(gameStore)}
        , lobbies{std::make_unique<InMemoryLobbyDirectory>()}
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
        co_await exec::reschedule_coroutine_on(sch);
        co_return userByPlayerName(store, playerName).transform([](const User& user) {
            return Login{
                .playerId = PlayerId{user.player_id()},
                .passwordHash = std::string{user.password()},
                .termsAccepted = user.terms_accepted(),
                .admin = user.admin(),
                .banned = isBanned(user, nowInSec()),
                .bannedUntil = user.banned_until(),
                .banReason = std::string{user.ban_reason()}};
        });
    }

    [[nodiscard]] auto isNameTaken(const PlayerNameView playerName) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return store.isNameTaken(playerName);
    }

    // A player has signed up, see `GameStore::addUser`: nothing when the name was taken meanwhile
    [[nodiscard]] auto addUser(const PlayerNameView playerName, std::string passwordHash)
        -> task<std::optional<PlayerId>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        // nobody is seated anymore: see `handleSignUpRequest`
        if (isFreezing) { co_return std::nullopt; }
        auto playerId = store.addUser(playerName, std::move(passwordHash));
        if (playerId) {
            recordOwnEvent(event_kind::SignUp, *playerId, {}, PlayerName{playerName});
            store.save();
        }
        co_return playerId;
    }

    // A session of a player has started: a connection has logged in. Returns its ID, see `GameStore::startLogin`.
    [[nodiscard]] auto startLogin(
        const PlayerIdView playerId, std::string kind, std::string client, std::string clientVersion)
        -> task<std::int64_t>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto id = store.startLogin(playerId, std::move(kind), std::move(client), std::move(clientVersion));
        store.save();
        co_return id;
    }

    // The session has ended, after that many seconds: the player was last seen now
    auto endLogin(const std::int64_t id, const PlayerIdView playerId, const std::int64_t duration) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        store.endLogin(id, playerId, duration);
        store.save();
        // A logout can release the seat before the session end is recorded.
        if (not lobbies->findByPlayer(playerId)) {
            if (const auto user = userByPlayerId(std::as_const(store), playerId)) {
                notifyPlayers(user->get().friends());
            }
        }
    }

    // Something has happened to an account or to the server, see `GameStore::recordEvent`. Returns its ID.
    auto recordEvent(EventAdded event) -> task<std::int64_t>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto id = store.recordEvent(std::move(event));
        store.save();
        co_return id;
    }

    // The hash of the password of the player, to check it again (see `removeUser`)
    [[nodiscard]] auto passwordHash(const PlayerIdView playerId) -> task<std::optional<std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return userByPlayerId(std::as_const(store), playerId).transform([](const User& user) {
            return std::string{user.password()};
        });
    }

    // The player has deleted their account, see `GameStore::removeUser`. They have left their table: a player who
    // holds a seat still (they have come back on another connection meanwhile) isn't removed. Their friends, and the
    // players with a friend request from them or to them, who look at the list of friends get it again, without them.
    [[nodiscard]] auto removeUser(const PlayerIdView playerId, const PlayerIdView actorId = {}) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (sessions.contains(playerId)) { co_return false; }
        auto related = std::vector<PlayerId>{};
        userByPlayerId(std::as_const(store), playerId) | OnValue([&](const User& user) {
            related.assign(std::begin(user.friends()), std::end(user.friends()));
            related.insert(std::end(related), std::begin(user.friend_requests()), std::end(user.friend_requests()));
        });
        const auto& incoming = store.incomingFriendRequests(playerId);
        related.insert(std::end(related), std::begin(incoming), std::end(incoming));
        dropInvitesOf(playerId);
        dropJoinRequestsOf(playerId);
        friendSubscribers.erase(playerId);
        if (not store.removeUser(playerId)) { co_return false; }
        // of nobody, or of the administrator: what the player did to their account went with it, this stays (without
        // the name)
        store.recordEvent(makeEvent(event_kind::AccountDeleted, playerId, actorId));
        store.save();
        notifyPlayers(related);
        co_return true;
    }

    // The player has a new name, see `GameStore::renameUser`: nothing changes when another user has it, in any case
    // (it may have been taken since the client was told otherwise). The friends who look at the list of friends get it
    // again, with the name.
    [[nodiscard]] auto renameUser(
        const PlayerIdView playerId, const PlayerNameView playerName, const PlayerIdView actorId = {})
        -> task<ChangeNameError>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto user = store.findUser(playerId);
        if (not user) { co_return ChangeNameError::CHANGE_NAME_FAILED; }
        auto oldName = PlayerName{store.data.users(*user).player_name()};
        if (not store.renameUser(playerId, playerName)) { co_return ChangeNameError::CHANGE_NAME_NAME_TAKEN; }
        if (oldName != playerName) {
            store.recordEvent(makeEvent(
                event_kind::Rename,
                playerId,
                std::empty(actorId) ? playerId : actorId,
                std::move(oldName),
                PlayerName{playerName}));
        }
        store.save();
        notifyFriendsOf(playerId);
        co_return ChangeNameError::CHANGE_NAME_OK;
    }

    // The player has a new password, see `GameStore::changePassword`: every other token of theirs is revoked. Returns
    // whether it is changed: not when it has been changed meanwhile, `checkedHash` isn't the hash of the user anymore.
    [[nodiscard]] auto changePassword(
        const PlayerIdView playerId,
        const std::string checkedHash,
        std::string passwordHash,
        std::string serverAuthToken) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto isChanged
            = store.changePassword(playerId, checkedHash, std::move(passwordHash), std::move(serverAuthToken));
        if (isChanged) {
            recordOwnEvent(event_kind::PasswordChanged, playerId);
            store.save();
        }
        co_return isChanged;
    }

    // The player has a new picture, or none when it is empty, see `GameStore::setAvatar`: returns its version, nothing
    // when there is no such user. The friends who look at the list of friends get it again, with the version.
    [[nodiscard]] auto setAvatar(const PlayerIdView playerId, std::string image) -> task<std::optional<AvatarVersion>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto previous = userByPlayerId(std::as_const(store), playerId)
                                  .transform([](const User& user) { return user.avatar_version(); })
                                  .value_or(AvatarVersion{});
        const auto version = store.setAvatar(playerId, std::move(image));
        if (version) {
            if (*version != previous) { recordOwnEvent(event_kind::AvatarChanged, playerId, {}, {}, *version); }
            store.save();
            notifyFriendsOf(playerId);
        }
        co_return version;
    }

    // Whether the player is left out of the ladder of the others: nothing when there is no such user
    [[nodiscard]] auto isHiddenFromLadder(const PlayerIdView playerId) -> task<std::optional<bool>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return userByPlayerId(std::as_const(store), playerId).transform(&User::hidden_from_ladder);
    }

    // The player leaves the ladder of the others, or comes back to it: returns whether they are hidden now, nothing
    // when there is no such user
    [[nodiscard]] auto setHiddenFromLadder(const PlayerIdView playerId, const bool hidden) -> task<std::optional<bool>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto before = userByPlayerId(std::as_const(store), playerId).transform(&User::hidden_from_ladder);
        if (not before) { co_return std::nullopt; }
        if (*before != hidden) {
            std::ignore = store.setHiddenFromLadder(playerId, hidden);
            recordOwnEvent(event_kind::LadderVisibility, playerId, {}, {}, hidden ? 1 : 0);
            store.save();
        }
        co_return hidden;
    }

    // The pictures of the players, in their order, as they are now, with their versions: version 0 and no image of a
    // player who has none (or isn't a user). The server doesn't keep the pictures: what isn't written yet is taken from
    // the changes in the memory (`GameStore::pendingAvatar`), the rest is read from the database on the writer thread,
    // which sees every write done. A picture changed meanwhile comes with the version it has then.
    [[nodiscard]] auto avatars(const std::vector<PlayerId> playerIds) -> task<std::vector<Avatar>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto result = std::vector<Avatar>(std::size(playerIds));
        auto toRead = std::vector<PlayerId>{};
        for (auto i = 0uz; i < std::size(playerIds); ++i) {
            const auto& playerId = playerIds[i];
            result[i].set_player_id(playerId);
            const auto version = userByPlayerId(std::as_const(store), playerId)
                                     .transform([](const User& user) { return user.avatar_version(); })
                                     .value_or(AvatarVersion{});
            if (auto pending = store.pendingAvatar(playerId)) {
                result[i] = std::move(*pending);
            } else if (version != 0) {
                toRead.push_back(playerId);
            }
        }
        if (std::empty(toRead)) { co_return result; }
        auto read = co_await runOn(writerEx, ex, [path = store.path, db = store.db, ids = std::move(toRead)] {
            return db->readAvatars(path, ids);
        });
        // a player whose picture isn't read has none: removed meanwhile, or the database couldn't be read
        for (auto& avatar : read) {
            const auto it = rng::find(result, avatar.player_id(), &Avatar::player_id);
            if (it != rng::end(result)) { *it = std::move(avatar); }
        }
        co_return result;
    }

    // The player the token belongs to
    [[nodiscard]] auto authenticate(const PlayerIdView playerId, const std::string_view serverAuthToken)
        -> task<std::optional<Authenticated>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not verifyPlayerIdAndAuthToken(store, playerId, serverAuthToken)) { co_return std::nullopt; }
        co_return userByPlayerId(std::as_const(store), playerId).transform([](const User& user) {
            return Authenticated{
                .playerName = PlayerName{user.player_name()},
                .termsAccepted = user.terms_accepted(),
                .banned = isBanned(user, nowInSec()),
                .bannedUntil = user.banned_until(),
                .banReason = std::string{user.ban_reason()}};
        });
    }

    // The administrator the token belongs to, with their name: a user who is one and isn't banned
    [[nodiscard]] auto authenticateAdmin(const PlayerIdView playerId, const std::string_view serverAuthToken)
        -> task<std::optional<PlayerName>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not verifyPlayerIdAndAuthToken(store, playerId, serverAuthToken)) { co_return std::nullopt; }
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user or not user->get().admin() or isBanned(user->get(), nowInSec())) { co_return std::nullopt; }
        co_return PlayerName{user->get().player_name()};
    }

    // What the maintenance is now
    [[nodiscard]] auto maintenanceState() -> task<MaintenanceData>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return maintenance;
    }

    // An administrator turns the maintenance on (with a message for the players who aren't let in) or off
    auto setMaintenance(const bool on, LocalizedText message, const PlayerIdView actorId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (on != maintenance.on) { maintenance.since = nowInSec(); }
        maintenance.on = on;
        maintenance.message = on ? std::move(message) : LocalizedText{};
        store.recordEvent(
            makeEvent(event_kind::Maintenance, {}, actorId, {}, std::string{maintenance.message.en()}, on ? 1 : 0));
        store.save();
    }

    // An administrator announces the text to everyone, until a time (the clock of the data): the announcement, given
    // the ID of its event, which the caller sends to the tables. A blank text takes the one there is away: then the
    // one that was, with an empty text, nothing when there was none.
    [[nodiscard]] auto announce(LocalizedText text, const std::int64_t until, const PlayerIdView actorId)
        -> task<std::optional<Announcement>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isBlank(text)) {
            auto result = std::exchange(announcement, std::nullopt);
            if (result) {
                result->clear_text();
                result->clear_localized_text();
                result->set_seconds_left(0);
                store.recordEvent(makeEvent(event_kind::Announcement, {}, actorId, {}, {}, 0));
                store.save();
            }
            co_return result;
        }
        auto& result = announcement.emplace();
        result.set_id(
            store.recordEvent(makeEvent(event_kind::Announcement, {}, actorId, {}, std::string{text.en()}, until)));
        result.set_text(text.en());
        *result.mutable_localized_text() = std::move(text);
        result.set_until(until);
        result.set_kind(AnnouncementKind::ANNOUNCEMENT_ALL);
        result.set_seconds_left(static_cast<std::int32_t>(std::max<std::int64_t>(0, until - nowInSec())));
        store.save();
        co_return result;
    }

    // The announcement of the administrators that is shown now, for a player who logs in: none when it has ended
    [[nodiscard]] auto activeAnnouncement() -> task<std::optional<Announcement>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto now = nowInSec();
        if (announcement and announcement->until() <= now) { announcement.reset(); }
        if (announcement) { announcement->set_seconds_left(static_cast<std::int32_t>(announcement->until() - now)); }
        co_return announcement;
    }

    // An administrator finishes the season and starts the next one, see `GameStore::startSeason`: no game may be on,
    // which the maintenance keeps so (the caller checks the tables). Nothing when the season has no games.
    [[nodiscard]] auto startSeason(const PlayerIdView actorId) -> task<std::optional<Season>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not maintenance.on) { co_return std::nullopt; }
        auto season = store.startSeason(nowInSec());
        if (season) {
            store.recordEvent(makeEvent(event_kind::SeasonStarted, {}, actorId, {}, {}, season->id()));
            store.save();
        }
        co_return season;
    }

    // The table of the player, none when they hold no seat
    [[nodiscard]] auto tableOfPlayer(const PlayerIdView playerId) -> task<TablePtr>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return sessions.contains(playerId) ? tableByPlayer(playerId) : nullptr;
    }

    // The name of the user, nothing when there is no such user
    [[nodiscard]] auto userName(const PlayerIdView playerId) -> task<std::optional<PlayerName>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return userByPlayerId(std::as_const(store), playerId).transform([](const User& user) {
            return PlayerName{user.player_name()};
        });
    }

    // An administrator sets a flag of the user: an administrator, a subscription, the terms accepted (or to accept
    // again). The last administrator who isn't banned stays one.
    [[nodiscard]] auto setUserFlag(
        const PlayerIdView playerId, const UserFlag flag, const bool value, const PlayerIdView actorId)
        -> task<AdminError>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user) { co_return AdminError::ADMIN_NOT_FOUND; }
        const auto now = nowInSec();
        if (flag == UserFlag::FLAG_ADMIN and not value and user->get().admin()) {
            const auto others = rng::count_if(store.data.users(), [&](const User& other) {
                return other.admin() and not isBanned(other, now) and other.player_id() != playerId;
            });
            if (others == 0) { co_return AdminError::ADMIN_LAST_ADMIN; }
        }
        const auto [before, kind] = [&] {
            if (flag == UserFlag::FLAG_ADMIN) { return std::pair{user->get().admin(), event_kind::Admin}; }
            if (flag == UserFlag::FLAG_SUBSCRIPTION) {
                return std::pair{user->get().subscription(), event_kind::Subscription};
            }
            return std::pair{user->get().terms_accepted(), event_kind::TermsReset};
        }();
        if (before == value) { co_return AdminError::ADMIN_OK; }
        if (flag == UserFlag::FLAG_ADMIN) {
            std::ignore = store.setAdmin(playerId, value);
        } else if (flag == UserFlag::FLAG_SUBSCRIPTION) {
            std::ignore = store.setSubscription(playerId, value);
        } else {
            std::ignore = store.setTermsAccepted(playerId, value);
        }
        store.recordEvent(makeEvent(kind, playerId, actorId, {}, {}, value ? 1 : 0));
        store.save();
        co_return AdminError::ADMIN_OK;
    }

    // An administrator bans the user until a time (0: for good), with the reason, or lifts the ban: nobody is told
    // here, the caller kicks the player. Returns whether there is such a user.
    [[nodiscard]] auto setBan(
        const PlayerIdView playerId,
        const bool banned,
        const std::int64_t until,
        std::string reason,
        const PlayerIdView actorId) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.findUser(playerId)) { co_return false; }
        if (banned) {
            store.recordEvent(makeEvent(event_kind::Ban, playerId, actorId, {}, reason, until));
        } else {
            store.recordEvent(makeEvent(event_kind::Unban, playerId, actorId));
        }
        std::ignore = store.setBan(playerId, banned, until, std::move(reason));
        store.save();
        co_return true;
    }

    // Every token of the user is revoked: they log in with the password everywhere. Returns whether there is such a
    // user.
    [[nodiscard]] auto revokeAuthTokens(const PlayerIdView playerId, const PlayerIdView actorId) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.revokeAuthTokens(playerId)) { co_return false; }
        store.recordEvent(makeEvent(event_kind::TokensRevoked, playerId, actorId));
        store.save();
        co_return true;
    }

    // An administrator gives the user a new password (its hash, checked by the caller): every token of theirs goes
    [[nodiscard]] auto setPassword(const PlayerIdView playerId, std::string passwordHash, const PlayerIdView actorId)
        -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.setPassword(playerId, std::move(passwordHash))) { co_return false; }
        store.recordEvent(makeEvent(event_kind::PasswordReset, playerId, actorId));
        store.save();
        co_return true;
    }

    // An administrator removes the picture of the user: the friends who look at their list get it again, without it.
    // Returns whether there is such a user.
    [[nodiscard]] auto removeAvatar(const PlayerIdView playerId, const PlayerIdView actorId) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user) { co_return false; }
        if (user->get().avatar_version() == 0) { co_return true; }
        std::ignore = store.setAvatar(playerId, {});
        store.recordEvent(makeEvent(event_kind::AvatarRemoved, playerId, actorId));
        store.save();
        notifyFriendsOf(playerId);
        co_return true;
    }

    // An administrator makes a user, who accepts the terms of use at the first login: nothing when the name is taken
    [[nodiscard]] auto createUser(const PlayerNameView playerName, std::string passwordHash, const PlayerIdView actorId)
        -> task<std::optional<PlayerId>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto playerId = store.addUser(playerName, std::move(passwordHash), false);
        if (playerId) {
            store.recordEvent(makeEvent(event_kind::UserCreated, *playerId, actorId, {}, PlayerName{playerName}));
            store.save();
        }
        co_return playerId;
    }

    // An administrator makes the two friends at once, as pref-cli does: the requests between them are answered, and
    // both who look at their list get it again. Returns whether both are there and aren't the same one.
    [[nodiscard]] auto makeFriends(const PlayerIdView playerId, const PlayerIdView friendId, const PlayerIdView actorId)
        -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.makeFriends(playerId, friendId)) { co_return false; }
        store.recordEvent(makeEvent(event_kind::Friendship, playerId, actorId, {}, PlayerId{friendId}, 1));
        store.save();
        notifyPlayers({playerId, friendId});
        co_return true;
    }

    // An administrator voids the game, see `GameStore::voidGame`: returns the players who had it
    [[nodiscard]] auto voidGame(const std::int32_t gameId, const PlayerIdView actorId) -> task<std::vector<PlayerId>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto players = store.voidGame(gameId);
        if (not std::empty(players)) {
            store.recordEvent(makeEvent(event_kind::GameVoided, {}, actorId, {}, {}, gameId));
            store.save();
        }
        co_return players;
    }

    // What the shared state is now, for the administrators: the numbers it has, and the tables, which the caller asks
    // on their strands
    [[nodiscard]] auto adminSnapshot() -> task<SharedSnapshot>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto result = SharedSnapshot{};
        auto& stats = result.stats;
        stats.set_users(store.data.users_size());
        stats.set_seated(static_cast<std::int32_t>(std::size(sessions)));
        stats.set_tables(static_cast<std::int32_t>(std::size(tables)));
        stats.set_max_tables(static_cast<std::int32_t>(maxTables));
        auto parties = 0;
        auto matches = 0;
        for (const auto& [tableId, table] : tables) {
            result.tables.push_back(table);
            const auto lobby = lobbies->find(tableId);
            if (not lobby) { continue; }
            if (lobby->kind == PartyKind::MATCH) {
                ++matches;
            } else if (std::size(lobby->players) > 1) {
                ++parties;
            }
        }
        stats.set_parties(parties);
        stats.set_matches(matches);
        auto openSeats = 0uz;
        for (const auto tableId : lobbies->openMatches()) {
            if (const auto lobby = lobbies->find(tableId)) { openSeats += MinPlayers - std::size(lobby->players); }
        }
        stats.set_open_match_seats(static_cast<std::int32_t>(openSeats));
        auto invited = 0uz;
        for (const auto& [_, toTables] : invites) { invited += std::size(toTables); }
        stats.set_invites(static_cast<std::int32_t>(invited));
        stats.set_friend_subscribers(static_cast<std::int32_t>(std::size(friendSubscribers)));
        stats.set_season(currentSeasonId(store.data));
        stats.set_last_game_id(store.gameId);
        auto& state = *stats.mutable_store();
        state.set_has_database(not std::empty(store.path));
        state.set_is_saving(isSaving);
        state.set_is_dirty(store.isDirty);
        state.set_pending_changes(static_cast<std::int32_t>(std::size(store.pendingChanges)));
        state.set_writing_changes(store.writing ? static_cast<std::int32_t>(std::size(store.writing->changes)) : 0);
        state.set_writes(writes);
        state.set_failed_writes(failedWrites);
        state.set_last_write(lastWrite);
        state.set_is_last_write_ok(isLastWriteOk);
        stats.mutable_maintenance()->set_on(maintenance.on);
        stats.mutable_maintenance()->set_since(maintenance.since);
        *stats.mutable_maintenance()->mutable_message() = maintenance.message;
        if (announcement and announcement->until() > nowInSec()) { *stats.mutable_announcement() = *announcement; }
        co_return result;
    }

    // The player has accepted the terms of use at a login, see `GameStore::acceptTerms`
    auto acceptTerms(const PlayerIdView playerId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto wasAccepted = userByPlayerId(std::as_const(store), playerId)
                                     .transform([](const User& user) { return user.terms_accepted(); })
                                     .value_or(true);
        store.acceptTerms(playerId);
        if (not wasAccepted) { recordOwnEvent(event_kind::TermsAccepted, playerId); }
        store.save();
    }

    auto addAuthToken(const PlayerIdView playerId, std::string serverAuthToken) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        store.addAuthToken(playerId, std::move(serverAuthToken));
        store.save();
    }

    auto revokeAuthToken(const PlayerIdView playerId, const std::string_view serverAuthToken) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        store.revokeAuthToken(playerId, serverAuthToken);
        store.save();
    }

    // The seat of the player: the one they have, or one at a new table, where they are solo. The caller brings the
    // player to the table with the session ID they got here, and the table tells a new player from one who comes
    // back: two connections of a player get to it in any order. The friends who look at the list of their friends
    // are told to get it again when the player comes: they see them online at once.
    [[nodiscard]] auto seat(const PlayerIdView playerId, const bool supportsSpectators = false)
        -> task<std::expected<Seat, std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return std::unexpected{std::string{ServerIsFrozen}}; }
        const auto user = userByPlayerId(std::as_const(store), playerId);
        // a ban may have come since the password or the token was checked
        if (user and isBanned(user->get(), nowInSec())) { co_return std::unexpected{std::string{Banned}}; }
        // during the maintenance a player who sits at a table comes back, and an administrator is let in
        if (maintenance.on and not tableByPlayer(playerId) and not(user and user->get().admin())) {
            co_return std::unexpected{std::string{Maintenance}};
        }
        const auto subscription = user and user->get().subscription();
        const auto avatarVersion = user ? user->get().avatar_version() : AvatarVersion{};
        auto table = tableByPlayer(playerId);
        if (not table) { table = openTableFor(playerId); }
        if (not table) { co_return std::unexpected{std::string{ServerIsFull}}; }
        // a connection has come: the player is back, if they were gone
        disconnectedPlayers.erase(playerId);
        // nobody watches through or along a session that is replaced, or a player who couldn't see that they are
        // watched
        revokeWatchesOf(playerId);
        if (supportsSpectators) {
            spectatorClients.emplace(playerId);
        } else {
            spectatorClients.erase(PlayerId{playerId});
            if (const auto tableId = lobbies->findByPlayer(playerId)) { revokeWatchesAt(*tableId); }
        }
        // whether a practice game can be watched is up to all its players: the friends of each one of them are told
        if (const auto tableId = lobbies->findByPlayer(playerId); tableId and runningPractice.contains(*tableId)) {
            notifyFriends(*lobbies->find(*tableId));
        } else {
            notifyFriendsOf(playerId);
        }
        co_return Seat{
            .table = std::move(table),
            .sessionId = newSession(playerId),
            .subscription = subscription,
            .avatarVersion = avatarVersion};
    }

    // The player leaves the table, unless the seat isn't of that session anymore: the player may have come back
    // while the table was on its way here, and stays then. The table is closed with its last player. The caller
    // changes the table by what it gets.
    [[nodiscard]] auto unseat(const TableId tableId, const PlayerIdView playerId, const SessionId sessionId)
        -> task<Unseated>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not holdsSeat(tableId, playerId, sessionId)) { co_return Unseated::SeatNotHeld; }
        const auto oldLobby = lobbies->find(tableId);
        sessions.erase(sessions.find(playerId));
        disconnectedPlayers.erase(playerId);
        friendSubscribers.erase(playerId);
        revokeWatchesOf(playerId);
        spectatorClients.erase(PlayerId{playerId});
        dropInvitesOf(playerId);
        dropJoinRequestsOf(playerId);
        const auto closed = leaveLobby(tableId, playerId);
        if (oldLobby) { notifyFriends(*oldLobby); }
        co_return closed ? Unseated::Closed : Unseated::Left;
    }

    // The connection of the session is gone, and the seat waits for the player to come back. Returns whether the
    // session holds the seat (the one at the table, with that session): not when the player has left, or has a newer
    // session, whose connection is on its way to the table. Nothing changes then, and the player isn't disconnected:
    // that is how a connection that is closed because another one took the seat over is told from the one that is
    // lost. The friends who look at the list of friends get it again, with the player disconnected, once.
    [[nodiscard]] auto setDisconnected(const TableId tableId, const PlayerIdView playerId, const SessionId sessionId)
        -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not holdsSeat(tableId, playerId, sessionId)) { co_return false; }
        dropJoinRequestsOf(playerId);
        revokeWatchesOf(playerId);
        if (disconnectedPlayers.emplace(playerId).second) { notifyFriendsOf(playerId); }
        co_return true;
    }

    // The player, who sits at the table with that session, goes to another one: into the party they were invited
    // to, to the solo players who look for a match, or out of either to be solo again. The seat changes here, at
    // once: the caller then takes the player from the table they left and brings them to the one they got, with the
    // same session. A player who is alone and whose table only becomes something else (a solo player is the first
    // to look for a match, or the last to stop) stays at it.
    [[nodiscard]] auto move(
        const TableId tableId, const PlayerIdView playerId, const SessionId sessionId, const MoveTarget target)
        -> task<std::expected<Moved, std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return std::unexpected{std::string{ServerIsFrozen}}; }
        auto moved = moveSeat(tableId, playerId, sessionId, target);
        if (moved) {
            dropJoinRequestsOf(playerId);
            userByPlayerId(std::as_const(store), playerId) | OnValue([&](const User& user) {
                moved->playerName = PlayerName{user.player_name()};
                moved->subscription = user.subscription();
                moved->avatarVersion = user.avatar_version();
            });
        }
        co_return moved;
    }

    // The matches whose players would better be in another one: when several have a free seat, all of them but the
    // one that whoever looks for a match goes to. Asked when a seat opens in a match: the players of these are
    // told to look again (`ToMatch::isRetry`).
    [[nodiscard]] auto matchesToRetry() -> task<std::vector<TablePtr>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto result = std::vector<TablePtr>{};
        const auto best = lobbies->findOpenMatch();
        for (const auto id : lobbies->openMatches()) {
            if (id == best) { continue; }
            if (auto table = tableById(id)) { result.push_back(std::move(table)); }
        }
        co_return result;
    }

    auto subscribeFriends(const PlayerIdView playerId, const SessionId sessionId, const ChannelPtr ch) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto it = sessions.find(playerId);
        if (it != std::end(sessions) and it->second == sessionId) {
            friendSubscribers.insert_or_assign(PlayerId{playerId}, ch);
        }
    }

    // The friends of the player, and the friend requests that wait for an answer, the ones the player has got and the
    // ones they have sent. The friends who have a seat are online: a friend whose connection is gone is too, while
    // their seat waits for them, and is told so (`FriendData::isDisconnected`).
    [[nodiscard]] auto friends(const PlayerIdView playerId) -> task<FriendsData>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto result = FriendsData{};
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user) { co_return result; }
        const auto now = nowInSec();
        for (const auto& friendId : user->get().friends()) {
            userByPlayerId(std::as_const(store), friendId) | OnValue([&](const User& friendUser) {
                const auto tableId = lobbies->findByPlayer(friendId);
                const auto lobby = tableId ? lobbies->find(*tableId) : std::nullopt;
                const auto isParty = lobby and (lobby->kind == PartyKind::PARTY or lobby->botCount != 0);
                const auto lastSeen = friendUser.last_seen();
                result.friends.push_back(
                    FriendData{
                        .id = PlayerId{friendId},
                        .name = PlayerName{friendUser.player_name()},
                        .isOnline = tableId.has_value(),
                        .isDisconnected = tableId.has_value() and disconnectedPlayers.contains(friendId),
                        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                        .partySize = isParty ? static_cast<std::int32_t>(lobby->size()) : 0,
                        .partyId = isParty ? tableId.value_or(0) : 0,
                        .avatarVersion = friendUser.avatar_version(),
                        .lastSeenAgo = not tableId and lastSeen > 0
                            ? std::optional{std::max<std::int64_t>(0, now - lastSeen)}
                            : std::nullopt,
                        .partyBotCount = isParty ? static_cast<std::uint32_t>(lobby->botCount) : 0u,
                        .isInPractice = lobby and lobby->kind == PartyKind::PRACTICE,
                        .canSpectate = lobby and not disconnectedPlayers.contains(friendId) and isWatchable(*lobby)});
            });
        }
        const auto requestsOf = [&](const auto& ids) {
            auto requests = std::vector<FriendRequestData>{};
            for (const auto& id : ids) {
                userByPlayerId(std::as_const(store), id) | OnValue([&](const User& other) {
                    requests.push_back(
                        {.id = PlayerId{id},
                         .name = PlayerName{other.player_name()},
                         .avatarVersion = other.avatar_version()});
                });
            }
            return requests;
        };
        result.incoming = requestsOf(store.incomingFriendRequests(playerId));
        result.outgoing = requestsOf(user->get().friend_requests());
        co_return result;
    }

    // The player with that session writes to a friend: both may be in the lobby, in a game or watch one. The player
    // gets the message too (at `ch`). It stays without a receipt when the friend is gone.
    auto messageFriend(const TableId tableId, const SessionId sessionId, const ChannelPtr ch, FriendMessage message)
        -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not writesToFriend(tableId, sessionId, message)) { co_return; }
        message.set_message_id(++lastFriendMessageId);
        const auto payload = makeMessage(message).SerializeAsString();
        std::ignore = trySendToOne(ch, payload);
        sendToSubscriber(message.to_player_id(), payload);
    }

    auto tellFriendOfTyping(const TableId tableId, const SessionId sessionId, const FriendTyping typing) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not writesToFriend(tableId, sessionId, typing)) { co_return; }
        sendToSubscriber(typing.to_player_id(), makeMessage(typing).SerializeAsString());
    }

    // The player has got a message of the friend, or has read it
    auto acknowledgeFriendMessage(const TableId tableId, const SessionId sessionId, const FriendReceipt receipt)
        -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not writesToFriend(tableId, sessionId, receipt)) { co_return; }
        sendToSubscriber(receipt.to_player_id(), makeMessage(receipt).SerializeAsString());
    }

    // The player reacts to a message of the two
    auto reactToFriendMessage(
        const TableId tableId, const SessionId sessionId, const ChannelPtr ch, const FriendReaction reaction) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not writesToFriend(tableId, sessionId, reaction)) { co_return; }
        const auto payload = makeMessage(reaction).SerializeAsString();
        std::ignore = trySendToOne(ch, payload);
        sendToSubscriber(reaction.to_player_id(), payload);
    }

    // The users the player looks for, to ask them to be friends: see `pref::searchUsers`
    [[nodiscard]] auto searchUsers(const PlayerIdView playerId, const std::string query)
        -> task<std::vector<FoundUserData>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user) { co_return std::vector<FoundUserData>{}; }
        co_return pref::searchUsers(store.data, *user, query);
    }

    // The player asks another one to be friends, see `GameStore::requestFriend`. Both are told to get the list of
    // their friends again, if they look at it, when it changes.
    [[nodiscard]] auto requestFriend(const PlayerIdView playerId, const PlayerIdView toId) -> task<FriendRequestError>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto error = store.requestFriend(playerId, toId);
        if (error == FriendRequestError::FRIEND_REQUEST_OK or error == FriendRequestError::FRIEND_REQUEST_ACCEPTED) {
            store.save();
            notifyPlayers({playerId, toId});
        }
        co_return error;
    }

    // The player accepts or declines the friend request of another one, see `GameStore::answerFriendRequest`.
    // Returns whether there was such a request.
    [[nodiscard]] auto answerFriendRequest(const PlayerIdView playerId, const PlayerIdView fromId, const bool accept)
        -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.answerFriendRequest(playerId, fromId, accept)) { co_return false; }
        store.save();
        notifyPlayers({playerId, fromId});
        co_return true;
    }

    // The player withdraws their friend request. Returns whether there was one.
    [[nodiscard]] auto cancelFriendRequest(const PlayerIdView playerId, const PlayerIdView toId) -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not store.cancelFriendRequest(playerId, toId)) { co_return false; }
        store.save();
        notifyPlayers({playerId, toId});
        co_return true;
    }

    // The player ends a friendship, on both sides at once, without asking the other one. The invitations between the
    // two, to the party of either of them, are gone with it. Player actions require separate tables; admin actions
    // may remove the friendship regardless. Returns whether the friendship was removed.
    [[nodiscard]] auto removeFriend(
        const PlayerIdView playerId, const PlayerIdView friendId, const bool requireSeparateTables = false)
        -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto playerTable = lobbies->findByPlayer(playerId);
        if (requireSeparateTables and playerTable and playerTable == lobbies->findByPlayer(friendId)) {
            co_return false;
        }
        if (not store.removeFriendship(playerId, friendId)) { co_return false; }
        store.save();
        revokeWatchesBetween(playerId, friendId);
        // what the other one sent, wherever they are now, and the invitations to their party
        for (const auto& [invitedId, inviterId] : {std::pair{playerId, friendId}, std::pair{friendId, playerId}}) {
            while (takeInvite(invitedId, inviterId)) { }
            if (const auto partyId = lobbies->findByPlayer(inviterId)) { eraseInvite(invitedId, *partyId); }
            joinRequests.erase({PlayerId{invitedId}, PlayerId{inviterId}});
        }
        notifyPlayers({playerId, friendId});
        co_return true;
    }

    // The player, who sits at the table with that session, invites a friend to their party. Returns the table of the
    // friend, where the invitation is passed on to them. Whoever is in the party invites their own friends: the
    // invited one doesn't have to be a friend of the others.
    [[nodiscard]] auto invite(
        const TableId tableId,
        const PlayerIdView playerId,
        const SessionId sessionId,
        const PlayerIdView friendId,
        const PartyInviteKind kind = PartyInviteKind::INVITE,
        const std::uint64_t joinRequestId = 0) -> task<std::expected<TablePtr, std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto error = [](const std::string_view text) { return std::unexpected{std::string{text}}; };
        const auto lobby = lobbies->find(tableId);
        if (not lobby or not holdsSeat(tableId, playerId, sessionId)) { co_return error(NotSeated); }
        if (kind == PartyInviteKind::JOIN_ACCEPTED) {
            const auto request = joinRequests.find({PlayerId{friendId}, PlayerId{playerId}});
            const auto requesterTable = lobbies->findByPlayer(friendId);
            if (request == std::end(joinRequests)
                or not requesterTable
                or request->second.requesterTable != *requesterTable
                or request->second.recipientTable != tableId
                or request->second.id != joinRequestId) {
                co_return error(InvitationExpired);
            }
        }
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        if (not areFriends(store, playerId, friendId) or not areFriends(store, friendId, playerId)) {
            co_return error(NotFriends);
        }
        if (lobby->kind != PartyKind::PARTY) { co_return error(NotSolo); }
        if (lobby->inGame) { co_return error(GameIsOn); }
        if (not lobby->hasSeatForPlayer()) { co_return error(PartyIsFull); }
        const auto friendTableId = lobbies->findByPlayer(friendId);
        auto table = friendTableId ? tableById(*friendTableId) : nullptr;
        // a friend whose connection is gone can't answer, and nothing would remind them when they come back
        if (not table or disconnectedPlayers.contains(friendId)) { co_return error(PlayerIsOffline); }
        if (friendTableId == tableId) { co_return error(PlayerIsBusy); } // is in the party already
        if (kind == PartyInviteKind::JOIN_ACCEPTED) {
            const auto request = joinRequests.find({PlayerId{friendId}, PlayerId{playerId}});
            joinRequests.erase(request);
        } else if (kind != PartyInviteKind::INVITE) {
            co_return error(InvitationExpired);
        }
        invites[PlayerId{friendId}][tableId][PlayerId{playerId}] = kind;
        invitesByTable[tableId].insert(PlayerId{friendId});
        co_return table;
    }

    // The player, who sits at the table with that session alone or with bots only, asks a friend to be let into the
    // party of the friend. Returns the table of the friend and a generation for delivery failure cleanup.
    [[nodiscard]] auto requestJoin(
        const TableId tableId,
        const PlayerIdView playerId,
        const SessionId sessionId,
        const PlayerIdView friendId,
        const std::uint64_t joinRequestId) -> task<std::expected<std::pair<TablePtr, std::uint64_t>, std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto error = [](const std::string_view text) { return std::unexpected{std::string{text}}; };
        const auto lobby = lobbies->find(tableId);
        if (not lobby or not holdsSeat(tableId, playerId, sessionId)) { co_return error(NotSeated); }
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        if (not areFriends(store, playerId, friendId) or not areFriends(store, friendId, playerId)) {
            co_return error(NotFriends);
        }
        // who has a party with other players invites, and who looks for a match has stopped looking first
        if (lobby->kind != PartyKind::PARTY or std::size(lobby->players) != 1) { co_return error(NotSolo); }
        const auto partyId = lobbies->findByPlayer(friendId);
        const auto party = partyId ? lobbies->find(*partyId) : std::nullopt;
        if (not party or disconnectedPlayers.contains(friendId)) { co_return error(PlayerIsOffline); }
        if (party->kind != PartyKind::PARTY or party->inGame) { co_return error(PlayerIsBusy); }
        if (not party->hasSeatForPlayer()) { co_return error(PartyIsFull); }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        auto table = tableById(*partyId);
        if (not table) { co_return error(PlayerIsOffline); }
        const auto generation = ++lastJoinRequest;
        joinRequests.insert_or_assign(
            std::pair{PlayerId{playerId}, PlayerId{friendId}},
            JoinRequest{tableId, *partyId, generation, joinRequestId});
        co_return std::pair{std::move(table), generation};
    }

    [[nodiscard]] auto cancelPartyInvite(
        const TableId tableId,
        const PlayerIdView playerId,
        const SessionId sessionId,
        const PlayerIdView friendId,
        const PartyInviteKind kind,
        const std::uint64_t joinRequestId) -> task<TablePtr>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not holdsSeat(tableId, playerId, sessionId)) { co_return nullptr; }
        if (kind == PartyInviteKind::JOIN_REQUEST) {
            const auto it = joinRequests.find({PlayerId{playerId}, PlayerId{friendId}});
            if (it == std::end(joinRequests)
                or it->second.requesterTable != tableId
                or it->second.id != joinRequestId) {
                co_return nullptr;
            }
            joinRequests.erase(it);
            const auto target = lobbies->findByPlayer(friendId);
            co_return target ? tableById(*target) : nullptr;
        }
        if (kind != PartyInviteKind::INVITE) { co_return nullptr; }
        const auto it = invites.find(friendId);
        if (it == std::end(invites)) { co_return nullptr; }
        const auto party = it->second.find(tableId);
        if (party == std::end(it->second)) { co_return nullptr; }
        const auto sender = party->second.find(playerId);
        if (sender == std::end(party->second) or sender->second != PartyInviteKind::INVITE) { co_return nullptr; }
        party->second.erase(sender);
        if (party->second.empty()) { eraseInvite(friendId, tableId); }
        const auto target = lobbies->findByPlayer(friendId);
        co_return target ? tableById(*target) : nullptr;
    }

    auto dropFailedJoinRequest(const PlayerIdView playerId, const PlayerIdView friendId, const std::uint64_t generation)
        -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto it = joinRequests.find({PlayerId{playerId}, PlayerId{friendId}});
        if (it != std::end(joinRequests) and it->second.generation == generation) { joinRequests.erase(it); }
    }

    [[nodiscard]] auto declineJoinRequest(
        const TableId tableId,
        const PlayerIdView recipientId,
        const SessionId sessionId,
        const PlayerIdView requesterId,
        const std::uint64_t id) -> task<TablePtr>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (not holdsSeat(tableId, recipientId, sessionId)) { co_return nullptr; }
        const auto it = joinRequests.find({PlayerId{requesterId}, PlayerId{recipientId}});
        if (it == std::end(joinRequests) or it->second.recipientTable != tableId or it->second.id != id) {
            co_return nullptr;
        }
        joinRequests.erase(it);
        const auto target = lobbies->findByPlayer(requesterId);
        co_return target ? tableById(*target) : nullptr;
    }

    // Drop an invitation after a decline or failed delivery. Legacy declines have no join request ID, so
    // also clear any zero-ID join request for the same pair. Returns the table of the one who invited or asked.
    [[nodiscard]] auto dropInvite(const PlayerIdView inviterId, const PlayerIdView playerId) -> task<TablePtr>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto request = joinRequests.find({PlayerId{inviterId}, PlayerId{playerId}});
        if (request != std::end(joinRequests) and request->second.id == 0) { joinRequests.erase(request); }
        // the invitation is gone wherever the one who invited is now, and they are told where they are
        const auto wasInvited = takeInvite(playerId, inviterId).has_value();
        const auto inviterTableId = lobbies->findByPlayer(inviterId);
        if (not inviterTableId) { co_return nullptr; }
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        const auto isFriend = areFriends(store, playerId, inviterId) and areFriends(store, inviterId, playerId);
        if (not wasInvited and not isFriend) { co_return nullptr; }
        co_return tableById(*inviterTableId);
    }

    [[nodiscard]] auto findTable(const TableId tableId) -> task<TablePtr>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return tableById(tableId);
    }

    // Reserve capacity on the same strand as incoming invitations and human seats.
    [[nodiscard]] auto addBot(const TableId tableId, const PlayerIdView playerId, const SessionId sessionId)
        -> task<std::string_view>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return ServerIsFrozen; }
        const auto lobby = lobbies->find(tableId);
        if (not lobby or not holdsSeat(tableId, playerId, sessionId)) { co_return NotSeated; }
        if (lobby->kind != PartyKind::PARTY) { co_return PlayerIsBusy; }
        if (lobby->inGame) { co_return GameIsOn; }
        if (isWatching(playerId)) { co_return PlayerIsBusy; }
        if (not lobbies->addBot(tableId)) { co_return PartyIsFull; }
        notifyFriends(*lobby);
        co_return std::string_view{};
    }

    // Block moves into a live practice table without creating any game/history rows or allocating a ranked ID.
    [[nodiscard]] auto startBotParty(const TableId tableId, const std::vector<PlayerId>& humans)
        -> task<std::string_view>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return ServerIsFrozen; }
        if (maintenance.on) { co_return UnderMaintenance; }
        const auto lobby = lobbies->find(tableId);
        if (not lobby
            or lobby->kind != PartyKind::PARTY
            or lobby->botCount == 0
            or not lobby->isFull()
            or not rng::is_permutation(lobby->players, humans)
            or rng::any_of(humans, [&](const auto& id) { return disconnectedPlayers.contains(id); })) {
            co_return PlayerIsBusy;
        }
        lobbies->setKind(tableId, PartyKind::PRACTICE);
        dropInvitesTo(tableId);
        notifyFriends(*lobby); // they invite the players of a practice game rather than ask to be let in
        co_return std::string_view{};
    }

    auto endBotParty(const TableId tableId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (const auto lobby = lobbies->find(tableId);
            lobby and lobby->kind == PartyKind::PRACTICE and lobby->botCount != 0) {
            lobbies->setKind(tableId, PartyKind::PARTY);
            runningPractice.erase(tableId);
            notifyFriends(*lobby);
        }
    }

    // A game of the players at the table starts. Game IDs are unique and grow across all the tables: a season is a
    // range of them. A match has one game: it takes nobody from now on, even when a seat opens.
    [[nodiscard]] auto startGame(
        const TableId tableId, const std::vector<PlayerId>& playerIds, const std::int64_t started)
        -> task<std::expected<std::int32_t, std::string_view>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return std::unexpected{ServerIsFrozen}; }
        if (maintenance.on) { co_return std::unexpected{UnderMaintenance}; }
        const auto lobby = lobbies->find(tableId);
        // A seat may already have been reserved here while its player is still moving to the table.
        if (not lobby or lobby->inGame or not lobby->canStart() or not rng::is_permutation(lobby->players, playerIds)) {
            co_return std::unexpected{PlayerIsBusy};
        }
        lobbies->setInGame(tableId, true);
        dropInvitesTo(tableId);
        dropJoinRequestsTo(tableId);
        if (lobby->kind == PartyKind::MATCH) { lobbies->setPlayed(tableId); }
        const auto gameId = store.nextGameId();
        for (const auto& playerId : playerIds) {
            store.recordUserGame(playerId, makeUserGame(gameId, GameType::RANKED_GAME, started));
        }
        ++counters.gamesStarted;
        store.save();
        co_return gameId;
    }

    // A game against bots starts at a table that has no say in the lobby (`startBotParty` has taken it already): it
    // gets an ID like any game, and its humans have it as a game of the type practice, which goes to the disk only
    // (no season, no standings, and the counters of the games don't count it). It starts even under maintenance, as the
    // next game of a practice table always did. A game with the odds shown (`recorded` false) only takes the ID.
    // Not once the server is stopping, like any game: the snapshot of the stop has the last game ID by then
    // (`freeze`), and the next server would give the ID of a game that isn't recorded to another one.
    [[nodiscard]] auto startPracticeGame(
        const TableId tableId, const std::vector<PlayerId>& humans, const std::int64_t started, const bool recorded)
        -> task<std::expected<std::int32_t, std::string_view>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isFreezing) { co_return std::unexpected{ServerIsFrozen}; }
        runningPractice.insert(tableId);
        if (const auto lobby = lobbies->find(tableId)) { notifyFriends(*lobby); }
        const auto gameId = store.nextGameId();
        if (not recorded) { co_return gameId; }
        for (const auto& playerId : humans) {
            store.recordPracticeUserGame(playerId, makeUserGame(gameId, GameType::PRACTICE_GAME, started));
        }
        store.save();
        co_return gameId;
    }

    // The game against bots of the table is over: nobody can start to watch it
    auto endPracticeGame(const TableId tableId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (runningPractice.erase(tableId) == 0) { co_return; }
        if (const auto lobby = lobbies->find(tableId)) { notifyFriends(*lobby); }
    }

    // The player, alone at their own table and watching nothing, asks to watch the practice game their friend plays at
    // `tableId`. Every player of that game must be able to see who watches. The watched table lets the viewer in then,
    // or ends the watch.
    [[nodiscard]] auto spectate(
        const TableId homeId,
        const PlayerIdView playerId,
        const SessionId sessionId,
        const PlayerIdView friendId,
        const TableId tableId,
        const ChannelPtr ch) -> task<std::expected<Watching, std::string>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto error = [](const std::string_view text) { return std::unexpected{std::string{text}}; };
        if (isFreezing) { co_return error(ServerIsFrozen); }
        const auto home = lobbies->find(homeId);
        if (not home or not holdsSeat(homeId, playerId, sessionId)) { co_return error(NotSeated); }
        const auto user = userByPlayerId(std::as_const(store), playerId);
        if (not user or isBanned(user->get(), nowInSec())) { co_return error(Banned); }
        if (home->kind != PartyKind::PARTY
            or home->size() != 1
            or home->inGame
            or isWatching(playerId)
            or disconnectedPlayers.contains(playerId)) {
            co_return error(PlayerIsBusy);
        }
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        if (not areFriends(store, playerId, friendId) or not areFriends(store, friendId, playerId)) {
            co_return error(NotFriends);
        }
        if (not sessions.contains(friendId) or disconnectedPlayers.contains(friendId)) {
            co_return error(PlayerIsOffline);
        }
        const auto lobby = lobbies->find(tableId);
        if (not lobby or lobbies->findByPlayer(friendId) != tableId or not isWatchable(*lobby)) {
            co_return error(NoGameToWatch);
        }
        auto watch = std::make_shared<Watch>();
        watch->viewerId = playerId;
        watch->viewerName = user->get().player_name();
        watch->sessionId = sessionId;
        watch->friendId = friendId;
        watch->tableId = tableId;
        watch->ch = ch;
        watches.insert_or_assign(PlayerId{playerId}, watch);
        co_return Watching{std::move(watch), tableById(tableId)};
    }

    // What the session of the player watches, both empty when nothing
    [[nodiscard]] auto watching(const PlayerIdView playerId, const SessionId sessionId) -> task<Watching>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto it = watches.find(playerId);
        if (it == std::end(watches) or it->second->isOver or it->second->sessionId != sessionId) {
            co_return Watching{};
        }
        co_return Watching{it->second, tableById(it->second->tableId)};
    }

    // A deal of a game against bots is over: `games` is what its humans have in the game now (the whole of it)
    auto recordPracticeDeal(
        const std::int32_t gameId, const Deal& deal, const std::vector<std::pair<PlayerId, UserGame>>& games) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        for (const auto& [playerId, game] : games) { store.recordPracticeUserGame(playerId, game); }
        store.recordDeal(gameId, deal);
        store.save();
    }

    auto endGame(const TableId tableId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        lobbies->setInGame(tableId, false);
    }

    // What the players have in the game by now, of the ones who have it
    [[nodiscard]] auto userGames(const std::int32_t gameId, const std::vector<PlayerId>& playerIds)
        -> task<std::map<PlayerId, UserGame>>
    {
        co_await exec::reschedule_coroutine_on(sch);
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
        co_await exec::reschedule_coroutine_on(sch);
        for (const auto& [playerId, game] : games) { store.recordUserGame(playerId, game); }
        store.recordDeal(gameId, deal);
        ++counters.deals;
        store.save();
    }

    // Apply the penalty to the latest score, after any deal already submitted by the table: for abandoning the game,
    // or for losing it on time. It is shared out among the other players of the game (`others`), so that the game stays
    // zero-sum. Returns what is taken and what each of the others gets: nothing when the game isn't of the season.
    auto penalizeAbandonment(
        const TableId tableId,
        const PlayerId playerId,
        const std::int32_t gameId,
        const std::int32_t penalty,
        const std::vector<PlayerId> others) -> task<MmrPenalty>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (isStopping) { co_return MmrPenalty{}; }
        const auto* existing = store.currentSeasonGame(playerId, gameId);
        if (existing == nullptr) { co_return MmrPenalty{}; }
        const auto change = [&](const PlayerId& id, UserGame game, const std::int32_t by) {
            game.set_mmr(game.mmr() + by);
            store.recordUserGame(id, game);
        };
        change(playerId, *existing, -penalty);
        const auto bonus = std::empty(others) ? 0 : penalty / static_cast<std::int32_t>(std::ssize(others));
        for (const auto& other : others) {
            if (const auto* game = store.currentSeasonGame(other, gameId)) { change(other, *game, bonus); }
        }
        store.save();
        PREF_I(
            "{}, {}, gameId: {}, penalty: -{} MMR, to each of the others: +{} MMR",
            PREF_V(tableId),
            PREF_V(playerId),
            gameId,
            penalty,
            bonus);
        co_return MmrPenalty{.penalty = penalty, .bonus = bonus};
    }

    [[nodiscard]] auto currentSeasonGames(const PlayerIdView playerId) -> task<UserGames>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return store.currentSeasonGames(playerId);
    }

    [[nodiscard]] auto userGamesByScope(const PlayerId playerId, const UserGamesScope scope) -> task<UserGames>
    {
        co_await exec::reschedule_coroutine_on(sch);
        if (scope == UserGamesScope::USER_GAMES_CURRENT_SEASON) { co_return store.currentSeasonGames(playerId); }
        auto result = UserGames{};
        result.set_scope(scope);
        if (not store.findUser(playerId)) { co_return result; }
        if (std::empty(store.path)) { co_return store.inMemoryUserGames(playerId, scope); }
        for (;;) {
            const auto writesBefore = writes;
            const auto delta = store.pendingUserGameDelta(playerId, scope);
            auto read = co_await runOn(writerEx, ex, [path = store.path, db = store.db, playerId, scope] {
                return db->readUserGames(path, playerId, scope);
            });
            if (writes != writesBefore) { continue; }
            auto byId = std::map<std::int32_t, UserGame>{};
            if (not delta.userRemoved) {
                for (auto& game : *read.mutable_games()) { byId.emplace(game.id(), std::move(game)); }
            }
            for (const auto& [gameId, game] : delta.games) {
                if (game) {
                    byId.insert_or_assign(gameId, *game);
                } else {
                    byId.erase(gameId);
                }
            }
            for (auto& [_, game] : byId) { *result.add_games() = std::move(game); }
            co_return result;
        }
    }

    [[nodiscard]] auto ladder(const std::vector<PlayerId>& playerIds) -> task<LadderData>
    {
        co_await exec::reschedule_coroutine_on(sch);
        auto result = LadderData{.mmr = {}, .awards = {}, .season = currentSeasonId(store.data)};
        const auto& allAwards = store.finishedSeasonAwards();
        for (const auto& playerId : playerIds) {
            result.mmr.emplace(playerId, store.currentSeasonMmr(playerId));
            if (const auto it = allAwards.find(playerId); it != std::end(allAwards)) { result.awards.insert(*it); }
        }
        co_return result;
    }

    // The standings of the current season: the top of them, and the rows of the player and of the ones they ask for
    // (at most two: the others at their table), whether they are ranked or not
    [[nodiscard]] auto ladderStandings(const PlayerId playerId, const std::vector<PlayerId> others)
        -> task<LadderStandings>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto& standings = store.currentStandings(standingsRefresh);
        const auto& awards = store.finishedSeasonAwards();
        auto result = LadderStandings{};
        result.set_season(standings.seasonId);
        result.set_ranked(static_cast<std::int32_t>(std::ssize(standings.ranked)));
        const auto fill = [&](LadderEntry& entry, const PlayerId& id) {
            entry.set_player_id(id);
            if (const auto it = awards.find(id); it != std::end(awards)) { *entry.mutable_awards() = it->second; }
            if (const auto user = userByPlayerId(store, id)) {
                entry.set_player_name(user->get().player_name());
                entry.set_avatar_version(user->get().avatar_version());
            }
            if (const auto it = standings.indexByPlayer.find(id); it != std::end(standings.indexByPlayer)) {
                const auto& standing = standings.ranked[it->second];
                entry.set_mmr(standing.mmr);
                entry.set_games(standing.games);
                entry.set_place(standing.place);
                entry.set_league(standings.leagues[it->second]);
            } else {
                entry.set_mmr(store.currentSeasonMmr(id));
                entry.set_games(store.currentSeasonGameCount(id));
            }
        };
        // the ones who have asked to be left out are, but for the player themselves: the others keep their places
        const auto isShown = [&](const PlayerId& id) {
            if (id == playerId) { return true; }
            const auto user = userByPlayerId(store, id);
            return user and not user->get().hidden_from_ladder();
        };
        for (const auto& standing : standings.ranked
                 | rv::filter([&](const SeasonStanding& standing) { return isShown(standing.playerId); })
                 | rv::take(MaxLadderTop)) {
            fill(*result.add_top(), standing.playerId);
        }
        fill(*result.add_players(), playerId);
        for (const auto& other : others | rv::take(MaxPlayers - 1)) {
            if (other == playerId or not isShown(other)) { continue; }
            fill(*result.add_players(), other);
        }
        for (const auto& cutoff : standings.cutoffs) { *result.add_cutoffs() = cutoff; }
        co_return result;
    }

    // Freezes the shared state for a shutdown snapshot: no new seats, moves, bots, or games start afterwards.
    [[nodiscard]] auto freeze() -> task<FreezeSnapshot>
    {
        co_await exec::reschedule_coroutine_on(sch);
        isFreezing = true;
        auto result = FreezeSnapshot{
            .tables = {},
            .lastTableId = lobbies->lastId(),
            .lastGameId = store.gameId,
        };
        result.tables.reserve(std::size(tables));
        for (const auto& [tableId, table] : tables) {
            const auto lobby = lobbies->find(tableId);
            result.tables.push_back(
                FrozenTable{
                    .table = table,
                    .botCount = lobby ? static_cast<std::uint32_t>(lobby->botCount) : 0U,
                });
        }
        co_return result;
    }

    auto restoreCounters(const TableId lastTableId, const std::int32_t lastGameId) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        lobbies->setLastId(lastTableId);
        store.gameId = std::max(store.gameId, lastGameId);
    }

    // Registers one validated table from a live-state snapshot into `lobbies`, `tables`, `sessions`, and
    // `disconnectedPlayers`. Caller loads table fields on the table's strand.
    [[nodiscard]] auto restoreTable(const LiveTable& live) -> task<std::optional<RestoredTable>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        const auto tableId = TableId{live.id()};
        // Whoever was at the table finds themselves in the lobby, and the game they played is gone: an error to look
        // at, with what it takes to find the players and the cause
        const auto tellDropped = [&](const std::string_view reason) {
            PREF_E(
                "{}, the table of the snapshot isn't restored: {}; gameId: {}, stage: {}, players: {}",
                PREF_V(tableId),
                reason,
                live.game_id(),
                GameStage_Name(live.stage()),
                fmt::join(live.players() | rv::transform(&LivePlayer::id), ", "));
        };
        if (const auto valid = validateLiveTable(live, &store, nowInSec()); not valid) {
            tellDropped(valid.error());
            co_return std::nullopt;
        }
        auto humanIds = std::vector<PlayerId>{};
        for (const auto& lp : live.players()) {
            if (not lp.is_bot()) { humanIds.emplace_back(lp.id()); }
        }
        auto lobby = LobbyInfo{
            .id = live.id(),
            .players = humanIds,
            .kind = live.kind(),
            .isPlayed = live.is_match_played(),
            .inGame = live.stage() != GameStage::UNKNOWN,
            .botCount = live.bot_count(),
        };
        if (not lobbies->restore(std::move(lobby))) {
            tellDropped("its ID or one of its players is at another table of the snapshot");
            co_return std::nullopt;
        }
        auto table = makeTable(tableId);
        tables.emplace(tableId, table);
        // the game can be watched again once its humans are back with clients that show who watches (`seat`)
        if (live.kind() == PartyKind::PRACTICE and live.stage() != GameStage::UNKNOWN) {
            runningPractice.insert(tableId);
        }
        auto humans = std::vector<RestoredSeat>{};
        humans.reserve(std::size(humanIds));
        for (const auto& id : humanIds) {
            const auto user = userByPlayerId(std::as_const(store), id);
            humans.push_back(
                RestoredSeat{
                    .playerId = id,
                    .sessionId = newSession(id),
                    .playerName = user ? PlayerName{user->get().player_name()} : PlayerName{},
                    .subscription = user and user->get().subscription(),
                    .avatarVersion = user ? user->get().avatar_version() : AvatarVersion{},
                });
            disconnectedPlayers.insert(id);
        }
        co_return RestoredTable{.table = std::move(table), .humans = std::move(humans)};
    }

    // The server stops: no table is open anymore. Returns the ones that were, for the caller to close.
    [[nodiscard]] auto stop() -> task<std::map<TableId, TablePtr>>
    {
        co_await exec::reschedule_coroutine_on(sch);
        isStopping = true;
        auto closing = std::exchange(tables, {});
        for (const auto& [tableId, _] : closing) { lobbies->remove(tableId); }
        sessions.clear();
        disconnectedPlayers.clear();
        for (const auto& [_, watch] : watches) { watch->isOver = true; }
        watches.clear();
        runningPractice.clear();
        spectatorClients.clear();
        invites.clear();
        invitesByTable.clear();
        joinRequests.clear();
        co_return closing;
    }

    [[nodiscard]] auto hasDatabase() -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        co_return not std::empty(store.path);
    }

    auto saveLiveState(std::string bytes) -> task<>
    {
        co_await exec::reschedule_coroutine_on(sch);
        store.saveLiveState(std::move(bytes));
    }

    // Writes what is left: after `stop`. Returns whether it is written.
    [[nodiscard]] auto flush() -> task<bool>
    {
        co_await exec::reschedule_coroutine_on(sch);
        saves.request_stop(); // cuts the delay before a write short
        co_await saves.on_empty(); // the write on its way is older than the final one
        constexpr auto MaxAttempts = 3;
        for (auto attempt = 1; attempt <= MaxAttempts; ++attempt) {
            if (store.flush()) { co_return true; }
            if (attempt < MaxAttempts) {
                PREF_W("database flush failed (attempt {}/{}), retrying", attempt, MaxAttempts);
                co_await sleepFor(100ms * attempt, ex);
            }
        }
        PREF_E("database flush failed after {} attempts; pending changes may be lost", MaxAttempts);
        co_return false;
    }

    // Writes the changes in the background, unless a write is already on its way: it writes again when it's done
    auto scheduleSave() -> void
    {
        if (isSaving or isStopping) { return; }
        isSaving = true;
        saves.spawn(
            stdx::starts_on(sch, saveInBackground()) | stdx::upon_error([this](const std::exception_ptr& error) {
                PrintError("saveInBackground", error);
                isSaving = false;
            }));
    }

    net::any_io_executor ex; // the strand the shared state runs on
    StrandScheduler sch; // keeps a coroutine on it
    net::any_io_executor writerEx;
    GameStore store;
    std::unique_ptr<LobbyDirectory> lobbies;
    // The parties a player is invited to, with who invited them, and who is invited to a party. An invitation is to
    // the party, whoever of it invited: it lasts until it is answered, all inviters withdraw, the party is no more,
    // or the invited player is gone. The answer names who invited, who may have left the party meanwhile: it finds
    // the party by them.
    std::map<PlayerId, std::map<TableId, std::map<PlayerId, PartyInviteKind, std::less<>>>, std::less<>> invites;
    std::map<TableId, std::set<PlayerId>> invitesByTable;
    struct JoinRequest {
        TableId requesterTable;
        TableId recipientTable;
        std::uint64_t generation;
        std::uint64_t id;
    };
    std::map<std::pair<PlayerId, PlayerId>, JoinRequest> joinRequests;
    std::uint64_t lastJoinRequest{};
    std::map<TableId, TablePtr> tables;
    std::function<TablePtr(TableId)> makeTable; // the shared state doesn't know what a table is made of
    std::size_t maxTables = DefaultMaxTables;
    std::chrono::milliseconds saveDelay = 1s; // the changes made meanwhile go in the same write
    // how old the standings of the ladder may be (`GameStore::currentStandings`): 0 in the tests
    std::chrono::milliseconds standingsRefresh = 1s;
    SessionId lastSessionId{};
    std::map<PlayerId, SessionId, std::less<>> sessions; // the latest session of every seated player
    // The seated players whose connection is gone, and whose seat waits for them (in memory only, nothing is stored):
    // a new session or the leaving of the player ends it, see `setDisconnected`
    std::set<PlayerId, std::less<>> disconnectedPlayers;
    std::map<PlayerId, std::weak_ptr<Channel>, std::less<>> friendSubscribers;
    // The clients keep what they have got when the server starts again: the IDs go on from the time, so that none of
    // them comes twice
    std::uint64_t lastFriendMessageId = static_cast<std::uint64_t>(
        std::chrono::floor<std::chrono::microseconds>(std::chrono::system_clock::now()).time_since_epoch().count());
    // By the viewer. One that is over (`Watch::isOver`, set by the watched table too) stays until it is replaced or the
    // viewer's session changes.
    std::map<PlayerId, WatchPtr, std::less<>> watches;
    std::set<TableId> runningPractice; // the tables with a game against bots on
    std::set<PlayerId, std::less<>> spectatorClients; // the seated players whose client shows who watches
    // The watched table forgets the watches that are over, and tells whom it concerns
    std::function<void(TablePtr)> updateSpectatorsAt;
    bool isSaving{};
    bool isStopping{};
    bool isFreezing{};
    // the writes since the start: how many, how many failed, when the latest one was (the clock of the data) and
    // whether it went well
    std::int64_t writes{};
    std::int64_t failedWrites{};
    std::int64_t lastWrite{};
    bool isLastWriteOk = true;
    ServerCountersData counters;
    MaintenanceData maintenance;
    std::optional<Announcement> announcement; // of the administrators, shown to everyone until its `until`
    exec::async_scope saves;

private:
    [[nodiscard]] auto isWatching(const PlayerIdView playerId) const -> bool
    {
        const auto it = watches.find(playerId);
        return it != std::end(watches) and not it->second->isOver;
    }

    // A practice game is on at the lobby, and every player of it sees who watches
    [[nodiscard]] auto isWatchable(const LobbyInfo& lobby) const -> bool
    {
        return lobby.kind == PartyKind::PRACTICE
            and runningPractice.contains(lobby.id)
            and rng::all_of(lobby.players, [&](const auto& id) { return spectatorClients.contains(id); });
    }

    auto revokeWatches(const auto& isRevoked) -> void
    {
        std::erase_if(watches, [&](const auto& entry) {
            const auto& watch = entry.second;
            if (not isRevoked(*watch)) { return false; }
            // at once, for the frames; the table tells the players and the viewer on its strand
            if (not watch->isOver.exchange(true) and updateSpectatorsAt) {
                if (auto table = tableById(watch->tableId)) { updateSpectatorsAt(std::move(table)); }
            }
            return true;
        });
    }

    // As the viewer, and as the friend who is watched
    auto revokeWatchesOf(const PlayerIdView playerId) -> void
    {
        revokeWatches([&](const Watch& watch) { return watch.viewerId == playerId or watch.friendId == playerId; });
    }

    auto revokeWatchesAt(const TableId tableId) -> void
    {
        revokeWatches([&](const Watch& watch) { return watch.tableId == tableId; });
    }

    // The two aren't friends anymore: whoever of them watches the other's game stops
    auto revokeWatchesBetween(const PlayerIdView first, const PlayerIdView second) -> void
    {
        revokeWatches([&](const Watch& watch) {
            return (watch.viewerId == first and watch.friendId == second)
                or (watch.viewerId == second and watch.friendId == first);
        });
    }

    auto dropJoinRequestsOf(const PlayerIdView playerId) -> void
    {
        std::erase_if(joinRequests, [&](const auto& entry) {
            return entry.first.first == playerId or entry.first.second == playerId;
        });
    }

    auto dropJoinRequestsTo(const TableId tableId) -> void
    {
        std::erase_if(joinRequests, [&](const auto& entry) { return entry.second.recipientTable == tableId; });
    }
    // See `move`: the seat changes, the player is filled in by the caller
    [[nodiscard]] auto moveSeat(
        const TableId tableId, const PlayerIdView playerId, const SessionId sessionId, const MoveTarget& target)
        -> std::expected<Moved, std::string>
    {
        const auto error = [](const std::string_view text) { return std::unexpected{std::string{text}}; };
        const auto lobby = lobbies->find(tableId);
        if (not lobby or not holdsSeat(tableId, playerId, sessionId)) { return error(NotSeated); }
        const auto isAlone = lobby->size() == 1;
        // whoever watches a game stops watching it first
        if (isWatching(playerId)) { return error(PlayerIsBusy); }
        if (std::holds_alternative<ToPractice>(target)) {
            if (maintenance.on) { return error(UnderMaintenance); }
            if (lobby->kind != PartyKind::PARTY or not isAlone) { return error(NotSolo); }
            lobbies->setKind(tableId, PartyKind::PRACTICE);
            dropInvitesTo(tableId);
            notifyFriends(*lobby);
            return Moved{.table = {}, .kind = PartyKind::PRACTICE, .playerName = {}};
        }
        // a practice game ends for whoever leaves it alone or accepts an invitation to a party
        if (lobby->kind == PartyKind::PRACTICE
            and not std::holds_alternative<ToSolo>(target)
            and not std::holds_alternative<ToParty>(target)) {
            return error(NotSolo);
        }
        if (const auto* toParty = std::get_if<ToParty>(&target)) {
            // an invitation is answered once, and takes the player to the party it is to, which the one who invited
            // may have left meanwhile
            const auto partyId = takeInvite(playerId, toParty->inviterId);
            if (not partyId or *partyId == tableId) { return error(InvitationExpired); }
            const auto party = lobbies->find(*partyId);
            if (not party or party->kind != PartyKind::PARTY) { return error(InvitationExpired); }
            if (party->inGame) { return error(GameIsOn); }
            if (not party->hasSeatForPlayer()) { return error(PartyIsFull); }
            // nobody joins a player who watches a game
            if (rng::any_of(party->players, [&](const auto& id) { return isWatching(id); })) {
                return error(PlayerIsBusy);
            }
            auto moved = changeLobby(tableId, playerId, *partyId);
            notifyFriends(*lobby);
            notifyFriends(*lobbies->find(*partyId));
            return moved;
        }
        // nobody looks for a match during the maintenance: no game would start
        if (std::holds_alternative<ToMatch>(target) and maintenance.on) { return error(UnderMaintenance); }
        if (const auto* toMatch = std::get_if<ToMatch>(&target); toMatch != nullptr and toMatch->isRetry) {
            const auto stays = Moved{
                .table = nullptr,
                .kind = lobby->kind,
                .isClosed = false,
                .playerName = {},
                .subscription = {},
                .avatarVersion = {}};
            // the player doesn't look for a match anymore, or has played the one they were in: what the server told
            // them is out of date
            if (lobby->kind != PartyKind::MATCH or lobby->isPlayed) { return stays; }
            // the match with the most players: the one of the player, or one that is at least as full
            const auto matchId = lobbies->findOpenMatch();
            if (not matchId or *matchId == tableId) { return stays; }
            auto moved = changeLobby(tableId, playerId, *matchId);
            notifyFriends(*lobby);
            notifyFriends(*lobbies->find(*matchId));
            return moved;
        }
        if (std::holds_alternative<ToMatch>(target)) {
            if (lobby->kind != PartyKind::PARTY or not isAlone) { return error(NotSolo); }
            if (const auto matchId = lobbies->findOpenMatch()) {
                auto moved = changeLobby(tableId, playerId, *matchId);
                notifyFriends(*lobby);
                notifyFriends(*lobbies->find(*matchId));
                return moved;
            }
            // nobody waits for a match: the others come to this table. Nobody is invited to it anymore.
            lobbies->setKind(tableId, PartyKind::MATCH);
            dropInvitesTo(tableId);
            notifyFriends(*lobby);
            return Moved{
                .table = nullptr,
                .kind = PartyKind::MATCH,
                .isClosed = false,
                .playerName = {},
                .subscription = {},
                .avatarVersion = {}};
        }
        if (std::size(lobby->players) == 1) {
            lobbies->clearBots(tableId);
            lobbies->setKind(tableId, PartyKind::PARTY);
            runningPractice.erase(tableId);
            notifyFriends(*lobby);
            return Moved{
                .table = nullptr,
                .kind = PartyKind::PARTY,
                .isClosed = false,
                .playerName = {},
                .subscription = {},
                .avatarVersion = {}};
        }
        // the others stay, so one more table is needed
        if (std::size(tables) >= maxTables) { return error(ServerIsFull); }
        lobbies->unseat(playerId);
        auto table = openTableFor(playerId);
        assert(table);
        notifyFriends(*lobby);
        return Moved{
            .table = std::move(table),
            .kind = PartyKind::PARTY,
            .isClosed = false,
            .playerName = {},
            .subscription = {},
            .avatarVersion = {}};
    }

    // What a player did to their own account: they are its actor
    auto recordOwnEvent(
        const std::string_view kind,
        const PlayerIdView playerId,
        std::string oldValue = {},
        std::string newValue = {},
        const std::int64_t number = 0) -> void
    { store.recordEvent(makeEvent(kind, playerId, playerId, std::move(oldValue), std::move(newValue), number)); }

    // Ask observers to fetch a fresh snapshot. The channel is bounded; polling remains a fallback if it is full.
    auto notifyFriends(const LobbyInfo& lobby) -> void
    {
        auto observers = std::set<PlayerId>{};
        for (const auto& playerId : lobby.players) {
            if (const auto user = userByPlayerId(std::as_const(store), playerId)) {
                for (const auto& id : user->get().friends()) { observers.emplace(id); }
            }
        }
        notifyPlayers(observers);
    }

    // The friends of the player, and the players with a friend request from them or to them, whose lists show them
    auto notifyFriendsOf(const PlayerIdView playerId) -> void
    {
        if (const auto user = userByPlayerId(std::as_const(store), playerId)) {
            notifyPlayers(user->get().friends());
            notifyPlayers(user->get().friend_requests());
        }
        notifyPlayers(store.incomingFriendRequests(playerId));
    }

    // The players who look at the list of their friends get it again
    auto notifyPlayers(const auto& playerIds) -> void
    {
        const auto message = makeMessage(FriendsRequest{}).SerializeAsString();
        for (const auto& id : playerIds) {
            const auto it = friendSubscribers.find(id);
            if (it == std::end(friendSubscribers)) { continue; }
            if (auto ch = it->second.lock()) { ch->try_send(sys::error_code{}, message); }
        }
    }

    auto notifyPlayers(const std::initializer_list<PlayerIdView> playerIds) -> void
    { notifyPlayers(std::vector<PlayerIdView>(playerIds)); }

    // To a player whose client shows the friends, without waiting
    auto sendToSubscriber(const PlayerIdView playerId, const std::string& payload) const -> void
    {
        const auto it = friendSubscribers.find(playerId);
        if (it != std::end(friendSubscribers)) { std::ignore = trySendToOne(it->second.lock(), payload); }
    }

    [[nodiscard]] auto areFriendsOfEachOther(const PlayerIdView playerId, const PlayerIdView friendId) const -> bool
    { return areFriends(store, playerId, friendId) and areFriends(store, friendId, playerId); }

    // Whether the player of the message holds the seat with that session and is a friend of whom it is to
    [[nodiscard]] auto writesToFriend(const TableId tableId, const SessionId sessionId, const auto& message) const
        -> bool
    {
        return holdsSeat(tableId, message.player_id(), sessionId)
            and areFriendsOfEachOther(message.player_id(), message.to_player_id());
    }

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

    [[nodiscard]] auto newSession(const PlayerIdView playerId) -> SessionId
    {
        const auto sessionId = ++lastSessionId;
        sessions.insert_or_assign(PlayerId{playerId}, sessionId);
        return sessionId;
    }

    [[nodiscard]] auto openTable(const TableId tableId) -> TablePtr
    {
        PREF_DD(tableId);
        return tables.emplace(tableId, makeTable(tableId)).first->second;
    }

    auto closeTable(const TableId tableId) -> void
    {
        PREF_DD(tableId);
        dropInvitesTo(tableId);
        runningPractice.erase(tableId);
        lobbies->remove(tableId);
        tables.erase(tableId);
    }

    [[nodiscard]] auto holdsSeat(const TableId tableId, const PlayerIdView playerId, const SessionId sessionId) const
        -> bool
    {
        const auto it = sessions.find(playerId);
        return it != std::end(sessions) and it->second == sessionId and lobbies->findByPlayer(playerId) == tableId;
    }

    // A new table with the player, who has no seat, alone at it. None when the server has as many as it may run.
    [[nodiscard]] auto openTableFor(const PlayerIdView playerId) -> TablePtr
    {
        if (std::size(tables) >= maxTables) { return nullptr; }
        const auto tableId = lobbies->create();
        auto table = openTable(tableId);
        [[maybe_unused]] const auto isSeated = lobbies->seat(tableId, playerId);
        assert(isSeated);
        return table;
    }

    // The player leaves the lobby, which is closed with its last player: returns whether it is
    auto leaveLobby(const TableId tableId, const PlayerIdView playerId) -> bool
    {
        lobbies->unseat(playerId);
        const auto lobby = lobbies->find(tableId);
        if (lobby and not std::empty(lobby->players)) { return false; }
        closeTable(tableId);
        return true;
    }

    // The player goes from a lobby to another one, which has a free seat
    [[nodiscard]] auto changeLobby(const TableId fromId, const PlayerIdView playerId, const TableId toId) -> Moved
    {
        const auto isClosed = leaveLobby(fromId, playerId);
        [[maybe_unused]] const auto isSeated = lobbies->seat(toId, playerId);
        assert(isSeated);
        const auto lobby = lobbies->find(toId);
        assert(lobby);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        return Moved{
            .table = tableById(toId),
            .kind = lobby->kind,
            .isClosed = isClosed,
            .botCount = lobby->botCount,
            .playerName = {},
            .subscription = {},
            .avatarVersion = {}};
    }

    // The party the player was invited to by the one who invited, if they were: the invitation is gone then (from
    // whoever of the party it was)
    auto takeInvite(const PlayerIdView playerId, const PlayerIdView inviterId) -> std::optional<TableId>
    {
        const auto it = invites.find(playerId);
        if (it == std::end(invites)) { return std::nullopt; }
        const auto invitation
            = rng::find_if(it->second, [&](const auto& entry) { return entry.second.contains(inviterId); });
        if (invitation == std::end(it->second)) { return std::nullopt; }
        const auto partyId = invitation->first;
        eraseInvite(playerId, partyId);
        return partyId;
    }

    // The invitation of the player to the party, whoever of it invited
    auto eraseInvite(const PlayerIdView playerId, const TableId partyId) -> void
    {
        const auto it = invites.find(playerId);
        if (it == std::end(invites) or it->second.erase(partyId) == 0) { return; }
        if (std::empty(it->second)) { invites.erase(it); }
        if (const auto byTable = invitesByTable.find(partyId); byTable != std::end(invitesByTable)) {
            byTable->second.erase(PlayerId{playerId});
            if (std::empty(byTable->second)) { invitesByTable.erase(byTable); }
        }
    }

    auto dropInvitesTo(const TableId partyId) -> void
    {
        const auto byTable = invitesByTable.find(partyId);
        if (byTable == std::end(invitesByTable)) { return; }
        for (const auto& playerId : byTable->second) {
            const auto it = invites.find(playerId);
            if (it == std::end(invites)) { continue; }
            it->second.erase(partyId);
            if (std::empty(it->second)) { invites.erase(it); }
        }
        invitesByTable.erase(byTable);
    }

    auto dropInvitesOf(const PlayerIdView playerId) -> void
    {
        const auto it = invites.find(playerId);
        if (it == std::end(invites)) { return; }
        for (const auto& [partyId, _] : it->second) {
            const auto byTable = invitesByTable.find(partyId);
            if (byTable == std::end(invitesByTable)) { continue; }
            byTable->second.erase(PlayerId{playerId});
            if (std::empty(byTable->second)) { invitesByTable.erase(byTable); }
        }
        invites.erase(it);
    }

    auto saveInBackground() -> task<>
    {
        while (store.isDirty and not isStopping) {
            co_await sleepFor(saveDelay, ex);
            if (isStopping) { break; } // the final write is the one of the shutdown
            // The changes are taken here, the writer gets only them: the ones made since the last write, which go to
            // the database in one transaction. The whole data is never written.
            const auto isWritten
                = co_await runOn(writerEx, ex, [path = store.path, db = store.db, write = store.takeChanges()] {
                      return writeStoreChanges(path, *db, *write);
                  });
            store.onWritten();
            ++writes;
            if (not isWritten) { ++failedWrites; }
            lastWrite = nowInSec();
            isLastWriteOk = isWritten;
        }
        isSaving = false;
    }
};

} // namespace pref
