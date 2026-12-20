// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Oleksandr Kozlov

#pragma once

#include "common/live_state_proto.hpp"
#include "server.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>

namespace pref {

// Wire format version of `LiveState`. Bump when a change cannot be read cleanly by older restore logic.
inline constexpr auto LiveStateFormat = std::uint32_t{1};
// Discard snapshots older than 15 minutes so restoring a backup does not resurrect stale tables.
inline constexpr auto LiveStateMaxAgeSec = std::int64_t{15 * 60};

// Explicit inventory of `Table` and `Player` fields intentionally NOT serialized or restored across a restart:
//
// Table:
// - ex, sch, shared: rebuilt on the new server for the table's strand.
// - dealPause, reconnectTimeout, pauseRules, clockRules, oddsSpacing, maxOddsRunning, botSamples: new server settings.
// - dealScope, clockScope, oddsRunning, oddsRunningPeak: new server scopes/counters.
// - turnClock.{serial, since, isHeld, isHeldByReturn, isActing, timer}: serial/timer rebuilt; since set to restore
// `now`;
//   isHeld is for pauses, isHeldByReturn is for restored seats awaiting return; isActing must be false at save time.
// - pause.{opponentsMayResumeAt, runningSince}: stored as durations (`lockout_left_ms`, `played_ms`).
// - dealTimer, dealDelayLeft, isDealDelayed, dealDelayHeld: deal-wait timer is re-armed on restore if betweenDeals.
// - rosterTimer, gameStartTimer, oddsTimer, practiceOfferBootstrapTimer: rebuilt lazily when needed.
// - isClosed, isFrozen: closed tables are never saved; isFrozen is only set during shutdown freeze.
// - isGameStarting, isGameFinishing, offerPublishing, practiceOfferBusy, isAddingBot: in-flight flags; `saveTable`
//   refuses a table that has any of these set.
// - partyReceipts: never saved (promised by the terms of use).
// - spectators: viewers are ephemeral, as their watches in the shared state are; they ask again after the restart.
// - readyRoundId: ready-check state is not restored across a restart.
// - botTurnSerial: bumped/rebuilt on restore; bots restart when humans reconnect.
// - isOddsRunning, pendingOddsDiscard, oddsDiscard, oddsDiscardSerial, oddsJobs, oddsTestResult,
//   oddsTurn, oddsStartedAt, oddsNotBefore, oddsGameId: odds pacing is ephemeral.
// - practiceBootstraps: ephemeral reconnect bootstrap counter.
//
// Player:
// - joinAnnounced: set to true on restore (existing seats are already part of the table).
// - reconnectSnapshotPending: cleared on restore; set when a human reconnects.
// - subscription, avatarVersion: loaded from `GameStore` on restore (never stale snapshot data).
// - sessionId, conn: rebuilt on restore with a fresh session and closed channel.
// - readyCheckState: ready-check state is not restored across a restart.
// - isLeaving: ephemeral disconnect-during-ready-check mark.
// - awaitsReturn: set at restore, cleared in `prepareNewSession`.

// Returns whether a table should be included in a live-state snapshot. A table with a game on is, whatever its
// kind. Without a game: a match isn't (its players search again), and a party is when a human has company, be it
// another human or a bot; a human who sits alone gets a new table at the next login anyway.
[[nodiscard]] auto shouldSaveTable(const Table& table) -> bool;

// Serializes a quiescent table into a `LiveTable`. Refuses tables with in-flight flags set.
[[nodiscard]] auto saveTable(const Table& table, std::uint32_t botCount, std::chrono::steady_clock::time_point now)
    -> std::expected<LiveTable, std::string>;

// Validates a deserialized `LiveTable` before restoring it.
// When `store` is non-null, also checks user existence, bans (against `nowSec`), and `currentSeasonGame`
// for ranked in-progress games.
[[nodiscard]] auto validateLiveTable(const LiveTable& live, GameStore* store = nullptr, std::int64_t nowSec = 0)
    -> std::expected<void, std::string>;

// Restores all serialized fields of a validated `LiveTable` onto `table`, converting durations back
// to `steady_clock` timestamps relative to `now`. Does not touch channels, sessions, timers, or `partyReceipts`.
auto loadTable(Table& table, const LiveTable& live, std::chrono::steady_clock::time_point now) -> void;

} // namespace pref
