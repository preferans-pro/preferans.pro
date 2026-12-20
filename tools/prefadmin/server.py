#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefadmin, the admin web tool of the game: what the players are and do, what the server is now, and every action an
administrator takes.

Two sources: the database of the game (SQLite, only read, one view per request, as Prefbuff reads it: the history of
the players, their sessions, the events of their accounts), and the admin API of the running server (`--admin-port` of
the server, protobuf over HTTP on the loopback, see proto/admin.proto: the live state and every change). Prefadmin never
writes the database: the server holds the data in its memory and writes it, so every change goes through the server.
Without the server Prefadmin shows the history and changes nothing.

An administrator is a user of the game with `users.admin` (the first one is made with `pref-cli add --admin <id>`),
who logs in here with the name and the password of the game: the server checks them and gives a token, which
Prefadmin keeps on its side, in a session of its own (a cookie with a random ID, HttpOnly, SameSite=Strict). Served
publicly behind nginx (https), so: the sessions end, the logins are limited, every POST needs a header of its own and
the origin of the page, and the page has a strict content security policy with a nonce.
"""

from __future__ import annotations

import argparse
import base64
import datetime as dt
import json
import secrets
import sqlite3
import sys
import threading
import time
import urllib.error
import urllib.request
from collections import defaultdict, deque
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, unquote, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import prefdata  # noqa: E402

PREF_PB2: Any = None
ADMIN_PB2: Any = None

SESSION_COOKIE = "prefadmin_session"
CSRF_HEADER = "X-Prefadmin"
DAY = 86_400
MAX_JSON_BYTES = 64 * 1024
# The kinds of the events an administrator makes, for the audit log (see `event_kind` in server/src/game_data.hpp)
ADMIN_EVENT_KINDS = (
    "user-created", "admin", "subscription", "terms-reset", "ban", "unban", "kick", "tokens-revoked",
    "password-reset", "avatar-removed", "friendship", "friend-request-dropped", "message", "game-voided",
    "table-closed", "season-started", "announcement", "maintenance", "stop", "admin-login",
)  # fmt: skip
# The actions of the admin API that a POST of api/action may ask for: the fields of `AdminRequest.action`
ACTIONS = (
    "kick", "ban", "unban", "revoke_tokens", "reset_password", "rename", "remove_avatar", "set_flag",
    "delete_user", "create_user", "notify", "set_friendship", "drop_friend_request", "close_table",
    "void_game", "start_season", "announce", "set_maintenance", "stop",
)  # fmt: skip


def to_json(message: Any) -> dict[str, Any]:
    """A protobuf message as JSON: every field, set or not, enums by their names, 64-bit numbers as numbers."""
    result: dict[str, Any] = {}
    for desc in message.DESCRIPTOR.fields:
        value = getattr(message, desc.name)
        is_repeated = getattr(desc, "is_repeated", None)
        if is_repeated is None:
            is_repeated = desc.label == desc.LABEL_REPEATED
        if is_repeated:
            result[desc.name] = [_field_json(desc, item) for item in value]
        elif desc.type == desc.TYPE_MESSAGE and not message.HasField(desc.name):
            result[desc.name] = None
        else:
            result[desc.name] = _field_json(desc, value)
    return result


def _field_json(desc: Any, value: Any) -> Any:
    if desc.type == desc.TYPE_MESSAGE:
        return to_json(value)
    if desc.type == desc.TYPE_ENUM:
        named = desc.enum_type.values_by_number.get(value)
        return named.name if named is not None else value
    if desc.type == desc.TYPE_BYTES:
        return base64.b64encode(value).decode("ascii")
    return value


class GameServer:
    """The admin API of the running game server: None for an answer when it can't be reached."""

    def __init__(self, address: str | None, timeout: float = 15.0) -> None:
        self.url = f"http://{address}/admin" if address else None
        self.timeout = timeout

    def call(self, request: Any) -> Any | None:
        if self.url is None:
            return None
        http_request = urllib.request.Request(
            self.url,
            data=request.SerializeToString(),
            method="POST",
            headers={"Content-Type": "application/x-protobuf"},
        )
        try:
            with urllib.request.urlopen(http_request, timeout=self.timeout) as response:
                answer = ADMIN_PB2.AdminResponse()
                answer.ParseFromString(response.read())
                return answer
        except (urllib.error.URLError, OSError, ValueError):
            return None


@dataclass
class Session:
    player_id: str
    player_name: str
    token: str  # of the game, as its client keeps it: the admin API checks it at every request
    created: float
    last_used: float


@dataclass
class Sessions:
    """The sessions of the administrators, in the memory of Prefadmin: they end after `idle` seconds unused, or `max`
    seconds after the login, and with a restart of Prefadmin."""

    idle: float
    max_age: float
    clock: Any = time.monotonic
    _sessions: dict[str, Session] = field(default_factory=dict)
    _lock: threading.Lock = field(default_factory=threading.Lock)

    def create(self, player_id: str, player_name: str, token: str) -> str:
        session_id = secrets.token_urlsafe(32)
        now = self.clock()
        with self._lock:
            self._sessions[session_id] = Session(player_id, player_name, token, now, now)
        return session_id

    def get(self, session_id: str) -> Session | None:
        now = self.clock()
        with self._lock:
            session = self._sessions.get(session_id)
            if session is None:
                return None
            if now - session.last_used > self.idle or now - session.created > self.max_age:
                del self._sessions[session_id]
                return None
            session.last_used = now
            return session

    def drop(self, session_id: str) -> Session | None:
        with self._lock:
            return self._sessions.pop(session_id, None)


@dataclass
class LoginLimiter:
    """At most `failures` failed logins in `window` seconds per client address and per name: then 429"""

    failures: int = 5
    window: float = 900.0
    clock: Any = time.monotonic
    _failed: dict[str, deque[float]] = field(default_factory=lambda: defaultdict(deque))
    _lock: threading.Lock = field(default_factory=threading.Lock)

    def _recent(self, key: str, now: float) -> deque[float]:
        times = self._failed[key]
        while times and now - times[0] > self.window:
            times.popleft()
        return times

    def is_blocked(self, *keys: str) -> bool:
        now = self.clock()
        with self._lock:
            return any(len(self._recent(key, now)) >= self.failures for key in keys)

    def fail(self, *keys: str) -> None:
        now = self.clock()
        with self._lock:
            for key in keys:
                self._recent(key, now).append(now)


def _day(time_of_data: int) -> str:
    return dt.datetime.fromtimestamp(time_of_data, dt.UTC).strftime("%Y-%m-%d")


class AdminDatabase(prefdata.DataView):
    """What a request of Prefadmin reads, see `prefdata.DataView`: a database of version 6 at least (the server
    upgrades the file at its start). Only read."""

    def is_admin(self, player_id: str, now: int) -> bool:
        row = self.db.execute(
            "SELECT admin, banned, banned_until FROM users WHERE player_id = ?", (player_id,)
        ).fetchone()
        return bool(row and row[0] and not (row[1] and (row[2] == 0 or row[2] > now)))

    def has_token(self, player_id: str, token: str) -> bool:
        token_hash = prefdata.hash_auth_token(token)
        return token_hash is not None and self.db.execute(
            "SELECT 1 FROM auth_tokens WHERE player_id = ? AND token = ?", (player_id, token_hash)
        ).fetchone() is not None

    def last_server_start(self) -> int:
        """When the server started last, 0 when not known: a session open before it ended by then at the latest"""
        row = self.db.execute("SELECT max(time) FROM events WHERE kind = 'server-start'").fetchone()
        return row[0] or 0

    def _current_games(self) -> tuple[int, int]:
        return self.seasons()[-1]["games"]

    def _leagues(self) -> dict[str, tuple[str | None, int]]:
        """The badge of every player who has one: the league of the latest finished season, the seasons won."""
        awards = prefdata.finished_seasons(self)["awards"]
        return {pid: (prefdata.latest_league(items), prefdata.champion_titles(items)) for pid, items in awards.items()}

    def overview(self, now: int) -> dict[str, Any]:
        users, admins, subscriptions, banned = self.db.execute(
            "SELECT count(*), coalesce(sum(admin), 0), coalesce(sum(subscription), 0), "
            "coalesce(sum(banned = 1 AND (banned_until = 0 OR banned_until > ?)), 0) FROM users",
            (now,),
        ).fetchone()
        windows = {"day": DAY, "week": 7 * DAY, "month": 30 * DAY}
        result: dict[str, Any] = {
            "now": now,
            "users": users,
            "admins": admins,
            "subscriptions": subscriptions,
            "banned": banned,
            "sign_ups": {},
            "active": {},
            "games": {},
            "practice_games": {},
            "logins": {},
        }
        for name, seconds in windows.items():
            since = now - seconds
            result["sign_ups"][name] = self.db.execute(
                "SELECT count(*) FROM users WHERE created >= ?", (since,)
            ).fetchone()[0]
            active, logins = self.db.execute(
                "SELECT count(DISTINCT player_id), count(*) FROM logins WHERE started >= ?", (since,)
            ).fetchone()
            result["active"][name] = active
            result["logins"][name] = logins
            result["games"][name], result["practice_games"][name] = self.db.execute(
                f"SELECT count(DISTINCT game_id) FILTER (WHERE {prefdata.RANKED_GAME}), "
                f"count(DISTINCT game_id) FILTER (WHERE {prefdata.PRACTICE_GAME}) FROM user_games WHERE timestamp >= ?",
                (since,),
            ).fetchone()
        result["events"] = self.events(limit=40)
        result["season"] = self.seasons()[-1]["id"]
        return result

    def events(
        self,
        limit: int = 100,
        before: int | None = None,
        player_id: str | None = None,
        actor_id: str | None = None,
        kind: str | None = None,
        audit: bool = False,
    ) -> list[dict[str, Any]]:
        """The latest events, newest first, of whom (`player_id`), by whom (`actor_id`), of a kind; `audit`: only what
        the administrators did"""
        where = ["1"]
        params: list[Any] = []
        if before is not None:
            where.append("e.id < ?")
            params.append(before)
        if player_id is not None:
            where.append("e.player_id = ?")
            params.append(player_id)
        if actor_id is not None:
            where.append("e.actor_id = ?")
            params.append(actor_id)
        if kind:
            where.append("e.kind = ?")
            params.append(kind)
        if audit:
            where.append(
                f"(e.kind IN ({', '.join('?' * len(ADMIN_EVENT_KINDS))}) "
                "OR (e.actor_id <> '' AND e.actor_id <> e.player_id))"
            )
            params.extend(ADMIN_EVENT_KINDS)
        rows = self.db.execute(
            "SELECT e.id, e.time, e.kind, e.player_id, e.actor_id, e.old_value, e.new_value, e.number, "
            "p.player_name, a.player_name FROM events e "
            "LEFT JOIN users p ON p.player_id = e.player_id LEFT JOIN users a ON a.player_id = e.actor_id "
            f"WHERE {' AND '.join(where)} ORDER BY e.id DESC LIMIT ?",
            (*params, limit),
        )
        return [
            {
                "id": event_id,
                "time": time_of_event,
                "kind": event_kind,
                "player_id": pid,
                "actor_id": actor,
                "old_value": old_value,
                "new_value": new_value,
                "number": number,
                "player_name": player_name,
                "actor_name": actor_name,
            }
            for (
                event_id, time_of_event, event_kind, pid, actor, old_value, new_value, number, player_name, actor_name
            ) in rows
        ]

    def players(self, now: int) -> list[dict[str, Any]]:
        """Every user with what is known of them, in the order they were made"""
        first, last = self._current_games()
        in_season = f"{prefdata.RANKED_GAME} AND game_id >= ?1 AND game_id < ?2"
        games = {
            pid: (total, practice, season, mmr, latest)
            for pid, total, practice, season, mmr, latest in self.db.execute(
                f"SELECT player_id, sum({prefdata.RANKED_GAME}), sum({prefdata.PRACTICE_GAME}), sum({in_season}), "
                f"coalesce(sum(mmr) FILTER (WHERE {in_season}), 0), max(timestamp) FROM user_games GROUP BY player_id",
                (first, last),
            )
        }
        friends = dict(self.db.execute("SELECT player_id, count(*) FROM friends GROUP BY player_id"))
        sent = dict(self.db.execute("SELECT player_id, count(*) FROM friend_requests GROUP BY player_id"))
        got = dict(self.db.execute("SELECT to_id, count(*) FROM friend_requests GROUP BY to_id"))
        logins = {
            pid: (count, seconds)
            for pid, count, seconds in self.db.execute(
                "SELECT player_id, count(*), coalesce(sum(max(duration, 0)), 0) FROM logins GROUP BY player_id"
            )
        }
        leagues = self._leagues()
        result = []
        for row in self.db.execute(
            "SELECT u.player_id, u.player_name, u.created, u.last_seen, u.admin, u.banned, u.banned_until, "
            "u.ban_reason, u.subscription, u.terms_accepted, coalesce(a.version, 0) "
            "FROM users u LEFT JOIN avatars a ON a.player_id = u.player_id ORDER BY u.id"
        ):
            pid, name, created, last_seen, admin, banned, until, reason, subscription, terms, avatar = row
            total, practice, season, mmr, latest_game = games.get(pid, (0, 0, 0, 0, None))
            login_count, seconds = logins.get(pid, (0, 0))
            result.append(
                {
                    "player_id": pid,
                    "player_name": name,
                    "created": created,
                    "last_seen": max(last_seen or 0, latest_game or 0),
                    "admin": bool(admin),
                    "banned": bool(banned and (until == 0 or until > now)),
                    "banned_until": until if banned else 0,
                    "ban_reason": reason if banned else "",
                    "subscription": bool(subscription),
                    "terms_accepted": bool(terms),
                    "avatar_version": avatar,
                    "games": total,
                    "practice_games": practice,
                    "season_games": season,
                    "season_mmr": mmr,
                    "league": leagues.get(pid, (None, 0))[0],
                    "champion_titles": leagues.get(pid, (None, 0))[1],
                    "friends": friends.get(pid, 0),
                    "requests_sent": sent.get(pid, 0),
                    "requests_received": got.get(pid, 0),
                    "logins": login_count,
                    "seconds_online": seconds,
                }
            )
        return result

    def player(self, player_id: str, now: int) -> dict[str, Any] | None:
        """All that is known of a player, for their page"""
        players = {p["player_id"]: p for p in self.players(now)}
        profile = players.get(player_id)
        if profile is None:
            return None
        seasons = self.seasons()
        current = seasons[-1]
        standings = self.season_standings(current)
        place = next((row["place"] for row in standings if row["player_id"] == player_id), None)
        live = prefdata.season_leagues(standings).get(player_id)  # the league if the season ended now
        awards = prefdata.finished_seasons(self)["awards"].get(player_id, [])
        server_start = self.last_server_start()
        sessions = []
        for login_id, started, duration, how, client, version in self.db.execute(
            "SELECT id, started, duration, kind, client, client_version FROM logins WHERE player_id = ? "
            "ORDER BY id DESC LIMIT 300",
            (player_id,),
        ):
            # a session the server didn't see the end of: on, or ended when the server stopped
            is_open = duration < 0 and started >= server_start
            sessions.append(
                {
                    "id": login_id,
                    "started": started,
                    "duration": duration if duration >= 0 else (now - started if is_open else None),
                    "is_open": is_open,
                    "kind": how,
                    "client": client,
                    "client_version": version,
                }
            )
        # Limit each kind separately so practice never shortens the ranked game list.
        games = [
            {
                "id": game_id,
                "practice": practice,
                "season": None if practice else prefdata.season_id_by_game_id(seasons, game_id),
                "timestamp": timestamp,
                "duration": duration,
                "pool": pool,
                "dump": dump,
                "whists": whists,
                "mmr": mmr,
            }
            for practice, condition in ((False, prefdata.RANKED_GAME), (True, prefdata.PRACTICE_GAME))
            for game_id, timestamp, duration, pool, dump, whists, mmr in self.db.execute(
                "SELECT game_id, timestamp, duration, pool, dump, whists, mmr FROM user_games WHERE player_id = ? "
                f"AND {condition} ORDER BY game_id DESC LIMIT 2000",
                (player_id,),
            )
        ]
        games.sort(key=lambda g: g["id"], reverse=True)
        relations = {
            "friends": [r[0] for r in self.db.execute("SELECT friend_id FROM friends WHERE player_id = ?", (player_id,))],
            "requests_sent": [
                r[0] for r in self.db.execute("SELECT to_id FROM friend_requests WHERE player_id = ?", (player_id,))
            ],
            "requests_received": [
                r[0] for r in self.db.execute("SELECT player_id FROM friend_requests WHERE to_id = ?", (player_id,))
            ],
        }
        co_players = [
            {"player_id": pid, "games": count, "practice_games": practice, "their_mmr": mmr}
            for pid, count, practice, mmr in self.db.execute(
                f"SELECT o.player_id, sum(g.{prefdata.RANKED_GAME}), sum(g.{prefdata.PRACTICE_GAME}), "
                f"coalesce(sum(o.mmr) FILTER (WHERE g.{prefdata.RANKED_GAME}), 0) FROM user_games g "
                "JOIN user_games o ON o.game_id = g.game_id AND o.player_id <> g.player_id "
                "WHERE g.player_id = ? GROUP BY o.player_id ORDER BY count(*) DESC LIMIT 20",
                (player_id,),
            )
        ]
        named = set(sum(relations.values(), [])) | {p["player_id"] for p in co_players}
        names = self.user_names(named)
        # when they play: the starts of the sessions and of the games, by the weekday and the hour; and by the day
        heatmap = [[0] * 24 for _ in range(7)]
        calendar: dict[str, dict[str, int]] = defaultdict(
            lambda: {"logins": 0, "games": 0, "practice_games": 0, "seconds": 0}
        )
        year_ago = now - 371 * DAY
        for started, duration in self.db.execute(
            "SELECT started, duration FROM logins WHERE player_id = ? AND started >= ?", (player_id, year_ago)
        ):
            moment = dt.datetime.fromtimestamp(started, dt.UTC)
            heatmap[moment.weekday()][moment.hour] += 1
            day = calendar[moment.strftime("%Y-%m-%d")]
            day["logins"] += 1
            day["seconds"] += max(duration, 0)
        for game in games:
            if game["timestamp"] >= year_ago:
                calendar[_day(game["timestamp"])]["practice_games" if game["practice"] else "games"] += 1
        # Use the full history for cumulative MMR. Only ranked MMR resets at a season boundary.
        mmr_series: dict[int, list[list[int]]] = defaultdict(list)
        practice_mmr_series: list[list[int]] = []
        for game_id, timestamp, mmr, practice in self.db.execute(
            f"SELECT game_id, timestamp, mmr, {prefdata.PRACTICE_GAME} FROM user_games "
            "WHERE player_id = ? ORDER BY game_id",
            (player_id,),
        ):
            series = practice_mmr_series if practice else mmr_series[prefdata.season_id_by_game_id(seasons, game_id)]
            series.append([game_id, (series[-1][1] if series else 0) + mmr, timestamp])
        events = self.events(limit=300, player_id=player_id)
        acted = self.events(limit=200, actor_id=player_id, audit=True) if profile["admin"] else []
        return {
            "profile": profile,
            "season": current["id"],
            "season_place": place,
            "season_players": len(standings),
            "season_league": live["league"] if live else None,
            "season_ranked_place": live["place"] if live else None,
            "season_ranked": live["ranked"] if live else None,
            "awards": awards,
            "sessions": sessions,
            "games": games,
            "relations": {key: [{"player_id": pid, "player_name": names.get(pid)} for pid in ids]
                          for key, ids in relations.items()},
            "co_players": [{**p, "player_name": names.get(p["player_id"])} for p in co_players],
            "heatmap": heatmap,
            "calendar": dict(calendar),
            "mmr_series": {str(season): series for season, series in mmr_series.items()},
            "practice_mmr_series": practice_mmr_series,
            "events": events,
            "acted": acted,
        }  # fmt: skip

    def analytics(self, now: int, days: int = 90) -> dict[str, Any]:
        """The players over time: who comes, who stays, when, with what, for how long"""
        since = now - days * DAY
        today = now // DAY
        first_day = today - days + 1
        day_names = [_day(d * DAY) for d in range(first_day, today + 1)]
        sign_ups = dict(self.db.execute(
            "SELECT created / 86400, count(*) FROM users WHERE created >= ? GROUP BY 1", (since,)
        ))  # fmt: skip
        users_before = self.db.execute(
            "SELECT count(*) FROM users WHERE created < ?", (first_day * DAY,)
        ).fetchone()[0]
        # who was active which day, a month before the first one too, for the rolling counts
        active_days: dict[int, set[str]] = defaultdict(set)
        for day, pid in self.db.execute(
            "SELECT DISTINCT started / 86400, player_id FROM logins WHERE started >= ?", (since - 30 * DAY,)
        ):
            active_days[day].add(pid)
        # A practice game has one or two human rows. Give each game the same weight in the average.
        games_by_day = {
            (day, practice): (count, avg)
            for day, practice, count, avg in self.db.execute(
                "SELECT day, practice, count(*), avg(duration) FROM ("
                f"SELECT timestamp / 86400 AS day, {prefdata.PRACTICE_GAME} AS practice, max(duration) AS duration "
                "FROM user_games WHERE timestamp >= ? GROUP BY day, practice, game_id) GROUP BY day, practice",
                (since,),
            )
        }
        series = []
        total = users_before
        for index, day in enumerate(range(first_day, today + 1)):
            total += sign_ups.get(day, 0)
            week = set().union(*(active_days.get(d, set()) for d in range(day - 6, day + 1)))
            month = set().union(*(active_days.get(d, set()) for d in range(day - 29, day + 1)))
            count, avg = games_by_day.get((day, False), (0, 0))
            practice_count, practice_avg = games_by_day.get((day, True), (0, 0))
            series.append(
                {
                    "day": day_names[index],
                    "sign_ups": sign_ups.get(day, 0),
                    "users": total,
                    "dau": len(active_days.get(day, set())),
                    "wau": len(week),
                    "mau": len(month),
                    "games": count,
                    "game_minutes": round((avg or 0) / 60, 1),
                    "practice_games": practice_count,
                    "practice_game_minutes": round((practice_avg or 0) / 60, 1),
                }
            )
        # weekly cohorts of the sign-ups of 12 weeks, and the share of them seen in each week after
        cohort_weeks = 12
        cohort_start = (today - cohort_weeks * 7 + 1) * DAY
        cohorts: dict[int, set[str]] = defaultdict(set)
        created_of = {}
        for pid, created in self.db.execute("SELECT player_id, created FROM users WHERE created >= ?", (cohort_start,)):
            week = (created - cohort_start) // (7 * DAY)
            cohorts[week].add(pid)
            created_of[pid] = week
        seen: dict[int, set[str]] = defaultdict(set)
        if created_of:
            for pid, started in self.db.execute(
                "SELECT player_id, started FROM logins WHERE started >= ?", (cohort_start,)
            ):
                if pid in created_of:
                    week_after = (started - cohort_start) // (7 * DAY) - created_of[pid]
                    if week_after >= 0:
                        seen[(created_of[pid], week_after)].add(pid)  # type: ignore[index]
        retention = []
        for week in range(cohort_weeks):
            size = len(cohorts.get(week, set()))
            weeks_left = cohort_weeks - week
            retention.append(
                {
                    "week": _day(cohort_start + week * 7 * DAY),
                    "size": size,
                    "kept": [
                        round(len(seen.get((week, k), set())) / size, 3) if size else None  # type: ignore[call-overload]
                        for k in range(weeks_left)
                    ],
                }
            )
        # the sessions of a month: how long, when (in the average of concurrent players by the hour of the day), with
        # what client
        month_ago = now - 30 * DAY
        bounds = [60, 300, 900, 1800, 3600, 7200, 14400]
        lengths = [0] * (len(bounds) + 1)
        by_hour = [0.0] * 24
        heatmap = [[0] * 24 for _ in range(7)]
        top: dict[str, int] = defaultdict(int)
        for pid, started, duration in self.db.execute(
            "SELECT player_id, started, duration FROM logins WHERE started >= ?", (month_ago,)
        ):
            moment = dt.datetime.fromtimestamp(started, dt.UTC)
            heatmap[moment.weekday()][moment.hour] += 1
            if duration < 0:
                continue
            lengths[next((i for i, bound in enumerate(bounds) if duration < bound), len(bounds))] += 1
            top[pid] += duration
            # the seconds of the session, by the hours they were in
            at, end = started, started + duration
            while at < end:
                hour_end = (at // 3600 + 1) * 3600
                by_hour[(at // 3600) % 24] += min(end, hour_end) - at
                at = hour_end
        clients = [
            {"client": client, "logins": logins, "players": players}
            for client, logins, players in self.db.execute(
                "SELECT client, count(*), count(DISTINCT player_id) FROM logins WHERE started >= ? GROUP BY client "
                "ORDER BY 2 DESC",
                (month_ago,),
            )
        ]
        versions = [
            {"version": version, "client": client, "players": players}
            for version, client, players in self.db.execute(
                "SELECT client_version, client, count(DISTINCT player_id) FROM logins WHERE started >= ? "
                "GROUP BY client_version, client ORDER BY 3 DESC LIMIT 15",
                (month_ago,),
            )
        ]
        kinds = dict(self.db.execute(
            "SELECT kind, count(*) FROM logins WHERE started >= ? GROUP BY kind", (month_ago,)
        ))  # fmt: skip
        # who has gone quiet: active in the two months before the last two weeks, not since
        before = {pid for (pid,) in self.db.execute(
            "SELECT DISTINCT player_id FROM logins WHERE started >= ? AND started < ?", (now - 60 * DAY, now - 14 * DAY)
        )}  # fmt: skip
        recent = {pid for (pid,) in self.db.execute(
            "SELECT DISTINCT player_id FROM logins WHERE started >= ?", (now - 14 * DAY,)
        )}  # fmt: skip
        churned = sorted(before - recent)
        names = self.user_names(churned[:200] + sorted(top, key=top.get, reverse=True)[:10])  # type: ignore[arg-type]
        friends_counts = [count for (count,) in self.db.execute(
            "SELECT count(f.friend_id) FROM users u LEFT JOIN friends f ON f.player_id = u.player_id GROUP BY u.player_id"
        )]  # fmt: skip
        return {
            "days": series,
            "retention": retention,
            "session_lengths": {"bounds": bounds, "counts": lengths},
            "concurrency_by_hour": [round(seconds / (30 * 3600), 2) for seconds in by_hour],
            "heatmap": heatmap,
            "clients": clients,
            "versions": versions,
            "login_kinds": kinds,
            "churn": {
                "count": len(churned),
                "of": len(before),
                "players": [{"player_id": pid, "player_name": names.get(pid)} for pid in churned[:30]],
            },
            "top_online": [
                {"player_id": pid, "player_name": names.get(pid), "seconds": seconds}
                for pid, seconds in sorted(top.items(), key=lambda item: -item[1])[:10]
            ],
            "friends": {
                "average": round(sum(friends_counts) / len(friends_counts), 2) if friends_counts else 0,
                "isolated": sum(1 for count in friends_counts if count == 0),
                "most": max(friends_counts, default=0),
            },
        }

    def moderation(self, now: int, query: dict[str, list[str]]) -> dict[str, Any]:
        def value(name: str) -> str | None:
            return (query.get(name) or [None])[0] or None

        bans = [
            {"player_id": pid, "player_name": name, "banned_until": until, "ban_reason": reason}
            for pid, name, until, reason in self.db.execute(
                "SELECT player_id, player_name, banned_until, ban_reason FROM users "
                "WHERE banned = 1 AND (banned_until = 0 OR banned_until > ?) ORDER BY banned_until",
                (now,),
            )
        ]
        latest_ban = {
            pid: (time_of_ban, actor)
            for pid, time_of_ban, actor in self.db.execute(
                "SELECT player_id, max(time), actor_id FROM events WHERE kind = 'ban' GROUP BY player_id"
            )
        }
        actor_names = self.user_names(actor for _, actor in latest_ban.values())
        for ban in bans:
            time_of_ban, actor = latest_ban.get(ban["player_id"], (None, None))
            ban["since"] = time_of_ban
            ban["actor_name"] = actor_names.get(actor) if actor else None
        before = value("before")
        audit = self.events(
            limit=100,
            before=int(before) if before and before.isdigit() else None,
            actor_id=value("actor"),
            player_id=value("player"),
            kind=value("kind"),
            audit=True,
        )
        avatars = [
            {"player_id": pid, "player_name": name, "avatar_version": version}
            for pid, name, version in self.db.execute(
                "SELECT a.player_id, u.player_name, a.version FROM avatars a JOIN users u ON u.player_id = a.player_id "
                "ORDER BY a.version DESC LIMIT 60"
            )
        ]
        renames = self.events(limit=50, kind="rename")
        return {"bans": bans, "audit": audit, "avatars": avatars, "renames": renames}

    def seasons_overview(self) -> list[dict[str, Any]]:
        finished = prefdata.finished_seasons(self)
        result = []
        for season in self.seasons():
            started, ended = self.season_dates(season) if season["current"] else finished["dates"][season["id"]]
            standings = self.season_standings(season)
            # of the current season, the league the player would get if it ended now
            leagues = prefdata.season_leagues(standings)
            result.append(
                {
                    "id": season["id"],
                    "current": season["current"],
                    "first_game_id": season["first_game_id"],
                    "started": started,
                    "ended": ended,
                    "players": len(standings),
                    "games": self.db.execute(
                        "SELECT count(DISTINCT game_id) FROM user_games WHERE game_id >= ? AND game_id < ? "
                        f"AND {prefdata.RANKED_GAME}",
                        season["games"],
                    ).fetchone()[0],
                    "standings": [
                        {**row, "league": leagues.get(row["player_id"], {}).get("league")}
                        for row in standings[:25]
                    ],
                }
            )
        return result

    def database_info(self, data_path: Path) -> dict[str, Any]:
        tables = [
            name for (name,) in self.db.execute("SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name")
        ]
        return {
            "path": str(data_path),
            "version": self.version(),
            "bytes": data_path.stat().st_size if data_path.exists() else 0,
            "wal_bytes": prefdata.wal_path(data_path).stat().st_size if prefdata.wal_path(data_path).exists() else 0,
            "rows": {name: self.db.execute(f'SELECT count(*) FROM "{name}"').fetchone()[0] for name in tables},
        }

    def avatar(self, player_id: str) -> bytes | None:
        row = self.db.execute("SELECT image FROM avatars WHERE player_id = ?", (player_id,)).fetchone()
        return bytes(row[0]) if row else None


@dataclass
class Config:
    data_path: Path
    game: GameServer
    sessions: Sessions
    limiter: LoginLimiter
    backup_dir: Path
    secure_cookies: bool = False
    trusted_proxy: bool = True  # X-Real-IP of a client on the loopback (nginx) is the address of the client
    game_port: int | None = None
    prefbuff_port: int | None = None


def _fill(message: Any, params: dict[str, Any]) -> None:
    """The fields of the message from JSON: by their types, enums by their names, a message by its own fields"""
    for name, value in params.items():
        desc = message.DESCRIPTOR.fields_by_name.get(name)
        if desc is None:
            raise ValueError(f"unknown field {name}")
        if desc.type == desc.TYPE_ENUM:
            number = desc.enum_type.values_by_name.get(str(value))
            if number is None:
                raise ValueError(f"unknown value {value} of {name}")
            setattr(message, name, number.number)
        elif desc.type == desc.TYPE_BOOL:
            setattr(message, name, bool(value))
        elif desc.type in (desc.TYPE_INT32, desc.TYPE_INT64, desc.TYPE_UINT64, desc.TYPE_UINT32):
            setattr(message, name, int(value))
        elif desc.type == desc.TYPE_STRING:
            setattr(message, name, str(value))
        elif desc.type == desc.TYPE_MESSAGE and isinstance(value, dict):
            nested = getattr(message, name)
            nested.SetInParent()
            _fill(nested, value)
        else:
            raise ValueError(f"field {name} isn't of a type that can be filled")


# What the errors of the admin API are, as HTTP
ERROR_STATUS = {
    "ADMIN_OK": 200,
    "ADMIN_UNAUTHORIZED": 401,
    "ADMIN_BAD_REQUEST": 400,
    "ADMIN_NOT_FOUND": 404,
    "ADMIN_INVALID_NAME": 400,
    "ADMIN_INVALID_PASSWORD": 400,
}


def make_handler(config: Config):
    page_path = Path(__file__).with_name("index.html")
    fonts_dir = prefdata.ROOT / "client" / "resources" / "fonts"
    favicon = prefdata.ROOT / "tools" / "prefbuff" / "cards" / "favicon.ico"
    web_dir = prefdata.ROOT / "client" / "web"

    class Handler(BaseHTTPRequestHandler):
        server_version = "Prefadmin"
        sys_version = ""

        def log_message(self, *_: Any) -> None:
            return

        # The headers of every answer: nothing of it is framed, sniffed or cached, nothing leaks where it came from
        def _headers(self, api: bool = True, extra: dict[str, str] | None = None) -> dict[str, str]:
            headers = {
                "X-Content-Type-Options": "nosniff",
                "X-Frame-Options": "DENY",
                "Referrer-Policy": "no-referrer",
            }
            if api:
                headers["Cache-Control"] = "no-store"
            headers.update(extra or {})
            return headers

        def _json(self, payload: Any, status: int = 200, extra: dict[str, str] | None = None) -> None:
            prefdata.json_response(self, payload, status, headers=self._headers(extra=extra))

        def _error(self, status: int, message: str, **more: Any) -> None:
            self._json({"error": message, **more}, status)

        def _client_address(self) -> str:
            peer = self.client_address[0]
            real = self.headers.get("X-Real-IP", "")
            return real if config.trusted_proxy and peer in ("127.0.0.1", "::1") and real else peer

        def _is_https(self) -> bool:
            return config.secure_cookies or self.headers.get("X-Forwarded-Proto", "") == "https"

        def _cookie(self, value: str, max_age: int) -> str:
            secure = "; Secure" if self._is_https() else ""
            return f"{SESSION_COOKIE}={value}; HttpOnly; SameSite=Strict; Max-Age={max_age}{secure}"

        def _session_id(self) -> str:
            return prefdata.cookie(self.headers.get("Cookie", ""), SESSION_COOKIE)

        def _open(self) -> AdminDatabase | None:
            db = prefdata.open_database(config.data_path)
            if db is None:
                return None
            view = AdminDatabase(db)
            if view.version() < 6:
                view.close()
                raise RuntimeError("the database is older than version 6: start the game server once to upgrade it")
            return view

        def _authorize(self, view: AdminDatabase | None) -> Session | None:
            """The session of the administrator, checked again with the data: still an administrator, not banned,
            the token still theirs. Sends 401 and returns None otherwise."""
            session_id = self._session_id()
            session = config.sessions.get(session_id) if session_id else None
            if session is None:
                self._error(401, "log in")
                return None
            now = prefdata.data_now()
            is_valid = (
                view is not None
                and view.is_admin(session.player_id, now)
                and view.has_token(session.player_id, session.token)
            )
            # The server writes what changes a second later: a new administrator, or a token just given, isn't in the
            # database yet. The server, whose memory has it, decides then; without it, nobody gets in.
            if not is_valid:
                is_valid = self._is_token_live(session)
            if not is_valid:
                config.sessions.drop(session_id)
                self._error(401, "the session has ended")
                return None
            return session

        def _is_token_live(self, session: Session) -> bool:
            request = self._admin_request(session)
            request.who_am_i.SetInParent()
            answer = config.game.call(request)
            return answer is not None and answer.error == ADMIN_PB2.ADMIN_OK

        @staticmethod
        def _admin_request(session: Session) -> Any:
            request = ADMIN_PB2.AdminRequest()
            request.player_id = session.player_id
            request.auth_token = session.token
            return request

        def _answer(self, answer: Any | None) -> None:
            """What the server answered, as JSON; 503 when it can't be reached"""
            if answer is None:
                self._error(503, "the game server can't be reached", offline=True)
                return
            error = ADMIN_PB2.AdminError.Name(answer.error)
            which = answer.WhichOneof("result")
            payload = {
                "error": None if error == "ADMIN_OK" else error,
                "detail": answer.detail,
                "result": to_json(getattr(answer, which)) if which else None,
            }
            self._json(payload, ERROR_STATUS.get(error, 409))

        def _read_json(self) -> dict[str, Any] | None:
            length = int(self.headers.get("Content-Length") or 0)
            if length > MAX_JSON_BYTES:
                self._error(413, "too large")
                return None
            try:
                payload = json.loads(self.rfile.read(length).decode("utf-8") or "{}") if length else {}
            except (ValueError, UnicodeDecodeError):
                self._error(400, "invalid JSON")
                return None
            if not isinstance(payload, dict):
                self._error(400, "not an object")
                return None
            return payload

        def _is_same_origin(self) -> bool:
            """A POST of the page itself: with the header a form of another site can't send, from the origin of the
            page when the browser tells it"""
            if self.headers.get(CSRF_HEADER) != "1":
                return False
            origin = self.headers.get("Origin")
            if not origin:
                return True
            host = self.headers.get("X-Forwarded-Host") or self.headers.get("Host") or ""
            return urlparse(origin).netloc == host

        def _page(self) -> None:
            nonce = secrets.token_urlsafe(18)
            html = page_path.read_text(encoding="utf-8").replace("{{NONCE}}", nonce)
            html = html.replace("{{GAME_HREF}}", prefdata.sidebar_href(self, "/", config.game_port))
            html = html.replace("{{PREFBUFF_HREF}}", prefdata.sidebar_href(self, "/prefbuff/", config.prefbuff_port))
            # Keep the shared stylesheet under the same nonce as the rest of the page's CSS.
            html = html.replace("{{LOGO_CSS}}", (web_dir / "preferans-logo.css").read_text(encoding="utf-8"))
            csp = (
                "default-src 'none'; "
                f"script-src 'nonce-{nonce}'; "
                f"style-src-elem 'nonce-{nonce}'; style-src-attr 'unsafe-inline'; "
                "img-src 'self' data:; font-src 'self'; connect-src 'self'; "
                "base-uri 'none'; form-action 'none'; frame-ancestors 'none'"
            )
            prefdata.safe_write(
                self,
                200,
                "text/html; charset=utf-8",
                html.encode("utf-8"),
                headers=self._headers(api=True, extra={"Content-Security-Policy": csp}),
            )

        def do_GET(self) -> None:  # noqa: N802
            parsed = urlparse(self.path)
            path = unquote(parsed.path).lstrip("/")
            if path in ("", "index.html"):
                self._page()
                return
            if path == "preferans-logo.woff2":
                prefdata.binary_response(
                    self, (web_dir / path).read_bytes(), "font/woff2", headers=self._headers(api=False)
                )
                return
            if path == "favicon.ico":
                if favicon.is_file():
                    prefdata.binary_response(self, favicon.read_bytes(), "image/x-icon", headers=self._headers(api=False))
                else:
                    prefdata.text_response(self, "Not found", 404)
                return
            if path.startswith("assets/fonts/"):
                font = prefdata.file_in(fonts_dir, path.rsplit("/", 1)[-1], ".ttf")
                if font is None:
                    prefdata.text_response(self, "Not found", 404)
                else:
                    prefdata.binary_response(self, font.read_bytes(), "font/ttf", headers=self._headers(api=False))
                return
            if path == "api/health":
                self._json({"ok": True})
                return
            if not path.startswith("api/"):
                prefdata.text_response(self, "Not found", 404, headers=self._headers())
                return
            try:
                view = self._open()
            except RuntimeError as error:
                self._error(503, str(error))
                return
            try:
                session = self._authorize(view)
                if session is not None:
                    self._get_api(view, session, path[len("api/"):], parse_qs(parsed.query))
            finally:
                if view is not None:
                    view.close()

        def _get_api(self, view: AdminDatabase | None, session: Session, path: str, query: dict[str, list[str]]) -> None:
            now = prefdata.data_now()
            if path == "me":
                self._json({"player_id": session.player_id, "player_name": session.player_name,
                            "online": config.game.url is not None})  # fmt: skip
                return
            if path == "version":
                self._json({"version": prefdata.data_version(config.data_path)})
                return
            if path == "live":
                request = self._admin_request(session)
                request.stats.tables = True
                request.stats.samples = (query.get("samples") or ["1"])[0] == "1"
                self._answer(config.game.call(request))
                return
            if path == "log":
                request = self._admin_request(session)
                for name in ("after", "max_lines", "table_id"):
                    raw = (query.get(name) or [""])[0]
                    if raw.isdigit():
                        setattr(request.log, name, int(raw))
                request.log.min_level = (query.get("min_level") or [""])[0]
                request.log.contains = (query.get("contains") or [""])[0]
                self._answer(config.game.call(request))
                return
            if view is None:
                self._error(404, "no data yet")
                return
            if path == "overview":
                self._json(view.overview(now))
            elif path == "players":
                self._json(view.players(now))
            elif path.startswith("players/"):
                player = view.player(path[len("players/"):], now)
                if player is None:
                    self._error(404, "no such player")
                else:
                    self._json(player)
            elif path == "analytics":
                self._json(view.analytics(now))
            elif path == "moderation":
                self._json(view.moderation(now, query))
            elif path == "seasons":
                self._json(view.seasons_overview())
            elif path == "database":
                info = view.database_info(config.data_path)
                info["backups"] = self._backups()
                self._json(info)
            elif path.startswith("avatar/"):
                image = view.avatar(path[len("avatar/"):])
                if image is None:
                    self._error(404, "no picture")
                else:
                    prefdata.binary_response(self, image, "image/png", headers=self._headers(extra={"Cache-Control": "private, max-age=3600"}))
            else:
                self._error(404, "not found")

        def _backups(self) -> list[dict[str, Any]]:
            if not config.backup_dir.is_dir():
                return []
            return [
                {"name": path.name, "bytes": path.stat().st_size, "time": int(path.stat().st_mtime)}
                for path in sorted(config.backup_dir.glob("game-*.db"), reverse=True)
            ]

        def do_POST(self) -> None:  # noqa: N802
            path = unquote(urlparse(self.path).path).lstrip("/")
            if not path.startswith("api/"):
                prefdata.text_response(self, "Not found", 404, headers=self._headers())
                return
            if not self._is_same_origin():
                self._error(403, "not of this page")
                return
            payload = self._read_json()
            if payload is None:
                return
            if path == "api/login":
                self._login(payload)
                return
            try:
                view = self._open()
            except RuntimeError as error:
                self._error(503, str(error))
                return
            try:
                session = self._authorize(view)
                if session is None:
                    return
                if path == "api/logout":
                    request = self._admin_request(session)
                    request.logout.SetInParent()
                    config.game.call(request)
                    config.sessions.drop(self._session_id())
                    self._json({"ok": True}, extra={"Set-Cookie": self._cookie("", 0)})
                elif path == "api/action":
                    self._action(session, payload)
                elif path == "api/backup":
                    self._backup()
                else:
                    self._error(404, "not found")
            finally:
                if view is not None:
                    view.close()

        def _login(self, payload: dict[str, Any]) -> None:
            name = str(payload.get("player_name") or "")
            password = str(payload.get("password") or "")
            keys = (f"address:{self._client_address()}", f"name:{name.casefold()}")
            if config.limiter.is_blocked(*keys):
                self._error(429, "too many failed logins: try again later")
                return
            request = ADMIN_PB2.AdminRequest()
            request.login.player_name = name
            request.login.password = password
            answer = config.game.call(request)
            if answer is None:
                self._error(503, "the game server can't be reached: logging in needs it", offline=True)
                return
            if answer.error != ADMIN_PB2.ADMIN_OK:
                config.limiter.fail(*keys)
                self._error(401, "unknown name, wrong password, or not an administrator")
                return
            session = answer.session
            session_id = config.sessions.create(session.player_id, session.player_name, session.auth_token)
            self._json(
                {"player_id": session.player_id, "player_name": session.player_name},
                extra={"Set-Cookie": self._cookie(session_id, int(config.sessions.max_age))},
            )

        def _action(self, session: Session, payload: dict[str, Any]) -> None:
            action = payload.get("action")
            params = payload.get("params") or {}
            if action not in ACTIONS or not isinstance(params, dict):
                self._error(400, "unknown action")
                return
            request = self._admin_request(session)
            message = getattr(request, action)
            message.SetInParent()
            params = dict(params)
            # a ban lasts hours from now on the clock of the data, which the browser doesn't know: 0 is for good
            if action == "ban" and "hours" in params:
                hours = float(params.pop("hours") or 0)
                params["until"] = 0 if hours <= 0 else prefdata.data_now() + int(hours * 3600)
            try:
                _fill(message, params)
            except (ValueError, TypeError) as error:
                self._error(400, str(error))
                return
            self._answer(config.game.call(request))

        def _backup(self) -> None:
            """A consistent copy of the database, as `sqlite3 .backup` makes it, whatever the server writes meanwhile"""
            config.backup_dir.mkdir(parents=True, exist_ok=True)
            stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
            target = config.backup_dir / f"game-{stamp}.db"
            partial = target.with_suffix(".partial")
            source = prefdata.open_database(config.data_path)
            if source is None:
                self._error(404, "no data yet")
                return
            try:
                copy = sqlite3.connect(partial)
                try:
                    source.backup(copy)
                finally:
                    copy.close()
            finally:
                source.close()
            partial.rename(target)
            self._json({"name": target.name, "backups": self._backups()})

    return Handler


def main() -> int:
    global PREF_PB2, ADMIN_PB2
    parser = argparse.ArgumentParser(description="Prefadmin, the admin web tool of the game")
    parser.add_argument("data", help="the database of the game (game.db)")
    parser.add_argument("--host", default="127.0.0.1", help="where to listen: the loopback, behind nginx")
    parser.add_argument("--port", type=int, default=9091)
    parser.add_argument("--game-server", default=None, help="the admin API of the game server: 127.0.0.1:<admin-port>")
    parser.add_argument("--game-port", type=int, help="game page port for the sidebar link in a standalone setup")
    parser.add_argument("--prefbuff-port", type=int, help="Prefbuff port for the sidebar link in a standalone setup")
    parser.add_argument("--backup-dir", default=None, help="where backups go (default: backup/ next to the database)")
    parser.add_argument("--secure-cookies", action="store_true", help="Secure cookies (https without nginx telling it)")
    parser.add_argument("--session-idle", type=float, default=3600, help="seconds a session lasts unused")
    parser.add_argument("--session-max", type=float, default=12 * 3600, help="seconds a session lasts at most")
    parser.add_argument("--login-failures", type=int, default=5, help="failed logins allowed per address and name")
    parser.add_argument("--login-window", type=float, default=900, help="seconds the failed logins are counted for")
    args = parser.parse_args()
    PREF_PB2, ADMIN_PB2 = prefdata.load_protos(Path(__file__).with_name("_generated"), ["pref.proto", "admin.proto"])
    data_path = Path(args.data).resolve()
    config = Config(
        data_path=data_path,
        game=GameServer(args.game_server),
        sessions=Sessions(idle=args.session_idle, max_age=args.session_max),
        limiter=LoginLimiter(failures=args.login_failures, window=args.login_window),
        backup_dir=Path(args.backup_dir).resolve() if args.backup_dir else data_path.parent / "backup",
        secure_cookies=args.secure_cookies,
        game_port=args.game_port,
        prefbuff_port=args.prefbuff_port,
    )
    server = ThreadingHTTPServer((args.host, args.port), make_handler(config))
    details = [str(data_path)] + ([f"server {args.game_server}"] if args.game_server else [])
    prefdata.announce_serving("Admn", args.host, args.port, *details)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
