# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Tests for compact deal storage in Python (`tools/prefdata.py`) and sync with `server/src/deal_storage.hpp`."""

import re
import sqlite3
import subprocess
import sys
from pathlib import Path

import pytest
from google.protobuf.message import DecodeError

from conftest import PASSWORD, make_database, pref_pb2

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import prefdata  # noqa: E402

UUID_A = "11111111-2222-3333-4444-555555555555"
UUID_B = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
UUID_C = "01234567-89ab-cdef-0123-456789abcdef"
UUID_D = "fedcba98-7654-3210-fedc-ba9876543210"


def set_score(deal, player_id, pool, dump, whists, mmr):
    score = deal.scores[player_id]
    score.pool = pool
    score.dump = dump
    score.whists = whists
    score.mmr = mmr


def make_full_uuid_deal():
    deal = pref_pb2.Deal(
        id=7,
        forehand_id=UUID_B,
        declarer_id=UUID_A,
        contract="7♠",
        end=pref_pb2.DEAL_END_PLAYED,
        server_version="91bc367",
    )
    deal.table_order.extend([UUID_B, UUID_C, UUID_A])
    hands = {
        UUID_A: [
            "ace_of_spades", "king_of_spades", "queen_of_spades", "jack_of_spades", "10_of_spades",
            "9_of_spades", "8_of_spades", "7_of_spades", "ace_of_hearts", "king_of_hearts",
        ],
        UUID_B: [
            "ace_of_clubs", "king_of_clubs", "queen_of_clubs", "jack_of_clubs", "10_of_clubs",
            "9_of_clubs", "8_of_clubs", "7_of_clubs", "queen_of_hearts", "jack_of_hearts",
        ],
        UUID_C: [
            "ace_of_diamonds", "king_of_diamonds", "queen_of_diamonds", "jack_of_diamonds", "10_of_diamonds",
            "9_of_diamonds", "8_of_diamonds", "7_of_diamonds", "10_of_hearts", "9_of_hearts",
        ],
    }
    for pid, cards in hands.items():
        deal.hands[pid].cards.extend(cards)
    deal.talon.extend(["8_of_hearts", "7_of_hearts"])
    deal.discarded_cards.extend(["8_of_hearts", "7_of_hearts"])
    deal.decisions[UUID_A] = "7♠"
    deal.decisions[UUID_B] = "Whist"
    deal.decisions[UUID_C] = "Pass"
    deal.tricks[UUID_A] = 8
    deal.tricks[UUID_B] = 2
    deal.tricks[UUID_C] = 0
    set_score(deal, UUID_A, 4, 0, 0, 12)
    set_score(deal, UUID_B, 0, 0, 8, -4)
    set_score(deal, UUID_C, 0, 2, 0, -8)
    deal.how_to_play[UUID_B] = "Openly"
    for pid, choice in ((UUID_B, "6♠"), (UUID_C, "Pass"), (UUID_A, "7♠"), (UUID_B, "Pass")):
        deal.bids.add(player_id=pid, choice=choice)
    for pid, choice in ((UUID_B, "Half-whist"), (UUID_C, "Pass"), (UUID_B, "Whist")):
        deal.whisting.add(player_id=pid, choice=choice)
    for i in range(10):
        trick = deal.trick_history.add(winner_player_id=UUID_A if i < 8 else UUID_B)
        for pid in (UUID_B, UUID_C, UUID_A):
            trick.plays.add(player_id=pid, card=hands[pid][i])
    return deal


def check_round_trip(deal, expect_legacy=False):
    stored = prefdata.pack_deal(pref_pb2, deal)
    assert stored.HasField("legacy") == expect_legacy
    blob = stored.SerializeToString(deterministic=True)
    decoded = prefdata.deal_from_row(pref_pb2, prefdata.COMPACT_DEALS_DATABASE_VERSION, blob)
    assert decoded.SerializeToString(deterministic=True) == deal.SerializeToString(deterministic=True)
    return stored


def extract_cpp_table(header_text: str, marker: str) -> tuple[str, ...]:
    pattern = rf"// {marker}_BEGIN\s*(.*?)\s*// {marker}_END"
    match = re.search(pattern, header_text, flags=re.DOTALL)
    assert match is not None, f"Missing markers for {marker}"
    return tuple(re.findall(r'"([^"]*)"', match.group(1)))


def test_python_tables_match_cpp_header():
    header = (ROOT / "server" / "src" / "deal_storage.hpp").read_text(encoding="utf-8")
    assert prefdata.DEAL_STORAGE_RANKS == extract_cpp_table(header, "DEAL_STORAGE_RANKS")
    assert prefdata.DEAL_STORAGE_SUITS == extract_cpp_table(header, "DEAL_STORAGE_SUITS")
    assert prefdata.DEAL_STORAGE_CHOICES == extract_cpp_table(header, "DEAL_STORAGE_CHOICES")


def test_deal_schema_guard():
    fields = sorted(field.number for field in pref_pb2.Deal.DESCRIPTOR.fields)
    assert fields == list(range(1, 20)), (
        "A field was added to or removed from Deal: add it to StoredDeal and both codecs "
        "(server/src/deal_storage.hpp and tools/prefdata.py)."
    )
    assert sorted(f.number for f in pref_pb2.DealPlayerScore.DESCRIPTOR.fields) == [1, 2, 3, 4]
    assert sorted(f.number for f in pref_pb2.DealTrick.DESCRIPTOR.fields) == [1, 2]
    assert sorted(f.number for f in pref_pb2.DealTrickCard.DESCRIPTOR.fields) == [1, 2]
    assert sorted(f.number for f in pref_pb2.DealAction.DESCRIPTOR.fields) == [1, 2]


def test_round_trips():
    full = make_full_uuid_deal()
    stored = check_round_trip(full)
    assert stored.table_order_size == 3
    assert not stored.HasField("trick_sizes")
    assert not stored.HasField("hand_players")
    assert not stored.HasField("decision_players")
    assert not stored.HasField("trick_count_players")
    assert not stored.HasField("score_players")
    packed_bytes = stored.SerializeToString(deterministic=True)
    raw_bytes = full.SerializeToString(deterministic=True)
    assert len(packed_bytes) < 220
    assert len(packed_bytes) * 5 < len(raw_bytes)

    # Empty deal
    assert check_round_trip(pref_pb2.Deal()).SerializeToString() == b""

    # 4-player game with sitting-out dealer
    four = pref_pb2.Deal(id=1)
    for pid in (UUID_A, UUID_B, UUID_C):
        four.hands[pid].cards.append("7_of_spades")
        four.tricks[pid] = 3
        set_score(four, pid, 0, 2, 0, -5)
    four.tricks[UUID_D] = 1
    set_score(four, UUID_D, 1, 0, 0, 15)
    stored_four = check_round_trip(four)
    assert len(stored_four.players) == 4
    assert not stored_four.HasField("hand_players")
    assert not stored_four.HasField("trick_count_players")
    assert not stored_four.HasField("score_players")

    # All-pass with 4-play talon tricks and empty player_id
    all_pass = pref_pb2.Deal(id=3, declarer_id="", contract="")
    all_pass.talon.extend(["7_of_clubs", "8_of_diamonds"])
    for pid in (UUID_A, UUID_B, UUID_C):
        all_pass.hands[pid].cards.append("9_of_clubs")
        set_score(all_pass, pid, 0, 1, 0, 0)
    for t in range(3):
        trick = all_pass.trick_history.add(winner_player_id=UUID_A)
        for pid in (UUID_A, UUID_B, UUID_C):
            trick.plays.add(player_id=pid, card="9_of_clubs")
        if t < 2:
            trick.plays.add(player_id="", card="7_of_clubs" if t == 0 else "8_of_diamonds")
    stored_pass = check_round_trip(all_pass)
    assert stored_pass.HasField("declarer") and stored_pass.declarer == 0
    assert stored_pass.HasField("contract") and stored_pass.contract == 0
    assert stored_pass.trick_sizes == b"\x04\x04\x03"

    # Old deal without fields 11-19
    old = pref_pb2.Deal(id=5, declarer_id=UUID_A, contract="6")
    old.talon.extend(["ace_of_spades", "king_of_clubs"])
    old.decisions[UUID_A] = "6"
    set_score(old, UUID_A, 2, 0, 0, 4)
    check_round_trip(old)
    decoded_old = prefdata.deal_from_row(pref_pb2, 9, prefdata.deal_to_row(pref_pb2, old))
    for field in ("forehand_id", "end", "offer_player_id", "offer_tricks", "server_version"):
        assert not decoded_old.HasField(field)

    # Unplayed and short deals
    unplayed = pref_pb2.Deal(id=8, declarer_id=UUID_A, contract="Misère", end=pref_pb2.DEAL_END_NOT_PLAYED)
    unplayed.hands[UUID_A].cards.append("7_of_hearts")
    check_round_trip(unplayed)

    short = pref_pb2.Deal()
    short.CopyFrom(unplayed)
    short.end = pref_pb2.DEAL_END_OFFER
    short.offer_player_id = UUID_A
    short.offer_tricks = 5
    trick = short.trick_history.add(winner_player_id=UUID_B)
    for pid in (UUID_A, UUID_B, UUID_C):
        trick.plays.add(player_id=pid, card="7_of_hearts")
    check_round_trip(short)

    # Concession with explicit zero offer_tricks
    conc = pref_pb2.Deal(
        id=9, declarer_id="", contract="", end=pref_pb2.DEAL_END_CONCESSION,
        offer_player_id=UUID_B, offer_tricks=0,
    )
    stored_conc = check_round_trip(conc)
    assert stored_conc.HasField("offer_tricks") and stored_conc.offer_tricks == 0

    # Bots and UUIDs
    bots = pref_pb2.Deal(id=10, declarer_id="bot-1", contract="Mis.WT")
    bots.table_order.extend([UUID_A, "bot-1", "bot-2"])
    bots.decisions[UUID_A] = "Check"
    bots.decisions["bot-1"] = "Mis.WT"
    bots.decisions["bot-2"] = "Trust"
    bots.how_to_play[UUID_A] = "Closed"
    bots.how_to_play["bot-2"] = "Openly"
    check_round_trip(bots)

    # Empty map keys and uppercase UUID
    upper = "11111111-2222-3333-4444-55555555555A"
    edge = pref_pb2.Deal(id=11)
    edge.hands[""].cards.append("7_of_diamonds")
    edge.hands[upper].cards.append("8_of_diamonds")
    edge.decisions[""] = "Pass"
    edge.tricks[""] = 1
    set_score(edge, "", 0, 0, 0, 0)
    edge.how_to_play[""] = "Openly"
    stored_edge = check_round_trip(edge)
    assert stored_edge.players == [upper.encode("utf-8")]

    # All 32 cards and all choices
    everything = pref_pb2.Deal()
    everything.discarded_cards.extend(prefdata._DEAL_ID_TO_CARD)
    for choice in prefdata.DEAL_STORAGE_CHOICES:
        everything.bids.add(player_id=UUID_A, choice=choice)
    check_round_trip(everything)


def test_legacy_fallback():
    unknown_card = pref_pb2.Deal()
    unknown_card.talon.append("joker")
    check_round_trip(unknown_card, expect_legacy=True)

    unknown_choice = pref_pb2.Deal(contract="11♠")
    check_round_trip(unknown_choice, expect_legacy=True)

    eight_players = pref_pb2.Deal()
    for i in range(8):
        eight_players.tricks[f"p{i}"] = i
    check_round_trip(eight_players, expect_legacy=True)

    ambiguous_id = pref_pb2.Deal(declarer_id="0123456789abcdef")
    check_round_trip(ambiguous_id, expect_legacy=True)

    dup_order = pref_pb2.Deal()
    dup_order.table_order.extend([UUID_A, UUID_A])
    check_round_trip(dup_order, expect_legacy=True)

    empty_order = pref_pb2.Deal()
    empty_order.table_order.append("")
    check_round_trip(empty_order, expect_legacy=True)

    partial_score = pref_pb2.Deal()
    partial_score.scores[UUID_A].mmr = 5
    check_round_trip(partial_score, expect_legacy=True)

    unknown_field = pref_pb2.Deal()
    raw = make_full_uuid_deal().SerializeToString(deterministic=True) + b"\xa0\x01\x01"
    unknown_field.ParseFromString(raw)
    check_round_trip(unknown_field, expect_legacy=True)


def test_malformed_stored_deal():
    with pytest.raises(DecodeError):
        prefdata.deal_from_row(pref_pb2, 9, b"\xff")

    mixed = pref_pb2.StoredDeal(legacy=b"", id=1)
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, mixed)

    bad_legacy = pref_pb2.StoredDeal(legacy=b"\xff")
    with pytest.raises(DecodeError):
        prefdata.unpack_deal(pref_pb2, bad_legacy)

    too_many = pref_pb2.StoredDeal()
    too_many.players.extend(f"p{i}".encode() for i in range(8))
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, too_many)

    empty_player = pref_pb2.StoredDeal(players=[b""])
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, empty_player)

    dup_player = pref_pb2.StoredDeal(players=[b"bot-1", b"bot-1"])
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, dup_player)

    dup_uuid = pref_pb2.StoredDeal(players=[bytes.fromhex(UUID_A.replace("-", "")), UUID_A.encode()])
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, dup_uuid)

    bad_utf8 = pref_pb2.StoredDeal(players=[b"\xff\xfe"])
    with pytest.raises(ValueError):
        prefdata.unpack_deal(pref_pb2, bad_utf8)

    for bad in (
        pref_pb2.StoredDeal(players=[b"bot-1"], table_order_size=2),
        pref_pb2.StoredDeal(declarer=1),
        pref_pb2.StoredDeal(forehand=1),
        pref_pb2.StoredDeal(offer_player=1),
        pref_pb2.StoredDeal(contract=len(prefdata.DEAL_STORAGE_CHOICES)),
        pref_pb2.StoredDeal(talon=b"\x20"),
        pref_pb2.StoredDeal(discarded=b"\xff"),
        pref_pb2.StoredDeal(players=[b"bot-1"], hand_cards=[b"\x20"]),
        pref_pb2.StoredDeal(hand_cards=[b"\x00"]),
        pref_pb2.StoredDeal(players=[b"bot-1", b"bot-2"], trick_counts=[1], trick_count_players=b"\x01\x02"),
        pref_pb2.StoredDeal(players=[b"bot-1"], trick_counts=[1, 2], trick_count_players=b"\x01\x01"),
        pref_pb2.StoredDeal(players=[b"bot-1"], scores=[1, 2]),
        pref_pb2.StoredDeal(how_to_play=b"\x00"),
        pref_pb2.StoredDeal(players=[b"bot-1"], how_to_play=b"\x01\x09\x01\x0a"),
        pref_pb2.StoredDeal(players=[b"bot-1"], how_to_play=b"\x01\xff"),
        pref_pb2.StoredDeal(players=[b"bot-1"], decisions=b"\xff"),
        pref_pb2.StoredDeal(bids=b"\x00"),
        pref_pb2.StoredDeal(whisting=b"\x01\x01"),
        pref_pb2.StoredDeal(players=[b"bot-1"], trick_winners=b"\x01", plays=b"\x20\x21"),
        pref_pb2.StoredDeal(players=[b"bot-1"], trick_winners=b"\x01", trick_sizes=b"\x01\x02"),
        pref_pb2.StoredDeal(players=[b"bot-1"], trick_winners=b"\x01", trick_sizes=b"\x02", plays=b"\x20"),
        pref_pb2.StoredDeal(players=[b"bot-1"], trick_winners=b"\x01", trick_sizes=b"\x01", plays=b"\x40"),
    ):
        with pytest.raises(ValueError):
            prefdata.unpack_deal(pref_pb2, bad)


def test_deal_from_row_version_dispatch():
    deal = make_full_uuid_deal()
    raw = deal.SerializeToString(deterministic=True)
    compact = prefdata.deal_to_row(pref_pb2, deal)
    assert prefdata.deal_from_row(pref_pb2, 8, raw).SerializeToString(deterministic=True) == raw
    assert prefdata.deal_from_row(pref_pb2, 9, compact).SerializeToString(deterministic=True) == raw


def test_cross_language_v8_upgrade_and_byte_identity(cli_path, tmp_path):
    db = tmp_path / "game.db"
    alice, bob, carol, dave = make_database(cli_path, db, ["Alice", "Bob", "Carol", "Dave"])

    full = make_full_uuid_deal()

    four = pref_pb2.Deal(id=1)
    for pid in (alice, bob, carol):
        four.hands[pid].cards.append("7_of_spades")
        four.tricks[pid] = 3
        set_score(four, pid, 0, 2, 0, -5)
    four.tricks[dave] = 1
    set_score(four, dave, 1, 0, 0, 15)

    all_pass = pref_pb2.Deal(id=2, declarer_id="", contract="")
    all_pass.talon.extend(["7_of_clubs", "8_of_diamonds"])
    for pid in (alice, bob, carol):
        all_pass.hands[pid].cards.append("9_of_clubs")
        set_score(all_pass, pid, 0, 1, 0, 0)
    for t in range(3):
        trick = all_pass.trick_history.add(winner_player_id=alice)
        for pid in (alice, bob, carol):
            trick.plays.add(player_id=pid, card="9_of_clubs")
        if t < 2:
            trick.plays.add(player_id="", card="7_of_clubs" if t == 0 else "8_of_diamonds")

    old = pref_pb2.Deal(id=1, declarer_id=alice, contract="6")
    old.talon.extend(["ace_of_spades", "king_of_clubs"])
    old.decisions[alice] = "6"
    set_score(old, alice, 2, 0, 0, 4)

    short = pref_pb2.Deal(
        id=2, declarer_id=alice, contract="Misère", end=pref_pb2.DEAL_END_OFFER,
        offer_player_id=alice, offer_tricks=5, server_version="91bc367",
    )
    short.table_order.extend([alice, bob, carol])
    short.hands[alice].cards.append("7_of_hearts")
    short.bids.add(player_id=alice, choice="Misère")
    short.bids.add(player_id=bob, choice="Pass")
    short.whisting.add(player_id=bob, choice="Catch")
    short.how_to_play[bob] = "Closed"
    set_score(short, alice, 0, 0, 0, 10)

    concession = pref_pb2.Deal(
        id=3, declarer_id="", contract="", end=pref_pb2.DEAL_END_CONCESSION,
        offer_player_id=bob, offer_tricks=0,
    )

    bots = pref_pb2.Deal(id=1, declarer_id="bot-1", contract="Mis.WT")
    bots.table_order.extend([alice, "bot-1", "bot-2"])
    bots.decisions[alice] = "Check"
    bots.decisions["bot-1"] = "Mis.WT"
    bots.decisions["bot-2"] = "Trust"
    set_score(bots, alice, 0, 0, 0, -2)
    set_score(bots, "bot-1", 1, 0, 0, 4)
    set_score(bots, "bot-2", 0, 0, 0, -2)

    legacy = pref_pb2.Deal(id=1, declarer_id=alice, contract="11♠")

    cases = [
        (1, 7, full),
        (2, 1, four),
        (2, 2, all_pass),
        (3, 1, old),
        (3, 2, short),
        (3, 3, concession),
        (4, 1, bots),
        (5, 1, legacy),
    ]
    game_ids = sorted({gid for gid, _, _ in cases})

    # Make it a version 8 database with raw Deal blobs.
    with sqlite3.connect(db) as conn:
        conn.execute("PRAGMA user_version = 8")
        conn.executemany("INSERT INTO games (id) VALUES (?)", [(gid,) for gid in game_ids])
        conn.executemany(
            "INSERT INTO deals (game_id, deal_id, data) VALUES (?, ?, ?)",
            [(gid, did, deal.SerializeToString(deterministic=True)) for gid, did, deal in cases],
        )

    def show_game(gid):
        res = subprocess.run(
            [str(cli_path), str(db), "show", "--game", str(gid)],
            check=True, capture_output=True, text=True,
        )
        # Strip timestamped log lines (e.g. `[2026-...] [info] [game_data.hpp:...] ...`).
        return "\n".join(line for line in res.stdout.splitlines() if not line.startswith("[20"))

    # 1. Save C++ version 8 `pref-cli show --game` output.
    before = {gid: show_game(gid) for gid in game_ids}

    # 2. Trigger C++ upgrade to version 9 via a pref-cli write command.
    subprocess.run(
        [str(cli_path), str(db), "add", "--terms", alice],
        check=True, capture_output=True, text=True,
    )
    with sqlite3.connect(db) as conn:
        assert conn.execute("PRAGMA user_version").fetchone()[0] == 10
        rows = conn.execute("SELECT game_id, deal_id, data FROM deals ORDER BY rowid").fetchall()

    after = {gid: show_game(gid) for gid in game_ids}
    assert after == before

    # 3 & 4. Decode with Python and verify exact byte-for-byte packer identity with C++.
    assert len(rows) == len(cases)
    for (gid, did, original), (rgid, rdid, cpp_blob) in zip(cases, rows):
        assert (rgid, rdid) == (gid, did)
        decoded = prefdata.deal_from_row(pref_pb2, 9, cpp_blob)
        assert decoded.SerializeToString(deterministic=True) == original.SerializeToString(deterministic=True)
        py_blob = prefdata.deal_to_row(pref_pb2, original)
        assert py_blob == cpp_blob, f"Byte mismatch on game={gid} deal={did}"
