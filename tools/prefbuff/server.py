#!/usr/bin/env python3
"""Simple web viewer for the database of preferans (SQLite, see server/src/database.hpp)."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import threading
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Iterable
from urllib.parse import parse_qs, unquote, urlparse


ANALYSIS_CACHE: dict[str, str] = {}
MAX_ANALYSIS_BODY = 1024 * 1024
ANALYSIS_BODY_TIMEOUT = 10
ANALYSIS_MODEL = os.environ.get("PREFBUFF_ANALYSIS_MODEL", "claude-sonnet-4-6")
ANALYSIS_SYSTEM_PROMPT = (
    "You are an experienced Preferans analyst (Russian variant, with three or four players). "
    "In a four-player game, three players receive hands each deal while the dealer sits out but can still score MMR.\n"
    "Input JSON: `player_name`, `season`, `stats`, `gameTotals` for the target player; "
    "`opponents` maps other players to the same structure. Players can have different numbers of played hands, "
    "so account for sample sizes when comparing them.\n\n"
    "`gameTotals`: `totalGames`, `totalMmr` (PRIMARY rating metric — base final conclusions on it), "
    "`gameProfitabilityPct` (positive MMR / total absolute MMR across games), `totalDump`, `totalPool`, `totalWhists`.\n\n"
    "`stats`: `handsCount` (played hands), `dealsCount` (including scored deals sitting out), "
    "`dealsPositive`, `dealsNegative` (including sitting out), "
    "`avgHcp` (~12.5 random), "
    "`avgCardPoints` (~45 random), contract counts `declared6Count`..`declared10Count`, `miserCount`, `passingZeroTricksCount`.\n\n"
    "Categories — each object has `{count, positive, negative, mmrSum, positiveMmr, negativeAbsMmr}`:\n"
    "- `declarerCategory` + `declarerPct` (share), `declarerProfitabilityPct`\n"
    "- `miserCategory` + `miserProfitabilityPct`\n"
    "- `passCategory` + `passRatePct`, `passProfitabilityPct`\n"
    "- `whistCategory` + `whistRatePct`, `whistProfitabilityPct` (whist/half-whist)\n"
    "- `passingCategory` + `passingRatePct`, `passingProfitabilityPct` (all-pass deals)\n"
    "- `passingZeroCategory` + `passingZeroTricksPct` (all-pass, 0 tricks taken)\n"
    "- `suitedAKQCategory` + `suitedAKQPct` (~9.54% random)\n"
    "- `suitedAKQJCategory` + `suitedAKQJPct` (~2.33% random)\n"
    "- `threePlusAcesCategory` + `threePlusAcesPct` (~7.93% random)\n\n"
    "`Pct` fields are percent strings (e.g. \"9.8%\"). "
    "Profitability means positive MMR divided by total absolute MMR, not share of winning deals.\n\n"
    "The `season` object identifies the reporting period with `label` and `current`. "
    "If the label is a numbered season and `current` is false, describe the player's performance in the past tense and explicitly mention that season number (for example, 'In Season 1, ...'). "
    "If `current` is true, use present tense. If the label is 'All seasons', describe the overall career period without implying a single season.\n\n"
    "Task: write a short analysis of the player's style — ONE paragraph, 2–4 sentences, "
    "no headings/lists/markdown, no exact stats or percentages (the season number is allowed), starting with the player's name.\n"
    "Use qualitative comparisons (\"more often than others\", \"on average\", \"noticeably weaker\", \"consistently profitable\", \"stands out\"). "
    "Compare with opponents where meaningful.\n"
    "Cover: overall style (aggressive/conservative/balanced), entry threshold (tight/loose), "
    "performance as declarer / on pass / in all-pass / whisting, behavior on strong vs weak hands, "
    "main strengths and weaknesses, and a final verdict on long-term result (driven primarily by `totalMmr`, with `gameProfitabilityPct` as a supporting efficiency signal).\n"
    "Tone: analytical, neutral, confident. Do not invent anything beyond the data."
)


def _strip_leading_name(text: str, player_name: Any) -> str:
    if not player_name:
        return text
    name = str(player_name).strip().lower()
    if not name:
        return text
    lines = text.lstrip().split("\n")
    if not lines:
        return text
    first = lines[0].strip()
    stripped = first.lstrip("#").strip().strip("*_` ").rstrip(":").strip()
    if stripped.lower() == name:
        rest = "\n".join(lines[1:]).lstrip("\n")
        return rest
    return text


# The languages of the page (`lang` of index.html), which the analysis is written in
ANALYSIS_LANGUAGES = {"en": "English", "ua": "Ukrainian", "ru": "Russian"}


def _call_claude(stats_payload: dict[str, Any], language: str = "en") -> str:
    api_key = os.environ.get("ANTHROPIC_API_KEY")
    if not api_key:
        raise RuntimeError("ANTHROPIC_API_KEY is not set")
    body = {
        "model": ANALYSIS_MODEL,
        "max_tokens": 4096,
        "system": [{"type": "text", "text": ANALYSIS_SYSTEM_PROMPT, "cache_control": {"type": "ephemeral"}}],
        "messages": [
            {
                "role": "user",
                "content": f"Player statistics (JSON):\n{json.dumps(stats_payload, ensure_ascii=False)}\n\n"
                f"Write the analysis in {ANALYSIS_LANGUAGES.get(language, 'English')}.",
            }
        ],
    }
    req = urllib.request.Request(
        "https://api.anthropic.com/v1/messages",
        data=json.dumps(body).encode("utf-8"),
        headers={
            "x-api-key": api_key,
            "anthropic-version": "2023-06-01",
            "content-type": "application/json",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=60) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"Anthropic API {exc.code}: {body}") from None
    chunks = [block.get("text", "") for block in data.get("content", []) if block.get("type") == "text"]
    return "".join(chunks).strip()


# What Prefbuff shares with Prefadmin: the database, the season rules, the tokens (tools/prefdata.py)
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import prefdata  # noqa: E402

ROOT = prefdata.ROOT
PREF_PB2 = None
EXCLUDED_PLAYER_IDS = {
    "f427c3ed-025c-4f12-af1c-b0bab1ebbba6",
}


def _load_pref_pb2() -> Any:
    return prefdata.load_protos(Path(__file__).with_name("_generated"), ["pref.proto"])[0]


FIRST_SEASON_ID = prefdata.FIRST_SEASON_ID
ALL_SEASONS = prefdata.ALL_SEASONS
ANY_GAME = prefdata.ANY_GAME
_season_id_by_game_id = prefdata.season_id_by_game_id
_rank_standings = prefdata.rank_standings
_season_leagues = prefdata.season_leagues
_parse_season = prefdata.parse_season

# The practice games (against bots) are shown apart from the games of the seasons, in a view of their own: its name is
# given where a season is (`?season=practice`), and it covers all the practice games ever played. The bots are no
# users, and they are in the deals only, by these IDs (`BotSeats` of server.cpp).
PRACTICE_VIEW = "practice"
BOT_NAMES = {"bot-1": "Dealina", "bot-2": "Vistera"}
PLAYERS_SCOPE_ALL = "all"
PLAYERS_SCOPE_FRIENDS = "friends"


def _parse_scope(query: str) -> tuple[bool, str]:
    """Returns (ok, scope): 'all' (the default) or 'friends'."""
    raw = parse_qs(query).get("scope", [""])[0].strip()
    if raw in ("", PLAYERS_SCOPE_ALL):
        return True, PLAYERS_SCOPE_ALL
    if raw == PLAYERS_SCOPE_FRIENDS:
        return True, PLAYERS_SCOPE_FRIENDS
    return False, PLAYERS_SCOPE_ALL

PLAYER_ID_COOKIE = "preferans_player_id"
AUTH_TOKEN_COOKIE = "preferans_auth_token"
_cookie = prefdata.cookie
_hash_auth_token = prefdata.hash_auth_token

DATABASE_VERSIONS = prefdata.DATABASE_VERSIONS
_wal_path = prefdata.wal_path
_open_database = prefdata.open_database


def _game_kind(practice: bool) -> str:
    """The condition on `user_games.game_type`: the games of the seasons, or the practice games."""
    return prefdata.PRACTICE_GAME if practice else prefdata.RANKED_GAME


class Database(prefdata.DataView):
    """What one request of Prefbuff reads, see `prefdata.DataView`. Only read."""

    def authenticate(self, player_id: str, token: str) -> str | None:
        """The player the login session of the game belongs to, None when there is no such session."""
        token_hash = _hash_auth_token(token) if player_id and token else None
        if token_hash is None:
            return None
        is_known = self.db.execute(
            "SELECT 1 FROM auth_tokens WHERE player_id = ? AND token = ? "
            "AND player_id IN (SELECT player_id FROM users)",
            (player_id, token_hash),
        ).fetchone()
        if not is_known:
            return None
        if self.version() >= 6:
            banned, until = self.db.execute(
                "SELECT banned, banned_until FROM users WHERE player_id = ?", (player_id,)
            ).fetchone()
            if banned and (until == 0 or until > prefdata.data_now()):
                return None
        return player_id

    def is_admin(self, player_id: str) -> bool:
        """Whether the user is an administrator; nobody is one before database version 6."""
        if self.version() < 6:
            return False
        row = self.db.execute("SELECT admin FROM users WHERE player_id = ?", (player_id,)).fetchone()
        return bool(row and row[0])

    def has_subscription(self, player_id: str) -> bool:
        """Whether the user has a subscription, which AI analysis is for; nobody has one in a database of version 1."""
        if self.version() < 2:
            return False
        row = self.db.execute("SELECT subscription FROM users WHERE player_id = ?", (player_id,)).fetchone()
        return bool(row and row[0])

    def visible_player_ids(self, viewer_id: str) -> frozenset[str]:
        """The viewer and their friends: the ones whose stats the viewer is shown."""
        friends = self.db.execute("SELECT friend_id FROM friends WHERE player_id = ?", (viewer_id,))
        return frozenset({viewer_id}) | frozenset(friend_id for (friend_id,) in friends)

    def all_user_names(self) -> dict[str, str]:
        """The names of all users, in the order of the users."""
        return dict(self.db.execute("SELECT player_id, player_name FROM users ORDER BY id"))

    def season_totals(self, season_id: int | None, practice: bool = False) -> dict[str, tuple[int, int]]:
        """How many games each player has in the season and the MMR they made in them; practice games when `practice`."""
        return {
            player_id: (games_count, total_mmr)
            for player_id, games_count, total_mmr in self.db.execute(
                "SELECT player_id, count(*), coalesce(sum(mmr), 0) FROM user_games "
                f"WHERE game_id >= ? AND game_id < ? AND {_game_kind(practice)} GROUP BY player_id",
                self.games_of(season_id),
            )
        }

    def has_practice_games(self, player_ids: Iterable[str] | None) -> bool:
        """Whether any of the players (or any non-excluded user when `player_ids` is None) has a practice game."""
        if player_ids is None:
            excluded = sorted(EXCLUDED_PLAYER_IDS)
            exclude_clause = f" AND player_id NOT IN ({', '.join('?' * len(excluded))})" if excluded else ""
            return (
                self.db.execute(
                    f"SELECT 1 FROM user_games WHERE {prefdata.PRACTICE_GAME} "
                    f"AND player_id IN (SELECT player_id FROM users){exclude_clause} LIMIT 1",
                    excluded,
                ).fetchone()
                is not None
            )
        ids = sorted(set(player_ids))
        if not ids:
            return False
        return (
            self.db.execute(
                f"SELECT 1 FROM user_games WHERE {prefdata.PRACTICE_GAME} "
                f"AND player_id IN ({', '.join('?' * len(ids))}) LIMIT 1",
                ids,
            ).fetchone()
            is not None
        )

    def bot_games(self, viewer_id: str) -> dict[str, list[dict[str, Any]]]:
        """Bot histories are personal, even for administrators.
        The scores in each deal are changes since the previous deal, not running totals."""
        rows = self.db.execute(
            "SELECT g.game_id, g.timestamp, g.duration, d.data FROM user_games g "
            "JOIN deals d ON d.game_id = g.game_id "
            f"WHERE g.player_id = ? AND {prefdata.PRACTICE_GAME} ORDER BY g.game_id DESC",
            (viewer_id,),
        )
        version = self.version()
        seasons = self.seasons()
        result: dict[str, list[dict[str, Any]]] = {}
        for game_id, timestamp, duration, data in rows:
            deal = prefdata.deal_from_row(PREF_PB2, version, data)
            for bot_id in BOT_NAMES:
                if bot_id not in deal.scores:
                    continue
                games = result.setdefault(bot_id, [])
                if not games or games[-1]["id"] != game_id:
                    games.append({
                        "id": game_id, "season": _season_id_by_game_id(seasons, game_id),
                        "game_type": "PRACTICE_GAME", "timestamp": timestamp, "duration": duration,
                        "pool": 0, "dump": 0, "whists": 0, "mmr": 0,
                    })
                score = deal.scores[bot_id]
                for field in ("pool", "dump", "whists", "mmr"):
                    games[-1][field] += getattr(score, field)
        return result

    def user_totals(self, player_id: str, season_id: int | None, practice: bool = False) -> tuple[int, int]:
        """How many games the player has in the season, and the MMR they made in them; the practice games, which are
        of no season, when `practice` (`season_id` is None then)."""
        return self.db.execute(
            "SELECT count(*), coalesce(sum(mmr), 0) FROM user_games "
            f"WHERE player_id = ? AND game_id >= ? AND game_id < ? AND {_game_kind(practice)}",
            (player_id, *self.games_of(season_id)),
        ).fetchone()

    def user_games(self, player_id: str, season_id: int | None, practice: bool = False) -> list[dict[str, Any]]:
        """The games of the player in the season, the latest first; the practice games when `practice`."""
        seasons = self.seasons()
        return [
            {
                "id": game_id,
                "season": _season_id_by_game_id(seasons, game_id),
                "game_type": PREF_PB2.GameType.Name(game_type),
                "timestamp": timestamp,
                "duration": duration,
                "pool": pool,
                "dump": dump,
                "whists": whists,
                "mmr": mmr,
            }
            for game_id, game_type, timestamp, duration, pool, dump, whists, mmr in self.db.execute(
                "SELECT game_id, game_type, timestamp, duration, pool, dump, whists, mmr FROM user_games "
                f"WHERE player_id = ? AND game_id >= ? AND game_id < ? AND {_game_kind(practice)} "
                "ORDER BY game_id DESC",
                (player_id, *self.games_of(season_id)),
            )
        ]

    def game_players(self, game_id: int) -> set[str]:
        """The users who have the game among theirs."""
        players = self.db.execute(
            "SELECT player_id FROM user_games WHERE game_id = ? AND player_id IN (SELECT player_id FROM users)",
            (game_id,),
        )
        return {player_id for (player_id,) in players}

    def game_deals(self, game_id: int) -> list[Any] | None:
        """The deals of the game, in the order they were added; None when the database has no such game."""
        version = self.version()
        is_known = self.db.execute("SELECT 1 FROM games WHERE id = ?", (game_id,)).fetchone() is not None
        deals = []
        for (data,) in self.db.execute("SELECT data FROM deals WHERE game_id = ? ORDER BY rowid", (game_id,)):
            deals.append(prefdata.deal_from_row(PREF_PB2, version, data))
        return deals if is_known or deals else None


_finished_seasons = prefdata.finished_seasons


def _parse_game_id(text: str) -> int | None:
    """A game ID as the server gives them out: a positive 32-bit number, written as it is printed."""
    if not (text.isascii() and text.isdigit()) or len(text) > 10:
        return None
    game_id = int(text)
    return game_id if str(game_id) == text and 0 < game_id < 2**31 else None


def _game_players(deals: list[Any]) -> set[str]:
    """Who the deals name: a game is also of the players whose own record of it was removed."""
    players: set[str] = set()
    for deal in deals:
        players.update(deal.hands.keys())
        players.update(deal.scores.keys())
    return players


def _game_payload(
    game_id: int, deals: list[Any], players: set[str], user_names_by_id: dict[str, str]
) -> dict[str, Any]:
    result = []
    for deal in sorted(deals, key=lambda d: d.id):
        hands = {pid: sorted(list(cards.cards)) for pid, cards in sorted(deal.hands.items(), key=lambda kv: kv[0])}
        decisions = dict(sorted(deal.decisions.items(), key=lambda kv: kv[0]))
        tricks = dict(sorted(deal.tricks.items(), key=lambda kv: kv[0]))
        scores = {
            pid: {
                "pool": int(score.pool),
                "dump": int(score.dump),
                "whists": int(score.whists),
                "mmr": int(score.mmr),
            }
            for pid, score in sorted(deal.scores.items(), key=lambda kv: kv[0])
        }
        trick_history = [
            {
                "winner_player_id": trick.winner_player_id,
                "plays": [{"player_id": play.player_id, "card": play.card} for play in trick.plays],
            }
            for trick in deal.trick_history
        ]
        result.append(
            {
                "id": deal.id,
                "talon": sorted(list(deal.talon)),
                "discarded_cards": sorted(list(deal.discarded_cards)),
                "declarer_id": deal.declarer_id,
                "declarer_name": user_names_by_id.get(
                    deal.declarer_id, BOT_NAMES.get(deal.declarer_id, deal.declarer_id)
                ),
                "contract": deal.contract,
                "hands": hands,
                "decisions": decisions,
                "tricks": tricks,
                "scores": scores,
                "trick_history": trick_history,
            }
        )
    return {
        "id": game_id,
        "deals": result,
        "player_names": {pid: user_names_by_id.get(pid, BOT_NAMES.get(pid, pid)) for pid in sorted(players)},
    }


_mtime_ns = prefdata.mtime_ns


@dataclass
class DataStore:
    data_path: Path
    _lock: threading.Lock = field(default_factory=threading.Lock)

    def open(self) -> Database | None:
        """The database for one request, to be closed after it; None when there is no data yet."""
        global PREF_PB2
        with self._lock:
            if PREF_PB2 is None:
                PREF_PB2 = _load_pref_pb2()
        db = _open_database(self.data_path)
        return Database(db) if db is not None else None

    def version(self) -> int:
        return prefdata.data_version(self.data_path)


_safe_write = prefdata.safe_write
_json_response = prefdata.json_response
_text_response = prefdata.text_response
_binary_response = prefdata.binary_response


def make_handler(store: DataStore):
    index_path = Path(__file__).with_name("index.html")
    cards_dir = Path(__file__).with_name("cards")
    fonts_dir = Path(__file__).resolve().parents[2] / "client" / "resources" / "fonts"
    web_dir = prefdata.ROOT / "client" / "web"

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_: Any) -> None:
            return

        def _authorize(self, database: Database | None) -> tuple[str, frozenset[str] | None, bool] | None:
            """Returns `(viewer_id, visible_player_ids, has_subscription)`, where `visible_player_ids` is None for an
            administrator (unrestricted access), or sends 401 (not logged in) and returns None."""
            cookies = self.headers.get("Cookie", "")
            viewer_id = (
                database.authenticate(_cookie(cookies, PLAYER_ID_COOKIE), _cookie(cookies, AUTH_TOKEN_COOKIE))
                if database is not None  # no data yet: nobody to log in
                else None
            )
            if viewer_id is None or database is None:
                _json_response(self, {"error": "Log in to Preferans to view stats"}, status=401)
                return None
            visible = None if database.is_admin(viewer_id) else database.visible_player_ids(viewer_id)
            return viewer_id, visible, database.has_subscription(viewer_id)

        def _get_api(self, database: Database | None, path: str, query: str) -> None:
            auth = self._authorize(database)
            if auth is None or database is None:
                return
            viewer_id, visible, has_subscription = auth
            is_admin = visible is None
            listed_visible = visible
            if path in ("/api/me", "/api/users"):
                scope_ok, scope = _parse_scope(query)
                if not scope_ok:
                    _json_response(self, {"error": "Unknown scope"}, status=400)
                    return
                if is_admin and scope == PLAYERS_SCOPE_FRIENDS:
                    listed_visible = database.visible_player_ids(viewer_id)
            if path == "/api/me":
                _json_response(
                    self,
                    {
                        "player_id": viewer_id,
                        "admin": is_admin,
                        "subscription": has_subscription,
                        "practice": database.has_practice_games(
                            None if listed_visible is None else listed_visible - EXCLUDED_PLAYER_IDS
                        ),
                    },
                )
                return
            seasons = database.seasons()

            if path == "/api/seasons":
                finished = _finished_seasons(database)
                result = []
                for season in seasons:
                    started, ended = (
                        database.season_dates(season) if season["current"] else finished["dates"][season["id"]]
                    )
                    result.append(
                        {"id": season["id"], "started": started, "ended": ended, "current": season["current"]}
                    )
                _json_response(self, result)
                return

            is_practice = parse_qs(query).get("season", [""])[0].strip() == PRACTICE_VIEW
            season_ok, season_id = (True, None) if is_practice else _parse_season(seasons, query)
            if not season_ok:
                _json_response(self, {"error": "Unknown season"}, status=400)
                return

            if path == "/api/users":
                awards = _finished_seasons(database)["awards"]
                users = []
                if listed_visible is None:
                    names = {
                        pid: name for pid, name in database.all_user_names().items() if pid not in EXCLUDED_PLAYER_IDS
                    }
                    totals = database.season_totals(season_id, is_practice)
                else:
                    names = database.user_names(pid for pid in listed_visible if pid not in EXCLUDED_PLAYER_IDS)
                    totals = {pid: database.user_totals(pid, season_id, is_practice) for pid in names}
                if is_practice:
                    for bot_id, games in database.bot_games(viewer_id).items():
                        names[bot_id] = BOT_NAMES[bot_id]
                        totals[bot_id] = len(games), sum(game["mmr"] for game in games)
                for player_id, player_name in names.items():
                    games_count, total_mmr = totals.get(player_id, (0, 0))
                    player_awards = awards.get(player_id, [])
                    users.append(
                        {
                            "player_id": player_id,
                            "player_name": player_name,
                            "is_bot": player_id in BOT_NAMES,
                            "games_count": games_count,
                            "total_mmr": total_mmr,
                            "league": prefdata.latest_league(player_awards),
                            "champion_titles": prefdata.champion_titles(player_awards),
                            "awards": player_awards,
                        }
                    )
                users.sort(key=lambda u: (-u["total_mmr"], u["player_name"].lower()))
                _json_response(self, users)
                return

            if path.startswith("/api/users/") and path.endswith("/games"):
                player_id = path[len("/api/users/") : -len("/games")].strip("/")
                if is_practice and player_id in BOT_NAMES:
                    _json_response(self, database.bot_games(viewer_id).get(player_id, []))
                    return
                if visible is not None and player_id not in visible:
                    _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                    return
                if player_id in EXCLUDED_PLAYER_IDS or not database.user_names([player_id]):
                    _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                    return
                _json_response(self, database.user_games(player_id, season_id, is_practice))
                return

            if path.startswith("/api/games/"):
                number = _parse_game_id(path.split("/")[-1])
                deals = database.game_deals(number) if number is not None else None
                players = (database.game_players(number) if number is not None else set()) | _game_players(deals or [])
                if visible is not None and not (players & visible):
                    _json_response(self, {"error": "Only friends can see each other's games"}, status=403)
                    return
                if deals is None or number is None:
                    _json_response(self, None)  # the players have the game, the database has nothing of it
                    return
                names = database.user_names(players | {deal.declarer_id for deal in deals})
                _json_response(self, _game_payload(number, deals, players, names))
                return

            _text_response(self, "Not found", status=404)

        def do_GET(self) -> None:  # noqa: N802
            parsed = urlparse(self.path)
            path = unquote(parsed.path)
            if path == "/" or path == "/index.html":
                html = index_path.read_text(encoding="utf-8")
                body = html.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if path == "/preferans-logo.css":
                _binary_response(self, (web_dir / path[1:]).read_bytes(), "text/css; charset=utf-8")
                return
            if path == "/preferans-logo.woff2":
                _binary_response(self, (web_dir / path[1:]).read_bytes(), "font/woff2")
                return
            if path == "/favicon.ico" or path == "/prefbuff/favicon.ico":
                icon_path = cards_dir / "favicon.ico"
                if icon_path.exists() and icon_path.is_file():
                    _binary_response(self, icon_path.read_bytes(), "image/x-icon")
                else:
                    _text_response(self, "Not found", status=404)
                return
            if path.startswith("/assets/fonts/"):
                filename = Path(path).name
                font_path = fonts_dir / filename
                if (
                    filename.endswith(".ttf")
                    and font_path.exists()
                    and font_path.is_file()
                    and font_path.resolve().parent == fonts_dir.resolve()
                ):
                    _binary_response(self, font_path.read_bytes(), "font/ttf")
                else:
                    _text_response(self, "Not found", status=404)
                return
            if path.startswith("/assets/cards/"):
                filename = Path(path).name
                card_path = cards_dir / filename
                if (
                    filename.endswith(".png")
                    and card_path.exists()
                    and card_path.is_file()
                    and card_path.resolve().parent == cards_dir.resolve()
                ):
                    _binary_response(self, card_path.read_bytes(), "image/png")
                else:
                    _text_response(self, "Not found", status=404)
                return

            if path == "/api/health":
                _json_response(self, {"ok": True})
                return

            if path == "/api/version":
                _json_response(self, {"version": store.version()})
                return

            if not path.startswith("/api/"):
                _text_response(self, "Not found", status=404)
                return

            database = store.open()
            try:
                self._get_api(database, path, parsed.query)
            finally:
                if database is not None:
                    database.close()

        def do_POST(self) -> None:  # noqa: N802
            parsed = urlparse(self.path)
            path = unquote(parsed.path)
            if not path.endswith("/api/analysis"):
                _text_response(self, "Not found", status=404)
                return
            try:
                length_header = self.headers.get("Content-Length", "")
                if not length_header.isascii() or not length_header.isdecimal():
                    raise ValueError
                length = int(length_header)
                if length > MAX_ANALYSIS_BODY:
                    self.close_connection = True
                    _json_response(self, {"error": "Request too large"}, status=413)
                    return
                deadline = time.monotonic() + ANALYSIS_BODY_TIMEOUT
                chunks = []
                remaining = length
                while remaining:
                    timeout = deadline - time.monotonic()
                    if timeout <= 0:
                        raise TimeoutError
                    self.connection.settimeout(timeout)
                    chunk = self.rfile.read1(min(remaining, 65536))
                    if not chunk:
                        raise ValueError
                    chunks.append(chunk)
                    remaining -= len(chunk)
                raw = b"".join(chunks)
            except (TimeoutError, ValueError, OSError):
                self.close_connection = True
                _json_response(self, {"error": "Invalid or incomplete request body"}, status=400)
                return
            finally:
                self.connection.settimeout(None)
            database = store.open()
            try:
                auth = self._authorize(database)
                if auth is None or database is None:
                    return
                _viewer_id, visible, has_subscription = auth
                if not has_subscription:
                    _json_response(
                        self,
                        {"error": "AI analysis needs a subscription", "subscription_required": True},
                        status=403,
                    )
                    return
                try:
                    payload = json.loads(raw.decode("utf-8") or "{}")
                except ValueError:
                    _json_response(self, {"error": "Invalid JSON"}, status=400)
                    return
                if not isinstance(payload, dict):
                    _json_response(self, {"error": "Invalid JSON"}, status=400)
                    return
                stats = payload.get("stats")
                if not isinstance(stats, dict):
                    _json_response(self, {"error": "Missing stats object"}, status=400)
                    return
                player_id = payload.get("player_id")
                if not isinstance(player_id, str) or (visible is not None and player_id not in visible):
                    _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                    return
                player_name = database.user_names([player_id]).get(player_id)
                if player_id in EXCLUDED_PLAYER_IDS:
                    player_name = None
                if player_name is None:
                    _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                    return
                raw_opponents = payload.get("opponents") if isinstance(payload.get("opponents"), dict) else {}
                if raw_opponents:
                    allowed_opponents = (
                        set(database.all_user_names()) if visible is None else visible
                    ) - EXCLUDED_PLAYER_IDS
                else:
                    allowed_opponents = set()
                opponents = {
                    pid: op for pid, op in raw_opponents.items() if pid in allowed_opponents and pid != player_id
                }
                seasons = database.seasons()
            finally:
                if database is not None:
                    database.close()  # not held while the analysis is made
            raw_season = str(payload.get("season") or "")
            selected_season = next((s for s in seasons if str(s["id"]) == raw_season), None)
            if raw_season == ALL_SEASONS:
                season_context = {"label": "All seasons", "current": False}
            elif selected_season is not None:
                season_context = {
                    "label": f"Season {selected_season['id']}",
                    "current": bool(selected_season["current"]),
                }
            else:
                current_season = seasons[-1]
                season_context = {
                    "label": f"Season {current_season['id']}",
                    "current": True,
                }
            game_totals = payload.get("gameTotals") if isinstance(payload.get("gameTotals"), dict) else {}
            language = payload.get("language") if payload.get("language") in ANALYSIS_LANGUAGES else "en"
            cache_payload = {
                "player_name": player_name,
                "season": season_context,
                "stats": stats,
                "gameTotals": game_totals,
                "opponents": opponents,
            }
            # Cache only by the selected season and the number of games played — regenerate only when
            # a new game is added for the target player or any opponent, not on every data refresh.
            cache_signature = {
                "player_name": player_name,
                "season": str(payload.get("season") or ""),
                "language": language,
                "totalGames": game_totals.get("totalGames"),
                "opponents": {
                    pid: (op.get("gameTotals") or {}).get("totalGames")
                    for pid, op in opponents.items()
                    if isinstance(op, dict)
                },
            }
            cache_blob = json.dumps(cache_signature, ensure_ascii=False, sort_keys=True)
            cache_key = hashlib.sha256(cache_blob.encode("utf-8")).hexdigest()
            if cache_key in ANALYSIS_CACHE:
                _json_response(self, {"text": ANALYSIS_CACHE[cache_key], "cached": True})
                return
            try:
                text = _call_claude(cache_payload, language)
            except Exception as exc:  # noqa: BLE001
                _json_response(self, {"error": str(exc)}, status=500)
                return
            text = _strip_leading_name(text, player_name)
            ANALYSIS_CACHE[cache_key] = text
            _json_response(self, {"text": text, "cached": False})

    return Handler


def main() -> int:
    parser = argparse.ArgumentParser(description="Preferans database viewer")
    parser.add_argument("data", help="Path to the database (game.db)")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()

    data_path = Path(args.data).resolve()
    store = DataStore(data_path=data_path)
    server = ThreadingHTTPServer((args.host, args.port), make_handler(store))
    prefdata.announce_serving("Buff", args.host, args.port, str(data_path))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
