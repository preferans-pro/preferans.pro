# SPDX-License-Identifier: AGPL-3.0-only
"""Focused checks for the offline, aggregate-only replay audit."""

import importlib.util
import json
from pathlib import Path
import sqlite3
import subprocess
import sys

from conftest import pref_pb2

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
spec = importlib.util.spec_from_file_location("bot_replay_audit", ROOT / "tools" / "bot_replay_audit.py")
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)


def full_deal():
    deal = pref_pb2.Deal(contract="9 WT", declarer_id="private-a")
    players = ["private-a", "private-b", "private-c"]
    cards = sorted(audit.DECK)
    for player, hand in zip(players, (cards[:10], cards[10:20], cards[20:30])):
        deal.hands[player].cards.extend(hand)
    deal.talon.extend(cards[30:])
    hands = {p: set(deal.hands[p].cards) for p in players}
    order = players[:]
    for _ in range(10):
        trick = deal.trick_history.add()
        lead = None
        candidates = []
        for player in order:
            hand = hands[player]
            suited = sorted(c for c in hand if c.endswith("_of_" + lead)) if lead else []
            card = suited[0] if suited else sorted(hand)[0]
            hand.remove(card)
            rank, suit = card.split("_of_")
            lead = lead or suit
            candidates.append((suit == lead, audit.RANKS.index(rank), player))
            trick.plays.add(player_id=player, card=card)
        winner = max(candidates)[2]
        trick.winner_player_id = winner
        deal.tricks[winner] += 1
        i = order.index(winner)
        order = order[i:] + order[:i]
    for player in players:
        deal.tricks[player] += 0
    return deal


def test_replay_complete_and_corrupt():
    deal = full_deal()
    assert audit.replay(deal) == "valid"
    deal.trick_history[0].winner_player_id = "private-invalid"
    assert audit.replay(deal) == "invalid"
    del deal.trick_history[-1]
    assert audit.replay(deal) == "incomplete_history"


def test_final_contract_without_discards_is_ambiguous():
    deal = full_deal()
    # A final ordinary bid can replace a WT auction bid, which was not saved;
    # missing discards could also be an incomplete record.
    for contract in ("9", "10", "9♠", "10♥"):
        deal.contract = contract
        assert audit.replay(deal) == "incomplete_setup"


def all_pass_deal():
    deal = pref_pb2.Deal()
    players = ["private-a", "private-b", "private-c"]
    cards = sorted(audit.DECK)
    for player, hand in zip(players, (cards[:10], cards[10:20], cards[20:30])):
        deal.hands[player].cards.extend(hand)
    deal.talon.extend(cards[30:])
    hands = {p: set(deal.hands[p].cards) for p in players}
    winner = None
    for index in range(10):
        leader = players[0] if index < 3 else winner
        start = players.index(leader)
        order = players[start:] + players[:start]
        lead = deal.talon[index].split("_of_")[1] if index < 2 else None
        trick = deal.trick_history.add()
        best_suit, best_rank = None, -1
        for player in order:
            hand = hands[player]
            suited = sorted(c for c in hand if c.endswith("_of_" + lead)) if lead else []
            card = suited[0] if suited else sorted(hand)[0]
            hand.remove(card)
            rank, suit = card.split("_of_")
            lead = lead or suit
            value = audit.RANKS.index(rank)
            if best_suit is None or (suit == best_suit and value > best_rank) or (
                    suit != best_suit and suit == lead):
                winner, best_suit, best_rank = player, suit, value
            trick.plays.add(player_id=player, card=card)
        if index < 2:
            trick.plays.add(card=deal.talon[index])
        trick.winner_player_id = winner
        deal.tricks[winner] += 1
    for player in players:
        deal.tricks[player] += 0
    return deal


def test_all_pass_forced_forehand_and_talon():
    deal = all_pass_deal()
    assert any(deal.trick_history[i].winner_player_id != deal.trick_history[0].plays[0].player_id
               for i in (0, 1))
    assert audit.replay(deal) == "valid"
    deal.trick_history[0].plays[3].card = deal.talon[1]
    assert audit.replay(deal) == "invalid"
    deal.trick_history[0].plays[3].card = deal.talon[0]
    previous = next(i for i in (0, 1)
                    if deal.trick_history[i].winner_player_id != deal.trick_history[0].plays[0].player_id)
    following = deal.trick_history[previous + 1]
    plays = []
    for play in following.plays[:3]:
        copy = pref_pb2.DealTrickCard()
        copy.CopyFrom(play)
        plays.append(copy)
    start = next(i for i, play in enumerate(plays)
                 if play.player_id == deal.trick_history[previous].winner_player_id)
    for destination, source in zip(following.plays, plays[start:] + plays[:start]):
        destination.CopyFrom(source)
    assert audit.replay(deal) == "invalid"


def test_audit_split_privacy_and_readonly(tmp_path):
    path = tmp_path / "input.db"
    deal = full_deal()
    deal.decisions["private-b"] = "Whist"
    deal.decisions["private-c"] = "secret value"
    with sqlite3.connect(path) as db:
        db.executescript("PRAGMA user_version=7; CREATE TABLE games(id INTEGER); "
                         "CREATE TABLE deals(game_id INTEGER, deal_id INTEGER, data BLOB);")
        db.executemany("INSERT INTO games VALUES (?)", [(i,) for i in range(1, 21)])
        db.executemany("INSERT INTO deals VALUES (?, ?, ?)", [
            (1, 1, deal.SerializeToString()), (1, 2, b"\xff"),
            (2, 1, pref_pb2.Deal(contract="secret value").SerializeToString()),
            (999, 1, b""),
        ])
    before = path.read_bytes()
    command = [sys.executable, str(ROOT / "tools" / "bot_replay_audit.py"), str(path)]
    first = subprocess.run(command, check=True, capture_output=True, text=True).stdout
    second = subprocess.run(command, check=True, capture_output=True, text=True).stdout
    assert first == second
    assert "private" not in first and "secret" not in first and str(path) not in first
    assert path.read_bytes() == before
    report = json.loads(first)
    assert report["orphan_deals"] == 1
    sides = report["partitions"]
    assert sum(s["games"] for s in sides.values()) == 20
    assert sum(s["deals"] for s in sides.values()) == 3
    assert sides[audit.partition(1)]["replay"]["valid"] == 1
    assert sides[audit.partition(1)]["malformed_protobuf"] == 1
    assert sides[audit.partition(2)]["replay"]["incomplete_history"] == 1


def test_audit_version_9_compact_legacy_and_malformed(tmp_path):
    import prefdata

    path = tmp_path / "input-v9.db"
    deal = full_deal()
    deal.decisions["private-b"] = "Whist"
    legacy_deal = pref_pb2.Deal(contract="11♠")
    compact_blob = prefdata.deal_to_row(pref_pb2, deal)
    legacy_blob = prefdata.deal_to_row(pref_pb2, legacy_deal)
    compact_msg = pref_pb2.StoredDeal()
    compact_msg.ParseFromString(compact_blob)
    assert not compact_msg.HasField("legacy")
    legacy_msg = pref_pb2.StoredDeal()
    legacy_msg.ParseFromString(legacy_blob)
    assert legacy_msg.HasField("legacy")
    malformed_stored = pref_pb2.StoredDeal(declarer=1).SerializeToString()

    with sqlite3.connect(path) as db:
        db.executescript(
            "PRAGMA user_version=9; CREATE TABLE games(id INTEGER); "
            "CREATE TABLE deals(game_id INTEGER, deal_id INTEGER, data BLOB);"
        )
        db.executemany("INSERT INTO games VALUES (?)", [(i,) for i in range(1, 5)])
        db.executemany(
            "INSERT INTO deals VALUES (?, ?, ?)",
            [
                (1, 1, compact_blob),
                (1, 2, b"\xff"),
                (2, 1, legacy_blob),
                (3, 1, malformed_stored),
                (999, 1, b""),
            ],
        )
    before = path.read_bytes()
    command = [sys.executable, str(ROOT / "tools" / "bot_replay_audit.py"), str(path)]
    output = subprocess.run(command, check=True, capture_output=True, text=True).stdout
    assert "private" not in output and str(path) not in output
    assert path.read_bytes() == before
    report = json.loads(output)
    assert report["orphan_deals"] == 1
    sides = report["partitions"]
    assert sides[audit.partition(1)]["replay"]["valid"] == 1
    assert sides[audit.partition(2)]["contracts"]["other_or_missing"] == 1
    assert sum(s["malformed_protobuf"] for s in sides.values()) == 2
