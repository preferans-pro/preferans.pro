#!/usr/bin/env python3
"""Simple web viewer for the database of preferans (SQLite, see server/src/database.hpp)."""

from __future__ import annotations

import argparse
import functools
import hashlib
import json
import math
import os
import sys
import threading
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Iterable, NamedTuple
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
# Every game: those of all the seasons and the practice ones (`?season=everything`)
EVERYTHING_VIEW = "everything"
BOT_NAMES = {"bot-1": "Dealina", "bot-2": "Vistera"}
# The pictures of the bots, the ones the game shows (playerAvatarOf in client/src/client.cpp)
BOT_AVATARS = {"bot-1": "Girl_with_a_Pearl_Earring.jpg", "bot-2": "Boy_in_a_Turban_holding_a_Nosegay.jpg"}
BOT_AVATAR_DIR = ROOT / "client" / "resources" / "avatars"


def _bot_avatar(bot_id: str) -> bytes | None:
    """The picture of the bot, None when the release has none."""
    path = BOT_AVATAR_DIR / BOT_AVATARS.get(bot_id, "")
    return path.read_bytes() if bot_id in BOT_AVATARS and path.is_file() else None
PLAYERS_SCOPE_ALL = "all"
PLAYERS_SCOPE_FRIENDS = "friends"

VALID_HAND_FILTERS = frozenset({
    "hands",
    "akq",
    "akqj",
    "aces3",
    "miser",
    "declarer",
    "pass",
    "passing",
    "passingZero",
    "whist",
})
DEAL_SUMMARY_CACHE_SIZE = 32768
_SQL_ID_CHUNK_SIZE = 500

_CARD_ID_TO_NAME = tuple(
    f"{rank}_of_{suit}" for suit in prefdata.DEAL_STORAGE_SUITS for rank in prefdata.DEAL_STORAGE_RANKS
)
_CARD_ID_HCP = tuple(max(0, (i & 7) - 3) for i in range(32))  # 7..10 -> 0, J -> 1, Q -> 2, K -> 3, A -> 4
_CARD_ID_CP = tuple((i & 7) + 1 for i in range(32))           # 7 -> 1 .. A -> 8

_NORMALIZE_RANK_MAP = {
    "ace": "A", "a": "A",
    "king": "K", "k": "K",
    "queen": "Q", "q": "Q",
    "jack": "J", "j": "J",
    "ten": "10", "10": "10", "t": "10",
    "nine": "9", "9": "9",
    "eight": "8", "8": "8",
    "seven": "7", "7": "7",
}
_NORMALIZE_SUIT_MAP = {
    "spades": "♠", "spade": "♠", "s": "♠", "♠": "♠",
    "diamonds": "♦", "diamond": "♦", "d": "♦", "♦": "♦",
    "clubs": "♣", "club": "♣", "c": "♣", "♣": "♣",
    "hearts": "♥", "heart": "♥", "h": "♥", "♥": "♥",
}
_HCP_BY_RANK = {"A": 4, "K": 3, "Q": 2, "J": 1}
_CP_BY_RANK = {"A": 8, "K": 7, "Q": 6, "J": 5, "10": 4, "9": 3, "8": 2, "7": 1}
_SUIT_ORDER = ("♠", "♦", "♣", "♥")


def _normalize_card_str(raw: str) -> tuple[str, str]:
    text = raw.strip()
    parts = text.split("_of_")
    rank_raw = parts[0] if parts else ""
    suit_raw = parts[1] if len(parts) > 1 else ""
    rank = _NORMALIZE_RANK_MAP.get(rank_raw.lower(), rank_raw)
    suit = _NORMALIZE_SUIT_MAP.get(suit_raw.lower(), suit_raw)
    return rank, suit


def _normalize_contract(contract: str) -> str:
    text = contract.strip()
    return "Pass" if text in ("", "-") else text


def _is_miser_contract(contract: str) -> bool:
    key = contract.strip().lower().replace(" ", "")
    return any(token in key for token in ("misère", "miser", "мизер", "mis.wt", "miswt"))


def _is_pass_decision(value: str) -> bool:
    text = value.strip()
    return text == "-" or text.lower() == "pass"


def _is_whist_decision(value: str) -> bool:
    return "whist" in value.strip().lower()


def _contract_level_digit(contract: str) -> int:
    text = contract.strip()
    if text.startswith("10"):
        return 10
    if text.startswith("9"):
        return 9
    if text.startswith("8"):
        return 8
    if text.startswith("7"):
        return 7
    if text.startswith("6"):
        return 6
    return 0


_CHOICE_IS_MISER = tuple(_is_miser_contract(c) for c in prefdata.DEAL_STORAGE_CHOICES)
_CHOICE_IS_PASS = tuple(_is_pass_decision(c) for c in prefdata.DEAL_STORAGE_CHOICES)
_CHOICE_IS_WHIST = tuple(_is_whist_decision(c) for c in prefdata.DEAL_STORAGE_CHOICES)
_CHOICE_LEVEL = tuple(_contract_level_digit(c) for c in prefdata.DEAL_STORAGE_CHOICES)


def _percent_text(value: int, total: int) -> str:
    if not total:
        return "0.0%"
    tenths = math.floor(((value * 100.0) / total) * 10.0 + 0.5)
    return f"{tenths // 10}.{tenths % 10}%"


def _profitability_rate_text(positive_mmr: int, negative_abs_mmr: int) -> str:
    return _percent_text(positive_mmr, positive_mmr + negative_abs_mmr)


def _format_compact_number(value: int) -> str:
    if abs(value) < 10000:
        sign = "-" if value < 0 else ""
        tenths = math.floor((abs(value) / 1000.0) * 10.0 + 0.5)
        return f"{sign}{tenths // 10}.{tenths % 10}k"
    rounded = math.floor(value / 1000.0 + 0.5)
    return f"{rounded}k"


def _format_duration(total_sec: int) -> str:
    sec = max(0, int(total_sec))
    h, rem = divmod(sec, 3600)
    m, s = divmod(rem, 60)
    return f"{h:02d}:{m:02d}:{s:02d}" if h > 0 else f"{m:02d}:{s:02d}"


def _build_game_totals(
    total_games: int,
    total_mmr: int,
    positive_mmr: int,
    negative_abs_mmr: int,
    total_pool: int,
    total_dump: int,
    total_whists: int,
    total_duration_sec: int,
) -> dict[str, Any]:
    profitability_rate = _profitability_rate_text(positive_mmr, negative_abs_mmr)
    avg_duration_sec = math.floor(total_duration_sec / total_games + 0.5) if total_games > 0 else 0
    dump_s = _format_compact_number(total_dump).replace("k", "")
    pool_s = _format_compact_number(total_pool).replace("k", "")
    whists_s = _format_compact_number(total_whists)
    return {
        "totalGames": total_games,
        "profitabilityRate": profitability_rate,
        "totalMmr": total_mmr,
        "totalPool": total_pool,
        "totalDump": total_dump,
        "totalWhists": total_whists,
        "totalDurationSec": total_duration_sec,
        "avgDurationSec": avg_duration_sec,
        "totalDPW": f"{dump_s}/{pool_s}/{whists_s}",
        "totalDuration": _format_duration(total_duration_sec),
        "avgDuration": _format_duration(avg_duration_sec),
        "resultText": f"{profitability_rate} PROFITABILITY RATE",
    }


def _cards_to_sorted_names(cards: bytes | tuple[str, ...]) -> list[str]:
    return sorted(_CARD_ID_TO_NAME[c] for c in cards) if isinstance(cards, bytes) else sorted(cards)


class _PlayerDealSummary(NamedTuple):
    in_hands: bool
    has_hand: bool
    has_score: bool
    pool: int
    dump: int
    whists: int
    mmr: int
    tricks: int
    raw_decision: str
    has_decision: bool
    is_pass: bool
    is_whist: bool
    hcp: int
    card_points: int
    has_akq: bool
    has_akqj: bool
    has_aces3: bool
    cards: bytes | tuple[str, ...]


class _DealSummary(NamedTuple):
    deal_id: int
    declarer_id: str
    contract: str
    contract_level: int
    is_miser: bool
    all_passed: bool
    talon_hcp: int
    talon: bytes | tuple[str, ...]
    discarded: bytes | tuple[str, ...]
    players: dict[str, _PlayerDealSummary]


def _summarize_legacy_deal(deal: Any) -> _DealSummary:
    declarer_id = deal.declarer_id
    contract = deal.contract
    decisions = deal.decisions
    hands = deal.hands
    scores = deal.scores
    tricks_map = deal.tricks

    def raw_dec(pid: str) -> str:
        if pid in decisions:
            return decisions[pid]
        if pid == declarer_id:
            return contract
        return ""

    hand_pids = list(hands.keys())
    all_passed = bool(hand_pids) and all(_is_pass_decision(raw_dec(pid)) for pid in hand_pids)
    talon = tuple(deal.talon)
    discarded = tuple(deal.discarded_cards)
    talon_hcp = sum(_HCP_BY_RANK.get(_normalize_card_str(c)[0], 0) for c in talon)

    player_summaries: dict[str, _PlayerDealSummary] = {}
    for pid in set(hands.keys()) | set(scores.keys()):
        in_hands = pid in hands
        cards_tuple = tuple(hands[pid].cards) if in_hands else ()
        has_hand = bool(cards_tuple)
        has_score = pid in scores
        if has_score:
            sc = scores[pid]
            pool = int(sc.pool)
            dump = int(sc.dump)
            whists = int(sc.whists)
            mmr = int(sc.mmr)
        else:
            pool = dump = whists = mmr = 0
        tricks = int(tricks_map[pid]) if pid in tricks_map else 0
        raw_decision = raw_dec(pid)
        dec_text = raw_decision.strip()
        has_decision = dec_text != ""
        is_pass = has_decision and _is_pass_decision(raw_decision)
        is_whist = has_decision and _is_whist_decision(raw_decision)

        hcp = 0
        card_points = 0
        has_akq = False
        has_akqj = False
        has_aces3 = False
        if has_hand:
            by_suit: dict[str, list[str]] = {s: [] for s in _SUIT_ORDER}
            aces = 0
            for c in cards_tuple:
                rank, suit = _normalize_card_str(c)
                if suit in by_suit:
                    by_suit[suit].append(rank)
                if rank == "A":
                    aces += 1
                hcp += _HCP_BY_RANK.get(rank, 0)
                card_points += _CP_BY_RANK.get(rank, 0)
            for suit in _SUIT_ORDER:
                ranks = by_suit[suit]
                if "A" in ranks and "K" in ranks and "Q" in ranks:
                    has_akq = True
                    if "J" in ranks:
                        has_akqj = True
            has_aces3 = aces >= 3

        player_summaries[pid] = _PlayerDealSummary(
            in_hands=in_hands,
            has_hand=has_hand,
            has_score=has_score,
            pool=pool,
            dump=dump,
            whists=whists,
            mmr=mmr,
            tricks=tricks,
            raw_decision=raw_decision,
            has_decision=has_decision,
            is_pass=is_pass,
            is_whist=is_whist,
            hcp=hcp,
            card_points=card_points,
            has_akq=has_akq,
            has_akqj=has_akqj,
            has_aces3=has_aces3,
            cards=cards_tuple,
        )

    return _DealSummary(
        deal_id=int(deal.id),
        declarer_id=declarer_id,
        contract=contract,
        contract_level=_contract_level_digit(contract),
        is_miser=_is_miser_contract(contract),
        all_passed=all_passed,
        talon_hcp=talon_hcp,
        talon=talon,
        discarded=discarded,
        players=player_summaries,
    )


@functools.lru_cache(maxsize=DEAL_SUMMARY_CACHE_SIZE)
def _summarize_deal_blob(is_compact: bool, blob: bytes) -> _DealSummary:
    if not is_compact:
        deal = PREF_PB2.Deal()
        deal.ParseFromString(blob)
        return _summarize_legacy_deal(deal)

    stored = PREF_PB2.StoredDeal()
    stored.ParseFromString(blob)
    if stored.HasField("legacy"):
        if len(stored.ListFields()) != 1:
            raise ValueError("StoredDeal has both legacy and compact fields set")
        deal = PREF_PB2.Deal()
        deal.ParseFromString(stored.legacy)
        return _summarize_legacy_deal(deal)

    raw_players = stored.players
    if len(raw_players) > prefdata.DEAL_STORAGE_MAX_PLAYERS:
        raise ValueError(f"StoredDeal has too many players: {len(raw_players)}")
    players = [prefdata._decode_deal_player_id(raw) for raw in raw_players]
    player_count = len(players)
    if len(set(players)) != player_count:
        raise ValueError("duplicate player ID in StoredDeal")
    player_table = ("", *players)
    choices = prefdata.DEAL_STORAGE_CHOICES
    n_choices = len(choices)

    deal_id = int(stored.id) if stored.HasField("id") else 0
    declarer_ref = 0
    if stored.HasField("declarer"):
        declarer_ref = stored.declarer
        if declarer_ref > player_count:
            raise ValueError(f"declarer player ref {declarer_ref} out of range ({player_count})")
    contract_id = 0
    if stored.HasField("contract"):
        contract_id = stored.contract
        if contract_id >= n_choices:
            raise ValueError(f"invalid contract choice id {contract_id}")

    talon = bytes(stored.talon)
    if talon and max(talon) >= 32:
        raise ValueError(f"invalid card id {max(talon)}")
    discarded = bytes(stored.discarded)
    if discarded and max(discarded) >= 32:
        raise ValueError(f"invalid card id {max(discarded)}")
    talon_hcp = 0
    for c in talon:
        talon_hcp += _CARD_ID_HCP[c]

    hands_by_ref: list[bytes | None] = [None] * (player_count + 1)
    hand_cards = stored.hand_cards
    if hand_cards:
        hand_refs = prefdata._decode_map_player_refs(stored.hand_players, len(hand_cards), player_count, "hand_players")
        for ref, hb in zip(hand_refs, hand_cards):
            if hb and max(hb) >= 32:
                raise ValueError(f"invalid card id {max(hb)}")
            hands_by_ref[ref] = bytes(hb)
    elif stored.hand_players:
        raise ValueError("hand_players size does not match 0 entries")

    decisions_by_ref: list[int] = [-1] * (player_count + 1)
    decisions_bytes = stored.decisions
    if decisions_bytes:
        decision_refs = prefdata._decode_map_player_refs(
            stored.decision_players, len(decisions_bytes), player_count, "decision_players"
        )
        if max(decisions_bytes) >= n_choices:
            raise ValueError(f"invalid choice id {max(decisions_bytes)}")
        for ref, choice_id in zip(decision_refs, decisions_bytes):
            decisions_by_ref[ref] = choice_id
    elif stored.decision_players:
        raise ValueError("decision_players size does not match 0 entries")

    tricks_by_ref: list[int] = [0] * (player_count + 1)
    trick_counts = stored.trick_counts
    if trick_counts:
        trick_refs = prefdata._decode_map_player_refs(
            stored.trick_count_players, len(trick_counts), player_count, "trick_count_players"
        )
        for ref, count in zip(trick_refs, trick_counts):
            tricks_by_ref[ref] = int(count)
    elif stored.trick_count_players:
        raise ValueError("trick_count_players size does not match 0 entries")

    scores_by_ref: list[tuple[int, int, int, int] | None] = [None] * (player_count + 1)
    raw_scores = stored.scores
    if raw_scores:
        if len(raw_scores) % 4 != 0:
            raise ValueError(f"scores count {len(raw_scores)} is not a multiple of 4")
        score_refs = prefdata._decode_map_player_refs(
            stored.score_players, len(raw_scores) >> 2, player_count, "score_players"
        )
        for index, ref in enumerate(score_refs):
            base = index << 2
            scores_by_ref[ref] = (
                int(raw_scores[base]),
                int(raw_scores[base + 1]),
                int(raw_scores[base + 2]),
                int(raw_scores[base + 3]),
            )
    elif stored.score_players:
        raise ValueError("score_players size does not match 0 entries")

    any_in_hands = False
    all_passed = True
    for ref in range(1, player_count + 1):
        if hands_by_ref[ref] is not None:
            any_in_hands = True
            dec_id = decisions_by_ref[ref]
            eff = dec_id if dec_id >= 0 else (contract_id if ref == declarer_ref else 0)
            if not _CHOICE_IS_PASS[eff]:
                all_passed = False
                break
    if not any_in_hands:
        all_passed = False

    card_hcp = _CARD_ID_HCP
    card_cp = _CARD_ID_CP
    player_summaries: dict[str, _PlayerDealSummary] = {}
    for ref in range(1, player_count + 1):
        hand_bytes = hands_by_ref[ref]
        sc = scores_by_ref[ref]
        if hand_bytes is None and sc is None:
            continue
        in_hands = hand_bytes is not None
        has_hand = bool(hand_bytes)
        has_score = sc is not None
        pool, dump, whists, mmr = sc if sc is not None else (0, 0, 0, 0)
        dec_id = decisions_by_ref[ref]
        eff = dec_id if dec_id >= 0 else (contract_id if ref == declarer_ref else 0)
        has_decision = eff != 0
        raw_decision = choices[eff]
        is_pass = has_decision and _CHOICE_IS_PASS[eff]
        is_whist = has_decision and _CHOICE_IS_WHIST[eff]

        hcp = 0
        card_points = 0
        has_akq = False
        has_akqj = False
        has_aces3 = False
        if hand_bytes:
            mask = 0
            aces = 0
            for c in hand_bytes:
                mask |= 1 << c
                hcp += card_hcp[c]
                card_points += card_cp[c]
                if (c & 7) == 7:
                    aces += 1
            has_akq = bool(
                (mask & 0xE0) == 0xE0
                or (mask & 0xE000) == 0xE000
                or (mask & 0xE00000) == 0xE00000
                or (mask & 0xE0000000) == 0xE0000000
            )
            has_akqj = bool(
                (mask & 0xF0) == 0xF0
                or (mask & 0xF000) == 0xF000
                or (mask & 0xF00000) == 0xF00000
                or (mask & 0xF0000000) == 0xF0000000
            )
            has_aces3 = aces >= 3

        player_summaries[player_table[ref]] = _PlayerDealSummary(
            in_hands=in_hands,
            has_hand=has_hand,
            has_score=has_score,
            pool=pool,
            dump=dump,
            whists=whists,
            mmr=mmr,
            tricks=tricks_by_ref[ref],
            raw_decision=raw_decision,
            has_decision=has_decision,
            is_pass=is_pass,
            is_whist=is_whist,
            hcp=hcp,
            card_points=card_points,
            has_akq=has_akq,
            has_akqj=has_akqj,
            has_aces3=has_aces3,
            cards=hand_bytes if hand_bytes is not None else b"",
        )

    return _DealSummary(
        deal_id=deal_id,
        declarer_id=player_table[declarer_ref],
        contract=choices[contract_id],
        contract_level=_CHOICE_LEVEL[contract_id],
        is_miser=_CHOICE_IS_MISER[contract_id],
        all_passed=all_passed,
        talon_hcp=talon_hcp,
        talon=talon,
        discarded=discarded,
        players=player_summaries,
    )


class _Cat:
    __slots__ = ("count", "positive", "negative", "mmr_sum", "positive_mmr", "negative_abs_mmr")

    def __init__(self) -> None:
        self.count = 0
        self.positive = 0
        self.negative = 0
        self.mmr_sum = 0
        self.positive_mmr = 0
        self.negative_abs_mmr = 0

    def add(self, mmr: int) -> None:
        self.count += 1
        self.mmr_sum += mmr
        if mmr > 0:
            self.positive += 1
            self.positive_mmr += mmr
        elif mmr < 0:
            self.negative += 1
            self.negative_abs_mmr += -mmr

    def to_dict(self) -> dict[str, int]:
        return {
            "count": self.count,
            "positive": self.positive,
            "negative": self.negative,
            "mmrSum": self.mmr_sum,
            "positiveMmr": self.positive_mmr,
            "negativeAbsMmr": self.negative_abs_mmr,
        }


class _HandStatsAccumulator:
    __slots__ = (
        "hands_count",
        "deals_count",
        "decisive_hands_count",
        "deals_positive",
        "deals_negative",
        "deals_mmr_sum",
        "hcp_total",
        "card_points_total",
        "declarer_talon_hcp_total",
        "decision_samples",
        "declarer",
        "miser",
        "pass_cat",
        "whist",
        "passing",
        "passing_zero",
        "akq",
        "akqj",
        "aces3",
        "declared_by_level",
        "declared_cat_by_level",
    )

    def __init__(self) -> None:
        self.hands_count = 0
        self.deals_count = 0
        self.decisive_hands_count = 0
        self.deals_positive = 0
        self.deals_negative = 0
        self.deals_mmr_sum = 0
        self.hcp_total = 0
        self.card_points_total = 0
        self.declarer_talon_hcp_total = 0
        self.decision_samples = 0
        self.declarer = _Cat()
        self.miser = _Cat()
        self.pass_cat = _Cat()
        self.whist = _Cat()
        self.passing = _Cat()
        self.passing_zero = _Cat()
        self.akq = _Cat()
        self.akqj = _Cat()
        self.aces3 = _Cat()
        self.declared_by_level = {6: 0, 7: 0, 8: 0, 9: 0, 10: 0}
        self.declared_cat_by_level = {level: _Cat() for level in (6, 7, 8, 9, 10)}

    def add(self, player_id: str, summary: _DealSummary) -> None:
        p = summary.players.get(player_id)
        if p is None or (not p.has_hand and not p.has_score):
            return
        self.deals_count += 1
        mmr = p.mmr
        self.deals_mmr_sum += mmr
        if mmr > 0:
            self.deals_positive += 1
        elif mmr < 0:
            self.deals_negative += 1
        if not p.has_hand:
            return
        self.hands_count += 1
        if mmr != 0:
            self.decisive_hands_count += 1
        if summary.declarer_id == player_id:
            self.declarer.add(mmr)
            if summary.is_miser:
                self.miser.add(mmr)
            self.declarer_talon_hcp_total += summary.talon_hcp
            level = summary.contract_level
            if 6 <= level <= 10:
                self.declared_by_level[level] += 1
                self.declared_cat_by_level[level].add(mmr)
        if p.has_decision:
            self.decision_samples += 1
            if p.is_pass:
                self.pass_cat.add(mmr)
            if p.is_whist:
                self.whist.add(mmr)
        if summary.all_passed:
            self.passing.add(mmr)
            if p.tricks == 0:
                self.passing_zero.add(mmr)
        self.hcp_total += p.hcp
        self.card_points_total += p.card_points
        if p.has_akq:
            self.akq.add(mmr)
        if p.has_akqj:
            self.akqj.add(mmr)
        if p.has_aces3:
            self.aces3.add(mmr)

    def finish(self) -> dict[str, Any]:
        h = self.hands_count
        return {
            "handsCount": h,
            "dealsCount": self.deals_count,
            "decisiveHandsCount": self.decisive_hands_count,
            "dealsPositive": self.deals_positive,
            "dealsNegative": self.deals_negative,
            "dealsMmrSum": self.deals_mmr_sum,
            "avgHcp": (self.hcp_total / h) if h else 0,
            "avgCardPoints": (self.card_points_total / h) if h else 0,
            "avgDeclarerTalonHcp": (self.declarer_talon_hcp_total / self.declarer.count) if self.declarer.count else 0,
            "suitedAKQRate": ((self.akq.count * 100.0) / h) if h else 0,
            "suitedAKQJRate": ((self.akqj.count * 100.0) / h) if h else 0,
            "threePlusAcesRate": ((self.aces3.count * 100.0) / h) if h else 0,
            "suitedAKQPct": _percent_text(self.akq.count, h),
            "suitedAKQJPct": _percent_text(self.akqj.count, h),
            "threePlusAcesPct": _percent_text(self.aces3.count, h),
            "suitedAKQCategory": self.akq.to_dict(),
            "suitedAKQJCategory": self.akqj.to_dict(),
            "threePlusAcesCategory": self.aces3.to_dict(),
            "declarerPct": _percent_text(self.declarer.count, h),
            "declarerMadePct": _profitability_rate_text(self.declarer.positive_mmr, self.declarer.negative_abs_mmr),
            "declarerCategory": self.declarer.to_dict(),
            "miserCount": self.miser.count,
            "miserPct": _percent_text(self.miser.count, h),
            "miserMadePct": _profitability_rate_text(self.miser.positive_mmr, self.miser.negative_abs_mmr),
            "miserCategory": self.miser.to_dict(),
            "passRatePct": _percent_text(self.pass_cat.count, self.decision_samples),
            "passMadePct": _profitability_rate_text(self.pass_cat.positive_mmr, self.pass_cat.negative_abs_mmr),
            "passCategory": self.pass_cat.to_dict(),
            "passingRatePct": _percent_text(self.passing.count, h),
            "passingMadePct": _profitability_rate_text(self.passing.positive_mmr, self.passing.negative_abs_mmr),
            "passingCategory": self.passing.to_dict(),
            "whistRatePct": _percent_text(self.whist.count, self.decision_samples),
            "whistMadePct": _profitability_rate_text(self.whist.positive_mmr, self.whist.negative_abs_mmr),
            "whistCategory": self.whist.to_dict(),
            "declared6Count": self.declared_by_level[6],
            "declared7Count": self.declared_by_level[7],
            "declared8Count": self.declared_by_level[8],
            "declared9Count": self.declared_by_level[9],
            "declared10Count": self.declared_by_level[10],
            "declared6Pct": _percent_text(self.declared_by_level[6], h),
            "declared7Pct": _percent_text(self.declared_by_level[7], h),
            "declared8Pct": _percent_text(self.declared_by_level[8], h),
            "declared9Pct": _percent_text(self.declared_by_level[9], h),
            "declared10Pct": _percent_text(self.declared_by_level[10], h),
            "declared6MadePct": _profitability_rate_text(
                self.declared_cat_by_level[6].positive_mmr, self.declared_cat_by_level[6].negative_abs_mmr
            ),
            "declared7MadePct": _profitability_rate_text(
                self.declared_cat_by_level[7].positive_mmr, self.declared_cat_by_level[7].negative_abs_mmr
            ),
            "declared8MadePct": _profitability_rate_text(
                self.declared_cat_by_level[8].positive_mmr, self.declared_cat_by_level[8].negative_abs_mmr
            ),
            "declared9MadePct": _profitability_rate_text(
                self.declared_cat_by_level[9].positive_mmr, self.declared_cat_by_level[9].negative_abs_mmr
            ),
            "declared10MadePct": _profitability_rate_text(
                self.declared_cat_by_level[10].positive_mmr, self.declared_cat_by_level[10].negative_abs_mmr
            ),
            "declared6Category": self.declared_cat_by_level[6].to_dict(),
            "declared7Category": self.declared_cat_by_level[7].to_dict(),
            "declared8Category": self.declared_cat_by_level[8].to_dict(),
            "declared9Category": self.declared_cat_by_level[9].to_dict(),
            "declared10Category": self.declared_cat_by_level[10].to_dict(),
            "passingZeroTricksCount": self.passing_zero.count,
            "passingZeroTricksPct": _percent_text(self.passing_zero.count, self.passing.count),
            "passingZeroCategory": self.passing_zero.to_dict(),
        }


def _matches_filter(filter_name: str, player_id: str, p: _PlayerDealSummary, summary: _DealSummary) -> bool:
    if filter_name == "hands":
        return True
    if filter_name == "akq":
        return p.has_akq
    if filter_name == "akqj":
        return p.has_akqj
    if filter_name == "aces3":
        return p.has_aces3
    if filter_name == "miser":
        return summary.declarer_id == player_id and summary.is_miser
    if filter_name == "declarer":
        return summary.declarer_id == player_id
    if filter_name == "pass":
        return p.is_pass
    if filter_name == "passing":
        return summary.all_passed
    if filter_name == "passingZero":
        return summary.all_passed and p.tricks == 0
    if filter_name == "whist":
        return p.is_whist
    return False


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


def _game_kind(practice: bool | None) -> str:
    """The condition on `user_games.game_type`: the games of the seasons, the practice games, or both for None."""
    if practice is None:
        return "game_type IS NOT NULL"  # a condition on the column, as the queries may name its table (`g.`)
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

    def avatar_versions(self) -> dict[str, int]:
        if self.version() < 5:
            return {}
        return dict(self.db.execute("SELECT player_id, version FROM avatars"))

    def avatar(self, player_id: str) -> bytes | None:
        if self.version() < 5:
            return None
        row = self.db.execute(
            "SELECT a.image FROM avatars a JOIN users u ON u.player_id = a.player_id WHERE a.player_id = ?",
            (player_id,),
        ).fetchone()
        return row[0] if row else None

    def season_totals(self, season_id: int | None, practice: bool | None = False) -> dict[str, tuple[int, int]]:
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
        is_compact = self.version() >= prefdata.COMPACT_DEALS_DATABASE_VERSION
        seasons = self.seasons()
        result: dict[str, list[dict[str, Any]]] = {}
        for game_id, timestamp, duration, data in rows:
            summary = _summarize_deal_blob(is_compact, data)
            for bot_id in BOT_NAMES:
                p = summary.players.get(bot_id)
                if p is None or not p.has_score:
                    continue
                games = result.setdefault(bot_id, [])
                if not games or games[-1]["id"] != game_id:
                    games.append({
                        "id": game_id, "season": _season_id_by_game_id(seasons, game_id),
                        "game_type": "PRACTICE_GAME", "timestamp": timestamp, "duration": duration,
                        "pool": 0, "dump": 0, "whists": 0, "mmr": 0,
                    })
                entry = games[-1]
                entry["pool"] += p.pool
                entry["dump"] += p.dump
                entry["whists"] += p.whists
                entry["mmr"] += p.mmr
        return result

    def _iter_bot_game_summaries(
        self, viewer_id: str, bot_id: str
    ) -> Iterable[tuple[int, list[_DealSummary]]]:
        """Yield (game_id, summaries) in descending game_id order for viewer's practice games scored by `bot_id`."""
        rows = self.db.execute(
            "SELECT g.game_id, d.data FROM user_games g "
            "JOIN deals d ON d.game_id = g.game_id "
            f"WHERE g.player_id = ? AND {prefdata.PRACTICE_GAME} ORDER BY g.game_id DESC",
            (viewer_id,),
        )
        is_compact = self.version() >= prefdata.COMPACT_DEALS_DATABASE_VERSION
        current_game_id: int | None = None
        current_deals: list[_DealSummary] = []
        has_bot_score = False
        for game_id, data in rows:
            if current_game_id is not None and game_id != current_game_id:
                if has_bot_score:
                    yield current_game_id, current_deals
                current_deals = []
                has_bot_score = False
            current_game_id = game_id
            summary = _summarize_deal_blob(is_compact, data)
            current_deals.append(summary)
            p = summary.players.get(bot_id)
            if p is not None and p.has_score:
                has_bot_score = True
        if current_game_id is not None and has_bot_score:
            yield current_game_id, current_deals

    def user_hand_stats(
        self,
        player_id: str,
        season_id: int | None,
        practice: bool | None,
        viewer_id: str,
        opponent_visible_ids: set[str] | None,
    ) -> dict[str, Any]:
        accum = _HandStatsAccumulator()
        if practice is not False and player_id in BOT_NAMES:
            games_count = 0
            latest_game_id = 0
            for game_id, summaries in self._iter_bot_game_summaries(viewer_id, player_id):
                if games_count == 0:
                    latest_game_id = game_id
                games_count += 1
                for summary in summaries:
                    accum.add(player_id, summary)
            return {
                "games_count": games_count,
                "latest_game_id": latest_game_id,
                "stats": accum.finish(),
                "opponents": {},
            }

        is_compact = self.version() >= prefdata.COMPACT_DEALS_DATABASE_VERSION
        first_game, last_game = self.games_of(season_id)
        games_count, latest_game_id = self.db.execute(
            "SELECT count(*), coalesce(max(game_id), 0) FROM user_games "
            f"WHERE player_id = ? AND game_id >= ? AND game_id < ? AND {_game_kind(practice)}",
            (player_id, first_game, last_game),
        ).fetchone()
        if not games_count:
            return {
                "games_count": 0,
                "latest_game_id": 0,
                "stats": accum.finish(),
                "opponents": {},
            }

        rows = self.db.execute(
            "SELECT d.data FROM user_games g JOIN deals d ON d.game_id = g.game_id "
            f"WHERE g.player_id = ? AND g.game_id >= ? AND g.game_id < ? AND g.{_game_kind(practice)}",
            (player_id, first_game, last_game),
        )
        opp_accums: dict[str, _HandStatsAccumulator] = {}
        opp_seen_in_hands: set[str] = set()
        for (data,) in rows:
            summary = _summarize_deal_blob(is_compact, data)
            accum.add(player_id, summary)
            if opponent_visible_ids is not None:
                for opp_id, p in summary.players.items():
                    if opp_id != player_id and opp_id in opponent_visible_ids:
                        if p.in_hands:
                            opp_seen_in_hands.add(opp_id)
                        opp_acc = opp_accums.get(opp_id)
                        if opp_acc is None:
                            opp_acc = _HandStatsAccumulator()
                            opp_accums[opp_id] = opp_acc
                        opp_acc.add(opp_id, summary)

        opponents: dict[str, dict[str, Any]] = {}
        if opp_seen_in_hands:
            opp_ids = sorted(opp_seen_in_hands)
            opp_names = self.user_names(opp_ids)
            totals_by_opp: dict[str, dict[str, Any]] = {}
            for offset in range(0, len(opp_ids), _SQL_ID_CHUNK_SIZE):
                chunk = opp_ids[offset : offset + _SQL_ID_CHUNK_SIZE]
                placeholders = ", ".join("?" * len(chunk))
                for (
                    opp_id,
                    o_games,
                    o_mmr,
                    o_pos_mmr,
                    o_neg_abs_mmr,
                    o_pool,
                    o_dump,
                    o_whists,
                    o_dur,
                ) in self.db.execute(
                    "SELECT player_id, count(*), coalesce(sum(mmr), 0), "
                    "coalesce(sum(CASE WHEN mmr > 0 THEN mmr ELSE 0 END), 0), "
                    "coalesce(sum(CASE WHEN mmr < 0 THEN -mmr ELSE 0 END), 0), "
                    "coalesce(sum(pool), 0), coalesce(sum(dump), 0), "
                    "coalesce(sum(whists), 0), coalesce(sum(duration), 0) "
                    f"FROM user_games WHERE player_id IN ({placeholders}) "
                    f"AND game_id >= ? AND game_id < ? AND {prefdata.RANKED_GAME} GROUP BY player_id",
                    (*chunk, first_game, last_game),
                ):
                    totals_by_opp[opp_id] = _build_game_totals(
                        o_games, o_mmr, o_pos_mmr, o_neg_abs_mmr, o_pool, o_dump, o_whists, o_dur
                    )
            empty_totals = _build_game_totals(0, 0, 0, 0, 0, 0, 0, 0)
            for opp_id in opp_ids:
                opponents[opp_id] = {
                    "player_name": opp_names.get(opp_id, opp_id),
                    "stats": opp_accums[opp_id].finish(),
                    "gameTotals": totals_by_opp.get(opp_id, empty_totals),
                }

        return {
            "games_count": games_count,
            "latest_game_id": latest_game_id,
            "stats": accum.finish(),
            "opponents": opponents,
        }

    def user_filtered_deals(
        self,
        player_id: str,
        season_id: int | None,
        practice: bool | None,
        viewer_id: str,
        filter_name: str,
    ) -> list[dict[str, Any]]:
        matched: list[tuple[int, _DealSummary, _PlayerDealSummary]] = []
        if practice is not False and player_id in BOT_NAMES:
            bot_game_ids: list[int] = []
            for game_id, summaries in self._iter_bot_game_summaries(viewer_id, player_id):
                bot_game_ids.append(game_id)
                for summary in summaries:
                    p = summary.players.get(player_id)
                    if p is not None and p.has_hand and _matches_filter(filter_name, player_id, p, summary):
                        matched.append((game_id, summary, p))
            total = len(bot_game_ids)
            display_id_by_game = {gid: total - idx for idx, gid in enumerate(bot_game_ids)}
        else:
            is_compact = self.version() >= prefdata.COMPACT_DEALS_DATABASE_VERSION
            first_game, last_game = self.games_of(season_id)
            game_ids = [
                gid
                for (gid,) in self.db.execute(
                    "SELECT game_id FROM user_games "
                    f"WHERE player_id = ? AND game_id >= ? AND game_id < ? AND {_game_kind(practice)} "
                    "ORDER BY game_id DESC",
                    (player_id, first_game, last_game),
                )
            ]
            total = len(game_ids)
            display_id_by_game = {gid: total - idx for idx, gid in enumerate(game_ids)}
            if game_ids:
                rows = self.db.execute(
                    "SELECT g.game_id, d.data FROM user_games g JOIN deals d ON d.game_id = g.game_id "
                    f"WHERE g.player_id = ? AND g.game_id >= ? AND g.game_id < ? AND g.{_game_kind(practice)}",
                    (player_id, first_game, last_game),
                )
                for game_id, data in rows:
                    summary = _summarize_deal_blob(is_compact, data)
                    p = summary.players.get(player_id)
                    if p is not None and p.has_hand and _matches_filter(filter_name, player_id, p, summary):
                        matched.append((game_id, summary, p))

        if not matched:
            return []

        declarer_ids = {summary.declarer_id for _, summary, _ in matched if summary.declarer_id}
        names = self.user_names(declarer_ids) if declarer_ids else {}
        matched.sort(key=lambda item: (-item[0], -item[1].deal_id))
        result: list[dict[str, Any]] = []
        for game_id, summary, p in matched:
            declarer_id = summary.declarer_id
            declarer_name = names.get(declarer_id, BOT_NAMES.get(declarer_id, declarer_id)) or "-"
            decision_text = p.raw_decision.strip()
            result.append({
                "gameId": game_id,
                "gameDisplayId": display_id_by_game.get(game_id, game_id),
                "dealId": summary.deal_id,
                "contract": summary.contract,
                "declarerId": declarer_id,
                "declarerName": declarer_name,
                "decision": _normalize_contract(p.raw_decision),
                "decisionText": decision_text,
                "decisionKey": decision_text.lower(),
                "tricks": p.tricks,
                "dump": p.dump,
                "pool": p.pool,
                "whists": p.whists,
                "dpw": f"{p.dump}/{p.pool}/{p.whists}",
                "mmr": p.mmr,
                "cards": _cards_to_sorted_names(p.cards),
                "talon": _cards_to_sorted_names(summary.talon),
                "discardedCards": _cards_to_sorted_names(summary.discarded),
            })
        return result

    def overview_stats(
        self,
        listed_visible: frozenset[str] | None,
        season_id: int | None,
        practice: bool | None,
        viewer_id: str,
    ) -> dict[str, Any]:
        is_compact = self.version() >= prefdata.COMPACT_DEALS_DATABASE_VERSION
        first_game, last_game = self.games_of(season_id)
        if listed_visible is None:
            names = {
                pid: name for pid, name in self.all_user_names().items() if pid not in EXCLUDED_PLAYER_IDS
            }
        else:
            names = self.user_names(pid for pid in listed_visible if pid not in EXCLUDED_PLAYER_IDS)

        # Accumulators: [games, mmr, pos_mmr, neg_abs_mmr, pool, dump, whists, duration]
        raw_totals: dict[str, list[int]] = {pid: [0, 0, 0, 0, 0, 0, 0, 0] for pid in names}
        game_to_players: dict[int, list[str]] = {}

        def note_game(pid: str, gid: int, mmr: int, pool: int, dump: int, whists: int, duration: int) -> None:
            t = raw_totals[pid]
            t[0] += 1
            t[1] += mmr
            if mmr > 0:
                t[2] += mmr
            elif mmr < 0:
                t[3] += -mmr
            t[4] += pool
            t[5] += dump
            t[6] += whists
            t[7] += duration
            owners = game_to_players.get(gid)
            if owners is None:
                game_to_players[gid] = [pid]
            else:
                owners.append(pid)

        if listed_visible is None:
            for pid, gid, mmr, pool, dump, whists, duration in self.db.execute(
                "SELECT player_id, game_id, mmr, pool, dump, whists, duration FROM user_games "
                f"WHERE game_id >= ? AND game_id < ? AND {_game_kind(practice)}",
                (first_game, last_game),
            ):
                if pid in raw_totals:
                    note_game(pid, gid, mmr, pool, dump, whists, duration)
        elif names:
            human_ids = sorted(names)
            for offset in range(0, len(human_ids), _SQL_ID_CHUNK_SIZE):
                chunk = human_ids[offset : offset + _SQL_ID_CHUNK_SIZE]
                placeholders = ", ".join("?" * len(chunk))
                for pid, gid, mmr, pool, dump, whists, duration in self.db.execute(
                    f"SELECT player_id, game_id, mmr, pool, dump, whists, duration FROM user_games "
                    f"WHERE player_id IN ({placeholders}) AND game_id >= ? AND game_id < ? "
                    f"AND {_game_kind(practice)}",
                    (*chunk, first_game, last_game),
                ):
                    note_game(pid, gid, mmr, pool, dump, whists, duration)

        if practice is not False:  # the bots play only practice games
            for bot_id, games in self.bot_games(viewer_id).items():
                raw_totals[bot_id] = [0, 0, 0, 0, 0, 0, 0, 0]
                for g in games:
                    note_game(bot_id, g["id"], g["mmr"], g["pool"], g["dump"], g["whists"], g["duration"])

        accums = {pid: _HandStatsAccumulator() for pid in raw_totals}
        game_ids = list(game_to_players.keys())
        for offset in range(0, len(game_ids), _SQL_ID_CHUNK_SIZE):
            chunk = game_ids[offset : offset + _SQL_ID_CHUNK_SIZE]
            placeholders = ", ".join("?" * len(chunk))
            for gid, data in self.db.execute(
                f"SELECT game_id, data FROM deals WHERE game_id IN ({placeholders})",
                chunk,
            ):
                summary = _summarize_deal_blob(is_compact, data)
                for pid in game_to_players[gid]:
                    accums[pid].add(pid, summary)

        return {
            "by_user": {
                pid: {
                    "totals": _build_game_totals(*raw_totals[pid]),
                    "stats": accums[pid].finish(),
                }
                for pid in raw_totals
            }
        }

    def user_totals(self, player_id: str, season_id: int | None, practice: bool | None = False) -> tuple[int, int]:
        """How many games the player has in the season, and the MMR they made in them; the practice games, which are
        of no season, when `practice` (`season_id` is None then)."""
        return self.db.execute(
            "SELECT count(*), coalesce(sum(mmr), 0) FROM user_games "
            f"WHERE player_id = ? AND game_id >= ? AND game_id < ? AND {_game_kind(practice)}",
            (player_id, *self.games_of(season_id)),
        ).fetchone()

    def user_games(self, player_id: str, season_id: int | None, practice: bool | None = False) -> list[dict[str, Any]]:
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


def make_handler(store: DataStore, *, game_port: int | None = None, prefadmin_port: int | None = None):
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
            if path.startswith("/api/avatar/"):
                player_id = path.removeprefix("/api/avatar/")
                headers = {"Cache-Control": "no-store", "X-Content-Type-Options": "nosniff"}
                if player_id in BOT_AVATARS:  # the same pictures for everyone
                    bot_picture = _bot_avatar(player_id)
                    if bot_picture:
                        _binary_response(self, bot_picture, "image/jpeg", headers=headers)
                    else:
                        _text_response(self, "Not found", status=404, headers=headers)
                    return
                if visible is not None and player_id not in visible:
                    _text_response(self, "Forbidden", status=403, headers=headers)
                    return
                image = None if player_id in EXCLUDED_PLAYER_IDS else database.avatar(player_id)
                if image:
                    _binary_response(self, image, "image/png", headers=headers)
                else:
                    _text_response(self, "Not found", status=404, headers=headers)
                return

            is_admin = visible is None
            listed_visible = visible
            is_stats_path = path.startswith("/api/users/") and path.endswith("/stats")
            if path in ("/api/me", "/api/users", "/api/overview") or is_stats_path:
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

            # True: the practice games, None: every game (EVERYTHING_VIEW), False: the games of the seasons
            view = parse_qs(query).get("season", [""])[0].strip()
            is_practice = True if view == PRACTICE_VIEW else None if view == EVERYTHING_VIEW else False
            season_ok, season_id = (True, None) if is_practice is not False else _parse_season(seasons, query)
            if not season_ok:
                _json_response(self, {"error": "Unknown season"}, status=400)
                return

            if path == "/api/users":
                awards = _finished_seasons(database)["awards"]
                avatar_versions = database.avatar_versions()
                users = []
                if listed_visible is None:
                    names = {
                        pid: name for pid, name in database.all_user_names().items() if pid not in EXCLUDED_PLAYER_IDS
                    }
                    totals = database.season_totals(season_id, is_practice)
                else:
                    names = database.user_names(pid for pid in listed_visible if pid not in EXCLUDED_PLAYER_IDS)
                    totals = {pid: database.user_totals(pid, season_id, is_practice) for pid in names}
                if is_practice is not False:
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
                            "avatar_version": (1 if _bot_avatar(player_id) else 0)
                            if player_id in BOT_AVATARS
                            else avatar_versions.get(player_id, 0),
                        }
                    )
                users.sort(key=lambda u: (-u["total_mmr"], u["player_name"].lower()))
                _json_response(self, users)
                return

            if path == "/api/overview":
                _json_response(self, database.overview_stats(listed_visible, season_id, is_practice, viewer_id))
                return

            if is_stats_path:
                player_id = path[len("/api/users/") : -len("/stats")].strip("/")
                if is_practice is not False and player_id in BOT_NAMES:
                    _json_response(
                        self, database.user_hand_stats(player_id, season_id, is_practice, viewer_id, None)
                    )
                    return
                if visible is not None and player_id not in visible:
                    _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                    return
                if player_id in EXCLUDED_PLAYER_IDS or not database.user_names([player_id]):
                    _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                    return
                if has_subscription and not is_practice:
                    opponent_visible: set[str] | None = (
                        set(database.all_user_names()) if listed_visible is None else set(listed_visible)
                    ) - EXCLUDED_PLAYER_IDS
                else:
                    opponent_visible = None
                _json_response(
                    self,
                    database.user_hand_stats(player_id, season_id, is_practice, viewer_id, opponent_visible),
                )
                return

            if path.startswith("/api/users/") and path.endswith("/deals"):
                filter_name = parse_qs(query).get("filter", [""])[0].strip()
                if filter_name not in VALID_HAND_FILTERS:
                    _json_response(self, {"error": "Unknown filter"}, status=400)
                    return
                player_id = path[len("/api/users/") : -len("/deals")].strip("/")
                if is_practice is not False and player_id in BOT_NAMES:
                    _json_response(
                        self, database.user_filtered_deals(player_id, season_id, is_practice, viewer_id, filter_name)
                    )
                    return
                if visible is not None and player_id not in visible:
                    _json_response(self, {"error": "Only friends can see each other's stats"}, status=403)
                    return
                if player_id in EXCLUDED_PLAYER_IDS or not database.user_names([player_id]):
                    _json_response(self, {"error": f"Unknown user: {player_id}"}, status=404)
                    return
                _json_response(
                    self, database.user_filtered_deals(player_id, season_id, is_practice, viewer_id, filter_name)
                )
                return

            if path.startswith("/api/users/") and path.endswith("/games"):
                player_id = path[len("/api/users/") : -len("/games")].strip("/")
                if is_practice is not False and player_id in BOT_NAMES:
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
                html = html.replace("{{GAME_HREF}}", prefdata.sidebar_href(self, "/", game_port))
                html = html.replace("{{PREFADMIN_HREF}}", prefdata.sidebar_href(self, "/prefadmin/", prefadmin_port))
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
    parser.add_argument("--game-port", type=int, help="game page port for the sidebar link in a standalone setup")
    parser.add_argument("--prefadmin-port", type=int, help="Prefadmin port for the sidebar link in a standalone setup")
    args = parser.parse_args()

    data_path = Path(args.data).resolve()
    store = DataStore(data_path=data_path)
    server = ThreadingHTTPServer(
        (args.host, args.port), make_handler(store, game_port=args.game_port, prefadmin_port=args.prefadmin_port)
    )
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
