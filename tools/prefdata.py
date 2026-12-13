# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""What the web tools of the game share: Prefbuff (tools/prefbuff) and Prefadmin (tools/prefadmin) read the same
database (SQLite, see server/src/database.hpp), only read it, and give it out over HTTP.

The season rules here mirror server/src/game_data.hpp (`seasonStandings`, `seasonHalfStars`): keep them in sync.
"""

from __future__ import annotations

import hashlib
import importlib
import json
import os
import sqlite3
import subprocess
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from types import ModuleType
from typing import Any, Iterable
from urllib.parse import parse_qs, unquote

ROOT = Path(__file__).resolve().parents[1]

_PROTOS_LOCK = threading.Lock()


def data_now() -> int:
    """Local wall-clock seconds counted as UTC, as in common/time.hpp."""
    now = time.time()
    return int(now + time.localtime(now).tm_gmtoff)


def load_protos(gen_dir: Path, protos: Iterable[str]) -> list[ModuleType]:
    """Load the deployed protobuf bundle or compile the schemas with the local protoc."""
    protos = list(protos)
    modules = [Path(proto).stem + "_pb2" for proto in protos]
    with _PROTOS_LOCK:
        if bundle := os.environ.get("PREFERANS_PROTOBUF_BUNDLE"):
            path = Path(bundle)
            if not path.is_absolute() or any(not (path / f"{name}.py").is_file() for name in modules):
                raise RuntimeError(f"Missing generated Python protobuf modules in {bundle}")
            if bundle not in sys.path:
                sys.path.insert(0, bundle)
            return [importlib.import_module(name) for name in modules]

        # The regular Python package does not ship cpp_features.proto, which pref.proto imports.
        gen_dir.mkdir(parents=True, exist_ok=True)
        protobuf_src = ROOT / "common" / "deps" / "protobuf" / "src"
        cmd = [
            "protoc",
            f"--python_out={gen_dir}",
            f"--proto_path={ROOT / 'proto'}",
            f"--proto_path={protobuf_src}",
            *(str(ROOT / "proto" / proto) for proto in protos),
            str(protobuf_src / "google" / "protobuf" / "cpp_features.proto"),
        ]
        result = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        if result.returncode != 0:
            hint = "" if protobuf_src.is_dir() else " (run: git submodule update --init --recursive)"
            raise RuntimeError(f"protoc failed{hint}: {result.stderr.strip()}")
        if str(gen_dir) not in sys.path:
            sys.path.insert(0, str(gen_dir))
        import google.protobuf  # type: ignore

        extra = gen_dir / "google" / "protobuf"
        if extra.exists() and str(extra) not in google.protobuf.__path__:
            google.protobuf.__path__.append(str(extra))
        return [importlib.import_module(name) for name in modules]


# The data is an SQLite database in the WAL mode: the tables follow GameData, a Deal is stored whole, serialized, and
# the rows are read in the order they were added. Nothing of the data is kept between the requests: the data only
# grows, and the server writes to it all the time. A request reads what it needs, by the indexes of the tables.
# Version 4 has the friend requests that wait for an answer (`friend_requests`), version 5 the pictures of the users
# (`avatars`), version 6 the administrators, the bans and the dates of the users (`users.admin`, `banned`, `created`,
# ...), the sessions (`logins`) and the history of the accounts (`events`), version 7 who is hidden from the ladder
# (`users.hidden_from_ladder`), version 8 the practice games (games against bots, see `PRACTICE_GAME_TYPE`).
DATABASE_VERSIONS = (1, 2, 3, 4, 5, 6, 7, 8)  # `PRAGMA user_version` read, as `OldestReadableDatabaseVersion`..`DatabaseVersion`


def announce_serving(name: str, host: str, port: int, *details: str) -> None:
    """The startup line of the web tools, in the form of `python3 -m http.server`:
    `Serving <Name> on <host> port <port> (<url>) with <detail> and <detail> ...`."""
    line = f"Serving {name:<4} on {host} port {port} (http://{host}:{port}/)"
    if details:
        line += " with " + " and ".join(details)
    print(line + " ...", flush=True)


def wal_path(data_path: Path) -> Path:
    return data_path.with_name(data_path.name + "-wal")


def mtime_ns(path: Path) -> int:
    try:
        return os.stat(path).st_mtime_ns
    except FileNotFoundError:
        return 0


def data_version(data_path: Path) -> int:
    """What changes with the data: the write-ahead log, which a commit is appended to, or the database file, which the
    log is moved into, whichever is the latest."""
    return max(mtime_ns(data_path), mtime_ns(wal_path(data_path)))


def open_database(data_path: Path) -> sqlite3.Connection | None:
    """The database, to be only read; nothing when the file is missing or empty, which is no data yet."""
    try:
        if os.stat(data_path).st_size == 0:
            return None
    except FileNotFoundError:
        return None
    uri = "file:" + urllib.parse.quote(str(data_path)) + "?mode=ro"
    db = sqlite3.connect(uri, uri=True, isolation_level=None, timeout=5, check_same_thread=False)
    try:
        version = db.execute("PRAGMA user_version").fetchone()[0]
        if version not in DATABASE_VERSIONS:
            raise RuntimeError(f"{data_path} is not a database of the game: its version is {version}")
    except BaseException:
        db.close()
        raise
    return db


# Seasons mirror server/src/game_data.hpp: a season owns the games with IDs in [first_game_id, the next season's
# first_game_id), the last season is the current one, and no seasons at all means that everything belongs to the
# implicit season #1.
FIRST_SEASON_ID = 1
# The leagues of a finished season, as `leagueForPlace` in common/common.hpp: a season ranks everyone who has played
# a game in it; place 1 is the champion, then each league goes to the place that is its share
# of the ranked players (rounded up), the rest are bronze. Their names are the names of `League` in proto/pref.proto.
LEAGUE_BANDS = (("diamond", 2), ("platinum", 10), ("gold", 34), ("silver", 60))
LEAGUES = ("bronze", "silver", "gold", "platinum", "diamond", "champion")  # the lowest first
ALL_SEASONS = "all"
# `user_games.game_type` of a game against bots, `GameType::PRACTICE_GAME` of proto/pref.proto: it takes an ID like any
# game, but it counts for no season, standings, league or award (`isPracticeGame` of game_data.hpp), so every query
# that makes those leaves it out (`RANKED_GAME`); Prefbuff shows the practice games apart (`PRACTICE_GAME`).
PRACTICE_GAME_TYPE = 2
RANKED_GAME = f"game_type <> {PRACTICE_GAME_TYPE}"
PRACTICE_GAME = f"game_type = {PRACTICE_GAME_TYPE}"
# The games of a season are the ones with the IDs in [first, last): a season starts with its first game and ends where
# the next one starts, and the first one has whatever is before it as well. As `seasonGameIds` of the game server.
ANY_GAME = (-(2**63), 2**63 - 1)


def season_id_by_game_id(seasons: list[dict[str, Any]], game_id: int) -> int:
    result = seasons[0]["id"]
    for season in seasons:
        if game_id < season["first_game_id"]:
            break
        result = season["id"]
    return result


def rank_standings(standings: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """The table of a season: the best MMR first, players with equal MMR share a place."""
    standings.sort(key=lambda row: (-row["mmr"], row["player_name"], row["player_id"]))
    for index, row in enumerate(standings):
        is_tied = index > 0 and row["mmr"] == standings[index - 1]["mmr"]
        row["place"] = standings[index - 1]["place"] if is_tied else index + 1
    return standings


def league_for_place(place: int, ranked: int) -> str | None:
    if place <= 0 or place > ranked:
        return None
    if place == 1:
        return "champion"
    for league, percent in LEAGUE_BANDS:
        if place <= (ranked * percent + 99) // 100:
            return league
    return "bronze"


def season_leagues(standings: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    """The award of every ranked player of a finished season: the league, the place and how many were ranked."""
    ranked = rank_standings([dict(row) for row in standings if row["games"] > 0])
    if not ranked:
        return {}
    is_level = ranked[0]["mmr"] == ranked[-1]["mmr"]  # all the players are level: all are bronze, nobody wins
    return {
        row["player_id"]: {
            "league": "bronze" if is_level else league_for_place(row["place"], len(ranked)),
            "place": row["place"],
            "ranked": len(ranked),
        }
        for row in ranked
    }


def latest_league(awards: list[dict[str, Any]]) -> str | None:
    """The league of the latest season the player was ranked in, as `latestLeague`."""
    return max(awards, key=lambda award: award["season"])["league"] if awards else None


def champion_titles(awards: list[dict[str, Any]]) -> int:
    return sum(award["league"] == "champion" for award in awards)


def parse_season(seasons: list[dict[str, Any]], query: str) -> tuple[bool, int | None]:
    """Returns (ok, season ID); the ID is None for all the seasons. No season in the query means the current one."""
    raw = parse_qs(query).get("season", [""])[0].strip()
    if raw in ("", "current"):
        return True, seasons[-1]["id"]
    if raw == ALL_SEASONS:
        return True, None
    if raw.isascii() and raw.isdigit() and any(season["id"] == int(raw) for season in seasons):
        return True, int(raw)
    return False, None


class DataView:
    """What one request reads, as one view of the data: the server may be writing meanwhile. Only read."""

    def __init__(self, db: sqlite3.Connection) -> None:
        self.db = db
        self.db.execute("BEGIN")
        self._seasons: list[dict[str, Any]] | None = None

    def close(self) -> None:
        self.db.close()

    def version(self) -> int:
        return self.db.execute("PRAGMA user_version").fetchone()[0]

    def seasons(self) -> list[dict[str, Any]]:
        """The seasons in their order, the last one is current; the implicit season #1 when there are none."""
        if self._seasons is None:
            seasons = [
                {"id": season_id, "first_game_id": first_game_id, "started": started}
                for season_id, first_game_id, started in self.db.execute(
                    "SELECT id, first_game_id, started FROM seasons ORDER BY id"
                )
            ] or [{"id": FIRST_SEASON_ID, "first_game_id": 1, "started": 0}]
            for index, season in enumerate(seasons):
                season["current"] = index + 1 == len(seasons)
                season["games"] = (
                    ANY_GAME[0] if index == 0 else season["first_game_id"],
                    ANY_GAME[1] if season["current"] else seasons[index + 1]["first_game_id"],
                )
            self._seasons = seasons
        return self._seasons

    def games_of(self, season_id: int | None) -> tuple[int, int]:
        """The range of the game IDs of the season, of all the seasons for None."""
        return next((s["games"] for s in self.seasons() if s["id"] == season_id), ANY_GAME)

    def season_dates(self, season: dict[str, Any]) -> tuple[int | None, int | None]:
        """A season is shown as started with its first game and ended with its last one, None without games."""
        return self.db.execute(
            "SELECT min(timestamp), max(timestamp) FROM user_games WHERE game_id >= ? AND game_id < ? "
            f"AND {RANKED_GAME} AND timestamp > 0 AND player_id IN (SELECT player_id FROM users)",
            season["games"],
        ).fetchone()

    def season_standings(self, season: dict[str, Any]) -> list[dict[str, Any]]:
        """The table of a season: only the users who played in it, the best MMR first."""
        return rank_standings(
            [
                {"player_id": player_id, "player_name": player_name, "mmr": mmr, "games": games}
                for player_id, player_name, mmr, games in self.db.execute(
                    "SELECT g.player_id, u.player_name, sum(g.mmr), count(*) FROM user_games g "
                    "JOIN users u ON u.player_id = g.player_id WHERE g.game_id >= ? AND g.game_id < ? "
                    f"AND g.{RANKED_GAME} GROUP BY g.player_id",
                    season["games"],
                )
            ]
        )

    def user_names(self, player_ids: Iterable[str]) -> dict[str, str]:
        """The names of the players that are users, in the order of the users."""
        ids = sorted(set(player_ids))
        return dict(
            self.db.execute(
                f"SELECT player_id, player_name FROM users WHERE player_id IN ({', '.join('?' * len(ids))}) "
                "ORDER BY id",
                ids,
            )
        )


# What the finished seasons give: the leagues of their players, and when they were played. It takes all the games of all
# their players, and a finished season doesn't change while the game server runs, so it is made once for the seasons
# as they are, and again when a season is added or removed. Whoever changes the games of a finished season with
# pref-cli starts the tool again.
_FINISHED_SEASONS: tuple[Any, dict[str, Any]] | None = None
_FINISHED_SEASONS_LOCK = threading.Lock()


def finished_seasons(view: DataView) -> dict[str, Any]:
    """`awards`: per player, the seasons but the current one they were ranked in ({season, league, place, ranked});
    `dates`: (started, ended) per season."""
    global _FINISHED_SEASONS
    seasons = view.seasons()
    key = tuple((season["id"], season["first_game_id"]) for season in seasons)
    with _FINISHED_SEASONS_LOCK:
        if _FINISHED_SEASONS is None or _FINISHED_SEASONS[0] != key:
            awards: dict[str, list[dict[str, int]]] = {}
            dates = {}
            for season in seasons:
                if season["current"]:
                    continue
                dates[season["id"]] = view.season_dates(season)
                for player_id, award in season_leagues(view.season_standings(season)).items():
                    awards.setdefault(player_id, []).append({"season": season["id"], **award})
            _FINISHED_SEASONS = (key, {"awards": awards, "dates": dates})
        return _FINISHED_SEASONS[1]


def cookie(header: str, name: str) -> str:
    for part in header.split(";"):
        key, sep, value = part.strip().partition("=")
        if sep and key == name:
            return unquote(value)
    return ""


def hash_auth_token(token: str) -> str | None:
    """The token of a client as the server keeps it (BLAKE2b-256 of its bytes, in hex), None when it isn't one."""
    try:
        raw = bytes.fromhex(token)
    except ValueError:
        return None
    return hashlib.blake2b(raw, digest_size=32).hexdigest()


def safe_write(
    handler: BaseHTTPRequestHandler,
    status: int,
    content_type: str,
    body: bytes,
    headers: dict[str, str] | None = None,
) -> None:
    try:
        handler.send_response(status)
        handler.send_header("Content-Type", content_type)
        handler.send_header("Content-Length", str(len(body)))
        for name, value in (headers or {}).items():
            handler.send_header(name, value)
        handler.end_headers()
        handler.wfile.write(body)
    except (BrokenPipeError, ConnectionResetError):
        pass


def json_response(handler: BaseHTTPRequestHandler, payload: Any, status: int = 200, **kwargs: Any) -> None:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    safe_write(handler, status, "application/json; charset=utf-8", body, **kwargs)


def text_response(handler: BaseHTTPRequestHandler, text: str, status: int = 200, **kwargs: Any) -> None:
    safe_write(handler, status, "text/plain; charset=utf-8", text.encode("utf-8"), **kwargs)


def binary_response(
    handler: BaseHTTPRequestHandler, body: bytes, content_type: str, status: int = 200, **kwargs: Any
) -> None:
    safe_write(handler, status, content_type, body, **kwargs)


def file_in(directory: Path, filename: str, suffix: str) -> Path | None:
    """The file of the directory with the name and the suffix, nothing outside of it"""
    path = directory / Path(filename).name
    if filename.endswith(suffix) and path.is_file() and path.resolve().parent == directory.resolve():
        return path
    return None
