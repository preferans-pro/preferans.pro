# SPDX-License-Identifier: AGPL-3.0-only
"""Offline aggregate audit of recorded deals, not a bot trainer or strength test.

Usage: python3 tools/bot_replay_audit.py /path/to/game.db
Games are assigned by SHA-256 of their database game ID to a fixed 20% holdout.
The split is stable for one database, not a cross-database player-disjoint split.
No player identifiers, card histories or database path are emitted.
"""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import tempfile

from google.protobuf.message import DecodeError

from prefdata import deal_from_row, load_protos, open_database


SUITS = {"♠": "spades", "♣": "clubs", "♦": "diamonds", "♥": "hearts"}
RANKS = ("7", "8", "9", "10", "jack", "queen", "king", "ace")
DECK = {f"{rank}_of_{suit}" for rank in RANKS for suit in SUITS.values()}


def partition(game_id):
    digest = hashlib.sha256(f"preferans-bot-audit-v1:{game_id}".encode()).digest()
    return "holdout" if int.from_bytes(digest[:8], "big") % 5 == 0 else "development"


def contract_trump(contract):
    if re.fullmatch(r"(6|7|8|9|10)[♠♣♦♥]?", contract):
        return True, SUITS.get(contract[-1])
    if contract in ("Misère", "Mis.WT", "9 WT"):
        return True, None
    return False, None


def replay(deal):
    """Check complete, reconstructable declared contracts and all-pass deals.

    Checks deck/hands, play ownership, turn order, follow suit/trump and winners.
    The first two all-pass tricks use the talon suit, not the talon card as a
    contender. The first player in the record is the forehand.
    """
    if len(deal.trick_history) != 10:
        return "incomplete_history"
    all_pass = not deal.contract and not deal.declarer_id
    supported, trump = contract_trump(deal.contract)
    if all_pass:
        supported, trump = True, None
    if not supported:
        return "unsupported_contract"
    if (len(deal.hands) != 3 or "" in deal.hands
            or (not all_pass and deal.declarer_id not in deal.hands)
            or any(len(hand.cards) != 10 for hand in deal.hands.values())
            or len(deal.talon) != 2):
        return "incomplete_setup"
    original = [card for hand in deal.hands.values() for card in hand.cards] + list(deal.talon)
    if len(set(original)) != 32 or set(original) != DECK:
        return "invalid"
    hands = {player: set(hand.cards) for player, hand in deal.hands.items()}
    without_talon = all_pass or deal.contract in ("Mis.WT", "9 WT")
    if without_talon:
        if deal.discarded_cards:
            return "invalid"
    else:
        if len(deal.discarded_cards) != 2:
            return "incomplete_setup"
        combined = hands[deal.declarer_id] | set(deal.talon)
        discarded = set(deal.discarded_cards)
        if len(discarded) != 2 or not discarded <= combined:
            return "invalid"
        hands[deal.declarer_id] = combined - discarded
    order = None
    previous_winner = None
    wins = Counter()
    for index, trick in enumerate(deal.trick_history):
        plays = list(trick.plays)
        if all_pass and index < 2:
            if (len(plays) != 4 or plays[3].player_id
                    or plays[3].card != deal.talon[index]):
                return "invalid"
            lead = deal.talon[index].split("_of_")[1]
            plays = plays[:3]
        else:
            lead = None
        if len(plays) != 3:
            return "invalid"
        players = [play.player_id for play in plays]
        if set(players) != set(hands) or len(set(players)) != 3:
            return "invalid"
        if order is None:
            order = players
        else:
            first = 0 if all_pass and index < 3 else order.index(previous_winner)
            if players != order[first:] + order[:first]:
                return "invalid"
        winner = None
        best_suit = None
        best_rank = -1
        for play in plays:
            card = play.card
            hand = hands[play.player_id]
            if card not in hand:
                return "invalid"
            rank, suit = card.split("_of_")
            if lead is None:
                lead = suit
            if suit != lead:
                if any(c.endswith("_of_" + lead) for c in hand):
                    return "invalid"
                if trump and suit != trump and any(c.endswith("_of_" + trump) for c in hand):
                    return "invalid"
            rank_value = RANKS.index(rank)
            if (winner is None or
                    (suit == best_suit and rank_value > best_rank) or
                    (suit != best_suit and
                     ((trump and suit == trump) or
                      (best_suit != trump and suit == lead)))):
                winner, best_suit, best_rank = play.player_id, suit, rank_value
            hand.remove(card)
        if winner != trick.winner_player_id:
            return "invalid"
        previous_winner = winner
        wins[winner] += 1
    if deal.tricks and (set(deal.tricks) != set(hands)
                        or any(deal.tricks[player] != wins[player] for player in hands)):
        return "invalid"
    return "valid"


def audit(db, proto):
    # One snapshot for both tables, including games without deals and orphan deals.
    db.execute("BEGIN")
    version = db.execute("PRAGMA user_version").fetchone()[0]
    games = {row[0] for row in db.execute("SELECT id FROM games")}
    result = {
        side: {"games": 0, "deals": 0, "contracts": {}, "recorded_decisions": {},
               "replay": {}, "malformed_protobuf": 0}
        for side in ("development", "holdout")
    }
    for game in games:
        result[partition(game)]["games"] += 1
    orphans = 0
    contracts = {side: Counter() for side in result}
    whists = {side: Counter() for side in result}
    replays = {side: Counter() for side in result}
    for game_id, blob in db.execute("SELECT game_id, data FROM deals"):
        if game_id not in games:
            orphans += 1
            continue
        side = partition(game_id)
        bucket = result[side]
        bucket["deals"] += 1
        try:
            deal = deal_from_row(proto, version, blob)
        except (DecodeError, ValueError):
            bucket["malformed_protobuf"] += 1
            continue
        # Whitelist all output values: arbitrary stored strings may contain private data.
        supported, _ = contract_trump(deal.contract)
        label = deal.contract if supported else "other_or_missing"
        contracts[side][label] += 1
        for decision in deal.decisions.values():
            if decision in ("Whist", "Half-whist", "Pass", "PassWhist", "PassPass"):
                whists[side][decision] += 1
        replays[side][replay(deal)] += 1
    for side in result:
        result[side]["contracts"] = dict(sorted(contracts[side].items()))
        result[side]["recorded_decisions"] = dict(sorted(whists[side].items()))
        result[side]["replay"] = dict(sorted(replays[side].items()))
    return {"split": "sha256-game-id-v1, 20% holdout", "partitions": result,
            "orphan_deals": orphans,
            "limitations": "Aggregate coverage and recorded-play legality only; not bot strength, "
                           "imitation, auction reconstruction, or open/closed whist inference. "
                           "Pass decisions may be bids rather than whist choices."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("database", type=Path, help="game SQLite database (opened read-only)")
    args = parser.parse_args()
    db = open_database(args.database)
    if db is None:
        parser.error("database is missing or empty")
    try:
        with tempfile.TemporaryDirectory(prefix="preferans-audit-") as generated:
            (proto,) = load_protos(Path(generated), ["pref.proto"])
            print(json.dumps(audit(db, proto), ensure_ascii=False, indent=2, sort_keys=True))
    finally:
        db.close()


if __name__ == "__main__":
    main()
