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
import re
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


def sidebar_href(request: BaseHTTPRequestHandler, path: str, port: int | None) -> str:
    """Use the nginx path by default, or another port on the browser's host for run.sh."""
    host = re.fullmatch(r"(\[[0-9a-fA-F:.]+\]|[a-zA-Z0-9.-]+)(?::[0-9]+)?", request.headers.get("Host", ""))
    return f"//{host[1]}:{port}/" if port is not None and host else path


def data_now() -> int:
    """UTC seconds since the epoch, the clock of the data (common/time.hpp)."""
    return int(time.time())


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
# Version 9 stores deals as serialized `StoredDeal` instead of `Deal` (see `deal_from_row`, `deal_to_row`).
# Version 10 adds `live_state`, written by the server on clean stop and deleted on next start (not read by tools).
COMPACT_DEALS_DATABASE_VERSION = 9
DATABASE_VERSIONS = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10)  # `PRAGMA user_version` read, as `OldestReadableDatabaseVersion`..`DatabaseVersion`

# Compact deal storage lookup tables: append-only, mirrored from server/src/deal_storage.hpp
# (verified by tests/test_deal_storage.py).
DEAL_STORAGE_RANKS = ("7", "8", "9", "10", "jack", "queen", "king", "ace")
DEAL_STORAGE_SUITS = ("spades", "clubs", "diamonds", "hearts")
DEAL_STORAGE_CHOICES = (
    "",
    "Pass",
    "Whist",
    "Half-whist",
    "PassWhist",
    "PassPass",
    "Misère",
    "Mis.WT",
    "9 WT",
    "Openly",
    "Closed",
    "Catch",
    "Check",
    "Trust",
    "6♠", "6♣", "6♦", "6♥", "6",
    "7♠", "7♣", "7♦", "7♥", "7",
    "8♠", "8♣", "8♦", "8♥", "8",
    "9♠", "9♣", "9♦", "9♥", "9",
    "10♠", "10♣", "10♦", "10♥", "10",
)
DEAL_STORAGE_MAX_PLAYERS = 7

_DEAL_ID_TO_CARD = tuple(
    f"{rank}_of_{suit}" for suit in DEAL_STORAGE_SUITS for rank in DEAL_STORAGE_RANKS
)
_DEAL_CARD_TO_ID = {card: index for index, card in enumerate(_DEAL_ID_TO_CARD)}
_DEAL_CHOICE_TO_ID = {choice: index for index, choice in enumerate(DEAL_STORAGE_CHOICES)}
_LOWER_HEX_CHARS = frozenset("0123456789abcdef")


def _encode_deal_player_id(player_id: str) -> bytes | None:
    if not player_id:
        return None
    if (
        len(player_id) == 36
        and player_id[8] == "-"
        and player_id[13] == "-"
        and player_id[18] == "-"
        and player_id[23] == "-"
    ):
        hex_part = player_id[:8] + player_id[9:13] + player_id[14:18] + player_id[19:23] + player_id[24:]
        if all(ch in _LOWER_HEX_CHARS for ch in hex_part):
            return bytes.fromhex(hex_part)
    encoded = player_id.encode("utf-8")
    if len(encoded) == 16:
        return None  # ambiguous with raw 16-byte UUID
    return encoded


def _decode_deal_player_id(raw: bytes) -> str:
    if not raw:
        raise ValueError("empty player entry in StoredDeal")
    if len(raw) == 16:
        h = raw.hex()
        return f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}"
    return raw.decode("utf-8")


def _decode_map_player_refs(
    encoded: bytes, entry_count: int, player_count: int, field_name: str
) -> list[int] | range | bytes:
    if not encoded:
        if entry_count > player_count:
            raise ValueError(f"{field_name} has {entry_count} entries for {player_count} players")
        return range(1, entry_count + 1)
    if len(encoded) != entry_count:
        raise ValueError(f"{field_name} size {len(encoded)} does not match {entry_count} entries")
    if max(encoded) > player_count:
        raise ValueError(f"{field_name} player ref {max(encoded)} out of range ({player_count})")
    if len(set(encoded)) != entry_count:
        raise ValueError(f"duplicate player ref in {field_name}")
    return encoded


def _is_sequential_refs(refs: list[int]) -> bool:
    return all(ref == index + 1 for index, ref in enumerate(refs))


def unpack_deal(pb: ModuleType, stored: Any) -> Any:
    """Decode a `StoredDeal` message into a `Deal`, raising on malformed data."""
    deal = pb.Deal()
    if stored.HasField("legacy"):
        if len(stored.ListFields()) != 1:
            raise ValueError("StoredDeal has both legacy and compact fields set")
        deal.ParseFromString(stored.legacy)
        return deal

    raw_players = stored.players
    if len(raw_players) > DEAL_STORAGE_MAX_PLAYERS:
        raise ValueError(f"StoredDeal has too many players: {len(raw_players)}")
    players = [_decode_deal_player_id(raw) for raw in raw_players]
    player_count = len(players)
    if len(set(players)) != player_count:
        raise ValueError("duplicate player ID in StoredDeal")
    player_table = ("", *players)

    table_order_size = stored.table_order_size if stored.HasField("table_order_size") else 0
    if table_order_size > player_count:
        raise ValueError(f"table_order_size {table_order_size} exceeds player count {player_count}")
    if table_order_size:
        deal.table_order.extend(players[:table_order_size])

    id_to_card = _DEAL_ID_TO_CARD
    choices = DEAL_STORAGE_CHOICES
    n_choices = len(choices)

    if stored.HasField("id"):
        deal.id = stored.id
    if stored.HasField("declarer"):
        ref = stored.declarer
        if ref > player_count:
            raise ValueError(f"declarer player ref {ref} out of range ({player_count})")
        deal.declarer_id = player_table[ref]
    if stored.HasField("contract"):
        choice = stored.contract
        if choice >= n_choices:
            raise ValueError(f"invalid contract choice id {choice}")
        deal.contract = choices[choice]
    if stored.HasField("forehand"):
        ref = stored.forehand
        if ref > player_count:
            raise ValueError(f"forehand player ref {ref} out of range ({player_count})")
        deal.forehand_id = player_table[ref]
    if stored.HasField("end"):
        deal.end = stored.end
    if stored.HasField("server_version"):
        deal.server_version = stored.server_version
    if stored.HasField("offer_player"):
        ref = stored.offer_player
        if ref > player_count:
            raise ValueError(f"offer_player ref {ref} out of range ({player_count})")
        deal.offer_player_id = player_table[ref]
    if stored.HasField("offer_tricks"):
        deal.offer_tricks = stored.offer_tricks

    talon = stored.talon
    if talon:
        if max(talon) >= 32:
            raise ValueError(f"invalid card id {max(talon)}")
        deal.talon.extend([id_to_card[c] for c in talon])
    discarded = stored.discarded
    if discarded:
        if max(discarded) >= 32:
            raise ValueError(f"invalid card id {max(discarded)}")
        deal.discarded_cards.extend([id_to_card[c] for c in discarded])

    hand_cards = stored.hand_cards
    if hand_cards:
        hand_refs = _decode_map_player_refs(stored.hand_players, len(hand_cards), player_count, "hand_players")
        hands = deal.hands
        for ref, hand_bytes in zip(hand_refs, hand_cards):
            if hand_bytes:
                if max(hand_bytes) >= 32:
                    raise ValueError(f"invalid card id {max(hand_bytes)}")
                hands[player_table[ref]].cards.extend([id_to_card[c] for c in hand_bytes])
            else:
                _ = hands[player_table[ref]]
    elif stored.hand_players:
        raise ValueError("hand_players size does not match 0 entries")

    decisions_bytes = stored.decisions
    if decisions_bytes:
        decision_refs = _decode_map_player_refs(
            stored.decision_players, len(decisions_bytes), player_count, "decision_players"
        )
        if max(decisions_bytes) >= n_choices:
            raise ValueError(f"invalid choice id {max(decisions_bytes)}")
        decisions = deal.decisions
        for ref, choice_id in zip(decision_refs, decisions_bytes):
            decisions[player_table[ref]] = choices[choice_id]
    elif stored.decision_players:
        raise ValueError("decision_players size does not match 0 entries")

    trick_counts = stored.trick_counts
    if trick_counts:
        trick_count_refs = _decode_map_player_refs(
            stored.trick_count_players, len(trick_counts), player_count, "trick_count_players"
        )
        tricks = deal.tricks
        for ref, count in zip(trick_count_refs, trick_counts):
            tricks[player_table[ref]] = count
    elif stored.trick_count_players:
        raise ValueError("trick_count_players size does not match 0 entries")

    raw_scores = stored.scores
    if raw_scores:
        if len(raw_scores) % 4 != 0:
            raise ValueError(f"scores count {len(raw_scores)} is not a multiple of 4")
        score_refs = _decode_map_player_refs(
            stored.score_players, len(raw_scores) >> 2, player_count, "score_players"
        )
        scores = deal.scores
        for index, ref in enumerate(score_refs):
            base = index << 2
            score = scores[player_table[ref]]
            score.pool = raw_scores[base]
            score.dump = raw_scores[base + 1]
            score.whists = raw_scores[base + 2]
            score.mmr = raw_scores[base + 3]
    elif stored.score_players:
        raise ValueError("score_players size does not match 0 entries")

    how_raw = stored.how_to_play
    if how_raw:
        if len(how_raw) % 2 != 0:
            raise ValueError("how_to_play byte length must be even")
        how_refs = how_raw[0::2]
        how_choices = how_raw[1::2]
        if max(how_refs) > player_count:
            raise ValueError(f"how_to_play player ref {max(how_refs)} out of range ({player_count})")
        if len(set(how_refs)) != len(how_refs):
            raise ValueError("duplicate player ref in how_to_play")
        if max(how_choices) >= n_choices:
            raise ValueError(f"invalid choice id {max(how_choices)}")
        how_map = deal.how_to_play
        for ref, choice_id in zip(how_refs, how_choices):
            how_map[player_table[ref]] = choices[choice_id]

    for field_name in ("bids", "whisting"):
        raw = getattr(stored, field_name)
        if raw:
            if len(raw) % 2 != 0:
                raise ValueError(f"{field_name} byte length must be even")
            refs = raw[0::2]
            choice_ids = raw[1::2]
            if max(refs) > player_count:
                raise ValueError(f"{field_name} player ref {max(refs)} out of range ({player_count})")
            if max(choice_ids) >= n_choices:
                raise ValueError(f"invalid choice id {max(choice_ids)}")
            add_action = getattr(deal, field_name).add
            for ref, choice_id in zip(refs, choice_ids):
                action = add_action()
                action.player_id = player_table[ref]
                action.choice = choices[choice_id]

    winners = stored.trick_winners
    plays_bytes = stored.plays
    trick_sizes = stored.trick_sizes
    num_tricks = len(winners)
    if not trick_sizes:
        if len(plays_bytes) != num_tricks * 3:
            raise ValueError(f"plays size {len(plays_bytes)} does not match {num_tricks} tricks of 3")
    else:
        if len(trick_sizes) != num_tricks:
            raise ValueError(f"trick_sizes length {len(trick_sizes)} does not match {num_tricks} tricks")
        expected_plays = sum(trick_sizes)
        if expected_plays != len(plays_bytes):
            raise ValueError(f"plays size {len(plays_bytes)} does not match trick_sizes total {expected_plays}")

    if num_tricks:
        if max(winners) > player_count:
            raise ValueError(f"trick winner ref {max(winners)} out of range ({player_count})")
        if plays_bytes and (max(plays_bytes) >> 5) > player_count:
            raise ValueError(f"play player ref {max(plays_bytes) >> 5} out of range ({player_count})")
        add_trick = deal.trick_history.add
        play_index = 0
        if not trick_sizes:
            for winner_ref in winners:
                trick = add_trick()
                trick.winner_player_id = player_table[winner_ref]
                add_play = trick.plays.add
                for packed in plays_bytes[play_index : play_index + 3]:
                    play = add_play()
                    play.player_id = player_table[packed >> 5]
                    play.card = id_to_card[packed & 0x1F]
                play_index += 3
        else:
            for t, winner_ref in enumerate(winners):
                trick = add_trick()
                trick.winner_player_id = player_table[winner_ref]
                add_play = trick.plays.add
                size = trick_sizes[t]
                for packed in plays_bytes[play_index : play_index + size]:
                    play = add_play()
                    play.player_id = player_table[packed >> 5]
                    play.card = id_to_card[packed & 0x1F]
                play_index += size

    return deal


def pack_deal(pb: ModuleType, deal: Any) -> Any:
    """Encode a `Deal` into a compact `StoredDeal`, falling back to `legacy` if round trip differs."""
    original_bytes = deal.SerializeToString(deterministic=True)

    def make_legacy() -> Any:
        legacy = pb.StoredDeal()
        legacy.legacy = original_bytes
        return legacy

    stored = pb.StoredDeal()
    players: list[str] = []
    player_refs: dict[str, int] = {"": 0}
    for player_id in deal.table_order:
        if not player_id or player_id in player_refs or len(players) >= DEAL_STORAGE_MAX_PLAYERS:
            return make_legacy()
        players.append(player_id)
        player_refs[player_id] = len(players)

    extras: set[str] = set()

    def note_player(player_id: str) -> None:
        if player_id and player_id not in player_refs:
            extras.add(player_id)

    if deal.HasField("declarer_id"):
        note_player(deal.declarer_id)
    if deal.HasField("forehand_id"):
        note_player(deal.forehand_id)
    if deal.HasField("offer_player_id"):
        note_player(deal.offer_player_id)
    for player_id in deal.hands:
        note_player(player_id)
    for player_id in deal.decisions:
        note_player(player_id)
    for player_id in deal.tricks:
        note_player(player_id)
    for player_id in deal.scores:
        note_player(player_id)
    for player_id in deal.how_to_play:
        note_player(player_id)
    for action in deal.bids:
        note_player(action.player_id)
    for action in deal.whisting:
        note_player(action.player_id)
    for trick in deal.trick_history:
        note_player(trick.winner_player_id)
        for play in trick.plays:
            note_player(play.player_id)

    for player_id in sorted(extras, key=lambda s: s.encode("utf-8")):
        if len(players) >= DEAL_STORAGE_MAX_PLAYERS:
            return make_legacy()
        players.append(player_id)
        player_refs[player_id] = len(players)

    for player_id in players:
        encoded = _encode_deal_player_id(player_id)
        if encoded is None:
            return make_legacy()
        stored.players.append(encoded)
    if deal.table_order:
        stored.table_order_size = len(deal.table_order)

    if deal.HasField("id"):
        stored.id = deal.id
    if deal.HasField("declarer_id"):
        stored.declarer = player_refs[deal.declarer_id]
    if deal.HasField("contract"):
        choice_id = _DEAL_CHOICE_TO_ID.get(deal.contract)
        if choice_id is None:
            return make_legacy()
        stored.contract = choice_id
    if deal.HasField("forehand_id"):
        stored.forehand = player_refs[deal.forehand_id]
    if deal.HasField("end"):
        stored.end = deal.end
    if deal.HasField("server_version"):
        stored.server_version = deal.server_version
    if deal.HasField("offer_player_id"):
        stored.offer_player = player_refs[deal.offer_player_id]
    if deal.HasField("offer_tricks"):
        stored.offer_tricks = deal.offer_tricks

    if deal.talon:
        talon = bytearray()
        for card in deal.talon:
            card_id = _DEAL_CARD_TO_ID.get(card)
            if card_id is None:
                return make_legacy()
            talon.append(card_id)
        stored.talon = bytes(talon)
    if deal.discarded_cards:
        discarded = bytearray()
        for card in deal.discarded_cards:
            card_id = _DEAL_CARD_TO_ID.get(card)
            if card_id is None:
                return make_legacy()
            discarded.append(card_id)
        stored.discarded = bytes(discarded)

    if deal.hands:
        hand_entries = sorted((player_refs[pid], series) for pid, series in deal.hands.items())
        refs = [ref for ref, _ in hand_entries]
        for _, series in hand_entries:
            cards = bytearray()
            for card in series.cards:
                card_id = _DEAL_CARD_TO_ID.get(card)
                if card_id is None:
                    return make_legacy()
                cards.append(card_id)
            stored.hand_cards.append(bytes(cards))
        if not _is_sequential_refs(refs):
            stored.hand_players = bytes(refs)

    if deal.decisions:
        decision_entries = sorted((player_refs[pid], choice) for pid, choice in deal.decisions.items())
        refs = [ref for ref, _ in decision_entries]
        choices = bytearray()
        for _, choice in decision_entries:
            choice_id = _DEAL_CHOICE_TO_ID.get(choice)
            if choice_id is None:
                return make_legacy()
            choices.append(choice_id)
        stored.decisions = bytes(choices)
        if not _is_sequential_refs(refs):
            stored.decision_players = bytes(refs)

    if deal.tricks:
        trick_entries = sorted((player_refs[pid], count) for pid, count in deal.tricks.items())
        refs = [ref for ref, _ in trick_entries]
        stored.trick_counts.extend(count for _, count in trick_entries)
        if not _is_sequential_refs(refs):
            stored.trick_count_players = bytes(refs)

    if deal.scores:
        score_entries = sorted((player_refs[pid], score) for pid, score in deal.scores.items())
        refs = [ref for ref, _ in score_entries]
        for _, score in score_entries:
            if not (
                score.HasField("pool")
                and score.HasField("dump")
                and score.HasField("whists")
                and score.HasField("mmr")
            ):
                return make_legacy()
            stored.scores.extend((score.pool, score.dump, score.whists, score.mmr))
        if not _is_sequential_refs(refs):
            stored.score_players = bytes(refs)

    if deal.how_to_play:
        how_entries = sorted((player_refs[pid], choice) for pid, choice in deal.how_to_play.items())
        raw = bytearray()
        for ref, choice in how_entries:
            choice_id = _DEAL_CHOICE_TO_ID.get(choice)
            if choice_id is None:
                return make_legacy()
            raw.extend((ref, choice_id))
        stored.how_to_play = bytes(raw)

    for field_name in ("bids", "whisting"):
        actions = getattr(deal, field_name)
        if actions:
            raw = bytearray()
            for action in actions:
                if not (action.HasField("player_id") and action.HasField("choice")):
                    return make_legacy()
                choice_id = _DEAL_CHOICE_TO_ID.get(action.choice)
                if choice_id is None:
                    return make_legacy()
                raw.extend((player_refs[action.player_id], choice_id))
            setattr(stored, field_name, bytes(raw))

    if deal.trick_history:
        winners = bytearray()
        plays = bytearray()
        trick_sizes = bytearray()
        non_default_size = False
        for trick in deal.trick_history:
            if not trick.HasField("winner_player_id") or len(trick.plays) > 255:
                return make_legacy()
            size = len(trick.plays)
            if size != 3:
                non_default_size = True
            trick_sizes.append(size)
            winners.append(player_refs[trick.winner_player_id])
            for play in trick.plays:
                if not (play.HasField("player_id") and play.HasField("card")):
                    return make_legacy()
                card_id = _DEAL_CARD_TO_ID.get(play.card)
                if card_id is None:
                    return make_legacy()
                plays.append(card_id | (player_refs[play.player_id] << 5))
        stored.trick_winners = bytes(winners)
        if plays:
            stored.plays = bytes(plays)
        if non_default_size:
            stored.trick_sizes = bytes(trick_sizes)

    try:
        if unpack_deal(pb, stored).SerializeToString(deterministic=True) != original_bytes:
            return make_legacy()
    except Exception:
        return make_legacy()
    return stored


def deal_from_row(pb: ModuleType, version: int, blob: bytes) -> Any:
    """Decode a `deals.data` blob according to the database's `PRAGMA user_version`."""
    if version < COMPACT_DEALS_DATABASE_VERSION:
        deal = pb.Deal()
        deal.ParseFromString(blob)
        return deal
    stored = pb.StoredDeal()
    stored.ParseFromString(blob)
    return unpack_deal(pb, stored)


def deal_to_row(pb: ModuleType, deal: Any) -> bytes:
    """Encode a `Deal` into `deals.data` bytes for database version 9+."""
    return pack_deal(pb, deal).SerializeToString(deterministic=True)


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
