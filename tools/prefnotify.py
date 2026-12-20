#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Prefnotify tells a Telegram chat what happens in the game: a player signs up, comes online or goes
offline, a game starts, the server starts or stops.

It only reads the database of the game server (SQLite, see server/src/database.hpp), as Prefbuff and Prefadmin do:
the events of the accounts and of the server (`events`), the sessions (`logins`) and the games (`user_games`, written
when a game starts). The server writes them within a second or so, and that is how late a message is. Only what
happens while Prefnotify runs is told: it starts from the data as it is. The one exception is a stop of the server in
the last minutes (`RESTART_WINDOW`), told with the events after it: a deployment stops Prefnotify before the server,
and the new server may write its start before Prefnotify watches again. A practice game with the decision odds shown
is written nowhere, so it isn't told.

Setup:
  1. Make a bot with @BotFather in Telegram; it gives the token.
  2. Write anything to the bot (or add it to a group), then find the ID of the chat:
         curl https://api.telegram.org/bot<token>/getUpdates        # "chat": {"id": ...}
  3. Run it with both in the environment (never on the command line, which other users of the host see):
         TELEGRAM_BOT_TOKEN=... TELEGRAM_CHAT_ID=... python3 tools/prefnotify.py server/data/game.db
     `--test` sends one message and exits; `--dry-run` prints the messages instead of sending them.

On the deployment, `scripts/deploy.sh` installs it as the service preferans-prefnotify and asks for the token and
the chat once, under sudo; they are kept in `<deployment>/prefnotify.env`, whose `PREFNOTIFY_OPTIONS` line takes
more options (`--ignore-id <player ID>`, `--events ...`).
"""

from __future__ import annotations

import argparse
import json
import os
import sqlite3
import sys
import time
import urllib.error
import urllib.request
from collections import deque
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))

import prefdata  # noqa: E402

# What can be told, by the names of `--events`
CATEGORIES = ("sign-up", "online", "offline", "game", "account", "server")

# The kinds of `events` (see `event_kind` in server/src/game_data.hpp) that are told, with their categories
EVENT_CATEGORIES = {
    "sign-up": "sign-up",
    "user-created": "sign-up",
    "rename": "account",
    "account-deleted": "account",
    "server-start": "server",
    "server-stop": "server",
    "maintenance": "server",
}

MESSAGE_LIMIT = 4000  # Telegram takes 4096 characters in a message
RESTART_WINDOW = 600  # seconds: a stop of the server that recent is told by a Prefnotify that starts after it
WRITE_DELAY = 5  # seconds: a session that has begun is in the data by then (the server writes in the background)
MIN_ID_PREFIX = 4  # of a player ID, as pref-cli takes it (`resolvePlayerId`)
QUEUE_LIMIT = 100  # messages kept while Telegram can't be reached; the oldest go first


def log(text: str) -> None:
    print(text, file=sys.stderr, flush=True)


def describe_event(kind: str, name: str, actor: str, old_value: str, new_value: str, number: int) -> str | None:
    """The message of an event of the accounts or of the server; nothing for a kind that isn't told"""
    if kind == "sign-up":
        return f"🆕 {new_value or name} signed up"
    if kind == "user-created":
        return f"🆕 {new_value or name} was created by {actor or 'an administrator'}"
    if kind == "rename":
        return f"✏️ {old_value} is now {new_value}"
    if kind == "account-deleted":
        by = f" (by {actor})" if actor and actor != (old_value or name) else ""
        return f"❌ {old_value or name} deleted the account{by}"
    if kind == "server-start":
        return f"🚀 The server started ({new_value})" if new_value else "🚀 The server started"
    if kind == "server-stop":
        return "🛑 The server stopped"
    if kind == "maintenance":
        if not number:
            return "🔧 Maintenance is over"
        return f"🔧 Maintenance: {new_value}" if new_value else "🔧 Maintenance"
    return None


def describe_offline(name: str, seconds: int) -> str:
    """The message of a player who has left after a visit that long"""
    hours, minutes = divmod(seconds // 60, 60)
    parts = [f"{hours} h"] * (hours > 0) + [f"{minutes} min"] * (minutes > 0)
    return f"⚪ {name} is offline (was online for {' '.join(parts) or 'less than a minute'})"


class Watcher:
    """Reads what is new in the database since the last time, as messages. The cursors are the latest IDs seen."""

    def __init__(
        self,
        data_path: Path,
        categories: set[str],
        ignored: set[str],
        online_quiet: float,
        ignored_ids: set[str] = frozenset(),
    ) -> None:
        self.data_path = data_path
        self.categories = categories
        self.ignored = {name.casefold() for name in ignored}
        self.ignored_ids = tuple(player_id.casefold() for player_id in ignored_ids)
        self.online_quiet = online_quiet
        self.version = -1  # of the data, see `prefdata.data_version`
        self.event_id = 0
        self.login_id = 0
        self.game_id = 0
        # who is online, by the player: the name, the start of the visit and its end (none while it goes on)
        self.visits: dict[str, tuple[str, int, int | None]] = {}
        self._read(tell=False)

    def poll(self, now: int | None = None) -> list[str]:
        """The messages of what has happened since the last call, in the order of the time"""
        return self._read(tell=True) + self._gone(prefdata.data_now() if now is None else now)

    def _is_ignored(self, player_id: str | None, *names: str | None) -> bool:
        """Whether the player is one of `--ignore-id` (the ID, which stays, or a beginning of it) or has a name of
        `--ignore` (the names: the one of now, and those of the event)"""
        if player_id and player_id.casefold().startswith(self.ignored_ids or ("\0",)):
            return True
        return any(name is not None and name.casefold() in self.ignored for name in names)

    def _read(self, tell: bool) -> list[str]:
        version = prefdata.data_version(self.data_path)
        if version == self.version:
            return []
        db = prefdata.open_database(self.data_path)
        if db is None:
            return []
        view = prefdata.DataView(db)
        try:
            if view.version() < 6:  # no sessions and no events before
                event_id = login_id = 0
            else:
                event_id = db.execute("SELECT coalesce(max(id), 0) FROM events").fetchone()[0]
                login_id = db.execute("SELECT coalesce(max(id), 0) FROM logins").fetchone()[0]
            game_id = db.execute("SELECT coalesce(max(game_id), 0) FROM user_games").fetchone()[0]
            # the data has been replaced by an older one (a backup, a voided game): nothing of it is told again
            self.event_id = min(self.event_id, event_id)
            self.login_id = min(self.login_id, login_id)
            self.game_id = min(self.game_id, game_id)
            timed: list[tuple[int, int, str]] = []  # the time, the order found in, the message
            if tell:
                for when, text in self._events(db) + self._logins(db) + self._games(db):
                    timed.append((when, len(timed), text))
            if login_id and "offline" in self.categories:
                self._update_visits(db, self.login_id if tell else None)
            self.event_id, self.login_id, self.game_id = event_id, login_id, game_id
            self.version = version
            if not tell and event_id:
                stop_id = db.execute(
                    "SELECT max(id) FROM events WHERE kind = 'server-stop' AND time >= ?",
                    (prefdata.data_now() - RESTART_WINDOW,),
                ).fetchone()[0]
                if stop_id is not None:
                    self.event_id = stop_id - 1
                    self.version = -1  # the next reading tells it, even if the data doesn't change until then
        finally:
            view.close()
        return [text for _, _, text in sorted(timed)]

    def _events(self, db: Any) -> list[tuple[int, str]]:
        result = []
        for when, kind, player_id, old_value, new_value, number, name, actor in db.execute(
            "SELECT e.time, e.kind, e.player_id, e.old_value, e.new_value, e.number, p.player_name, a.player_name "
            "FROM events e "
            "LEFT JOIN users p ON p.player_id = e.player_id LEFT JOIN users a ON a.player_id = e.actor_id "
            "WHERE e.id > ? ORDER BY e.id",
            (self.event_id,),
        ):
            if EVENT_CATEGORIES.get(kind) not in self.categories:
                continue
            if EVENT_CATEGORIES[kind] != "server" and self._is_ignored(player_id, name, old_value, new_value):
                continue
            text = describe_event(kind, name or "", actor or "", old_value, new_value, number)
            if text:
                result.append((when, text))
        return result

    def _logins(self, db: Any) -> list[tuple[int, str]]:
        result = []
        for login_id, player_id, started, kind, name in db.execute(
            "SELECT l.id, l.player_id, l.started, l.kind, u.player_name FROM logins l "
            "LEFT JOIN users u ON u.player_id = l.player_id WHERE l.id > ? ORDER BY l.id",
            (self.login_id,),
        ).fetchall():
            # a sign-up is told as one: the session it opens says nothing more
            if kind == "sign-up" and "sign-up" in self.categories:
                continue
            if name is None or self._is_ignored(player_id, name):
                continue
            # a player who reconnects, reloads the page or opens another tab hasn't come online again
            visit = self._visit(db, player_id, login_id)
            if visit is not None:
                start, end = visit
                if started - (started if end is None else end) < self.online_quiet:
                    continue
                # back before it was told that they had left
                if end is not None and self.visits.pop(player_id, None) is not None:
                    result.append((end, describe_offline(name, end - start)))
            if "online" in self.categories:
                result.append((started, f"🟢 {name} is online"))
        return result

    def _visit(self, db: Any, player_id: str, before_id: int = 2**63 - 1) -> tuple[int, int | None] | None:
        """The latest visit of the player, of their sessions before `before_id`: its start and its end (none while it
        goes on); nothing if there are none. The sessions less than `online_quiet` apart are one visit."""
        visit: tuple[int, int | None] | None = None
        for started, duration in db.execute(
            "SELECT started, duration FROM logins WHERE player_id = ? AND id < ? ORDER BY started DESC, id DESC",
            (player_id, before_id),
        ):
            end = started + duration
            if duration < 0:
                # still on, or it ended with the server: at its first stop, or start after a crash, since
                end = db.execute(
                    "SELECT min(time) FROM events WHERE kind IN ('server-stop', 'server-start') AND time > ?",
                    (started,),
                ).fetchone()[0]
            if visit is None:
                visit = started, end
            elif end is None or visit[0] - end < self.online_quiet:
                visit = started, visit[1]
            else:
                break
        return visit

    def _update_visits(self, db: Any, login_id: int | None) -> None:
        """Reads the visits of who was online, and of who has come since the session `login_id`. Without one (at the
        start) of everyone who is online, or has left so recently that it isn't told yet."""
        if login_id is not None:
            players = set(self.visits)
            players.update(row[0] for row in db.execute("SELECT player_id FROM logins WHERE id > ?", (login_id,)))
        else:
            since = prefdata.data_now() - self.online_quiet - WRITE_DELAY
            # a session without a duration that began before the run of the server at that time ended before it too
            query = (
                "SELECT DISTINCT player_id FROM logins WHERE (duration >= 0 AND started + duration > ?1) "
                "OR (duration < 0 AND started >= "
                "(SELECT coalesce(max(time), 0) FROM events WHERE kind = 'server-start' AND time <= ?1))"
            )
            players = {row[0] for row in db.execute(query, (since,))}
        visits = {}
        for player_id in players:
            user = db.execute("SELECT player_name FROM users WHERE player_id = ?", (player_id,)).fetchone()
            visit = self._visit(db, player_id)
            if user is None or visit is None or self._is_ignored(player_id, user[0]):
                continue
            start, end = visit
            if login_id is None and end is not None and end <= since:
                continue
            visits[player_id] = (user[0], start, end)
        self.visits = visits

    def _gone(self, now: int) -> list[str]:
        """Who has left: told only when they haven't come back for `online_quiet`, as they may just reload the page"""
        gone = [
            (end, player_id, describe_offline(name, end - start))
            for player_id, (name, start, end) in self.visits.items()
            if end is not None and now - end >= self.online_quiet + WRITE_DELAY
        ]
        for _, player_id, _ in gone:
            del self.visits[player_id]
        return [text for _, _, text in sorted(gone)]

    def _games(self, db: Any) -> list[tuple[int, str]]:
        games: dict[int, tuple[int, int, list[str], list[bool]]] = {}
        for game_id, game_type, timestamp, player_id, name in db.execute(
            "SELECT g.game_id, g.game_type, g.timestamp, g.player_id, u.player_name FROM user_games g "
            "LEFT JOIN users u ON u.player_id = g.player_id WHERE g.game_id > ? ORDER BY g.game_id, g.rowid",
            (self.game_id,),
        ):
            game = games.setdefault(game_id, (game_type, timestamp, [], []))
            game[2].append(name or "?")
            game[3].append(self._is_ignored(player_id, name))
        result = []
        for game_id, (game_type, timestamp, names, ignored) in games.items():
            if "game" not in self.categories or all(ignored):
                continue
            if game_type == prefdata.PRACTICE_GAME_TYPE:
                result.append((timestamp, f"🤖 Practice game #{game_id} started: {', '.join(names)}"))
            else:
                result.append((timestamp, f"🃏 Game #{game_id} started: {', '.join(names)}"))
        return result


def join_messages(texts: list[str]) -> list[str]:
    """The messages of one reading as few Telegram messages as they fit in, a line each"""
    result: list[str] = []
    for text in texts:
        text = text[:MESSAGE_LIMIT]
        if result and len(result[-1]) + 1 + len(text) <= MESSAGE_LIMIT:
            result[-1] += "\n" + text
        else:
            result.append(text)
    return result


class Telegram:
    """Sends the messages in their order. A message that can't be sent now waits for the next try; one that
    Telegram refuses is dropped."""

    def __init__(self, api_url: str, token: str, chat_id: str) -> None:
        self.url = f"{api_url.rstrip('/')}/bot{token}/sendMessage"
        self.chat_id = chat_id
        self.queue: deque[str] = deque()
        self.retry_at = 0.0
        self.delay = 0.0
        self.refused = 0  # messages dropped because Telegram refused them

    def add(self, texts: list[str]) -> None:
        self.queue.extend(texts)
        dropped = 0
        while len(self.queue) > QUEUE_LIMIT:
            self.queue.popleft()
            dropped += 1
        if dropped:
            log(f"prefnotify: dropped {dropped} messages that waited too long")

    def flush(self) -> bool:
        """Sends what waits; whether nothing waits anymore"""
        while self.queue:
            if time.monotonic() < self.retry_at:
                return False
            wait = self._send(self.queue[0])
            if wait is None:
                self.queue.popleft()
                self.delay = 0.0
            else:
                self.delay = max(wait, min(max(2 * self.delay, 2.0), 300.0))
                self.retry_at = time.monotonic() + self.delay
                return False
        return True

    def _send(self, text: str) -> float | None:
        """Nothing when the message is done with (sent or refused), or the seconds to wait before it is tried again.
        The address has the token, so it is never logged."""
        body = json.dumps({"chat_id": self.chat_id, "text": text, "disable_web_page_preview": True}).encode()
        request = urllib.request.Request(self.url, data=body, headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                response.read()
            return None
        except urllib.error.HTTPError as error:
            retry_after = 0.0
            try:
                answer = json.loads(error.read())
                description = str(answer.get("description", ""))
                retry_after = float((answer.get("parameters") or {}).get("retry_after", 0))
            except (ValueError, AttributeError, TypeError):
                description = ""
            if error.code == 429 or error.code >= 500:
                log(f"prefnotify: Telegram answered {error.code} {description}: will try again")
                return retry_after
            log(f"prefnotify: Telegram refused a message: {error.code} {description}")
            self.refused += 1
            return None
        except (urllib.error.URLError, OSError) as error:
            reason = getattr(error, "reason", error)
            log(f"prefnotify: Telegram can't be reached ({reason}): will try again")
            return 0.0


class Printer:
    """`--dry-run`: the messages go to the output"""

    def add(self, texts: list[str]) -> None:
        for text in texts:
            print(text, flush=True)

    def flush(self) -> bool:
        return True


def parse_player_id(value: str) -> str:
    if len(value.strip()) < MIN_ID_PREFIX:
        raise argparse.ArgumentTypeError(f"give at least {MIN_ID_PREFIX} characters of the player ID")
    return value.strip()


def parse_categories(value: str) -> set[str]:
    names = {name.strip() for name in value.split(",") if name.strip()}
    unknown = sorted(names - set(CATEGORIES))
    if unknown or not names:
        raise argparse.ArgumentTypeError(f"unknown: {', '.join(unknown) or 'nothing'}; known: {', '.join(CATEGORIES)}")
    return names


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Tells a Telegram chat what happens in the game. The bot and the chat are taken from the "
        "environment: TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID."
    )
    parser.add_argument("data", type=Path, help="the database of the game server")
    parser.add_argument(
        "--events",
        type=parse_categories,
        default=set(CATEGORIES),
        metavar="LIST",
        help=f"what to tell, separated by commas: {', '.join(CATEGORIES)} (all of them by default)",
    )
    parser.add_argument(
        "--ignore",
        action="append",
        default=[],
        metavar="NAME",
        help="a player whose sign-up, sessions and account aren't told, nor the games of only such players "
        "(may be repeated)",
    )
    parser.add_argument(
        "--ignore-id",
        action="append",
        default=[],
        type=parse_player_id,
        metavar="ID",
        help="as --ignore, by the ID of the player (PROFILE shows it), which stays when the name changes; a "
        f"beginning of at least {MIN_ID_PREFIX} characters will do (may be repeated)",
    )
    parser.add_argument(
        "--online-quiet",
        type=float,
        default=180,
        metavar="SECONDS",
        help="a player is told as offline, and then as online again, only after being disconnected for that long (180)",
    )
    parser.add_argument("--poll", type=float, default=2, metavar="SECONDS", help="how often the data is looked at (2)")
    parser.add_argument("--api-url", default="https://api.telegram.org", help="the Telegram Bot API (for the tests)")
    parser.add_argument("--dry-run", "-n", action="store_true", help="print the messages instead of sending them")
    parser.add_argument("--test", action="store_true", help="send one message to the chat and exit")
    args = parser.parse_args()
    if args.poll <= 0:
        parser.error("--poll must be positive")

    if args.dry_run:
        sender: Telegram | Printer = Printer()
    else:
        token = os.environ.get("TELEGRAM_BOT_TOKEN", "").strip()
        chat_id = os.environ.get("TELEGRAM_CHAT_ID", "").strip()
        if not token or not chat_id:
            log("prefnotify: set TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID in the environment (or use --dry-run)")
            return 1
        sender = Telegram(args.api_url, token, chat_id)

    if args.test:
        sender.add(["✅ Prefnotify can write here"])
        if sender.flush() and not getattr(sender, "refused", 0):
            return 0
        log("prefnotify: the test message wasn't sent")
        return 1

    watcher = Watcher(args.data, args.events, set(args.ignore), args.online_quiet, set(args.ignore_id))
    log(f"prefnotify: watching {args.data} for {', '.join(sorted(args.events))}")
    try:
        while True:
            try:
                sender.add(join_messages(watcher.poll()))
            except sqlite3.Error as error:  # the server is writing, or the file is being replaced
                log(f"prefnotify: the data can't be read ({error}): will try again")
            sender.flush()
            time.sleep(args.poll)
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    sys.exit(main())
