#!/usr/bin/env python3
"""Simple web viewer for the database of preferans (SQLite, see server/src/database.hpp)."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, unquote, urlparse


ANALYSIS_CACHE: dict[str, str] = {}
ANALYSIS_MODEL = os.environ.get("PREFBUFF_ANALYSIS_MODEL", "claude-sonnet-4-6")
ANALYSIS_SYSTEM_PROMPT = (
    "You are an experienced Preferans analyst (3-player Russian variant).\n"
    "Input JSON: `player_name`, `season`, `stats`, `gameTotals` for the target player; "
    "`opponents` maps other players to the same structure. All played the same deals, so comparisons are valid.\n\n"
    "`gameTotals`: `totalGames`, `totalMmr` (PRIMARY rating metric — base final conclusions on it), "
    "`gameProfitabilityPct` (positive MMR / total absolute MMR across games), `totalDump`, `totalPool`, `totalWhists`.\n\n"
    "`stats`: `handsCount`, `dealsPositive`, `dealsNegative`, "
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


def _call_claude(stats_payload: dict[str, Any]) -> str:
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
                "content": f"Player statistics (JSON):\n{json.dumps(stats_payload, ensure_ascii=False)}",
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


ROOT = Path(__file__).resolve().parents[2]
PREF_PB2 = None
EXCLUDED_PLAYER_IDS = {
    "f427c3ed-025c-4f12-af1c-b0bab1ebbba6",
}

def _load_pref_pb2() -> Any:
    gen_dir = Path(__file__).with_name("_generated")
    gen_dir.mkdir(parents=True, exist_ok=True)
    pref_proto = ROOT / "proto" / "pref.proto"
    cpp_features_proto = ROOT / "client" / "deps" / "protobuf" / "src" / "google" / "protobuf" / "cpp_features.proto"
    cmd = [
        "protoc",
        f"--python_out={gen_dir}",
        f"--proto_path={ROOT / 'proto'}",
        f"--proto_path={ROOT / 'client' / 'deps' / 'protobuf' / 'src'}",
        str(pref_proto),
        str(cpp_features_proto),
    ]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if str(gen_dir) not in sys.path:
        sys.path.insert(0, str(gen_dir))

    import google.protobuf  # type: ignore

    extra_google_protobuf = gen_dir / "google" / "protobuf"
    if extra_google_protobuf.exists() and str(extra_google_protobuf) not in google.protobuf.__path__:
        google.protobuf.__path__.append(str(extra_google_protobuf))

    import pref_pb2  # type: ignore

    return pref_pb2


# Seasons mirror server/src/game_data.hpp: a season owns the games with IDs in
# [first_game_id, the next season's first_game_id), the last season is the current one,
# and no seasons at all means that everything belongs to the implicit season #1.
FIRST_SEASON_ID = 1
WINNER_HALF_STARS = 2
RUNNER_UP_HALF_STARS = 1
ALL_SEASONS = "all"


def _season_id_by_game_id(seasons: list[dict[str, Any]], game_id: int) -> int:
    result = seasons[0]["id"]
    for season in seasons:
        if game_id < season["first_game_id"]:
            break
        result = season["id"]
    return result


def _load_seasons(game_data: Any) -> list[dict[str, Any]]:
    seasons = [{"id": season.id, "first_game_id": season.first_game_id} for season in game_data.seasons]
    if not seasons:
        seasons = [{"id": FIRST_SEASON_ID, "first_game_id": 1}]
    for index, season in enumerate(seasons):
        season["current"] = index + 1 == len(seasons)
    # A season is shown as started with its first game and ended with its last one, None without games
    timestamps: dict[int, list[int]] = {}
    for user in game_data.users:
        for g in user.games:
            if g.timestamp > 0:
                timestamps.setdefault(_season_id_by_game_id(seasons, g.id), []).append(g.timestamp)
    for season in seasons:
        played = timestamps.get(season["id"])
        season["started"] = min(played) if played else None
        season["ended"] = max(played) if played else None
    return seasons


def _season_standings(game_data: Any, seasons: list[dict[str, Any]], season_id: int) -> list[dict[str, Any]]:
    """The table of a season: only the users who played in it, the best MMR first."""
    standings = []
    for user in game_data.users:
        games = [g for g in user.games if _season_id_by_game_id(seasons, g.id) == season_id]
        if not games:
            continue
        standings.append(
            {
                "player_id": user.player_id,
                "player_name": user.player_name,
                "mmr": sum(g.mmr for g in games),
                "games": len(games),
            }
        )
    standings.sort(key=lambda row: (-row["mmr"], row["player_name"], row["player_id"]))
    for index, row in enumerate(standings):
        is_tied = index > 0 and row["mmr"] == standings[index - 1]["mmr"]
        row["place"] = standings[index - 1]["place"] if is_tied else index + 1
    return standings


def _season_half_stars(standings: list[dict[str, Any]]) -> dict[str, int]:
    """A star (two halves) for a season won, half a star for a season finished second."""
    if not standings or standings[0]["mmr"] == standings[-1]["mmr"]:
        return {}  # all the players are level: nobody is awarded
    by_place = {1: WINNER_HALF_STARS, 2: RUNNER_UP_HALF_STARS}
    return {row["player_id"]: by_place[row["place"]] for row in standings if row["place"] in by_place}


def _load_awards(game_data: Any, seasons: list[dict[str, Any]]) -> dict[str, list[dict[str, int]]]:
    """Awards per player for the finished seasons, i.e., all but the current one."""
    awards: dict[str, list[dict[str, int]]] = {}
    for season in seasons:
        if season["current"]:
            continue
        standings = _season_standings(game_data, seasons, season["id"])
        places = {row["player_id"]: row["place"] for row in standings}
        for player_id, half_stars in _season_half_stars(standings).items():
            awards.setdefault(player_id, []).append(
                {"season": season["id"], "place": places[player_id], "half_stars": half_stars}
            )
    return awards


def _parse_season(data: dict[str, Any], query: str) -> tuple[bool, int | None]:
    """Returns (ok, season ID); the ID is None for all the seasons. No season in the query means the current one."""
    raw = parse_qs(query).get("season", [""])[0].strip()
    if raw in ("", "current"):
        return True, data["seasons"][-1]["id"]
    if raw == ALL_SEASONS:
        return True, None
    if raw.isascii() and raw.isdigit() and any(season["id"] == int(raw) for season in data["seasons"]):
        return True, int(raw)
    return False, None


def _season_games(user: dict[str, Any], season_id: int | None) -> list[dict[str, Any]]:
    return [g for g in user["games"] if season_id is None or g["season"] == season_id]


PLAYER_ID_COOKIE = "preferans_player_id"
AUTH_TOKEN_COOKIE = "preferans_auth_token"


def _cookie(header: str, name: str) -> str:
    for part in header.split(";"):
        key, sep, value = part.strip().partition("=")
        if sep and key == name:
            return unquote(value)
    return ""


def _hash_auth_token(token: str) -> str | None:
    try:
        raw = bytes.fromhex(token)
    except ValueError:
        return None
    return hashlib.blake2b(raw, digest_size=32).hexdigest()


def _authenticate(data: dict[str, Any], player_id: str, token: str) -> str | None:
    if not player_id or not token:
        return None
    token_hash = _hash_auth_token(token)
    if token_hash is None or token_hash not in data["auth_tokens"].get(player_id, ()):
        return None
    return player_id


def _visible_player_ids(data: dict[str, Any], viewer_id: str) -> frozenset[str]:
    return frozenset({viewer_id}) | data["friends"].get(viewer_id, frozenset())


# The data is an SQLite database in the WAL mode, see server/src/database.hpp: the tables follow GameData, a Deal is
# stored whole, serialized, and the rows are read in the order they were added. Keep them in sync.
# The games with their deals are most of the data and only grow: they are not loaded with the rest (as
# `Games::None` there), the deals of a game are read when the game is asked for (`_load_game`, as `readGame`).
DATABASE_VERSION = 1  # `PRAGMA user_version`


def _wal_path(data_path: Path) -> Path:
    return data_path.with_name(data_path.name + "-wal")


def _open_database(data_path: Path) -> sqlite3.Connection | None:
    """The database, to be only read; nothing when the file is missing or empty, which is no data yet."""
    try:
        if os.stat(data_path).st_size == 0:
            return None
    except FileNotFoundError:
        return None
    uri = "file:" + urllib.parse.quote(str(data_path)) + "?mode=ro"
    db = sqlite3.connect(uri, uri=True, isolation_level=None, timeout=5)
    try:
        version = db.execute("PRAGMA user_version").fetchone()[0]
        if version != DATABASE_VERSION:
            raise RuntimeError(f"{data_path} is not a database of the game: its version is {version}")
    except BaseException:
        db.close()
        raise
    return db


def _load_game_data(data_path: Path) -> Any:
    """The data of the database without the games, as one view of it: the server may be writing meanwhile."""
    game_data = PREF_PB2.GameData()
    db = _open_database(data_path)
    if db is None:
        return game_data  # no data yet
    try:
        db.execute("BEGIN")
        users_by_id: dict[str, Any] = {}
        for player_id, player_name, password, user_version in db.execute(
            "SELECT player_id, player_name, password, version FROM users ORDER BY id"
        ):
            user = game_data.users.add(
                player_id=player_id, player_name=player_name, password=password, version=user_version
            )
            users_by_id.setdefault(player_id, user)
        for player_id, token in db.execute("SELECT player_id, token FROM auth_tokens ORDER BY rowid"):
            if (user := users_by_id.get(player_id)) is not None:
                user.auth_tokens.append(token)
        for player_id, friend_id in db.execute("SELECT player_id, friend_id FROM friends ORDER BY rowid"):
            if (user := users_by_id.get(player_id)) is not None:
                user.friends.append(friend_id)
        for player_id, game_id, game_type, timestamp, duration, pool, dump, whists, mmr in db.execute(
            "SELECT player_id, game_id, game_type, timestamp, duration, pool, dump, whists, mmr "
            "FROM user_games ORDER BY rowid"
        ):
            if (user := users_by_id.get(player_id)) is not None:
                user.games.add(
                    id=game_id,
                    game_type=game_type,
                    timestamp=timestamp,
                    duration=duration,
                    pool=pool,
                    dump=dump,
                    whists=whists,
                    mmr=mmr,
                )
        for season_id, started, first_game_id in db.execute(
            "SELECT id, started, first_game_id FROM seasons ORDER BY id"
        ):
            game_data.seasons.add(id=season_id, started=started, first_game_id=first_game_id)
        db.execute("COMMIT")
    finally:
        db.close()
    return game_data


def _parse_game_id(text: str) -> int | None:
    """A game ID as the server gives them out: a positive 32-bit number, written as it is printed."""
    if not (text.isascii() and text.isdigit()) or len(text) > 10:
        return None
    game_id = int(text)
    return game_id if str(game_id) == text and 0 < game_id < 2**31 else None


def _load_game(data_path: Path, game_id: int) -> list[Any] | None:
    """The deals of the game, in the order they were added; None when the database has no such game."""
    db = _open_database(data_path)
    if db is None:
        return None
    try:
        db.execute("BEGIN")
        is_known = db.execute("SELECT 1 FROM games WHERE id = ?", (game_id,)).fetchone() is not None
        deals = []
        for (data,) in db.execute("SELECT data FROM deals WHERE game_id = ? ORDER BY rowid", (game_id,)):
            deal = PREF_PB2.Deal()
            deal.ParseFromString(data)
            deals.append(deal)
        db.execute("COMMIT")
    finally:
        db.close()
    return deals if is_known or deals else None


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
                "declarer_name": user_names_by_id.get(deal.declarer_id, deal.declarer_id),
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
        "player_names": {pid: user_names_by_id.get(pid, pid) for pid in sorted(players)},
    }


def _mtime_ns(path: Path) -> int:
    try:
        return os.stat(path).st_mtime_ns
    except FileNotFoundError:
        return 0


@dataclass
class DataStore:
    data_path: Path
    _mtime_ns: int | None = None
    _payload: dict[str, Any] = field(default_factory=dict)
    _lock: threading.Lock = field(default_factory=threading.Lock)

    def get(self) -> dict[str, Any]:
        try:
            os.stat(self.data_path)
        except FileNotFoundError:
            return {
                "users": [],
                "users_by_id": {},
                "user_names_by_id": {},
                "game_players": {},
                "auth_tokens": {},
                "friends": {},
                "seasons": [{"id": FIRST_SEASON_ID, "started": None, "ended": None, "current": True, "first_game_id": 1}],
                "error": f"Data file not found: {self.data_path}",
            }
        with self._lock:
            current_mtime = self.version()  # before the load: a change during it is picked up by the next one
            if self._mtime_ns != current_mtime:
                self._payload = self._load()
                self._mtime_ns = current_mtime
            return self._payload

    def version(self) -> int:
        # The data changes with the write-ahead log, which a commit is appended to, or with the database file, which
        # the log is moved into: whichever is the latest.
        return max(_mtime_ns(self.data_path), _mtime_ns(_wal_path(self.data_path)))

    def _load(self) -> dict[str, Any]:
        global PREF_PB2
        if PREF_PB2 is None:
            PREF_PB2 = _load_pref_pb2()
        game_data = _load_game_data(self.data_path)

        seasons = _load_seasons(game_data)
        awards = _load_awards(game_data, seasons)
        users = []
        user_names_by_id = {}
        auth_tokens = {}
        friends = {}
        game_players: dict[str, set[str]] = {}
        for user in game_data.users:
            user_names_by_id[user.player_id] = user.player_name
            auth_tokens[user.player_id] = frozenset(user.auth_tokens)
            friends[user.player_id] = frozenset(user.friends)
            for g in user.games:
                game_players.setdefault(str(g.id), set()).add(user.player_id)
            if user.player_id in EXCLUDED_PLAYER_IDS:
                continue
            users.append(
                {
                    "player_id": user.player_id,
                    "player_name": user.player_name,
                    "half_stars": sum(award["half_stars"] for award in awards.get(user.player_id, ())),
                    "awards": awards.get(user.player_id, []),
                    "games": [
                        {
                            "id": g.id,
                            "season": _season_id_by_game_id(seasons, g.id),
                            "game_type": PREF_PB2.GameType.Name(g.game_type),
                            "timestamp": g.timestamp,
                            "duration": g.duration,
                            "pool": g.pool,
                            "dump": g.dump,
                            "whists": g.whists,
                            "mmr": g.mmr,
                        }
                        for g in sorted(user.games, key=lambda v: v.id, reverse=True)
                    ],
                }
            )

        return {
            "seasons": seasons,
            "users": users,
            "users_by_id": {u["player_id"]: u for u in users},
            "user_names_by_id": user_names_by_id,  # of everyone, the excluded ones as well
            "game_players": {gid: frozenset(pids) for gid, pids in game_players.items()},
            "auth_tokens": auth_tokens,
            "friends": friends,
        }


def _safe_write(handler: BaseHTTPRequestHandler, status: int, content_type: str, body: bytes) -> None:
    try:
        handler.send_response(status)
        handler.send_header("Content-Type", content_type)
        handler.send_header("Content-Length", str(len(body)))
        handler.end_headers()
        handler.wfile.write(body)
    except (BrokenPipeError, ConnectionResetError):
        pass


def _json_response(handler: BaseHTTPRequestHandler, payload: Any, status: int = 200) -> None:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    _safe_write(handler, status, "application/json; charset=utf-8", body)


def _text_response(handler: BaseHTTPRequestHandler, text: str, status: int = 200) -> None:
    _safe_write(handler, status, "text/plain; charset=utf-8", text.encode("utf-8"))


def _binary_response(handler: BaseHTTPRequestHandler, body: bytes, content_type: str, status: int = 200) -> None:
    _safe_write(handler, status, content_type, body)


def make_handler(store: DataStore):
    index_path = Path(__file__).with_name("index.html")
    cards_dir = Path(__file__).with_name("cards")
    fonts_dir = Path(__file__).resolve().parents[2] / "client" / "resources" / "fonts"

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_: Any) -> None:
            return

        def _authorize(self, data: dict[str, Any]) -> frozenset[str] | None:
            """Returns the player IDs visible to the viewer, or sends 401 and returns None."""
            cookies = self.headers.get("Cookie", "")
            viewer_id = _authenticate(
                data, _cookie(cookies, PLAYER_ID_COOKIE), _cookie(cookies, AUTH_TOKEN_COOKIE)
            )
            if viewer_id is None:
                _json_response(self, {"error": "Log in to Preferans to view stats"}, status=401)
                return None
            return _visible_player_ids(data, viewer_id)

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

            data = store.get()
            visible = self._authorize(data)
            if visible is None:
                return

            if path == "/api/seasons":
                _json_response(
                    self,
                    [
                        {key: season[key] for key in ("id", "started", "ended", "current")}
                        for season in data["seasons"]
                    ],
                )
                return

            season_ok, season_id = _parse_season(data, parsed.query)
            if not season_ok:
                _json_response(self, {"error": "Unknown season"}, status=400)
                return

            if path == "/api/users":
                users = []
                for user in data["users"]:
                    if user["player_id"] not in visible:
                        continue
                    games = _season_games(user, season_id)
                    users.append(
                        {
                            "player_id": user["player_id"],
                            "player_name": user["player_name"],
                            "games_count": len(games),
                            "total_mmr": sum(g["mmr"] for g in games),
                            "half_stars": user["half_stars"],
                            "awards": user["awards"],
                        }
                    )
                users.sort(key=lambda u: (-u["total_mmr"], u["player_name"].lower()))
                _json_response(self, users)
                return

            if path.startswith("/api/users/") and path.endswith("/games"):
                player_id = path[len("/api/users/") : -len("/games")].strip("/")
                if player_id not in visible:
                    _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                    return
                user = data["users_by_id"].get(player_id)
                if user is None:
                    _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                    return
                _json_response(self, _season_games(user, season_id))
                return

            if path.startswith("/api/games/"):
                # the deals are not in the data: the ones of this game are read from the database now
                game_id = path.split("/")[-1]
                number = _parse_game_id(game_id)
                deals = _load_game(store.data_path, number) if number is not None else None
                players = set(data["game_players"].get(game_id, frozenset())) | _game_players(deals or [])
                if not (players & visible):
                    _json_response(self, {"error": "Only friends can see each other's games"}, status=403)
                    return
                if deals is None:
                    _json_response(self, None)  # the players have the game, the database has nothing of it
                    return
                _json_response(self, _game_payload(number, deals, players, data["user_names_by_id"]))
                return

            _text_response(self, "Not found", status=404)

        def do_POST(self) -> None:  # noqa: N802
            parsed = urlparse(self.path)
            path = unquote(parsed.path)
            if not path.endswith("/api/analysis"):
                _text_response(self, "Not found", status=404)
                return
            length = int(self.headers.get("Content-Length") or 0)
            raw = self.rfile.read(length) if length > 0 else b""
            try:
                payload = json.loads(raw.decode("utf-8") or "{}")
            except ValueError:
                _json_response(self, {"error": "Invalid JSON"}, status=400)
                return
            stats = payload.get("stats")
            if not isinstance(stats, dict):
                _json_response(self, {"error": "Missing stats object"}, status=400)
                return
            data = store.get()
            visible = self._authorize(data)
            if visible is None:
                return
            player_id = payload.get("player_id")
            if not isinstance(player_id, str) or player_id not in visible:
                _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                return
            user = data["users_by_id"].get(player_id)
            if user is None:
                _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                return
            player_name = user["player_name"]
            raw_season = str(payload.get("season") or "")
            selected_season = next(
                (s for s in data["seasons"] if str(s["id"]) == raw_season), None
            )
            if raw_season == ALL_SEASONS:
                season_context = {"label": "All seasons", "current": False}
            elif selected_season is not None:
                season_context = {
                    "label": f"Season {selected_season['id']}",
                    "current": bool(selected_season["current"]),
                }
            else:
                current_season = data["seasons"][-1]
                season_context = {
                    "label": f"Season {current_season['id']}",
                    "current": True,
                }
            opponents = payload.get("opponents") if isinstance(payload.get("opponents"), dict) else {}
            opponents = {pid: op for pid, op in opponents.items() if pid in visible and pid != player_id}
            game_totals = payload.get("gameTotals") if isinstance(payload.get("gameTotals"), dict) else {}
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
                text = _call_claude(cache_payload)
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
    print(f"Serving {data_path} at http://{args.host}:{args.port}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
