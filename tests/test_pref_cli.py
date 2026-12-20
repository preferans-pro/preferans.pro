# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""pref-cli with several values per option: each of them done in one transaction, and nothing done when one of them
isn't valid."""

import re
import sqlite3
import subprocess

from pathlib import Path
import sys
import pytest

from conftest import PASSWORD, pref_pb2

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import prefdata  # noqa: E402

MISSING = '00000000-0000-0000-0000-000000000000'


@pytest.fixture
def cli(cli_path, tmp_path):
    db = tmp_path / 'game.db'

    def run(*args, check=True):
        result = subprocess.run([str(cli_path), str(db), *args], capture_output=True, text=True)
        # The log goes to the standard output, the errors with it
        result.output = result.stdout + result.stderr
        if check:
            assert result.returncode == 0, result.output
        return result

    run.db = db
    return run


@pytest.fixture
def users(cli):
    ids = []
    for name in ('Alice', 'Bob', 'Carol', 'Dave'):
        out = cli('add', '--user', name, PASSWORD)
        ids.append(re.search(r'profileId: (\S+)', out.stdout + out.stderr).group(1))
    return ids


def query(cli, sql, *params):
    with sqlite3.connect(cli.db) as conn:
        return conn.execute(sql, params).fetchall()


def friends_of(cli, player_id):
    return {row[0] for row in query(cli, 'SELECT friend_id FROM friends WHERE player_id = ?', player_id)}


def requests_of(cli, player_id):
    return {row[0] for row in query(cli, 'SELECT to_id FROM friend_requests WHERE player_id = ?', player_id)}


def subscribed(cli):
    return {row[0] for row in query(cli, 'SELECT player_id FROM users WHERE subscription = 1')}


def test_friends(cli, users):
    a, b, c, d = users
    cli('add', '--friend', a, b, c, b)
    assert friends_of(cli, a) == {b, c}
    assert friends_of(cli, b) == {a}
    out = cli('show', '--friends', a, b).stdout
    assert f'== {a} | Alice ==' in out and f'== {b} | Bob ==' in out

    failed = cli('add', '--friend', a, d, MISSING, 'nope', check=False)
    assert failed.returncode == 1
    assert MISSING in failed.output and 'nope' in failed.output
    assert friends_of(cli, a) == {b, c}
    assert cli('add', '--friend', a, b, a, check=False).returncode == 1

    cli('remove', '--friend', a, b, c)
    assert friends_of(cli, a) == set() and friends_of(cli, b) == set()


def test_friend_requests(cli, users):
    """The requests that wait for an answer are made in the game: pref-cli shows and keeps them, and a friendship it
    makes answers the ones between the two."""
    a, b, c, d = users
    with sqlite3.connect(cli.db) as conn:
        conn.executemany('INSERT INTO friend_requests VALUES (?, ?)', [(a, b), (c, a), (d, a)])
    out = cli('show', '--friends', a).stdout
    assert f'{b} | Bob | request sent' in out
    assert f'{c} | Carol | request received' in out and f'{d} | Dave | request received' in out
    assert 'Friend requests: 1 sent, 2 received' in cli('show', '--user', a).stdout

    cli('add', '--friend', a, c)
    assert friends_of(cli, a) == {c} and friends_of(cli, c) == {a}
    assert requests_of(cli, a) == {b} and requests_of(cli, c) == set() and requests_of(cli, d) == {a}
    lines = cli('show', '--friends', a).stdout.splitlines()
    assert f'{c} | Carol' in lines
    assert f'{d} | Dave | request received' in lines and f'{b} | Bob | request sent' in lines

    # stored again by any command, they stay
    cli('add', '--subscription', b)
    assert requests_of(cli, a) == {b} and requests_of(cli, d) == {a}

    # a user who is removed takes the requests with them, sent and received
    cli('remove', '--user', a)
    assert query(cli, 'SELECT * FROM friend_requests') == []
    assert friends_of(cli, c) == set()


def test_subscriptions(cli, users):
    a, b, c, d = users
    assert cli('add', '--subscription', a, MISSING, check=False).returncode == 1
    assert subscribed(cli) == set()
    cli('add', '--subscription', a, b, c)
    assert subscribed(cli) == {a, b, c}
    cli('remove', '--subscription', a, c)
    assert subscribed(cli) == {b}


def accepted_terms(cli):
    return {row[0] for row in query(cli, 'SELECT player_id FROM users WHERE terms_accepted = 1')}


def test_terms(cli, users):
    """A user made with pref-cli hasn't accepted the terms of use; pref-cli marks them accepted or not."""
    a, b, c, d = users
    assert accepted_terms(cli) == set()
    assert 'Terms of use: not accepted' in cli('show', '--user', a).stdout
    assert cli('add', '--terms', a, MISSING, check=False).returncode == 1
    assert accepted_terms(cli) == set()
    cli('add', '--terms', a, b, c)
    assert accepted_terms(cli) == {a, b, c}
    assert 'Terms of use: accepted' in cli('show', '--user', a).stdout
    # accepted already: a warning, not an error
    cli('add', '--terms', a)
    assert cli('remove', '--terms', a, MISSING, check=False).returncode == 1
    assert accepted_terms(cli) == {a, b, c}
    cli('remove', '--terms', a, c, d)
    assert accepted_terms(cli) == {b}


def test_users(cli, users):
    a, b, c, d = users
    cli('add', '--friend', d, a, b, c)
    out = cli('show', '--user', a, b).stdout
    assert 'Name:     Alice' in out and 'Name:     Bob' in out
    assert cli('show', '--user', a, MISSING, check=False).returncode == 1

    failed = cli('remove', '--user', a, b, MISSING, check=False)
    assert failed.returncode == 1
    assert len(query(cli, 'SELECT * FROM users')) == 4
    cli('remove', '--user', a, b)
    assert {row[0] for row in query(cli, 'SELECT player_id FROM users')} == {c, d}
    assert friends_of(cli, d) == {c}


def test_show_game_includes_sitting_dealer(cli, users):
    a, b, c, d = users
    deal = pref_pb2.Deal(id=1)
    for player_id in (a, b, c):
        deal.hands[player_id].cards.append('7_of_spades')
    deal.scores[d].pool = 2
    deal.scores[d].mmr = 5
    pass_deal = pref_pb2.Deal(id=2)
    for player_id in (a, b, c):
        pass_deal.hands[player_id].cards.append('8_of_spades')
        pass_deal.tricks[player_id] = 3
    pass_deal.tricks[d] = 1
    pass_deal.scores[d].dump = 0
    pass_deal.scores[d].mmr = 10
    with sqlite3.connect(cli.db) as conn:
        conn.execute('INSERT INTO games VALUES (1)')
        conn.execute('INSERT INTO deals VALUES (1, 1, ?)', (prefdata.deal_to_row(pref_pb2, deal),))
        conn.execute('INSERT INTO deals VALUES (1, 2, ?)', (prefdata.deal_to_row(pref_pb2, pass_deal),))

    out = cli('show', '--game', '1').stdout
    dealer_lines = [line for line in out.splitlines() if line.strip().startswith('Dave')]
    assert len(dealer_lines) == 2
    assert [cell.strip() for cell in dealer_lines[0].split('|')] == ['Dave', '', 'Sitting out', '-', '0/2/0', '+5']
    assert [cell.strip() for cell in dealer_lines[1].split('|')] == ['Dave', '', 'Sitting out', '1', '0/0/0', '+10']
    assert all(f'{name} ' in out for name in ('Alice', 'Bob', 'Carol'))


def test_games_and_tokens(cli, users):
    a, b, c, d = users
    with sqlite3.connect(cli.db) as conn:
        for player_id in (a, b, c):
            for game_id in (1, 2, 3):
                conn.execute('INSERT INTO user_games VALUES (?, ?, 0, 0, 0, 0, 0, 0, 0)', (player_id, game_id))
            for token in ('t1', 't2', 't3'):
                conn.execute('INSERT INTO auth_tokens VALUES (?, ?)', (player_id, token))
        conn.executemany('INSERT INTO games VALUES (?)', [(1,), (2,)])

    def games_of(player_id):
        return {row[0] for row in query(cli, 'SELECT game_id FROM user_games WHERE player_id = ?', player_id)}

    def tokens_of(player_id):
        return {row[0] for row in query(cli, 'SELECT token FROM auth_tokens WHERE player_id = ?', player_id)}

    out = cli('show', '--game', '1', '2').stdout
    assert 'Game #1' in out and 'Game #2' in out
    failed = cli('show', '--game', '1', '9', 'x', check=False)
    assert failed.returncode == 1 and 'game 9 not found' in failed.output and 'invalid game ID x' in failed.output
    assert cli('show', '--games', a, b).stdout.count('| S') == 6

    assert cli('remove', '--game', a, '1', '4', check=False).returncode == 1
    assert games_of(a) == {1, 2, 3}
    cli('remove', '--game', a, '1', '3')
    assert games_of(a) == {2}
    cli('remove', '--games', a, b)
    assert games_of(a) == set() and games_of(b) == set() and games_of(c) == {1, 2, 3}

    assert cli('remove', '--tokens', a, '--token=t1', '--token=t9', check=False).returncode == 1
    assert tokens_of(a) == {'t1', 't2', 't3'}
    cli('remove', '--tokens', a, '--token=t1', '--token=t3')
    assert tokens_of(a) == {'t2'}
    cli('remove', '--tokens', a, b)
    assert tokens_of(a) == set() and tokens_of(b) == set() and tokens_of(c) == {'t1', 't2', 't3'}
    assert cli('show', '--tokens', c).stdout.splitlines()[-3:] == ['t1', 't2', 't3']


def test_avatars(cli, users):
    """`show --user` tells whether a user has a picture. The pictures aren't in the data pref-cli writes: the users
    keep theirs, and a user removed takes theirs along."""
    a, b, c, d = users
    assert 'Avatar:   no' in cli('show', '--user', a).stdout
    with sqlite3.connect(cli.db) as conn:
        for player_id in (a, b):
            conn.execute('INSERT INTO avatars VALUES (?, 7, ?)', (player_id, b'\x89PNG'))
    out = cli('show', '--user', a, c).stdout
    assert 'Avatar:   yes, version 7' in out and 'Avatar:   no' in out
    cli('add', '--friend', a, c)
    assert {row[0] for row in query(cli, 'SELECT player_id FROM avatars')} == {a, b}
    cli('remove', '--user', b)
    assert query(cli, 'SELECT player_id, version, image FROM avatars') == [(a, 7, b'\x89PNG')]


def admins(cli):
    return {row[0] for row in query(cli, 'SELECT player_id FROM users WHERE admin = 1')}


def bans(cli):
    rows = query(cli, 'SELECT player_id, banned_until, ban_reason FROM users WHERE banned = 1')
    return {row[0]: (row[1], row[2]) for row in rows}


def test_admins(cli, users):
    """An administrator logs in to Prefadmin: the first one is made with pref-cli."""
    a, b, c, d = users
    assert 'Admin:    no' in cli('show', '--user', a).stdout
    assert cli('add', '--admin', a, MISSING, check=False).returncode == 1
    assert admins(cli) == set()
    cli('add', '--admin', a, b)
    assert admins(cli) == {a, b}
    assert 'Admin:    yes' in cli('show', '--user', a).stdout
    assert f'{a} | Alice' in cli('show', '--users').stdout and '| admin' in cli('show', '--users').stdout
    # kept when pref-cli stores the data for another command
    cli('add', '--subscription', c)
    assert admins(cli) == {a, b}
    cli('remove', '--admin', a)
    assert admins(cli) == {b}


def test_bans(cli, users):
    """A banned player isn't logged in until the date, or ever; a ban that has ended is no ban."""
    a, b, c, d = users
    assert cli('add', '--ban', a, '--until=2020-01-01', check=False).returncode == 1  # not to come
    assert cli('add', '--ban', a, '--until=2099-13-01', check=False).returncode == 1  # not a date
    assert cli('add', '--ban', a, MISSING, check=False).returncode == 1
    assert bans(cli) == {}

    cli('add', '--ban', a, b, '--until=2099-01-31', '--reason=cheating')
    until = bans(cli)[a][0]
    assert until > 0 and bans(cli) == {a: (until, 'cheating'), b: (until, 'cheating')}
    assert 'Banned:   until 01/31/2099, cheating' in cli('show', '--user', a).stdout
    cli('add', '--ban', c)
    assert bans(cli)[c] == (0, '')
    assert 'Banned:   for good' in cli('show', '--user', c).stdout
    assert '| banned' in cli('show', '--users').stdout

    # a ban that has ended shows so, and counts as none
    with sqlite3.connect(cli.db) as conn:
        conn.execute('UPDATE users SET banned_until = 1000 WHERE player_id = ?', (b,))
    assert 'Banned:   no (the ban ended' in cli('show', '--user', b).stdout

    cli('remove', '--ban', a, c, d)  # d isn't banned: a warning, not an error
    assert set(bans(cli)) == {b}
    assert query(cli, 'SELECT banned_until, ban_reason FROM users WHERE player_id = ?', a) == [(0, '')]


def test_dates(cli, users):
    """A user made with pref-cli has the time it was made; when they were last seen isn't known yet."""
    a, b, c, d = users
    out = cli('show', '--user', a).stdout
    assert 'Signed up: ' in out and 'Signed up: unknown' not in out
    assert 'Last seen: unknown' in out
    created = query(cli, 'SELECT created FROM users WHERE player_id = ?', a)[0][0]
    assert created > 1_700_000_000
